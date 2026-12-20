/* System status: NetworkManager's active connection, battery, volume and
 * clock, as one line (base_status); as fields for a bar with two rows, with
 * also the microphone, memory and CPU (base_status_fields). Both carry an
 * update taking effect while it is not idle (update-state.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifdef CONFIG_NETWORKMANAGER
#include <NetworkManager.h>
#include <glib-unix.h>
#elif defined(CONFIG_GIO)
#include <gio/gio.h>
#endif
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#ifdef CONFIG_PIPEWIRE
#include "audio.h"
#endif
#include "exec.h"
#include "file-io.h"
#include "internal.h"
#include "periph.h"
#include "power-supply.h"
#include "update-state.h"

static char cached_network[128] = N_("Network: --");
static char cached_bt[64];
static char cached_bat[64] = N_("Bat: --");
static char cached_audio[48] = N_("Vol: --");
static struct status_fields fields = {
    .volume = N_("Vol --"), .network = N_("Network"), .address = "--", .battery = N_("Bat --"),
    .memory = N_("RAM --"), .cpu = N_("CPU --"),
};
static int want_fields; /* the microphone, memory and CPU are read only for fields */
static double last_poll = -10.0, last_bat_poll = -10.0, last_audio_poll = -10.0, last_bt_poll = -10.0;
#ifndef BLUETOOTHD /* a test names a stand-in */
#define BLUETOOTHD "/usr/lib/bluetooth/bluetoothd"
#endif
static int audio_dirty = 1;
static char last_lang[32];

#if defined(CONFIG_NETWORKMANAGER) || defined(CONFIG_GIO)
static void drain_glib(void)
{
    while (g_main_context_pending(NULL)) g_main_context_iteration(NULL, FALSE);
}
#endif

static void set_bt(const char *short_s, const char *dev_s, const char *line_s)
{
    snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", short_s);
    snprintf(fields.bt_device, sizeof fields.bt_device, "%s", dev_s);
    snprintf(cached_bt, sizeof cached_bt, "%s", line_s);
}

/* Only the display may infer AC when none of the inputs provides an answer. */
static void update_battery(void)
{
    struct power_supply_snapshot s;
    (void)power_supply_snapshot(NULL, POWER_SCAN_PACKS | POWER_SCAN_NORMALIZED, &s, NULL, NULL);
    int full = s.batteries > 0 && s.full == s.batteries;
    int ac = s.ac.system == POWER_AC_ONLINE || (s.ac.system == POWER_AC_UNKNOWN && (s.charging || full));
    double percent = s.weighted == s.batteries && s.full_uwh > 0 ? s.energy_uwh * 100.0 / s.full_uwh :
                     s.capacities > 0 ? s.capacity_sum / s.capacities : -1;
    int cap = percent < 0 ? -1 : percent >= 100 ? 100 : (int)(percent + 0.5);
    double w = s.powers == s.batteries ? s.power_uw / 1e6 : 0;
    long mins = !ac && w > 0.1 && s.energies == s.batteries ? (long)(s.energy_uwh * 60.0 / s.power_uw + 0.5) : 0;
    if (cap < 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, "%s", ac ? _("AC: on") : _("AC: off"));
        snprintf(fields.battery, sizeof fields.battery, "%s", ac ? _("AC on") : _("AC off"));
        fields.power[0] = '\0';
        return;
    }
    /* TRANSLATORS: status bar: keep short. */
    snprintf(fields.battery, sizeof fields.battery, _("Bat %d%%"), cap);
    if (ac) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%% (AC)"), cap);
        if (s.charging) {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.power, sizeof fields.power, w > 0.1 ? _("charging, %.1f W") : _("charging"), w);
        } else {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.power, sizeof fields.power, "%s", full ? _("AC, full") : _("AC"));
        }
    } else if (w > 0.1 && mins > 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%% (%.1fW, %ldh%02ldm)"), cap, w, mins / 60, mins % 60);
        snprintf(fields.power, sizeof fields.power, _("%.1f W, %ldh%02ldm"), w, mins / 60, mins % 60);
    } else if (w > 0.1) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%% (%.1fW)"), cap, w);
        snprintf(fields.power, sizeof fields.power, "%.1f W", w);
    } else {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%%"), cap);
        fields.power[0] = '\0';
    }
}

/* A NULL level clears the channel; otherwise format its percentage and mute state. */
static void audio_format_fields(int which, const int *level, int muted)
{
    if (!which) {
        /* TRANSLATORS: status bar: keep short. */
        if (level) {
            snprintf(cached_audio, sizeof cached_audio, muted ? _("Vol: MUTE(%d%%)") : _("Vol: %d%%"), *level);
            snprintf(fields.volume, sizeof fields.volume, muted ? _("Vol muted") : _("Vol %d%%"), *level);
        } else {
            snprintf(cached_audio, sizeof cached_audio, "%s", _("Vol: --"));
            snprintf(fields.volume, sizeof fields.volume, "%s", _("Vol --"));
        }
    } else {
        /* TRANSLATORS: status bar: keep short. */
        if (level) snprintf(fields.mic, sizeof fields.mic, muted ? _("Mic muted") : _("Mic %d%%"), *level);
        else snprintf(fields.mic, sizeof fields.mic, "%s", _("Mic --"));
    }
}

#ifdef CONFIG_PIPEWIRE
static struct audio_state pw_audio;
static int pw_audio_ready, pw_persistent;

static int pw_socket_present(void)
{
    const char *remote = getenv("PIPEWIRE_REMOTE");
    if (remote && remote[0] == '/') return access(remote, F_OK) == 0;
    if (!remote || !remote[0]) remote = "pipewire-0";
    const char *const dirs[] = { getenv("PIPEWIRE_RUNTIME_DIR"), getenv("XDG_RUNTIME_DIR") };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        if (!dirs[i] || !dirs[i][0]) continue;
        char path[256];
        int n = snprintf(path, sizeof path, "%s/%s", dirs[i], remote);
        if (n > 0 && (size_t)n < sizeof path && access(path, F_OK) == 0) return 1;
    }
    return access("/run/user/0/pipewire-0", F_OK) == 0 || access("/run/pipewire/pipewire-0", F_OK) == 0;
}

static const struct audio_node *pw_default_node(enum audio_node_kind kind)
{
    const struct audio_node *n = audio_find_by_ref(&pw_audio, audio_default_name(&pw_audio, kind), kind);
    if (n) return n;
    for (int i = 0; i < pw_audio.nnodes; i++)
        if (pw_audio.nodes[i].kind == kind) return &pw_audio.nodes[i];
    return NULL;
}

