/* Shared desktop bar and input method, started by locachy-seat.
 * Each output has a status bar and hot corner. The launcher, control center,
 * notifications, chooser and Rime/OSK overlays follow the focused output
 * unless pinned. Apps publish tray items and notifications on private buses.
 * Keyboard input comes only from devices lent by process 1 through the seat. */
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
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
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
#include "control-center.h"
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
    uint32_t screen_w, screen_h; /* last size from the click catcher */
    int shown;                  /* labwc put it on a screen (wl_surface.enter) */
    double since;               /* asked for, or closed, at */
    int retries;
    struct wl_shm_buf bufs[2];
    uint64_t last_hash;
    int last_hash_valid;
    struct bar_button {
        struct window *win;     /* a window, or NULL: the container tray names, */
        char tray[OPEN_NAME];   /* or (both empty) a scroll arrow or overview switcher */
        int step, overview, x0, x1, y0, y1;
    } buttons[MAX_BUTTONS];     /* the window list as drawn (buffer pixels) */
    struct panel_hit status[PANEL_HITS_MAX]; /* the status blocks and LOCachy as drawn (buffer pixels) */
    int nstatus;
    int two_row;                /* 1: last rendered as 2-row top bar (tablet mode or narrow screen) */
    int row1_px;                /* Row 1 height in buffer pixels */
    struct wl_layer_output catcher;       /* transparent: catches clicks outside a launcher or question */
    int first;                  /* the window list scrolled: its first entry shown */
    struct window *focus_seen;  /* the focused window when it was last drawn */
    double wheel;               /* scrolling not yet a whole entry */
    long long corner_attempt, corner_triggered; /* this output's approach/cooldown, ms */
    int nbuttons;
    struct bar *next;
};
static struct bar *bars;
static int bars_dirty; /* draw them now: a bar was configured, the windows changed */
static int launcher_dirty, question_dirty, quick_dirty, notes_center_dirty;
static int bar_tablet_capable, bar_tablet_on;
static int quick_shown, notes_center_shown;
static uint32_t bar_height(uint32_t s120);
static int bar_wants_two_rows(const struct bar *b);
static void bar_sync_height(struct bar *b);
static struct cc_host bar_cc_host(void);
static struct cc_state bar_cc;
static int bar_cc_inited;

/* What the bars or the open quick controls show changed: draw them again. */
static void status_changed(void)
{
    bars_dirty = 1;
    if (!quick_shown || !bar_cc_inited) return;
    struct cc_host host = bar_cc_host();
    cc_refresh(&bar_cc, &host);
    quick_dirty = 1;
}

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
static struct window *middle_pressed_win;
static unsigned focus_changes; /* each time a window gets the focus */

static const char *win_container(const struct window *w) { return wl_toplevel_container(&w->tl, win_list.first, wl_toplevel_next); }

static struct window *latest_container_window(const char *name)
{
    struct window *best = NULL;
    for (struct window *w = FIRST_WIN; w; w = (struct window *)w->tl.next)
        if ((!best || w->focused_at > best->focused_at) && !strcmp(win_container(w), name)) best = w;
    return best;
}

/* Preserve the last output of a minimized window; only repaint when a batch is done. */
static void bar_win_output_enter(struct wl_toplevel *t, struct wl_output *o) { ((struct window *)t)->last = o; }
static void bar_win_done(struct wl_toplevel *t) { (void)t; bars_dirty = 1; }
static void bar_win_state(struct wl_toplevel *t, int was)
{
    if (t->activated) ((struct window *)t)->focused_at = uptime();
    focus_changes += t->activated && !was;
}

/* Invalidate hit targets before the next draw; also forget a closed window. */
static void forget_buttons(struct wl_toplevel *t)
{
    const struct window *closed = (struct window *)t;
    for (struct bar *b = bars; b; b = b->next) {
        b->nbuttons = b->last_hash_valid = 0;
        if (b->focus_seen == closed) b->focus_seen = NULL;
    }
    if (middle_pressed_win == closed) middle_pressed_win = NULL;
    bars_dirty = 1;
}

static const struct wl_toplevel_ops win_ops = {
    .elem_size = sizeof(struct window), .resolve_owner = 1,
    .on_output_enter = bar_win_output_enter, .on_state = bar_win_state,
    .on_done = bar_win_done, .on_closed = forget_buttons,
};

/* A watcher per container bus. A tray item with no matching window supplies
 * a taskbar entry; activation asks the item to present its own window. */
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

enum modal_kind { MODAL_NONE, MODAL_LAUNCHER, MODAL_QUICK, MODAL_NOTES, MODAL_POPUPS, MODAL_CHOOSER, MODAL_WARNING };
enum modal_event { MODAL_SHOW, MODAL_CLOSE, MODAL_PEER_GONE, MODAL_REPAINT, MODAL_QUEUE_WARNING,
                   MODAL_CANCEL_DRAG, MODAL_EXPAND_CHOOSER, MODAL_REPLACE };
struct modal_payload {
    enum modal_kind kind;
    struct bar *bar;
    const struct base_open_choice *choice;
    const char *prefer;
    int replace;
    int client;                 /* chooser or queued warning */
    const char *name, *target, *why;
    const char *reply;           /* close with reply, or release ownership if NULL */
};
static void modal_step(enum modal_event event, struct modal_payload p);
/* A tray activation that did not show a window can offer a restart. */
static struct {
    char name[OPEN_NAME], why[96], target[4096];
    int pending, shown, own_tor, client, wait_release;
    double until;               /* shown by then, or dropped */
    char watch[OPEN_NAME];      /* a tray item was asked for a window of it */
    double watch_until;
} again = { .client = -1 };
struct overlay;
static void notes_serve(struct tray *t);
static void notes_drop(struct tray *t);
static void notes_pointer(struct overlay *o, int event, double x, double y, uint32_t button);
static void notes_wheel(double delta);
static int notes_stats(int *unread, int *critical);
static void notes_config_reload(void);
static int notes_dnd;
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

static struct tray_item *item_find(const struct tray *t, const struct item_key *k)
{
    if (!t || !k || strcmp(t->name, k->name)) return NULL;
    for (struct tray_item *it = t->items; it; it = it->next)
        if (!strcmp(it->bus, k->bus) && !strcmp(it->path, k->path)) return it;
    return NULL;
}

static void item_props(GObject *src, GAsyncResult *res, gpointer data)
{
    struct item_key *k = data;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    struct tray *t = tray_of(G_DBUS_CONNECTION(src));
    struct tray_item *it = item_find(t, k);
    if (v && it) {
        GVariant *all = g_variant_get_child_value(v, 0);
        const char *s;
        if ((g_variant_lookup(all, "Title", "&s", &s) && s[0]) || g_variant_lookup(all, "Id", "&s", &s))
            base_copy_z(it->title, sizeof it->title, s);
        if (g_variant_lookup(all, "Status", "&s", &s))
            it->attention = strcmp(s, "NeedsAttention") == 0;
        g_variant_unref(all);
        bars_dirty = 1;
    }
    if (v) g_variant_unref(v);
    free(k);
}

/* Fetch on registration and on any status notifier signal. */
static void item_update(GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                        const gchar *signal, GVariant *params, gpointer data)
{
    (void)sender; (void)path; (void)iface; (void)signal; (void)params;
    const struct item_key *key = data;
    const struct tray *t = tray_of(conn);
    if (!item_find(t, key)) return;
    struct item_key *k = malloc(sizeof *k);
    if (k) {
        *k = *key;
        g_dbus_connection_call(conn, k->bus, k->path, "org.freedesktop.DBus.Properties", "GetAll",
                               g_variant_new("(s)", ITEM_IFACE), G_VARIANT_TYPE("(a{sv})"),
                               G_DBUS_CALL_FLAGS_NONE, 2000, NULL, item_props, k);
    }
}

static void item_gone(GDBusConnection *conn, const gchar *bus, gpointer data)
{
    struct tray *t = bus ? tray_of(conn) : data;
    if (!t) return;
    struct tray_item **p = &t->items;
    if (bus) {
        struct tray_item *it = item_find(t, data);
        while (*p && *p != it) p = &(*p)->next;
        if (!*p) return;
    }
    do {
        struct tray_item *it = *p;
        if (!it) break;
        *p = it->next;
        if (bus) {
            char id[400];
            snprintf(id, sizeof id, "%s%s", it->bus, it->path);
            say("locachy-bar: %s: a tray item went away", t->name);
            g_dbus_connection_emit_signal(conn, NULL, "/StatusNotifierWatcher", WATCHER, "StatusNotifierItemUnregistered",
                                          g_variant_new("(s)", id), NULL);
        }
        if (it->watch) g_bus_unwatch_name(it->watch);
        if (it->signals && conn) g_dbus_connection_signal_unsubscribe(conn, it->signals);
        free(it);
    } while (!bus);
    if (t != &host_notes) forget_buttons(NULL);
}

static void watcher_call(GDBusConnection *conn, const gchar *sender, const gchar *path,
                         const gchar *iface, const gchar *method, GVariant *params,
                         GDBusMethodInvocation *inv, gpointer data)
{
    (void)path; (void)iface; (void)data;
    struct tray *t = tray_of(conn);
    if (t && strcmp(method, "RegisterStatusNotifierItem") == 0) {
        const char *service;
        struct item_key k = { 0 };
        g_variant_get(params, "(&s)", &service);
        memcpy(k.name, t->name, sizeof k.name);
        /* A bus name (its item at /StatusNotifierItem), or a path on the caller's. */
        base_copy_z(k.bus, sizeof k.bus, service[0] == '/' ? sender : service);
        base_copy_z(k.path, sizeof k.path, service[0] == '/' ? service : "/StatusNotifierItem");
        struct tray_item *it = item_find(t, &k), **tail = &t->items;
        if (!it && (it = calloc(1, sizeof *it)) != NULL) {
            memcpy(it->bus, k.bus, sizeof it->bus);
            memcpy(it->path, k.path, sizeof it->path);
            base_copy_z(it->title, sizeof it->title, t->name);
            while (*tail) tail = &(*tail)->next;
            *tail = it;
            struct item_key *watch = malloc(sizeof k), *signals = malloc(sizeof k);
            if (watch) *watch = k;
            if (signals) *signals = k;
            it->watch = g_bus_watch_name_on_connection(conn, it->bus, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                       NULL, item_gone, watch, free);
            it->signals = g_dbus_connection_signal_subscribe(conn, it->bus, ITEM_IFACE, NULL, it->path,
                                                             NULL, G_DBUS_SIGNAL_FLAGS_NONE, item_update, signals, free);
            item_update(conn, NULL, NULL, NULL, NULL, NULL, &k);
            char id[400];
            snprintf(id, sizeof id, "%s%s", it->bus, it->path);
            g_dbus_connection_emit_signal(conn, NULL, "/StatusNotifierWatcher", WATCHER, "StatusNotifierItemRegistered",
                                          g_variant_new("(s)", id), NULL);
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

static void tray_closed(GDBusConnection *conn, gboolean remote, GError *error, gpointer data)
{
    (void)remote; (void)error;
    struct tray *t = data ? data : tray_of(conn);
    if (!t) return;
    if (!data && t != &host_notes) say("locachy-bar: the bus of %s closed", t->name);
    notes_drop(t);
    item_gone(conn, NULL, t);
    dbus_export_drop(conn, &t->own, &t->object);
    g_clear_object(&t->conn);
    t->retry_at = uptime() + 1.0;
}

static void dbus_connected(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src;
    static GDBusNodeInfo *info;
    char *name = data;
    struct tray *t = name ? tray_find(name) : &host_notes;
    GError *error = NULL;
    GDBusConnection *conn = name ? g_dbus_connection_new_for_address_finish(res, &error) : g_bus_get_finish(res, &error);
    if (name && !info) info = g_dbus_node_info_new_for_xml(watcher_xml, NULL);
    if (t) {
        t->connecting = 0;
        if (!conn || (name && !info)) {
            t->retry_at = uptime() + 5.0;
            if (name) say("locachy-bar: cannot reach the bus of %s: %s", name, error ? error->message : "no watcher");
        } else {
            t->conn = conn;
            conn = NULL;
            g_dbus_connection_set_exit_on_close(t->conn, FALSE);
            g_signal_connect(t->conn, "closed", G_CALLBACK(tray_closed), NULL);
            notes_serve(t); /* its name asked for before the watcher's */
            if (name) {
                t->object = g_dbus_connection_register_object(t->conn, "/StatusNotifierWatcher", info->interfaces[0],
                                                              &watcher_vtable, NULL, NULL, NULL);
                t->own = g_bus_own_name_on_connection(t->conn, WATCHER, G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
                say("locachy-bar: the tray watcher of %s", name);
            }
        }
    }
    g_clear_object(&conn);
    g_clear_error(&error);
    free(name);
}

#ifndef LAUNCH_CGROUP_ROOT
#define LAUNCH_CGROUP_ROOT "/sys/fs/cgroup"
#endif
static const char app_events_path[] = "%s/app_%.63s/cgroup.events";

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

static void min_due(double *next, double t)
{
    if (*next < 0 || t < *next) *next = t;
}

/* When tray_scan should look again (uptime), or -1: only at a change. */
static double tray_due(void)
{
    if (!tray_watching) return tray_scanned + 2.0;
    if (tray_changed) return tray_scanned + 0.01;
    double due = -1;
    for (struct tray *t = trays; t; t = t->next)
        if (!t->conn && !t->connecting && !t->frozen) min_due(&due, t->retry_at);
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
            int n = snprintf(path, sizeof path, app_events_path, LAUNCH_CGROUP_ROOT, e->d_name);
            if (n > 0 && (size_t)n < sizeof path) inotify_add_watch(tray_watch, path, IN_MODIFY);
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
        int frozen = cgroup_app_state(LAUNCH_CGROUP_ROOT, t->name) == 2;
        if (frozen != t->frozen) { t->frozen = frozen; bars_dirty = 1; }
        if (!t->conn && !t->connecting && uptime() >= t->retry_at && !t->frozen) {
            char address[400];
            snprintf(address, sizeof address, "unix:path=%s", path);
            char *name = strdup(t->name);
            if (!name) { t->retry_at = uptime() + 5.0; continue; }
            t->connecting = 1;
            g_dbus_connection_new_for_address(address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                              G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                              NULL, NULL, dbus_connected, name);
        }
    }
    if (dir) closedir(dir);
    for (struct tray **p = &trays; *p;) {
        struct tray *t = *p;
        if (t->seen) { p = &t->next; continue; }
        *p = t->next;
        tray_closed(t->conn, FALSE, NULL, t);
        free(t);
    }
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
        modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1,
            .name = name, .why = N_("Its tray item would not show a window."), .replace = 0 });
        g_clear_error(&error);
    }
    free(name);
}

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
    base_copy_z(again.watch, sizeof again.watch, name);
    again.watch_until = uptime() + 3.0;
    return 0;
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
    for (struct window *w = FIRST_WIN; w && n < max; w = (struct window *)w->tl.next) {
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
        if (!t->items || !t->has_window_ids || latest_container_window(t->name)) continue;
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

/* The window list in [x0, x1) x [y_off, y_off + bh) of the bw_px x total_h
 * buffer, as on the taskbar of Windows XP: buttons all as wide, at most 20
 * characters, their text cut where it does not fit; more of them, all
 * narrower, down to 6; still too many, the list scrolls (the wheel, or < and >
 * at its ends), a window that gets the focus brought in sight. */
#define BUTTON_MAX 20
#define BUTTON_MIN 6
static void draw_windows(struct bar *b, uint32_t *px, int bw_px, int total_h, int y_off, int bh, int x0, int x1)
{
    static struct entry e[MAX_ENTRIES];
    const struct panel_font *f = panel_font(bh / 2, 0);
    int cw, ch, pad = bh / 18 + 1;
    panel_font_size(f, &cw, &ch);
    int n = f ? list_entries(b, e, MAX_ENTRIES) : 0;
    if (n == 0 || cw <= 0) return;
    int left = x0 + cw, avail = x1 - x0 - 2 * cw;
    int arrow = 2 * cw;
    int width = avail > 0 ? avail / n : 0;
    width = width > BUTTON_MAX * cw ? BUTTON_MAX * cw : width;
    int scroll = width < BUTTON_MIN * cw || n > MAX_BUTTONS - 2;
    int need_compact = avail < BUTTON_MIN * cw || (scroll && avail < BUTTON_MIN * cw + 2 * arrow);
    int shown = n;
    char compact_top[96], compact_bottom[96];
    struct entry compact = { 0 };
    if (need_compact) {
        if (avail < 4 * cw) return;
        int focus = -1, attn = 0;
        for (int i = 0; i < n; i++) {
            if (e[i].style == ENTRY_FOCUSED) focus = i;
            if (e[i].style == ENTRY_ATTENTION) attn = 1;
        }
        /* TRANSLATORS: %d is open window/tray count on a compact taskbar switcher button; keep short. */
        snprintf(compact_top, sizeof compact_top, _("Win %d"), n);
        /* TRANSLATORS: compact taskbar button hint: opens window overview; keep short. */
        base_copy_z(compact_bottom, sizeof compact_bottom,
                    focus >= 0 && e[focus].top && e[focus].top[0] ? e[focus].top : _("Switch"));
        compact = (struct entry){ .top = compact_top, .bottom = compact_bottom,
                                  .style = attn ? ENTRY_ATTENTION : ENTRY_FOCUSED };
        width = avail > BUTTON_MAX * cw ? BUTTON_MAX * cw : avail;
        shown = 1;
        scroll = b->first = 0;
    } else if (!scroll) b->first = 0;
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
    int y0 = y_off + (bh - 2 * ch) / 2, x = left, room = width - 2 * pad - cw;
    if (need_compact && room < 0) room = 0;
    for (int i = b->first; i < n && i < b->first + shown; i++) {
        const struct entry *entry = need_compact ? &compact : &e[i];
        char top[160], bottom[160];
        panel_text_fit(top, need_compact ? sizeof compact_top : sizeof top, entry->top, room, f);
        panel_text_fit(bottom, need_compact ? sizeof compact_bottom : sizeof bottom, entry->bottom, room, f);
        uint32_t bg = entry->style == ENTRY_FOCUSED ? WIN_ON : entry->style == ENTRY_ATTENTION ? WIN_ATTN : WIN_BG;
        uint32_t top_fg = entry->style == ENTRY_FOCUSED ? WIN_ON_FG :
                          entry->style == ENTRY_ATTENTION ? theme_argb(THEME_BG, 0xFF000000u) :
                          entry->win && entry->win->tl.minimized ? WIN_DIM : WIN_FG;
        uint32_t bottom_fg = entry->style == ENTRY_NORMAL ? WIN_DIM : top_fg;
        panel_fill(px, bw_px, total_h, bw_px, x, y_off + pad / 2, width - 2 * pad, bh - pad, bg);
        panel_text(px, bw_px, total_h, bw_px, x + cw / 2, y0, top, top_fg, bg, f);
        panel_text(px, bw_px, total_h, bw_px, x + cw / 2, y0 + ch, bottom, bottom_fg, bg, f);
        if (b->nbuttons < MAX_BUTTONS) {
            struct bar_button *btn = &b->buttons[b->nbuttons++];
            *btn = (struct bar_button){ .win = entry->win, .overview = need_compact, .x0 = x, .x1 = x + width - 2 * pad,
                                        .y0 = y_off, .y1 = y_off + bh };
            if (entry->tray) base_copy_z(btn->tray, sizeof btn->tray, entry->tray->name);
        }
        x += width;
    }
    if (scroll) {
        int ay = y_off + (bh - ch) / 2;
        const struct { int x, step, on; const char *sym; } ar[2] = {
            { x0 + cw, -1, b->first > 0, "<" },
            { left + avail + pad, 1, b->first + shown < n, ">" },
        };
        for (int k = 0; k < 2; k++) {
            panel_fill(px, bw_px, total_h, bw_px, ar[k].x, y_off + pad / 2, arrow - pad, bh - pad, WIN_BG);
            panel_text(px, bw_px, total_h, bw_px, ar[k].x + (arrow - pad - cw) / 2, ay, ar[k].sym,
                       ar[k].on ? WIN_FG : WIN_DIM, WIN_BG, f);
            if (b->nbuttons < MAX_BUTTONS)
                b->buttons[b->nbuttons++] = (struct bar_button){
                    .step = ar[k].step, .x0 = ar[k].x, .x1 = ar[k].x + arrow - pad,
                    .y0 = y_off, .y1 = y_off + bh };
        }
    }
}

static uint64_t bar_signature(const struct bar *b, int w, int h, int two_row, const struct panel_snapshot *panel)
{
    static struct entry e[MAX_ENTRIES];
    uint64_t hash = 14695981039346656037ULL;
    const uint32_t meta[] = { (uint32_t)w, (uint32_t)h, b->l.w, b->l.h, b->l.scale120, (uint32_t)b->first,
                              (uint32_t)two_row };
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
    for (struct window *w = FIRST_WIN; w; w = (struct window *)w->tl.next) {
        if (w->tl.activated && !w->tl.minimized) {
            focused = w;
            const char *owner = win_container(w);
            if (owner[0]) focus = owner;
        }
    }
    struct tray *seen = focus[0] ? tray_find(focus) : NULL;
    if (seen) seen->notified = 0; /* one of its windows has the focus */
    /* The bar's refresh reads the containers now: a freeze, resume or stop since the last read shows at once. */
    panel_containers_invalidate();
    int frozen = panel_containers(focus, &ram);
    if (ram >= 1024ULL * 1024 * 1024) snprintf(size, sizeof size, "%.1fG", ram / (1024.0 * 1024 * 1024));
    else snprintf(size, sizeof size, "%lluM", ram / (1024 * 1024));
    if (focus[0]) {
        snprintf(title, sizeof title, "%s %s", focus, size);
        /* TRANSLATORS: %d is the number of frozen containers; keep short: bar field. */
        snprintf(sub, sizeof sub, P_("%d frozen", "%d frozen", frozen), frozen);
    } else {
        /* TRANSLATORS: keep short: bar field. */
        base_copy_z(title, sizeof title, _("no container"));
        if (frozen) snprintf(sub, sizeof sub, P_("%d frozen", "%d frozen", frozen), frozen);
    }
    struct panel_snapshot panel, compact;
    const char *ime = ime_mode_label();
    int have_compact = 0;
    panel_snapshot_take(&panel, title, sub, ime, 0);
    panel.can_home = 1;
    panel.can_close = focused != NULL;
    panel.can_cc = 1;
    panel.cc_open = quick_shown;
    panel.can_notes = 1;
    panel.notes_open = notes_center_shown;
    notes_stats(&panel.notes_unread, &panel.notes_critical);
    panel.notes_dnd = notes_dnd;
    for (struct bar *b = bars; b; b = b->next) {
        if (!b->l.configured || !b->l.surf || !layer_globals.shm) continue;
        bar_sync_height(b);
        uint32_t s120 = wl_layer_scale(&b->l);
        int w = wl_scale_pixels((int)b->l.w, s120), h = wl_scale_pixels((int)b->l.h, s120), cw, ch;
        int row1_h = wl_scale_pixels((int)bar_height(s120), s120);
        if (row1_h > h) row1_h = h;
        int want_two = bar_wants_two_rows(b);
        int two_row = want_two && h >= row1_h * 2 - 2;
        int cur_row1_px = two_row ? row1_h : h;
        const struct panel_font *f = panel_font(cur_row1_px / 2, 0);
        if (!f && !have_compact) { panel_snapshot_take(&compact, title, sub, ime, 1); have_compact = 1; }
        const struct panel_snapshot *snap = f ? &panel : &compact;
        uint64_t sig = bar_signature(b, w, h, two_row, snap);
        if (b->last_hash_valid && b->last_hash == sig) continue;
        struct entry e[3];
        panel_font_size(f, &cw, &ch);
        int n = list_entries(b, e, 3); /* room for up to three, if the left blocks can give it */
        struct wl_shm_frame frame;
        if (!bar_frame_begin(&frame, &b->l, b->bufs, w, h)) continue;
        struct panel_layout layout;
        b->two_row = two_row;
        b->row1_px = cur_row1_px;
        b->nbuttons = 0;
        panel_snapshot_draw(snap, frame.px, w, cur_row1_px, w, !two_row && n ? n * 10 * cw + 2 * cw : 0, &layout);
        b->nstatus = layout.nhits;
        memcpy(b->status, layout.hits, (size_t)layout.nhits * sizeof *b->status);
        if (two_row) {
            int row2_h = h - row1_h;
            panel_fill(frame.px, w, h, w, 0, row1_h, w, row2_h, snap->palette.bg);
            panel_fill(frame.px, w, h, w, 0, row1_h, w, 1, snap->palette.border);
            const struct panel_font *ovf = panel_font((row2_h - 1) / 2, 1);
            if (!ovf) ovf = f;
            int ocw = cw, och = ch;
            if (ovf) panel_font_size(ovf, &ocw, &och);
            /* TRANSLATORS: two-row top bar button: opens window overview; keep short. */
            const char *ov_lbl = _("Overview");
            int ov_pad = ocw > 4 ? ocw : 4;
            int ov_w = (ovf ? panel_text_width(ov_lbl, ovf) : 8 * ocw) + 2 * ov_pad;
            int margin_x = cw > 2 ? cw / 2 : 2;
            int ov_x1 = w - margin_x;
            int ov_x0 = ov_x1 - ov_w;
            if (ov_x0 < 0) ov_x0 = 0;
            int by = row1_h + 2;
            int bh_box = row2_h - 4;
            if (bh_box > 2 && ov_x1 > ov_x0) {
                panel_fill(frame.px, w, h, w, ov_x0, by, ov_x1 - ov_x0, bh_box, WIN_BG);
                wl_draw_round_rect(frame.px, w, h, ov_x0, by, ov_x1 - ov_x0, bh_box, 0, 1, snap->palette.border);
                if (ovf) {
                    int tw = panel_text_width(ov_lbl, ovf);
                    panel_text(frame.px, w, h, w, ov_x0 + (ov_x1 - ov_x0 - tw) / 2,
                               by + (bh_box - och) / 2, ov_lbl, WIN_FG, WIN_BG, ovf);
                }
                if (b->nbuttons < MAX_BUTTONS) {
                    b->buttons[b->nbuttons++] = (struct bar_button){
                        .overview = 1, .x0 = ov_x0, .x1 = ov_x1, .y0 = row1_h, .y1 = h };
                }
            }
            int win_end = ov_x0 - (cw > 2 ? cw : 2);
            if (n > 0 && win_end > 0) {
                draw_windows(b, frame.px, w, h, row1_h + 1, row2_h - 1, 0, win_end);
            } else if (f && row2_h > 2) {
                /* TRANSLATORS: two-row top bar empty taskbar hint; keep short. */
                const char *empty_lbl = _("No open windows");
                char fit[64];
                int avail_e = win_end - cw;
                panel_text_fit(fit, sizeof fit, empty_lbl, avail_e > 0 ? avail_e : 0, f);
                panel_text(frame.px, w, h, w, cw, row1_h + 1 + (row2_h - 1 - ch) / 2,
                           fit, WIN_DIM, snap->palette.bg, f);
            }
        } else {
            draw_windows(b, frame.px, w, h, 0, h, layout.mid_x0, layout.mid_x1);
        }
        /* The signature of what is now drawn (draw_windows may have moved the list). */
        b->last_hash = bar_signature(b, w, h, two_row, snap);
        b->last_hash_valid = 1;
        wl_shm_frame_end(&frame, NULL);
    }
}

/* The launcher (LOCachy's block; see launcher_open) and quick controls. */
static int launcher_shown;
static void launcher_toggle(struct bar *b);
static void launcher_close(void);
static void launcher_wheel(double delta);
enum cc_phase { CC_HOVER, CC_PRESS, CC_DRAG, CC_RELEASE };
static void quick_input(enum cc_phase phase, double lx, double ly);
static void quick_press(double lx, double ly, int is_touch);
static void quick_drag(double lx, double ly);
static void quick_release(double lx, double ly);
static struct osk osk;
static void osk_ensure_init(void);
static unsigned popup_focus_mark;
static void render_osk(void);
static void osk_bar_toggle(void);
enum osk_input { OSK_DOWN, OSK_MOVE, OSK_UP, OSK_CANCEL, OSK_FORGET };
static int osk_input_step(enum osk_input event, int touch, int32_t id, double x, double y);
static void catchers(int on);

static int question_active(void);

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
    int mapped;                 /* at least one buffer committed after configure */
    struct wl_shm_buf bufs[2];  /* persistent double-buffered SHM slots */
    struct wl_shm_frame frame;  /* while it is drawn: the frame, bw x bh, and font */
    int bw, bh, cw, ch;
    const struct panel_font *font;
};
static struct overlay ime_bar, question, notes_ovl, notes_center_ovl, launcher_ovl, desktop_wait, osk_ovl, quick_ovl;
/* Every overlay, for the loops that go over them all. */
static struct overlay *const overlays[] = {
    &ime_bar, &question, &notes_ovl, &notes_center_ovl, &launcher_ovl, &desktop_wait, &osk_ovl, &quick_ovl
};

