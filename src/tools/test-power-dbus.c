/* Exercise login1 on a private test bus with a mock PID 1 SEQPACKET server. */
#include "base.h"
#include "sandbox.h"

#include <fcntl.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define BUS "org.freedesktop.login1"
#define PATH "/org/freedesktop/login1"
#define MANAGER BUS ".Manager"
#define BLOCKED BUS ".BlockedByInhibitorLock"

enum { LOCKED = 1, JOBS = 2, INHIBITED = 4, NO_SLEEP = 8 };
enum { STATUS, SLEEP, POWEROFF, REBOOT };
static const char *const requests[] = { "status", "sleep", "poweroff", "reboot" };
static gint status, received, reject, subscriber = -1, done;
static GDBusConnection *client, *root_client;
static const char *const methods[] = { "Suspend", "PowerOff", "Reboot" };

static void stop_with_parent(gpointer data)
{
    const struct base_child_sandbox setup = { .flags = BASE_SANDBOX_PDEATHSIG };
    if (base_child_apply_sandbox(&setup, GPOINTER_TO_INT(data)) < 0) _exit(127);
}

static gpointer mock_pid1(gpointer data)
{
    struct pollfd pfd = { .fd = GPOINTER_TO_INT(data), .events = POLLIN };
    while (!g_atomic_int_get(&done)) {
        if (poll(&pfd, 1, 50) <= 0) continue;
        int fd = accept4(pfd.fd, NULL, NULL, SOCK_CLOEXEC);
        g_assert_cmpint(fd, >=, 0);
        char request[32], reply[96];
        ssize_t n = base_packet_recv(fd, request, sizeof request - 1, NULL, 0, NULL, 0);
        g_assert_cmpint(n, >, 0);
        request[n] = '\0';
        if (!strcmp(request, "subscribe")) {
            g_assert_cmpint(g_atomic_int_get(&subscriber), ==, -1);
            g_assert_cmpint(base_packet_send(fd, "ok", 2, NULL, 0, 0), ==, 0);
            g_atomic_int_set(&subscriber, fd);
            continue;
        }
        guint command = 0;
        while (command < G_N_ELEMENTS(requests) && strcmp(requests[command], request)) ++command;
        g_assert_cmpuint(command, <, G_N_ELEMENTS(requests));
        g_atomic_int_set(&received, (gint)command);
        const char *response = "ok";
        if (command == STATUS) {
            gint flags = g_atomic_int_get(&status);
            g_snprintf(reply, sizeof reply, "ok locked=%d jobs=%d sleep_inhibited=%d can_sleep=%d",
                       !!(flags & LOCKED), !!(flags & JOBS), !!(flags & INHIBITED), !(flags & NO_SLEEP));
            response = reply;
        } else if (g_atomic_int_get(&reject)) {
            response = command == SLEEP ? "error inhibited" : "error system job running";
        }
        g_assert_cmpint(base_packet_send(fd, response, strlen(response), NULL, 0, 0), ==, 0);
        close(fd);
    }
    int fd = g_atomic_int_get(&subscriber);
    if (fd >= 0) close(fd);
    return NULL;
}

static GVariant *call(GDBusConnection *conn, const char *iface, const char *method, GVariant *args,
                      const GVariantType *type, GError **err)
{
    return g_dbus_connection_call_sync(conn, BUS, PATH, iface, method, args, type,
                                       G_DBUS_CALL_FLAGS_NONE, 4000, NULL, err);
}

static void can(GDBusConnection *conn, const char *method, const char *expect)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GVariant) result = call(conn, MANAGER, method, NULL, G_VARIANT_TYPE("(s)"), &err);
    g_assert_no_error(err);
    const char *text;
    g_variant_get(result, "(&s)", &text);
    g_assert_cmpstr(text, ==, expect);
}

