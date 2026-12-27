/* The status fields follow events at once, as locachy-bar reads them (base_status_fields
 * after each dispatch of GLib's main context): a BlueZ stand-in on a private bus turns
 * its adapter off and connects a device (PropertiesChanged, InterfacesAdded), and a
 * power_supply uevent follows a change of a fixture battery. Each must show well under
 * the bar's 5 s tick, with no poll in between. Built with RC_CONF and BLUETOOTHD paths
 * of its own, which it writes (service_bluetooth, a stand-in bluetoothd).
 *   unshare --map-root-user --net dbus-run-session -- test-status-events DIRECTORY
 * The uevent goes to the uevent multicast group of the network namespace (CAP_NET_ADMIN
 * there): a namespace of its own keeps it from other listeners. Without that
 * capability the part is reported as SKIP. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "control-center.h"
#include "periph.h"
#include "update-state.h"
/* The runtime state files in STATUS_TEST_RUN, a directory of this test's own (-D). */
#undef TABLET_STATE
#undef KEEP_AWAKE_STATE
#undef LOCACHY_PERIPH_STATE
#undef UPDATE_STATE_FILE
#define TABLET_STATE STATUS_TEST_RUN "/tablet"
#define KEEP_AWAKE_STATE STATUS_TEST_RUN "/keep-awake"
#define LOCACHY_PERIPH_STATE STATUS_TEST_RUN "/periph-state"
#define UPDATE_STATE_FILE STATUS_TEST_RUN "/update-state"

#include "../base/rc.c"
#include "../base/status.c"
#include "../base/power-supply.c"
#include "i18n-stub.h"

#define LIMIT_MS 1000 /* the old reads came at 5 s ticks (Bluetooth: up to 10 s, the battery 10 s) */

static GDBusConnection *bluez;
static gboolean adapter_on = TRUE, device_on;
static int fail_reads; /* reads of BlueZ's objects still to answer with an error */
static const char adapter_path[] = "/org/bluez/hci0", device_path[] = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_01";

static GVariant *adapter_props(void)
{
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&props, "{sv}", "Powered", g_variant_new_boolean(adapter_on));
    return g_variant_builder_end(&props);
}

static GVariant *device_props(void)
{
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&props, "{sv}", "Alias", g_variant_new_string("LOCachy Keyboard"));
    g_variant_builder_add(&props, "{sv}", "Paired", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&props, "{sv}", "Connected", g_variant_new_boolean(TRUE));
    return g_variant_builder_end(&props);
}