static struct {
    int32_t id;
    struct wl_surface *surface;
    double x, y;
} touch_tap = { .id = -1 };

static struct overlay *overlay_by_surface(const struct wl_surface *s)
{
    for (size_t i = 0; s && i < sizeof overlays / sizeof *overlays; i++)
        if (s == overlays[i]->l.surf) return overlays[i];
    return NULL;
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s);
enum overlay_input { OVERLAY_MOTION, OVERLAY_WHEEL, OVERLAY_TAP };
static void overlay_input_step(struct overlay *o, enum overlay_input event, double x, double y, uint32_t button);
static void surface_tap(struct wl_surface *s, double x, double y, uint32_t button, uint32_t state, int touch);

/* l and its parts gone; a pointer on it is on none (a leave for these
 * proxies may not arrive). */
static void layer_destroy(struct wl_layer_output *l)
{
    struct overlay *o = overlay_by_surface(l->surf);
    if (o == &osk_ovl) {
        osk_input_step(OSK_FORGET, 0, 0, 0, 0);
        osk_input_step(OSK_FORGET, 1, 0, 0, 0);
    }
    if (l->surf && pointer_surface == l->surf) {
        if (o == &question) question_hover_key = 0;
        if (o == &osk_ovl) pointer_surface = NULL; /* the OSK slots were already cleared */
        pointer_leave(NULL, NULL, 0, pointer_surface);
    } else if (o == &quick_ovl) modal_step(MODAL_CANCEL_DRAG, (struct modal_payload){ 0 });
    if (l->surf && touch_tap.surface == l->surf) { touch_tap.id = -1; touch_tap.surface = NULL; }
    wl_layer_surface_close(l);
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)p; (void)time;
    pointer_x = wl_fixed_to_double(x);
    pointer_y = wl_fixed_to_double(y);
    overlay_input_step(overlay_by_surface(pointer_surface), OVERLAY_MOTION, pointer_x, pointer_y, 0);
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
        if (b->catcher.surf == s) scale = b->l.scale120;
    }
    const struct overlay *o = overlay_by_surface(s);
    if (o) scale = o->scale120;
    pointer_motion(data, p, 0, x, y);
    static const char *const names[] = { "left_ptr", "default", NULL };
    wl_cursor_apply(&cursor, layer_globals.shm, p, serial, scale, names);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    (void)data; (void)p; (void)serial;
    if (s != pointer_surface) return;
    struct overlay *o = overlay_by_surface(s);
    if (pointer_bar) { pointer_bar->corner_attempt = 0; pointer_bar->wheel = 0; }
    pointer_bar = NULL;
    pointer_surface = NULL;
    middle_pressed_win = NULL;
    desktop_wait_pressed = 0;
    if (o == &launcher_ovl) launcher_wheel(0);
    if (o == &question) {
        question_scroll = 0;
        if (question_hover_key) question_dirty = 1;
        question_hover_key = 0;
    }
    if (o == &osk_ovl) osk_input_step(OSK_CANCEL, 0, 0, 0, 0);
    if (o == &quick_ovl) modal_step(MODAL_CANCEL_DRAG, (struct modal_payload){ 0 });
    if (o == &notes_center_ovl) notes_wheel(0);
    if (o == &notes_ovl || o == &notes_center_ovl) notes_pointer(o, OVERLAY_MOTION, -1, -1, 0);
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

enum seat_open_kind { SEAT_WINDOW, SEAT_CONTAINER, SEAT_OWN_TOR };

static void seat_open(enum seat_open_kind kind, const char *name, const char *target)
{
    char *argv[] = { "locachy-seat", kind == SEAT_WINDOW ? "--window" : "--open",
                     (char *)name, (char *)target, NULL };
    if (kind == SEAT_OWN_TOR) { argv[2] = "--own-tor"; argv[3] = (char *)name; }
    BAR_SEAT_SPAWN(argv);
}

static int keys_link = -1; /* Link from the seat that lends the bar its input devices. */
static void bar_cc_action(enum cc_action act, void *arg); /* the Control Center's actions (below) */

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

enum status_op { STATUS_NATIVE, STATUS_LAUNCHER, STATUS_QUICK, STATUS_NOTES, STATUS_OSK, STATUS_CC, STATUS_CLOSE, STATUS_ROTATE };
static const struct status_route {
    enum status_op op;
    enum modal_kind closes;
    enum cc_action cc_action;
} status_routes[] = {
    [PANEL_BLOCK_LOCACHY] = { .op = STATUS_LAUNCHER, .closes = MODAL_NONE },
    [PANEL_BLOCK_CC] = { .op = STATUS_QUICK, .closes = MODAL_NONE },
    [PANEL_BLOCK_NOTES] = { .op = STATUS_NOTES, .closes = MODAL_NONE },
    [PANEL_BLOCK_VOLUME] = { STATUS_QUICK, MODAL_NONE, CC_ACT_TOOL_MIXER },
    [PANEL_BLOCK_OSK] = { .op = STATUS_OSK, .closes = MODAL_LAUNCHER },
    [PANEL_BLOCK_HOME] = { STATUS_CC, MODAL_POPUPS, CC_ACT_HOME },
    [PANEL_BLOCK_TABLET] = { STATUS_CC, MODAL_POPUPS, CC_ACT_TABLET_TOGGLE },
    [PANEL_BLOCK_CLOSE] = { .op = STATUS_CLOSE, .closes = MODAL_POPUPS },
    [PANEL_BLOCK_ROTATE] = { .op = STATUS_ROTATE, .closes = MODAL_POPUPS },
    [PANEL_BLOCK_BLUETOOTH] = { .cc_action = CC_ACT_TOOL_BT },
    [PANEL_BLOCK_NETWORK] = { .cc_action = CC_ACT_TOOL_NET },
};

static void status_open(enum panel_block block, enum modal_kind close)
{
    const char *program, *page;
    if (!base_native_for_block(block, &program, &page)) return;
    if (close) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = close });
    seat_open(SEAT_WINDOW, program, page);
}

static int bar_click(struct bar *b, double lx, double ly, uint32_t button, uint32_t state)
{
    if (!b || ly < 0 || ly >= b->l.h) {
        if (button == BTN_MIDDLE) middle_pressed_win = NULL;
        return 0;
    }
    uint32_t s120 = wl_layer_scale(&b->l);
    double x = lx * s120 / 120.0;
    double y = ly * s120 / 120.0;
    int on_row1 = !b->two_row || b->row1_px <= 0 || y < b->row1_px;
    int middle_release = button == BTN_MIDDLE && state == WL_POINTER_BUTTON_STATE_RELEASED;
    struct window *pressed = NULL;
    if (middle_release) {
        pressed = middle_pressed_win;
        middle_pressed_win = NULL;
        if (!pressed) return 1;
    } else if (state != WL_POINTER_BUTTON_STATE_PRESSED) return 1;
    for (int i = 0; on_row1 && !middle_release && i < b->nstatus; i++) {
        if (x < b->status[i].x0 || x >= b->status[i].x1) continue;
        enum panel_block block = b->status[i].id;
        const struct status_route *r = (size_t)block < sizeof status_routes / sizeof *status_routes ?
                                       &status_routes[block] : NULL;
        enum status_op op = button == BTN_LEFT && r ? r->op : STATUS_NATIVE;
        if (op != STATUS_NATIVE) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = r->closes });
        switch (op) {
        case STATUS_LAUNCHER: launcher_toggle(b); break;
        case STATUS_QUICK:
            modal_step(quick_shown ? MODAL_CLOSE : MODAL_SHOW,
                       (struct modal_payload){ .kind = MODAL_QUICK, .bar = b });
            break;
        case STATUS_NOTES:
            modal_step(notes_center_shown ? MODAL_CLOSE : MODAL_SHOW,
                       (struct modal_payload){ .kind = MODAL_NOTES, .bar = b });
            break;
        case STATUS_OSK: osk_bar_toggle(); break; /* leave an open Control Center on screen */
        case STATUS_CC: bar_cc_action(r->cc_action, NULL); break;
        case STATUS_ROTATE: {
            int on;
            if (cc_rotation(bar_tablet_on, &on, 1)) bars_dirty = 1;
            break;
        }
        case STATUS_CLOSE: {
            struct window *target = NULL, *fallback = NULL;
            for (struct window *w = FIRST_WIN; w && !target; w = (struct window *)w->tl.next) {
                if (!w->tl.activated || w->tl.minimized) continue;
                fallback = w;
                for (int k = 0; k < w->tl.noutputs; k++)
                    if (w->tl.outputs[k] == b->output) { target = w; break; }
            }
            if (!target) target = fallback;
            if (target) {
                zwlr_foreign_toplevel_handle_v1_close(target->tl.handle);
                if (display) wl_display_flush(display);
            }
            break;
        }
        case STATUS_NATIVE:
            if (button == BTN_LEFT || (button == BTN_MIDDLE && block == PANEL_BLOCK_VOLUME))
                status_open(block, MODAL_POPUPS);
            break;
        }
        return 1;
    }
    if (!middle_release) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS });
    for (int i = 0; i < b->nbuttons; i++) {
        const struct bar_button *hit = &b->buttons[i];
        int y_ok = hit->y1 <= hit->y0 || (y >= hit->y0 && y < hit->y1);
        if (!(x >= hit->x0 && x < hit->x1) || !y_ok || (middle_release && hit->win != pressed)) continue;
        if (hit->win) {
            if (button == BTN_MIDDLE && !middle_release) middle_pressed_win = hit->win;
            else {
                struct wl_toplevel *t = &hit->win->tl;
                if (button == BTN_MIDDLE) zwlr_foreign_toplevel_handle_v1_close(t->handle);
                else if (button == BTN_LEFT) {
                    if (t->activated && !t->minimized) zwlr_foreign_toplevel_handle_v1_set_minimized(t->handle);
                    else wl_toplevel_activate(t, layer_globals.seat);
                }
                wl_display_flush(display);
            }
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
    surface_tap(pointer_surface, pointer_x, pointer_y, button, state, 0);
}

/* The wheel over a bar scrolls its window list, an entry a notch. */
static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)data; (void)p; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL && axis != WL_POINTER_AXIS_HORIZONTAL_SCROLL) return;
    double delta = wl_fixed_to_double(value);
    struct overlay *o = overlay_by_surface(pointer_surface);
    if ((o == &osk_ovl && osk.vis != OSK_HIDDEN) ||
        (question.l.surf ? o == &question : (o == &launcher_ovl || o == &notes_center_ovl)))
        overlay_input_step(o, OVERLAY_WHEEL, 0, delta, 0);
    else if (!question.l.surf && pointer_bar) {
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
    struct overlay *o = overlay_by_surface(s);
    if (o == &osk_ovl && osk_input_step(OSK_DOWN, 1, id, lx, ly)) return;
    if (touch_tap.id >= 0) return;
    touch_tap.id = id;
    touch_tap.surface = s;
    touch_tap.x = lx;
    touch_tap.y = ly;
    if (o == &quick_ovl) quick_press(lx, ly, 1);
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)t; (void)time;
    double lx = wl_fixed_to_double(x), ly = wl_fixed_to_double(y);
    if (osk_input_step(OSK_MOVE, 1, id, lx, ly)) return;
    if (id != touch_tap.id) return;
    touch_tap.x = lx;
    touch_tap.y = ly;
    if (overlay_by_surface(touch_tap.surface) == &quick_ovl) quick_drag(lx, ly);
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
    (void)data; (void)t; (void)serial; (void)time;
    if (osk_input_step(OSK_UP, 1, id, 0, 0)) return;
    if (id != touch_tap.id) return;
    struct wl_surface *s = touch_tap.surface;
    double x = touch_tap.x, y = touch_tap.y;
    touch_tap.id = -1;
    touch_tap.surface = NULL;
    if (!s) return;
    surface_tap(s, x, y, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED, 1);
}

static void touch_cancel(void *data, struct wl_touch *t)
{
    (void)data; (void)t;
    osk_input_step(OSK_CANCEL, 1, 0, 0, 0);
    modal_step(MODAL_CANCEL_DRAG, (struct modal_payload){ 0 });
    touch_tap.id = -1;
    touch_tap.surface = NULL;
}

static void touch_device_lost(void) { touch_cancel(NULL, NULL); }

static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = touch_up, .motion = touch_motion,
    .frame = wl_noop_touch_frame, .cancel = touch_cancel,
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
    pointer_leave(NULL, NULL, 0, pointer_surface);
}

static char toast_msg[64];
static double toast_expire;
static int toast_active;

static void destroy_bar_surface(struct bar *b)
{
    wl_shm_buf_free_pair(b->bufs);
    b->last_hash_valid = 0;
    layer_destroy(&b->l);
    if (pointer_bar == b) pointer_leave(NULL, NULL, 0, pointer_surface);
    b->shown = 0;
    b->corner_attempt = b->corner_triggered = 0;
    b->nbuttons = 0;
    b->two_row = 0;
    b->row1_px = 0;
}

static void layer_closed(struct wl_layer_output *l, void *data);
static void layer_configured(struct wl_layer_output *l, int resized, void *data);
static void layer_scaled(struct wl_layer_output *l, void *data);
static void layer_input(struct wl_layer_output *l, struct wl_region *region, void *data);
static const struct wl_layer_ops bar_layer_ops = {
    .configured = layer_configured, .closed = layer_closed, .scaled = layer_scaled,
};
static const struct wl_layer_ops catch_layer_ops = {
    .configured = layer_configured, .closed = layer_closed, .input = layer_input,
};

/* Only wl_surface.enter matters; ignore leave and other surface events. */
static int bar_surface_event(const void *implementation, void *target, uint32_t opcode,
                             const struct wl_message *message, union wl_argument *args)
{
    (void)implementation; (void)opcode; (void)args;
    if (!strcmp(message->name, "enter")) {
        struct bar *b = wl_proxy_get_user_data(target);
        b->shown = 1;
        b->retries = 0;
    }
    return 0;
}

/* The bar's height at a scale: one and a half rows of the direct screens'
 * text there (text_px, the nearest Terminus), in logical pixels rounded up,
 * so that at the scale it is as high as theirs (or a pixel higher, where no
 * whole number of logical pixels gives theirs) and has the same fonts. */
static uint32_t logical_ceil(uint32_t px, uint32_t s120)
{
    return (uint32_t)(((uint64_t)px * 120 + s120 - 1) / s120);
}

static uint32_t bar_height(uint32_t s120)
{
    uint32_t px = (uint32_t)text_px(s120 / 120.0) * 3 / 2;
    return logical_ceil(px, s120);
}

#define BAR_TWO_ROW_NARROW_W 900

static int bar_wants_two_rows(const struct bar *b)
{
    return bar_tablet_on || (b && b->l.configured && b->l.w > 0 && b->l.w < BAR_TWO_ROW_NARROW_W);
}

static uint32_t bar_total_height(const struct bar *b, uint32_t s120)
{
    uint32_t h1 = bar_height(s120);
    return bar_wants_two_rows(b) ? h1 * 2 : h1;
}

static void bar_sync_height(struct bar *b)
{
    if (!b || !b->l.surf || !b->l.layer) return;
    uint32_t h = bar_total_height(b, wl_layer_scale(&b->l));
    if (h != b->l.requested_h) {
        wl_layer_surface_resize(&b->l, 0, h, (int32_t)h);
        b->last_hash_valid = 0;
        bars_dirty = 1;
    }
}

/* Surfaces for the bars that need one: a new screen's, a closed one a second
 * later, and one that labwc configured but has not put on a screen after 3 s
 * (it lost it while setting up the screens at start), at most 3 times. */
static void check_bars(void)
{
    for (struct bar *b = bars; b; b = b->next) {
        double age = uptime() - b->since;
        if (b->l.surf) {
            if (!b->l.configured || b->shown || age < 3.0 || b->retries >= 3) continue;
            say("locachy-bar: the bar of screen %u is on no screen; asking again", b->name);
            b->retries++;
            destroy_bar_surface(b);
        } else if (age < 1.0) continue;
        uint32_t height = bar_total_height(b, 120);
        b->since = uptime();
        const struct wl_layer_spec spec = { .output = b->output, .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
            .ns = "locachy-bar", .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, .height = height, .exclusive = (int32_t)height,
            .flags = WL_LAYER_FRACTIONAL, .ops = &bar_layer_ops, .arg = b, .fallback_width = 2560 };
        if (wl_layer_surface_open(&b->l, &layer_globals, &spec) < 0) { destroy_bar_surface(b); continue; }
        if (wl_proxy_add_dispatcher((struct wl_proxy *)b->l.surf, bar_surface_event, &bar_layer_ops, b) < 0) {
            say("locachy-bar: cannot watch screen %u's bar surface", b->name);
            destroy_bar_surface(b);
        }
    }
}

/* The screen of the focused window; NULL if none has the focus. */
static struct wl_output *focused_output(void)
{
    for (struct window *w = FIRST_WIN; w; w = (struct window *)w->tl.next)
        if (w->tl.activated && !w->tl.minimized && w->tl.noutputs > 0) return w->tl.outputs[0];
    return NULL;
}

