/* The pointer for direct-screen frontends. Process 1 owns the original input
 * devices and revokes every copy on release; only the program on the screen
 * reads its copies. It reads them through libinput, the library the shared
 * display uses, set up the same way: acceleration and touchpad clicks (tap to
 * click unless turned off) from rc.conf, two-finger and TrackPoint
 * scrolling, the touchpad ignored while typing.
 * Motions move the screen's cursor at once and become K_POINTER events
 * (merged while unread). Touch screens: a tap clicks, a hold and lift right
 * clicks, and a hold or tap followed by a drag selects. A plain drag scrolls;
 * two fingers pinch and scroll. Libinput gives only the touches; their
 * positions map to the internal panel. Touchpad pinches are pinches;
 * swipes of three or more fingers go home (up) or to the next or previous
 * task (left, right). A pen points, its tip is the left button. A mouse with
 * absolute axes (a virtual machine's tablet, the pointer of a view's viewer)
 * points at the whole picture. No daemon or shared read of a device: a
 * uinput one is lent like any other. With several screens, each program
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
#define SLOP_MM 3.0        /* a touch that moved less than this has not moved */
#define DOUBLE_TAP_MM 6.0  /* a second tap within this of the first: a double click */
#define PINCH_STEP 0.03    /* pinches are reported in steps of this much */
#define SWIPE_UNITS 100.0  /* a swipe this long switches (libinput's unaccelerated units: ~10 a mm) */

static int pointer_lend_match(const unsigned long *keys, const unsigned long *rel, const unsigned long *abs)
{
    int mouse = base_input_bit(keys, BTN_LEFT) &&
                ((base_input_bit(rel, REL_X) && base_input_bit(rel, REL_Y)) || base_input_bit(keys, BTN_RIGHT) || base_input_bit(keys, BTN_MIDDLE));
    int touch = (base_input_bit(keys, BTN_TOUCH) && base_input_bit(abs, ABS_X) && base_input_bit(abs, ABS_Y)) ||
                (base_input_bit(abs, ABS_MT_POSITION_X) && base_input_bit(abs, ABS_MT_POSITION_Y));
    int tablet = (base_input_bit(keys, BTN_TOOL_PEN) || base_input_bit(keys, BTN_STYLUS)) && base_input_bit(abs, ABS_X) && base_input_bit(abs, ABS_Y);
    int keyboard = base_input_bit(keys, KEY_A) && base_input_bit(keys, KEY_ENTER); /* to pair with a touchpad */
    return mouse || touch || tablet || keyboard;
}

struct pointer_lease_scan { int *fds; char (*paths)[POINTER_PATH]; size_t n, max; };

static int pointer_lend_visit(const char *path, void *arg)
{
    struct pointer_lease_scan *s = arg;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
    unsigned long rel[REL_MAX / (8 * sizeof(long)) + 1] = { 0 };
    unsigned long abs[ABS_MAX / (8 * sizeof(long)) + 1] = { 0 };
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
    ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), rel);
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
    if (!pointer_lend_match(keys, rel, abs) || input_suppressed_fd(fd)) { close(fd); return 0; }
    int *p = realloc(s->fds, (s->n + 1) * sizeof *p);
    if (!p) { int error = errno; close(fd); errno = error; return -1; }
    s->fds = p;
    base_copy_z(s->paths[s->n], POINTER_PATH, path);
    s->fds[s->n++] = fd;
    return s->n == s->max;
}

int *pointer_lend(size_t *count, char paths[][POINTER_PATH], size_t max)
{
    struct pointer_lease_scan s = { .paths = paths, .max = max };
    if (max && base_input_event_each(pointer_lend_visit, &s) < 0) {
        say("pointer: scan /dev/input: %s", strerror(errno));
        pointer_take_back(s.fds, s.n);
        s.fds = NULL;
        s.n = 0;
    }
    *count = s.n;
    return s.fds;
}

void pointer_take_back(int *fds, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        ioctl(fds[i], EVIOCREVOKE, NULL);
        close(fds[i]);
    }
    free(fds);
}

#define TP_SLOTS 10
#define TP_TAP_S 0.25         /* max contact duration for a multi-finger touch tap */
#define TP_DOUBLE_TAP_S 0.20  /* double-tap disambiguation window for 2- and 3-finger taps */
#define TP_TAP_SLOP_MM 4.0    /* max finger travel during a multi-finger tap */
#define TP_FIVE_HOLD_S 0.15   /* stationary 5-finger hold threshold */
#define TP_FIVE_MOVE_MM 3.0   /* 5-finger movement threshold to classify pinch or swipe */
#define TP_FIVE_SCALE_MIN 0.06
#define TP_FIVE_ANGLE_DEG 8.0
#define TP_MM_UNITS 10.0      /* matches libinput's ~10 unaccelerated gesture units/mm */

struct tp_slot { int active, need_start, x, y, sx, sy; };
struct tp_obs {
    int fd, cur_slot, min_x, max_x, min_y, max_y, buttonpad, tap_enabled;
    double res_x, res_y;
    int active, phys_left, phys_right, phys_middle, phys_latch, phys_left_changed;
    int press_fingers, press_latch, start_edge, tap_peak, pending_fingers, pending_count;
    unsigned suppressed; /* suppressed libinput buttons: bit 0 LEFT (3-5fg press), bit 1 RIGHT, bit 2 MIDDLE */
    double tap_start, pending_until;
    enum { TP_FIVE_NONE, TP_FIVE_PENDING, TP_FIVE_HOLD, TP_FIVE_PINCH, TP_FIVE_SWIPE } five_state;
    double five_start, five_cx, five_cy, five_r0, five_scale;
    double five_px[TP_SLOTS], five_py[TP_SLOTS];
    unsigned five_mask;
    struct tp_slot slots[TP_SLOTS];
};

struct device {
    int fd;
    char path[POINTER_PATH];
#ifdef CONFIG_LIBINPUT
    struct libinput_device *input;
#endif
    struct tp_obs tp;
};
static struct device *devices;
static size_t ndevices;
static int wanted;
static double px, py;                /* where the pointer is, in pixels */
static int held;                     /* buttons held: 1 left, 2 right, 4 middle */
static double scroll_v, scroll_h;    /* scrolling not yet a whole step */
static int scroll_events, scroll_source, scroll_fingers, scroll_axes, scroll_edge;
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
static double touch_hold_at, timer_target; /* monotonic deadlines for shared timer_fd */
static int last_cursor_x, last_cursor_y, last_cursor_valid;
static int away;                     /* on another program's screen: not ours to move */
static double touch_ppmm = 4.0;      /* pixels of the picture per millimetre of the touch screen */
#ifdef CONFIG_LIBINPUT
static double touch_w_mm, touch_h_mm; /* the touch screen's size; ppmm follows the turn per touch */
#endif
static struct touch { int down; double x, y, xmm, ymm; } touches[TOUCHES];
static enum { TOUCH_IDLE, TOUCH_PENDING, TOUCH_HELD, TOUCH_DRAG, TOUCH_SCROLL, TOUCH_TWO, TOUCH_DONE } touch_state;
static int touch_tap_drag;
static int touch_first, touch_second; /* their slots */
static struct touch touch_origin;   /* where the first finger went down */
static int touch_col, touch_row;     /* the cell its scrolling has reached */
static double pinch_last;            /* finger distance (mm), or libinput's scale, last reported */
/* Direct-mode on-screen keyboard hit-testing (screen.c): weak so pointer-only
 * tests and process 1 link cleanly without screen.c. */
__attribute__((weak)) int screen_osk_pointer(enum screen_osk_ev ev, int slot, int x, int y);
static uint32_t osk_touch_slots;     /* touch slots currently owned by direct OSK */
static uint32_t osk_mouse_grab;      /* button bits whose presses the direct overlay took */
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

static void scroll_boundary(int phase)
{
    if (scroll_events && scroll_source != SCROLL_NONE && scroll_source != SCROLL_WHEEL) {
        push((struct pointer_event){ .x = scroll_x, .y = scroll_y, .gesture = GESTURE_SCROLL,
                                     .scroll_source = scroll_source, .scroll_phase = phase,
                                     .scroll_fingers = scroll_fingers,
                                     .scroll_edge = phase == SCROLL_BEGIN ? scroll_edge : POINTER_EDGE_NONE });
    }
}

static int tp_scroll_edge_for(void *device);
static void rearm_timer(void);
#ifdef CONFIG_LIBINPUT
static void tp_obs_sync_all(void);
static void tp_obs_close_all(int emit_cancel);
#endif

