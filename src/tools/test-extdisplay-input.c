/*
 * Unit tests for extdisplay touchscreen and pen tablet receiver input:
 *   - welcome.input capability gating ("touch", "tablet") and tolerance of extras
 *   - additive tablet and multi-touch JSON wire formatters and range checks
 *   - sub-pixel coordinate preservation (no int truncation in raw direct path)
 *   - droppable rules (tablet axis and move-only touch frames may shed;
 *     proximity, tip, button, and touch down/up/cancel must never shed)
 *   - pointer_lend_match() acceptance of multi-touch-only panels and pen tablets
 *   - pointer_raw_direct() raw queue, coalescing, shedding, wakeup, and TUI parity
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Names of their own, so that the library's modules never clash with them. */
#define control_fd test_control_fd
#define control_send test_control_send
#define control_send_fields test_control_send_fields
#define rc_read test_rc_read
#include "../base/pointer.c"
#include "extdisplay-protocol.h"
#include <assert.h>
#include "json-helpers.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* Minimal base/screen stubs matching test-pointer.c for compiling pointer.c directly. */
int control_fd(void) { return -1; }
int control_send(int sock, const char *msg, size_t len, const int *fds, int n)
{ (void)sock; (void)msg; (void)len; (void)fds; (void)n; return -1; }
int control_send_fields(int sock, const char *const *fields)
{ (void)sock; (void)fields; return -1; }
void screen_pixels(int *w, int *h) { *w = 1920; *h = 1080; }
void screen_cell_at(int x, int y, int *col, int *row) { *col = x / 10; *row = y / 20 - 1; }
void screen_cursor_move(int x, int y) { (void)x; (void)y; }
void screen_cursor_visible(int on) { (void)on; }
double screen_scale(void) { return 1.0; }
/* The rest of the screen calls pointer.c makes, for one 1920x1080 screen with
 * no other program's screen beside it (test-pointer.c stubs the same set for
 * two outputs). Without them the base library's screen.o is linked for them
 * and its definitions collide with the stubs above. */
int screen_is_extended(void) { return 0; }
int screen_output_get(int index, struct screen_output *out)
{
    if (index) return -1;
    *out = (struct screen_output){ .width = 1920, .height = 1080, .pixel_width = 1920, .pixel_height = 1080,
                                   .cols = 192, .rows = 53, .scale = 1.0 };
    return 0;
}
int screen_output_at(int x, int y, int *lx, int *ly)
{
    if (x < 0 || y < 0 || x >= 1920 || y >= 1080) return -1;
    if (lx) *lx = x;
    if (ly) *ly = y;
    return 0;
}
void screen_output_project(int *x, int *y)
{
    *x = *x < 0 ? 0 : *x > 1919 ? 1919 : *x;
    *y = *y < 0 ? 0 : *y > 1079 ? 1079 : *y;
}
int screen_output_cell_at(int output, int lx, int ly, int *col, int *row)
{ (void)output; screen_cell_at(lx, ly, col, row); return 0; }
int screen_window_top(void) { return 0; }
int screen_desk_count(void) { return 0; }
int screen_desk_project(int to_desk, int x, int y, int *ox, int *oy)
{ (void)to_desk; *ox = x; *oy = y; return 0; }
int screen_desk_foreign(int gx, int gy) { (void)gx; (void)gy; return 0; }
void screen_hover(int output) { (void)output; }
int rc_read(void (*fn)(const char *, const char *, void *), void *arg) { (void)fn; (void)arg; return -1; }

static struct json_object *parse_json(const char *s, int len)
{
    if (len <= 0 || (size_t)len != strlen(s)) return NULL;
    return jobj_parse_strict(s, (size_t)len, 16, 1);
}

static int parse_ctrl(const char *s, struct extdisplay_control *c)
{
    return extdisplay_control_parse((const unsigned char *)s, strlen(s), c);
}

static void set_bit(unsigned long *bits, int n)
{
    bits[n / (8 * sizeof *bits)] |= 1ul << (n % (8 * sizeof *bits));
}

static void test_capabilities(void)
{
    struct extdisplay_control c;
    /* Legacy peer: neither touch nor tablet advertised. */
    CHECK(parse_ctrl("{\"type\":\"welcome\",\"locachy\":1,\"extended\":true,"
                     "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\"]}", &c) == 0 &&
          c.type == EXTDISPLAY_MSG_WELCOME && c.input_caps == 0);
    /* Touch only. */
    CHECK(parse_ctrl("{\"type\":\"welcome\",\"locachy\":1,\"extended\":true,"
                     "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\",\"touch\"]}", &c) == 0 &&
          c.type == EXTDISPLAY_MSG_WELCOME && c.input_caps == EXTDISPLAY_INPUT_TOUCH);
    /* Tablet only. */
    CHECK(parse_ctrl("{\"type\":\"welcome\",\"locachy\":1,\"extended\":true,"
                     "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\",\"tablet\"]}", &c) == 0 &&
          c.type == EXTDISPLAY_MSG_WELCOME && c.input_caps == EXTDISPLAY_INPUT_TABLET);
    /* Both plus unknown future capabilities are tolerated. */
    CHECK(parse_ctrl("{\"type\":\"welcome\",\"locachy\":1,\"extended\":true,"
                     "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\",\"touch\",\"tablet\",\"future\"]}", &c) == 0 &&
          c.type == EXTDISPLAY_MSG_WELCOME &&
          c.input_caps == (EXTDISPLAY_INPUT_TOUCH | EXTDISPLAY_INPUT_TABLET));
    /* Missing a required capability is still refused even if touch/tablet are present. */
    CHECK(parse_ctrl("{\"type\":\"welcome\",\"locachy\":1,\"extended\":true,"
                     "\"input\":[\"key\",\"button\",\"pointer\",\"scroll\",\"touch\",\"tablet\"]}", &c) < 0);

    /* Without optional inputs hello keeps the 5-entry input list; opted-in names are appended. */
    char s[1024];
    const uint32_t vcaps = EXTDISPLAY_VCAP_H264 | EXTDISPLAY_VCAP_HEVC;
    CHECK(extdisplay_hello_full(s, sizeof s, 1920, 1080, 1.0, 60, vcaps, NULL, NULL, 0) > 0 &&
          strstr(s, "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\"]") &&
          !strstr(s, "\"touch\"") && !strstr(s, "\"tablet\""));
    CHECK(extdisplay_hello_full(s, sizeof s, 1920, 1080, 1.0, 60, vcaps, "yoga", "X1 Yoga",
                                EXTDISPLAY_INPUT_TOUCH | EXTDISPLAY_INPUT_TABLET) > 0 &&
          strstr(s, "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\",\"touch\",\"tablet\"]"));
    printf("%s: capability negotiation and hello/welcome parsing\n", failures ? "FAIL" : "PASS");
}

