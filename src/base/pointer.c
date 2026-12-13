/* The pointer for direct-screen frontends. Process 1 owns the original input
 * devices and revokes every copy on release; only the program on the screen
 * reads its copies. It reads them through libinput, the library the shared
 * display uses, set up the same way: acceleration and touchpad clicks (tap to
 * click unless turned off) from rc.conf, two-finger and TrackPoint
 * scrolling, the touchpad ignored while typing.
 * Motions move the screen's cursor at once and become K_POINTER events
 * (merged while unread). Touch screens: a tap is a click, holding still a
 * right click, dragging scrolls, two fingers pinch and scroll (libinput
 * gives only the touches; the canvas is the internal panel's, so a touch's
 * place on it is its place in the picture). Touchpad pinches are pinches;
 * swipes of three or more fingers go home (up) or to the next or previous
 * task (left, right). A pen points, its tip is the left button. No uinput,
 * daemon, or shared read of a device. With several screens, each program
 * has its own: the pointer leaving this program's for another's is told to
 * process 1, which gives the devices to that program (pointer_came there);
 * the screen it is on has a green frame.
 * Process 1 (musl) is built without libinput: it only lends and revokes. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#ifdef CONFIG_LIBINPUT
#include <libinput.h>
#endif

#include "file-io.h"
#include "internal.h"
#include "monitor-layout.h"
#include "include/wayland-backend.h"

#define QUEUE 64
#define RAW_QUEUE 256
#define CLICK_S 0.4        /* a second press within this is a double click */
#define SCROLL_PIXELS 15.0 /* touchpad and TrackPoint scrolling per wheel step */
#define TOUCHES 10
#define HOLD_S 0.5         /* a touch held this long, unmoved, is a right click */
#define SLOP_MM 3.0        /* a touch that moved less than this has not moved */
#define DOUBLE_TAP_MM 6.0  /* a second tap within this of the first: a double click */
#define PINCH_STEP 0.03    /* pinches are reported in steps of this much */
#define SWIPE_UNITS 100.0  /* a swipe this long switches (libinput's unaccelerated units: ~10 a mm) */

static int bit(const unsigned long *bits, int n)
{
    return (int)((bits[n / (8 * sizeof *bits)] >> (n % (8 * sizeof *bits))) & 1);
}

static int pointer_lend_match(const unsigned long *keys, const unsigned long *rel, const unsigned long *abs)
{
    int mouse = bit(keys, BTN_LEFT) &&
                ((bit(rel, REL_X) && bit(rel, REL_Y)) || bit(keys, BTN_RIGHT) || bit(keys, BTN_MIDDLE));
    int touch = (bit(keys, BTN_TOUCH) && bit(abs, ABS_X) && bit(abs, ABS_Y)) ||
                (bit(abs, ABS_MT_POSITION_X) && bit(abs, ABS_MT_POSITION_Y));
    int tablet = (bit(keys, BTN_TOOL_PEN) || bit(keys, BTN_STYLUS)) && bit(abs, ABS_X) && bit(abs, ABS_Y);
    int keyboard = bit(keys, KEY_A) && bit(keys, KEY_ENTER); /* to pair with a touchpad */
    return mouse || touch || tablet || keyboard;
}

int *pointer_lend(size_t *count, char paths[][POINTER_PATH], size_t max)
{
    int *fds = NULL;
    *count = 0;
    for (int i = 0; i < 64 && *count < max; i++) {
        char path[POINTER_PATH];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
        unsigned long rel[REL_MAX / (8 * sizeof(long)) + 1] = { 0 };
        unsigned long abs[ABS_MAX / (8 * sizeof(long)) + 1] = { 0 };
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
        ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), rel);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
        if (!pointer_lend_match(keys, rel, abs) || input_suppressed_fd(fd)) { close(fd); continue; }
        int *p = realloc(fds, (*count + 1) * sizeof *p);
        if (!p) { close(fd); pointer_take_back(fds, *count); *count = 0; return NULL; }
        fds = p;
        base_copy_z(paths[*count], POINTER_PATH, path);
        fds[(*count)++] = fd;
    }
    return fds;
}

void pointer_take_back(int *fds, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        ioctl(fds[i], EVIOCREVOKE, NULL);
        close(fds[i]);
    }
    free(fds);
}

struct device {
    int fd;
    char path[POINTER_PATH];
#ifdef CONFIG_LIBINPUT
    struct libinput_device *input;
#endif
};
static struct device *devices;
static size_t ndevices;
static int wanted;
static double px, py;                /* where the pointer is, in pixels */
static int held;                     /* buttons held: 1 left, 2 right, 4 middle */
static double scroll_v, scroll_h;    /* scrolling not yet a whole step */
static int scroll_events, scroll_source, scroll_fingers, scroll_axes;
static int scroll_precision;
static int scroll_x, scroll_y;
static void *scroll_device;
static double click_at;
static int click_button, click_count, click_x, click_y;
static struct pointer_event queue[QUEUE], last;
static int qhead, qlen;
static int raw_direct, raw_wake;
static struct pointer_raw_event raw_queue[RAW_QUEUE];
static int raw_head, raw_len;
static uint32_t raw_tablet_buttons;
#ifdef CONFIG_LIBINPUT
static double pen_out_at;            /* monotonic time of last stylus proximity out (palm grace) */
#define PALM_GRACE_S 0.15
#endif
static int nmice, touch_hid, pen_near, timer_fd = -1, timer_armed;
static int last_cursor_x, last_cursor_y, last_cursor_valid;
static int away;                     /* on another program's screen: not ours to move */
static double touch_ppmm = 4.0;      /* pixels of the picture per millimetre of the touch screen */
#ifdef CONFIG_LIBINPUT
static double touch_w_mm, touch_h_mm; /* the touch screen's size; ppmm follows the turn per touch */
#endif
static struct touch { int down; double x, y, xmm, ymm; } touches[TOUCHES];
static enum { TOUCH_IDLE, TOUCH_PENDING, TOUCH_SCROLL, TOUCH_TWO, TOUCH_DONE } touch_state;
static int touch_first, touch_second; /* their slots */
static double touch_x0, touch_y0, touch_xmm0, touch_ymm0; /* where the first went down */
static int touch_col, touch_row;     /* the cell its scrolling has reached */
static double pinch_last;            /* finger distance (mm), or libinput's scale, last reported */
/* Direct-mode on-screen keyboard hit-testing (screen.c): weak so pointer-only
 * tests and process 1 link cleanly without screen.c. */
__attribute__((weak)) int screen_osk_pointer(enum screen_osk_ev ev, int slot, int x, int y);
static uint32_t osk_touch_slots;     /* touch slots currently owned by direct OSK */
static int osk_mouse_grab;           /* the button (BTN_LEFT, BTN_MIDDLE) whose press the screen took */
#define OSK_MOUSE_SLOT 30            /* synthetic slot id for mouse testing of direct OSK */

/* The cell at (x, y) and its output: when extended, the output's own cells
 * at its native pixels, whatever output is drawn on; -1 off every output. */
static int cell_at(int x, int y, int *col, int *row)
{
    if (!screen_is_extended()) { screen_cell_at(x, y, col, row); return 0; }
    int lx, ly, output = screen_output_at(x, y, &lx, &ly);
    if (output < 0) return -1;
    return screen_output_cell_at(output, lx, ly, col, row) < 0 ? -1 : output;
}

/* Kept on the outputs when extended: moved only if its pixel is off them, so
 * motions of less than a pixel add up. */
static void keep_on_outputs(void)
{
    int x = (int)px, y = (int)py;
    screen_output_project(&x, &y);
    if (x != (int)px) px = x;
    if (y != (int)py) py = y;
}

static void push(struct pointer_event e)
{
    e.output = cell_at(e.x, e.y, &e.col, &e.row);
    if (e.output < 0) return;
    e.buttons = held;
    if (qlen > 0) {
        struct pointer_event *tail = &queue[(qhead + qlen - 1) % QUEUE];
        if (!e.button && !e.wheel && !e.hwheel && !e.gesture && !e.scroll_dx && !e.scroll_dy &&
            !tail->button && !tail->wheel && !tail->hwheel && !tail->gesture && !tail->scroll_dx && !tail->scroll_dy) {
            e.dx += tail->dx;
            e.dy += tail->dy;
            *tail = e; /* motions merge while unread */
            return;
        }
    }
    if (qlen == QUEUE) { qhead = (qhead + 1) % QUEUE; qlen--; } /* the oldest goes */
    queue[(qhead + qlen++) % QUEUE] = e;
}