static void pw_apply_status_fields(void)
{
    for (int mic = 0; mic <= !!want_fields; mic++) {
        const struct audio_node *n = pw_default_node(mic ? AUDIO_NODE_SOURCE : AUDIO_NODE_SINK);
        audio_format_fields(mic, n ? &(int){ audio_node_volume_pct(&pw_audio, n) } : NULL,
                            n && audio_node_is_muted(&pw_audio, n));
    }
}

static int pw_ensure_conn(int *oneshot_out)
{
    if (!pw_audio_ready) {
        audio_init(&pw_audio);
        pw_audio_ready = 1;
    }
    if (pw_audio.connected) {
        (void)audio_iterate(&pw_audio);
        if (oneshot_out) *oneshot_out = 0;
        return pw_audio.connected ? 0 : -1;
    }
    if (!pw_socket_present()) return -1;
    if (audio_connect(&pw_audio) < 0) return -1;
    /* Act only on the whole graph: before the round trips end, the default
     * sink's metadata or its volume may not be known yet, and a change would
     * land on another sink. Local PipeWire answers in milliseconds. */
    if (audio_sync_wait(&pw_audio, 1000) < 0) {
        audio_disconnect(&pw_audio);
        return -1;
    }
    pw_apply_status_fields();
    if (oneshot_out) *oneshot_out = (!pw_persistent);
    return pw_audio.connected ? 0 : -1;
}

static void pw_maybe_drop(int oneshot)
{
    if (oneshot && !pw_persistent) audio_disconnect(&pw_audio);
}

#else
/* Without PipeWire's library, as in process 1's static build: its volume
 * keys run wpctl, and nothing else here reads or sets the volume. */
static const char *const wp_nodes[] = { "@DEFAULT_AUDIO_SINK@", "@DEFAULT_AUDIO_SOURCE@" };

/* Synchronously, so a key's toast shows the level just set. */
static int wpctl_run(char *const argv[], char *out, size_t cap)
{
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 2000 };
    const struct base_child_spec child = {
        .path = "/usr/bin/wpctl", .argv = argv, .deadline = &deadline,
        .flags = BASE_CHILD_GROUP | BASE_CHILD_DEFAULT_NULL,
        .out = { .buf = out, .cap = cap },
    };
    return base_child_run(&child);
}

#endif

#ifndef HWMON_CLASS_DIR
#define HWMON_CLASS_DIR "/sys/class/hwmon"
#endif
#ifndef THERMAL_CLASS_DIR
#define THERMAL_CLASS_DIR "/sys/class/thermal"
#endif

static char cpu_temp_dir[512]; /* the chosen sensor's directory, or "" */
static char cpu_temp_attr[32]; /* and its millidegree attribute */
static int cpu_temp_probed;
static double cpu_temp_probed_at;

/* Millidegrees outside -300..1000 °C are not a reading. */
static int read_millidegrees(const char *dir, const char *attr, long long *out)
{
    long long mdeg;
    if (base_read_attr_ll(dir, NULL, attr, &mdeg) != 0 || mdeg <= -300000 || mdeg >= 1000000) return -1;
    *out = mdeg;
    return 0;
}

/* N of a sysfs entry named PREFIX<N>SUFFIX, or -1. */
static long sysfs_index(const char *name, const char *prefix, const char *suffix)
{
    size_t len = strlen(prefix);
    char *end = NULL;
    if (strncmp(name, prefix, len) || name[len] < '0' || name[len] > '9') return -1;
    errno = 0;
    long n = strtol(name + len, &end, 10);
    return errno || strcmp(end, suffix) ? -1 : n;
}

static void update_cpu(double now)
{
    static unsigned long long last_total, last_idle;
    unsigned long long v[8];
    FILE *in = fopen("/proc/stat", "re");
    if (in && fscanf(in, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                     &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
        unsigned long long idle = v[3] + v[4], total = 0;
        for (int i = 0; i < 8; i++) total += v[i];
        if (last_total && total > last_total) {
            double busy = 1.0 - (double)(idle - last_idle) / (double)(total - last_total);
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.cpu, sizeof fields.cpu, _("CPU %d%%"), (int)(busy * 100 + 0.5));
        } else {
            snprintf(fields.cpu, sizeof fields.cpu, "%s", _("CPU --"));
        }
        last_total = total;
        last_idle = idle;
    }
    if (in) fclose(in);
    /* Found once; while nothing is found (a driver not loaded yet), probed
     * again at most every 60 s, not on every poll. */
    if (!cpu_temp_dir[0] && (!cpu_temp_probed || now - cpu_temp_probed_at >= 60.0)) {
        cpu_temp_probed = 1;
        cpu_temp_probed_at = now;
        long best_rank = 0, best_dev = -1, best_chan = -1, best_zone = -1;
        long long pmdeg;
        char dir[sizeof cpu_temp_dir], attr[sizeof cpu_temp_attr], text[64];
        struct dirent *e, *f;
        cpu_temp_dir[0] = '\0';
        DIR *hwmon = opendir(HWMON_CLASS_DIR);
        while (hwmon && (e = readdir(hwmon))) {
            long dev = sysfs_index(e->d_name, "hwmon", "");
            int n = snprintf(dir, sizeof dir, "%s/%s", HWMON_CLASS_DIR, e->d_name);
            if (dev < 0 || n <= 0 || (size_t)n >= sizeof dir) continue;
            DIR *chip = opendir(dir);
            while (chip && (f = readdir(chip))) {
                long chan = sysfs_index(f->d_name, "temp", "_label");
                if (chan < 0 || base_read_attr(dir, NULL, f->d_name, text, sizeof text) != 0) continue;
                long rank = !strncmp(text, "Package id ", 11) ? 3 : !strcmp(text, "Tdie") ? 2 :
                            !strcmp(text, "Tctl") ? 1 : 0;
                if (!rank || rank < best_rank ||
                    (rank == best_rank && (dev > best_dev || (dev == best_dev && chan > best_chan)))) continue;
                int m = snprintf(attr, sizeof attr, "temp%ld_input", chan);
                if (m <= 0 || (size_t)m >= sizeof attr || read_millidegrees(dir, attr, &pmdeg) != 0) continue;
                best_rank = rank; best_dev = dev; best_chan = chan;
                memcpy(cpu_temp_dir, dir, (size_t)n + 1);
                memcpy(cpu_temp_attr, attr, (size_t)m + 1);
            }
            if (chip) closedir(chip);
        }
        if (hwmon) closedir(hwmon);
        if (!cpu_temp_dir[0]) {
            DIR *thermal = opendir(THERMAL_CLASS_DIR);
            while (thermal && (e = readdir(thermal))) {
                long zone = sysfs_index(e->d_name, "thermal_zone", "");
                if (zone < 0 || (best_zone >= 0 && zone > best_zone)) continue;
                int n = snprintf(dir, sizeof dir, "%s/%s", THERMAL_CLASS_DIR, e->d_name);
                if (n <= 0 || (size_t)n >= sizeof dir || base_read_attr(dir, NULL, "type", text, sizeof text) != 0 ||
                    !strstr(text, "cpu") || read_millidegrees(dir, "temp", &pmdeg) != 0) continue;
                best_zone = zone;
                memcpy(cpu_temp_dir, dir, (size_t)n + 1);
                snprintf(cpu_temp_attr, sizeof cpu_temp_attr, "%s", "temp");
            }
            if (thermal) closedir(thermal);
        }
    }
    long long mdeg;
    if (cpu_temp_dir[0] && read_millidegrees(cpu_temp_dir, cpu_temp_attr, &mdeg) == 0) {
        snprintf(fields.temp, sizeof fields.temp, "%d°C", (int)(mdeg / 1000));
    } else {
        /* No reading: show nothing; a vanished sensor (driver unbound,
         * hwmon renumbered) is looked for again at the next probe. */
        cpu_temp_dir[0] = '\0';
        fields.temp[0] = '\0';
    }
}