static void test_json_formatters(void)
{
    char s[1024];
    struct json_object *o, *v;

    /* Tablet proximity. */
    int n = extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_PROXIMITY,
            .proximity_in = 1, .tool = POINTER_TOOL_PEN, .serial = 12345, .caps = 1991 }, 0.512345, 0.345678 } });
    CHECK(n > 0);
    o = parse_json(s, n);
    CHECK(o != NULL);
    if (o) {
        CHECK(json_object_object_get_ex(o, "type", &v) && strcmp(json_object_get_string(v), "tablet") == 0);
        CHECK(json_object_object_get_ex(o, "event", &v) && strcmp(json_object_get_string(v), "proximity") == 0);
        CHECK(json_object_object_get_ex(o, "in", &v) && json_object_get_boolean(v) == 1);
        CHECK(json_object_object_get_ex(o, "tool", &v) && strcmp(json_object_get_string(v), "pen") == 0);
        CHECK(json_object_object_get_ex(o, "id", &v) && json_object_get_int64(v) == 12345);
        CHECK(json_object_object_get_ex(o, "caps", &v) && json_object_get_int64(v) == 1991);
        CHECK(json_object_object_get_ex(o, "x", &v) && fabs(json_object_get_double(v) - 0.512345) < 1e-6);
        CHECK(json_object_object_get_ex(o, "y", &v) && fabs(json_object_get_double(v) - 0.345678) < 1e-6);
        json_object_put(o);
    }
    static const char *const names[] = { "other", "pen", "eraser", "brush", "pencil", "airbrush", "lens", "mouse" };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        struct pointer_raw_event ev = { .kind = POINTER_RAW_TABLET_PROXIMITY, .tool = (enum pointer_tablet_tool)i };
        o = parse_json(s, extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &ev, 0, 0 } }));
        CHECK(o && json_object_object_get_ex(o, "tool", &v) && !strcmp(json_object_get_string(v), names[i]));
        json_object_put(o);
    }
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_PROXIMITY,
            .proximity_in = 0, .tool = POINTER_TOOL_ERASER, .serial = 0, .caps = 0 }, 0.0, 1.0 } }) > 0 &&
          strstr(s, "\"in\":false") && strstr(s, "\"tool\":\"eraser\""));
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_PROXIMITY,
            .proximity_in = 1, .tool = POINTER_TOOL_PEN, .serial = 1, .caps = 0 }, -0.01, 0.5 } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_PROXIMITY,
            .proximity_in = 1, .tool = POINTER_TOOL_PEN, .serial = 1, .caps = 0 }, 0.5, 1.01 } }) < 0);
    CHECK(extdisplay_input_json(s, 16, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_PROXIMITY,
            .proximity_in = 1, .tool = POINTER_TOOL_PEN, .serial = 1, .caps = 0 }, 0.5, 0.5 } }) < 0);

    /* Tablet axis (sub-pixel precision, pressure, tilt, distance, rotation, buttons). */
    n = extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_AXIS,
            .pressure = 0.4821, .tilt_x = 12.5, .tilt_y = -8.0, .distance = -0.0, .rotation = 0.0, .buttons = 1 }, 0.512437, 0.345719 } });
    CHECK(n > 0 && !strstr(s, "-0.0"));
    o = parse_json(s, n);
    CHECK(o != NULL);
    if (o) {
        CHECK(json_object_object_get_ex(o, "type", &v) && strcmp(json_object_get_string(v), "tablet") == 0);
        CHECK(json_object_object_get_ex(o, "event", &v) && strcmp(json_object_get_string(v), "axis") == 0);
        CHECK(json_object_object_get_ex(o, "x", &v) && fabs(json_object_get_double(v) - 0.512437) < 1e-6);
        CHECK(json_object_object_get_ex(o, "y", &v) && fabs(json_object_get_double(v) - 0.345719) < 1e-6);
        CHECK(json_object_object_get_ex(o, "pressure", &v) && fabs(json_object_get_double(v) - 0.4821) < 1e-4);
        CHECK(json_object_object_get_ex(o, "tiltX", &v) && fabs(json_object_get_double(v) - 12.5) < 1e-3);
        CHECK(json_object_object_get_ex(o, "tiltY", &v) && fabs(json_object_get_double(v) - (-8.0)) < 1e-3);
        CHECK(json_object_object_get_ex(o, "distance", &v) && fabs(json_object_get_double(v) - 0.0) < 1e-4);
        CHECK(json_object_object_get_ex(o, "rotation", &v) && fabs(json_object_get_double(v) - 0.0) < 1e-3);
        CHECK(json_object_object_get_ex(o, "buttons", &v) && json_object_get_int64(v) == 1);
        json_object_put(o);
    }
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_AXIS,
            .pressure = 1.1, .tilt_x = 0, .tilt_y = 0, .distance = 0, .rotation = 0, .buttons = 0 }, 0.5, 0.5 } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_AXIS,
            .pressure = 0.5, .tilt_x = 95.0, .tilt_y = 0, .distance = 0, .rotation = 0, .buttons = 0 }, 0.5, 0.5 } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_AXIS,
            .pressure = 0.5, .tilt_x = 0, .tilt_y = 0, .distance = 0, .rotation = 0, .buttons = 0 }, NAN, 0.5 } }) < 0);

    /* Tablet tip. */
    n = extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_TIP,
            .tip_down = 1, .pressure = 0.12, .buttons = 1 }, 0.5124, 0.34571 } });
    CHECK(n > 0);
    o = parse_json(s, n);
    CHECK(o != NULL);
    if (o) {
        CHECK(json_object_object_get_ex(o, "event", &v) && strcmp(json_object_get_string(v), "tip") == 0);
        CHECK(json_object_object_get_ex(o, "down", &v) && json_object_get_boolean(v) == 1);
        CHECK(json_object_object_get_ex(o, "pressure", &v) && fabs(json_object_get_double(v) - 0.12) < 1e-4);
        CHECK(json_object_object_get_ex(o, "buttons", &v) && json_object_get_int64(v) == 1);
        json_object_put(o);
    }
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_TIP,
            .tip_down = 2, .pressure = 0.1, .buttons = 1 }, 0.5, 0.5 } }) < 0);

    /* Tablet button (BTN_STYLUS = 331). */
    n = extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_BUTTON,
            .button = BTN_STYLUS, .button_state = 1, .buttons = 2 }, 0.5124, 0.34571 } });
    CHECK(n > 0);
    o = parse_json(s, n);
    CHECK(o != NULL);
    if (o) {
        CHECK(json_object_object_get_ex(o, "event", &v) && strcmp(json_object_get_string(v), "button") == 0);
        CHECK(json_object_object_get_ex(o, "button", &v) && json_object_get_int64(v) == 331);
        CHECK(json_object_object_get_ex(o, "state", &v) && json_object_get_int64(v) == 1);
        CHECK(json_object_object_get_ex(o, "buttons", &v) && json_object_get_int64(v) == 2);
        json_object_put(o);
    }
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_BUTTON,
            .button = 10, .button_state = 1, .buttons = 0 }, 0.5, 0.5 } }) < 0); /* not a BTN_* code */
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_BUTTON,
            .button = BTN_STYLUS, .button_state = 2, .buttons = 0 }, 0.5, 0.5 } }) < 0);

    /* Multi-touch frame with two contacts (down + move) and mm resolution. */
    struct extdisplay_touch_frame f = { 0 };
    CHECK(extdisplay_touch_frame_add(&f, 0, EXTDISPLAY_TOUCH_DOWN, 0.5, 0.4, 12.3, 8.1) == 0);
    CHECK(extdisplay_touch_frame_add(&f, 1, EXTDISPLAY_TOUCH_MOVE, 0.52, 0.41, 13.0, 8.4) == 0);
    n = extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TOUCH, .touch = { f.points, f.count } });
    CHECK(n > 0);
    o = parse_json(s, n);
    CHECK(o != NULL);
    if (o) {
        struct json_object *pts, *p0, *p1;
        CHECK(json_object_object_get_ex(o, "type", &v) && strcmp(json_object_get_string(v), "touch") == 0);
        CHECK(json_object_object_get_ex(o, "phase", &v) && strcmp(json_object_get_string(v), "frame") == 0);
        CHECK(json_object_object_get_ex(o, "points", &pts) && json_object_array_length(pts) == 2);
        p0 = json_object_array_get_idx(pts, 0);
        p1 = json_object_array_get_idx(pts, 1);
        CHECK(json_object_object_get_ex(p0, "id", &v) && json_object_get_int64(v) == 0);
        CHECK(json_object_object_get_ex(p0, "state", &v) && strcmp(json_object_get_string(v), "down") == 0);
        CHECK(json_object_object_get_ex(p0, "xmm", &v) && fabs(json_object_get_double(v) - 12.3) < 1e-3);
        CHECK(json_object_object_get_ex(p0, "ymm", &v) && fabs(json_object_get_double(v) - 8.1) < 1e-3);
        CHECK(json_object_object_get_ex(p1, "id", &v) && json_object_get_int64(v) == 1);
        CHECK(json_object_object_get_ex(p1, "state", &v) && strcmp(json_object_get_string(v), "move") == 0);
        json_object_put(o);
    }
    /* 10-contact frame still fits comfortably inside EXTDISPLAY_IPC_TEXT (1024). */
    struct extdisplay_touch_frame ten = { 0 };
    for (int i = 0; i < 10; i++) {
        CHECK(extdisplay_touch_frame_add(&ten, i, EXTDISPLAY_TOUCH_MOVE, 0.1 * i, 0.05 * i, 100.5 + i, 200.2 + i) == 0);
    }
    CHECK(extdisplay_touch_frame_add(&ten, 0, EXTDISPLAY_TOUCH_MOVE, 0.5, 0.5, 0, 0) < 0); /* full */
    n = extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TOUCH, .touch = { ten.points, ten.count } });
    CHECK(n > 0 && n < 1024);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TOUCH, .touch = { NULL, 0 } }) < 0);
    printf("%s: tablet and touch JSON wire formatters\n", failures ? "FAIL" : "PASS");
}