static struct bar **bar_for_output(const struct wl_output *out, const uint32_t *name)
{
    struct bar **p = &bars;
    /* The list link also lets the registry remove a bar by global name. */
    while (*p && (name ? (*p)->name != *name : (out && (*p)->output != out))) p = &(*p)->next;
    return p;
}

static uint32_t output_scale(struct wl_output *output)
{
    const struct bar *b = *bar_for_output(output, NULL);
    return b && b->l.viewport ? b->l.scale120 : 120;
}

/* Logical size of an output or the first known screen, with a 1280x720 fallback. */
static void output_logical_size(struct wl_output *out, uint32_t s120, int *sw, int *sh)
{
    const struct bar *b = *bar_for_output(out, NULL);
    int lw = 1280, lh = 720;
    if (b && b->l.watch.snapshot.valid) {
        const struct wl_output_snapshot *s = &b->l.watch.snapshot;
        int phys_w = (s->transform & 1) ? s->h : s->w;
        int phys_h = (s->transform & 1) ? s->w : s->h;
        if (phys_w > 0 && phys_h > 0) {
            lw = (int)logical_ceil(phys_w, s120);
            lh = (int)logical_ceil(phys_h, s120);
        }
    } else if (b && b->screen_w > 0 && b->screen_h > 0) {
        lw = (int)b->screen_w;
        lh = (int)b->screen_h;
    } else if (b && b->l.w > 1) {
        lw = (int)b->l.w;
        lh = (int)((uint64_t)b->l.w * 9 / 16);
    }
    if (sw) *sw = lw;
    if (sh) *sh = lh;
}

static void overlay_destroy(struct overlay *o)
{
    wl_shm_frame_abort(&o->frame);
    wl_shm_buf_free_pair(o->bufs);
    o->mapped = 0;
    o->output = NULL;
    layer_destroy(&o->l);
}

static void layer_closed(struct wl_layer_output *l, void *data)
{
    if (l->ops == &bar_layer_ops || l->ops == &catch_layer_ops) {
        struct bar *b = data;
        if (l == &b->catcher) layer_destroy(l);
        else {
            say("locachy-bar: the compositor closed the bar of screen %u; asking again", b->name);
            destroy_bar_surface(b);
            b->since = uptime();
        }
    } else overlay_destroy(data);
}

static void layer_scaled(struct wl_layer_output *l, void *data)
{
    if (l->ops == &bar_layer_ops) {
        struct bar *b = data;
        b->screen_w = b->screen_h = 0;
        bar_sync_height(b);
        bars_dirty = 1;
    } else {
        struct overlay *o = data;
        if (o->scale120 != l->scale120) { o->scale120 = l->scale120; o->render(); }
    }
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
        static const struct wl_layer_ops ops = { .configured = layer_configured, .closed = layer_closed, .scaled = layer_scaled };
        static const struct wl_layer_ops wait_ops = { .configured = layer_configured, .closed = layer_closed,
                                                      .scaled = layer_scaled, .input = layer_input };
        const struct wl_layer_spec spec = { .ns = o->ns, .output = out, .anchors = o->anchor,
            .layer = o->below_windows ? ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM : ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
            .keyboard = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE,
            .exclusive = excl, .width = want_w, .height = want_h,
            .margin = { o->margin, o->margin, o->margin, o->margin },
            .flags = WL_LAYER_FRACTIONAL | (o->passive ? WL_LAYER_NO_INPUT : 0),
            .ops = o == &desktop_wait ? &wait_ops : &ops, .arg = o };
        if (wl_layer_surface_open(&o->l, &layer_globals, &spec) < 0) return 0;
        o->output = out;
        o->mapped = 0;
    } else {
        if (want_w != o->l.requested_w || want_h != o->l.requested_h) o->l.configured = o->mapped = 0;
        wl_layer_surface_resize(&o->l, want_w, want_h, excl);
    }
    if (!o->l.configured) { if (display) wl_display_flush(display); return 0; }
    o->bw = wl_scale_pixels((int)o->l.w, s120);
    o->bh = wl_scale_pixels((int)o->l.h, s120);
    if (o->bw <= 0 || o->bh <= 0 || !bar_frame_begin(&o->frame, &o->l, o->bufs, o->bw, o->bh)) return 0;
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
    uint32_t want_w = cols ? logical_ceil((uint32_t)(cols * o->cw), s120) : 0;
    uint32_t want_h = logical_ceil((uint32_t)(rows * o->ch), s120);
    if (!overlay_begin_px(o, out, s120, want_w, want_h, cols == 0 ? -1 : 0)) return 0;
    panel_fill(o->frame.px, o->bw, o->bh, o->bw, 0, 0, o->bw, o->bh, bg);
    return 1;
}

static void overlay_end(struct overlay *o)
{
    wl_shm_frame_end(&o->frame, NULL);
    o->mapped = 1;
    wl_display_flush(display);
}

static void ovl_text(struct overlay *o, int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    panel_text(o->frame.px, o->bw, o->bh, o->bw, col * o->cw, row * o->ch, s, fg, bg, o->font);
}

/* These overlays use native Wayland hit testing, not the framebuffer hit map. */
static void overlay_list_draw(struct overlay *o, struct ui_list *list)
{
    int first, end;
    ui_list_visible(list, &first, &end);
    for (int i = first; i < end; i++) {
        int selected = i == list->selected, row = list->area.row + i - list->top;
        if (selected) panel_fill(o->frame.px, o->bw, o->bh, o->bw, 0, row * o->ch, o->bw, o->ch, OVL_SEL);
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
    struct ime_menu m;
    return ime_get_menu(&m);
}

/* The keyboard's candidate bar shows what is being composed now. */
static void osk_sync_ime(void)
{
    struct ime_menu m;
    osk_set_ime(&osk, ime_mode_label(), ime_get_menu(&m) ? &m : NULL);
}

static void render_bot_bar(void)
{
    char row1[512] = "", row2[512] = "";
    int ime_act = 0;
    if (osk.vis != OSK_HIDDEN) { /* the keyboard shows what is composed; ime_bar only toasts */
        osk_sync_ime();
        if (osk.dirty) render_osk();
    } else {
        ime_act = ime_get_overlay(row1, row2, sizeof row1);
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
        panel_fill(o->frame.px, o->bw, o->bh, o->bw, tcol * o->cw, 0, tw ? tw * o->cw : o->bw, o->ch, TOAST_BG);
        ovl_text(o, tcol, 0, toast_msg, OVL_FG1, TOAST_BG);
    }
    overlay_end(o);
}

/* The keyboards (evdev), each with its layout. */
#define MAX_KBDS 12
static int kbds[MAX_KBDS];
static struct gamepad_state kbd_gp[MAX_KBDS];
static int nkbds;
static int kbd_layout[MAX_KBDS];
static volatile sig_atomic_t sig_regrab, sig_release, sig_reload, active = 1;
static int grabbed, want_grab;
enum { GRAB_FROM_POLICY = -1 };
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
    for (int i = 0; i < 4; i++) base_copy_z(l->names[i], sizeof l->names[i], names[i] ? names[i] : "");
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
            { XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED, KEYS_NUM },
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
    for (int i = 0; i < nkbds; i++) kbd_layout[i] = kbd_gp[i].active ? 0 : layout_of(kbds[i]);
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
static void feed_key(int l, int code, int down)
{
    if (code < 1 || code > KEY_MAX) return;
    int role = code < 256 ? layouts[l].role[code] & (KEYS_SHIFT | KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR) : 0;
    for (int i = -1; i < (role ? nlayouts : 0); i++) {
        if (i == l) continue;
        int m = i < 0 ? l : i;
        struct layout *y = &layouts[m];
        if (!y->st) continue;
        for (int r = 0; r < (m == l ? 1 : NROLES); r++) {
            int c = m == l ? code : role & (1 << r) ? y->role_key[r] : 0;
            if (c && (down ? y->fed[c]++ == 0 : y->fed[c] && --y->fed[c] == 0))
                xkb_state_update_key(y->st, (xkb_keycode_t)c + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
        }
    }
}

/* Process 1 owns Caps and Num Lock. Mirror them across layouts; report local
 * changes while the seat has lent the keyboards. -1 means none are lent. */
static int bar_locks = -1;
/* locks in every layout's state, and Caps Lock to the input method. */
static void layouts_take_locks(int locks, int source)
{
    static const struct { const char *name; int lock; } mods[] = {
        { XKB_MOD_NAME_CAPS, KEYS_LOCK_CAPS }, { XKB_MOD_NAME_NUM, KEYS_LOCK_NUM },
    };
    struct xkb_state *st = layouts[source < 0 ? 0 : source].st;
    int caps_before = st && xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
    if (source >= 0) {
        locks = 0;
        for (size_t i = 0; st && i < sizeof mods / sizeof *mods; i++)
            if (xkb_state_mod_name_is_active(st, mods[i].name, XKB_STATE_MODS_LOCKED) > 0) locks |= mods[i].lock;
    }
    for (int m = 0; m < nlayouts && (source < 0 || st); m++) {
        struct layout *y = &layouts[m];
        struct xkb_state *st = y->st;
        if (!st || m == source) continue;
        xkb_mod_mask_t locked = xkb_state_serialize_mods(st, XKB_STATE_MODS_LOCKED), was = locked;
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
    if (source < 0) {
        if (!nlayouts || caps_before != !!(locks & KEYS_LOCK_CAPS)) ime_set_caps(!!(locks & KEYS_LOCK_CAPS));
    } else if (locks != bar_locks) {
        bar_locks = locks;
        if (keys_link >= 0) {
            char msg[16];
            int len = snprintf(msg, sizeof msg, "locks%c%d", 0, bar_locks);
            control_send(keys_link, msg, (size_t)len, NULL, 0);
        }
        if (grabbed && layouts[active_layout].vkbd) {
            use_layout(active_layout);
            wl_display_flush(display);
        }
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

enum vkbd_key_event { VKBD_PRESS, VKBD_RELEASE, VKBD_TAP, VKBD_REPEAT };
static void vkbd_key(struct zwp_virtual_keyboard_v1 *k, uint32_t time, uint32_t code, enum vkbd_key_event event)
{
    if (event == VKBD_RELEASE || event == VKBD_REPEAT)
        zwp_virtual_keyboard_v1_key(k, time, code, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (event != VKBD_RELEASE)
        zwp_virtual_keyboard_v1_key(k, time, code, WL_KEYBOARD_KEY_STATE_PRESSED);
    if (event == VKBD_TAP)
        zwp_virtual_keyboard_v1_key(k, time, code, WL_KEYBOARD_KEY_STATE_RELEASED);
}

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
            vkbd_key(text_vkbd, t, text_keys[i], VKBD_TAP);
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
    if (launcher_shown || quick_shown || notes_center_shown || question_active()) return 1;
    for (int i = 0; i < nkbds; i++) {
        if (kbd_layout[i] != 0) return 1;
    }
    return ime_mode() != IME_MODE_RAW;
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
    memset(kbd_dropping, 0, sizeof kbd_dropping);
    for (int i = 0; i < nkbds; i++) gamepad_reset(&kbd_gp[i]);
    keys_down = 0;
    if (compose_st) xkb_compose_state_reset(compose_st);
    update_xkb_modifiers();
}

static int forward_key(int layout, uint32_t time, unsigned int code, int down)
{
    if (layout < 0) return 0;
    struct layout *y = &layouts[layout];
    if (!(down ? y->down[code]++ == 0 : y->down[code] && --y->down[code] == 0) || !y->vkbd) return 0;
    vkbd_key(use_layout(layout), time, code, down ? VKBD_PRESS : VKBD_RELEASE);
    return 1;
}

/* An asynchronous release must see a complete keyboard set, never a gamepad
 * descriptor paired with another device's capabilities. */
static void block_keyboard_release(sigset_t *previous)
{
    sigset_t release;
    sigemptyset(&release);
    sigaddset(&release, SIGUSR2);
    sigprocmask(SIG_BLOCK, &release, previous);
}

static void grab_keyboards(int on)
{
    for (int i = 0; i < nkbds; i++) {
        if (!kbd_gp[i].active) ioctl(kbds[i], EVIOCGRAB, on ? (void *)1 : NULL);
    }
}

static void reconcile_keyboards(const int *next, int nnext)
{
    sigset_t previous;
    block_keyboard_release(&previous);
    struct gamepad_state gp[MAX_KBDS];
    uint8_t dropping[MAX_KBDS];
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
    memcpy(gp, kbd_gp, sizeof gp);
    memcpy(dropping, kbd_dropping, sizeof dropping);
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
                kbd_gp[j] = gp[i];
                kbd_dropping[j] = dropping[i];
                kept[j] = found = 1;
                break;
            }
        }
        if (!found) removed[i] = changed = 1;
    }
    for (int j = 0; j < nkbds; j++) {
        if (kept[j]) continue;
        gamepad_init_fd(&kbd_gp[j], kbds[j]);
        kbd_layout[j] = kbd_gp[j].active ? 0 : layout_of(kbds[j]);
    }
    for (int i = 0; i < nold; i++) {
        if (!removed[i] || gp[i].active) continue;
        for (int code = 1; code <= KEY_MAX; code++) {
            if (held[i][code]) feed_key(old_layout[i], code, 0);
            forward_key(forwarded[i][code] - 1, (uint32_t)base_monotonic_ms(), (unsigned int)code, 0);
        }
    }
    update_xkb_modifiers();
    if (changed && layouts[active_layout].vkbd) {
        restore_passthrough_keymap();
        wl_display_flush(display);
    }
    if (changed) {
        say("locachy-bar: watching %d lent input devices", nkbds);
        bars_dirty = 1;
    }
    keys_down = 0;
    for (int i = 0; i < nkbds; i++) {
        for (int code = 1; code <= KEY_MAX; code++) keys_down += kbd_down[i][code];
    }
    grab_keyboards(grabbed);
    want_grab = grab_wanted();
    if (keys_down == 0 && active && grabbed != want_grab) {
        set_grab(want_grab);
    }
    sigprocmask(SIG_SETMASK, &previous, NULL);
}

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
    panel_fill(o->frame.px, o->bw, o->bh, o->bw, col * o->cw, row * o->ch, button_cols * o->cw, o->ch, TOAST_BG);
    ovl_text(o, col + 2, row, close_label, OVL_FG1, TOAST_BG);
    ovl_text(o, (cols - hint_cols) / 2, 6, hint, OVL_FG2, OVL_BG);

    /* Only the Close button takes pointer input. Use the same logical box
     * for hit testing, also during Wayland's implicit button grab. */
    desktop_wait_x = col * o->cw * o->l.w / o->bw;
    desktop_wait_y = row * o->ch * o->l.h / o->bh;
    desktop_wait_w = ((col + button_cols) * o->cw * o->l.w + o->bw - 1) / o->bw - desktop_wait_x;
    desktop_wait_h = ((row + 1) * o->ch * o->l.h + o->bh - 1) / o->bh - desktop_wait_y;
    wl_layer_refresh_input(&o->l, 0);
    overlay_end(o);
}

static void desktop_wait_set(uint64_t generation)
{
    if (!active) generation = 0;
    if (desktop_wait_generation == generation) return;
    desktop_wait_generation = generation;
    desktop_wait_pressed = 0;
    desktop_wait_w = desktop_wait_h = 0;
    overlay_destroy(&desktop_wait);
    if (!generation) desktop_wait.pin = desktop_wait.output = NULL;
    else render_desktop_wait();
}

/* The overview is a separate Wayland client (also started by labwc), not a
 * foreign toplevel. Use the same runtime pid file and comm check it uses to
 * detect another instance, without signalling that process. */
static int desktop_wait_input(int close_requested)
{
    if (!active || sig_release || keys_link < 0 || !desktop_wait_generation ||
        launcher_shown || question_active())
        return 0;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/locachy-overview.pid", runtime && *runtime ? runtime : "/tmp");
    if (base_pidfile_running(path, "locachy-overvie")) return 0;
    if (close_requested) {
        char number[32];
        snprintf(number, sizeof number, "%" PRIu64, desktop_wait_generation);
        control_send_fields(keys_link, (const char *const[]){ "desktop-close", number, NULL });
    }
    return 1;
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
static void launcher_refresh_states(int remeasure);

static void app_states_forget(void)
{
    napp_states = app_states_known = 0;
    if (launcher_shown) launcher_refresh_states(0);
}

static void app_states_query(void)
{
    if (keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "apps?", NULL });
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
        int k, version;
        for (k = 0; k < nold; k++)
            if (!used[k] && input_same(old[k], fds[i]) && ioctl(old[k], EVIOCGVERSION, &version) >= 0) break;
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
    int fds[CONTROL_MAX_FDS], n = 0, locks = -1;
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
        int had = nkbds;
        take_keyboards(fds, n);
        if (nkbds == 0) bar_locks = -1;
        else if (had == 0 && len > 5) locks = atoi(msg + 5);
    } else {
        if (n == 0 && len > (int)sizeof "desktop-wait" && strcmp(msg, "desktop-wait") == 0) {
            const char *num = msg + sizeof "desktop-wait";
            size_t digits = strspn(num, "0123456789");
            if (digits && digits + sizeof "desktop-wait" == (size_t)len) {
                errno = 0;
                uintmax_t generation = strtoumax(num, NULL, 10);
                if (!errno) desktop_wait_set((uint64_t)generation);
            }
        } else if (n == 0 && len >= (int)sizeof "apps" && strcmp(msg, "apps") == 0 &&
                   strlen(msg + sizeof "apps") == (size_t)len - sizeof "apps") {
            /* All the states at once, in place of the last ones; invalid rows skipped. */
            napp_states = 0;
            char *line, *rest_lines = msg + sizeof "apps";
            while (napp_states < APP_STATES_MAX && (line = strsep(&rest_lines, "\n")) != NULL) {
                char *state = strchr(line, '\t');
                char *rest = state ? strchr(state + 1, '\t') : NULL;
                if (rest) {
                    *state++ = '\0';
                    *rest = '\0';
                    if (base_valid_app_name(line, 0) && base_app_state_valid(state)) {
                        struct app_state *app = &app_states[napp_states++];
                        base_copy_z(app->name, sizeof app->name, line);
                        base_copy_z(app->state, sizeof app->state, state);
                    }
                }
            }
            app_states_known = 1;
            if (launcher_shown) launcher_refresh_states(0);
        } else if (n == 0 && strcmp(msg, "caps") == 0 && len == (int)sizeof "caps" + 1 &&
                   (msg[sizeof "caps"] == '0' || msg[sizeof "caps"] == '1')) {
            int on = msg[sizeof "caps"] == '1';
            locks = ((bar_locks >= 0 ? bar_locks : 0) & KEYS_LOCK_NUM) | (on ? KEYS_LOCK_CAPS : 0);
        }
        for (int i = 0; i < n; i++) close(fds[i]);
    }
    if (locks >= 0) {
        bar_locks = locks;
        layouts_take_locks(locks, -1);
        if (active && nlayouts && layout_vkbd(&layouts[active_layout])) {
            use_layout(active_layout);
            wl_display_flush(display);
        }
    }
}

/* A keyboard revoked or unplugged (POLLHUP, POLLERR): the others kept. */
static void drop_dead_keyboards(void)
{
    int alive[MAX_KBDS], n = 0, version;
    for (int i = 0; i < nkbds; i++)
        if (ioctl(kbds[i], EVIOCGVERSION, &version) >= 0) alive[n++] = kbds[i];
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
                vkbd_key(y->vkbd, t, (uint32_t)c, VKBD_RELEASE);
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
    /* A held key's release still belongs to its previous owner. */
    if (on == GRAB_FROM_POLICY) {
        want_grab = grab_wanted();
        if (keys_down) return;
        on = want_grab;
    }
    /* A release arriving during acquisition must run after the whole set,
     * not ungrab its first device and leave a later one grabbed again. */
    sigset_t previous;
    block_keyboard_release(&previous);
    on = on && active; /* a configuration reload never acquires a released seat */
    if (!on) clear_virtual_keys();
    if (grabbed != on) {
        grab_keyboards(on);
        grabbed = on;
    }
    sigprocmask(SIG_SETMASK, &previous, NULL);
}

/* Consumed keys while grabbing (Chinese IME via zwp_input_method_v2, launcher,
 * volume/brightness) do not reach labwc's input handlers; report activity so
 * the compositor's idle-lock and blank timers wake and reset. */
static void report_activity(int consumed)
{
    static uint32_t last;
    uint32_t now = (uint32_t)base_monotonic_ms();
    if (keys_link < 0 || !active || (!grabbed && !consumed) || (last && now - last < 2000)) return;
    last = now ? now : 1;
    control_send(keys_link, "activity", 8, NULL, 0);
}


/* The signals wake the main loop through a pipe: it may wait without a
 * timeout, and a signal between keyboard_signals and poll would otherwise
 * wait for the next event. */
static int wake_pipe[2] = { -1, -1 };

static void on_bar_signal(int sig)
{
    int saved = errno;
    if (sig == SIGUSR2) { /* the seat was released (home is on the screen) */
        grab_keyboards(0);
        grabbed = 0;
        sig_release = 1;
        active = 0;
    } else if (sig == SIGUSR1) {
        sig_regrab = 1;
        active = 1;
    } else sig_reload = 1; /* settings may reload layouts without taking the seat */
    if (wake_pipe[1] >= 0 && write(wake_pipe[1], "", 1) < 0) {}
    errno = saved;
}

static void on_sigusr2(int sig) { (void)sig; on_bar_signal(SIGUSR2); }
static void on_sigusr1(int sig) { (void)sig; on_bar_signal(SIGUSR1); }
static void on_sighup(int sig) { (void)sig; on_bar_signal(SIGHUP); }

static sigset_t seat_signals;

static void register_keyboard_signals(void)
{
    if (wake_pipe[0] < 0 && pipe2(wake_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        say("locachy-bar: no wake pipe: %s", strerror(errno));
    }
    static const struct { int sig; void (*handler)(int); } handlers[] = {
        { SIGUSR2, on_sigusr2 }, { SIGUSR1, on_sigusr1 }, { SIGHUP, on_sighup },
    };
    sigemptyset(&seat_signals);
    for (size_t i = 0; i < sizeof handlers / sizeof *handlers; i++) {
        signal(handlers[i].sig, handlers[i].handler);
        sigaddset(&seat_signals, handlers[i].sig);
    }
    sigprocmask(SIG_UNBLOCK, &seat_signals, NULL);
}

/* A reload can exec a settled replacement in place after visible prompts
 * clear. Carry the listening sockets, seat link and lent keyboards across,
 * but release grabs and block the seat signals until the new image is ready. */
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
        layouts_take_locks(bar_locks, -1);
    }
    unsetenv("LOCACHY_BAR_LOCKS");
}

static void osk_config_reload(void);

static int exec_ready(void);