/* Read actual adapter power state without D-Bus/libnm: enumerate /sys/class/bluetooth
 * hciN adapters and query each via HCI GETDEVINFO (or rfkill soft/hard block if HCI
 * socket is unavailable). Returns 1 powered, 0 off/no adapter, -1 indeterminate. */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31 /* Linux's protocol family number (libc headers may lack it) */
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif

static int bt_sysfs_state(int *has_adapter_out)
{
    DIR *d = opendir("/sys/class/bluetooth");
    if (!d) { if (errno == ENOENT) { *has_adapter_out = 0; return 0; } return -1; }
    int has_adapter = 0, any_up = 0, known = 0;
    int hci_fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    struct dirent *e;
    while ((e = readdir(d))) {
        long id = sysfs_index(e->d_name, "hci", "");
        if (id < 0 || id > 0xFFFFL) continue;
        has_adapter = 1;
        if (hci_fd >= 0) {
            /* The kernel's HCIGETDEVINFO ioctl (the BlueZ HCI socket): its struct
             * hci_dev_info is 92 bytes, dev_id, name, bdaddr, then flags (bit 0 =
             * HCI_UP). The buffer below is larger, so the kernel's copy fits. */
            struct { uint16_t dev_id; char name[8]; uint8_t bdaddr[6]; uint32_t flags; uint8_t pad[96]; } di = { 0 };
            di.dev_id = (uint16_t)id;
            if (ioctl(hci_fd, _IOR('H', 211, int), &di) == 0) {
                known = 1;
                if (di.flags & 1u) any_up = 1;
                continue;
            }
        }
        /* Fallback when AF_BLUETOOTH is unavailable: check adapter rfkill state. */
        char rfdir[320];
        snprintf(rfdir, sizeof rfdir, "/sys/class/bluetooth/%.240s", e->d_name);
        DIR *ad = opendir(rfdir);
        struct dirent *ae;
        while (ad && (ae = readdir(ad))) {
            if (strncmp(ae->d_name, "rfkill", 6)) continue;
            char sbuf[16], hbuf[16];
            if (base_read_attr(rfdir, ae->d_name, "soft", sbuf, sizeof sbuf) == 0 &&
                base_read_attr(rfdir, ae->d_name, "hard", hbuf, sizeof hbuf) == 0 &&
                (!strcmp(sbuf, "1") || !strcmp(hbuf, "1")))
                known = 1; /* definitely off when rfkill-blocked */
        }
        if (ad) closedir(ad);
    }
    if (hci_fd >= 0) close(hci_fd);
    closedir(d);
    *has_adapter_out = has_adapter;
    return !has_adapter ? 0 : any_up ? 1 : known ? 0 : -1;
}

#ifdef CONFIG_NETWORKMANAGER
#define BT_PAIRED_MAX 32
static GDBusConnection *bt_bus;
static int bt_in_flight;
static int bt_wanted; /* Bluetooth is on: a reply that comes after it was turned off is dropped */
static char bt_adapter_path[128];
static int bt_powered_val = -1;
static struct base_bt_device bt_paired_list[BT_PAIRED_MAX];
static int bt_paired_count;
static int bt_stale = 1; /* nothing read yet, or BlueZ said something changed: read its objects again */
static int bt_failed;    /* the last read failed: read again at the next 5 s look */

/* Any BlueZ signal but a property change (an adapter or device added or
 * removed, bluetoothd started or stopped), or a change of what the status
 * shows: not the RSSI and the like that a discovery floods with. */
static void bt_signal(GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *iface,
                      const gchar *name, GVariant *params, gpointer data)
{
    (void)bus, (void)sender, (void)path, (void)iface, (void)data;
    static const char *const shown[] = { "Powered", "Connected", "Paired", "Alias", "Name", "Percentage" };
    if (bt_stale || strcmp(name, "PropertiesChanged")) { bt_stale = 1; return; }
    GVariant *changed = g_variant_get_child_value(params, 1), *v;
    for (size_t i = 0; i < G_N_ELEMENTS(shown) && !bt_stale; i++)
        if ((v = g_variant_lookup_value(changed, shown[i], NULL))) bt_stale = 1, g_variant_unref(v);
    g_variant_unref(changed);
}

/* The system bus, with BlueZ's signals: an adapter or device added, removed
 * or changed, or bluetoothd started or stopped, reads its objects again. */
static GDBusConnection *bt_get_bus(void)
{
    if (bt_bus && g_dbus_connection_is_closed(bt_bus)) {
        g_clear_object(&bt_bus);
    }
    if (bt_bus || !(bt_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL))) return bt_bus;
    g_dbus_connection_set_exit_on_close(bt_bus, FALSE);
    g_dbus_connection_signal_subscribe(bt_bus, "org.bluez", NULL, NULL, NULL, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, bt_signal, NULL, NULL);
    g_dbus_connection_signal_subscribe(bt_bus, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
                                       "/org/freedesktop/DBus", "org.bluez", G_DBUS_SIGNAL_FLAGS_NONE,
                                       bt_signal, NULL, NULL);
    return bt_bus;
}