static void action(GDBusConnection *conn, const char *method, GVariant *args, int request,
                   const char *error_name, const char *reason)
{
    g_atomic_int_set(&received, -1);
    g_autoptr(GError) err = NULL;
    g_autoptr(GVariant) result = call(conn, MANAGER, method, args, G_VARIANT_TYPE_UNIT, &err);
    if (error_name) {
        g_assert_nonnull(err);
        g_autofree char *remote = g_dbus_error_get_remote_error(err);
        g_assert_cmpstr(remote, ==, error_name);
        g_dbus_error_strip_remote_error(err);
        g_assert_cmpstr(err->message, ==, reason);
    } else {
        g_assert_no_error(err);
        g_assert_nonnull(result);
    }
    g_assert_cmpint(g_atomic_int_get(&received), ==, request);
}

static void sleep_signal(GDBusConnection *conn, const char *sender, const char *path, const char *iface,
                         const char *signal, GVariant *params, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)signal;
    gboolean start;
    g_variant_get(params, "(b)", &start);
    GArray *events = data;
    g_array_append_val(events, start);
}

static void test_events(void)
{
    g_autoptr(GArray) events = g_array_new(FALSE, FALSE, sizeof(gboolean));
    guint subscription = g_dbus_connection_signal_subscribe(client, BUS, MANAGER, "PrepareForSleep", PATH,
        NULL, G_DBUS_SIGNAL_FLAGS_NONE, sleep_signal, events, NULL);
    /* A call on this connection fences AddMatch; accepting the request alone must not emit. */
    action(client, "Suspend", g_variant_new("(b)", TRUE), SLEEP, NULL, NULL);
    can(client, "CanSuspend", "yes");
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_cmpuint(events->len, ==, 0);
    for (guint i = 0; i < 2; ++i) {
        const char *message = i ? "prepare-sleep 0" : "prepare-sleep 1";
        g_assert_cmpint(base_packet_send(g_atomic_int_get(&subscriber), message, strlen(message),
                                       NULL, 0, 0), ==, 0);
        gint64 deadline = g_get_monotonic_time() + 4 * G_TIME_SPAN_SECOND;
        while (events->len <= i && g_get_monotonic_time() < deadline) {
            while (g_main_context_iteration(NULL, FALSE)) {}
            g_usleep(10000);
        }
        g_assert_cmpuint(events->len, ==, i + 1);
        g_assert_cmpint(g_array_index(events, gboolean, i), ==, !i);
        g_autoptr(GError) err = NULL;
        g_autoptr(GVariant) p = call(client, "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", MANAGER, "PreparingForSleep"), G_VARIANT_TYPE("(v)"), &err);
        g_assert_no_error(err);
        g_autoptr(GVariant) value = NULL;
        g_variant_get(p, "(v)", &value);
        g_assert_cmpint(g_variant_get_boolean(value), ==, !i);
    }
    g_dbus_connection_signal_unsubscribe(client, subscription);
    g_print("PASS PrepareForSleep and PreparingForSleep follow process 1 notifications\n");
}

static int inhibit(GDBusConnection *conn, const char *what, const char *who, const char *why,
                   const char *mode, const char *error_name)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GVariant) result = g_dbus_connection_call_with_unix_fd_list_sync(conn, BUS, PATH, MANAGER,
        "Inhibit", g_variant_new("(ssss)", what, who, why, mode), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 4000, NULL, &fds, NULL, &err);
    if (error_name) {
        g_assert_null(result);
        g_assert_nonnull(err);
        g_autofree char *remote = g_dbus_error_get_remote_error(err);
        g_assert_cmpstr(remote, ==, error_name);
        return -1;
    }
    g_assert_no_error(err);
    gint index;
    g_variant_get(result, "(h)", &index);
    int fd = g_unix_fd_list_get(fds, index, &err);
    g_assert_no_error(err);
    return fd; /* Only the duplicate from get() outlives the fd list. */
}

