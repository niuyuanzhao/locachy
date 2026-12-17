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

enum { LOCKED = 1, JOBS = 2, INHIBITED = 4, NO_SLEEP = 8 };
enum { STATUS, SLEEP, POWEROFF, REBOOT };
static const char *const requests[] = { "status", "sleep", "poweroff", "reboot" };
static gint status, received, reject, subscriber = -1, done;
static GDBusConnection *client;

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

static GVariant *call(const char *iface, const char *method, GVariant *args, const GVariantType *type,
                      GError **err)
{
    return g_dbus_connection_call_sync(client, BUS, PATH, iface, method, args, type,
                                       G_DBUS_CALL_FLAGS_NONE, 4000, NULL, err);
}

static void can(const char *method, const char *expect)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GVariant) result = call(MANAGER, method, NULL, G_VARIANT_TYPE("(s)"), &err);
    g_assert_no_error(err);
    const char *text;
    g_variant_get(result, "(&s)", &text);
    g_assert_cmpstr(text, ==, expect);
}

static void action(const char *method, GVariant *args, int request, const char *error_name, const char *reason)
{
    g_atomic_int_set(&received, -1);
    g_autoptr(GError) err = NULL;
    g_autoptr(GVariant) result = call(MANAGER, method, args, G_VARIANT_TYPE_UNIT, &err);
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
    action("Suspend", g_variant_new("(b)", TRUE), SLEEP, NULL, NULL);
    can("CanSuspend", "yes");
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
        g_autoptr(GVariant) p = call("org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", MANAGER, "PreparingForSleep"), G_VARIANT_TYPE("(v)"), &err);
        g_assert_no_error(err);
        g_autoptr(GVariant) value = NULL;
        g_variant_get(p, "(v)", &value);
        g_assert_cmpint(g_variant_get_boolean(value), ==, !i);
    }
    g_dbus_connection_signal_unsubscribe(client, subscription);
    g_print("PASS PrepareForSleep and PreparingForSleep follow process 1 notifications\n");
}

