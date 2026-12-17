#include "periph.h"
#include "base.h"
#include "file-io.h"

#include <errno.h>
#include <limits.h>
#include <linux/input-event-codes.h>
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

enum {
    HID_IDS = UINT8_MAX + 1, HID_GLOBAL_DEPTH = 8, HID_COLLECTION_DEPTH = 32, HID_SPANS = 64,
    HID_USAGE_BUDGET = 65536, /* bounds the work; real controllers declare a few hundred usages */
};
enum { PAGE_DESKTOP = 0x01, PAGE_SIMULATION = 0x02, PAGE_BUTTON = 0x09, PAGE_PID = 0x0f,
       PAGE_SENSOR = 0x20, PAGE_VENDOR = 0xff00 };
/* Full usages as Linux include/linux/hid.h spells them (HID_GD_*). */
enum { GD_POINTER = 0x10001, GD_MOUSE = 0x10002, GD_JOYSTICK = 0x10004, GD_GAMEPAD = 0x10005,
       GD_MULTI_AXIS = 0x10008 };
enum { COLLECTION_PHYSICAL = 0, COLLECTION_APPLICATION = 1 };
enum { MAIN_CONSTANT = 1u, MAIN_RELATIVE = 4u };
enum { CODE_NONE = 0, CODE_DENIED = -1, CODE_FIXED = 1 << 20 };

struct hid_global { uint32_t page, size, count, id; };
/* One Usage, or one Usage Minimum..Maximum run, completed with its page. */
struct hid_span { uint32_t lo, hi; int extended; };
struct hid_local { struct hid_span span[HID_SPANS]; unsigned count; uint32_t min; int have_min, min_extended, overflow; };
struct hid_report { uint64_t bytes; unsigned tail; int seen; };
struct hid_policy {
    struct { unsigned type; uint32_t usage; } stack[HID_COLLECTION_DEPTH];
    uint8_t keys[KEY_MAX / 8 + 1];
    uint32_t budget;
    int unsafe, gamepad, vendor;
};

/* The usage switch of hidinput_configure_usage() in Linux
 * drivers/hid/hid-input.c, reduced to a game controller allowlist. Returns
 * the EV_KEY code Linux assigns (with CODE_FIXED where it uses
 * map_key_clear, which never moves to another code), CODE_NONE where Linux
 * ignores the usage or maps it to an absolute axis, and CODE_DENIED for all
 * else: Keyboard, Consumer, Telephony, LED, Digitizer and other pages, the
 * System Control usages (0x80-0xb7: power, sleep, wake, menus) and relative
 * axes. A code above KEY_MAX is dropped by hid_map_usage() (include/linux/hid.h). */
static int hid_input_code(uint32_t usage, uint32_t application, uint32_t physical, unsigned flags, uint32_t size)
{
    unsigned page = usage >> 16, id = usage & UINT16_MAX;
    int relative = (flags & MAIN_RELATIVE) != 0;
    switch (page) {
    case 0: /* HID_UP_UNDEFINED is ignored. */
    case PAGE_SIMULATION: /* ABS_RUDDER, ABS_THROTTLE, ABS_GAS, ABS_BRAKE, ABS_WHEEL or ignored */
        return CODE_NONE;
    case PAGE_PID: /* Only Dead Band Effect maps, to BTN_DEAD. */
        return id == 0xa4 ? BTN_DEAD | CODE_FIXED : CODE_NONE;
    case PAGE_DESKTOP:
        /* X, Y, Z, Rx, Ry, Rz, Slider, Dial, Wheel: ABS_* absolute, REL_* relative. */
        if (id >= 0x30 && id <= 0x38) return relative ? CODE_DENIED : CODE_NONE;
        if (id == 0x39 || (id >= 0x90 && id <= 0x93)) return CODE_NONE; /* Hat switch, D-pad: ABS_HAT0X */
        if (id == 0x3d || id == 0x3e) return (id == 0x3d ? BTN_START : BTN_SELECT) | CODE_FIXED;
        return CODE_DENIED;
    case PAGE_BUTTON: {
        /* field->application picks the block: joystick and gamepad buttons past
         * 16 continue at BTN_TRIGGER_HAPPY. Any other application falls back to
         * field->physical and then BTN_MISC, where Button 17 is BTN_LEFT. */
        int code = (int)((id - 1u) & UINT16_MAX);
        if (application == GD_JOYSTICK || application == GD_GAMEPAD)
            return code <= 0xf ? code + (application == GD_JOYSTICK ? BTN_JOYSTICK : BTN_GAMEPAD) :
                   code + BTN_TRIGGER_HAPPY - 0x10;
        if (application != GD_MULTI_AXIS || physical == GD_MOUSE || physical == GD_POINTER) return CODE_DENIED;
        return code + (physical == GD_JOYSTICK ? BTN_JOYSTICK : physical == GD_GAMEPAD ? BTN_GAMEPAD : BTN_MISC);
    }
    case 0xff00: case 0xffbc: case 0xff09: case 0xff43:
        return CODE_NONE; /* HID_UP_MSVENDOR, HID_UP_LOGIVENDOR{,2,3} are ignored. */
    case 0xff7f: /* HID_UP_HPVENDOR: KEY_PRINT, KEY_HP..KEY_QUESTION, KEY_EMAIL..KEY_SHOP */
        return id == 0x21 || (id >= 0x70 && id <= 0x73) || (id >= 0x80 && id <= 0x86) ? CODE_DENIED : CODE_NONE;
    case 0xff01: /* HID_UP_HPVENDOR2: KEY_MICMUTE, KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP */
        return id == 1 || id == 3 || id == 4 ? CODE_DENIED : CODE_NONE;
    }
    if (page < PAGE_VENDOR) return CODE_DENIED;
    /* Other vendor pages take the "unknown" path: BTN_MISC for a one-bit
     * field, REL_MISC for a relative one, otherwise ABS_MISC. */
    return size == 1 ? BTN_MISC : relative ? CODE_DENIED : CODE_NONE;
}