static GVariant *list_inhibitors(void)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GVariant) listed = call(client, MANAGER, "ListInhibitors", NULL,
                                     G_VARIANT_TYPE("(a(ssssuu))"), &err);
    g_assert_no_error(err);
    return g_variant_get_child_value(listed, 0);
}

static void wait_for_inhibitor_release(void)
{
    gint64 deadline = g_get_monotonic_time() + 4 * G_TIME_SPAN_SECOND;
    for (;;) {
        g_autoptr(GVariant) entries = list_inhibitors();
        if (g_variant_n_children(entries) == 0) return;
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(10000);
    }
}

static void test_inhibitor(void)
{
    int fd = inhibit(client, "sleep", "Steam", "Playing", "block", NULL);
    struct stat st;
    g_assert_cmpint(fstat(fd, &st), ==, 0);
    g_assert_true(S_ISFIFO(st.st_mode));
    g_assert_cmpint(fcntl(fd, F_GETFL) & O_ACCMODE, ==, O_RDONLY);
    g_autoptr(GVariant) entries = list_inhibitors();
    g_assert_cmpuint(g_variant_n_children(entries), ==, 1);
    g_autoptr(GVariant) entry = g_variant_get_child_value(entries, 0);
    const char *what, *who, *why, *mode;
    guint32 uid, pid;
    g_variant_get(entry, "(&s&s&s&suu)", &what, &who, &why, &mode, &uid, &pid);
    g_assert_cmpstr(what, ==, "sleep");
    g_assert_cmpstr(who, ==, "Steam");
    g_assert_cmpstr(why, ==, "Playing");
    g_assert_cmpstr(mode, ==, "block");
    g_assert_cmpuint(uid, ==, 1000);
    g_assert_cmpuint(pid, ==, getpid());
    int duplicate = dup(fd);
    g_assert_cmpint(duplicate, >=, 0);
    close(fd);
    can(client, "CanSuspend", "no");
    can(client, "CanPowerOff", "yes");
    action(client, "Suspend", g_variant_new("(b)", TRUE), -1, BLOCKED, "Blocked by Steam: Playing");
    close(duplicate);
    wait_for_inhibitor_release();
    action(client, "Suspend", g_variant_new("(b)", TRUE), SLEEP, NULL, NULL);

    /* Oversized who/why strings and excessive non-root inhibitor slots are refused. */
    char long_str[300];
    memset(long_str, 'A', sizeof long_str - 1);
    long_str[sizeof long_str - 1] = '\0';
    inhibit(client, "sleep", long_str, "Playing", "block", "org.freedesktop.DBus.Error.InvalidArgs");
    const char *limits = "org.freedesktop.DBus.Error.LimitsExceeded";
    int hold_fds[4];
    hold_fds[0] = inhibit(client, "sleep", "App", "Work", "block", NULL);
    inhibit(client, "shutdown", "App", "Work", "block", limits);
    for (guint i = 1; i < G_N_ELEMENTS(hold_fds); ++i)
        hold_fds[i] = inhibit(client, "sleep", "App", "Work", "delay", NULL);
    inhibit(client, "sleep", "App", "Work", "delay", limits);
    for (guint i = 0; i < G_N_ELEMENTS(hold_fds); ++i) close(hold_fds[i]);
    wait_for_inhibitor_release();
    g_print("PASS block inhibitor controls suspend until its last descriptor closes, with who/why and slot caps\n");
}

static void test_root_inhibitors(void)
{
    const char *reason = "Blocked by App: Work";
    int fd = inhibit(client, "sleep:shutdown", "App", "Work", "block", NULL);
    for (guint i = 0; i < G_N_ELEMENTS(methods); ++i) {
        g_autofree char *query = g_strconcat("Can", methods[i], NULL);
        g_autofree char *flags = g_strconcat(methods[i], "WithFlags", NULL);
        for (guint j = 0; j < 2; ++j) {
            GDBusConnection *conn = j ? root_client : client;
            can(conn, query, "no");
            action(conn, methods[i], g_variant_new("(b)", TRUE), -1, BLOCKED, reason);
            action(conn, flags, g_variant_new("(t)", (guint64)0), -1, BLOCKED, reason);
            action(conn, flags, g_variant_new("(t)", (guint64)1), -1, BLOCKED, reason);
        }
    }
    close(fd);
    wait_for_inhibitor_release();
    action(root_client, "PowerOff", g_variant_new("(b)", TRUE), POWEROFF, NULL, NULL);
    g_print("PASS a block lock holds for root as for its user, with and without login1's root check flag\n");
}

