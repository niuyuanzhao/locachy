/*
 * The window transport for the software canvas. The base draws its picture
 * as on a screen; here an xdg-shell toplevel shows it in wl_shm buffers (two,
 * one frame in flight), sized to the configured window at the preferred
 * fractional scale (wp_viewporter presents it at the logical size). The
 * seat's keyboard, with the compositor's keymap, compose sequences and
 * repeat, becomes the base's keys; its pointer becomes the base's pointer
 * events (pointer.c), in pixels of the picture. Chosen only by
 * LOCACHY_BACKEND=wayland (screen.c). Selections and dragging are the data
 * device's (wayland-data.c): it gets the connection, the seat, the surface
 * and the serials of the input events. No DRM or input device is opened.
 */
#ifdef CONFIG_WAYLAND
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include "file-io.h"
#include "wl-client.h"
#include "wl-layer.h"
#include "wl-output.h"
#include "wl-xkb.h"
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>

#include "internal.h"
#define WL_BACKEND_IMPLEMENTATION
#include "include/wayland-backend.h"
/* The data device is part of every window build: its functions are needed
 * here (strong references), so a build without wayland-data.o fails to link
 * instead of calling a missing function. */
#define WL_DATA_IMPLEMENTATION
#include "include/wayland-data.h"
#include "xdg-shell-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"

#define MAX_SIDE 16384        /* pixels of a buffer's side, as a bound on its memory */
#define DEFAULT_W 1100        /* the window's first logical size, when the compositor leaves it to us */
#define DEFAULT_H 760
#define FLOAT_W 760           /* centered floating overlay logical size (LOCACHY_WINDOW_FLOATING=1) */
#define FLOAT_H 480
#define KEYS 64               /* keys typed and not read yet */
#define DATA_FDS 16           /* transfers of the data device polled at once */
#define SCROLL_PIXELS 15.0    /* finger and continuous scrolling per wheel step (pointer.c's) */
#define CLOSE_AGAIN_S 3.0     /* a second close this soon after an unanswered K_CLOSE ends the program */

/* A close request becomes K_CLOSE; the program answers by leaving, or by
 * key_close_kept() when it stays open on purpose. */
enum { CLOSE_NONE, CLOSE_QUEUED, CLOSE_READ };


struct buffer_damage { int x0, y0, x1, y1; };

struct key {
    struct key_queued q; /* first: keys_purge_repeats */
    char text[64], name[64];
};

static struct backend_state {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_fractional_scale_manager_v1 *fractional;
    struct wp_viewporter *viewporter;
    struct zxdg_decoration_manager_v1 *decorations;
    struct wl_seat *seat;
    struct zwp_text_input_manager_v3 *text_input_manager;
    struct zwp_text_input_v3 *text_input;
    uint32_t seat_name, text_input_manager_name;
    int want_text_input, text_input_entered;

    struct wl_layer_output content;  /* shared surface, scale and frame ownership */
    struct wl_overlay_globals layer_globals;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *decoration;
    int decoration_mode;      /* the compositor's answer: 0 none yet, 1 client side, 2 server side */
    int floating;             /* 1: centered always-on-top overlay (LOCACHY_WINDOW_FLOATING=1) */
    struct wl_shm_buf buffers[2];
    struct buffer_damage damage[2];

    struct wl_seat_devices devices;
    struct wl_xkb_state xkb;
    struct xkb_compose_table *compose_table;
    struct xkb_compose_state *compose;
    int mods, use_key_mods, keyboard_focused, repeat_fd, repeat_rate, repeat_delay;
    unsigned keyboard_focus_generation;
    uint32_t repeat_code, keyboard_serial, button_serial, press_serial, enter_serial;
    int32_t touch_press_id;
    int touch_press_active;
    int theme_fd, theme_dirty;  /* rc.conf replaced or edited; request a new picture */

    struct wl_cursor_state cursor;
    int cursor_shape;

    int (*resize)(int width, int height, double scale);
    void (*on_frame)(void);
    int configured, closed, held, frame_due, name_keys;
    int ready_fd;             /* the launcher's readiness pipe until the first picture; 0: none */
    int close_state;          /* CLOSE_*: the close requests' K_CLOSE */
    double close_read_at;     /* when the program read the last K_CLOSE */
    int pending_w, pending_h, bounds_w, bounds_h, logical_w, logical_h, pixel_w, pixel_h;
    int layer_h, layer_px_h, card_y; /* the padded layer's height and the card's pixel offset */
    unsigned clear_padding;   /* which SHM slots still have the previous card placement */
    int integer_scale, buffer_scale_set;
    double scale;
    unsigned events;          /* what a caller would see changed: keys, pointer, size, close */

    int last_axis_source, active_axes;
    struct {
        double v[2], v120[2];
        int disc[2], source, axes, value120_axes;
    } axis;
} w = { .repeat_fd = -1, .theme_fd = -1, .integer_scale = 1, .cursor_shape = CURSOR_ARROW };

static struct key keyq[KEYS], last_key;
static int khead, klen;

uint32_t wl_backend_keyboard_serial(void) { return w.keyboard_serial; }
uint32_t wl_backend_button_serial(void) { return w.button_serial; }
uint32_t wl_backend_press_serial(void) { return w.press_serial; }
int wl_backend_keyboard_focused(void) { return w.keyboard_focused; }
unsigned wl_backend_keyboard_focus_generation(void) { return w.keyboard_focus_generation; }
int wl_backend_window(void) { return w.display != NULL && w.configured; }
int wl_backend_theme_changed(void)
{
    if (!w.theme_dirty) return 0;
    w.theme_dirty = 0;
    return 1;
}
int wl_backend_modifiers(void) { return w.use_key_mods ? last_key.q.mods : w.mods; }
void wl_backend_live_modifiers(void) { w.use_key_mods = 0; }
const char *wl_backend_text(void) { return last_key.text; }
const char *wl_backend_key_name(void) { return last_key.name; }
void wl_backend_name_keys(int on) { w.name_keys = !!on; }