static void bt_cache_clear(void)
{
    bt_adapter_path[0] = '\0';
    bt_powered_val = -1;
    bt_paired_count = 0;
}

static void bt_objects_ready(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    bt_in_flight = 0;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, NULL);
    bt_failed = !reply;
    if (!bt_wanted) { if (reply) g_variant_unref(reply); return; }
    if (!reply) {
        bt_cache_clear();
        /* TRANSLATORS: status bar: keep short. */
        set_bt(_("BT off"), _("starting"), _("BT: off"));
        return;
    }
    int has_adapter = 0, powered = 0, nconnected = 0, dev_pct = -1, npaired = 0;
    char dev_name[48] = "";
    char adapter_path[sizeof bt_adapter_path] = "";
    struct base_bt_device paired[BT_PAIRED_MAX];
    GVariantIter *objs = NULL;
    const gchar *obj_path;
    GVariant *ifaces;
    g_variant_get(reply, "(a{oa{sa{sv}}})", &objs);
    while (g_variant_iter_next(objs, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
        GVariant *adapter = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE_VARDICT);
        if (adapter) {
            gboolean p = FALSE;
            if (!has_adapter && obj_path) base_copy_z(adapter_path, sizeof adapter_path, obj_path);
            has_adapter = 1;
            if (g_variant_lookup(adapter, "Powered", "b", &p) && p) {
                if (!powered && obj_path) base_copy_z(adapter_path, sizeof adapter_path, obj_path);
                powered = 1;
            }
            g_variant_unref(adapter);
        }
        GVariant *dev = g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE_VARDICT);
        if (dev) {
            gboolean conn = FALSE, is_paired = FALSE;
            const gchar *alias = NULL;
            if (!g_variant_lookup(dev, "Alias", "&s", &alias) || !alias || !alias[0])
                g_variant_lookup(dev, "Name", "&s", &alias);
            (void)g_variant_lookup(dev, "Connected", "b", &conn);
            (void)g_variant_lookup(dev, "Paired", "b", &is_paired);
            if ((is_paired || conn) && obj_path && npaired < BT_PAIRED_MAX) {
                struct base_bt_device *d = &paired[npaired++];
                base_copy_z(d->path, sizeof d->path, obj_path);
                base_copy_z(d->name, sizeof d->name, alias && alias[0] ? alias : obj_path);
                d->connected = conn ? 1 : 0;
            }
            if (conn) {
                if (!nconnected && alias && alias[0])
                    snprintf(dev_name, sizeof dev_name, "%s", alias);
                GVariant *bat = g_variant_lookup_value(ifaces, "org.bluez.Battery1", G_VARIANT_TYPE_VARDICT);
                if (bat) {
                    guchar pct = 0;
                    if (!nconnected && g_variant_lookup(bat, "Percentage", "y", &pct)) dev_pct = pct;
                    g_variant_unref(bat);
                }
                nconnected++;
            }
            g_variant_unref(dev);
        }
        g_variant_unref(ifaces);
    }
    g_variant_iter_free(objs);
    g_variant_unref(reply);
    base_copy_z(bt_adapter_path, sizeof bt_adapter_path, adapter_path);
    bt_powered_val = has_adapter ? (powered ? 1 : 0) : -1;
    bt_paired_count = npaired;
    if (npaired > 0) memcpy(bt_paired_list, paired, (size_t)npaired * sizeof *paired);
    if (!has_adapter || !powered) {
        /* TRANSLATORS: status bar: keep short. */
        set_bt(_("BT off"), has_adapter ? _("unpowered") : _("no adapter"), _("BT: off"));
    } else if (!nconnected) {
        /* TRANSLATORS: status bar: keep short. */
        set_bt(_("BT on"), _("idle"), _("BT: on"));
    } else {
        if (dev_pct >= 0 && nconnected == 1) {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.bluetooth, sizeof fields.bluetooth, _("BT %d%%"), dev_pct);
        } else if (nconnected > 1) {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.bluetooth, sizeof fields.bluetooth, _("BT (%d)"), nconnected);
        } else {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT on"));
        }
        /* TRANSLATORS: status bar: keep short. */
        const char *shown = dev_name[0] ? dev_name : _("connected");
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s", shown);
        snprintf(cached_bt, sizeof cached_bt, _("BT: %s"), shown);
    }
}

static void bt_call_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, NULL);
    if (reply) g_variant_unref(reply);
    bt_stale = 1;
}
#endif

int base_bt_powered(void)
{
#ifdef CONFIG_NETWORKMANAGER
    drain_glib();
    if (bt_wanted && bt_powered_val >= 0) return bt_powered_val;
#endif
    if (!rc_has("service_bluetooth")) return -1;
    int has_adapter = 0, st = bt_sysfs_state(&has_adapter);
    if (st < 0 || !has_adapter) return -1;
    return st;
}

int base_bt_set_power(int on)
{
#ifdef CONFIG_NETWORKMANAGER
    drain_glib();
    if (!bt_get_bus() || !bt_adapter_path[0]) return -1;
    GVariant *params = g_variant_new("(ssv)", "org.bluez.Adapter1", "Powered",
                                     g_variant_new_boolean(on ? TRUE : FALSE));
    g_dbus_connection_call(bt_bus, "org.bluez", bt_adapter_path,
        "org.freedesktop.DBus.Properties", "Set", params, NULL,
        G_DBUS_CALL_FLAGS_NONE, 250, NULL, bt_call_done, NULL);
    bt_powered_val = on ? 1 : 0;
    bt_stale = 1;
    drain_glib();
    return 0;
#else
    (void)on;
    return -1;
#endif
}

int base_bt_paired(struct base_bt_device *out, int max)
{
#ifdef CONFIG_NETWORKMANAGER
    drain_glib();
    if (!out || max <= 0 || !bt_wanted || bt_paired_count <= 0) return 0;
    int n = 0;
    for (int pass = 0; pass < 2 && n < max; pass++) {
        int want_conn = pass == 0;
        for (int i = 0; i < bt_paired_count && n < max; i++) {
            if (bt_paired_list[i].connected == want_conn)
                out[n++] = bt_paired_list[i];
        }
    }
    return n;
#else
    (void)out;
    (void)max;
    return 0;
#endif
}

int base_bt_connect(const char *path, int connect)
{
#ifdef CONFIG_NETWORKMANAGER
    if (!path || strncmp(path, "/org/bluez/", 11) != 0) return -1;
    drain_glib();
    if (!bt_get_bus()) return -1;
    g_dbus_connection_call(bt_bus, "org.bluez", path,
        "org.bluez.Device1", connect ? "Connect" : "Disconnect", NULL, NULL,
        G_DBUS_CALL_FLAGS_NONE, 15000, NULL, bt_call_done, NULL);
    bt_stale = 1;
    drain_glib();
    return 0;
#else
    (void)path;
    (void)connect;
    return -1;
#endif
}

