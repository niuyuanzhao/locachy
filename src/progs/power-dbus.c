/* The host login1 power interface; process 1 owns the actual transitions. */
#include "base.h"
#include "file-io.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define BUS "org.freedesktop.login1"
#define PATH "/org/freedesktop/login1"
#define MANAGER BUS ".Manager"
#define ROOT_CHECK_INHIBITORS G_GUINT64_CONSTANT(1) /* SD_LOGIND_ROOT_CHECK_INHIBITORS */
#define METHOD(name, type) "<method name='" name "'><arg type='" type "' direction='in'/></method>"
#define QUERY(name) "<method name='Can" name "'><arg type='s' direction='out'/></method>"
static const char xml[] = "<node><interface name='" MANAGER "'>"
    METHOD("Suspend", "b") METHOD("SuspendWithFlags", "t") QUERY("Suspend")
    METHOD("PowerOff", "b") METHOD("PowerOffWithFlags", "t") QUERY("PowerOff")
    METHOD("Reboot", "b") METHOD("RebootWithFlags", "t") QUERY("Reboot")
    "<method name='Inhibit'><arg type='s'/><arg type='s'/><arg type='s'/><arg type='s'/>"
    "<arg type='h' direction='out'/></method>"
    "<method name='ListInhibitors'><arg type='a(ssssuu)' direction='out'/></method>"
    "<signal name='PrepareForSleep'><arg type='b'/></signal>"
    "<property name='PreparingForSleep' type='b' access='read'/></interface></node>";

static GDBusConnection *bus;
static GDBusNodeInfo *info;
static const char *test_bus, *power_socket = LOCACHY_POWER_SOCK, *proc_root = "/proc";
static guint32 primary_uid = 1000;
static int subscriber = -1;
static gboolean preparing;
static guint retry, backoff = 125;

enum { SLEEP = 1, SHUTDOWN = 2 };
static struct inhibitor {
    char *what, *who, *why;
    guint32 uid, pid;
    unsigned targets;
    gboolean block;
} inhibitors[32];

static gboolean pidfd_alive(int fd)
{
    struct pollfd peer = { .fd = fd, .events = POLLIN };
    int state;
    do { state = poll(&peer, 1, 0); } while (state < 0 && errno == EINTR);
    return state == 0;
}

static gboolean host_caller(GDBusConnection *conn, const char *sender, guint32 *uid, guint32 *pid)
{
    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync(conn, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetConnectionCredentials",
        g_variant_new("(s)", sender), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 1000,
        NULL, &fds, NULL, NULL);
    if (!reply) return FALSE;
    g_autoptr(GVariant) creds = g_variant_get_child_value(reply, 0);
    if (!g_variant_lookup(creds, "UnixUserID", "u", uid) ||
        !g_variant_lookup(creds, "ProcessID", "u", pid) || !*pid) return FALSE;
    /* Both fixture roles use real bus credentials except for the UID. */
    if (test_bus) {
        if (!g_strcmp0(sender, g_getenv("LOCACHY_POWER_TEST_ROOT_SENDER"))) *uid = 0;
        else if (!g_strcmp0(sender, g_getenv("LOCACHY_POWER_TEST_OPERATOR_SENDER"))) *uid = primary_uid;
    }
    if (!*uid) return TRUE;
    if (*uid != primary_uid) return FALSE;

    /* A modern bus supplies a pidfd pinned to the original sending process;
     * fail closed outside the private test bus when ProcessFD is absent. */
    int fd = -1;
    gint index;
    if (g_variant_lookup(creds, "ProcessFD", "h", &index)) {
        fd = fds ? g_unix_fd_list_get(fds, index, NULL) : -1;
        if (fd < 0) return FALSE;
    } else if (!test_bus) {
        return FALSE;
    }
    gboolean allowed = fd < 0 || pidfd_alive(fd);
    g_autofree char *file = g_strdup_printf("%s/%u/cgroup", proc_root, *pid);
    g_autofree char *text = NULL;
    allowed = allowed && g_file_get_contents(file, &text, NULL, NULL) && *text;
    for (char *row = text, *next; allowed && *row; row = next) {
        next = strchr(row, '\n');
        if (!next) { allowed = FALSE; break; }
        *next++ = '\0';
        const char *path = strchr(row, ':');
        if (!path || !(path = strchr(path + 1, ':')) || path[1] != '/') { allowed = FALSE; break; }
        const char *cg = path + 1;
        allowed = base_cgroup_peer_kind(cg) == BASE_PEER_HOST &&
                  !strstr(cg, "/app_") && !strstr(cg, "locachy-compute");
        for (; allowed && cg; cg = strchr(cg + 1, '/'))
            allowed = !base_path_has_prefix(cg, "/svc-tailnet_ssh") &&
                      !base_path_has_prefix(cg, "/locachy-tailnet-ssh");
    }
    allowed = allowed && (fd < 0 || pidfd_alive(fd));
    base_close(fd);
    return allowed;
}

