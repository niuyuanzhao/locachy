#define _POSIX_C_SOURCE 200809L
#include "periph.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static void test_wire(void)
{
    uint8_t field[10] = { [0] = 0xa5, [9] = 0x5a };
    periph_put_be(field + 1, 2, 0x91a2);
    periph_put_be(field + 3, 4, UINT32_C(0xf1234567));
    const uint8_t fields[] = { 0xa5, 0x91, 0xa2, 0xf1, 0x23, 0x45, 0x67, 0, 0, 0x5a };
    assert(!memcmp(field, fields, sizeof field));
    assert(periph_get_be(field + 1, 2) == 0x91a2 && periph_get_be(field + 3, 4) == UINT32_C(0xf1234567));
    periph_put_be(field + 1, 8, UINT64_C(0x8091a2b3c4d5e6f7));
    assert(field[0] == 0xa5 && field[9] == 0x5a &&
           periph_get_be(field + 1, 8) == UINT64_C(0x8091a2b3c4d5e6f7));
    uint8_t wire[PERIPH_WIRE_HEADER];
    struct periph_frame_hdr frame;
    const uint8_t expected[] = { 0, 0x12, 0x34, 0x56, PERIPH_MSG_CAM_FRAME };
    periph_wire_put_hdr(wire, PERIPH_MSG_CAM_FRAME, 0x123456u);
    assert(!memcmp(wire, expected, sizeof wire));
    assert(!periph_wire_get_hdr(wire, &frame) && frame.type == PERIPH_MSG_CAM_FRAME && frame.len == 0x123456u);
    for (uint8_t t = PERIPH_MSG_JSON; t <= PERIPH_MSG_CAM_FRAME; t++) {
        uint32_t max = t == PERIPH_MSG_JSON ? PERIPH_CONTROL_MAX : PERIPH_FRAME_MAX;
        periph_wire_put_hdr(wire, t, max);
        assert(!periph_wire_get_hdr(wire, &frame) && frame.type == t && frame.len == max);
        periph_wire_put_hdr(wire, t, 1);
        assert(!periph_wire_get_hdr(wire, &frame) && frame.len == 1);
        periph_wire_put_hdr(wire, t, max + 1);
        assert(periph_wire_get_hdr(wire, &frame) == -1);
        periph_wire_put_hdr(wire, t, 0);
        assert(periph_wire_get_hdr(wire, &frame) == -1);
    }
    periph_wire_put_hdr(wire, 0, 1);
    assert(periph_wire_get_hdr(wire, &frame) == -1);
    periph_wire_put_hdr(wire, PERIPH_MSG_CAM_FRAME + 1, 1);
    assert(periph_wire_get_hdr(wire, &frame) == -1);
    puts("PASS: peripheral framing byte order, message types and per-type size limits");
}

static void test_camera(void)
{
    struct periph_cam_frame_hdr h = {
        .slot = 0x1234, .seq = 0x56789abc, .capture_ns_utc = -2,
        .clock_unc_us = 0x01020304, .width = 0x0506, .height = 0x0708,
        .fmt = PERIPH_CAM_FMT_NV12, .flags = PERIPH_CAM_FLAG_SOE | PERIPH_CAM_FLAG_CLOCK_SYNCED,
        .data_len = 0x12345,
    };
    const uint8_t expected[] = {
        0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
        1, 2, 3, 4, 5, 6, 7, 8, PERIPH_CAM_FMT_NV12, 5, 0, 1, 0x23, 0x45,
    };
    uint8_t frame[PERIPH_CAM_FRAME_HDR_LEN];
    struct periph_cam_frame_hdr decoded;
    periph_cam_hdr_pack(frame, &h);
    assert(sizeof frame == sizeof expected && !memcmp(frame, expected, sizeof frame));
    assert(!periph_cam_hdr_unpack(frame, &decoded));
    assert(decoded.slot == h.slot && decoded.seq == h.seq && decoded.capture_ns_utc == h.capture_ns_utc &&
           decoded.clock_unc_us == h.clock_unc_us && decoded.width == h.width && decoded.height == h.height &&
           decoded.fmt == h.fmt && decoded.flags == h.flags && decoded.data_len == h.data_len);
    h.data_len = PERIPH_FRAME_MAX - PERIPH_CAM_FRAME_HDR_LEN;
    h.width = UINT16_MAX;
    h.height = 1;
    for (uint8_t fmt = PERIPH_CAM_FMT_MJPEG; fmt <= PERIPH_CAM_FMT_HEVC; fmt++) {
        h.fmt = fmt;
        h.capture_ns_utc = fmt % 2 ? INT64_MIN : INT64_MAX;
        periph_cam_hdr_pack(frame, &h);
        assert(!periph_cam_hdr_unpack(frame, &decoded));
        assert(decoded.capture_ns_utc == h.capture_ns_utc && decoded.width == h.width &&
               decoded.fmt == h.fmt && decoded.data_len == h.data_len);
    }
    h.data_len++;
    periph_cam_hdr_pack(frame, &h);
    assert(periph_cam_hdr_unpack(frame, &decoded) == -1);
    h.data_len = 0;
    h.fmt = 0;
    periph_cam_hdr_pack(frame, &h);
    assert(periph_cam_hdr_unpack(frame, &decoded) == -1);
    h.fmt = PERIPH_CAM_FMT_HEVC + 1;
    periph_cam_hdr_pack(frame, &h);
    assert(periph_cam_hdr_unpack(frame, &decoded) == -1);
    h.fmt = PERIPH_CAM_FMT_MJPEG;
    h.width = 0;
    periph_cam_hdr_pack(frame, &h);
    assert(periph_cam_hdr_unpack(frame, &decoded) == -1);
    h.width = 1;
    h.height = 0;
    periph_cam_hdr_pack(frame, &h);
    assert(periph_cam_hdr_unpack(frame, &decoded) == -1);
    puts("PASS: camera header byte order, signed timestamps, formats, dimensions and data bounds");
}