static void keyboard_signals(void)
{
    if (sig_release) {
        desktop_wait_set(0);
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS });
        sig_release = 0;
        reset_keyboard_state();
        /* Acknowledge the release so locachy-seat stops waiting immediately
         * instead of sleeping for a fixed timeout. */
        if (!active) {
            char msg[16];
            int len = bar_locks >= 0 ? snprintf(msg, sizeof msg, "locks%c%d", 0, bar_locks) :
                      snprintf(msg, sizeof msg, "released");
            if (keys_link >= 0) control_send(keys_link, msg, (size_t)len, NULL, 0);
        }
    }
    if (sig_regrab || sig_reload) {
        int hup = sig_reload, resumed = sig_regrab;
        sig_regrab = sig_reload = 0;
        if (hup) (void)exec_ready(); /* bar_exec, once nothing is shown */
        if (hup) {
            base_window_owner_invalidate();
            osk_config_reload();
            notes_config_reload();
            if (quick_shown) status_changed();
            if (notes_center_shown) notes_center_dirty = 1;
        }
        reset_keyboard_state();
        base_language_reload();
        ime_reload(); /* Chinese Pinyin installed or removed (settings) */
        panel_fonts_reload(); /* and the CJK fonts it requires */
        keys_reload(); /* also invalidates gamepad_nav on SIGHUP */
        ime_width_reload();
        init_xkb();
        if (bar_locks >= 0) layouts_take_locks(bar_locks, -1); /* the new layouts keep the locks */
        if (active) restore_passthrough_keymap();
        if (resumed && keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "desktop-wait?", NULL });
        if (hup && theme_reload && theme_reload()) overlays_follow(1);
        for (struct bar *b = bars; b; b = b->next) b->last_hash_valid = 0;
        bars_dirty = 1;
        want_grab = grab_wanted();
        set_grab(want_grab);
    }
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
    base_copy_z(toast_msg, sizeof toast_msg, msg);
    toast_expire = uptime() + 0.8;
    toast_active = 1;
    render_bars(); /* the input method mode */
    render_bot_bar();
    wl_display_flush(display);
}

static void bar_adjust(int action, int repeat)
{
    if (repeat && (action == K_VOL_MUTE || action == K_MIC_MUTE)) return;
    char msg[64];
    int r = action == K_BRI_UP || action == K_BRI_DOWN ? base_brightness_key(action, msg, sizeof msg)
                                                      : base_audio_key(action, msg, sizeof msg);
    if (r == 0) notice(msg);
}

/* One xdg-open request at a time: "open TARGET" or "with CONTAINER TARGET". */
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

static void answer(int client, const char *fmt, const char *arg)
{
    char reply[512];
    int n = snprintf(reply, sizeof reply, fmt, arg);
    if (n > 0) base_packet_send(client, reply, (size_t)(n < (int)sizeof reply ? n : (int)sizeof reply - 1),
                                NULL, 0, MSG_DONTWAIT);
    close(client);
}

static int open_credentials(int client, int user)
{
    if (base_as_user(user) == 0) return 1;
    const char *why = strerror(errno);
    answer(client, user ? "error cannot assume user file credentials: %s"
                        : "error cannot restore bar file credentials: %s", why);
    if (!user) {
        say("locachy-bar: cannot restore file credentials: %s", why);
        _exit(1);
    }
    return 0;
}

#ifndef BAR_APP_COMMAND
#define BAR_APP_COMMAND "/usr/local/bin/locachy-app"
#endif

static int bar_needs_own_tor(const char *name);
static void ask_own_tor_target(int client, const char *name, const char *target);

#ifndef BAR_CONTROL_SOCKET
#define BAR_CONTROL_SOCKET "/run/user/0/locachy-control.sock"
#endif

static void deliver_app(int client, const char *name, const char *target, int own_tor)
{
    if (client >= 0)
        say("locachy-bar: open %s (%s) from %s in %s%s", target, choose.type, choose.from, name,
            own_tor ? " (own Tor)" : "");
    char log[256];
    snprintf(log, sizeof log, "%s/%.63s.log", LAUNCH_APP_RUN, name);
    int out = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    int dest = out >= 0 ? out : BASE_CHILD_INHERIT;
    if (out < 0) say("locachy-bar: cannot open %s: %s; using inherited output", log, strerror(errno));
    const struct base_child_setup setup = { .fd = { BASE_CHILD_NULL, dest, dest }, .flags = BASE_CHILD_SESSION,
        .env_name = "LOCACHY_WAYLAND_DISPLAY", .env_value = "locachy-0" };
    char *argv[] = { "locachy-app", client >= 0 ? "open" : "again", (char *)name, (char *)target, NULL, NULL };
    if (own_tor) {
        argv[2] = "--own-tor";
        argv[3] = (char *)name;
        argv[4] = (char *)target;
    }
    pid_t pid = base_child_spawn(BAR_APP_COMMAND, argv, &setup);
    int error = errno;
    if (out >= 0) close(out);
    if (client < 0) {
        if (pid < 0) say("locachy-bar: %s: cannot start the program again: %s", name, strerror(error));
        return;
    }
    if (pid < 0) {
        answer(client, "error cannot run locachy-app%s", "");
        return;
    }
    /* The app was launched; this non-blocking request only raises an existing window. */
    int fd = base_unix_connect(BAR_CONTROL_SOCKET, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL);
    if (fd >= 0) {
        char raise[96];
        int n = snprintf(raise, sizeof raise, "raise %s", name);
        if (n > 0 && (size_t)n < sizeof raise) base_packet_send(fd, raise, (size_t)n, NULL, 0, MSG_DONTWAIT);
        close(fd);
    }
    answer(client, "ok %s", name);
}

/* A container exists, or a program/container accepts the requested type. */
static int opens_type(const char *name, const char *type)
{
    char names[CHOICES][OPEN_NAME];
    int count = type ? open_candidates(type, names, CHOICES) : open_containers(names, CHOICES);
    for (int i = count - 1; i >= 0; i--)
        if (!strcmp(names[i], name)) return 1;
    return 0;
}

/* locachy-app open NAME TARGET, in the background; then the window to the
 * front (raise: not the tray, not the question, since the program may not
 * have shown the file yet). user_picked is set when the person chose NAME in
 * the bar's chooser, in files, or by a rule in open.conf. */
static void deliver(int client, const char *name, int user_picked)
{
    char spec[256], *argv[16], why[512];
    /* A request may only run a program whose desktop entry accepts the type.
     * Home owns fullscreen launches; file windows go through the seat. */
    int words = open_program(name, choose.target, spec, sizeof spec, argv, 16);
    if (words) {
        if (!opens_type(name, choose.type)) {
            say("locachy-bar: refused %s (%s) from %s with %s: it does not open that", choose.target,
                choose.type, choose.from, name);
            answer(client, "error %s does not open files of this type", name);
            return;
        }
        char real[PATH_MAX];
        const char *binary_name = strrchr(argv[0], '/');
        const struct base_native_program *native = words == 2 && binary_name ? base_native_find(binary_name + 1) : NULL;
        if (native && (native->target != BASE_NATIVE_FILE || strcmp(native->binary, argv[0]))) native = NULL;
        if (!open_credentials(client, 1)) return;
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
        open_credentials(client, 0);
        if (!shared && !preview) {
            answer(client, "error %s", why);
        } else if (preview || (native && choose.target[0] == '/' && base_native_validate(native, choose.target, 0))) {
            say("locachy-bar: open %s (%s) from %s with %s in a window", choose.target, choose.type, choose.from,
                name);
            seat_open(SEAT_WINDOW, native->program, preview ? real : choose.target);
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
    if (!opens_type(name, NULL)) {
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
    if (choose.target[0] == '/' && (choose.from_isolated || !open_host(name))) {
        if (!open_credentials(client, 1)) return;
        int shared = open_shared(choose.target, why, sizeof why);
        open_credentials(client, 0);
        if (!shared) { answer(client, "error %s", why); return; }
    }
    if (bar_needs_own_tor(name)) {
        ask_own_tor_target(client, name, choose.target);
        return;
    }
    deliver_app(client, name, choose.target, 0);
}

static int question_active(void)
{
    return choose.client >= 0 || again.shown || again.pending;
}

static int bar_needs_own_tor(const char *name)
{
    char events[PATH_MAX + 128];
    snprintf(events, sizeof events, app_events_path, LAUNCH_CGROUP_ROOT, name);
    return own_tor_needed(LAUNCH_CONF_DIR, events, name);
}

static void ask_own_tor_target(int client, const char *name, const char *target)
{
    modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = client, .name = name, .target = target });
}

/* Each turn: a tray item that did not bring a window, a question to show
 * (once the shared display is on the screen), one to drop. */
static void again_tick(void)
{
    if (again.watch[0] && uptime() >= again.watch_until) {
        struct tray *t = tray_find(again.watch);
        if (t && t->has_window_ids && !latest_container_window(t->name)) {
            modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1,
                .name = again.watch, .why = N_("Its tray item did not show a window.") });
        }
        again.watch[0] = '\0';
    }
    if (!(again.pending || again.shown)) return;
    if (!active) {
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" }); /* home or the lock took the seat: no queued confirmation survives */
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

static void render_chooser(void)
{
    int rows = again.shown ? 7 : choices.count + 5;
    struct overlay *o = &question;
    if (!overlay_begin(o, CH_COLS, rows, OVL_BG)) return;
    char line[256], cut[160];
    const char *base = strrchr(choose.target, '/'), *confirm, *middle = NULL;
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
        confirm = tor ? _("Enter: start with Tor") : _("Enter: start again");
    } else {
        panel_text_fit(cut, sizeof cut, base && base[1] ? base + 1 : choose.target, 40 * o->cw, o->font);
        /* TRANSLATORS: %s is a file name or URL. */
        snprintf(line, sizeof line, _("Open %s with:"), cut);
        ovl_text(o, 1, 0, line, OVL_FG1, OVL_BG);
        snprintf(line, sizeof line, "(%s)", choose.type);
        ovl_text(o, 1, 1, line, OVL_FG2, OVL_BG);
        overlay_list_draw(o, &choices);
        /* TRANSLATORS: Enter, A and Esc are keys; keep them. */
        confirm = _("Enter: open");
        middle = _("A: always use it");
    }
    const char *labels[] = { confirm, middle, _("Esc: cancel") };
    int row = again.shown ? 6 : CH_ROW_FIRST + choices.count + 1;
    for (int i = 0; i < CH_BUTTONS; i++) {
        if (!labels[i]) continue;
        int col = i * CH_BUTTON_WIDTH + 1;
        int hovered = question_hover_key == question_keys[i];
        uint32_t bg = hovered ? WIN_ON : TOAST_BG;
        char fit[160];
        panel_text_fit(fit, sizeof fit, labels[i], (CH_BUTTON_WIDTH - 4) * o->cw, o->font);
        panel_fill(o->frame.px, o->bw, o->bh, o->bw, col * o->cw, row * o->ch, (CH_BUTTON_WIDTH - 2) * o->cw, o->ch, bg);
        ovl_text(o, col + 1, row, fit, hovered ? WIN_ON_FG : OVL_FG1, bg);
    }
    overlay_end(o);
}

/*
 * Notifications: org.freedesktop.Notifications on each container's bus (the
 * tray's connection) and on the host session bus. Compact, adaptive cards at
 * the top right of the focused screen (at most NOTES live popups at once) plus
 * a scrollable Notification Center history drawer (MODAL_NOTES) with Do Not
 * Disturb (rc.conf notifications_dnd), per-item dismiss, Clear All, and real
 * action buttons. Both views share one two-pass card layout/paint routine.
 */
#define NOTES_NAME "org.freedesktop.Notifications"
#define NOTES_PATH "/org/freedesktop/Notifications"
#define NOTES 3
#define NOTE_HISTORY 48
#define NOTE_MAX_ACTIONS 3
#define NOTE_TIME 6000 /* ms */
#define NOTE_WIDTH_LOGICAL 336
#define NOTE_CENTER_WIDTH_LOGICAL 368
#define NOTE_TEXT  theme_argb(THEME_FG, 0xFFD0D0D0u)
#define NOTE_DIM   theme_argb(THEME_DIM, 0xFF9BAAB8u)
#define NOTE_LINE  theme_argb(THEME_BORDER, 0xFF50647Bu)

struct note_action {
    char key[48], label[48];
};

struct note {
    uint32_t id;
    char container[OPEN_NAME], app[64], summary[160], body[512];
    struct note_action actions[NOTE_MAX_ACTIONS];
    int nactions, has_default;
    int urgency;     /* 0: low, 1: normal, 2: critical */
    int time;        /* ms on the screen; 0: until clicked */
    int popup;       /* 1: currently shown as live toast popup */
    int unread;      /* 1: unread in Notification Center */
    int live;        /* 1: sender bus still open (signals can be emitted) */
    time_t wall;     /* wall-clock arrival time for HH:MM */
    double shown_at; /* 0: not painted on the screen yet */
};
static struct note notes[NOTE_HISTORY]; /* newest first */
static int nnotes;
static uint32_t next_note = 1;
static int notes_center_scroll;
static double notes_center_wheel;

enum note_hit_kind {
    NOTE_HIT_CARD, NOTE_HIT_CLOSE, NOTE_HIT_ACTION,
    NOTE_HIT_DND, NOTE_HIT_CLEAR, NOTE_HIT_CENTER_CLOSE,
};
struct note_hit {
    int x0, y0, x1, y1;
    enum note_hit_kind kind;
    int note_idx, action_idx;
};
#define NOTE_HITS_MAX 128
struct note_hit_list {
    struct note_hit items[NOTE_HITS_MAX];
    int count, hover;
};
static struct note_hit_list popup_hits = { .hover = -1 }, center_hits = { .hover = -1 };

static void render_notes(void);
static void render_notes_center(void);
static struct overlay notes_ovl = {
    .ns = "locachy-notes", .render = render_notes, .margin = 8,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};
static struct overlay notes_center_ovl = {
    .ns = "locachy-notes-center", .render = render_notes_center, .margin = 6,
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

static void notes_config_reload(void)
{
    char val[16] = "";
    int next = rc_get("notifications_dnd", val, sizeof val) && strcmp(val, "1") == 0;
    if (next != notes_dnd) {
        notes_dnd = next;
        bars_dirty = 1;
        if (notes_center_shown) notes_center_dirty = 1;
    }
}

static int notes_stats(int *unread, int *critical)
{
    int popups = 0, u = 0, c = 0;
    for (int i = 0; i < nnotes; i++) {
        popups += notes[i].popup != 0;
        u += notes[i].unread != 0;
        c |= notes[i].urgency == 2 && (notes[i].popup || notes[i].unread);
    }
    if (unread) *unread = u;
    if (critical) *critical = c;
    return popups;
}

static void note_emit_closed(const struct note *n, uint32_t reason)
{
    if (!n->live || !reason) return;
    struct tray *t = n->container[0] ? tray_find(n->container) : &host_notes;
    if (t && t->conn)
        g_dbus_connection_emit_signal(t->conn, NULL, NOTES_PATH, NOTES_NAME, "NotificationClosed",
                                      g_variant_new("(uu)", n->id, reason), NULL);
}

/* Remove entry i from history/popups; reason: 1 expired, 2 dismissed, 3 closed
 * by its program, 0 silent drop. action_key invokes ActionInvoked before close. */
static void note_remove(int i, uint32_t reason, const char *action_key)
{
    if (i < 0 || i >= nnotes) return;
    struct note n = notes[i];
    memmove(&notes[i], &notes[i + 1], (size_t)(nnotes - i - 1) * sizeof notes[0]);
    nnotes--;
    center_hits.count = popup_hits.count = 0;
    center_hits.hover = popup_hits.hover = -1;
    bars_dirty = 1;
    if (action_key) {
        say("locachy-bar: %s: notification %u action %s", n.container, n.id, action_key);
        struct tray *t = n.container[0] ? tray_find(n.container) : &host_notes;
        if (n.live && action_key[0] && t && t->conn)
            g_dbus_connection_emit_signal(t->conn, NULL, NOTES_PATH, NOTES_NAME, "ActionInvoked",
                                          g_variant_new("(us)", n.id, action_key), NULL);
        if (n.container[0]) {
            struct window *w = latest_container_window(n.container);
            if (!w) tray_activate(n.container);
            else {
                wl_toplevel_activate(&w->tl, layer_globals.seat);
                if (display) wl_display_flush(display);
            }
        }
    }
    if (reason) note_emit_closed(&n, reason);
    render_notes();
    if (notes_center_shown) notes_center_dirty = 1;
}

/* Strip only freedesktop notification markup tags (b, i, u, a, img, br) so
 * ordinary angle-bracketed text like "<name>" or "a < b > c" stays intact. */
static void note_plain_body(char *out, size_t size, const char *body)
{
    static const char *const tags[] = { "b", "i", "u", "a", "img", "br" };
    static const struct { const char *name; char c; } entities[] = {
        { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' },
        { "&apos;", '\'' }, { "&#39;", '\'' }, { "&#x27;", '\'' },
    };
    size_t bn = 0;
    for (const char *s = body; *s && bn + 1 < size;) {
        if (*s == '<') {
            const char *p = s + 1 + (s[1] == '/');
            const char *name = p;
            while (isalpha((unsigned char)*p)) p++;
            size_t nlen = (size_t)(p - name);
            int matched = -1;
            for (size_t k = 0; k < sizeof tags / sizeof *tags; k++) {
                if (nlen == strlen(tags[k]) && strncasecmp(name, tags[k], nlen) == 0) { matched = (int)k; break; }
            }
            const char *end = matched >= 0 && (*p == '>' || *p == '/' || isspace((unsigned char)*p)) ? strchr(p, '>') : NULL;
            if (end) {
                if (matched == 5 && bn > 0 && out[bn - 1] != '\n') out[bn++] = '\n';
                s = end + 1;
                continue;
            }
        }
        size_t k = 0;
        while (*s == '&' && k < sizeof entities / sizeof *entities &&
               strncmp(s, entities[k].name, strlen(entities[k].name)) != 0) k++;
        if (*s == '&' && k < sizeof entities / sizeof *entities) {
            out[bn++] = entities[k].c;
            s += strlen(entities[k].name);
        } else {
            char ch = *s == '\t' || *s == '\r' ? ' ' : *s;
            if (ch == '\n' && bn == 0) { s++; continue; }
            out[bn++] = ch;
            s++;
        }
    }
    while (bn > 0 && (out[bn - 1] == ' ' || out[bn - 1] == '\n')) bn--;
    out[bn] = '\0';
}

static void notes_call(GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                       const gchar *method, GVariant *params, GDBusMethodInvocation *inv, gpointer data)
{
    struct tray *t = tray_of(conn);
    (void)sender; (void)path; (void)iface; (void)data;
    int notify = t && strcmp(method, "Notify") == 0;
    int dismiss = t && strcmp(method, "CloseNotification") == 0;
    if (notify || dismiss) {
        const char *app, *icon, *summary, *body, *action;
        uint32_t replaces;
        int32_t timeout;
        guchar urgency = 1;
        GVariantIter *actions;
        GVariant *hints;
        struct note n = { 0 };
        if (dismiss) g_variant_get(params, "(u)", &replaces);
        else g_variant_get(params, "(&su&s&s&sas@a{sv}i)", &app, &replaces, &icon, &summary, &body, &actions,
                           &hints, &timeout);
        int at = 0;
        while (at < nnotes && (notes[at].id != replaces || !notes[at].live || strcmp(notes[at].container, t->name)))
            at++;
        if (dismiss) {
            if (at < nnotes) note_remove(at, 3, NULL);
            g_dbus_method_invocation_return_value(inv, NULL);
            return;
        }
        char prev_key[48] = "";
        for (int k = 0; g_variant_iter_next(actions, "&s", &action); k++) {
            if (k % 2 == 0) {
                base_copy_z(prev_key, sizeof prev_key, action);
                n.has_default |= strcmp(action, "default") == 0;
            } else if (prev_key[0] && strcmp(prev_key, "default") != 0 && action[0] && n.nactions < NOTE_MAX_ACTIONS) {
                base_copy_z(n.actions[n.nactions].key, sizeof n.actions[0].key, prev_key);
                base_copy_z(n.actions[n.nactions].label, sizeof n.actions[0].label, action);
                n.nactions++;
            }
        }
        g_variant_iter_free(actions);
        g_variant_lookup(hints, "urgency", "y", &urgency);
        g_variant_unref(hints);
        n.urgency = urgency <= 2 ? (int)urgency : 1;
        base_copy_z(n.container, sizeof n.container, t->name);
        base_copy_z(n.app, sizeof n.app, app);
        while (*summary == ' ' || *summary == '\n' || *summary == '\r' || *summary == '\t') summary++;
        base_copy_z(n.summary, sizeof n.summary, summary);
        for (char *c = strchr(n.summary, '\n'); c; c = strchr(c, '\n')) *c = ' ';
        note_plain_body(n.body, sizeof n.body, body);
        n.time = n.urgency == 2 || timeout == 0 ? 0 : timeout < 0 ? NOTE_TIME : timeout;
        n.live = 1;
        n.wall = time(NULL);
        n.popup = (!notes_dnd || n.urgency == 2) && !notes_center_shown;
        n.unread = !notes_center_shown;
        if (at < nnotes) {
            n.id = replaces;
            if (at > 0) memmove(&notes[1], &notes[0], (size_t)at * sizeof notes[0]);
            notes[0] = n;
        } else {
            n.id = next_note++;
            next_note += next_note == 0;
            if (nnotes == NOTE_HISTORY) {
                /* Drop the oldest non-critical entry first; never discard critical if finite items exist. */
                int drop = NOTE_HISTORY - 1;
                for (int k = NOTE_HISTORY - 1; k >= 0; k--) {
                    if (notes[k].urgency < 2) { drop = k; break; }
                }
                if (drop < nnotes - 1) memmove(&notes[drop], &notes[drop + 1], (size_t)(nnotes - drop - 1) * sizeof notes[0]);
                nnotes--;
            }
            memmove(&notes[1], &notes[0], (size_t)nnotes * sizeof notes[0]);
            notes[0] = n;
            nnotes++;
        }
        center_hits.count = popup_hits.count = 0;
        center_hits.hover = popup_hits.hover = -1;
        /* Keep at most NOTES live popups on screen; excess oldest non-critical
         * popups move into Notification Center history instead of disappearing. */
        while (notes_stats(NULL, NULL) > NOTES) {
            int demote = -1;
            for (int k = nnotes - 1; k >= 0; k--) {
                if (notes[k].popup && notes[k].urgency < 2 && notes[k].time > 0) { demote = k; break; }
            }
            if (demote < 0) {
                for (int k = nnotes - 1; k >= 0; k--) {
                    if (notes[k].popup && notes[k].urgency < 2) { demote = k; break; }
                }
            }
            if (demote < 0) {
                for (int k = nnotes - 1; k >= 0; k--) {
                    if (notes[k].popup) { demote = k; break; }
                }
            }
            if (demote < 0) break;
            notes[demote].popup = 0;
            notes[demote].shown_at = 0;
        }
        t->notified = 1;
        bars_dirty = 1;
        say("locachy-bar: %s: notification %u from %s", t->name, n.id, app);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", n.id));
        render_notes();
        if (notes_center_shown) notes_center_dirty = 1;
    } else if (strcmp(method, "GetCapabilities") == 0) {
        static const gchar *const caps[] = { "body", "body-markup", "actions", "persistence", NULL };
        g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
    } else if (strcmp(method, "GetServerInformation") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(ssss)", "locachy-bar", "LOCachy", "1", "1.2"));
    } else {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "no method %s", method);
    }
}

/* On each bus, including the host's. A container gets this before its tray
 * watcher: locachy-app starts the program once both names are there. */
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

/* Its bus is going: clear its live popups and mark retained history non-live. */
static void notes_drop(struct tray *t)
{
    dbus_export_drop(t->conn, &t->notes_own, &t->notes_object);
    t->notified = 0;
    for (int i = nnotes - 1; i >= 0; i--) {
        if (strcmp(notes[i].container, t->name) == 0) {
            notes[i].live = 0;
            notes[i].popup = 0;
            notes[i].shown_at = 0;
        }
    }
    bars_dirty = 1;
    render_notes();
    if (notes_center_shown) notes_center_dirty = 1;
}

/* Services use the standard host session bus. Never bind it into an app. */
static void host_notes_tick(void)
{
    if (!host_notes.conn && !host_notes.connecting && uptime() >= host_notes.retry_at) {
        host_notes.connecting = 1;
        g_bus_get(G_BUS_TYPE_SESSION, NULL, dbus_connected, NULL);
    }
}

static void note_hit_add(struct note_hit_list *hl, int x0, int y0, int x1, int y1,
                         enum note_hit_kind kind, int note_idx, int action_idx)
{
    if (hl && x0 < x1 && y0 < y1 && hl->count < NOTE_HITS_MAX)
        hl->items[hl->count++] = (struct note_hit){ x0, y0, x1, y1, kind, note_idx, action_idx };
}

static int note_wrap_lines(const char *text, int max_w, const struct panel_font *f,
                           int max_lines, char out[][256])
{
    if (!text || !text[0] || max_w <= 0 || max_lines <= 0) return 0;
    const char *p = text;
    int count = 0;
    while (*p && count < max_lines) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (*p == '\n') { p++; continue; }
        size_t seg = strcspn(p, "\n");
        char chunk[512];
        size_t copy = seg < sizeof chunk - 1 ? seg : sizeof chunk - 1;
        memcpy(chunk, p, copy);
        chunk[copy] = '\0';
        if (count == max_lines - 1) {
            char rest[512];
            base_copy_z(rest, sizeof rest, p);
            for (char *c = strchr(rest, '\n'); c; c = strchr(c, '\n')) *c = ' ';
            panel_text_fit(out[count++], 256, rest, max_w, f);
            break;
        }
        size_t take = f ? panel_text_cut(chunk, max_w, f) : copy;
        if (take == 0 && copy > 0) take = copy;
        if (take > 0 && take < copy && (unsigned char)chunk[take] < 0x80 && chunk[take] != ' ') {
            size_t sp = take;
            while (sp > 0 && chunk[sp - 1] != ' ') sp--;
            if (sp > take / 2) take = sp;
        }
        size_t len = take < 255 ? take : 255;
        while (len > 0 && chunk[len - 1] == ' ') len--;
        memcpy(out[count], chunk, len);
        out[count][len] = '\0';
        count++;
        p += take;
        if (*p == '\n') p++;
    }
    return count;
}

