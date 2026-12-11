/*
 * progs/bar.c (/usr/local/bin/locachy-bar): the shared compositor's status
 * bar and input method, a host client of labwc started by locachy-seat.
 *
 * - Top status bar on every screen: zwlr_layer_shell_v1 (LAYER_TOP, one and
 *   a half rows of the direct screens' text at the screen's scale high, and
 *   its exclusive zone), drawn by panel.c as at the top of the
 *   framebuffer programs, with the window list in its middle (clicks:
 *   activate or bring back, minimize the focused one; middle click: close).
 *   The pointer pushed into a screen's top left corner (as KDE's) shows the
 *   overview of the windows (locachy-overview), and closes it.
 * - Bottom Rime overlay bar: zwlr_layer_shell_v1 (LAYER_OVERLAY, one or two
 *   rows of 16px at scale 1) on the focused window's screen, shown only while
 *   composing or for a 0.8 s notice (mode switch, volume).
 * - Tray: the StatusNotifierWatcher on each container's private session bus;
 *   a container with a tray item and no window is in the window list, and
 *   opening it asks the item for the program's own window (no icons or menus).
 * - Notifications: org.freedesktop.Notifications on the same buses; popups at
 *   the top right of the focused window's screen, the container marked in the
 *   window list (no icons, action buttons, sound or history).
 * - Keyboard: reads the keyboards process 1 lends with the seat (seat passes
 *   them on; it opens none itself) for rc.conf's keys (key_ime, the
 *   volume keys; key_home and key_lock while it holds the keyboard, read
 *   again each time the seat comes back). In the CN/EN input
 *   modes it grabs the keyboard (EVIOCGRAB), composes through base/ime.c,
 *   and types committed text and every other key into the focused window
 *   through zwp_virtual_keyboard_v1, so applications need no input method
 *   support; rc.conf's key_ime_width_cn (Ctrl+. and Shift+Space unless
 *   set) switches Chinese mode's punctuation between full width (where it
 *   starts: default.custom.yaml's table only) and half width (every key as
 *   typed). While
 *   locachy-seat has released the seat (home is on the screen) it has no
 *   keyboard: process 1 has revoked what it lent.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <gio/gio.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"
#include "base.h"
#include "file-io.h"
#include "internal.h"
#include "ime.h"
#include "archive-proto.h"
#include "exec.h"
#include "osk.h"
#include "panel.h"
#include "session.h"
#include "ui-form.h"
#include "wl-layer.h"
#include "program-sections.h"
#include "own-tor.h"
#include "wl-client.h"
#include "wl-xkb.h"
#include "wl-toplevel.h"

#define OVL_BG     theme_argb(THEME_PANEL, 0xFF182848u)
#define OVL_FG1    theme_argb(THEME_FG, 0xFFFFFFFFu)
#define OVL_FG2    theme_argb(THEME_ACCENT_TEXT, 0xFFB8D8FFu)
#define TOAST_BG   theme_argb(THEME_CONTROL, 0xFF183860u)
#define OVL_SEL    theme_argb(THEME_SELECTION, 0xFF183860u)

static struct wl_display *display;
static struct zwp_virtual_keyboard_manager_v1 *vkbd_mgr;
static struct zwp_input_method_manager_v2 *im_mgr;
static struct zwp_input_method_v2 *im;

/* The top bar: a layer surface on each screen (wl_output), made when the
 * screen appears and destroyed when it goes. labwc closes one that has no
 * screen to be on; it is asked for again a second later. */
#define MAX_BUTTONS 64 /* drawn on a bar: arrows and windows */
#define MAX_ENTRIES 256 /* in its window list, scrolled through */
/* Shared Wayland globals; the bar retains its own registry and seat lifecycle. */
static struct wl_overlay_globals layer_globals;
struct window;
struct bar {
    uint32_t name;              /* the wl_output global */
    struct wl_output *output;
    struct wl_layer_output l;
    uint32_t screen_w, screen_h; /* logical output size from catch_configure */
    int shown;                  /* labwc put it on a screen (wl_surface.enter) */
    double since;               /* asked for, or closed, at */
    int retries;
    struct wl_shm_buf bufs[2];
    uint64_t last_hash;
    int last_hash_valid;
    struct bar_button {
        struct window *win;     /* a window, or NULL: the container tray names, */
        char tray[OPEN_NAME];   /* or (both empty) a scroll arrow or overview switcher */
        int step, overview, x0, x1;
    } buttons[MAX_BUTTONS];     /* the window list as drawn (buffer pixels) */
    struct panel_hit status[PANEL_HITS_MAX]; /* the status blocks and LOCachy as drawn (buffer pixels) */
    int nstatus;
    struct wl_layer_output catcher;       /* transparent: catches clicks outside a launcher or question */
    int catch_mapped;
    int first;                  /* the window list scrolled: its first entry shown */
    struct window *focus_seen;  /* the focused window when it was last drawn */
    double wheel;               /* scrolling not yet a whole entry */
    long long corner_attempt, corner_triggered; /* this output's approach/cooldown, ms */
    int nbuttons;
    struct bar *next;
};
static struct bar *bars;
static int bars_dirty; /* draw them now: a bar was configured, the windows changed */
static int launcher_dirty, question_dirty, quick_dirty;
static int bar_tablet_capable, bar_tablet_on;

/* Windows (wlr-foreign-toplevel), for the window list: in the order they
 * opened, each in the list of the screen it is on (a minimized one, of the
 * screen it was on); a click activates one (and brings it back if it was
 * minimized), or minimizes the focused one; a middle click closes it. */
struct window {
    struct wl_toplevel tl;      /* first: wl-toplevel.c's view of it */
    double focused_at;          /* when it last had the focus */
    struct wl_output *last;     /* the screen it entered last */
};
static struct wl_toplevel_list win_list;
#define FIRST_WIN   ((struct window *)win_list.first)
#define WIN_NEXT(w) ((struct window *)(w)->tl.next)
static struct window *middle_pressed_win;
static unsigned focus_changes; /* each time a window gets the focus */

static const char *win_container(const struct window *w) { return wl_toplevel_container(&w->tl, win_list.first, wl_toplevel_next); }

static void win_resolve_container(struct wl_toplevel *t)
{
    const struct base_window_ref ref = { .app_id = t->app_id, .title = t->title };
    base_window_owner(&ref, t->container, sizeof t->container);
}

/* The hooks of wl-toplevel.c's shared listeners: what the bar keeps of a window. */
static void bar_win_title(struct wl_toplevel *t, int qemu) { if (qemu) win_resolve_container(t); }
static void bar_win_output_enter(struct wl_toplevel *t, struct wl_output *o) { ((struct window *)t)->last = o; }
static void bar_win_done(struct wl_toplevel *t) { (void)t; bars_dirty = 1; }
static void bar_win_state(struct wl_toplevel *t, int was)
{
    if (t->activated) ((struct window *)t)->focused_at = uptime();
    focus_changes += t->activated && !was;
}

/* Invalidate hit targets before the next draw; also forget a closed window. */
static void forget_buttons(const struct window *closed)
{
    for (struct bar *b = bars; b; b = b->next) {
        b->nbuttons = b->last_hash_valid = 0;
        if (b->focus_seen == closed) b->focus_seen = NULL;
    }
    if (middle_pressed_win == closed) middle_pressed_win = NULL;
    bars_dirty = 1;
}

/* Gone (wl-toplevel.c has unlinked it and cleared its dialogs' parent). */
static void bar_win_closed(struct wl_toplevel *t) { forget_buttons((struct window *)t); }

static const struct wl_toplevel_ops win_ops = {
    .elem_size = sizeof(struct window), .on_title = bar_win_title, .on_app_id = win_resolve_container,
    .on_output_enter = bar_win_output_enter, .on_state = bar_win_state,
    .on_done = bar_win_done, .on_closed = bar_win_closed,
};

/*
 * The tray. Each running container has a session bus of its own (locachy-app
 * starts it; its socket is TRAY_DIR/NAME/bus/bus here), on which the bar is
 * the StatusNotifierWatcher: a program that lives on in a tray (QQ, WeChat,
 * Clash) registers its item here. No icons and no menus: while its container
 * has no window, the window list has a button for it (marked when an item
 * asks for attention, as for a new message), and a click, or opening the
 * container from home, Activates its item: the program shows its own window,
 * so no second copy is started to find it.
 */
#define TRAY_DIR "/run/locachy/apps"
#define WATCHER "org.kde.StatusNotifierWatcher"
#define ITEM_IFACE "org.kde.StatusNotifierItem"

struct tray_item {
    char bus[128], path[256], title[128];
    int attention;
    guint watch, signals;
    struct tray_item *next;
};

struct tray {
    char name[OPEN_NAME];
    int has_window_ids, seen, connecting, frozen;
    double retry_at;
    GDBusConnection *conn;
    guint own, object;
    guint notes_own, notes_object; /* the notification server on the bus */
    int notified;                  /* marked: a notification since its window had the focus */
    struct tray_item *items;
    struct tray *next;
};
static struct tray *trays;
static struct tray host_notes; /* root's session bus, never a container's tray */
static double tray_scanned;

static const char watcher_xml[] =
    "<node><interface name='org.kde.StatusNotifierWatcher'>"
    "<method name='RegisterStatusNotifierItem'><arg type='s' direction='in'/></method>"
    "<method name='RegisterStatusNotifierHost'><arg type='s' direction='in'/></method>"
    "<property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
    "<property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
    "<property name='ProtocolVersion' type='i' access='read'/>"
    "<signal name='StatusNotifierItemRegistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierItemUnregistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierHostRegistered'/>"
    "</interface></node>";

static void ask_again(const char *name, const char *why, int replace);
static void notes_serve(struct tray *t);
static void notes_drop(struct tray *t);
static void notes_click(double y, uint32_t button);
static void question_click(double x, double y, uint32_t button);
static void question_outside_click(void);
static void question_wheel(double delta);
static int question_hover_key;
static double question_scroll;

static struct tray *tray_find(const char *name)
{
    for (struct tray *t = trays; t; t = t->next) if (strcmp(t->name, name) == 0) return t;
    return NULL;
}

static struct tray *tray_of(GDBusConnection *conn)
{
    if (!conn) return NULL;
    if (host_notes.conn == conn) return &host_notes;
    for (struct tray *t = trays; t; t = t->next) if (t->conn == conn) return t;
    return NULL;
}

/* Callbacks find an item by its names, not a pointer: it may be gone. */
struct item_key {
    char name[OPEN_NAME], bus[128], path[256];
};

static struct item_key *item_key(const struct tray *t, const struct tray_item *it)
{
    struct item_key *k = calloc(1, sizeof *k);
    if (k) {
        memcpy(k->name, t->name, sizeof k->name);
        memcpy(k->bus, it->bus, sizeof k->bus);
        memcpy(k->path, it->path, sizeof k->path);
    }
    return k;
}

static struct tray_item *item_find(const struct item_key *k, struct tray **tp)
{
    struct tray *t = k ? tray_find(k->name) : NULL;
    for (struct tray_item *it = t ? t->items : NULL; it; it = it->next) {
        if (strcmp(it->bus, k->bus) == 0 && strcmp(it->path, k->path) == 0) {
            if (tp) *tp = t;
            return it;
        }
    }
    return NULL;
}

static void item_free(struct tray *t, struct tray_item *it)
{
    if (it->watch) g_bus_unwatch_name(it->watch);
    if (it->signals && t->conn) g_dbus_connection_signal_unsubscribe(t->conn, it->signals);
    free(it);
}

static void item_props(GObject *src, GAsyncResult *res, gpointer data)
{
    struct item_key *k = data;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    struct tray_item *it = item_find(k, NULL);
    if (v && it) {
        GVariant *all = g_variant_get_child_value(v, 0);
        const char *s;
        if ((g_variant_lookup(all, "Title", "&s", &s) && s[0]) || g_variant_lookup(all, "Id", "&s", &s))
            snprintf(it->title, sizeof it->title, "%s", s);
        if (g_variant_lookup(all, "Status", "&s", &s))
            it->attention = strcmp(s, "NeedsAttention") == 0;
        g_variant_unref(all);
        bars_dirty = 1;
    }
    if (v) g_variant_unref(v);
    free(k);
}

static void item_fetch(struct tray *t, struct tray_item *it)
{
    struct item_key *k = item_key(t, it);
    if (k)
        g_dbus_connection_call(t->conn, it->bus, it->path, "org.freedesktop.DBus.Properties", "GetAll",
                               g_variant_new("(s)", ITEM_IFACE), G_VARIANT_TYPE("(a{sv})"),
                               G_DBUS_CALL_FLAGS_NONE, 2000, NULL, item_props, k);
}

/* NewTitle, NewStatus and the like: its properties read again. */
static void item_signal(GDBusConnection *conn, const gchar *sender, const gchar *path,
                        const gchar *iface, const gchar *signal, GVariant *params, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)signal; (void)params;
    struct tray *t;
    struct tray_item *it = item_find(data, &t);
    if (it) item_fetch(t, it);
}

static void watcher_emit(struct tray *t, const char *signal, const struct tray_item *it)
{
    char id[400];
    snprintf(id, sizeof id, "%s%s", it->bus, it->path);
    g_dbus_connection_emit_signal(t->conn, NULL, "/StatusNotifierWatcher", WATCHER, signal,
                                  g_variant_new("(s)", id), NULL);
}

static void item_gone(GDBusConnection *conn, const gchar *bus, gpointer data)
{
    (void)conn; (void)bus;
    struct tray *t;
    struct tray_item *it = item_find(data, &t);
    if (!it) return;
    for (struct tray_item **p = &t->items; *p; p = &(*p)->next)
        if (*p == it) { *p = it->next; break; }
    say("locachy-bar: %s: a tray item went away", t->name);
    watcher_emit(t, "StatusNotifierItemUnregistered", it);
    item_free(t, it);
    forget_buttons(NULL);
}

static void watcher_call(GDBusConnection *conn, const gchar *sender, const gchar *path,
                         const gchar *iface, const gchar *method, GVariant *params,
                         GDBusMethodInvocation *inv, gpointer data)
{
    (void)path; (void)iface; (void)data;
    struct tray *t = tray_of(conn);
    if (t && strcmp(method, "RegisterStatusNotifierItem") == 0) {
        const char *service;
        struct item_key k;
        g_variant_get(params, "(&s)", &service);
        memcpy(k.name, t->name, sizeof k.name);
        /* A bus name (its item at /StatusNotifierItem), or a path on the caller's. */
        snprintf(k.bus, sizeof k.bus, "%s", service[0] == '/' ? sender : service);
        snprintf(k.path, sizeof k.path, "%s", service[0] == '/' ? service : "/StatusNotifierItem");
        struct tray_item *it = item_find(&k, NULL), **tail = &t->items;
        if (!it && (it = calloc(1, sizeof *it)) != NULL) {
            memcpy(it->bus, k.bus, sizeof it->bus);
            memcpy(it->path, k.path, sizeof it->path);
            snprintf(it->title, sizeof it->title, "%s", t->name);
            while (*tail) tail = &(*tail)->next;
            *tail = it;
            it->watch = g_bus_watch_name_on_connection(conn, it->bus, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                       NULL, item_gone, item_key(t, it), free);
            it->signals = g_dbus_connection_signal_subscribe(conn, it->bus, ITEM_IFACE, NULL, it->path,
                                                             NULL, G_DBUS_SIGNAL_FLAGS_NONE, item_signal,
                                                             item_key(t, it), free);
            item_fetch(t, it);
            watcher_emit(t, "StatusNotifierItemRegistered", it);
            say("locachy-bar: %s: tray item %s%s", t->name, it->bus, it->path);
            forget_buttons(NULL);
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (strcmp(method, "RegisterStatusNotifierHost") == 0) {
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                                              "no method %s", method);
    }
}

static GVariant *watcher_get(GDBusConnection *conn, const gchar *sender, const gchar *path,
                             const gchar *iface, const gchar *prop, GError **error, gpointer data)
{
    (void)sender; (void)path; (void)iface; (void)data;
    struct tray *t = tray_of(conn);
    if (strcmp(prop, "RegisteredStatusNotifierItems") == 0) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (struct tray_item *it = t ? t->items : NULL; it; it = it->next) {
            char id[400];
            snprintf(id, sizeof id, "%s%s", it->bus, it->path);
            g_variant_builder_add(&b, "s", id);
        }
        return g_variant_builder_end(&b);
    }
    if (strcmp(prop, "IsStatusNotifierHostRegistered") == 0) return g_variant_new_boolean(TRUE);
    if (strcmp(prop, "ProtocolVersion") == 0) return g_variant_new_int32(0);
    g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
    return NULL;
}

static const GDBusInterfaceVTable watcher_vtable = { .method_call = watcher_call, .get_property = watcher_get };

static void dbus_export_drop(GDBusConnection *conn, guint *own, guint *object)
{
    if (*own) { g_bus_unown_name(*own); *own = 0; }
    if (*object && conn) g_dbus_connection_unregister_object(conn, *object);
    *object = 0;
}

static void tray_drop(struct tray *t)
{
    notes_drop(t);
    while (t->items) {
        struct tray_item *it = t->items;
        t->items = it->next;
        item_free(t, it);
    }
    dbus_export_drop(t->conn, &t->own, &t->object);
    g_clear_object(&t->conn);
    forget_buttons(NULL);
}

static void tray_closed(GDBusConnection *conn, gboolean remote, GError *error, gpointer data)
{
    (void)remote; (void)error; (void)data;
    struct tray *t = tray_of(conn);
    if (!t) return;
    if (t == &host_notes) { notes_drop(t); g_clear_object(&t->conn); }
    else { say("locachy-bar: the bus of %s closed", t->name); tray_drop(t); }
    t->retry_at = uptime() + 1.0;
}

static void tray_connected(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src;
    static GDBusNodeInfo *info;
    char *name = data;
    GError *error = NULL;
    GDBusConnection *conn = g_dbus_connection_new_for_address_finish(res, &error);
    struct tray *t = tray_find(name);
    if (t) t->connecting = 0;
    if (!info) info = g_dbus_node_info_new_for_xml(watcher_xml, NULL);
    if (!conn || !t || !info) {
        if (t) {
            t->retry_at = uptime() + 5.0;
            say("locachy-bar: cannot reach the bus of %s: %s", name, error ? error->message : "no watcher");
        }
        g_clear_object(&conn);
        g_clear_error(&error);
        free(name);
        return;
    }
    t->conn = conn;
    g_dbus_connection_set_exit_on_close(conn, FALSE);
    g_signal_connect(conn, "closed", G_CALLBACK(tray_closed), NULL);
    notes_serve(t); /* its name asked for before the watcher's */
    t->object = g_dbus_connection_register_object(conn, "/StatusNotifierWatcher", info->interfaces[0],
                                                  &watcher_vtable, NULL, NULL, NULL);
    t->own = g_bus_own_name_on_connection(conn, WATCHER, G_BUS_NAME_OWNER_FLAGS_NONE,
                                          NULL, NULL, NULL, NULL);
    say("locachy-bar: the tray watcher of %s", name);
    free(name);
}

#ifndef LAUNCH_CGROUP_ROOT
#define LAUNCH_CGROUP_ROOT "/sys/fs/cgroup"
#endif

/* Container name's cgroup.events (process 1's app_NAME cgroup). */
static void container_events(const char *name, char *path, size_t size)
{
    snprintf(path, size, "%s/app_%.63s/cgroup.events", LAUNCH_CGROUP_ROOT, name);
}

/* The buses there are, looked at again when something there changes
 * (inotify(7) on TRAY_DIR, each container's directory and bus directory,
 * and its cgroup.events, which changes when it is frozen or thawed:
 * cgroup-v2.rst) and when a connection's retry is due; every quarter of a
 * second without inotify. A container waits for the watcher before its
 * program starts, so that the program finds it. A frozen container is left
 * alone; asynchronous throughout, so a frozen bus cannot hold the bar. */
static int tray_watch = -2; /* the inotify descriptor; -2: not made yet, -1: none */
static int tray_watching;   /* TRAY_DIR watched (process 1 makes it at boot) */
static int tablet_watch_wd = -1; /* TABLET_STATE's directory watch on tray_watch */
static int tray_changed = 1;

/* When tray_scan should look again (uptime), or -1: only at a change. */
static double tray_due(void)
{
    if (!tray_watching) return tray_scanned + 2.0;
    if (tray_changed) return tray_scanned + 0.01;
    double due = -1;
    for (struct tray *t = trays; t; t = t->next)
        if (!t->conn && !t->connecting && !t->frozen && (due < 0 || t->retry_at < due)) due = t->retry_at;
    return due;
}

static void tray_watch_event(const struct inotify_event *ev, void *arg)
{
    int *tablet_changed = arg;
    if (ev->wd == tablet_watch_wd && (ev->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_DELETE_SELF))) {
        if (ev->mask & (IN_IGNORED | IN_DELETE_SELF)) tablet_watch_wd = -1;
        *tablet_changed = 1;
        return;
    }
    if (ev->wd == tablet_watch_wd && ev->len) {
        const char *base = strrchr(TABLET_STATE, '/');
        if (strcmp(ev->name, base ? base + 1 : TABLET_STATE) == 0) *tablet_changed = 1;
    }
}

static void tray_scan(void)
{
    if (tray_watch == -2) tray_watch = base_inotify_open(NULL, 0, NULL);
    if (tray_watch >= 0 && !tray_watching)
        tray_watching = inotify_add_watch(tray_watch, TRAY_DIR, IN_CREATE | IN_DELETE | IN_MOVED_TO |
                                          IN_MOVED_FROM | IN_ONLYDIR) >= 0;
    if (tray_watch >= 0 && tablet_watch_wd < 0) {
        char dir[PATH_MAX];
        if (base_path_parent(TABLET_STATE, dir, sizeof dir) == 0)
            tablet_watch_wd = inotify_add_watch(tray_watch, dir, IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE |
                                                IN_DELETE | IN_ONLYDIR);
    }
    double due = tray_due();
    if (due < 0 || uptime() < due) return;
    tray_changed = 0;
    tray_scanned = uptime();
    for (struct tray *t = trays; t; t = t->next) t->seen = 0;
    DIR *dir = opendir(TRAY_DIR);
    struct dirent *e;
    while (dir && (e = readdir(dir)) != NULL) {
        char path[320];
        struct stat st;
        if (e->d_name[0] == '.' || strlen(e->d_name) >= OPEN_NAME) continue;
        /* Watched until they go (a removed directory's watch ends with it). */
        if (tray_watch >= 0) {
            snprintf(path, sizeof path, TRAY_DIR "/%s", e->d_name);
            inotify_add_watch(tray_watch, path, IN_CREATE | IN_MOVED_TO | IN_ONLYDIR);
            snprintf(path, sizeof path, TRAY_DIR "/%s/bus", e->d_name);
            inotify_add_watch(tray_watch, path, IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ONLYDIR);
            container_events(e->d_name, path, sizeof path);
            inotify_add_watch(tray_watch, path, IN_MODIFY);
        }
        snprintf(path, sizeof path, TRAY_DIR "/%s/bus/bus", e->d_name);
        if (stat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) continue;
        struct tray *t = tray_find(e->d_name);
        if (!t && (t = calloc(1, sizeof *t)) != NULL) {
            snprintf(t->name, sizeof t->name, "%.63s", e->d_name);
            char id[1][OPEN_WINDOW_ID];
            t->has_window_ids = open_window_ids(t->name, id, 1) > 0;
            t->next = trays;
            trays = t;
        }
        if (!t) continue;
        t->seen = 1;
        char evpath[PATH_MAX + 128];
        container_events(t->name, evpath, sizeof evpath);
        int frozen = cgroup_frozen(evpath);
        if (frozen != t->frozen) { t->frozen = frozen; bars_dirty = 1; }
        if (!t->conn && !t->connecting && uptime() >= t->retry_at && !t->frozen) {
            char address[400];
            snprintf(address, sizeof address, "unix:path=%s", path);
            t->connecting = 1;
            g_dbus_connection_new_for_address(address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                              G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                              NULL, NULL, tray_connected, strdup(t->name));
        }
    }
    if (dir) closedir(dir);
    for (struct tray **p = &trays; *p;) {
        struct tray *t = *p;
        if (t->seen) { p = &t->next; continue; }
        *p = t->next;
        tray_drop(t);
        free(t);
    }
}

static int tray_has_window(const struct tray *t)
{
    for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w))
        if (strcmp(win_container(w), t->name) == 0) return 1;
    return 0;
}

static void tray_activated(GObject *src, GAsyncResult *res, gpointer data)
{
    char *name = data;
    GError *error = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &error);
    if (v) g_variant_unref(v);
    else {
        say("locachy-bar: %s: its tray item would not show a window: %s", name,
            error ? error->message : "no answer");
        ask_again(name, N_("Its tray item would not show a window."), 0);
        g_clear_error(&error);
    }
    free(name);
}

static void watch_window(const char *name);

/* Container name's first tray item, asked for its window (Activate); when
 * none of its windows comes within 3 s, whether to start the program again is
 * asked. -1: it has no tray item. */
static int tray_activate(const char *name)
{
    struct tray *t = tray_find(name);
    if (!t || !t->conn || !t->items) return -1;
    say("locachy-bar: %s: its tray item, for its window", name);
    g_dbus_connection_call(t->conn, t->items->bus, t->items->path, ITEM_IFACE, "Activate",
                           g_variant_new("(ii)", 0, 0), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL,
                           tray_activated, strdup(name));
    watch_window(name);
    return 0;
}

static void click(struct window *w, uint32_t button)
{
    if (button == BTN_MIDDLE) zwlr_foreign_toplevel_handle_v1_close(w->tl.handle);
    else if (button == BTN_LEFT && w->tl.activated && !w->tl.minimized)
        zwlr_foreign_toplevel_handle_v1_set_minimized(w->tl.handle);
    else if (button == BTN_LEFT) {
        if (w->tl.minimized) zwlr_foreign_toplevel_handle_v1_unset_minimized(w->tl.handle);
        zwlr_foreign_toplevel_handle_v1_activate(w->tl.handle, layer_globals.seat);
    }
    wl_display_flush(display);
}

#define WIN_BG    theme_argb(THEME_CONTROL, 0xFF2A3C5Cu)
#define WIN_ON    theme_argb(THEME_ACCENT, 0xFF46669Au)
#define WIN_ON_FG theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu)
#define WIN_FG    theme_argb(THEME_FG, 0xFFD0D0D0u)
#define WIN_DIM   theme_argb(THEME_DIM, 0xFF8C98ACu)
#define WIN_ATTN  theme_argb(THEME_WARNING, 0xFFB0702Au)

/* One button of the list: a window, or a container in a tray (in every
 * screen's list: it has no window to say where). */
struct entry {
    struct window *win;
    struct tray *tray;
    const char *top, *bottom;
    char second[96];
    enum { ENTRY_NORMAL, ENTRY_FOCUSED, ENTRY_ATTENTION } style;
};

static int list_entries(const struct bar *b, struct entry *e, int max)
{
    int n = 0;
    for (struct window *w = FIRST_WIN; w && n < max; w = WIN_NEXT(w)) {
        /* A window is in the list of each screen it is on; one on none (minimized,
         * or not yet shown), in the list of the screen it was last on, or of all. */
        int on = w->tl.noutputs == 0;
        for (int i = 0; i < w->tl.noutputs; i++) if (w->tl.outputs[i] == b->output) on = 1;
        if (w->tl.noutputs == 0 && w->last) {
            for (struct bar *o = bars; o; o = o->next)
                if (o->output == w->last) { on = o == b; break; }
        }
        if (!on) continue;
        struct entry *x = &e[n++];
        memset(x, 0, sizeof *x);
        x->win = w;
        x->top = w->tl.title[0] ? w->tl.title : _("(untitled)");
        const char *container = win_container(w), *owner = container[0] ? container : w->tl.app_id;
        /* TRANSLATORS: %s is the container name or app id; keep short: bar button. */
        snprintf(x->second, sizeof x->second, w->tl.minimized ? _("%s, minimized") : "%s", owner);
        x->bottom = x->second;
        struct tray *t = container[0] ? tray_find(container) : NULL;
        x->style = w->tl.activated && !w->tl.minimized ? ENTRY_FOCUSED : t && t->notified ? ENTRY_ATTENTION : ENTRY_NORMAL;
    }
    for (struct tray *t = trays; t && n < max; t = t->next) {
        if (!t->items || !t->has_window_ids || tray_has_window(t)) continue;
        int attention = t->notified;
        for (struct tray_item *it = t->items; it; it = it->next) attention |= it->attention;
        struct entry *x = &e[n++];
        memset(x, 0, sizeof *x);
        x->tray = t;
        x->top = t->items->title;
        /* TRANSLATORS: %s is the container name; keep short: bar button. */
        snprintf(x->second, sizeof x->second, attention ? _("%s, needs attention") : _("%s, in the tray"), t->name);
        x->bottom = x->second;
        x->style = attention ? ENTRY_ATTENTION : ENTRY_NORMAL;
    }
    return n;
}

/* The window list in [x0, x1) of the buffer, bh high, as on the taskbar of
 * Windows XP: buttons all as wide, at most 20 characters, their text cut
 * where it does not fit; more of them, all narrower, down to 6; still too
 * many, the list scrolls (the wheel, or < and > at its ends), a window that
 * gets the focus brought in sight. */
#define BUTTON_MAX 20
#define BUTTON_MIN 6
static void draw_windows(struct bar *b, uint32_t *px, int bw_px, int bh, int x0, int x1)
{
    static struct entry e[MAX_ENTRIES];
    const struct panel_font *f = panel_font(bh / 2, 0);
    int cw, ch, pad = bh / 18 + 1;
    panel_font_size(f, &cw, &ch);
    b->nbuttons = 0;
    int n = f ? list_entries(b, e, MAX_ENTRIES) : 0;
    if (n == 0 || cw <= 0) return;
    int left = x0 + cw, avail = x1 - x0 - 2 * cw;
    int arrow = 2 * cw;
    int width = avail > 0 ? avail / n : 0;
    width = width > BUTTON_MAX * cw ? BUTTON_MAX * cw : width;
    int scroll = width < BUTTON_MIN * cw || n > MAX_BUTTONS - 2;
    int need_compact = avail < BUTTON_MIN * cw || (scroll && avail < BUTTON_MIN * cw + 2 * arrow);
    if (need_compact) {
        if (avail < 4 * cw) return;
        b->first = 0;
        int focus = -1, attn = 0;
        for (int i = 0; i < n; i++) {
            if (e[i].style == ENTRY_FOCUSED) focus = i;
            if (e[i].style == ENTRY_ATTENTION) attn = 1;
        }
        char top[96], bot[96], top_fit[96], bot_fit[96];
        /* TRANSLATORS: %d is open window/tray count on a compact taskbar switcher button; keep short. */
        snprintf(top, sizeof top, _("Win %d"), n);
        if (focus >= 0 && e[focus].top && e[focus].top[0])
            snprintf(bot, sizeof bot, "%s", e[focus].top);
        else
            /* TRANSLATORS: compact taskbar button hint: opens window overview; keep short. */
            snprintf(bot, sizeof bot, "%s", _("Switch"));
        int bw_btn = avail > BUTTON_MAX * cw ? BUTTON_MAX * cw : avail;
        int room = bw_btn - 2 * pad - cw;
        if (room < 0) room = 0;
        panel_text_fit(top_fit, sizeof top_fit, top, room, f);
        panel_text_fit(bot_fit, sizeof bot_fit, bot, room, f);
        uint32_t bg = attn ? WIN_ATTN : WIN_ON;
        uint32_t fg = attn ? theme_argb(THEME_BG, 0xFF000000u) : WIN_ON_FG;
        int y0 = (bh - 2 * ch) / 2;
        panel_fill(px, bw_px, bh, bw_px, left, pad / 2, bw_btn - 2 * pad, bh - pad, bg);
        panel_text(px, bw_px, bh, bw_px, left + cw / 2, y0, top_fit, fg, bg, f);
        panel_text(px, bw_px, bh, bw_px, left + cw / 2, y0 + ch, bot_fit, fg, bg, f);
        b->buttons[b->nbuttons++] = (struct bar_button){
            .overview = 1, .x0 = left, .x1 = left + bw_btn - 2 * pad };
        return;
    }
    int shown = n;
    if (!scroll) b->first = 0;
    else {
        avail -= 2 * arrow;
        width = BUTTON_MIN * cw;
        left += arrow;
        shown = base_clamp(avail / width, 1, MAX_BUTTONS - 2);
        int focus = -1;
        for (int i = 0; i < n; i++)
            if (e[i].win && e[i].win->tl.activated && !e[i].win->tl.minimized) focus = i;
        /* A window that has just got the focus is brought in sight; scrolled
         * away from afterwards, the list stays where it was scrolled to. */
        if (focus >= 0 && e[focus].win != b->focus_seen) {
            if (focus < b->first) b->first = focus;
            else if (focus >= b->first + shown) b->first = focus - shown + 1;
        }
        b->focus_seen = focus >= 0 ? e[focus].win : NULL;
        b->first = base_clamp(b->first, 0, n - shown);
    }
    int y0 = (bh - 2 * ch) / 2, x = left, room = width - 2 * pad - cw;
    for (int i = scroll ? b->first : 0; i < n && i < (scroll ? b->first : 0) + shown; i++) {
        char top[160], bottom[160];
        panel_text_fit(top, sizeof top, e[i].top, room, f);
        panel_text_fit(bottom, sizeof bottom, e[i].bottom, room, f);
        uint32_t bg = e[i].style == ENTRY_FOCUSED ? WIN_ON : e[i].style == ENTRY_ATTENTION ? WIN_ATTN : WIN_BG;
        uint32_t top_fg = e[i].style == ENTRY_FOCUSED ? WIN_ON_FG :
                          e[i].style == ENTRY_ATTENTION ? theme_argb(THEME_BG, 0xFF000000u) :
                          e[i].win && e[i].win->tl.minimized ? WIN_DIM : WIN_FG;
        uint32_t bottom_fg = e[i].style == ENTRY_NORMAL ? WIN_DIM : top_fg;
        panel_fill(px, bw_px, bh, bw_px, x, pad / 2, width - 2 * pad, bh - pad, bg);
        panel_text(px, bw_px, bh, bw_px, x + cw / 2, y0, top, top_fg, bg, f);
        panel_text(px, bw_px, bh, bw_px, x + cw / 2, y0 + ch, bottom, bottom_fg, bg, f);
        if (b->nbuttons < MAX_BUTTONS) {
            struct bar_button *btn = &b->buttons[b->nbuttons++];
            *btn = (struct bar_button){ .win = e[i].win, .x0 = x, .x1 = x + width - 2 * pad };
            if (e[i].tray) snprintf(btn->tray, sizeof btn->tray, "%s", e[i].tray->name);
        }
        x += width;
    }
    if (scroll) {
        int ay = (bh - ch) / 2;
        const struct { int x, step, on; const char *sym; } ar[2] = {
            { x0 + cw, -1, b->first > 0, "<" },
            { left + avail + pad, 1, b->first + shown < n, ">" },
        };
        for (int k = 0; k < 2; k++) {
            panel_fill(px, bw_px, bh, bw_px, ar[k].x, pad / 2, arrow - pad, bh - pad, WIN_BG);
            panel_text(px, bw_px, bh, bw_px, ar[k].x + (arrow - pad - cw) / 2, ay, ar[k].sym,
                       ar[k].on ? WIN_FG : WIN_DIM, WIN_BG, f);
            if (b->nbuttons < MAX_BUTTONS)
                b->buttons[b->nbuttons++] = (struct bar_button){
                    .step = ar[k].step, .x0 = ar[k].x, .x1 = ar[k].x + arrow - pad };
        }
    }
}

