#include "periph.h"
#include "base.h"
#include "file-io.h"

#include <errno.h>
#include <limits.h>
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

enum hid_class {
    HID_MOUSE = 1, HID_GAMEPAD = 2, HID_KEYBOARD = 4, HID_SYSTEM_CTRL = 8, HID_VENDOR = 16,
};

enum { HID_IDS = UINT8_MAX + 1, HID_GLOBAL_DEPTH = 8 };
struct hid_global { uint32_t page, size, count, id; };
struct hid_local { uint32_t usage, min; unsigned flags; int have_usage, relative_usage, have_min; };
struct hid_report { uint64_t bytes; unsigned tail; int seen; };

/* HID Usage Tables: Generic Desktop (01), Keyboard/Keypad (07), and
 * Vendor-defined (FF00..FFFF). A range is always on one page. */
static unsigned usage_flags(uint32_t lo, uint32_t hi)
{
    uint32_t page = lo >> 16;
    if (page >= 0xff00) return HID_VENDOR;
    if (page == 7) return HID_KEYBOARD;
    if (page != 1) return 0;
    lo &= UINT16_MAX;
    hi &= UINT16_MAX;
    unsigned flags = 0;
    if (lo <= 2 && hi >= 1) flags |= HID_MOUSE;
    if ((lo <= 5 && hi >= 4) || (lo <= 8 && hi >= 8)) flags |= HID_GAMEPAD;
    if (lo <= 7 && hi >= 6) flags |= HID_KEYBOARD;
    if (lo <= 0x80 && hi >= 0x80) flags |= HID_SYSTEM_CTRL;
    return flags;
}

static uint64_t report_bytes(const struct hid_report *r, int numbered)
{
    unsigned extra = (r->tail != 0) + (r->seen && numbered);
    return r->bytes > UINT64_MAX - extra ? UINT64_MAX : r->bytes + extra;
}

/* USB HID 1.11 §6.2.2. Local items expire at each Main item. Report sizes
 * sum in bits per (type, ID), including constant/padding fields. As in Linux
 * hid-core.c, retain both short (current page) and extended Usage forms. */