#ifdef CONFIG_NETWORKMANAGER
/* A power supply's uevent (plugged, unplugged, charging, full) reads the
 * battery at once; without the socket it is read every 10 s. */
static int bat_watch = -1; /* the uevent socket; -2: none */

static gboolean bat_uevent(gint fd, GIOCondition cond, gpointer data)
{
    (void)cond, (void)data;
    int overflow = 0, seen = base_drain_uevents(fd, "power_supply", &overflow);
    if (seen || overflow) last_bat_poll = -10.0;
    if (seen >= 0) return G_SOURCE_CONTINUE;
    fprintf(stderr, "locachy status: power supply events lost (%s): the battery is read every 10 s\n",
            strerror(errno));
    close(fd);
    bat_watch = -2;
    return G_SOURCE_REMOVE;
}
#endif

static void poll_status(void)
{
    double now = uptime();
    const char *lang = base_language();
    if (strcmp(lang, last_lang)) {
        snprintf(last_lang, sizeof last_lang, "%s", lang);
        last_poll = last_bat_poll = last_audio_poll = last_bt_poll = -10.0;
#ifdef CONFIG_NETWORKMANAGER
        bt_stale = 1;
#endif
        audio_dirty = 1;
    }
    /* Always drain completed async audio/D-Bus replies without blocking. */
#ifdef CONFIG_PIPEWIRE
    if (!pw_persistent) audio_event_sound_idle();
    if (pw_audio_ready && pw_audio.connected) (void)audio_iterate(&pw_audio);
    if (pw_audio.connected || audio_dirty || now - last_audio_poll >= 5.0) {
        last_audio_poll = now;
        audio_dirty = 0;
        int oneshot = 0;
        if (pw_audio.connected || pw_ensure_conn(&oneshot) == 0) {
            pw_apply_status_fields();
            pw_maybe_drop(oneshot);
        } else {
            audio_format_fields(0, NULL, 0);
            fields.mic[0] = '\0';
        }
    }
#endif
#ifdef CONFIG_NETWORKMANAGER
    if (bat_watch == -1 && (bat_watch = open_uevent_socket()) >= 0)
        g_unix_fd_add(bat_watch, G_IO_IN | G_IO_ERR | G_IO_HUP, bat_uevent, NULL);
    else if (bat_watch == -1)
        bat_watch = -2;
#endif
    /* NetworkManager's cache and BlueZ's signals: read at once, as they change. */
#ifdef CONFIG_NETWORKMANAGER
    {
        static NMClient *client;
        if (!client) client = nm_client_new(NULL, NULL);
        drain_glib();
        NMActiveConnection *active = client ? nm_client_get_primary_connection(client) : NULL;
        if (!active) {
            snprintf(cached_network, sizeof cached_network, "%s", _("Network: disconnected"));
            snprintf(fields.network, sizeof fields.network, "%s", _("Network"));
            snprintf(fields.address, sizeof fields.address, "%s", _("disconnected"));
        } else {
            const char *type = nm_active_connection_get_connection_type(active);
            const char *label = type && !strcmp(type, NM_SETTING_WIRED_SETTING_NAME) ? _("Ethernet") :
                                type && !strcmp(type, NM_SETTING_WIRELESS_SETTING_NAME) ? _("Wi-Fi") : _("Network");
            NMIPConfig *config = nm_active_connection_get_ip4_config(active);
            const GPtrArray *addresses = config ? nm_ip_config_get_addresses(config) : NULL;
            if (!addresses || !addresses->len) {
                config = nm_active_connection_get_ip6_config(active);
                addresses = config ? nm_ip_config_get_addresses(config) : NULL;
            }
            const char *address = addresses && addresses->len ?
                nm_ip_address_get_address(g_ptr_array_index(addresses, 0)) : NULL;
            const char *id = nm_active_connection_get_id(active);
            if (address) snprintf(cached_network, sizeof cached_network, "%s: %.48s (%.45s)", label, id, address);
            else snprintf(cached_network, sizeof cached_network, "%s: %.48s", label, id);
            snprintf(fields.network, sizeof fields.network, "%s %.48s", label, id);
            snprintf(fields.address, sizeof fields.address, "%.48s", address ? address : _("no address"));
        }
    }
#else
    snprintf(cached_network, sizeof cached_network, "%s", _("Network: --"));
    snprintf(fields.network, sizeof fields.network, "%s", _("Network"));
    snprintf(fields.address, sizeof fields.address, "%s", "--");
#endif
    {
        static int bt_enabled;
        int bt_due = last_bt_poll < 0.0 || now - last_bt_poll >= 5.0;
        if (bt_due) {
            last_bt_poll = now;
            bt_enabled = rc_has("service_bluetooth") && access(BLUETOOTHD, X_OK) == 0;
        }
        if (!bt_enabled) {
#ifdef CONFIG_NETWORKMANAGER
            bt_wanted = 0; bt_stale = 1; bt_cache_clear();
#endif
            cached_bt[0] = fields.bluetooth[0] = fields.bt_device[0] = '\0';
        } else {
#ifdef CONFIG_NETWORKMANAGER
            drain_glib();
            bt_wanted = 1;
            bt_stale |= bt_due && bt_failed;
            if (!bt_in_flight && bt_stale) {
                if (!bt_get_bus()) {
                    bt_cache_clear();
                    set_bt(_("BT off"), _("starting"), _("BT: off"));
                } else {
                    bt_stale = 0; bt_in_flight = 1;
                    g_dbus_connection_call(bt_bus, "org.bluez", "/",
                        "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
                        G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 150, NULL,
                        bt_objects_ready, NULL);
                    drain_glib();
                }
            }
#else
            if (bt_due) {
                int has_adapter = 0, st = bt_sysfs_state(&has_adapter);
                if (st == 1) set_bt(_("BT on"), _("enabled"), _("BT: on"));
                else if (st == 0) set_bt(_("BT off"), has_adapter ? _("unpowered") : _("no adapter"), _("BT: off"));
                else set_bt(_("BT --"), "", _("BT: --"));
            }
#endif
        }
    }
    if (last_bat_poll < 0.0 || now - last_bat_poll >= 10.0) {
        last_bat_poll = now;
        update_battery();
    }
    if (want_fields && now - last_poll >= 2.0) {
        last_poll = now;
        FILE *in = fopen("/proc/meminfo", "re");
        char line[128];
        long long vals[4] = { -1, -1, -1, -1 }, v;
        static const char *const fmts[4] = {
            "MemTotal: %lld", "MemAvailable: %lld", "SwapTotal: %lld", "SwapFree: %lld"
        };
        while (in && fgets(line, sizeof line, in))
            for (int i = 0; i < 4; i++)
                if (sscanf(line, fmts[i], &v) == 1) { vals[i] = v; break; }
        if (in) fclose(in);
        const double gib = 1024.0 * 1024.0;
        if (vals[0] > 0 && vals[1] >= 0)
            snprintf(fields.memory, sizeof fields.memory, _("RAM %.1f/%.1fG"), (vals[0] - vals[1]) / gib, vals[0] / gib);
        else snprintf(fields.memory, sizeof fields.memory, "%s", _("RAM --"));
        if (vals[2] > 0 && vals[3] >= 0)
            snprintf(fields.swap, sizeof fields.swap, _("Swap %.1f/%.1fG"), (vals[2] - vals[3]) / gib, vals[2] / gib);
        else if (vals[2] == 0) snprintf(fields.swap, sizeof fields.swap, "%s", _("Swap none"));
        update_cpu(now);
    }
}