static uint64_t bar_signature(const struct bar *b, int w, int h, const struct panel_snapshot *panel)
{
    static struct entry e[MAX_ENTRIES];
    uint64_t hash = 14695981039346656037ULL;
    const uint32_t meta[] = { (uint32_t)w, (uint32_t)h, b->l.w, b->l.h, b->l.scale120, (uint32_t)b->first };
    hash = base_fnv1a(hash, meta, sizeof meta);
    hash = base_fnv1a(hash, panel, sizeof *panel);
    int n = list_entries(b, e, MAX_ENTRIES);
    hash = base_fnv1a(hash, &n, sizeof n);
    for (int i = 0; i < n; i++) {
        int st[3] = { (int)e[i].style, e[i].win ? e[i].win->tl.minimized : 0, e[i].win ? e[i].win->tl.activated : 0 };
        const char *top = e[i].top ? e[i].top : "", *bot = e[i].bottom ? e[i].bottom : "";
        hash = base_fnv1a(hash, st, sizeof st);
        hash = base_fnv1a(hash, top, strlen(top) + 1);
        hash = base_fnv1a(hash, bot, strlen(bot) + 1);
    }
    uint32_t colors[] = {
        theme_rgb(THEME_PANEL, PANEL_BG & 0xFFFFFFu), theme_rgb(THEME_FG, 0xD0D0D0u),
        theme_rgb(THEME_DIM, 0x98A8C0u), theme_rgb(THEME_BORDER, 0x3A4C68u), theme_rgb(THEME_BG, 0x000000u),
        WIN_BG, WIN_ON, WIN_ON_FG, WIN_FG, WIN_DIM, WIN_ATTN,
    };
    return base_fnv1a(hash, colors, sizeof colors);
}

static int bar_frame_begin(struct wl_shm_frame *frame, const struct wl_layer_output *l,
                           struct wl_shm_buf *pool, int w, int h)
{
    struct wl_shm_frame_spec spec = { .shm = layer_globals.shm, .surface = l->surf, .viewport = l->viewport,
        .pool = pool, .pool_count = pool ? 2 : 0, .logical_w = (int)l->w, .logical_h = (int)l->h,
        .w = w, .h = h, .format = WL_SHM_FORMAT_ARGB8888, .label = "locachy-bar-shm" };
    int r = wl_shm_frame_begin(frame, &spec, NULL);
    if (r && pool) {
        /* Input-driven redraws cannot wait for the next status tick. */
        spec.pool = NULL;
        spec.pool_count = 0;
        r = wl_shm_frame_begin(frame, &spec, NULL);
    }
    if (r < 0) say("locachy-bar: cannot draw %dx%d layer: %s", w, h, strerror(errno));
    return r == 0;
}

/* Every screen's bar; the title block is the container of the focused window.
 * Drawn at the screen's scale (wp_fractional_scale_v1), shown at its logical
 * size (wp_viewport): as sharp at 1.25 or 2 as at 1. */
static void render_bars(void)
{
    char title[64], sub[64] = "", size[24];
    const char *focus = "";
    unsigned long long ram;
    struct window *focused = NULL;
    for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w)) {
        if (w->tl.activated && !w->tl.minimized) {
            focused = w;
            if (win_container(w)[0]) focus = win_container(w);
        }
    }
    struct tray *seen = focus[0] ? tray_find(focus) : NULL;
    if (seen) seen->notified = 0; /* one of its windows has the focus */
    /* The bar's refresh reads the containers now: a freeze, resume or stop since the last read shows at once. */
    panel_containers_invalidate();
    int frozen = panel_containers(focus, &ram);
    /* TRANSLATORS: keep short: bar field. */
    snprintf(title, sizeof title, "%s", focus[0] ? focus : _("no container"));
    if (ram >= 1024ULL * 1024 * 1024) snprintf(size, sizeof size, "%.1fG", ram / (1024.0 * 1024 * 1024));
    else snprintf(size, sizeof size, "%lluM", ram / (1024 * 1024));
    if (focus[0]) {
        /* TRANSLATORS: %s is RAM size (e.g. "320M"), %d is the number of frozen containers; keep short: bar field. */
        snprintf(sub, sizeof sub, P_("RAM %s, %d frozen", "RAM %s, %d frozen", frozen), size, frozen);
    } else if (frozen) {
        /* TRANSLATORS: %d is the number of frozen containers; keep short: bar field. */
        snprintf(sub, sizeof sub, P_("%d frozen", "%d frozen", frozen), frozen);
    }
    struct panel_snapshot panel, compact;
    const char *ime = ime_mode_label();
    int have_compact = 0;
    panel_snapshot_take(&panel, title, sub, ime, 0);
    panel.can_home = 1;
    panel.can_close = focused != NULL;
    for (struct bar *b = bars; b; b = b->next) {
        if (!b->l.configured || !b->l.surf || !layer_globals.shm) continue;
        uint32_t s120 = wl_layer_scale(&b->l);
        int w = wl_scale_pixels((int)b->l.w, s120), h = wl_scale_pixels((int)b->l.h, s120), cw, ch;
        const struct panel_font *f = panel_font(h / 2, 0);
        if (!f && !have_compact) { panel_snapshot_take(&compact, title, sub, ime, 1); have_compact = 1; }
        const struct panel_snapshot *snap = f ? &panel : &compact;
        uint64_t sig = bar_signature(b, w, h, snap);
        if (b->last_hash_valid && b->last_hash == sig) continue;
        struct entry e[3];
        panel_font_size(f, &cw, &ch);
        int n = list_entries(b, e, 3); /* room for up to three, if the left blocks can give it */
        struct wl_shm_frame frame;
        if (!bar_frame_begin(&frame, &b->l, b->bufs, w, h)) continue;
        struct panel_layout layout;
        panel_snapshot_draw(snap, frame.px, w, h, w, n ? n * 10 * cw + 2 * cw : 0, &layout);
        b->nstatus = layout.nhits;
        memcpy(b->status, layout.hits, (size_t)layout.nhits * sizeof *b->status);
        draw_windows(b, frame.px, w, h, layout.mid_x0, layout.mid_x1);
        /* The signature of what is now drawn (draw_windows may have moved the list). */
        b->last_hash = bar_signature(b, w, h, snap);
        b->last_hash_valid = 1;
        wl_shm_frame_end(&frame, NULL);
    }
}

/* The launcher (LOCachy's block; see launcher_open) and quick controls. */
static int launcher_shown, quick_shown;
static void launcher_toggle(struct bar *b);
static void launcher_close(void);
static void launcher_click(double y, uint32_t button);
static void launcher_wheel(double delta);
static void quick_open(struct bar *b);
static void quick_close(void);
static void quick_press(double lx, double ly, int is_touch);
static void quick_drag(double lx, double ly);
static void quick_release(double lx, double ly);
static void quick_drag_cancel(void);
static struct osk osk;
static void render_osk(void);
static void osk_bar_toggle(void);
static void osk_pointer_event(int kind, double lx, double ly);
static int osk_touch_event(int kind, struct wl_surface *s, int32_t id, double lx, double ly);
static void osk_input_clear(int is_touch, int notify_osk);
static void catchers(int on);

enum modal_kind { MODAL_NONE, MODAL_LAUNCHER, MODAL_CHOOSER, MODAL_WARNING };
enum modal_event { MODAL_SHOW, MODAL_CLOSE, MODAL_PEER_GONE, MODAL_REPAINT, MODAL_QUEUE_WARNING };
struct modal_payload {
    enum modal_kind kind;
    int client;                 /* chooser or queued warning */
    const char *name, *target, *why;
    const char *reply;           /* close with reply, or release ownership if NULL */
};
static void modal_step(enum modal_event event, struct modal_payload p);
static void catch_input_region(struct bar *b);
static int question_active(void);

static void desktop_wait_button(uint32_t state);
static uint64_t desktop_wait_pressed;

#define SCROLL_STEP 15.0

static int wheel_steps(double *remainder, double delta)
{
    *remainder += delta;
    int steps = (int)(*remainder / SCROLL_STEP);
    *remainder -= steps * SCROLL_STEP;
    return steps;
}

/* Pointer: clicks on the window list, with an arrow over the bar. */
static struct wl_seat_devices seat_dev;
static struct bar *pointer_bar;
static struct wl_surface *pointer_surface;
static int pointer_outside;
static double pointer_x, pointer_y;
static struct wl_cursor_state cursor;
static struct zwp_relative_pointer_manager_v1 *relative_mgr;
static struct zwp_relative_pointer_v1 *relative;
/* The overlays: the input method's bar at the bottom (with the notices of
 * mode and volume), the questions in the middle (which program opens a file,
 * whether to start one again), the notifications at the top right, the quick
 * control popover, the on-screen keyboard, and the graphical session's waiting
 * panel behind app windows. They use the bars' scaled bold font and follow the
 * focused window's screen unless pinned. */
struct overlay {
    const char *ns;             /* the layer surface's namespace */
    void (*render)(void);       /* draws it anew: configured, the scale changed */
    uint32_t anchor;            /* the edges it is at; none: in the middle */
    int margin;                 /* from them, logical pixels */
    int passive;                /* display only: no pointer input */
    int below_windows;          /* use the bottom layer instead of the overlay layer */
    struct wl_layer_output l;
    struct wl_output *output;   /* the screen asked for; NULL: labwc's choice */
    struct wl_output *pin;      /* the screen it stays on; NULL: the focused window's */
    uint32_t scale120;
    int32_t excl;               /* last committed exclusive zone */
    int excl_set, mapped;       /* excl committed; at least one buffer committed after configure */
    struct wl_shm_buf bufs[2];  /* persistent double-buffered SHM slots */
    struct wl_shm_frame frame;  /* while it is drawn: the frame, bw x bh, and font */
    uint32_t *px;
    int bw, bh, cw, ch;
    const struct panel_font *font;
};
static struct overlay ime_bar, question, notes_ovl, launcher_ovl, desktop_wait, osk_ovl, quick_ovl;
/* Every overlay, for the loops that go over them all. */
static struct overlay *const overlays[] = {
    &ime_bar, &question, &notes_ovl, &launcher_ovl, &desktop_wait, &osk_ovl, &quick_ovl
};

static void pointer_reset(void)
{
    struct wl_surface *was = pointer_surface;
    if (pointer_bar) { pointer_bar->corner_attempt = 0; pointer_bar->wheel = 0; }
    if (was && was == launcher_ovl.l.surf) launcher_wheel(0);
    pointer_bar = NULL;
    pointer_surface = NULL;
    middle_pressed_win = NULL;
    desktop_wait_pressed = 0;
    pointer_outside = 0;
    if (was && was == question.l.surf) {
        question_scroll = 0;
        if (question_hover_key) {
            question_hover_key = 0;
            if (question.l.surf) question_dirty = 1;
        }
    }
    if (was && was == osk_ovl.l.surf) osk_input_clear(0, 1);
    if (was && was == quick_ovl.l.surf) quick_drag_cancel();
}

static struct {
    int32_t id;
    struct wl_surface *surface;
    double x, y;
} touch_tap = { .id = -1 };

static void touch_lost(void)
{
    osk_input_clear(1, 1);
    quick_drag_cancel();
    touch_tap.id = -1;
    touch_tap.surface = NULL;
}

/* l and its parts gone; a pointer on it is on none (a leave for these
 * proxies may not arrive). */
static void layer_destroy(struct wl_layer_output *l)
{
    if (l->surf && l->surf == osk_ovl.l.surf) {
        osk_input_clear(0, 0);
        osk_input_clear(1, 0);
    }
    if (l->surf && l->surf == quick_ovl.l.surf) quick_drag_cancel();
    if (l->surf && pointer_surface == l->surf) {
        if (pointer_surface == question.l.surf) { question_scroll = 0; question_hover_key = 0; }
        pointer_surface = NULL;
        pointer_reset();
    }
    if (l->surf && touch_tap.surface == l->surf) { touch_tap.id = -1; touch_tap.surface = NULL; }
    wl_layer_surface_close(l);
}

/* surf takes pointer input only in the box (x, y, w, h): none when it is empty. */
static void input_region(struct wl_surface *surf, int x, int y, int w, int h)
{
    struct wl_region *region = wl_compositor_create_region(layer_globals.compositor);
    if (!region) return;
    if (w > 0 && h > 0) wl_region_add(region, x, y, w, h);
    wl_surface_set_input_region(surf, region);
    wl_region_destroy(region);
}

static void overlay_hover(struct wl_surface *s, double x, double y);

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)p; (void)time;
    pointer_x = wl_fixed_to_double(x);
    pointer_y = wl_fixed_to_double(y);
    if (pointer_surface) overlay_hover(pointer_surface, pointer_x, pointer_y);
#ifdef CORNER_TEST_MOTION
    if (pointer_bar) {
        printf("corner-pointer %u %.3f %.3f\n", pointer_bar->name, pointer_x, pointer_y);
        fflush(stdout);
    }
#endif
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                          wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    pointer_surface = s;
    uint32_t scale = 120;
    for (struct bar *b = bars; s && b; b = b->next) {
        if (b->l.surf == s) { pointer_bar = b; scale = b->l.scale120; }
        if (b->catcher.surf == s) { pointer_outside = 1; scale = b->l.scale120; }
    }
    for (size_t i = 0; s && i < sizeof overlays / sizeof *overlays; i++)
        if (s == overlays[i]->l.surf) scale = overlays[i]->scale120;
    pointer_motion(data, p, 0, x, y);
    static const char *const names[] = { "left_ptr", "default", NULL };
    wl_cursor_apply(&cursor, layer_globals.shm, p, serial, scale, names);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    (void)data; (void)p; (void)serial;
    if (s == pointer_surface) pointer_reset();
}

#ifndef SEAT_CLIENT
#define SEAT_CLIENT "/usr/local/bin/locachy-seat"
#endif
/* A managed window of a host program on this display (locachy-seat --window
 * PROGRAM [TARGET]): the seat passes the request on to process 1, which
 * starts only programs and targets it knows. The client is run by itself,
 * no shell, in the background (a child of its own waits for it); the
 * window's start or failure shows in home and in the log. */
#ifndef LAUNCH_APP_RUN
#define LAUNCH_APP_RUN "/run/locachy/apps"
#endif
#ifndef LAUNCH_CONF_DIR
#define LAUNCH_CONF_DIR CONTAINERS_CONF
#endif

#if !defined(BAR_SEAT_SPAWN) || !defined(BAR_OVERVIEW_SPAWN)
/* path run by itself in a session of its own, its parent gone at once: the
 * bar has no child to wait for. */
static void detach_exec(const char *path, char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        const struct base_child_setup setup = { .flags = BASE_CHILD_SESSION,
            .fd = { BASE_CHILD_INHERIT, BASE_CHILD_INHERIT, BASE_CHILD_INHERIT } };
        _exit(base_child_spawn(path, argv, &setup) < 0 ? 1 : 0);
    }
    int status;
    if (pid < 0 || base_child_wait(pid, 0, 0, &status) < 0)
        say("locachy-bar: cannot start %s: %s", path, strerror(errno));
    else if (status != 0)
        say("locachy-bar: cannot start %s", path);
}
#endif

#ifndef BAR_SEAT_SPAWN
static void seat_spawn(char *const argv[]) { detach_exec(SEAT_CLIENT, argv); }
#define BAR_SEAT_SPAWN seat_spawn
#endif

static void window_open(const char *program, const char *target)
{
    char *argv[] = { "locachy-seat", "--window", (char *)program, (char *)target, NULL };
    BAR_SEAT_SPAWN(argv);
}

static void container_open(const char *name, int own_tor)
{
    char *argv_plain[] = { "locachy-seat", "--open", (char *)name, NULL };
    char *argv_tor[] = { "locachy-seat", "--open", "--own-tor", (char *)name, NULL };
    BAR_SEAT_SPAWN(own_tor ? argv_tor : argv_plain);
}

static int launch_window_capable(const char *name)
{
    const struct base_native_program *native = base_native_find(name);
    return native && !(native->flags & BASE_NATIVE_DIRECT_ONLY) && access(native->binary, X_OK) == 0 &&
           (!native->argument || access(native->argument, X_OK) == 0);
}

static int keys_link; /* the seat's link (defined with the keyboards below) */

static void tablet_toggle_send(void)
{
    if (keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "tablet", "toggle", NULL });
}

/* A status block clicked: bluetui / mixer directly, tablet toggle, or its settings page. */
static void status_open(enum panel_block id)
{
    const char *program = "settings", *page = NULL;
    switch (id) {
    case PANEL_BLOCK_VOLUME: program = "mixer"; break; /* no target */
    case PANEL_BLOCK_BLUETOOTH:
        if (rc_has("service_bluetooth") && launch_window_capable("bluetooth")) program = "bluetooth";
        else page = "devices";
        break;
    case PANEL_BLOCK_NETWORK: page = "network"; break;
    case PANEL_BLOCK_BATTERY: page = "power"; break;
    case PANEL_BLOCK_TIME: page = "date-time"; break;
    case PANEL_BLOCK_TABLET: tablet_toggle_send(); return;
    case PANEL_BLOCK_OSK: osk_bar_toggle(); return;
    default: return;
    }
    window_open(program, page);
}

#ifndef OVERVIEW
#define OVERVIEW "/usr/local/bin/locachy-overview"
#endif

#ifndef BAR_OVERVIEW_SPAWN
static void overview_spawn(void)
{
    char *argv[] = { "locachy-overview", NULL };
    detach_exec(OVERVIEW, argv);
}
#define BAR_OVERVIEW_SPAWN overview_spawn
#endif

static int bar_click(struct bar *b, double lx, double ly, uint32_t button, uint32_t state)
{
    if (!b || ly < 0 || ly >= b->l.h) {
        if (button == BTN_MIDDLE) middle_pressed_win = NULL;
        return 0;
    }
    double x = lx * wl_layer_scale(&b->l) / 120.0;
    int middle_release = button == BTN_MIDDLE && state == WL_POINTER_BUTTON_STATE_RELEASED;
    struct window *pressed = NULL;
    if (middle_release) {
        pressed = middle_pressed_win;
        middle_pressed_win = NULL;
        if (!pressed) return 1;
    } else if (state != WL_POINTER_BUTTON_STATE_PRESSED) return 1;
    for (int i = 0; !middle_release && i < b->nstatus; i++) {
        if (x >= b->status[i].x0 && x < b->status[i].x1) {
            if (button == BTN_LEFT && b->status[i].id == PANEL_BLOCK_LOCACHY) {
                quick_close();
                launcher_toggle(b);
            } else if (button == BTN_LEFT && b->status[i].id == PANEL_BLOCK_HOME) {
                launcher_close();
                quick_close();
                kill(getppid(), SIGUSR1);
            } else if (button == BTN_LEFT && b->status[i].id == PANEL_BLOCK_CLOSE) {
                launcher_close();
                quick_close();
                struct window *target = NULL, *fallback = NULL;
                for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w)) {
                    if (!w->tl.activated || w->tl.minimized) continue;
                    fallback = w;
                    for (int k = 0; k < w->tl.noutputs; k++) {
                        if (w->tl.outputs[k] == b->output) { target = w; break; }
                    }
                    if (target) break;
                }
                if (!target) target = fallback;
                if (target) {
                    zwlr_foreign_toplevel_handle_v1_close(target->tl.handle);
                    if (display) wl_display_flush(display);
                }
            } else if (button == BTN_LEFT && b->status[i].id == PANEL_BLOCK_VOLUME) {
                launcher_close();
                if (quick_shown) quick_close();
                else quick_open(b);
            } else if (button == BTN_MIDDLE && b->status[i].id == PANEL_BLOCK_VOLUME) {
                launcher_close();
                quick_close();
                window_open("mixer", NULL);
            } else if (button == BTN_LEFT && b->status[i].id == PANEL_BLOCK_OSK) {
                launcher_close();
                osk_bar_toggle();
            } else if (button == BTN_LEFT) {
                launcher_close();
                quick_close();
                status_open(b->status[i].id);
            }
            return 1;
        }
    }
    if (!middle_release) { launcher_close(); quick_close(); } /* the window list takes the click too */
    for (int i = 0; i < b->nbuttons; i++) {
        const struct bar_button *hit = &b->buttons[i];
        if (!(x >= hit->x0 && x < hit->x1) || (middle_release && hit->win != pressed)) continue;
        if (hit->win) {
            if (button == BTN_MIDDLE && !middle_release) middle_pressed_win = hit->win;
            else click(hit->win, button);
        } else if (button == BTN_LEFT && hit->overview) BAR_OVERVIEW_SPAWN();
        else if (button == BTN_LEFT && hit->tray[0]) tray_activate(hit->tray);
        else if (button == BTN_LEFT && hit->step) { b->first += hit->step; bars_dirty = 1; }
        return 1;
    }
    return 1;
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state)
{
    (void)data; (void)p; (void)serial; (void)time;
    struct wl_surface *s = pointer_surface;
    if (s && s == osk_ovl.l.surf && button == BTN_LEFT) {
        osk_pointer_event(state == WL_POINTER_BUTTON_STATE_PRESSED ? 0 : 2, pointer_x, pointer_y);
        return;
    }
    if (question.l.surf) {
        middle_pressed_win = NULL;
        if (state == WL_POINTER_BUTTON_STATE_PRESSED && (button == BTN_LEFT || button == BTN_RIGHT)) {
            if (s && s == question.l.surf) question_click(pointer_x, pointer_y, button);
            else question_outside_click();
        }
        return;
    }
    if (s && s == quick_ovl.l.surf) {
        if (button == BTN_LEFT) {
            if (state == WL_POINTER_BUTTON_STATE_PRESSED) quick_press(pointer_x, pointer_y, 0);
            else quick_release(pointer_x, pointer_y);
        } else if (button == BTN_RIGHT && state == WL_POINTER_BUTTON_STATE_PRESSED) {
            quick_close();
        }
        return;
    }
    if (state == WL_POINTER_BUTTON_STATE_PRESSED &&
        (pointer_outside || (s && (s == launcher_ovl.l.surf || s == notes_ovl.l.surf)))) {
        if (s && s == launcher_ovl.l.surf) launcher_click(pointer_y, button);
        else if (pointer_outside) { launcher_close(); quick_close(); } /* outside clicks only close popups */
        else notes_click(pointer_y, button);
        return;
    }
    if (button == BTN_LEFT && s && s == desktop_wait.l.surf) {
        desktop_wait_button(state);
        return;
    }
    bar_click(pointer_bar, pointer_x, pointer_y, button, state);
}

/* The wheel over a bar scrolls its window list, an entry a notch. */
static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)data; (void)p; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL && axis != WL_POINTER_AXIS_HORIZONTAL_SCROLL) return;
    double delta = wl_fixed_to_double(value);
    if (pointer_surface && pointer_surface == osk_ovl.l.surf && osk.vis != OSK_HIDDEN) {
        uint32_t s120 = wl_layer_scale(&osk_ovl.l);
        int px_delta = (int)(delta * (double)(s120 > 0 ? s120 : 120) / 120.0 * 3.0);
        if (px_delta == 0) px_delta = delta > 0 ? 1 : -1;
        if (osk_scroll_strip(&osk, px_delta)) render_osk();
    } else if (question.l.surf) { if (pointer_surface && pointer_surface == question.l.surf) question_wheel(delta); }
    else if (pointer_surface && pointer_surface == launcher_ovl.l.surf) launcher_wheel(delta);
    else if (pointer_bar) {
        int steps = wheel_steps(&pointer_bar->wheel, delta);
        if (steps) {
            pointer_bar->first = base_clamp(pointer_bar->first + steps, 0, MAX_ENTRIES);
            bars_dirty = 1;
        }
    }
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion,
    .button = pointer_button, .axis = pointer_axis,
};

/* Touch: multi-touch on OSK; slider drag on quick controls; tap as left click elsewhere. */
static void touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *s,
                       int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)t; (void)serial; (void)time;
    if (!s) return;
    double lx = wl_fixed_to_double(x), ly = wl_fixed_to_double(y);
    if (osk_touch_event(0, s, id, lx, ly)) return;
    if (touch_tap.id >= 0) return;
    touch_tap.id = id;
    touch_tap.surface = s;
    touch_tap.x = lx;
    touch_tap.y = ly;
    if (s == quick_ovl.l.surf) quick_press(lx, ly, 1);
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)t; (void)time;
    double lx = wl_fixed_to_double(x), ly = wl_fixed_to_double(y);
    if (osk_touch_event(1, NULL, id, lx, ly)) return;
    if (id != touch_tap.id) return;
    touch_tap.x = lx;
    touch_tap.y = ly;
    if (touch_tap.surface && touch_tap.surface == quick_ovl.l.surf) quick_drag(lx, ly);
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
    (void)data; (void)t; (void)serial; (void)time;
    if (osk_touch_event(2, NULL, id, 0, 0)) return;
    if (id != touch_tap.id) return;
    struct wl_surface *s = touch_tap.surface;
    double x = touch_tap.x, y = touch_tap.y;
    touch_tap.id = -1;
    touch_tap.surface = NULL;
    if (!s) return;
    if (question.l.surf) {
        if (s == question.l.surf) question_click(x, y, BTN_LEFT);
        else question_outside_click();
        return;
    }
    if (s == quick_ovl.l.surf) { quick_release(x, y); return; }
    if (s == launcher_ovl.l.surf) { launcher_click(y, BTN_LEFT); return; }
    if (s == notes_ovl.l.surf) { notes_click(y, BTN_LEFT); return; }
    if (s == desktop_wait.l.surf) {
        desktop_wait_button(WL_POINTER_BUTTON_STATE_PRESSED);
        desktop_wait_button(WL_POINTER_BUTTON_STATE_RELEASED);
        return;
    }
    for (struct bar *b = bars; b; b = b->next) {
        if (b->catcher.surf == s) { launcher_close(); quick_close(); return; }
        if (b->l.surf == s) { bar_click(b, x, y, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED); return; }
    }
}

static void touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }

static void touch_cancel(void *data, struct wl_touch *t)
{
    (void)data; (void)t;
    touch_lost();
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = touch_up, .motion = touch_motion,
    .frame = touch_frame, .cancel = touch_cancel,
};

/* Every output has its own top-left approach and cooldown. The thresholds
 * follow KWin's Edge::check/canActivate defaults: 75 ms, a 350 ms attempt,
 * 30 logical pixels to reset, and 275 ms quiet before reactivation. The
 * compositor's bounded corner-edge hold makes an internal seam reachable;
 * raw relative motion still reaches this one logical pixel while held.
 * (x, y) are surface-local logical coordinates, independent of output
 * origin, transform and fractional scale. No timer runs while idle. */
static int corner_push(struct bar *b, double x, double y, double dx, double dy, long long ms)
{
    if (x < 0 || y < 0 || x >= 1 || y >= 1 || (dx >= 0 && dy >= 0)) {
        if (x < 0 || y < 0 || x + y > 30 || dx > 0 || dy > 0) b->corner_attempt = 0;
        return 0;
    }
    if (b->corner_triggered && ms - b->corner_triggered < 350 - 75) {
        b->corner_triggered = ms; /* continued pushing postpones reactivation */
        return 0;
    }
    if (!b->corner_attempt || ms - b->corner_attempt > 350) { b->corner_attempt = ms; return 0; }
    if (ms - b->corner_attempt < 75) return 0;
    b->corner_triggered = ms;
    b->corner_attempt = 0;
    return 1;
}

static void relative_motion(void *data, struct zwp_relative_pointer_v1 *r, uint32_t hi, uint32_t lo,
                            wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t udx, wl_fixed_t udy)
{
    (void)data; (void)r; (void)udx; (void)udy;
    long long ms = (long long)(((uint64_t)hi << 32 | lo) / 1000);
    if (pointer_bar && corner_push(pointer_bar, pointer_x, pointer_y,
                                   wl_fixed_to_double(dx), wl_fixed_to_double(dy), ms)) {
        say("locachy-bar: the top left corner: the overview");
        BAR_OVERVIEW_SPAWN();
    }
}

static const struct zwp_relative_pointer_v1_listener relative_listener = { relative_motion };

/* The top left corner needs the pointer's raw motion: held at the edge, the
 * pointer moves no more there. */
static void relative_made(struct wl_pointer *p)
{
    if (!relative_mgr) return;
    relative = zwp_relative_pointer_manager_v1_get_relative_pointer(relative_mgr, p);
    if (relative) zwp_relative_pointer_v1_add_listener(relative, &relative_listener, NULL);
}

static void relative_lost(void)
{
    if (relative) { zwp_relative_pointer_v1_destroy(relative); relative = NULL; }
    pointer_reset();
}

static char toast_msg[64];
static double toast_expire;
static int toast_active;

static void bar_configure(struct wl_layer_output *l, int resized, void *data)
{
    (void)l;
    struct bar *b = data;
    if (resized) {
        b->screen_w = b->screen_h = 0;
        if (b->catch_mapped && (launcher_shown || quick_shown)) {
            catch_input_region(b);
            wl_surface_commit(b->catcher.surf);
        }
    }
    bars_dirty = 1;
}

static void destroy_bar_surface(struct bar *b)
{
    wl_shm_buf_free_pair(b->bufs);
    b->last_hash_valid = 0;
    layer_destroy(&b->l);
    if (pointer_bar == b) pointer_reset();
    b->shown = 0;
    b->corner_attempt = b->corner_triggered = 0;
    b->nbuttons = 0;
}

/* labwc closes a layer surface that has no screen to be on: when it asked
 * before the screens were up, or its screen went away. Asked again later. */
static void bar_closed(struct wl_layer_output *l, void *data)
{
    (void)l;
    struct bar *b = data;
    say("locachy-bar: the compositor closed the bar of screen %u; asking again", b->name);
    destroy_bar_surface(b);
    b->since = uptime();
}

static void bar_enter(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)surface; (void)output;
    struct bar *b = data;
    b->shown = 1;
    b->retries = 0;
}

static void bar_leave(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)data; (void)surface; (void)output;
}

static const struct wl_surface_listener bar_surface_listener = { .enter = bar_enter, .leave = bar_leave };

/* The bar's height at a scale: one and a half rows of the direct screens'
 * text there (text_px, the nearest Terminus), in logical pixels rounded up,
 * so that at the scale it is as high as theirs (or a pixel higher, where no
 * whole number of logical pixels gives theirs) and has the same fonts. */