static int hid_walk(const uint8_t *rdesc, size_t len, struct periph_hid_info *out,
                    struct hid_report *reports, unsigned only_type, unsigned only_id)
{
    if (!rdesc || !len || len > PERIPH_HID_RDESC_MAX) return -1;
    struct hid_global g = {0}, stack[HID_GLOBAL_DEPTH];
    struct hid_local local = {0};
    unsigned sp = 0, depth = 0, app_page = 0, classes = 0;
    int in_app = 0;
    for (size_t pos = 0; pos < len;) {
        uint8_t prefix = rdesc[pos++];
        if (prefix == 0xfe) {
            if (len - pos < 2 || rdesc[pos] > len - pos - 2) return -1;
            pos += 2u + rdesc[pos];
            continue;
        }
        unsigned n = prefix & 3u;
        if (n == 3) n = 4;
        if (n > len - pos) return -1;
        uint32_t value = 0;
        for (unsigned i = 0; i < n; i++) value |= (uint32_t)rdesc[pos++] << (8 * i);
        unsigned tag = prefix & 0xfcu;
        switch (tag) {
        case 0x04: /* Usage Page */
            if (!n || value > UINT16_MAX) return -1;
            g.page = value;
            break;
        case 0x74: g.size = value; break; /* Report Size */
        case 0x94: g.count = value; break; /* Report Count */
        case 0x84: /* Report ID */
            if (!n || value > UINT8_MAX) return -1;
            g.id = value;
            if (g.id) out->uses_report_ids = 1;
            break;
        case 0xa4: /* Push */
            if (n || sp == HID_GLOBAL_DEPTH) return -1;
            stack[sp++] = g;
            break;
        case 0xb4: /* Pop */
            if (n || !sp) return -1;
            g = stack[--sp];
            break;
        case 0x08: /* Usage */
        case 0x18: /* Usage Minimum */
        case 0x28: /* Usage Maximum */
            if (!n) return -1;
            if (n < 4) value |= g.page << 16;
            if (tag == 0x18) {
                local.min = value;
                local.have_min = 1;
                break;
            }
            if (tag == 0x28 && (!local.have_min || local.min > value ||
                               (local.min >> 16) != (value >> 16))) return -1;
            if (!local.have_usage) {
                local.usage = tag == 0x08 ? value : local.min;
                local.have_usage = 1;
                local.relative_usage = n < 4;
            }
            local.flags |= usage_flags(tag == 0x08 ? value : local.min, value);
            break;
        case 0xa0: { /* Collection */
            if (!n || value > UINT8_MAX) return -1;
            unsigned page = local.have_usage ? local.usage >> 16 : g.page;
            if (!depth) {
                in_app = value == 1;
                app_page = page;
            }
            if (in_app && page == app_page)
                classes |= (usage_flags(local.usage, local.usage) & HID_GAMEPAD) |
                           (page >= 0xff00 ? HID_VENDOR : 0);
            if (in_app || value == 1) {
                /* Linux may complete a short Usage with the latest Usage Page
                 * at a Main item (hid_concatenate_last_usage_page). Deny
                 * blocked classes under either interpretation. */
                if (local.relative_usage) {
                    uint32_t usage = (g.page << 16) | (local.usage & UINT16_MAX);
                    local.flags |= usage_flags(usage, usage);
                }
                classes |= local.flags & (HID_MOUSE | HID_KEYBOARD | HID_SYSTEM_CTRL);
            }
            depth++;
            break;
        }
        case 0xc0: /* End Collection */
            if (n || !depth) return -1;
            depth--;
            break;
        case 0x80: /* Input */
        case 0x90: /* Output */
        case 0xb0: { /* Feature */
            if (!n) return -1;
            unsigned type = tag == 0x80 ? PERIPH_HID_RT_INPUT :
                            tag == 0x90 ? PERIPH_HID_RT_OUTPUT : PERIPH_HID_RT_FEATURE;
            /* Linux maps Keyboard/Keypad fields to keys even if their
             * enclosing Application claims to be a gamepad (hid-input.c). */
            if (type == PERIPH_HID_RT_INPUT && !(value & 1u) &&
                (g.page == 7 || (local.flags & HID_KEYBOARD))) classes |= HID_KEYBOARD;
            if (!only_type || (type == only_type && g.id == only_id)) {
                struct hid_report *r = &reports[only_type ? 0 : (type - 1) * HID_IDS + g.id];
                uint64_t bits = (uint64_t)g.size * g.count;
                unsigned tail = r->tail + (unsigned)(bits % 8);
                uint64_t bytes = bits / 8 + tail / 8;
                r->bytes = r->bytes > UINT64_MAX - bytes ? UINT64_MAX : r->bytes + bytes;
                r->tail = tail % 8;
                r->seen = 1;
            }
            break;
        }
        default: break;
        }
        if (!(prefix & 0x0cu)) local = (struct hid_local){0};
    }
    if (depth || sp) return -1;
    out->has_mouse = (classes & HID_MOUSE) != 0;
    out->has_gamepad = (classes & HID_GAMEPAD) != 0;
    out->has_keyboard = (classes & HID_KEYBOARD) != 0;
    out->has_system_ctrl = (classes & HID_SYSTEM_CTRL) != 0;
    out->has_vendor = (classes & HID_VENDOR) != 0;
    out->valid = 1;
    return 0;
}

int periph_hid_classify(const uint8_t *rdesc, size_t len, struct periph_hid_info *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    struct hid_report reports[PERIPH_HID_RT_FEATURE * HID_IDS] = {{0}};
    if (hid_walk(rdesc, len, out, reports, 0, 0) < 0) {
        out->uses_report_ids = 0;
        return -1;
    }
    uint16_t *maxima[] = { &out->max_input_len, &out->max_output_len, &out->max_feature_len };
    for (size_t i = 0; i < sizeof maxima / sizeof *maxima; i++) {
        for (unsigned id = 0; id < HID_IDS; id++) {
            uint64_t n = report_bytes(&reports[i * HID_IDS + id], out->uses_report_ids);
            if (n > *maxima[i]) *maxima[i] = n > PERIPH_HID_DATA_MAX ? PERIPH_HID_DATA_MAX : (uint16_t)n;
        }
    }
    return 0;
}

int periph_hid_controller_allowed(const struct periph_hid_info *info, int has_gamepad_sibling)
{
    return info && info->valid && !info->has_keyboard && !info->has_mouse && !info->has_system_ctrl &&
           (info->has_gamepad || (info->has_vendor && has_gamepad_sibling));
}

size_t periph_hid_report_len(const uint8_t *rdesc, size_t len, uint8_t rtype, uint8_t rnum)
{
    struct periph_hid_info info = {0};
    struct hid_report r = {0};
    if (rtype < PERIPH_HID_RT_INPUT || rtype > PERIPH_HID_RT_FEATURE ||
        hid_walk(rdesc, len, &info, &r, rtype, rnum) < 0) return 0;
    uint64_t n = report_bytes(&r, info.uses_report_ids);
#if SIZE_MAX < UINT64_MAX
    if (n > SIZE_MAX) return SIZE_MAX;
#endif
    return (size_t)n;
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
