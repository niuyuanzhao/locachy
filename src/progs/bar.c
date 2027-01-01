/* Shared desktop bar and input method, started by locachy-seat.
 * Each output has a status bar and hot corner. The launcher, control center,
 * notifications, chooser and Rime/OSK overlays follow the focused output
 * unless pinned. Apps publish tray items and notifications on private buses.
 * Keyboard input comes only from devices lent by process 1 through the seat;
 * in a view (another computer shows this desktop) an open dialog has its keys
 * from the compositor. */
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
#include <stdatomic.h>
#include <stddef.h>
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
#include "text-input-unstable-v3-client-protocol.h"
#include "base.h"
#include "file-io.h"
#include "internal.h"
#include "input-match.h"
#include "net-util.h"
#include "status.h"
#include "ime.h"
#include "archive-proto.h"
#include "control-center.h"
#include "exec.h"
#include "daemon-helpers.h"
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
#include "../pkgbuilds/labwc-locachy/locachy-vout.h"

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
struct bar_rect { int x0, y0, x1, y1; };
static int rect_contains(struct bar_rect r, double x, double y, int full_height)
{
    return x >= r.x0 && x < r.x1 && (full_height || (y >= r.y0 && y < r.y1));
}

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
    int last_hash_valid, last_first;
    struct bar_button {
        enum { BUTTON_WINDOW, BUTTON_TRAY, BUTTON_SCROLL, BUTTON_OVERVIEW } kind;
        union { struct window *win; char tray[OPEN_NAME]; int step; };
        int x0, x1, y0, y1;
    } buttons[MAX_BUTTONS];     /* the window list as drawn (buffer pixels) */
    struct panel_hit status[PANEL_HITS_MAX]; /* the status blocks and LOCachy as drawn (buffer pixels) */
    int nstatus;
    int two_row;                /* 1: last rendered as 2-row top bar (tablet mode or narrow screen) */
    int row1_px;                /* Row 1 height in buffer pixels */
    struct wl_layer_output catcher;       /* transparent: catches clicks outside a launcher or question */
    int first;                  /* the window list scrolled: its first entry shown */
    struct window *focus_seen;  /* the focused window when it was last drawn */
    double wheel;               /* scrolling not yet a whole entry */
    uint32_t corner_attempt, corner_triggered; /* this output's approach/cooldown, ms */
    int nbuttons;
    struct bar *next;
};
static struct bar *bars;
/* The seat is ours: its lent input devices are the bar's to read and grab, and
 * the desktop is on this computer's screens (SIGUSR1 takes, SIGUSR2 releases). */
static int active = 1;
static int wake_pipe[2] = { -1, -1 };
static sigset_t seat_signals;

/* The screen that another computer shows (a view), if there is one. labwc has
 * no wl_output for a screen that is off. */
static const struct bar *view_bar(void)
{
    const struct bar *b = bars;
    while (b && strncmp(b->l.watch.snapshot.name, LOCACHY_VOUT_PREFIX, LOCACHY_VOUT_PREFIX_LEN)) b = b->next;
    return b;
}

/* Somebody can see this desktop, here or in a view: only then the clock ticks,
 * dialogs open and the time of a notification runs. */
static int desktop_seen(void) { return active || view_bar(); }

/* The overlays: the input method's bar at the bottom (with the notices of
 * mode and volume), the questions in the middle (which program opens a file,
 * whether to start one again), the notifications at the top right, the quick
 * control popover, the on-screen keyboard, and the graphical session's waiting
 * panel behind app windows. They use the bars' scaled bold font and follow the
 * focused window's screen unless pinned. */
struct overlay {
    const char *ns;             /* the layer surface's namespace */
    void (*render)(struct overlay *);       /* draws it anew: configured, the scale changed */
    uint32_t anchor;            /* the edges it is at; none: in the middle */
    int margin;                 /* from them, logical pixels */
    int passive;                /* display only: no pointer input */
    int below_windows;          /* use the bottom layer instead of the overlay layer */
    struct wl_layer_output l;
    struct wl_output *output;   /* the screen asked for; NULL: labwc's choice */
    struct wl_output *pin;      /* the screen it stays on; NULL: the focused window's */
    uint32_t scale120;
    int dirty;
    double wheel;               /* scrolling not yet a whole item */
    int mapped;                 /* at least one buffer committed after configure */
    struct wl_shm_buf bufs[2];  /* persistent double-buffered SHM slots */
    struct wl_shm_frame frame;  /* while it is drawn: the frame, bw x bh, and font */
    int bw, bh, cw, ch;
    const struct panel_font *font;
};
/* Only the dirty flag is shared across the per-output top bars. */
static struct { int dirty; } bar_draw;
static struct overlay ime_bar, question, notes_ovl, notes_center_ovl, launcher_ovl, desktop_wait, osk_ovl, quick_ovl;
static int bar_tablet_on;
enum modal_kind { MODAL_NONE, MODAL_LAUNCHER, MODAL_QUICK, MODAL_NOTES, MODAL_CHOOSER, MODAL_WARNING };
static enum modal_kind visible_modal;
static uint32_t bar_height(uint32_t s120, int rows);
static int bar_rows(const struct bar *b);
static void bar_sync_height(struct bar *b);
static struct cc_state bar_cc;
static int bar_cc_inited;
static void status_changed(void);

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

static struct window *latest_container_window(const char *name)
{
    struct window *best = NULL;
    for (struct window *w = FIRST_WIN; w; w = (struct window *)w->tl.next)
        if ((!best || w->focused_at > best->focused_at) &&
            !strcmp(wl_toplevel_container(&w->tl), name)) best = w;
    return best;
}

/* Preserve the last output of a minimized window; only repaint when a batch is done. */
static void bar_win_output_enter(struct wl_toplevel *t, struct wl_output *o) { ((struct window *)t)->last = o; }
static void bar_win_done(struct wl_toplevel *t) { (void)t; bar_draw.dirty = 1; }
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
    bar_draw.dirty = 1;
}

static const struct wl_toplevel_ops win_ops = {
    .elem_size = sizeof(struct window), .resolve_owner = 1,
    .on_output_enter = bar_win_output_enter, .on_state = bar_win_state,
    .on_done = bar_win_done, .on_closed = forget_buttons,
};

/* A watcher per container bus. A tray item with no matching window supplies
 * a taskbar entry; activation asks the item to present its own window. */
#ifndef TRAY_DIR
#define TRAY_DIR "/run/locachy/apps"
#endif
#define NOTES_NAME "org.freedesktop.Notifications"
#define NOTES_PATH "/org/freedesktop/Notifications"
#define WATCHER "org.kde.StatusNotifierWatcher"
#define ITEM_IFACE "org.kde.StatusNotifierItem"
#define MAX_TRAY_ITEMS_PER_APP 32
#define NOTE_RATE_BURST 12
#define NOTE_RATE_WINDOW_S 5.0
#define NOTE_MAX_PER_CONTAINER 16

static void log_sanitize(char *out, size_t size, const char *src)
{
    if (!size) return;
    size_t i = 0;
    for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && i + 1 < size; p++)
        out[i++] = (*p < 0x20 || *p == 0x7f) ? '?' : (char)*p;
    out[i] = '\0';
}

struct tray_item {
    char bus[128], path[256], title[128];
    int attention;
    guint watch, signals;
    struct tray_item *next;
};

enum bus_export { EXPORT_NOTES, EXPORT_WATCHER, BUS_EXPORT_COUNT };
struct tray {
    char name[OPEN_NAME];
    int seen, frozen;
    double retry_at;
    uint64_t generation; /* active connection attempt or connection */
    GDBusConnection *conn;
    struct { guint own, object; } exports[BUS_EXPORT_COUNT];
    int notified;                  /* marked: a notification since its window had the focus */
    double note_window_start;
    int note_window_count;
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

enum modal_event { MODAL_SHOW, MODAL_TOGGLE, MODAL_CLOSE, MODAL_CLOSE_POPUPS, MODAL_PEER_GONE,
                   MODAL_REPAINT, MODAL_QUEUE_WARNING, MODAL_EXPAND_CHOOSER, MODAL_TICK };
struct modal_payload {
    enum modal_kind kind;
    struct bar *bar;
    struct base_open_choice *choice; /* moved to the chooser on success */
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
    int pending, own_tor, client, wait_release;
    double until;               /* shown by then, or dropped */
} again = { .client = -1 };
static void notes_pointer(struct overlay *o, int event, double x, double y, uint32_t button);
static int notes_stats(int *unread, int *critical, int host_only);
static int notes_dnd;
static int question_hover_key;

/* A named tray or the bus that owns an event (including host notifications). */
static struct tray *tray_find(const char *name, GDBusConnection *conn)
{
    if (!name && !conn) return NULL;
    if (conn && host_notes.conn == conn) return &host_notes;
    for (struct tray *t = trays; t; t = t->next)
        if (name ? !strcmp(t->name, name) : t->conn == conn) return t;
    return NULL;
}

/* Callbacks find an item by its names, not a pointer: it may be gone. */
struct item_key {
    char name[OPEN_NAME], bus[128], path[256];
};

/* For insertion, report the tail and number visited when no item matches. */
static struct tray_item **item_find(struct tray *t, const struct item_key *k, int *count)
{
    if (!t || !k || strcmp(t->name, k->name)) return NULL;
    struct tray_item **p = &t->items;
    for (; *p; p = &(*p)->next) {
        if (!strcmp((*p)->bus, k->bus) && !strcmp((*p)->path, k->path)) break;
        if (count) (*count)++;
    }
    return p;
}

/* The watcher's published identity is the bus name followed by the object path. */
static GVariant *item_id(const struct tray_item *it) { return g_variant_new_printf("%s%s", it->bus, it->path); }

static void item_props(GObject *src, GAsyncResult *res, gpointer data)
{
    struct item_key *k = data;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    struct tray *t = tray_find(NULL, G_DBUS_CONNECTION(src));
    struct tray_item **item = item_find(t, k, NULL);
    struct tray_item *it = item ? *item : NULL;
    if (v && it) {
        GVariant *all = g_variant_get_child_value(v, 0);
        const char *s;
        if ((g_variant_lookup(all, "Title", "&s", &s) && s[0]) || g_variant_lookup(all, "Id", "&s", &s))
            base_copy_z(it->title, sizeof it->title, s);
        if (g_variant_lookup(all, "Status", "&s", &s))
            it->attention = strcmp(s, "NeedsAttention") == 0;
        g_variant_unref(all);
        bar_draw.dirty = 1;
    }
    if (v) g_variant_unref(v);
    g_free(k);
}

/* Fetch on registration and on any status notifier signal. */
static void item_update(GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                        const gchar *signal, GVariant *params, gpointer data)
{
    (void)sender; (void)path; (void)iface; (void)signal; (void)params;
    const struct item_key *k = data;
    struct tray_item **item = item_find(tray_find(NULL, conn), k, NULL);
    if (item && *item)
        g_dbus_connection_call(conn, k->bus, k->path, "org.freedesktop.DBus.Properties", "GetAll",
                               g_variant_new("(s)", ITEM_IFACE), G_VARIANT_TYPE("(a{sv})"),
                               G_DBUS_CALL_FLAGS_NONE, 2000, NULL, item_props, g_memdup2(k, sizeof *k));
}

static void item_gone(GDBusConnection *conn, const gchar *bus, gpointer data)
{
    struct tray *t = bus ? tray_find(NULL, conn) : data;
    if (!t) return;
    struct tray_item **p = bus ? item_find(t, data, NULL) : &t->items;
    if (bus && (!p || !*p)) return;
    do {
        struct tray_item *it = *p;
        if (!it) break;
        *p = it->next;
        if (bus) {
            say("locachy-bar: %s: a tray item went away", t->name);
            g_dbus_connection_emit_signal(conn, NULL, "/StatusNotifierWatcher", WATCHER, "StatusNotifierItemUnregistered",
                                          g_variant_new("(@s)", item_id(it)), NULL);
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
    struct tray *t = tray_find(NULL, conn);
    if (t && strcmp(method, "RegisterStatusNotifierItem") == 0) {
        const char *service;
        struct item_key k = { 0 };
        g_variant_get(params, "(&s)", &service);
        const char *bus = service[0] == '/' ? sender : service;
        const char *obj = service[0] == '/' ? service : "/StatusNotifierItem";
        if (!bus || !bus[0] || strlen(bus) >= sizeof k.bus || !g_dbus_is_name(bus) ||
            !obj || !obj[0] || strlen(obj) >= sizeof k.path || !g_variant_is_object_path(obj)) {
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                                                  "invalid status notifier service or object path");
            return;
        }
        memcpy(k.name, t->name, sizeof k.name);
        /* A bus name (its item at /StatusNotifierItem), or a path on the caller's. */
        base_copy_z(k.bus, sizeof k.bus, bus);
        base_copy_z(k.path, sizeof k.path, obj);
        int count = 0;
        struct tray_item **entry = item_find(t, &k, &count);
        if (!*entry && count >= MAX_TRAY_ITEMS_PER_APP) {
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_LIMITS_EXCEEDED,
                                                  "too many tray items registered");
            return;
        }
        struct tray_item *it = *entry;
        if (!it && (it = calloc(1, sizeof *it)) != NULL) {
            memcpy(it->bus, k.bus, sizeof it->bus);
            memcpy(it->path, k.path, sizeof it->path);
            base_copy_z(it->title, sizeof it->title, t->name);
            *entry = it;
            it->watch = g_bus_watch_name_on_connection(conn, it->bus, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                       NULL, item_gone, g_memdup2(&k, sizeof k), g_free);
            it->signals = g_dbus_connection_signal_subscribe(conn, it->bus, ITEM_IFACE, NULL, it->path, NULL,
                                                             G_DBUS_SIGNAL_FLAGS_NONE, item_update,
                                                             g_memdup2(&k, sizeof k), g_free);
            item_update(conn, NULL, NULL, NULL, NULL, NULL, &k);
            g_dbus_connection_emit_signal(conn, NULL, "/StatusNotifierWatcher", WATCHER, "StatusNotifierItemRegistered",
                                          g_variant_new("(@s)", item_id(it)), NULL);
            /* GDBus validated the bus name and object path above. */
            say("locachy-bar: %s: tray item %s%s", t->name, it->bus, it->path);
            forget_buttons(NULL);
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (strcmp(method, "RegisterStatusNotifierHost") == 0) g_dbus_method_invocation_return_value(inv, NULL);
    else g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "no method %s", method);
}

static GVariant *watcher_get(GDBusConnection *conn, const gchar *sender, const gchar *path,
                             const gchar *iface, const gchar *prop, GError **error, gpointer data)
{
    (void)sender; (void)path; (void)iface; (void)data;
    struct tray *t = tray_find(NULL, conn);
    if (strcmp(prop, "RegisteredStatusNotifierItems") == 0) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (struct tray_item *it = t ? t->items : NULL; it; it = it->next)
            g_variant_builder_add_value(&b, item_id(it));
        return g_variant_builder_end(&b);
    }
    if (strcmp(prop, "IsStatusNotifierHostRegistered") == 0) return g_variant_new_boolean(TRUE);
    if (strcmp(prop, "ProtocolVersion") == 0) return g_variant_new_int32(0);
    g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
    return NULL;
}

static const GDBusInterfaceVTable watcher_vtable = { .method_call = watcher_call, .get_property = watcher_get };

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

static void notes_call(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                       const gchar *, GVariant *, GDBusMethodInvocation *, gpointer);
static const GDBusInterfaceVTable notes_vtable = { .method_call = notes_call };
/* Containers wait for both names; only Notifications is exported on the host. */
static const struct bus_export_spec {
    const char *name, *path, *xml;
    const GDBusInterfaceVTable *vtable;
} bus_exports[] = {
    [EXPORT_NOTES] = { NOTES_NAME, NOTES_PATH, notes_xml, &notes_vtable },
    [EXPORT_WATCHER] = { WATCHER, "/StatusNotifierWatcher", watcher_xml, &watcher_vtable },
};

/* Register Notifications before the watcher; explicit close drops both exports. */
static void dbus_exports(struct tray *t, int serve)
{
    static GDBusNodeInfo *info[BUS_EXPORT_COUNT];
    for (int i = 0; i < BUS_EXPORT_COUNT; i++) {
        const struct bus_export_spec *x = &bus_exports[i];
        guint *own = &t->exports[i].own, *object = &t->exports[i].object;
        if (!serve) {
            if (*own) g_bus_unown_name(*own);
            if (*object) g_dbus_connection_unregister_object(t->conn, *object);
            *own = *object = 0;
            continue;
        }
        if (i == EXPORT_WATCHER && t == &host_notes) break;
        if (!info[i]) info[i] = g_dbus_node_info_new_for_xml(x->xml, NULL);
        if (!info[i]) continue;
        *object = g_dbus_connection_register_object(t->conn, x->path, info[i]->interfaces[0], x->vtable, NULL, NULL, NULL);
        *own = g_bus_own_name_on_connection(t->conn, x->name, G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
    }
}

static void dbus_closed(GDBusConnection *conn, gboolean remote, GError *error, gpointer data);

struct bus_request { char name[OPEN_NAME]; uint64_t generation; };

static void dbus_connected(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src;
    const struct bus_request *req = data;
    int container = req->name[0] != '\0';
    struct tray *t = container ? tray_find(req->name, NULL) : &host_notes;
    GError *error = NULL;
    GDBusConnection *conn = container ? g_dbus_connection_new_for_address_finish(res, &error) : g_bus_get_finish(res, &error);
    if (t && t->generation == req->generation) {
        if (!conn) {
            t->generation = 0;
            t->retry_at = uptime() + 5.0;
            if (container) say("locachy-bar: cannot reach the bus of %s: %s", req->name, error ? error->message : "no connection");
        } else {
            t->conn = conn;
            conn = NULL;
            g_dbus_connection_set_exit_on_close(t->conn, FALSE);
            g_signal_connect(t->conn, "closed", G_CALLBACK(dbus_closed), NULL);
            dbus_exports(t, 1);
            if (container) say("locachy-bar: the tray watcher of %s", req->name);
        }
    }
    g_clear_object(&conn);
    g_clear_error(&error);
    free(data);
}

static void dbus_connect(struct tray *t, const char *path)
{
    static uint64_t generation;
    if (t->generation || t->frozen || uptime() < t->retry_at) return;
    struct bus_request *req = malloc(sizeof *req);
    if (!req) { t->retry_at = uptime() + 5.0; return; }
    req->generation = t->generation = ++generation;
    base_copy_z(req->name, sizeof req->name, t->name);
    if (!path) g_bus_get(G_BUS_TYPE_SESSION, NULL, dbus_connected, req);
    else {
        char address[400];
        snprintf(address, sizeof address, "unix:path=%s", path);
        g_dbus_connection_new_for_address(address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, dbus_connected, req);
    }
}

#ifndef LAUNCH_CGROUP_ROOT
#define LAUNCH_CGROUP_ROOT "/sys/fs/cgroup"
#endif
static const char app_events_path[] = "%s/app_%.63s/cgroup.events";

/* The buses there are, looked at again when something there changes
 * (inotify(7) on TRAY_DIR, each container's directory and bus directory,
 * and its cgroup.events, which changes when it is frozen or thawed:
 * cgroup-v2.rst) and when a connection's retry is due; every two seconds
 * without inotify. A container waits for the watcher before its program
 * starts, so that the program finds it. A frozen container is left alone;
 * asynchronous throughout, so a frozen bus cannot hold the bar. */
static int tray_watch = -2; /* the inotify descriptor; -2: not made yet, -1: none */
static int tray_watching;   /* TRAY_DIR watched (process 1 makes it at boot) */
static int tray_changed = 1;

static void min_due(double *next, double t)
{
    if (t >= 0 && (*next < 0 || t < *next)) *next = t;
}

/* Scan for container buses again when inotify fires or a retry is due. */
static double tray_due(void)
{
    double due = tray_scanned + (tray_watching ? 0.01 : 2.0);
    if (!tray_watching || tray_changed) return due;
    due = -1;
    for (struct tray *t = trays; t; t = t->next)
        if (!t->generation && !t->frozen) min_due(&due, t->retry_at);
    return due;
}

static int tray_bus_trusted(const char *root, const char *name)
{
    if (!base_valid_app_name(name, 0)) return 0;
    int rfd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rfd < 0) return 0;
    int afd = openat(rfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(rfd);
    if (afd < 0) return 0;
    struct stat ast, bst, sst;
    int ok = 0;
    int root_euid = geteuid() == 0;
    if (fstat(afd, &ast) == 0 && S_ISDIR(ast.st_mode) && !(ast.st_mode & 0022) && (!root_euid || ast.st_uid == 0)) {
        int bfd = openat(afd, "bus", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (bfd >= 0) {
            if (fstat(bfd, &bst) == 0 && S_ISDIR(bst.st_mode) && !(bst.st_mode & 0022) &&
                fstatat(bfd, "bus", &sst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISSOCK(sst.st_mode))
                ok = 1;
            close(bfd);
        }
    }
    close(afd);
    return ok;
}

static void tray_scan(void)
{
    dbus_connect(&host_notes, NULL);
    if (tray_watch == -2) tray_watch = base_inotify_open(NULL, 0, NULL);
    if (tray_watch >= 0 && !tray_watching &&
        inotify_add_watch(tray_watch, TRAY_DIR, IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ONLYDIR) >= 0)
        tray_watching = tray_changed = 1; /* a container may have come before the watch */
    double due = tray_due();
    if (due < 0 || uptime() < due) return;
    tray_changed = 0;
    tray_scanned = uptime();
    for (struct tray *t = trays; t; t = t->next) t->seen = 0;
    DIR *dir = opendir(TRAY_DIR);
    struct dirent *e;
    while (dir && (e = readdir(dir)) != NULL) {
        char path[320];
        if (!base_valid_app_name(e->d_name, 0)) continue;
        /* Watched until they go (a removed directory's watch ends with it). */
        if (tray_watch >= 0) {
            snprintf(path, sizeof path, "%s/%s", TRAY_DIR, e->d_name);
            inotify_add_watch(tray_watch, path, IN_CREATE | IN_MOVED_TO | IN_ONLYDIR | IN_DONT_FOLLOW);
            snprintf(path, sizeof path, "%s/%s/bus", TRAY_DIR, e->d_name);
            inotify_add_watch(tray_watch, path, IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM |
                              IN_ONLYDIR | IN_DONT_FOLLOW);
            int n = snprintf(path, sizeof path, app_events_path, LAUNCH_CGROUP_ROOT, e->d_name);
            if (n > 0 && (size_t)n < sizeof path) inotify_add_watch(tray_watch, path, IN_MODIFY | IN_DONT_FOLLOW);
        }
        if (!tray_bus_trusted(TRAY_DIR, e->d_name)) continue;
        snprintf(path, sizeof path, "%s/%s/bus/bus", TRAY_DIR, e->d_name);
        struct tray *t = tray_find(e->d_name, NULL);
        if (!t && (t = calloc(1, sizeof *t)) != NULL) {
            snprintf(t->name, sizeof t->name, "%.63s", e->d_name);
            t->next = trays;
            trays = t;
        }
        if (!t) continue;
        t->seen = 1;
        int frozen = cgroup_app_state(LAUNCH_CGROUP_ROOT, t->name) == 2;
        if (frozen != t->frozen) { t->frozen = frozen; bar_draw.dirty = 1; }
        dbus_connect(t, path);
    }
    if (dir) closedir(dir);
    for (struct tray **p = &trays; *p;) {
        struct tray *t = *p;
        if (t->seen) { p = &t->next; continue; }
        *p = t->next;
        dbus_closed(t->conn, FALSE, NULL, t);
        free(t);
    }
}

/* The last activation owns the no-window deadline. Each asynchronous
 * failure still resolves against its own connection and item identity. */
static struct tray_activation {
    char name[OPEN_NAME];
    uint64_t generation, serial;
    double due;
} activation;
struct activation_request { struct item_key item; uint64_t serial; };

static void tray_activated(GObject *src, GAsyncResult *res, gpointer data)
{
    struct activation_request *call = data;
    GDBusConnection *conn = G_DBUS_CONNECTION(src);
    struct tray *t = tray_find(NULL, conn);
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(conn, res, &error);
    struct tray_item **item = item_find(t, &call->item, NULL);
    if (!reply && item && *item) {
        say("locachy-bar: %s: its tray item would not show a window: %s", t->name,
            error ? error->message : "no answer");
        modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1,
            .name = t->name, .why = N_("Its tray item would not show a window.") });
        if (activation.serial == call->serial) activation.name[0] = '\0';
    }
    if (reply) g_variant_unref(reply);
    g_clear_error(&error);
    free(call);
}

/* A name starts an activation; a timer checks if its window appeared. */
static int tray_activation_step(const char *name)
{
    if (!name) {
        if (activation.name[0] && uptime() >= activation.due) {
            struct tray *t = tray_find(activation.name, NULL);
            activation.name[0] = '\0';
            if (t && t->generation == activation.generation && !latest_container_window(t->name))
                modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1,
                    .name = t->name, .why = N_("Its tray item did not show a window.") });
        }
        return 0;
    }
    struct tray *t = tray_find(name, NULL);
    if (!t || !t->conn || !t->items) return -1;
    struct activation_request *call = malloc(sizeof *call);
    if (!call) return -1;
    base_copy_z(call->item.name, sizeof call->item.name, t->name);
    base_copy_z(call->item.bus, sizeof call->item.bus, t->items->bus);
    base_copy_z(call->item.path, sizeof call->item.path, t->items->path);
    base_copy_z(activation.name, sizeof activation.name, t->name);
    activation.generation = t->generation;
    call->serial = ++activation.serial;
    activation.due = uptime() + 3.0;
    say("locachy-bar: %s: its tray item, for its window", name);
    g_dbus_connection_call(t->conn, call->item.bus, call->item.path, ITEM_IFACE, "Activate",
                           g_variant_new("(ii)", 0, 0), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL,
                           tray_activated, call);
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
    const char *top;
    char second[96];
    enum { ENTRY_NORMAL, ENTRY_FOCUSED, ENTRY_ATTENTION } style;
};

struct taskbar_frame {
    struct entry entries[MAX_ENTRIES];
    int count, focused, attention;
};

static void taskbar_collect(const struct bar *b, struct taskbar_frame *list)
{
    list->count = list->attention = 0;
    list->focused = -1;
    for (struct window *w = FIRST_WIN; w && list->count < MAX_ENTRIES; w = (struct window *)w->tl.next) {
        /* A window is in the list of each screen it is on; one on none (minimized,
         * or not yet shown), in the list of the screen it was last on, or of all. */
        int on = w->tl.noutputs == 0 && (!w->last || w->last == b->output);
        for (int i = 0; i < w->tl.noutputs; i++) on |= w->tl.outputs[i] == b->output;
        if (!on) continue;
        struct entry *x = &list->entries[list->count++];
        *x = (struct entry){ .win = w, .top = w->tl.title[0] ? w->tl.title : _("(untitled)") };
        const char *container = wl_toplevel_container(&w->tl);
        const char *label = container[0] ? container : w->tl.app_id;
        /* TRANSLATORS: %s is the container name or app id; keep short: bar button. */
        snprintf(x->second, sizeof x->second, w->tl.minimized ? _("%s, minimized") : "%s", label);
        struct tray *t = container[0] ? tray_find(container, NULL) : NULL;
        x->style = w->tl.activated && !w->tl.minimized ? ENTRY_FOCUSED : t && t->notified ? ENTRY_ATTENTION : ENTRY_NORMAL;
        if (x->style == ENTRY_FOCUSED) list->focused = list->count - 1;
        list->attention |= x->style == ENTRY_ATTENTION;
    }
    for (struct tray *t = trays; t && list->count < MAX_ENTRIES; t = t->next) {
        if (!t->items || latest_container_window(t->name)) continue;
        int attention = t->notified;
        for (struct tray_item *it = t->items; it; it = it->next) attention |= it->attention;
        struct entry *x = &list->entries[list->count++];
        *x = (struct entry){ .tray = t, .top = t->items->title };
        /* TRANSLATORS: %s is the container name; keep short: bar button. */
        snprintf(x->second, sizeof x->second, attention ? _("%s, needs attention") : _("%s, in the tray"), t->name);
        x->style = attention ? ENTRY_ATTENTION : ENTRY_NORMAL;
        list->attention |= attention;
    }
}