static void test_hid_sizes(void)
{
    const uint8_t gamepad[] = {
        0x05, 1, 0x09, 5, 0xa1, 1,             /* Gamepad application */
        0x75, 3, 0x95, 3, 0x81, 2, 0x81, 1,    /* Input 9 + 9 bits, including padding */
        0x91, 2, 0x95, 1, 0xb1, 2, 0xc0,       /* Output 9, Feature 3 */
    };
    const uint8_t numbered[] = {
        0x0b, 5, 0, 1, 0, 0xa1, 1,            /* Extended Gamepad Usage */
        0x85, 1, 0x75, 3, 0x95, 1, 0x81, 2,    /* ID 1 Input 3 bits */
        0xa4, 0x85, 2, 0x75, 8, 0x95, 3,       /* Save ID and sizing, select ID 2 */
        0xfe, 2, 0x42, 0xc0, 0xb4,            /* Long item payload is not short items */
        0x81, 2, 0x91, 2, 0xb4,               /* ID 2 Input 24, Output 24 */
        0x81, 2, 0xb1, 2, 0xc0,               /* ID 1 Input 3 + 3, Feature 3 */
    };
    const uint8_t oversized[] = {
        0x05, 1, 0x09, 5, 0xa1, 1, 0x85, 7,
        0x75, 8, 0x96, 0, 0x10, 0x81, 2, 0xc0, /* 4096 data bytes + ID */
    };
    struct periph_hid_info i;
    assert(!periph_hid_classify(gamepad, sizeof gamepad, &i));
    assert(i.has_gamepad && !i.uses_report_ids && periph_hid_controller_allowed(&i, 0));
    assert(i.max_input_len == 3 && i.max_output_len == 2 && i.max_feature_len == 1);
    assert(periph_hid_report_len(gamepad, sizeof gamepad, PERIPH_HID_RT_INPUT, 0) == 3);
    assert(periph_hid_report_len(gamepad, sizeof gamepad, PERIPH_HID_RT_OUTPUT, 0) == 2);
    assert(periph_hid_report_len(gamepad, sizeof gamepad, PERIPH_HID_RT_FEATURE, 0) == 1);
    assert(!periph_hid_report_len(gamepad, sizeof gamepad, PERIPH_HID_RT_INPUT, 1));
    assert(!periph_hid_classify(numbered, sizeof numbered, &i));
    assert(i.has_gamepad && i.uses_report_ids && periph_hid_controller_allowed(&i, 0));
    assert(i.max_input_len == 4 && i.max_output_len == 4 && i.max_feature_len == 2);
    assert(periph_hid_report_len(numbered, sizeof numbered, PERIPH_HID_RT_INPUT, 1) == 2);
    assert(periph_hid_report_len(numbered, sizeof numbered, PERIPH_HID_RT_INPUT, 2) == 4);
    assert(periph_hid_report_len(numbered, sizeof numbered, PERIPH_HID_RT_OUTPUT, 2) == 4);
    assert(periph_hid_report_len(numbered, sizeof numbered, PERIPH_HID_RT_FEATURE, 1) == 2);
    assert(!periph_hid_report_len(numbered, sizeof numbered, PERIPH_HID_RT_OUTPUT, 1));
    assert(!periph_hid_report_len(numbered, sizeof numbered, PERIPH_HID_RT_INPUT, 0));
    assert(!periph_hid_report_len(numbered, sizeof numbered, 0, 1));
    assert(!periph_hid_classify(oversized, sizeof oversized, &i) && i.max_input_len == PERIPH_HID_DATA_MAX);
    assert(periph_hid_report_len(oversized, sizeof oversized, PERIPH_HID_RT_INPUT, 7) == PERIPH_HID_DATA_MAX + 1);
    puts("PASS: HID report sizing by type and ID, bit rounding, push/pop, long items and clamping");
}