static void note_draw_box(uint32_t *px, int bw, int bh, int x, int y, int w, int h, uint32_t bg, uint32_t border)
{
    if (!px || w <= 0 || h <= 0) return;
    panel_fill(px, bw, bh, bw, x, y, w, h, bg);
    panel_fill(px, bw, bh, bw, x, y, w, 1, border);
    panel_fill(px, bw, bh, bw, x, y + h - 1, w, 1, border);
    panel_fill(px, bw, bh, bw, x, y, 1, h, border);
    panel_fill(px, bw, bh, bw, x + w - 1, y, 1, h, border);
}

/* Two-pass compact card layout and painter (px == NULL measures height only). */
static int note_card_paint(struct note *n, int idx, uint32_t *px, int bw, int bh,
                           int ox, int oy, int card_w, int cw, int ch,
                           const struct panel_font *freg, const struct panel_font *fbold,
                           int in_center, struct note_hit_list *hl, const struct note_hit *hovered)
{
    int pad_x = cw > 4 ? cw : 4;
    int pad_y = ch / 3 > 3 ? ch / 3 : 3;
    int gap = ch / 6 > 1 ? ch / 6 : 1;
    int stripe = n->urgency == 2 || (in_center && n->unread);
    int inner_x = ox + pad_x + (stripe ? 4 : 0);
    int inner_w = card_w - (inner_x - ox) - pad_x;
    if (inner_w < 4 * cw) inner_w = 4 * cw;

    char src[160], tbuf[16] = "", slines[2][256], blines[4][256];
    if (!n->container[0]) base_copy_z(src, sizeof src, n->app[0] ? n->app : _("System"));
    else if (!n->app[0] || strcasestr(n->container, n->app)) base_copy_z(src, sizeof src, n->container);
    else if (strcasestr(n->app, n->container)) base_copy_z(src, sizeof src, n->app);
    else snprintf(src, sizeof src, "%s \xc2\xb7 %s", n->container, n->app);
    struct tm tm_buf;
    if (n->wall && localtime_r(&n->wall, &tm_buf)) strftime(tbuf, sizeof tbuf, "%H:%M", &tm_buf);

    int show_summary = n->summary[0] && strcasecmp(n->summary, src) != 0;
    int nsum = show_summary ? note_wrap_lines(n->summary, inner_w, fbold, 2, slines) : 0;
    int nbod = n->body[0] ? note_wrap_lines(n->body, inner_w, freg, 4, blines) : 0;
    int btn_h = ch + 4;
    int y = oy + pad_y;
    int meta_y = y;
    y += ch;
    if (nsum) y += gap + nsum * ch;
    if (nbod) y += gap + nbod * ch;
    int act_y = y + gap;
    if (n->nactions > 0) y = act_y + btn_h;
    y += pad_y;
    int card_h = y - oy;
    if (!px) return card_h;

    uint32_t bg = in_center ? theme_argb(THEME_SURFACE, 0xFF1C2836u) : OVL_BG;
    uint32_t border = NOTE_LINE;
    uint32_t ctrl_bg = theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
    uint32_t acc_bg = theme_argb(THEME_ACCENT, 0xFF46669Au);
    uint32_t on_acc = theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu);
    int card_hi = hovered && hovered->kind == NOTE_HIT_CARD && hovered->note_idx == idx;
    note_draw_box(px, bw, bh, ox, oy, card_w, card_h, bg, card_hi ? acc_bg : border);
    if (stripe) {
        uint32_t sc = n->urgency == 2 ? theme_argb(THEME_WARNING, 0xFFFFD17Au) : acc_bg;
        panel_fill(px, bw, bh, bw, ox + 1, oy + 1, 3, card_h - 2, sc);
    }

    int close_w = cw * 3;
    int close_x = ox + card_w - pad_x - close_w;
    int close_hi = hovered && hovered->kind == NOTE_HIT_CLOSE && hovered->note_idx == idx;
    uint32_t xbg = close_hi ? acc_bg : bg;
    uint32_t xfg = close_hi ? on_acc : NOTE_DIM;
    panel_fill(px, bw, bh, bw, close_x, meta_y, close_w, ch, xbg);
    panel_text(px, bw, bh, bw, close_x + cw, meta_y, "x", xfg, xbg, fbold);
    note_hit_add(hl, close_x - 2, meta_y - 2, close_x + close_w + 2, meta_y + ch + 2, NOTE_HIT_CLOSE, idx, 0);

    int time_w = tbuf[0] ? panel_text_width(tbuf, freg) : 0;
    int time_x = close_x - (time_w ? time_w + cw : 0);
    if (tbuf[0] && time_x > inner_x + 4 * cw)
        panel_text(px, bw, bh, bw, time_x, meta_y, tbuf, NOTE_DIM, bg, freg);

    int src_room = (time_w ? time_x - cw : close_x - cw) - inner_x;
    if (src_room > 0) {
        char fit[160];
        panel_text_fit(fit, sizeof fit, src, src_room, freg);
        panel_text(px, bw, bh, bw, inner_x, meta_y, fit, OVL_FG2, bg, freg);
    }

    int cy = meta_y + ch;
    if (nsum) {
        cy += gap;
        for (int k = 0; k < nsum; k++, cy += ch)
            panel_text(px, bw, bh, bw, inner_x, cy, slines[k], OVL_FG1, bg, fbold);
    }
    if (nbod) {
        cy += gap;
        for (int k = 0; k < nbod; k++, cy += ch)
            panel_text(px, bw, bh, bw, inner_x, cy, blines[k], NOTE_TEXT, bg, freg);
    }
    if (n->nactions > 0) {
        int ax = inner_x;
        for (int k = 0; k < n->nactions; k++) {
            int aw = panel_text_width(n->actions[k].label, freg) + 2 * cw;
            if (ax + aw > ox + card_w - pad_x) aw = ox + card_w - pad_x - ax;
            if (aw < 3 * cw) break;
            int hi = hovered && hovered->kind == NOTE_HIT_ACTION && hovered->note_idx == idx && hovered->action_idx == k;
            uint32_t abg = hi ? acc_bg : ctrl_bg, afg = hi ? on_acc : OVL_FG1;
            char fit[64];
            panel_text_fit(fit, sizeof fit, n->actions[k].label, aw - cw, freg);
            note_draw_box(px, bw, bh, ax, act_y, aw, btn_h, abg, border);
            panel_text(px, bw, bh, bw, ax + (aw - panel_text_width(fit, freg)) / 2, act_y + 2, fit, afg, abg, freg);
            note_hit_add(hl, ax, act_y, ax + aw, act_y + btn_h, NOTE_HIT_ACTION, idx, k);
            ax += aw + cw / 2 + 2;
        }
    }
    /* Card body hit goes after buttons so close/action rects win first. */
    note_hit_add(hl, ox, oy, ox + card_w, oy + card_h, NOTE_HIT_CARD, idx, 0);
    return card_h;
}

static void note_fonts(uint32_t s120, const struct panel_font **freg, const struct panel_font **fbold, int *cw, int *ch)
{
    int want = wl_scale_pixels(14, s120);
    *freg = panel_font(want, 0);
    *fbold = panel_font(want, 1);
    if (!*fbold) *fbold = *freg;
    if (!*freg) *freg = *fbold;
    if (*freg) panel_font_size(*freg, cw, ch);
    else { *cw = want / 2 > 4 ? want / 2 : 4; *ch = want > 8 ? want : 8; }
}

static int right_panel_max_h(struct wl_output *out, uint32_t s120, int sh, int margin)
{
    const struct bar *ob = *bar_for_output(out, NULL);
    int bar_h = (int)bar_total_height(ob, s120);
    int avail_h = sh - bar_h - 2 * margin;
    if (avail_h < 60) avail_h = sh > bar_h ? sh - bar_h : sh;
    return wl_scale_pixels(avail_h, s120);
}

static void render_notes(void)
{
    struct overlay *o = &notes_ovl;
    int shown_count = notes_stats(NULL, NULL);
    if (shown_count == 0 || !active || notes_center_shown || !layer_globals.compositor || !layer_globals.layer_shell) {
        popup_hits.count = 0;
        popup_hits.hover = -1;
        if (o->l.surf) { overlay_destroy(o); if (display) wl_display_flush(display); }
        return;
    }
    struct wl_output *out = NULL;
    uint32_t s120 = overlay_prepare(o, &out);
    int sw, sh;
    output_logical_size(out, s120, &sw, &sh);
    const struct panel_font *freg, *fbold;
    int cw, ch;
    note_fonts(s120, &freg, &fbold, &cw, &ch);
    o->font = freg; o->cw = cw; o->ch = ch;
    int max_lw = sw > 2 * o->margin + 80 ? sw - 2 * o->margin : sw;
    int lw = NOTE_WIDTH_LOGICAL < max_lw ? NOTE_WIDTH_LOGICAL : max_lw;
    int card_w = wl_scale_pixels(lw, s120);
    int gap = wl_scale_pixels(6, s120);
    int max_h = right_panel_max_h(out, s120, sh, o->margin);
    int total_h = 0, drawn = 0;
    for (int i = 0; i < nnotes && drawn < NOTES; i++) {
        if (!notes[i].popup) continue;
        int ch_i = note_card_paint(&notes[i], i, NULL, 0, 0, 0, 0, card_w, cw, ch, freg, fbold, 0, NULL, NULL);
        if (drawn > 0 && total_h + gap + ch_i > max_h) break;
        total_h += (drawn ? gap : 0) + ch_i;
        drawn++;
    }
    if (total_h <= 0) return;
    uint32_t want_w = logical_ceil((uint32_t)card_w, s120);
    uint32_t want_h = logical_ceil((uint32_t)total_h, s120);
    if (!overlay_begin_px(o, out, s120, want_w, want_h, 0)) return;
    memset(o->frame.px, 0, o->frame.size);
    int hover = popup_hits.hover;
    struct note_hit hovered = (hover >= 0 && hover < popup_hits.count) ? popup_hits.items[hover] : (struct note_hit){ .note_idx = -1 };
    popup_hits.count = 0;
    int y = 0, k = 0;
    for (int i = 0; i < nnotes && k < drawn; i++) {
        if (!notes[i].popup) continue;
        if (notes[i].shown_at == 0) notes[i].shown_at = uptime();
        int card_h = note_card_paint(&notes[i], i, o->frame.px, o->bw, o->bh,
                                     0, y, o->bw, cw, ch, freg, fbold, 0, &popup_hits, &hovered);
        y += card_h + gap;
        k++;
    }
    if (popup_hits.hover >= popup_hits.count) popup_hits.hover = -1;
    overlay_end(o);
}

static void render_notes_center(void)
{
    struct overlay *o = &notes_center_ovl;
    if (!notes_center_shown || !active || !layer_globals.compositor || !layer_globals.layer_shell) {
        center_hits.count = 0;
        center_hits.hover = -1;
        if (o->l.surf) { overlay_destroy(o); if (display) wl_display_flush(display); }
        return;
    }
    struct wl_output *out = NULL;
    uint32_t s120 = overlay_prepare(o, &out);
    int sw, sh;
    output_logical_size(out, s120, &sw, &sh);
    const struct panel_font *freg, *fbold;
    int cw, ch;
    note_fonts(s120, &freg, &fbold, &cw, &ch);
    o->font = freg; o->cw = cw; o->ch = ch;
    int pad = wl_scale_pixels(10, s120);
    int gap = wl_scale_pixels(6, s120);
    int hdr_h = ch + wl_scale_pixels(10, s120);
    int max_lw = sw > 12 ? sw - 12 : sw;
    int lw = NOTE_CENTER_WIDTH_LOGICAL < max_lw ? NOTE_CENTER_WIDTH_LOGICAL : max_lw;
    int panel_w = wl_scale_pixels(lw, s120);
    int card_w = panel_w - 2 * pad;
    int max_h = right_panel_max_h(out, s120, sh, o->margin);
    int cap_h = max_h * 7 / 10;
    if (cap_h < hdr_h + 4 * ch) cap_h = max_h;

    int content_h = 0;
    int card_hs[NOTE_HISTORY];
    if (nnotes == 0) {
        content_h = ch + 2 * pad;
    } else {
        for (int i = 0; i < nnotes; i++) {
            card_hs[i] = note_card_paint(&notes[i], i, NULL, 0, 0, 0, 0, card_w, cw, ch, freg, fbold, 1, NULL, NULL);
            content_h += (i ? gap : 0) + card_hs[i];
        }
    }
    int body_top = pad + hdr_h + gap;
    int want_px_h = body_top + content_h + pad;
    if (want_px_h > cap_h) want_px_h = cap_h;
    int view_h = want_px_h - body_top - pad;
    int max_scroll = content_h > view_h ? content_h - view_h : 0;
    notes_center_scroll = base_clamp(notes_center_scroll, 0, max_scroll);

    uint32_t want_w = logical_ceil((uint32_t)panel_w, s120);
    uint32_t want_h = logical_ceil((uint32_t)want_px_h, s120);
    if (!overlay_begin_px(o, out, s120, want_w, want_h, 0)) return;

    uint32_t bg = OVL_BG, border = NOTE_LINE;
    uint32_t ctrl_bg = theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
    uint32_t acc_bg = theme_argb(THEME_ACCENT, 0xFF46669Au);
    uint32_t on_acc = theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu);
    note_draw_box(o->frame.px, o->bw, o->bh, 0, 0, o->bw, o->bh, bg, border);
    struct note_hit hovered = { 0 };
    int have_hover = center_hits.hover >= 0 && center_hits.hover < center_hits.count;
    if (have_hover) hovered = center_hits.items[center_hits.hover];
    center_hits.count = 0;

    /* Header: title + [DND] + [Clear] + [X] */
    int btn_y = pad, btn_h = hdr_h - 4;
    int rx = o->bw - pad;
    struct { const char *lbl; enum note_hit_kind kind; int show, active; } hbtns[] = {
        { "X", NOTE_HIT_CENTER_CLOSE, 1, 0 },
        /* TRANSLATORS: Notification Center header button; keep short. */
        { _("Clear"), NOTE_HIT_CLEAR, nnotes > 0, 0 },
        /* TRANSLATORS: Notification Center Do Not Disturb toggle; keep short. */
        { C_("panel", "DND"), NOTE_HIT_DND, 1, notes_dnd },
    };
    for (size_t i = 0; i < sizeof hbtns / sizeof *hbtns; i++) {
        if (!hbtns[i].show) continue;
        int bw_i = panel_text_width(hbtns[i].lbl, freg) + 2 * cw;
        int bx = rx - bw_i;
        int hi = have_hover && hovered.kind == hbtns[i].kind;
        uint32_t bbg = hbtns[i].active || hi ? acc_bg : ctrl_bg;
        uint32_t bfg = hbtns[i].active || hi ? on_acc : OVL_FG1;
        note_draw_box(o->frame.px, o->bw, o->bh, bx, btn_y, bw_i, btn_h, bbg, border);
        panel_text(o->frame.px, o->bw, o->bh, o->bw, bx + cw, btn_y + (btn_h - ch) / 2, hbtns[i].lbl, bfg, bbg, freg);
        note_hit_add(&center_hits, bx, btn_y, bx + bw_i, btn_y + btn_h, hbtns[i].kind, -1, 0);
        rx = bx - gap;
    }
    char hdr[64], hfit[64];
    if (nnotes > 0) snprintf(hdr, sizeof hdr, _("Notifications (%d)"), nnotes);
    else base_copy_z(hdr, sizeof hdr, _("Notifications"));
    panel_text_fit(hfit, sizeof hfit, hdr, rx - pad > 0 ? rx - pad : 0, fbold);
    panel_text(o->frame.px, o->bw, o->bh, o->bw, pad, btn_y + (btn_h - ch) / 2, hfit, OVL_FG2, bg, fbold);
    panel_fill(o->frame.px, o->bw, o->bh, o->bw, pad, pad + hdr_h, o->bw - 2 * pad, 1, border);

    if (nnotes == 0) {
        panel_text(o->frame.px, o->bw, o->bh, o->bw, pad, body_top + pad / 2, _("No notifications."), NOTE_DIM, bg, freg);
    } else {
        int sb_w = max_scroll > 0 ? 4 : 0;
        int draw_w = o->bw - 2 * pad - (sb_w ? sb_w + 4 : 0);
        int y = body_top - notes_center_scroll;
        for (int i = 0; i < nnotes; i++) {
            int h_i = card_hs[i];
            if (y + h_i > body_top && y < o->bh - pad) {
                /* Paint only cards fully inside the body band to keep borders crisp. */
                if (y >= body_top && y + h_i <= o->bh - pad)
                    note_card_paint(&notes[i], i, o->frame.px, o->bw, o->bh,
                                    pad, y, draw_w, cw, ch, freg, fbold, 1, &center_hits, have_hover ? &hovered : NULL);
            }
            y += h_i + gap;
        }
        if (max_scroll > 0 && view_h > 8) {
            int track_x = o->bw - pad - sb_w;
            int thumb_h = view_h * view_h / content_h;
            if (thumb_h < 16) thumb_h = 16;
            int thumb_y = body_top + (view_h - thumb_h) * notes_center_scroll / max_scroll;
            panel_fill(o->frame.px, o->bw, o->bh, o->bw, track_x, body_top, sb_w, view_h, ctrl_bg);
            panel_fill(o->frame.px, o->bw, o->bh, o->bw, track_x, thumb_y, sb_w, thumb_h, acc_bg);
        }
    }
    center_hits.hover = -1;
    for (int i = 0; have_hover && i < center_hits.count; i++) {
        const struct note_hit *h = &center_hits.items[i];
        if (h->kind == hovered.kind && h->note_idx == hovered.note_idx && h->action_idx == hovered.action_idx) {
            center_hits.hover = i;
            break;
        }
    }
    overlay_end(o);
}

static void notes_wheel(double delta)
{
    if (delta == 0) { notes_center_wheel = 0; return; }
    int steps = wheel_steps(&notes_center_wheel, delta);
    if (!steps || !notes_center_shown) return;
    int step_px = notes_center_ovl.ch > 0 ? notes_center_ovl.ch * 3 : 48;
    int next = notes_center_scroll + steps * step_px;
    if (next < 0) next = 0;
    if (next != notes_center_scroll) {
        notes_center_scroll = next;
        notes_center_dirty = 1;
    }
}

/* Each turn: finite live popups expire into Notification Center history. While
 * home/lock is in front (including the transition back on SIGUSR1), pause time. */
static void notes_tick(void)
{
    static double last;
    static int prev_active = -1;
    double now = uptime();
    if (prev_active < 0) { last = now; prev_active = active; }
    int paused = !active || prev_active == 0;
    int expired = 0;
    for (int i = nnotes - 1; i >= 0; i--) {
        struct note *n = &notes[i];
        if (!n->popup) continue;
        if (paused) {
            if (n->shown_at > 0) n->shown_at += now - last;
        } else if (n->time > 0 && n->shown_at > 0 && now - n->shown_at >= n->time / 1000.0) {
            n->popup = 0;
            n->shown_at = 0;
            note_emit_closed(n, 1);
            expired = 1;
        }
    }
    last = now;
    prev_active = active;
    if (expired) { bars_dirty = 1; render_notes(); if (notes_center_shown) notes_center_dirty = 1; }
    else if (((!active || notes_center_shown) && notes_ovl.l.surf) ||
             (active && !notes_center_shown && notes_stats(NULL, NULL) > 0 && !notes_ovl.l.surf))
        render_notes();
}

static void notes_activate(const struct note_hit_list *hl, int hi, int in_center, uint32_t button);

static void notes_pointer(struct overlay *o, int event, double x, double y, uint32_t button)
{
    int in_center = o == &notes_center_ovl;
    struct note_hit_list *hl = in_center ? &center_hits : &popup_hits;
    int px = -1, py = -1, hi = -1;
    if (x >= 0 && y >= 0) {
        overlay_surface_coords(o, x, y, &px, &py);
        for (int i = 0; i < hl->count; i++) {
            const struct note_hit *h = &hl->items[i];
            if (px >= h->x0 && px < h->x1 && py >= h->y0 && py < h->y1) { hi = i; break; }
        }
    }
    if (event == OVERLAY_MOTION) {
        if (hl->hover != hi) {
            hl->hover = hi;
            if (in_center) notes_center_dirty = 1;
            else render_notes();
        }
        return;
    }
    notes_activate(hl, hi, in_center, button);
}