/* The window list in [x0, x1) x [y_off, y_off + bh) of the bw_px x total_h
 * buffer, as on the taskbar of Windows XP: buttons all as wide, at most 20
 * characters, their text cut where it does not fit; more of them, all
 * narrower, down to 6; still too many, the list scrolls (the wheel, or < and >
 * at its ends), a window that gets the focus brought in sight. */
#define BUTTON_MAX 20
#define BUTTON_MIN 6
static void draw_windows(struct bar *b, const struct taskbar_frame *list, uint32_t *px,
                         int bw_px, int total_h, int y_off, int bh, int x0, int x1)
{
    const struct entry *e = list->entries;
    int n = list->count, focus = list->focused;
    const struct panel_font *f = panel_font(bh / 2, 0);
    int cw, ch, pad = bh / 18 + 1;
    panel_font_size(f, &cw, &ch);
    if (!f || !n || cw <= 0) return;
    int left = x0 + cw, avail = x1 - x0 - 2 * cw;
    int arrow = 2 * cw;
    int width = avail > 0 ? avail / n : 0;
    width = width > BUTTON_MAX * cw ? BUTTON_MAX * cw : width;
    int scroll = width < BUTTON_MIN * cw || n > MAX_BUTTONS - 2;
    int need_compact = avail < BUTTON_MIN * cw || (scroll && avail < BUTTON_MIN * cw + 2 * arrow);
    int shown = n;
    char compact_title[96] = "";
    struct entry compact = { .top = compact_title };
    if (need_compact) {
        if (avail < 4 * cw) return;
        /* TRANSLATORS: %d is open window/tray count on a compact taskbar switcher button; keep short. */
        snprintf(compact_title, sizeof compact_title, _("Win %d"), n);
        compact.style = list->attention ? ENTRY_ATTENTION : ENTRY_FOCUSED;
        width = avail > BUTTON_MAX * cw ? BUTTON_MAX * cw : avail;
        shown = 1;
        scroll = b->first = 0;
    } else if (!scroll) b->first = 0;
    else {
        avail -= 2 * arrow;
        width = BUTTON_MIN * cw;
        left += arrow;
        shown = base_clamp(avail / width, 1, MAX_BUTTONS - 2);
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
        panel_text_fit(top, sizeof top, entry->top, room, f);
        /* TRANSLATORS: compact taskbar button hint: opens window overview; keep short. */
        const char *hint = need_compact ? (focus >= 0 && e[focus].top[0] ? e[focus].top : _("Switch")) : entry->second;
        panel_text_fit(bottom, sizeof bottom, hint, room, f);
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
            *btn = (struct bar_button){ .kind = need_compact ? BUTTON_OVERVIEW : entry->win ? BUTTON_WINDOW : BUTTON_TRAY,
                                        .x0 = x, .x1 = x + width - 2 * pad, .y0 = y_off, .y1 = y_off + bh };
            if (btn->kind == BUTTON_WINDOW) btn->win = entry->win;
            if (btn->kind == BUTTON_TRAY) base_copy_z(btn->tray, sizeof btn->tray, entry->tray->name);
        }
        x += width;
    }
    if (scroll) {
        const struct { int x, step, on; enum panel_icon icon; } ar[2] = {
            { x0 + cw, -1, b->first > 0, PANEL_ICON_CHEVRON_LEFT },
            { left + avail + pad, 1, b->first + shown < n, PANEL_ICON_CHEVRON_RIGHT },
        };
        for (int k = 0; k < 2; k++) {
            panel_fill(px, bw_px, total_h, bw_px, ar[k].x, y_off + pad / 2, arrow - pad, bh - pad, WIN_BG);
            panel_icon(px, bw_px, total_h, bw_px, ar[k].x, y_off + pad / 2, arrow - pad, bh - pad,
                       ar[k].icon, ar[k].on ? WIN_FG : WIN_DIM);
            if (b->nbuttons < MAX_BUTTONS)
                b->buttons[b->nbuttons++] = (struct bar_button){
                    .kind = BUTTON_SCROLL, .step = ar[k].step, .x0 = ar[k].x, .x1 = ar[k].x + arrow - pad,
                    .y0 = y_off, .y1 = y_off + bh };
        }
    }
}

static int bar_frame_begin(struct wl_shm_frame *frame, struct wl_layer_output *l,
                           struct wl_shm_buf *pool, int w, int h)
{
    int r = wl_layer_frame_begin(frame, l, pool, pool ? 2 : 0, w, h, WL_SHM_FORMAT_ARGB8888,
                                 WL_SHM_FRAME_FALLBACK_ONESHOT, "locachy-bar-shm");
    if (r < 0) say("locachy-bar: cannot draw %dx%d layer: %s", w, h, strerror(errno));
    return r == 0;
}

/* Every screen's bar; the title block is the container of the focused window.
 * Drawn at the screen's scale (wp_fractional_scale_v1), shown at its logical
 * size (wp_viewport): as sharp at 1.25 or 2 as at 1. */
static void render_bars(void)
{
    char title[64], sub[64] = "";
    const char *focus = "";
    unsigned long long ram;
    struct window *focused = NULL;
    for (struct window *w = FIRST_WIN; w; w = (struct window *)w->tl.next) {
        if (w->tl.activated && !w->tl.minimized) {
            focused = w;
            const char *owner = wl_toplevel_container(&w->tl);
            if (owner[0]) focus = owner;
        }
    }
    struct tray *seen = focus[0] ? tray_find(focus, NULL) : NULL;
    if (seen) seen->notified = 0; /* one of its windows has the focus */
    /* The bar's refresh reads the containers now: a freeze, resume or stop since the last read shows at once. */
    panel_containers_invalidate();
    int frozen = panel_containers(focus, &ram);
    if (focus[0]) {
        char size[24];
        text_human_size((long long)ram, size, sizeof size);
        snprintf(title, sizeof title, "%s %s", focus, size);
    }
    /* TRANSLATORS: keep short: bar field. */
    else base_copy_z(title, sizeof title, _("no container"));
    /* TRANSLATORS: %d is the number of frozen containers; keep short: bar field. */
    if (focus[0] || frozen) snprintf(sub, sizeof sub, P_("%d frozen", "%d frozen", frozen), frozen);
    struct panel_snapshot panel, compact;
    const char *ime = ime_mode_label();
    int have_compact = 0;
    panel_snapshot_take(&panel, title, sub, ime, 0);
    panel.can_home = 1;
    panel.can_close = focused != NULL;
    panel.can_cc = 1;
    panel.cc_open = visible_modal == MODAL_QUICK;
    panel.can_notes = 1;
    panel.notes_open = visible_modal == MODAL_NOTES;
    notes_stats(&panel.notes_unread, &panel.notes_critical, 0);
    panel.notes_dnd = notes_dnd;
    for (struct bar *b = bars; b; b = b->next) {
        if (!b->l.configured || !b->l.surf || !layer_globals.shm) continue;
        bar_sync_height(b);
        uint32_t s120 = wl_layer_scale(&b->l);
        int w = wl_scale_pixels((int)b->l.w, s120), h = wl_scale_pixels((int)b->l.h, s120), cw, ch;
        uint32_t row_h = bar_height(s120, 1);
        int row1_h = wl_scale_pixels((int)row_h, s120);
        if (row1_h > h) row1_h = h;
        int want_two = bar_rows(b) > 1;
        int two_row = want_two && h >= row1_h * 2 - 2;
        int cur_row1_px = two_row ? row1_h : h;
        const struct panel_font *f = panel_font(cur_row1_px / 2, 0);
        if (!f && !have_compact) { panel_snapshot_take(&compact, title, sub, ime, 1); have_compact = 1; }
        const struct panel_snapshot *snap = f ? &panel : &compact;
        struct taskbar_frame list;
        taskbar_collect(b, &list);
        uint64_t sig = 14695981039346656037ULL;
        const uint32_t meta[] = { (uint32_t)w, (uint32_t)h, b->l.w, b->l.h, b->l.scale120, (uint32_t)two_row };
        const uint32_t cols[] = {
            theme_rgb(THEME_PANEL, PANEL_BG & 0xFFFFFFu), theme_rgb(THEME_FG, 0xD0D0D0u),
            theme_rgb(THEME_DIM, 0x98A8C0u), theme_rgb(THEME_BORDER, 0x3A4C68u), theme_rgb(THEME_BG, 0x000000u),
            WIN_BG, WIN_ON, WIN_ON_FG, WIN_FG, WIN_DIM, WIN_ATTN,
        };
        sig = base_fnv1a(base_fnv1a(base_fnv1a(base_fnv1a(sig, meta, sizeof meta), snap, sizeof *snap),
                                    &list.count, sizeof list.count), cols, sizeof cols);
        for (int i = 0; i < list.count; i++) {
            const struct entry *e = &list.entries[i];
            int st[3] = { (int)e->style, e->win ? e->win->tl.minimized : 0, e->win ? e->win->tl.activated : 0 };
            const char *top = e->top;
            sig = base_fnv1a(base_fnv1a(sig, st, sizeof st), &e->win, sizeof e->win);
            if (e->tray) sig = base_fnv1a(sig, e->tray->name, strlen(e->tray->name) + 1);
            sig = base_fnv1a(base_fnv1a(sig, top, strlen(top) + 1), e->second, strlen(e->second) + 1);
        }
        if (b->last_hash_valid && b->last_hash == sig && b->first == b->last_first) continue;
        panel_font_size(f, &cw, &ch);
        int n = list.count < 3 ? list.count : 3; /* reserve room for up to three */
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
            int row2_h = h - row1_h, ocw = cw, och;
            panel_fill(frame.px, w, h, w, 0, row1_h, w, row2_h, snap->palette.bg);
            panel_fill(frame.px, w, h, w, 0, row1_h, w, 1, snap->palette.border);
            const struct panel_font *ovf = panel_font((row2_h - 1) / 2, 1);
            if (!ovf) ovf = f;
            if (ovf) panel_font_size(ovf, &ocw, &och);
            /* TRANSLATORS: two-row top bar button: opens window overview; keep short. */
            const char *ov_lbl = _("Overview");
            int ov_w = (ovf ? panel_text_width(ov_lbl, ovf) : 8 * ocw) + 2 * (ocw > 4 ? ocw : 4);
            int ov_x1 = w - (cw > 2 ? cw / 2 : 2), ov_x0 = ov_x1 > ov_w ? ov_x1 - ov_w : 0;
            int by = row1_h + 2, bh_box = row2_h - 4;
            if (bh_box > 2 && ov_x1 > ov_x0) {
                panel_button(frame.px, w, h, w, ov_x0, by, ov_x1 - ov_x0, bh_box, ov_lbl, 0, ovf,
                             WIN_FG, WIN_BG, snap->palette.border);
                if (b->nbuttons < MAX_BUTTONS)
                    b->buttons[b->nbuttons++] = (struct bar_button){
                        .kind = BUTTON_OVERVIEW, .x0 = ov_x0, .x1 = ov_x1, .y0 = row1_h, .y1 = h };
            }
            int win_end = ov_x0 - (cw > 2 ? cw : 2);
            if (n > 0 && win_end > 0) draw_windows(b, &list, frame.px, w, h, row1_h + 1, row2_h - 1, 0, win_end);
            else if (f && row2_h > 2) {
                char fit[64];
                /* TRANSLATORS: two-row top bar empty taskbar hint; keep short. */
                panel_text_fit(fit, sizeof fit, _("No open windows"), win_end > cw ? win_end - cw : 0, f);
                panel_text(frame.px, w, h, w, cw, row1_h + 1 + (row2_h - 1 - ch) / 2, fit, WIN_DIM, snap->palette.bg, f);
            }
        } else draw_windows(b, &list, frame.px, w, h, 0, h, layout.mid_x0, layout.mid_x1);
        b->last_hash = sig;
        b->last_first = b->first; /* draw_windows may have clamped the scroll position */
        b->last_hash_valid = 1;
        wl_shm_frame_end(&frame, NULL);
    }
}

/* The launcher (LOCachy's block) and quick controls. */
static void quick_input(enum cc_pointer_ev phase, double lx, double ly);
static struct osk osk;
static unsigned popup_focus_mark;
static void render_osk(struct overlay *o);
static void osk_toggle_focus(int nav);
enum osk_input { OSK_DOWN, OSK_MOVE, OSK_UP, OSK_CANCEL };
static int osk_input_step(enum osk_input event, int touch, int32_t id, double x, double y);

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
static unsigned pointer_buttons;
static struct wl_cursor_state cursor;
static struct zwp_relative_pointer_manager_v1 *relative_mgr;
static struct zwp_relative_pointer_v1 *relative;
static const struct modal_spec {
    struct overlay *overlay;
    int popup;
} modal_specs[] = {
    [MODAL_NONE] = { 0 },
    [MODAL_LAUNCHER] = { &launcher_ovl, 1 },
    [MODAL_QUICK] = { &quick_ovl, 1 },
    [MODAL_NOTES] = { &notes_center_ovl, 1 },
    [MODAL_CHOOSER] = { &question, 0 },
    [MODAL_WARNING] = { &question, 0 },
};
/* Every overlay, for the loops that go over them all. */
static struct overlay *const overlays[] = {
    &ime_bar, &question, &notes_ovl, &notes_center_ovl, &launcher_ovl, &desktop_wait, &osk_ovl, &quick_ovl
};

static struct touch_tap {
    struct wl_surface *surface;
    double x, y;
    int32_t id;
} touch_tap;

static struct overlay *overlay_by_surface(const struct wl_surface *s)
{
    for (size_t i = 0; s && i < G_N_ELEMENTS(overlays); i++)
        if (s == overlays[i]->l.surf) return overlays[i];
    return NULL;
}

static struct bar *bar_by_surface(const struct wl_surface *s)
{
    for (struct bar *b = bars; s && b; b = b->next)
        if (b->l.surf == s || b->catcher.surf == s) return b;
    return NULL;
}

static void pointer_clear(struct wl_surface *s);
static void corner_refresh(void);
static void corner_glow_set(unsigned strength);
enum overlay_input { OVERLAY_MOTION, OVERLAY_WHEEL, OVERLAY_TAP, OVERLAY_RELEASE, OVERLAY_ACTIVATE };
static void overlay_input_step(struct overlay *o, enum overlay_input event, double x, double y, uint32_t button);
static void surface_button(struct wl_surface *s, enum overlay_input event, double x, double y,
                           uint32_t button, int touch);

enum overlay_unmap { OVERLAY_REBUILD, OVERLAY_HIDE };

/* Proxies can disappear before a leave event reaches the client. A layer may
 * also own an overlay's frame, whose storage must be released before close. */
static void layer_destroy(struct wl_layer_output *l, struct overlay *o, enum overlay_unmap mode)
{
    if (mode == OVERLAY_HIDE && !l->surf) return;
    if (o) {
        wl_shm_frame_abort(&o->frame);
        wl_shm_buf_free_pair(o->bufs);
        o->mapped = 0;
        o->output = NULL;
    }
    if (o == &osk_ovl) osk_touch(&osk, OSK_TOUCH_CANCEL, 0, 0, 0, 0, NULL, NULL);
    if (l->surf && pointer_surface == l->surf) {
        if (o == &question) question_hover_key = 0;
        if (o == &osk_ovl) pointer_surface = NULL; /* the OSK slots were already cleared */
        pointer_clear(pointer_surface);
    } else if (o == &quick_ovl) quick_input(CC_POINTER_CANCEL, 0, 0);
    if (l->surf && touch_tap.surface == l->surf) touch_tap.surface = NULL;
    wl_layer_surface_close(l);
    if (mode == OVERLAY_HIDE && display) wl_display_flush(display);
}

static void pointer_clear(struct wl_surface *s)
{
    if (s != pointer_surface) return;
    struct overlay *o = overlay_by_surface(s);
    if (pointer_bar) {
        pointer_bar->corner_attempt = 0;
        pointer_bar->wheel = 0;
        corner_glow_set(0);
    }
    pointer_bar = NULL;
    pointer_surface = NULL;
    pointer_buttons = 0;
    middle_pressed_win = NULL;
    desktop_wait_pressed = 0;
    if (o) o->wheel = 0;
    if (o == &question) {
        if (question_hover_key) question.dirty = 1;
        question_hover_key = 0;
    }
    if (o == &osk_ovl) osk_input_step(OSK_CANCEL, 0, 0, 0, 0);
    if (o == &quick_ovl) quick_input(CC_POINTER_CANCEL, 0, 0);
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

#ifndef OVERVIEW
#define OVERVIEW "/usr/local/bin/locachy-overview"
#endif
#ifndef SHOT
#define SHOT "/usr/local/bin/locachy-shot"
#endif

enum seat_open_kind { SEAT_WINDOW, SEAT_CONTAINER, SEAT_OWN_TOR, SEAT_OVERVIEW, SEAT_SHOT };

/* Run in a new session; reap the intermediary, not the detached program.
 * Return startup status separately from fork/wait errors for the callers' logs. */
static int start_detached(const char *path, char *const argv[], int output, int app, int *status)
{
    pid_t mid = fork();
    if (mid == 0) {
        const struct base_child_setup setup = { .flags = BASE_CHILD_SESSION, .unblock = &seat_signals,
            .fd = { app ? BASE_CHILD_NULL : BASE_CHILD_INHERIT, output, output },
            .env_name = app ? "LOCACHY_WAYLAND_DISPLAY" : NULL, .env_value = app ? "locachy-0" : NULL };
        _exit(base_child_spawn(path, argv, &setup) < 0 ? 1 : 0);
    }
    if (mid < 0) return -1;
    return base_child_wait(mid, 0, 0, status);
}

static void seat_open(enum seat_open_kind kind, const char *name, const char *target)
{
    int helper = kind == SEAT_OVERVIEW || kind == SEAT_SHOT;
#ifdef BAR_OVERVIEW_SPAWN
    if (kind == SEAT_OVERVIEW) { BAR_OVERVIEW_SPAWN(); return; }
#endif
#ifdef BAR_SHOT_SPAWN
    if (kind == SEAT_SHOT) { BAR_SHOT_SPAWN(); return; }
#endif
    const char *path = kind == SEAT_SHOT ? SHOT : kind == SEAT_OVERVIEW ? OVERVIEW : SEAT_CLIENT;
    char *argv[] = { (char *)base_path_name(path), helper ? NULL : kind == SEAT_WINDOW ? "--window" : "--open",
                     (char *)name, (char *)target, NULL };
    if (kind == SEAT_OWN_TOR) { argv[2] = "--own-tor"; argv[3] = (char *)name; }
#ifdef BAR_SEAT_SPAWN
    if (!helper) { BAR_SEAT_SPAWN(argv); return; }
#endif
#if !defined(BAR_SEAT_SPAWN) || !defined(BAR_OVERVIEW_SPAWN) || !defined(BAR_SHOT_SPAWN)
    int status;
    if (start_detached(path, argv, BASE_CHILD_INHERIT, 0, &status) < 0)
        say("locachy-bar: cannot start %s: %s", path, strerror(errno));
    else if (status != 0)
        say("locachy-bar: cannot start %s", path);
#endif
}

static int keys_link = -1; /* Link from the seat that lends the bar its input devices. */
static void bar_cc_action(enum cc_action act, void *arg);

enum status_op { STATUS_NATIVE, STATUS_MODAL, STATUS_OSK, STATUS_CC, STATUS_CLOSE, STATUS_ROTATE };
static const struct status_route {
    enum status_op op;
    enum modal_kind modal;
    enum cc_action cc_action;
} status_routes[] = {
    [PANEL_BLOCK_LOCACHY] = { .op = STATUS_MODAL, .modal = MODAL_LAUNCHER },
    [PANEL_BLOCK_CC] = { .op = STATUS_MODAL, .modal = MODAL_QUICK },
    [PANEL_BLOCK_NOTES] = { .op = STATUS_MODAL, .modal = MODAL_NOTES },
    [PANEL_BLOCK_VOLUME] = { .op = STATUS_MODAL, .modal = MODAL_QUICK },
    [PANEL_BLOCK_OSK] = { .op = STATUS_OSK },
    [PANEL_BLOCK_HOME] = { .op = STATUS_CC, .cc_action = CC_ACT_HOME },
    [PANEL_BLOCK_TABLET] = { .op = STATUS_CC, .cc_action = CC_ACT_TABLET_TOGGLE },
    [PANEL_BLOCK_CLOSE] = { .op = STATUS_CLOSE },
    [PANEL_BLOCK_ROTATE] = { .op = STATUS_ROTATE },
};

static void bar_click(struct bar *b, double lx, double ly, uint32_t button, uint32_t state)
{
    if (!b || ly < 0 || ly >= b->l.h) { if (button == BTN_MIDDLE) middle_pressed_win = NULL; return; }
    uint32_t s120 = wl_layer_scale(&b->l);
    double x = lx * s120 / 120.0, y = ly * s120 / 120.0;
    int on_row1 = !b->two_row || b->row1_px <= 0 || y < b->row1_px;
    int middle_release = button == BTN_MIDDLE && state == WL_POINTER_BUTTON_STATE_RELEASED;
    struct window *pressed = middle_release ? middle_pressed_win : NULL;
    if (middle_release) { middle_pressed_win = NULL; if (!pressed) return; }
    else if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;
    for (int i = 0; on_row1 && !middle_release && i < b->nstatus; i++) {
        if (x < b->status[i].x0 || x >= b->status[i].x1) continue;
        enum panel_block block = b->status[i].id;
        const struct status_route *r = (size_t)block < sizeof status_routes / sizeof *status_routes ? &status_routes[block] : NULL;
        enum status_op op = button == BTN_LEFT && r ? r->op : STATUS_NATIVE;
        if (op == STATUS_OSK) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_LAUNCHER });
        else if (op != STATUS_NATIVE && op != STATUS_MODAL) modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 });
        switch (op) {
        case STATUS_MODAL: modal_step(MODAL_TOGGLE, (struct modal_payload){ .kind = r->modal, .bar = b }); break;
        case STATUS_OSK: osk_toggle_focus(0); break;
        case STATUS_CC: bar_cc_action(r->cc_action, NULL); break;
        case STATUS_ROTATE: { int on; if (cc_rotation(bar_tablet_on, &on, 1)) bar_draw.dirty = 1; break; }
        case STATUS_CLOSE: {
            struct window *target = NULL;
            int here = 0; /* target is on this screen; otherwise the last one with the focus */
            for (struct window *w = FIRST_WIN; w && !here; w = (struct window *)w->tl.next) {
                if (!w->tl.activated || w->tl.minimized) continue;
                target = w;
                for (int k = 0; k < w->tl.noutputs; k++) here |= w->tl.outputs[k] == b->output;
            }
            if (target) { zwlr_foreign_toplevel_handle_v1_close(target->tl.handle); if (display) wl_display_flush(display); }
            break;
        }
        case STATUS_NATIVE:
            if (button == BTN_LEFT || (button == BTN_MIDDLE && block == PANEL_BLOCK_VOLUME)) {
                const char *program, *page;
                if (base_native_for_block(block, &program, &page)) {
                    modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 });
                    seat_open(SEAT_WINDOW, program, page);
                }
            }
            break;
        }
        return;
    }
    if (!middle_release) modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 });
    for (int i = 0; i < b->nbuttons; i++) {
        const struct bar_button *hit = &b->buttons[i];
        if (!rect_contains((struct bar_rect){ hit->x0, hit->y0, hit->x1, hit->y1 }, x, y, hit->y1 <= hit->y0) ||
            (middle_release && (hit->kind != BUTTON_WINDOW || hit->win != pressed))) continue;
        if (hit->kind == BUTTON_WINDOW) {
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
        } else if (button == BTN_LEFT) {
            if (hit->kind == BUTTON_OVERVIEW) seat_open(SEAT_OVERVIEW, NULL, NULL);
            else if (hit->kind == BUTTON_TRAY) tray_activation_step(hit->tray);
            else if (hit->kind == BUTTON_SCROLL) { b->first += hit->step; bar_draw.dirty = 1; }
        }
        return;
    }
}

/* Event opcodes from wayland.xml. */
enum { POINTER_ENTER, POINTER_LEAVE, POINTER_MOTION, POINTER_BUTTON, POINTER_AXIS };
enum { TOUCH_DOWN, TOUCH_UP, TOUCH_MOTION, TOUCH_FRAME, TOUCH_CANCEL };
static int pointer_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                         union wl_argument *a)
{
    (void)impl; (void)msg;
    if (opcode == POINTER_LEAVE) { pointer_clear((struct wl_surface *)a[1].o); return 0; }
    if (opcode == POINTER_ENTER || opcode == POINTER_MOTION) {
        uint32_t scale = 120;
        if (opcode == POINTER_ENTER) {
            struct wl_surface *s = (struct wl_surface *)a[1].o;
            pointer_surface = s;
            struct bar *b = bar_by_surface(s);
            const struct overlay *o = overlay_by_surface(s);
            pointer_bar = b && b->l.surf == s ? b : NULL;
            scale = b ? b->l.scale120 : o ? o->scale120 : 120;
        }
        pointer_x = wl_fixed_to_double(opcode == POINTER_ENTER ? a[2].f : a[1].f);
        pointer_y = wl_fixed_to_double(opcode == POINTER_ENTER ? a[3].f : a[2].f);
        overlay_input_step(overlay_by_surface(pointer_surface), OVERLAY_MOTION, pointer_x, pointer_y, 0);
        /* A pointer that is merely there, after a window was dropped in the corner, does not approach it. */
        if (pointer_bar && opcode == POINTER_MOTION) corner_refresh();
#ifdef CORNER_TEST_MOTION
        if (pointer_bar) {
            printf("corner-pointer %u %.3f %.3f\n", pointer_bar->name, pointer_x, pointer_y);
            fflush(stdout);
        }
#endif
        if (opcode == POINTER_ENTER) {
            static const char *const names[] = { "left_ptr", "default", NULL };
            wl_cursor_apply(&cursor, layer_globals.shm, target, a[0].u, scale, names);
        }
    } else if (opcode == POINTER_BUTTON) {
        uint32_t state = a[3].u;
        if (state == WL_POINTER_BUTTON_STATE_PRESSED || state == WL_POINTER_BUTTON_STATE_RELEASED) {
            if (state == WL_POINTER_BUTTON_STATE_PRESSED) pointer_buttons++;
            else if (pointer_buttons) pointer_buttons--;
            if (pointer_bar && state == WL_POINTER_BUTTON_STATE_PRESSED) corner_refresh();
            surface_button(pointer_surface, state == WL_POINTER_BUTTON_STATE_PRESSED ? OVERLAY_TAP : OVERLAY_RELEASE,
                           pointer_x, pointer_y, a[2].u, 0);
        }
    } else if (opcode == POINTER_AXIS) {
        if (a[1].u != WL_POINTER_AXIS_VERTICAL_SCROLL && a[1].u != WL_POINTER_AXIS_HORIZONTAL_SCROLL) return 0;
        double delta = wl_fixed_to_double(a[2].f);
        struct overlay *o = overlay_by_surface(pointer_surface);
        const struct modal_spec *modal = &modal_specs[visible_modal];
        if ((o == &osk_ovl && osk.vis != OSK_HIDDEN) ||
            (o && o == modal->overlay && visible_modal != MODAL_QUICK))
            overlay_input_step(o, OVERLAY_WHEEL, 0, delta, 0);
        else if (!question.l.surf && pointer_bar) {
            int steps = wheel_steps(&pointer_bar->wheel, delta);
            if (steps) {
                pointer_bar->first = base_clamp(pointer_bar->first + steps, 0, MAX_ENTRIES);
                bar_draw.dirty = 1;
            }
        }
    }
    return 0;
}