#ifdef CONFIG_PIPEWIRE
int base_audio_get(int *pct, int *muted)
{
    int oneshot = 0;
    if (pw_ensure_conn(&oneshot) < 0) return -1;
    const struct audio_node *s = pw_default_node(AUDIO_NODE_SINK);
    int p = s ? base_clamp(audio_node_volume_pct(&pw_audio, s), 0, 100) : 0;
    int m = s && audio_node_is_muted(&pw_audio, s);
    pw_apply_status_fields();
    pw_maybe_drop(oneshot);
    if (!s) return -1;
    if (pct) *pct = p;
    if (muted) *muted = m;
    return 0;
}

int base_audio_set(int pct, int unmute)
{
    int oneshot = 0;
    if (pw_ensure_conn(&oneshot) < 0) return -1;
    const struct audio_node *s = pw_default_node(AUDIO_NODE_SINK);
    if (!s) {
        pw_maybe_drop(oneshot);
        return -1;
    }
    pct = base_clamp(pct, 0, 100);
    if (unmute && audio_node_is_muted(&pw_audio, s))
        (void)audio_set_prop(&pw_audio, s->id, 1, 0);
    /* The level shown (base_audio_get caps it at 100) already: nothing to
     * write, so an unmute keeps a level the mixer raised above 100%. */
    int rc = pct == base_clamp(audio_node_volume_pct(&pw_audio, s), 0, 100) ? 0 :
             audio_set_prop(&pw_audio, s->id, 0, pct);
    pw_apply_status_fields();
    audio_dirty = 1;
    last_audio_poll = uptime();
    pw_maybe_drop(oneshot);
    return rc == 0 ? 0 : -1;
}

/* The volume feedback sound on SINK, the XDG sound naming event a desktop
 * volume control plays (plasma-pa volumefeedback.cpp), unless rc.conf has
 * volume_feedback="0". */
static void pw_feedback(const char *sink)
{
    char on[8];
    if (!rc_get("volume_feedback", on, sizeof on) || strcmp(on, "0"))
        (void)audio_event_sound("audio-volume-change", sink);
}

int base_audio_sinks(struct base_audio_sink *out, int max)
{
    if (!out || max <= 0) return 0;
    int oneshot = 0;
    if (pw_ensure_conn(&oneshot) < 0) return -1;
    const struct audio_node *def = pw_default_node(AUDIO_NODE_SINK);
    int n = 0;
    for (int i = 0; i < pw_audio.nnodes && n < max; i++) {
        const struct audio_node *s = &pw_audio.nodes[i];
        if (s->kind != AUDIO_NODE_SINK) continue;
        /* An output whose port is unplugged (an HDMI port without a monitor,
         * headphones out) is left out, as GNOME's output menu (libgvc) does,
         * unless it is the current output. */
        const struct audio_route *r = audio_find_route(&pw_audio, s, NULL);
        if (r && r->available == 1 && !(def && s->id == def->id)) continue;
        struct base_audio_sink *dst = &out[n++];
        dst->id = s->id;
        base_copy_z(dst->name, sizeof dst->name, s->name);
        audio_format_label(&pw_audio, s, dst->label, sizeof dst->label);
        if (!dst->label[0]) base_copy_z(dst->label, sizeof dst->label, s->name);
        dst->is_default = (def && s->id == def->id) ? 1 : 0;
        dst->pct = base_clamp(audio_node_volume_pct(&pw_audio, s), 0, 100);
        dst->muted = audio_node_is_muted(&pw_audio, s) ? 1 : 0;
    }
    pw_maybe_drop(oneshot);
    return n;
}

int base_audio_set_default(const char *name)
{
    if (!name || !name[0]) return -1;
    int oneshot = 0;
    if (pw_ensure_conn(&oneshot) < 0) return -1;
    int rc = audio_set_default(&pw_audio, AUDIO_NODE_SINK, name);
    if (rc == 0) {
        (void)audio_sync_wait(&pw_audio, 150);
        int64_t deadline = base_monotonic_ms() + 150;
        while (pw_audio.connected) {
            const char *cur = audio_default_name(&pw_audio, AUDIO_NODE_SINK);
            if (cur && !strcmp(cur, name)) break;
            int64_t left = deadline - base_monotonic_ms();
            if (left <= 0) break;
            int fd = audio_poll_fd(&pw_audio);
            if (fd < 0) break;
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int r = poll(&pfd, 1, (int)left);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            (void)audio_iterate(&pw_audio);
        }
        pw_apply_status_fields();
        audio_dirty = 1;
        last_audio_poll = uptime();
        pw_feedback(name); /* the chosen output sounds; a muted or 0% one stays silent */
    }
    pw_maybe_drop(oneshot);
    return rc == 0 ? 0 : -1;
}

void base_audio_feedback(void)
{
    int oneshot = 0;
    if (pw_ensure_conn(&oneshot) < 0) return;
    const struct audio_node *s = pw_default_node(AUDIO_NODE_SINK);
    if (s) pw_feedback(s->name);
    pw_maybe_drop(oneshot);
}

/* A connection held while the volume is shown (a bar, the Control Center):
 * its changes come as events; else each look connects once. */