static void notes_activate(const struct note_hit_list *hl, int hi, int in_center, uint32_t button)
{
    if (hi < 0 || hi >= hl->count) return;
    struct note_hit h = hl->items[hi];
    if (h.kind == NOTE_HIT_CENTER_CLOSE) { modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_NOTES }); return; }
    if (h.kind == NOTE_HIT_DND) {
        notes_dnd = !notes_dnd;
        (void)rc_set("notifications_dnd", notes_dnd ? "1" : "0");
        bars_dirty = notes_center_dirty = 1;
        return;
    }
    if (h.kind == NOTE_HIT_CLEAR) {
        for (int i = nnotes - 1; i >= 0; i--) note_emit_closed(&notes[i], 2);
        nnotes = center_hits.count = popup_hits.count = 0;
        center_hits.hover = popup_hits.hover = -1;
        for (struct tray *t = trays; t; t = t->next) t->notified = 0;
        notes_center_scroll = 0;
        bars_dirty = notes_center_dirty = 1;
        render_notes();
        return;
    }
    if (h.note_idx < 0 || h.note_idx >= nnotes) return;
    if (h.kind == NOTE_HIT_CLOSE || button != BTN_LEFT) {
        note_remove(h.note_idx, 2, NULL);
        return;
    }
    char act_key[48] = "";
    if (h.kind == NOTE_HIT_ACTION && h.action_idx >= 0 && h.action_idx < notes[h.note_idx].nactions)
        base_copy_z(act_key, sizeof act_key, notes[h.note_idx].actions[h.action_idx].key);
    else if (notes[h.note_idx].has_default)
        base_copy_z(act_key, sizeof act_key, "default");
    if (in_center) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_NOTES });
    note_remove(h.note_idx, 2, act_key);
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
                       int can_window, int builtin_files)
{
    if (launcher.list.count >= LAUNCH_MAX) return;
    struct launch_item *it = &launcher.items[launcher.list.count++];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    it->section = section;
    if (name) base_copy_z(it->name, sizeof it->name, name);
    it->can_window = can_window;
    it->builtin_files = builtin_files;
}

struct launch_rc_scan {
    enum section section;
    int added_header;
};

static void launch_rc_program(const char *name, const char *value, void *arg)
{
    struct launch_rc_scan *scan = arg;
    (void)value;
    if (program_section(name) != scan->section || launcher.list.count >= LAUNCH_MAX) return;
    for (int i = 0; i < launcher.list.count; i++) {
        if (launcher.items[i].kind == LAUNCH_PROGRAM && strcmp(launcher.items[i].name, name) == 0) {
            return;
        }
    }
    if (!scan->added_header) {
        launch_add(LAUNCH_HEADER, scan->section, NULL, 0, 0);
        scan->added_header = 1;
    }
    launch_add(LAUNCH_PROGRAM, scan->section, name, base_native_window_capable(name), 0);
}

/* Process 1's states take precedence over the cgroup fallback. */
static void launcher_refresh_states(int remeasure)
{
    for (int i = 0; i < launcher.list.count; i++) {
        struct launch_item *it = &launcher.items[i];
        if (it->kind == LAUNCH_CONTAINER) {
            const char *state = NULL;
            for (int j = 0; app_states_known && j < napp_states; j++)
                if (!strcmp(app_states[j].name, it->name)) { state = app_states[j].state; break; }
            if (!state) {
                int cg = cgroup_app_state(LAUNCH_CGROUP_ROOT, it->name);
                char path[PATH_MAX];
                snprintf(path, sizeof path, "%s/%.63s.ready", LAUNCH_APP_RUN, it->name);
                state = cg <= 0 ? "closed" : cg == 2 ? "frozen" : access(path, F_OK) == 0 ? "running" : "starting";
            }
            if (strcmp(it->state, state)) {
                base_copy_z(it->state, sizeof it->state, state);
                remeasure = 1;
            }
        }
    }
    if (!remeasure) return;
    launcher_dirty = 1;
    int name_cols = 0, detail_cols = 0, cols = overlay_cells(_(launch_hint_text)) + 2;
    int has_detail = 0;
    for (int i = 0; i < launcher.list.count; i++) {
        const struct launch_item *it = &launcher.items[i];
        int label = overlay_cells(launch_label(it));
        const char *detail = launch_detail(it);
        if (it->kind != LAUNCH_HEADER && label > name_cols) name_cols = label;
        if (detail) {
            has_detail = 1;
            int width = overlay_cells(detail);
            if (width > detail_cols) detail_cols = width;
        } else {
            int width = label + (it->kind == LAUNCH_HEADER ? 2 : 4);
            if (width > cols) cols = width;
        }
    }
    if (has_detail && name_cols + detail_cols + 8 > cols) cols = name_cols + detail_cols + 8;
    launcher.cols = cols;
    launcher.name_cols = name_cols;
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
    if (ch > 0) {
        output_logical_size(out, s120, NULL, &sh);
        int avail_logical = sh - (int)bar_total_height(*bar_for_output(out, NULL), s120) - 8;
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

/* Only the Close button or the portion outside the bar takes input. */
static void layer_input(struct wl_layer_output *l, struct wl_region *region, void *data)
{
    if (l == &desktop_wait.l) {
        if ((desktop_wait.mapped || desktop_wait.frame.px) && desktop_wait_w > 0 && desktop_wait_h > 0)
            wl_region_add(region, desktop_wait_x, desktop_wait_y, desktop_wait_w, desktop_wait_h);
    } else {
        const struct bar *b = data;
        uint32_t top = (launcher_shown || quick_shown || notes_center_shown) ? b->l.h : 0;
        if (l->h > top) wl_region_add(region, 0, (int)top, (int)l->w, (int)(l->h - top));
    }
}

static void layer_configured(struct wl_layer_output *l, int resized, void *data)
{
    if (l->ops != &bar_layer_ops && l->ops != &catch_layer_ops) {
        struct overlay *o = data;
        if (resized || !o->mapped || (o == &osk_ovl && osk.dirty)) o->render();
        return;
    }
    struct bar *b = data;
    if (l->ops == &bar_layer_ops) {
        bar_sync_height(b);
        if (resized) {
            b->screen_w = b->screen_h = 0;
            if (b->catcher.configured && (launcher_shown || quick_shown || notes_center_shown)) wl_layer_refresh_input(&b->catcher, 1);
        }
        bars_dirty = 1;
        return;
    }
    /* The click catcher is a transparent pixel stretched over the screen,
     * or a transparent buffer of the screen's size without a viewport. */
    b->screen_w = l->w;
    if (b->screen_h != l->h) {
        b->screen_h = l->h;
        if (launcher_shown && b->output == (launcher_ovl.pin ? launcher_ovl.pin : focused_output())) render_launcher();
    }
    int w = l->viewport ? 1 : (int)l->w, h = l->viewport ? 1 : (int)l->h;
    struct wl_shm_frame frame;
    if (!bar_frame_begin(&frame, l, NULL, w, h)) return;
    memset(frame.px, 0, frame.size);
    wl_shm_frame_end(&frame, NULL);
}

/* Outside clicks are intercepted while a launcher or question is shown. */
static void catchers(int on)
{
    for (struct bar *b = bars; b; b = b->next) {
        if (!on) {
            layer_destroy(&b->catcher);
            continue;
        }
        if (b->catcher.surf || !layer_globals.compositor || !layer_globals.layer_shell) {
            continue;
        }
        const struct wl_layer_spec spec = { .output = b->output, .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
            .ns = "locachy-bar-outside", .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
            .exclusive = -1, /* over the bar too */
            .flags = WL_LAYER_VIEWPORT, .ops = &catch_layer_ops, .arg = b };
        if (wl_layer_surface_open(&b->catcher, &layer_globals, &spec) < 0)
            say("locachy-bar: cannot create click catcher: %s", strerror(errno));
    }
}

/* The visible modal is independent of a warning queued behind it. */
static void modal_step(enum modal_event event, struct modal_payload p)
{
    enum modal_kind shown = again.shown ? MODAL_WARNING : choose.client >= 0 ? MODAL_CHOOSER :
                            launcher_shown ? MODAL_LAUNCHER : quick_shown ? MODAL_QUICK :
                            notes_center_shown ? MODAL_NOTES : MODAL_NONE;
    if (event == MODAL_QUEUE_WARNING) {
        /* A failed tray activation must not replace a question being answered. */
        if (p.why && (again.shown || again.pending) &&
            (again.client >= 0 || !strcmp(again.name, p.name) || (again.shown && !p.replace))) return;
        if (again.client >= 0 && again.client != p.client) answer(again.client, "error cancelled%s", "");
        base_copy_z(again.name, sizeof again.name, p.name);
        base_copy_z(again.why, sizeof again.why, p.why ? p.why : "");
        base_copy_z(again.target, sizeof again.target, p.target ? p.target : "");
        again.own_tor = !p.why;
        again.client = p.client;
        again.pending = 1;
        again.wait_release = keys_down != 0;
        again.until = uptime() + (p.client >= 0 ? 60.0 : 10.0);
        if (p.why && !strcmp(again.watch, p.name)) again.watch[0] = '\0';
        if (again.shown) question.render();
        return;
    }
    if (event == MODAL_CANCEL_DRAG) {
        if (bar_cc_inited && cc_cancel(&bar_cc) && quick_shown) quick_dirty = 1;
        return;
    }
    if (p.choice) {
        const struct base_open_choice *choice = p.choice;
        choose.more = !choice->all;
        choices.area.rows = choices.count = (int)choice->count + choose.more;
        choices.selected = 0;
        choose.has_rule = choice->rule == OPEN_RULE_CONTAINER && choice->preferred;
        base_copy_z(choose.rule, sizeof choose.rule, choose.has_rule ? choice->preferred : "");
        for (int i = 0; i < (int)choice->count; i++) {
            base_copy_z(choose.names[i], sizeof choose.names[i], choice->items[i].name);
            base_copy_z(choose.labels[i], sizeof choose.labels[i], choice->items[i].label);
        }
        if (event == MODAL_EXPAND_CHOOSER) {
            overlay_destroy(&question);
            question_dirty = 1;
            return;
        }
        const char *want = p.prefer && p.prefer[0] ? p.prefer : choose.has_rule ? choose.rule : NULL;
        for (int i = 0; want && i < choices.count - choose.more; i++)
            if (!strcmp(choose.names[i], want)) choices.selected = i;
    }
    if (event == MODAL_REPAINT) p.kind = shown;
    if (event == MODAL_CLOSE && p.kind == MODAL_POPUPS) {
        if (shown != MODAL_QUICK && shown != MODAL_LAUNCHER && shown != MODAL_NOTES) return;
        p.kind = shown;
    }
    struct overlay *o = p.kind == MODAL_QUICK ? &quick_ovl :
                        p.kind == MODAL_NOTES ? &notes_center_ovl :
                        p.kind == MODAL_LAUNCHER ? &launcher_ovl : &question;
    if (event == MODAL_REPAINT) {
        int dirty = shown == MODAL_QUICK ? quick_dirty : shown == MODAL_NOTES ? notes_center_dirty :
                    shown == MODAL_LAUNCHER ? launcher_dirty : question_dirty;
        launcher_dirty = question_dirty = quick_dirty = notes_center_dirty = 0;
        if (dirty && shown != MODAL_NONE) o->render();
        return;
    }
    if (event == MODAL_SHOW) {
        if ((p.kind == MODAL_QUICK || p.kind == MODAL_NOTES) && (!active || again.shown || choose.client >= 0)) return;
        if (shown == p.kind) return;
        if (shown == MODAL_QUICK || shown == MODAL_LAUNCHER || shown == MODAL_NOTES)
            modal_step(MODAL_REPLACE, (struct modal_payload){ .kind = shown });
        switch (p.kind) {
        case MODAL_QUICK: {
            base_tablet_state(TABLET_STATE, &bar_tablet_capable, &bar_tablet_on);
            osk_ensure_init();
            if (!bar_cc_inited) { cc_init(&bar_cc); bar_cc_inited = 1; }
            struct cc_host host = bar_cc_host();
            cc_refresh(&bar_cc, &host);
            cc_cancel(&bar_cc);
            o->pin = p.bar ? p.bar->output : NULL;
            quick_shown = bars_dirty = 1;
            quick_dirty = 0;
            break;
        }
        case MODAL_NOTES:
            for (int i = 0; i < nnotes; i++) notes[i].unread = 0;
            notes_center_scroll = 0;
            notes_center_wheel = 0;
            o->pin = p.bar ? p.bar->output : NULL;
            notes_center_shown = bars_dirty = 1;
            notes_center_dirty = 0;
            render_notes(); /* hide floating popups while the Notification Center is open */
            break;
        case MODAL_LAUNCHER: launcher_shown = 1; launcher_dirty = 0; break;
        case MODAL_CHOOSER: choose.client = p.client; question_dirty = 0; break;
        case MODAL_WARNING: again.shown = 1; question_dirty = 0; break;
        default: return;
        }
        if (p.kind == MODAL_QUICK || p.kind == MODAL_LAUNCHER || p.kind == MODAL_NOTES) popup_focus_mark = focus_changes;
        catchers(1);
    } else {
        int client = -1;
        switch (p.kind) {
        case MODAL_QUICK:
            if (!quick_shown) return;
            quick_shown = quick_dirty = 0;
            bars_dirty = 1;
            if (bar_cc_inited) { bar_cc.sink_open = 0; cc_cancel(&bar_cc); }
            o->pin = NULL;
            break;
        case MODAL_NOTES:
            if (!notes_center_shown) return;
            notes_center_shown = notes_center_dirty = 0;
            center_hits.hover = -1;
            bars_dirty = 1;
            o->pin = NULL;
            render_notes(); /* restore any live persistent popups */
            break;
        case MODAL_LAUNCHER:
            if (!launcher_shown) return;
            launcher_shown = launcher_dirty = 0;
            o->pin = NULL;
            break;
        case MODAL_CHOOSER:
            client = choose.client;
            choose.client = -1;
            question_dirty = 0;
            break;
        case MODAL_WARNING:
            client = again.client;
            again.client = -1;
            again.pending = again.shown = again.own_tor = again.wait_release = 0;
            again.target[0] = '\0';
            question_dirty = 0;
            break;
        default: return;
        }
        if (client >= 0) {
            if (p.reply) answer(client, "%s", p.reply);
            else if (event == MODAL_PEER_GONE) close(client);
        }
        if (shown == p.kind) {
            overlay_destroy(o);
            catchers(0);
        }
    }
    if (event == MODAL_REPLACE) return;
    set_grab(GRAB_FROM_POLICY);
    if (event == MODAL_SHOW) o->render();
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
    launch_add(LAUNCH_HOME, SECTION_CONTAINERS, "home", 0, 0);
    if (ncontainers > 0) {
        launch_add(LAUNCH_HEADER, SECTION_CONTAINERS, NULL, 0, 0);
        for (int i = 0; i < ncontainers; i++)
            launch_add(LAUNCH_CONTAINER, SECTION_CONTAINERS, containers[i], 0, 0);
    }
    launch_add(LAUNCH_HEADER, SECTION_PROGRAMS, NULL, 0, 0);
    launch_add(LAUNCH_PROGRAM, SECTION_PROGRAMS, "files", base_native_window_capable("files"), 1);
    struct launch_rc_scan prog_scan = { SECTION_PROGRAMS, 1 };
    base_programs_each(launch_rc_program, &prog_scan);
    struct launch_rc_scan sys_scan = { SECTION_SYSTEM, 0 };
    base_programs_each(launch_rc_program, &sys_scan);
    if (!sys_scan.added_header) launch_add(LAUNCH_HEADER, SECTION_SYSTEM, NULL, 0, 0);
    launch_add(LAUNCH_REBOOT, SECTION_SYSTEM, "reboot", 0, 0);
    launch_add(LAUNCH_POWEROFF, SECTION_SYSTEM, "power off", 0, 0);
    launcher_refresh_states(1);
    launcher.wheel = 0;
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
    if (launcher_shown) launcher_close();
    else launcher_open(b);
}

/* Each turn: gone when the shared display has left the screen, or another
 * window got the focus. */
static void launcher_tick(void)
{
    if ((launcher_shown || quick_shown || notes_center_shown) && (!active || focus_changes != popup_focus_mark))
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS });
}

static void launcher_run(int i, int full_screen)
{
    if (i < 0 || i >= launcher.list.count || launcher.items[i].kind == LAUNCH_HEADER) return;
    struct launch_item it = launcher.items[i];
    static const char *const power_request[] = {
        [LAUNCH_REBOOT] = HOME_REQUEST_REBOOT, [LAUNCH_POWEROFF] = HOME_REQUEST_POWEROFF,
    };
    if (full_screen && it.kind == LAUNCH_CONTAINER) return; /* containers only open on this desktop */
    launcher_close();
    if (it.kind == LAUNCH_CONTAINER) {
        if (bar_needs_own_tor(it.name)) {
            say("locachy-bar: launcher: %s needs own-tor confirmation", it.name);
            ask_own_tor_target(-1, it.name, NULL);
        } else {
            say("locachy-bar: launcher: open container %s", it.name);
            seat_open(SEAT_CONTAINER, it.name, NULL);
        }
        return;
    }
    if (!full_screen && it.can_window) {
        say("locachy-bar: launcher: %s in a window", it.name);
        seat_open(SEAT_WINDOW, it.name, NULL);
        return;
    }
    const char *power = (size_t)it.kind < sizeof power_request / sizeof *power_request ? power_request[it.kind] : NULL;
    if (it.kind == LAUNCH_HOME) say("locachy-bar: launcher: home");
    else if (it.builtin_files) {
        char home[4096], dirs[256];
        open_user_dirs(home, sizeof home, dirs, sizeof dirs);
        if (!home[0] || open_in_home(NULL, home) < 0) {
            say("locachy-bar: launcher: cannot ask home to show the home folder");
            return;
        }
        say("locachy-bar: launcher: home's file manager at %s", home);
    } else {
        char with[OPEN_NAME + 16];
        snprintf(with, sizeof with, OPEN_PROGRAM "%s", power ? power : it.name);
        if (open_in_home(with, "") < 0) {
            say(power ? "locachy-bar: launcher: cannot ask home to confirm %s" :
                        "locachy-bar: launcher: cannot ask home to run %s", it.name);
            return;
        }
        if (!power) say("locachy-bar: launcher: %s full screen, run by home", it.name);
    }
    kill(getppid(), SIGUSR1); /* home's existing Y/N confirmation owns power */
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
    int lh = kh_px > 0 ? (int)logical_ceil(kh_px, s120) : 0;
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
        render_osk();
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
    char policy[32] = "tablet", dock[CONF_LINE_MAX] = "1", height[CONF_LINE_MAX] = "";
    struct conf_field fields[] = {
        { "osk", policy, sizeof policy, 0 }, { "osk_dock", dock, sizeof dock, 0 },
        { "osk_height", height, sizeof height, 0 },
    };
    rc_read_fields(fields, sizeof fields / sizeof *fields);
    long row_px = strtol(height, NULL, 10);
    osk_policy = osk_policy_parse(policy);
    osk_dock_pref = strcmp(dock, "0") != 0 && strcmp(dock, "float") != 0;
    osk_height_pref = row_px <= 0 ? OSK_ROW_HEIGHT_DEF : row_px > OSK_ROW_HEIGHT_MAX ? OSK_ROW_HEIGHT_MAX
                    : base_clamp((int)row_px, OSK_ROW_HEIGHT_MIN, OSK_ROW_HEIGHT_MAX);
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
    int visible = osk_inited && osk.vis != OSK_HIDDEN && active;
    if (visible && (!layer_globals.compositor || !layer_globals.layer_shell)) return;
    struct wl_output *out = NULL;
    uint32_t s120 = visible ? overlay_prepare(o, &out) : 120;
    int want_h = 0, excl = 0;
    if (visible) {
        int sw, sh;
        output_logical_size(out, s120, &sw, &sh);
        osk_logical_geometry(&osk, sw, sh, s120, &want_h, &excl);
    }
    if (!want_h) {
        if (o->l.surf) {
            overlay_destroy(o);
            if (display) wl_display_flush(display);
        }
        return;
    }
    if (!overlay_begin_px(o, out, s120, 0, (uint32_t)want_h, excl)) return;
    osk_set_size(&osk, o->bw, o->bh, (int)s120);
    osk_draw(&osk, o->frame.px, o->bw, o->bh, o->bw, 0);
    osk.dirty = 0;
    overlay_end(o);
}

static int drain_ime_commit(int epoch);