static gboolean release_inhibitor(gint fd, GIOCondition condition, gpointer data)
{
    (void)condition;
    struct inhibitor *in = data;
    close(fd);
    g_free(in->what); g_free(in->who); g_free(in->why);
    *in = (struct inhibitor){0};
    return G_SOURCE_REMOVE;
}

static void on_method(GDBusConnection *conn, const char *sender, const char *path, const char *iface,
                      const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer data)
{
    (void)path; (void)iface; (void)data;
    guint32 uid, pid;
    if (!host_caller(conn, sender, &uid, &pid)) {
        g_dbus_method_invocation_return_error_literal(inv, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED,
            "Only root and the local host operator may use power management");
        return;
    }
    if (!strcmp(method, "Inhibit")) {
        /* Delay locks are listed; the process 1 protocol has no delay handshake. */
        const char *what, *who, *why, *mode;
        g_variant_get(params, "(&s&s&s&s)", &what, &who, &why, &mode);
        unsigned targets = !strcmp(what, "sleep") ? SLEEP : !strcmp(what, "shutdown") ? SHUTDOWN :
            (!strcmp(what, "sleep:shutdown") || !strcmp(what, "shutdown:sleep")) ? SLEEP | SHUTDOWN : 0;
        gboolean block = !strcmp(mode, "block");
        if (!targets || (!block && strcmp(mode, "delay")) || strlen(who) > 256 || strlen(why) > 256) {
            g_dbus_method_invocation_return_error_literal(inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                "Expected sleep and/or shutdown, block or delay mode, and bounded who/why strings");
            return;
        }
        unsigned uid_slots = 0, pid_blocks = 0;
        struct inhibitor *in = NULL;
        for (struct inhibitor *cur = inhibitors; cur < inhibitors + G_N_ELEMENTS(inhibitors); ++cur) {
            if (!cur->targets) {
                if (!in) in = cur;
                continue;
            }
            if (cur->uid == uid) ++uid_slots;
            if (cur->pid == pid && cur->block) ++pid_blocks;
        }
        if (!in || (uid != 0 && uid_slots >= 4) || (uid != 0 && block && pid_blocks >= 1)) {
            g_dbus_method_invocation_return_error_literal(inv, G_DBUS_ERROR, G_DBUS_ERROR_LIMITS_EXCEEDED,
                "Too many power inhibitors");
            return;
        }
        int pipefd[2];
        if (pipe2(pipefd, O_CLOEXEC) < 0) {
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
                "Cannot create inhibitor pipe: %s", g_strerror(errno));
            return;
        }
        g_autoptr(GUnixFDList) fds = g_unix_fd_list_new();
        g_autoptr(GError) err = NULL;
        int index = g_unix_fd_list_append(fds, pipefd[0], &err);
        close(pipefd[0]);
        if (index < 0) { close(pipefd[1]); g_dbus_method_invocation_return_gerror(inv, err); return; }
        *in = (struct inhibitor){g_strdup(what), g_strdup(who), g_strdup(why), uid, pid, targets, block};
        /* The returned descriptor can be passed on; only its final close releases the lock. */
        g_unix_fd_add_full(G_PRIORITY_HIGH, pipefd[1], G_IO_ERR | G_IO_HUP, release_inhibitor, in, NULL);
        g_dbus_method_invocation_return_value_with_unix_fd_list(inv, g_variant_new("(h)", index), fds);
        return;
    }
    if (!strcmp(method, "ListInhibitors")) {
        GVariantBuilder list;
        g_variant_builder_init(&list, G_VARIANT_TYPE("a(ssssuu)"));
        for (const struct inhibitor *in = inhibitors; in < inhibitors + G_N_ELEMENTS(inhibitors); ++in)
            if (in->targets) g_variant_builder_add(&list, "(ssssuu)", in->what, in->who, in->why,
                in->block ? "block" : "delay", in->uid, in->pid);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(a(ssssuu))", &list));
        return;
    }

    /* A block lock holds for root too, as login1's does (its block-weak is not offered here), so its
     * root-check-inhibitors flag changes nothing. No caller may bypass one or select an alternate transition. */
    if (g_str_has_suffix(method, "WithFlags")) {
        guint64 flags;
        g_variant_get(params, "(t)", &flags);
        if (flags & ~ROOT_CHECK_INHIBITORS) {
            g_dbus_method_invocation_return_error_literal(inv, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED,
                "Unsupported power operation flags");
            return;
        }
    }
    gboolean query = g_str_has_prefix(method, "Can");
    const char *action = query ? method + 3 : method;
    gboolean sleep = g_str_has_prefix(action, "Suspend");
    for (const struct inhibitor *in = inhibitors; in < inhibitors + G_N_ELEMENTS(inhibitors); ++in) {
        if (!in->block || !(in->targets & (sleep ? SLEEP : SHUTDOWN))) continue;
        if (query) g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", "no"));
        else {
            g_autofree char *reason = g_strdup_printf("Blocked by %s: %s", in->who, in->why);
            if (!test_bus) say("power-dbus: %s refused by an inhibitor", action);
            g_dbus_method_invocation_return_dbus_error(inv, BUS ".BlockedByInhibitorLock", reason);
        }
        return;
    }
    const char *request = query ? "status" : sleep ? "sleep" :
        g_str_has_prefix(action, "PowerOff") ? "poweroff" : "reboot";
    char reply[256];
    int n = base_unix_exchange(power_socket, request, strlen(request), reply, sizeof reply, 2000);
    int locked, jobs, inhibited, can_sleep, len = 0;
    if (query && n > 0 && sscanf(reply, "ok locked=%d jobs=%d sleep_inhibited=%d can_sleep=%d%n",
                                 &locked, &jobs, &inhibited, &can_sleep, &len) == 4 && len == n) {
        gboolean allowed = !locked && (sleep ? !inhibited && can_sleep == 1 : !jobs);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", allowed ? "yes" : "no"));
    } else if (!query && (n == 2 || n > 3) && !memchr(reply, 0, (size_t)n) &&
               (!strcmp(reply, "ok") || g_str_has_prefix(reply, "ok "))) {
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        const char *reason = n < 0 ? g_strerror(errno) : n > 6 && g_str_has_prefix(reply, "error ") ?
            reply + 6 : "Invalid reply from process 1";
        g_autofree char *valid = g_utf8_make_valid(reason, -1);
        if (!query && !test_bus) say("power-dbus: %s refused: %s", action, valid);
        g_dbus_method_invocation_return_error_literal(inv, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, valid);
    }
}