void base_audio_set_persistent(int on)
{
    pw_persistent = on ? 1 : 0;
    if (pw_persistent) {
        if (pw_socket_present()) (void)pw_ensure_conn(NULL);
        return;
    }
    audio_event_sound_idle();
    if (pw_audio_ready && pw_audio.connected) audio_disconnect(&pw_audio);
}

int base_audio_fd(void)
{
    return (pw_audio_ready && pw_audio.connected) ? audio_poll_fd(&pw_audio) : -1;
}

int base_audio_poll_step(void)
{
    if (!pw_audio_ready || !pw_audio.connected) return 0;
    int ch = audio_iterate(&pw_audio);
    if (ch) {
        if (pw_audio.connected) pw_apply_status_fields();
        else {
            audio_format_fields(0, NULL, 0);
            fields.mic[0] = '\0';
        }
    }
    if (!pw_persistent && pw_audio.connected) audio_disconnect(&pw_audio);
    return ch;
}

#else
int base_audio_get(int *pct, int *muted)
{
    (void)pct;
    (void)muted;
    return -1;
}

int base_audio_set(int pct, int unmute)
{
    (void)pct;
    (void)unmute;
    return -1;
}

int base_audio_sinks(struct base_audio_sink *out, int max)
{
    (void)out;
    (void)max;
    return -1;
}

int base_audio_set_default(const char *name)
{
    (void)name;
    return -1;
}

void base_audio_feedback(void)
{
}

int base_audio_fd(void)
{
    return -1;
}

int base_audio_poll_step(void)
{
    return 0;
}

void base_audio_set_persistent(int on)
{
    (void)on;
}
#endif

int base_audio_key(int action_key, char *toast, size_t size)
{
    int is_mic = action_key == K_MIC_MUTE;
#ifdef CONFIG_PIPEWIRE
    if (action_key != K_VOL_UP && action_key != K_VOL_DOWN &&
        action_key != K_VOL_MUTE && action_key != K_MIC_MUTE)
        return -1;
    int oneshot = 0;
    if (pw_ensure_conn(&oneshot) < 0) return -1;
    const struct audio_node *n = pw_default_node(is_mic ? AUDIO_NODE_SOURCE : AUDIO_NODE_SINK);
    if (!n) {
        audio_format_fields(is_mic, NULL, 0);
        pw_maybe_drop(oneshot);
        return -1;
    }
    int rc, feedback;
    if (action_key == K_VOL_UP || action_key == K_VOL_DOWN) {
        int up = action_key == K_VOL_UP;
        if (up && audio_node_is_muted(&pw_audio, n)) (void)audio_set_prop(&pw_audio, n->id, 1, 0);
        int next = base_clamp(audio_node_volume_pct(&pw_audio, n) + (up ? 5 : -5), 0, 100);
        rc = audio_set_prop(&pw_audio, n->id, 0, next);
        feedback = 1;
    } else {
        int unmute = audio_node_is_muted(&pw_audio, n);
        rc = audio_set_prop(&pw_audio, n->id, 1, !unmute);
        feedback = unmute && !is_mic; /* the mute key sounds only when it unmutes the output */
    }
    if (rc == 0 && feedback) pw_feedback(n->name);
    pw_apply_status_fields();
    if (is_mic && !want_fields)
        audio_format_fields(1, &(int){ audio_node_volume_pct(&pw_audio, n) }, audio_node_is_muted(&pw_audio, n));
    audio_dirty = 1;
    last_audio_poll = uptime();
    pw_maybe_drop(oneshot);
#else
    if (access("/run/user/0/pipewire-0", F_OK) != 0) return -1;
    char *node = (char *)wp_nodes[is_mic];
    char *argv[] = { "wpctl", "set-mute", node, "toggle", NULL, NULL, NULL };
    switch (action_key) {
    case K_VOL_UP:
        (void)wpctl_run((char *const[]){ "wpctl", "set-mute", node, "0", NULL }, NULL, 0);
        argv[1] = "set-volume"; argv[2] = "-l"; argv[3] = "1.0"; argv[4] = node; argv[5] = "5%+";
        break;
    case K_VOL_DOWN:
        argv[1] = "set-volume"; argv[3] = "5%-";
        break;
    case K_VOL_MUTE:
    case K_MIC_MUTE:
        break;
    default:
        return -1;
    }
    int rc = wpctl_run(argv, NULL, 0);
    char line[64];
    double v;
    if (wpctl_run((char *const[]){ "wpctl", "get-volume", node, NULL }, line, sizeof line) == 0 &&
        sscanf(line, "Volume: %lf", &v) == 1)
        audio_format_fields(is_mic, &(int){ (int)(v * 100.0 + 0.5) }, strstr(line, "[MUTED]") != NULL);
    else
        audio_format_fields(is_mic, NULL, 0);
#endif
    if (toast && size)
        snprintf(toast, size, " [%s] ", is_mic && fields.mic[0] ? fields.mic : cached_audio);
    return rc < 0 ? -1 : 0;
}

/* The local time, in the time zone of /etc/localtime as it is now: tzset
 * reads it again when /etc/localtime changes (settings or automatic time zone),
 * checked at most every 2 s rather than on every frame. */
static struct tm *local_now(struct tm *buf)
{
    static int tz_init;
    static double tz_checked = -10.0;
    static struct stat tz_st;
    double now = uptime();
    if (!tz_init || now - tz_checked >= 2.0) {
        tz_checked = now;
        struct stat st;
        if (stat("/etc/localtime", &st) == 0) {
            if (!tz_init || st.st_dev != tz_st.st_dev || st.st_ino != tz_st.st_ino ||
                st.st_mtim.tv_sec != tz_st.st_mtim.tv_sec || st.st_mtim.tv_nsec != tz_st.st_mtim.tv_nsec) {
                tz_st = st;
                tz_init = 1;
                tzset();
            }
        } else if (!tz_init) {
            tz_init = 1;
            tzset();
        }
    }
    time_t t = time(NULL);
    return localtime_r(&t, buf);
}

#ifndef STATUS_UPDATE_STATE /* a test names a fixture */
#define STATUS_UPDATE_STATE UPDATE_STATE_FILE
#endif

/* The update's top bar block, read from its state file at each look. */
static void update_badge(char *top, size_t tsize, char *detail, size_t dsize)
{
    struct update_state us;
    (void)base_update_state(STATUS_UPDATE_STATE, &us);
    base_update_badge(&us, top, tsize, detail, dsize);
}