int wl_backend_next_key(void)
{
    if (klen == 0) return 0;
    while (klen) {
        last_key = keyq[khead];
        khead = (khead + 1) % KEYS;
        klen--;
        /* K_CLOSE is a window request, not a keyboard event. */
        if (last_key.q.key == K_CLOSE || !base_raw_exclusive || !base_raw_exclusive()) break;
        last_key.q.key = 0;
    }
    if (!last_key.q.key) return 0;
    w.use_key_mods = 1;
    if (last_key.q.key == K_CLOSE) {
        w.close_state = CLOSE_READ;
        w.close_read_at = base_monotonic();
    }
    return last_key.q.key;
}

void wl_backend_close_kept(void) { if (w.close_state == CLOSE_READ) w.close_state = CLOSE_NONE; }
int wl_backend_close_forced(void) { return w.close_state == CLOSE_READ && w.closed; }
int wl_backend_decoration(void) { return w.decoration_mode; }

/* ---- the keyboard ---- */

static void put_key(int key, const char *text, xkb_keysym_t sym, uint32_t code, int is_repeat)
{
    if (klen == KEYS) { /* the oldest goes, as a full evdev queue drops */
        khead = (khead + 1) % KEYS;
        klen--;
    }
    struct key *k = &keyq[(khead + klen++) % KEYS];
    k->q = (struct key_queued){ .key = key, .mods = w.mods, .code = code, .repeat = is_repeat ? 1 : 0 };
    base_copy_z(k->text, sizeof k->text, text);
    if (sym == XKB_KEY_NoSymbol) {
        k->name[0] = '\0';
    } else {
        /* The name a binding gives it, as keys_last_name has them. */
        uint32_t c = xkb_keysym_to_utf32(sym);
        if (sym == XKB_KEY_space) base_copy_z(k->name, sizeof k->name, "Space");
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) base_copy_z(k->name, sizeof k->name, "Enter");
        else if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) base_copy_z(k->name, sizeof k->name, "Tab");
        else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            snprintf(k->name, sizeof k->name, "%c", (char)(c >= 'a' && c <= 'z' ? c - 32 : c));
        else if (xkb_keysym_get_name(sym, k->name, sizeof k->name) < 0) k->name[0] = '\0';
    }
    w.events++;
}

/* base_raw_emit derives momentary modifiers from the keys held in the raw
 * session before this event, including on release and repeat. Only pass lock
 * bits from the compositor's current mask, as on evdev: a key that changes
 * them is reported before the change. Do not advance the client XKB state;
 * wl_keyboard.modifiers owns it for local text and actions. */