/* Classify a descriptor that parses; return whether a peer may import it. */
static int importable(const uint8_t *rdesc, size_t len, struct periph_hid_info *i)
{
    assert(!periph_hid_classify(rdesc, len, i) && i->valid);
    return periph_hid_controller_allowed(i, 1);
}

static void test_hid_policy(void)
{
    /* Ordinary gamepad: axes in a Pointer physical collection (as several
     * controllers declare), hat, 16 buttons, Start (the same code as Button
     * 12), vendor input and a vendor output report. */
    const uint8_t gamepad[] = {
        0x05, 1, 0x09, 5, 0xa1, 1, 0x85, 1, 0x09, 1, 0xa1, 0,
        0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35,
        0x15, 0, 0x26, 0xff, 0, 0x75, 8, 0x95, 4, 0x81, 2, 0xc0,
        0x09, 0x39, 0x15, 0, 0x25, 7, 0x75, 4, 0x95, 1, 0x81, 0x42, 0x81, 3,
        0x05, 9, 0x19, 1, 0x29, 0x10, 0x15, 0, 0x25, 1, 0x75, 1, 0x95, 0x10, 0x81, 2,
        0x05, 1, 0x09, 0x3d, 0x95, 1, 0x81, 2, 0x75, 7, 0x81, 3,
        0x06, 0, 0xff, 0x09, 0x20, 0x75, 8, 0x95, 8, 0x81, 2,
        0x85, 2, 0x09, 0x21, 0x95, 4, 0x91, 2, 0xc0,
    };
    /* Attack: a gamepad with a System Power Down field (KEY_POWER). */
    const uint8_t power_key[] = {
        0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x01, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x09, 0x81, 0x81, 0x02, 0x75, 0x06, 0x95, 0x01,
        0x81, 0x03, 0xc0,
    };
    /* Attack: Buttons 17-19 (BTN_LEFT..BTN_MIDDLE) and relative X/Y. */
    const uint8_t pointer[] = {
        0x05, 0x01, 0x09, 0x00, 0xa1, 0x01, 0x05, 0x09, 0x19, 0x11, 0x29, 0x13, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x75, 0x05, 0x95, 0x01, 0x81, 0x03, 0x05, 0x01, 0x09, 0x30,
        0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0,
    };
    uint8_t desktop[] = { 0x05, 1, 0x09, 0, 0xa1, 1, 0xc0 };
    const uint8_t denied_apps[] = { 0, 1, 2, 6, 7, 0x80 };
    const uint8_t composite[] = { 0x05, 1, 0x09, 5, 0xa1, 1, 0xc0, 0x09, 6, 0xa1, 1, 0xc0 };
    /* Button 1 under a Mouse physical collection: BTN_LEFT in a multi-axis
     * application, BTN_SOUTH once the application is a gamepad. */
    uint8_t physical_mouse[] = {
        0x05, 1, 0x09, 8, 0xa1, 1, 0x09, 2, 0xa1, 0, 0x05, 9, 0x09, 1, 0x15, 0, 0x25, 1,
        0x75, 1, 0x95, 1, 0x81, 2, 0x95, 7, 0x81, 3, 0xc0, 0xc0,
    };
    const uint8_t keyboard_field[] = {
        0x05, 1, 0x09, 5, 0xa1, 1, 0x05, 7, 0x19, 4, 0x29, 9,
        0x75, 8, 0x95, 1, 0x81, 0, 0xc0,
    };
    const uint8_t consumer_home[] = {
        0x05, 1, 0x09, 5, 0xa1, 1, 0x05, 0x0c, 0x0a, 0x23, 0x02, 0x15, 0, 0x25, 1,
        0x75, 1, 0x95, 1, 0x81, 2, 0x75, 7, 0x81, 3, 0xc0,
    };
    uint8_t axis[] = { 0x05, 1, 0x09, 5, 0xa1, 1, 0x09, 0x30, 0x15, 0x81, 0x25, 0x7f, 0x75, 8, 0x95, 1, 0x81, 2, 0xc0 };
    /* Repeating Button 16 past the gamepad block reaches BTN_DIGI under
     * HID_QUIRK_INCREMENT_USAGE_ON_DUPLICATE. */
    const uint8_t repeated[] = {
        0x05, 1, 0x09, 5, 0xa1, 1, 0x05, 9, 0x09, 0x10, 0x15, 0, 0x25, 1,
        0x75, 1, 0x95, 2, 0x81, 2, 0x75, 6, 0x95, 1, 0x81, 3, 0xc0,
    };
    /* One-bit fields on an unlisted vendor page become BTN_MISC + n. */
    uint8_t vendor_bits[] = {
        0x05, 1, 0x09, 5, 0xa1, 1, 0x06, 2, 0xff, 0x09, 1, 0x15, 0, 0x25, 1,
        0x75, 1, 0x95, 16, 0x81, 2, 0x75, 8, 0x95, 1, 0x81, 3, 0xc0,
    };
    const uint8_t vendor[] = { 0x06, 0, 0xff, 0x09, 1, 0xa1, 1, 0xc0 };
    const uint8_t vendor_key[] = {
        0x06, 0x7f, 0xff, 0x09, 1, 0xa1, 1, 0x09, 0x21, 0x75, 1, 0x95, 1, 0x81, 2, 0x75, 7, 0x81, 3, 0xc0,
    };
    const uint8_t sensor[] = { 0x05, 1, 0x09, 5, 0xa1, 1, 0x05, 0x20, 0xa1, 0, 0xc0, 0xc0 };
    const uint8_t late_page[] = { 0x06, 0, 0xff, 0x09, 6, 0x05, 1, 0xa1, 1, 0xc0 };
    struct periph_hid_info i;

    assert(importable(gamepad, sizeof gamepad, &i) && i.safe && i.has_gamepad && i.uses_report_ids);
    assert(periph_hid_controller_allowed(&i, 0));
    assert(!importable(power_key, sizeof power_key, &i) && i.has_gamepad && !i.safe);
    assert(!importable(pointer, sizeof pointer, &i) && !i.safe);
    puts("PASS: HID field policy keeps an ordinary gamepad and refuses power-key and pointer descriptors");

    for (size_t j = 0; j < sizeof denied_apps; j++) {
        desktop[3] = denied_apps[j];
        assert(!importable(desktop, sizeof desktop, &i) && !i.safe);
    }
    assert(!importable(composite, sizeof composite, &i) && i.has_gamepad && !i.safe);
    assert(!importable(physical_mouse, sizeof physical_mouse, &i) && !i.safe);
    physical_mouse[3] = 5;
    assert(importable(physical_mouse, sizeof physical_mouse, &i));
    assert(!importable(keyboard_field, sizeof keyboard_field, &i));
    assert(!importable(consumer_home, sizeof consumer_home, &i));
    assert(importable(axis, sizeof axis, &i));
    axis[sizeof axis - 2] = 6; /* Relative: REL_X */
    assert(!importable(axis, sizeof axis, &i));
    assert(!importable(repeated, sizeof repeated, &i));
    assert(importable(vendor_bits, sizeof vendor_bits, &i));
    vendor_bits[18] = 17; /* The 17th becomes BTN_LEFT. */
    assert(!importable(vendor_bits, sizeof vendor_bits, &i));
    assert(importable(vendor, sizeof vendor, &i) && i.has_vendor && !i.has_gamepad);
    assert(!periph_hid_controller_allowed(&i, 0));
    assert(!importable(vendor_key, sizeof vendor_key, &i) && i.has_vendor);
    assert(!importable(sensor, sizeof sensor, &i));
    assert(!importable(late_page, sizeof late_page, &i));
    assert(!periph_hid_controller_allowed(NULL, 1));
    puts("PASS: HID field policy follows hid-input: applications, physical buttons, consumer keys, relative axes, "
         "duplicate codes, vendor pages and sensor hubs");
}

