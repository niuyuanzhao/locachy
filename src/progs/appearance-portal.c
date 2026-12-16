/* The Settings backend on an isolated container's private session bus. */
#include <fcntl.h>
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "config.h"
#include "file-io.h"
#include "theme.h"

#ifndef LOCACHY_APPEARANCE_DIR
#define LOCACHY_APPEARANCE_DIR "/run/locachy-appearance"
#endif
#ifndef LOCACHY_APPEARANCE_BUS
#define LOCACHY_APPEARANCE_BUS "unix:path=/run/locachy-bus/bus"
#endif

#define NAME "org.freedesktop.impl.portal.desktop.locachy"
#define PATH "/org/freedesktop/portal/desktop"
#define INTERFACE "org.freedesktop.impl.portal.Settings"
#define APPEARANCE "org.freedesktop.appearance"
#define COLOR_SCHEME "color-scheme"
#define ACCENT_COLOR "accent-color"

static const char introspection[] =
    "<node><interface name='" INTERFACE "'>"
    "<method name='Read'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='v' direction='out'/></method>"
    "<method name='ReadAll'><arg type='as' direction='in'/>"
    "<arg type='a{sa{sv}}' direction='out'/></method>"
    "<signal name='SettingChanged'><arg type='s'/><arg type='s'/><arg type='v'/></signal>"
    "<property name='version' type='u' access='read'/>"
    "</interface></node>";

struct appearance {
    guint32 scheme; /* 1: dark, 2: light */
    guint32 accent; /* sRGB, 0xRRGGBB */
};

struct portal {
    GDBusConnection *bus;
    GFile *file;
    struct appearance appearance;
};

static struct appearance read_snapshot(void)
{
    const struct appearance fallback = { 1, 0x80c0ff };
    struct appearance result = fallback;
    char text[128];
    int fd = open(LOCACHY_APPEARANCE_DIR "/settings",
                  O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return fallback;
    ssize_t len = base_read_regular_fd(fd, text, sizeof text);
    close(fd);
    if (len < 0 || memchr(text, '\0', (size_t)len)) return fallback;

    /* Only canonical, unique assignments from the bounded snapshot count. */
    char values[2][16] = {{0}};
    struct conf_field fields[] = {
        { "color_scheme", values[0], sizeof values[0], 0 },
        { "accent_color", values[1], sizeof values[1], 0 },
    };
    unsigned seen[2] = {0}, valid[2] = {0};
    char *rest = text;
    for (char *line; (line = strsep(&rest, "\n"));) {
        for (size_t i = 0; i < G_N_ELEMENTS(fields); i++) {
            size_t key = strlen(fields[i].name);
            if (strncmp(line, fields[i].name, key) || line[key] != '=') continue;
            if (++seen[i] != 1 || conf_read_fields_text(line, strlen(line), &fields[i], 1) < 0 ||
                !fields[i].found) continue;
            char canonical[48];
            snprintf(canonical, sizeof canonical, "%s=\"%s\"", fields[i].name, values[i]);
            valid[i] = strcmp(line, canonical) == 0;
        }
    }
    if (seen[0] == 1 && valid[0] && !strcmp(values[0], "light")) result.scheme = 2;
    if (seen[1] == 1 && valid[1]) theme_parse_accent(values[1], &result.accent);
    return result;
}

static GVariant *accent_value(guint32 rgb)
{
    return g_variant_new("(ddd)", (rgb >> 16) / 255.0,
                         ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0);
}

static void file_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                         GFileMonitorEvent event, gpointer data)
{
    (void)monitor; (void)event;
    struct portal *portal = data;
    if (!g_file_equal(file, portal->file) &&
        (!other || !g_file_equal(other, portal->file)))
        return;
    struct appearance previous = portal->appearance;
    struct appearance next = read_snapshot();
    portal->appearance = next;
    const char *keys[] = { COLOR_SCHEME, ACCENT_COLOR };
    gboolean changed[] = { next.scheme != previous.scheme, next.accent != previous.accent };
    for (size_t i = 0; i < G_N_ELEMENTS(keys); i++) {
        if (!changed[i]) continue;
        GVariant *value = i == 0 ? g_variant_new_uint32(next.scheme) : accent_value(next.accent);
        g_dbus_connection_emit_signal(portal->bus, NULL, PATH, INTERFACE, "SettingChanged",
                                      g_variant_new("(ssv)", APPEARANCE, keys[i], value), NULL);
    }
}