/* Apply the allowlist to one Main item as Linux hid-core.c sees it: a
 * collection's usage is its first one (open_collection), and a field's
 * application and physical usages are those of the innermost enclosing
 * collections of each type (hid_lookup_collection). */
static void hid_policy_main(struct hid_policy *p, const struct hid_local *l, const struct hid_global *g,
                            unsigned tag, uint32_t value, unsigned depth)
{
    if (p->unsafe) return;
    if (l->overflow) goto unsafe;
    if (tag == 0xa0) {
        uint32_t usage = l->count ? l->span[0].lo : 0;
        /* hid_scan_collection() would hand the device to hid-sensor-hub. */
        if ((g->page == PAGE_SENSOR && value <= COLLECTION_APPLICATION) || depth >= HID_COLLECTION_DEPTH) goto unsafe;
        if (value == COLLECTION_APPLICATION) {
            if (usage == GD_JOYSTICK || usage == GD_GAMEPAD || usage == GD_MULTI_AXIS) p->gamepad = 1;
            else if (usage >> 16 >= PAGE_VENDOR) p->vendor = 1;
            else goto unsafe;
        }
        p->stack[depth].type = value;
        p->stack[depth].usage = usage;
        return;
    }
    /* hidinput_configure_usage() skips constant fields and a Report Count of
     * zero; hid_add_field() keeps no field without usages (padding). */
    if ((value & MAIN_CONSTANT) || !l->count || !g->count) return;
    uint32_t found[COLLECTION_APPLICATION + 1] = {0};
    for (unsigned i = depth, seen = 0; i-- && seen != 3;) {
        unsigned type = p->stack[i].type;
        if (type > COLLECTION_APPLICATION || (seen & (1u << type))) continue;
        found[type] = p->stack[i].usage;
        seen |= 1u << type;
    }
    const struct hid_span *s = l->span, *end = l->span + l->count;
    uint32_t usage = s->lo;
    for (uint32_t n = 1;; n++) {
        int code = hid_input_code(usage, found[COLLECTION_APPLICATION], found[COLLECTION_PHYSICAL], value, g->size);
        if (code == CODE_DENIED || !p->budget--) goto unsafe;
        /* Only Input fields create keys. Replay the search for a free code that
         * HID_QUIRK_INCREMENT_USAGE_ON_DUPLICATE does after "mapped:": a peer
         * chooses the vendor and product IDs that select kernel quirks. */
        int key = code & ~CODE_FIXED;
        if (tag == 0x80 && key > 0 && key <= KEY_MAX) {
            while (!(code & CODE_FIXED) && key <= KEY_MAX && ((p->keys[key / 8] >> (key % 8)) & 1)) key++;
            if (key <= KEY_MAX) {
                p->keys[key / 8] |= (uint8_t)(1u << (key % 8));
                /* BTN_MISC..BTN_9, the joystick and gamepad blocks, BTN_TRIGGER_HAPPY. */
                if (!((key >= BTN_MISC && key < BTN_MOUSE) || (key >= BTN_JOYSTICK && key < BTN_DIGI) ||
                      key >= BTN_TRIGGER_HAPPY)) goto unsafe;
            }
        }
        if (usage != s->hi) usage++;
        else if (s + 1 < end) usage = (++s)->lo;
        /* hid_add_field() repeats the last usage up to the Report Count. */
        else if (tag != 0x80 || n >= g->count) return;
    }
unsafe:
    p->unsafe = 1;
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
    struct hid_policy policy = { .budget = HID_USAGE_BUDGET };
    unsigned sp = 0, depth = 0;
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
        /* At a Main item hid_concatenate_last_usage_page() gives short usages
         * after the last one already on the current Usage Page that page.
         * Kernels before it kept the declared page: refuse such a usage. */
        for (unsigned i = (prefix & 0x0cu) ? 0 : local.count; i--;) {
            if (local.span[i].extended) continue;
            if ((local.span[i].lo >> 16) != g.page) policy.unsafe = 1;
            break;
        }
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
                local.min_extended = n == 4;
                break;
            }
            /* hid-core.c adds a range with the size of Usage Maximum, so a
             * range whose ends differ in page or form is refused. */
            if (tag == 0x28 && (!local.have_min || local.min > value || (local.min >> 16) != (value >> 16) ||
                               local.min_extended != (n == 4))) return -1;
            if (local.count == HID_SPANS) local.overflow = 1;
            else local.span[local.count++] = (struct hid_span){ tag == 0x08 ? value : local.min, value, n == 4 };
            break;
        case 0xa0: /* Collection */
            if (!n || value > UINT8_MAX) return -1;
            hid_policy_main(&policy, &local, &g, tag, value, depth);
            depth++;
            break;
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
            hid_policy_main(&policy, &local, &g, tag, value, depth);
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
        if (!(prefix & 0x0cu)) {
            local.count = 0;
            local.have_min = local.overflow = 0;
        }
    }
    if (depth || sp) return -1;
    out->safe = !policy.unsafe;
    out->has_gamepad = policy.gamepad;
    out->has_vendor = policy.vendor;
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

int periph_hid_controller_allowed(const struct periph_hid_info *info, int vendor_interface_ok)
{
    return info && info->valid && info->safe && (info->has_gamepad || (info->has_vendor && vendor_interface_ok));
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