static void test_droppable_rules(void)
{
    char s[EXTDISPLAY_IPC_TEXT];
    enum extdisplay_ipc_op op = 0;

    CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_AXIS,
            .pressure = 0.5, .tilt_x = 0, .tilt_y = 0, .distance = 0, .rotation = 0, .buttons = 1 }, 0.5, 0.5 } }) > 0 &&
          op == EXTDISPLAY_IPC_INPUT_MOTION);
    for (int state = 0; state <= 1; state++) {
        CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_PROXIMITY,
                .proximity_in = state, .tool = POINTER_TOOL_PEN, .serial = 1, .caps = 7 }, 0.5, 0.5 } }) > 0 &&
              op == EXTDISPLAY_IPC_INPUT);
        CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_TIP,
                .tip_down = state, .pressure = 0.2, .buttons = 1 }, 0.5, 0.5 } }) > 0 &&
              op == EXTDISPLAY_IPC_INPUT);
        CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &(struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_BUTTON,
                .button = BTN_STYLUS, .button_state = state, .buttons = 2 }, 0.5, 0.5 } }) > 0 &&
              op == EXTDISPLAY_IPC_INPUT);
    }

    const struct extdisplay_input_event key = {
        .kind = EXTDISPLAY_INPUT_EVENT_KEY, .key = { 1, 30, 97, 0, 0, 1 },
    };
    CHECK(extdisplay_input_json(s, sizeof s, &op, &key) > 0 && op == EXTDISPLAY_IPC_INPUT &&
          !strcmp(s, "{\"type\":\"key\",\"device\":1,\"code\":30,\"keysym\":97,\"modifiers\":0,\"locks\":0,"
                     "\"state\":1,\"mapping\":\"logical\"}"));
    CHECK(extdisplay_input_json(s, 1, &op, &(const struct extdisplay_input_event){
              .kind = EXTDISPLAY_INPUT_EVENT_POINTER, .pointer = { .x = 0.5, .y = 0.5 },
          }) < 0 && op == EXTDISPLAY_IPC_INPUT);

    /* Any transition in a touch frame, even after a move, forbids shedding. */
    struct extdisplay_touch_point points[] = {
        { 0, EXTDISPLAY_TOUCH_MOVE, 0.1, 0.2, 10.0, 20.0 },
        { 1, EXTDISPLAY_TOUCH_MOVE, 0.3, 0.4, 30.0, 40.0 },
    };
    for (enum extdisplay_touch_state state = EXTDISPLAY_TOUCH_DOWN; state <= EXTDISPLAY_TOUCH_CANCEL; state++) {
        points[1].state = state;
        CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_TOUCH, .touch = { points, 2 } }) > 0 &&
              op == (state == EXTDISPLAY_TOUCH_MOVE ? EXTDISPLAY_IPC_INPUT_MOTION : EXTDISPLAY_IPC_INPUT));
    }

    for (int delta = 0; delta <= 1; delta++) {
        CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_POINTER, .pointer = { 0.5, 0.5, delta, 1.25, -2.5 } }) > 0 &&
              op == EXTDISPLAY_IPC_INPUT_MOTION);
        CHECK(strcmp(s, delta ? "{\"type\":\"pointer\",\"x\":0.500000,\"y\":0.500000,\"dx\":1.2500,\"dy\":-2.5000}"
                              : "{\"type\":\"pointer\",\"x\":0.500000,\"y\":0.500000}") == 0);
    }
    for (int phase = EXTDISPLAY_PHASE_NONE; phase <= EXTDISPLAY_PHASE_CANCEL; phase++) {
        CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_SCROLL, .scroll = { 0, 10, phase, EXTDISPLAY_SOURCE_FINGER, POINTER_EDGE_NONE } }) > 0 &&
              op == (phase == EXTDISPLAY_PHASE_UPDATE ? EXTDISPLAY_IPC_INPUT_MOTION : EXTDISPLAY_IPC_INPUT));
    }
    CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_SCROLL, .scroll = { 0, 0, EXTDISPLAY_PHASE_BEGIN, EXTDISPLAY_SOURCE_FINGER, POINTER_EDGE_RIGHT } }) > 0 &&
          op == EXTDISPLAY_IPC_INPUT && strstr(s, "\"edge\":\"right\""));
    CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_SCROLL, .scroll = { 1, 0, EXTDISPLAY_PHASE_BEGIN, EXTDISPLAY_SOURCE_FINGER, POINTER_EDGE_RIGHT } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_SCROLL, .scroll = { 0, 0, EXTDISPLAY_PHASE_BEGIN, EXTDISPLAY_SOURCE_WHEEL, POINTER_EDGE_RIGHT } }) < 0);
    /* Gesture updates are droppable; gesture begin/end/cancel/hold/tap/press never shed. */
    const struct pointer_raw_event g_cases[] = {
        { .kind = POINTER_RAW_GESTURE_PINCH, .gesture_fingers = 2, .gesture_phase = SCROLL_BEGIN, .scale = 1.0 },
        { .kind = POINTER_RAW_GESTURE_PINCH, .gesture_fingers = 2, .gesture_phase = SCROLL_UPDATE, .scale = 1.25, .angle = -12.5, .dx = 1.5, .dy = -2.0 },
        { .kind = POINTER_RAW_GESTURE_PINCH, .gesture_fingers = 5, .gesture_phase = SCROLL_END, .scale = 0.7 },
        { .kind = POINTER_RAW_GESTURE_SWIPE, .gesture_fingers = 3, .gesture_phase = SCROLL_BEGIN },
        { .kind = POINTER_RAW_GESTURE_SWIPE, .gesture_fingers = 4, .gesture_phase = SCROLL_UPDATE, .dx = -30.0, .dy = 4.5 },
        { .kind = POINTER_RAW_GESTURE_SWIPE, .gesture_fingers = 5, .gesture_phase = SCROLL_CANCEL },
        { .kind = POINTER_RAW_GESTURE_HOLD,  .gesture_fingers = 1, .gesture_phase = SCROLL_BEGIN },
        { .kind = POINTER_RAW_GESTURE_HOLD,  .gesture_fingers = 5, .gesture_phase = SCROLL_END },
        { .kind = POINTER_RAW_GESTURE_TAP,   .gesture_fingers = 2, .gesture_count = 2 },
        { .kind = POINTER_RAW_GESTURE_TAP,   .gesture_fingers = 4, .gesture_count = 1 },
        { .kind = POINTER_RAW_GESTURE_PRESS, .gesture_fingers = 3, .gesture_count = 1 },
        { .kind = POINTER_RAW_GESTURE_PRESS, .gesture_fingers = 5, .gesture_count = 0 },
    };
    for (size_t i = 0; i < sizeof g_cases / sizeof *g_cases; i++) {
        int n = extdisplay_input_json(s, sizeof s, &op,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &g_cases[i] });
        int upd = (g_cases[i].kind == POINTER_RAW_GESTURE_PINCH || g_cases[i].kind == POINTER_RAW_GESTURE_SWIPE) &&
                  g_cases[i].gesture_phase == SCROLL_UPDATE;
        struct json_object *o = parse_json(s, n);
        CHECK(n > 0 && o != NULL && op == (upd ? EXTDISPLAY_IPC_INPUT_MOTION : EXTDISPLAY_IPC_INPUT));
        if (o) json_object_put(o);
    }
    /* Invalid gesture shapes are rejected. */
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &(struct pointer_raw_event){
        .kind = POINTER_RAW_GESTURE_PINCH, .gesture_fingers = 1, .gesture_phase = SCROLL_BEGIN, .scale = 1.0 } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &(struct pointer_raw_event){
        .kind = POINTER_RAW_GESTURE_PINCH, .gesture_fingers = 2, .gesture_phase = SCROLL_BEGIN, .scale = 1.5 } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &(struct pointer_raw_event){
        .kind = POINTER_RAW_GESTURE_SWIPE, .gesture_fingers = 2, .gesture_phase = SCROLL_UPDATE, .dx = 1.0 } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &(struct pointer_raw_event){
        .kind = POINTER_RAW_GESTURE_HOLD, .gesture_fingers = 2, .gesture_phase = SCROLL_UPDATE } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &(struct pointer_raw_event){
        .kind = POINTER_RAW_GESTURE_TAP, .gesture_fingers = 1, .gesture_count = 1 } }) < 0);
    CHECK(extdisplay_input_json(s, sizeof s, NULL,
        &(const struct extdisplay_input_event){ EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &(struct pointer_raw_event){
        .kind = POINTER_RAW_GESTURE_PRESS, .gesture_fingers = 2, .gesture_count = 1 } }) < 0);
    printf("%s: input opcodes shed only pointer motion, tablet axis, touch moves, scroll and gesture updates\n",
           failures ? "FAIL" : "PASS");
}