static void touch_clear(void)
{
    osk_input_step(OSK_CANCEL, 1, 0, 0, 0);
    quick_input(CC_POINTER_CANCEL, 0, 0);
    touch_tap.surface = NULL;
}

/* Touch: multi-touch on OSK; slider drag on quick controls; tap as left click elsewhere. */
static int touch_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                       union wl_argument *a)
{
    (void)impl; (void)target; (void)msg;
    if (opcode == TOUCH_CANCEL) { touch_clear(); return 0; }
    if (opcode == TOUCH_DOWN) {
        struct wl_surface *s = (struct wl_surface *)a[2].o;
        if (!s) return 0;
        int32_t id = a[3].i;
        double lx = wl_fixed_to_double(a[4].f), ly = wl_fixed_to_double(a[5].f);
        struct overlay *o = overlay_by_surface(s);
        if (o == &osk_ovl && osk_input_step(OSK_DOWN, 1, id, lx, ly)) return 0;
        if (touch_tap.surface) return 0;
        touch_tap = (struct touch_tap){ .id = id, .surface = s, .x = lx, .y = ly };
        if (o == &quick_ovl) overlay_input_step(o, OVERLAY_TAP, lx, ly, BTN_LEFT);
    } else if (opcode == TOUCH_MOTION) {
        int32_t id = a[1].i;
        double lx = wl_fixed_to_double(a[2].f), ly = wl_fixed_to_double(a[3].f);
        if (osk_input_step(OSK_MOVE, 1, id, lx, ly) || !touch_tap.surface || id != touch_tap.id) return 0;
        touch_tap.x = lx;
        touch_tap.y = ly;
        if (overlay_by_surface(touch_tap.surface) == &quick_ovl) quick_input(CC_POINTER_DRAG, lx, ly);
    } else if (opcode == TOUCH_UP) {
        int32_t id = a[2].i;
        if (osk_input_step(OSK_UP, 1, id, 0, 0) || !touch_tap.surface || id != touch_tap.id) return 0;
        struct wl_surface *s = touch_tap.surface;
        touch_tap.surface = NULL;
        surface_button(s, OVERLAY_RELEASE, touch_tap.x, touch_tap.y, BTN_LEFT, 1);
    }
    return 0;
}

enum { CORNER_DEFAULT_MS = 250, CORNER_APPROACH = 40, CORNER_RESET = 30 };
static int corner_hold = CORNER_DEFAULT_MS;
static struct {
    struct wl_layer_output layer;
    struct wl_shm_buf bufs[2];
    unsigned strength;
    uint32_t drawn;
} corner_glow;

/* KWin's attempt expires after max(hold + 50 ms, 350 ms). The quiet time
 * before reactivation is that interval minus the hold. */
static unsigned corner_expiry(unsigned hold)
{
    return hold + 50 > 350 ? hold + 50 : 350;
}

/* Relative events still arrive when the compositor holds the pointer at a
 * seam. Each output has its own attempt; coordinates are logical pixels. */
static int corner_push(struct bar *b, double x, double y, double dx, double dy, uint32_t ms, unsigned hold)
{
    if (!hold || x < 0 || y < 0 || x >= 1 || y >= 1 || dx > 0 || dy > 0 || (!dx && !dy)) {
        if (!hold || x < 0 || y < 0 || x + y > CORNER_RESET || dx > 0 || dy > 0) b->corner_attempt = 0;
        return 0;
    }
    unsigned expiry = corner_expiry(hold);
    if (b->corner_triggered && ms - b->corner_triggered < expiry - hold) {
        b->corner_triggered = ms; /* continued pushing postpones reactivation */
        return 0;
    }
    if (!b->corner_attempt || ms - b->corner_attempt > expiry) { b->corner_attempt = ms; return 0; }
    if (ms - b->corner_attempt < hold) return 0;
    b->corner_triggered = ms;
    b->corner_attempt = 0;
    return 1;
}

/* As KWin's Edge::updateApproaching: the nearer, the brighter, by the larger
 * of the two distances in a square at the corner. */
static unsigned corner_strength(double x, double y)
{
    double distance = x > y ? x : y;
    if (x < 0 || y < 0 || distance >= CORNER_APPROACH) return 0;
    return (unsigned)(255 * (1 - distance / CORNER_APPROACH) + 0.5);
}

static void corner_glow_draw(struct wl_layer_output *l, void *data)
{
    (void)data;
    /* The accent as it is readable on the bar: the plain one hardly shows there. */
    uint32_t color = (corner_glow.strength << 24) | (OVL_FG2 & 0xFFFFFFu);
    if (!l->configured || (!l->dirty && corner_glow.drawn == color)) return;
    uint32_t scale = wl_layer_scale(l);
    int w = wl_scale_pixels((int)l->w, scale), h = wl_scale_pixels((int)l->h, scale);
    struct wl_shm_frame frame;
    if (!bar_frame_begin(&frame, l, corner_glow.bufs, w, h)) return;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        double dx = (x + 0.5) / w, dy = (y + 0.5) / h;
        double falloff = 1 - dx * dx - dy * dy;
        int alpha = falloff > 0 ? (int)(corner_glow.strength * falloff * falloff + 0.5) : 0;
        frame.px[(size_t)y * w + x] = ((uint32_t)alpha << 24) | theme_mix(0, color, alpha);
    }
    wl_shm_frame_end(&frame, NULL);
    corner_glow.drawn = color;
    l->dirty = 0;
}

static void corner_glow_configured(struct wl_layer_output *l, int resized, void *data)
{
    (void)resized;
    corner_glow_draw(l, data);
}

static void corner_glow_closed(struct wl_layer_output *l, void *data)
{
    (void)l; (void)data;
    corner_glow_set(0);
}

static void corner_glow_set(unsigned strength)
{
    static const struct wl_layer_ops ops = {
        .configured = corner_glow_configured, .scaled = corner_glow_draw, .closed = corner_glow_closed,
    };
    struct wl_layer_output *l = &corner_glow.layer;
    corner_glow.strength = strength;
    if (!strength) {
        if (l->surf) {
            wl_shm_buf_free_pair(corner_glow.bufs);
            wl_layer_surface_close(l);
        }
        return;
    }
    if (!l->surf) {
        const struct wl_layer_spec spec = { .ns = "locachy-corner-glow", .output = pointer_bar->output,
            .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT,
            .layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, .exclusive = -1,
            .width = CORNER_APPROACH, .height = CORNER_APPROACH,
            .flags = WL_LAYER_FRACTIONAL | WL_LAYER_NO_INPUT, .ops = &ops };
        if (wl_layer_surface_open(l, &layer_globals, &spec) < 0)
            say("locachy-bar: cannot show the corner glow: %s", strerror(errno));
    } else corner_glow_draw(l, NULL);
}

static int corner_available(void)
{
    /* Pointer focus excludes the surfaces that cover the bar (for example,
     * fullscreen windows). A released local seat can still have a view. */
    return pointer_bar && relative && corner_hold && !pointer_buttons && desktop_seen();
}

static void corner_refresh(void)
{
    int usable = corner_available();
    if (pointer_bar && !usable) pointer_bar->corner_attempt = 0;
    corner_glow_set(usable ? corner_strength(pointer_x, pointer_y) : 0);
}

static void relative_motion(void *data, struct zwp_relative_pointer_v1 *r, uint32_t hi, uint32_t lo,
                            wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t udx, wl_fixed_t udy)
{
    (void)data; (void)r; (void)udx; (void)udy;
    uint32_t ms = (uint32_t)(((uint64_t)hi << 32 | lo) / 1000);
    if (corner_available() && corner_push(pointer_bar, pointer_x, pointer_y,
                                          wl_fixed_to_double(dx), wl_fixed_to_double(dy), ms, (unsigned)corner_hold)) {
        say("locachy-bar: the top left corner: the overview");
        seat_open(SEAT_OVERVIEW, NULL, NULL);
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
    pointer_clear(pointer_surface);
}

static char toast_msg[64];
static double toast_expire = -1;

static void destroy_bar_surface(struct bar *b)
{
    wl_shm_buf_free_pair(b->bufs);
    b->last_hash_valid = 0;
    layer_destroy(&b->l, NULL, OVERLAY_REBUILD);
    if (pointer_bar == b) pointer_clear(pointer_surface);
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
static const struct wl_layer_ops overlay_ops[] = {
    { .configured = layer_configured, .closed = layer_closed, .scaled = layer_scaled },
    { .configured = layer_configured, .closed = layer_closed, .scaled = layer_scaled, .input = layer_input },
};

static int layer_surface_enter(const void *implementation, void *target, uint32_t opcode,
                               const struct wl_message *msg, union wl_argument *a);

/* The bar's height at a scale: one and a half rows of the direct screens'
 * text there (text_px, the nearest Terminus), in logical pixels rounded up,
 * so that at the scale it is as high as theirs (or a pixel higher, where no
 * whole number of logical pixels gives theirs) and has the same fonts. */
static uint32_t logical_ceil(uint32_t px, uint32_t s120)
{
    return (uint32_t)(((uint64_t)px * 120 + s120 - 1) / s120);
}

#define BAR_TWO_ROW_NARROW_W 900

static int bar_rows(const struct bar *b)
{
    return 1 + (bar_tablet_on || (b && b->l.configured && b->l.w > 0 && b->l.w < BAR_TWO_ROW_NARROW_W));
}

static uint32_t bar_height(uint32_t s120, int rows)
{
    return rows * logical_ceil((uint32_t)text_px(s120 / 120.0) * 3 / 2, s120);
}

static void bar_sync_height(struct bar *b)
{
    if (!b || !b->l.surf || !b->l.layer) return;
    uint32_t h = bar_height(wl_layer_scale(&b->l), bar_rows(b));
    if (h != b->l.requested_h) {
        wl_layer_surface_resize(&b->l, 0, h, (int32_t)h);
        b->last_hash_valid = 0;
        bar_draw.dirty = 1;
    }
}

/* A closed bar backs off; one configured but never shown gets three retries. */
static double bar_due(const struct bar *b)
{
    if (!b->l.surf) return b->since + 1;
    return b->l.configured && !b->shown && b->retries < 3 ? b->since + 3 : -1;
}

static void check_bars(void)
{
    for (struct bar *b = bars; b; b = b->next) {
        double due = bar_due(b);
        if ((b->l.surf && due < 0) || uptime() < due) continue;
        if (b->l.surf) {
            say("locachy-bar: the bar of screen %u is on no screen; asking again", b->name);
            b->retries++;
            destroy_bar_surface(b);
        }
        uint32_t height = bar_height(120, bar_rows(b));
        b->since = uptime();
        const struct wl_layer_spec spec = { .output = b->output, .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
            .ns = "locachy-bar", .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, .height = height, .exclusive = (int32_t)height,
            .flags = WL_LAYER_FRACTIONAL, .ops = &bar_layer_ops, .arg = b, .fallback_width = 2560 };
        if (wl_layer_surface_open(&b->l, &layer_globals, &spec) < 0) { destroy_bar_surface(b); continue; }
        if (wl_proxy_add_dispatcher((struct wl_proxy *)b->l.surf, layer_surface_enter, &bar_layer_ops, b) < 0) {
            say("locachy-bar: cannot watch screen %u's bar surface", b->name);
            destroy_bar_surface(b);
        }
    }
}

/* The screen of the focused window; NULL if none has the focus. */
static struct bar **bar_for_output(const struct wl_output *out, const uint32_t *name)
{
    struct bar **p = &bars;
    /* The list link also lets the registry remove a bar by global name. */
    while (*p && (name ? (*p)->name != *name : (out && (*p)->output != out))) p = &(*p)->next;
    return p;
}

static void layer_closed(struct wl_layer_output *l, void *data)
{
    if (l->ops == &bar_layer_ops) {
        struct bar *b = data;
        say("locachy-bar: the compositor closed the bar of screen %u; asking again", b->name);
        destroy_bar_surface(b);
        b->since = uptime();
    } else layer_destroy(l, l->ops == &catch_layer_ops ? NULL : data, OVERLAY_REBUILD);
}

static void layer_scaled(struct wl_layer_output *l, void *data)
{
    if (l->ops == &bar_layer_ops) {
        struct bar *b = data;
        b->screen_w = b->screen_h = 0;
        bar_sync_height(b);
        bar_draw.dirty = 1;
    } else {
        struct overlay *o = data;
        if (o->scale120 != l->scale120) { o->scale120 = l->scale120; o->render(o); }
    }
}

static void overlay_surface_coords(const struct overlay *o, double lx, double ly, int *px, int *py)
{
    uint32_t s120 = o->l.viewport ? o->scale120 : 120;
    *px = (int)(lx * s120 / 120.0);
    *py = (int)(ly * s120 / 120.0);
}

/* o's screen: the one it is pinned to or the focused window's (NULL: none has
 * the focus); with the seat released, the view's, as nobody sees the others. */
static struct wl_output *overlay_screen(const struct overlay *o)
{
    const struct bar *view = active ? NULL : view_bar();
    if (view || o->pin) return view ? view->output : o->pin;
    struct wl_output *out = NULL;
    for (const struct wl_toplevel *t = win_list.first; t; t = t->next) {
        if (t->activated && !t->minimized && t->noutputs > 0) { out = t->outputs[0]; break; }
    }
    if (o == &osk_ovl && !out) {
        const struct overlay *hover = overlay_by_surface(pointer_surface);
        if (pointer_bar) return pointer_bar->output;
        if (hover && hover->output) return hover->output;
        /* No toplevel focus: a layer can still have the keys. With no
         * pointer focus of our own, let the compositor pick the output. */
    }
    return out;
}

/* Prepare overlay o on its target screen, optionally returning its logical size
 * (with 1280x720 fallback) and effective scale120. */
static uint32_t overlay_prepare(struct overlay *o, struct wl_output **outp, int *sw, int *sh)
{
    struct wl_output *out = overlay_screen(o);
    if (!out) out = o == &osk_ovl ? o->output : bars ? bars->output : NULL;
    if (o->l.surf && out && out != o->output) layer_destroy(&o->l, o, OVERLAY_REBUILD);
    const struct bar *b = *bar_for_output(out, NULL);
    if (!o->l.surf) o->scale120 = b && b->l.viewport ? b->l.scale120 : 120;
    uint32_t s120 = (o->l.surf ? o->l.viewport != NULL : layer_globals.scale_mgr && layer_globals.viewporter) ? o->scale120 : 120;
    if (sw || sh) {
        int lw = 1280, lh = 720;
        if (b && b->l.watch.snapshot.valid) {
            const struct wl_output_snapshot *s = &b->l.watch.snapshot;
            int phys_w = (s->transform & 1) ? s->h : s->w, phys_h = (s->transform & 1) ? s->w : s->h;
            if (phys_w > 0 && phys_h > 0) { lw = (int)logical_ceil(phys_w, s120); lh = (int)logical_ceil(phys_h, s120); }
        } else if (b && b->screen_w > 0 && b->screen_h > 0) { lw = (int)b->screen_w; lh = (int)b->screen_h; }
        else if (b && b->l.w > 1) { lw = (int)b->l.w; lh = (int)((uint64_t)b->l.w * 9 / 16); }
        if (sw) *sw = lw;
        if (sh) *sh = lh;
    }
    *outp = out;
    return s120;
}

static void view_keyboard(struct overlay *o);
static int panel_max_h(struct wl_output *out, uint32_t s120, int sh, int margin);

/* Only enter matters: the bar becomes visible, or the OSK learns which
 * output the compositor chose for it. */
static int layer_surface_enter(const void *implementation, void *target, uint32_t opcode,
                               const struct wl_message *msg, union wl_argument *a)
{
    (void)opcode;
    if (strcmp(msg->name, "enter")) return 0;
    if (implementation == &bar_layer_ops) {
        struct bar *b = wl_proxy_get_user_data(target);
        b->shown = 1;
        b->retries = 0;
    } else {
        struct overlay *o = wl_proxy_get_user_data(target);
        if (o->output || !a[0].o) return 0;
        o->output = (struct wl_output *)a[0].o;
        const struct bar *b = *bar_for_output(o->output, NULL);
        if (b && b->l.viewport && !o->l.fscale) o->scale120 = b->l.scale120;
        osk.dirty = 1;
    }
    return 0;
}

/* Open/resize overlay o to logical (want_w, want_h) with exclusive zone excl,
 * and acquire its SHM frame when configured. */
static int overlay_begin_px(struct overlay *o, struct wl_output *out, uint32_t s120,
                            uint32_t want_w, uint32_t want_h, int32_t excl)
{
    if (!o->l.surf) {
        const struct wl_layer_ops *ops = &overlay_ops[o == &desktop_wait];
        const struct wl_layer_spec spec = { .ns = o->ns, .output = out, .anchors = o->anchor,
            .layer = o->below_windows ? ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM : ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
            .keyboard = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE,
            .exclusive = excl, .width = want_w, .height = want_h,
            .margin = { o->margin, o->margin, o->margin, o->margin },
            .flags = WL_LAYER_FRACTIONAL | (o->passive ? WL_LAYER_NO_INPUT : 0),
            .ops = ops, .arg = o };
        if (wl_layer_surface_open(&o->l, &layer_globals, &spec) < 0) return 0;
        if (o == &osk_ovl && !out && wl_proxy_add_dispatcher((struct wl_proxy *)o->l.surf, layer_surface_enter, ops, o) < 0)
            say("locachy-bar: cannot watch the on-screen keyboard's output");
        o->output = out;
        o->mapped = 0;
    } else {
        if (want_w != o->l.requested_w || want_h != o->l.requested_h) o->l.configured = o->mapped = 0;
        wl_layer_surface_resize(&o->l, want_w, want_h, excl);
    }
    if (o == modal_specs[visible_modal].overlay && view_bar()) view_keyboard(o);
    if (!o->l.configured) { if (display) wl_display_flush(display); return 0; }
    o->bw = wl_scale_pixels((int)o->l.w, s120);
    o->bh = wl_scale_pixels((int)o->l.h, s120);
    return o->bw > 0 && o->bh > 0 && bar_frame_begin(&o->frame, &o->l, o->bufs, o->bw, o->bh);
}

/* Ready to draw o, rows cells high and cols wide (0: as wide as the screen,
 * anchored left and right), on its pinned screen or the focused window's:
 * 1 with o's buffer to draw into, or 0
 * (its surface, or its new size, is asked for; drawn when configured). */
static int overlay_begin(struct overlay *o, int cols, int rows, uint32_t bg, struct ui_list *fit_list)
{
    if (!layer_globals.compositor || !layer_globals.layer_shell) return 0;
    struct wl_output *out;
    int sh;
    uint32_t s120 = overlay_prepare(o, &out, NULL, fit_list ? &sh : NULL);
    int row = text_px(s120 / 120.0);
    o->font = panel_font(row, 1);
    if (o->font) panel_font_size(o->font, &o->cw, &o->ch);
    else { o->cw = row / 2; o->ch = row; }
    if (fit_list) {
        int fit = panel_max_h(out, s120, sh, 4) / o->ch - rows;
        int vis = base_clamp(fit < 4 ? 4 : fit, fit_list->count > 0, fit_list->count);
        if (fit_list->area.rows != vis) {
            fit_list->area.rows = vis;
            ui_scroll_to_entry(fit_list->selected, fit_list->count, vis, &fit_list->top, fit_list->heading_of, fit_list->arg);
        }
        rows += vis;
    }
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

/* Evdev bindings are physical here, not dependent on the active XKB layout.
 * Scroll selection only for a keyboard move; hovering must not snap a list
 * already scrolled by the wheel. */
static int overlay_list_key(struct ui_list *list, int code, int page, int *dirty)
{
    static const int keys[] = {
        [KEY_UP] = K_UP, [KEY_DOWN] = K_DOWN, [KEY_HOME] = K_BOL, [KEY_END] = K_EOL,
        [KEY_PAGEUP] = K_PGUP, [KEY_PAGEDOWN] = K_PGDN,
    };
    if ((size_t)code >= G_N_ELEMENTS(keys) || !keys[code] || (!page && code != KEY_UP && code != KEY_DOWN)) return 0;
    struct ui_list nav = *list;
    nav.area.rows = 0;
    nav.page_rows = page;
    ui_list_step(&nav, &(struct ui_input){ .key = keys[code] });
    int old = list->selected, top = list->top, rows = list->area.rows;
    list->selected = nav.selected;
    if (rows && (old != nav.selected || old < top || old >= top + rows))
        ui_scroll_to_entry(nav.selected, list->count, rows, &list->top, list->heading_of, list->arg);
    *dirty |= old != nav.selected || top != list->top;
    return 1;
}

/* The input method's bar: shown only while composing, or for a notice. */
static void osk_refresh_ime(void)
{
    struct ime_menu menu;
    osk_set_ime(&osk, ime_mode_label(), ime_get_menu(&menu) ? &menu : NULL);
}

static void render_bot_bar(struct overlay *o);
static struct overlay ime_bar = {
    .ns = "locachy-ime", .render = render_bot_bar, .passive = 1,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
              ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};
static int bot_ime_shown;

static void render_bot_bar(struct overlay *o)
{
    char row1[512] = "", row2[512] = "";
    int ime_act = 0;
    if (osk.vis != OSK_HIDDEN) { /* the keyboard shows what is composed; ime_bar only toasts */
        osk_refresh_ime();
        if (osk.dirty) render_osk(&osk_ovl);
    } else {
        ime_act = ime_get_overlay(row1, row2, sizeof row1);
    }
    if (toast_expire >= 0 && uptime() >= toast_expire) toast_expire = -1;
    if (!ime_act && toast_expire < 0) {
        bot_ime_shown = 0;
        layer_destroy(&o->l, o, OVERLAY_HIDE);
        return;
    }
    int second_row = ime_act && row2[0];
    if (!overlay_begin(o, 0, 1 + second_row, ime_act ? OVL_BG : 0, NULL)) return;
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
static struct bar_kbd {
    int fd, layout;
    struct gamepad_state gp;
    uint8_t down[KEY_MAX + 1];
    uint8_t forwarded[KEY_MAX + 1]; /* layout + 1; 0: not passed on */
    uint8_t caps[KEY_MAX + 1]; /* Caps, including JIS Shift+Eisu, through release */
    uint8_t dropping; /* queue overflow: ignore events up to the next SYN_REPORT */
} kbds[MAX_KBDS];
static int nkbds;
static int grabbed, want_grab;
enum { GRAB_FROM_POLICY = -1 };
static void set_grab(int on);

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
        int i = 0;
        while (i < 4 && !strcmp(layouts[l].names[i], names[i] ? names[i] : "")) i++;
        if (i == 4) return l;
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
    struct layout fresh = { 0 };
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
    for (int i = 0; i < nkbds; i++) kbds[i].layout = kbds[i].gp.active ? 0 : layout_of(kbds[i].fd);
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

/* Serialize this layout's current modifiers; temporary OSK modifiers are
 * added to the depressed mask, and text typing can clear both held masks. */
static void layout_send_mods(struct layout *y, xkb_mod_mask_t extra, int clear_held, int force)
{
    xkb_mod_mask_t dep = (clear_held ? 0 : xkb_state_serialize_mods(y->st, XKB_STATE_MODS_DEPRESSED)) | extra;
    xkb_mod_mask_t lat = clear_held ? 0 : xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LATCHED);
    xkb_mod_mask_t lck = xkb_state_serialize_mods(y->st, XKB_STATE_MODS_LOCKED);
    xkb_layout_index_t grp = xkb_state_serialize_layout(y->st, XKB_STATE_LAYOUT_EFFECTIVE);
    if (!force && y->sent_valid && y->sent[0] == dep && y->sent[1] == lat && y->sent[2] == lck &&
        y->sent_group == grp) return;
    zwp_virtual_keyboard_v1_modifiers(y->vkbd, dep, lat, lck, grp);
    y->sent[0] = dep; y->sent[1] = lat; y->sent[2] = lck;
    y->sent_group = grp;
    y->sent_valid = 1;
}

enum layout_use { LAYOUT_PREPARE, LAYOUT_SELECT, LAYOUT_RESTORE };
static struct zwp_virtual_keyboard_v1 *layout_vkbd(int index, enum layout_use use)
{
    struct layout *l = &layouts[index];
    if (!l->st) return NULL;
    if (use == LAYOUT_RESTORE) l->keymap_sent = 0;
    if (!l->vkbd && vkbd_mgr && layer_globals.seat)
        l->vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkbd_mgr, layer_globals.seat);
    if (l->vkbd && !l->keymap_sent && l->keymap_fd >= 0) {
        zwp_virtual_keyboard_v1_keymap(l->vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, l->keymap_fd, (uint32_t)l->keymap_len);
        l->keymap_sent = 1;
        l->sent_valid = 0;
    }
    if (l->vkbd && use != LAYOUT_PREPARE) {
        layout_send_mods(l, 0, 0, index != active_layout);
        active_layout = index;
    }
    return l->vkbd;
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
            layout_vkbd(active_layout, LAYOUT_SELECT);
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
    if (!s || !s[0]) return;
    if (!text_vkbd) {
        say("locachy-bar: cannot type text: the text virtual keyboard is unavailable");
        return;
    }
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
        layout_send_mods(y, 0, 1, 1);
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
        if (fd < 0) {
            say("locachy-bar: cannot prepare a virtual keyboard text keymap: %s", strerror(errno));
            break;
        }
        zwp_virtual_keyboard_v1_keymap(text_vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)(len + 1));
        zwp_virtual_keyboard_v1_modifiers(text_vkbd, 0, 0, 0, 0);
        uint32_t t = (uint32_t)base_monotonic_ms();
        for (int i = 0; i < n; i++) {
            vkbd_key(text_vkbd, t, text_keys[i], VKBD_TAP);
        }
        wl_display_roundtrip(display);
        close(fd);
    }
    struct layout *y = &layouts[active_layout];
    if (epoch == input_epoch && y->st) {
        /* Restore the keymap and locks, not held modifiers from a candidate shortcut. */
        y->keymap_sent = 0;
        if (layout_vkbd(active_layout, LAYOUT_PREPARE)) layout_send_mods(y, 0, 1, 1);
    }
    wl_display_flush(display);
}

/* Evdev keyboard monitoring & EVIOCGRAB */
static int keys_down;
static int held_mods; /* KEYS_*; KEYS_ALTGR: right Alt where the layout makes it AltGr */

static void update_xkb_modifiers(void)
{
    struct xkb_state *st = layouts[cur_layout].st;
    held_mods = wl_xkb_effective_mods(st);
    if (st && xkb_state_mod_name_is_active(st, "Mod5", XKB_STATE_MODS_EFFECTIVE) > 0) held_mods |= KEYS_ALTGR;
}

/* The keyboard is the bar's in the input method's modes; in direct input too
 * while a keyboard types in a layout not the system's, else the compositor
 * would give it the system's; and while the launcher is up. */