static void raw_key(uint32_t code, xkb_keysym_t sym, uint32_t state, int local)
{
    int caps = xkb_state_mod_name_is_active(w.xkb.st, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
    int num = xkb_state_mod_name_is_active(w.xkb.st, XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED) > 0;
    uint32_t locks = (caps ? 1u : 0u) | (num ? 2u : 0u);
    uint32_t mods = (caps ? KEYS_CAPS : 0u) | (num ? KEYS_NUM : 0u) |
                    (xkb_state_mod_name_is_active(w.xkb.st, "Mod5", XKB_STATE_MODS_EFFECTIVE) > 0 ?
                     (uint32_t)KEYS_ALTGR : 0u);
    base_raw_emit(BASE_RAW_WAYLAND_DEVICE, code, sym, mods, locks, state, local);
}

static void key_pressed(uint32_t code, int is_repeat)
{
    if (!w.xkb.st || (base_raw_exclusive && base_raw_exclusive())) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(w.xkb.st, code + 8);
    if (sym == XKB_KEY_NoSymbol) return;
    int bare = !(w.mods & (KEYS_CTRL | KEYS_ALT | KEYS_META));
    int key = keys_sym_to_key(sym, (int)code, w.mods); /* as keys.c's evdev keys and the terminal's */
    if (key) {
        if (w.compose) xkb_compose_state_reset(w.compose);
        put_key(key, "", sym, code, is_repeat);
        return;
    }
    char text[64] = "";
    if (bare && w.compose && xkb_compose_state_feed(w.compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        switch (xkb_compose_state_get_status(w.compose)) {
        case XKB_COMPOSE_COMPOSING:
            return;
        case XKB_COMPOSE_COMPOSED:
            xkb_compose_state_get_utf8(w.compose, text, sizeof text);
            xkb_compose_state_reset(w.compose);
            break;
        case XKB_COMPOSE_CANCELLED:
            xkb_compose_state_reset(w.compose);
            return;
        case XKB_COMPOSE_NOTHING:
            break;
        }
    }
    if (!text[0]) xkb_state_key_get_utf8(w.xkb.st, code + 8, text, sizeof text);
    unsigned char first = (unsigned char)text[0];
    if (first >= 0x20 && first < 0x7F && text[1] == '\0') {
        put_key(first, text, sym, code, is_repeat);
    } else if (first >= 0x80 && bare) {
        put_key(K_TEXT, text, sym, code, is_repeat);
    } else if (!first && w.name_keys && !keys_sym_is_modifier(sym)) {
        put_key(K_NAMED, "", sym, code, is_repeat);
    }
}

static void stop_repeat(void)
{
    w.repeat_code = 0;
    if (w.repeat_fd >= 0) timerfd_settime(w.repeat_fd, 0, &(struct itimerspec){ 0 }, NULL);
}

static void keyboard_unfocus(void)
{
    w.keyboard_focused = 0; w.keyboard_focus_generation++; w.mods = 0;
    wl_backend_live_modifiers();
    if (base_raw_cancel) base_raw_cancel();
    stop_repeat();
    if (w.compose) xkb_compose_state_reset(w.compose);
}

/* wl_keyboard events in wayland.xml. */
static int keyboard_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                          union wl_argument *a)
{
    (void)impl; (void)target; (void)msg;
    switch (opcode) {
    case 0: /* keymap */
        if (wl_xkb_keymap(&w.xkb, a[0].u, a[1].h, a[2].u) < 0) {
            say("window: the compositor's keymap cannot be compiled; keys stay as they were");
            break;
        }
        w.mods = 0;
        if (base_raw_cancel) base_raw_cancel();
        stop_repeat();
        break;
    case 1: /* enter */
        w.keyboard_serial = a[0].u; w.keyboard_focused = 1; w.keyboard_focus_generation++;
        break;
    case 2: keyboard_unfocus(); break; /* leave */
    case 3: { /* key */
        w.keyboard_serial = a[0].u;
        uint32_t code = a[2].u;
        int down = a[3].u == WL_KEYBOARD_KEY_STATE_PRESSED;
        if (base_raw_emit && w.xkb.st) {
            xkb_keysym_t sym = xkb_state_key_get_one_sym(w.xkb.st, code + 8);
            int local = 0;
            if (down && !(base_raw_exclusive && base_raw_exclusive())) {
                /* Modifiers arrive after the key; include the pressed key's
                 * modifier role for local modifier-only bindings. */
                int held = w.mods | keys_sym_modifier(sym);
                int action = keys_action_for(-1, (int)code, held);
                local = key_action_is_system(action);
            }
            raw_key(code, sym, (uint32_t)down, local);
            w.events++;
        }
        if (!down) {
            if (code == w.repeat_code) stop_repeat();
            klen = keys_purge_repeats(keyq, sizeof keyq[0], KEYS, khead, klen, code);
            break;
        }
        key_pressed(code, 0);
        if (w.xkb.map && w.repeat_rate > 0 && xkb_keymap_key_repeats(w.xkb.map, code + 8) && w.repeat_fd >= 0) {
            long interval = 1000000000L / w.repeat_rate;
            struct itimerspec t = {
                .it_value = { w.repeat_delay / 1000, (long)(w.repeat_delay % 1000) * 1000000L },
                .it_interval = { interval / 1000000000L, interval % 1000000000L },
            };
            if (t.it_value.tv_sec == 0 && t.it_value.tv_nsec == 0) t.it_value.tv_nsec = 1;
            w.repeat_code = code;
            timerfd_settime(w.repeat_fd, 0, &t, NULL);
        }
        break;
    }
    case 4: /* modifiers */
        if (klen == 0) wl_backend_live_modifiers();
        if (w.keyboard_focused) w.keyboard_serial = a[0].u;
        wl_xkb_modifiers(&w.xkb, a[1].u, a[2].u, a[3].u, a[4].u);
        w.mods = wl_xkb_effective_mods(w.xkb.st);
        break;
    case 5: /* repeat_info */
        w.repeat_rate = a[0].i > 0 && a[0].i <= 1000 ? a[0].i : 0;
        w.repeat_delay = a[1].i > 0 && a[1].i <= 10000 ? a[1].i : 600;
        break;
    }
    return 0;
}

/* ---- the pointer ---- */

static int picture_coord(wl_fixed_t v, int y)
{
    int layer = y && w.content.layer;
    int logical = layer ? w.layer_h : y ? w.logical_h : w.logical_w;
    int pixel = layer ? w.layer_px_h : y ? w.pixel_h : w.pixel_w;
    double p = wl_fixed_to_double(v);
    return (int)floor(logical > 0 ? p * pixel / logical : p) - (layer ? w.card_y : 0);
}

/* The cursor the base asked for, at the window's scale (in whole pixels:
 * cursor themes come in integer sizes). */
static void show_cursor(void)
{
    if (!w.enter_serial) return;
    static const char *const text_names[] = { "xterm", "text", NULL };
    static const char *const arrow_names[] = { "left_ptr", "default", NULL };
    const char *const *names = w.cursor_shape == CURSOR_NONE ? NULL :
                              w.cursor_shape == CURSOR_TEXT ? text_names : arrow_names;
    wl_cursor_apply(&w.cursor, w.shm, w.devices.pointer, w.enter_serial, (uint32_t)lround(w.scale * 120), names);
}

void wl_backend_cursor(int shape)
{
    if (shape == w.cursor_shape) return;
    w.cursor_shape = shape;
    show_cursor();
}

static void pointer_unfocus(void)
{
    w.enter_serial = 0;
    memset(&w.axis, 0, sizeof w.axis);
    w.last_axis_source = w.active_axes = 0;
    pointer_window_leave();
    w.events++;
}

/* wl_pointer events in wayland.xml; an axis is 0 vertical or 1 horizontal. */
static int pointer_wire_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                              union wl_argument *a)
{
    (void)impl; (void)target; (void)msg;
    int axis = opcode >= 8 ? a[0].u != WL_POINTER_AXIS_VERTICAL_SCROLL : 0; /* axis_discrete, axis_value120 */
    switch (opcode) {
    case 0: /* enter */
    case 2: { /* motion */
        int at = opcode == 0 ? 2 : 1;
        if (opcode == 0) { w.enter_serial = a[0].u; show_cursor(); }
        pointer_window_motion(picture_coord(a[at].f, 0), picture_coord(a[at + 1].f, 1));
        w.events++;
        break;
    }
    case 1: pointer_unfocus(); break; /* leave */
    case 3: { /* button */
        uint32_t serial = a[0].u, button = a[2].u;
        int pressed = a[3].u == WL_POINTER_BUTTON_STATE_PRESSED;
        w.button_serial = serial;
        if (button != BTN_LEFT && button != BTN_RIGHT && button != BTN_MIDDLE) break;
        if (pressed && !w.touch_press_active) {
            w.press_serial = serial;
            wl_data_pointer_pressed();
        }
        pointer_window_button((int)button, pressed);
        w.events++;
        break;
    }
    case 4: /* axis */
        if (a[1].u > WL_POINTER_AXIS_HORIZONTAL_SCROLL) break;
        w.axis.v[a[1].u] += wl_fixed_to_double(a[2].f);
        w.axis.axes |= 1 << a[1].u;
        break;
    case 5: /* scroll frame: wheel steps or fractions; smooth units in SCROLL_PIXELS */
        if (w.axis.axes) {
            int source = w.axis.source ? w.axis.source : SCROLL_WHEEL;
            double d[2] = { w.axis.v[0] / SCROLL_PIXELS, w.axis.v[1] / SCROLL_PIXELS };
            for (int i = 0; source == SCROLL_WHEEL && i < 2; i++) {
                if (w.axis.value120_axes & (1 << i)) d[i] = w.axis.v120[i] / 120.0;
                else if (w.axis.disc[i]) d[i] = w.axis.disc[i];
            }
            if (source != w.last_axis_source) w.active_axes = 0;
            w.active_axes = (w.active_axes & ~w.axis.axes) | (d[0] != 0 ? 1 : 0) | (d[1] != 0 ? 2 : 0);
            w.last_axis_source = w.active_axes ? source : SCROLL_NONE;
            pointer_window_scroll(source, d[0], d[1], w.axis.axes);
            w.events++;
        }
        memset(&w.axis, 0, sizeof w.axis);
        break;
    case 6: /* axis_source */
        w.axis.source = a[0].u == WL_POINTER_AXIS_SOURCE_FINGER ? SCROLL_FINGER :
                        a[0].u == WL_POINTER_AXIS_SOURCE_CONTINUOUS ? SCROLL_CONTINUOUS : SCROLL_WHEEL;
        break;
    case 7: /* axis_stop */
        w.axis.axes |= 1 << (a[1].u != WL_POINTER_AXIS_VERTICAL_SCROLL);
        if (!w.axis.source) w.axis.source = w.last_axis_source;
        break;
    case 8: /* axis_discrete */
    case 9: /* axis_value120 */
        w.axis.axes |= 1 << axis;
        if (opcode == 8) w.axis.disc[axis] += a[1].i;
        else { w.axis.value120_axes |= 1 << axis; w.axis.v120[axis] += a[1].i; }
        break;
    }
    return 0;
}