/* Changing scroll owner cancels the old gesture; a matching begin keeps it. */
static void scroll_step(int phase, int source, int fingers, int x, int y, void *device)
{
    if (phase == SCROLL_BEGIN && source == scroll_source && fingers == scroll_fingers && device == scroll_device)
        return;
    scroll_boundary(phase == SCROLL_BEGIN ? SCROLL_CANCEL : phase);
    scroll_axes = 0;
    scroll_v = scroll_h = 0;
    if (phase != SCROLL_BEGIN) {
        scroll_source = scroll_fingers = scroll_edge = 0;
        scroll_device = NULL;
        return;
    }
    scroll_source = source;
    scroll_fingers = fingers;
    scroll_edge = source == SCROLL_FINGER ? tp_scroll_edge_for(device) : POINTER_EDGE_NONE;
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
static void cancel_held(void);

static void raw_reset(int emit_cancel)
{
    raw_head = 0;
    raw_tablet_buttons = 0;
    raw_len = raw_wake = emit_cancel && raw_direct;
    /* Tell the consumer to release all contacts and tools it sent. */
    if (raw_len) raw_queue[0] = (struct pointer_raw_event){ .kind = POINTER_RAW_CANCEL, .slot = -1 };
}

/* Queue raw event e (its kind and own fields set) at (x, y) on the area
 * (ax, ay, w, h) its device points at. */
static void raw_push(struct pointer_raw_event e, double x, double y, int ax, int ay, int w, int h)
{
    if (!raw_direct) return;
    e.x = x; e.y = y; e.area_x = ax; e.area_y = ay; e.area_w = w; e.area_h = h;
    int tail = (raw_head + raw_len - 1 + RAW_QUEUE) % RAW_QUEUE;
    /* Axis samples and continuous gesture updates coalesce while unread. */
    if (raw_len && e.kind == POINTER_RAW_TABLET_AXIS && raw_queue[tail].kind == e.kind) {
        raw_queue[tail] = e;
        raw_wake = 1;
        return;
    }
    if (raw_len && (e.kind == POINTER_RAW_GESTURE_PINCH || e.kind == POINTER_RAW_GESTURE_SWIPE) &&
        e.gesture_phase == SCROLL_UPDATE && raw_queue[tail].kind == e.kind &&
        raw_queue[tail].gesture_phase == SCROLL_UPDATE && raw_queue[tail].gesture_fingers == e.gesture_fingers) {
        raw_queue[tail].dx += e.dx;
        raw_queue[tail].dy += e.dy;
        raw_queue[tail].angle += e.angle;
        raw_queue[tail].scale = e.scale;
        raw_wake = 1;
        return;
    }
    if (raw_len == RAW_QUEUE) {
        /* Shed oldest tablet axis or gesture update, else oldest move-only touch frame. */
        int start = -1, count = 0, frame = 0, moves = 0;
        for (int i = 0; i < raw_len; i++) {
            const struct pointer_raw_event *q = &raw_queue[(raw_head + i) % RAW_QUEUE];
            if (q->kind == POINTER_RAW_TABLET_AXIS ||
                ((q->kind == POINTER_RAW_GESTURE_PINCH || q->kind == POINTER_RAW_GESTURE_SWIPE) &&
                 q->gesture_phase == SCROLL_UPDATE)) { start = i; count = 1; break; }
            if (q->kind == POINTER_RAW_TOUCH_FRAME) {
                if (start < 0 && moves > 0 && moves == i - frame) { start = frame; count = i + 1 - frame; }
                frame = i + 1; moves = 0;
            } else if (q->kind == POINTER_RAW_TOUCH_MOVE) moves++;
        }
        if (start < 0) { /* Only non-droppable transitions remain. */
            raw_reset(1);
            return;
        }
        for (int i = start; i + count < raw_len; i++)
            raw_queue[(raw_head + i) % RAW_QUEUE] = raw_queue[(raw_head + i + count) % RAW_QUEUE];
        raw_len -= count;
    }
    raw_queue[(raw_head + raw_len++) % RAW_QUEUE] = e;
    raw_wake = 1;
}

int pointer_raw_direct(int on)
{
    int old = raw_direct;
    raw_direct = on & (POINTER_RAW_TOUCH | POINTER_RAW_TABLET | POINTER_RAW_GESTURE);
    raw_reset(0);
    if ((old ^ raw_direct) & POINTER_RAW_TOUCH) touch_reset();
#ifdef CONFIG_LIBINPUT
    if ((old ^ raw_direct) & POINTER_RAW_GESTURE) {
        tp_obs_sync_all();
        rearm_timer();
    }
#endif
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

__attribute__((unused))
static void raw_touch_event(enum pointer_raw_kind kind, int32_t slot, double x, double y,
                                   double xmm, double ymm, int ax, int ay, int w, int h)
{
    if (!(raw_direct & POINTER_RAW_TOUCH)) return;
    raw_push((struct pointer_raw_event){ .kind = kind, .slot = slot, .xmm = xmm, .ymm = ymm }, x, y, ax, ay, w, h);
}

/* Apply the tablet transition before queuing the tool and its new button state. */
__attribute__((unused))
static void raw_tablet_push(struct pointer_raw_event e, enum pointer_tablet_tool tool, uint64_t serial,
                            uint64_t tool_id, uint32_t caps, double x, double y, int ax, int ay, int w, int h)
{
    if (!(raw_direct & POINTER_RAW_TABLET)) return;
    if (e.kind == POINTER_RAW_TABLET_PROXIMITY && !e.proximity_in) raw_tablet_buttons = 0;
    if (e.kind == POINTER_RAW_TABLET_TIP || e.kind == POINTER_RAW_TABLET_BUTTON) {
        int tip = e.kind == POINTER_RAW_TABLET_TIP;
        uint32_t code = tip ? BTN_TOUCH : e.button;
        uint32_t mask = code == BTN_TOUCH ? 1u << 0 : code == BTN_STYLUS ? 1u << 1 :
                        code == BTN_STYLUS2 ? 1u << 2 : code == BTN_STYLUS3 ? 1u << 3 : 0;
        int pressed = tip ? e.tip_down : e.button_state;
        raw_tablet_buttons = pressed ? raw_tablet_buttons | mask : raw_tablet_buttons & ~mask;
    }
    e.slot = -1; e.tool = tool; e.serial = serial; e.tool_id = tool_id;
    e.caps = caps; e.buttons = raw_tablet_buttons;
    raw_push(e, x, y, ax, ay, w, h);
}

__attribute__((unused))
static void raw_gesture_push(enum pointer_raw_kind kind, int fingers, int phase, int count,
                             double scale, double angle, double dx, double dy)
{
    if (!(raw_direct & POINTER_RAW_GESTURE)) return;
    raw_push((struct pointer_raw_event){ .kind = kind, .slot = -1, .gesture_fingers = fingers,
        .gesture_phase = phase, .gesture_count = count, .scale = scale, .angle = angle, .dx = dx, .dy = dy },
        px, py, 0, 0, 0, 0);
}

__attribute__((unused))
static void tp_obs_flush_pending(struct tp_obs *tp, int emit)
{
    if (!tp->pending_fingers) return;
    if (emit && (tp->pending_fingers > 2 || tp->pending_count > 1 || tp->tap_enabled))
        raw_gesture_push(POINTER_RAW_GESTURE_TAP, tp->pending_fingers, 0, tp->pending_count, 0, 0, 0, 0);
    tp->pending_fingers = tp->pending_count = 0;
    tp->pending_until = 0;
}

__attribute__((unused))
static void tp_obs_five_end(struct tp_obs *tp, int phase)
{
    if (tp->five_state == TP_FIVE_HOLD) raw_gesture_push(POINTER_RAW_GESTURE_HOLD, 5, phase, 0, 0, 0, 0, 0);
    else if (tp->five_state == TP_FIVE_PINCH)
        raw_gesture_push(POINTER_RAW_GESTURE_PINCH, 5, phase, 0, tp->five_scale, 0, 0, 0);
    else if (tp->five_state == TP_FIVE_SWIPE) raw_gesture_push(POINTER_RAW_GESTURE_SWIPE, 5, phase, 0, 0, 0, 0, 0);
    tp->five_state = TP_FIVE_NONE;
    tp->five_mask = 0;
}

__attribute__((unused))
static void tp_obs_timer(struct tp_obs *tp, double now)
{
    if (tp->pending_fingers && now >= tp->pending_until) tp_obs_flush_pending(tp, 1);
    if (tp->five_state == TP_FIVE_PENDING && now >= tp->five_start + TP_FIVE_HOLD_S) {
        tp->five_state = TP_FIVE_HOLD;
        tp->tap_peak = -1;
        raw_gesture_push(POINTER_RAW_GESTURE_HOLD, 5, SCROLL_BEGIN, 0, 0, 0, 0, 0);
    }
}

/* Evaluate one SYN_REPORT on a passive touchpad observer: O(active <= 5) integer
 * work for 1..4 fingers (libinput owns pointer, scroll, 2..4fg pinch/swipe/hold);
 * floating-point geometry runs only for 5 simultaneous contacts. */
__attribute__((unused))
static void tp_obs_sync(struct tp_obs *tp, double now)
{
    int prev = tp->active, active = 0, first_x = 0, second_x = 0, first_y = 0, second_y = 0;
    double max_move = 0;
    for (int i = 0; i < TP_SLOTS; i++) {
        if (!tp->slots[i].active) continue;
        if (tp->slots[i].need_start) {
            tp->slots[i].sx = tp->slots[i].x;
            tp->slots[i].sy = tp->slots[i].y;
            tp->slots[i].need_start = 0;
        }
        if (active == 0) { first_x = tp->slots[i].x; first_y = tp->slots[i].y; }
        else if (active == 1) { second_x = tp->slots[i].x; second_y = tp->slots[i].y; }
        if (tp->tap_peak >= 0) {
            double mx = (tp->slots[i].x - tp->slots[i].sx) / tp->res_x;
            double my = (tp->slots[i].y - tp->slots[i].sy) / tp->res_y;
            double d = mx * mx + my * my;
            if (d > max_move) max_move = d;
        }
        active++;
    }
    tp->active = active;

    /* 3..5-finger ClickPad surface press (separate from 1/2-finger buttons). */
    if (tp->phys_left_changed) {
        tp->phys_left_changed = 0;
        if (tp->phys_left && active >= 3) {
            tp_obs_flush_pending(tp, 0);
            tp_obs_five_end(tp, SCROLL_CANCEL);
            tp->tap_peak = -1;
            tp->press_fingers = active > 5 ? 5 : active;
            tp->press_latch = 1;
            raw_gesture_push(POINTER_RAW_GESTURE_PRESS, tp->press_fingers, 0, 1, 0, 0, 0, 0);
        } else if (!tp->phys_left && tp->press_fingers >= 3) {
            raw_gesture_push(POINTER_RAW_GESTURE_PRESS, tp->press_fingers, 0, 0, 0, 0, 0, 0);
            tp->press_fingers = 0;
        }
    }
    int any_phys = tp->phys_left || tp->phys_right || tp->phys_middle;
    if (any_phys) tp->tap_peak = -1;

    /* Physical starting edge for 2-finger scroll (e.g. right-edge Notification Center). */
    if (prev < 2 && active == 2) {
        double span_x = (double)(tp->max_x - tp->min_x), span_y = (double)(tp->max_y - tp->min_y);
        double x0 = (first_x - tp->min_x) / span_x, x1 = (second_x - tp->min_x) / span_x;
        double y0 = (first_y - tp->min_y) / span_y, y1 = (second_y - tp->min_y) / span_y;
        double avg_x = 0.5 * (x0 + x1), avg_y = 0.5 * (y0 + y1);
        double min_nx = x0 < x1 ? x0 : x1, max_nx = x0 > x1 ? x0 : x1;
        double min_ny = y0 < y1 ? y0 : y1, max_ny = y0 > y1 ? y0 : y1;
        tp->start_edge = (max_nx >= 0.90 && avg_x >= 0.82) ? POINTER_EDGE_RIGHT :
                         (min_nx <= 0.10 && avg_x <= 0.18) ? POINTER_EDGE_LEFT :
                         (min_ny <= 0.10 && avg_y <= 0.18) ? POINTER_EDGE_TOP :
                         (max_ny >= 0.90 && avg_y >= 0.82) ? POINTER_EDGE_BOTTOM : POINTER_EDGE_NONE;
    } else if (active == 0) tp->start_edge = POINTER_EDGE_NONE;

    /* Multi-finger touch taps (2..5 fingers, independent of physical buttons). */
    if (prev == 0 && active > 0) {
        tp->tap_start = now;
        tp->tap_peak = any_phys ? -1 : (active > 5 ? 5 : active);
        if (tp->pending_fingers && (now > tp->pending_until || active > tp->pending_fingers))
            tp_obs_flush_pending(tp, 1);
    }
    if (active > 0 && tp->tap_peak >= 0) {
        if (active > tp->tap_peak) tp->tap_peak = active > 5 ? 5 : active;
        if (now - tp->tap_start > TP_TAP_S || max_move > TP_TAP_SLOP_MM * TP_TAP_SLOP_MM) {
            tp->tap_peak = -1;
            if (tp->pending_fingers) tp_obs_flush_pending(tp, 1);
        }
    }
    if (prev > 0 && active == 0) {
        if (tp->tap_peak >= 2 && tp->tap_peak <= 5 && now - tp->tap_start <= TP_TAP_S) {
            int f = tp->tap_peak;
            if (f <= 3) {
                if (tp->pending_fingers == f && now <= tp->pending_until) {
                    tp->pending_count++;
                    tp_obs_flush_pending(tp, 1);
                } else {
                    tp_obs_flush_pending(tp, 1);
                    tp->pending_fingers = f;
                    tp->pending_count = 1;
                    tp->pending_until = now + TP_DOUBLE_TAP_S;
                }
            } else {
                tp_obs_flush_pending(tp, 1);
                raw_gesture_push(POINTER_RAW_GESTURE_TAP, f, 0, 1, 0, 0, 0, 0);
            }
        } else if (tp->tap_peak == 1 && tp->pending_fingers) tp_obs_flush_pending(tp, 1);
        tp->tap_peak = 0;
    }

    /* 5-finger hold / pinch / swipe (libinput stops at <= 4 fingers). */
    if (active >= 5 && !any_phys) {
        double cx = 0, cy = 0, r = 0, cur_x[TP_SLOTS], cur_y[TP_SLOTS];
        unsigned mask = 0;
        for (int i = 0; i < TP_SLOTS; i++) {
            if (!tp->slots[i].active) continue;
            cur_x[i] = tp->slots[i].x / tp->res_x;
            cur_y[i] = tp->slots[i].y / tp->res_y;
            cx += cur_x[i]; cy += cur_y[i];
            mask |= 1u << i;
        }
        cx /= active; cy /= active;
        for (int i = 0; i < TP_SLOTS; i++)
            if (mask & (1u << i)) r += hypot(cur_x[i] - cx, cur_y[i] - cy);
        r /= active;
        double da = 0;
        int nrot = 0;
        if (tp->five_mask) {
            for (int i = 0; i < TP_SLOTS; i++) {
                if (!(mask & tp->five_mask & (1u << i))) continue;
                double ax = tp->five_px[i] - tp->five_cx, ay = tp->five_py[i] - tp->five_cy;
                double bx = cur_x[i] - cx, by = cur_y[i] - cy;
                if (ax * ax + ay * ay < 1.0 || bx * bx + by * by < 1.0) continue;
                da += atan2(ax * by - ay * bx, ax * bx + ay * by) * (180.0 / 3.14159265358979323846);
                nrot++;
            }
            if (nrot) da /= nrot;
        }
        if (tp->five_state == TP_FIVE_NONE) {
            tp->five_state = TP_FIVE_PENDING;
            tp->five_start = now;
            tp->five_cx = cx; tp->five_cy = cy;
            tp->five_r0 = r > 1.0 ? r : 1.0;
            tp->five_scale = 1.0;
            memcpy(tp->five_px, cur_x, sizeof cur_x);
            memcpy(tp->five_py, cur_y, sizeof cur_y);
            tp->five_mask = mask;
        } else if (tp->five_state == TP_FIVE_PENDING || tp->five_state == TP_FIVE_HOLD) {
            double scale = fmax(0.01, fmin(100.0, r / tp->five_r0));
            double dmove = hypot(cx - tp->five_cx, cy - tp->five_cy);
            double dx = (cx - tp->five_cx) * TP_MM_UNITS, dy = (cy - tp->five_cy) * TP_MM_UNITS;
            if (fabs(r - tp->five_r0) >= TP_FIVE_MOVE_MM || fabs(scale - 1.0) >= TP_FIVE_SCALE_MIN ||
                fabs(da) >= TP_FIVE_ANGLE_DEG) {
                if (tp->five_state == TP_FIVE_HOLD)
                    raw_gesture_push(POINTER_RAW_GESTURE_HOLD, 5, SCROLL_CANCEL, 0, 0, 0, 0, 0);
                tp->five_state = TP_FIVE_PINCH;
                tp->five_scale = scale;
                tp->tap_peak = -1;
                raw_gesture_push(POINTER_RAW_GESTURE_PINCH, 5, SCROLL_BEGIN, 0, 1.0, 0, 0, 0);
                raw_gesture_push(POINTER_RAW_GESTURE_PINCH, 5, SCROLL_UPDATE, 0, scale, da, dx, dy);
                tp->five_cx = cx; tp->five_cy = cy;
                memcpy(tp->five_px, cur_x, sizeof cur_x);
                memcpy(tp->five_py, cur_y, sizeof cur_y);
                tp->five_mask = mask;
            } else if (dmove >= TP_FIVE_MOVE_MM) {
                if (tp->five_state == TP_FIVE_HOLD)
                    raw_gesture_push(POINTER_RAW_GESTURE_HOLD, 5, SCROLL_CANCEL, 0, 0, 0, 0, 0);
                tp->five_state = TP_FIVE_SWIPE;
                tp->tap_peak = -1;
                raw_gesture_push(POINTER_RAW_GESTURE_SWIPE, 5, SCROLL_BEGIN, 0, 0, 0, 0, 0);
                raw_gesture_push(POINTER_RAW_GESTURE_SWIPE, 5, SCROLL_UPDATE, 0, 0, 0, dx, dy);
                tp->five_cx = cx; tp->five_cy = cy;
                memcpy(tp->five_px, cur_x, sizeof cur_x);
                memcpy(tp->five_py, cur_y, sizeof cur_y);
                tp->five_mask = mask;
            }
        } else {
            double dx = (cx - tp->five_cx) * TP_MM_UNITS, dy = (cy - tp->five_cy) * TP_MM_UNITS;
            if (tp->five_state == TP_FIVE_PINCH) {
                double scale = fmax(0.01, fmin(100.0, r / tp->five_r0));
                if (dx != 0 || dy != 0 || da != 0 || fabs(scale - tp->five_scale) > 1e-4)
                    raw_gesture_push(POINTER_RAW_GESTURE_PINCH, 5, SCROLL_UPDATE, 0, scale, da, dx, dy);
                tp->five_scale = scale;
            } else if (dx != 0 || dy != 0)
                raw_gesture_push(POINTER_RAW_GESTURE_SWIPE, 5, SCROLL_UPDATE, 0, 0, 0, dx, dy);
            tp->five_cx = cx; tp->five_cy = cy;
            memcpy(tp->five_px, cur_x, sizeof cur_x);
            memcpy(tp->five_py, cur_y, sizeof cur_y);
            tp->five_mask = mask;
        }
    } else if (tp->five_state != TP_FIVE_NONE) {
        tp_obs_five_end(tp, any_phys ? SCROLL_CANCEL : SCROLL_END);
    }
    rearm_timer();
}

__attribute__((unused))
static void tp_obs_feed(struct tp_obs *tp, const struct input_event *ev, double now)
{
    if (ev->type == EV_ABS) {
        if (ev->code == ABS_MT_SLOT) tp->cur_slot = ev->value;
        else if (tp->cur_slot >= 0 && tp->cur_slot < TP_SLOTS) {
            struct tp_slot *sl = &tp->slots[tp->cur_slot];
            if (ev->code == ABS_MT_TRACKING_ID) {
                if (ev->value >= 0) {
                    if (!sl->active) sl->need_start = 1;
                    sl->active = 1;
                } else { sl->active = 0; sl->need_start = 0; }
            } else if (ev->code == ABS_MT_POSITION_X) sl->x = ev->value;
            else if (ev->code == ABS_MT_POSITION_Y) sl->y = ev->value;
        }
    } else if (ev->type == EV_KEY) {
        if (ev->code == BTN_LEFT) {
            int down = !!ev->value;
            if (down != tp->phys_left) { tp->phys_left = down; tp->phys_left_changed = 1; }
            if (down) tp->phys_latch = 1;
        } else if (ev->code == BTN_RIGHT) {
            tp->phys_right = !!ev->value;
            if (tp->phys_right) tp->phys_latch = 1;
        } else if (ev->code == BTN_MIDDLE) {
            tp->phys_middle = !!ev->value;
            if (tp->phys_middle) tp->phys_latch = 1;
        }
    } else if (ev->type == EV_SYN) {
        if (ev->code == SYN_REPORT) tp_obs_sync(tp, now);
        else if (ev->code == SYN_DROPPED) {
            tp_obs_flush_pending(tp, 0);
            tp_obs_five_end(tp, SCROLL_CANCEL);
            if (tp->press_fingers >= 3) {
                raw_gesture_push(POINTER_RAW_GESTURE_PRESS, tp->press_fingers, 0, 0, 0, 0, 0, 0);
                tp->press_fingers = 0;
            }
            memset(tp->slots, 0, sizeof tp->slots);
            tp->active = tp->start_edge = tp->tap_peak = 0;
            tp->phys_left = tp->phys_right = tp->phys_middle = tp->phys_left_changed = 0;
            if (tp->fd >= 0) {
                struct input_absinfo ai;
                if (ioctl(tp->fd, EVIOCGABS(ABS_MT_SLOT), &ai) == 0) tp->cur_slot = ai.value;
            }
            rearm_timer();
        }
    }
}

/* The cursor is shown while a mouse is there or a pen near, but not after a
 * touch until a mouse moves again. */
static void show_cursor(void)
{
    screen_cursor_visible(!away && !touch_hid && (nmice > 0 || pen_near));
}

/* The screen the pointer is on, framed when there are several. */
static void pointer_hover(void)
{
    if (screen_desk_count() <= 1) return;
    screen_hover(away || nmice == 0 ? -1 : screen_is_extended() ? screen_output_at((int)px, (int)py, NULL, NULL) : 0);
}

/* What absolute devices (touch screens, pens, absolute mice) point at, at
 * (*x, *y) and *w by *h: the picture, or when extended the first output (the
 * internal panel) in desktop coordinates, its native pixels over its scale,
 * whatever output is drawn on. *transform (optional) receives that output's
 * wl_output transform (0..3) so normalized device coordinates turn to match. */
static void absolute_area(int *x, int *y, int *w, int *h, int *transform)
{
    struct screen_output o;
    int got = screen_output_get(0, &o) == 0;
    if (transform) *transform = got ? (o.transform & 3) : 0;
    *x = *y = 0;
    if (got && screen_is_extended()) {
        *x = o.x; *y = o.y; *w = o.width; *h = o.height;
    } else if (got) {
        *w = o.pixel_width; *h = o.pixel_height;
    } else {
        screen_pixels(w, h);
    }
}

/* The pointer kept on this program's screens: the picture, or when extended
 * the outputs, moved only if its pixel is off them, so that motions of less
 * than a pixel add up. */
static void keep_on_screen(void)
{
    int x = (int)px, y = (int)py, w, h;
    if (screen_is_extended()) {
        screen_output_project(&x, &y);
        if (x != (int)px) px = x;
        if (y != (int)py) py = y;
    } else {
        absolute_area(&x, &y, &w, &h, NULL);
        px = px < 0 || w < 1 ? 0 : px > w - 1 ? w - 1 : px;
        py = py < 0 || h < 1 ? 0 : py > h - 1 ? h - 1 : py;
    }
}

/* Map normalized device coordinates (nx, ny in [0, 1]) through the target
 * output's transform before scaling into its area (ax, ay, w, h). */
__attribute__((unused))
static void absolute_map_norm(double nx, double ny, int ax, int ay, int w, int h, int transform,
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
static void moved_delta(double dx, double dy)
{
    int gx, gy;
    if (away) return;
    if (touch_hid) { touch_hid = 0; show_cursor(); }
    int crossing = !held && screen_desk_count() > 1 && screen_desk_project(1, (int)px, (int)py, &gx, &gy) == 0 &&
                   screen_desk_foreign(gx, gy);
    keep_on_screen();
    if (crossing) {
        /* Process 1 hands the devices to the other program. */
        char x[16], y[16];
        snprintf(x, sizeof x, "%d", gx);
        snprintf(y, sizeof y, "%d", gy);
        const char *const fields[] = { "pointer-leave", x, y, NULL };
        if (control_fd() >= 0 && control_send_fields(control_fd(), fields) >= 0) {
            scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
            away = 1;
            show_cursor();
            screen_hover(-1);
        }
        return;
    }
    int ix = (int)px, iy = (int)py;
    cursor_move_to(ix, iy);
    pointer_hover();
    if ((osk_mouse_grab & 1u) && screen_osk_pointer) {
        screen_osk_pointer(SCREEN_OSK_MOVE, OSK_MOUSE_SLOT, ix, iy);
        return;
    }
    if (!raw_direct && screen_osk_pointer && screen_osk_pointer(SCREEN_OSK_HOVER, OSK_MOUSE_SLOT, ix, iy)) return;
    push((struct pointer_event){ .x = ix, .y = iy, .dx = dx, .dy = dy });
}

/* The array index is the bit in held, in cancelled-release order. */
static const int pointer_buttons[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };

/* A press or release of an evdev button code; a second press within slack
 * pixels of the first (and soon) is a double click. */
static void press(int code, int pressed, int slack)
{
    size_t i = 0;
    while (i < sizeof pointer_buttons / sizeof *pointer_buttons && pointer_buttons[i] != code) i++;
    if (i == sizeof pointer_buttons / sizeof *pointer_buttons) return;
    int mask = 1 << i;
    /* A release received after ownership was lost has no matching press. */
    if (!pressed && !(held & mask)) return;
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

void pointer_window_button(int code, int pressed)
{
    /* A press the direct overlays take keeps its matching release. */
    if (!raw_direct && screen_osk_pointer) {
        int x = (int)px, y = (int)py;
        uint32_t grab = code == BTN_LEFT ? 1u : code == BTN_MIDDLE ? 2u : 0;
        if (pressed) {
            if (code == BTN_RIGHT && screen_osk_pointer(SCREEN_OSK_HOVER, OSK_MOUSE_SLOT, x, y)) return;
            if (grab && screen_osk_pointer(code == BTN_LEFT ? SCREEN_OSK_DOWN : SCREEN_OSK_MIDDLE, OSK_MOUSE_SLOT, x, y)) {
                osk_mouse_grab |= grab;
                return;
            }
        } else if (osk_mouse_grab & grab) {
            osk_mouse_grab &= ~grab;
            if (code == BTN_LEFT) screen_osk_pointer(SCREEN_OSK_UP, OSK_MOUSE_SLOT, x, y);
            return;
        }
    }
    press(code, pressed, 4 * (int)(screen_scale() + 0.5));
}

/* Scrolling, in wheel steps positive down, as libinput gives it. */
static void scroll(double v, double h)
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
__attribute__((unused))
static void scroll_input(int source, double v, double h, int axes, void *device)
{
    if (v != 0 || h != 0) scroll_step(SCROLL_BEGIN, source, 0, (int)px, (int)py, device);
    else if (source != scroll_source || device != scroll_device) return;
    int active = (v != 0 ? 1 : 0) | (h != 0 ? 2 : 0);
    scroll_axes = (scroll_axes & ~(axes & 3)) | (active & axes);
    scroll(v, h);
    if (source != SCROLL_WHEEL && !scroll_axes) scroll_step(SCROLL_END, SCROLL_NONE, 0, 0, 0, NULL);
}

/* Single shared timerfd armed only for the earliest active deadline
 * (touchscreen hold, 2/3-finger tap window, or 5-finger hold): 0 wakeups at rest. */
static void rearm_timer(void)
{
    if (timer_fd < 0) return;
    double earliest = touch_hold_at;
    for (size_t i = 0; i < ndevices; i++) {
        const struct tp_obs *tp = &devices[i].tp;
        if (tp->fd < 0) continue;
        if (tp->pending_fingers && (earliest <= 0 || tp->pending_until < earliest)) earliest = tp->pending_until;
        if (tp->five_state == TP_FIVE_PENDING) {
            double at = tp->five_start + TP_FIVE_HOLD_S;
            if (earliest <= 0 || at < earliest) earliest = at;
        }
    }
    if (earliest <= 0) {
        timer_target = 0;
        if (!timer_armed) return;
        struct itimerspec t = { 0 };
        timerfd_settime(timer_fd, 0, &t, NULL);
        timer_armed = 0;
        return;
    }
    timer_target = earliest;
    double delay = earliest - base_monotonic();
    if (delay < 0.001) delay = 0.001;
    struct itimerspec t = { .it_value = { .tv_sec = (time_t)delay, .tv_nsec = (long)((delay - (time_t)delay) * 1e9) } };
    if (!t.it_value.tv_sec && !t.it_value.tv_nsec) t.it_value.tv_nsec = 1000000L;
    timerfd_settime(timer_fd, 0, &t, NULL);
    timer_armed = 1;
}

/* 400 ms is a human gesture threshold, matching foot's long-press-delay
 * and the usual touch long press. */
static void arm_hold(int on)
{
    touch_hold_at = on ? base_monotonic() + 0.4 : 0;
    rearm_timer();
}

static void touch_timer(void)
{
    if (touch_state != TOUCH_PENDING) return;
    touch_state = TOUCH_HELD;
    touch_tap_drag = 0;
}

#if !defined(CONFIG_LIBINPUT) && !defined(CONFIG_WAYLAND)
static
#endif
void pointer_drain_touch_timer(void)
{
    if (!timer_armed || timer_fd < 0) return;
    uint64_t expired;
    if (read(timer_fd, &expired, sizeof expired) == (ssize_t)sizeof expired) {
        timer_armed = 0;
        double now = base_monotonic();
        if (timer_target > now) now = timer_target;
        timer_target = 0;
        if (touch_hold_at > 0 && now >= touch_hold_at) {
            touch_hold_at = 0;
            touch_timer();
        }
        for (size_t i = 0; i < ndevices; i++)
            if (devices[i].tp.fd >= 0) tp_obs_timer(&devices[i].tp, now);
        rearm_timer();
    }
}

/* The pair's centre in canvas pixels and its separation in millimetres. */
static double touch_pair(double *x, double *y)
{
    const struct touch *a = &touches[touch_first], *b = &touches[touch_second];
    double dx = a->xmm - b->xmm, dy = a->ymm - b->ymm;
    *x = (a->x + b->x) / 2;
    *y = (a->y + b->y) / 2;
    return sqrt(dx * dx + dy * dy);
}

static void emit_pinch(int x, int y, double metric, int touchpad)
{
    if (touchpad) scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
    if (!(pinch_last > 0)) return;
    double scale = metric / pinch_last;
    if (fabs(scale - 1) >= PINCH_STEP) {
        push((struct pointer_event){ .x = x, .y = y, .gesture = GESTURE_PINCH, .scale = scale });
        pinch_last = metric;
    }
}

__attribute__((unused))
static void touch_down(int slot, double x, double y, double xmm, double ymm)
{
    if (slot < 0 || slot >= TOUCHES) return;
    int grabbed = touch_state != TOUCH_DRAG && !raw_direct && screen_osk_pointer && slot < 32 &&
                  screen_osk_pointer(SCREEN_OSK_DOWN, slot, (int)x, (int)y);
    struct touch contact = { 1, x, y, xmm, ymm };
    if (grabbed) osk_touch_slots |= 1u << slot;
    else touches[slot] = contact;
    if (!touch_hid) { touch_hid = 1; show_cursor(); }
    if (grabbed) return;
    if (touch_state == TOUCH_IDLE) {
        int slack = (int)(DOUBLE_TAP_MM * touch_ppmm);
        touch_state = TOUCH_PENDING;
        touch_tap_drag = click_button == BTN_LEFT && click_count == 1 &&
                         base_monotonic() - click_at < CLICK_S &&
                         abs((int)x - click_x) <= slack && abs((int)y - click_y) <= slack;
        touch_first = slot;
        touch_origin = contact;
        cell_at((int)x, (int)y, &touch_col, &touch_row);
        arm_hold(1);
        return;
    }
    if (slot == touch_first || touch_state == TOUCH_DRAG || touch_state == TOUCH_DONE ||
        (touch_state == TOUCH_TWO && slot == touch_second)) return;
    if (scroll_source == SCROLL_TOUCH) scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
    if (touch_state == TOUCH_TWO) {
        touch_state = TOUCH_DONE;
        return;
    }
    touch_state = TOUCH_TWO;
    touch_tap_drag = 0;
    touch_second = slot;
    pinch_last = touch_pair(&x, &y);
    cell_at((int)x, (int)y, &touch_col, &touch_row);
    arm_hold(0);
}

static void touch_step(int up, int slot, double x, double y, double xmm, double ymm)
{
    if (slot < 0 || slot >= TOUCHES) return;
    if ((up || !raw_direct) && slot < 32 && (osk_touch_slots & (1u << slot))) {
        if (up) osk_touch_slots &= ~(1u << slot);
        if (screen_osk_pointer) screen_osk_pointer(up ? SCREEN_OSK_UP : SCREEN_OSK_MOVE, slot, (int)x, (int)y);
        return;
    }
    if (!touches[slot].down) return;
    if (!up) touches[slot] = (struct touch){ 1, x, y, xmm, ymm };
    /* The hold timer and an input event can both be ready in one wakeup. */
    if (touch_state == TOUCH_PENDING) pointer_drain_touch_timer();
    if (up) {
        touches[slot].down = 0;
        if (touch_state == TOUCH_TWO) {
            if (scroll_source == SCROLL_TOUCH) scroll_step(SCROLL_END, SCROLL_NONE, 0, 0, 0, NULL);
            touch_state = TOUCH_DONE; /* no tap on the other lift */
        } else if (slot == touch_first) {
            switch (touch_state) {
            case TOUCH_PENDING:
            case TOUCH_HELD: {
                int code = touch_state == TOUCH_PENDING ? BTN_LEFT : BTN_RIGHT;
                if (touch_state == TOUCH_PENDING) { arm_hold(0); touch_tap_drag = 0; }
                /* Click where the touch began; double taps use physical distance. */
                int slack = (int)(DOUBLE_TAP_MM * touch_ppmm);
                px = touch_origin.x; py = touch_origin.y;
                cursor_move_to((int)px, (int)py);
                press(code, 1, slack);
                press(code, 0, slack);
                break;
            }
            case TOUCH_DRAG:
                press(BTN_LEFT, 0, 0);
                click_count = 0; /* a completed drag is not a tap */
                touch_state = TOUCH_DONE;
                break;
            case TOUCH_SCROLL:
                if (scroll_source == SCROLL_TOUCH) scroll_step(SCROLL_END, SCROLL_NONE, 0, 0, 0, NULL);
                break;
            default: break;
            }
        }
        for (int i = 0; i < TOUCHES; i++) if (touches[i].down) return;
        touch_state = TOUCH_IDLE;
        return;
    }
    if (slot == touch_first) {
        if (touch_state == TOUCH_DRAG) {
            px = x; py = y;
            cursor_move_to((int)px, (int)py);
            push((struct pointer_event){ .x = (int)px, .y = (int)py });
            return;
        }
        if (touch_state == TOUCH_PENDING || touch_state == TOUCH_HELD) {
            if (hypot(xmm - touch_origin.xmm, ymm - touch_origin.ymm) < SLOP_MM) return;
            if (touch_state == TOUCH_HELD || touch_tap_drag) {
                touch_state = TOUCH_DRAG;
                touch_tap_drag = 0;
                arm_hold(0);
                px = touch_origin.x; py = touch_origin.y;
                cursor_move_to((int)px, (int)py);
                click_count = 0; /* a selection drag starts with a single press */
                press(BTN_LEFT, 1, 0);
                px = x; py = y;
                cursor_move_to((int)px, (int)py);
                push((struct pointer_event){ .x = (int)px, .y = (int)py });
                return;
            }
            touch_state = TOUCH_SCROLL;
            arm_hold(0);
        }
    }
    if (touch_state == TOUCH_TWO && (slot == touch_first || slot == touch_second)) {
        double distance = touch_pair(&x, &y);
        emit_pinch((int)x, (int)y, distance, 0);
    } else if (touch_state != TOUCH_SCROLL || slot != touch_first) {
        return;
    }
    /* A wheel step for each cell crossed, reported where the touch began. */
    int col, row;
    if (cell_at((int)x, (int)y, &col, &row) < 0 || (row == touch_row && col == touch_col)) return;
    int ox = (int)touch_origin.x, oy = (int)touch_origin.y;
    scroll_step(SCROLL_BEGIN, SCROLL_TOUCH, touch_state == TOUCH_TWO ? 2 : 1, ox, oy, NULL);
    push((struct pointer_event){ .x = ox, .y = oy,
                                 .wheel = row - touch_row, .hwheel = touch_col - col,
                                 .scroll_source = SCROLL_TOUCH, .scroll_phase = SCROLL_UPDATE,
                                 .scroll_fingers = scroll_fingers });
    touch_row = row;
    touch_col = col;
}

__attribute__((unused))
static void touch_up(int slot)
{
    touch_step(1, slot, 0, 0, 0, 0);
}

/* Cancel only this owner: mouse release and touch reset have distinct ordering. */
static void osk_cancel(uint32_t *grab)
{
    if (!*grab) return;
    *grab = 0;
    if (screen_osk_pointer) screen_osk_pointer(SCREEN_OSK_CANCEL, -1, 0, 0);
}

static void touch_reset(void)
{
    osk_cancel(&osk_touch_slots);
    if (touch_state == TOUCH_DRAG) cancel_held();
    else if (scroll_source == SCROLL_TOUCH) scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
    memset(touches, 0, sizeof touches);
    touch_state = TOUCH_IDLE;
    touch_tap_drag = 0;
    arm_hold(0);
}

/* A swipe of three or more fingers ended: up goes home (as Super+Esc), left
 * and right to the next and previous task; process 1 does it. */
__attribute__((unused))
static void swipe(int fingers, double dx, double dy)
{
    static const char *const home[] = { "home", NULL };
    static const char *const next[] = { "switch", "next", NULL }, *const prev[] = { "switch", "prev", NULL };
    if (fingers < 3 || control_fd() < 0) return;
    if (-dy > SWIPE_UNITS && -dy > fabs(dx)) control_send_fields(control_fd(), home);
    else if (fabs(dx) > SWIPE_UNITS && fabs(dx) > fabs(dy)) control_send_fields(control_fd(), dx < 0 ? next : prev);
}

#ifdef CONFIG_LIBINPUT
static struct libinput *li;
static int epoll_fd = -1;             /* libinput's fd, touchpad observers and the shared timer */
static double swipe_dx, swipe_dy;

static struct device *device_for_libinput(struct libinput_device *d)
{
    for (size_t i = 0; i < ndevices; i++)
        if (devices[i].input == d) return &devices[i];
    return NULL;
}

static int tp_scroll_edge_for(void *device)
{
    struct device *dev = device ? device_for_libinput(device) : NULL;
    if (!(raw_direct & POINTER_RAW_GESTURE) || !dev || dev->tp.fd < 0) return POINTER_EDGE_NONE;
    dev->tp.tap_peak = -1;
    tp_obs_flush_pending(&dev->tp, 0);
    return dev->tp.start_edge;
}

static void tp_obs_close(struct tp_obs *tp, int emit_cancel)
{
    if (tp->fd >= 0) {
        if (epoll_fd >= 0) epoll_ctl(epoll_fd, EPOLL_CTL_DEL, tp->fd, NULL);
        close(tp->fd);
        tp->fd = -1;
    }
    if (emit_cancel) {
        tp_obs_five_end(tp, SCROLL_CANCEL);
        if (tp->press_fingers >= 3)
            raw_gesture_push(POINTER_RAW_GESTURE_PRESS, tp->press_fingers, 0, 0, 0, 0, 0, 0);
    }
    int tap = tp->tap_enabled;
    memset(tp, 0, sizeof *tp);
    tp->fd = -1;
    tp->tap_enabled = tap;
}

static void tp_obs_close_all(int emit_cancel)
{
    for (size_t i = 0; i < ndevices; i++) tp_obs_close(&devices[i].tp, emit_cancel);
}

static void tp_obs_open(struct device *dev)
{
    if (dev->tp.fd >= 0 || dev->fd < 0 || !dev->input || away || !(raw_direct & POINTER_RAW_GESTURE)) return;
    if (!libinput_device_has_capability(dev->input, LIBINPUT_DEVICE_CAP_GESTURE) &&
        libinput_device_config_tap_get_finger_count(dev->input) <= 0) return;
    unsigned long props[INPUT_PROP_CNT / (8 * sizeof(long)) + 1] = { 0 };
    unsigned long abs[ABS_MAX / (8 * sizeof(long)) + 1] = { 0 };
    if (ioctl(dev->fd, EVIOCGPROP(sizeof props), props) < 0 ||
        base_input_bit(props, INPUT_PROP_DIRECT) || base_input_bit(props, INPUT_PROP_POINTING_STICK)) return;
    if (ioctl(dev->fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0 ||
        !base_input_bit(abs, ABS_MT_SLOT) || !base_input_bit(abs, ABS_MT_TRACKING_ID) ||
        !base_input_bit(abs, ABS_MT_POSITION_X) || !base_input_bit(abs, ABS_MT_POSITION_Y)) return;
    struct input_absinfo ax, ay, as;
    if (ioctl(dev->fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 ||
        ioctl(dev->fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0 ||
        ax.maximum <= ax.minimum || ay.maximum <= ay.minimum) return;
    int fd = open(dev->path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    if (!input_same(fd, dev->fd)) { close(fd); return; }
    int tap = dev->tp.tap_enabled;
    memset(&dev->tp, 0, sizeof dev->tp);
    dev->tp.fd = fd;
    dev->tp.tap_enabled = tap;
    dev->tp.buttonpad = base_input_bit(props, INPUT_PROP_BUTTONPAD);
    dev->tp.min_x = ax.minimum; dev->tp.max_x = ax.maximum;
    dev->tp.min_y = ay.minimum; dev->tp.max_y = ay.maximum;
    dev->tp.res_x = ax.resolution > 0 ? ax.resolution : (ax.maximum - ax.minimum) / 100.0;
    dev->tp.res_y = ay.resolution > 0 ? ay.resolution : (ay.maximum - ay.minimum) / 60.0;
    if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &as) == 0) dev->tp.cur_slot = as.value;
    if (epoll_fd >= 0) {
        struct epoll_event e = { .events = EPOLLIN, .data.fd = fd };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &e);
    }
}

static void tp_obs_sync_all(void)
{
    if (!(raw_direct & POINTER_RAW_GESTURE) || away) { tp_obs_close_all(0); return; }
    for (size_t i = 0; i < ndevices; i++) tp_obs_open(&devices[i]);
}

static void tp_obs_drain_one(struct device *dev)
{
    struct tp_obs *tp = &dev->tp;
    if (tp->fd < 0) return;
    /* Respect process 1's EVIOCREVOKE lease before reading a single byte. */
    int version;
    if (dev->fd < 0 || ioctl(dev->fd, EVIOCGVERSION, &version) < 0) {
        tp_obs_close(tp, 1);
        return;
    }
    tp->phys_latch = tp->phys_left || tp->phys_right || tp->phys_middle;
    tp->press_latch = tp->press_fingers >= 3;
    struct input_event evs[64];
    double now = 0;
    for (;;) {
        ssize_t n = read(tp->fd, evs, sizeof evs);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENODEV || errno == EIO) tp_obs_close(tp, 1);
            break;
        }
        if (n == 0) break;
        if (!now) now = base_monotonic();
        size_t count = (size_t)n / sizeof evs[0];
        for (size_t k = 0; k < count; k++) tp_obs_feed(tp, &evs[k], now);
    }
}

static void tp_obs_poll(void)
{
    if (epoll_fd < 0) {
        pointer_drain_touch_timer();
        return;
    }
    struct epoll_event ready[16];
    int n = epoll_wait(epoll_fd, ready, (int)(sizeof ready / sizeof ready[0]), 0);
    if (n <= 0) return;
    for (int k = 0; k < n; k++) {
        int fd = ready[k].data.fd;
        if (fd == timer_fd) {
            pointer_drain_touch_timer();
            continue;
        }
        if (!(raw_direct & POINTER_RAW_GESTURE)) continue;
        for (size_t i = 0; i < ndevices; i++) {
            if (devices[i].tp.fd == fd) {
                tp_obs_drain_one(&devices[i]);
                break;
            }
        }
    }
}
#else
static int tp_scroll_edge_for(void *device) { (void)device; return POINTER_EDGE_NONE; }
#endif

#ifdef CONFIG_LIBINPUT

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
 * and middle_button_scroll ("auto", "on", "off"). A scroll setting is the
 * libinput method it asks for, or -1 for libinput's own choice ("auto", and
 * "circular", which its quirks turn on). */
struct pointer_settings {
    double accel;
    int tap, pointing, touchpad_scroll, touchpad_scroll_set, middle_scroll;
};

static void on_setting(const char *name, const char *value, void *arg)
{
    struct pointer_settings *s = arg;
    if (strcmp(name, "pointer_accel") == 0) s->accel = strtod(value, NULL);
    else if (strcmp(name, "touchpad_clicks") == 0) {
        s->pointing = strcmp(value, "pointing") == 0;
        s->tap = !s->pointing && strcmp(value, "press") != 0;
    } else if (strcmp(name, "touchpad_scroll") == 0) {
        s->touchpad_scroll_set = 1;
        s->touchpad_scroll = strcmp(value, "twofinger") == 0 ? LIBINPUT_CONFIG_SCROLL_2FG :
                             strcmp(value, "edge") == 0 ? LIBINPUT_CONFIG_SCROLL_EDGE :
                             strcmp(value, "none") == 0 ? LIBINPUT_CONFIG_SCROLL_NO_SCROLL : -1;
    } else if (strcmp(name, "touchpad_circular") == 0 && !s->touchpad_scroll_set) {
        s->touchpad_scroll = strcmp(value, "0") == 0 ? LIBINPUT_CONFIG_SCROLL_2FG : -1;
    } else if (strcmp(name, "middle_button_scroll") == 0) {
        s->middle_scroll = strcmp(value, "on") == 0 ? LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN :
                           strcmp(value, "off") == 0 ? LIBINPUT_CONFIG_SCROLL_NO_SCROLL : -1;
    }
}

/* libinput gives no position for lift or cancellation: use the last contact. */
static void raw_touch_end(enum pointer_raw_kind kind, int slot, int ax, int ay, int w, int h)
{
    struct touch *t = &touches[slot];
    raw_touch_event(kind, slot, t->x, t->y, t->xmm, t->ymm, ax, ay, w, h);
    t->down = 0;
}

/* Absolute devices share the target output and its transform. */
static void handle_absolute(struct libinput_event *ev, enum libinput_event_type type)
{
    int ax, ay, w, h, tr;
    absolute_area(&ax, &ay, &w, &h, &tr);
    struct libinput_event_touch *touch = NULL;
    struct libinput_event_tablet_tool *pen = NULL;
    double nx, ny, x, y;
    if (type == LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE) {
        struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
        nx = libinput_event_pointer_get_absolute_x_transformed(p, 1);
        ny = libinput_event_pointer_get_absolute_y_transformed(p, 1);
    } else if (type == LIBINPUT_EVENT_TOUCH_DOWN || type == LIBINPUT_EVENT_TOUCH_MOTION) {
        touch = libinput_event_get_touch_event(ev);
        nx = libinput_event_touch_get_x_transformed(touch, 1);
        ny = libinput_event_touch_get_y_transformed(touch, 1);
    } else {
        pen = libinput_event_get_tablet_tool_event(ev);
        nx = libinput_event_tablet_tool_get_x_transformed(pen, 1);
        ny = libinput_event_tablet_tool_get_y_transformed(pen, 1);
    }
    absolute_map_norm(nx, ny, ax, ay, w, h, tr, &x, &y);
    if (touch) {
        int slot = libinput_event_touch_get_seat_slot(touch);
        double xmm = libinput_event_touch_get_x(touch), ymm = libinput_event_touch_get_y(touch);
        int down = type == LIBINPUT_EVENT_TOUCH_DOWN;
        /* The picture's width spans the screen's other side when turned 90 or 270. */
        if (down && touch_state == TOUCH_IDLE && touch_w_mm > 0)
            touch_ppmm = w / ((tr & 1) ? touch_h_mm : touch_w_mm);
        if (raw_direct & POINTER_RAW_TOUCH) {
            /* Suppress palm touches while the stylus is near or has just left. */
            if (pen_near || (pen_out_at > 0 && base_monotonic() - pen_out_at < PALM_GRACE_S)) return;
            raw_touch_event(down ? POINTER_RAW_TOUCH_DOWN : POINTER_RAW_TOUCH_MOVE,
                            slot, x, y, xmm, ymm, ax, ay, w, h);
            if (slot >= 0 && slot < TOUCHES) touches[slot] = (struct touch){ 1, x, y, xmm, ymm };
            if (!touch_hid) { touch_hid = 1; show_cursor(); }
        } else {
            if (down) touch_down(slot, x, y, xmm, ymm);
            else touch_step(0, slot, x, y, xmm, ymm);
        }
        return;
    }
    if (type == LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY) {
        pen_near = libinput_event_tablet_tool_get_proximity_state(pen) == LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_IN;
        pen_out_at = pen_near ? 0 : base_monotonic();
        /* Cancel active palm touches before delivering pen proximity. */
        if (pen_near && (raw_direct & POINTER_RAW_TOUCH)) {
            int had = 0;
            for (int i = 0; i < TOUCHES; i++) {
                if (!touches[i].down) continue;
                raw_touch_end(POINTER_RAW_TOUCH_CANCEL, i, ax, ay, w, h);
                had = 1;
            }
            if (had) raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, ax, ay, w, h);
        }
        touch_hid = 0;
        show_cursor();
    }
    if (pen && (raw_direct & POINTER_RAW_TABLET)) {
        struct libinput_tablet_tool *tt = libinput_event_tablet_tool_get_tool(pen);
        enum pointer_tablet_tool kind = POINTER_TOOL_OTHER;
        uint64_t serial = 0, tool_id = 0;
        uint32_t caps = 0;
        if (tt) {
            enum libinput_tablet_tool_type t = libinput_tablet_tool_get_type(tt);
            kind = t == LIBINPUT_TABLET_TOOL_TYPE_PEN ? POINTER_TOOL_PEN :
                   t == LIBINPUT_TABLET_TOOL_TYPE_ERASER ? POINTER_TOOL_ERASER :
                   t == LIBINPUT_TABLET_TOOL_TYPE_BRUSH ? POINTER_TOOL_BRUSH :
                   t == LIBINPUT_TABLET_TOOL_TYPE_PENCIL ? POINTER_TOOL_PENCIL :
                   t == LIBINPUT_TABLET_TOOL_TYPE_AIRBRUSH ? POINTER_TOOL_AIRBRUSH :
                   t == LIBINPUT_TABLET_TOOL_TYPE_LENS ? POINTER_TOOL_LENS :
                   t == LIBINPUT_TABLET_TOOL_TYPE_MOUSE ? POINTER_TOOL_MOUSE : POINTER_TOOL_OTHER;
            serial = libinput_tablet_tool_get_serial(tt);
            tool_id = libinput_tablet_tool_get_tool_id(tt);
            caps = (libinput_tablet_tool_has_pressure(tt) ? POINTER_TABLET_CAP_PRESSURE : 0) |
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
        }
        struct pointer_raw_event e = { 0 };
        if (type == LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY) {
            e.kind = POINTER_RAW_TABLET_PROXIMITY;
            e.proximity_in = pen_near;
        } else if (type == LIBINPUT_EVENT_TABLET_TOOL_BUTTON) {
            e.kind = POINTER_RAW_TABLET_BUTTON;
            e.button = libinput_event_tablet_tool_get_button(pen);
            e.button_state = libinput_event_tablet_tool_get_button_state(pen) == LIBINPUT_BUTTON_STATE_PRESSED;
        } else {
            e.pressure = libinput_event_tablet_tool_get_pressure(pen);
            e.tilt_x = libinput_event_tablet_tool_get_tilt_x(pen);
            e.tilt_y = libinput_event_tablet_tool_get_tilt_y(pen);
            e.distance = libinput_event_tablet_tool_get_distance(pen);
            e.rotation = libinput_event_tablet_tool_get_rotation(pen);
            e.kind = POINTER_RAW_TABLET_AXIS;
            if (type == LIBINPUT_EVENT_TABLET_TOOL_TIP) {
                e.kind = POINTER_RAW_TABLET_TIP;
                e.tip_down = libinput_event_tablet_tool_get_tip_state(pen) == LIBINPUT_TABLET_TOOL_TIP_DOWN;
            }
        }
        raw_tablet_push(e, kind, serial, tool_id, caps, x, y, ax, ay, w, h);
    } else if (type == LIBINPUT_EVENT_TABLET_TOOL_BUTTON) {
        uint32_t code = libinput_event_tablet_tool_get_button(pen);
        if (code == BTN_STYLUS || code == BTN_STYLUS2)
            pointer_window_button(code == BTN_STYLUS ? BTN_RIGHT : BTN_MIDDLE,
                   libinput_event_tablet_tool_get_button_state(pen) == LIBINPUT_BUTTON_STATE_PRESSED);
    } else {
        px = x; py = y; moved_delta(0, 0);
        if (type == LIBINPUT_EVENT_TABLET_TOOL_TIP)
            pointer_window_button(BTN_LEFT, libinput_event_tablet_tool_get_tip_state(pen) == LIBINPUT_TABLET_TOOL_TIP_DOWN);
    }
}

/* Relative motions have already been consumed as a batch by pointer_dispatch. */
static void handle(struct libinput_event *ev, enum libinput_event_type type)
{
    switch (type) {
    case LIBINPUT_EVENT_DEVICE_ADDED:
    case LIBINPUT_EVENT_DEVICE_REMOVED: {
        struct libinput_device *d = libinput_event_get_device(ev);
        int sign = type == LIBINPUT_EVENT_DEVICE_ADDED ? 1 : -1;
        int has_touch = libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_TOUCH);
        int has_tablet = libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_TABLET_TOOL);
        double w_mm, h_mm;
        if (sign > 0) {
            /* As labwc sets it up: its defaults, and rc.conf's acceleration, touchpad
             * clicks, touchpad scroll method, and middle-button scrolling (settings writes
             * the same into labwc's rc.xml): tap to click, and for "pointing" no soft
             * button areas either, so that all of a clickpad points (libinput's click
             * method none; its press is a left click still until the quirk takes it away). */
            struct pointer_settings s = { .tap = 1, .touchpad_scroll = -1, .middle_scroll = -1 };
            rc_read(on_setting, &s);
            if (libinput_device_config_accel_is_available(d))
                libinput_device_config_accel_set_speed(d, s.accel < -1 ? -1 : s.accel > 1 ? 1 : s.accel);
            int is_touchpad = libinput_device_config_tap_get_finger_count(d) > 0;
            if (is_touchpad) {
                libinput_device_config_tap_set_enabled(d, s.tap ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
                libinput_device_config_tap_set_drag_enabled(d, s.tap ? LIBINPUT_CONFIG_DRAG_ENABLED : LIBINPUT_CONFIG_DRAG_DISABLED);
                libinput_device_config_tap_set_drag_lock_enabled(d, LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);
            }
            struct device *dev = device_for_libinput(d);
            if (dev) {
                dev->tp.tap_enabled = s.tap;
                if (raw_direct & POINTER_RAW_GESTURE) tp_obs_open(dev);
            }
            if (s.pointing && libinput_device_config_click_get_methods(d) != LIBINPUT_CONFIG_CLICK_METHOD_NONE)
                libinput_device_config_click_set_method(d, LIBINPUT_CONFIG_CLICK_METHOD_NONE);
            if (libinput_device_config_scroll_has_natural_scroll(d))
                libinput_device_config_scroll_set_natural_scroll_enabled(d, 0);
            uint32_t methods = libinput_device_config_scroll_get_methods(d);
            int touchpad = is_touchpad || (methods & (LIBINPUT_CONFIG_SCROLL_2FG | LIBINPUT_CONFIG_SCROLL_EDGE));
            int method = touchpad ? s.touchpad_scroll : (methods & LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN) ? s.middle_scroll : -1;
            if (method == LIBINPUT_CONFIG_SCROLL_NO_SCROLL || (method > 0 && (methods & (uint32_t)method))) {
                libinput_device_config_scroll_set_method(d, (enum libinput_config_scroll_method)method);
                if (method == LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN) libinput_device_config_scroll_set_button(d, BTN_MIDDLE);
            }
            if (has_touch && libinput_device_get_size(d, &w_mm, &h_mm) == 0 && w_mm > 0 && h_mm > 0) {
                touch_w_mm = w_mm;
                touch_h_mm = h_mm;
            }
        } else {
            if (d == scroll_device) scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
            if (has_touch) touch_reset();
            if (((raw_direct & POINTER_RAW_TOUCH) && has_touch) ||
                ((raw_direct & POINTER_RAW_TABLET) && has_tablet)) {
                raw_reset(1); /* its contacts and tools are gone: the consumer cancels what it sent */
            }
        }
        nmice += sign * libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_POINTER);
        show_cursor();
        pointer_hover(); /* the frame, once the pointer that came over has its devices */
        break;
    }
    case LIBINPUT_EVENT_POINTER_BUTTON: {
        struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
        int code = (int)libinput_event_pointer_get_button(p);
        int pressed = libinput_event_pointer_get_button_state(p) == LIBINPUT_BUTTON_STATE_PRESSED;
        if (raw_direct & POINTER_RAW_GESTURE) {
            struct device *dev = device_for_libinput(libinput_event_get_device(ev));
            unsigned bit = code == BTN_LEFT ? 1u : code == BTN_RIGHT ? 2u : code == BTN_MIDDLE ? 4u : 0u;
            if (dev && dev->tp.fd >= 0 && bit) {
                if (pressed) {
                    int multi_press = dev->tp.press_fingers >= 3 || dev->tp.press_latch;
                    int suppress = multi_press ||
                                   ((code == BTN_RIGHT || code == BTN_MIDDLE) && !dev->tp.phys_latch);
                    if (suppress) { dev->tp.suppressed |= bit; break; }
                } else if (dev->tp.suppressed & bit) {
                    dev->tp.suppressed &= ~bit;
                    break;
                }
            }
        }
        pointer_window_button(code, pressed);
        break;
    }
    case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
    case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
    case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS: {
        struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
        static const enum libinput_pointer_axis axes[] = {
            LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL,
        };
        int wheel = type == LIBINPUT_EVENT_POINTER_SCROLL_WHEEL;
        int source = wheel ? SCROLL_WHEEL : type == LIBINPUT_EVENT_POINTER_SCROLL_FINGER ?
                     SCROLL_FINGER : SCROLL_CONTINUOUS;
        double steps[2] = { 0 };
        int present = 0;
        for (int i = 0; i < 2; i++) {
            if (!libinput_event_pointer_has_axis(p, axes[i])) continue;
            present |= 1 << i;
            steps[i] = wheel ? libinput_event_pointer_get_scroll_value_v120(p, axes[i]) / 120.0 :
                              libinput_event_pointer_get_scroll_value(p, axes[i]) / SCROLL_PIXELS;
        }
        scroll_input(source, steps[0], steps[1], present, libinput_event_get_device(ev));
        break;
    }
    case LIBINPUT_EVENT_TOUCH_UP:
    case LIBINPUT_EVENT_TOUCH_CANCEL:
    case LIBINPUT_EVENT_TOUCH_FRAME: {
        int frame = type == LIBINPUT_EVENT_TOUCH_FRAME;
        int up = type == LIBINPUT_EVENT_TOUCH_UP;
        int slot = frame ? -1 : libinput_event_touch_get_seat_slot(libinput_event_get_touch_event(ev));
        if (raw_direct & POINTER_RAW_TOUCH) {
            if (!frame && (slot < 0 || slot >= TOUCHES || !touches[slot].down)) break;
            int ax, ay, w, h;
            absolute_area(&ax, &ay, &w, &h, NULL);
            if (frame) raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, ax, ay, w, h);
            else raw_touch_end(up ? POINTER_RAW_TOUCH_UP : POINTER_RAW_TOUCH_CANCEL, slot, ax, ay, w, h);
        } else if (up) {
            touch_up(slot);
        } else if (!frame) {
            touch_reset();
        }
        break;
    }
    case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN:
    case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE:
    case LIBINPUT_EVENT_GESTURE_PINCH_END:
    case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN:
    case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE:
    case LIBINPUT_EVENT_GESTURE_SWIPE_END:
    case LIBINPUT_EVENT_GESTURE_HOLD_BEGIN:
    case LIBINPUT_EVENT_GESTURE_HOLD_END: {
        struct libinput_event_gesture *g = libinput_event_get_gesture_event(ev);
        int is_pinch = type == LIBINPUT_EVENT_GESTURE_PINCH_BEGIN || type == LIBINPUT_EVENT_GESTURE_PINCH_UPDATE ||
                       type == LIBINPUT_EVENT_GESTURE_PINCH_END;
        int is_swipe = type == LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN || type == LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE ||
                       type == LIBINPUT_EVENT_GESTURE_SWIPE_END;
        int is_begin = type == LIBINPUT_EVENT_GESTURE_PINCH_BEGIN || type == LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN ||
                       type == LIBINPUT_EVENT_GESTURE_HOLD_BEGIN;
        int is_update = type == LIBINPUT_EVENT_GESTURE_PINCH_UPDATE || type == LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE;
        if (is_begin && (is_pinch || is_swipe)) scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
        if (raw_direct & POINTER_RAW_GESTURE) {
            int fingers = libinput_event_gesture_get_finger_count(g);
            int phase = is_begin ? SCROLL_BEGIN : is_update ? SCROLL_UPDATE :
                        libinput_event_gesture_get_cancelled(g) ? SCROLL_CANCEL : SCROLL_END;
            if (is_begin) {
                struct device *dev = device_for_libinput(libinput_event_get_device(ev));
                if (dev && dev->tp.fd >= 0) {
                    dev->tp.tap_peak = -1;
                    tp_obs_flush_pending(&dev->tp, 0);
                }
            }
            if (is_pinch) {
                raw_gesture_push(POINTER_RAW_GESTURE_PINCH, fingers, phase, 0,
                    is_begin ? 1.0 : libinput_event_gesture_get_scale(g),
                    is_update ? libinput_event_gesture_get_angle_delta(g) : 0.0,
                    is_update ? libinput_event_gesture_get_dx_unaccelerated(g) : 0.0,
                    is_update ? libinput_event_gesture_get_dy_unaccelerated(g) : 0.0);
            } else if (is_swipe) {
                raw_gesture_push(POINTER_RAW_GESTURE_SWIPE, fingers, phase, 0, 0, 0,
                    is_update ? libinput_event_gesture_get_dx_unaccelerated(g) : 0.0,
                    is_update ? libinput_event_gesture_get_dy_unaccelerated(g) : 0.0);
            } else {
                raw_gesture_push(POINTER_RAW_GESTURE_HOLD, fingers, phase, 0, 0, 0, 0, 0);
            }
        } else if (type == LIBINPUT_EVENT_GESTURE_PINCH_BEGIN) {
            pinch_last = 1;
        } else if (type == LIBINPUT_EVENT_GESTURE_PINCH_UPDATE) {
            emit_pinch((int)px, (int)py, libinput_event_gesture_get_scale(g), 1);
        } else if (type == LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN) {
            swipe_dx = swipe_dy = 0;
        } else if (type == LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE) {
            swipe_dx += libinput_event_gesture_get_dx_unaccelerated(g);
            swipe_dy += libinput_event_gesture_get_dy_unaccelerated(g);
        } else if (type == LIBINPUT_EVENT_GESTURE_SWIPE_END && !libinput_event_gesture_get_cancelled(g)) {
            swipe(libinput_event_gesture_get_finger_count(g), swipe_dx, swipe_dy);
        }
        break;
    }
    case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE:
    case LIBINPUT_EVENT_TOUCH_DOWN:
    case LIBINPUT_EVENT_TOUCH_MOTION:
    case LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY:
    case LIBINPUT_EVENT_TABLET_TOOL_AXIS:
    case LIBINPUT_EVENT_TABLET_TOOL_TIP:
    case LIBINPUT_EVENT_TABLET_TOOL_BUTTON:
        handle_absolute(ev, type);
        break;
    default: break;
    }
}
#endif