static uint32_t bar_height(uint32_t s120)
{
    uint32_t px = (uint32_t)text_px(s120 / 120.0) * 3 / 2;
    return (px * 120 + s120 - 1) / s120;
}

static void bar_scale(struct wl_layer_output *l, void *data)
{
    struct bar *b = data;
    b->screen_w = b->screen_h = 0;
    bars_dirty = 1;
    uint32_t h = bar_height(l->scale120);
    if (h != l->requested_h) {
        b->l.requested_h = h;
        zwlr_layer_surface_v1_set_size(b->l.layer, 0, h);
        zwlr_layer_surface_v1_set_exclusive_zone(b->l.layer, (int32_t)h);
        wl_surface_commit(l->surf);
    }
}

static void create_bar_surface(struct bar *b)
{
    static const struct wl_layer_ops ops = { .configured = bar_configure, .closed = bar_closed, .scaled = bar_scale };
    uint32_t height = bar_height(120);
    b->since = uptime();
    const struct wl_layer_spec spec = { .output = b->output, .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        .ns = "locachy-bar", .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, .height = height, .exclusive = (int32_t)height,
        .flags = WL_LAYER_FRACTIONAL, .ops = &ops, .arg = b };
    if (wl_layer_surface_open(&b->l, &layer_globals, &spec) < 0) { destroy_bar_surface(b); return; }
    /* Preserve the fallback if no width is supplied in the configure. */
    b->l.requested_w = 2560;
    wl_surface_add_listener(b->l.surf, &bar_surface_listener, b);
}

/* Surfaces for the bars that need one: a new screen's, a closed one a second
 * later, and one that labwc configured but has not put on a screen after 3 s
 * (it lost it while setting up the screens at start), at most 3 times. */
static void check_bars(void)
{
    for (struct bar *b = bars; b; b = b->next) {
        if (!b->l.surf && uptime() - b->since >= 1.0) create_bar_surface(b);
        else if (b->l.surf && b->l.configured && !b->shown && uptime() - b->since >= 3.0 && b->retries < 3) {
            say("locachy-bar: the bar of screen %u is on no screen; asking again", b->name);
            b->retries++;
            destroy_bar_surface(b);
            create_bar_surface(b);
        }
    }
}

/* The screen of the focused window; NULL if none has the focus. */
static struct wl_output *focused_output(void)
{
    for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w))
        if (w->tl.activated && !w->tl.minimized && w->tl.noutputs > 0) return w->tl.outputs[0];
    return NULL;
}

static uint32_t output_scale(struct wl_output *output)
{
    if (!output && bars) output = bars->output;
    for (struct bar *b = bars; b; b = b->next)
        if (b->output == output && b->l.viewport) return b->l.scale120;
    return 120;
}

/* Logical size of output out (or the first known screen) at scale s120. */
static int output_logical_size(struct wl_output *out, uint32_t s120, int *sw, int *sh)
{
    struct bar *b = NULL;
    for (struct bar *p = bars; p; p = p->next) {
        if (p->output == out || (!out && !b)) b = p;
    }
    int lw = 0, lh = 0;
    if (b && b->l.watch.snapshot.valid) {
        const struct wl_output_snapshot *s = &b->l.watch.snapshot;
        int phys_w = (s->transform & 1) ? s->h : s->w;
        int phys_h = (s->transform & 1) ? s->w : s->h;
        if (phys_w > 0 && phys_h > 0) {
            lw = (int)(((uint64_t)phys_w * 120 + s120 - 1) / s120);
            lh = (int)(((uint64_t)phys_h * 120 + s120 - 1) / s120);
        }
    } else if (b && b->screen_w > 0 && b->screen_h > 0) {
        lw = (int)b->screen_w;
        lh = (int)b->screen_h;
    } else if (b && b->l.w > 0) {
        lw = (int)b->l.w;
        lh = lw * 9 / 16;
    }
    if (sw) *sw = lw;
    if (sh) *sh = lh;
    return lw > 0 && lh > 0;
}

static void overlay_destroy(struct overlay *o)
{
    wl_shm_frame_abort(&o->frame);
    wl_shm_buf_free_pair(o->bufs);
    o->px = NULL;
    o->excl_set = 0;
    o->mapped = 0;
    layer_destroy(&o->l);
}

static void overlay_configure(struct wl_layer_output *l, int resized, void *data)
{
    (void)l;
    struct overlay *o = data;
    if (resized || !o->mapped || (o == &osk_ovl && osk.dirty))
        o->render();
}

static void overlay_closed(struct wl_layer_output *l, void *data) { (void)l; overlay_destroy(data); }

static void overlay_scale(struct wl_layer_output *l, void *data)
{
    struct overlay *o = data;
    if (o->scale120 != l->scale120) { o->scale120 = l->scale120; o->render(); }
}

static void overlay_surface_coords(const struct overlay *o, double lx, double ly, int *px, int *py)
{
    uint32_t s120 = o->l.viewport ? o->scale120 : 120;
    *px = (int)(lx * s120 / 120.0);
    *py = (int)(ly * s120 / 120.0);
}

/* Prepare overlay o on its target screen and return its effective scale120.
 * Destroys stale surface if focus moved to another screen. */
static uint32_t overlay_prepare(struct overlay *o, struct wl_output **outp)
{
    struct wl_output *out = o->pin ? o->pin : focused_output();
    if (!out && bars) out = bars->output;
    if (o->l.surf && out && out != o->output) overlay_destroy(o);
    if (!o->l.surf) o->scale120 = output_scale(out);
    int scaled = o->l.surf ? o->l.viewport != NULL : layer_globals.scale_mgr && layer_globals.viewporter;
    if (outp) *outp = out;
    return scaled ? o->scale120 : 120;
}

/* Open/resize overlay o to logical (want_w, want_h) with exclusive zone excl,
 * and acquire its SHM frame when configured. */
static int overlay_begin_px(struct overlay *o, struct wl_output *out, uint32_t s120,
                            uint32_t want_w, uint32_t want_h, int32_t excl)
{
    if (!o->l.surf) {
        static const struct wl_layer_ops ops = { .configured = overlay_configure, .closed = overlay_closed,
            .scaled = overlay_scale };
        const struct wl_layer_spec spec = { .ns = o->ns, .output = out, .anchors = o->anchor,
            .layer = o->below_windows ? ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM : ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
            .keyboard = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE,
            .exclusive = excl, .width = want_w, .height = want_h,
            .margin = { o->margin, o->margin, o->margin, o->margin },
            .flags = WL_LAYER_FRACTIONAL | (o->passive ? WL_LAYER_NO_INPUT : 0), .ops = &ops, .arg = o };
        if (wl_layer_surface_open(&o->l, &layer_globals, &spec) < 0) return 0;
        o->output = out;
        o->excl = excl;
        o->excl_set = 1;
        o->mapped = 0;
    } else if (want_w != o->l.requested_w || want_h != o->l.requested_h) {
        o->l.configured = 0;
        o->mapped = 0;
        o->l.requested_w = want_w;
        o->l.requested_h = want_h;
        zwlr_layer_surface_v1_set_size(o->l.layer, want_w, want_h);
        if (excl >= 0 && (!o->excl_set || excl != o->excl)) {
            zwlr_layer_surface_v1_set_exclusive_zone(o->l.layer, excl);
            o->excl = excl;
            o->excl_set = 1;
        }
        wl_surface_commit(o->l.surf);
        if (display) wl_display_flush(display);
        return 0;
    } else if (excl >= 0 && (!o->excl_set || excl != o->excl)) {
        zwlr_layer_surface_v1_set_exclusive_zone(o->l.layer, excl);
        o->excl = excl;
        o->excl_set = 1;
    }
    if (!o->l.configured) { if (display) wl_display_flush(display); return 0; }
    o->bw = wl_scale_pixels((int)o->l.w, s120);
    o->bh = wl_scale_pixels((int)o->l.h, s120);
    if (o->bw <= 0 || o->bh <= 0 || !bar_frame_begin(&o->frame, &o->l, o->bufs, o->bw, o->bh)) return 0;
    o->px = o->frame.px;
    return 1;
}

/* Ready to draw o, rows cells high and cols wide (0: as wide as the screen,
 * anchored left and right), on its pinned screen or the focused window's:
 * 1 with o's buffer to draw into, or 0
 * (its surface, or its new size, is asked for; drawn when configured). */
static int overlay_begin(struct overlay *o, int cols, int rows, uint32_t bg)
{
    if (!layer_globals.compositor || !layer_globals.layer_shell) return 0;
    struct wl_output *out = NULL;
    uint32_t s120 = overlay_prepare(o, &out);
    int row = text_px(s120 / 120.0);
    o->font = panel_font(row, 1);
    panel_font_size(o->font, &o->cw, &o->ch);
    if (!o->font) { o->cw = row / 2; o->ch = row; }
    uint32_t want_w = cols ? ((uint32_t)(cols * o->cw) * 120 + s120 - 1) / s120 : 0;
    uint32_t want_h = ((uint32_t)(rows * o->ch) * 120 + s120 - 1) / s120;
    if (!overlay_begin_px(o, out, s120, want_w, want_h, cols == 0 ? -1 : 0)) return 0;
    panel_fill(o->px, o->bw, o->bh, o->bw, 0, 0, o->bw, o->bh, bg);
    return 1;
}

static void overlay_end(struct overlay *o)
{
    wl_shm_frame_end(&o->frame, NULL);
    o->px = NULL;
    o->mapped = 1;
    wl_display_flush(display);
}

/* cols 0: to the right edge. */
static void ovl_fill(struct overlay *o, int col, int row, int cols, int rows, uint32_t argb)
{
    panel_fill(o->px, o->bw, o->bh, o->bw, col * o->cw, row * o->ch,
               cols ? cols * o->cw : o->bw, rows * o->ch, argb);
}

static void ovl_text(struct overlay *o, int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    panel_text(o->px, o->bw, o->bh, o->bw, col * o->cw, row * o->ch, s, fg, bg, o->font);
}

/* These overlays use native Wayland hit testing, not the framebuffer hit map. */
static void overlay_list_draw(struct overlay *o, struct ui_list *list)
{
    int first, end;
    ui_list_visible(list, &first, &end);
    for (int i = first; i < end; i++) {
        int selected = i == list->selected, row = list->area.row + i - list->top;
        if (selected) ovl_fill(o, 0, row, 0, 1, OVL_SEL);
        list->draw(i, (struct ui_rect){ .row = row }, selected, o);
    }
}

static int overlay_list_at(const struct ui_list *list, int row)
{
    int r = row - list->area.row, item = list->top + r;
    return r >= 0 && r < list->area.rows && item < list->count &&
           (!list->heading_of || !list->heading_of(item, list->arg)) ? item : -1;
}

/* Evdev bindings are physical here, not dependent on the active XKB layout.
 * Scroll selection only for a keyboard move; hovering must not snap a list
 * already scrolled by the wheel. */
static int overlay_list_key(struct ui_list *list, int code, int page, int *dirty)
{
    int key = code == KEY_UP ? K_UP : code == KEY_DOWN ? K_DOWN : code == KEY_HOME ? K_BOL :
              code == KEY_END ? K_EOL : code == KEY_PAGEUP ? K_PGUP : code == KEY_PAGEDOWN ? K_PGDN : 0;
    if (!key || (!page && key != K_UP && key != K_DOWN)) return 0;
    struct ui_list nav = *list;
    nav.area.rows = 0;
    nav.page_rows = page;
    ui_list_step(&nav, &(struct ui_input){ .key = key });
    int old = list->selected, top = list->top, rows = list->area.rows;
    list->selected = nav.selected;
    if (rows && (old != nav.selected || old < top || old >= top + rows))
        ui_scroll_to_entry_arg(nav.selected, list->count, rows, &list->top, list->heading_of, list->arg);
    *dirty |= old != nav.selected || top != list->top;
    return 1;
}

/* The width of text in cells (2 for a wide character): the same at any size. */
static int overlay_cells(const char *s)
{
    const struct panel_font *f = panel_font(TEXT_H, 1);
    int cw = 0, ch = 0;
    panel_font_size(f, &cw, &ch);
    return f && cw > 0 ? panel_text_width(s, f) / cw : (int)strlen(s);
}

/* The input method's bar: shown only while composing, or for a notice. */
static void render_bot_bar(void);
static struct overlay ime_bar = {
    .ns = "locachy-ime", .render = render_bot_bar, .passive = 1,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
              ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};
static int bot_ime_shown;

static int ime_overlay_active(void)
{
    char row1[64], row2[64];
    return ime_mode() != IME_MODE_RAW && ime_get_overlay(row1, row2, sizeof row1);
}

static void render_bot_bar(void)
{
    char row1[512], row2[512];
    int ime_act = ime_get_overlay(row1, row2, sizeof row1);
    if (osk.vis != OSK_HIDDEN) {
        osk_set_ime_overlay(&osk, ime_mode_label(), ime_act ? row1 : "", ime_act ? row2 : "");
        if (osk.dirty) render_osk();
        ime_act = 0; /* OSK renders Rime preedit & candidates; ime_bar only shows toasts */
    }
    struct overlay *o = &ime_bar;
    if (toast_active && uptime() >= toast_expire) toast_active = 0;
    if (!ime_act && !toast_active) {
        bot_ime_shown = 0;
        if (o->l.surf) { overlay_destroy(o); wl_display_flush(display); }
        return;
    }
    int second_row = ime_act && row2[0];
    if (!overlay_begin(o, 0, 1 + second_row, ime_act ? OVL_BG : 0)) return;
    bot_ime_shown = ime_act != 0;
    if (ime_act) {
        ovl_text(o, 1, 0, row1, OVL_FG1, OVL_BG);
        if (second_row) ovl_text(o, 1, 1, row2, OVL_FG2, OVL_BG);
    } else {
        int cols = o->bw / o->cw, tw = panel_text_width(toast_msg, o->font) / o->cw;
        int tcol = cols > tw ? (cols - tw) / 2 : 0;
        ovl_fill(o, tcol, 0, tw, 1, TOAST_BG);
        ovl_text(o, tcol, 0, toast_msg, OVL_FG1, TOAST_BG);
    }
    overlay_end(o);
}

/* The keyboards (evdev), each with its layout. */
#define MAX_KBDS 8
static int kbds[MAX_KBDS];
static int nkbds;
static int kbd_layout[MAX_KBDS];
static volatile sig_atomic_t sig_regrab, sig_release, sig_reload, active = 1;
static void set_grab(int on);
static void overlays_follow(int redraw);

/* Virtual keyboard + XKB keymap handling. A virtual keyboard for each
 * keyboard layout in use, the system's first: a keyboard with a keymap of its
 * own (keyboards.conf, keys.c) types through its layout's, as sway gives each
 * keyboard its keymap; the seat sends the focused client the keymap and
 * modifiers of the keyboard a key comes from. Each layout's xkb state has the
 * keys of its keyboards and the modifier keys held on all of them, as that
 * layout's key of the same role (Shift on one keyboard, 2 on another); the
 * locks are one (share_locks). */
#define MAX_LAYOUTS 8
#define ROLE_NUM 64 /* Num Lock, besides keys.c's KEYS_* roles */
#define NROLES 7
struct layout {
    char names[4][128]; /* layout, model, variant, options: keys.c's table's */
    struct xkb_keymap *map;
    struct xkb_state *st;
    int keymap_fd, keymap_sent;
    size_t keymap_len;
    struct zwp_virtual_keyboard_v1 *vkbd; /* kept when the layout is made again */
    xkb_mod_mask_t sent[3];               /* the modifiers last sent: depressed, latched, locked */
    xkb_layout_index_t sent_group;
    int sent_valid;
    uint8_t fed[KEY_MAX + 1];  /* presses in st, by keycode */
    uint8_t down[KEY_MAX + 1]; /* presses passed on to vkbd, by keycode */
    unsigned char role[256];   /* each key's modifier role */
    int role_key[NROLES];      /* the layout's first key of each role */
};
static struct xkb_context *xkb_ctx;
static struct layout layouts[MAX_LAYOUTS];
static int nlayouts, active_layout, cur_layout; /* the seat's; the last key's keyboard's */
/* The dead keys while the keyboard is the input method's: libxkbcommon's
 * compose for the locale, as the programs would have them. */
static struct xkb_compose_state *compose_st;
static struct zwp_virtual_keyboard_v1 *text_vkbd;
static int input_epoch;
static void reset_keyboard_state(void);
static void clear_virtual_keys(void);

/* Caps Lock locked, as the keyboard's xkb state has it. */
static int caps_locked(void)
{
    struct xkb_state *st = layouts[cur_layout].st;
    return st && xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
}

/* Layout l, its keymap from the X names (missing: us, pc105), as labwc would
 * make it from them; 0, or -1 when it cannot be made. */
static int layout_init(struct layout *l, const char *const names[4])
{
    struct xkb_rule_names rmlvo = {
        .rules = "evdev",
        .layout = names[0] && names[0][0] ? names[0] : "us",
        .model = names[1] && names[1][0] ? names[1] : "pc105",
        .variant = names[2],
        .options = names[3],
    };
    struct xkb_keymap *map = xkb_ctx ? xkb_keymap_new_from_names(xkb_ctx, &rmlvo, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    struct xkb_state *st = map ? xkb_state_new(map) : NULL;
    char *str = map ? xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    size_t size = str ? strlen(str) + 1 : 0;
    int fd = st && str ? base_memfd_sealed("locachy-xkb", size, str) : -1;
    free(str);
    if (fd < 0) {
        xkb_state_unref(st);
        xkb_keymap_unref(map);
        return -1;
    }
    for (int i = 0; i < 4; i++) snprintf(l->names[i], sizeof l->names[i], "%s", names[i] ? names[i] : "");
    l->map = map;
    l->st = st;
    l->keymap_fd = fd;
    l->keymap_len = size;
    l->keymap_sent = l->sent_valid = 0;
    /* The roles as keytable gives them keys.c, and Num Lock. */
    for (int code = 1; code < 256; code++) {
        struct xkb_state *press = xkb_state_new(map);
        if (!press) break;
        xkb_state_update_key(press, (xkb_keycode_t)code + 8, XKB_KEY_DOWN);
        static const struct { const char *name; enum xkb_state_component kind; int role; } mods[] = {
            { XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_DEPRESSED, KEYS_SHIFT },
            { XKB_MOD_NAME_CTRL, XKB_STATE_MODS_DEPRESSED, KEYS_CTRL },
            { XKB_MOD_NAME_ALT, XKB_STATE_MODS_DEPRESSED, KEYS_ALT },
            { XKB_MOD_NAME_LOGO, XKB_STATE_MODS_DEPRESSED, KEYS_META },
            { "Mod5", XKB_STATE_MODS_DEPRESSED, KEYS_ALTGR },
            { XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED, KEYS_CAPS },
            { XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED, ROLE_NUM },
        };
        int role = 0;
        for (size_t m = 0; m < sizeof mods / sizeof mods[0]; m++) {
            if (xkb_state_mod_name_is_active(press, mods[m].name, mods[m].kind) > 0) role |= mods[m].role;
        }
        xkb_state_unref(press);
        l->role[code] = (unsigned char)role;
        for (int r = 0; r < NROLES; r++) {
            if ((role & (1 << r)) && !l->role_key[r]) l->role_key[r] = code;
        }
    }
    return 0;
}

/* Layout l gone; its virtual keyboard stays for the next one in its place. */
static void layout_free(struct layout *l)
{
    struct zwp_virtual_keyboard_v1 *kept = l->vkbd;
    xkb_state_unref(l->st);
    xkb_keymap_unref(l->map);
    if (l->keymap_fd >= 0) close(l->keymap_fd);
    memset(l, 0, sizeof *l);
    l->keymap_fd = -1;
    l->vkbd = kept;
}

/* The layout of keyboard fd (keys.c's table for it): one there is with the
 * same names, or a new one; the system's when it cannot be made. */
static int layout_of(int fd)
{
    const char *names[4] = { keys_device_layout(fd, "layout"), keys_device_layout(fd, "model"),
                             keys_device_layout(fd, "variant"), keys_device_layout(fd, "options") };
    for (int l = 0; l < nlayouts; l++) {
        int match = 1;
        for (int i = 0; i < 4 && match; i++)
            match = strcmp(layouts[l].names[i], names[i] ? names[i] : "") == 0;
        if (match) return l;
    }
    if (nlayouts == MAX_LAYOUTS || layout_init(&layouts[nlayouts], names) < 0) {
        say("locachy-bar: cannot load keyboard layout %s; that keyboard types as the system's",
            names[0] ? names[0] : "us");
        return 0;
    }
    say("locachy-bar: a keyboard of its own layout, %s", names[0] ? names[0] : "us");
    return nlayouts++;
}

/* The layouts made again: the system's (keys.c's table: rc.conf's keymap,
 * as locachy-seat gives labwc), then each keyboard's. */
static void init_xkb(void)
{
    if (!xkb_ctx) xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!xkb_ctx) return;
    const char *names[4] = { keys_layout_name("layout"), keys_layout_name("model"), keys_layout_name("variant"),
                             keys_layout_name("options") };
    struct layout fresh;
    memset(&fresh, 0, sizeof fresh);
    if (layout_init(&fresh, names) < 0) {
        say("locachy-bar: cannot load the selected keyboard layout");
        return;
    }
    for (int l = 0; l < MAX_LAYOUTS; l++) {
        if (l < nlayouts || layouts[l].vkbd) layout_free(&layouts[l]);
    }
    fresh.vkbd = layouts[0].vkbd;
    layouts[0] = fresh;
    nlayouts = 1;
    active_layout = cur_layout = 0;
    for (int i = 0; i < nkbds; i++) kbd_layout[i] = layout_of(kbds[i]);
    const char *locale = getenv("LC_ALL");
    if (!locale || !*locale) locale = getenv("LC_CTYPE");
    if (!locale || !*locale) locale = getenv("LANG");
    struct xkb_compose_table *compose = xkb_compose_table_new_from_locale(xkb_ctx, locale && *locale ? locale : "C",
                                                                          XKB_COMPOSE_COMPILE_NO_FLAGS);
    xkb_compose_state_unref(compose_st);
    compose_st = NULL;
    if (compose) {
        compose_st = xkb_compose_state_new(compose, XKB_COMPOSE_STATE_NO_FLAGS);
        xkb_compose_table_unref(compose);
    }
}

/* Layout l's virtual keyboard, made and given its keymap when first used. */
static struct zwp_virtual_keyboard_v1 *layout_vkbd(struct layout *l)
{
    if (!l->vkbd && vkbd_mgr && layer_globals.seat)
        l->vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkbd_mgr, layer_globals.seat);
    if (l->vkbd && !l->keymap_sent && l->keymap_fd >= 0) {
        zwp_virtual_keyboard_v1_keymap(l->vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, l->keymap_fd, (uint32_t)l->keymap_len);
        l->keymap_sent = 1;
        l->sent_valid = 0;
    }
    return l->vkbd;
}

static void layout_send_mods(struct layout *y, xkb_mod_mask_t dep, xkb_mod_mask_t lat,
                             xkb_mod_mask_t lck, xkb_layout_index_t grp)
{
    zwp_virtual_keyboard_v1_modifiers(y->vkbd, dep, lat, lck, grp);
    y->sent[0] = dep; y->sent[1] = lat; y->sent[2] = lck;
    y->sent_group = grp;
    y->sent_valid = 1;
}

/* The seat's keyboard becomes layout l's, with the modifiers as they are now:
 * labwc gives the seat the virtual keyboard a key or modifiers come from. */
static struct zwp_virtual_keyboard_v1 *use_layout(int l)
{
    struct layout *y = &layouts[l];
    struct zwp_virtual_keyboard_v1 *k = y->st ? layout_vkbd(y) : NULL;
    if (!k) return NULL;
    xkb_mod_mask_t dep = xkb_state_serialize_mods(y->st, XKB_STATE_MODS_DEPRESSED);
    xkb_mod_mask_t lat = xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LATCHED);
    xkb_mod_mask_t lck = xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LOCKED);
    xkb_layout_index_t grp = xkb_state_serialize_layout(y->st, XKB_STATE_LAYOUT_EFFECTIVE);
    if (l != active_layout || !y->sent_valid || y->sent[0] != dep || y->sent[1] != lat || y->sent[2] != lck ||
        y->sent_group != grp)
        layout_send_mods(y, dep, lat, lck, grp);
    active_layout = l;
    return k;
}

/* The seat's layout's keymap again (after text typed with keymaps of its
 * own), and its modifiers. */
static void restore_passthrough_keymap(void)
{
    struct layout *y = &layouts[active_layout];
    if (!y->st) return;
    y->keymap_sent = 0;
    if (layout_vkbd(y)) use_layout(active_layout);
}

/* A key of a keyboard of layout l, down or up: into l's state; a modifier
 * held also as its role's key into the other layouts' states (the locks: see
 * share_locks). Each state counts the presses of a key (the same keycode on
 * two keyboards). */
static void feed(struct layout *y, int code, int down)
{
    if (!y->st || code < 1 || code > KEY_MAX) return;
    if (down ? y->fed[code]++ == 0 : (y->fed[code] && --y->fed[code] == 0))
        xkb_state_update_key(y->st, (xkb_keycode_t)code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
}

static void feed_key(int l, int code, int down)
{
    feed(&layouts[l], code, down);
    int role = code > 0 && code < 256 ? layouts[l].role[code] & (KEYS_SHIFT | KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR) : 0;
    for (int m = 0; role && m < nlayouts; m++)
        for (int r = 0; m != l && r < NROLES; r++)
            if ((role & (1 << r)) && layouts[m].role_key[r]) feed(&layouts[m], layouts[m].role_key[r], down);
}

static int layout_locks(int l)
{
    struct xkb_state *st = layouts[l].st;
    if (!st) return 0;
    return (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0 ? KEYS_LOCK_CAPS : 0) |
           (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED) > 0 ? KEYS_LOCK_NUM : 0);
}

static void layout_apply_locks(struct layout *y, int locks)
{
    struct xkb_state *st = y->st;
    if (!st) return;
    xkb_mod_mask_t locked = xkb_state_serialize_mods(st, XKB_STATE_MODS_LOCKED), was = locked;
    static const struct { const char *name; int lock; } mods[] = {
        { XKB_MOD_NAME_CAPS, KEYS_LOCK_CAPS }, { XKB_MOD_NAME_NUM, KEYS_LOCK_NUM },
    };
    for (size_t i = 0; i < sizeof mods / sizeof mods[0]; i++) {
        xkb_mod_index_t k = xkb_keymap_mod_get_index(y->map, mods[i].name);
        if (k == XKB_MOD_INVALID) continue;
        if (locks & mods[i].lock) locked |= 1u << k;
        else locked &= ~(1u << k);
    }
    if (locked != was)
        xkb_state_update_mask(st, xkb_state_serialize_mods(st, XKB_STATE_MODS_DEPRESSED),
                              xkb_state_serialize_mods(st, XKB_STATE_MODS_LATCHED), locked,
                              xkb_state_serialize_layout(st, XKB_STATE_LAYOUT_DEPRESSED),
                              xkb_state_serialize_layout(st, XKB_STATE_LAYOUT_LATCHED),
                              xkb_state_serialize_layout(st, XKB_STATE_LAYOUT_LOCKED));
}

/*
 * The locks (Caps and Num Lock, KEYS_LOCK_*) are process 1's, one state for
 * every program (keys.c). The bar starts from them when it is given the
 * keyboards after holding none ("keys LOCKS": the seat taken back, the
 * first keyboard plugged in again), keeps them across its layouts made
 * again, and reports each change on the seat's link ("locks LOCKS"): while
 * it holds the keyboards (EVIOCGRAB) process 1 does not see the keys. labwc
 * takes them from its virtual keyboard's modifiers (labwc-locachy's
 * keyboard-locks.patch), the keyboards' LEDs with them. -1: not known (no
 * keyboards).
 */
static int bar_locks = -1;
static int keys_link; /* the seat's link (defined with the keyboards below) */

/* locks in every layout's state, and Caps Lock to the input method. */
static void layouts_take_locks(int locks)
{
    int caps_before = nlayouts ? !!(layout_locks(0) & KEYS_LOCK_CAPS) : -1;
    for (int m = 0; m < nlayouts; m++) layout_apply_locks(&layouts[m], locks);
    if (caps_before != !!(locks & KEYS_LOCK_CAPS)) ime_set_caps(!!(locks & KEYS_LOCK_CAPS));
}

/* The bar's locks reported on the seat's link (keys_link), for process 1. */
static void report_locks(void)
{
    char msg[16];
    int len = snprintf(msg, sizeof msg, "locks%c%d", 0, bar_locks);
    if (keys_link >= 0 && bar_locks >= 0) control_send(keys_link, msg, (size_t)len, NULL, 0);
}

/* The locks process 1 gave with the keyboards: the layouts' and, while the
 * seat is the bar's, labwc's (the seat's layout's virtual keyboard). */
static void take_given_locks(int locks)
{
    bar_locks = locks;
    layouts_take_locks(locks);
    if (active && nlayouts && layout_vkbd(&layouts[active_layout])) {
        use_layout(active_layout);
        wl_display_flush(display);
    }
}

/* The keys text is typed on: letters and digits only. Applications go by the
 * key as well as by the character the keymap gives it, and Esc, Enter, Tab,
 * Backspace... have meanings of their own (Chromium drops a character typed
 * on Esc). */
static const uint8_t text_keys[] = {
    KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
    KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P,
    KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L,
    KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M,
};
#define NTEXT_KEYS ((int)sizeof text_keys)

static void vkbd_type_utf8(const char *s)
{
    if (!text_vkbd || !s || !s[0]) return;
    int epoch = input_epoch, ncps = 0;
    uint32_t cps[128];
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s);
    while (p < end && ncps < 120) cps[ncps++] = base_utf8_decode(&p, end);
    /* Clear depressed/latched modifiers on layout virtual keyboards before
     * typing via text_vkbd: once text_vkbd is already the seat's keyboard,
     * wlroots drops redundant zero modifiers on text_vkbd, leaving a held
     * Ctrl (e.g. Ctrl+1..0 candidate pick) active while text_vkbd presses
     * KEY_1..KEY_0. */
    for (int l = 0; l < nlayouts; l++) {
        struct layout *y = &layouts[l];
        if (!y->vkbd || !y->st || (y->sent_valid && !y->sent[0] && !y->sent[1])) continue;
        layout_send_mods(y, 0, 0, xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LOCKED),
                         xkb_state_serialize_layout(y->st, XKB_STATE_LAYOUT_EFFECTIVE));
    }
    for (int base = 0; base < ncps && epoch == input_epoch; base += NTEXT_KEYS) {
        int n = ncps - base < NTEXT_KEYS ? ncps - base : NTEXT_KEYS;
        char map[8192];
        size_t len = (size_t)snprintf(map, sizeof map,
            "xkb_keymap {\n  xkb_keycodes \"(unnamed)\" {\n    minimum = 8;\n    maximum = 255;\n");
        for (int i = 0; i < n; i++)
            len += (size_t)snprintf(map + len, sizeof map - len, "    <K%d> = %d;\n", i, text_keys[i] + 8);
        len += (size_t)snprintf(map + len, sizeof map - len,
            "  };\n  xkb_types \"(unnamed)\" { include \"complete\" };\n"
            "  xkb_compatibility \"(unnamed)\" { include \"complete\" };\n  xkb_symbols \"(unnamed)\" {\n");
        for (int i = 0; i < n; i++)
            len += (size_t)snprintf(map + len, sizeof map - len, "    key <K%d> { [ U%04X ] };\n", i, cps[base + i]);
        len += (size_t)snprintf(map + len, sizeof map - len, "  };\n};\n");
        int fd = base_memfd_sealed("locachy-xkb-utf8", len + 1, map);
        if (fd < 0) continue;
        zwp_virtual_keyboard_v1_keymap(text_vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)(len + 1));
        zwp_virtual_keyboard_v1_modifiers(text_vkbd, 0, 0, 0, 0);
        uint32_t t = (uint32_t)base_monotonic_ms();
        for (int i = 0; i < n; i++) {
            zwp_virtual_keyboard_v1_key(text_vkbd, t, text_keys[i], WL_KEYBOARD_KEY_STATE_PRESSED);
            zwp_virtual_keyboard_v1_key(text_vkbd, t, text_keys[i], WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        wl_display_roundtrip(display);
        close(fd);
    }
    if (epoch == input_epoch) {
        /* Restore the active layout's keymap and locks without re-sending
         * depressed modifiers (such as Ctrl still held after Ctrl+1..0); if a
         * key is forwarded later, use_layout() sends the live modifiers first. */
        struct layout *y = &layouts[active_layout];
        if (y->st) {
            y->keymap_sent = 0;
            if (layout_vkbd(y))
                layout_send_mods(y, 0, 0, xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LOCKED),
                                 xkb_state_serialize_layout(y->st, XKB_STATE_LAYOUT_EFFECTIVE));
        }
    }
    wl_display_flush(display);
}