static void touch_unfocus(void)
{
    if (w.touch_press_active) w.press_serial = 0;
    w.touch_press_active = 0;
    w.touch_press_id = 0;
    pointer_window_touch(POINTER_TOUCH_CANCEL, 0, 0, 0);
    w.events++;
}

/* wl_touch events in wayland.xml. */
static int touch_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                       union wl_argument *a)
{
    (void)impl; (void)target; (void)msg;
    switch (opcode) {
    case 0: /* down */
        if ((struct wl_surface *)a[2].o != w.content.surf) break;
        w.button_serial = a[0].u;
        if (!w.touch_press_active) {
            w.touch_press_active = 1;
            w.touch_press_id = a[3].i;
            w.press_serial = a[0].u;
            wl_data_pointer_pressed();
        }
        pointer_window_touch(POINTER_TOUCH_DOWN, a[3].i, picture_coord(a[4].f, 0), picture_coord(a[5].f, 1));
        w.events++;
        break;
    case 1: /* up */
        w.button_serial = a[0].u;
        if (w.touch_press_active && w.touch_press_id == a[2].i) {
            w.touch_press_active = 0;
            w.touch_press_id = 0;
            w.press_serial = 0;
        }
        pointer_window_touch(POINTER_TOUCH_UP, a[2].i, 0, 0);
        w.events++;
        break;
    case 2: /* motion */
        pointer_window_touch(POINTER_TOUCH_MOVE, a[1].i, picture_coord(a[2].f, 0), picture_coord(a[3].f, 1));
        w.events++;
        break;
    case 4: touch_unfocus(); break; /* cancel */
    }
    return 0;
}

/* ---- compositor text focus, without forwarding any text ---- */

static void text_input_commit(void)
{
    struct zwp_text_input_v3 *ti = w.text_input;
    if (!ti || !w.text_input_entered) return;
    if (w.want_text_input) {
        zwp_text_input_v3_enable(ti);
        zwp_text_input_v3_set_content_type(ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, w.want_text_input == 2 ?
            ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD : ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
    } else zwp_text_input_v3_disable(ti);
    zwp_text_input_v3_commit(ti);
    wl_display_flush(w.display);
}

int wl_backend_text_input_mode(void) { return w.want_text_input; }

void wl_backend_text_input(int active, int password)
{
    int mode = active ? 1 + !!password : 0;
    if (!w.display || w.want_text_input == mode) return;
    w.want_text_input = mode;
    text_input_commit();
}

/* Bind v1: enter/leave are opcodes 0/1. Ignore the edit events because
 * the on-screen keyboard delivers its text and chords via wl_keyboard. */
static int text_input_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                            union wl_argument *a)
{
    (void)impl; (void)target; (void)msg;
    if (opcode == 0) {
        w.text_input_entered = w.content.surf && (struct wl_surface *)a[0].o == w.content.surf;
        if (w.want_text_input) text_input_commit();
    } else if (opcode == 1 && (struct wl_surface *)a[0].o == w.content.surf) {
        w.text_input_entered = 0;
    }
    return 0;
}

static void text_input_close(void)
{
    if (w.text_input) zwp_text_input_v3_destroy(w.text_input);
    w.text_input = NULL;
    w.text_input_entered = 0;
}

static void text_input_open(void)
{
    if (!w.seat || !w.text_input_manager || w.text_input) return;
    w.text_input = zwp_text_input_manager_v3_get_text_input(w.text_input_manager, w.seat);
    static const int events;
    if (w.text_input && wl_proxy_add_dispatcher((struct wl_proxy *)w.text_input, text_input_event, &events, NULL) >= 0)
        return;
    say("window: cannot watch text-input events; automatic on-screen keyboard unavailable");
    text_input_close();
}

/* ---- the window and its size ---- */

/* The configured logical size at the preferred scale, in buffer pixels; the
 * base's picture follows it (resize), told to the program as K_SHOWN. */
