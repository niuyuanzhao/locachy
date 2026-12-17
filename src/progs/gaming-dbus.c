/* Minimal session D-Bus service for gaming-session exit requests. */
#include <errno.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BUS_NAME "com.steampowered.SteamOSManager1"
#define OBJ_PATH "/com/steampowered/SteamOSManager1"

static const char xml[] =
    "<node><interface name='com.steampowered.SteamOSManager1.SessionManagement1'>"
    "<method name='SwitchToDesktopMode'/><method name='SwitchToGameMode'/>"
    "<property name='DefaultLoginMode' type='s' access='readwrite'/>"
    "</interface></node>";

struct state {
    GMainLoop *loop;
    GDBusNodeInfo *info;
    GDBusConnection *conn;
    guint reg;
    pid_t target;
    const char *mode;
};

static void on_method(GDBusConnection *c, const char *s, const char *p,
                      const char *i, const char *method, GVariant *params,
                      GDBusMethodInvocation *inv, gpointer data)
{
    (void)c; (void)s; (void)p; (void)i; (void)params;
    struct state *st = data;
    if (strcmp(method, "SwitchToDesktopMode") == 0 && kill(st->target, SIGUSR1) < 0) {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
            "Cannot switch to desktop: %s", g_strerror(errno));
        return;
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *on_get(GDBusConnection *c, const char *s, const char *p,
                        const char *i, const char *prop, GError **err, gpointer data)
{
    (void)c; (void)s; (void)p; (void)i; (void)prop; (void)err;
    return g_variant_new_string(((struct state *)data)->mode);
}

static gboolean on_set(GDBusConnection *c, const char *s, const char *p,
                       const char *i, const char *prop, GVariant *val,
                       GError **err, gpointer data)
{
    (void)c; (void)s; (void)p; (void)i; (void)prop;
    struct state *st = data;
    const char *v = g_variant_get_string(val, NULL);
    if (strcmp(v, "game") == 0 || strcmp(v, "desktop") == 0) {
        if (v[0] == 'd' && kill(st->target, SIGUSR1) < 0) {
            g_set_error(err, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "Cannot switch to desktop: %s", g_strerror(errno));
            return FALSE;
        }
        st->mode = v[0] == 'd' ? "desktop" : "game";
        return TRUE;
    }
    g_set_error(err, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "invalid mode");
    return FALSE;
}

static void on_bus_acquired(GDBusConnection *conn, const char *name, gpointer data)
{
    (void)name;
    static const GDBusInterfaceVTable vt = { on_method, on_get, on_set, { 0 } };
    struct state *st = data;
    g_autoptr(GError) err = NULL;
    st->conn = conn;
    st->reg = g_dbus_connection_register_object(conn, OBJ_PATH, st->info->interfaces[0],
                                                &vt, st, NULL, &err);
    if (!st->reg) {
        g_printerr("gaming-dbus: %s\n", err->message);
        g_main_loop_quit(st->loop);
    }
}

static void on_name_lost(GDBusConnection *conn, const char *name, gpointer data)
{
    (void)conn; (void)name;
    g_main_loop_quit(((struct state *)data)->loop);
}

static gboolean on_signal(gpointer loop)
{
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv)
{
    pid_t target = getppid();
    if (argc > 2) return 1;
    if (argc == 2) {
        char *end = NULL;
        errno = 0;
        long v = strtol(argv[1], &end, 10);
        if (errno || argv[1][0] < '0' || argv[1][0] > '9' || *end || v <= 0 || v > INT_MAX)
            return 1;
        target = (pid_t)v;
    }
    g_autoptr(GError) err = NULL;
    g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(xml, &err);
    if (!info) {
        g_printerr("gaming-dbus: %s\n", err->message);
        return 1;
    }
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    struct state st = { loop, info, NULL, 0, target, "game" };
    g_unix_signal_add(SIGTERM, on_signal, loop);
    g_unix_signal_add(SIGINT, on_signal, loop);
    guint owner = g_bus_own_name(G_BUS_TYPE_SESSION, BUS_NAME,
                                 G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
                                 on_bus_acquired, NULL, on_name_lost, &st, NULL);
    g_main_loop_run(loop);
    if (st.conn && st.reg)
        g_dbus_connection_unregister_object(st.conn, st.reg);
    g_bus_unown_name(owner);
    return 0;
}