static GVariant *on_get(GDBusConnection *conn, const char *sender, const char *path, const char *iface,
                        const char *prop, GError **err, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)prop; (void)err; (void)data;
    return g_variant_new_boolean(preparing);
}

static gboolean reconnect(gpointer data);
static void schedule_retry(void)
{
    if (retry) return;
    retry = g_timeout_add(backoff, reconnect, NULL);
    backoff = MIN(backoff * 2, 2000u);
}

static gboolean on_sleep_event(gint fd, GIOCondition condition, gpointer data)
{
    (void)condition; (void)data;
    char packet[16];
    ssize_t n = base_packet_recv(fd, packet, sizeof packet, NULL, 0, NULL, MSG_DONTWAIT);
    if (n == 15 && !memcmp(packet, "prepare-sleep ", 14) && (packet[14] == '0' || packet[14] == '1')) {
        preparing = packet[14] == '1';
        if (bus && !g_dbus_connection_is_closed(bus)) {
            g_dbus_connection_emit_signal(bus, NULL, PATH, MANAGER, "PrepareForSleep",
                                          g_variant_new("(b)", preparing), NULL);
            GVariantBuilder changed;
            g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&changed, "{sv}", "PreparingForSleep", g_variant_new_boolean(preparing));
            g_dbus_connection_emit_signal(bus, NULL, PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                          g_variant_new("(sa{sv}as)", MANAGER, &changed, NULL), NULL);
        }
        return G_SOURCE_CONTINUE;
    }
    if (n < 0 && errno == EAGAIN && !(condition & (G_IO_ERR | G_IO_HUP))) return G_SOURCE_CONTINUE;
    if (n != 0) g_printerr("power-dbus: sleep subscription: %s\n", n < 0 ? g_strerror(errno) : "invalid event");
    close(fd);
    subscriber = -1;
    schedule_retry();
    return G_SOURCE_REMOVE;
}