/* What libinput's events become (unused where it is not built in: process 1). */
#define EVENTS __attribute__((unused))

static void scroll_boundary(int phase)
{
    if (scroll_events && scroll_source != SCROLL_NONE && scroll_source != SCROLL_WHEEL) {
        push((struct pointer_event){ .x = scroll_x, .y = scroll_y, .gesture = GESTURE_SCROLL,
                                     .scroll_source = scroll_source, .scroll_phase = phase,
                                     .scroll_fingers = scroll_fingers });
    }
}

static void scroll_finish(int phase)
{
    scroll_boundary(phase);
    scroll_source = scroll_fingers = scroll_axes = 0;
    scroll_device = NULL;
    scroll_v = scroll_h = 0;
}

static void scroll_begin(int source, int fingers, int x, int y, void *device)
{
    if (source == scroll_source && fingers == scroll_fingers && device == scroll_device) return;
    scroll_finish(SCROLL_CANCEL);
    scroll_source = source;
    scroll_fingers = fingers;
    scroll_x = x;
    scroll_y = y;
    scroll_device = device;
    scroll_boundary(SCROLL_BEGIN);
}

int pointer_scroll_precision(int on)
{
    int old = scroll_precision;
    scroll_precision = !!on;
    return old;
}

int pointer_scroll_events(int on)
{
    int old = scroll_events;
    scroll_events = !!on;
    if (!scroll_events) {
        int kept = 0;
        for (int i = 0; i < qlen; i++) {
            struct pointer_event e = queue[(qhead + i) % QUEUE];
            if (e.gesture != GESTURE_SCROLL) queue[(qhead + kept++) % QUEUE] = e;
        }
        qlen = kept;
    }
    return old;
}

static void touch_reset(void);

static void raw_reset(int emit_cancel)
{
    raw_head = raw_len = 0;
    raw_tablet_buttons = 0;
    raw_wake = 0;
    if (emit_cancel && raw_direct) {
        /* All contacts and tool state ended: the consumer releases what it sent. */
        raw_queue[0] = (struct pointer_raw_event){ .kind = POINTER_RAW_CANCEL, .slot = -1 };
        raw_len = 1;
        raw_wake = 1;
    }
}

/* Shed droppable events first: oldest tablet axis, then oldest move-only touch
 * frame. Never drop proximity/tip/button or touch down/up/cancel silently. */
static int raw_shed(void)
{
    int start = -1, count = 0;
    for (int i = 0; i < raw_len; i++) {
        if (raw_queue[(raw_head + i) % RAW_QUEUE].kind == POINTER_RAW_TABLET_AXIS) {
            start = i;
            count = 1;
            break;
        }
    }
    for (int s = 0; start < 0 && s < raw_len;) {
        int end = s, only_move = 0, has_other = 0;
        while (end < raw_len) {
            enum pointer_raw_kind k = raw_queue[(raw_head + end++) % RAW_QUEUE].kind;
            if (k == POINTER_RAW_TOUCH_FRAME) break;
            if (k == POINTER_RAW_TOUCH_MOVE) only_move = 1;
            else has_other = 1;
        }
        if (only_move && !has_other && end > s &&
            raw_queue[(raw_head + end - 1) % RAW_QUEUE].kind == POINTER_RAW_TOUCH_FRAME) {
            start = s;
            count = end - s;
        }
        s = end;
    }
    if (start < 0) return 0;
    for (int i = start; i + count < raw_len; i++) {
        raw_queue[(raw_head + i) % RAW_QUEUE] = raw_queue[(raw_head + i + count) % RAW_QUEUE];
    }
    raw_len -= count;
    return 1;
}

/* Queue raw event e (its kind and own fields set) at (x, y) on the area
 * (ax, ay, w, h) its device points at. */
static void raw_push(struct pointer_raw_event e, double x, double y, int ax, int ay, int w, int h)
{
    if (!raw_direct) return;
    e.x = x; e.y = y; e.area_x = ax; e.area_y = ay; e.area_w = w; e.area_h = h;
    if (raw_len > 0 && e.kind == POINTER_RAW_TABLET_AXIS) {
        struct pointer_raw_event *tail = &raw_queue[(raw_head + raw_len - 1) % RAW_QUEUE];
        if (tail->kind == POINTER_RAW_TABLET_AXIS) {
            *tail = e; /* axis samples coalesce while unread */
            raw_wake = 1;
            return;
        }
    }
    if (raw_len == RAW_QUEUE && !raw_shed()) {
        /* Only non-droppable transitions remain: collapse to cancel. */
        raw_reset(1);
        return;
    }
    raw_queue[(raw_head + raw_len++) % RAW_QUEUE] = e;
    raw_wake = 1;
}

int pointer_raw_direct(int on)
{
    int old = raw_direct;
    int next = on & (POINTER_RAW_TOUCH | POINTER_RAW_TABLET);
    raw_direct = next;
    raw_reset(0);
    if ((old ^ next) & POINTER_RAW_TOUCH) touch_reset();
    return old;
}

int pointer_raw_next(struct pointer_raw_event *out)
{
    if (!raw_direct || !raw_len || !out) return 0;
    *out = raw_queue[raw_head];
    raw_head = (raw_head + 1) % RAW_QUEUE;
    if (--raw_len == 0) raw_wake = 0;
    return 1;
}

int pointer_raw_pending(void) { return raw_direct && raw_len > 0; }

EVENTS static void raw_touch_event(enum pointer_raw_kind kind, int32_t slot, double x, double y,
                                   double xmm, double ymm, int ax, int ay, int w, int h)
{
    if (!(raw_direct & POINTER_RAW_TOUCH)) return;
    raw_push((struct pointer_raw_event){ .kind = kind, .slot = slot, .xmm = xmm, .ymm = ymm }, x, y, ax, ay, w, h);
}

/* Queue tablet event e (its kind and own fields set) with what every tablet
 * event carries: the tool, no touch slot, the buttons held now. */
EVENTS static void raw_tablet_push(struct pointer_raw_event e, enum pointer_tablet_tool tool, uint64_t serial,
                                   uint64_t tool_id, uint32_t caps, double x, double y, int ax, int ay, int w, int h)
{
    if (!(raw_direct & POINTER_RAW_TABLET)) return;
    e.slot = -1; e.tool = tool; e.serial = serial; e.tool_id = tool_id;
    e.caps = caps; e.buttons = raw_tablet_buttons;
    raw_push(e, x, y, ax, ay, w, h);
}

EVENTS static void raw_tablet_proximity(enum pointer_tablet_tool tool, uint64_t serial, uint64_t tool_id,
                                        uint32_t caps, int in, double x, double y, int ax, int ay, int w, int h)
{
    if (!(raw_direct & POINTER_RAW_TABLET)) return;
    if (!in) raw_tablet_buttons = 0;
    raw_tablet_push((struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_PROXIMITY, .proximity_in = !!in },
                    tool, serial, tool_id, caps, x, y, ax, ay, w, h);
}

EVENTS static void raw_tablet_axis(enum pointer_tablet_tool tool, uint64_t serial, uint64_t tool_id,
                                   uint32_t caps, double x, double y, double pressure,
                                   double tilt_x, double tilt_y, double distance, double rotation,
                                   int ax, int ay, int w, int h)
{
    raw_tablet_push((struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_AXIS, .pressure = pressure,
                                                .tilt_x = tilt_x, .tilt_y = tilt_y, .distance = distance,
                                                .rotation = rotation },
                    tool, serial, tool_id, caps, x, y, ax, ay, w, h);
}

EVENTS static void raw_tablet_tip(enum pointer_tablet_tool tool, uint64_t serial, uint64_t tool_id,
                                  uint32_t caps, int down, double x, double y, double pressure,
                                  double tilt_x, double tilt_y, double distance, double rotation,
                                  int ax, int ay, int w, int h)
{
    if (!(raw_direct & POINTER_RAW_TABLET)) return;
    if (down) raw_tablet_buttons |= 1u << 0;
    else raw_tablet_buttons &= ~(1u << 0);
    raw_tablet_push((struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_TIP, .tip_down = !!down,
                                                .pressure = pressure, .tilt_x = tilt_x, .tilt_y = tilt_y,
                                                .distance = distance, .rotation = rotation },
                    tool, serial, tool_id, caps, x, y, ax, ay, w, h);
}

