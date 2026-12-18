#include "periph.h"
#include "base.h"
#include "file-io.h"

#include <errno.h>
#include <limits.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void periph_put_be(uint8_t *p, size_t n, uint64_t value)
{
    while (n) {
        p[--n] = (uint8_t)value;
        value >>= 8;
    }
}

uint64_t periph_get_be(const uint8_t *p, size_t n)
{
    uint64_t value = 0;
    while (n--) value = (value << 8) | *p++;
    return value;
}

void periph_wire_put_hdr(uint8_t out[PERIPH_WIRE_HEADER], uint8_t type, uint32_t len)
{
    periph_put_be(out, 4, len);
    out[4] = type;
}

int periph_wire_get_hdr(const uint8_t in[PERIPH_WIRE_HEADER], struct periph_frame_hdr *out)
{
    if (!in || !out) return -1;
    uint32_t len = (uint32_t)periph_get_be(in, 4);
    uint8_t type = in[4];
    if (type < PERIPH_MSG_JSON || type > PERIPH_MSG_CAM_FRAME || !len ||
        len > (type == PERIPH_MSG_JSON ? PERIPH_CONTROL_MAX : PERIPH_FRAME_MAX)) return -1;
    *out = (struct periph_frame_hdr){ .len = len, .type = type };
    return 0;
}

void periph_cam_hdr_pack(uint8_t out[PERIPH_CAM_FRAME_HDR_LEN], const struct periph_cam_frame_hdr *h)
{
    periph_put_be(out, 2, h->slot);
    periph_put_be(out + 2, 4, h->seq);
    periph_put_be(out + 6, 8, (uint64_t)h->capture_ns_utc);
    periph_put_be(out + 14, 4, h->clock_unc_us);
    periph_put_be(out + 18, 2, h->width);
    periph_put_be(out + 20, 2, h->height);
    out[22] = h->fmt;
    out[23] = h->flags;
    periph_put_be(out + 24, 4, h->data_len);
}

int periph_cam_hdr_unpack(const uint8_t in[PERIPH_CAM_FRAME_HDR_LEN], struct periph_cam_frame_hdr *h)
{
    if (!in || !h) return -1;
    uint16_t width = (uint16_t)periph_get_be(in + 18, 2), height = (uint16_t)periph_get_be(in + 20, 2);
    uint8_t fmt = in[22];
    uint32_t len = (uint32_t)periph_get_be(in + 24, 4);
    if (!width || !height || fmt < PERIPH_CAM_FMT_MJPEG || fmt > PERIPH_CAM_FMT_HEVC ||
        len > PERIPH_FRAME_MAX - PERIPH_CAM_FRAME_HDR_LEN) return -1;
    uint64_t ns = periph_get_be(in + 6, 8);
    *h = (struct periph_cam_frame_hdr){
        .slot = (uint16_t)periph_get_be(in, 2), .seq = (uint32_t)periph_get_be(in + 2, 4),
        .capture_ns_utc = ns <= INT64_MAX ? (int64_t)ns : -1 - (int64_t)(UINT64_MAX - ns),
        .clock_unc_us = (uint32_t)periph_get_be(in + 14, 4), .width = width, .height = height,
        .fmt = fmt, .flags = in[23], .data_len = len,
    };
    return 0;
}

/* Each range is one block of input-event-codes.h. Left out on purpose:
 * BTN_0..BTN_9 (with ABS_X/ABS_Y udev calls them a tablet pad), mouse,
 * tool and touch buttons, every KEY_* code, relative, multitouch,
 * pressure, distance and tilt axes, ABS_MISC, switches, LEDs and sounds. */
static const struct { uint16_t type, lo, hi; } pad_codes[] = {
    { EV_KEY, BTN_JOYSTICK, BTN_THUMBR },              /* joystick and gamepad buttons */
    { EV_KEY, BTN_GEAR_DOWN, BTN_GEAR_UP },            /* wheel shifters */
    { EV_KEY, BTN_DPAD_UP, BTN_DPAD_RIGHT },
    { EV_KEY, BTN_TRIGGER_HAPPY1, BTN_TRIGGER_HAPPY40 },
    { EV_ABS, ABS_X, ABS_BRAKE },                      /* sticks, triggers, throttle, rudder, wheel, pedals */
    { EV_ABS, ABS_HAT0X, ABS_HAT3Y },
    { EV_MSC, MSC_TIMESTAMP, MSC_TIMESTAMP },           /* motion sensor sample time */
    { EV_FF, FF_RUMBLE, FF_RUMBLE },
};

int periph_pad_allowed(unsigned type, unsigned code)
{
    for (size_t i = 0; i < sizeof pad_codes / sizeof *pad_codes; i++)
        if (pad_codes[i].type == type && code >= pad_codes[i].lo && code <= pad_codes[i].hi) return 1;
    return 0;
}

int periph_pad_eligible(const unsigned long *keys)
{
    const unsigned width = CHAR_BIT * sizeof *keys;
    if (!keys || (keys[KEY_A / width] >> (KEY_A % width)) & 1) return 0;
    for (unsigned code = BTN_JOYSTICK; code <= BTN_THUMBR; code++)
        if ((keys[code / width] >> (code % width)) & 1) return 1;
    return 0;
}

int base_periph_status(const char *state_path, const char *pid_path, struct periph_status *out)
{
    if (!out) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof *out);
    if (!base_pidfile_running(pid_path ? pid_path : LOCACHY_PERIPH_PID, "periphd")) return 0;

    /* Leave an extra byte so a longer state never compares equal to active. */
    char state[sizeof "active" + 1] = "", counts[4][CONF_LINE_MAX] = {{0}};
    struct conf_field fields[] = {
        { "state", state, sizeof state, 0 },
        { "exports_hid", counts[0], sizeof counts[0], 0 },
        { "exports_cam", counts[1], sizeof counts[1], 0 },
        { "imports_hid", counts[2], sizeof counts[2], 0 },
        { "imports_cam", counts[3], sizeof counts[3], 0 },
        { "summary", out->detail, sizeof out->detail, 0 },
    };
    if (conf_read_fields(state_path ? state_path : LOCACHY_PERIPH_STATE, fields,
                         sizeof fields / sizeof *fields) < 0) {
        out->detail[0] = '\0';
        return 0;
    }
    int *values[] = { &out->exports_hid, &out->exports_cam, &out->imports_hid, &out->imports_cam };
    long long total = 0;
    for (size_t i = 0; i < sizeof values / sizeof *values; i++) {
        char *end;
        errno = 0;
        long v = strtol(counts[i], &end, 10);
        if (!errno && !*end && v > 0 && v <= INT_MAX) *values[i] = (int)v;
        total += *values[i];
    }
    if (strcmp(state, "active") || !total) return 0;
    out->active = 1;
    if (total > 1)
        snprintf(out->label, sizeof out->label, C_("panel", "Share %d"), total > INT_MAX ? INT_MAX : (int)total);
    else
        base_copy_z(out->label, sizeof out->label, (out->exports_hid || out->imports_hid) ?
                    C_("panel", "Share HID") : C_("panel", "Share CAM"));
    return 0;
}