static void test_hid_invalid(void)
{
    const uint8_t invalid[][9] = {
        { 0x05 }, { 0xfe, 1 }, { 0xfe, 2, 0, 1 }, { 0xb4 }, { 0xc0 }, { 0xa1, 1 },
        { 0xa4, 0xa4, 0xa4, 0xa4, 0xa4, 0xa4, 0xa4, 0xa4, 0xa4 },
        { 0x86, 0, 1 }, { 0xa4 },
    };
    const size_t sizes[] = { 1, 2, 4, 1, 1, 2, 9, 3, 1 };
    const uint8_t large[PERIPH_HID_RDESC_MAX + 1] = {0};
    struct periph_hid_info i;
    for (size_t j = 0; j < sizeof sizes / sizeof *sizes; j++) {
        i.valid = 1;
        assert(periph_hid_classify(invalid[j], sizes[j], &i) == -1 && !i.valid);
        assert(!periph_hid_controller_allowed(&i, 1));
        assert(!periph_hid_report_len(invalid[j], sizes[j], PERIPH_HID_RT_INPUT, 0));
    }
    assert(periph_hid_classify(large, 0, &i) == -1 && !i.valid);
    assert(periph_hid_classify(large, sizeof large, &i) == -1 && !i.valid);
    puts("PASS: HID parser rejects truncated items, unbalanced collections and bad global stacks");
}