static void test_pointer_lend_match(void)
{
    unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1];
    unsigned long rel[REL_MAX / (8 * sizeof(long)) + 1];
    unsigned long abs[ABS_MAX / (8 * sizeof(long)) + 1];

    /* 1. Multi-touch-only panel (ABS_MT_POSITION_X/Y without ABS_X/Y or BTN_TOUCH). */
    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(abs, ABS_MT_POSITION_X);
    set_bit(abs, ABS_MT_POSITION_Y);
    CHECK(pointer_lend_match(keys, rel, abs) == 1);

    /* 2. Pure pen tablet with BTN_TOOL_PEN + ABS_X/Y (no BTN_TOUCH). */
    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(keys, BTN_TOOL_PEN);
    set_bit(abs, ABS_X);
    set_bit(abs, ABS_Y);
    CHECK(pointer_lend_match(keys, rel, abs) == 1);

    /* 3. Pure pen tablet with BTN_STYLUS + ABS_X/Y (no BTN_TOUCH). */
    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(keys, BTN_STYLUS);
    set_bit(abs, ABS_X);
    set_bit(abs, ABS_Y);
    CHECK(pointer_lend_match(keys, rel, abs) == 1);

    /* 4. Existing mouse, single-touch, and keyboard remain accepted. */
    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(keys, BTN_LEFT); set_bit(rel, REL_X); set_bit(rel, REL_Y);
    CHECK(pointer_lend_match(keys, rel, abs) == 1);

    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(keys, BTN_TOUCH); set_bit(abs, ABS_X); set_bit(abs, ABS_Y);
    CHECK(pointer_lend_match(keys, rel, abs) == 1);

    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(keys, KEY_A); set_bit(keys, KEY_ENTER);
    CHECK(pointer_lend_match(keys, rel, abs) == 1);

    /* 5. Unrelated device (e.g. accelerometer with ABS_X/Y/Z only, or power button) stays rejected. */
    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(abs, ABS_X); set_bit(abs, ABS_Y); set_bit(abs, ABS_Z);
    CHECK(pointer_lend_match(keys, rel, abs) == 0);

    memset(keys, 0, sizeof keys); memset(rel, 0, sizeof rel); memset(abs, 0, sizeof abs);
    set_bit(keys, KEY_POWER);
    CHECK(pointer_lend_match(keys, rel, abs) == 0);
    printf("%s: pointer_lend_match accepts MT-only touchscreens and pure pen tablets without regressions\n",
           failures ? "FAIL" : "PASS");
}