EVENTS static void raw_tablet_button(enum pointer_tablet_tool tool, uint64_t serial, uint64_t tool_id,
                                     uint32_t caps, uint32_t code, int pressed, double x, double y,
                                     int ax, int ay, int w, int h)
{
    if (!(raw_direct & POINTER_RAW_TABLET)) return;
    uint32_t mask = code == BTN_TOUCH ? 1u << 0 : code == BTN_STYLUS ? 1u << 1 :
                    code == BTN_STYLUS2 ? 1u << 2 : code == BTN_STYLUS3 ? 1u << 3 : 0;
    if (mask) raw_tablet_buttons = pressed ? (raw_tablet_buttons | mask) : (raw_tablet_buttons & ~mask);
    raw_tablet_push((struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_BUTTON, .button = code,
                                                .button_state = !!pressed },
                    tool, serial, tool_id, caps, x, y, ax, ay, w, h);
}

/* The cursor is shown while a mouse is there or a pen near, but not after a
 * touch until a mouse moves again. */
static void show_cursor(void)
{
    screen_cursor_visible(!away && !touch_hid && (nmice > 0 || pen_near));
}

/* The screen the pointer is on, framed when there are several. */
static void hover(void)
{
    if (screen_desk_count() <= 1) return;
    screen_hover(away || nmice == 0 ? -1 : screen_is_extended() ? screen_output_at((int)px, (int)py, NULL, NULL) : 0);
}

/* The pointer went onto another program's screen, at (gx, gy) on the
 * desktop: process 1 gives it the devices; here it is gone until it comes
 * back (pointer_came) or the screen is taken again. */
static void leave(int gx, int gy)
{
    char x[16], y[16];
    snprintf(x, sizeof x, "%d", gx);
    snprintf(y, sizeof y, "%d", gy);
    const char *const fields[] = { "pointer-leave", x, y, NULL };
    if (control_fd() < 0 || control_send_fields(control_fd(), fields) < 0) return;
    scroll_finish(SCROLL_CANCEL);
    away = 1;
    show_cursor();
    screen_hover(-1);
}

/* What absolute devices (touch screens, pens, absolute mice) point at, at
 * (*x, *y) and *w by *h: the picture, or when extended the first output (the
 * internal panel) in desktop coordinates, its native pixels over its scale,
 * whatever output is drawn on. *transform (optional) receives that output's
 * wl_output transform (0..3) so normalized device coordinates turn to match. */
EVENTS static void absolute_area(int *x, int *y, int *w, int *h, int *transform)
{
    struct screen_output o;
    int got = screen_output_get(0, &o) == 0;
    if (transform) *transform = got ? (o.transform & 3) : 0;
    if (screen_is_extended() && got) {
        *x = o.x; *y = o.y; *w = o.width; *h = o.height;
        return;
    }
    *x = *y = 0;
    screen_pixels(w, h);
}

/* Map normalized device coordinates (nx, ny in [0, 1]) through the target
 * output's transform before scaling into its area (ax, ay, w, h). */
EVENTS static void absolute_map_norm(double nx, double ny, int ax, int ay, int w, int h, int transform,
                                     double *ox, double *oy)
{
    monitor_transform_point(transform, &nx, &ny);
    *ox = ax + nx * w;
    *oy = ay + ny * h;
}

static void cursor_move_to(int x, int y)
{
    if (last_cursor_valid && x == last_cursor_x && y == last_cursor_y) return;
    last_cursor_x = x; last_cursor_y = y; last_cursor_valid = 1;
    screen_cursor_move(x, y);
}

/* The pointer at (px, py), kept on the picture; onto another program's
 * screen, unless a button is held (a drag stays). */
EVENTS static void moved_delta(double dx, double dy)
{
    int w, h, gx, gy;
    if (away) return;
    if (touch_hid) { touch_hid = 0; show_cursor(); }
    int crossing = !held && screen_desk_count() > 1 && screen_to_desk((int)px, (int)py, &gx, &gy) == 0 &&
                   screen_desk_foreign(gx, gy);
    if (screen_is_extended()) {
        keep_on_outputs();
    } else {
        screen_pixels(&w, &h);
        px = px < 0 ? 0 : px > w - 1 ? w - 1 : px;
        py = py < 0 ? 0 : py > h - 1 ? h - 1 : py;
    }
    if (crossing) { leave(gx, gy); return; }
    int ix = (int)px, iy = (int)py;
    cursor_move_to(ix, iy);
    hover();
    if (osk_mouse_grab == BTN_LEFT && screen_osk_pointer) {
        screen_osk_pointer(SCREEN_OSK_MOVE, OSK_MOUSE_SLOT, ix, iy);
        return;
    }
    if (!raw_direct && screen_osk_pointer && screen_osk_pointer(SCREEN_OSK_HOVER, OSK_MOUSE_SLOT, ix, iy)) return;
    push((struct pointer_event){ .x = ix, .y = iy, .dx = dx, .dy = dy });
}

EVENTS static void moved(void) { moved_delta(0, 0); }

static int button_mask(int code)
{
    return code == BTN_LEFT ? 1 : code == BTN_RIGHT ? 2 : code == BTN_MIDDLE ? 4 : 0;
}

/* A press or release of an evdev button code; a second press within slack
 * pixels of the first (and soon) is a double click. */
EVENTS static void press(int code, int pressed, int slack)
{
    int mask = button_mask(code);
    /* A release received after ownership was lost has no matching press. */
    if (!mask || (!pressed && !(held & mask))) return;
    held = pressed ? held | mask : held & ~mask;
    struct pointer_event e = { .x = (int)px, .y = (int)py, .button = code, .pressed = pressed };
    if (pressed) {
        double t = base_monotonic();
        int near = abs(e.x - click_x) <= slack && abs(e.y - click_y) <= slack;
        click_count = code == click_button && near && t - click_at < CLICK_S && click_count < 3 ?
                      click_count + 1 : 1;
        click_at = t; click_button = code; click_x = e.x; click_y = e.y;
        e.clicks = click_count;
        /* With several screens: the keyboard comes to the one pressed on,
         * named when this program has several of its own (extended): what
         * home opens then goes on that one. */
        if (screen_desk_count() > 1 && control_fd() >= 0) {
            struct screen_output o;
            const char *const fields[] = { "pointer-press", o.name, NULL };
            int on = screen_is_extended() ? screen_output_at(e.x, e.y, NULL, NULL) : -1;
            if (on >= 0 && screen_output_get(on, &o) == 0) control_send_fields(control_fd(), fields);
            else control_send(control_fd(), "pointer-press", 13, NULL, 0);
        }
    }
    push(e);
}

EVENTS static void button(int code, int pressed)
{
    press(code, pressed, 4 * (int)(screen_scale() + 0.5));
}

/* Scrolling, in wheel steps positive down, as libinput gives it. */
EVENTS static void scroll(double v, double h)
{
    scroll_v += v;
    scroll_h += h;
    int sv = (int)scroll_v, sh = (int)scroll_h;
    scroll_v -= sv;
    scroll_h -= sh;
    if (sv || sh || (scroll_precision && (v || h))) {
        push((struct pointer_event){ .x = (int)px, .y = (int)py, .wheel = -sv, .hwheel = sh,
                                     .scroll_source = scroll_source, .scroll_phase = SCROLL_UPDATE,
                                     .scroll_fingers = scroll_fingers,
                                     .scroll_dx = scroll_precision ? h * SCROLL_PIXELS : 0,
                                     .scroll_dy = scroll_precision ? v * SCROLL_PIXELS : 0 });
    }
}

/* Each zero-valued axis ends only that axis, not the other one's scroll. */
EVENTS static void scroll_input(int source, double v, double h, int axes, void *device)
{
    if (v != 0 || h != 0) scroll_begin(source, 0, (int)px, (int)py, device);
    else if (source != scroll_source || device != scroll_device) return;
    if (axes & 1) scroll_axes = v != 0 ? scroll_axes | 1 : scroll_axes & ~1;
    if (axes & 2) scroll_axes = h != 0 ? scroll_axes | 2 : scroll_axes & ~2;
    scroll(v, h);
    if (source != SCROLL_WHEEL && !scroll_axes) scroll_finish(SCROLL_END);
}