/* Evdev keyboard monitoring & EVIOCGRAB */
static uint8_t kbd_down[MAX_KBDS][KEY_MAX + 1];
static uint8_t kbd_forwarded[MAX_KBDS][KEY_MAX + 1]; /* the layout it went through, + 1; 0: not passed on */
static uint8_t kbd_caps[MAX_KBDS][KEY_MAX + 1]; /* this press is Caps (JIS: Shift+Eisu), through its release */
static uint8_t kbd_dropping[MAX_KBDS]; /* its queue overflowed: dropping up to the next SYN_REPORT */
static int grabbed, want_grab;
static int keys_down;
static int shift, ctrl, alt, meta, altgr; /* altgr: right Alt where the layout makes it AltGr */

static void update_xkb_modifiers(void)
{
    struct xkb_state *st = layouts[cur_layout].st;
    int mods = wl_xkb_effective_mods(st);
    shift = !!(mods & KEYS_SHIFT);
    ctrl = !!(mods & KEYS_CTRL);
    alt = !!(mods & KEYS_ALT);
    meta = !!(mods & KEYS_META);
    altgr = st && xkb_state_mod_name_is_active(st, "Mod5", XKB_STATE_MODS_EFFECTIVE) > 0;
}

/* The keyboard is the bar's in the input method's modes; in direct input too
 * while a keyboard types in a layout not the system's, else the compositor
 * would give it the system's; and while the launcher is up. */
static int grab_wanted(void)
{
    if (launcher_shown || quick_shown || question_active()) return 1;
    for (int i = 0; i < nkbds; i++) {
        if (kbd_layout[i] != 0) return 1;
    }
    return ime_mode() != IME_MODE_RAW;
}

/* The keyboard's owner as grab_wanted has it: now, or at the last key's release. */
static void regrab(void)
{
    want_grab = grab_wanted();
    if (keys_down == 0) set_grab(want_grab);
}

static void reset_keyboard_state(void)
{
    input_epoch++;
    clear_virtual_keys();
    for (int l = 0; l < nlayouts; l++) {
        struct layout *y = &layouts[l];
        for (int code = 1; code <= KEY_MAX; code++) {
            if (y->fed[code]) xkb_state_update_key(y->st, (xkb_keycode_t)code + 8, XKB_KEY_UP);
        }
        memset(y->fed, 0, sizeof y->fed);
        xkb_state_update_mask(y->st, 0, 0, xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LOCKED), 0, 0, 0);
    }
    memset(kbd_down, 0, sizeof kbd_down);
    memset(kbd_caps, 0, sizeof kbd_caps);
    keys_down = 0;
    if (compose_st) xkb_compose_state_reset(compose_st);
    update_xkb_modifiers();
}

static int release_forwarded_key(int layout, unsigned int code)
{
    if (layout < 0 || !layouts[layout].down[code] || --layouts[layout].down[code] != 0 || !layouts[layout].vkbd)
        return 0;
    zwp_virtual_keyboard_v1_key(use_layout(layout), (uint32_t)base_monotonic_ms(), code, WL_KEYBOARD_KEY_STATE_RELEASED);
    return 1;
}

static void reconcile_keyboards(const int *next, int nnext)
{
    int old[MAX_KBDS], old_layout[MAX_KBDS], nold = nkbds;
    struct stat identity[MAX_KBDS];
    uint8_t held[MAX_KBDS][KEY_MAX + 1], forwarded[MAX_KBDS][KEY_MAX + 1], capkeys[MAX_KBDS][KEY_MAX + 1];
    memset(identity, 0, sizeof identity);
    for (int i = 0; i < nold; i++) fstat(kbds[i], &identity[i]);
    memcpy(old, kbds, sizeof old);
    memcpy(old_layout, kbd_layout, sizeof old_layout);
    memcpy(held, kbd_down, sizeof held);
    memcpy(forwarded, kbd_forwarded, sizeof forwarded);
    memcpy(capkeys, kbd_caps, sizeof capkeys);
    /* As process 1 lends them: its keyboards include the separate brightness,
     * audio and vendor key devices. */
    nkbds = nnext > MAX_KBDS ? MAX_KBDS : nnext;
    memcpy(kbds, next, (size_t)nkbds * sizeof *kbds);
    memset(kbd_down, 0, sizeof kbd_down);
    memset(kbd_forwarded, 0, sizeof kbd_forwarded);
    memset(kbd_caps, 0, sizeof kbd_caps);
    memset(kbd_dropping, 0, sizeof kbd_dropping);
    int changed = nold != nkbds, removed[MAX_KBDS] = { 0 }, kept[MAX_KBDS] = { 0 };
    for (int i = 0; i < nold; i++) {
        int found = 0;
        for (int j = 0; j < nkbds; j++) {
            struct stat current;
            if (old[i] == kbds[j] && fstat(kbds[j], &current) == 0 &&
                identity[i].st_dev == current.st_dev && identity[i].st_ino == current.st_ino &&
                identity[i].st_rdev == current.st_rdev) {
                memcpy(kbd_down[j], held[i], sizeof held[i]);
                memcpy(kbd_forwarded[j], forwarded[i], sizeof forwarded[i]);
                memcpy(kbd_caps[j], capkeys[i], sizeof capkeys[i]);
                kbd_layout[j] = old_layout[i];
                kept[j] = found = 1;
                break;
            }
        }
        if (!found) removed[i] = changed = 1;
    }
    for (int j = 0; j < nkbds; j++) {
        if (!kept[j]) kbd_layout[j] = layout_of(kbds[j]);
    }
    for (int i = 0; i < nold; i++) {
        if (!removed[i]) continue;
        for (int code = 1; code <= KEY_MAX; code++) {
            if (held[i][code]) feed_key(old_layout[i], code, 0);
            release_forwarded_key(forwarded[i][code] - 1, (unsigned int)code);
        }
    }
    update_xkb_modifiers();
    if (changed && layouts[active_layout].vkbd) {
        restore_passthrough_keymap();
        wl_display_flush(display);
    }
    if (changed) say("locachy-bar: watching %d keyboard and function-key devices", nkbds);
    keys_down = 0;
    for (int i = 0; i < nkbds; i++) {
        for (int code = 1; code <= KEY_MAX; code++) keys_down += kbd_down[i][code];
        ioctl(kbds[i], EVIOCGRAB, grabbed ? (void *)1 : NULL);
    }
    want_grab = grab_wanted();
    if (keys_down == 0 && active && grabbed != want_grab) {
        set_grab(want_grab);
    }
}

/* The keyboards process 1 lends with the seat, passed on by seat
 * (LOCACHY_BAR_KEYS): the bar opens no input device itself, so what process
 * 1 revokes when it takes the seat back (EVIOCREVOKE, which also ends a
 * grab) the bar can no longer read. */
static int keys_link = -1;

/* The seat owns the waiting state. This surface and any press that began on
 * it belong to exactly one generation; an update never reuses either. */
static uint64_t desktop_wait_generation;
static int desktop_wait_x, desktop_wait_y, desktop_wait_w, desktop_wait_h;
static void render_desktop_wait(void);
static struct overlay desktop_wait = {
    .ns = "locachy-desktop-wait", .render = render_desktop_wait, .below_windows = 1,
};

static void render_desktop_wait(void)
{
    struct overlay *o = &desktop_wait;
    if (!active || !desktop_wait_generation) return;
    if (!o->pin) {
        /* Keep the chosen output until it goes away, even if a window gets
         * the focus. Without a focused window, prefer the oldest global. */
        o->pin = focused_output();
        if (!o->pin) {
            const struct bar *first = NULL;
            for (const struct bar *b = bars; b; b = b->next) {
                if (!first || b->name < first->name) first = b;
            }
            if (!first) return;
            o->pin = first->output;
        }
    }
    const char *title = _("Graphical Session"), *waiting = _("Waiting for applications");
    const char *close_label = _("Close"), *hint = _("Ctrl+Q: close");
    int cols = 30, title_cols = overlay_cells(title), waiting_cols = overlay_cells(waiting);
    int button_cols = overlay_cells(close_label) + 4, hint_cols = overlay_cells(hint);
    const int widths[] = { title_cols, waiting_cols, button_cols, hint_cols };
    for (size_t i = 0; i < sizeof widths / sizeof *widths; i++) {
        if (widths[i] + 4 > cols) cols = widths[i] + 4;
    }
    if (!overlay_begin(o, cols, 8, OVL_BG)) return;

    int col = (cols - button_cols) / 2, row = 4;
    ovl_text(o, (cols - title_cols) / 2, 1, title, OVL_FG1, OVL_BG);
    ovl_text(o, (cols - waiting_cols) / 2, 2, waiting, OVL_FG2, OVL_BG);
    ovl_fill(o, col, row, button_cols, 1, TOAST_BG);
    ovl_text(o, col + 2, row, close_label, OVL_FG1, TOAST_BG);
    ovl_text(o, (cols - hint_cols) / 2, 6, hint, OVL_FG2, OVL_BG);

    /* Only the Close button takes pointer input. Use the same logical box
     * for hit testing, also during Wayland's implicit button grab. */
    desktop_wait_x = col * o->cw * o->l.w / o->bw;
    desktop_wait_y = row * o->ch * o->l.h / o->bh;
    desktop_wait_w = ((col + button_cols) * o->cw * o->l.w + o->bw - 1) / o->bw - desktop_wait_x;
    desktop_wait_h = ((row + 1) * o->ch * o->l.h + o->bh - 1) / o->bh - desktop_wait_y;
    input_region(o->l.surf, desktop_wait_x, desktop_wait_y, desktop_wait_w, desktop_wait_h);
    overlay_end(o);
}

static void desktop_wait_set(uint64_t generation)
{
    if (!active) generation = 0;
    if (desktop_wait_generation == generation) return;
    desktop_wait_generation = generation;
    desktop_wait_pressed = 0;
    overlay_destroy(&desktop_wait);
    if (!generation) desktop_wait.pin = desktop_wait.output = NULL;
    else render_desktop_wait();
}

/* The overview is a separate Wayland client (also started by labwc), not a
 * foreign toplevel. Use the same runtime pid file and comm check it uses to
 * detect another instance, without signalling that process. */
static int desktop_wait_accepts_input(void)
{
    if (!active || sig_release || keys_link < 0 || !desktop_wait_generation ||
        launcher_shown || question_active())
        return 0;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char path[128], comm[32] = "";
    long long pid = 0;
    snprintf(path, sizeof path, "%s/locachy-overview.pid", runtime && *runtime ? runtime : "/tmp");
    if (base_read_ll(path, &pid) == 0 && pid > 0) {
        snprintf(path, sizeof path, "/proc/%lld/comm", pid);
        if (base_read_line(path, comm, sizeof comm) > 0 && strcmp(comm, "locachy-overvie") == 0) return 0;
    }
    return 1;
}

static void desktop_wait_close(void)
{
    char number[32];
    snprintf(number, sizeof number, "%" PRIu64, desktop_wait_generation);
    control_send_fields(keys_link, (const char *const[]){ "desktop-close", number, NULL });
}

static void desktop_wait_button(uint32_t state)
{
    int hit = pointer_x >= desktop_wait_x && pointer_x < desktop_wait_x + desktop_wait_w &&
              pointer_y >= desktop_wait_y && pointer_y < desktop_wait_y + desktop_wait_h;
    uint64_t pressed = desktop_wait_pressed;
    desktop_wait_pressed = 0;
    if (!hit || !desktop_wait_accepts_input()) return;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) desktop_wait_pressed = desktop_wait_generation;
    else if (state == WL_POINTER_BUTTON_STATE_RELEASED && pressed == desktop_wait_generation) desktop_wait_close();
}

/* Process 1's states of the containers for the launcher: the rows home reads
 * with base_apps (name, state, RAM, swap and error, tab separated), pushed
 * through the seat's link ("apps" ROWS) whenever one changes, and replayed
 * by the seat when the bar asks ("apps?": at its start, also after it runs a
 * new build in place). They include the states only process 1 knows:
 * opening, starting, stopping, freezing and failed. Until the first arrives,
 * and after the link has gone, the launcher reads the cgroups instead. */
#define APP_STATES_MAX 64
struct app_state {
    char name[OPEN_NAME], state[16];
};
static struct app_state app_states[APP_STATES_MAX];
static int napp_states, app_states_known;
static void launcher_refresh_states(void);

static void app_states_forget(void)
{
    napp_states = app_states_known = 0;
    if (launcher_shown) launcher_refresh_states();
}

static void app_states_query(void)
{
    if (keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "apps?", NULL });
}

static int keyboard_alive(int fd)
{
    int version;
    return ioctl(fd, EVIOCGVERSION, &version) >= 0;
}

/* fds: the keyboards lent now. One of the same device already held, and not
 * revoked, keeps its queue and state, as keys_update does in the programs; a
 * new one starts empty, as libinput drains a device it adds
 * (evdev_drain_fd). The others are closed. */
static void take_keyboards(const int *fds, int n)
{
    int next[MAX_KBDS], nnext = 0, old[MAX_KBDS], nold = nkbds, used[MAX_KBDS] = { 0 };
    memcpy(old, kbds, sizeof old);
    for (int i = 0; i < n; i++) {
        int k;
        for (k = 0; k < nold; k++) {
            if (!used[k] && input_same(old[k], fds[i]) && keyboard_alive(old[k])) break;
        }
        if (k < nold) {
            used[k] = 1;
            next[nnext++] = old[k];
            if (fds[i] != old[k]) close(fds[i]);
        } else if (nnext < MAX_KBDS) {
            struct input_event ev;
            while (read(fds[i], &ev, sizeof ev) == sizeof ev) {
            }
            next[nnext++] = fds[i];
        } else {
            close(fds[i]);
        }
    }
    reconcile_keyboards(next, nnext);
    for (int k = 0; k < nold; k++) {
        if (!used[k]) close(old[k]);
    }
}

/* seat's message: "keys [LOCKS]" and the keyboards; its end closed, none.
 * Given keyboards after none, the bar starts from the locks they come with;
 * left with none, it knows no locks until then. The others: the wait panel,
 * Caps Lock, and process 1's container states. */
static void keyboards_message(void)
{
    char msg[CONTROL_MAX];
    int fds[CONTROL_MAX_FDS], n = 0;
    int len = control_recv(keys_link, msg, sizeof msg, fds, &n);
    if (len <= 0) {
        if (len < 0 && (errno == EINTR || errno == EAGAIN)) return;
        close(keys_link);
        keys_link = -1;
        desktop_wait_set(0);
        app_states_forget();
        take_keyboards(NULL, 0);
        bar_locks = -1;
    } else if (strcmp(msg, "keys") == 0) {
        int had = nkbds, locks = len > 5 ? atoi(msg + 5) : -1;
        take_keyboards(fds, n);
        if (nkbds == 0) bar_locks = -1;
        else if (had == 0 && locks >= 0) take_given_locks(locks);
    } else {
        if (n == 0 && strcmp(msg, "desktop-wait") == 0) {
            const char *num = msg + sizeof "desktop-wait";
            int nlen = len - (int)sizeof "desktop-wait";
            uint64_t generation = 0;
            int ok = nlen > 0;
            for (int i = 0; ok && i < nlen; i++) {
                if (num[i] < '0' || num[i] > '9') ok = 0;
                else {
                    unsigned int digit = (unsigned int)(num[i] - '0');
                    if (generation > (UINT64_MAX - digit) / 10) ok = 0;
                    else generation = generation * 10 + digit;
                }
            }
            if (ok) desktop_wait_set(generation);
        } else if (n == 0 && len >= (int)sizeof "apps" && strcmp(msg, "apps") == 0 &&
                   strlen(msg + sizeof "apps") == (size_t)len - sizeof "apps") {
            /* All the states at once, in place of the last ones; invalid rows skipped. */
            struct app_state next[APP_STATES_MAX];
            int count = 0;
            for (char *line = msg + sizeof "apps"; *line && count < APP_STATES_MAX;) {
                char *end = strchr(line, '\n');
                if (end) *end++ = '\0';
                char *state = strchr(line, '\t');
                char *rest = state ? strchr(state + 1, '\t') : NULL;
                if (rest) {
                    *state++ = '\0';
                    *rest = '\0';
                    if (base_valid_app_name(line, 0) && base_app_state_valid(state)) {
                        memcpy(next[count].name, line, strlen(line) + 1);
                        memcpy(next[count].state, state, strlen(state) + 1);
                        count++;
                    }
                }
                line = end ? end : line + strlen(line);
            }
            memcpy(app_states, next, (size_t)count * sizeof *next);
            napp_states = count;
            app_states_known = 1;
            if (launcher_shown) launcher_refresh_states();
        } else if (n == 0 && strcmp(msg, "caps") == 0 && len == (int)sizeof "caps" + 1 &&
                   (msg[sizeof "caps"] == '0' || msg[sizeof "caps"] == '1')) {
            int on = msg[sizeof "caps"] == '1';
            int next = ((bar_locks >= 0 ? bar_locks : 0) & KEYS_LOCK_NUM) | (on ? KEYS_LOCK_CAPS : 0);
            take_given_locks(next);
        }
        for (int i = 0; i < n; i++) close(fds[i]);
    }
}

/* A keyboard revoked or unplugged (POLLHUP, POLLERR): the others kept. */
static void drop_dead_keyboards(void)
{
    int alive[MAX_KBDS], n = 0;
    for (int i = 0; i < nkbds; i++) {
        if (keyboard_alive(kbds[i])) alive[n++] = kbds[i];
    }
    take_keyboards(alive, n);
}

/* Each layout's keys passed on, released; its modifiers none but the locks
 * (labwc takes a virtual keyboard's locks as the seat's); the seat's layout
 * last, so that the seat keeps it. */
static void clear_virtual_keys(void)
{
    memset(kbd_forwarded, 0, sizeof kbd_forwarded);
    uint32_t t = (uint32_t)base_monotonic_ms();
    for (int n = 0; n < nlayouts; n++) {
        int l = (active_layout + 1 + n) % nlayouts;
        struct layout *y = &layouts[l];
        if (!y->vkbd) {
            memset(y->down, 0, sizeof y->down);
            continue;
        }
        for (int c = 0; c <= KEY_MAX; c++) {
            if (y->down[c]) {
                y->down[c] = 0;
                zwp_virtual_keyboard_v1_key(y->vkbd, t, (uint32_t)c, WL_KEYBOARD_KEY_STATE_RELEASED);
            }
        }
        zwp_virtual_keyboard_v1_modifiers(y->vkbd, 0, 0, y->st ? xkb_state_serialize_mods(y->st,
                                          XKB_STATE_MODS_LOCKED) : 0, 0);
        y->sent_valid = 0;
        wl_display_flush(display);
    }
}

static void set_grab(int on)
{
    /* A release arriving during acquisition must run after the whole set,
     * not ungrab its first device and leave a later one grabbed again. */
    sigset_t release, previous;
    sigemptyset(&release);
    sigaddset(&release, SIGUSR2);
    sigprocmask(SIG_BLOCK, &release, &previous);
    on = on && active; /* a configuration reload never acquires a released seat */
    if (!on) clear_virtual_keys();
    if (grabbed != on) {
        for (int i = 0; i < nkbds; i++) {
            ioctl(kbds[i], EVIOCGRAB, on ? (void *)1 : NULL);
        }
        grabbed = on;
    }
    sigprocmask(SIG_SETMASK, &previous, NULL);
}

/* Consumed keys while grabbing (Chinese IME via zwp_input_method_v2, launcher,
 * volume/brightness) do not reach labwc's input handlers; report activity so
 * the compositor's idle-lock and blank timers wake and reset. */
static void report_activity(void)
{
    static uint32_t last;
    uint32_t now = (uint32_t)base_monotonic_ms();
    if (keys_link < 0 || !active || !grabbed || (last && now - last < 2000)) return;
    last = now ? now : 1;
    control_send(keys_link, "activity", 8, NULL, 0);
}


/* The signals wake the main loop through a pipe: it may wait without a
 * timeout, and a signal between keyboard_signals and poll would otherwise
 * wait for the next event. */
static int wake_pipe[2] = { -1, -1 };

static void wake(void)
{
    int saved = errno;
    if (wake_pipe[1] >= 0 && write(wake_pipe[1], "", 1) < 0) {
    }
    errno = saved;
}

/* locachy-seat: the seat has been released (home is on the screen). */
static void on_sigusr2(int sig)
{
    (void)sig;
    for (int i = 0; i < nkbds; i++) {
        ioctl(kbds[i], EVIOCGRAB, NULL);
    }
    grabbed = 0;
    sig_release = 1;
    active = 0;
    wake();
}

/* locachy-seat: the seat is back. */
static void on_sigusr1(int sig)
{
    (void)sig;
    sig_regrab = 1;
    active = 1;
    wake();
}

/* Settings may change the layouts, or the input method's packages, while a
 * direct program owns the seat. Reloading configuration does not grant the
 * bar ownership of its input. */
static void on_sighup(int sig)
{
    (void)sig;
    sig_reload = 1;
    wake();
}

/* The signals locachy-seat sends the bar: SIGHUP, SIGUSR1, SIGUSR2. */
static sigset_t *seat_signal_set(sigset_t *set)
{
    sigemptyset(set);
    sigaddset(set, SIGHUP);
    sigaddset(set, SIGUSR1);
    sigaddset(set, SIGUSR2);
    return set;
}

static void register_keyboard_signals(void)
{
    if (wake_pipe[0] < 0 && pipe2(wake_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        say("locachy-bar: no wake pipe: %s", strerror(errno));
    }
    signal(SIGUSR2, on_sigusr2);
    signal(SIGUSR1, on_sigusr1);
    signal(SIGHUP, on_sighup); /* settings changes configuration, not seat ownership */
    /* The seat's signals, held while the previous image ran this one
     * (bar_exec), come now, to these handlers. */
    sigset_t seat_signals;
    sigprocmask(SIG_UNBLOCK, seat_signal_set(&seat_signals), NULL);
}

/*
 * Updating in place. A system update builds locachy-bar again (pacman's
 * hook: locachy-pkg rebuild) while this one runs, as when Chinese Pinyin is
 * installed into a system whose bar was built without the input method. On
 * settings' SIGHUP, when the file it was started from is another file
 * (linking writes a new one) or changed since, the bar runs it in its own
 * place (bar_exec: execv, so the same PID, which locachy-seat supervises,
 * the same argv and environment), once no chooser, question, notification
 * or composition is on the screen, and the file is EXE_SETTLE seconds old
 * (not one being linked). /proc/self/exe is read once, at the start: later
 * it names the running image, even after its file was replaced. Unchanged,
 * a SIGHUP only reloads, as before.
 *
 * What goes across: the seat's link (LOCACHY_BAR_KEYS, as the seat gave it)
 * and the keyboards it lent with their locks, the listening sockets (OPEN_SOCKET,
 * BAR_SOCKET: no request is refused meanwhile, a waiting one is taken
 * after), whether the seat is released; the seat's signals are held until
 * the new image has its handlers. What is closed first: no keyboard stays
 * grabbed, no key held through the virtual keyboard, Rime's user data
 * saved, D-Bus and Wayland requests flushed. What the new image makes again:
 * its Wayland objects (the bars, overlays and virtual keyboard: labwc
 * destroys the old ones as the connection closes), the tray's watcher and
 * the notification server on each bus (StatusNotifierItems register again
 * when the watcher reappears, as the specification has them do). The bar
 * holds no clipboard. The input method starts in direct input.
 */
#define EXE_SETTLE 2
static char exe_path[4096]; /* the file it was started from */
static struct stat exe_stat;
static int exe_known, exec_wanted, bar_inherited;
static char **bar_argv;

static void exe_record(char **argv)
{
    bar_argv = argv;
    ssize_t n = readlink("/proc/self/exe", exe_path, sizeof exe_path - 1);
    exe_known = n > 0 && (exe_path[n] = '\0', stat(exe_path, &exe_stat) == 0);
}

/* The file at exe_path, an executable, is not the one started. */
static int exe_changed(void)
{
    struct stat now;
    if (!exe_known || stat(exe_path, &now) != 0 || !S_ISREG(now.st_mode) || access(exe_path, X_OK) != 0) {
        return 0;
    }
    return now.st_dev != exe_stat.st_dev || now.st_ino != exe_stat.st_ino ||
           now.st_mtim.tv_sec != exe_stat.st_mtim.tv_sec || now.st_mtim.tv_nsec != exe_stat.st_mtim.tv_nsec;
}

/* What locachy-seat gave the bar (LOCACHY_BAR_KEYS: its link for the
 * keyboards), and what its previous image left it (bar_exec): the keyboards
 * it held, whether the seat was released. After init_xkb. */
static void bar_inherit(void)
{
    const char *link = getenv("LOCACHY_BAR_KEYS");
    keys_link = link && *link ? atoi(link) : -1;
    unsetenv("LOCACHY_BAR_KEYS");
    if (keys_link < 3) {
        keys_link = -1;
        say("locachy-bar: no keyboards from seat (LOCACHY_BAR_KEYS): key_ime and the volume keys do nothing");
    } else {
        fcntl(keys_link, F_SETFD, FD_CLOEXEC);
    }
    if (getenv("LOCACHY_BAR_RELEASED")) active = 0;
    unsetenv("LOCACHY_BAR_RELEASED");
    const char *list = getenv("LOCACHY_BAR_KEYBOARDS");
    int fds[MAX_KBDS], n = 0;
    for (const char *p = list; p && *p && n < MAX_KBDS;) {
        char *end;
        long fd = strtol(p, &end, 10);
        if (end == p) break;
        if (fd >= 3 && fd <= INT32_MAX && fcntl((int)fd, F_SETFD, FD_CLOEXEC) == 0) fds[n++] = (int)fd;
        p = *end == ',' ? end + 1 : end;
    }
    unsetenv("LOCACHY_BAR_KEYBOARDS");
    if (n) take_keyboards(fds, n);
    const char *locks = getenv("LOCACHY_BAR_LOCKS");
    if (n && locks && *locks) { /* the previous image's: restore_passthrough_keymap gives them to labwc */
        bar_locks = atoi(locks) & (KEYS_LOCK_CAPS | KEYS_LOCK_NUM);
        layouts_take_locks(bar_locks);
    }
    unsetenv("LOCACHY_BAR_LOCKS");
}

static void osk_config_reload(void);

static void keyboard_signals(void)
{
    if (sig_release) {
        desktop_wait_set(0);
        quick_close();
        sig_release = 0;
        reset_keyboard_state();
        /* Acknowledge the release so locachy-seat stops waiting immediately
         * instead of sleeping for a fixed timeout. */
        if (!active) {
            if (bar_locks >= 0) report_locks();
            else if (keys_link >= 0) control_send(keys_link, "released", 8, NULL, 0);
        }
    }
    if (sig_regrab || sig_reload) {
        int hup = sig_reload, resumed = sig_regrab;
        sig_regrab = sig_reload = 0;
        if (hup && exe_changed()) exec_wanted = 1; /* bar_exec, once nothing is shown */
        if (hup) {
            base_window_owner_invalidate();
            osk_config_reload();
        }
        reset_keyboard_state();
        base_language_reload();
        ime_reload(); /* Chinese Pinyin installed or removed (settings) */
        panel_fonts_reload(); /* and the CJK fonts it requires */
        keys_reload();
        ime_width_reload();
        init_xkb();
        if (bar_locks >= 0) layouts_take_locks(bar_locks); /* the new layouts keep the locks */
        if (active) restore_passthrough_keymap();
        if (resumed && keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "desktop-wait?", NULL });
        if (hup && theme_reload && theme_reload()) overlays_follow(1);
        for (struct bar *b = bars; b; b = b->next) b->last_hash_valid = 0;
        bars_dirty = 1;
        want_grab = grab_wanted();
        set_grab(want_grab);
    }
}