static void test_raw_queue_and_subpixel(void)
{
    struct pointer_raw_event re;

    /* Raw mode off by default: events ignored, TUI path untouched. */
    CHECK(pointer_raw_pending() == 0);
    raw_touch_event(POINTER_RAW_TOUCH_DOWN, 0, 123.75, 456.25, 12.3, 45.6, 0, 0, 1920, 1080);
    CHECK(!pointer_raw_next(&re) && !pointer_next());

    /* Opt in to touch + tablet; returns previous setting (0). */
    CHECK(pointer_raw_direct(POINTER_RAW_TOUCH | POINTER_RAW_TABLET) == 0);

    /* Sub-pixel coordinates are preserved without int truncation. */
    raw_touch_event(POINTER_RAW_TOUCH_DOWN, 0, 960.375, 540.625, 120.4, 67.8, 0, 0, 1920, 1080);
    raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, 0, 0, 1920, 1080);
    /* Wakeup triggers pointer_next() once with GESTURE_RAW so key_poll_many wakes immediately. */
    CHECK(pointer_next() == 1 && pointer_last()->gesture == GESTURE_RAW);
    CHECK(pointer_next() == 0); /* while (pointer_next()) {} terminates cleanly */
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TOUCH_DOWN && re.slot == 0 &&
          fabs(re.x - 960.375) < 1e-9 && fabs(re.y - 540.625) < 1e-9 &&
          fabs(re.xmm - 120.4) < 1e-9 && fabs(re.ymm - 67.8) < 1e-9);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TOUCH_FRAME);
    CHECK(!pointer_raw_next(&re));

    /* Tablet lifecycle: proximity, coalescing axis, tip, barrel buttons, proximity out. */
    uint32_t caps = POINTER_TABLET_CAP_PRESSURE | POINTER_TABLET_CAP_TILT | POINTER_TABLET_CAP_STYLUS;
    const struct pointer_raw_event tablet[] = {
        { .kind = POINTER_RAW_TABLET_PROXIMITY, .proximity_in = 1 },
        { .kind = POINTER_RAW_TABLET_AXIS, .pressure = 0.25, .tilt_x = 5, .tilt_y = -3, .distance = 0.1, .rotation = 15 },
        { .kind = POINTER_RAW_TABLET_AXIS, .pressure = 0.50, .tilt_x = 12.5, .tilt_y = -8, .rotation = 30 },
        { .kind = POINTER_RAW_TABLET_TIP, .tip_down = 1, .pressure = 0.12, .tilt_x = 12.5, .tilt_y = -8, .rotation = 30 },
        { .kind = POINTER_RAW_TABLET_BUTTON, .button = BTN_STYLUS, .button_state = 1 },
        { .kind = POINTER_RAW_TABLET_BUTTON, .button = BTN_STYLUS },
        { .kind = POINTER_RAW_TABLET_TIP, .distance = 0.2 },
        { .kind = POINTER_RAW_TABLET_PROXIMITY },
    };
    for (size_t i = 0; i < sizeof tablet / sizeof *tablet; i++)
        raw_tablet_push(tablet[i], POINTER_TOOL_PEN, 12345, 99, caps,
                        i == 0 ? 100.25 : i == 1 ? 101.125 : 102.625,
                        i == 0 ? 200.75 : i == 1 ? 201.875 : 202.375, 0, 0, 1920, 1080);

    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_PROXIMITY && re.proximity_in == 1 &&
          re.tool == POINTER_TOOL_PEN && re.serial == 12345 && re.tool_id == 99 && re.caps == caps &&
          fabs(re.x - 100.25) < 1e-9 && fabs(re.y - 200.75) < 1e-9);
    /* Consecutive tablet axis samples coalesce to the latest sub-pixel sample. */
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_AXIS &&
          fabs(re.x - 102.625) < 1e-9 && fabs(re.y - 202.375) < 1e-9 &&
          fabs(re.pressure - 0.50) < 1e-9 && fabs(re.tilt_x - 12.5) < 1e-9 &&
          fabs(re.tilt_y - (-8.0)) < 1e-9 && fabs(re.rotation - 30.0) < 1e-9 && re.buttons == 0);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_TIP && re.tip_down == 1 && re.buttons == 1);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_BUTTON && re.button == BTN_STYLUS &&
          re.button_state == 1 && re.buttons == 3);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_BUTTON && re.button == BTN_STYLUS &&
          re.button_state == 0 && re.buttons == 1);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_TIP && re.tip_down == 0 && re.buttons == 0);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_PROXIMITY && re.proximity_in == 0 && re.buttons == 0);
    CHECK(!pointer_raw_next(&re));

    /* Overflow shedding: move-only touch frames are shed to keep down/up transitions intact. */
    raw_touch_event(POINTER_RAW_TOUCH_DOWN, 0, 10.5, 20.5, 1.0, 2.0, 0, 0, 1920, 1080);
    raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, 0, 0, 1920, 1080);
    for (int i = 0; i < RAW_QUEUE; i++) {
        raw_touch_event(POINTER_RAW_TOUCH_MOVE, 0, 10.5 + i, 20.5, 1.0, 2.0, 0, 0, 1920, 1080);
        raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, 0, 0, 1920, 1080);
    }
    raw_touch_event(POINTER_RAW_TOUCH_UP, 0, 500.5, 20.5, 50.0, 2.0, 0, 0, 1920, 1080);
    raw_touch_event(POINTER_RAW_TOUCH_FRAME, -1, 0, 0, 0, 0, 0, 0, 1920, 1080);
    int saw_down = 0, saw_up = 0, saw_cancel = 0;
    while (pointer_raw_next(&re)) {
        if (re.kind == POINTER_RAW_TOUCH_DOWN) saw_down++;
        if (re.kind == POINTER_RAW_TOUCH_UP) saw_up++;
        if (re.kind == POINTER_RAW_CANCEL) saw_cancel++;
    }
    CHECK(saw_down == 1 && saw_up == 1 && saw_cancel == 0);

    /* Non-droppable overflow collapses cleanly to POINTER_RAW_CANCEL. */
    for (int i = 0; i < RAW_QUEUE + 10; i++) {
        raw_tablet_push((struct pointer_raw_event){ .kind = POINTER_RAW_TABLET_TIP, .tip_down = i & 1, .pressure = 0.5 },
                        POINTER_TOOL_PEN, 1, 1, caps, 100.0, 100.0, 0, 0, 1920, 1080);
    }
    saw_cancel = 0;
    while (pointer_raw_next(&re)) {
        if (re.kind == POINTER_RAW_CANCEL) saw_cancel++;
    }
    CHECK(saw_cancel >= 1);

    /* Selective gating: TOUCH-only ignores tablet raw calls; TABLET-only ignores touch raw calls. */
    CHECK(pointer_raw_direct(POINTER_RAW_TOUCH) == (POINTER_RAW_TOUCH | POINTER_RAW_TABLET));
    raw_tablet_push(tablet[0], POINTER_TOOL_PEN, 1, 1, caps, 10.0, 20.0, 0, 0, 1920, 1080);
    CHECK(!pointer_raw_pending());
    raw_touch_event(POINTER_RAW_TOUCH_DOWN, 0, 10.5, 20.5, 1.0, 2.0, 0, 0, 1920, 1080);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TOUCH_DOWN);

    CHECK(pointer_raw_direct(POINTER_RAW_TABLET) == POINTER_RAW_TOUCH);
    raw_touch_event(POINTER_RAW_TOUCH_DOWN, 0, 10.5, 20.5, 1.0, 2.0, 0, 0, 1920, 1080);
    CHECK(!pointer_raw_pending());
    raw_tablet_push(tablet[0], POINTER_TOOL_PEN, 1, 1, caps, 10.0, 20.0, 0, 0, 1920, 1080);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_TABLET_PROXIMITY);

    /* Disabling restores TUI behavior and flushes state. */
    CHECK(pointer_raw_direct(0) == POINTER_RAW_TABLET);
    CHECK(!pointer_raw_pending());
    touch_ppmm = 10.0;
    touch_down(0, 200, 300, 20, 30);
    touch_up(0);
    CHECK(pointer_next() && pointer_last()->button == BTN_LEFT && pointer_last()->pressed == 1);
    CHECK(pointer_next() && pointer_last()->button == BTN_LEFT && pointer_last()->pressed == 0);
    CHECK(!pointer_next());
    printf("%s: raw queue, sub-pixel preservation, shedding, and TUI parity\n", failures ? "FAIL" : "PASS");
}