void pointer_remove(const char *path)
{
    for (size_t i = 0; i < ndevices; i++) {
        if (strcmp(devices[i].path, path) != 0) continue;
#ifdef CONFIG_LIBINPUT
        tp_obs_close(&devices[i].tp, 1);
        if (devices[i].input) {
            if (devices[i].input == scroll_device) scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
            if (libinput_device_has_capability(devices[i].input, LIBINPUT_DEVICE_CAP_TOUCH)) touch_reset();
            libinput_path_remove_device(devices[i].input);
            libinput_device_unref(devices[i].input);
        }
#endif
        if (devices[i].fd >= 0) close(devices[i].fd);
        ndevices--;
        memmove(devices + i, devices + i + 1, (ndevices - i) * sizeof *devices);
        rearm_timer();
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
    memset(&devices[ndevices], 0, sizeof devices[ndevices]);
    devices[ndevices].fd = fd;
    devices[ndevices].tp.fd = -1;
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
#ifdef CONFIG_LIBINPUT
    tp_obs_sync_all();
#endif
    if (screen_desk_project(0, gx, gy, &x, &y) == 0) { px = x; py = y; }
    show_cursor();
    moved_delta(0, 0);
}

static void cancel_held(void)
{
    for (size_t i = 0; i < sizeof pointer_buttons / sizeof *pointer_buttons; i++) {
        int mask = 1 << i;
        if (!(held & mask)) continue;
        held &= ~mask;
        push((struct pointer_event){ .x = (int)px, .y = (int)py, .button = pointer_buttons[i], .cancelled = 1 });
    }
    click_button = 0;
    scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
}

/* From process 1: the pointer went to another program (it took the
 * devices), not across an edge of ours. */
void pointer_went(void)
{
    osk_cancel(&osk_mouse_grab);
    cancel_held();
    touch_reset();
    raw_reset(1);
    away = 1;
#ifdef CONFIG_LIBINPUT
    tp_obs_close_all(0);
    rearm_timer();
#endif
    last_cursor_valid = 0;
    show_cursor();
    screen_hover(-1);
}

void pointer_release(void)
{
    if (base_raw_cancel) base_raw_cancel();
    osk_cancel(&osk_mouse_grab);
    qlen = 0;
    raw_reset(1);
    scroll_step(SCROLL_CANCEL, SCROLL_NONE, 0, 0, 0, NULL);
    away = 0;
    last_cursor_valid = 0;
#ifdef CONFIG_LIBINPUT
    tp_obs_close_all(0);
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
    touch_hold_at = timer_target = 0;
    if (timer_fd >= 0) { close(timer_fd); timer_fd = -1; }
    timer_armed = 0;
    for (size_t i = 0; i < ndevices; i++) {
        if (devices[i].fd >= 0) close(devices[i].fd);
    }
    free(devices);
    devices = NULL;
    ndevices = 0;
    nmice = 0;
    touch_hid = pen_near = 0;
    held = 0;
    screen_cursor_visible(0);
}

/* The screen taken now may be smaller than the last one: a view's is any size. */
void pointer_resume(void)
{
    keep_on_screen();
    cursor_move_to((int)px, (int)py);
    if (wanted && control_fd() >= 0) control_send(control_fd(), "pointer?", 8, NULL, 0);
}

/* keys_open asks for it: every program on the screen has the pointer. */
int pointer_open(void)
{
    if (!wanted) {
        int x, y, w, h;
        absolute_area(&x, &y, &w, &h, NULL);
        px = x + w / 2; py = y + h / 2;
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
    tp_obs_poll();
    if (!li || libinput_dispatch(li) != 0) return;
    double acc_dx = 0, acc_dy = 0;
    int have_motion = 0;
    for (;;) {
        struct libinput_event *ev = libinput_get_event(li);
        enum libinput_event_type type = ev ? libinput_event_get_type(ev) : LIBINPUT_EVENT_NONE;
        if (type == LIBINPUT_EVENT_POINTER_MOTION) {
            struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
            acc_dx += libinput_event_pointer_get_dx(p);
            acc_dy += libinput_event_pointer_get_dy(p);
            have_motion = 1;
        } else {
            /* Flush relative motion before the next event or at the end of the batch.
             * The deltas are for a picture at scale 1, as on the shared display. */
            if (have_motion) {
                double scale = screen_is_extended() ? 1.0 : screen_scale();
                px += acc_dx * scale;
                py += acc_dy * scale;
                moved_delta(acc_dx, acc_dy);
                acc_dx = acc_dy = 0;
                have_motion = 0;
            }
            if (!ev) break;
            handle(ev, type);
        }
        libinput_event_destroy(ev);
    }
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

void pointer_window_scroll(int source, double v, double h, int axes)
{
    static int window_device; /* one scrolling device: the seat's pointer */
    scroll_input(source, v, h, axes, &window_device);
}

void pointer_window_leave(void)
{
    if (touch_state == TOUCH_DRAG) return; /* pointer focus is independent of touch focus */
    cancel_held();
    /* End hover even if no button or scroll gesture was active. */
    pointer_window_motion(-1, -1);
}
#endif

#ifdef CONFIG_WAYLAND
/* Wayland gives contact IDs, not contiguous libinput slots. */
static int32_t touch_ids[TOUCHES];

void pointer_window_touch(enum pointer_touch_ev ev, int slot, int x, int y)
{
    if (ev == POINTER_TOUCH_CANCEL) {
        touch_reset();
        if (timer_fd >= 0) { close(timer_fd); timer_fd = -1; }
        timer_armed = 0;
        return;
    }
    int i = 0;
    while (i < TOUCHES && (!touches[i].down || touch_ids[i] != slot)) i++;
    if (i == TOUCHES) i = -1;
    if (ev == POINTER_TOUCH_UP) { touch_up(i); return; }
    if (ev == POINTER_TOUCH_DOWN) {
        if (i >= 0) return;
        i = 0;
        while (i < TOUCHES && touches[i].down) i++;
        if (i == TOUCHES) return;
        if (timer_fd < 0) timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        touch_ids[i] = slot;
        /* The compositor supplies pixels, not the device's physical dimensions. */
        if (touch_state == TOUCH_IDLE) touch_ppmm = 4.0 * screen_scale();
    }
    int ty = y >= 0 ? y + screen_window_top() : y;
    if (ev == POINTER_TOUCH_DOWN) touch_down(i, x, ty, x / touch_ppmm, ty / touch_ppmm);
    else touch_step(0, i, x, ty, x / touch_ppmm, ty / touch_ppmm);
}

int pointer_window_touch_fd(void) { return timer_fd; }
#endif