static int grab_wanted(void)
{
    if (visible_modal != MODAL_NONE || again.pending) return 1;
    for (int i = 0; i < nkbds; i++) {
        if (kbds[i].layout != 0) return 1;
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
    for (int i = 0; i < nkbds; i++) {
        memset(kbds[i].down, 0, sizeof kbds[i].down);
        memset(kbds[i].caps, 0, sizeof kbds[i].caps);
        kbds[i].dropping = 0;
        gamepad_reset(&kbds[i].gp);
    }
    keys_down = 0;
    if (compose_st) xkb_compose_state_reset(compose_st);
    update_xkb_modifiers();
}

static int forward_key(int layout, uint32_t time, unsigned int code, int down)
{
    if (layout < 0 || layout >= nlayouts) return 0;
    struct layout *y = &layouts[layout];
    if (!y->st || !y->vkbd) return 0;
    if (!(down ? y->down[code]++ == 0 : y->down[code] && --y->down[code] == 0)) return 0;
    struct zwp_virtual_keyboard_v1 *k = layout_vkbd(layout, LAYOUT_SELECT);
    if (!k) return 0;
    vkbd_key(k, time, code, down ? VKBD_PRESS : VKBD_RELEASE);
    return 1;
}

/* A replacement list keeps surviving devices' queues and keys; new devices
 * start drained. n == -1 removes revoked or unplugged devices instead. */
static void reconcile_keyboards(const int *fds, int n)
{
    int alive[MAX_KBDS];
    if (n < 0) {
        n = 0;
        for (int i = 0; i < nkbds; i++) {
            int version;
            if (ioctl(kbds[i].fd, EVIOCGVERSION, &version) >= 0) alive[n++] = kbds[i].fd;
        }
        fds = alive;
    }
    struct bar_kbd old[MAX_KBDS];
    int nold = nkbds, changed = n != nold;
    memcpy(old, kbds, (size_t)nold * sizeof *old);
    nkbds = 0;
    for (int i = 0; i < n; i++) {
        int k, version, fd = fds[i];
        for (k = 0; k < nold; k++)
            if (old[k].fd >= 0 && (old[k].fd == fd ||
                (input_same(old[k].fd, fd) && ioctl(old[k].fd, EVIOCGVERSION, &version) >= 0))) break;
        if (nkbds == MAX_KBDS) { close(fd); continue; }
        if (k < nold) {
            kbds[nkbds++] = old[k];
            if (fd != old[k].fd) close(fd);
            old[k].fd = -1;
        } else {
            struct input_event ev;
            while (read(fd, &ev, sizeof ev) == sizeof ev) {}
            struct bar_kbd *kbd = &kbds[nkbds++];
            *kbd = (struct bar_kbd){ .fd = fd };
            gamepad_init_fd(&kbd->gp, fd);
            kbd->layout = kbd->gp.active ? 0 : layout_of(fd);
            changed = 1;
        }
    }
    uint32_t t = (uint32_t)base_monotonic_ms();
    for (int i = 0; i < nold; i++) if (old[i].fd >= 0) {
        if (!old[i].gp.active) for (int code = 1; code <= KEY_MAX; code++) {
            if (old[i].down[code]) feed_key(old[i].layout, code, 0);
            forward_key(old[i].forwarded[code] - 1, t, (unsigned int)code, 0);
        }
        close(old[i].fd);
    }
    update_xkb_modifiers();
    if (changed) {
        if (layouts[active_layout].vkbd) { layout_vkbd(active_layout, LAYOUT_RESTORE); wl_display_flush(display); }
        say("locachy-bar: watching %d lent input devices", nkbds);
        bar_draw.dirty = 1;
    }
    keys_down = 0;
    for (int i = 0; i < nkbds; i++) {
        for (int code = 1; code <= KEY_MAX; code++) keys_down += kbds[i].down[code];
        if (!kbds[i].gp.active) ioctl(kbds[i].fd, EVIOCGRAB, grabbed ? (void *)1 : NULL);
    }
    want_grab = grab_wanted();
    if (keys_down == 0 && active && grabbed != want_grab) set_grab(want_grab);
}

/* The seat owns the waiting state. This surface and any press that began on
 * it belong to exactly one generation; an update never reuses either. */
static uint64_t desktop_wait_generation;
static struct bar_rect desktop_wait_button;

static void render_desktop_wait(struct overlay *o);
static struct overlay desktop_wait = {
    .ns = "locachy-desktop-wait", .render = render_desktop_wait, .below_windows = 1,
};

static void render_desktop_wait(struct overlay *o)
{
    if (!active || !desktop_wait_generation) return;
    if (!o->pin) {
        /* Keep the chosen output until it goes away, even if a window gets
         * the focus. Without a focused window, prefer the oldest global. */
        o->pin = overlay_screen(o);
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
    int cols = 30, title_cols = base_utf8_cells(title, BASE_UTF8_TOLERANT), waiting_cols = base_utf8_cells(waiting, BASE_UTF8_TOLERANT);
    int button_cols = base_utf8_cells(close_label, BASE_UTF8_TOLERANT) + 4, hint_cols = base_utf8_cells(hint, BASE_UTF8_TOLERANT);
    const int widths[] = { title_cols, waiting_cols, button_cols, hint_cols };
    for (size_t i = 0; i < sizeof widths / sizeof *widths; i++) {
        if (widths[i] + 4 > cols) cols = widths[i] + 4;
    }
    if (!overlay_begin(o, cols, 8, OVL_BG, NULL)) return;

    int col = (cols - button_cols) / 2, row = 4;
    ovl_text(o, (cols - title_cols) / 2, 1, title, OVL_FG1, OVL_BG);
    ovl_text(o, (cols - waiting_cols) / 2, 2, waiting, OVL_FG2, OVL_BG);
    panel_fill(o->frame.px, o->bw, o->bh, o->bw, col * o->cw, row * o->ch, button_cols * o->cw, o->ch, TOAST_BG);
    ovl_text(o, col + 2, row, close_label, OVL_FG1, TOAST_BG);
    ovl_text(o, (cols - hint_cols) / 2, 6, hint, OVL_FG2, OVL_BG);

    /* Only the Close button takes pointer input. Use the same logical box
     * for hit testing, also during Wayland's implicit button grab. */
    desktop_wait_button = (struct bar_rect){
        .x0 = col * o->cw * o->l.w / o->bw, .y0 = row * o->ch * o->l.h / o->bh,
        .x1 = ((col + button_cols) * o->cw * o->l.w + o->bw - 1) / o->bw,
        .y1 = ((row + 1) * o->ch * o->l.h + o->bh - 1) / o->bh,
    };
    wl_layer_refresh_input(&o->l, 0);
    overlay_end(o);
}

static void desktop_wait_set(uint64_t generation)
{
    if (!active) generation = 0;
    if (desktop_wait_generation == generation) return;
    desktop_wait_generation = generation;
    desktop_wait_pressed = 0;
    desktop_wait_button = (struct bar_rect){ 0 };
    layer_destroy(&desktop_wait.l, &desktop_wait, OVERLAY_REBUILD);
    if (!generation) desktop_wait.pin = desktop_wait.output = NULL;
    else render_desktop_wait(&desktop_wait);
}

static int question_active(void)
{
    return modal_specs[visible_modal].overlay == &question || again.pending;
}

/* The overview is a separate Wayland client (also started by labwc), not a
 * foreign toplevel. Use the same runtime pid file and comm check it uses to
 * detect another instance, without signalling that process. */
static int desktop_wait_input(int close_requested)
{
    if (!active || keys_link < 0 || !desktop_wait_generation ||
        visible_modal == MODAL_LAUNCHER || question_active())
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
static int napp_states;
static void launcher_refresh_states(int remeasure);

static void app_states_query(void)
{
    if (keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "apps?", NULL });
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
        napp_states = 0;
        if (visible_modal == MODAL_LAUNCHER) launcher_refresh_states(0);
        reconcile_keyboards(NULL, 0);
        bar_locks = -1;
    } else if (strcmp(msg, "keys") == 0) {
        int had = nkbds;
        reconcile_keyboards(fds, n);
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
            napp_states = 0;
            char *cursor = msg + sizeof "apps", *f[3];
            while (napp_states < APP_STATES_MAX && base_tsv_next(&cursor, f, 3) >= 3) {
                if (base_valid_app_name(f[0], 0) && base_app_state_valid(f[1])) {
                    base_copy_z(app_states[napp_states].name, sizeof app_states[0].name, f[0]);
                    base_copy_z(app_states[napp_states++].state, sizeof app_states[0].state, f[1]);
                }
            }
            if (visible_modal == MODAL_LAUNCHER) launcher_refresh_states(0);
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
        if (active && nlayouts && layout_vkbd(active_layout, LAYOUT_SELECT)) wl_display_flush(display);
    }
}

/* Each layout's keys passed on, released; its modifiers none but the locks
 * (labwc takes a virtual keyboard's locks as the seat's); the seat's layout
 * last, so that the seat keeps it. */
static void clear_virtual_keys(void)
{
    for (int i = 0; i < nkbds; i++) memset(kbds[i].forwarded, 0, sizeof kbds[i].forwarded);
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
    on = on && active; /* a configuration reload never acquires a released seat */
    if (!on) clear_virtual_keys();
    if (grabbed != on) {
        for (int i = 0; i < nkbds; i++) if (!kbds[i].gp.active) ioctl(kbds[i].fd, EVIOCGRAB, on ? (void *)1 : NULL);
        grabbed = on;
    }
}

/* Consumed keys while grabbing (Chinese IME via zwp_input_method_v2, launcher,
 * volume/brightness) do not reach labwc's input handlers; report activity so
 * the compositor's idle-lock and blank timers wake and reset. */
static void report_activity(int consumed)
{
    static uint32_t last;
    if (keys_link < 0 || !active || (!grabbed && !consumed)) return;
    uint32_t now = (uint32_t)base_monotonic_ms();
    if (last && now - last < 2000) return;
    last = now ? now : 1;
    control_send(keys_link, "activity", 8, NULL, 0);
}


enum { SEAT_RELEASE = 1, SEAT_TAKE = 2, BAR_RELOAD = 4 };
static _Atomic unsigned signal_events;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal state must be lock-free");

static void record_keyboard_signal(int sig)
{
    int saved = errno;
    if (sig == SIGHUP) atomic_fetch_or(&signal_events, BAR_RELOAD);
    else if (sig == SIGUSR1) atomic_fetch_or(&signal_events, SEAT_TAKE);
    else {
        unsigned previous = atomic_load(&signal_events);
        while (!atomic_compare_exchange_weak(&signal_events, &previous, (previous & BAR_RELOAD) | SEAT_RELEASE)) {}
    }
    if (write(wake_pipe[1], "", 1) < 0) {} /* EAGAIN: the loop is already awake. */
    errno = saved;
}

enum signal_setup { SEAT_SIGNALS_REGISTER, SEAT_SIGNALS_UNBLOCK };
/* Pending take+release across exec have no order; prefer take so an active
 * seat keeps receiving input. */
static int keyboard_signals_setup(enum signal_setup step)
{
    if (step == SEAT_SIGNALS_REGISTER) {
        const int signals[] = { SIGUSR2, SIGUSR1, SIGHUP };
        sigemptyset(&seat_signals);
        for (size_t i = 0; i < sizeof signals / sizeof *signals; i++) sigaddset(&seat_signals, signals[i]);
        const struct sigaction action = { .sa_handler = record_keyboard_signal, .sa_mask = seat_signals, .sa_flags = SA_RESTART };
        if (sigprocmask(SIG_BLOCK, &seat_signals, NULL) < 0 || pipe2(wake_pipe, O_NONBLOCK | O_CLOEXEC) < 0) goto fail;
        for (size_t i = 0; i < sizeof signals / sizeof *signals; i++)
            if (sigaction(signals[i], &action, NULL) < 0) goto fail;
        return 1;
    }
    sigset_t pending;
    if (sigpending(&pending) == 0) {
        if (sigismember(&pending, SIGUSR1) && sigismember(&pending, SIGUSR2)) {
            sigemptyset(&pending);
            sigaddset(&pending, SIGUSR2);
            int sig, error = sigwait(&pending, &sig);
            if (error) { errno = error; goto fail; }
            record_keyboard_signal(sig);
        }
        if (sigprocmask(SIG_UNBLOCK, &seat_signals, NULL) == 0) return 1;
    }
fail:
    say(step == SEAT_SIGNALS_REGISTER ? "locachy-bar: cannot register seat signals: %s" :
        "locachy-bar: cannot receive seat signals: %s", strerror(errno));
    return 0;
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
    int from_isolated, from_archive;
    char target[4096], type[128], from[OPEN_NAME];
    struct base_open_choice options;
} choose = { .client = -1 };
static void render_chooser(struct overlay *o);
static struct overlay question = { .ns = "locachy-open", .render = render_chooser };
#define CH_COLS 72
#define CH_ROW_FIRST 2
static struct ui_list choices = { .area = { .row = CH_ROW_FIRST } };

#ifndef BAR_SOCKET
#define BAR_SOCKET "/run/user/0/locachy-bar.sock"
#endif
static int bar_fd = -1;
/* Separate bounded queues so public open requests cannot occupy the tray's
 * slots. A client must send its first packet within the protocol's wait window. */
#define BAR_PENDING 16
enum bar_channel { BAR_OPEN, BAR_TRAY, BAR_SEAT, BAR_CHANNEL_COUNT };
struct bar_peer { int fd; int64_t until; };
static struct bar_peer pending[BAR_SEAT][BAR_PENDING];

/* Descriptors retained during in-place exec; a path marks a listener. */
static const struct { const char *env, *path; mode_t mode; int *fd; int request_ms; } bar_channels[] = {
    [BAR_OPEN] = { "LOCACHY_BAR_OPEN_FD", OPEN_SOCKET, 0666, &open_fd, 500 },
    [BAR_TRAY] = { "LOCACHY_BAR_FD", BAR_SOCKET, 0600, &bar_fd, 100 },
    [BAR_SEAT] = { "LOCACHY_BAR_KEYS", NULL, 0, &keys_link, 0 },
};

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

/* Adopt the input link and lent devices after XKB is ready. */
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
    if (n) reconcile_keyboards(fds, n);
    const char *locks = getenv("LOCACHY_BAR_LOCKS");
    if (n && locks && *locks) { /* the previous image's: layout_vkbd gives them to labwc */
        bar_locks = atoi(locks) & (KEYS_LOCK_CAPS | KEYS_LOCK_NUM);
        layouts_take_locks(bar_locks, -1);
    }
    unsetenv("LOCACHY_BAR_LOCKS");
}

/* Publish readiness only after the initial bar surfaces have been requested. */
static void bar_listen(void)
{
    for (size_t i = 0; i < G_N_ELEMENTS(bar_channels); i++) {
        if (!bar_channels[i].path) continue;
        const char *value = getenv(bar_channels[i].env);
        int fd = value && *value ? atoi(value) : -1, listening = 0;
        unsetenv(bar_channels[i].env);
        struct sockaddr_un address;
        socklen_t length = sizeof address, size = sizeof listening;
        if (fd >= 3 && fcntl(fd, F_SETFD, FD_CLOEXEC) >= 0) {
            if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &size) == 0 && listening &&
                getsockname(fd, (struct sockaddr *)&address, &length) == 0 && address.sun_family == AF_UNIX &&
                strncmp(address.sun_path, bar_channels[i].path, sizeof address.sun_path) == 0 && access(bar_channels[i].path, F_OK) == 0) {
                bar_inherited++;
                *bar_channels[i].fd = fd;
                continue;
            }
            close(fd);
        }
        if (bar_channels[i].fd == &open_fd) { mkdir("/run/locachy", 0755); mkdir(OPEN_DIR, 0755); }
        fd = base_unix_listen(bar_channels[i].path, SOCK_SEQPACKET | SOCK_NONBLOCK, bar_channels[i].mode);
        if (fd < 0) say("locachy-bar: cannot listen on %s: %s", bar_channels[i].path, strerror(errno));
        *bar_channels[i].fd = fd;
    }
}

static void osk_config_reload(void);

enum exec_check { EXEC_DISPLAY, EXEC_REPLACEMENT };
static int exec_ready(enum exec_check check);

static int keyboard_signals(void)
{
    char wake[128];
    for (;;) {
        ssize_t n = read(wake_pipe[0], wake, sizeof wake);
        if (n > 0 || (n < 0 && errno == EINTR)) continue;
        if (n < 0 && errno == EAGAIN) break;
        say("locachy-bar: cannot read seat signals: %s", n < 0 ? strerror(errno) : "pipe closed");
        return 0;
    }
    unsigned events = atomic_exchange(&signal_events, 0);
    for (unsigned event = SEAT_RELEASE; event <= BAR_RELOAD; event <<= 1) {
        if (!(events & event)) continue;
        if (event == SEAT_RELEASE) {
            active = 0;
            if (pointer_bar) corner_refresh();
            set_grab(0);
            reset_keyboard_state();
            /* Acknowledge as soon as the devices have been released. */
            if (keys_link >= 0) {
                char msg[16];
                int len = bar_locks >= 0 ? snprintf(msg, sizeof msg, "locks%c%d", 0, bar_locks) :
                          snprintf(msg, sizeof msg, "released");
                control_send(keys_link, msg, (size_t)len, NULL, 0);
            }
            desktop_wait_set(0);
            modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 });
            bar_draw.dirty |= desktop_seen(); /* a question or notification goes on in the view */
            continue;
        }
        int hup = event == BAR_RELOAD, resumed = event == SEAT_TAKE;
        if (resumed) active = 1;
        if (hup) {
            (void)exec_ready(EXEC_REPLACEMENT); /* bar_exec, once nothing is shown */
            osk_config_reload();
            if (visible_modal == MODAL_QUICK) status_changed();
            if (visible_modal == MODAL_NOTES) notes_center_ovl.dirty = 1;
        }
        reset_keyboard_state();
        base_language_reload();
        ime_reload(); /* Chinese Pinyin installed or removed (settings) */
        panel_fonts_reload(); /* and the CJK fonts it requires */
        keys_reload(); /* also invalidates gamepad_nav on SIGHUP */
        ime_width_reload();
        init_xkb();
        if (bar_locks >= 0) layouts_take_locks(bar_locks, -1); /* the new layouts keep the locks */
        if (active) layout_vkbd(active_layout, LAYOUT_RESTORE);
        if (resumed && keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "desktop-wait?", NULL });
        if (hup && theme_reload && theme_reload()) {
            for (size_t i = 0; i < G_N_ELEMENTS(overlays); i++) if (overlays[i]->l.surf) overlays[i]->render(overlays[i]);
            if (corner_glow.layer.surf) corner_glow_draw(&corner_glow.layer, NULL);
        }
        for (struct bar *b = bars; b; b = b->next) b->last_hash_valid = 0;
        bar_draw.dirty = 1;
        want_grab = grab_wanted();
        set_grab(want_grab);
    }
    return 1;
}

/* Labwc does not bind key_ime_width_cn: these keys type as usual outside
 * Chinese mode, and match the first level of the typing keyboard's layout. */
static int width_key(int l, int code)
{
    struct layout *y = &layouts[l];
    xkb_keycode_t key = (xkb_keycode_t)code + 8;
    const xkb_keysym_t *syms = NULL;
    int n = y->st ? xkb_keymap_key_get_syms_by_level(y->map, key, xkb_state_key_get_layout(y->st, key), 0, &syms) : 0;
    return n == 1 && ime_width_match(syms[0], held_mods & ~KEYS_ALTGR);
}

static void notice(const char *msg)
{
    base_copy_z(toast_msg, sizeof toast_msg, msg);
    toast_expire = uptime() + 0.8;
    render_bars(); /* the input method mode */
    render_bot_bar(&ime_bar);
    wl_display_flush(display);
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

static int bar_needs_own_tor(const char *name)
{
    char events[PATH_MAX + 128];
    snprintf(events, sizeof events, app_events_path, LAUNCH_CGROUP_ROOT, name);
    return own_tor_needed(LAUNCH_CONF_DIR, events, name);
}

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
    char *argv[] = { "locachy-app", client >= 0 ? "open" : "again", (char *)name, (char *)target, NULL, NULL };
    if (own_tor) {
        argv[2] = "--own-tor";
        argv[3] = (char *)name;
        argv[4] = (char *)target;
    }
    int status = 0;
    int rc = start_detached(BAR_APP_COMMAND, argv, dest, 1, &status);
    int error = rc < 0 ? errno : EIO;
    base_close(out);
    int failed = rc < 0 || status != 0;
    if (client < 0) {
        if (failed) say("locachy-bar: %s: cannot start the program again: %s", name, strerror(error));
        return;
    }
    if (failed) {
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
    char names[CHOICES][OPEN_NAME] = { "" };
    int count = type ? open_candidates(type, names, CHOICES) : open_containers(names, CHOICES);
    return base_text_index(names, sizeof names[0], count, name) >= 0;
}

static int is_host_or_program(const char *name)
{
    return (name && !strncmp(name, OPEN_PROGRAM, sizeof OPEN_PROGRAM - 1)) || open_host(name);
}

/* Launch a host program or container for choose.target (user_picked: explicit choice/rule). */
static void deliver(int client, const char *name, int user_picked)
{
    char spec[256], *argv[16], why[512];
    int words = open_program(name, choose.target, spec, sizeof spec, argv, 16);
    if (!words && !opens_type(name, NULL)) { answer(client, "error there is no container %s", name); return; }
    if ((words || !user_picked) && !opens_type(name, choose.type)) {
        say("locachy-bar: refused %s (%s) from %s with %s: it does not open that", choose.target, choose.type, choose.from, name);
        answer(client, "error %s does not open files of this type", name);
        return;
    }
    if (words) {
        char real[PATH_MAX];
        const char *bn = strrchr(argv[0], '/');
        const struct base_native_program *native = words == 2 && bn ? base_native_find(bn + 1) : NULL;
        if (native && (native->target != BASE_NATIVE_FILE || strcmp(native->binary, argv[0]))) native = NULL;
        if (!open_credentials(client, 1)) return;
        int shared = choose.target[0] != '/' || open_shared_resolve(choose.target, real, why, sizeof why), preview = 0;
        if (shared && choose.target[0] == '/') base_copy_z(choose.target, sizeof choose.target, real);
        if (!shared && choose.from_archive && native && strcmp(native->program, "archive") != 0) {
            char home[PATH_MAX], dirs[256], base[PATH_MAX], canonical[PATH_MAX];
            struct stat st;
            open_user_dirs(home, sizeof home, dirs, sizeof dirs);
            int n = home[0] && realpath(home, canonical) ? snprintf(base, sizeof base, "%s/" ARCHIVE_PREVIEW_DIR "/", canonical) : -1;
            preview = n > 0 && n < (int)sizeof base && realpath(choose.target, real) &&
                      strncmp(real, base, (size_t)n) == 0 && stat(real, &st) == 0 && S_ISREG(st.st_mode) &&
                      base_native_validate(native, real, 0);
        }
        int window = shared && native && choose.target[0] == '/';
        int error = window && !base_native_validate(native, choose.target, 1) ? errno : 0;
        open_credentials(client, 0);
        if (!shared && !preview) answer(client, "error %s", why);
        else if (error) answer(client, "error cannot open target: %s", strerror(error));
        else if (preview || window) {
            say("locachy-bar: open %s (%s) from %s with %s in a window", choose.target, choose.type, choose.from, name);
            seat_open(SEAT_WINDOW, native->program, preview ? real : choose.target);
            answer(client, "ok %s", name);
        } else if (open_in_home(name, choose.target) < 0) answer(client, "error cannot ask home to open it%s", "");
        else {
            say("locachy-bar: open %s (%s) from %s with %s in home", choose.target, choose.type, choose.from, name);
            kill(getppid(), SIGUSR1);
            answer(client, "ok home%s", "");
        }
        return;
    }
    if (choose.target[0] == '/' && (choose.from_isolated || !open_host(name))) {
        char real[PATH_MAX];
        if (!open_credentials(client, 1)) return;
        int shared = open_shared_resolve(choose.target, real, why, sizeof why);
        open_credentials(client, 0);
        if (!shared) { answer(client, "error %s", why); return; }
        base_copy_z(choose.target, sizeof choose.target, real);
    }
    if (bar_needs_own_tor(name))
        modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = client, .name = name, .target = choose.target });
    else deliver_app(client, name, choose.target, 0);
}

enum { CH_BUTTON_WIDTH = CH_COLS / 3 };
static const struct { int key, col; } question_buttons[] = {
    { KEY_ENTER, 1 }, { KEY_A, CH_BUTTON_WIDTH + 1 }, { KEY_ESC, 2 * CH_BUTTON_WIDTH + 1 },
};