int main(int argc, char **argv)
{
    if (argc != 2) { g_printerr("usage: test-power-dbus POWER-DBUS\n"); return 2; }
    g_autoptr(GError) err = NULL;
    g_autofree char *tmp = g_dir_make_tmp("power-dbus.XXXXXX", &err);
    g_assert_no_error(err);
    g_autofree char *socket_path = g_build_filename(tmp, "power.sock", NULL);
    g_autofree char *proc_pid = g_strdup_printf("%s/%u", tmp, (unsigned)getpid());
    g_autofree char *cgroup = g_build_filename(proc_pid, "cgroup", NULL);
    g_assert_cmpint(g_mkdir(proc_pid, 0700), ==, 0);
    g_assert_true(g_file_set_contents(cgroup, "0::/local-session\n", -1, &err));
    g_assert_no_error(err);
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    g_assert_cmpuint(g_strlcpy(address.sun_path, socket_path, sizeof address.sun_path), <, sizeof address.sun_path);
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    g_assert_cmpint(listener, >=, 0);
    g_assert_cmpint(bind(listener, (struct sockaddr *)&address, sizeof address), ==, 0);
    g_assert_cmpint(listen(listener, 8), ==, 0);
    g_autoptr(GTestDBus) dbus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(dbus);
    const char *bus_address = g_test_dbus_get_bus_address(dbus);
    GDBusConnectionFlags bus_flags = G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                    G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION;
    client = g_dbus_connection_new_for_address_sync(bus_address, bus_flags, NULL, NULL, &err);
    g_assert_no_error(err);
    root_client = g_dbus_connection_new_for_address_sync(bus_address, bus_flags, NULL, NULL, &err);
    g_assert_no_error(err);
    GThread *server = g_thread_new("mock-pid1", mock_pid1, GINT_TO_POINTER(listener));
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_subprocess_launcher_set_child_setup(launcher, stop_with_parent, GINT_TO_POINTER(getpid()), NULL);
    /* Use both roles in the same run, even when the harness cannot switch UIDs. */
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_BUS", bus_address, TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_UID", "1000", TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_OPERATOR_SENDER",
                                 g_dbus_connection_get_unique_name(client), TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_ROOT_SENDER",
                                 g_dbus_connection_get_unique_name(root_client), TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_PROC_ROOT", tmp, TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_SOCK_PATH", socket_path, TRUE);
    g_autoptr(GSubprocess) bridge = g_subprocess_launcher_spawn(launcher, &err, argv[1], NULL);
    g_assert_no_error(err);
    gint64 deadline = g_get_monotonic_time() + 4 * G_TIME_SPAN_SECOND;
    for (;;) {
        g_autoptr(GVariant) ready = g_dbus_connection_call_sync(client, "org.freedesktop.DBus",
            "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", BUS),
            G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &err);
        g_assert_no_error(err);
        gboolean owned;
        g_variant_get(ready, "(b)", &owned);
        if (owned && g_atomic_int_get(&subscriber) >= 0) break;
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(10000);
    }

    can(client, "CanSuspend", "yes"); can(client, "CanPowerOff", "yes"); can(client, "CanReboot", "yes");
    g_atomic_int_set(&status, JOBS);
    can(client, "CanSuspend", "yes"); can(client, "CanPowerOff", "no"); can(client, "CanReboot", "no");
    g_atomic_int_set(&status, LOCKED);
    can(client, "CanSuspend", "no"); can(client, "CanPowerOff", "no"); can(client, "CanReboot", "no");
    g_atomic_int_set(&status, INHIBITED);
    can(client, "CanSuspend", "no");
    g_atomic_int_set(&status, NO_SLEEP);
    can(client, "CanSuspend", "no");
    g_atomic_int_set(&status, 0);
    g_print("PASS power capabilities follow current process 1 status\n");

    for (guint i = 0; i < G_N_ELEMENTS(methods); ++i) {
        g_atomic_int_set(&reject, 0);
        action(client, methods[i], g_variant_new("(b)", TRUE), SLEEP + (int)i, NULL, NULL);
        g_autofree char *flags = g_strconcat(methods[i], "WithFlags", NULL);
        action(client, flags, g_variant_new("(t)", (guint64)0), SLEEP + (int)i, NULL, NULL);
        action(client, flags, g_variant_new("(t)", (guint64)1), SLEEP + (int)i, NULL, NULL);
        action(client, flags, g_variant_new("(t)", (guint64)2), -1,
               "org.freedesktop.DBus.Error.NotSupported", "Unsupported power operation flags");
        action(root_client, flags, g_variant_new("(t)", (guint64)16), -1,
               "org.freedesktop.DBus.Error.NotSupported", "Unsupported power operation flags");
        g_atomic_int_set(&reject, 1);
        action(client, methods[i], g_variant_new("(b)", TRUE), SLEEP + (int)i,
               "org.freedesktop.DBus.Error.Failed", i ? "system job running" : "inhibited");
    }
    g_atomic_int_set(&reject, 0);
    g_print("PASS power actions forward exact requests and return real errors\n");
    test_events();
    test_inhibitor();
    test_root_inhibitors();
    const struct { const char *path; gboolean restricted; } groups[] = {
        { "/locachy/app_test", TRUE }, { "/locachy-compute/test", TRUE },
        { "/svc-tailnet_ssh", TRUE }, { "/host/svc-tailnet_ssh/child", TRUE },
        { "/locachy-tailnet-ssh/sessions", TRUE }, { "/locachy-tailnet-ssh/daemon", TRUE },
        { "/service_tailnet_ssh", FALSE }, { "/host/svc-tailnet_ssh-helper", FALSE },
        { "/locachy-tailnet-ssh-helper", FALSE }, { "/other-locachy-tailnet-ssh", FALSE },
    };
    for (guint i = 0; i < G_N_ELEMENTS(groups); ++i) {
        g_autofree char *record = g_strdup_printf("0::%s\n", groups[i].path);
        g_assert_true(g_file_set_contents(cgroup, record, -1, &err));
        g_assert_no_error(err);
        if (groups[i].restricted)
            action(client, "Reboot", g_variant_new("(b)", TRUE), -1, "org.freedesktop.DBus.Error.AccessDenied",
                   "Only root and the local host operator may use power management");
        else
            action(client, "Reboot", g_variant_new("(b)", TRUE), REBOOT, NULL, NULL);
        action(root_client, "Reboot", g_variant_new("(b)", TRUE), REBOOT, NULL, NULL);
    }
    g_print("PASS managed cgroup restrictions apply to the operator and match whole SSH components\n");

    g_subprocess_force_exit(bridge);
    g_assert_true(g_subprocess_wait(bridge, NULL, &err));
    g_assert_no_error(err);
    g_atomic_int_set(&done, 1);
    g_thread_join(server);
    close(listener);
    g_clear_object(&root_client);
    g_clear_object(&client);
    g_test_dbus_down(dbus);
    g_assert_cmpint(g_unlink(socket_path), ==, 0);
    g_assert_cmpint(g_unlink(cgroup), ==, 0);
    g_assert_cmpint(g_rmdir(proc_pid), ==, 0);
    g_assert_cmpint(g_rmdir(tmp), ==, 0);
    return 0;
}