static void apply_size(void)
{
    /* Left to us: the last size, else a default that fits the bounds the
     * compositor recommends (the output less its panels). */
    int lw = w.pending_w > 0 ? w.pending_w : w.logical_w;
    int lh = w.pending_h > 0 ? w.pending_h : w.logical_h;
    if (lw <= 0) lw = base_clamp(w.bounds_w > 0 ? w.bounds_w : DEFAULT_W, 1, w.floating ? FLOAT_W : DEFAULT_W);
    if (lh <= 0) lh = base_clamp(w.bounds_h > 0 ? w.bounds_h : DEFAULT_H, 1, w.floating ? FLOAT_H : DEFAULT_H);
    int layer_h = w.content.layer && w.pending_h > 0 ? w.pending_h : lh;
    if (w.content.layer) lh = base_clamp(layer_h, 1, FLOAT_H);
    uint32_t scale120 = w.content.viewport && w.content.scale120 ? w.content.scale120 : (uint32_t)w.integer_scale * 120;
    if (scale120 < 60 || scale120 > 960) scale120 = 120;
    double s = scale120 / 120.0;
    int pw = base_clamp(wl_scale_pixels(lw, scale120), 1, MAX_SIDE);
    int ph = base_clamp(wl_scale_pixels(lh, scale120), 1, MAX_SIDE);
    if (pw == w.pixel_w && ph == w.pixel_h && s == w.scale && lw == w.logical_w && lh == w.logical_h &&
        layer_h == w.layer_h) return;
    if (w.resize && w.resize(pw, ph, s) < 0) {
        say("window: no picture of %dx%d pixels; the window keeps its size", pw, ph);
        return;
    }
    w.logical_w = lw; w.logical_h = lh;
    w.pixel_w = pw; w.pixel_h = ph;
    w.layer_h = layer_h;
    if (w.content.layer) {
        w.layer_px_h = w.content.viewport ? base_clamp(wl_scale_pixels(layer_h, scale120), 1, MAX_SIDE) :
            base_clamp(layer_h, 1, MAX_SIDE / w.integer_scale) * w.integer_scale;
        int top = (int)((int64_t)((layer_h - lh) / 2) * w.layer_px_h / layer_h);
        w.card_y = base_clamp(top, 0, w.layer_px_h - ph);
        w.clear_padding = 3;
    }
    if (w.scale != s) { w.scale = s; show_cursor(); }
    w.events++;
}

/* Decoration and xdg-surface both have one event; dispatch with the proxy role. */
static int shell_configure(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                           union wl_argument *a)
{
    (void)msg;
    if (opcode != 0) return 0;
    if (impl) w.decoration_mode = a[0].u == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE ? 2 : 1;
    else { xdg_surface_ack_configure(target, a[0].u); w.configured = 1; apply_size(); }
    return 0;
}

/* The close button or the compositor's close binding: K_CLOSE for the
 * program's own quit, once while it waits to be read. Asked again within
 * CLOSE_AGAIN_S of the program reading it, with no key_close_kept() since,
 * the program does not know K_CLOSE (or is stuck): it ends, as before. */
static int toplevel_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                          union wl_argument *a)
{
    (void)impl; (void)target; (void)msg;
    switch (opcode) {
    case 0: w.pending_w = a[0].i; w.pending_h = a[1].i; break; /* configure */
    case 1: /* close */
        if (w.close_state == CLOSE_QUEUED) break;
        if (w.close_state == CLOSE_READ && base_monotonic() - w.close_read_at < CLOSE_AGAIN_S) {
            w.closed = 1; w.events++;
            break;
        }
        w.close_state = CLOSE_QUEUED;
        put_key(K_CLOSE, "", XKB_KEY_NoSymbol, 0, 0);
        break;
    case 2: /* configure_bounds */
        w.bounds_w = a[0].i > 0 ? a[0].i : 0;
        w.bounds_h = a[1].i > 0 ? a[1].i : 0;
        break;
    }
    return 0;
}

static void layer_configured(struct wl_layer_output *o, int resized, void *arg)
{
    (void)resized; (void)arg;
    w.pending_w = (int)o->w; w.pending_h = (int)o->h;
    w.configured = 1;
    apply_size();
}

static void layer_scaled(struct wl_layer_output *o, void *arg)
{ (void)o; (void)arg; if (w.configured) apply_size(); }

static void layer_closed(struct wl_layer_output *o, void *arg)
{ (void)o; (void)arg; w.closed = 1; w.events++; }

static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial) { (void)data; xdg_wm_base_pong(base, serial); }

static const struct xdg_wm_base_listener wm_listener = { .ping = wm_ping };

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *object, uint32_t scale)
{ (void)data; (void)object; w.content.scale120 = scale; if (w.configured) apply_size(); }

static const struct wp_fractional_scale_v1_listener fractional_listener = { .preferred_scale = preferred_scale };

static int surface_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                         union wl_argument *a)
{
    (void)impl; (void)target; (void)msg;
    if (opcode == 2) { /* wl_surface.preferred_buffer_scale */
        int32_t factor = a[0].i;
        w.integer_scale = factor >= 1 && factor <= 8 ? factor : 1;
        if (w.configured) apply_size();
    }
    return 0;
}

static int registry_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                          union wl_argument *a)
{
    (void)impl; (void)msg;
    if (opcode == 1) { /* wl_registry.global_remove */
        if (w.seat && a[0].u == w.seat_name) {
            text_input_close();
            wl_seat_devices_clear(&w.devices);
            wl_data_init(w.display, NULL, w.content.surf);
            if (wl_seat_get_version(w.seat) >= WL_SEAT_RELEASE_SINCE_VERSION) wl_seat_release(w.seat);
            else wl_seat_destroy(w.seat);
            w.seat = NULL;
            w.keyboard_serial = w.button_serial = w.press_serial = 0;
        } else if (w.text_input_manager && a[0].u == w.text_input_manager_name) {
            text_input_close();
            zwp_text_input_manager_v3_destroy(w.text_input_manager);
            w.text_input_manager = NULL;
            w.text_input_manager_name = 0;
        }
        return 0;
    }
    if (opcode != 0) return 0;
    struct wl_registry *registry = target;
    uint32_t name = a[0].u, version = a[2].u;
    const char *interface = a[1].s;
    static const struct wl_binding globals[] = {
        { .type = &wl_compositor_interface, .max = 6, .slot = &w.compositor, .min = 4 },
        { .type = &wl_shm_interface, .max = 1, .slot = &w.shm, .listener = NULL },
        { .type = &xdg_wm_base_interface, .max = 5, .slot = &w.wm_base, .listener = &wm_listener },
        { .type = &zwlr_layer_shell_v1_interface, .max = 4, .slot = &w.layer_shell, .listener = NULL },
        { .type = &wp_fractional_scale_manager_v1_interface, .max = 1, .slot = &w.fractional, .listener = NULL },
        { .type = &zxdg_decoration_manager_v1_interface, .max = 1, .slot = &w.decorations, .listener = NULL },
        { .type = &wp_viewporter_interface, .max = 1, .slot = &w.viewporter, .listener = NULL },
        { .type = &wl_seat_interface, .max = 8, .slot = &w.seat, .bit = 1 },
        { .type = &zwp_text_input_manager_v3_interface, .max = 1, .slot = &w.text_input_manager, .listener = NULL },
    };
    const struct wl_binding *bound = wl_bind_table(registry, name, interface, version, globals,
        sizeof globals / sizeof *globals, w.seat ? 0 : 1);
    if (bound) {
        const struct wl_interface *type = bound->type;
        if (type == &wl_compositor_interface) w.cursor.compositor = w.compositor;
        else if (type == &wl_seat_interface && w.seat) {
            w.seat_name = name;
            wl_seat_devices_attach(&w.devices, w.seat);
            if (w.content.surf) wl_data_init(w.display, w.seat, w.content.surf);
            text_input_open();
        } else if (type == &zwp_text_input_manager_v3_interface && w.text_input_manager) {
            if (!w.text_input_manager_name) w.text_input_manager_name = name;
            text_input_open();
        } else if (type == &wp_viewporter_interface) w.cursor.viewporter = w.viewporter;
    }
    wl_data_global(registry, name, interface, version);
    return 0;
}