void base_status(const char *ime_tag, char *out, size_t size)
{
    poll_status();
    struct tm tm_buf, *tm = local_now(&tm_buf);
    char clk[32] = "--:--", bt_part[80] = "", top[24], detail[48], update_part[80] = "";
    if (tm) strftime(clk, sizeof clk, "%Y-%m-%d %H:%M", tm);
    if (cached_bt[0]) snprintf(bt_part, sizeof bt_part, "  |  %s", cached_bt);
    update_badge(top, sizeof top, detail, sizeof detail);
    if (top[0]) snprintf(update_part, sizeof update_part, "%s: %s  |  ", top, detail);
    if (ime_tag && ime_tag[0]) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(out, size, "%s%s: [%s]  |  %s%s  |  %s  |  %s  |  %s",
                 update_part, _("IME"), ime_tag, cached_audio, bt_part, cached_network, cached_bat, clk);
    } else {
        snprintf(out, size, "%s%s%s  |  %s  |  %s  |  %s",
                 update_part, cached_audio, bt_part, cached_network, cached_bat, clk);
    }
}

int base_status_fields(struct status_fields *out)
{
    static uint64_t shown;
    if (!want_fields) {
        want_fields = 1;
        last_poll = -10.0; /* read the microphone, memory and CPU now */
        audio_dirty = 1;
    }
    poll_status();
    struct tm tm_buf, *tm = local_now(&tm_buf);
    if (tm) {
        strftime(fields.time, sizeof fields.time, "%H:%M", tm);
        strftime(fields.date, sizeof fields.date, "%a %Y-%m-%d", tm);
    }
    *out = fields;
    struct periph_status ps = {0};
    base_periph_status(NULL, NULL, &ps);
    base_copy_z(out->periph, sizeof out->periph, ps.active == 1 ? ps.label : "");
    base_copy_z(out->periph_detail, sizeof out->periph_detail, ps.active == 1 ? ps.detail : "");
    update_badge(out->update, sizeof out->update, out->update_detail, sizeof out->update_detail);
    /* Event-driven fields include peripheral sharing and the update; the
     * clock, memory, CPU and temperature are left to the reader's own clock. */
    uint64_t sig = base_fnv1a(14695981039346656037ULL, out, offsetof(struct status_fields, memory));
    if (sig == shown) return 0;
    shown = sig;
    return 1;
}

#if defined(CONFIG_NETWORKMANAGER) || defined(CONFIG_GIO)
static GPollFD status_gfds[64];
static gint status_gmax;
static int status_ngfds, status_gctx_held;
#endif
#ifdef CONFIG_PIPEWIRE
static int status_audio_idx = -1;
#endif
static int status_run_fd = -1, status_run_idx = -1;

/* The status's event sources in a caller's poll, as bar.c's loop and the
 * direct screens' (screen_bar_poll_prepare) wait: GLib's main context
 * (D-Bus tray/notifications, NetworkManager, BlueZ, power uevents), PipeWire,
 * and the runtime peripheral sharing status and update state. */
int base_status_poll_prepare(struct pollfd *fds, int max, int *timeout_ms)
{
    int n = 0;
    *timeout_ms = -1;
    if (status_run_fd == -1 && max > 0) {
        char dir[sizeof LOCACHY_PERIPH_STATE];
        struct stat st;
        const struct base_watch_spec watch = { dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_ONLYDIR };
        /* Process 1 creates this directory before starting the session. */
        status_run_fd = -2;
        if (base_path_parent(LOCACHY_PERIPH_STATE, dir, sizeof dir) == 0 && stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
            int fd = base_inotify_open(&watch, 1, NULL);
            if (fd >= 0) status_run_fd = fd;
            else fprintf(stderr, "locachy status: cannot watch %s (%s); sharing and the update state are checked "
                         "on regular bar refreshes\n", dir, strerror(errno));
        }
    }
    int run_ready = status_run_fd >= 0 && max > 0;
#if defined(CONFIG_NETWORKMANAGER) || defined(CONFIG_GIO)
    if (!status_gctx_held) status_gctx_held = g_main_context_acquire(NULL);
    g_main_context_prepare(NULL, &status_gmax);
    status_ngfds = g_main_context_query(NULL, status_gmax, timeout_ms, status_gfds, (int)G_N_ELEMENTS(status_gfds));
    status_ngfds = base_clamp(status_ngfds, 0, base_clamp(max - run_ready, 0, (int)G_N_ELEMENTS(status_gfds)));
    for (; n < status_ngfds; n++) fds[n] = (struct pollfd){ .fd = status_gfds[n].fd, .events = (short)status_gfds[n].events };
#endif
#ifdef CONFIG_PIPEWIRE
    int afd = base_audio_fd();
    status_audio_idx = afd >= 0 && n < max - run_ready ? n : -1;
    if (status_audio_idx >= 0) fds[n++] = (struct pollfd){ .fd = afd, .events = POLLIN };
#endif
    status_run_idx = run_ready ? n : -1;
    if (run_ready) fds[n++] = (struct pollfd){ .fd = status_run_fd, .events = POLLIN };
    return n;
}

/* After the poll (polled: its result): always dispatch ready GLib sources;
 * return 1 when status fields changed (checked when check_status is set). */
int base_status_poll_dispatch(const struct pollfd *fds, int n, int polled, int check_status)
{
    int changed = 0;
#if defined(CONFIG_NETWORKMANAGER) || defined(CONFIG_GIO)
    int ng = status_ngfds < n ? status_ngfds : n;
    for (int i = 0; i < ng; i++) status_gfds[i].revents = polled > 0 ? (gushort)fds[i].revents : 0;
    struct status_fields now;
    if (g_main_context_check(NULL, status_gmax, status_gfds, ng)) {
        g_main_context_dispatch(NULL);
        changed = check_status && base_status_fields(&now);
    }
#endif
#ifdef CONFIG_PIPEWIRE
    if (polled > 0 && status_audio_idx >= 0 && status_audio_idx < n &&
        (fds[status_audio_idx].revents & (POLLIN | POLLERR | POLLHUP)) && base_audio_poll_step())
        changed = 1;
#endif
    if (polled > 0 && status_run_idx >= 0 && status_run_idx < n) {
        short events = fds[status_run_idx].revents;
        if (events & (POLLERR | POLLHUP | POLLNVAL)) {
            close(status_run_fd);
            status_run_fd = -1;
            changed = 1;
        } else if (events & POLLIN) {
            const char *names[] = { strrchr(LOCACHY_PERIPH_STATE, '/') + 1, strrchr(UPDATE_STATE_FILE, '/') + 1 };
            changed |= base_inotify_names_changed(status_run_fd, names, sizeof names / sizeof *names);
        }
    }
    (void)check_status;
    return changed;
}