static int translate_code(int fd, int code)
{
    switch (code) {
    case KEY_UP:       return K_UP;
    case KEY_DOWN:     return K_DOWN;
    case KEY_LEFT:     return K_LEFT;
    case KEY_RIGHT:    return K_RIGHT;
    case KEY_PAGEUP:   return K_PGUP;
    case KEY_PAGEDOWN: return K_PGDN;
    case KEY_HOME:     return K_BOL;
    case KEY_END:      return K_EOL;
    case KEY_DELETE:   return K_DEL;
    case KEY_KPENTER:  return '\n';
    }
    if (ctrl && !alt && !shift && code >= KEY_1 && code <= KEY_0) {
        return K_CTRL_0 + (code == KEY_0 ? 0 : code - KEY_1 + 1);
    }
    int c = keys_device_char(fd, code, shift); /* the keyboard's key table's, as in the direct programs */
    if (ctrl && (((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || (c >= '[' && c <= '_'))) {
        return c & 0x1F;
    }
    if (caps_locked() && ((c | 0x20) >= 'a' && (c | 0x20) <= 'z')) {
        c ^= 0x20; /* xkb's Lock: letters only */
    }
    return c;
}

/* Labwc does not bind key_ime_width_cn: these keys type as usual outside
 * Chinese mode, and match the first level of the typing keyboard's layout. */
static int width_key(int l, int code)
{
    struct layout *y = &layouts[l];
    xkb_keycode_t key = (xkb_keycode_t)code + 8;
    const xkb_keysym_t *syms = NULL;
    int n = y->st ? xkb_keymap_key_get_syms_by_level(y->map, key, xkb_state_key_get_layout(y->st, key), 0, &syms) : 0;
    int mods = (ctrl ? KEYS_CTRL : 0) | (alt ? KEYS_ALT : 0) |
               (shift ? KEYS_SHIFT : 0) | (meta ? KEYS_META : 0);
    return n == 1 && ime_width_match(syms[0], mods);
}

static void notice(const char *msg)
{
    snprintf(toast_msg, sizeof toast_msg, "%s", msg);
    toast_expire = uptime() + 0.8;
    toast_active = 1;
    render_bars(); /* the input method mode */
    render_bot_bar();
    wl_display_flush(display);
}

/*
 * Opening: xdg-open in a container asks here (OPEN_SOCKET, SOCK_SEQPACKET,
 * "open TARGET" or "with CONTAINER TARGET"; the answer "ok CONTAINER" or
 * "error WHY"). The target opens in the container of the user's rule for its
 * type (open.c), the only one that can open it, or the one the user picks in
 * the chooser (no rule and several candidates, or the rule "ask"). Folders
 * go to home's file manager. One request is served at a time.
 */
#ifndef OPEN_DIR
#define OPEN_DIR "/run/locachy/open"
#endif
#define OPEN_SOCKET OPEN_DIR "/socket"
#define CHOICES 24

static int open_fd = -1;
static struct {
    int client;               /* the waiting xdg-open; -1: no chooser */
    int from_root, from_isolated, from_archive;
    char target[4096], type[128], from[OPEN_NAME];
    char names[CHOICES][OPEN_NAME];
    char labels[CHOICES][160]; /* cached per item */
    char rule[OPEN_NAME];      /* explicit default for choose.type */
    int has_rule;
    int more;
} choose = { .client = -1 };
static void render_chooser(void);
static struct overlay question = { .ns = "locachy-open", .render = render_chooser };
#define CH_COLS 72
#define CH_ROW_FIRST 2
static void chooser_row_draw(int i, struct ui_rect r, int selected, void *arg);
static struct ui_list choices = { .area = { .row = CH_ROW_FIRST }, .draw = chooser_row_draw };

static void open_as_user(int on)
{
    setfsgid(on ? 1000 : 0);
    setfsuid(on ? 1000 : 0);
}

/* open_shared, as the user: 1 when path is in a shared folder, else why not. */
static int shared_as_user(const char *path, char *why, size_t size)
{
    open_as_user(1);
    int shared = open_shared(path, why, size);
    open_as_user(0);
    return shared;
}

/* A listening SEQPACKET socket at path (base_unix_listen): the previous
 * image's (env names its number, bar_exec), or a new one with mode, the
 * parents in dirs made first. Non-blocking, so that a client gone between
 * poll and accept never holds the loop. -1 if none, said with the reason. */
static int listen_socket(const char *env, const char *path, mode_t mode, const char *const *dirs)
{
    const char *value = getenv(env);
    int fd = value && *value ? atoi(value) : -1, listening = 0;
    unsetenv(env);
    struct sockaddr_un address;
    socklen_t length = sizeof address, size = sizeof listening;
    if (fd >= 3 && fcntl(fd, F_SETFD, FD_CLOEXEC) >= 0) {
        if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &size) == 0 && listening &&
            getsockname(fd, (struct sockaddr *)&address, &length) == 0 && address.sun_family == AF_UNIX &&
            strncmp(address.sun_path, path, sizeof address.sun_path) == 0 && access(path, F_OK) == 0) {
            bar_inherited++;
            return fd;
        }
        close(fd);
    }
    for (const char *const *d = dirs; d && *d; d++) mkdir(*d, 0755);
    fd = base_unix_listen(path, SOCK_SEQPACKET, mode);
    if (fd < 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
        say("locachy-bar: cannot listen on %s: %s", path, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

/* Containers connect to it: everyone may (0666). */
static void open_listen(void)
{
    static const char *const dirs[] = { "/run/locachy", OPEN_DIR, NULL };
    open_fd = listen_socket("LOCACHY_BAR_OPEN_FD", OPEN_SOCKET, 0666, dirs);
}

static int accept_request(int fd, char *buf, size_t size, size_t min, int timeout_ms)
{
    int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client < 0) return -1;
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    const struct base_packet_spec spec = { .min_bytes = min, .max_bytes = size - 1,
        .deadline = &deadline, .flags = BP_STRICT_CMSG };
    const struct iovec iov = { buf, size - 1 };
    ssize_t n = base_packet_recvv(client, &iov, 1, NULL, &spec, NULL);
    if (n < 0) {
        close(client);
        return -1;
    }
    buf[n] = '\0';
    return client;
}

static int known_container(const char *name)
{
    char names[CHOICES][OPEN_NAME];
    for (int i = open_containers(names, CHOICES) - 1; i >= 0; i--)
        if (strcmp(names[i], name) == 0) return 1;
    return 0;
}

static void answer(int client, const char *fmt, const char *arg)
{
    char reply[512];
    int n = snprintf(reply, sizeof reply, fmt, arg);
    if (n > 0) base_packet_send(client, reply, (size_t)(n < (int)sizeof reply ? n : (int)sizeof reply - 1),
                                NULL, 0, MSG_DONTWAIT);
    close(client);
}

#ifndef BAR_APP_COMMAND
#define BAR_APP_COMMAND "/usr/local/bin/locachy-app"
#endif

/* locachy-app ACTION NAME [TARGET], in the background, its output in the
 * container's log. -1 if it cannot be run. */
static int run_app_mode(const char *action, int own_tor, const char *name, const char *target)
{
    char log[256];
    snprintf(log, sizeof log, "%s/%.63s.log", LAUNCH_APP_RUN, name);
    int out = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    int dest = out >= 0 ? out : BASE_CHILD_INHERIT;
    if (out < 0) say("locachy-bar: cannot open %s: %s; using inherited output", log, strerror(errno));
    const struct base_child_setup setup = { .fd = { BASE_CHILD_NULL, dest, dest }, .flags = BASE_CHILD_SESSION,
        .env_name = "LOCACHY_WAYLAND_DISPLAY", .env_value = "locachy-0" };
    char *argv[] = { "locachy-app", (char *)action, (char *)name, (char *)target, NULL, NULL };
    if (own_tor) {
        argv[2] = "--own-tor";
        argv[3] = (char *)name;
        argv[4] = (char *)target;
    }
    pid_t pid = base_child_spawn(BAR_APP_COMMAND, argv, &setup);
    if (out >= 0) close(out);
    return pid < 0 ? -1 : 0;
}

static int bar_needs_own_tor(const char *name);
static void ask_own_tor_target(int client, const char *name, const char *target);

#ifndef BAR_CONTROL_SOCKET
#define BAR_CONTROL_SOCKET "/run/user/0/locachy-control.sock"
#endif

static void deliver_app(int client, const char *name, const char *target, int own_tor)
{
    say("locachy-bar: open %s (%s) from %s in %s%s", target, choose.type, choose.from, name,
        own_tor ? " (own Tor)" : "");
    if (run_app_mode("open", own_tor, name, target) < 0) {
        answer(client, "error cannot run locachy-app%s", "");
        return;
    }
    int fd = base_unix_connect(BAR_CONTROL_SOCKET, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL);
    if (fd >= 0) {
        char raise[96];
        int n = snprintf(raise, sizeof raise, "raise %s", name);
        if (n > 0 && (size_t)n < sizeof raise) base_packet_send(fd, raise, (size_t)n, NULL, 0, MSG_DONTWAIT);
        close(fd);
    }
    answer(client, "ok %s", name);
}
/* Whether name is one of what open type (open_candidates). */
static int opens_type(const char *name, const char *type)
{
    char names[CHOICES][OPEN_NAME];
    for (int i = open_candidates(type, names, CHOICES) - 1; i >= 0; i--) {
        if (strcmp(names[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* locachy-app open NAME TARGET, in the background; then the window to the
 * front (raise: not the tray, not the question, since the program may not
 * have shown the file yet). user_picked is set when the person chose NAME in
 * the bar's chooser, in files, or by a rule in open.conf. */
static void deliver(int client, const char *name, int user_picked)
{
    char spec[256], *argv[16], why[512];
    /* A framebuffer program: home opens it, on its own screen, as root. Only
     * one whose .desktop file opens the type: a request (any container can
     * send one) never has its file run by the terminal or the like. A
     * container's path is the host's only in the shared folders. The
     * document viewer as it is installed opens in a window of its own on
     * this display instead (process 1's, as root as in home). */
    int words = open_program(name, choose.target, spec, sizeof spec, argv, 16);
    if (words) {
        char real[PATH_MAX];
        const char *binary_name = strrchr(argv[0], '/');
        const struct base_native_program *native = words == 2 && binary_name ? base_native_find(binary_name + 1) : NULL;
        if (native && (native->target != BASE_NATIVE_FILE || strcmp(native->binary, argv[0]))) native = NULL;
        open_as_user(1);
        int shared = choose.target[0] != '/' || open_shared(choose.target, why, sizeof why);
        int preview = 0;
        if (!shared && choose.from_archive && native && strcmp(native->program, "archive") != 0) {
            /* A private preview from the managed root archive window to view/edit,
             * resolved as the user without expanding cache-directory symlinks. */
            char home[PATH_MAX], dirs[256], base[PATH_MAX], canonical[PATH_MAX];
            struct stat st;
            open_user_dirs(home, sizeof home, dirs, sizeof dirs);
            int n = home[0] && realpath(home, canonical)
                ? snprintf(base, sizeof base, "%s/" ARCHIVE_PREVIEW_DIR "/", canonical) : -1;
            preview = n > 0 && n < (int)sizeof base && realpath(choose.target, real) &&
                      strncmp(real, base, (size_t)n) == 0 && stat(real, &st) == 0 && S_ISREG(st.st_mode) &&
                      base_native_validate(native, real, 0);
        }
        open_as_user(0);
        if (!opens_type(name, choose.type)) {
            say("locachy-bar: refused %s (%s) from %s with %s: it does not open that", choose.target,
                choose.type, choose.from, name);
            answer(client, "error %s does not open files of this type", name);
        } else if (!shared && !preview) {
            answer(client, "error %s", why);
        } else if (preview || (native && choose.target[0] == '/' && base_native_validate(native, choose.target, 0))) {
            say("locachy-bar: open %s (%s) from %s with %s in a window", choose.target, choose.type, choose.from,
                name);
            window_open(native->program, preview ? real : choose.target);
            answer(client, "ok %s", name);
        } else if (open_in_home(name, choose.target) < 0) {
            answer(client, "error cannot ask home to open it%s", "");
        } else {
            say("locachy-bar: open %s (%s) from %s with %s in home", choose.target, choose.type, choose.from, name);
            kill(getppid(), SIGUSR1); /* locachy-seat asks for home */
            answer(client, "ok home%s", "");
        }
        return;
    }
    if (!known_container(name)) {
        answer(client, "error there is no container %s", name);
        return;
    }
    if (!user_picked && !opens_type(name, choose.type)) {
        say("locachy-bar: refused %s (%s) from %s with %s: it does not open that", choose.target,
            choose.type, choose.from, name);
        answer(client, "error %s does not open files of this type", name);
        return;
    }
    /* A container sees the shared folders only; a host program sees the home,
     * unless an isolated container sent the path. */
    if (choose.target[0] == '/' && (choose.from_isolated || !open_host(name)) &&
        !shared_as_user(choose.target, why, sizeof why)) {
        answer(client, "error %s", why);
        return;
    }
    if (bar_needs_own_tor(name)) {
        ask_own_tor_target(client, name, choose.target);
        return;
    }
    deliver_app(client, name, choose.target, 0);
}

/*
 * Starting a program again: asked on the screen when a container runs with no
 * window and nothing of it in the tray shows one (or its tray item does not
 * within 3 s). Only the user knows whether the program shows its window to a
 * second start (one copy at a time, as QQ or WeChat) or starts a second copy;
 * Enter runs locachy-app again, Esc leaves it.
 */
static struct {
    char name[OPEN_NAME], why[96], target[4096];
    int pending, shown, own_tor, client, wait_release;
    double until;               /* shown by then, or dropped */
    char watch[OPEN_NAME];      /* a tray item was asked for a window of it */
    double watch_until;
} again = { .client = -1 };

static int question_active(void)
{
    return choose.client >= 0 || again.shown || again.pending;
}

static int bar_needs_own_tor(const char *name)
{
    char events[PATH_MAX + 128];
    container_events(name, events, sizeof events);
    return own_tor_needed(LAUNCH_CONF_DIR, events, name);
}

static void ask_own_tor_target(int client, const char *name, const char *target)
{
    modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = client, .name = name, .target = target });
}

/* One question at a time: the user opening a container (replace) puts its
 * question in place of another; a tray item that brought no window does
 * not take the place of one on the screen. */
static void ask_again(const char *name, const char *why, int replace)
{
    if ((again.shown || again.pending) &&
        (again.client >= 0 || strcmp(again.name, name) == 0 || (again.shown && !replace))) return;
    modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1, .name = name, .why = why });
}

static void watch_window(const char *name)
{
    snprintf(again.watch, sizeof again.watch, "%s", name);
    again.watch_until = uptime() + 3.0;
}

static void close_again(void)
{
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" });
}

/* Each turn: a tray item that did not bring a window, a question to show
 * (once the shared display is on the screen), one to drop. */
static void again_tick(void)
{
    if (again.watch[0] && uptime() >= again.watch_until) {
        struct tray *t = tray_find(again.watch);
        if (t && t->has_window_ids && !tray_has_window(t)) {
            ask_again(again.watch, N_("Its tray item did not show a window."), 0);
        }
        again.watch[0] = '\0';
    }
    if (!(again.pending || again.shown)) return;
    if (!active) {
        close_again(); /* home or the lock took the seat: no queued confirmation survives */
        return;
    }
    if (again.client >= 0) {
        struct pollfd peer = { .fd = again.client, .events = POLLIN };
        if (poll(&peer, 1, 0) > 0 && (peer.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            modal_step(MODAL_PEER_GONE, (struct modal_payload){ .kind = MODAL_WARNING });
            return;
        }
    }
    if (uptime() > again.until) {
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error timed out" });
        return;
    }
    if (keys_down == 0) again.wait_release = 0;
    if (again.pending && !again.shown && choose.client < 0)
        modal_step(MODAL_SHOW, (struct modal_payload){ .kind = MODAL_WARNING });
}

/*
 * The bar's own socket (BAR_SOCKET, root only, SOCK_SEQPACKET): labwc-control
 * asks "show NAME" for a container with no window; "ok WHAT" (its tray item
 * was asked for one, or the user is asked about starting it again) or
 * "error WHY".
 */
#ifndef BAR_SOCKET
#define BAR_SOCKET "/run/user/0/locachy-bar.sock"
#endif
static int bar_fd = -1;

static void bar_listen(void)
{
    bar_fd = listen_socket("LOCACHY_BAR_FD", BAR_SOCKET, 0600, NULL);
}

static void bar_request(void)
{
    char request[96], ids[1][OPEN_WINDOW_ID];
    int client = accept_request(bar_fd, request, sizeof request, 6, 100);
    if (client < 0) return;
    const char *name = request + 5;
    if (strncmp(request, "show ", 5) != 0 || !known_container(name)) {
        answer(client, "error no container %s", name);
    } else if (tray_activate(name) == 0) {
        answer(client, "ok from the tray of %s", name);
    } else if (open_vm(name)) {
        answer(client, "error no window of %s is open", name);
    } else if (open_window_ids(name, ids, 1) == 0) {
        answer(client, "error %s has no .desktop file to match its windows", name);
    } else {
        ask_again(name, N_("Nothing of it is in the tray to show one."), 1);
        answer(client, "ok asking whether to start %s again", name);
    }
}


static void chooser_copy(const struct base_open_choice *choice)
{
    choose.more = !choice->all;
    choices.area.rows = choices.count = (int)choice->count + choose.more;
    choices.selected = 0;
    choose.has_rule = choice->rule == OPEN_RULE_CONTAINER && choice->preferred;
    snprintf(choose.rule, sizeof choose.rule, "%s", choose.has_rule ? choice->preferred : "");
    for (int i = 0; i < (int)choice->count; i++) {
        snprintf(choose.names[i], sizeof choose.names[i], "%s", choice->items[i].name);
        snprintf(choose.labels[i], sizeof choose.labels[i], "%s", choice->items[i].label);
    }
}

static void chooser_row_draw(int i, struct ui_rect r, int selected, void *arg)
{
    const struct overlay *o = arg;
    char line[256], fit[160];
    int more = choose.more && i == choices.count - 1;
    if (more) {
        snprintf(line, sizeof line, " %2d  %s", i + 1, _("Other container..."));
    } else {
        int is_default = choose.has_rule && strcmp(choose.rule, choose.names[i]) == 0;
        panel_text_fit(fit, sizeof fit, choose.labels[i], 52 * o->cw, o->font);
        int pad = 52 - (o->cw > 0 ? panel_text_width(fit, o->font) / o->cw : 0);
        snprintf(line, sizeof line, " %2d  %s%*s %s ", i + 1, fit, pad > 0 ? pad : 0, "",
                 is_default ? _("default") : "");
    }
    ovl_text(arg, 0, r.row, line, more && !selected ? OVL_FG2 : OVL_FG1, selected ? OVL_SEL : OVL_BG);
}

static const int question_keys[] = { KEY_ENTER, KEY_A, KEY_ESC };
enum { CH_BUTTONS = sizeof question_keys / sizeof *question_keys, CH_BUTTON_WIDTH = CH_COLS / CH_BUTTONS };

static void question_buttons(struct overlay *o, const char *confirm, const char *middle)
{
    const char *labels[] = { confirm, middle, _("Esc: cancel") };
    int row = again.shown ? 6 : CH_ROW_FIRST + choices.count + 1;
    for (int i = 0; i < CH_BUTTONS; i++) {
        if (!labels[i]) continue;
        int col = i * CH_BUTTON_WIDTH + 1;
        int hovered = question_hover_key == question_keys[i];
        uint32_t bg = hovered ? WIN_ON : TOAST_BG;
        char fit[160];
        panel_text_fit(fit, sizeof fit, labels[i], (CH_BUTTON_WIDTH - 4) * o->cw, o->font);
        ovl_fill(o, col, row, CH_BUTTON_WIDTH - 2, 1, bg);
        ovl_text(o, col + 1, row, fit, hovered ? WIN_ON_FG : OVL_FG1, bg);
    }
}

static void render_chooser(void)
{
    int rows = again.shown ? 7 : choices.count + 5;
    struct overlay *o = &question;
    if (!overlay_begin(o, CH_COLS, rows, OVL_BG)) return;
    char line[256], cut[160];
    const char *base = strrchr(choose.target, '/');
    if (again.shown) {
        int tor = again.own_tor;
        /* TRANSLATORS: %s is the container name. */
        snprintf(line, sizeof line, tor ? _("Full-system Tor is off: %s will run its own Tor.") :
                 _("%s runs without a window."), again.name);
        ovl_text(o, 1, 0, line, OVL_FG1, OVL_BG);
        ovl_text(o, 1, 1, tor ? _("Turn Tor on in settings for the host Tor firewall, or confirm here.") :
                 _(again.why), OVL_FG2, OVL_BG);
        ovl_text(o, 1, 3, tor ? _("Start it with its own user-space Tor without the host firewall?") :
                 _("Start its program again? One that runs only once shows its"), OVL_FG1, OVL_BG);
        if (!tor) ovl_text(o, 1, 4, _("window; any other starts a second copy."), OVL_FG1, OVL_BG);
        /* TRANSLATORS: Enter and Esc are keys; keep them. */
        question_buttons(o, tor ? _("Enter: start with Tor") : _("Enter: start again"), NULL);
    } else {
        panel_text_fit(cut, sizeof cut, base && base[1] ? base + 1 : choose.target, 40 * o->cw, o->font);
        /* TRANSLATORS: %s is a file name or URL. */
        snprintf(line, sizeof line, _("Open %s with:"), cut);
        ovl_text(o, 1, 0, line, OVL_FG1, OVL_BG);
        snprintf(line, sizeof line, "(%s)", choose.type);
        ovl_text(o, 1, 1, line, OVL_FG2, OVL_BG);
        overlay_list_draw(o, &choices);
        /* TRANSLATORS: Enter, A and Esc are keys; keep them. */
        question_buttons(o, _("Enter: open"), _("A: always use it"));
    }
    overlay_end(o);
}

/*
 * Notifications: org.freedesktop.Notifications on each container's bus (the
 * tray's connection). No icons, no action buttons, no sound, no history: a
 * popup at the top right of the focused window's screen, newest on top, at
 * most NOTES, each on the screen for the time its program asked (NOTE_TIME
 * if it left that to the server; until clicked if it said so or it is
 * critical), counted only while the shared display is on the screen. A click
 * runs its default action and brings the container's window; another button
 * dismisses it. A container with a notification has its buttons in the
 * window list marked until one of its windows has the focus.
 */
#define NOTES_NAME "org.freedesktop.Notifications"
#define NOTES_PATH "/org/freedesktop/Notifications"
#define NOTES 3
#define NOTE_ROWS 4
#define NOTE_COLS 40
#define NOTE_TIME 6000 /* ms */
#define NOTE_TEXT  theme_argb(THEME_FG, 0xFFD0D0D0u)
#define NOTE_LINE  theme_argb(THEME_BORDER, 0xFF3A4C68u)

struct note {
    uint32_t id;
    char container[OPEN_NAME], app[64], summary[160], body[512];
    int has_default;
    int time;        /* ms on the screen; 0: until clicked */
    double shown_at; /* 0: not on the screen yet */
};
static struct note notes[NOTES]; /* newest first */
static int nnotes;
static uint32_t next_note = 1;

static void render_notes(void);
static struct overlay notes_ovl = {
    .ns = "locachy-notes", .render = render_notes, .margin = 8,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

static const char notes_xml[] =
    "<node><interface name='org.freedesktop.Notifications'>"
    "<method name='Notify'><arg type='s' direction='in'/><arg type='u' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='as' direction='in'/><arg type='a{sv}' direction='in'/><arg type='i' direction='in'/>"
    "<arg type='u' direction='out'/></method>"
    "<method name='CloseNotification'><arg type='u' direction='in'/></method>"
    "<method name='GetCapabilities'><arg type='as' direction='out'/></method>"
    "<method name='GetServerInformation'><arg type='s' direction='out'/><arg type='s' direction='out'/>"
    "<arg type='s' direction='out'/><arg type='s' direction='out'/></method>"
    "<signal name='NotificationClosed'><arg type='u'/><arg type='u'/></signal>"
    "<signal name='ActionInvoked'><arg type='u'/><arg type='s'/></signal>"
    "</interface></node>";

static void note_emit(const char *container, const char *signal, GVariant *params)
{
    struct tray *t = container[0] ? tray_find(container) : &host_notes;
    if (t && t->conn) {
        g_dbus_connection_emit_signal(t->conn, NULL, NOTES_PATH, NOTES_NAME, signal, params, NULL);
    } else {
        g_variant_unref(g_variant_ref_sink(params));
    }
}

/* reason: 1 expired, 2 dismissed, 3 closed by its program, 0 disconnected. */
static void note_remove(int i, uint32_t reason)
{
    struct note n = notes[i];
    memmove(&notes[i], &notes[i + 1], (size_t)(nnotes - i - 1) * sizeof notes[0]);
    nnotes--;
    if (reason) {
        note_emit(n.container, "NotificationClosed", g_variant_new("(uu)", n.id, reason));
        render_notes();
    }
}

static int note_index(const struct tray *t, uint32_t id)
{
    for (int i = 0; i < nnotes; i++)
        if (notes[i].id == id && strcmp(notes[i].container, t->name) == 0) return i;
    return -1;
}

static void notes_call(GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                       const gchar *method, GVariant *params, GDBusMethodInvocation *inv, gpointer data)
{
    struct tray *t = tray_of(conn);
    (void)sender;
    (void)path;
    (void)iface;
    (void)data;
    if (t && strcmp(method, "Notify") == 0) {
        const char *app, *icon, *summary, *body, *action;
        uint32_t replaces;
        int32_t timeout;
        guchar urgency = 1;
        GVariantIter *actions;
        GVariant *hints;
        struct note n = { 0 };
        g_variant_get(params, "(&su&s&s&sas@a{sv}i)", &app, &replaces, &icon, &summary, &body, &actions,
                      &hints, &timeout);
        for (int k = 0; g_variant_iter_next(actions, "&s", &action); k++) {
            n.has_default |= k % 2 == 0 && strcmp(action, "default") == 0; /* key, label, ... */
        }
        g_variant_iter_free(actions);
        g_variant_lookup(hints, "urgency", "y", &urgency);
        g_variant_unref(hints);
        snprintf(n.container, sizeof n.container, "%s", t->name);
        snprintf(n.app, sizeof n.app, "%s", app);
        snprintf(n.summary, sizeof n.summary, "%s", summary);
        /* The body's markup (<b>, <a href=...>, &amp; and the like) as plain text. */
        static const struct { const char *name; char c; } entities[] = {
            { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' }, { "&#39;", '\'' },
        };
        size_t bn = 0;
        for (const char *s = body; *s && bn + 1 < sizeof n.body;) {
            const char *end = *s == '<' ? strchr(s, '>') : NULL;
            if (end) { s = end + 1; continue; }
            size_t k = 0;
            while (*s == '&' && k < sizeof entities / sizeof *entities &&
                   strncmp(s, entities[k].name, strlen(entities[k].name)) != 0) k++;
            if (*s == '&' && k < sizeof entities / sizeof *entities) {
                n.body[bn++] = entities[k].c;
                s += strlen(entities[k].name);
            } else {
                n.body[bn++] = *s == '\t' || *s == '\r' ? ' ' : *s;
                s++;
            }
        }
        n.body[bn] = '\0';
        n.time = urgency == 2 || timeout == 0 ? 0 : timeout < 0 ? NOTE_TIME : timeout;
        int at = replaces ? note_index(t, replaces) : -1;
        if (at >= 0) {
            n.id = replaces;
            notes[at] = n;
        } else {
            n.id = next_note++;
            next_note += next_note == 0;
            if (nnotes == NOTES) {
                note_remove(NOTES - 1, 1); /* the oldest makes room */
            }
            memmove(&notes[1], &notes[0], (size_t)nnotes * sizeof notes[0]);
            notes[0] = n;
            nnotes++;
        }
        t->notified = 1;
        bars_dirty = 1;
        say("locachy-bar: %s: notification %u from %s", t->name, n.id, app);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", n.id));
        render_notes();
    } else if (t && strcmp(method, "CloseNotification") == 0) {
        uint32_t id;
        g_variant_get(params, "(u)", &id);
        int i = note_index(t, id);
        if (i >= 0) note_remove(i, 3);
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (strcmp(method, "GetCapabilities") == 0) {
        static const gchar *const caps[] = { "body", "actions", NULL };
        g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
    } else if (strcmp(method, "GetServerInformation") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(ssss)", "locachy-bar", "LOCachy", "1", "1.2"));
    } else {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "no method %s", method);
    }
}

/* On each bus, including the host's. A container gets this before its tray
 * watcher: locachy-app starts the program once the watcher is there. */
static void notes_serve(struct tray *t)
{
    static GDBusNodeInfo *info;
    static const GDBusInterfaceVTable vtable = { .method_call = notes_call };
    if (!info && (info = g_dbus_node_info_new_for_xml(notes_xml, NULL)) == NULL) return;
    t->notes_object = g_dbus_connection_register_object(t->conn, NOTES_PATH, info->interfaces[0], &vtable,
                                                        NULL, NULL, NULL);
    t->notes_own = g_bus_own_name_on_connection(t->conn, NOTES_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                                                NULL, NULL, NULL, NULL);
}

/* Its bus is going: its notifications go too (nobody to tell). */
static void notes_drop(struct tray *t)
{
    dbus_export_drop(t->conn, &t->notes_own, &t->notes_object);
    t->notified = 0;
    for (int i = nnotes - 1; i >= 0; i--)
        if (strcmp(notes[i].container, t->name) == 0) note_remove(i, 0);
    render_notes();
}

static void host_notes_connected(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source; (void)data;
    host_notes.connecting = 0;
    host_notes.conn = g_bus_get_finish(result, NULL);
    if (!host_notes.conn) { host_notes.retry_at = uptime() + 5.0; return; }
    g_dbus_connection_set_exit_on_close(host_notes.conn, FALSE);
    g_signal_connect(host_notes.conn, "closed", G_CALLBACK(tray_closed), NULL);
    notes_serve(&host_notes);
}

/* Services use the standard host session bus. Never bind it into an app. */
static void host_notes_tick(void)
{
    if (!host_notes.conn && !host_notes.connecting && uptime() >= host_notes.retry_at) {
        host_notes.connecting = 1;
        g_bus_get(G_BUS_TYPE_SESSION, NULL, host_notes_connected, NULL);
    }
}

static void render_notes(void)
{
    struct overlay *o = &notes_ovl;
    if (nnotes == 0 || !active) {
        if (o->l.surf) { overlay_destroy(o); wl_display_flush(display); }
        return;
    }
    if (!overlay_begin(o, NOTE_COLS, nnotes * NOTE_ROWS, OVL_BG)) return;
    int room = (NOTE_COLS - 2) * o->cw;
    for (int i = 0; i < nnotes; i++) {
        struct note *n = &notes[i];
        char line[600], cut[600];
        int r = i * NOTE_ROWS;
        if (n->shown_at == 0) n->shown_at = uptime();
        if (i > 0) panel_fill(o->px, o->bw, o->bh, o->bw, 0, r * o->ch, o->bw, 1, NOTE_LINE);
        snprintf(line, sizeof line, "%s%s%s", n->container, n->container[0] ? " \xc2\xb7 " : "", n->app);
        panel_text_fit(cut, sizeof cut, line, room, o->font);
        ovl_text(o, 1, r, cut, OVL_FG2, OVL_BG);
        panel_text_fit(cut, sizeof cut, n->summary, room, o->font);
        ovl_text(o, 1, r + 1, cut, OVL_FG1, OVL_BG);
        /* The body in two lines: what fits of its first, then the rest, cut. */
        snprintf(line, sizeof line, "%.*s", (int)strcspn(n->body, "\n"), n->body);
        size_t first = panel_text_cut(line, room, o->font);
        line[first] = '\0';
        ovl_text(o, 1, r + 2, line, NOTE_TEXT, OVL_BG);
        const char *rest = n->body + first;
        rest += strspn(rest, " \n");
        snprintf(line, sizeof line, "%s", rest);
        for (char *c = strchr(line, '\n'); c; c = strchr(c, '\n')) *c = ' ';
        panel_text_fit(cut, sizeof cut, line, room, o->font);
        ovl_text(o, 1, r + 3, cut, NOTE_TEXT, OVL_BG);
    }
    overlay_end(o);
}

/* Each turn: the time on the screen runs out; while home is in front, it
 * does not run, and the popup is not drawn. */
static void notes_tick(void)
{
    static double last;
    double now = uptime();
    for (int i = nnotes - 1; i >= 0; i--) {
        struct note *n = &notes[i];
        if (!active && n->shown_at > 0) n->shown_at += now - last;
        else if (n->time > 0 && n->shown_at > 0 && now - n->shown_at >= n->time / 1000.0) note_remove(i, 1);
    }
    last = now;
    if ((!active && notes_ovl.l.surf) || (active && nnotes > 0 && !notes_ovl.l.surf)) render_notes();
}

/* A click at y on the popup (surface coordinates). */
static void notes_click(double y, uint32_t button)
{
    struct overlay *o = &notes_ovl;
    int px = 0, py = 0;
    overlay_surface_coords(o, 0, y, &px, &py);
    int i = o->ch > 0 ? py / (NOTE_ROWS * o->ch) : -1;
    if (i < 0 || i >= nnotes) return;
    struct note n = notes[i];
    if (button == BTN_LEFT) {
        say("locachy-bar: %s: notification %u clicked", n.container, n.id);
        if (n.has_default) note_emit(n.container, "ActionInvoked", g_variant_new("(us)", n.id, "default"));
        if (n.container[0]) {
            struct window *best = NULL;
            for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w))
                if (strcmp(win_container(w), n.container) == 0 && (!best || w->focused_at > best->focused_at)) best = w;
            if (!best) tray_activate(n.container);
            else {
                if (best->tl.minimized) zwlr_foreign_toplevel_handle_v1_unset_minimized(best->tl.handle);
                zwlr_foreign_toplevel_handle_v1_activate(best->tl.handle, layer_globals.seat);
                wl_display_flush(display);
            }
        }
    }
    note_remove(i, 2);
}

/*
 * The launcher: LOCachy's block at the left of the top bar clicked, or
 * Alt+F1 (rc.conf binds no key to it; KDE's launcher key). It mirrors home's
 * three sections (Containers, Programs, System and hardware) with home at the
 * top: each container with its live state, process 1's as home shows it and
 * drawn again as it changes (Enter / click opens or raises it on this
 * desktop), files and every program_NAME of rc.conf in home's exact order.
 * Window-capable host programs (files, view, term, network, settings,
 * bluetooth, mixer) open as managed windows on Enter / left click and full
 * screen in home on F / right click; full-screen-only programs (home, edit,
 * archive, packages, firmware) go through home. Scrolls when taller
 * than the screen.
 */
#define LAUNCH_MAX 96
enum launch_kind { LAUNCH_HEADER, LAUNCH_HOME, LAUNCH_CONTAINER, LAUNCH_PROGRAM, LAUNCH_REBOOT, LAUNCH_POWEROFF };
struct launch_item {
    enum launch_kind kind;
    enum section section;
    char name[OPEN_NAME];
    char state[16];
    int can_window;
    int builtin_files;
};
static struct {
    struct launch_item items[LAUNCH_MAX];
    struct ui_list list;
    int name_cols, cols;
    double wheel;
    unsigned focus_mark; /* focus_changes when it opened */
} launcher;
static void render_launcher(void);
static struct overlay launcher_ovl = {
    .ns = "locachy-launcher", .render = render_launcher,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, /* under LOCachy */
};

/* TRANSLATORS: Up, Down, Enter, F and Esc are keys; keep them. */
static const char launch_hint_text[] = N_("Up/Down: select   Enter: open   F: full screen   Esc: close");

static const char *const launch_section_titles[SECTIONS] = {
    N_("Containers"), N_("Programs"), N_("System and hardware")
};

/* Process 1's state (keyboards_message); without it, what the cgroup and
 * the ready marker show. */
static void launch_container_state(const char *name, char *state, size_t size)
{
    for (int i = 0; app_states_known && i < napp_states; i++) {
        if (strcmp(app_states[i].name, name) == 0) {
            snprintf(state, size, "%s", app_states[i].state);
            return;
        }
    }
    char path[PATH_MAX + 128];
    container_events(name, path, sizeof path);
    int populated = cgroup_populated(path);
    if (populated && cgroup_frozen(path)) {
        snprintf(state, size, "frozen");
    } else if (populated) {
        snprintf(path, sizeof path, "%s/%.63s.ready", LAUNCH_APP_RUN, name);
        snprintf(state, size, "%s", access(path, F_OK) == 0 ? "running" : "starting");
    } else {
        snprintf(state, size, "closed");
    }
}

static const char *launch_label(const struct launch_item *it)
{
    if (it->kind == LAUNCH_HEADER) return _(launch_section_titles[it->section]);
    if (it->kind == LAUNCH_HOME) return _("home");
    if (it->kind == LAUNCH_REBOOT) return _("reboot");
    if (it->kind == LAUNCH_POWEROFF) return _("power off");
    return it->name;
}

static const char *launch_detail(const struct launch_item *it)
{
    if (it->kind == LAUNCH_HEADER) return NULL;
    if (it->kind == LAUNCH_HOME || it->kind == LAUNCH_REBOOT || it->kind == LAUNCH_POWEROFF) return _("full screen");
    if (it->kind == LAUNCH_CONTAINER) return base_app_state_label(it->state);
    return it->can_window ? _("window") : _("full screen");
}

static void launch_add(enum launch_kind kind, enum section section, const char *name,
                       const char *state, int can_window, int builtin_files)
{
    if (launcher.list.count >= LAUNCH_MAX) return;
    struct launch_item *it = &launcher.items[launcher.list.count++];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    it->section = section;
    if (name) snprintf(it->name, sizeof it->name, "%s", name);
    if (state) snprintf(it->state, sizeof it->state, "%s", state);
    it->can_window = can_window;
    it->builtin_files = builtin_files;
}

struct launch_rc_scan {
    enum section section;
    int added_header;
};

static void launch_rc_program(const char *key, const char *value, void *arg)
{
    struct launch_rc_scan *scan = arg;
    if (strncmp(key, "program_", 8) != 0 || key[8] == '\0' ||
        strcmp(key + 8, "desktop") == 0 || strcmp(key + 8, "files") == 0 ||
        !value[strspn(value, " \t")] || strlen(key + 8) >= OPEN_NAME ||
        program_section(key + 8) != scan->section || launcher.list.count >= LAUNCH_MAX) {
        return;
    }
    for (int i = 0; i < launcher.list.count; i++) {
        if (launcher.items[i].kind == LAUNCH_PROGRAM && strcmp(launcher.items[i].name, key + 8) == 0) {
            return;
        }
    }
    if (!scan->added_header) {
        launch_add(LAUNCH_HEADER, scan->section, NULL, NULL, 0, 0);
        scan->added_header = 1;
    }
    launch_add(LAUNCH_PROGRAM, scan->section, key + 8, NULL, launch_window_capable(key + 8), 0);
}

static void launch_measure_cols(void)
{
    launcher.name_cols = 0;
    for (int i = 0; i < launcher.list.count; i++) {
        const struct launch_item *it = &launcher.items[i];
        if (it->kind == LAUNCH_HEADER) continue;
        int label = overlay_cells(launch_label(it));
        if (label > launcher.name_cols) launcher.name_cols = label;
    }
    launcher.cols = overlay_cells(_(launch_hint_text)) + 2;
    for (int i = 0; i < launcher.list.count; i++) {
        const struct launch_item *it = &launcher.items[i];
        const char *detail = launch_detail(it);
        int width = it->kind == LAUNCH_HEADER ? 1 + overlay_cells(launch_label(it)) + 1 :
                    detail ? 3 + launcher.name_cols + 3 + overlay_cells(detail) + 2 :
                    3 + overlay_cells(launch_label(it)) + 1;
        if (width > launcher.cols) launcher.cols = width;
    }
}

static void launcher_refresh_states(void)
{
    int changed = 0;
    for (int i = 0; i < launcher.list.count; i++) {
        struct launch_item *it = &launcher.items[i];
        if (it->kind != LAUNCH_CONTAINER) continue;
        char st[sizeof it->state];
        launch_container_state(it->name, st, sizeof st);
        if (strcmp(it->state, st) != 0) {
            snprintf(it->state, sizeof it->state, "%s", st);
            changed = 1;
        }
    }
    if (changed) {
        launch_measure_cols();
        launcher_dirty = 1;
    }
}

static int launch_heading(int item, void *arg)
{
    (void)arg;
    return launcher.items[item].kind == LAUNCH_HEADER;
}

static void launch_row_draw(int i, struct ui_rect r, int selected, void *arg)
{
    struct overlay *o = arg;
    const struct launch_item *it = &launcher.items[i];
    if (it->kind == LAUNCH_HEADER) {
        ovl_text(o, 1, r.row, launch_label(it), OVL_FG2, OVL_BG);
        return;
    }
    uint32_t bg = selected ? OVL_SEL : OVL_BG;
    ovl_text(o, 3, r.row, launch_label(it), OVL_FG1, bg);
    const char *detail = launch_detail(it);
    if (detail) ovl_text(o, 6 + launcher.name_cols, r.row, detail, selected ? OVL_FG1 : OVL_FG2, bg);
}

/* Rows: up to vis entries starting at scroll, a blank one, the keys. */
static void render_launcher(void)
{
    struct overlay *o = &launcher_ovl;
    if (!launcher_shown || !layer_globals.compositor || !layer_globals.layer_shell) return;
    struct wl_output *out = o->pin ? o->pin : focused_output();
    uint32_t s120 = output_scale(out);
    int row_px = text_px(s120 / 120.0), cw = 0, ch = row_px;
    const struct panel_font *font = panel_font(row_px, 1);
    if (font) panel_font_size(font, &cw, &ch);
    struct ui_list *l = &launcher.list;
    int sh = 0, max_rows = l->count;
    if (ch > 0 && output_logical_size(out, s120, NULL, &sh)) {
        int avail_logical = sh - (int)bar_height(s120) - 8;
        int avail_px = (int)((uint64_t)(avail_logical > 0 ? avail_logical : 0) * s120 / 120);
        int fit = avail_px / ch - 2;
        max_rows = fit < 4 ? 4 : fit;
    }
    int vis = base_clamp(max_rows, l->count > 0, l->count);
    if (l->area.rows != vis) {
        l->area.rows = vis;
        ui_scroll_to_entry_arg(l->selected, l->count, vis, &l->top, l->heading_of, l->arg);
    }
    if (!overlay_begin(o, launcher.cols, vis + 2, OVL_BG)) return;
    overlay_list_draw(o, l);
    if (l->count > vis) {
        char ind[32];
        snprintf(ind, sizeof ind, "%s %d-%d/%d %s", l->top > 0 ? "^" : " ",
                 l->top + 1, l->top + vis, l->count, l->top + vis < l->count ? "v" : " ");
        int icells = overlay_cells(ind);
        if (launcher.cols > icells + 1) {
            ovl_text(o, launcher.cols - icells - 1, vis, ind, OVL_FG2, OVL_BG);
        }
    }
    ovl_text(o, 1, vis + 1, _(launch_hint_text), OVL_FG2, OVL_BG);
    overlay_end(o);
}

static void catch_input_region(struct bar *b)
{
    if (!launcher_shown && !quick_shown) return;
    /* Leave the top bar clickable, without changing the full-screen geometry. */
    input_region(b->catcher.surf, 0, (int)b->l.h, (int)b->screen_w,
                 b->l.h < b->screen_h ? (int)(b->screen_h - b->l.h) : 0);
}

/* Configured at the screen's size: one transparent pixel stretched over it
 * (wp_viewport), or a transparent buffer of that size. */
static void catch_configure(struct wl_layer_output *l, int resized, void *data)
{
    struct bar *b = data;
    (void)resized;
    uint32_t width = l->w, height = l->h;
    b->screen_w = width;
    if (b->screen_h != height) {
        b->screen_h = height;
        if (launcher_shown && b->output == (launcher_ovl.pin ? launcher_ovl.pin : focused_output())) {
            render_launcher();
        }
    }
    int w = l->viewport ? 1 : (int)width, h = l->viewport ? 1 : (int)height;
    struct wl_shm_frame frame;
    if (!bar_frame_begin(&frame, l, NULL, w, h)) return;
    memset(frame.px, 0, frame.size);
    catch_input_region(b);
    b->catch_mapped = 1;
    wl_shm_frame_end(&frame, NULL);
}

static void catch_closed(struct wl_layer_output *l, void *data)
{
    (void)l;
    struct bar *b = data;
    layer_destroy(&b->catcher);
    b->catch_mapped = 0;
}

/* Outside clicks are intercepted while a launcher or question is shown. */
static void catchers(int on)
{
    for (struct bar *b = bars; b; b = b->next) {
        if (!on) {
            layer_destroy(&b->catcher);
            b->catch_mapped = 0;
            continue;
        }
        if (b->catcher.surf || !layer_globals.compositor || !layer_globals.layer_shell) {
            continue;
        }
        static const struct wl_layer_ops ops = { .configured = catch_configure, .closed = catch_closed };
        const struct wl_layer_spec spec = { .output = b->output, .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
            .ns = "locachy-bar-outside", .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
            .exclusive = -1, /* over the bar too */
            .flags = WL_LAYER_VIEWPORT, .ops = &ops, .arg = b };
        if (wl_layer_surface_open(&b->catcher, &layer_globals, &spec) < 0)
            say("locachy-bar: cannot create click catcher: %s", strerror(errno));
    }
}

/* The visible modal is independent of a warning queued behind it. One
 * transition owns its surface, catchers, keyboard grab and client reply. */
static void modal_step(enum modal_event event, struct modal_payload p)
{
    enum modal_kind shown = again.shown ? MODAL_WARNING : choose.client >= 0 ? MODAL_CHOOSER :
                            launcher_shown ? MODAL_LAUNCHER : MODAL_NONE;
    if (event == MODAL_QUEUE_WARNING) {
        if (again.client >= 0 && again.client != p.client) answer(again.client, "error cancelled%s", "");
        snprintf(again.name, sizeof again.name, "%s", p.name);
        snprintf(again.why, sizeof again.why, "%s", p.why ? p.why : "");
        snprintf(again.target, sizeof again.target, "%s", p.target ? p.target : "");
        again.own_tor = !p.why;
        again.client = p.client;
        again.pending = 1;
        again.wait_release = keys_down != 0;
        again.until = uptime() + (p.client >= 0 ? 60.0 : 10.0);
        if (p.why && strcmp(again.watch, p.name) == 0) again.watch[0] = '\0';
        if (again.shown) render_chooser();
        return;
    }
    struct overlay *o = p.kind == MODAL_LAUNCHER ? &launcher_ovl : &question;
    if (event == MODAL_REPAINT) {
        int dirty = shown == MODAL_LAUNCHER ? launcher_dirty : question_dirty;
        launcher_dirty = question_dirty = 0;
        if (dirty && shown != MODAL_NONE) (shown == MODAL_LAUNCHER ? launcher_ovl.render : question.render)();
        return;
    }
    if (event == MODAL_SHOW) {
        if (quick_shown) quick_close();
        if (shown == MODAL_LAUNCHER && p.kind != MODAL_LAUNCHER) {
            launcher_shown = launcher_dirty = 0;
            launcher_ovl.pin = NULL;
            overlay_destroy(&launcher_ovl);
            catchers(0); /* The launcher's catcher excludes the top bar. */
        }
        if (p.kind == MODAL_LAUNCHER) launcher_shown = 1;
        else if (p.kind == MODAL_CHOOSER) choose.client = p.client;
        else again.shown = 1;
        if (p.kind != MODAL_LAUNCHER) question_dirty = 0;
        catchers(1);
        regrab(); /* If a key is held, its release still belongs to the previous owner. */
        o->render();
    } else {
        int client = -1;
        if (p.kind == MODAL_LAUNCHER) {
            if (!launcher_shown) return;
            launcher_shown = launcher_dirty = 0;
            launcher_ovl.pin = NULL;
        } else if (p.kind == MODAL_CHOOSER) {
            client = choose.client;
            choose.client = -1;
        } else {
            client = again.client;
            again.client = -1;
            again.pending = again.shown = again.own_tor = again.wait_release = 0;
            again.target[0] = '\0';
        }
        if (client >= 0) {
            if (p.reply) answer(client, "%s", p.reply);
            else if (event == MODAL_PEER_GONE) close(client);
        }
        if (shown == p.kind) {
            overlay_destroy(o);
            catchers(0);
        }
        if (p.kind != MODAL_LAUNCHER) question_dirty = 0;
        regrab();
    }
    if (display) wl_display_flush(display);
}

/* Opened from bar b's LOCachy (NULL: from the keyboard). */
static void launcher_open(struct bar *b)
{
    if (launcher_shown || !active || choose.client >= 0 || again.shown) return;
    launcher.list = (struct ui_list){ .flags = UI_LIST_WHEEL_SCROLL, .heading_of = launch_heading,
                                     .draw = launch_row_draw };
    char containers[64][OPEN_NAME];
    int ncontainers = open_containers(containers, 64);
    launch_add(LAUNCH_HOME, SECTION_CONTAINERS, "home", NULL, 0, 0);
    if (ncontainers > 0) {
        launch_add(LAUNCH_HEADER, SECTION_CONTAINERS, NULL, NULL, 0, 0);
        for (int i = 0; i < ncontainers; i++) {
            char st[16];
            launch_container_state(containers[i], st, sizeof st);
            launch_add(LAUNCH_CONTAINER, SECTION_CONTAINERS, containers[i], st, 0, 0);
        }
    }
    launch_add(LAUNCH_HEADER, SECTION_PROGRAMS, NULL, NULL, 0, 0);
    launch_add(LAUNCH_PROGRAM, SECTION_PROGRAMS, "files", NULL, launch_window_capable("files"), 1);
    struct launch_rc_scan prog_scan = { SECTION_PROGRAMS, 1 };
    rc_read(launch_rc_program, &prog_scan);
    struct launch_rc_scan sys_scan = { SECTION_SYSTEM, 0 };
    rc_read(launch_rc_program, &sys_scan);
    if (!sys_scan.added_header) launch_add(LAUNCH_HEADER, SECTION_SYSTEM, NULL, NULL, 0, 0);
    launch_add(LAUNCH_REBOOT, SECTION_SYSTEM, "reboot", NULL, 0, 0);
    launch_add(LAUNCH_POWEROFF, SECTION_SYSTEM, "power off", NULL, 0, 0);
    launch_measure_cols();
    launcher.wheel = 0;
    launcher.focus_mark = focus_changes;
    launcher_ovl.pin = b ? b->output : NULL;
    say("locachy-bar: the launcher");
    modal_step(MODAL_SHOW, (struct modal_payload){ .kind = MODAL_LAUNCHER });
}

static void launcher_close(void)
{
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_LAUNCHER });
}

static void launcher_toggle(struct bar *b)
{
    if (launcher_shown) {
        launcher_close();
    } else {
        launcher_open(b);
    }
}

/* Each turn: gone when the shared display has left the screen, or another
 * window got the focus. */
static void launcher_tick(void)
{
    if (launcher_shown && (!active || focus_changes != launcher.focus_mark)) {
        launcher_close();
    }
}

static void launcher_run(int i, int full_screen)
{
    if (i < 0 || i >= launcher.list.count || launcher.items[i].kind == LAUNCH_HEADER) return;
    struct launch_item it = launcher.items[i];
    if (full_screen && it.kind == LAUNCH_CONTAINER) {
        return; /* containers only open on this desktop */
    }
    launcher_close();
    if (it.kind == LAUNCH_HOME) {
        say("locachy-bar: launcher: home");
        kill(getppid(), SIGUSR1);
    } else if (it.kind == LAUNCH_REBOOT || it.kind == LAUNCH_POWEROFF) {
        const char *request = it.kind == LAUNCH_REBOOT ? HOME_REQUEST_REBOOT : HOME_REQUEST_POWEROFF;
        char with[OPEN_NAME + 16];
        snprintf(with, sizeof with, OPEN_PROGRAM "%s", request);
        if (open_in_home(with, "") < 0) {
            say("locachy-bar: launcher: cannot ask home to confirm %s", it.name);
            return;
        }
        kill(getppid(), SIGUSR1); /* home's existing Y/N confirmation owns power */
    } else if (it.kind == LAUNCH_CONTAINER) {
        if (bar_needs_own_tor(it.name)) {
            say("locachy-bar: launcher: %s needs own-tor confirmation", it.name);
            ask_own_tor_target(-1, it.name, NULL);
            return;
        }
        say("locachy-bar: launcher: open container %s", it.name);
        container_open(it.name, 0);
    } else if (!full_screen && it.can_window) {
        say("locachy-bar: launcher: %s in a window", it.name);
        window_open(it.name, NULL);
    } else if (it.builtin_files) {
        char home[4096], dirs[256];
        open_user_dirs(home, sizeof home, dirs, sizeof dirs);
        if (!home[0] || open_in_home(NULL, home) < 0) {
            say("locachy-bar: launcher: cannot ask home to show the home folder");
            return;
        }
        say("locachy-bar: launcher: home's file manager at %s", home);
        kill(getppid(), SIGUSR1);
    } else {
        char with[OPEN_NAME + 16];
        snprintf(with, sizeof with, OPEN_PROGRAM "%s", it.name);
        if (open_in_home(with, "") < 0) {
            say("locachy-bar: launcher: cannot ask home to run %s", it.name);
            return;
        }
        say("locachy-bar: launcher: %s full screen, run by home", it.name);
        kill(getppid(), SIGUSR1);
    }
}

/* A key pressed (value 1) or repeated (2) while it is up. */
static void launcher_key(int code, xkb_keysym_t sym, int value)
{
    int page = launcher.list.area.rows > 1 ? launcher.list.area.rows - 1 : 1;
    if (overlay_list_key(&launcher.list, code, page, &launcher_dirty)) return;
    if (value == 1 && (code == KEY_ENTER || code == KEY_KPENTER)) {
        launcher_run(launcher.list.selected, 0);
    } else if (value == 1 && !ctrl && !alt && !meta && (sym == XKB_KEY_f || sym == XKB_KEY_F)) {
        launcher_run(launcher.list.selected, 1);
    } else if (value == 1 && code == KEY_ESC) {
        launcher_close();
    }
}

static int launcher_row(double y)
{
    int px = 0, py = 0;
    overlay_surface_coords(&launcher_ovl, 0, y, &px, &py);
    return overlay_list_at(&launcher.list, launcher_ovl.ch > 0 && y >= 0 ? py / launcher_ovl.ch : -1);
}

static void launcher_click(double y, uint32_t button)
{
    int i = launcher_row(y);
    if (i >= 0 && (button == BTN_LEFT || button == BTN_RIGHT)) launcher_run(i, button == BTN_RIGHT);
}

static void launcher_wheel(double delta)
{
    if (delta == 0) { launcher.wheel = 0; return; }
    struct ui_list *l = &launcher.list;
    if (!launcher_shown || l->count <= l->area.rows) return;
    int next = base_clamp(l->top + wheel_steps(&launcher.wheel, delta), 0, l->count - l->area.rows);
    if (next != l->top) { l->top = next; launcher_dirty = 1; }
}

/* Move live overlays with the focus. On a palette change, repaint even the
 * surfaces that stay where they are, including the pinned waiting panel. */
static void overlays_follow(int redraw)
{
    struct wl_output *out = focused_output();
    for (size_t i = 0; i < sizeof overlays / sizeof *overlays; i++) {
        struct overlay *o = overlays[i];
        struct wl_output *want = o->pin ? o->pin : out;
        if (o->l.surf && (redraw || (want && want != o->output))) o->render();
    }
}

/*
 * On-screen keyboard (base/osk.c) over zwlr_layer_shell_v1 +
 * zwp_input_method_manager_v2 (read-only focus listener; never calls
 * grab_keyboard) + zwp_virtual_keyboard_v1 + Rime.
 */
static enum osk_policy osk_policy = OSK_POLICY_TABLET;
static int osk_dock_pref = 1;
static int osk_height_pref = OSK_ROW_HEIGHT_DEF;
static int osk_inited;
static int im_pending_active;
static uint32_t im_pending_purpose;
static int im_password;
static int osk_pointer_down;
static double osk_hide_due = -1;
#define OSK_HIDE_DEBOUNCE_MS 200
#define OSK_POINTER_SLOT (-100)

/* Text-input-v3 content_purpose values for password/PIN fields. */
#define BAR_TEXT_PURPOSE_PASSWORD 7u
#define BAR_TEXT_PURPOSE_PIN      8u

static struct overlay osk_ovl = {
    .ns = "locachy-osk", .render = render_osk,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
              ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

struct osk_touch_slot {
    int used;
    int32_t id;
};
static struct osk_touch_slot osk_touch_slots[OSK_SLOTS_MAX];

static void osk_ensure_init(void)
{
    if (osk_inited) return;
    osk_inited = 1;
    osk_init(&osk, osk_dock_pref);
    osk_set_row_height(&osk, osk_height_pref);
    panel_set_osk_state((int)osk.vis);
}

struct osk_rc_probe {
    char policy[32];
    int has_policy;
    int dock;
    int has_dock;
    int row_px;
    int has_row_px;
};

static void osk_rc_visit(const char *name, const char *value, void *arg)
{
    struct osk_rc_probe *p = arg;
    if (strcmp(name, "osk") == 0) {
        base_copy_z(p->policy, sizeof p->policy, value);
        p->has_policy = 1;
    } else if (strcmp(name, "osk_dock") == 0) {
        p->dock = strcmp(value, "0") != 0 && strcmp(value, "float") != 0;
        p->has_dock = 1;
    } else if (strcmp(name, "osk_height") == 0 && value && value[0]) {
        int v = atoi(value);
        if (v > 0) {
            p->row_px = base_clamp(v, OSK_ROW_HEIGHT_MIN, OSK_ROW_HEIGHT_MAX);
            p->has_row_px = 1;
        }
    }
}

static void osk_sync_ime(void)
{
    char row1[512] = "", row2[512] = "";
    int active_ime = ime_get_overlay(row1, row2, sizeof row1);
    osk_set_ime_overlay(&osk, ime_mode_label(), active_ime ? row1 : "", active_ime ? row2 : "");
}

static void osk_logical_geometry(const struct osk *k, int screen_w, int screen_h, uint32_t s120,
                                 int *logical_h, int *exclusive_zone)
{
    if (!k || k->vis == OSK_HIDDEN || screen_w <= 0 || screen_h <= 0) {
        if (logical_h) *logical_h = 0;
        if (exclusive_zone) *exclusive_zone = 0;
        return;
    }
    if (s120 == 0) s120 = 120;
    int bw = wl_scale_pixels(screen_w, s120);
    int bh = wl_scale_pixels(screen_h, s120);
    int kh_px = osk_height(k, bw, bh, (int)s120);
    int lh = kh_px > 0 ? (int)(((uint64_t)kh_px * 120 + s120 - 1) / s120) : 0;
    if (lh > screen_h) lh = screen_h;
    if (logical_h) *logical_h = lh;
    if (exclusive_zone) *exclusive_zone = k->dock ? lh : 0;
}

static void osk_sync_surface(void)
{
    osk_ensure_init();
    panel_set_osk_state((int)osk.vis);
    bars_dirty = 1;
    if (osk.vis == OSK_HIDDEN) {
        if (osk_ovl.l.surf) {
            overlay_destroy(&osk_ovl);
            if (display) wl_display_flush(display);
        }
        render_bot_bar();
        return;
    }
    osk_sync_ime();
    osk.dirty = 1;
    if (ime_bar.l.surf && !toast_active) render_bot_bar();
    render_osk();
}

static void osk_config_reload(void)
{
    struct osk_rc_probe p = { .dock = 1, .row_px = OSK_ROW_HEIGHT_DEF };
    rc_read(osk_rc_visit, &p);
    osk_policy = p.has_policy ? osk_policy_parse(p.policy) : OSK_POLICY_TABLET;
    osk_dock_pref = p.has_dock ? p.dock : 1;
    osk_height_pref = p.has_row_px ? p.row_px : OSK_ROW_HEIGHT_DEF;
    osk_ensure_init();
    int dock_changed = osk.dock != osk_dock_pref;
    int height_changed = osk.row_px != osk_height_pref;
    if (dock_changed) osk_set_dock(&osk, osk_dock_pref);
    if (height_changed) osk_set_row_height(&osk, osk_height_pref);
    if (osk_policy == OSK_POLICY_OFF && osk.vis != OSK_HIDDEN) {
        osk_hide_due = -1;
        osk_hide(&osk);
        osk_sync_surface();
    } else if ((dock_changed || height_changed) && osk.vis != OSK_HIDDEN) {
        osk_sync_surface();
    }
    panel_set_osk_state((int)osk.vis);
    bars_dirty = 1;
}

static void render_osk(void)
{
    struct overlay *o = &osk_ovl;
    if (!osk_inited || osk.vis == OSK_HIDDEN || !active) {
        if (o->l.surf) {
            overlay_destroy(o);
            if (display) wl_display_flush(display);
        }
        return;
    }
    if (!layer_globals.compositor || !layer_globals.layer_shell) return;
    struct wl_output *out = NULL;
    uint32_t s120 = overlay_prepare(o, &out);
    int sw = 1280, sh = 720, want_h = 0, excl = 0;
    if (!output_logical_size(out, s120, &sw, &sh)) { sw = 1280; sh = 720; }
    osk_logical_geometry(&osk, sw, sh, s120, &want_h, &excl);
    if (want_h <= 0) {
        if (o->l.surf) {
            overlay_destroy(o);
            if (display) wl_display_flush(display);
        }
        return;
    }
    if (!overlay_begin_px(o, out, s120, 0, (uint32_t)want_h, excl)) return;
    osk_set_size(&osk, o->bw, o->bh, (int)s120);
    osk_draw(&osk, o->px, o->bw, o->bh, o->bw, 0);
    osk.dirty = 0;
    overlay_end(o);
}

static int drain_ime_commit(int epoch);

static void osk_emit_cb(const struct osk_event *ev, void *arg)
{
    (void)arg;
    if (!ev) return;
    if (ev->kind == OSK_EV_KEY) {
        if (ime_mode() != IME_MODE_RAW && !im_password && !(ev->mods & (KEYS_CTRL | KEYS_ALT | KEYS_META))) {
            int k = ev->key;
            if ((ev->mods & KEYS_SHIFT) && k >= 'a' && k <= 'z') k -= 32;
            int printable = k >= 0x20 && k < 0x7F;
            int edit = k == '\b' || k == '\n' || k == 27 || k == ' ' || k == '\t' ||
                       k == K_LEFT || k == K_RIGHT || k == K_UP || k == K_DOWN ||
                       k == K_PGUP || k == K_PGDN || (k >= '1' && k <= '9');
            if (printable || (edit && ime_overlay_active())) {
                int epoch = input_epoch;
                int taken = ime_process_key(k);
                if (!drain_ime_commit(epoch)) return;
                osk_sync_ime();
                if (taken) return;
            }
        }
        if (ev->code && nlayouts) {
            struct layout *y = &layouts[active_layout];
            struct zwp_virtual_keyboard_v1 *k = y->st ? layout_vkbd(y) : NULL;
            if (k) {
                static const struct { unsigned bit; const char *name; } mtab[] = {
                    { KEYS_SHIFT, XKB_MOD_NAME_SHIFT }, { KEYS_CTRL, XKB_MOD_NAME_CTRL },
                    { KEYS_ALT, XKB_MOD_NAME_ALT }, { KEYS_META, XKB_MOD_NAME_LOGO },
                };
                xkb_mod_mask_t extra = 0;
                for (size_t i = 0; ev->mods && y->map && i < sizeof mtab / sizeof *mtab; i++) {
                    if (!(ev->mods & mtab[i].bit)) continue;
                    xkb_mod_index_t idx = xkb_keymap_mod_get_index(y->map, mtab[i].name);
                    if (idx != XKB_MOD_INVALID) extra |= 1u << idx;
                }
                xkb_mod_mask_t dep_prev = xkb_state_serialize_mods(y->st, XKB_STATE_MODS_DEPRESSED);
                xkb_mod_mask_t lat_prev = xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LATCHED);
                xkb_mod_mask_t lck = xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LOCKED);
                xkb_layout_index_t grp = xkb_state_serialize_layout(y->st, XKB_STATE_LAYOUT_EFFECTIVE);
                layout_send_mods(y, dep_prev | extra, lat_prev, lck, grp);
                uint32_t t = (uint32_t)base_monotonic_ms();
                zwp_virtual_keyboard_v1_key(k, t, ev->code, WL_KEYBOARD_KEY_STATE_PRESSED);
                zwp_virtual_keyboard_v1_key(k, t, ev->code, WL_KEYBOARD_KEY_STATE_RELEASED);
                layout_send_mods(y, dep_prev, lat_prev, lck, grp);
                if (display) wl_display_flush(display);
            }
        }
        return;
    }
    if (ev->kind == OSK_EV_TEXT) {
        if (ime_mode() == IME_MODE_CN && !im_password && ev->text[0] && !ev->text[1] &&
            strchr(",.?!:;()", ev->text[0])) {
            int epoch = input_epoch;
            int taken = ime_process_key((unsigned char)ev->text[0]);
            if (!drain_ime_commit(epoch)) return;
            osk_sync_ime();
            if (taken) return;
        }
        vkbd_type_utf8(ev->text);
        return;
    }
    if (ev->kind != OSK_EV_ACTION) return;
    char msg_buf[64];
    const char *ime_msg = NULL;
    int epoch = input_epoch;
    switch (ev->action) {
    case OSK_ACT_IME_TOGGLE:
        if (ime_action(K_CTRL_SPACE, &ime_msg)) {
            if (!drain_ime_commit(epoch)) return;
            regrab();
            osk_sync_ime();
            bars_dirty = 1;
            if (ime_msg) notice(ime_msg);
        }
        break;
    case OSK_ACT_CANDIDATE:
        if (ev->arg >= 0 && ev->arg < 9) {
            ime_process_key('1' + ev->arg);
            if (!drain_ime_commit(epoch)) return;
            osk_sync_ime();
        }
        break;
    case OSK_ACT_CAND_PREV:
    case OSK_ACT_CAND_NEXT:
        ime_process_key(ev->action == OSK_ACT_CAND_PREV ? K_PGUP : K_PGDN);
        if (!drain_ime_commit(epoch)) return;
        osk_sync_ime();
        break;
    case OSK_ACT_VOL_DOWN:
    case OSK_ACT_VOL_MUTE:
    case OSK_ACT_VOL_UP:
    case OSK_ACT_MIC_MUTE: {
        int ak = ev->action == OSK_ACT_VOL_DOWN ? K_VOL_DOWN :
                 ev->action == OSK_ACT_VOL_MUTE ? K_VOL_MUTE :
                 ev->action == OSK_ACT_VOL_UP   ? K_VOL_UP   : K_MIC_MUTE;
        if (base_audio_key(ak, msg_buf, sizeof msg_buf) == 0) notice(msg_buf);
        bars_dirty = 1;
        break;
    }
    case OSK_ACT_BRI_DOWN:
    case OSK_ACT_BRI_UP:
        if (base_brightness_key(ev->action == OSK_ACT_BRI_DOWN ? K_BRI_DOWN : K_BRI_UP, msg_buf, sizeof msg_buf) == 0)
            notice(msg_buf);
        bars_dirty = 1;
        break;
    case OSK_ACT_HOME:
        kill(getppid(), SIGUSR1);
        break;
    case OSK_ACT_LOCK:
        kill(getppid(), SIGUSR2);
        break;
    case OSK_ACT_DOCK_TOGGLE:
        osk_set_dock(&osk, ev->arg);
        osk_sync_surface();
        break;
    case OSK_ACT_VIS_CHANGED:
        osk_hide_due = -1;
        osk_sync_surface();
        break;
    default:
        break;
    }
}