/* The touch screen's hold timer (none without libinput: tests call
 * touch_timer themselves); 0 disarms it. */
EVENTS static void arm(double seconds)
{
    if (timer_fd < 0) return;
    int want = seconds > 0;
    if (!want && !timer_armed) return;
    struct itimerspec t = { .it_value = { (time_t)seconds, (long)((seconds - (double)(time_t)seconds) * 1e9) } };
    timerfd_settime(timer_fd, 0, &t, NULL);
    timer_armed = want;
}

/* A click where the touch went down; double taps by millimetres. */
EVENTS static void tap(int code)
{
    int slack = (int)(DOUBLE_TAP_MM * touch_ppmm);
    px = touch_x0;
    py = touch_y0;
    cursor_move_to((int)px, (int)py);
    press(code, 1, slack);
    press(code, 0, slack);
}

static double fingers_apart(void)
{
    const struct touch *a = &touches[touch_first], *b = &touches[touch_second];
    return sqrt((a->xmm - b->xmm) * (a->xmm - b->xmm) + (a->ymm - b->ymm) * (a->ymm - b->ymm));
}

/* Scrolling by a finger at (x, y): a wheel step for each row (a horizontal
 * one for each column) it went, the content following the finger, reported
 * where the touch began. */
EVENTS static void drag(double x, double y)
{
    int col, row;
    if (cell_at((int)x, (int)y, &col, &row) < 0) return;
    if (row != touch_row || col != touch_col) {
        scroll_begin(SCROLL_TOUCH, touch_state == TOUCH_TWO ? 2 : 1, (int)touch_x0, (int)touch_y0, NULL);
        push((struct pointer_event){ .x = (int)touch_x0, .y = (int)touch_y0,
                                     .wheel = row - touch_row, .hwheel = touch_col - col,
                                     .scroll_source = SCROLL_TOUCH, .scroll_phase = SCROLL_UPDATE,
                                     .scroll_fingers = scroll_fingers });
        touch_row = row;
        touch_col = col;
    }
}

EVENTS static void emit_pinch(int x, int y, double metric)
{
    if (pinch_last > 0 && fabs(metric / pinch_last - 1) >= PINCH_STEP) {
        push((struct pointer_event){ .x = x, .y = y, .gesture = GESTURE_PINCH, .scale = metric / pinch_last });
        pinch_last = metric;
    }
}

EVENTS static void touch_down(int slot, double x, double y, double xmm, double ymm)
{
    if (slot < 0 || slot >= TOUCHES) return;
    if (!raw_direct && screen_osk_pointer && slot < 32 &&
        screen_osk_pointer(SCREEN_OSK_DOWN, slot, (int)x, (int)y)) {
        osk_touch_slots |= (1u << slot);
        if (!touch_hid) { touch_hid = 1; show_cursor(); }
        return;
    }
    touches[slot] = (struct touch){ 1, x, y, xmm, ymm };
    if (!touch_hid) { touch_hid = 1; show_cursor(); }
    if (touch_state == TOUCH_IDLE) {
        touch_state = TOUCH_PENDING;
        touch_first = slot;
        touch_x0 = x; touch_y0 = y; touch_xmm0 = xmm; touch_ymm0 = ymm;
        cell_at((int)x, (int)y, &touch_col, &touch_row);
        arm(HOLD_S);
    } else if ((touch_state == TOUCH_PENDING || touch_state == TOUCH_SCROLL) && slot != touch_first) {
        if (scroll_source == SCROLL_TOUCH) scroll_finish(SCROLL_CANCEL);
        touch_state = TOUCH_TWO;
        touch_second = slot;
        pinch_last = fingers_apart();
        cell_at((int)((touches[touch_first].x + x) / 2), (int)((touches[touch_first].y + y) / 2),
                &touch_col, &touch_row);
        arm(0);
    } else if (touch_state == TOUCH_TWO && slot != touch_first && slot != touch_second) {
        if (scroll_source == SCROLL_TOUCH) scroll_finish(SCROLL_CANCEL);
        touch_state = TOUCH_DONE;
    }
}

EVENTS static void touch_motion(int slot, double x, double y, double xmm, double ymm)
{
    if (slot < 0 || slot >= TOUCHES) return;
    if (!raw_direct && slot < 32 && (osk_touch_slots & (1u << slot))) {
        if (screen_osk_pointer) screen_osk_pointer(SCREEN_OSK_MOVE, slot, (int)x, (int)y);
        return;
    }
    if (!touches[slot].down) return;
    touches[slot] = (struct touch){ 1, x, y, xmm, ymm };
    if (touch_state == TOUCH_PENDING && slot == touch_first &&
        hypot(xmm - touch_xmm0, ymm - touch_ymm0) >= SLOP_MM) {
        touch_state = TOUCH_SCROLL;
        arm(0);
    }
    if (touch_state == TOUCH_SCROLL && slot == touch_first) {
        drag(x, y);
    } else if (touch_state == TOUCH_TWO && (slot == touch_first || slot == touch_second)) {
        double mx = (touches[touch_first].x + touches[touch_second].x) / 2;
        double my = (touches[touch_first].y + touches[touch_second].y) / 2;
        emit_pinch((int)mx, (int)my, fingers_apart());
        drag(mx, my);
    }
}

EVENTS static void touch_up(int slot)
{
    if (slot < 0 || slot >= TOUCHES) return;
    if (slot < 32 && (osk_touch_slots & (1u << slot))) {
        osk_touch_slots &= ~(1u << slot);
        if (screen_osk_pointer) screen_osk_pointer(SCREEN_OSK_UP, slot, 0, 0);
        return;
    }
    if (!touches[slot].down) return;
    touches[slot].down = 0;
    if (touch_state == TOUCH_PENDING && slot == touch_first) {
        arm(0);
        tap(BTN_LEFT);
    } else if (touch_state == TOUCH_SCROLL && slot == touch_first) {
        if (scroll_source == SCROLL_TOUCH) scroll_finish(SCROLL_END);
    } else if (touch_state == TOUCH_TWO) {
        if (scroll_source == SCROLL_TOUCH) scroll_finish(SCROLL_END);
        touch_state = TOUCH_DONE; /* the other finger lifting is no tap */
    }
    int left = 0;
    for (int i = 0; i < TOUCHES; i++) left += touches[i].down;
    if (left == 0) touch_state = TOUCH_IDLE;
}

/* Held still: a right click (a menu), and nothing more from this touch. */
EVENTS static void touch_timer(void)
{
    if (touch_state != TOUCH_PENDING) return;
    touch_state = TOUCH_DONE;
    tap(BTN_RIGHT);
}

static void touch_reset(void)
{
    if (osk_touch_slots) {
        osk_touch_slots = 0;
        if (screen_osk_pointer) screen_osk_pointer(SCREEN_OSK_CANCEL, -1, 0, 0);
    }
    if (scroll_source == SCROLL_TOUCH) scroll_finish(SCROLL_CANCEL);
    memset(touches, 0, sizeof touches);
    touch_state = TOUCH_IDLE;
    arm(0);
}

EVENTS static void drain_touch_timer(void)
{
    if (!timer_armed || timer_fd < 0) return;
    uint64_t expired;
    if (read(timer_fd, &expired, sizeof expired) == (ssize_t)sizeof expired) {
        timer_armed = 0;
        touch_timer();
    }
}

static void close_touch_timer(void)
{
    if (timer_fd >= 0) close(timer_fd);
    timer_fd = -1;
    timer_armed = 0;
}

/* A touchpad pinch: libinput's scale since it began, reported in steps. */
EVENTS static void pinch(double scale_now)
{
    scroll_finish(SCROLL_CANCEL);
    emit_pinch((int)px, (int)py, scale_now);
}

/* A swipe of three or more fingers ended: up goes home (as Super+Esc), left
 * and right to the next and previous task; process 1 does it. */
EVENTS static void swipe(int fingers, double dx, double dy)
{
    static const char *const home[] = { "home", NULL };
    static const char *const next[] = { "switch", "next", NULL }, *const prev[] = { "switch", "prev", NULL };
    if (fingers < 3 || control_fd() < 0) return;
    if (-dy > SWIPE_UNITS && -dy > fabs(dx)) control_send_fields(control_fd(), home);
    else if (fabs(dx) > SWIPE_UNITS && fabs(dx) > fabs(dy)) control_send_fields(control_fd(), dx < 0 ? next : prev);
}