static void tp_emit(struct tp_obs *tp, uint16_t type, uint16_t code, int32_t value, double now)
{
    struct input_event ev = { .type = type, .code = code, .value = value };
    tp_obs_feed(tp, &ev, now);
}

static void tp_slot(struct tp_obs *tp, int slot, int id, int x, int y, double now)
{
    tp_emit(tp, EV_ABS, ABS_MT_SLOT, slot, now);
    tp_emit(tp, EV_ABS, ABS_MT_TRACKING_ID, id, now);
    if (id >= 0) {
        tp_emit(tp, EV_ABS, ABS_MT_POSITION_X, x, now);
        tp_emit(tp, EV_ABS, ABS_MT_POSITION_Y, y, now);
    }
}

static void test_touchpad_gesture_superset(void)
{
    struct pointer_raw_event re;
    struct tp_obs tp;
    memset(&tp, 0, sizeof tp);
    tp.fd = -1;
    tp.min_x = 0; tp.max_x = 4000; tp.res_x = 40.0; /* 100 mm x 60 mm pad */
    tp.min_y = 0; tp.max_y = 2400; tp.res_y = 40.0;
    tp.tap_enabled = 1;

    CHECK(pointer_raw_direct(POINTER_RAW_GESTURE) == 0);

    /* 1. Right-edge 2-finger start vs center 2-finger start. */
    tp_slot(&tp, 0, 1, 3850, 1000, 1.0);
    tp_slot(&tp, 1, 2, 3700, 1200, 1.0);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 1.0);
    CHECK(tp.start_edge == POINTER_EDGE_RIGHT);
    tp_slot(&tp, 0, -1, 0, 0, 1.5);
    tp_slot(&tp, 1, -1, 0, 0, 1.5);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 1.5);
    CHECK(tp.start_edge == POINTER_EDGE_NONE && !pointer_raw_pending()); /* 500ms > TP_TAP_S: not a tap */

    tp_slot(&tp, 0, 3, 1800, 1000, 2.0);
    tp_slot(&tp, 1, 4, 2200, 1200, 2.0);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 2.0);
    CHECK(tp.start_edge == POINTER_EDGE_NONE);
    tp_slot(&tp, 0, -1, 0, 0, 2.5);
    tp_slot(&tp, 1, -1, 0, 0, 2.5);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 2.5);

    /* 2. 2-finger single tap waits for double-tap window, then emits TAP(2,1). */
    tp_slot(&tp, 0, 5, 1800, 1000, 3.00);
    tp_slot(&tp, 1, 6, 2200, 1000, 3.00);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 3.00);
    tp_slot(&tp, 0, -1, 0, 0, 3.05);
    tp_slot(&tp, 1, -1, 0, 0, 3.05);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 3.05);
    CHECK(!pointer_raw_pending() && tp.pending_fingers == 2 && tp.pending_count == 1);
    tp_obs_timer(&tp, 3.26);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_TAP &&
          re.gesture_fingers == 2 && re.gesture_count == 1 && !pointer_raw_pending());

    /* 3. 2-finger double-tap (Smart Zoom) emits TAP(2,2) immediately without TAP(2,1), even when tap_enabled=0. */
    tp.tap_enabled = 0;
    for (int k = 0; k < 2; k++) {
        double t0 = 4.00 + k * 0.10;
        tp_slot(&tp, 0, 10 + k * 2, 1800, 1000, t0);
        tp_slot(&tp, 1, 11 + k * 2, 2200, 1000, t0);
        tp_emit(&tp, EV_SYN, SYN_REPORT, 0, t0);
        tp_slot(&tp, 0, -1, 0, 0, t0 + 0.04);
        tp_slot(&tp, 1, -1, 0, 0, t0 + 0.04);
        tp_emit(&tp, EV_SYN, SYN_REPORT, 0, t0 + 0.04);
    }
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_TAP &&
          re.gesture_fingers == 2 && re.gesture_count == 2 && !pointer_raw_pending());
    /* With tap_enabled=0, a single 2-finger tap is suppressed on expiry. */
    tp_slot(&tp, 0, 15, 1800, 1000, 5.00);
    tp_slot(&tp, 1, 16, 2200, 1000, 5.00);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 5.00);
    tp_slot(&tp, 0, -1, 0, 0, 5.04);
    tp_slot(&tp, 1, -1, 0, 0, 5.04);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 5.04);
    tp_obs_timer(&tp, 5.30);
    CHECK(!pointer_raw_pending());
    tp.tap_enabled = 1;

    /* 4. 3-finger single tap -> TAP(3,1); 4- and 5-finger tap -> immediate TAP(4,1) / TAP(5,1). */
    for (int f = 0; f < 3; f++) tp_slot(&tp, f, 20 + f, 1500 + f * 300, 1000, 6.00);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 6.00);
    for (int f = 0; f < 3; f++) tp_slot(&tp, f, -1, 0, 0, 6.05);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 6.05);
    tp_obs_timer(&tp, 6.30);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_TAP &&
          re.gesture_fingers == 3 && re.gesture_count == 1 && !pointer_raw_pending());

    for (int nf = 4; nf <= 5; nf++) {
        double t0 = 7.0 + nf;
        for (int f = 0; f < nf; f++) tp_slot(&tp, f, 30 + nf * 10 + f, 800 + f * 500, 1000, t0);
        tp_emit(&tp, EV_SYN, SYN_REPORT, 0, t0);
        for (int f = 0; f < nf; f++) tp_slot(&tp, f, -1, 0, 0, t0 + 0.05);
        tp_emit(&tp, EV_SYN, SYN_REPORT, 0, t0 + 0.05);
        CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_TAP &&
              re.gesture_fingers == nf && re.gesture_count == 1 && !pointer_raw_pending());
    }

    /* 5. 3- and 4-finger ClickPad physical press/release -> PRESS(f, 1) / PRESS(f, 0), no tap. */
    for (int f = 0; f < 4; f++) tp_slot(&tp, f, 100 + f, 1000 + f * 400, 1000, 15.0);
    tp_emit(&tp, EV_KEY, BTN_LEFT, 1, 15.0);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 15.0);
    tp_emit(&tp, EV_KEY, BTN_LEFT, 0, 15.06);
    for (int f = 0; f < 4; f++) tp_slot(&tp, f, -1, 0, 0, 15.06);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 15.06);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_PRESS &&
          re.gesture_fingers == 4 && re.gesture_count == 1);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_PRESS &&
          re.gesture_fingers == 4 && re.gesture_count == 0 && !pointer_raw_pending());

    /* 6. 5-finger hold -> pinch spread (cancels hold, emits pinch begin/update/end) and update coalescing. */
    const int fx[5] = { 1600, 2000, 2400, 1800, 2200 }, fy[5] = { 1000, 800, 1000, 1400, 1400 };
    for (int f = 0; f < 5; f++) tp_slot(&tp, f, 200 + f, fx[f], fy[f], 20.0);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 20.0);
    tp_obs_timer(&tp, 20.20);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_HOLD &&
          re.gesture_fingers == 5 && re.gesture_phase == SCROLL_BEGIN);
    /* Spread all 5 fingers outward in two frames -> HOLD cancel + PINCH begin + coalesced UPDATE + END. */
    for (int step = 1; step <= 2; step++) {
        double k = 1.0 + 0.25 * step;
        for (int f = 0; f < 5; f++)
            tp_slot(&tp, f, 200 + f, (int)(2000 + (fx[f] - 2000) * k), (int)(1120 + (fy[f] - 1120) * k), 20.2 + step * 0.01);
        tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 20.2 + step * 0.01);
    }
    for (int f = 0; f < 5; f++) tp_slot(&tp, f, -1, 0, 0, 20.25);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 20.25);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_HOLD && re.gesture_phase == SCROLL_CANCEL);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_PINCH &&
          re.gesture_fingers == 5 && re.gesture_phase == SCROLL_BEGIN && fabs(re.scale - 1.0) < 1e-6);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_PINCH &&
          re.gesture_fingers == 5 && re.gesture_phase == SCROLL_UPDATE && re.scale > 1.4);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_PINCH &&
          re.gesture_fingers == 5 && re.gesture_phase == SCROLL_END && !pointer_raw_pending());

    /* 7. 5-finger parallel swipe coalesces consecutive updates in raw_push. */
    for (int f = 0; f < 5; f++) tp_slot(&tp, f, 300 + f, fx[f], fy[f], 25.0);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 25.0);
    for (int step = 1; step <= 3; step++) {
        for (int f = 0; f < 5; f++) tp_slot(&tp, f, 300 + f, fx[f] - 160 * step, fy[f], 25.0 + step * 0.01);
        tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 25.0 + step * 0.01);
    }
    for (int f = 0; f < 5; f++) tp_slot(&tp, f, -1, 0, 0, 25.05);
    tp_emit(&tp, EV_SYN, SYN_REPORT, 0, 25.05);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_SWIPE &&
          re.gesture_fingers == 5 && re.gesture_phase == SCROLL_BEGIN);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_SWIPE &&
          re.gesture_fingers == 5 && re.gesture_phase == SCROLL_UPDATE && re.dx < -100.0);
    CHECK(pointer_raw_next(&re) && re.kind == POINTER_RAW_GESTURE_SWIPE &&
          re.gesture_fingers == 5 && re.gesture_phase == SCROLL_END && !pointer_raw_pending());

    CHECK(pointer_raw_direct(0) == POINTER_RAW_GESTURE);
    printf("%s: touchpad gesture superset (edges, 2..5fg taps, 3..5fg presses, 5fg hold/pinch/swipe)\n",
           failures ? "FAIL" : "PASS");
}

int main(void)
{
    test_capabilities();
    test_json_formatters();
    test_droppable_rules();
    test_pointer_lend_match();
    test_raw_queue_and_subpixel();
    test_touchpad_gesture_superset();
    printf("%s: extdisplay touch/tablet/gesture input unit suite\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