static void render_chooser(struct overlay *o)
{
    int warning = visible_modal == MODAL_WARNING;
    int row = warning ? 6 : CH_ROW_FIRST + choices.count + 1;
    int rows = row + (warning ? 1 : 2);
    if (!overlay_begin(o, CH_COLS, rows, OVL_BG, NULL)) return;
    char line[256], cut[160];
    const char *base = strrchr(choose.target, '/'), *confirm, *middle = NULL;
    if (warning) {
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
        int first, end;
        ui_list_visible(&choices, &first, &end);
        for (int i = first; first >= 0 && i < end; i++) {
            int sel = i == choices.selected, r = choices.area.row + i - choices.top, more = !choose.options.all && i == choices.count - 1;
            if (sel) panel_fill(o->frame.px, o->bw, o->bh, o->bw, 0, r * o->ch, o->bw, o->ch, OVL_SEL);
            if (more) snprintf(line, sizeof line, " %2d  %s", i + 1, _("Other container..."));
            else {
                const struct base_open_candidate *item = &choose.options.items[i];
                char label[160];
                base_copy_z(label, sizeof label, item->label);
                panel_text_fit(cut, sizeof cut, label, 52 * o->cw, o->font);
                int pad = 52 - (o->cw > 0 ? panel_text_width(cut, o->font) / o->cw : 0);
                snprintf(line, sizeof line, " %2d  %s%*s %s ", i + 1, cut, pad > 0 ? pad : 0, "",
                         choose.options.rule == OPEN_RULE_CONTAINER && choose.options.preferred &&
                         !strcmp(choose.options.preferred, item->name) ? _("default") : "");
            }
            ovl_text(o, 0, r, line, more && !sel ? OVL_FG2 : OVL_FG1, sel ? OVL_SEL : OVL_BG);
        }
        /* TRANSLATORS: Enter, A and Esc are keys; keep them. */
        confirm = _("Enter: open");
        middle = _("A: always use it");
    }
    const char *labels[] = { confirm, middle, _("Esc: cancel") };
    for (size_t i = 0; i < G_N_ELEMENTS(question_buttons); i++) {
        if (!labels[i]) continue;
        int col = question_buttons[i].col;
        int hovered = question_hover_key == question_buttons[i].key;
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
    int count, hover, top, height;
};
static struct note_hit_list popup_hits = { .hover = -1 }, center_hits = { .hover = -1 };

static void render_notes(struct overlay *o);
static struct overlay notes_ovl = {
    .ns = "locachy-notes", .render = render_notes, .margin = 8,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};
static struct overlay notes_center_ovl = {
    .ns = "locachy-notes-center", .render = render_notes, .margin = 6,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

static int notes_stats(int *unread, int *critical, int host_only)
{
    int popups = 0, u = 0, c = 0;
    for (int i = 0; i < nnotes; i++) {
        const struct note *n = &notes[i];
        if (host_only && n->container[0]) continue;
        popups += n->popup != 0;
        u += n->unread != 0;
        c |= n->urgency == 2 && (n->popup || n->unread);
    }
    if (unread) *unread = u;
    if (critical) *critical = c;
    return popups;
}

static void note_signal(const struct note *n, uint32_t reason, const char *action)
{
    if (!n->live || (!reason && (!action || !*action))) return;
    struct tray *t = n->container[0] ? tray_find(n->container, NULL) : &host_notes;
    if (!t || !t->conn) return;
    g_dbus_connection_emit_signal(t->conn, NULL, NOTES_PATH, NOTES_NAME,
        reason ? "NotificationClosed" : "ActionInvoked",
        reason ? g_variant_new("(uu)", n->id, reason) : g_variant_new("(us)", n->id, action), NULL);
}

static void notes_redraw(int entries_changed)
{
    if (entries_changed) {
        center_hits.count = popup_hits.count = 0;
        center_hits.hover = popup_hits.hover = -1;
    }
    bar_draw.dirty = 1;
    render_notes(&notes_ovl);
    if (visible_modal == MODAL_NOTES) notes_center_ovl.dirty = 1;
}

/* Remove entry i from history/popups; reason: 1 expired, 2 dismissed, 3 closed
 * by its program, 0 silent drop. action_key invokes ActionInvoked before close. */
static void note_remove(int i, uint32_t reason, const char *action_key)
{
    if (i < 0 || i >= nnotes) return;
    struct note n = notes[i];
    nnotes--;
    memmove(&notes[i], &notes[i + 1], (size_t)(nnotes - i) * sizeof notes[0]);
    if (action_key) {
        char safe_action[64];
        log_sanitize(safe_action, sizeof safe_action, action_key);
        say("locachy-bar: %s: notification %u action %s", n.container, n.id, safe_action);
        note_signal(&n, 0, action_key);
        if (n.container[0]) {
            struct window *w = latest_container_window(n.container);
            if (!w) tray_activation_step(n.container);
            else {
                wl_toplevel_activate(&w->tl, layer_globals.seat);
                if (display) wl_display_flush(display);
            }
        }
    }
    note_signal(&n, reason, NULL);
    notes_redraw(1);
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
    struct tray *t = tray_find(NULL, conn);
    (void)sender; (void)path; (void)iface; (void)data;
    int notify = strcmp(method, "Notify") == 0;
    if (t && (notify || strcmp(method, "CloseNotification") == 0)) {
        uint32_t replaces;
        g_variant_get_child(params, notify ? 1 : 0, "u", &replaces);
        int at = 0;
        while (at < nnotes && (notes[at].id != replaces || !notes[at].live || strcmp(notes[at].container, t->name)))
            at++;
        if (!notify) {
            if (at < nnotes) note_remove(at, 3, NULL);
            g_dbus_method_invocation_return_value(inv, NULL);
            return;
        }
        int from_container = t != &host_notes;
        if (from_container) {
            double now = uptime();
            if (t->note_window_start <= 0 || now - t->note_window_start >= NOTE_RATE_WINDOW_S) {
                t->note_window_start = now;
                t->note_window_count = 0;
            }
            if (++t->note_window_count > NOTE_RATE_BURST) {
                g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_LIMITS_EXCEEDED,
                                                      "notification rate limit exceeded");
                return;
            }
        }
        const char *app, *icon, *summary, *body, *key, *label;
        int32_t timeout;
        guchar urgency = 1;
        g_autoptr(GVariant) actions = NULL, hints = NULL;
        g_variant_get(params, "(&su&s&s&s@as@a{sv}i)", &app, &replaces, &icon, &summary, &body, &actions, &hints, &timeout);
        struct note n = { 0 };
        GVariantIter iter;
        g_variant_iter_init(&iter, actions);
        while (g_variant_iter_next(&iter, "&s", &key)) {
            n.has_default |= strcmp(key, "default") == 0;
            if (!g_variant_iter_next(&iter, "&s", &label)) break;
            if (!*key || !*label || !strcmp(key, "default") || n.nactions == NOTE_MAX_ACTIONS) continue;
            struct note_action *action = &n.actions[n.nactions++];
            base_copy_z(action->key, sizeof action->key, key);
            base_copy_z(action->label, sizeof action->label, label);
        }
        g_variant_lookup(hints, "urgency", "y", &urgency);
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
        n.popup = (!notes_dnd || n.urgency == 2) && visible_modal != MODAL_NOTES;
        n.unread = visible_modal != MODAL_NOTES;
        n.id = replaces;
        if (at == nnotes) {
            n.id = next_note++;
            next_note += next_note == 0;
            int candidates[2] = { -1, -1 }, cont_count = 0;
            for (int k = nnotes - 1; k >= 0; k--) {
                const struct note *entry = &notes[k];
                if (from_container && !entry->container[0]) continue;
                int same = from_container && !strcmp(entry->container, t->name);
                cont_count += same;
                for (int i = 0; i <= same; i++)
                    if (candidates[i] < 0 || (entry->urgency < 2 && notes[candidates[i]].urgency >= 2))
                        candidates[i] = k;
            }
            /* A container may evict only container entries; prefer its own when at its cap. */
            if (cont_count >= NOTE_MAX_PER_CONTAINER) at = candidates[1];
            else if (nnotes < NOTE_HISTORY) nnotes++;
            else if ((at = candidates[0]) < 0) {
                g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_LIMITS_EXCEEDED,
                                                      "notification history reserved for host");
                return;
            }
        }
        if (at > 0) memmove(&notes[1], &notes[0], (size_t)at * sizeof notes[0]);
        notes[0] = n;
        /* Oldest eligible popup wins ties. Containers cannot displace host popups. */
        int popups = 0, demote = -1, best = 6;
        for (int k = nnotes - 1; k >= 0; k--) {
            const struct note *entry = &notes[k];
            if (!entry->popup) continue;
            popups++;
            int host = !entry->container[0];
            if (host && from_container) continue;
            int rank = 3 * host + (entry->urgency == 2 ? 2 : entry->time == 0);
            if (rank < best) { demote = k; best = rank; }
        }
        if (popups > NOTES && demote >= 0) {
            notes[demote].popup = 0;
            notes[demote].shown_at = 0;
        }
        t->notified = 1;
        char safe_app[64];
        log_sanitize(safe_app, sizeof safe_app, app);
        say("locachy-bar: %s: notification %u from %s", t->name, n.id, safe_app);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", n.id));
        notes_redraw(1);
    } else if (strcmp(method, "GetCapabilities") == 0) {
        static const gchar *const caps[] = { "body", "body-markup", "actions", "persistence", NULL };
        g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
    } else if (strcmp(method, "GetServerInformation") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(ssss)", "locachy-bar", "LOCachy", "1", "1.2"));
    } else {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "no method %s", method);
    }
}

/* Its bus is going: clear its live popups and mark retained history non-live. */
static void dbus_closed(GDBusConnection *conn, gboolean remote, GError *error, gpointer data)
{
    (void)remote; (void)error;
    struct tray *t = data ? data : tray_find(NULL, conn);
    if (!t) return;
    if (!data && t != &host_notes) say("locachy-bar: the bus of %s closed", t->name);
    dbus_exports(t, 0);
    t->notified = 0;
    for (int i = nnotes - 1; i >= 0; i--) {
        if (strcmp(notes[i].container, t->name) == 0) {
            notes[i].live = notes[i].popup = 0;
            notes[i].shown_at = 0;
        }
    }
    notes_redraw(0);
    item_gone(conn, NULL, t);
    g_clear_object(&t->conn);
    t->generation = 0;
    t->retry_at = uptime() + 1.0;
}

static void note_hit_add(struct note_hit_list *hl, int x0, int y0, int x1, int y1,
                         enum note_hit_kind kind, int note_idx, int action_idx)
{
    if (!hl) return;
    y0 = base_clamp(y0, 0, hl->height) + hl->top;
    y1 = base_clamp(y1, 0, hl->height) + hl->top;
    if (x0 < x1 && y0 < y1 && hl->count < NOTE_HITS_MAX)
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
        char chunk[512];
        if (count == max_lines - 1) {
            base_copy_z(chunk, sizeof chunk, p);
            for (char *c = chunk; *c; c++) if (*c == '\n') *c = ' ';
            panel_text_fit(out[count++], 256, chunk, max_w, f);
            break;
        }
        size_t copy = strcspn(p, "\n");
        if (copy >= sizeof chunk) copy = sizeof chunk - 1;
        memcpy(chunk, p, copy);
        chunk[copy] = '\0';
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

/* Two-pass compact card layout and painter (px == NULL measures height only). */
static int note_card_paint(struct note *n, int idx, uint32_t *px, int bw, int bh,
                           int ox, int oy, int card_w, int cw, int ch,
                           const struct panel_font *freg, const struct panel_font *fbold,
                           int in_center, struct note_hit_list *hl, const struct note_hit *hovered)
{
    int pad_x = cw > 4 ? cw : 4, pad_y = ch / 3 > 3 ? ch / 3 : 3, gap = ch / 6 > 1 ? ch / 6 : 1;
    int stripe = n->urgency == 2 || (in_center && n->unread), inner_x = ox + pad_x + (stripe ? 4 : 0);
    int inner_w = card_w - (inner_x - ox) - pad_x < 4 * cw ? 4 * cw : card_w - (inner_x - ox) - pad_x;
    char src[160], slines[2][256], blines[4][256];
    if (!n->container[0]) base_copy_z(src, sizeof src, n->app[0] ? n->app : _("System"));
    else if (!n->app[0] || strcasestr(n->container, n->app)) base_copy_z(src, sizeof src, n->container);
    else if (strcasestr(n->app, n->container)) base_copy_z(src, sizeof src, n->app);
    else snprintf(src, sizeof src, "%s \xc2\xb7 %s", n->container, n->app);

    int nsum = n->summary[0] && strcasecmp(n->summary, src) ? note_wrap_lines(n->summary, inner_w, fbold, 2, slines) : 0;
    int nbod = n->body[0] ? note_wrap_lines(n->body, inner_w, freg, 4, blines) : 0;
    int btn_h = ch + 4, meta_y = oy + pad_y, y = meta_y + ch;
    if (nsum) y += gap + nsum * ch;
    if (nbod) y += gap + nbod * ch;
    int act_y = y + gap;
    if (n->nactions > 0) y = act_y + btn_h;
    int card_h = y + pad_y - oy;
    if (!px) return card_h;

    uint32_t bg = in_center ? theme_argb(THEME_SURFACE, 0xFF1C2836u) : OVL_BG, border = NOTE_LINE;
    int card_hi = hovered && hovered->kind == NOTE_HIT_CARD && hovered->note_idx == idx;
    panel_fill(px, bw, bh, bw, ox, oy, card_w, card_h, bg);
    wl_draw_round_rect(px, bw, bh, ox, oy, card_w, card_h, 0, 1, card_hi ? WIN_ON : border);
    if (stripe) panel_fill(px, bw, bh, bw, ox + 1, oy + 1, 3, card_h - 2,
                           n->urgency == 2 ? theme_argb(THEME_WARNING, 0xFFFFD17Au) : WIN_ON);

    int close_w = cw * 3, close_x = ox + card_w - pad_x - close_w;
    int close_hi = hovered && hovered->kind == NOTE_HIT_CLOSE && hovered->note_idx == idx;
    uint32_t xbg = close_hi ? WIN_ON : bg, xfg = close_hi ? WIN_ON_FG : NOTE_DIM;
    panel_fill(px, bw, bh, bw, close_x, meta_y, close_w, ch, xbg);
    panel_text(px, bw, bh, bw, close_x + cw, meta_y, "x", xfg, xbg, fbold);
    note_hit_add(hl, close_x - 2, meta_y - 2, close_x + close_w + 2, meta_y + ch + 2, NOTE_HIT_CLOSE, idx, 0);

    char tbuf[16] = "";
    struct tm tm_buf;
    if (n->wall && localtime_r(&n->wall, &tm_buf)) strftime(tbuf, sizeof tbuf, "%H:%M", &tm_buf);
    int time_w = tbuf[0] ? panel_text_width(tbuf, freg) : 0, time_x = close_x - (time_w ? time_w + cw : 0);
    if (tbuf[0] && time_x > inner_x + 4 * cw) panel_text(px, bw, bh, bw, time_x, meta_y, tbuf, NOTE_DIM, bg, freg);
    int src_room = (time_w ? time_x - cw : close_x - cw) - inner_x;
    if (src_room > 0) {
        char fit[160];
        panel_text_fit(fit, sizeof fit, src, src_room, freg);
        panel_text(px, bw, bh, bw, inner_x, meta_y, fit, OVL_FG2, bg, freg);
    }
    int cy = meta_y + ch;
    if (nsum) { cy += gap; for (int k = 0; k < nsum; k++, cy += ch) panel_text(px, bw, bh, bw, inner_x, cy, slines[k], OVL_FG1, bg, fbold); }
    if (nbod) { cy += gap; for (int k = 0; k < nbod; k++, cy += ch) panel_text(px, bw, bh, bw, inner_x, cy, blines[k], NOTE_TEXT, bg, freg); }
    for (int k = 0, ax = inner_x; k < n->nactions; k++) {
        int aw = panel_text_width(n->actions[k].label, freg) + 2 * cw;
        if (ax + aw > ox + card_w - pad_x) aw = ox + card_w - pad_x - ax;
        if (aw < 3 * cw) break;
        int hi = hovered && hovered->kind == NOTE_HIT_ACTION && hovered->note_idx == idx && hovered->action_idx == k;
        uint32_t abg = hi ? WIN_ON : WIN_BG, afg = hi ? WIN_ON_FG : OVL_FG1;
        char fit[64];
        panel_text_fit(fit, sizeof fit, n->actions[k].label, aw - cw, freg);
        panel_fill(px, bw, bh, bw, ax, act_y, aw, btn_h, abg);
        wl_draw_round_rect(px, bw, bh, ax, act_y, aw, btn_h, 0, 1, border);
        panel_text(px, bw, bh, bw, ax + (aw - panel_text_width(fit, freg)) / 2, act_y + 2, fit, afg, abg, freg);
        note_hit_add(hl, ax, act_y, ax + aw, act_y + btn_h, NOTE_HIT_ACTION, idx, k);
        ax += aw + cw / 2 + 2;
    }
    /* Card body hit goes after buttons so close/action rects win first. */
    note_hit_add(hl, ox, oy, ox + card_w, oy + card_h, NOTE_HIT_CARD, idx, 0);
    return card_h;
}

/* The room below the bar for a panel with this margin, in buffer pixels. */
static int panel_max_h(struct wl_output *out, uint32_t s120, int sh, int margin)
{
    const struct bar *ob = *bar_for_output(out, NULL);
    int bar_h = (int)bar_height(s120, bar_rows(ob));
    int avail_h = sh - bar_h - 2 * margin;
    if (avail_h < 60) avail_h = sh > bar_h ? sh - bar_h : sh;
    return wl_scale_pixels(avail_h, s120);
}

static void render_notes(struct overlay *o)
{
    int center = o == &notes_center_ovl, sw, sh;
    struct note_hit_list *hits = center ? &center_hits : &popup_hits;
    if (!desktop_seen() || !layer_globals.compositor || !layer_globals.layer_shell ||
        (center ? visible_modal != MODAL_NOTES : visible_modal == MODAL_NOTES || !notes_stats(NULL, NULL, 0))) {
        hits->count = 0; hits->hover = -1;
        layer_destroy(&o->l, o, OVERLAY_HIDE);
        return;
    }
    struct wl_output *out = NULL;
    uint32_t s120 = overlay_prepare(o, &out, &sw, &sh);
    int want = wl_scale_pixels(14, s120), cw = want / 2 > 4 ? want / 2 : 4, ch = want > 8 ? want : 8;
    const struct panel_font *freg = panel_font(want, 0), *fbold = panel_font(want, 1);
    if (!fbold) fbold = freg;
    if (!freg) freg = fbold;
    if (freg) panel_font_size(freg, &cw, &ch);
    o->font = freg; o->cw = cw; o->ch = ch;
    int pad = center ? wl_scale_pixels(10, s120) : 0, gap = wl_scale_pixels(6, s120), hdr_h = ch + pad;
    int max_lw = sw > 2 * o->margin + (center ? 0 : 80) ? sw - 2 * o->margin : sw;
    int lw = center ? NOTE_CENTER_WIDTH_LOGICAL : NOTE_WIDTH_LOGICAL;
    int panel_w = wl_scale_pixels(lw < max_lw ? lw : max_lw, s120);
    int max_h = panel_max_h(out, s120, sh, o->margin);
    int cap_h = max_h * 7 / 10 < hdr_h + 4 * ch ? max_h : max_h * 7 / 10;

    int index[NOTE_HISTORY], height[NOTE_HISTORY], count, content_h, sb_w = 0;
    int body_top = center ? pad + hdr_h + gap : 0, draw_w = panel_w - 2 * pad;
    do {
        count = 0;
        content_h = center && !nnotes ? ch + 2 * pad : 0;
        for (int i = 0; i < nnotes && (center || count < NOTES); i++) {
            if (!center && !notes[i].popup) continue;
            int h = note_card_paint(&notes[i], i, NULL, 0, 0, 0, 0, draw_w, cw, ch, freg, fbold, center, NULL, NULL);
            if (!center && count && content_h + gap + h > max_h) break;
            index[count] = i; height[count] = h + gap;
            content_h += (count++ ? gap : 0) + h;
        }
        /* Rewrap at the same width used when painting the scrollable cards. */
        if (!center || !count || sb_w || body_top + content_h + pad <= cap_h) break;
        sb_w = 4;
        draw_w -= sb_w + 4;
    } while (1);
    if (content_h <= 0) return;
    int want_px_h = body_top + content_h + pad;
    if (center && want_px_h > cap_h) want_px_h = cap_h;
    if (!overlay_begin_px(o, out, s120, logical_ceil((uint32_t)panel_w, s120), logical_ceil((uint32_t)want_px_h, s120), 0)) return;
    int view_h = o->bh - body_top - pad;
    if (view_h < 0) view_h = 0;
    struct ui_scrollbar_geom g = ui_scrollbar_layout(body_top, view_h, view_h, content_h, notes_center_scroll, 16);
    if (center) notes_center_scroll = base_clamp(notes_center_scroll, 0, g.max);

    uint32_t *px = o->frame.px, bg = OVL_BG, border = NOTE_LINE;
    int have_hover = hits->hover >= 0 && hits->hover < hits->count;
    struct note_hit hovered = have_hover ? hits->items[hits->hover] : (struct note_hit){ 0 };
    hits->count = hits->top = 0;
    hits->height = o->bh;
    if (!center) memset(px, 0, o->frame.size);
    else {
        panel_fill(px, o->bw, o->bh, o->bw, 0, 0, o->bw, o->bh, bg);
        wl_draw_round_rect(px, o->bw, o->bh, 0, 0, o->bw, o->bh, 0, 1, border);
        int btn_h = hdr_h - 4, rx = o->bw - pad;
        struct { const char *lbl; enum panel_icon icon; enum note_hit_kind kind; int show, active; } hbtns[] = {
            { NULL, PANEL_ICON_CLOSE, NOTE_HIT_CENTER_CLOSE, 1, 0 },
            /* TRANSLATORS: Notification Center header button; keep short. */
            { _("Clear"), PANEL_ICON_NONE, NOTE_HIT_CLEAR, nnotes > 0, 0 },
            /* TRANSLATORS: Notification Center Do Not Disturb toggle; keep short. */
            { C_("panel", "DND"), PANEL_ICON_NONE, NOTE_HIT_DND, 1, notes_dnd },
        };
        for (size_t i = 0; i < sizeof hbtns / sizeof *hbtns; i++) {
            if (!hbtns[i].show) continue;
            int bw_i = hbtns[i].icon != PANEL_ICON_NONE ? btn_h : panel_text_width(hbtns[i].lbl, freg) + 2 * cw;
            int bx = rx - bw_i;
            int hi = hbtns[i].active || (have_hover && hovered.kind == hbtns[i].kind);
            uint32_t bbg = hi ? WIN_ON : WIN_BG, bfg = hi ? WIN_ON_FG : OVL_FG1;
            if (hbtns[i].icon != PANEL_ICON_NONE)
                panel_icon_button(px, o->bw, o->bh, o->bw, bx, pad, bw_i, btn_h, hbtns[i].icon, bfg, bbg, border);
            else panel_button(px, o->bw, o->bh, o->bw, bx, pad, bw_i, btn_h, hbtns[i].lbl, cw, freg, bfg, bbg, border);
            note_hit_add(hits, bx, pad, bx + bw_i, pad + btn_h, hbtns[i].kind, -1, 0);
            rx = bx - gap;
        }
        char hdr[64], hfit[64];
        if (nnotes > 0) snprintf(hdr, sizeof hdr, _("Notifications (%d)"), nnotes);
        else base_copy_z(hdr, sizeof hdr, _("Notifications"));
        panel_text_fit(hfit, sizeof hfit, hdr, rx > pad ? rx - pad : 0, fbold);
        panel_text(px, o->bw, o->bh, o->bw, pad, pad + (btn_h - ch) / 2, hfit, OVL_FG2, bg, fbold);
        panel_fill(px, o->bw, o->bh, o->bw, pad, pad + hdr_h, o->bw - 2 * pad, 1, border);
    }
    /* Draw and hit-test in body coordinates so the renderer clips both ends
     * of a card without touching the header or bottom padding. */
    if (view_h > 0) {
        uint32_t *body = px + (size_t)body_top * o->bw;
        hits->top = body_top;
        hits->height = view_h;
        if (center && !count) panel_text(body, o->bw, view_h, o->bw, pad, pad / 2, _("No notifications."), NOTE_DIM, bg, freg);
        int y = center ? -notes_center_scroll : 0;
        for (int k = 0; k < count && y < view_h; y += height[k++]) {
            if (y + height[k] <= gap) continue;
            struct note *n = &notes[index[k]];
            if (!center && n->shown_at == 0) n->shown_at = uptime();
            note_card_paint(n, index[k], body, o->bw, view_h, pad, y, draw_w,
                            cw, ch, freg, fbold, center, hits, have_hover ? &hovered : NULL);
        }
    }
    if (sb_w && g.max && view_h > 8) {
        int track_x = o->bw - pad - sb_w;
        panel_fill(px, o->bw, o->bh, o->bw, track_x, g.track_start, sb_w, g.track_len, WIN_BG);
        panel_fill(px, o->bw, o->bh, o->bw, track_x, g.thumb_start, sb_w, g.thumb_len, WIN_ON);
    }
    if (center) {
        hits->hover = -1;
        for (int i = 0; have_hover && i < hits->count; i++)
            if (hits->items[i].kind == hovered.kind && hits->items[i].note_idx == hovered.note_idx &&
                hits->items[i].action_idx == hovered.action_idx) { hits->hover = i; break; }
    } else if (hits->hover >= hits->count) hits->hover = -1;
    overlay_end(o);
}

static double note_due(const struct note *n)
{
    return n->popup && n->time > 0 && n->shown_at > 0 ? n->shown_at + n->time / 1000.0 : -1;
}

/* Each turn: finite live popups expire into Notification Center history. While
 * nobody sees them (including the turn in which somebody does again), pause time. */
static void notes_tick(void)
{
    static double last;
    static int prev_seen = -1;
    int seen = desktop_seen(), expired = 0;
    double now = uptime(), elapsed = prev_seen < 0 ? 0 : now - last;
    for (int i = nnotes - 1; i >= 0; i--) {
        struct note *n = &notes[i];
        if (!n->popup) continue;
        if (!seen || prev_seen == 0) {
            if (n->shown_at > 0) n->shown_at += elapsed;
        } else {
            double due = note_due(n);
            if (due < 0 || due > now) continue;
            n->popup = 0;
            n->shown_at = 0;
            note_signal(n, 1, NULL);
            expired = 1;
        }
    }
    last = now;
    prev_seen = seen;
    if (expired) notes_redraw(0);
    else if (((!seen || visible_modal == MODAL_NOTES) && notes_ovl.l.surf) ||
             (seen && visible_modal != MODAL_NOTES && notes_stats(NULL, NULL, 0) > 0 && !notes_ovl.l.surf))
        render_notes(&notes_ovl);
}

static void notes_pointer(struct overlay *o, int event, double x, double y, uint32_t button)
{
    if (event == OVERLAY_WHEEL) {
        int step = notes_center_ovl.ch > 0 ? notes_center_ovl.ch * 3 : 48;
        int next = notes_center_scroll + (int)y * step;
        if (next < 0) next = 0;
        if (next != notes_center_scroll) {
            notes_center_scroll = next;
            if (x != 0) center_hits.hover = -1;
            notes_center_ovl.dirty = 1;
        }
        return;
    }
    int in_center = o == &notes_center_ovl, hi = event == OVERLAY_ACTIVATE ? (int)y : -1;
    struct note_hit_list *hl = in_center ? &center_hits : &popup_hits;
    if (event != OVERLAY_ACTIVATE && x >= 0 && y >= 0) {
        int px, py;
        overlay_surface_coords(o, x, y, &px, &py);
        for (int i = 0; i < hl->count; i++) {
            const struct note_hit *h = &hl->items[i];
            if (rect_contains((struct bar_rect){ h->x0, h->y0, h->x1, h->y1 }, px, py, 0)) { hi = i; break; }
        }
    }
    if (event == OVERLAY_MOTION) {
        if (hl->hover != hi) {
            hl->hover = hi;
            if (in_center) notes_center_ovl.dirty = 1;
            else render_notes(&notes_ovl);
        }
        return;
    }
    if (hi < 0 || hi >= hl->count) return;
    struct note_hit h = hl->items[hi];
    if (h.kind == NOTE_HIT_CENTER_CLOSE) { modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_NOTES }); return; }
    if (h.kind == NOTE_HIT_DND) {
        notes_dnd = !notes_dnd;
        (void)rc_set("notifications_dnd", notes_dnd ? "1" : "0");
        bar_draw.dirty = notes_center_ovl.dirty = 1;
        return;
    }
    if (h.kind == NOTE_HIT_CLEAR) {
        for (int i = nnotes - 1; i >= 0; i--) note_signal(&notes[i], 2, NULL);
        nnotes = notes_center_scroll = 0;
        for (struct tray *t = trays; t; t = t->next) t->notified = 0;
        notes_redraw(1);
        return;
    }
    if (h.note_idx < 0 || h.note_idx >= nnotes) return;
    if (h.kind == NOTE_HIT_CLOSE || button != BTN_LEFT) { note_remove(h.note_idx, 2, NULL); return; }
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
};
static struct {
    struct launch_item items[LAUNCH_MAX];
    struct ui_list list;
    int name_cols, cols;
} launcher;
static void render_launcher(struct overlay *o);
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
    return it->kind == LAUNCH_CONTAINER || it->kind == LAUNCH_PROGRAM ? it->name : _(it->name);
}

/* What an entry (not a header) is, or how it opens. */
static const char *launch_detail(const struct launch_item *it)
{
    if (it->kind == LAUNCH_CONTAINER) return base_app_state_label(it->state);
    return it->can_window ? _("window") : _("full screen");
}

static void launch_add(enum launch_kind kind, enum section section, const char *name)
{
    if (launcher.list.count >= LAUNCH_MAX) return;
    struct launch_item *it = &launcher.items[launcher.list.count++];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    it->section = section;
    if (name) base_copy_z(it->name, sizeof it->name, name);
    it->can_window = kind == LAUNCH_PROGRAM && base_native_window_capable(name);
}

/* rc.conf's programs of the section arg points to, but the built-in files. */
static void launch_rc_program(const char *name, const char *value, void *arg)
{
    enum section section = *(const enum section *)arg;
    (void)value;
    if (program_section(name) != section || launcher.list.count >= LAUNCH_MAX) return;
    for (int i = 0; i < launcher.list.count; i++) {
        if (launcher.items[i].kind == LAUNCH_PROGRAM && strcmp(launcher.items[i].name, name) == 0) {
            return;
        }
    }
    launch_add(LAUNCH_PROGRAM, section, name);
}