#ifdef CONFIG_LIBINPUT
static struct libinput *li;
static int epoll_fd = -1;             /* libinput's fd and the hold timer */
static double swipe_dx, swipe_dy;

static int open_restricted(const char *path, int flags, void *data)
{
    (void)flags; (void)data;
    for (size_t i = 0; i < ndevices; i++) {
        if (devices[i].fd >= 0 && strcmp(devices[i].path, path) == 0) {
            /* libinput may close a rejected device before udev tags it.
             * Keep our lease for the next processed-device event to retry. */
            int fd = fcntl(devices[i].fd, F_DUPFD_CLOEXEC, 0);
            return fd < 0 ? -errno : fd;
        }
    }
    return -ENOENT;
}

static void close_restricted(int fd, void *data)
{
    (void)data;
    close(fd); /* the duplicate returned by open_restricted, not our lease */
}

static const struct libinput_interface interface = { open_restricted, close_restricted };

/* rc.conf's pointer_accel, touchpad_clicks (unset: tap to click; "press":
 * presses only; "pointing": neither), touchpad_scroll ("auto", "twofinger",
 * "edge", "circular", "none"; legacy touchpad_circular fallback when unset),
 * and middle_button_scroll ("auto", "on", "off"). */
enum ptr_tp_scroll { PTR_TP_AUTO, PTR_TP_TWOFINGER, PTR_TP_EDGE, PTR_TP_CIRCULAR, PTR_TP_NONE };
enum ptr_mid_scroll { PTR_MID_AUTO, PTR_MID_ON, PTR_MID_OFF };

struct pointer_settings {
    double accel;
    int tap, pointing;
    enum ptr_tp_scroll tp_scroll;
    int tp_scroll_set;
    enum ptr_mid_scroll mid_scroll;
};

static void on_setting(const char *name, const char *value, void *arg)
{
    struct pointer_settings *s = arg;
    if (strcmp(name, "pointer_accel") == 0) s->accel = strtod(value, NULL);
    else if (strcmp(name, "touchpad_clicks") == 0) {
        s->pointing = strcmp(value, "pointing") == 0;
        s->tap = !s->pointing && strcmp(value, "press") != 0;
    } else if (strcmp(name, "touchpad_scroll") == 0) {
        s->tp_scroll_set = 1;
        if (strcmp(value, "twofinger") == 0) s->tp_scroll = PTR_TP_TWOFINGER;
        else if (strcmp(value, "edge") == 0) s->tp_scroll = PTR_TP_EDGE;
        else if (strcmp(value, "circular") == 0) s->tp_scroll = PTR_TP_CIRCULAR;
        else if (strcmp(value, "none") == 0) s->tp_scroll = PTR_TP_NONE;
        else s->tp_scroll = PTR_TP_AUTO;
    } else if (strcmp(name, "touchpad_circular") == 0 && !s->tp_scroll_set) {
        if (strcmp(value, "1") == 0) s->tp_scroll = PTR_TP_CIRCULAR;
        else if (strcmp(value, "0") == 0) s->tp_scroll = PTR_TP_TWOFINGER;
        else s->tp_scroll = PTR_TP_AUTO;
    } else if (strcmp(name, "middle_button_scroll") == 0) {
        if (strcmp(value, "on") == 0) s->mid_scroll = PTR_MID_ON;
        else if (strcmp(value, "off") == 0) s->mid_scroll = PTR_MID_OFF;
        else s->mid_scroll = PTR_MID_AUTO;
    }
}

/* As labwc sets it up: its defaults, and rc.conf's acceleration, touchpad
 * clicks, touchpad scroll method, and middle-button scrolling (settings writes
 * the same into labwc's rc.xml): tap to click, and for "pointing" no soft
 * button areas either, so that all of a clickpad points (libinput's click
 * method none; its press is a left click still until the quirk takes it away). */