/* ---- buffers and frames ---- */

static void buffer_available(void)
{
    if (w.held && !w.content.frame_cb) w.frame_due = 1;
}

static void damage_union(struct buffer_damage *dst, struct buffer_damage add)
{
    if (dst->x0 < dst->x1 && dst->y0 < dst->y1) {
        if (add.x0 < dst->x0) dst->x0 = add.x0;
        if (add.y0 < dst->y0) dst->y0 = add.y0;
        if (add.x1 > dst->x1) dst->x1 = add.x1;
        if (add.y1 > dst->y1) dst->y1 = add.y1;
    } else {
        *dst = add;
    }
}

int wl_backend_flush(const uint32_t *pixels, int pw, int ph, int x0, int y0, int x1, int y1)
{
    if (!w.display || !w.content.surf || w.closed || !pixels || pw < 1 || ph < 1 || pw > MAX_SIDE || ph > MAX_SIDE)
        return -1;
    int layer = w.content.layer != NULL;
    if (layer && (pw != w.pixel_w || ph != w.pixel_h)) return 1; /* wait for the resized canvas */
    int bh = layer ? w.layer_px_h : ph;
    int pad = layer ? w.card_y : 0;
    static struct wl_shm_frame_pace pace = { .pending = &w.content.frame_cb, .ready = buffer_available };
    const struct wl_shm_frame_spec spec = {
        .shm = w.shm, .surface = w.content.surf, .viewport = w.content.viewport, .pool = w.buffers, .pool_count = 2,
        .logical_w = w.logical_w, .logical_h = layer ? w.layer_h : w.logical_h, .w = pw, .h = bh,
        .format = layer ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888,
        .flags = WL_SHM_FRAME_THROTTLE, .label = "locachy-window",
    };
    struct wl_shm_frame frame;
    int acquired = wl_shm_frame_begin(&frame, &spec, &pace);
    if (acquired > 0) { w.held = 1; return 1; }
    if (acquired < 0) {
        say("window: no %dx%d buffer: %s", pw, ph, strerror(errno));
        return -1;
    }
    struct wl_shm_buf *b = frame.slot;
    int i = (int)(b - w.buffers);
    struct buffer_damage *dirty = &w.damage[i], *other_dirty = &w.damage[1 - i];
    /* A newly allocated slot needs the whole picture; so does a moved card.
     * Clip input to the actual card, not the padded layer's full size. */
    int fresh = !b->on_release;
    int clear = layer && (fresh || (w.clear_padding & (1u << i)));
    if (clear) {
        int top = (w.layer_h - w.logical_h) / 2;
        struct wl_region *region = wl_compositor_create_region(w.compositor);
        if (!region) {
            wl_shm_frame_abort(&frame);
            say("window: cannot set the floating card input region: %s", strerror(errno));
            return -1;
        }
        wl_region_add(region, 0, top, w.logical_w, w.logical_h);
        wl_surface_set_input_region(w.content.surf, region);
        wl_region_destroy(region);
        memset(b->px, 0, (size_t)pw * bh * sizeof *pixels);
        w.clear_padding &= ~(1u << i);
    }
    if (fresh || clear) *dirty = (struct buffer_damage){ 0, 0, pw, ph };
    b->on_release = buffer_available;
    x0 = base_clamp(x0, 0, pw); y0 = base_clamp(y0, 0, ph);
    x1 = base_clamp(x1, 0, pw); y1 = base_clamp(y1, 0, ph);
    if (x0 >= x1 || y0 >= y1) { x0 = y0 = 0; x1 = pw; y1 = ph; }
    struct buffer_damage rect = { x0, y0, x1, y1 };
    struct wl_shm_buf *other = &w.buffers[1 - i];
    if (other->buf && other->w == pw && other->h == ph) {
        damage_union(other_dirty, rect);
    } else if (other->buf) {
        /* Another size now: its picture is copied in full if it is shown again at its own size. */
        *other_dirty = (struct buffer_damage){ 0, 0, other->w, other->h };
    }
    struct buffer_damage copy = *dirty; /* within this buffer, as rect is */
    damage_union(&copy, rect);
    size_t row_bytes = (size_t)(copy.x1 - copy.x0) * 4;
    int step = copy.x0 == 0 && copy.x1 == pw ? copy.y1 - copy.y0 : 1;
    for (int y = copy.y0; y < copy.y1; y += step) {
        size_t off = (size_t)y * pw + (size_t)copy.x0;
        uint32_t *dst = b->px + (size_t)pad * pw + off;
        if (layer) {
            for (size_t j = 0; j < (size_t)(copy.x1 - copy.x0) * step; j++) dst[j] = pixels[off + j] | 0xff000000u;
        } else memcpy(dst, pixels + off, row_bytes * (size_t)step);
    }
    *dirty = (struct buffer_damage){0};
    if (!w.content.viewport && w.buffer_scale_set != w.integer_scale) {
        wl_surface_set_buffer_scale(w.content.surf, w.integer_scale);
        w.buffer_scale_set = w.integer_scale;
    }
    wl_shm_frame_end(&frame, clear ? NULL : (int[]){ x0, pad + y0, x1 - x0, y1 - y0 });
    w.held = 0;
    wl_display_flush(w.display);
    if (w.ready_fd) { /* the window shows its first picture */
        unsetenv("LOCACHY_WINDOW_READY_FD");
        (void)base_write_all(w.ready_fd, "1", 1, 0);
        close(w.ready_fd);
        w.ready_fd = 0;
    }
    return 0;
}