#ifdef __linux__
static void write_state(const char *path, const char *state, const char *counts)
{
    FILE *f = fopen(path, "w");
    assert(f && fprintf(f, "state=\"%s\"\n%s\nsummary=\"Import from peer\"\n", state, counts) > 0);
    assert(!fclose(f));
}

static void write_pid(const char *path, pid_t pid)
{
    FILE *f = fopen(path, "w");
    assert(f && fprintf(f, "%jd\n", (intmax_t)pid) > 0);
    assert(!fclose(f));
}

static void test_status(void)
{
    assert(!setenv("LOCACHY_LANG", "C", 1));
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char root[strlen(tmp) + sizeof "/locachy-periph-test.XXXXXX"];
    snprintf(root, sizeof root, "%s/locachy-periph-test.XXXXXX", tmp);
    assert(mkdtemp(root));
    char state_path[sizeof root + sizeof "/state"], pid_path[sizeof root + sizeof "/pid"];
    snprintf(state_path, sizeof state_path, "%s/state", root);
    snprintf(pid_path, sizeof pid_path, "%s/pid", root);
    write_state(state_path, "active", "exports_hid=1");
    struct periph_status s;
    memset(&s, 0xff, sizeof s);
    assert(!base_periph_status(state_path, pid_path, &s) && !s.active && !s.exports_hid && !*s.detail);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) _exit(0);
    assert(waitpid(child, NULL, 0) == child);
    write_pid(pid_path, child);
    assert(!base_periph_status(state_path, pid_path, &s) && !s.active && !s.exports_hid);
    assert(!prctl(PR_SET_NAME, "periphd-wrong", 0L, 0L, 0L));
    write_pid(pid_path, getpid());
    assert(!base_periph_status(state_path, pid_path, &s) && !s.active && !s.exports_hid);
    assert(!prctl(PR_SET_NAME, "periphd", 0L, 0L, 0L));
    assert(!base_periph_status(state_path, pid_path, &s) && s.active && s.exports_hid == 1 && !s.imports_cam);
    assert(!strcmp(s.label, "Share HID") && !strcmp(s.detail, "Import from peer"));
    write_state(state_path, "active", "imports_cam=1");
    assert(!base_periph_status(state_path, pid_path, &s) && s.active && s.imports_cam == 1);
    assert(!strcmp(s.label, "Share CAM"));
    write_state(state_path, "active", "exports_cam=1\nimports_hid=1");
    assert(!base_periph_status(state_path, pid_path, &s) && s.active && s.exports_cam == 1 && s.imports_hid == 1);
    assert(!strcmp(s.label, "Share 2"));
    write_state(state_path, "active", "exports_hid=0\nimports_cam=0");
    assert(!base_periph_status(state_path, pid_path, &s) && !s.active && !*s.label);
    write_state(state_path, "active", "exports_hid=1x\nimports_cam=-1");
    assert(!base_periph_status(state_path, pid_path, &s) && !s.active && !*s.label);
    write_state(state_path, "active-extra", "exports_hid=1");
    assert(!base_periph_status(state_path, pid_path, &s) && !s.active && !*s.label);
    assert(!unlink(state_path) && !unlink(pid_path) && !rmdir(root));
    puts("PASS: peripheral status needs the correct live daemon and a nonempty active session");
}
#endif

int main(void)
{
    test_wire();
    test_camera();
    test_hid_sizes();
    test_hid_policy();
    test_hid_invalid();
#ifdef __linux__
    test_status();
#else
    puts("SKIP: peripheral status PID checks require Linux /proc");
#endif
    return 0;
}