/* -1: input ownership changed during commit; otherwise the IME's consumed flag. */
static int ime_dispatch(int key, xkb_keysym_t sym, unsigned int mask, int osk_event)
{
    int epoch = input_epoch;
    int taken = key ? ime_process_key(key) : ime_key_event(sym, mask);
    if (!drain_ime_commit(epoch)) return -1;
    if (osk_event) osk_sync_ime();
    return taken;
}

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
            if ((printable || (edit && ime_overlay_active())) && ime_dispatch(k, 0, 0, 1) != 0) return;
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
                vkbd_key(k, t, ev->code, VKBD_TAP);
                layout_send_mods(y, dep_prev, lat_prev, lck, grp);
                if (display) wl_display_flush(display);
            }
        }
        return;
    }
    if (ev->kind == OSK_EV_TEXT) {
        /* As the keyboards' keys: Rime takes what it takes (punctuation, a
         * digit choosing, the word an English key ends), the rest is typed. */
        if (ime_mode() != IME_MODE_RAW && !im_password && ev->text[0] > 0x20 && ev->text[0] < 0x7f &&
            !ev->text[1] && ime_dispatch((unsigned char)ev->text[0], 0, 0, 1) != 0) return;
        vkbd_type_utf8(ev->text);
        return;
    }
    if (ev->kind != OSK_EV_ACTION) return;
    static const int system_action[] = {
        [OSK_ACT_VOL_DOWN] = K_VOL_DOWN, [OSK_ACT_VOL_MUTE] = K_VOL_MUTE,
        [OSK_ACT_VOL_UP] = K_VOL_UP, [OSK_ACT_MIC_MUTE] = K_MIC_MUTE,
        [OSK_ACT_BRI_DOWN] = K_BRI_DOWN, [OSK_ACT_BRI_UP] = K_BRI_UP,
    };
    if ((size_t)ev->action < sizeof system_action / sizeof *system_action && system_action[ev->action]) {
        bar_adjust(system_action[ev->action], 0);
        bars_dirty = 1;
        return;
    }
    if (ev->action == OSK_ACT_HOME || ev->action == OSK_ACT_LOCK) {
        kill(getppid(), ev->action == OSK_ACT_HOME ? SIGUSR1 : SIGUSR2);
        return;
    }
    const char *ime_msg = NULL;
    int epoch = input_epoch;
    switch (ev->action) {
    case OSK_ACT_IME_TOGGLE:
        if (ime_action(K_CTRL_SPACE, &ime_msg)) {
            if (!drain_ime_commit(epoch)) return;
            set_grab(GRAB_FROM_POLICY);
            osk_sync_ime();
            bars_dirty = 1;
            if (ime_msg) notice(ime_msg);
        }
        break;
    case OSK_ACT_CANDIDATE:
        ime_select(ev->arg);
        if (!drain_ime_commit(epoch)) return;
        osk_sync_ime();
        break;
    case OSK_ACT_CAND_PREV:
    case OSK_ACT_CAND_NEXT:
        ime_dispatch(ev->action == OSK_ACT_CAND_PREV ? K_PGUP : K_PGDN, 0, 0, 1);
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

static void osk_toggle_focus(int nav)
{
    if (osk_policy == OSK_POLICY_OFF) return;
    osk_ensure_init();
    osk_hide_due = -1;
    if (osk_toggle(&osk)) {
        if (nav && osk.vis == OSK_FULL) osk_nav(&osk, K_DOWN, osk_emit_cb, NULL);
        osk_sync_surface();
    }
}

static void osk_bar_toggle(void) { osk_toggle_focus(0); }

/* A pointer has one reserved slot; touch events keep their protocol IDs. */
static int osk_input_step(enum osk_input event, int touch, int32_t id, double x, double y)
{
    int slot = -1, had = 0;
    if (touch) {
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            if (event >= OSK_CANCEL) {
                had |= osk_touch_slots[i].used;
                osk_touch_slots[i].used = 0;
            } else if (osk_touch_slots[i].used && osk_touch_slots[i].id == id) { slot = i; break; }
            else if (event == OSK_DOWN && !osk_touch_slots[i].used && slot < 0) slot = i;
        }
    } else if (event >= OSK_CANCEL) {
        had = osk_pointer_down;
        osk_pointer_down = 0;
    }
    if (event >= OSK_CANCEL) {
        if (event == OSK_CANCEL && had && osk.vis != OSK_HIDDEN && osk_touch_cancel(&osk)) render_osk();
        return had;
    }
    if ((event == OSK_DOWN || !touch) && osk.vis == OSK_HIDDEN) return 0;
    if (touch) {
        if (slot < 0) return event == OSK_DOWN;
        osk_touch_slots[slot].used = event != OSK_UP;
        osk_touch_slots[slot].id = id;
    } else {
        if (event != OSK_DOWN && !osk_pointer_down) return 0;
        osk_pointer_down = event != OSK_UP;
        id = OSK_POINTER_SLOT;
    }
    int px, py, changed;
    overlay_surface_coords(&osk_ovl, x, y, &px, &py);
    int64_t now = base_monotonic_ms();
    if (event == OSK_DOWN) changed = osk_touch_down(&osk, id, px, py, now, osk_emit_cb, NULL);
    else if (event == OSK_MOVE) changed = osk_touch_move(&osk, id, px, py, now, osk_emit_cb, NULL);
    else changed = osk_touch_up(&osk, id, now, osk_emit_cb, NULL);
    if (changed || osk.dirty) render_osk();
    return 1;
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

/* Only focus and purpose affect OSK visibility; ignore text and its change cause. */
static int im_event(const void *implementation, void *obj, uint32_t opcode,
                    const struct wl_message *message, union wl_argument *args)
{
    (void)implementation; (void)opcode;
    if (!strcmp(message->name, "activate")) im_on_activate(NULL, obj);
    else if (!strcmp(message->name, "deactivate")) im_on_deactivate(NULL, obj);
    else if (!strcmp(message->name, "content_type")) im_on_content_type(NULL, obj, args[0].u, args[1].u);
    else if (!strcmp(message->name, "done")) im_on_done(NULL, obj);
    else if (!strcmp(message->name, "unavailable")) {
        zwp_input_method_v2_destroy(obj);
        if (im == obj) im = NULL;
        im_pending_active = im_password = 0;
        im_pending_purpose = 0;
        osk_hide_due = -1;
    }
    return 0;
}

/*
 * Top-bar Control Center popover (quick_ovl): delegates layout, rendering,
 * rc.conf item filtering, and pointer/touch interaction to base/control-center.c.
 */
static void render_quick(void);
static struct overlay quick_ovl = {
    .ns = "locachy-quick", .render = render_quick, .margin = 6,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

static void bar_cc_action(enum cc_action act, void *arg)
{
    (void)arg;
    if (act == CC_ACT_TOOL_MIXER || act == CC_ACT_TOOL_BT || act == CC_ACT_TOOL_NET) {
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_QUICK });
        for (size_t i = 0; i < sizeof status_routes / sizeof *status_routes; i++)
            if (status_routes[i].cc_action == act) { status_open((enum panel_block)i, MODAL_NONE); break; }
        return;
    }
    switch (act) {
    case CC_ACT_CHANGED: quick_dirty = bars_dirty = 1; return;
    case CC_ACT_RELOAD_INIT:
#ifndef BAR_TEST_NO_INIT_SIGNAL
        if (getpid() != 1) kill(1, SIGHUP);
#endif
        return;
    case CC_ACT_TABLET_TOGGLE:
        if (keys_link >= 0 && control_send_fields(keys_link, (const char *const[]){ "tablet", "toggle", NULL }) == 0) {
            bar_cc.tablet_on = !bar_cc.tablet_on;
            bars_dirty = quick_dirty = 1;
        }
        return;
    case CC_ACT_CLOSE: case CC_ACT_OSK_TOGGLE: case CC_ACT_LOCK: case CC_ACT_HOME: case CC_ACT_OVERVIEW:
    case CC_ACT_TOOL_SETTINGS: case CC_ACT_TOOL_EDIT:
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_QUICK });
        if (act == CC_ACT_TOOL_SETTINGS || act == CC_ACT_TOOL_EDIT)
            seat_open(SEAT_WINDOW, "settings", act == CC_ACT_TOOL_EDIT ? "control-center" : NULL);
        else if (act == CC_ACT_OSK_TOGGLE) osk_bar_toggle();
        else if (act == CC_ACT_OVERVIEW) BAR_OVERVIEW_SPAWN();
        else if (act != CC_ACT_CLOSE) kill(getppid(), act == CC_ACT_LOCK ? SIGUSR2 : SIGUSR1);
        break;
    default:
        break;
    }
}

static struct cc_host bar_cc_host(void)
{
    return (struct cc_host){
        .can_lock = 1,
        .can_home = 1,
        .can_overview = 1,
        .can_tools = 1,
        .osk_open = osk_inited && osk.vis != OSK_HIDDEN,
        .osk_available = osk_policy != OSK_POLICY_OFF || (osk_inited && osk.vis != OSK_HIDDEN),
        .on_action = bar_cc_action,
        .arg = NULL,
    };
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
    int sw, sh;
    output_logical_size(out, s120, &sw, &sh);
    int max_w = wl_scale_pixels(sw > 12 ? sw - 12 : sw, s120);
    int max_h = right_panel_max_h(out, s120, sh, quick_ovl.margin);
    int want_px_w = 0, want_px_h = 0;
    cc_layout_size(&bar_cc, s120, max_w, max_h, &want_px_w, &want_px_h);
    uint32_t want_w = logical_ceil(want_px_w, s120);
    uint32_t want_h = logical_ceil(want_px_h, s120);
    if (!overlay_begin_px(o, out, s120, want_w, want_h, 0)) return;
    cc_paint(&bar_cc, o->frame.px, o->bw, o->bh, o->bw, 0, 0, o->bw, o->bh, s120);
    overlay_end(o);
}

static void quick_input(enum cc_phase phase, double lx, double ly)
{
    if (!quick_shown || !bar_cc_inited) return;
    int x, y, changed;
    overlay_surface_coords(&quick_ovl, lx, ly, &x, &y);
    if (phase == CC_HOVER) changed = cc_hover(&bar_cc, x, y);
    else if (phase == CC_PRESS) changed = cc_press(&bar_cc, x, y);
    else {
        changed = cc_drag(&bar_cc, x, y);
        if (phase == CC_RELEASE) changed |= cc_release(&bar_cc);
    }
    if (changed && quick_shown) quick_dirty = 1;
}

static void quick_press(double x, double y, int touch) { (void)touch; quick_input(CC_PRESS, x, y); }
static void quick_drag(double x, double y) { quick_input(CC_DRAG, x, y); }
static void quick_release(double x, double y) { quick_input(CC_RELEASE, x, y); }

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
            modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" });
            return;
        }
        if (code != KEY_ENTER && code != KEY_KPENTER) return;
        memcpy(name, again.name, sizeof name);
        memcpy(target, again.target, sizeof target);
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING });
        if (own_tor && client >= 0) deliver_app(client, name, target, 1);
        else if (own_tor) { say("locachy-bar: %s: starting with its own Tor", name); seat_open(SEAT_OWN_TOR, name, NULL); }
        else { say("locachy-bar: %s: its program again", name); deliver_app(-1, name, NULL, 0); }
        return;
    }
    if (code == KEY_ESC) {
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER, .reply = "error cancelled" });
        return;
    }
    if (overlay_list_key(&choices, code, 0, &question_dirty)) return;
    if (code >= KEY_1 && code <= KEY_9 && code - KEY_1 < choices.count) {
        if (choices.selected != code - KEY_1) { choices.selected = code - KEY_1; question_dirty = 1; }
    }
    else if (code == KEY_ENTER || code == KEY_KPENTER || code == KEY_A) {
        if (choices.selected < 0 || choices.selected >= choices.count) return;
        if (choose.more && choices.selected == choices.count - 1) { /* Other container... */
            struct base_open_choice choice;
            if (base_open_choose(choose.type, CHOICES, 1, &choice) < 0) {
                say("locachy-bar: cannot list open programs: %s", strerror(errno));
                return;
            }
            modal_step(MODAL_EXPAND_CHOOSER, (struct modal_payload){ .kind = MODAL_CHOOSER, .choice = &choice });
            base_open_choice_clear(&choice);
            return;
        }
        if (code == KEY_A) {
            open_set_rule(choose.type, choose.names[choices.selected]);
        }
        int client = choose.client;
        char name[OPEN_NAME];
        base_copy_z(name, sizeof name, choose.names[choices.selected]);
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER });
        deliver(client, name, 1);
    }
}

/* Hit testing uses the same rows for pointer motion, button taps and touch. */
static void overlay_input_step(struct overlay *o, enum overlay_input event, double x, double y, uint32_t button)
{
    if (o == &osk_ovl) {
        if (event == OVERLAY_MOTION) osk_input_step(OSK_MOVE, 0, 0, x, y);
        else if (event == OVERLAY_WHEEL) {
            int delta = (int)(y * (double)wl_layer_scale(&o->l) / 120.0 * 3.0);
            if (osk_scroll_strip(&osk, delta ? delta : y > 0 ? 1 : -1)) render_osk();
        }
    } else if (o == &launcher_ovl) {
        if (event == OVERLAY_WHEEL) { launcher_wheel(y); return; }
        int px, py;
        overlay_surface_coords(o, 0, y, &px, &py);
        int item = overlay_list_at(&launcher.list, o->ch > 0 && y >= 0 ? py / o->ch : -1);
        if (item < 0) return;
        if (event == OVERLAY_TAP && (button == BTN_LEFT || button == BTN_RIGHT)) launcher_run(item, button == BTN_RIGHT);
        else if (event == OVERLAY_MOTION && item != launcher.list.selected) {
            launcher.list.selected = item;
            launcher_dirty = 1;
        }
    } else if (o == &question || (event == OVERLAY_TAP && question.l.surf)) {
        int item = -1, key = 0;
        if (event == OVERLAY_WHEEL) {
            if (again.shown || choose.client < 0) return;
            item = choices.selected + wheel_steps(&question_scroll, y);
        } else {
            int row = -1;
            if (o == &question && o->l.configured && o->cw > 0 && o->ch > 0 &&
                x >= 0 && y >= 0 && x < o->l.w && y < o->l.h) {
                int px, py;
                overlay_surface_coords(o, x, y, &px, &py);
                row = py / o->ch;
                int col = px / o->cw, pad = col % CH_BUTTON_WIDTH;
                if (row == (again.shown ? 6 : CH_ROW_FIRST + choices.count + 1) &&
                    col < CH_COLS && pad >= 1 && pad < CH_BUTTON_WIDTH - 1) {
                    key = question_keys[col / CH_BUTTON_WIDTH];
                    if (again.shown && key == KEY_A) key = 0;
                }
                if (!again.shown) item = overlay_list_at(&choices, row);
            }
            if (event == OVERLAY_MOTION) {
                if (question_hover_key != key) question_dirty = 1;
                question_hover_key = key;
            } else if (button == BTN_RIGHT || row < 0 || key == KEY_ESC) {
                if (again.shown && active)
                    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" });
                else chooser_key(KEY_ESC);
                return;
            } else if (item >= 0) key = KEY_ENTER;
        }
        if (choices.count && (event == OVERLAY_WHEEL || item >= 0)) {
            item = base_clamp(item, 0, choices.count - 1);
            if (item != choices.selected) { choices.selected = item; question_dirty = 1; }
        }
        if (event == OVERLAY_TAP && key) chooser_key(key);
    } else if (event == OVERLAY_MOTION && o == &quick_ovl) quick_input(CC_HOVER, x, y);
    else if (o == &notes_center_ovl && event == OVERLAY_WHEEL) notes_wheel(y);
    else if ((o == &notes_ovl || o == &notes_center_ovl) && (event == OVERLAY_TAP || event == OVERLAY_MOTION))
        notes_pointer(o, event, x, y, button);
}

static void surface_tap(struct wl_surface *s, double x, double y, uint32_t button, uint32_t state, int touch)
{
    struct overlay *o = overlay_by_surface(s);
    struct bar *b = NULL;
    if (s && !o) for (b = bars; b && b->l.surf != s && b->catcher.surf != s; b = b->next) {}
    int outside = b && b->catcher.surf == s;
    int down = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (!touch && o == &osk_ovl && button == BTN_LEFT) {
        osk_input_step(down ? OSK_DOWN : OSK_UP, 0, 0, x, y);
    } else if (question.l.surf) {
        if (!touch) middle_pressed_win = NULL;
        if (down && (button == BTN_LEFT || button == BTN_RIGHT))
            overlay_input_step(o == &question ? o : NULL, OVERLAY_TAP, x, y, button);
    } else if (o == &quick_ovl) {
        if (touch || (button == BTN_LEFT && !down)) quick_release(x, y);
        else if (button == BTN_LEFT) quick_press(x, y, 0);
        else if (button == BTN_RIGHT && down) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_QUICK });
    } else if (down && (outside || o == &launcher_ovl || o == &notes_ovl || o == &notes_center_ovl)) {
        if (outside) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS });
        else overlay_input_step(o, OVERLAY_TAP, x, y, button);
    } else if (button == BTN_LEFT && o == &desktop_wait) {
        uint64_t pressed = desktop_wait_pressed;
        desktop_wait_pressed = 0;
        if (x < desktop_wait_x || x >= desktop_wait_x + desktop_wait_w ||
            y < desktop_wait_y || y >= desktop_wait_y + desktop_wait_h) return;
        int close_requested = touch || (!down && pressed == desktop_wait_generation);
        if (desktop_wait_input(close_requested) && down && !touch) desktop_wait_pressed = desktop_wait_generation;
    } else if (!touch || b) bar_click(b, x, y, button, state);
}

static void socket_request(int tray_request)
{
    char request[4300], with[OPEN_NAME] = "", why[512];
    size_t size = tray_request ? 96 : sizeof request;
    int fd = tray_request ? bar_fd : open_fd, timeout_ms = tray_request ? 100 : 500;
    int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client < 0) return;
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    const struct base_packet_spec spec = { .min_bytes = tray_request ? 6 : 1, .max_bytes = size - 1,
        .deadline = &deadline, .flags = BP_STRICT_CMSG };
    const struct iovec iov = { request, size - 1 };
    ssize_t n = base_packet_recvv(client, &iov, 1, NULL, &spec, NULL);
    if (n < 0) {
        close(client);
        return;
    }
    request[n] = '\0';
    if (tray_request) {
        char ids[1][OPEN_WINDOW_ID];
        const char *name = request + 5;
        if (strncmp(request, "show ", 5) != 0 || !opens_type(name, NULL)) {
            answer(client, "error no container %s", name);
        } else if (tray_activate(name) == 0) {
            answer(client, "ok from the tray of %s", name);
        } else if (open_vm(name)) {
            answer(client, "error no window of %s is open", name);
        } else if (open_window_ids(name, ids, 1) == 0) {
            answer(client, "error %s has no .desktop file to match its windows", name);
        } else {
            modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1,
                .name = name, .why = N_("Nothing of it is in the tray to show one."), .replace = 1 });
            answer(client, "ok asking whether to start %s again", name);
        }
        return;
    }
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
    if (kind == BASE_PEER_HOST) base_copy_z(choose.from, sizeof choose.from, "host");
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
    if (!open_credentials(client, 1)) return;
    int shared = !choose.from_isolated || choose.target[0] != '/' || open_shared(choose.target, why, sizeof why);
    int typed = shared ? open_type(choose.target, choose.type, sizeof choose.type) : -1;
    open_credentials(client, 0);
    if (!shared) { answer(client, "error %s", why); return; }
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
        seat_open(SEAT_WINDOW, "files", choose.target);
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
        modal_step(MODAL_SHOW, (struct modal_payload){ .kind = MODAL_CHOOSER, .client = client,
            .choice = &choice, .prefer = prefer });
    }
    base_open_choice_clear(&choice);
}

struct hit_center { int x, y; };

/* Choose the nearest control in the requested direction, favoring its row
 * or column. Invalid centers (e.g. a drag-only slider) are not focus targets. */
static int popup_focus(const struct hit_center *hits, int n, int current, int code)
{
    if (code == KEY_ENTER || code == KEY_KPENTER)
        return current >= 0 && current < n ? current : -1;
    int horiz = code == KEY_LEFT || code == KEY_RIGHT;
    if (!horiz && code != KEY_UP && code != KEY_DOWN) return -1;
    int best = -1;
    long long best_score = 0;
    for (int i = 0; i < n; i++) {
        if (hits[i].x < 0) continue;
        if (current < 0 || current >= n || hits[current].x < 0) return i;
        long long dx = hits[i].x - hits[current].x, dy = hits[i].y - hits[current].y;
        long long along = horiz ? dx : dy, across = horiz ? dy : dx;
        if (code == KEY_LEFT || code == KEY_UP) along = -along;
        if (along <= 0) continue;
        long long score = along * along + 4 * across * across;
        if (best < 0 || score < best_score) best = i, best_score = score;
    }
    return best;
}

static void popup_key(int code)
{
    if (code == KEY_ESC) {
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS });
        return;
    }
    int enter = code == KEY_ENTER || code == KEY_KPENTER;
    int page = code == KEY_PAGEUP || code == KEY_PAGEDOWN;
    if (!enter && !page && code != KEY_UP && code != KEY_DOWN && code != KEY_LEFT && code != KEY_RIGHT) return;
    struct hit_center hits[NOTE_HITS_MAX > CC_HITS_MAX ? NOTE_HITS_MAX : CC_HITS_MAX];
    if (quick_shown && bar_cc.drag_kind == CC_HIT_NONE) {
        for (int i = 0; i < bar_cc.nhits; i++) {
            const struct cc_hit *h = &bar_cc.hits[i];
            hits[i] = (struct hit_center){ (h->x0 + h->x1) / 2, (h->y0 + h->y1) / 2 };
            if (h->kind == CC_HIT_VOL_SLIDER || h->kind == CC_HIT_BRI_SLIDER) hits[i].x = -1;
        }
        int i = popup_focus(hits, bar_cc.nhits, bar_cc.hover_idx, code);
        if (i < 0 || hits[i].x < 0) return;
        int changed = enter ? cc_press(&bar_cc, hits[i].x, hits[i].y) : cc_hover(&bar_cc, hits[i].x, hits[i].y);
        if (changed && quick_shown) quick_dirty = 1;
    } else if (notes_center_shown) {
        for (int i = 0; i < center_hits.count; i++) {
            const struct note_hit *h = &center_hits.items[i];
            hits[i] = (struct hit_center){ (h->x0 + h->x1) / 2, (h->y0 + h->y1) / 2 };
        }
        int i = popup_focus(hits, center_hits.count, center_hits.hover, code);
        if (i >= 0) {
            if (enter) notes_activate(&center_hits, i, 1, BTN_LEFT);
            else if (i != center_hits.hover) { center_hits.hover = i; notes_center_dirty = 1; }
        } else if (page || code == KEY_UP || code == KEY_DOWN) {
            int step = notes_center_ovl.ch > 0 ? notes_center_ovl.ch * 3 : 48;
            if (page) step *= 4;
            int next = notes_center_scroll + (code == KEY_UP || code == KEY_PAGEUP ? -step : step);
            if (next < 0) next = 0;
            if (next != notes_center_scroll) {
                notes_center_scroll = next;
                center_hits.hover = -1;
                notes_center_dirty = 1;
            }
        }
    }
}

static int bar_nav_overlay(void)
{
    return question_active() || launcher_shown || quick_shown || notes_center_shown || osk.vis == OSK_FULL;
}