static void get_managed_objects(GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                                const gchar *method, GVariant *params, GDBusMethodInvocation *call, gpointer data)
{
    (void)conn, (void)sender, (void)path, (void)iface, (void)params, (void)data;
    assert(!strcmp(method, "GetManagedObjects"));
    if (fail_reads > 0) {
        fail_reads--;
        g_dbus_method_invocation_return_dbus_error(call, "org.freedesktop.DBus.Error.Failed", "a failed read");
        return;
    }
    GVariantBuilder objects;
    g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    g_variant_builder_open(&objects, G_VARIANT_TYPE("{oa{sa{sv}}}"));
    g_variant_builder_add(&objects, "o", adapter_path);
    g_variant_builder_open(&objects, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_add(&objects, "{s@a{sv}}", "org.bluez.Adapter1", adapter_props());
    g_variant_builder_close(&objects);
    g_variant_builder_close(&objects);
    if (device_on) {
        g_variant_builder_open(&objects, G_VARIANT_TYPE("{oa{sa{sv}}}"));
        g_variant_builder_add(&objects, "o", device_path);
        g_variant_builder_open(&objects, G_VARIANT_TYPE("a{sa{sv}}"));
        g_variant_builder_add(&objects, "{s@a{sv}}", "org.bluez.Device1", device_props());
        g_variant_builder_close(&objects);
        g_variant_builder_close(&objects);
    }
    g_dbus_method_invocation_return_value(call, g_variant_new("(a{oa{sa{sv}}})", &objects));
}

/* org.bluez on its own connection, with what the status reads: ObjectManager at /. */
static void bluez_start(void)
{
    static const char xml[] =
        "<node><interface name='org.freedesktop.DBus.ObjectManager'>"
        "<method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>"
        "</interface></node>";
    static const GDBusInterfaceVTable vtable = { .method_call = get_managed_objects };
    const char *address = getenv("DBUS_SESSION_BUS_ADDRESS");
    assert(address && setenv("DBUS_SYSTEM_BUS_ADDRESS", address, 1) == 0); /* the status's "system" bus */
    GError *error = NULL;
    bluez = g_dbus_connection_new_for_address_sync(address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
    assert(bluez && !error);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(xml, &error);
    assert(node && !error);
    assert(g_dbus_connection_register_object(bluez, "/", node->interfaces[0], &vtable, NULL, NULL, &error) > 0);
    GVariant *owned = g_dbus_connection_call_sync(bluez, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", "org.bluez", 4u), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    assert(owned && !error);
    guint32 reply;
    g_variant_get(owned, "(u)", &reply);
    assert(reply == 1); /* DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER */
    g_variant_unref(owned);
    g_dbus_node_info_unref(node);
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static gboolean deadline_reached(gpointer flag)
{
    *(int *)flag = 1;
    return G_SOURCE_REMOVE;
}

/* What locachy-bar and the direct screens do: wait in one poll with the
 * status's event sources (base_status_poll_prepare), read the status after
 * each dispatch. Returns the milliseconds until field() equals want, or -1 (said, if
 * report: then the change must also have been reported, once). */
static int64_t wait_for(const char *(*field)(const struct status_fields *), const char *want, int limit_ms,
                        int report)
{
    int64_t start = now_ms();
    int expired = 0;
    guint timer = g_timeout_add((guint)limit_ms, deadline_reached, &expired);
    struct status_fields f;
    int changed = 0;
    for (;;) {
        changed |= base_status_fields(&f);
        if (!strcmp(field(&f), want)) break;
        if (expired) {
            if (report) fprintf(stderr, "still '%s', expected '%s'\n", field(&f), want);
            return -1;
        }
        struct pollfd p[BASE_STATUS_POLL_MAX];
        int ms, n = base_status_poll_prepare(p, BASE_STATUS_POLL_MAX, &ms);
        changed |= base_status_poll_dispatch(p, n, poll(p, (nfds_t)n, ms), 1);
    }
    if (!expired) g_source_remove(timer);
    /* The bar draws when base_status_fields says so: on the change, and not again. */
    struct status_fields again = f;
    if (report && (!changed || base_status_fields(&again))) {
        fprintf(stderr, "'%s': change %sreported; then: %s | %s | %s | %s | %s | %s | %s | %s\n", want,
                changed ? "" : "not ",
                again.volume, again.mic, again.bluetooth, again.bt_device, again.network, again.address,
                again.battery, again.power);
        abort();
    }
    return now_ms() - start;
}

static void emit_adapter(void)
{
    assert(g_dbus_connection_emit_signal(bluez, NULL, adapter_path, "org.freedesktop.DBus.Properties",
        "PropertiesChanged", g_variant_new("(s@a{sv}@as)", "org.bluez.Adapter1", adapter_props(),
        g_variant_new_strv(NULL, 0)), NULL));
}

static const char *bluetooth(const struct status_fields *f) { return f->bluetooth; }
static const char *bt_device(const struct status_fields *f) { return f->bt_device; }
static const char *battery(const struct status_fields *f) { return f->battery; }

static void write_file(const char *path, const char *text, mode_t mode)
{
    FILE *out = fopen(path, "w");
    assert(out && fputs(text, out) >= 0 && fclose(out) == 0 && chmod(path, mode) == 0);
}

static void put(const char *dir, const char *name, const char *value)
{
    char path[1200], line[64];
    assert(snprintf(path, sizeof path, "%s/%s", dir, name) < (int)sizeof path);
    assert(snprintf(line, sizeof line, "%s\n", value) < (int)sizeof line);
    write_file(path, line, 0644);
}

/* A power_supply change uevent, as the kernel sends it, to group 1. -1: not allowed here. */
static int send_power_uevent(void)
{
    static const char msg[] = "change@/devices/LNXSYSTM:00/PNP0C0A:00/power_supply/BAT0\0ACTION=change\0"
        "DEVPATH=/devices/LNXSYSTM:00/PNP0C0A:00/power_supply/BAT0\0SUBSYSTEM=power_supply\0"
        "POWER_SUPPLY_NAME=BAT0\0SEQNUM=1\0";
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    assert(fd >= 0);
    struct sockaddr_nl to = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    ssize_t sent = sendto(fd, msg, sizeof msg - 1, 0, (struct sockaddr *)&to, sizeof to);
    int error = errno;
    close(fd);
    if (sent < 0 && (error == EPERM || error == EACCES)) return -1;
    assert(sent == (ssize_t)sizeof msg - 1);
    return 0;
}

/* What one round of the caller's poll reports; the watch alone, at most limit ms. */
static int poll_once(int limit, int *ms)
{
    struct pollfd p[BASE_STATUS_POLL_MAX];
    int n = base_status_poll_prepare(p, BASE_STATUS_POLL_MAX, ms);
    int wait = *ms < 0 || *ms > limit ? limit : *ms;
    return base_status_poll_dispatch(p, n, poll(p, (nfds_t)n, wait), 0);
}

/* The one watch of the runtime state: each file sets its own bit. A change
 * from before the watch was opened is reported at once, without an event. */
static void test_run_watch(void)
{
    enum { ALL = BASE_STATUS_CHANGED | BASE_STATUS_TABLET | BASE_STATUS_AWAKE };
    static const struct { const char *path; int bit; } files[] = {
        { TABLET_STATE, BASE_STATUS_TABLET }, { KEEP_AWAKE_STATE, BASE_STATUS_AWAKE },
        { UPDATE_STATE_FILE, BASE_STATUS_CHANGED }, { LOCACHY_PERIPH_STATE, BASE_STATUS_CHANGED },
    };
    int ms;
    assert(mkdir(STATUS_TEST_RUN, 0700) == 0);
    write_file(TABLET_STATE, "tablet=\"1\"\n", 0644);
    assert((poll_once(0, &ms) & ALL) == ALL && ms == 0);
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        int seen = 0;
        write_file(files[i].path, "x=\"1\"\n", 0644);
        for (int64_t until = now_ms() + LIMIT_MS; !(seen & files[i].bit) && now_ms() < until;) seen |= poll_once(LIMIT_MS, &ms);
        assert(seen == files[i].bit);
        assert(rename(files[i].path, STATUS_TEST_RUN "/other") == 0);
        for (seen = 0; !(seen & files[i].bit);) seen |= poll_once(LIMIT_MS, &ms);
        assert(seen == files[i].bit);
    }
    puts("PASS runtime state: one watch, each file reports its own change, and one from before the watch at once");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    setvbuf(stdout, NULL, _IOLBF, 0); /* each PASS line before a failure's abort */
    const char *dir = argv[1];
    char supplies[1024], bat[1100];
    assert(mkdir(dir, 0700) == 0);
    test_run_watch(); /* before anything else opens the watch or another source */
    write_file(RC_CONF, "service_bluetooth=\"1\"\n", 0644);
    write_file(BLUETOOTHD, "#!/bin/sh\nexit 0\n", 0755);
    snprintf(supplies, sizeof supplies, "%s/power_supply", dir);
    snprintf(bat, sizeof bat, "%s/BAT0", supplies);
    assert(mkdir(supplies, 0700) == 0 && mkdir(bat, 0700) == 0);
    put(bat, "type", "Battery");
    put(bat, "status", "Discharging");
    put(bat, "capacity", "50");
    assert(setenv("LOCACHY_POWER_SUPPLY_DIR", supplies, 1) == 0);
    bluez_start();

    int64_t ms = wait_for(bluetooth, "BT on", 5000, 1); /* the first read: the bus and BlueZ's objects */
    assert(ms >= 0);
    printf("PASS BlueZ's adapter read: BT on (%lld ms)\n", (long long)ms);

    adapter_on = FALSE;
    emit_adapter();
    ms = wait_for(bluetooth, "BT off", LIMIT_MS, 1);
    assert(ms >= 0);
    printf("PASS adapter turned off: BT off after %lld ms (PropertiesChanged)\n", (long long)ms);

    adapter_on = device_on = TRUE;
    GVariantBuilder ifaces;
    g_variant_builder_init(&ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_add(&ifaces, "{s@a{sv}}", "org.bluez.Device1", device_props());
    assert(g_dbus_connection_emit_signal(bluez, NULL, "/", "org.freedesktop.DBus.ObjectManager", "InterfacesAdded",
        g_variant_new("(oa{sa{sv}})", device_path, &ifaces), NULL));
    ms = wait_for(bt_device, "LOCachy Keyboard", LIMIT_MS, 1);
    assert(ms >= 0);
    printf("PASS device connected: shown after %lld ms (InterfacesAdded)\n", (long long)ms);

    /* A failed read shows, and is tried again at a look 5 s on (the bar looks at
     * least every 5 s), with no further signal from BlueZ. */
    fail_reads = 1;
    adapter_on = FALSE;
    emit_adapter();
    assert(wait_for(bt_device, "starting", LIMIT_MS, 1) >= 0);
    int64_t failed_at = now_ms();
    for (int look = 0; look < 8 && wait_for(bt_device, "unpowered", 1000, 0) < 0; look++) {}
    struct status_fields f;
    (void)base_status_fields(&f);
    assert(!strcmp(f.bt_device, "unpowered"));
    printf("PASS failed read tried again: BT off, unpowered after %lld ms with no signal\n",
           (long long)(now_ms() - failed_at));

    (void)base_status_fields(&f); /* the battery as read at the start */
    assert(!strcmp(f.battery, "Bat 50%"));
    put(bat, "capacity", "80");
    put(bat, "status", "Charging");
    /* No event, no read: the battery's own fallback read is 10 s away. */
    assert(wait_for(battery, "Bat 80%", 300, 0) < 0);
    if (send_power_uevent() < 0) {
        printf("SKIP power_supply uevent: sending to the uevent group needs CAP_NET_ADMIN\n");
        return 0;
    }
    ms = wait_for(battery, "Bat 80%", LIMIT_MS, 1);
    assert(ms >= 0);
    printf("PASS battery changed: Bat 80%% after %lld ms (power_supply uevent)\n", (long long)ms);
    return 0;
}