/* Process 1's states take precedence over the cgroup fallback. */
static void launcher_refresh_states(int remeasure)
{
    for (int i = 0; i < launcher.list.count; i++) {
        struct launch_item *it = &launcher.items[i];
        if (it->kind == LAUNCH_CONTAINER) {
            int known = base_text_index(app_states, sizeof *app_states, napp_states, it->name);
            const char *state = known >= 0 ? app_states[known].state : NULL;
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
    launcher_ovl.dirty = 1;
    int name_cols = 0, detail_cols = 0, cols = base_utf8_cells(_(launch_hint_text), BASE_UTF8_TOLERANT) + 2;
    for (int i = 0; i < launcher.list.count; i++) {
        const struct launch_item *it = &launcher.items[i];
        int label = base_utf8_cells(launch_label(it), BASE_UTF8_TOLERANT);
        if (it->kind == LAUNCH_HEADER) {
            if (label + 2 > cols) cols = label + 2;
            continue;
        }
        int detail = base_utf8_cells(launch_detail(it), BASE_UTF8_TOLERANT);
        if (label > name_cols) name_cols = label;
        if (detail > detail_cols) detail_cols = detail;
    }
    if (name_cols + detail_cols + 8 > cols) cols = name_cols + detail_cols + 8;
    launcher.cols = cols;
    launcher.name_cols = name_cols;
}

static int launch_heading(int item, void *arg)
{
    (void)arg;
    return launcher.items[item].kind == LAUNCH_HEADER;
}

/* Rows: up to vis entries starting at scroll, a blank one, the keys. */
static void render_launcher(struct overlay *o)
{
    if (visible_modal != MODAL_LAUNCHER || !layer_globals.compositor || !layer_globals.layer_shell) return;
    struct ui_list *l = &launcher.list;
    if (!overlay_begin(o, launcher.cols, 2, OVL_BG, l)) return;
    int vis = l->area.rows;
    int first, end;
    ui_list_visible(l, &first, &end);
    for (int i = first; first >= 0 && i < end; i++) {
        int sel = i == l->selected, r = l->area.row + i - l->top;
        const struct launch_item *it = &launcher.items[i];
        if (sel) panel_fill(o->frame.px, o->bw, o->bh, o->bw, 0, r * o->ch, o->bw, o->ch, OVL_SEL);
        int heading = it->kind == LAUNCH_HEADER;
        uint32_t bg = sel && !heading ? OVL_SEL : OVL_BG;
        ovl_text(o, heading ? 1 : 3, r, launch_label(it), heading ? OVL_FG2 : OVL_FG1, bg);
        if (!heading) ovl_text(o, 6 + launcher.name_cols, r, launch_detail(it), sel ? OVL_FG1 : OVL_FG2, bg);
    }
    if (l->count > vis) {
        char ind[32];
        snprintf(ind, sizeof ind, "%s %d-%d/%d %s", l->top > 0 ? "^" : " ",
                 l->top + 1, l->top + vis, l->count, l->top + vis < l->count ? "v" : " ");
        int icells = base_utf8_cells(ind, BASE_UTF8_TOLERANT);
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
        struct bar_rect r = desktop_wait_button;
        if ((desktop_wait.mapped || desktop_wait.frame.px) && r.x1 > r.x0 && r.y1 > r.y0)
            wl_region_add(region, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
    } else {
        const struct bar *b = data;
        uint32_t top = modal_specs[visible_modal].popup ? b->l.h : 0;
        if (l->h > top) wl_region_add(region, 0, (int)top, (int)l->w, (int)(l->h - top));
    }
}

static void layer_configured(struct wl_layer_output *l, int resized, void *data)
{
    if (l->ops != &bar_layer_ops && l->ops != &catch_layer_ops) {
        struct overlay *o = data;
        if (resized || !o->mapped || (o == &osk_ovl && osk.dirty)) o->render(o);
        return;
    }
    struct bar *b = data;
    if (l->ops == &bar_layer_ops) {
        bar_sync_height(b);
        if (resized) {
            b->screen_w = b->screen_h = 0;
            if (b->catcher.configured && modal_specs[visible_modal].popup) wl_layer_refresh_input(&b->catcher, 1);
        }
        bar_draw.dirty = 1;
        return;
    }
    /* The click catcher is a transparent pixel stretched over the screen,
     * or a transparent buffer of the screen's size without a viewport. */
    b->screen_w = l->w;
    if (b->screen_h != l->h) {
        b->screen_h = l->h;
        if (visible_modal == MODAL_LAUNCHER && b->output == overlay_screen(&launcher_ovl)) render_launcher(&launcher_ovl);
    }
    int w = l->viewport ? 1 : (int)l->w, h = l->viewport ? 1 : (int)l->h;
    struct wl_shm_frame frame;
    if (!bar_frame_begin(&frame, l, NULL, w, h)) return;
    memset(frame.px, 0, frame.size);
    wl_shm_frame_end(&frame, NULL);
}

/* The warning's queue owns its own payload and FD even while the chooser is visible. */
static void modal_step(enum modal_event event, struct modal_payload p)
{
    enum modal_kind shown = visible_modal;
    const struct modal_spec *current = &modal_specs[shown];
    if (event == MODAL_TICK) {
        int seen = desktop_seen();
        if (current->popup && (!seen || focus_changes != popup_focus_mark)) {
            modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = shown });
            shown = visible_modal;
            current = &modal_specs[shown];
        }
        if (again.pending || shown == MODAL_WARNING) {
            struct pollfd peer = { .fd = again.client };
            p.kind = MODAL_WARNING;
            int gone = seen && again.client >= 0 && poll(&peer, 1, 0) > 0 && (peer.revents & (POLLHUP | POLLERR | POLLNVAL));
            if (gone) event = MODAL_PEER_GONE;
            else if (!seen || uptime() > again.until) {
                p.reply = seen ? "error timed out" : "error cancelled";
                event = MODAL_CLOSE;
            } else {
                again.wait_release &= keys_down != 0;
                if (again.pending && shown != MODAL_CHOOSER) event = MODAL_SHOW;
            }
        }
        if (event == MODAL_TICK) return;
    }
    if (event == MODAL_REPAINT) {
        struct overlay *o = current->overlay;
        if (o && o->dirty) {
            o->dirty = 0;
            o->render(o);
        }
        return;
    }
    if (event == MODAL_QUEUE_WARNING) {
        if (p.why && (shown == MODAL_WARNING || again.pending) &&
            (again.client >= 0 || !strcmp(again.name, p.name) || (shown == MODAL_WARNING && !p.replace))) return;
        if (again.client >= 0 && again.client != p.client) answer(again.client, "error cancelled%s", "");
        base_copy_z(again.name, sizeof again.name, p.name);
        base_copy_z(again.why, sizeof again.why, p.why ? p.why : "");
        base_copy_z(again.target, sizeof again.target, p.target ? p.target : "");
        again.own_tor = !p.why; again.client = p.client; again.pending = shown != MODAL_WARNING;
        again.wait_release = keys_down != 0; again.until = uptime() + (p.client >= 0 ? 60.0 : 10.0);
        if (p.why && !strcmp(activation.name, p.name)) activation.name[0] = '\0';
        if (shown == MODAL_WARNING) current->overlay->render(current->overlay);
        return;
    }
    if (event == MODAL_CLOSE_POPUPS) {
        if (!current->popup) return;
        event = MODAL_CLOSE;
        p.kind = shown;
    }
    if (p.kind == MODAL_NONE) return;
    if (event == MODAL_TOGGLE) event = shown == p.kind ? MODAL_CLOSE : MODAL_SHOW;
    const struct modal_spec *spec = &modal_specs[p.kind];
    struct overlay *o = spec->overlay;
    if (event == MODAL_SHOW && (shown == p.kind || current->overlay == &question || !desktop_seen())) return;
    if (p.choice) {
        base_open_choice_clear(&choose.options);
        choose.options = *p.choice;
        *p.choice = (struct base_open_choice){ 0 };
        choices.area.rows = choices.count = (int)choose.options.count + !choose.options.all;
        choices.selected = 0;
        if (event == MODAL_EXPAND_CHOOSER) {
            layer_destroy(&o->l, o, OVERLAY_REBUILD);
            o->dirty = 1;
            return;
        }
        const char *want = p.prefer && p.prefer[0] ? p.prefer :
                           choose.options.rule == OPEN_RULE_CONTAINER ? choose.options.preferred : NULL;
        for (size_t i = 0; want && i < choose.options.count; i++)
            if (!strcmp(choose.options.items[i].name, want)) choices.selected = (int)i;
    }
    enum modal_kind closing = event == MODAL_SHOW ? (current->popup ? shown : MODAL_NONE) : p.kind;
    if (closing != MODAL_NONE) {
        if (shown != closing && !(closing == MODAL_WARNING && again.pending)) return;
        if (shown == closing) { visible_modal = MODAL_NONE; current->overlay->dirty = 0; }
        int client = -1;
        switch (closing) {
        case MODAL_QUICK: bar_draw.dirty = 1; if (bar_cc_inited) { bar_cc.sink_open = 0; cc_pointer(&bar_cc, CC_POINTER_CANCEL, 0, 0); } break;
        case MODAL_NOTES: center_hits.hover = -1; notes_redraw(0); break;
        case MODAL_CHOOSER:
            client = choose.client;
            choose.client = -1;
            base_open_choice_clear(&choose.options);
            break;
        case MODAL_WARNING:
            client = again.client; again.client = -1;
            again.pending = again.own_tor = again.wait_release = 0; again.target[0] = '\0';
            break;
        case MODAL_LAUNCHER: case MODAL_NONE: break;
        }
        if (client >= 0) { if (p.reply) answer(client, "%s", p.reply); else if (event == MODAL_PEER_GONE) close(client); }
        if (shown == closing) {
            struct overlay *closing_overlay = current->overlay;
            closing_overlay->pin = NULL;
            layer_destroy(&closing_overlay->l, closing_overlay, OVERLAY_REBUILD);
            view_keyboard(NULL);
        }
    }
    if (event == MODAL_SHOW) {
        visible_modal = p.kind;
        o->dirty = 0;
        o->wheel = 0;
        o->pin = spec->popup && p.bar ? p.bar->output : NULL;
        if (spec->popup) popup_focus_mark = focus_changes;
        switch (p.kind) {
        case MODAL_LAUNCHER: {
            launcher.list = (struct ui_list){ .flags = UI_LIST_WHEEL_SCROLL, .heading_of = launch_heading };
            char containers[64][OPEN_NAME];
            int ncontainers = open_containers(containers, 64);
            launch_add(LAUNCH_HOME, SECTION_CONTAINERS, N_("home"));
            if (ncontainers > 0) {
                launch_add(LAUNCH_HEADER, SECTION_CONTAINERS, NULL);
                for (int i = 0; i < ncontainers; i++)
                    launch_add(LAUNCH_CONTAINER, SECTION_CONTAINERS, containers[i]);
            }
            for (enum section s = SECTION_PROGRAMS; s < SECTIONS; s++) {
                launch_add(LAUNCH_HEADER, s, NULL);
                if (s == SECTION_PROGRAMS) launch_add(LAUNCH_PROGRAM, s, "files");
                base_programs_each(launch_rc_program, &s);
            }
            launch_add(LAUNCH_REBOOT, SECTION_SYSTEM, N_("reboot"));
            launch_add(LAUNCH_POWEROFF, SECTION_SYSTEM, N_("power off"));
            launcher_refresh_states(1);
            say("locachy-bar: the launcher");
            break;
        }
        case MODAL_QUICK: {
            base_tablet_state(TABLET_STATE, NULL, &bar_tablet_on);
            if (!bar_cc_inited) { cc_init(&bar_cc); bar_cc_inited = 1; }
            status_changed();
            quick_input(CC_POINTER_CANCEL, 0, 0);
            o->dirty = 0; /* the new surface is painted below */
            break;
        }
        case MODAL_NOTES:
            for (int i = 0; i < nnotes; i++) notes[i].unread = 0;
            notes_center_scroll = 0;
            notes_redraw(0);
            o->dirty = 0;
            break;
        case MODAL_CHOOSER: choose.client = p.client; break;
        case MODAL_WARNING: again.pending = 0; break;
        case MODAL_NONE: return;
        }
    }
    /* Catchers belong to the displayed modal, not the queued warning. */
    if (shown != visible_modal) for (struct bar *b = bars; b; b = b->next) {
        if (visible_modal == MODAL_NONE) {
            layer_destroy(&b->catcher, NULL, OVERLAY_REBUILD);
        } else if (b->catcher.surf) {
            if (current->popup != spec->popup && b->catcher.configured) wl_layer_refresh_input(&b->catcher, 1);
        } else if (layer_globals.compositor && layer_globals.layer_shell) {
            const struct wl_layer_spec cspec = { .output = b->output, .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                .ns = "locachy-bar-outside", .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                    ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                    ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                .exclusive = -1, .flags = WL_LAYER_VIEWPORT, .ops = &catch_layer_ops, .arg = b };
            if (wl_layer_surface_open(&b->catcher, &layer_globals, &cspec) < 0)
                say("locachy-bar: cannot create click catcher: %s", strerror(errno));
        }
    }
    set_grab(GRAB_FROM_POLICY);
    if (event == MODAL_SHOW) o->render(o);
    if (display) wl_display_flush(display);
}

static void launcher_run(int i, int full_screen)
{
    if (i < 0 || i >= launcher.list.count || launcher.items[i].kind == LAUNCH_HEADER) return;
    struct launch_item it = launcher.items[i];
    if (full_screen && it.kind == LAUNCH_CONTAINER) return; /* containers only open on this desktop */
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_LAUNCHER });
    if (it.kind == LAUNCH_CONTAINER) {
        if (bar_needs_own_tor(it.name)) {
            say("locachy-bar: launcher: %s needs own-tor confirmation", it.name);
            modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1, .name = it.name });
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
    const char *power = it.kind == LAUNCH_REBOOT ? HOME_REQUEST_REBOOT :
                        it.kind == LAUNCH_POWEROFF ? HOME_REQUEST_POWEROFF : NULL;
    if (it.kind == LAUNCH_HOME) say("locachy-bar: launcher: home");
    else if (!strcmp(it.name, "files")) { /* the built-in one: rc.conf cannot add another */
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

/*
 * On-screen keyboard (base/osk.c) over zwlr_layer_shell_v1 +
 * zwp_input_method_manager_v2 (read-only focus listener; never calls
 * grab_keyboard) + zwp_virtual_keyboard_v1 + Rime.
 */
static enum osk_policy osk_policy = OSK_POLICY_TABLET;
static int im_password;
static double osk_hide_due = -1;
#define OSK_HIDE_DEBOUNCE_MS 200
#define OSK_POINTER_SLOT (-100)

static struct overlay osk_ovl = {
    .ns = "locachy-osk", .render = render_osk,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
              ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

static void osk_logical_geometry(const struct osk *k, int screen_w, int screen_h, uint32_t s120,
                                 int *logical_h, int *exclusive_zone)
{
    int px = osk_height(k, wl_scale_pixels(screen_w, s120), wl_scale_pixels(screen_h, s120), (int)s120);
    int lh = px > 0 ? (int)logical_ceil(px, s120) : 0; /* 0: hidden */
    *logical_h = lh < screen_h ? lh : screen_h;
    *exclusive_zone = k->dock ? *logical_h : 0;
}

static void osk_sync_surface(void)
{
    panel_set_osk_state((int)osk.vis);
    bar_draw.dirty = 1;
    if (osk.vis == OSK_HIDDEN) {
        render_osk(&osk_ovl);
        render_bot_bar(&ime_bar);
        return;
    }
    osk.dirty = 1;
    if (ime_bar.l.surf && toast_expire < 0) render_bot_bar(&ime_bar);
    else {
        osk_refresh_ime();
        render_osk(&osk_ovl);
    }
}

static void osk_config_reload(void)
{
    int dnd = 0, old_dock = osk.dock, old_height = osk.row_px;
    char hold_text[16];
    struct conf_field fields[] = {
        { "notifications_dnd", &dnd, CONF_FIELD_BOOL, 0 },
        { "overview_corner_hold_ms", hold_text, sizeof hold_text, 0 },
    };
    if (rc_read_fields(fields, G_N_ELEMENTS(fields)) == 0) {
        long long hold = CORNER_DEFAULT_MS;
        if (fields[1].found) {
            hold = !strcmp(hold_text, "off") ? 0 : base_parse_uint(hold_text, 50, 300, 1);
            if (hold < 0) {
                say("locachy-bar: invalid overview_corner_hold_ms; expected off or 50–300, using %d ms", CORNER_DEFAULT_MS);
                hold = CORNER_DEFAULT_MS;
            }
        }
        if (hold != corner_hold) {
            corner_hold = (int)hold;
            for (struct bar *b = bars; b; b = b->next) b->corner_attempt = b->corner_triggered = 0;
            if (pointer_bar) corner_refresh();
        }
        if (dnd != notes_dnd) { notes_dnd = dnd; if (visible_modal == MODAL_NOTES) notes_center_ovl.dirty = 1; }
    } else say("locachy-bar: cannot reload corner and notification settings: %s", strerror(errno));
    osk_load_rc(&osk, &osk_policy);
    if (osk_policy == OSK_POLICY_OFF && osk.vis != OSK_HIDDEN) {
        osk_hide_due = -1;
        osk_set_visibility(&osk, OSK_VIS_HIDE);
        osk_sync_surface();
    } else if ((osk.dock != old_dock || osk.row_px != old_height) && osk.vis != OSK_HIDDEN) {
        osk_sync_surface();
    }
    panel_set_osk_state((int)osk.vis);
    bar_draw.dirty = 1;
}

static void render_osk(struct overlay *o)
{
    if (osk.vis == OSK_HIDDEN || !active) {
        layer_destroy(&o->l, o, OVERLAY_HIDE);
        return;
    }
    if (!layer_globals.compositor || !layer_globals.layer_shell) return;
    struct wl_output *out;
    int sw, sh, want_h, excl;
    uint32_t s120 = overlay_prepare(o, &out, &sw, &sh);
    osk_logical_geometry(&osk, sw, sh, s120, &want_h, &excl);
    if (!overlay_begin_px(o, out, s120, 0, (uint32_t)want_h, excl)) return;
    osk_set_size(&osk, o->bw, o->bh, (int)s120);
    osk_draw(&osk, o->frame.px, o->bw, o->bh, o->bw, 0);
    osk.dirty = 0;
    overlay_end(o);
}

/* Wait for labwc to process the unmaps before launching a capture. */
static int bar_capture_ready(int closed_panel)
{
    if (osk.vis != OSK_HIDDEN) {
        osk_hide_due = -1;
        osk_set_visibility(&osk, OSK_VIS_HIDE);
        osk_sync_surface();
        closed_panel = 1;
    }
    if (!closed_panel || !display || wl_display_roundtrip(display) >= 0) return 1;
    say("locachy-bar: cannot prepare screenshot: %s", strerror(errno));
    return 0;
}

/* -1: input ownership changed during commit; otherwise the IME's consumed flag.
 * A nonnegative candidate selects that entry instead of feeding a key. */
static int ime_dispatch(int key, xkb_keysym_t sym, unsigned int mask, int osk_event, int candidate)
{
    int epoch = input_epoch, is_act = key == K_CTRL_SPACE || key == K_ACT_IME_CN ||
                                      key == K_ACT_IME_RAW || key == K_ACT_IME_WIDTH;
    const char *msg = NULL;
    int taken = candidate >= 0 ? ime_select(candidate) : is_act ? ime_action(key, &msg) :
                key ? ime_process_key(key) : ime_key_event(sym, mask);
    const char *commit = ime_get_commit();
    if (commit && commit[0]) vkbd_type_utf8(commit);
    if (epoch != input_epoch) return -1;
    if (osk_event) osk_refresh_ime();
    if (is_act && taken) {
        set_grab(GRAB_FROM_POLICY);
        if (osk_event) bar_draw.dirty = 1;
        if (msg) notice(msg);
    }
    return taken;
}

static int bar_control_key(int key, int value, int osk_event)
{
    static int (*const control[])(int, char *, size_t) = {
        [K_VOL_UP - K_VOL_UP] = base_audio_key, [K_VOL_DOWN - K_VOL_UP] = base_audio_key,
        [K_VOL_MUTE - K_VOL_UP] = base_audio_key, [K_MIC_MUTE - K_VOL_UP] = base_audio_key,
        [K_BRI_UP - K_VOL_UP] = base_brightness_key, [K_BRI_DOWN - K_VOL_UP] = base_brightness_key,
    };
    if (key < K_VOL_UP || (size_t)(key - K_VOL_UP) >= G_N_ELEMENTS(control) || !control[key - K_VOL_UP]) return 0;
    if (!osk_event && value == 1) report_activity(0);
    char msg[64];
    if ((value != 2 || (key != K_VOL_MUTE && key != K_MIC_MUTE)) && control[key - K_VOL_UP](key, msg, sizeof msg) == 0)
        notice(msg);
    if (osk_event) bar_draw.dirty = 1;
    return 1;
}

static void osk_emit_cb(const struct osk_event *ev, void *arg)
{
    (void)arg;
    if (!ev) return;
    if (ev->kind == OSK_EV_KEY) {
        if (ev->code == KEY_SYSRQ && !bar_capture_ready(0)) return;
        if (ime_mode() != IME_MODE_RAW && !im_password && !(ev->mods & (KEYS_CTRL | KEYS_ALT | KEYS_META))) {
            int k = ev->key - ((ev->mods & KEYS_SHIFT) && ev->key >= 'a' && ev->key <= 'z' ? 32 : 0);
            int edit = k == '\b' || k == '\n' || k == 27 || k == ' ' || k == '\t' ||
                       k == K_LEFT || k == K_RIGHT || k == K_UP || k == K_DOWN || k == K_PGUP || k == K_PGDN;
            if (((k >= 0x20 && k < 0x7F) || (edit && ime_get_menu(&(struct ime_menu){ 0 }))) && ime_dispatch(k, 0, 0, 1, -1)) return;
        }
        if (!ev->code) return;
        if (!nlayouts) {
            say("locachy-bar: cannot send an on-screen key: no keyboard layout is loaded");
            return;
        }
        struct layout *y = &layouts[active_layout];
        struct zwp_virtual_keyboard_v1 *k = layout_vkbd(active_layout, LAYOUT_PREPARE);
        if (!k || !y->keymap_sent) {
            say("locachy-bar: cannot send an on-screen key: the layout virtual keyboard or its keymap is unavailable");
            return;
        }
        static const struct { unsigned bit; const char *name; } mtab[] = {
            { KEYS_SHIFT, XKB_MOD_NAME_SHIFT }, { KEYS_CTRL, XKB_MOD_NAME_CTRL },
            { KEYS_ALT, XKB_MOD_NAME_ALT }, { KEYS_META, XKB_MOD_NAME_LOGO },
        };
        xkb_mod_mask_t extra = 0;
        for (size_t i = 0; ev->mods && y->map && i < sizeof mtab / sizeof *mtab; i++)
            if (ev->mods & mtab[i].bit) {
                xkb_mod_index_t idx = xkb_keymap_mod_get_index(y->map, mtab[i].name);
                if (idx != XKB_MOD_INVALID) extra |= 1u << idx;
            }
        layout_send_mods(y, extra, 0, 1);
        vkbd_key(k, (uint32_t)base_monotonic_ms(), ev->code, VKBD_TAP);
        layout_send_mods(y, 0, 0, 1);
        if (display) wl_display_flush(display);
        return;
    }
    if (ev->kind == OSK_EV_TEXT) {
        if (ime_mode() != IME_MODE_RAW && !im_password && ev->text[0] > 0x20 && ev->text[0] < 0x7f &&
            !ev->text[1] && ime_dispatch((unsigned char)ev->text[0], 0, 0, 1, -1)) return;
        vkbd_type_utf8(ev->text);
        return;
    }
    if (ev->kind != OSK_EV_ACTION) return;
    if (bar_control_key(osk_action_to_syskey(ev->action), 1, 1)) return;
    if (ev->action == OSK_ACT_HOME || ev->action == OSK_ACT_LOCK) {
        kill(getppid(), ev->action == OSK_ACT_HOME ? SIGUSR1 : SIGUSR2);
    } else if (ev->action == OSK_ACT_IME_TOGGLE) {
        ime_dispatch(K_CTRL_SPACE, 0, 0, 1, -1);
    } else if (ev->action == OSK_ACT_CANDIDATE) {
        ime_dispatch(0, 0, 0, 1, ev->arg);
    } else if (ev->action == OSK_ACT_DOCK_TOGGLE || ev->action == OSK_ACT_VIS_CHANGED) {
        if (ev->action == OSK_ACT_DOCK_TOGGLE) osk_set_dock(&osk, ev->arg);
        else osk_hide_due = -1;
        osk_sync_surface();
    }
}

static int bar_ime_fetch(int start, char (*out)[48], int max, int *more, void *arg)
{
    (void)arg;
    return ime_get_candidates(start, out, max, more);
}

static void osk_toggle_focus(int nav)
{
    if (osk_policy == OSK_POLICY_OFF) return;
    osk_hide_due = -1;
    if (osk_set_visibility(&osk, OSK_VIS_TOGGLE)) {
        if (nav && osk.vis == OSK_FULL) osk_nav(&osk, K_DOWN, osk_emit_cb, NULL);
        osk_sync_surface();
    }
}

/* A pointer has one reserved slot; touch events keep their protocol IDs. */
static int osk_input_step(enum osk_input event, int touch, int32_t id, double x, double y)
{
    if (!touch) id = OSK_POINTER_SLOT;
    if (event == OSK_CANCEL) {
        int had = osk_has_slot(&osk, OSK_POINTER_SLOT);
        if (touch) {
            /* The protocol cancels the touch sequence as a whole. */
            had = 0;
            for (int i = 0; i < OSK_SLOTS_MAX; i++)
                if (osk.slots[i].active && osk.slots[i].id != OSK_POINTER_SLOT) { had = 1; break; }
        }
        if (had && osk_touch(&osk, OSK_TOUCH_CANCEL, touch ? 0 : id, 0, 0, 0, NULL, NULL))
            render_osk(&osk_ovl);
        return had;
    }
    if (event == OSK_DOWN ? osk.vis == OSK_HIDDEN : !osk_has_slot(&osk, id)) return 0;
    int px, py;
    overlay_surface_coords(&osk_ovl, x, y, &px, &py);
    enum osk_touch_ev phase = event == OSK_DOWN ? OSK_TOUCH_DOWN : event == OSK_MOVE ? OSK_TOUCH_MOVE : OSK_TOUCH_UP;
    int changed = osk_touch(&osk, phase, id, px, py, base_monotonic_ms(), osk_emit_cb, NULL);
    if (changed || osk.dirty) render_osk(&osk_ovl);
    return 1;
}

static void osk_hide_tick(double now_ms)
{
    if (osk_hide_due < 0 || now_ms < osk_hide_due) return;
    osk_hide_due = -1;
    if (osk_text_input(&osk, 0, osk_policy, bar_tablet_on)) osk_sync_surface();
}

/* Only focus and purpose affect OSK visibility; ignore text and its change cause. */
static int im_event(const void *implementation, void *obj, uint32_t opcode,
                    const struct wl_message *message, union wl_argument *args)
{
    (void)implementation; (void)opcode;
    static int pending_active;
    static uint32_t pending_purpose;
    const char *name = message->name;
    if (!strcmp(name, "content_type")) pending_purpose = args[1].u;
    else if (!strcmp(name, "done")) {
        im_password = pending_active && (pending_purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD ||
                                              pending_purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN);
        if (!pending_active && osk.opened_by_auto && osk.vis != OSK_HIDDEN) {
            osk_hide_due = (double)base_monotonic_ms() + OSK_HIDE_DEBOUNCE_MS;
            return 0;
        }
        osk_hide_due = -1;
        if (osk_text_input(&osk, pending_active, osk_policy, bar_tablet_on)) osk_sync_surface();
    } else if (!strcmp(name, "activate") || !strcmp(name, "deactivate") || !strcmp(name, "unavailable")) {
        pending_active = name[0] == 'a';
        pending_purpose = 0;
        if (name[0] == 'u') {
            if (obj) { zwp_input_method_v2_destroy(obj); if (im == obj) im = NULL; }
            im_password = 0;
            osk_hide_due = -1;
        }
    }
    return 0;
}

/*
 * Top-bar Control Center popover (quick_ovl): delegates layout, rendering,
 * rc.conf item filtering, and pointer/touch interaction to base/control-center.c.
 */
static void render_quick(struct overlay *o);
static struct overlay quick_ovl = {
    .ns = "locachy-quick", .render = render_quick, .margin = 6,
    .anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

static void bar_cc_action(enum cc_action act, void *arg)
{
    (void)arg;
    const char *program, *page;
    if (cc_action_native(act, &program, &page)) {
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_QUICK });
        seat_open(SEAT_WINDOW, program, page);
        return;
    }
    switch (act) {
    case CC_ACT_CHANGED: quick_ovl.dirty = bar_draw.dirty = 1; return;
    case CC_ACT_RELOAD_INIT:
#ifndef BAR_TEST_NO_INIT_SIGNAL
        if (getpid() != 1) kill(1, SIGHUP);
#endif
        return;
    case CC_ACT_TABLET_TOGGLE:
    case CC_ACT_AWAKE_TOGGLE:
        if (cc_toggle_control(&bar_cc, act, keys_link)) bar_draw.dirty = quick_ovl.dirty = 1;
        return;
    case CC_ACT_CLOSE: case CC_ACT_OSK_TOGGLE: case CC_ACT_LOCK: case CC_ACT_HOME: case CC_ACT_OVERVIEW:
    case CC_ACT_SCREENSHOT:
        modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_QUICK });
        if (act == CC_ACT_SCREENSHOT) {
            if (bar_capture_ready(1)) seat_open(SEAT_SHOT, NULL, NULL);
        } else if (act == CC_ACT_OSK_TOGGLE) osk_toggle_focus(0);
        else if (act == CC_ACT_OVERVIEW) seat_open(SEAT_OVERVIEW, NULL, NULL);
        else if (act != CC_ACT_CLOSE) kill(getppid(), act == CC_ACT_LOCK ? SIGUSR2 : SIGUSR1);
        break;
    default:
        break;
    }
}