static void bar_gamepad_key(int key, int repeat)
{
    if (!key || !active) return;
    if (key == K_ACT_HOME) {
        set_grab(0);
        kill(getppid(), SIGUSR1);
        return;
    }
    if (key == K_ACT_OSK) {
        if (!question_active() && osk_policy != OSK_POLICY_OFF) {
            if (osk.vis == OSK_HIDDEN) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS });
            report_activity(1);
            osk_toggle_focus(1);
        }
        return;
    }
    if (key == K_ACT_CC) {
        report_activity(1);
        modal_step(quick_shown ? MODAL_CLOSE : MODAL_SHOW, (struct modal_payload){ .kind = MODAL_QUICK });
        return;
    }
    /* No input is sent to desktop clients except an intentionally chosen
     * on-screen key, via the same callback as touch. */
    int question = question_active();
    if (!question && !quick_shown && !launcher_shown && !notes_center_shown &&
        osk.vis == OSK_FULL && osk_nav(&osk, key, osk_emit_cb, NULL)) {
        report_activity(1);
        if (osk.vis != OSK_HIDDEN) render_osk();
        return;
    }
    int code;
    switch (key) {
    case K_UP: code = KEY_UP; break;
    case K_DOWN: code = KEY_DOWN; break;
    case K_LEFT: code = KEY_LEFT; break;
    case K_RIGHT: code = KEY_RIGHT; break;
    case K_PGUP: code = KEY_PAGEUP; break;
    case K_PGDN: code = KEY_PAGEDOWN; break;
    case '\n': code = KEY_ENTER; break;
    case 27: code = KEY_ESC; break;
    default: return;
    }
    if (question) { report_activity(1); chooser_key(code); }
    else if (launcher_shown) { report_activity(1); launcher_key(code, XKB_KEY_NoSymbol, repeat ? 2 : 1); }
    else if (quick_shown || notes_center_shown) { report_activity(1); popup_key(code); }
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
    if (device >= 0 && kbd_gp[device].active) {
        struct gamepad_state *gp = &kbd_gp[device];
        while (read(fd, &ev, sizeof ev) == sizeof ev) {
            if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                kbd_dropping[device] = 1;
                gamepad_reset(gp);
            } else if (kbd_dropping[device]) {
                if (ev.type == EV_SYN && ev.code == SYN_REPORT) kbd_dropping[device] = 0;
            } else if (active && gamepad_enabled()) {
                bar_gamepad_key(gamepad_event(gp, &ev, base_monotonic_ms()), 0);
                if (!bar_nav_overlay()) gamepad_reset(gp);
            }
        }
        return;
    }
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
                layouts_take_locks(0, dl);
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
        int role = ev.code < 256 ? layouts[dl].role[ev.code] : 0, is_mod = (role & ~KEYS_NUM) != 0 || caps_key;
        update_xkb_modifiers();
        if ((caps_key || (role & KEYS_CAPS)) && ev.value != 2) {
            /* Rime as its front ends tell it: the key with the lock before
             * it, then the lock after; it ends what is being composed. */
            ime_set_caps(caps_after);
            if (grabbed) render_bot_bar();
        }

        /* The modifiers, to the seat's layout; another layout gets them
         * with its next key. While composing in Chinese mode, suppress new
         * depressed modifiers (e.g. Ctrl for Ctrl+1..0 selection) so the
         * focused client does not see them; any forwarded combo sends live
         * modifiers through use_layout() right before its key. */
        int mod_suppress = ev.value != 0 && ime_mode() == IME_MODE_CN && ime_overlay_active() &&
                           !(caps_key || (role & KEYS_CAPS));
        int defer_mod = (role & (KEYS_ALT | KEYS_META)) != 0;
        if (grabbed && is_mod && layouts[active_layout].vkbd && !mod_suppress) {
            use_layout(active_layout);
            wl_display_flush(display);
        }

        if (ev.value == 0) {
            if (keys_down == 0) again.wait_release = 0;
            if (grabbed) {
                if (ime_dispatch(0, caps_key ? XKB_KEY_Caps_Lock : sym_before, mask_before | (1u << 30), 0) < 0)
                    continue;
            }
            int fl = kbd_forwarded[device][ev.code] - 1;
            kbd_forwarded[device][ev.code] = 0;
            if (forward_key(fl, (uint32_t)base_monotonic_ms(), ev.code, 0)) wl_display_flush(display);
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
                report_activity(0);
                bar_cc_action(CC_ACT_TABLET_TOGGLE, NULL);
            }
            continue;
        }
        if (question_active()) {
            if (!is_mod && ev.value == 1 && !was_down &&
                (again.shown || choose.client >= 0)) {
                report_activity(0);
                chooser_key(ev.code);
            }
            continue;
        }

        /* The launcher: Alt+F1 opens or closes it (unless rc.conf binds
         * that); while it is up, every key but rc.conf's is its own. */
        if (!act && ev.code == KEY_F1 && alt && !ctrl && !shift && !meta) {
            if (ev.value == 1) {
                report_activity(0);
                launcher_toggle(NULL);
            }
            continue;
        }
        if (launcher_shown && !act) {
            if (!is_mod) {
                if (ev.value == 1) report_activity(0);
                launcher_key(ev.code, sym_before, ev.value);
            }
            continue;
        }
        if ((quick_shown || notes_center_shown) && !act) {
            if (!is_mod && ev.value == 1) {
                report_activity(0);
                popup_key(ev.code);
            }
            continue;
        }
        int mods = (ctrl ? KEYS_CTRL : 0) | (alt ? KEYS_ALT : 0) | (shift ? KEYS_SHIFT : 0) |
                   (meta ? KEYS_META : 0) | (altgr ? KEYS_ALTGR : 0);
        if (!act && desktop_wait_generation && ctrl) {
            int c = keys_device_char(fd, ev.code, shift);
            int key = keys_sym_to_key((uint32_t)c, ev.code, mods);
            if (key_action(key, mods) == ACT_QUIT && desktop_wait_input(ev.value == 1 && !was_down)) {
                if (ev.value == 1 && !was_down) { report_activity(0); desktop_wait_pressed = 0; }
                continue;
            }
        }
        if (act == K_CTRL_SPACE || act == K_ACT_IME_CN || act == K_ACT_IME_RAW || act == K_ACT_IME_WIDTH) {
            const char *msg;
            int epoch = input_epoch;
            if (ev.value == 1) report_activity(0);
            if (ev.value == 1 && ime_action(act, &msg)) {
                /* English mode's word is committed when the mode changes:
                 * typed now, while the keyboard is still the bar's. */
                if (!drain_ime_commit(epoch)) continue;
                set_grab(GRAB_FROM_POLICY);
                if (msg) notice(msg);
            }
            continue;
        }
        if (act == K_VOL_UP || act == K_VOL_DOWN || act == K_VOL_MUTE || act == K_MIC_MUTE ||
            act == K_BRI_UP || act == K_BRI_DOWN) {
            if (ev.value == 1) report_activity(0);
            bar_adjust(act, ev.value == 2);
            continue;
        }
        if (!grabbed) continue;
        if (is_mod || (role & KEYS_NUM)) {
            if (ev.value == 1) report_activity(0);
            if (ime_dispatch(0, caps_key ? XKB_KEY_Caps_Lock : sym_before, mask_before, 0) < 0) continue;
            /* Forward non-lock modifier presses (Shift, Ctrl, AltGr) as real
             * virtual-keyboard key events too: raw-scancode clients like
             * QEMU/VMs ignore wl_keyboard.modifiers and rely on key press/release.
             * Alt and Meta/Super are deferred until a non-intercepted key press
             * is forwarded so bar shortcuts (Alt+F1, Super+Esc, Super+L, etc.)
             * never leak a bare Alt/Super tap to the focused client. */
            if (ev.value == 1 && is_mod && !defer_mod && !(caps_key || (role & KEYS_CAPS)) &&
                !mod_suppress && !kbd_forwarded[device][ev.code] && layout_vkbd(&layouts[dl])) {
                uint32_t t = (uint32_t)base_monotonic_ms();
                kbd_forwarded[device][ev.code] = (uint8_t)(dl + 1);
                forward_key(dl, t, ev.code, 1);
                wl_display_flush(display);
            }
            if (bot_ime_shown || osk.menu.preedit[0] || ime_overlay_active()) {
                render_bot_bar();
                if (display) wl_display_flush(display);
            }
            continue;
        }
        /* Chinese mode's width: key_ime_width_cn (Ctrl+. and Shift+Space, as in
         * Chinese input methods). */
        if (ime_mode() == IME_MODE_CN && width_key(dl, ev.code)) {
            if (ev.value == 1) report_activity(0);
            const char *msg = ev.value == 1 ? ime_toggle_width() : NULL;
            if (msg) notice(msg);
            continue;
        }

        /* A dead key and what follows it: composed here, as fcitx5 does
         * before Rime, and typed; while composing, and when the sequence
         * goes nowhere, the keys are dropped (libxkbcommon's cancel). In
         * direct input the keys pass on, and the application composes. */
        if (compose_st && ev.value == 1 && !ctrl && !alt && !meta && ime_mode() != IME_MODE_RAW &&
            xkb_compose_state_feed(compose_st, xkb_state_key_get_one_sym(layouts[dl].st, (xkb_keycode_t)ev.code + 8)) ==
                XKB_COMPOSE_FEED_ACCEPTED) {
            enum xkb_compose_status status = xkb_compose_state_get_status(compose_st);
            if (status == XKB_COMPOSE_COMPOSED) {
                char utf8[64];
                xkb_compose_state_get_utf8(compose_st, utf8, sizeof utf8);
                if (utf8[0]) vkbd_type_utf8(utf8);
                wl_display_flush(display);
            }
            if (status != XKB_COMPOSE_NOTHING) {
                if (status != XKB_COMPOSE_COMPOSED) report_activity(0);
                if (status != XKB_COMPOSE_COMPOSING) xkb_compose_state_reset(compose_st);
                continue;
            }
        }

        int candidate = 0;
        if (!alt && !meta && !altgr) {
            if (ctrl) {
                int k = keys_sym_to_key(sym_before, ev.code, mods);
                if (k >= K_CTRL_0 && k <= K_CTRL_0 + 9) candidate = k;
            } else {
                int c = keys_device_char(fd, ev.code, shift);
                if (c >= '0' && c <= '9') candidate = c;
            }
        }
        int taken = ime_dispatch(candidate, sym_before, mask_before, 0);
        if (taken < 0) continue;
        if (taken) {
            if (ev.value == 1) report_activity(0);
            render_bot_bar();
            if (display) wl_display_flush(display);
        } else if (ev.code <= KEY_MAX && layout_vkbd(&layouts[dl])) {
            /* Through the keyboard's layout's virtual keyboard; released
             * and repeated through the one it was pressed on. */
            uint32_t t = (uint32_t)base_monotonic_ms();
            if (ev.value == 1 && !kbd_forwarded[device][ev.code]) {
                /* Flush any held, deferred non-lock modifiers (e.g. Alt, Meta,
                 * or a modifier suppressed during IME composition) right before
                 * the real combo key reaches the virtual keyboard. */
                for (int d = 0; d < nkbds; d++) {
                    int mdl = kbd_layout[d];
                    if (mdl < 0 || mdl >= nlayouts || !layout_vkbd(&layouts[mdl])) continue;
                    for (int c = 1; c < 256; c++) {
                        if (!kbd_down[d][c] || kbd_forwarded[d][c] || kbd_caps[d][c]) continue;
                        int mrole = layouts[mdl].role[c];
                        if (!(mrole & (KEYS_SHIFT | KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR))) continue;
                        kbd_forwarded[d][c] = (uint8_t)(mdl + 1);
                        forward_key(mdl, t, (uint32_t)c, 1);
                    }
                }
                kbd_forwarded[device][ev.code] = (uint8_t)(dl + 1);
                forward_key(dl, t, ev.code, 1);
            } else if (ev.value == 2 && kbd_forwarded[device][ev.code]) {
                struct zwp_virtual_keyboard_v1 *k = use_layout(kbd_forwarded[device][ev.code] - 1);
                vkbd_key(k, t, ev.code, VKBD_REPEAT);
            }
            if (bot_ime_shown || osk.menu.preedit[0] || ime_overlay_active()) render_bot_bar();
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
    int bound = 0;
    for (size_t i = 0; !bound && i < sizeof globals / sizeof *globals; i++) {
        /* SHM frames use wl_surface.damage_buffer, which needs version 4. */
        if (globals[i].type == &wl_compositor_interface && ver < 4) continue;
        bound = wl_bind_once(reg, name, iface, ver, globals[i].type, globals[i].max, globals[i].slot, NULL, NULL);
    }
    if (!bound) {
        int had_seat = layer_globals.seat != NULL;
        bound = wl_bind_once(reg, name, iface, ver, &wl_seat_interface, 1, &layer_globals.seat, NULL, NULL);
        if (bound && !had_seat && layer_globals.seat) wl_seat_devices_attach(&seat_dev, layer_globals.seat);
    }
    if (bound) {
        if (!im && im_mgr && layer_globals.seat &&
            (!strcmp(iface, zwp_input_method_manager_v2_interface.name) || !strcmp(iface, wl_seat_interface.name))) {
            im = zwp_input_method_manager_v2_get_input_method(im_mgr, layer_globals.seat);
            if (im && wl_proxy_add_dispatcher((struct wl_proxy *)im, im_event, &globals, NULL) < 0) {
                say("locachy-bar: cannot watch input-method focus events");
                zwp_input_method_v2_destroy(im);
                im = NULL;
            }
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
    struct bar **p = bar_for_output(NULL, &name), *b = *p;
    if (!b) return;
    say("locachy-bar: screen %u went away", name);
    reset_keyboard_state();
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS }); /* the screens it was opened over changed */
    layer_destroy(&b->catcher);
    *p = b->next;
    for (size_t i = 0; i < sizeof overlays / sizeof *overlays; i++) {
        struct overlay *o = overlays[i];
        if (o->pin == b->output) o->pin = NULL;
        if (o->output == b->output) overlay_destroy(o);
    }
    wl_toplevel_drop_output(win_list.first, b->output);
    for (struct window *w = FIRST_WIN; w; w = (struct window *)w->tl.next) {
        if (w->last == b->output) w->last = NULL;
    }
    destroy_bar_surface(b);
    wl_output_unwatch(&b->l.watch);
    free(b);
    bars_dirty = 1;
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

/* What the user may still answer or read: bar_exec waits for it to go. */
static int exec_idle(void)
{
    return !question_active() && !launcher_shown && !quick_shown && !notes_center_shown &&
           !notes_stats(NULL, NULL) && !ime_bar.l.surf;
}

/* The changed executable, settled, and nothing on the screen to answer. A
 * file changed back (or gone) is no longer wanted. */
static int exec_ready(void)
{
    struct stat st;
    exec_wanted = exe_known && stat(exe_path, &st) == 0 && S_ISREG(st.st_mode) && access(exe_path, X_OK) == 0 &&
        (st.st_dev != exe_stat.st_dev || st.st_ino != exe_stat.st_ino ||
         st.st_mtim.tv_sec != exe_stat.st_mtim.tv_sec || st.st_mtim.tv_nsec != exe_stat.st_mtim.tv_nsec);
    return exec_wanted && time(NULL) >= st.st_mtime + EXE_SETTLE && exec_idle();
}

/* The new executable in this one's place (see exe_record). Returns only if
 * it cannot be run; this image then goes on as it was. */
static void bar_exec(void)
{
    exec_wanted = 0;
    sigset_t previous;
    sigprocmask(SIG_BLOCK, &seat_signals, &previous); /* their default would end the new image */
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
        fcntl(kbds[i], F_SETFD, 0);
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
        fcntl(passed[i].fd, F_SETFD, 0);
        snprintf(number, sizeof number, "%d", passed[i].fd);
        setenv(passed[i].name, number, 1);
    }
    if (!active) setenv("LOCACHY_BAR_RELEASED", "1", 1);
    execv(exe_path, bar_argv);
    int error = errno;
    for (int i = 0; i < nkbds; i++) fcntl(kbds[i], F_SETFD, FD_CLOEXEC);
    for (size_t i = 0; i < sizeof passed / sizeof passed[0]; i++) {
        if (passed[i].fd >= 0) fcntl(passed[i].fd, F_SETFD, FD_CLOEXEC);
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

/* Earliest tick, or -1 if none. Only the active desktop needs a clock tick. */
static int wait_ms(void)
{
    int osk_waiting_cfg = osk_ovl.l.surf && !osk_ovl.l.configured;
    if (bars_dirty || launcher_dirty || question_dirty || quick_dirty || notes_center_dirty ||
        (osk_inited && osk.dirty && !osk_waiting_cfg))
        return 0;
    double now = uptime(), next = -1;
    if (toast_active) min_due(&next, toast_expire);
    double tray = tray_due();
    if (tray >= 0) min_due(&next, tray);
    if (!host_notes.conn && !host_notes.connecting) min_due(&next, host_notes.retry_at);
    if (again.watch[0]) min_due(&next, again.watch_until);
    if (again.pending || again.shown) {
        min_due(&next, again.until);
        if (again.pending && !again.shown && active && choose.client < 0) min_due(&next, now);
    }
    if (exec_wanted && exec_idle()) min_due(&next, now + 1.0); /* the new executable settling */
    for (int i = 0; active && !notes_center_shown && i < nnotes; i++) {
        if (notes[i].popup && notes[i].time > 0 && notes[i].shown_at > 0)
            min_due(&next, notes[i].shown_at + notes[i].time / 1000.0);
    }
    for (struct bar *b = bars; b; b = b->next) {
        if (!b->l.surf) min_due(&next, b->since + 1.0);
        else if (b->l.configured && !b->shown && b->retries < 3) min_due(&next, b->since + 3.0);
    }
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
    if (active && bar_nav_overlay() && gamepad_enabled()) {
        for (int i = 0; i < nkbds; i++) {
            int gp_ms = gamepad_next_ms(&kbd_gp[i], mono_ms);
            if (gp_ms >= 0 && (ms < 0 || gp_ms < ms)) ms = gp_ms;
        }
    }
    if (active) {
        /* Align to 5-second wall-clock boundaries (also exact minute boundaries):
         * avoids 1 Hz wakeups and lets Intel eDP PSR stay engaged when status
         * fields and the HH:MM clock are unchanged. */
        int step;
        base_wall_period(5, &step);
        if (ms < 0 || step < ms) ms = step;
    }
    return ms;
}

int main(int argc, char **argv)
{
    (void)argc;
    exe_record(argv);
    display = wl_display_connect_wait(100, 50);
    if (!display) return 1;

    win_list.ops = &win_ops;
    seat_dev.pointer_listener = &pointer_listener;
    seat_dev.on_pointer_made = relative_made;
    seat_dev.on_pointer_lost = relative_lost;
    seat_dev.touch_listener = &touch_listener;
    seat_dev.on_touch_lost = touch_device_lost;
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &reg_listener, NULL);
    wl_display_roundtrip(display);
    if (!layer_globals.compositor || !layer_globals.shm || !layer_globals.layer_shell) return 1;

    cursor.surface = wl_compositor_create_surface(layer_globals.compositor);
    init_xkb();
    if (!nlayouts) return 1;
    bar_inherit();
    register_keyboard_signals();
    ime_width_reload();
    ime_init(NULL, NULL);
    base_tablet_state(TABLET_STATE, &bar_tablet_capable, &bar_tablet_on);
    osk_config_reload();
    notes_config_reload();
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
    tray_scan();
    host_notes_tick();
    base_audio_set_persistent(1);

    int wl_fd = wl_display_get_fd(display);
    long long last_second = 0;

    for (;;) {
        keyboard_signals();
        if (active && desktop_wait_generation && !desktop_wait.l.surf) render_desktop_wait();
        if (exec_wanted && exec_ready()) bar_exec(); /* returns only if the new executable cannot be run */
        wl_display_flush(display);
        struct pollfd p[4 + MAX_KBDS + BASE_STATUS_POLL_MAX + 3];
        int nbase = 4 + nkbds, gtimeout = -1;
        p[0] = (struct pollfd){ .fd = wl_fd, .events = POLLIN };
        p[1] = (struct pollfd){ .fd = open_fd, .events = POLLIN }; /* -1: ignored */
        p[2] = (struct pollfd){ .fd = bar_fd, .events = POLLIN };
        p[3] = (struct pollfd){ .fd = keys_link, .events = POLLIN };
        for (int i = 0; i < nkbds; i++) p[4 + i] = (struct pollfd){ .fd = kbds[i], .events = POLLIN };
        /* GLib (tray D-Bus, NetworkManager, BlueZ, power uevents) and PipeWire share one poll. */
        int nstatus = base_status_poll_prepare(p + nbase, BASE_STATUS_POLL_MAX, &gtimeout);
        int tray_poll = nbase + nstatus, wake_poll = tray_poll + 1, chooser_poll = wake_poll + 1;
        p[tray_poll] = (struct pollfd){ .fd = tray_watch, .events = POLLIN }; /* -1, -2: ignored */
        p[wake_poll] = (struct pollfd){ .fd = wake_pipe[0], .events = POLLIN };
        p[chooser_poll] = (struct pollfd){ .fd = choose.client, .events = POLLERR | POLLHUP };
        int timeout = wait_ms();
        if (gtimeout >= 0 && (timeout < 0 || gtimeout < timeout)) timeout = gtimeout;
        int polled = poll(p, (nfds_t)(chooser_poll + 1), timeout), poll_errno = errno;
        char drain[4096];
        if (polled > 0 && tray_watch >= 0 && (p[tray_poll].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            short events = p[tray_poll].revents;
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
                for (struct bar *b = bars; b; b = b->next) bar_sync_height(b);
                if (osk_inited && osk_text_input(&osk, osk.text_active, osk_policy, bar_tablet_on))
                    osk_sync_surface();
                status_changed();
            }
            tray_changed = 1;
        }
        while (polled > 0 && (p[wake_poll].revents & POLLIN) && read(wake_pipe[0], drain, sizeof drain) > 0) {}
        if (base_status_poll_dispatch(p + nbase, nstatus, polled, active)) status_changed();
        if (polled < 0) { if (poll_errno == EINTR) continue; break; }
        if ((p[0].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(display) < 0) break;
        if (p[chooser_poll].fd >= 0 && p[chooser_poll].fd == choose.client &&
            (p[chooser_poll].revents & (POLLERR | POLLHUP | POLLNVAL)))
            modal_step(MODAL_PEER_GONE, (struct modal_payload){ .kind = MODAL_CHOOSER });
        if (p[1].revents & POLLIN) socket_request(0);
        if (p[2].revents & POLLIN) socket_request(1);
        int dead = 0, held = nkbds;
        for (int i = 0; i < held; i++) {
            if (p[4 + i].revents & (POLLHUP | POLLERR | POLLNVAL)) dead = 1;
            else if (p[4 + i].revents & POLLIN) handle_kbd_event(kbds[i]);
        }
        if (dead) drop_dead_keyboards();
        if (p[3].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) keyboards_message(); /* after queued keys */
        if (active && gamepad_enabled()) {
            long long now = base_monotonic_ms();
            for (int i = 0; i < nkbds && active; i++) {
                if (bar_nav_overlay()) bar_gamepad_key(gamepad_tick(&kbd_gp[i], now), 1);
                else gamepad_reset(&kbd_gp[i]);
            }
        }
        if (choose.client >= 0 && !active)
            modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER,
                .reply = "error the shared display left the screen" });
        launcher_tick();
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
         * on screen: the clock, memory, CPU), or at once on any event (network,
         * Bluetooth, power supply, volume); bar_signature() skips drawing and
         * surface commit when nothing visually changed. */
        long long tick = base_wall_period(5, NULL);
        if (bars_dirty || (active && tick != last_second)) {
            bars_dirty = 0;
            last_second = tick;
            if (launcher_shown) {
                launcher_refresh_states(0); /* without process 1's states: the cgroups since the last look */
                modal_step(MODAL_REPAINT, (struct modal_payload){ 0 });
            }
            render_bars();
            overlays_follow(0);
        }
    }

    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER, .reply = "error cancelled" });
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" });
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_POPUPS });
    base_audio_set_persistent(0);
    set_grab(0);
    if (im) zwp_input_method_v2_destroy(im);
    if (text_vkbd) zwp_virtual_keyboard_v1_destroy(text_vkbd);
    for (struct bar *b = bars; b; b = b->next) { destroy_bar_surface(b); wl_output_unwatch(&b->l.watch); }
    for (size_t i = 0; i < sizeof overlays / sizeof *overlays; i++) overlay_destroy(overlays[i]);
    keys_release();
    ime_done();
    if (open_fd >= 0) unlink(OPEN_SOCKET);
    if (bar_fd >= 0) unlink(BAR_SOCKET);
    return 0;
}