static void configure(struct libinput_device *d)
{
    struct pointer_settings s = { .accel = 0, .tap = 1, .pointing = 0 };
    rc_read(on_setting, &s);
    if (libinput_device_config_accel_is_available(d))
        libinput_device_config_accel_set_speed(d, s.accel < -1 ? -1 : s.accel > 1 ? 1 : s.accel);
    int is_touchpad = libinput_device_config_tap_get_finger_count(d) > 0;
    if (is_touchpad) {
        libinput_device_config_tap_set_enabled(d, s.tap ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
        libinput_device_config_tap_set_drag_enabled(d, s.tap ? LIBINPUT_CONFIG_DRAG_ENABLED : LIBINPUT_CONFIG_DRAG_DISABLED);
        libinput_device_config_tap_set_drag_lock_enabled(d, LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);
    }
    if (s.pointing && libinput_device_config_click_get_methods(d) != LIBINPUT_CONFIG_CLICK_METHOD_NONE)
        libinput_device_config_click_set_method(d, LIBINPUT_CONFIG_CLICK_METHOD_NONE);
    if (libinput_device_config_scroll_has_natural_scroll(d))
        libinput_device_config_scroll_set_natural_scroll_enabled(d, 0);
    uint32_t methods = libinput_device_config_scroll_get_methods(d);
    if (is_touchpad || (methods & (LIBINPUT_CONFIG_SCROLL_2FG | LIBINPUT_CONFIG_SCROLL_EDGE))) {
        if (s.tp_scroll == PTR_TP_EDGE && (methods & LIBINPUT_CONFIG_SCROLL_EDGE))
            libinput_device_config_scroll_set_method(d, LIBINPUT_CONFIG_SCROLL_EDGE);
        else if (s.tp_scroll == PTR_TP_TWOFINGER && (methods & LIBINPUT_CONFIG_SCROLL_2FG))
            libinput_device_config_scroll_set_method(d, LIBINPUT_CONFIG_SCROLL_2FG);
        else if (s.tp_scroll == PTR_TP_NONE)
            libinput_device_config_scroll_set_method(d, LIBINPUT_CONFIG_SCROLL_NO_SCROLL);
    } else if (methods & LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN) {
        if (s.mid_scroll == PTR_MID_ON) {
            libinput_device_config_scroll_set_method(d, LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN);
            libinput_device_config_scroll_set_button(d, BTN_MIDDLE);
        } else if (s.mid_scroll == PTR_MID_OFF) {
            libinput_device_config_scroll_set_method(d, LIBINPUT_CONFIG_SCROLL_NO_SCROLL);
        }
    }
}

static double axis(struct libinput_event_pointer *p, enum libinput_pointer_axis a, int v120, double per_step)
{
    if (!libinput_event_pointer_has_axis(p, a)) return 0;
    return v120 ? libinput_event_pointer_get_scroll_value_v120(p, a) / 120.0 :
                  libinput_event_pointer_get_scroll_value(p, a) / per_step;
}

static void apply_rel_motion(double dx, double dy)
{
    double s = screen_is_extended() ? 1.0 : screen_scale();
    px += dx * s;
    py += dy * s;
    moved_delta(dx, dy);
}

#define TOOL_CACHE_CAP 8
struct cached_tool {
    struct libinput_tablet_tool *tool;
    enum pointer_tablet_tool kind;
    uint64_t serial, tool_id;
    uint32_t caps;
};
static struct cached_tool tool_cache[TOOL_CACHE_CAP];
static int tool_cache_count, tool_cache_next;

static struct cached_tool tablet_tool_info(struct libinput_tablet_tool *tt)
{
    if (!tt) return (struct cached_tool){ .kind = POINTER_TOOL_OTHER };
    for (int i = 0; i < tool_cache_count; i++) {
        if (tool_cache[i].tool == tt) return tool_cache[i];
    }
    enum libinput_tablet_tool_type t = libinput_tablet_tool_get_type(tt);
    enum pointer_tablet_tool kind =
        t == LIBINPUT_TABLET_TOOL_TYPE_PEN ? POINTER_TOOL_PEN :
        t == LIBINPUT_TABLET_TOOL_TYPE_ERASER ? POINTER_TOOL_ERASER :
        t == LIBINPUT_TABLET_TOOL_TYPE_BRUSH ? POINTER_TOOL_BRUSH :
        t == LIBINPUT_TABLET_TOOL_TYPE_PENCIL ? POINTER_TOOL_PENCIL :
        t == LIBINPUT_TABLET_TOOL_TYPE_AIRBRUSH ? POINTER_TOOL_AIRBRUSH :
        t == LIBINPUT_TABLET_TOOL_TYPE_LENS ? POINTER_TOOL_LENS :
        t == LIBINPUT_TABLET_TOOL_TYPE_MOUSE ? POINTER_TOOL_MOUSE : POINTER_TOOL_OTHER;
    uint32_t caps = (libinput_tablet_tool_has_pressure(tt) ? POINTER_TABLET_CAP_PRESSURE : 0) |
                    (libinput_tablet_tool_has_distance(tt) ? POINTER_TABLET_CAP_DISTANCE : 0) |
                    (libinput_tablet_tool_has_tilt(tt) ? POINTER_TABLET_CAP_TILT : 0) |
                    (libinput_tablet_tool_has_rotation(tt) ? POINTER_TABLET_CAP_ROTATION : 0) |
                    (libinput_tablet_tool_has_slider(tt) ? POINTER_TABLET_CAP_SLIDER : 0) |
                    (libinput_tablet_tool_has_size(tt) ? POINTER_TABLET_CAP_SIZE : 0) |
                    (libinput_tablet_tool_has_wheel(tt) ? POINTER_TABLET_CAP_WHEEL : 0) |
                    (libinput_tablet_tool_has_button(tt, BTN_STYLUS) ? POINTER_TABLET_CAP_STYLUS : 0) |
                    (libinput_tablet_tool_has_button(tt, BTN_STYLUS2) ? POINTER_TABLET_CAP_STYLUS2 : 0) |
                    (libinput_tablet_tool_has_button(tt, BTN_STYLUS3) ? POINTER_TABLET_CAP_STYLUS3 : 0) |
                    (t == LIBINPUT_TABLET_TOOL_TYPE_ERASER ? POINTER_TABLET_CAP_ERASER : 0);
    struct cached_tool info = {
        .tool = tt, .kind = kind, .serial = libinput_tablet_tool_get_serial(tt),
        .tool_id = libinput_tablet_tool_get_tool_id(tt), .caps = caps,
    };
    int slot = tool_cache_count < TOOL_CACHE_CAP ? tool_cache_count++ : (tool_cache_next++ % TOOL_CACHE_CAP);
    tool_cache[slot] = info;
    return info;
}

static void handle(struct libinput_event *ev)
{
    enum libinput_event_type type = libinput_event_get_type(ev);
    /* Each is asked of its own kind only: libinput reports any other ask. */
    struct libinput_event_pointer *p =
        type >= LIBINPUT_EVENT_POINTER_MOTION && type < LIBINPUT_EVENT_TOUCH_DOWN ? libinput_event_get_pointer_event(ev) : NULL;
    struct libinput_event_touch *t =
        type >= LIBINPUT_EVENT_TOUCH_DOWN && type < LIBINPUT_EVENT_TABLET_TOOL_AXIS ? libinput_event_get_touch_event(ev) : NULL;
    struct libinput_event_gesture *g =
        type >= LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN && type < LIBINPUT_EVENT_SWITCH_TOGGLE ? libinput_event_get_gesture_event(ev) : NULL;
    struct libinput_device *d = libinput_event_get_device(ev);
    enum libinput_pointer_axis v = LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL;
    enum libinput_pointer_axis h = LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL;
    switch (type) {
    case LIBINPUT_EVENT_DEVICE_ADDED:
    case LIBINPUT_EVENT_DEVICE_REMOVED: {
        int sign = type == LIBINPUT_EVENT_DEVICE_ADDED ? 1 : -1;
        int has_touch = libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_TOUCH);
        int has_tablet = libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_TABLET_TOOL);
        double w_mm, h_mm;
        if (sign > 0) {
            configure(d);
            if (has_touch && libinput_device_get_size(d, &w_mm, &h_mm) == 0 && w_mm > 0 && h_mm > 0) {
                touch_w_mm = w_mm;
                touch_h_mm = h_mm;
            }
        } else {
            if (d == scroll_device) scroll_finish(SCROLL_CANCEL);
            if (has_touch) touch_reset();
            if (has_tablet) tool_cache_count = tool_cache_next = 0;
            if (((raw_direct & POINTER_RAW_TOUCH) && has_touch) ||
                ((raw_direct & POINTER_RAW_TABLET) && has_tablet)) {
                raw_reset(1); /* its contacts and tools are gone: the consumer cancels what it sent */
            }
        }
        nmice += sign * libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_POINTER);
        show_cursor();
        hover(); /* the frame, once the pointer that came over has its devices */
        break;
    }
    case LIBINPUT_EVENT_POINTER_MOTION:
        /* Deltas are for a picture at scale 1, as on the shared display. */
        apply_rel_motion(libinput_event_pointer_get_dx(p), libinput_event_pointer_get_dy(p));
        break;
    case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE: {
        int ax, ay, w, hgt, tr;
        absolute_area(&ax, &ay, &w, &hgt, &tr);
        double nx = libinput_event_pointer_get_absolute_x_transformed(p, 1);
        double ny = libinput_event_pointer_get_absolute_y_transformed(p, 1);
        absolute_map_norm(nx, ny, ax, ay, w, hgt, tr, &px, &py);
        moved();
        break;
    }
    case LIBINPUT_EVENT_POINTER_BUTTON: {
        int code = (int)libinput_event_pointer_get_button(p);
        int pressed = libinput_event_pointer_get_button_state(p) == LIBINPUT_BUTTON_STATE_PRESSED;
        /* A press the screen's bar, keyboard or Control Center takes keeps its release. */
        if (!raw_direct && screen_osk_pointer && (code == BTN_LEFT || code == BTN_MIDDLE)) {
            if (pressed && screen_osk_pointer(code == BTN_LEFT ? SCREEN_OSK_DOWN : SCREEN_OSK_MIDDLE, OSK_MOUSE_SLOT,
                                              (int)px, (int)py)) {
                osk_mouse_grab = code;
                break;
            }
            if (!pressed && osk_mouse_grab == code) {
                osk_mouse_grab = 0;
                if (code == BTN_LEFT) screen_osk_pointer(SCREEN_OSK_UP, OSK_MOUSE_SLOT, (int)px, (int)py);
                break;
            }
        }
        button(code, pressed);
        break;
    }
    case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
    case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
    case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS: {
        int wheel = type == LIBINPUT_EVENT_POINTER_SCROLL_WHEEL;
        int source = wheel ? SCROLL_WHEEL : type == LIBINPUT_EVENT_POINTER_SCROLL_FINGER ?
                     SCROLL_FINGER : SCROLL_CONTINUOUS;
        int axes = (libinput_event_pointer_has_axis(p, v) ? 1 : 0) |
                   (libinput_event_pointer_has_axis(p, h) ? 2 : 0);
        scroll_input(source, axis(p, v, wheel, wheel ? 1 : SCROLL_PIXELS),
                     axis(p, h, wheel, wheel ? 1 : SCROLL_PIXELS), axes, d);
        break;
    }
    case LIBINPUT_EVENT_TOUCH_DOWN:
    case LIBINPUT_EVENT_TOUCH_MOTION: {
        int ax, ay, w, hgt, tr;
        absolute_area(&ax, &ay, &w, &hgt, &tr);
        int32_t slot = libinput_event_touch_get_seat_slot(t);
        double nx = libinput_event_touch_get_x_transformed(t, 1);
        double ny = libinput_event_touch_get_y_transformed(t, 1);
        double tx, ty;
        absolute_map_norm(nx, ny, ax, ay, w, hgt, tr, &tx, &ty);
        double xmm = libinput_event_touch_get_x(t), ymm = libinput_event_touch_get_y(t);
        /* The picture's width spans the screen's other side when turned 90 or 270. */
        if (type == LIBINPUT_EVENT_TOUCH_DOWN && touch_state == TOUCH_IDLE && touch_w_mm > 0)
            touch_ppmm = w / ((tr & 1) ? touch_h_mm : touch_w_mm);
        if (raw_direct & POINTER_RAW_TOUCH) {
            /* Suppress palm touches while stylus is in proximity or just left. */
            if (pen_near || (pen_out_at > 0 && base_monotonic() - pen_out_at < PALM_GRACE_S)) break;
            raw_touch_event(type == LIBINPUT_EVENT_TOUCH_DOWN ? POINTER_RAW_TOUCH_DOWN : POINTER_RAW_TOUCH_MOVE,
                            slot, tx, ty, xmm, ymm, ax, ay, w, hgt);
            if (slot >= 0 && slot < TOUCHES) touches[slot] = (struct touch){ 1, tx, ty, xmm, ymm };
            if (!touch_hid) { touch_hid = 1; show_cursor(); }
        } else {
            (type == LIBINPUT_EVENT_TOUCH_DOWN ? touch_down : touch_motion)(slot, tx, ty, xmm, ymm);
        }
        break;
    }
    case LIBINPUT_EVENT_TOUCH_UP:
    case LIBINPUT_EVENT_TOUCH_CANCEL: {
        /* libinput gives no position for a lift: the contact's last one. */
        int32_t slot = libinput_event_touch_get_seat_slot(t);
        int is_up = type == LIBINPUT_EVENT_TOUCH_UP;
        if (raw_direct & POINTER_RAW_TOUCH) {
            if (slot >= 0 && slot < TOUCHES && touches[slot].down) {
                int ax, ay, w, hgt;
                absolute_area(&ax, &ay, &w, &hgt, NULL);
                raw_touch_event(is_up ? POINTER_RAW_TOUCH_UP : POINTER_RAW_TOUCH_CANCEL, slot,
                                touches[slot].x, touches[slot].y, touches[slot].xmm, touches[slot].ymm, ax, ay, w, hgt);
                touches[slot].down = 0;
            }
        } else if (is_up) {
            touch_up(slot);
        } else {
            touch_reset();
        }
        break;
    }
    case LIBINPUT_EVENT_TOUCH_FRAME:
        if (raw_direct & POINTER_RAW_TOUCH) {
            int ax, ay, w, hgt;
            absolute_area(&ax, &ay, &w, &hgt, NULL);
            raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, ax, ay, w, hgt);
        }
        break;
    case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN:  scroll_finish(SCROLL_CANCEL); pinch_last = 1; break;
    case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE: pinch(libinput_event_gesture_get_scale(g)); break;
    case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN:  scroll_finish(SCROLL_CANCEL); swipe_dx = swipe_dy = 0; break;
    case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE:
        swipe_dx += libinput_event_gesture_get_dx_unaccelerated(g);
        swipe_dy += libinput_event_gesture_get_dy_unaccelerated(g);
        break;
    case LIBINPUT_EVENT_GESTURE_SWIPE_END:
        if (!libinput_event_gesture_get_cancelled(g))
            swipe(libinput_event_gesture_get_finger_count(g), swipe_dx, swipe_dy);
        break;
    case LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY:
    case LIBINPUT_EVENT_TABLET_TOOL_AXIS:
    case LIBINPUT_EVENT_TABLET_TOOL_TIP:
    case LIBINPUT_EVENT_TABLET_TOOL_BUTTON: {
        struct libinput_event_tablet_tool *pen = libinput_event_get_tablet_tool_event(ev);
        int ax, ay, w, hgt, tr;
        absolute_area(&ax, &ay, &w, &hgt, &tr);
        double nx = libinput_event_tablet_tool_get_x_transformed(pen, 1);
        double ny = libinput_event_tablet_tool_get_y_transformed(pen, 1);
        double tx, ty;
        absolute_map_norm(nx, ny, ax, ay, w, hgt, tr, &tx, &ty);
        if (type == LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY) {
            int in = libinput_event_tablet_tool_get_proximity_state(pen) == LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_IN;
            pen_near = in;
            pen_out_at = in ? 0 : base_monotonic();
            /* Cancel any active palm touches when the pen enters proximity. */
            if (in && (raw_direct & POINTER_RAW_TOUCH)) {
                int had = 0;
                for (int i = 0; i < TOUCHES; i++) {
                    if (!touches[i].down) continue;
                    raw_touch_event(POINTER_RAW_TOUCH_CANCEL, i, touches[i].x, touches[i].y,
                                    touches[i].xmm, touches[i].ymm, ax, ay, w, hgt);
                    touches[i].down = 0;
                    had = 1;
                }
                if (had) raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, ax, ay, w, hgt);
            }
            touch_hid = 0;
            show_cursor();
        }
        if (raw_direct & POINTER_RAW_TABLET) {
            struct cached_tool ti = tablet_tool_info(libinput_event_tablet_tool_get_tool(pen));
            if (type == LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY) {
                int in = libinput_event_tablet_tool_get_proximity_state(pen) == LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_IN;
                raw_tablet_proximity(ti.kind, ti.serial, ti.tool_id, ti.caps, in, tx, ty, ax, ay, w, hgt);
            } else if (type == LIBINPUT_EVENT_TABLET_TOOL_BUTTON) {
                uint32_t code = libinput_event_tablet_tool_get_button(pen);
                int pressed = libinput_event_tablet_tool_get_button_state(pen) == LIBINPUT_BUTTON_STATE_PRESSED;
                raw_tablet_button(ti.kind, ti.serial, ti.tool_id, ti.caps, code, pressed, tx, ty, ax, ay, w, hgt);
            } else {
                double pressure = libinput_event_tablet_tool_get_pressure(pen);
                double tilt_x = libinput_event_tablet_tool_get_tilt_x(pen);
                double tilt_y = libinput_event_tablet_tool_get_tilt_y(pen);
                double distance = libinput_event_tablet_tool_get_distance(pen);
                double rotation = libinput_event_tablet_tool_get_rotation(pen);
                if (type == LIBINPUT_EVENT_TABLET_TOOL_TIP) {
                    int down = libinput_event_tablet_tool_get_tip_state(pen) == LIBINPUT_TABLET_TOOL_TIP_DOWN;
                    raw_tablet_tip(ti.kind, ti.serial, ti.tool_id, ti.caps, down, tx, ty, pressure,
                                   tilt_x, tilt_y, distance, rotation, ax, ay, w, hgt);
                } else {
                    raw_tablet_axis(ti.kind, ti.serial, ti.tool_id, ti.caps, tx, ty, pressure,
                                    tilt_x, tilt_y, distance, rotation, ax, ay, w, hgt);
                }
            }
        } else if (type == LIBINPUT_EVENT_TABLET_TOOL_BUTTON) {
            uint32_t code = libinput_event_tablet_tool_get_button(pen);
            if (code == BTN_STYLUS || code == BTN_STYLUS2) {
                button(code == BTN_STYLUS ? BTN_RIGHT : BTN_MIDDLE,
                       libinput_event_tablet_tool_get_button_state(pen) == LIBINPUT_BUTTON_STATE_PRESSED);
            }
        } else {
            px = tx; py = ty; moved();
            if (type == LIBINPUT_EVENT_TABLET_TOOL_TIP) {
                button(BTN_LEFT, libinput_event_tablet_tool_get_tip_state(pen) == LIBINPUT_TABLET_TOOL_TIP_DOWN);
            }
        }
        break;
    }
    default: break;
    }
}
#endif