/* What the bars or the open quick controls show changed: draw them again. */
static void status_changed(void)
{
    bar_draw.dirty = 1;
    if (visible_modal != MODAL_QUICK || !bar_cc_inited) return;
    const struct cc_host host = {
        .can_lock = 1, .can_home = 1, .can_overview = 1, .can_tools = 1,
#ifdef BAR_SHOT_SPAWN
        .can_screenshot = 1,
#else
        .can_screenshot = access(SHOT, X_OK) == 0,
#endif
        .osk_open = osk.vis != OSK_HIDDEN,
        .osk_available = osk_policy != OSK_POLICY_OFF || osk.vis != OSK_HIDDEN,
        .on_action = bar_cc_action,
    };
    cc_refresh(&bar_cc, &host);
    quick_ovl.dirty = 1;
}

static void render_quick(struct overlay *o)
{
    if (visible_modal != MODAL_QUICK || !desktop_seen() || !layer_globals.compositor || !layer_globals.layer_shell) {
        layer_destroy(&o->l, o, OVERLAY_HIDE);
        return;
    }
    struct wl_output *out = NULL;
    int sw, sh;
    uint32_t s120 = overlay_prepare(o, &out, &sw, &sh);
    int max_w = wl_scale_pixels(sw > 12 ? sw - 12 : sw, s120);
    int max_h = panel_max_h(out, s120, sh, o->margin);
    int want_px_w = 0, want_px_h = 0;
    cc_layout_size(&bar_cc, s120, max_w, max_h, &want_px_w, &want_px_h);
    uint32_t want_w = logical_ceil(want_px_w, s120);
    uint32_t want_h = logical_ceil(want_px_h, s120);
    if (!overlay_begin_px(o, out, s120, want_w, want_h, 0)) return;
    cc_paint(&bar_cc, o->frame.px, o->bw, o->bh, o->bw, 0, 0, o->bw, o->bh, s120);
    overlay_end(o);
}

static void quick_input(enum cc_pointer_ev phase, double lx, double ly)
{
    if (!bar_cc_inited || (visible_modal != MODAL_QUICK && phase != CC_POINTER_CANCEL)) return;
    int x = 0, y = 0;
    if (phase != CC_POINTER_CANCEL) overlay_surface_coords(&quick_ovl, lx, ly, &x, &y);
    int changed = cc_pointer(&bar_cc, phase == CC_POINTER_RELEASE ? CC_POINTER_DRAG : phase, x, y);
    if (phase == CC_POINTER_RELEASE) changed |= cc_pointer(&bar_cc, phase, 0, 0);
    if (changed && visible_modal == MODAL_QUICK) quick_ovl.dirty = 1;
}

static int modal_key(int code, xkb_keysym_t sym, int value, int modifier, int held, int src);

/* Hit testing uses the same rows for pointer motion, button taps and touch. */
static void overlay_input_step(struct overlay *o, enum overlay_input event, double x, double y, uint32_t button)
{
    if (o == &osk_ovl) {
        if (event == OVERLAY_MOTION) osk_input_step(OSK_MOVE, 0, 0, x, y);
        else if (event == OVERLAY_WHEEL) {
            int delta = (int)(y * (double)wl_layer_scale(&o->l) / 120.0 * 3.0);
            if (osk_scroll_strip(&osk, delta ? delta : y > 0 ? 1 : -1)) render_osk(&osk_ovl);
        }
        return;
    }
    enum modal_kind route = o == modal_specs[visible_modal].overlay ||
                           (event == OVERLAY_TAP && question.l.surf) ? visible_modal : MODAL_NONE;
    switch (route) {
    case MODAL_LAUNCHER: {
        if (event == OVERLAY_WHEEL) {
            struct ui_list *l = &launcher.list;
            if (l->count > l->area.rows) {
                int next = base_clamp(l->top + wheel_steps(&o->wheel, y), 0, l->count - l->area.rows);
                if (next != l->top) { l->top = next; launcher_ovl.dirty = 1; }
            }
            return;
        }
        int px, py;
        overlay_surface_coords(o, 0, y, &px, &py);
        int r = (o->ch > 0 && y >= 0 ? py / o->ch : -1) - launcher.list.area.row;
        int item = launcher.list.top + r;
        if (r < 0 || r >= launcher.list.area.rows || item >= launcher.list.count || launcher.items[item].kind == LAUNCH_HEADER) return;
        if (event == OVERLAY_TAP && (button == BTN_LEFT || button == BTN_RIGHT)) launcher_run(item, button == BTN_RIGHT);
        else if (event == OVERLAY_MOTION && item != launcher.list.selected) {
            launcher.list.selected = item;
            launcher_ovl.dirty = 1;
        }
        break;
    }
    case MODAL_CHOOSER: case MODAL_WARNING: {
        int item = -1, key = 0;
        if (event == OVERLAY_WHEEL) {
            if (visible_modal != MODAL_CHOOSER) return;
            item = choices.selected + wheel_steps(&o->wheel, y);
        } else {
            int row = -1;
            if (o == &question && o->l.configured && o->cw > 0 && o->ch > 0 &&
                x >= 0 && y >= 0 && x < o->l.w && y < o->l.h) {
                int px, py;
                overlay_surface_coords(o, x, y, &px, &py);
                row = py / o->ch;
                int col = px / o->cw;
                int button_row = visible_modal == MODAL_WARNING ? 6 : CH_ROW_FIRST + choices.count + 1;
                for (size_t i = 0; row == button_row && i < G_N_ELEMENTS(question_buttons); i++) {
                    int left = question_buttons[i].col, action = question_buttons[i].key;
                    if (col >= left && col < left + CH_BUTTON_WIDTH - 2 &&
                        (visible_modal != MODAL_WARNING || action != KEY_A)) key = action;
                }
                if (visible_modal != MODAL_WARNING) { int r = row - choices.area.row; item = r >= 0 && r < choices.area.rows && choices.top + r < choices.count ? choices.top + r : -1; }
            }
            if (event == OVERLAY_MOTION) {
                if (question_hover_key != key) question.dirty = 1;
                question_hover_key = key;
            } else if (button == BTN_RIGHT || row < 0 || key == KEY_ESC) {
                if (visible_modal == MODAL_WARNING && desktop_seen())
                    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" });
                else modal_key(KEY_ESC, XKB_KEY_NoSymbol, 1, 0, 0, 2);
                return;
            } else if (item >= 0) key = KEY_ENTER;
        }
        if (choices.count && (event == OVERLAY_WHEEL || item >= 0)) {
            item = base_clamp(item, 0, choices.count - 1);
            if (item != choices.selected) { choices.selected = item; question.dirty = 1; }
        }
        if (event == OVERLAY_TAP && key) modal_key(key, XKB_KEY_NoSymbol, 1, 0, 0, 2);
        break;
    }
    case MODAL_QUICK:
        if (event == OVERLAY_MOTION) quick_input(CC_POINTER_HOVER, x, y);
        else if (button == BTN_LEFT && event != OVERLAY_WHEEL)
            quick_input(event == OVERLAY_TAP ? CC_POINTER_PRESS : CC_POINTER_RELEASE, x, y);
        else if (button == BTN_RIGHT && event == OVERLAY_TAP)
            modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_QUICK });
        break;
    case MODAL_NOTES:
        if (event == OVERLAY_WHEEL) { notes_pointer(o, OVERLAY_WHEEL, 0, wheel_steps(&o->wheel, y), 0); break; }
        /* fall through */
    case MODAL_NONE:
        if ((route == MODAL_NOTES || o == &notes_ovl) && (event == OVERLAY_TAP || event == OVERLAY_MOTION))
            notes_pointer(o, event, x, y, button);
        break;
    }
}

static void surface_button(struct wl_surface *s, enum overlay_input event, double x, double y,
                           uint32_t button, int touch)
{
    struct overlay *o = overlay_by_surface(s);
    struct bar *b = o ? NULL : bar_by_surface(s);
    int outside = b && b->catcher.surf == s;
    int tap = touch || event == OVERLAY_TAP;
    const struct modal_spec *modal = &modal_specs[visible_modal];
    if (!touch && o == &osk_ovl && button == BTN_LEFT) {
        osk_input_step(event == OVERLAY_TAP ? OSK_DOWN : OSK_UP, 0, 0, x, y);
    } else if (question.l.surf) {
        if (!touch) middle_pressed_win = NULL;
        if (tap && (button == BTN_LEFT || button == BTN_RIGHT))
            overlay_input_step(o == &question ? o : NULL, OVERLAY_TAP, x, y, button);
    } else if ((outside || o == &notes_ovl || (o && o == modal->overlay)) &&
               (tap || o == &quick_ovl)) {
        if (outside) modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 });
        else overlay_input_step(o, o == &quick_ovl ? event : OVERLAY_TAP, x, y, button);
    } else if (button == BTN_LEFT && o == &desktop_wait) {
        uint64_t pressed = desktop_wait_pressed;
        desktop_wait_pressed = 0;
        if (!rect_contains(desktop_wait_button, x, y, 0)) return;
        int close_requested = touch || (!tap && pressed == desktop_wait_generation);
        if (desktop_wait_input(close_requested) && tap && !touch) desktop_wait_pressed = desktop_wait_generation;
    } else if (!touch || b)
        bar_click(b, x, y, button, tap ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
}

/* Accept a new peer (p == NULL) or dispatch a ready/expired queued peer. */
static void socket_step(struct bar_peer *p, enum bar_channel channel, short events, int64_t now)
{
    int client, tray_request = channel == BAR_TRAY;
    if (!p) {
        client = accept4(*bar_channels[channel].fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (client < 0) return;
    } else {
        if (!p->until || (!events && now < p->until)) return;
        client = p->fd;
        p->until = 0;
        if (!(events & POLLIN)) { close(client); return; }
    }
    struct base_unix_peer peer __attribute__((cleanup(base_unix_peer_close))) = { .pidfd = -1 };
    enum base_cgroup_peer_kind kind = BASE_PEER_UNKNOWN;
    if (tray_request) kind = base_unix_host_peer(client, geteuid(), NULL, &peer);
    else if (base_unix_peer(client, &(struct base_unix_policy){ .flags = BASE_UNIX_ALLOW_NO_PIDFD }, &peer) == 0)
        kind = base_cgroup_peer_kind(peer.cgroup);
    if (kind == BASE_PEER_UNKNOWN) { answer(client, "error caller is gone%s", ""); return; }
    if (!p) {
        for (int i = 0; i < BAR_PENDING; i++) {
            struct bar_peer *slot = &pending[channel][i];
            if (!slot->until) {
                *slot = (struct bar_peer){ client, base_monotonic_ms() + bar_channels[channel].request_ms };
                return;
            }
        }
        answer(client, "error too many pending requests%s", "");
        return;
    }

    char request[4300], with[OPEN_NAME] = "", why[512];
    size_t size = tray_request ? 96 : sizeof request;
    const struct base_packet_spec spec = { .min_bytes = tray_request ? 6 : 1, .max_bytes = size - 1,
        .flags = BP_STRICT_CMSG | BP_NONBLOCK };
    const struct iovec iov = { request, size - 1 };
    ssize_t n = base_packet_recvv(client, &iov, 1, NULL, &spec, NULL);
    if (n < 0) { close(client); return; }
    if (memchr(request, '\0', (size_t)n)) { answer(client, "error unknown request%s", ""); return; }
    request[n] = '\0';
    if (tray_request) {
        const char *name = request + 5;
        if (strncmp(request, "show ", 5) != 0 || !opens_type(name, NULL)) answer(client, "error no container %s", name);
        else if (tray_activation_step(name) == 0) answer(client, "ok from the tray of %s", name);
        else if (open_vm(name)) answer(client, "error no window of %s is open", name);
        else {
            modal_step(MODAL_QUEUE_WARNING, (struct modal_payload){ .client = -1,
                .name = name, .why = N_("Nothing of it is in the tray to show one."), .replace = 1 });
            answer(client, "ok asking whether to start %s again", name);
        }
        return;
    }
    if (!desktop_seen()) { answer(client, "error the shared display is not on the screen%s", ""); return; }
    if (question_active()) { answer(client, "error a question is on the screen%s", ""); return; }
    const char *target, *space;
    if (strncmp(request, "open ", 5) == 0) target = request + 5;
    else if (strncmp(request, "with ", 5) == 0 && (space = strchr(request + 5, ' '))) {
        size_t len = (size_t)(space - (request + 5));
        if (!len || len >= sizeof with) { answer(client, "error invalid program name%s", ""); return; }
        memcpy(with, request + 5, len);
        target = space + 1;
    } else { answer(client, "error unknown request%s", ""); return; }

    base_cgroup_peer_name(peer.cgroup, "/app_", choose.from, sizeof choose.from);
    if (kind == BASE_PEER_HOST) base_copy_z(choose.from, sizeof choose.from, "host");
    int from_root = peer.id.uid == 0 && kind != BASE_PEER_CONTAINER;
    const char prefix[] = "window-archive-", *seq = choose.from + sizeof prefix - 1;
    choose.from_archive = from_root && kind == BASE_PEER_WINDOW &&
                          strncmp(choose.from, prefix, sizeof prefix - 1) == 0 && seq[0] && !seq[strspn(seq, "0123456789")];
    choose.from_isolated = !from_root && !(kind == BASE_PEER_HOST || (kind == BASE_PEER_CONTAINER && open_host(choose.from)));
    if (open_normalize(target, choose.target, sizeof choose.target) < 0) {
        answer(client, "error %s is neither a path nor a URL", target); return;
    }
    if (!open_credentials(client, 1)) return;
    char resolved[PATH_MAX];
    int shared = !choose.from_isolated || choose.target[0] != '/' || open_shared_resolve(choose.target, resolved, why, sizeof why);
    if (shared && choose.from_isolated && choose.target[0] == '/') base_copy_z(choose.target, sizeof choose.target, resolved);
    int typed = shared ? open_type(choose.target, choose.type, sizeof choose.type) : -1;
    int folder = !with[0] && typed >= 0 && !strcmp(choose.type, "inode/directory");
    int folder_error = folder && !base_native_validate(base_native_find("files"), choose.target, 1) ? errno : 0;
    open_credentials(client, 0);
    if (!shared) { answer(client, "error %s", why); return; }
    if (typed < 0) { answer(client, "error cannot tell what %s is", choose.target); return; }
    const char *prefer = NULL;
    if (with[0]) {
        if (choose.from_isolated && is_host_or_program(with) && opens_type(with, choose.type)) prefer = with;
        else if (!from_root || strcmp(with, "ask") != 0) { deliver(client, with, from_root); return; }
    } else if (folder) {
        if (folder_error) { answer(client, "error cannot show folder: %s", strerror(folder_error)); return; }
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
        (choice.rule == OPEN_RULE_CONTAINER || !(choose.from_isolated && is_host_or_program(choice.preferred))))
        deliver(client, choice.preferred, choice.rule == OPEN_RULE_CONTAINER);
    else if (!desktop_seen()) answer(client, "error the shared display is not on the screen to choose the program%s", "");
    else modal_step(MODAL_SHOW, (struct modal_payload){ .kind = MODAL_CHOOSER, .client = client, .choice = &choice, .prefer = prefer });
    base_open_choice_clear(&choice);
}

/* Unified modal keyboard dispatcher (src: 0=keyboard, 1=gamepad, 2=pointer button). */
static int modal_key(int code, xkb_keysym_t sym, int value, int modifier, int held, int src)
{
    enum modal_kind route = visible_modal;
    int is_question = modal_specs[route].overlay == &question;
    if (src != 2) {
        if (again.pending && !is_question) {
            if (src == 1) report_activity(1);
            return 1;
        }
        if (route == MODAL_NONE) return 0;
        if (modifier || (!src && route != MODAL_LAUNCHER && value != 1) ||
            (is_question && !src && held)) return 1;
        if (src == 1 || value == 1) report_activity(src == 1);
    } else if (!desktop_seen() || !is_question) return 0;

    int enter = code == KEY_ENTER || code == KEY_KPENTER;
    if (route == MODAL_LAUNCHER) {
        int page = launcher.list.area.rows > 1 ? launcher.list.area.rows - 1 : 1;
        if (overlay_list_key(&launcher.list, code, page, &launcher_ovl.dirty) || value != 1) return 1;
        if (enter) launcher_run(launcher.list.selected, 0);
        else if (!(held_mods & (KEYS_CTRL | KEYS_ALT | KEYS_META)) && (sym == XKB_KEY_f || sym == XKB_KEY_F))
            launcher_run(launcher.list.selected, 1);
        else if (code == KEY_ESC) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_LAUNCHER });
        return 1;
    }
    if (is_question) {
        if (!desktop_seen()) return 1;
        if (visible_modal == MODAL_WARNING) {
            if (again.wait_release) return 1;
            int own_tor = again.own_tor, client = again.client;
            if (code == KEY_ESC) {
                say("locachy-bar: %s %s", again.name, own_tor ? "own-tor start cancelled" : "left without a window");
                modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" });
            } else if (enter) {
                char name[OPEN_NAME], target[4096];
                memcpy(name, again.name, sizeof name);
                memcpy(target, again.target, sizeof target);
                modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING });
                if (own_tor && client >= 0) deliver_app(client, name, target, 1);
                else if (own_tor) { say("locachy-bar: %s: starting with its own Tor", name); seat_open(SEAT_OWN_TOR, name, NULL); }
                else { say("locachy-bar: %s: its program again", name); deliver_app(-1, name, NULL, 0); }
            }
            return 1;
        }
        if (code == KEY_ESC) modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER, .reply = "error cancelled" });
        else if (overlay_list_key(&choices, code, 0, &question.dirty)) return 1;
        else if (code >= KEY_1 && code <= KEY_9 && code - KEY_1 < choices.count) {
            if (choices.selected != code - KEY_1) { choices.selected = code - KEY_1; question.dirty = 1; }
        } else if ((enter || code == KEY_A) && choices.selected >= 0 && choices.selected < choices.count) {
            if (!choose.options.all && choices.selected == choices.count - 1) {
                struct base_open_choice choice;
                if (base_open_choose(choose.type, CHOICES, 1, &choice) < 0)
                    say("locachy-bar: cannot list open programs: %s", strerror(errno));
                else {
                    modal_step(MODAL_EXPAND_CHOOSER, (struct modal_payload){ .kind = MODAL_CHOOSER, .choice = &choice });
                    base_open_choice_clear(&choice);
                }
                return 1;
            }
            const char *selected = choose.options.items[choices.selected].name;
            if (code == KEY_A) open_set_rule(choose.type, selected);
            int client = choose.client;
            char name[OPEN_NAME];
            base_copy_z(name, sizeof name, selected);
            modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER });
            deliver(client, name, 1);
        }
        return 1;
    }
    if (code == KEY_ESC) { modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 }); return 1; }
    int horiz = code == KEY_LEFT || code == KEY_RIGHT, page = code == KEY_PAGEUP || code == KEY_PAGEDOWN;
    if (!enter && !page && !horiz && code != KEY_UP && code != KEY_DOWN) return 1;
    if (route == MODAL_QUICK && bar_cc.drag_kind != CC_HIT_NONE) return 1;
    struct { int x, y; } hits[NOTE_HITS_MAX > CC_HITS_MAX ? NOTE_HITS_MAX : CC_HITS_MAX];
    int quick = route == MODAL_QUICK, n = quick ? bar_cc.nhits : center_hits.count;
    int cur = quick ? bar_cc.hover_idx : center_hits.hover;
    for (int i = 0; i < n; i++) {
        const struct cc_hit *cc = &bar_cc.hits[quick ? i : 0];
        const struct note_hit *note = &center_hits.items[quick ? 0 : i];
        hits[i].x = quick ? (cc->kind == CC_HIT_VOL_SLIDER || cc->kind == CC_HIT_BRI_SLIDER ? -1 : (cc->x0 + cc->x1) / 2)
                          : (note->x0 + note->x1) / 2;
        hits[i].y = (quick ? cc->y0 + cc->y1 : note->y0 + note->y1) / 2;
    }
    int best = enter ? (cur >= 0 && cur < n ? cur : -1) : -1;
    if (!enter && !page) {
        long long best_score = 0;
        for (int i = 0; i < n; i++) {
            if (hits[i].x < 0) continue;
            if (cur < 0 || cur >= n || hits[cur].x < 0) { best = i; break; }
            long long dx = hits[i].x - hits[cur].x, dy = hits[i].y - hits[cur].y;
            long long along = horiz ? dx : dy, across = horiz ? dy : dx;
            if (code == KEY_LEFT || code == KEY_UP) along = -along;
            if (along <= 0) continue;
            long long score = along * along + 4 * across * across;
            if (best < 0 || score < best_score) { best = i; best_score = score; }
        }
    }
    if (quick) {
        if (best >= 0 && hits[best].x >= 0 &&
            cc_pointer(&bar_cc, enter ? CC_POINTER_PRESS : CC_POINTER_HOVER, hits[best].x, hits[best].y) &&
            visible_modal == MODAL_QUICK)
            quick_ovl.dirty = 1;
    } else if (best >= 0) {
        if (enter) notes_pointer(&notes_center_ovl, OVERLAY_ACTIVATE, 0, best, BTN_LEFT);
        else if (best != center_hits.hover) { center_hits.hover = best; notes_center_ovl.dirty = 1; }
    } else if (page || code == KEY_UP || code == KEY_DOWN) {
        notes_pointer(&notes_center_ovl, OVERLAY_WHEEL, 1, (code == KEY_UP || code == KEY_PAGEUP ? -1 : 1) * (page ? 4 : 1), 0);
    }
    return 1;
}

static struct wl_xkb_state view_xkb;
static struct wl_xkb_keyboard view_keys = { .xkb = &view_xkb };

/* wl_keyboard events. Until the lent keyboards are grabbed their keys come
 * here too: those handle_kbd_event has from the device. */
static int view_keyboard_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                               union wl_argument *a)
{
    if (opcode != 3) return wl_xkb_keyboard_event(impl, target, opcode, msg, a);
    if (a[3].u == WL_KEYBOARD_KEY_STATE_PRESSED && view_xkb.st && (grabbed || !keys_down))
        modal_key((int)a[2].u, xkb_state_key_get_one_sym(view_xkb.st, a[2].u + 8), 1,
                  wl_xkb_effective_mods(view_xkb.st) & ~KEYS_SHIFT, 0, 0);
    return 0;
}

/* What is typed in a view reaches the bar only through labwc, which gives it
 * to the surface with the focus: dialog o takes the focus. NULL: it closed.
 * The wl_keyboard goes with it: labwc sends every one each keymap the bar
 * types text with. get_keyboard is an error on a seat that never had a
 * keyboard; text_vkbd is one. */
static void view_keyboard(struct overlay *o)
{
    if (o && !seat_dev.keyboard && text_vkbd) {
        view_xkb.ctx = xkb_ctx;
        seat_dev.keyboard = wl_seat_get_keyboard(layer_globals.seat);
        if (seat_dev.keyboard)
            wl_proxy_add_dispatcher((struct wl_proxy *)seat_dev.keyboard, view_keyboard_event, NULL, &view_keys);
    }
    if (!seat_dev.keyboard) return;
    if (o) wl_layer_keyboard_to(&o->l, &o->l);
    else {
        wl_keyboard_release(seat_dev.keyboard);
        seat_dev.keyboard = NULL;
    }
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
            if (osk.vis == OSK_HIDDEN) modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 });
            report_activity(1);
            osk_toggle_focus(1);
        }
        return;
    }
    if (key == K_ACT_CC) {
        report_activity(1);
        modal_step(MODAL_TOGGLE, (struct modal_payload){ .kind = MODAL_QUICK });
        return;
    }
    /* No input is sent to desktop clients except an intentionally chosen
     * on-screen key, via the same callback as touch. */
    if (!again.pending && visible_modal == MODAL_NONE &&
        osk.vis == OSK_FULL && osk_nav(&osk, key, osk_emit_cb, NULL)) {
        report_activity(1);
        if (osk.vis != OSK_HIDDEN) render_osk(&osk_ovl);
        return;
    }
    static const struct { int key, code; } nav[] = {
        { K_UP, KEY_UP }, { K_DOWN, KEY_DOWN }, { K_LEFT, KEY_LEFT }, { K_RIGHT, KEY_RIGHT },
        { K_PGUP, KEY_PAGEUP }, { K_PGDN, KEY_PAGEDOWN }, { '\n', KEY_ENTER }, { 27, KEY_ESC },
    };
    for (size_t i = 0; i < sizeof nav / sizeof *nav; i++)
        if (nav[i].key == key) { modal_key(nav[i].code, XKB_KEY_NoSymbol, repeat ? 2 : 1, 0, 0, 1); return; }
}