static void test_inhibitor(void)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GVariant) result = g_dbus_connection_call_with_unix_fd_list_sync(client, BUS, PATH, MANAGER,
        "Inhibit", g_variant_new("(ssss)", "sleep", "Steam", "Playing", "block"), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 4000, NULL, &fds, NULL, &err);
    g_assert_no_error(err);
    gint index;
    g_variant_get(result, "(h)", &index);
    int fd = g_unix_fd_list_get(fds, index, &err);
    g_assert_no_error(err);
    g_clear_object(&fds); /* Ensure only the duplicate from get() keeps the pipe open. */
    struct stat st;
    g_assert_cmpint(fstat(fd, &st), ==, 0);
    g_assert_true(S_ISFIFO(st.st_mode));
    g_assert_cmpint(fcntl(fd, F_GETFL) & O_ACCMODE, ==, O_RDONLY);
    g_autoptr(GVariant) listed = call(MANAGER, "ListInhibitors", NULL, G_VARIANT_TYPE("(a(ssssuu))"), &err);
    g_assert_no_error(err);
    g_autoptr(GVariant) entries = g_variant_get_child_value(listed, 0);
    g_assert_cmpuint(g_variant_n_children(entries), ==, 1);
    g_autoptr(GVariant) entry = g_variant_get_child_value(entries, 0);
    const char *what, *who, *why, *mode;
    guint32 uid, pid;
    g_variant_get(entry, "(&s&s&s&suu)", &what, &who, &why, &mode, &uid, &pid);
    g_assert_cmpstr(what, ==, "sleep");
    g_assert_cmpstr(who, ==, "Steam");
    g_assert_cmpstr(why, ==, "Playing");
    g_assert_cmpstr(mode, ==, "block");
    g_assert_cmpuint(uid, ==, getuid());
    g_assert_cmpuint(pid, ==, getpid());
    can("CanSuspend", "no");
    can("CanPowerOff", "yes");
    action("Suspend", g_variant_new("(b)", TRUE), -1, BUS ".BlockedByInhibitorLock", "Blocked by Steam: Playing");
    close(fd);
    gint64 deadline = g_get_monotonic_time() + 4 * G_TIME_SPAN_SECOND;
    do {
        g_autoptr(GVariant) current = call(MANAGER, "ListInhibitors", NULL, G_VARIANT_TYPE("(a(ssssuu))"), &err);
        g_assert_no_error(err);
        g_autoptr(GVariant) active = g_variant_get_child_value(current, 0);
        if (g_variant_n_children(active) == 0) break;
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(10000);
    } while (TRUE);
    action("Suspend", g_variant_new("(b)", TRUE), SLEEP, NULL, NULL);
    g_print("PASS block inhibitor controls suspend until its pipe closes\n");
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
    GThread *server = g_thread_new("mock-pid1", mock_pid1, GINT_TO_POINTER(listener));
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_subprocess_launcher_set_child_setup(launcher, stop_with_parent, GINT_TO_POINTER(getpid()), NULL);
    g_autofree char *uid = g_strdup_printf("%u", (unsigned)getuid());
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_BUS", bus_address, TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_UID", uid, TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_TEST_PROC_ROOT", tmp, TRUE);
    g_subprocess_launcher_setenv(launcher, "LOCACHY_POWER_SOCK_PATH", socket_path, TRUE);
    g_autoptr(GSubprocess) bridge = g_subprocess_launcher_spawn(launcher, &err, argv[1], NULL);
    g_assert_no_error(err);
    client = g_dbus_connection_new_for_address_sync(bus_address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &err);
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

    can("CanSuspend", "yes"); can("CanPowerOff", "yes"); can("CanReboot", "yes");
    g_atomic_int_set(&status, JOBS);
    can("CanSuspend", "yes"); can("CanPowerOff", "no"); can("CanReboot", "no");
    g_atomic_int_set(&status, LOCKED);
    can("CanSuspend", "no"); can("CanPowerOff", "no"); can("CanReboot", "no");
    g_atomic_int_set(&status, INHIBITED);
    can("CanSuspend", "no");
    g_atomic_int_set(&status, NO_SLEEP);
    can("CanSuspend", "no");
    g_atomic_int_set(&status, 0);
    g_print("PASS power capabilities follow current process 1 status\n");

    const char *const methods[] = { "Suspend", "PowerOff", "Reboot" };
    for (guint i = 0; i < G_N_ELEMENTS(methods); ++i) {
        g_atomic_int_set(&reject, 0);
        action(methods[i], g_variant_new("(b)", TRUE), SLEEP + (int)i, NULL, NULL);
        g_autofree char *flags = g_strconcat(methods[i], "WithFlags", NULL);
        action(flags, g_variant_new("(t)", (guint64)0), SLEEP + (int)i, NULL, NULL);
        action(flags, g_variant_new("(t)", (guint64)1), SLEEP + (int)i, NULL, NULL);
        action(flags, g_variant_new("(t)", (guint64)2), -1,
               "org.freedesktop.DBus.Error.NotSupported", "Unsupported power operation flags");
        g_atomic_int_set(&reject, 1);
        action(methods[i], g_variant_new("(b)", TRUE), SLEEP + (int)i,
               "org.freedesktop.DBus.Error.Failed", i ? "system job running" : "inhibited");
    }
    g_atomic_int_set(&reject, 0);
    g_print("PASS power actions forward exact requests and return real errors\n");
    test_events();
    test_inhibitor();
    if (getuid()) {
        const char *const denied[] = { "/locachy/app_test", "/locachy-compute/test", "/service_tailnet_ssh", "/tailnet-ssh/test" };
        for (guint i = 0; i < G_N_ELEMENTS(denied); ++i) {
            g_autofree char *record = g_strdup_printf("0::%s\n", denied[i]);
            g_assert_true(g_file_set_contents(cgroup, record, -1, &err));
            g_assert_no_error(err);
            action("Reboot", g_variant_new("(b)", TRUE), -1, "org.freedesktop.DBus.Error.AccessDenied",
                   "Only root and the local host operator may use power management");
        }
        g_print("PASS restricted cgroups cannot submit power requests\n");
    }

    g_subprocess_force_exit(bridge);
    g_assert_true(g_subprocess_wait(bridge, NULL, &err));
    g_assert_no_error(err);
    g_atomic_int_set(&done, 1);
    g_thread_join(server);
    close(listener);
    g_clear_object(&client);
    g_test_dbus_down(dbus);
    g_assert_cmpint(g_unlink(socket_path), ==, 0);
    g_assert_cmpint(g_unlink(cgroup), ==, 0);
    g_assert_cmpint(g_rmdir(proc_pid), ==, 0);
    g_assert_cmpint(g_rmdir(tmp), ==, 0);
    return 0;
}