static void method_call(GDBusConnection *conn, const char *sender, const char *path,
                        const char *iface, const char *method, GVariant *params,
                        GDBusMethodInvocation *invocation, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface;
    const struct portal *portal = data;
    struct appearance a = portal->appearance;
    if (strcmp(method, "ReadAll") == 0) {
        GVariantBuilder namespaces;
        g_variant_builder_init(&namespaces, G_VARIANT_TYPE("a{sa{sv}}"));
        g_autoptr(GVariant) filters = g_variant_get_child_value(params, 0);
        gboolean match = g_variant_n_children(filters) == 0;
        GVariantIter iter;
        const char *filter;
        g_variant_iter_init(&iter, filters);
        while (!match && g_variant_iter_next(&iter, "&s", &filter)) {
            size_t len = strlen(filter);
            match = !len || !strcmp(filter, APPEARANCE) ||
                    (filter[len - 1] == '*' && !strncmp(filter, APPEARANCE, len - 1));
        }
        if (match) {
            GVariantBuilder values;
            g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&values, "{sv}", COLOR_SCHEME, g_variant_new_uint32(a.scheme));
            g_variant_builder_add(&values, "{sv}", ACCENT_COLOR, accent_value(a.accent));
            g_variant_builder_add(&namespaces, "{sa{sv}}", APPEARANCE, &values);
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(a{sa{sv}})", &namespaces));
    } else {
        const char *ns, *key;
        GVariant *value = NULL;
        g_variant_get(params, "(&s&s)", &ns, &key);
        if (strcmp(ns, APPEARANCE) == 0) {
            if (strcmp(key, COLOR_SCHEME) == 0) value = g_variant_new_uint32(a.scheme);
            else if (strcmp(key, ACCENT_COLOR) == 0) value = accent_value(a.accent);
        }
        if (value) g_dbus_method_invocation_return_value(invocation, g_variant_new("(v)", value));
        else g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.portal.Error.NotFound",
                                                        "Requested setting not found");
    }
}

static GVariant *get_property(GDBusConnection *conn, const char *sender, const char *path,
                              const char *iface, const char *property, GError **error, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)property; (void)error; (void)data;
    return g_variant_new_uint32(1);
}

static void name_lost(GDBusConnection *conn, const char *name, gpointer data)
{
    (void)conn; (void)name;
    g_main_loop_quit(data);
}

int main(void)
{
    if (geteuid() == 0) return 1;
    g_autoptr(GError) error = NULL;
    /* Connect only to the bus in the container's mount namespace. */
    g_autoptr(GDBusConnection) bus = g_dbus_connection_new_for_address_sync(
        LOCACHY_APPEARANCE_BUS, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
    if (!bus) {
        g_printerr("appearance-portal: %s\n", error->message);
        return 1;
    }

    g_autoptr(GFile) dir = g_file_new_for_path(LOCACHY_APPEARANCE_DIR);
    g_autoptr(GFile) file = g_file_get_child(dir, "settings");
    /* Watch the directory before reading, so an atomic replacement during
     * startup cannot leave the service with stale settings. */
    g_autoptr(GFileMonitor) monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, &error);
    if (!monitor) {
        g_printerr("appearance-portal: %s\n", error->message);
        return 1;
    }
    struct portal portal = { bus, file, read_snapshot() };
    g_signal_connect(monitor, "changed", G_CALLBACK(file_changed), &portal);
    g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(introspection, &error);
    static const GDBusInterfaceVTable vtable = { method_call, get_property, NULL, { 0 } };
    guint registration = info ? g_dbus_connection_register_object(bus, PATH, info->interfaces[0],
                                                                   &vtable, &portal, NULL, &error) : 0;
    if (!registration) {
        g_printerr("appearance-portal: %s\n", error->message);
        return 1;
    }
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    guint owner = g_bus_own_name_on_connection(bus, NAME, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
                                               NULL, name_lost, loop, NULL);
    g_main_loop_run(loop);
    g_bus_unown_name(owner);
    g_dbus_connection_unregister_object(bus, registration);
    g_file_monitor_cancel(monitor);
    return 0;
}