static void osk_bar_toggle(void)
{
    osk_ensure_init();
    osk_hide_due = -1;
    if (osk_toggle(&osk)) osk_sync_surface();
}

/* kind: 0 = down, 1 = motion, 2 = up. */
static void osk_pointer_event(int kind, double lx, double ly)
{
    if (osk.vis == OSK_HIDDEN) return;
    int px = 0, py = 0, changed = 0;
    overlay_surface_coords(&osk_ovl, lx, ly, &px, &py);
    if (kind == 0) {
        osk_pointer_down = 1;
        changed = osk_touch_down(&osk, OSK_POINTER_SLOT, px, py, base_monotonic_ms(), osk_emit_cb, NULL);
    } else if (kind == 1) {
        if (!osk_pointer_down) return;
        changed = osk_touch_move(&osk, OSK_POINTER_SLOT, px, py, base_monotonic_ms(), osk_emit_cb, NULL);
    } else {
        if (!osk_pointer_down) return;
        osk_pointer_down = 0;
        changed = osk_touch_up(&osk, OSK_POINTER_SLOT, base_monotonic_ms(), osk_emit_cb, NULL);
    }
    if (changed || osk.dirty) render_osk();
}

/* kind: 0 = down, 1 = motion, 2 = up. Returns 1 if consumed by OSK. */
static int osk_touch_event(int kind, struct wl_surface *s, int32_t id, double lx, double ly)
{
    int slot = -1;
    if (kind == 0) {
        if (!s || s != osk_ovl.l.surf || osk.vis == OSK_HIDDEN) return 0;
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            if (osk_touch_slots[i].used && osk_touch_slots[i].id == id) { slot = i; break; }
            if (!osk_touch_slots[i].used && slot < 0) slot = i;
        }
        if (slot < 0) return 1;
        osk_touch_slots[slot].used = 1;
        osk_touch_slots[slot].id = id;
    } else {
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            if (osk_touch_slots[i].used && osk_touch_slots[i].id == id) { slot = i; break; }
        }
        if (slot < 0) return 0;
        if (kind == 2) osk_touch_slots[slot].used = 0;
    }
    int px = 0, py = 0, changed;
    overlay_surface_coords(&osk_ovl, lx, ly, &px, &py);
    if (kind == 0) changed = osk_touch_down(&osk, (int)id, px, py, base_monotonic_ms(), osk_emit_cb, NULL);
    else if (kind == 1) changed = osk_touch_move(&osk, (int)id, px, py, base_monotonic_ms(), osk_emit_cb, NULL);
    else changed = osk_touch_up(&osk, (int)id, base_monotonic_ms(), osk_emit_cb, NULL);
    if (changed || osk.dirty) render_osk();
    return 1;
}

static void osk_input_clear(int is_touch, int notify_osk)
{
    int had = 0;
    if (!is_touch) {
        had = osk_pointer_down;
        osk_pointer_down = 0;
    } else {
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            if (osk_touch_slots[i].used) { osk_touch_slots[i].used = 0; had = 1; }
        }
    }
    if (had && notify_osk && osk.vis != OSK_HIDDEN && osk_touch_cancel(&osk)) render_osk();
}