/* ---- opening, waiting, closing ---- */

int wl_backend_open(int (*resize)(int width, int height, double scale), void (*frame)(void))
{
    const char *ready = getenv("LOCACHY_WINDOW_READY_FD");
    char *end = NULL;
    long fd = ready ? strtol(ready, &end, 10) : 0;
    if (fd >= 3 && fd <= 1023 && *end == '\0') {
        fcntl((int)fd, F_SETFD, FD_CLOEXEC); /* the renderer and other children never inherit it */
        w.ready_fd = (int)fd;
    }
    w.devices = (struct wl_seat_devices){
        .pointer_event = pointer_wire_event, .on_pointer_lost = pointer_unfocus,
        .keyboard_event = keyboard_event, .on_keyboard_lost = keyboard_unfocus,
        .touch_event = touch_event, .on_touch_lost = touch_unfocus,
    };
    w.resize = resize; w.on_frame = frame;
    w.xkb.ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    w.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    w.display = wl_display_connect(NULL);
    if (!w.xkb.ctx || w.repeat_fd < 0 || !w.display) goto fail;
    const char *locale = getenv("LC_ALL");
    if (!locale || !*locale) locale = getenv("LC_CTYPE");
    if (!locale || !*locale) locale = getenv("LANG");
    if (!locale || !*locale) locale = "C";
    w.compose_table = xkb_compose_table_new_from_locale(w.xkb.ctx, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (!w.compose_table && strcmp(locale, "C") != 0)
        w.compose_table = xkb_compose_table_new_from_locale(w.xkb.ctx, "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (w.compose_table) w.compose = xkb_compose_state_new(w.compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
    if (theme_watch_open && theme_watch_read && theme_reload) {
        w.theme_fd = theme_watch_open();
        theme_reload(); /* arm first so a concurrent save cannot be missed */
    }
    w.registry = wl_display_get_registry(w.display);
    if (!w.registry || wl_proxy_add_dispatcher((struct wl_proxy *)w.registry, registry_event, NULL, NULL) < 0)
        goto fail;
    const char *fl = getenv("LOCACHY_WINDOW_FLOATING");
    w.floating = fl && strcmp(fl, "1") == 0;
    if (wl_display_roundtrip(w.display) < 0 || !w.compositor || !w.shm ||
        (!w.wm_base && !(w.floating && w.layer_shell))) {
        say("window: the compositor lacks wl_compositor 4, wl_shm or shell");
        goto fail;
    }
    const char *title = getenv("LOCACHY_WINDOW_TITLE"), *app_id = getenv("LOCACHY_WINDOW_APP_ID");
    if (w.floating && w.layer_shell) {
        /* labwc/wlroots center a fixed-height layer but configure that height
         * even if panels leave less room. Ask for the usable height, then
         * center our card within it; transparent padding takes no input. */
        static const struct wl_layer_ops ops = { .configured = layer_configured, .scaled = layer_scaled, .closed = layer_closed };
        w.layer_globals = (struct wl_overlay_globals){ .compositor = w.compositor, .layer_shell = w.layer_shell,
            .scale_mgr = w.fractional, .viewporter = w.viewporter };
        const struct wl_layer_spec spec = { .ns = app_id && *app_id ? app_id : "locachy",
            .layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, .width = FLOAT_W,
            .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
            .keyboard = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE,
            .flags = WL_LAYER_FRACTIONAL | WL_LAYER_VIEWPORT | WL_LAYER_CLIENT_SIZE | WL_LAYER_DEFER_COMMIT,
            .ops = &ops };
        if (wl_layer_surface_open(&w.content, &w.layer_globals, &spec) < 0) {
            say("window: cannot open the floating layer surface: %s", strerror(errno));
            goto fail;
        }
        w.content.scale120 = 0; /* until preferred_scale, use the surface integer scale */
    } else {
        w.content.surf = wl_scaled_surface_create(w.compositor, w.fractional, w.viewporter,
                                                  &w.content.fscale, &w.content.viewport, &fractional_listener, NULL, 1);
        if (!w.content.surf) goto fail;
        if (w.floating) {
            say("window: LOCACHY_WINDOW_FLOATING=1, but the compositor has no zwlr_layer_shell_v1: "
                "an ordinary window with the compositor's frame instead of an overlay");
        }
        w.xdg_surface = xdg_wm_base_get_xdg_surface(w.wm_base, w.content.surf);
        if (!w.xdg_surface || wl_proxy_add_dispatcher((struct wl_proxy *)w.xdg_surface, shell_configure, NULL, NULL) < 0)
            goto fail;
        w.toplevel = xdg_surface_get_toplevel(w.xdg_surface);
        if (!w.toplevel || wl_proxy_add_dispatcher((struct wl_proxy *)w.toplevel, toplevel_event, NULL, NULL) < 0)
            goto fail;
        /* The compositor's frame (title, close and maximize buttons): labwc draws
         * none for an xdg window that does not ask for it. Asked before the
         * first commit, so the first configure already has it. */
        if (w.decorations) {
            w.decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(w.decorations, w.toplevel);
            static const int decoration_role;
            if (!w.decoration || wl_proxy_add_dispatcher((struct wl_proxy *)w.decoration, shell_configure,
                                                        &decoration_role, NULL) < 0) goto fail;
            zxdg_toplevel_decoration_v1_set_mode(w.decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
        xdg_toplevel_set_title(w.toplevel, title && *title ? title : "LOCachy");
        xdg_toplevel_set_app_id(w.toplevel, app_id && *app_id ? app_id : "locachy");
        xdg_toplevel_set_min_size(w.toplevel, 320, 200);
    }
    if (wl_surface_get_version(w.content.surf) >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION &&
        wl_proxy_add_dispatcher((struct wl_proxy *)w.content.surf, surface_event, NULL, NULL) < 0) goto fail;
    if (w.seat) wl_data_init(w.display, w.seat, w.content.surf);
    wl_surface_commit(w.content.surf); /* no buffer: asks for the first configure */
    struct base_deadline dl = { .clock = CLOCK_MONOTONIC, .at_ms = base_monotonic_ms() + 10000 };
    while (!w.configured && !w.closed) {
        int left = base_deadline_left_ms(&dl);
        if (left <= 0) break;
        struct pollfd p;
        int prepared = wl_poll_prepare(w.display, &p);
        if (prepared < 0) break;
        if (!prepared) {
            int r = poll(&p, 1, left);
            if (wl_poll_finish(w.display, p.revents, r) < 0 && !(r < 0 && errno == EINTR)) break;
        }
        if (wl_display_dispatch_pending(w.display) < 0) break;
    }
    if (w.configured && !w.closed && w.pixel_w >= 1) return 0;
    say("window: the compositor did not configure the window");
fail:
    wl_backend_close();
    return -1;
}

int wl_backend_wait(struct pollfd *extra, size_t count, int timeout_ms)
{
    wl_backend_live_modifiers();
    if (!w.display || w.closed) return -1;
    if (count > 64) count = 64;
    if (w.frame_due) { w.frame_due = w.held = 0; if (w.on_frame) w.on_frame(); }
    unsigned before = w.events;
    enum { DISPLAY, REPEAT, TOUCH, THEME, EXTRA };
    struct pollfd p[EXTRA + 64 + DATA_FDS];
    int prepared;
    while ((prepared = wl_poll_prepare(w.display, &p[DISPLAY])) > 0) {
        if (wl_display_dispatch_pending(w.display) < 0) return -1;
    }
    if (prepared < 0) return -1;
    if (w.events != before || w.closed) {
        wl_poll_finish(w.display, 0, 0);
        return w.closed ? -1 : 1;
    }
    p[THEME] = (struct pollfd){ .fd = w.theme_fd, .events = POLLIN };
    p[REPEAT] = (struct pollfd){ .fd = w.repeat_fd, .events = POLLIN };
    p[TOUCH] = (struct pollfd){ .fd = pointer_window_touch_fd(), .events = POLLIN };
    for (size_t i = 0; i < count; i++) { p[EXTRA + i] = extra[i]; p[EXTRA + i].revents = 0; }
    int ndata = base_clamp(wl_data_poll(p + EXTRA + count, DATA_FDS), 0, DATA_FDS);
    int timeout = timeout_ms, data_timeout = wl_data_timeout(), shortened = 0;
    if (data_timeout >= 0 && (timeout < 0 || data_timeout < timeout)) { timeout = data_timeout; shortened = 1; }
    int r = poll(p, (nfds_t)(EXTRA + count + (size_t)ndata), timeout);
    if (wl_poll_finish(w.display, p[DISPLAY].revents, r) < 0)
        return r < 0 && errno == EINTR ? 2 : -1;
    if (wl_display_dispatch_pending(w.display) < 0) return -1;
    if (p[REPEAT].revents & POLLIN) {
        uint64_t expired = 0;
        if (read(w.repeat_fd, &expired, sizeof expired) == (ssize_t)sizeof expired && expired > 0 && w.repeat_code) {
            if (base_raw_emit && w.xkb.st)
                raw_key(w.repeat_code, xkb_state_key_get_one_sym(w.xkb.st, w.repeat_code + 8), 2, 0);
            key_pressed(w.repeat_code, 1);
        }
    }
    if (p[TOUCH].revents & POLLIN) pointer_drain_touch_timer();
    if ((p[THEME].revents & POLLIN) && w.theme_fd >= 0 && theme_watch_read && theme_watch_read(w.theme_fd)) {
        w.theme_dirty = 1; w.events++;
    }
    if (p[THEME].revents & (POLLHUP | POLLERR | POLLNVAL)) { close(w.theme_fd); w.theme_fd = -1; }
    if (ndata > 0) wl_data_dispatch(p + EXTRA + count, (size_t)ndata);
    int ready = 0;
    for (size_t i = 0; i < count; i++) {
        extra[i].revents = p[EXTRA + i].revents;
        ready |= extra[i].revents != 0;
    }
    if (w.closed) return -1;
    if (w.frame_due) { w.frame_due = w.held = 0; if (w.on_frame) w.on_frame(); }
    if (w.events != before) return 1;
    if (ready) return 2;
    return r == 0 && !shortened ? 0 : 1;
}

void wl_backend_close(void)
{
    if (w.display) wl_data_close();
    stop_repeat();
    wl_shm_buf_free_pair(w.buffers);
    wl_cursor_close(&w.cursor);
    wl_seat_devices_clear(&w.devices);
    text_input_close();
    if (w.text_input_manager) zwp_text_input_manager_v3_destroy(w.text_input_manager);
    if (w.decoration) zxdg_toplevel_decoration_v1_destroy(w.decoration); /* before its toplevel */
    if (w.toplevel) xdg_toplevel_destroy(w.toplevel);
    if (w.xdg_surface) xdg_surface_destroy(w.xdg_surface);
    wl_layer_surface_close(&w.content);
    /* The globals end with the connection below: only their local proxies go. */
    void *globals[] = { w.seat, w.fractional, w.viewporter, w.decorations, w.layer_shell, w.wm_base,
                        w.shm, w.compositor, w.registry };
    for (size_t i = 0; i < sizeof globals / sizeof *globals; i++)
        if (globals[i]) wl_proxy_destroy(globals[i]);
    if (w.display) wl_display_disconnect(w.display);
    if (w.repeat_fd >= 0) close(w.repeat_fd);
    if (w.theme_fd >= 0) close(w.theme_fd);
    xkb_compose_state_unref(w.compose);
    xkb_compose_table_unref(w.compose_table);
    xkb_state_unref(w.xkb.st);
    xkb_keymap_unref(w.xkb.map);
    xkb_context_unref(w.xkb.ctx);
    w = (struct backend_state){ .repeat_fd = -1, .theme_fd = -1, .integer_scale = 1, .cursor_shape = CURSOR_ARROW };
    khead = klen = 0;
}
#else
/* Direct-only builds: no window transport (screen.c refuses a request). */
typedef int wayland_backend_not_built;
#endif