static void handle_kbd_event(struct bar_kbd *kbd)
{
    uint16_t released[KEY_MAX + 1];
    int nreleased = 0, fd = kbd->fd;
    struct input_event ev;
    struct gamepad_state *gp = kbd->gp.active ? &kbd->gp : NULL;
    /* Drain queued SYN_DROPPED releases and read evdev events from fd. */
    for (;;) {
        if (nreleased > 0) ev = (struct input_event){ .type = EV_KEY, .code = released[--nreleased] };
        else {
            if (read(fd, &ev, sizeof ev) != sizeof ev) break;
            if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                kbd->dropping = 1;
                if (gp) gamepad_reset(gp);
                continue;
            }
            if (kbd->dropping) {
                if (ev.type != EV_SYN || ev.code != SYN_REPORT) continue;
                kbd->dropping = 0;
                nreleased = base_evdev_sync_released(fd, kbd->down, KEY_MAX + 1, released, KEY_MAX + 1);
                if (nreleased < 0 && errno != ENODEV)
                    say("locachy-bar: cannot resync input device: %s", strerror(errno));
                continue;
            }
            if (gp && gamepad_owns(&ev)) { /* a KEY_* on the pad (volume, record) is a key */
                if (active && gamepad_enabled()) {
                    bar_gamepad_key(gamepad_event(gp, &ev, base_monotonic_ms()), 0);
                    if (visible_modal == MODAL_NONE && !again.pending && osk.vis != OSK_FULL) gamepad_reset(gp);
                }
                continue;
            }
        }
        if (ev.type != EV_KEY || !active || ev.code > KEY_MAX || !nlayouts || ev.value < 0 || ev.value > 2) continue;
        int dl = kbd->layout, caps_before, was_down = kbd->down[ev.code];
        if (dl < 0 || dl >= nlayouts || !layouts[dl].st) continue;
        cur_layout = dl;
        caps_before = caps_locked();
        xkb_keysym_t sym_before = xkb_state_key_get_one_sym(layouts[dl].st, (xkb_keycode_t)ev.code + 8);
        /* X11 modifier bits as librime front ends use them (Num Lock stays in the keysym). */
        int m_before = wl_xkb_effective_mods(layouts[dl].st);
        unsigned int mask_before = (m_before & KEYS_SHIFT ? 1u << 0 : 0) | (caps_before ? 1u << 1 : 0) |
                                   (m_before & KEYS_CTRL ? 1u << 2 : 0) | (m_before & KEYS_ALT ? 1u << 3 : 0) |
                                   (m_before & KEYS_META ? 1u << 6 : 0);
        if (ev.value != 2) {
            int down = ev.value != 0;
            keys_down += down - was_down;
            kbd->down[ev.code] = (uint8_t)down;
            if (down != was_down) { feed_key(dl, ev.code, down); layouts_take_locks(0, dl); }
        }
        int caps_after = caps_locked();
        if (ev.value == 1 && (caps_after != caps_before || sym_before == XKB_KEY_Caps_Lock)) kbd->caps[ev.code] = 1;
        int caps_key = kbd->caps[ev.code];
        if (ev.value == 0) kbd->caps[ev.code] = 0;
        int role = ev.code < 256 ? layouts[dl].role[ev.code] : 0, is_caps = caps_key || (role & KEYS_CAPS);
        int is_mod = (role & ~KEYS_NUM) != 0 || caps_key;
        update_xkb_modifiers();
        if (is_caps && ev.value != 2) { ime_set_caps(caps_after); if (grabbed) render_bot_bar(&ime_bar); }
        int mod_suppress = ev.value != 0 && ime_mode() == IME_MODE_CN && ime_get_menu(&(struct ime_menu){ 0 }) && !is_caps;
        if (grabbed && is_mod && layouts[active_layout].vkbd && !mod_suppress) {
            layout_vkbd(active_layout, LAYOUT_SELECT);
            wl_display_flush(display);
        }
        if (ev.value == 0) {
            if (keys_down == 0) again.wait_release = 0;
            if (grabbed && ime_dispatch(0, caps_key ? XKB_KEY_Caps_Lock : sym_before, mask_before | (1u << 30), 0, -1) < 0) continue;
            int fl = kbd->forwarded[ev.code] - 1;
            kbd->forwarded[ev.code] = 0;
            if (forward_key(fl, (uint32_t)base_monotonic_ms(), ev.code, 0)) wl_display_flush(display);
            if (keys_down == 0 && grabbed != want_grab) set_grab(want_grab);
            continue;
        }
        int mods = held_mods, shift = !!(mods & KEYS_SHIFT), ctrl = mods & KEYS_CTRL;
        int act = keys_action_for(fd, ev.code, mods);
        if (act == K_ACT_HOME || act == K_ACT_LOCK) {
            if (ev.value == 1 && grabbed) { set_grab(0); kill(getppid(), act == K_ACT_HOME ? SIGUSR1 : SIGUSR2); }
            continue;
        }
        if (act == K_ACT_TABLET) {
            if (ev.value == 1 && !was_down && grabbed) { report_activity(0); bar_cc_action(CC_ACT_TABLET_TOGGLE, NULL); }
            continue;
        }
        if (question_active()) { modal_key(ev.code, sym_before, ev.value, is_mod, was_down, 0); continue; }
        if (!act && ev.code == KEY_F1 && (mods & ~KEYS_ALTGR) == KEYS_ALT) {
            if (ev.value == 1) { report_activity(0); modal_step(MODAL_TOGGLE, (struct modal_payload){ .kind = MODAL_LAUNCHER }); }
            continue;
        }
        if (!act && modal_key(ev.code, sym_before, ev.value, is_mod, was_down, 0)) continue;
        if (!act && desktop_wait_generation && ctrl &&
            key_action(keys_sym_to_key((uint32_t)keys_device_char(fd, ev.code, shift), ev.code, mods), mods) == ACT_QUIT &&
            desktop_wait_input(ev.value == 1 && !was_down)) {
            if (ev.value == 1 && !was_down) { report_activity(0); desktop_wait_pressed = 0; }
            continue;
        }
        if (act == K_CTRL_SPACE || act == K_ACT_IME_CN || act == K_ACT_IME_RAW || act == K_ACT_IME_WIDTH) {
            if (ev.value == 1) { report_activity(0); ime_dispatch(act, 0, 0, 0, -1); }
            continue;
        }
        if (bar_control_key(act, ev.value, 0)) continue;
        if (!grabbed) continue;
        if (is_mod || (role & KEYS_NUM)) {
            if (ev.value == 1) report_activity(0);
            if (ime_dispatch(0, caps_key ? XKB_KEY_Caps_Lock : sym_before, mask_before, 0, -1) < 0) continue;
            /* Forward non-lock modifiers (Shift/Ctrl/AltGr); defer Alt/Meta until a combo key. */
            if (ev.value == 1 && is_mod && !(role & (KEYS_ALT | KEYS_META)) && !is_caps &&
                !mod_suppress && !kbd->forwarded[ev.code] && layout_vkbd(dl, LAYOUT_PREPARE)) {
                kbd->forwarded[ev.code] = (uint8_t)(dl + 1);
                forward_key(dl, (uint32_t)base_monotonic_ms(), ev.code, 1);
                wl_display_flush(display);
            }
            if (bot_ime_shown || osk.cand_preedit[0] || ime_get_menu(&(struct ime_menu){ 0 })) {
                render_bot_bar(&ime_bar);
                if (display) wl_display_flush(display);
            }
            continue;
        }
        if (ime_mode() == IME_MODE_CN && width_key(dl, ev.code)) {
            if (ev.value == 1) { report_activity(0); const char *msg = ime_toggle_width(); if (msg) notice(msg); }
            continue;
        }
        if (compose_st && ev.value == 1 && !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META)) && ime_mode() != IME_MODE_RAW &&
            xkb_compose_state_feed(compose_st, xkb_state_key_get_one_sym(layouts[dl].st, (xkb_keycode_t)ev.code + 8)) ==
                XKB_COMPOSE_FEED_ACCEPTED) {
            enum xkb_compose_status st = xkb_compose_state_get_status(compose_st);
            if (st == XKB_COMPOSE_COMPOSED) {
                char utf8[64];
                xkb_compose_state_get_utf8(compose_st, utf8, sizeof utf8);
                if (utf8[0]) vkbd_type_utf8(utf8);
                wl_display_flush(display);
            }
            if (st != XKB_COMPOSE_NOTHING) {
                if (st != XKB_COMPOSE_COMPOSED) report_activity(0);
                if (st != XKB_COMPOSE_COMPOSING) xkb_compose_state_reset(compose_st);
                continue;
            }
        }
        int cand = 0;
        if (!(mods & (KEYS_ALT | KEYS_META | KEYS_ALTGR))) {
            int k = ctrl ? keys_sym_to_key(sym_before, ev.code, mods) : keys_device_char(fd, ev.code, shift);
            if (ctrl ? (k >= K_CTRL_0 && k <= K_CTRL_0 + 9) : (k >= '0' && k <= '9')) cand = k;
        }
        int taken = ime_dispatch(cand, sym_before, mask_before, 0, -1);
        if (taken < 0) continue;
        if (taken) {
            if (ev.value == 1) report_activity(0);
            render_bot_bar(&ime_bar);
            if (display) wl_display_flush(display);
        } else if (layout_vkbd(dl, LAYOUT_PREPARE)) {
            uint32_t t = (uint32_t)base_monotonic_ms();
            if (ev.value == 1 && !kbd->forwarded[ev.code]) {
                for (int d = 0; d < nkbds; d++) {
                    int mdl = kbds[d].layout;
                    if (mdl < 0 || mdl >= nlayouts || !layout_vkbd(mdl, LAYOUT_PREPARE)) continue;
                    for (int c = 1; c < 256; c++) {
                        if (!kbds[d].down[c] || kbds[d].forwarded[c] || kbds[d].caps[c] ||
                            !(layouts[mdl].role[c] & (KEYS_SHIFT | KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR))) continue;
                        kbds[d].forwarded[c] = (uint8_t)(mdl + 1);
                        forward_key(mdl, t, (uint32_t)c, 1);
                    }
                }
                kbd->forwarded[ev.code] = (uint8_t)(dl + 1);
                forward_key(dl, t, ev.code, 1);
            } else if (ev.value == 2 && kbd->forwarded[ev.code]) {
                int fl = kbd->forwarded[ev.code] - 1;
                struct zwp_virtual_keyboard_v1 *k = fl < nlayouts ? layout_vkbd(fl, LAYOUT_SELECT) : NULL;
                if (k) vkbd_key(k, t, ev.code, VKBD_REPEAT);
            }
            if (bot_ime_shown || osk.cand_preedit[0] || ime_get_menu(&(struct ime_menu){ 0 })) render_bot_bar(&ime_bar);
            wl_display_flush(display);
        }
    }
}

/* wl_registry dispatcher (wayland.xml opcodes: 0=global, 1=global_remove). */
static int reg_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                     union wl_argument *a)
{
    (void)impl; (void)msg;
    uint32_t name = a[0].u;
    if (opcode == 1) {
        struct bar **p = bar_for_output(NULL, &name), *b = *p;
        if (!b) return 0;
        say("locachy-bar: screen %u went away", name);
        reset_keyboard_state();
        modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 }); /* the screens it was opened over changed */
        layer_destroy(&b->catcher, NULL, OVERLAY_REBUILD);
        *p = b->next;
        for (size_t i = 0; i < G_N_ELEMENTS(overlays); i++) {
            struct overlay *o = overlays[i];
            if (o->pin == b->output) o->pin = NULL;
            if (o->output == b->output) layer_destroy(&o->l, o, OVERLAY_REBUILD);
        }
        wl_toplevel_drop_output(win_list.first, b->output);
        for (struct window *w = FIRST_WIN; w; w = (struct window *)w->tl.next)
            if (w->last == b->output) w->last = NULL;
        destroy_bar_surface(b);
        wl_output_unwatch(&b->l.watch);
        free(b);
        bar_draw.dirty = 1;
        return 0;
    }
    if (opcode != 0) return 0;
    struct wl_registry *reg = target;
    const char *iface = a[1].s;
    uint32_t ver = a[2].u;
    static const struct wl_binding globals[] = {
        /* SHM frames use wl_surface.damage_buffer, which needs version 4. */
        { .type = &wl_compositor_interface, .max = 4, .min = 4, .slot = &layer_globals.compositor },
        { .type = &wl_shm_interface, .max = 1, .slot = &layer_globals.shm },
        { .type = &zwlr_layer_shell_v1_interface, .max = 1, .slot = &layer_globals.layer_shell },
        { .type = &zwp_virtual_keyboard_manager_v1_interface, .max = 1, .slot = &vkbd_mgr },
        { .type = &zwp_input_method_manager_v2_interface, .max = 1, .slot = &im_mgr },
        { .type = &wp_fractional_scale_manager_v1_interface, .max = 1, .slot = &layer_globals.scale_mgr },
        { .type = &wp_viewporter_interface, .max = 1, .slot = &layer_globals.viewporter },
        { .type = &zwp_relative_pointer_manager_v1_interface, .max = 1, .slot = &relative_mgr },
        { .type = &wl_seat_interface, .max = WL_KEYBOARD_RELEASE_SINCE_VERSION, .slot = &layer_globals.seat },
    };
    int had_seat = layer_globals.seat != NULL;
    const struct wl_binding *bound = wl_bind_table(reg, name, iface, ver, globals, G_N_ELEMENTS(globals), 0);
    if (!had_seat && layer_globals.seat) wl_seat_devices_attach(&seat_dev, layer_globals.seat);
    if (bound) {
        if (!im && im_mgr && layer_globals.seat &&
            (bound->slot == &im_mgr || bound->slot == &layer_globals.seat)) {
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
            if (wl_output_watch(&b->l.watch, reg, name, ver) < 0) {
                say("locachy-bar: cannot bind screen %u: %s", name, strerror(errno));
                free(b);
                return 0;
            }
            b->output = b->l.watch.snapshot.output;
            b->since = -10;
            b->next = bars;
            bars = b;
            say("locachy-bar: screen %u appeared", name);
        }
    }
    return 0;
}

/* Container notifications cannot indefinitely defer in-place exec. Only the
 * replacement check re-stats the executable and waits for socket requests. */
static int exec_ready(enum exec_check check)
{
    int clear = !again.pending && visible_modal == MODAL_NONE && !notes_stats(NULL, NULL, 1) && !ime_bar.l.surf;
    if (check == EXEC_DISPLAY) return exec_wanted && clear;
    struct stat st;
    exec_wanted = exe_known && stat(exe_path, &st) == 0 && S_ISREG(st.st_mode) && access(exe_path, X_OK) == 0 &&
        !base_stat_matches(&st, &exe_stat, BASE_STAT_MTIME);
    for (int channel = 0; channel < BAR_SEAT; channel++) for (int i = 0; i < BAR_PENDING; i++)
        if (pending[channel][i].until) return 0;
    return exec_wanted && time(NULL) >= st.st_mtime + EXE_SETTLE && clear;
}

static void bar_exec(void)
{
    exec_wanted = 0;
    sigset_t previous;
    if (sigprocmask(SIG_BLOCK, &seat_signals, &previous) < 0) {
        say("locachy-bar: cannot prepare to run %s: %s", exe_path, strerror(errno));
        return;
    }
    if (atomic_load(&signal_events)) {
        exec_wanted = 1;
        sigprocmask(SIG_SETMASK, &previous, NULL);
        return;
    }
    say("locachy-bar: %s is a new build: running it in place (pid %d)", exe_path, (int)getpid());
    set_grab(0); ime_done();
    /* Queued signals (ActionInvoked, NotificationClosed) reach their apps first. */
    for (struct tray *t = trays; t; t = t->next) if (t->conn) g_dbus_connection_flush_sync(t->conn, NULL, NULL);
    if (host_notes.conn) g_dbus_connection_flush_sync(host_notes.conn, NULL, NULL);
    if (display) wl_display_flush(display);
    char number[16], list[MAX_KBDS * 12] = "";
    size_t used = 0;
    for (int i = 0; i < nkbds; i++) {
        fcntl(kbds[i].fd, F_SETFD, 0);
        used += (size_t)snprintf(list + used, sizeof list - used, "%s%d", i ? "," : "", kbds[i].fd);
    }
    if (nkbds) setenv("LOCACHY_BAR_KEYBOARDS", list, 1);
    if (bar_locks >= 0) { snprintf(number, sizeof number, "%d", bar_locks); setenv("LOCACHY_BAR_LOCKS", number, 1); }
    for (size_t i = 0; i < G_N_ELEMENTS(bar_channels); i++) {
        int fd = *bar_channels[i].fd;
        if (fd < 0) continue;
        fcntl(fd, F_SETFD, 0);
        snprintf(number, sizeof number, "%d", fd);
        setenv(bar_channels[i].env, number, 1);
    }
    if (!active) setenv("LOCACHY_BAR_RELEASED", "1", 1);
    execv(exe_path, bar_argv);
    int error = errno;
    for (int i = 0; i < nkbds; i++) fcntl(kbds[i].fd, F_SETFD, FD_CLOEXEC);
    for (size_t i = 0; i < G_N_ELEMENTS(bar_channels); i++) {
        if (*bar_channels[i].fd >= 0) fcntl(*bar_channels[i].fd, F_SETFD, FD_CLOEXEC);
        unsetenv(bar_channels[i].env);
    }
    unsetenv("LOCACHY_BAR_KEYBOARDS"); unsetenv("LOCACHY_BAR_LOCKS"); unsetenv("LOCACHY_BAR_RELEASED");
    ime_init(NULL, NULL); set_grab(want_grab);
    sigprocmask(SIG_SETMASK, &previous, NULL);
    say("locachy-bar: cannot run %s (%s); this one goes on", exe_path, strerror(error));
}

/* Earliest tick, or -1 if none. Only a desktop that somebody sees needs a clock tick. */
static int wait_ms(void)
{
    int seen = desktop_seen();
    if (bar_draw.dirty || (active && osk.vis != OSK_HIDDEN && osk.dirty && !(osk_ovl.l.surf && !osk_ovl.l.configured))) return 0;
    const struct overlay *o = modal_specs[visible_modal].overlay;
    if (o && o->dirty) return 0;
    double now = uptime(), next = -1, tray = tray_due();
    min_due(&next, toast_expire);
    min_due(&next, tray);
    if (!host_notes.generation) min_due(&next, host_notes.retry_at);
    if (activation.name[0]) min_due(&next, activation.due);
    if (again.pending || visible_modal == MODAL_WARNING) {
        min_due(&next, again.until);
        if (again.pending && seen && visible_modal != MODAL_CHOOSER) min_due(&next, now);
    }
    if (exec_ready(EXEC_DISPLAY))
        min_due(&next, now + 1.0);
    for (int i = 0; seen && visible_modal != MODAL_NOTES && i < nnotes; i++)
        min_due(&next, note_due(&notes[i]));
    for (struct bar *b = bars; b; b = b->next) min_due(&next, bar_due(b));
    double ms = next < 0 ? -1 : next <= now ? 0 : (int)((next - now) * 1000) + 1;
    int64_t mono_ms = base_monotonic_ms();
    if (osk_hide_due >= 0)
        min_due(&ms, osk_hide_due <= (double)mono_ms ? 0 : (int)(osk_hide_due - (double)mono_ms) + 1);
    if (active && osk.vis != OSK_HIDDEN) min_due(&ms, osk_next_deadline_ms(&osk, mono_ms));
    if (active && (visible_modal != MODAL_NONE || again.pending || osk.vis == OSK_FULL) && gamepad_enabled())
        for (int i = 0; i < nkbds; i++) min_due(&ms, gamepad_next_ms(&kbds[i].gp, mono_ms));
    if (seen) {
        int step;
        base_wall_period(5, &step);
        min_due(&ms, step);
    }
    return (int)ms;
}

int main(int argc, char **argv)
{
    (void)argc;
    if (!keyboard_signals_setup(SEAT_SIGNALS_REGISTER)) return 1;
    exe_record(argv);
    display = wl_display_connect_wait();
    if (!display) return 1;

    win_list.ops = &win_ops;
    seat_dev.pointer_event = pointer_event;
    seat_dev.on_pointer_made = relative_made;
    seat_dev.on_pointer_lost = relative_lost;
    seat_dev.touch_event = touch_event;
    seat_dev.on_touch_lost = touch_clear;
    struct wl_registry *registry = wl_display_get_registry(display);
    if (!registry || wl_proxy_add_dispatcher((struct wl_proxy *)registry, reg_event, NULL, NULL) < 0) {
        say("locachy-bar: cannot watch Wayland globals: %s", strerror(errno));
        return 1;
    }
    wl_display_roundtrip(display);
    if (!layer_globals.compositor || !layer_globals.shm || !layer_globals.layer_shell) return 1;

    cursor.surface = wl_compositor_create_surface(layer_globals.compositor);
    init_xkb();
    if (!nlayouts) return 1;
    bar_inherit();
    ime_width_reload();
    ime_init(NULL, NULL);
    base_tablet_state(TABLET_STATE, NULL, &bar_tablet_on);
    osk_init(&osk, 1);
    osk_set_ime_fetch(&osk, bar_ime_fetch, NULL);
    osk_config_reload();
    if (keys_link >= 0) control_send_fields(keys_link, (const char *const[]){ "desktop-wait?", NULL });
    app_states_query();

    if (vkbd_mgr && layer_globals.seat) {
        text_vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkbd_mgr, layer_globals.seat);
        layout_vkbd(active_layout, LAYOUT_RESTORE); /* the system's layout's virtual keyboard */
    }

    check_bars();
    wl_display_roundtrip(display);
    bar_listen();
    tray_scan();
    base_audio_set_persistent(1);
    if (!keyboard_signals_setup(SEAT_SIGNALS_UNBLOCK)) return 1;

    int wl_fd = wl_display_get_fd(display);
    long long last_second = 0;

    enum { POLL_WAYLAND, POLL_CHANNELS, POLL_KBDS = POLL_CHANNELS + BAR_CHANNEL_COUNT };
    for (;;) {
        if (atomic_load(&signal_events) && !keyboard_signals()) return 1;
        if (active && desktop_wait_generation && !desktop_wait.l.surf) render_desktop_wait(&desktop_wait);
        if (exec_wanted && exec_ready(EXEC_REPLACEMENT)) bar_exec(); /* returns only if the new executable cannot be run */
        wl_display_flush(display);
        struct pollfd p[POLL_KBDS + MAX_KBDS + BASE_STATUS_POLL_MAX + 3 + BAR_SEAT * BAR_PENDING];
        int nbase = POLL_KBDS + nkbds, gtimeout = -1;
        p[POLL_WAYLAND] = (struct pollfd){ .fd = wl_fd, .events = POLLIN };
        for (size_t i = 0; i < G_N_ELEMENTS(bar_channels); i++)
            p[POLL_CHANNELS + i] = (struct pollfd){ .fd = *bar_channels[i].fd, .events = POLLIN };
        for (int i = 0; i < nkbds; i++) p[POLL_KBDS + i] = (struct pollfd){ .fd = kbds[i].fd, .events = POLLIN };
        /* GLib (tray D-Bus, NetworkManager, BlueZ, power uevents) and PipeWire share one poll. */
        int nstatus = base_status_poll_prepare(p + nbase, BASE_STATUS_POLL_MAX, &gtimeout);
        int tray_poll = nbase + nstatus, wake_poll = tray_poll + 1, chooser_poll = wake_poll + 1;
        p[tray_poll] = (struct pollfd){ .fd = tray_watch, .events = POLLIN }; /* -1, -2: ignored */
        p[wake_poll] = (struct pollfd){ .fd = wake_pipe[0], .events = POLLIN };
        p[chooser_poll] = (struct pollfd){ .fd = choose.client, .events = POLLERR | POLLHUP };
        double timeout = wait_ms();
        min_due(&timeout, gtimeout);
        int64_t now_ms = base_monotonic_ms();
        int peers_poll = chooser_poll + 1;
        for (int channel = 0; channel < BAR_SEAT; channel++) for (int i = 0; i < BAR_PENDING; i++) {
            const struct bar_peer *peer = &pending[channel][i];
            p[peers_poll + channel * BAR_PENDING + i] = (struct pollfd){ .fd = peer->until ? peer->fd : -1, .events = POLLIN };
            if (peer->until) min_due(&timeout, peer->until > now_ms ? (int)(peer->until - now_ms) : 0);
        }
        int polled = poll(p, (nfds_t)(peers_poll + BAR_SEAT * BAR_PENDING), (int)timeout), poll_errno = errno;
        if (polled > 0 && p[wake_poll].revents && !keyboard_signals()) return 1;
        if (polled > 0 && tray_watch >= 0 && (p[tray_poll].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            short events = p[tray_poll].revents;
            if ((events & (POLLERR | POLLHUP | POLLNVAL)) ||
                ((events & POLLIN) && base_inotify_drain(tray_watch, 32, NULL, NULL) < 0)) {
                close(tray_watch);
                tray_watch = -1;
                tray_watching = 0;
            }
            tray_changed = 1;
        }
        int changed = base_status_poll_dispatch(p + nbase, nstatus, polled, desktop_seen());
        if (changed & BASE_STATUS_TABLET) {
            base_tablet_state(TABLET_STATE, NULL, &bar_tablet_on);
            for (struct bar *b = bars; b; b = b->next) bar_sync_height(b);
            if (osk_text_input(&osk, osk.text_active, osk_policy, bar_tablet_on)) osk_sync_surface();
        }
        if (changed) status_changed();
        if (polled < 0) { if (poll_errno == EINTR) continue; break; }
        if ((p[POLL_WAYLAND].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(display) < 0) break;
        if (p[chooser_poll].fd >= 0 && p[chooser_poll].fd == choose.client &&
            (p[chooser_poll].revents & (POLLERR | POLLHUP | POLLNVAL)))
            modal_step(MODAL_PEER_GONE, (struct modal_payload){ .kind = MODAL_CHOOSER });
        now_ms = base_monotonic_ms();
        for (int channel = 0; channel < BAR_SEAT; channel++) {
            for (int i = 0; i < BAR_PENDING; i++)
                socket_step(&pending[channel][i], channel, p[peers_poll + channel * BAR_PENDING + i].revents, now_ms);
            if (p[POLL_CHANNELS + channel].revents & POLLIN) socket_step(NULL, channel, 0, now_ms);
        }
        int dead = 0, held = nkbds;
        for (int i = 0; i < held; i++) {
            if (p[POLL_KBDS + i].revents & (POLLHUP | POLLERR | POLLNVAL)) dead = 1;
            else if (p[POLL_KBDS + i].revents & POLLIN) handle_kbd_event(&kbds[i]);
        }
        if (dead) reconcile_keyboards(NULL, -1);
        if (p[POLL_CHANNELS + BAR_SEAT].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) keyboards_message(); /* after queued keys */
        if (active && gamepad_enabled()) {
            long long now = base_monotonic_ms();
            for (int i = 0; i < nkbds && active; i++) {
                if (visible_modal != MODAL_NONE || again.pending || osk.vis == OSK_FULL) bar_gamepad_key(gamepad_tick(&kbds[i].gp, now), 1);
                else gamepad_reset(&kbds[i].gp);
            }
        }
        if (choose.client >= 0 && !desktop_seen())
            modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER,
                .reply = "error the shared display left the screen" });
        osk_hide_tick((double)base_monotonic_ms());
        if (osk.vis != OSK_HIDDEN) {
            if (!active) {
                if (osk_ovl.l.surf) layer_destroy(&osk_ovl.l, &osk_ovl, OVERLAY_REBUILD);
            } else if (!osk_ovl.l.surf || osk_ovl.l.configured) {
                if (osk_tick(&osk, base_monotonic_ms(), osk_emit_cb, NULL) || osk.dirty || !osk_ovl.l.surf)
                    render_osk(&osk_ovl);
            }
        }
        if (toast_expire >= 0 && uptime() >= toast_expire) render_bot_bar(&ime_bar);
        tray_scan();
        tray_activation_step(NULL);
        modal_step(MODAL_TICK, (struct modal_payload){ 0 });
        modal_step(MODAL_REPAINT, (struct modal_payload){ 0 });
        notes_tick();
        check_bars();
        /* Refresh status every 5 s (aligned with minute rollovers, only while
         * on screen: the clock, memory, CPU), or at once on any event (network,
         * Bluetooth, power supply, volume); bar_signature() skips drawing and
         * surface commit when nothing visually changed. */
        long long tick = base_wall_period(5, NULL);
        if (bar_draw.dirty || (tick != last_second && desktop_seen())) {
            bar_draw.dirty = 0;
            last_second = tick;
            if (visible_modal == MODAL_LAUNCHER) {
                launcher_refresh_states(0); /* without process 1's states: the cgroups since the last look */
                modal_step(MODAL_REPAINT, (struct modal_payload){ 0 });
            }
            render_bars();
            for (size_t i = 0; i < G_N_ELEMENTS(overlays); i++) {
                struct overlay *o = overlays[i];
                struct wl_output *want = overlay_screen(o);
                /* A question outlives its screen: a view may begin or end meanwhile. */
                if (o->l.surf ? want && want != o->output : o == modal_specs[visible_modal].overlay && bars) o->render(o);
            }
        }
    }

    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_CHOOSER, .reply = "error cancelled" });
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_WARNING, .reply = "error cancelled" });
    modal_step(MODAL_CLOSE_POPUPS, (struct modal_payload){ 0 });
    base_audio_set_persistent(0);
    set_grab(0);
    if (im) zwp_input_method_v2_destroy(im);
    if (text_vkbd) zwp_virtual_keyboard_v1_destroy(text_vkbd);
    for (struct bar *b = bars; b; b = b->next) { destroy_bar_surface(b); wl_output_unwatch(&b->l.watch); }
    for (size_t i = 0; i < G_N_ELEMENTS(overlays); i++) layer_destroy(&overlays[i]->l, overlays[i], OVERLAY_REBUILD);
    keys_release();
    ime_done();
    for (size_t i = 0; i < G_N_ELEMENTS(bar_channels); i++)
        if (bar_channels[i].path && *bar_channels[i].fd >= 0) unlink(bar_channels[i].path);
    return 0;
}