static void im_on_activate(void *data, struct zwp_input_method_v2 *obj)
{
    (void)data; (void)obj;
    im_pending_active = 1;
    im_pending_purpose = 0;
}

static void im_on_deactivate(void *data, struct zwp_input_method_v2 *obj)
{
    (void)data; (void)obj;
    im_pending_active = 0;
    im_pending_purpose = 0;
}

static void im_on_surrounding_text(void *data, struct zwp_input_method_v2 *obj,
                                   const char *text, uint32_t cursor_pos, uint32_t anchor)
{
    (void)data; (void)obj; (void)text; (void)cursor_pos; (void)anchor;
}

static void im_on_text_change_cause(void *data, struct zwp_input_method_v2 *obj, uint32_t cause)
{
    (void)data; (void)obj; (void)cause;
}

static void im_on_content_type(void *data, struct zwp_input_method_v2 *obj, uint32_t hint, uint32_t purpose)
{
    (void)data; (void)obj; (void)hint;
    im_pending_purpose = purpose;
}

static void osk_hide_tick(double now_ms)
{
    if (osk_hide_due < 0 || now_ms < osk_hide_due) return;
    osk_hide_due = -1;
    osk_ensure_init();
    if (osk_text_input(&osk, 0, osk_policy, bar_tablet_on))
        osk_sync_surface();
}

static void im_on_done(void *data, struct zwp_input_method_v2 *obj)
{
    (void)data; (void)obj;
    im_password = im_pending_active &&
                  (im_pending_purpose == BAR_TEXT_PURPOSE_PASSWORD || im_pending_purpose == BAR_TEXT_PURPOSE_PIN);
    osk_ensure_init();
    if (!im_pending_active && osk.opened_by_auto && osk.vis != OSK_HIDDEN) {
        osk_hide_due = (double)base_monotonic_ms() + OSK_HIDE_DEBOUNCE_MS;
        return;
    }
    osk_hide_due = -1;
    if (osk_text_input(&osk, im_pending_active, osk_policy, bar_tablet_on))
        osk_sync_surface();
}

static void im_on_unavailable(void *data, struct zwp_input_method_v2 *obj)
{
    (void)data;
    if (obj) zwp_input_method_v2_destroy(obj);
    if (im == obj) im = NULL;
    im_pending_active = 0;
    im_pending_purpose = 0;
    im_password = 0;
    osk_hide_due = -1;
}

static const struct zwp_input_method_v2_listener im_listener = {
    .activate = im_on_activate,
    .deactivate = im_on_deactivate,
    .surrounding_text = im_on_surrounding_text,
    .text_change_cause = im_on_text_change_cause,
    .content_type = im_on_content_type,
    .done = im_on_done,
    .unavailable = im_on_unavailable,
};

static void im_setup(void)
{
    if (im || !im_mgr || !layer_globals.seat) return;
    im = zwp_input_method_manager_v2_get_input_method(im_mgr, layer_globals.seat);
    if (im) zwp_input_method_v2_add_listener(im, &im_listener, NULL);
}

/*
 * Top-bar quick control popover (quick_ovl): volume & brightness sliders,
 * quick toggles (Tablet, Kbd, Bluetooth power, Lock, Home), paired Bluetooth
 * device quick connect/disconnect, and tool launchers (Mixer, BT, Net, Settings).
 */
#define QUICK_LOGICAL_W 390
#define QUICK_BT_MAX    4
#define QUICK_HITS_MAX  32

enum quick_hit_kind {
    QH_NONE = 0,
    QH_VOL_MUTE,
    QH_VOL_MINUS,
    QH_VOL_SLIDER,
    QH_VOL_PLUS,
    QH_BRI_MINUS,
    QH_BRI_SLIDER,
    QH_BRI_PLUS,
    QH_TOGGLE_TABLET,
    QH_TOGGLE_KBD,
    QH_TOGGLE_BT,
    QH_ACT_LOCK,
    QH_ACT_HOME,
    QH_BT_DEVICE,
    QH_TOOL_OVERVIEW,
    QH_TOOL_MIXER,
    QH_TOOL_BT,
    QH_TOOL_NET,
    QH_TOOL_SETTINGS,
};

struct quick_hit {
    int x0, y0, x1, y1; /* buffer pixels */
    enum quick_hit_kind kind;
    int index;
};

static struct {
    int have_vol, vol_pct, vol_muted;
    int have_bri, bri_pct;
    int bt_pwr;
    struct base_bt_device bt_devs[QUICK_BT_MAX];
    int bt_count;
    struct quick_hit hits[QUICK_HITS_MAX];
    int nhits;
    int vol_track_x0, vol_track_x1;
    int bri_track_x0, bri_track_x1;
    enum quick_hit_kind drag_kind; /* QH_VOL_SLIDER or QH_BRI_SLIDER while dragging */
    int hover_idx;
    unsigned focus_mark;
} quick_st = { .bt_pwr = -1, .hover_idx = -1 };

static void render_quick(void);
static struct overlay quick_ovl = {
    .ns = "locachy-quick", .render = render_quick, .margin = 6,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

static int quick_slider_pct(int px, int x0, int x1)
{
    if (x1 <= x0 || px <= x0) return 0;
    if (px >= x1) return 100;
    return base_clamp(((px - x0) * 100 + (x1 - x0) / 2) / (x1 - x0), 0, 100);
}

static void quick_add_hit(int x0, int y0, int x1, int y1, enum quick_hit_kind kind, int index)
{
    if (quick_st.nhits >= QUICK_HITS_MAX || x1 <= x0 || y1 <= y0) return;
    quick_st.hits[quick_st.nhits++] = (struct quick_hit){ x0, y0, x1, y1, kind, index };
}

static int quick_hit_at(int px, int py)
{
    for (int i = 0; i < quick_st.nhits; i++) {
        const struct quick_hit *h = &quick_st.hits[i];
        if (px >= h->x0 && px < h->x1 && py >= h->y0 && py < h->y1) return i;
    }
    return -1;
}

static void quick_refresh_data(void)
{
    int vp = 0, vm = 0, bc = 0, bm = 0;
    quick_st.have_vol = base_audio_get(&vp, &vm) == 0;
    if (quick_st.have_vol) { quick_st.vol_pct = base_clamp(vp, 0, 100); quick_st.vol_muted = vm != 0; }
    quick_st.have_bri = base_brightness_get(&bc, &bm) == 0 && bm > 0;
    if (quick_st.have_bri) quick_st.bri_pct = base_clamp((bc * 100 + bm / 2) / bm, 0, 100);
    quick_st.bt_pwr = base_bt_powered();
    quick_st.bt_count = base_clamp(base_bt_paired(quick_st.bt_devs, QUICK_BT_MAX), 0, QUICK_BT_MAX);
}

static int quick_layout_height(uint32_t s120)
{
    int pad = wl_scale_pixels(10, s120);
    int gap = wl_scale_pixels(8, s120);
    int hdr_h = wl_scale_pixels(26, s120);
    int slider_h = wl_scale_pixels(36, s120);
    int btn_h = wl_scale_pixels(38, s120);
    int bt_row_h = wl_scale_pixels(34, s120);
    int h = pad;
    if (quick_st.have_vol) h += hdr_h + slider_h + gap;
    if (quick_st.have_bri) h += hdr_h + slider_h + gap;
    h += btn_h + gap; /* quick toggles row */
    if (quick_st.bt_count > 0) h += hdr_h + quick_st.bt_count * (bt_row_h + gap / 2) + gap / 2;
    h += btn_h + pad; /* tools row */
    return h;
}

static void quick_draw_btn(uint32_t *px, int bw, int bh, int x0, int y0, int x1, int y1,
                           const char *label, int active_on, int hovered, const struct panel_font *f)
{
    uint32_t bg = (hovered || active_on) ? WIN_ON : TOAST_BG;
    uint32_t fg = (hovered || active_on) ? WIN_ON_FG : OVL_FG1;
    uint32_t border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
    panel_fill(px, bw, bh, bw, x0, y0, x1 - x0, y1 - y0, bg);
    panel_fill(px, bw, bh, bw, x0, y0, x1 - x0, 1, border);
    panel_fill(px, bw, bh, bw, x0, y1 - 1, x1 - x0, 1, border);
    panel_fill(px, bw, bh, bw, x0, y0, 1, y1 - y0, border);
    panel_fill(px, bw, bh, bw, x1 - 1, y0, 1, y1 - y0, border);
    if (!f || !label || !label[0]) return;
    int cw = 0, ch = 0;
    panel_font_size(f, &cw, &ch);
    char fit[64];
    int avail = x1 - x0 - 4;
    panel_text_fit(fit, sizeof fit, label, avail > 0 ? avail : 0, f);
    int tw = panel_text_width(fit, f);
    panel_text(px, bw, bh, bw, x0 + (x1 - x0 - tw) / 2, y0 + (y1 - y0 - ch) / 2, fit, fg, bg, f);
}

static void quick_draw_slider_row(uint32_t *px, int bw, int bh, int pad, int y, int row_h, int pct, int muted,
                                  enum quick_hit_kind minus_k, enum quick_hit_kind slider_k, enum quick_hit_kind plus_k,
                                  int *track_x0, int *track_x1, const struct panel_font *f)
{
    int step_w = row_h, gap = pad / 2;
    int m0 = pad, m1 = m0 + step_w, p1 = bw - pad, p0 = p1 - step_w;
    int t0 = m1 + gap, t1 = p0 - gap;
    int idx_m = quick_st.nhits;
    quick_add_hit(m0, y, m1, y + row_h, minus_k, 0);
    if (px) quick_draw_btn(px, bw, bh, m0, y, m1, y + row_h, "-", 0, quick_st.hover_idx == idx_m, f);
    int idx_s = quick_st.nhits;
    quick_add_hit(t0, y, t1, y + row_h, slider_k, 0);
    if (track_x0) *track_x0 = t0;
    if (track_x1) *track_x1 = t1;
    if (px) {
        uint32_t track_bg = theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
        uint32_t fill_c = muted ? theme_argb(THEME_DIM, 0xFF687890u) : WIN_ON;
        uint32_t border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
        int bar_h = row_h / 2, by = y + (row_h - bar_h) / 2;
        panel_fill(px, bw, bh, bw, t0, by, t1 - t0, bar_h, track_bg);
        int fill_w = (t1 - t0) * base_clamp(pct, 0, 100) / 100;
        if (fill_w > 0) panel_fill(px, bw, bh, bw, t0, by, fill_w, bar_h, fill_c);
        panel_fill(px, bw, bh, bw, t0, by, t1 - t0, 1, border);
        panel_fill(px, bw, bh, bw, t0, by + bar_h - 1, t1 - t0, 1, border);
        int knob_w = row_h / 4 > 4 ? row_h / 4 : 4;
        int kx = base_clamp(t0 + fill_w - knob_w / 2, t0, t1 - knob_w);
        panel_fill(px, bw, bh, bw, kx, y + row_h / 6, knob_w, row_h * 2 / 3,
                   quick_st.hover_idx == idx_s ? WIN_ON_FG : OVL_FG1);
    }
    int idx_p = quick_st.nhits;
    quick_add_hit(p0, y, p1, y + row_h, plus_k, 0);
    if (px) quick_draw_btn(px, bw, bh, p0, y, p1, y + row_h, "+", 0, quick_st.hover_idx == idx_p, f);
}

static void quick_paint_body(uint32_t *px, int bw, int bh, uint32_t s120)
{
    int row_px = text_px(s120 / 120.0);
    const struct panel_font *f = panel_font(row_px, 0);
    const struct panel_font *fb = panel_font(row_px, 1);
    int cw = 0, ch = row_px;
    if (f) panel_font_size(f, &cw, &ch);
    uint32_t bg = OVL_BG, border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
    if (px) {
        panel_fill(px, bw, bh, bw, 0, 0, bw, bh, bg);
        panel_fill(px, bw, bh, bw, 0, 0, bw, 2, border);
        panel_fill(px, bw, bh, bw, 0, bh - 2, bw, 2, border);
        panel_fill(px, bw, bh, bw, 0, 0, 2, bh, border);
        panel_fill(px, bw, bh, bw, bw - 2, 0, 2, bh, border);
    }

    quick_st.nhits = 0;
    quick_st.vol_track_x0 = quick_st.vol_track_x1 = 0;
    quick_st.bri_track_x0 = quick_st.bri_track_x1 = 0;

    int pad = wl_scale_pixels(10, s120);
    int gap = wl_scale_pixels(8, s120);
    int hdr_h = wl_scale_pixels(26, s120);
    int slider_h = wl_scale_pixels(36, s120);
    int btn_h = wl_scale_pixels(38, s120);
    int bt_row_h = wl_scale_pixels(34, s120);
    int y = pad;
    char lbl[96];

    if (quick_st.have_vol) {
        if (px) {
            if (quick_st.vol_muted) snprintf(lbl, sizeof lbl, "%s", _("Volume Muted"));
            else snprintf(lbl, sizeof lbl, _("Volume %d%%"), quick_st.vol_pct);
            panel_text(px, bw, bh, bw, pad, y + (hdr_h - ch) / 2, lbl, OVL_FG1, bg, fb ? fb : f);
        }
        int mw = wl_scale_pixels(68, s120);
        int idx_mute = quick_st.nhits;
        quick_add_hit(bw - pad - mw, y, bw - pad, y + hdr_h, QH_VOL_MUTE, 0);
        if (px) {
            quick_draw_btn(px, bw, bh, bw - pad - mw, y, bw - pad, y + hdr_h,
                           quick_st.vol_muted ? _("Unmute") : _("Mute"), quick_st.vol_muted,
                           quick_st.hover_idx == idx_mute, f);
        }
        y += hdr_h;
        quick_draw_slider_row(px, bw, bh, pad, y, slider_h, quick_st.vol_pct, quick_st.vol_muted,
                              QH_VOL_MINUS, QH_VOL_SLIDER, QH_VOL_PLUS,
                              &quick_st.vol_track_x0, &quick_st.vol_track_x1, fb ? fb : f);
        y += slider_h + gap;
    }

    if (quick_st.have_bri) {
        if (px) {
            snprintf(lbl, sizeof lbl, _("Brightness %d%%"), quick_st.bri_pct);
            panel_text(px, bw, bh, bw, pad, y + (hdr_h - ch) / 2, lbl, OVL_FG1, bg, fb ? fb : f);
        }
        y += hdr_h;
        quick_draw_slider_row(px, bw, bh, pad, y, slider_h, quick_st.bri_pct, 0,
                              QH_BRI_MINUS, QH_BRI_SLIDER, QH_BRI_PLUS,
                              &quick_st.bri_track_x0, &quick_st.bri_track_x1, fb ? fb : f);
        y += slider_h + gap;
    }

    /* Quick toggles row. */
    struct { const char *label; enum quick_hit_kind kind; int on; } toggles[5];
    int nt = 0;
    if (bar_tablet_capable) toggles[nt++] = (typeof(toggles[0])){ _("Tablet"), QH_TOGGLE_TABLET, bar_tablet_on };
    toggles[nt++] = (typeof(toggles[0])){ _("Kbd"), QH_TOGGLE_KBD, osk.vis != OSK_HIDDEN };
    if (quick_st.bt_pwr >= 0)
        toggles[nt++] = (typeof(toggles[0])){ quick_st.bt_pwr ? _("BT on") : _("BT off"), QH_TOGGLE_BT, quick_st.bt_pwr > 0 };
    toggles[nt++] = (typeof(toggles[0])){ _("Lock"), QH_ACT_LOCK, 0 };
    toggles[nt++] = (typeof(toggles[0])){ C_("nav", "Home"), QH_ACT_HOME, 0 };
    int row_w = bw - 2 * pad, bgap = gap / 2, tw = (row_w - bgap * (nt - 1)) / nt;
    for (int i = 0; i < nt; i++) {
        int bx0 = pad + i * (tw + bgap), bx1 = i == nt - 1 ? bw - pad : bx0 + tw, hidx = quick_st.nhits;
        quick_add_hit(bx0, y, bx1, y + btn_h, toggles[i].kind, 0);
        if (px) quick_draw_btn(px, bw, bh, bx0, y, bx1, y + btn_h, toggles[i].label,
                               toggles[i].on, quick_st.hover_idx == hidx, f);
    }
    y += btn_h + gap;

    /* Paired Bluetooth devices (up to QUICK_BT_MAX). */
    if (quick_st.bt_count > 0) {
        if (px) panel_text(px, bw, bh, bw, pad, y + (hdr_h - ch) / 2, _("Bluetooth"), OVL_FG2, bg, fb ? fb : f);
        y += hdr_h;
        int act_w = wl_scale_pixels(96, s120);
        for (int i = 0; i < quick_st.bt_count; i++) {
            const struct base_bt_device *d = &quick_st.bt_devs[i];
            int hidx = quick_st.nhits;
            quick_add_hit(pad, y, bw - pad, y + bt_row_h, QH_BT_DEVICE, i);
            if (px) {
                char fit[64];
                int name_w = bw - 2 * pad - act_w - gap;
                panel_text_fit(fit, sizeof fit, d->name[0] ? d->name : d->path, name_w > 0 ? name_w : 0, f);
                panel_text(px, bw, bh, bw, pad, y + (bt_row_h - ch) / 2, fit, OVL_FG1, bg, f);
                quick_draw_btn(px, bw, bh, bw - pad - act_w, y, bw - pad, y + bt_row_h,
                               d->connected ? _("Disconnect") : _("Connect"), d->connected,
                               quick_st.hover_idx == hidx, f);
            }
            y += bt_row_h + gap / 2;
        }
        y += gap / 2;
    }

    /* Tools row: Overview, Mixer, BT, Net, Settings. */
    const struct { const char *label; enum quick_hit_kind kind; } tools[5] = {
        { _("Overview"), QH_TOOL_OVERVIEW }, { _("Mixer"), QH_TOOL_MIXER },
        { _("BT"), QH_TOOL_BT }, { _("Net"), QH_TOOL_NET }, { _("Settings"), QH_TOOL_SETTINGS },
    };
    int ttw = (row_w - bgap * 4) / 5;
    for (int i = 0; i < 5; i++) {
        int bx0 = pad + i * (ttw + bgap), bx1 = i == 4 ? bw - pad : bx0 + ttw, hidx = quick_st.nhits;
        quick_add_hit(bx0, y, bx1, y + btn_h, tools[i].kind, 0);
        if (px) quick_draw_btn(px, bw, bh, bx0, y, bx1, y + btn_h, tools[i].label,
                               0, quick_st.hover_idx == hidx, f);
    }
}

static void render_quick(void)
{
    struct overlay *o = &quick_ovl;
    if (!quick_shown || !active || !layer_globals.compositor || !layer_globals.layer_shell) {
        if (o->l.surf) { overlay_destroy(o); if (display) wl_display_flush(display); }
        return;
    }
    struct wl_output *out = NULL;
    uint32_t s120 = overlay_prepare(o, &out);
    int want_px_h = quick_layout_height(s120);
    uint32_t want_h = (uint32_t)(((uint64_t)want_px_h * 120 + s120 - 1) / s120);
    if (!overlay_begin_px(o, out, s120, QUICK_LOGICAL_W, want_h, 0)) return;
    quick_paint_body(o->px, o->bw, o->bh, s120);
    overlay_end(o);
}

static void quick_open(struct bar *b)
{
    if (quick_shown || !active || choose.client >= 0 || again.shown) return;
    launcher_close();
    base_tablet_state(TABLET_STATE, &bar_tablet_capable, &bar_tablet_on);
    osk_ensure_init();
    quick_refresh_data();
    quick_st.drag_kind = QH_NONE;
    quick_st.hover_idx = -1;
    quick_st.focus_mark = focus_changes;
    quick_ovl.pin = b ? b->output : NULL;
    quick_shown = 1;
    quick_dirty = 0;
    catchers(1);
    regrab();
    render_quick();
}

static void quick_close(void)
{
    if (!quick_shown) return;
    quick_shown = 0;
    quick_dirty = 0;
    quick_st.drag_kind = QH_NONE;
    quick_st.hover_idx = -1;
    quick_ovl.pin = NULL;
    overlay_destroy(&quick_ovl);
    if (!launcher_shown && !question_active()) catchers(0);
    regrab();
    if (display) wl_display_flush(display);
}

static void quick_drag_cancel(void)
{
    quick_st.drag_kind = QH_NONE;
    if (quick_st.hover_idx >= 0) {
        quick_st.hover_idx = -1;
        if (quick_shown) quick_dirty = 1;
    }
}

static void quick_apply_slider(enum quick_hit_kind kind, int px)
{
    if (kind == QH_VOL_SLIDER && quick_st.have_vol) {
        int pct = quick_slider_pct(px, quick_st.vol_track_x0, quick_st.vol_track_x1);
        if (pct != quick_st.vol_pct || quick_st.vol_muted) {
            quick_st.vol_pct = pct;
            quick_st.vol_muted = 0;
            base_audio_set(pct, 1);
            quick_dirty = bars_dirty = 1;
        }
    } else if (kind == QH_BRI_SLIDER && quick_st.have_bri) {
        int pct = quick_slider_pct(px, quick_st.bri_track_x0, quick_st.bri_track_x1);
        if (pct != quick_st.bri_pct) {
            quick_st.bri_pct = pct;
            base_brightness_set(pct, 100);
            quick_dirty = bars_dirty = 1;
        }
    }
}

static void quick_activate_hit(const struct quick_hit *h)
{
    if (!h) return;
    switch (h->kind) {
    case QH_VOL_MUTE:
        base_audio_key(K_VOL_MUTE, NULL, 0);
        quick_refresh_data();
        quick_dirty = bars_dirty = 1;
        break;
    case QH_VOL_MINUS:
    case QH_VOL_PLUS:
        if (quick_st.have_vol) {
            quick_st.vol_pct = base_clamp(quick_st.vol_pct + (h->kind == QH_VOL_PLUS ? 5 : -5), 0, 100);
            quick_st.vol_muted = 0;
            base_audio_set(quick_st.vol_pct, 1);
            quick_dirty = bars_dirty = 1;
        }
        break;
    case QH_BRI_MINUS:
    case QH_BRI_PLUS:
        if (quick_st.have_bri) {
            quick_st.bri_pct = base_clamp(quick_st.bri_pct + (h->kind == QH_BRI_PLUS ? 10 : -10), 1, 100);
            base_brightness_set(quick_st.bri_pct, 100);
            quick_dirty = bars_dirty = 1;
        }
        break;
    case QH_TOGGLE_TABLET:
        tablet_toggle_send();
        quick_close();
        break;
    case QH_TOGGLE_KBD:
        quick_close();
        osk_bar_toggle();
        break;
    case QH_TOGGLE_BT:
        if (quick_st.bt_pwr >= 0) {
            int next = !quick_st.bt_pwr;
            if (base_bt_set_power(next) == 0) quick_st.bt_pwr = next;
            quick_dirty = bars_dirty = 1;
        }
        break;
    case QH_ACT_LOCK:
    case QH_ACT_HOME:
        quick_close();
        kill(getppid(), h->kind == QH_ACT_LOCK ? SIGUSR2 : SIGUSR1);
        break;
    case QH_BT_DEVICE:
        if (h->index >= 0 && h->index < quick_st.bt_count) {
            struct base_bt_device *d = &quick_st.bt_devs[h->index];
            int next = !d->connected;
            if (base_bt_connect(d->path, next) == 0) d->connected = next;
            quick_dirty = bars_dirty = 1;
        }
        break;
    case QH_TOOL_OVERVIEW:
        quick_close();
        BAR_OVERVIEW_SPAWN();
        break;
    case QH_TOOL_MIXER:
        quick_close();
        window_open("mixer", NULL);
        break;
    case QH_TOOL_BT:
        quick_close();
        status_open(PANEL_BLOCK_BLUETOOTH);
        break;
    case QH_TOOL_NET:
        quick_close();
        window_open("settings", "network");
        break;
    case QH_TOOL_SETTINGS:
        quick_close();
        window_open("settings", NULL);
        break;
    default:
        break;
    }
}

static void quick_press(double lx, double ly, int is_touch)
{
    (void)is_touch;
    if (!quick_shown) return;
    int px = 0, py = 0;
    overlay_surface_coords(&quick_ovl, lx, ly, &px, &py);
    int idx = quick_hit_at(px, py);
    if (idx < 0) return;
    const struct quick_hit *h = &quick_st.hits[idx];
    if (h->kind == QH_VOL_SLIDER || h->kind == QH_BRI_SLIDER) {
        quick_st.drag_kind = h->kind;
        quick_apply_slider(h->kind, px);
    } else {
        quick_st.drag_kind = QH_NONE;
        quick_activate_hit(h);
    }
}

static void quick_drag(double lx, double ly)
{
    if (!quick_shown || quick_st.drag_kind == QH_NONE) return;
    int px = 0, py = 0;
    overlay_surface_coords(&quick_ovl, lx, ly, &px, &py);
    quick_apply_slider(quick_st.drag_kind, px);
}

static void quick_release(double lx, double ly)
{
    if (!quick_shown || quick_st.drag_kind == QH_NONE) return;
    quick_drag(lx, ly);
    quick_st.drag_kind = QH_NONE;
}

static void chooser_select(int item)
{
    if (!choices.count) return;
    item = base_clamp(item, 0, choices.count - 1);
    if (item != choices.selected) {
        choices.selected = item;
        question_dirty = 1;
    }
}

/* A key while the chooser or warning is up. */
static void chooser_key(int code)
{
    if (!active || (!again.shown && choose.client < 0)) return;
    if (again.shown) {
        char name[OPEN_NAME], target[4096];
        int own_tor = again.own_tor, client = again.client;
        if (again.wait_release) return;
        if (code == KEY_ESC) {
            say("locachy-bar: %s %s", again.name, own_tor ? "own-tor start cancelled" : "left without a window");
            close_again();
            return;
        }
        if (code != KEY_ENTER && code != KEY_KPENTER) return;
        memcpy(name, again.name, sizeof name);
        memcpy(target, again.target, sizeof target);
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING });
        if (own_tor && client >= 0) deliver_app(client, name, target, 1);
        else if (own_tor) { say("locachy-bar: %s: starting with its own Tor", name); container_open(name, 1); }
        else { say("locachy-bar: %s: its program again", name); run_app_mode("again", 0, name, NULL); }
        return;
    }
    if (code == KEY_ESC) {
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER, .reply = "error cancelled" });
        return;
    }
    if (overlay_list_key(&choices, code, 0, &question_dirty)) return;
    if (code >= KEY_1 && code <= KEY_9 && code - KEY_1 < choices.count) chooser_select(code - KEY_1);
    else if (code == KEY_ENTER || code == KEY_KPENTER || code == KEY_A) {
        if (choices.selected < 0 || choices.selected >= choices.count) return;
        if (choose.more && choices.selected == choices.count - 1) { /* Other container... */
            struct base_open_choice choice;
            if (base_open_choose(choose.type, CHOICES, 1, &choice) < 0) {
                say("locachy-bar: cannot list open programs: %s", strerror(errno));
                return;
            }
            chooser_copy(&choice);
            base_open_choice_clear(&choice);
            overlay_destroy(&question);
            question_dirty = 1;
            return;
        }
        if (code == KEY_A) {
            open_set_rule(choose.type, choose.names[choices.selected]);
        }
        int client = choose.client;
        char name[OPEN_NAME];
        snprintf(name, sizeof name, "%s", choose.names[choices.selected]);
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER });
        deliver(client, name, 1);
    }
}

static int question_row(double x, double y, int *col)
{
    const struct overlay *o = &question;
    if (!o->l.configured || o->cw <= 0 || o->ch <= 0 || x < 0 || y < 0 || x >= o->l.w || y >= o->l.h) return -1;
    int px = 0, py = 0;
    overlay_surface_coords(o, x, y, &px, &py);
    *col = px / o->cw;
    return py / o->ch;
}

static int question_key_at(int row, int col)
{
    int pad = col % CH_BUTTON_WIDTH;
    int arow = again.shown ? 6 : CH_ROW_FIRST + choices.count + 1;
    if (row != arow || col >= CH_COLS || pad < 1 || pad >= CH_BUTTON_WIDTH - 1) return 0;
    int key = question_keys[col / CH_BUTTON_WIDTH];
    return again.shown && key == KEY_A ? 0 : key;
}

static void overlay_hover(struct wl_surface *s, double x, double y)
{
    if (s == launcher_ovl.l.surf) {
        int i = launcher_row(y);
        if (i >= 0 && i != launcher.list.selected) { launcher.list.selected = i; launcher_dirty = 1; }
    } else if (s == question.l.surf) {
        int col = 0, row = question_row(x, y, &col), key = question_key_at(row, col);
        int item = overlay_list_at(&choices, row);
        if (question_hover_key != key) question_dirty = 1;
        question_hover_key = key;
        if (!again.shown && item >= 0) chooser_select(item);
    } else if (s == osk_ovl.l.surf) {
        osk_pointer_event(1, x, y);
    } else if (s == quick_ovl.l.surf && quick_shown) {
        int px = 0, py = 0;
        overlay_surface_coords(&quick_ovl, x, y, &px, &py);
        if (quick_st.drag_kind != QH_NONE) { quick_apply_slider(quick_st.drag_kind, px); return; }
        int h = quick_hit_at(px, py);
        if (h != quick_st.hover_idx) { quick_st.hover_idx = h; quick_dirty = 1; }
    }
}

static void question_outside_click(void)
{
    if (again.shown && active) close_again();
    else chooser_key(KEY_ESC);
}

static void question_click(double x, double y, uint32_t button)
{
    if (button == BTN_RIGHT) {
        question_outside_click();
        return;
    }
    int col = 0, row = question_row(x, y, &col), item = overlay_list_at(&choices, row);
    if (!again.shown && item >= 0) {
        chooser_select(item);
        chooser_key(KEY_ENTER);
    } else {
        int key = question_key_at(row, col);
        if (key == KEY_ESC || row < 0) question_outside_click();
        else if (key) chooser_key(key);
    }
}

static void question_wheel(double delta)
{
    if (again.shown || choose.client < 0) return;
    chooser_select(choices.selected + wheel_steps(&question_scroll, delta));
}

static void open_request(void)
{
    char request[4300], with[OPEN_NAME] = "", why[512];
    int client = accept_request(open_fd, request, sizeof request, 1, 500);
    if (client < 0) return;
    if (!active) {
        answer(client, "error the shared display is not on the screen%s", "");
        return;
    }
    if (question_active()) {
        answer(client, "error a question is on the screen%s", "");
        return;
    }
    const char *target, *space;
    if (strncmp(request, "open ", 5) == 0) {
        target = request + 5;
    } else if (strncmp(request, "with ", 5) == 0 && (space = strchr(request + 5, ' '))) {
        size_t len = (size_t)(space - (request + 5));
        memcpy(with, request + 5, len < sizeof with ? len : sizeof with - 1);
        target = space + 1;
    } else {
        answer(client, "error unknown request%s", "");
        return;
    }
    /* Identify caller's cgroup, root/host status and whether it is isolated. */
    const struct base_unix_policy policy = { .flags = BASE_UNIX_ALLOW_NO_PIDFD };
    struct base_unix_peer peer;
    if (base_unix_peer(client, &policy, &peer) < 0) {
        answer(client, "error caller is gone%s", "");
        return;
    }
    enum base_cgroup_peer_kind kind = base_cgroup_peer_kind(peer.cgroup);
    int root = peer.id.uid == 0;
    int named = base_cgroup_peer_name(peer.cgroup, "/app_", choose.from, sizeof choose.from);
    base_unix_peer_close(&peer);
    if (kind == BASE_PEER_UNKNOWN || (kind != BASE_PEER_HOST && named != 1)) {
        answer(client, "error caller is gone%s", "");
        return;
    }
    if (kind == BASE_PEER_HOST) snprintf(choose.from, sizeof choose.from, "host");
    choose.from_root = root && kind != BASE_PEER_CONTAINER;
    const char prefix[] = "window-archive-", *seq = choose.from + sizeof prefix - 1;
    choose.from_archive = choose.from_root && kind == BASE_PEER_WINDOW &&
                          strncmp(choose.from, prefix, sizeof prefix - 1) == 0 &&
                          seq[0] && seq[strspn(seq, "0123456789")] == '\0';
    choose.from_isolated = !choose.from_root &&
                           !(kind == BASE_PEER_HOST || (kind == BASE_PEER_CONTAINER && open_host(choose.from)));
    if (open_normalize(target, choose.target, sizeof choose.target) < 0) {
        answer(client, "error %s is neither a path nor a URL", target);
        return;
    }
    if (choose.from_isolated && choose.target[0] == '/' && !shared_as_user(choose.target, why, sizeof why)) {
        answer(client, "error %s", why);
        return;
    }
    open_as_user(1);
    int typed = open_type(choose.target, choose.type, sizeof choose.type);
    open_as_user(0);
    if (typed < 0) {
        answer(client, "error cannot tell what %s is", choose.target);
        return;
    }
    const char *prefer = NULL;
    if (with[0]) {
        if (choose.from_isolated && open_host(with) && opens_type(with, choose.type)) {
            prefer = with;
        } else if (!choose.from_root || strcmp(with, "ask") != 0) {
            deliver(client, with, choose.from_root);
            return;
        }
    } else if (strcmp(choose.type, "inode/directory") == 0) {
        /* Folders open in a file manager window of their own on this display
         * (files shows only the user's home, checked as the user). */
        if (!base_native_validate(base_native_find("files"), choose.target, 0)) {
            answer(client, "error cannot show %s", choose.target);
            return;
        }
        say("locachy-bar: open folder %s from %s in a file manager window", choose.target, choose.from);
        window_open("files", choose.target);
        answer(client, "ok files%s", "");
        return;
    }
    struct base_open_choice choice;
    if (base_open_choose(choose.type, CHOICES, 0, &choice) < 0) {
        snprintf(why, sizeof why, _("Cannot list programs to open this file: %s"), strerror(errno));
        answer(client, "error %s", why);
        return;
    }
    if (!with[0] && choice.preferred &&
        (choice.rule == OPEN_RULE_CONTAINER || !(choose.from_isolated && open_host(choice.preferred)))) {
        deliver(client, choice.preferred, choice.rule == OPEN_RULE_CONTAINER);
    } else if (!active) {
        answer(client, "error the shared display is not on the screen to choose the program%s", "");
    } else {
        chooser_copy(&choice);
        const char *want = prefer && prefer[0] ? prefer : choose.has_rule ? choose.rule : NULL;
        for (int i = 0; want && i < choices.count - choose.more; i++)
            if (strcmp(choose.names[i], want) == 0) choices.selected = i;
        modal_step(MODAL_SHOW, (struct modal_payload){ .kind = MODAL_CHOOSER, .client = client });
    }
    base_open_choice_clear(&choice);
}