void pointer_remove(const char *path)
{
    for (size_t i = 0; i < ndevices; i++) {
        if (strcmp(devices[i].path, path) != 0) continue;
#ifdef CONFIG_LIBINPUT
        if (devices[i].input) {
            if (devices[i].input == scroll_device) scroll_finish(SCROLL_CANCEL);
            if (libinput_device_has_capability(devices[i].input, LIBINPUT_DEVICE_CAP_TOUCH)) touch_reset();
            libinput_path_remove_device(devices[i].input);
            libinput_device_unref(devices[i].input);
        }
#endif
        if (devices[i].fd >= 0) close(devices[i].fd);
        ndevices--;
        memmove(devices + i, devices + i + 1, (ndevices - i) * sizeof *devices);
        pointer_dispatch(); /* device-removed and any releases generated by libinput */
        return;
    }
}

void pointer_retry(void)
{
#ifdef CONFIG_LIBINPUT
    if (!li) return;
    for (size_t i = 0; i < ndevices; i++) {
        if (!devices[i].input) {
            struct libinput_device *input = libinput_path_add_device(li, devices[i].path);
            if (input) devices[i].input = libinput_device_ref(input);
        }
    }
    pointer_dispatch();
#endif
}

int pointer_take(int fd, const char *path)
{
    for (size_t i = 0; i < ndevices; i++) {
        if (strcmp(devices[i].path, path) != 0) continue;
        if (devices[i].fd >= 0 && input_same(devices[i].fd, fd)) { close(fd); return 0; }
        pointer_remove(path);
        break;
    }
    struct device *d = realloc(devices, (ndevices + 1) * sizeof *d);
    if (!d) { close(fd); return -1; }
    devices = d;
    devices[ndevices].fd = fd;
    base_copy_z(devices[ndevices].path, sizeof devices[ndevices].path, path);
    ndevices++;
#ifdef CONFIG_LIBINPUT
    devices[ndevices - 1].input = NULL;
    if (!li) {
        li = libinput_path_create_context(&interface, NULL);
        timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        int watched[2] = { li ? libinput_get_fd(li) : -1, timer_fd };
        for (int i = 0; i < 2 && epoll_fd >= 0; i++) {
            struct epoll_event e = { .events = EPOLLIN, .data.fd = watched[i] };
            if (watched[i] >= 0) epoll_ctl(epoll_fd, EPOLL_CTL_ADD, watched[i], &e);
        }
    }
    struct libinput_device *input = li ? libinput_path_add_device(li, path) : NULL;
    if (input) {
        devices[ndevices - 1].input = libinput_device_ref(input);
        pointer_dispatch(); /* its "added" event: set it up */
        return 0;
    }
#endif
    return -1; /* kept until release; libinput did not take it */
}