static void on_bus_closed(GDBusConnection *conn, gboolean vanished, GError *error, gpointer data)
{
    (void)vanished; (void)error; (void)data;
    if (conn != bus) return;
    g_clear_object(&bus);
    schedule_retry();
}

static gboolean reconnect(gpointer data)
{
    (void)data;
    retry = 0;
    if (subscriber < 0) {
        const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 250 };
        int fd = base_unix_connect(power_socket, SOCK_SEQPACKET | SOCK_NONBLOCK, &deadline);
        if (fd >= 0) {
            char reply[2];
            if (base_packet_exchange(fd, "subscribe", 9, -1, reply, sizeof reply, NULL,
                                     &deadline, BP_STRICT_CMSG) == 2 && !memcmp(reply, "ok", 2)) {
                subscriber = fd;
                g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_sleep_event, NULL);
            } else {
                if (backoff < 2000) g_printerr("power-dbus: process 1 did not acknowledge sleep subscription\n");
                close(fd);
            }
        } else if (backoff < 2000) {
            g_printerr("power-dbus: cannot connect to %s: %s\n", power_socket, g_strerror(errno));
        }
    }
    if (!bus) {
        static const GDBusInterfaceVTable vt = { on_method, on_get, NULL, {0} };
        g_autoptr(GError) err = NULL;
        g_autofree char *system = test_bus ? NULL : g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
        const char *address = test_bus ? test_bus : system;
        g_autoptr(GDBusConnection) conn = address ? g_dbus_connection_new_for_address_sync(address,
            G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
            NULL, NULL, &err) : NULL;
        if (conn) {
            g_dbus_connection_set_exit_on_close(conn, FALSE);
            g_signal_connect(conn, "closed", G_CALLBACK(on_bus_closed), NULL);
            if (g_dbus_connection_register_object(conn, PATH, info->interfaces[0], &vt, NULL, NULL, &err)) {
                g_autoptr(GVariant) result = g_dbus_connection_call_sync(conn, "org.freedesktop.DBus",
                    "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", BUS, 4u),
                    G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &err);
                guint32 acquired = 0;
                if (result) g_variant_get(result, "(u)", &acquired);
                if (acquired == 1) bus = g_steal_pointer(&conn);
                else if (result) g_set_error_literal(&err, G_IO_ERROR, G_IO_ERROR_EXISTS, BUS " is already owned");
            }
        }
        if (!bus && backoff < 2000) g_printerr("power-dbus: system bus: %s\n", err ? err->message : "cannot connect");
    }
    if (!bus || subscriber < 0) schedule_retry();
    else backoff = 125;
    return G_SOURCE_REMOVE;
}

int main(void)
{
    test_bus = g_getenv("LOCACHY_POWER_TEST_BUS");
    if (test_bus && !*test_bus) test_bus = NULL;
    const char *socket_path = test_bus ? g_getenv("LOCACHY_POWER_SOCK_PATH") : NULL;
    if (socket_path && *socket_path) power_socket = socket_path;
    const char *test_proc = test_bus ? g_getenv("LOCACHY_POWER_TEST_PROC_ROOT") : NULL;
    if (test_proc && *test_proc) proc_root = test_proc;
    const char *uid = test_bus ? g_getenv("LOCACHY_POWER_TEST_UID") : NULL;
    guint64 value = primary_uid;
    g_autoptr(GError) err = NULL;
    if (uid && !g_ascii_string_to_unsigned(uid, 10, 0, G_MAXUINT32, &value, &err)) {
        g_printerr("power-dbus: LOCACHY_POWER_TEST_UID: %s\n", err->message);
        return 1;
    }
    if (uid) primary_uid = (guint32)value;
    info = g_dbus_node_info_new_for_xml(xml, &err);
    if (!info) { g_printerr("power-dbus: %s\n", err->message); return 1; }
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    reconnect(NULL);
    g_main_loop_run(loop);
    return 0;
}