/* Every Rime event can commit, including a modifier or its release. Deliver
 * it now, before forwarding the event, and abandon stale work after handover. */
static int drain_ime_commit(int epoch)
{
    const char *commit = ime_get_commit();
    if (commit && commit[0]) vkbd_type_utf8(commit);
    return epoch == input_epoch;
}

static void handle_kbd_event(int fd)
{
    static struct input_event released[KEY_MAX + 1];
    static int nreleased;
    struct input_event ev;
    int device = -1;
    for (int i = 0; i < nkbds; i++) if (kbds[i] == fd) device = i;
    /* Drain queued SYN_DROPPED releases and read evdev events from fd. */
    for (;;) {
        if (nreleased > 0) ev = released[--nreleased];
        else {
            if (read(fd, &ev, sizeof ev) != sizeof ev) break;
            if (device >= 0) {
                if (ev.type == EV_SYN && ev.code == SYN_DROPPED) { kbd_dropping[device] = 1; continue; }
                if (kbd_dropping[device]) {
                    if (ev.type != EV_SYN || ev.code != SYN_REPORT) continue;
                    kbd_dropping[device] = 0;
                    unsigned long down[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
                    if (ioctl(fd, EVIOCGKEY(sizeof down), down) >= 0) {
                        for (int code = 1; code <= KEY_MAX; code++) {
                            int kernel = (down[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1;
                            if (kbd_down[device][code] && !kernel)
                                released[nreleased++] = (struct input_event){ .type = EV_KEY, .code = (unsigned short)code };
                        }
                    }
                    continue;
                }
            }
        }
        if (device < 0 || ev.type != EV_KEY || !active || ev.code > KEY_MAX || !nlayouts || ev.value < 0 || ev.value > 2) continue;
        int dl = kbd_layout[device];
        cur_layout = dl;
        int caps_before = caps_locked(), was_down = kbd_down[device][ev.code];
        xkb_keysym_t sym_before = xkb_state_key_get_one_sym(layouts[dl].st, (xkb_keycode_t)ev.code + 8);
        /* X11 modifier bits as librime's standard front ends use them. Num Lock
         * stays in XKB's resolved keysym (KP_1 versus KP_End), not in Rime's mask. */
        static const struct { const char *name; unsigned int mask; } rime_mods[] = {
            { XKB_MOD_NAME_SHIFT, 1u << 0 }, { XKB_MOD_NAME_CAPS, 1u << 1 },
            { XKB_MOD_NAME_CTRL, 1u << 2 }, { XKB_MOD_NAME_ALT, 1u << 3 },
            { XKB_MOD_NAME_LOGO, 1u << 6 },
        };
        unsigned int mask_before = 0;
        for (size_t i = 0; i < sizeof rime_mods / sizeof *rime_mods; i++) {
            if (xkb_state_mod_name_is_active(layouts[dl].st, rime_mods[i].name, XKB_STATE_MODS_EFFECTIVE) > 0)
                mask_before |= rime_mods[i].mask;
        }
        if (ev.value != 2) {
            int down = ev.value != 0;
            keys_down += down - was_down;
            kbd_down[device][ev.code] = (uint8_t)down;
            if (down != was_down) {
                feed_key(dl, ev.code, down);
                int locks = layout_locks(dl);
                if (layouts[dl].st) {
                    for (int m = 0; m < nlayouts; m++) if (m != dl) layout_apply_locks(&layouts[m], locks);
                }
                if (locks != bar_locks) {
                    /* A lock key: process 1 is told (it may not see it);
                     * held here, labwc too, through the seat's layout. */
                    bar_locks = locks;
                    report_locks();
                    if (grabbed && layouts[active_layout].vkbd) {
                        use_layout(active_layout);
                        wl_display_flush(display);
                    }
                }
            }
        }
        /* A shifted lock such as JIS Shift+Eisu has no unshifted Caps role.
         * Follow the actual XKB lock transition, and its matching release. */
        int caps_after = caps_locked();
        if (ev.value == 1 && (caps_after != caps_before || sym_before == XKB_KEY_Caps_Lock))
            kbd_caps[device][ev.code] = 1;
        int caps_key = kbd_caps[device][ev.code];
        if (ev.value == 0) kbd_caps[device][ev.code] = 0;
        /* Num Lock passes on as a key, as before; its lock is in every layout's state. */
        int role = ev.code < 256 ? layouts[dl].role[ev.code] : 0, is_mod = (role & ~ROLE_NUM) != 0 || caps_key;
        update_xkb_modifiers();
        if ((caps_key || (role & KEYS_CAPS)) && ev.value != 2) {
            /* Rime as its front ends tell it: the key with the lock before
             * it, then the lock after; it ends what is being composed. */
            ime_set_caps(caps_after);
            if (grabbed) {
                render_bot_bar();
            }
        }

        /* The modifiers, to the seat's layout; another layout gets them
         * with its next key. While composing in Chinese mode, suppress new
         * depressed modifiers (e.g. Ctrl for Ctrl+1..0 selection) so the
         * focused client does not see them; any forwarded combo sends live
         * modifiers through use_layout() right before its key. */
        if (grabbed && is_mod && layouts[active_layout].vkbd) {
            int suppress = ev.value != 0 && ime_mode() == IME_MODE_CN && ime_overlay_active() &&
                           !(caps_key || (role & KEYS_CAPS));
            if (!suppress) {
                use_layout(active_layout);
                wl_display_flush(display);
            }
        }

        if (ev.value == 0) {
            if (keys_down == 0) again.wait_release = 0;
            if (grabbed) {
                int epoch = input_epoch;
                ime_key_event(caps_key ? XKB_KEY_Caps_Lock : sym_before, mask_before | (1u << 30));
                if (!drain_ime_commit(epoch)) continue;
            }
            int fl = kbd_forwarded[device][ev.code] - 1;
            kbd_forwarded[device][ev.code] = 0;
            if (release_forwarded_key(fl, ev.code)) wl_display_flush(display);
            if (keys_down == 0 && grabbed != want_grab) set_grab(want_grab);
            continue;
        }

        int act = keys_device_action(fd, ev.code, ctrl, alt, shift, meta);
        if (act == K_ACT_HOME || act == K_ACT_LOCK) {
            /* Process 1 sees the key itself unless it is grabbed here. First,
             * also over a question: home and the lock always work, and the
             * question stays as it is for when the screen comes back. */
            if (ev.value == 1 && grabbed) {
                set_grab(0);
                /* locachy-seat asks for home, or to lock */
                kill(getppid(), act == K_ACT_HOME ? SIGUSR1 : SIGUSR2);
            }
            continue;
        }
        if (act == K_ACT_TABLET) {
            if (ev.value == 1 && !was_down && grabbed) {
                report_activity();
                tablet_toggle_send();
            }
            continue;
        }
        if (question_active()) {
            if (!is_mod && ev.value == 1 && !was_down &&
                (again.shown || choose.client >= 0)) {
                report_activity();
                chooser_key(ev.code);
            }
            continue;
        }

        /* The launcher: Alt+F1 opens or closes it (unless rc.conf binds
         * that); while it is up, every key but rc.conf's is its own. */
        if (!act && ev.code == KEY_F1 && alt && !ctrl && !shift && !meta) {
            if (ev.value == 1) {
                report_activity();
                launcher_toggle(NULL);
            }
            continue;
        }
        if (launcher_shown && !act) {
            if (!is_mod) {
                if (ev.value == 1) report_activity();
                launcher_key(ev.code, sym_before, ev.value);
            }
            continue;
        }
        if (quick_shown && !act) {
            if (!is_mod && ev.value == 1) {
                report_activity();
                if (ev.code == KEY_ESC) quick_close();
            }
            continue;
        }
        if (!act && desktop_wait_generation && ctrl) {
            int mods = KEYS_CTRL | (alt ? KEYS_ALT : 0) | (shift ? KEYS_SHIFT : 0) |
                       (meta ? KEYS_META : 0) | (altgr ? KEYS_ALTGR : 0);
            if (key_action(translate_code(fd, ev.code), mods) == ACT_QUIT && desktop_wait_accepts_input()) {
                if (ev.value == 1 && !was_down) {
                    report_activity();
                    desktop_wait_pressed = 0;
                    desktop_wait_close();
                }
                continue;
            }
        }
        if (act == K_CTRL_SPACE || act == K_ACT_IME_CN || act == K_ACT_IME_RAW || act == K_ACT_IME_WIDTH) {
            const char *msg;
            int epoch = input_epoch;
            if (ev.value == 1) report_activity();
            if (ev.value == 1 && ime_action(act, &msg)) {
                /* English mode's word is committed when the mode changes:
                 * typed now, while the keyboard is still the bar's. */
                if (!drain_ime_commit(epoch)) continue;
                regrab();
                if (msg) {
                    notice(msg);
                }
            }
            continue;
        }
        int volume = act == K_VOL_UP || act == K_VOL_DOWN;
        int brightness = act == K_BRI_UP || act == K_BRI_DOWN;
        if (volume || brightness || act == K_VOL_MUTE || act == K_MIC_MUTE) {
            char msg[64];
            if (ev.value == 1) report_activity();
            if ((ev.value == 1 || volume || brightness) &&
                (brightness ? base_brightness_key(act, msg, sizeof msg) : base_audio_key(act, msg, sizeof msg)) == 0)
                notice(msg);
            continue;
        }
        if (!grabbed) continue;
        if (is_mod || (role & ROLE_NUM)) {
            if (ev.value == 1) report_activity();
            int epoch = input_epoch;
            ime_key_event(caps_key ? XKB_KEY_Caps_Lock : sym_before, mask_before);
            if (!drain_ime_commit(epoch)) continue;
            if (bot_ime_shown || ime_overlay_active()) {
                render_bot_bar();
                if (display) wl_display_flush(display);
            }
            continue;
        }
        /* Chinese mode's width: key_ime_width_cn (Ctrl+. and Shift+Space, as in
         * Chinese input methods). */
        if (ime_mode() == IME_MODE_CN && width_key(dl, ev.code)) {
            if (ev.value == 1) report_activity();
            const char *msg = ev.value == 1 ? ime_toggle_width() : NULL;
            if (msg) {
                notice(msg);
            }
            continue;
        }

        /* A dead key and what follows it: composed here, as fcitx5 does
         * before Rime, and typed; while composing, and when the sequence
         * goes nowhere, the keys are dropped (libxkbcommon's cancel). In
         * direct input the keys pass on, and the application composes. */
        if (compose_st && ev.value == 1 && !ctrl && !alt && !meta && ime_mode() != IME_MODE_RAW &&
            xkb_compose_state_feed(compose_st, xkb_state_key_get_one_sym(layouts[dl].st,
                                                                         (xkb_keycode_t)ev.code + 8)) ==
                XKB_COMPOSE_FEED_ACCEPTED) {
            enum xkb_compose_status status = xkb_compose_state_get_status(compose_st);
            if (status == XKB_COMPOSE_COMPOSED) {
                char utf8[64];
                xkb_compose_state_get_utf8(compose_st, utf8, sizeof utf8);
                if (utf8[0]) vkbd_type_utf8(utf8);
                wl_display_flush(display);
            }
            if (status != XKB_COMPOSE_NOTHING) {
                if (ev.value == 1 && status != XKB_COMPOSE_COMPOSED) report_activity();
                if (status != XKB_COMPOSE_COMPOSING) xkb_compose_state_reset(compose_st);
                continue;
            }
        }

        int epoch = input_epoch;
        int k = translate_code(fd, ev.code);
        if (!k && ctrl && !alt && !shift && sym_before >= XKB_KEY_KP_0 && sym_before <= XKB_KEY_KP_9) {
            k = K_CTRL_0 + (int)(sym_before - XKB_KEY_KP_0);
        }
        int candidate = !alt && !meta && !altgr &&
                        ((!ctrl && k >= '0' && k <= '9') || (k >= K_CTRL_0 && k <= K_CTRL_0 + 9));
        int taken = candidate ? ime_process_key(k) : ime_key_event(sym_before, mask_before);
        if (!drain_ime_commit(epoch)) continue;
        if (taken) {
            if (ev.value == 1) report_activity();
            render_bot_bar();
            if (display) wl_display_flush(display);
        } else if (ev.code <= KEY_MAX && layout_vkbd(&layouts[dl])) {
            /* Through the keyboard's layout's virtual keyboard; released
             * and repeated through the one it was pressed on. */
            uint32_t t = (uint32_t)base_monotonic_ms();
            if (ev.value == 1 && !kbd_forwarded[device][ev.code]) {
                kbd_forwarded[device][ev.code] = (uint8_t)(dl + 1);
                if (layouts[dl].down[ev.code]++ == 0)
                    zwp_virtual_keyboard_v1_key(use_layout(dl), t, ev.code, WL_KEYBOARD_KEY_STATE_PRESSED);
            } else if (ev.value == 2 && kbd_forwarded[device][ev.code]) {
                struct zwp_virtual_keyboard_v1 *k = use_layout(kbd_forwarded[device][ev.code] - 1);
                zwp_virtual_keyboard_v1_key(k, t, ev.code, WL_KEYBOARD_KEY_STATE_RELEASED);
                zwp_virtual_keyboard_v1_key(k, t, ev.code, WL_KEYBOARD_KEY_STATE_PRESSED);
            }
            if (bot_ime_shown || ime_overlay_active()) {
                render_bot_bar();
            }
            wl_display_flush(display);
        }
    }
}

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver)
{
    (void)data;
    static const struct { const struct wl_interface *type; uint32_t max; void *slot; } globals[] = {
        { &wl_compositor_interface, 4, &layer_globals.compositor }, { &wl_shm_interface, 1, &layer_globals.shm },
        { &zwlr_layer_shell_v1_interface, 1, &layer_globals.layer_shell },
        { &zwp_virtual_keyboard_manager_v1_interface, 1, &vkbd_mgr },
        { &zwp_input_method_manager_v2_interface, 1, &im_mgr },
        { &wp_fractional_scale_manager_v1_interface, 1, &layer_globals.scale_mgr },
        { &wp_viewporter_interface, 1, &layer_globals.viewporter },
        { &zwp_relative_pointer_manager_v1_interface, 1, &relative_mgr },
    };
    for (size_t i = 0; i < sizeof globals / sizeof *globals; i++) {
        /* SHM frames use wl_surface.damage_buffer, which needs version 4. */
        if (globals[i].type == &wl_compositor_interface && ver < 4) continue;
        if (wl_bind_once(reg, name, iface, ver, globals[i].type, globals[i].max, globals[i].slot, NULL, NULL)) {
            if (globals[i].type == &zwp_input_method_manager_v2_interface) im_setup();
            return;
        }
    }
    int had_seat = layer_globals.seat != NULL;
    if (wl_bind_once(reg, name, iface, ver, &wl_seat_interface, 1, &layer_globals.seat, NULL, NULL)) {
        if (!had_seat && layer_globals.seat) {
            wl_seat_devices_attach(&seat_dev, layer_globals.seat);
            im_setup();
        }
    } else if (!wl_toplevel_list_bind(&win_list, reg, name, iface, ver) && strcmp(iface, wl_output_interface.name) == 0) {
        struct bar *b = calloc(1, sizeof *b);
        if (b) {
            b->name = name;
            if (wl_output_watch(&b->l.watch, reg, name, ver, NULL, NULL) < 0) {
                say("locachy-bar: cannot bind screen %u: %s", name, strerror(errno));
                free(b);
                return;
            }
            b->output = b->l.watch.snapshot.output;
            b->since = -10;
            b->next = bars;
            bars = b;
            say("locachy-bar: screen %u appeared", name);
        }
    }
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data;
    (void)reg;
    for (struct bar **p = &bars; *p; p = &(*p)->next) {
        struct bar *b = *p;
        if (b->name == name) {
            say("locachy-bar: screen %u went away", name);
            reset_keyboard_state();
            launcher_close(); /* the screens it was opened over changed */
            quick_close();
            layer_destroy(&b->catcher);
            b->catch_mapped = 0;
            *p = b->next;
            for (size_t i = 0; i < sizeof overlays / sizeof *overlays; i++) {
                if (overlays[i]->pin == b->output) overlays[i]->pin = NULL;
                if (overlays[i]->output == b->output) {
                    overlay_destroy(overlays[i]);
                    overlays[i]->output = NULL;
                }
            }
            wl_toplevel_drop_output(win_list.first, b->output);
            for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w)) {
                if (w->last == b->output) w->last = NULL;
            }
            destroy_bar_surface(b);
            wl_output_unwatch(&b->l.watch);
            free(b);
            bars_dirty = 1;
            return;
        }
    }
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

/* What the user may still answer or read: bar_exec waits for it to go. */
static int exec_busy(void)
{
    return question_active() || launcher_shown || quick_shown || nnotes > 0 || ime_bar.l.surf != NULL;
}

/* The changed executable, settled, and nothing on the screen to answer. A
 * file changed back (or gone) is no longer wanted. */
static int exec_ready(void)
{
    struct stat st;
    if (!exe_changed()) {
        exec_wanted = 0;
        return 0;
    }
    return stat(exe_path, &st) == 0 && time(NULL) >= st.st_mtime + EXE_SETTLE && !exec_busy();
}

static void keep_open(int fd, int keep)
{
    if (fd >= 0) fcntl(fd, F_SETFD, keep ? 0 : FD_CLOEXEC);
}

/* The new executable in this one's place (see exe_record). Returns only if
 * it cannot be run; this image then goes on as it was. */
static void bar_exec(void)
{
    exec_wanted = 0;
    sigset_t seat_signals, previous;
    sigprocmask(SIG_BLOCK, seat_signal_set(&seat_signals), &previous); /* their default would end the new image */
    say("locachy-bar: %s is a new build: running it in place (pid %d)", exe_path, (int)getpid());
    set_grab(0); /* no keyboard grabbed, no key held through the virtual keyboard */
    ime_done();  /* Rime's user data saved */
    for (struct tray *t = trays; t; t = t->next) {
        if (t->conn) g_dbus_connection_flush_sync(t->conn, NULL, NULL);
    }
    if (host_notes.conn) g_dbus_connection_flush_sync(host_notes.conn, NULL, NULL);
    if (display) wl_display_flush(display);
    char number[16], list[MAX_KBDS * 12] = "";
    size_t used = 0;
    for (int i = 0; i < nkbds; i++) {
        keep_open(kbds[i], 1);
        used += (size_t)snprintf(list + used, sizeof list - used, "%s%d", i ? "," : "", kbds[i]);
    }
    if (nkbds) setenv("LOCACHY_BAR_KEYBOARDS", list, 1);
    if (bar_locks >= 0) {
        snprintf(number, sizeof number, "%d", bar_locks);
        setenv("LOCACHY_BAR_LOCKS", number, 1);
    }
    struct { int fd; const char *name; } passed[] = {
        { keys_link, "LOCACHY_BAR_KEYS" }, { open_fd, "LOCACHY_BAR_OPEN_FD" }, { bar_fd, "LOCACHY_BAR_FD" },
    };
    for (size_t i = 0; i < sizeof passed / sizeof passed[0]; i++) {
        if (passed[i].fd < 0) continue;
        keep_open(passed[i].fd, 1);
        snprintf(number, sizeof number, "%d", passed[i].fd);
        setenv(passed[i].name, number, 1);
    }
    if (!active) setenv("LOCACHY_BAR_RELEASED", "1", 1);
    execv(exe_path, bar_argv);
    int error = errno;
    for (int i = 0; i < nkbds; i++) keep_open(kbds[i], 0);
    for (size_t i = 0; i < sizeof passed / sizeof passed[0]; i++) {
        keep_open(passed[i].fd, 0);
        unsetenv(passed[i].name);
    }
    unsetenv("LOCACHY_BAR_KEYBOARDS");
    unsetenv("LOCACHY_BAR_LOCKS");
    unsetenv("LOCACHY_BAR_RELEASED");
    ime_init(NULL, NULL);
    set_grab(want_grab);
    sigprocmask(SIG_SETMASK, &previous, NULL);
    say("locachy-bar: cannot run %s (%s); this one goes on", exe_path, strerror(error));
}

/* How long the loop may wait (ms; -1: for an event): until the earliest of
 * the deadlines the ticks keep (a notice's end, a tray or bus retry, a
 * question's, a notification's, a bar surface asked again), and while the
 * shared display is on the screen the clock's next second. Released, the
 * bar draws nothing and wakes only for events. */
static int wait_ms(void)
{
    int osk_waiting_cfg = osk_ovl.l.surf && !osk_ovl.l.configured;
    if (bars_dirty || launcher_dirty || question_dirty || quick_dirty ||
        (osk_inited && osk.dirty && !osk_waiting_cfg))
        return 0;
    double now = uptime(), next = -1;
#define DUE(t) do { double t_ = (t); if (next < 0 || t_ < next) next = t_; } while (0)
    if (toast_active) DUE(toast_expire);
    double tray = tray_due();
    if (tray >= 0) DUE(tray);
    if (!host_notes.conn && !host_notes.connecting) DUE(host_notes.retry_at);
    if (again.watch[0]) DUE(again.watch_until);
    if (again.pending || again.shown) {
        DUE(again.until);
        if (again.pending && !again.shown && active && choose.client < 0) DUE(now);
    }
    if (exec_wanted && !exec_busy()) DUE(now + 1.0); /* the new executable settling */
    for (int i = 0; active && i < nnotes; i++) {
        if (notes[i].time > 0 && notes[i].shown_at > 0) DUE(notes[i].shown_at + notes[i].time / 1000.0);
    }
    for (struct bar *b = bars; b; b = b->next) {
        if (!b->l.surf) DUE(b->since + 1.0);
        else if (b->l.configured && !b->shown && b->retries < 3) DUE(b->since + 3.0);
    }
#undef DUE
    int ms = next < 0 ? -1 : next <= now ? 0 : (int)((next - now) * 1000) + 1;
    int64_t mono_ms = base_monotonic_ms();
    if (osk_hide_due >= 0) {
        int hide_ms = osk_hide_due <= (double)mono_ms ? 0 : (int)(osk_hide_due - (double)mono_ms) + 1;
        if (ms < 0 || hide_ms < ms) ms = hide_ms;
    }
    if (active && osk_inited && osk.vis != OSK_HIDDEN) {
        int osk_ms = osk_next_deadline_ms(&osk, mono_ms);
        if (osk_ms >= 0 && (ms < 0 || osk_ms < ms)) ms = osk_ms;
    }
    if (active) {
        /* Align to 5-second wall-clock boundaries (also exact minute boundaries):
         * avoids 1 Hz wakeups and lets Intel eDP PSR stay engaged when status
         * fields and the HH:MM clock are unchanged. */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int rem_s = 5 - (int)(ts.tv_sec % 5);
        int step = rem_s * 1000 - (int)(ts.tv_nsec / 1000000);
        if (step < 1) step = 5000;
        if (ms < 0 || step < ms) ms = step;
    }
    return ms;
}

int main(int argc, char **argv)
{
    (void)argc;
    exe_record(argv);
    for (int tries = 0; tries < 100; tries++) {
        display = wl_display_connect(NULL);
        if (display) break;
        usleep(50000);
    }
    if (!display) return 1;

    win_list.ops = &win_ops;
    seat_dev.pointer_listener = &pointer_listener;
    seat_dev.on_pointer_made = relative_made;
    seat_dev.on_pointer_lost = relative_lost;
    seat_dev.touch_listener = &touch_listener;
    seat_dev.on_touch_lost = touch_lost;
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &reg_listener, NULL);
    wl_display_roundtrip(display);
    if (!layer_globals.compositor || !layer_globals.shm || !layer_globals.layer_shell) return 1;

    cursor.surface = wl_compositor_create_surface(layer_globals.compositor);
    init_xkb();
    if (!nlayouts) return 1;
    ime_width_reload();
    ime_init(NULL, NULL);
    base_tablet_state(TABLET_STATE, &bar_tablet_capable, &bar_tablet_on);
    osk_config_reload();
    im_setup();
    bar_inherit();
    register_keyboard_signals();
    if (keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "desktop-wait?", NULL });
    app_states_query();   /* and process 1's container states it last passed on */

    if (vkbd_mgr && layer_globals.seat) {
        text_vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkbd_mgr, layer_globals.seat);
        restore_passthrough_keymap(); /* the system's layout's virtual keyboard */
    }

    check_bars();
    wl_display_roundtrip(display);
    open_listen();
    bar_listen();

    int wl_fd = wl_display_get_fd(display);
    time_t last_second = 0;
    /* GLib's sources (the tray's D-Bus connections) are polled here too. */
    GMainContext *gctx = g_main_context_default();
    g_main_context_acquire(gctx);

    for (;;) {
        keyboard_signals();
        if (active && desktop_wait_generation && !desktop_wait.l.surf) render_desktop_wait();
        if (exec_wanted && exec_ready()) bar_exec(); /* returns only if the new executable cannot be run */
        wl_display_flush(display);
        GPollFD gfds[32];
        gint gmax, gtimeout;
        g_main_context_prepare(gctx, &gmax);
        int ngfds = g_main_context_query(gctx, gmax, &gtimeout, gfds, 32);
        if (ngfds > 32) ngfds = 32;
        struct pollfd p[4 + MAX_KBDS + 32 + 3];
        int nbase = 4 + nkbds, chooser_poll = nbase + ngfds + 2;
        p[0] = (struct pollfd){ .fd = wl_fd, .events = POLLIN };
        p[1] = (struct pollfd){ .fd = open_fd, .events = POLLIN }; /* -1: ignored */
        p[2] = (struct pollfd){ .fd = bar_fd, .events = POLLIN };
        p[3] = (struct pollfd){ .fd = keys_link, .events = POLLIN };
        for (int i = 0; i < nkbds; i++) p[4 + i] = (struct pollfd){ .fd = kbds[i], .events = POLLIN };
        for (int i = 0; i < ngfds; i++) p[nbase + i] = (struct pollfd){ .fd = gfds[i].fd, .events = (short)gfds[i].events };
        p[nbase + ngfds] = (struct pollfd){ .fd = tray_watch, .events = POLLIN }; /* -1, -2: ignored */
        p[nbase + ngfds + 1] = (struct pollfd){ .fd = wake_pipe[0], .events = POLLIN };
        p[chooser_poll] = (struct pollfd){ .fd = choose.client, .events = POLLERR | POLLHUP };
        int timeout = wait_ms();
        if (gtimeout >= 0 && (timeout < 0 || gtimeout < timeout)) timeout = gtimeout;
        int polled = poll(p, (nfds_t)(chooser_poll + 1), timeout);
        char drain[4096];
        if (polled > 0 && tray_watch >= 0 && (p[nbase + ngfds].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            short events = p[nbase + ngfds].revents;
            int tablet_changed = 0;
            if ((events & (POLLERR | POLLHUP | POLLNVAL)) ||
                ((events & POLLIN) && base_inotify_drain(tray_watch, 32, tray_watch_event, &tablet_changed) < 0)) {
                close(tray_watch);
                tray_watch = -1;
                tray_watching = 0;
                tablet_watch_wd = -1;
                tablet_changed = 1;
            }
            if (tablet_changed) {
                base_tablet_state(TABLET_STATE, &bar_tablet_capable, &bar_tablet_on);
                if (osk_inited && osk_text_input(&osk, osk.text_active, osk_policy, bar_tablet_on))
                    osk_sync_surface();
                if (quick_shown) quick_dirty = 1;
                bars_dirty = 1;
            }
            tray_changed = 1;
        }
        while (polled > 0 && (p[nbase + ngfds + 1].revents & POLLIN) && read(wake_pipe[0], drain, sizeof drain) > 0) {}
        for (int i = 0; i < ngfds; i++) gfds[i].revents = polled > 0 ? (gushort)p[nbase + i].revents : 0;
        if (g_main_context_check(gctx, gmax, gfds, ngfds)) g_main_context_dispatch(gctx);
        if (polled < 0) { if (errno == EINTR) continue; break; }
        if ((p[0].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(display) < 0) break;
        if (p[chooser_poll].fd >= 0 && p[chooser_poll].fd == choose.client &&
            (p[chooser_poll].revents & (POLLERR | POLLHUP | POLLNVAL)))
            modal_step(MODAL_PEER_GONE, (struct modal_payload){ .kind = MODAL_CHOOSER });
        if (p[1].revents & POLLIN) open_request();
        if (p[2].revents & POLLIN) bar_request();
        int dead = 0, held = nkbds;
        for (int i = 0; i < held; i++) {
            if (p[4 + i].revents & POLLIN) handle_kbd_event(kbds[i]);
            dead |= (p[4 + i].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
        }
        if (dead) drop_dead_keyboards();
        if (p[3].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) keyboards_message(); /* after queued keys */
        if (choose.client >= 0 && !active)
            modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER,
                .reply = "error the shared display left the screen" });
        launcher_tick();
        if (quick_shown && (!active || focus_changes != quick_st.focus_mark)) quick_close();
        else if (quick_shown && quick_dirty) { quick_dirty = 0; render_quick(); }
        osk_hide_tick((double)base_monotonic_ms());
        if (osk_inited && osk.vis != OSK_HIDDEN) {
            if (!active) {
                if (osk_ovl.l.surf) overlay_destroy(&osk_ovl);
            } else if (!osk_ovl.l.surf || osk_ovl.l.configured) {
                if (osk_tick(&osk, base_monotonic_ms(), osk_emit_cb, NULL) || osk.dirty || !osk_ovl.l.surf)
                    render_osk();
            }
        }
        modal_step(MODAL_REPAINT, (struct modal_payload){ 0 });
        if (toast_active && uptime() >= toast_expire) render_bot_bar();
        tray_scan();
        host_notes_tick();
        again_tick();
        notes_tick();
        check_bars();
        /* Refresh status every 5 s (aligned with minute rollovers, only while
         * on screen), or immediately on any event; bar_signature() skips
         * drawing and surface commit when nothing visually changed. */
        time_t tick = time(NULL) / 5;
        if (bars_dirty || (active && tick != last_second)) {
            bars_dirty = 0;
            last_second = tick;
            if (launcher_shown) {
                launcher_refresh_states(); /* without process 1's states: the cgroups since the last look */
                modal_step(MODAL_REPAINT, (struct modal_payload){ 0 });
            }
            render_bars();
            overlays_follow(0);
        }
    }

    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER, .reply = "error cancelled" });
    close_again();
    launcher_close();
    quick_close();
    set_grab(0);
    if (im) zwp_input_method_v2_destroy(im);
    if (text_vkbd) zwp_virtual_keyboard_v1_destroy(text_vkbd);
    for (struct bar *b = bars; b; b = b->next) { destroy_bar_surface(b); wl_output_unwatch(&b->l.watch); }
    for (size_t i = 0; i < sizeof overlays / sizeof *overlays; i++) overlay_destroy(overlays[i]);
    keys_release();
    ime_done();
    if (open_fd >= 0) unlink(OPEN_SOCKET);
    if (bar_fd >= 0) unlink(BAR_SOCKET);
    g_main_context_release(gctx);
    return 0;
}