/* From process 1: the pointer is ours again, at (gx, gy) on the desktop. */
void pointer_came(int gx, int gy)
{
    int x, y;
    away = 0;
    last_cursor_valid = 0;
    if (screen_from_desk(gx, gy, &x, &y) == 0) { px = x; py = y; }
    show_cursor();
    moved();
}

static void cancel_held(void)
{
    static const int buttons[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
        int mask = button_mask(buttons[i]);
        if (!(held & mask)) continue;
        held &= ~mask;
        push((struct pointer_event){ .x = (int)px, .y = (int)py, .button = buttons[i], .cancelled = 1 });
    }
    click_button = 0;
}

/* From process 1: the pointer went to another program (it took the
 * devices), not across an edge of ours. */
void pointer_went(void)
{
    if (osk_mouse_grab) {
        osk_mouse_grab = 0;
        if (screen_osk_pointer) screen_osk_pointer(SCREEN_OSK_CANCEL, -1, 0, 0);
    }
    cancel_held();
    scroll_finish(SCROLL_CANCEL);
    touch_reset();
    raw_reset(1);
    away = 1;
    last_cursor_valid = 0;
    show_cursor();
    screen_hover(-1);
}

void pointer_release(void)
{
    if (base_raw_cancel) base_raw_cancel();
    if (osk_mouse_grab) {
        osk_mouse_grab = 0;
        if (screen_osk_pointer) screen_osk_pointer(SCREEN_OSK_CANCEL, -1, 0, 0);
    }
    qlen = 0;
    raw_reset(1);
    scroll_finish(SCROLL_CANCEL);
    away = 0;
    last_cursor_valid = 0;
#ifdef CONFIG_LIBINPUT
    tool_cache_count = tool_cache_next = 0;
    if (li) {
        for (size_t i = 0; i < ndevices; i++) {
            if (devices[i].input) libinput_device_unref(devices[i].input);
        }
        libinput_unref(li); /* closes its devices */
        li = NULL;
    }
    if (epoll_fd >= 0) close(epoll_fd);
    epoll_fd = -1;
#endif
    touch_reset();
    close_touch_timer();
    for (size_t i = 0; i < ndevices; i++) {
        if (devices[i].fd >= 0) close(devices[i].fd);
    }
    free(devices);
    devices = NULL;
    ndevices = 0;
    nmice = 0;
    touch_hid = pen_near = 0;
    held = 0;
    scroll_v = scroll_h = 0;
    screen_cursor_visible(0);
}

void pointer_resume(void)
{
    if (screen_is_extended()) keep_on_outputs();
    if (wanted && control_fd() >= 0) control_send(control_fd(), "pointer?", 8, NULL, 0);
}

/* keys_open asks for it: every program on the screen has the pointer. */
int pointer_open(void)
{
    if (!wanted) {
        int w, h;
        screen_pixels(&w, &h);
        px = w / 2; py = h / 2;
        last_cursor_valid = 0;
        cursor_move_to((int)px, (int)py); /* shown there before any motion */
    }
    wanted = 1;
    if (control_fd() < 0) return -1;
    pointer_resume();
    return 0;
}

int pointer_fd(void)
{
#ifdef CONFIG_LIBINPUT
    return !li ? -1 : epoll_fd >= 0 ? epoll_fd : libinput_get_fd(li);
#else
    return -1;
#endif
}

void pointer_dispatch(void)
{
#ifdef CONFIG_LIBINPUT
    drain_touch_timer();
    if (!li || libinput_dispatch(li) != 0) return;
    double acc_dx = 0, acc_dy = 0;
    int have_motion = 0;
    struct libinput_event *ev;
    while ((ev = libinput_get_event(li)) != NULL) {
        if (libinput_event_get_type(ev) == LIBINPUT_EVENT_POINTER_MOTION) {
            struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
            acc_dx += libinput_event_pointer_get_dx(p);
            acc_dy += libinput_event_pointer_get_dy(p);
            have_motion = 1;
            libinput_event_destroy(ev);
            continue;
        }
        if (have_motion) {
            apply_rel_motion(acc_dx, acc_dy);
            acc_dx = acc_dy = 0;
            have_motion = 0;
        }
        handle(ev);
        libinput_event_destroy(ev);
    }
    if (have_motion) apply_rel_motion(acc_dx, acc_dy);
#endif
}

int pointer_next(void)
{
    if (qlen == 0) {
        if (raw_direct && raw_wake) {
            raw_wake = 0;
            last = (struct pointer_event){ .gesture = GESTURE_RAW };
            return 1;
        }
        return 0;
    }
#ifdef CONFIG_WAYLAND
    if (wl_backend_active()) wl_backend_live_modifiers();
#endif
    last = queue[qhead];
    qhead = (qhead + 1) % QUEUE;
    qlen--;
    return 1;
}

const struct pointer_event *pointer_last(void) { return &last; }

#if defined(CONFIG_WAYLAND) || defined(CONFIG_TTY)
/* A window's or terminal's pointer (wayland-backend.c, tty-backend.c): events
 * in canvas coordinates become this program's as a device's would; the
 * compositor or remote terminal draws the cursor. */
void pointer_window_motion(int x, int y)
{
    if (y >= 0) y += screen_window_top();
    px = x; py = y;
    push((struct pointer_event){ .x = x, .y = y });
}

void pointer_window_button(int code, int pressed) { button(code, pressed); }

void pointer_window_scroll(int source, double v, double h, int axes)
{
    static int window_device; /* one scrolling device: the seat's pointer */
    scroll_input(source, v, h, axes, &window_device);
}

void pointer_window_leave(void)
{
    cancel_held();
    scroll_finish(SCROLL_CANCEL);
    /* End hover even if no button or scroll gesture was active. */
    pointer_window_motion(-1, -1);
}
#endif

#ifdef CONFIG_WAYLAND
/* Wayland gives contact IDs, not contiguous libinput slots. */
static int32_t touch_ids[TOUCHES];

static int touch_slot(int32_t id)
{
    for (int i = 0; i < TOUCHES; i++) {
        if (touches[i].down && touch_ids[i] == id) return i;
    }
    return -1;
}

void pointer_window_touch_down(int slot, int x, int y)
{
    if (touch_slot(slot) >= 0) return;
    int i = 0;
    while (i < TOUCHES && touches[i].down) i++;
    if (i == TOUCHES) return;
    if (timer_fd < 0) timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    touch_ids[i] = slot;
    /* The compositor supplies pixels, not the device's physical dimensions. */
    if (touch_state == TOUCH_IDLE) touch_ppmm = 4.0 * screen_scale();
    int ty = y >= 0 ? y + screen_window_top() : y;
    touch_down(i, x, ty, x / touch_ppmm, ty / touch_ppmm);
}

void pointer_window_touch_motion(int slot, int x, int y)
{
    int ty = y >= 0 ? y + screen_window_top() : y;
    touch_motion(touch_slot(slot), x, ty, x / touch_ppmm, ty / touch_ppmm);
}

void pointer_window_touch_up(int slot) { touch_up(touch_slot(slot)); }

void pointer_window_touch_cancel(void)
{
    touch_reset();
    close_touch_timer();
}

int pointer_window_touch_fd(void) { return timer_fd; }
void pointer_window_touch_timer(void) { drain_touch_timer(); }
#endif
