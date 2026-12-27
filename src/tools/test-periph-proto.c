#define _POSIX_C_SOURCE 200809L
#include "periph.h"
#include "tls.h"
#include <poll.h>

#include <linux/input.h>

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

static void set(unsigned long *bits, unsigned code)
{
    bits[code / (8 * sizeof *bits)] |= 1UL << (code % (8 * sizeof *bits));
}

/* The controller allowlist: what a gamepad, a wheel and a motion sensor send
 * passes; keyboard, system, consumer, pointer, touch and tool codes, tablet
 * pad buttons, relative, multitouch, pressure and tilt axes do not. */
static void test_pad_allowlist(void)
{
    static const struct { unsigned type, code; } allowed[] = {
        { EV_KEY, BTN_TRIGGER }, { EV_KEY, BTN_DEAD }, { EV_KEY, BTN_SOUTH }, { EV_KEY, BTN_MODE },
        { EV_KEY, BTN_THUMBR }, { EV_KEY, BTN_GEAR_UP }, { EV_KEY, BTN_DPAD_LEFT }, { EV_KEY, BTN_TRIGGER_HAPPY1 },
        { EV_KEY, BTN_TRIGGER_HAPPY40 }, { EV_ABS, ABS_X }, { EV_ABS, ABS_RZ }, { EV_ABS, ABS_BRAKE },
        { EV_ABS, ABS_HAT0X }, { EV_ABS, ABS_HAT3Y }, { EV_MSC, MSC_TIMESTAMP }, { EV_FF, FF_RUMBLE },
    };
    static const struct { unsigned type, code; } refused[] = {
        { EV_KEY, KEY_ESC }, { EV_KEY, KEY_A }, { EV_KEY, KEY_POWER }, { EV_KEY, KEY_SLEEP },
        { EV_KEY, KEY_HOMEPAGE }, { EV_KEY, KEY_BACK }, { EV_KEY, KEY_VOLUMEUP }, { EV_KEY, KEY_SYSRQ },
        { EV_KEY, BTN_0 }, { EV_KEY, BTN_9 }, { EV_KEY, BTN_LEFT }, { EV_KEY, BTN_TASK },
        { EV_KEY, BTN_TOOL_PEN }, { EV_KEY, BTN_TOUCH }, { EV_KEY, BTN_STYLUS }, { EV_KEY, BTN_TOOL_FINGER },
        { EV_KEY, KEY_OK }, { EV_KEY, BTN_TRIGGER_HAPPY40 + 1 }, { EV_KEY, KEY_MAX },
        { EV_ABS, ABS_PRESSURE }, { EV_ABS, ABS_DISTANCE }, { EV_ABS, ABS_TILT_X }, { EV_ABS, ABS_MISC },
        { EV_ABS, ABS_MT_SLOT }, { EV_ABS, ABS_MT_POSITION_X }, { EV_ABS, ABS_MT_TRACKING_ID },
        { EV_REL, REL_X }, { EV_REL, REL_WHEEL }, { EV_MSC, MSC_SCAN }, { EV_SW, SW_LID },
        { EV_SW, SW_TABLET_MODE }, { EV_LED, LED_CAPSL }, { EV_SND, SND_BELL }, { EV_FF, FF_CONSTANT },
        { EV_FF, FF_GAIN }, { EV_SYN, SYN_REPORT }, { EV_MAX, 0 },
    };
    for (size_t i = 0; i < sizeof allowed / sizeof *allowed; i++)
        assert(periph_pad_allowed(allowed[i].type, allowed[i].code));
    for (size_t i = 0; i < sizeof refused / sizeof *refused; i++)
        assert(!periph_pad_allowed(refused[i].type, refused[i].code));
    puts("PASS: controller allowlist keeps pad, wheel, hat and motion codes and refuses keys, pointer, touch and tablet codes");

    unsigned long keys[KEY_CNT / (8 * sizeof(long))] = {0};
    assert(!periph_pad_eligible(keys) && !periph_pad_eligible(NULL));
    set(keys, BTN_SOUTH);
    assert(periph_pad_eligible(keys));
    set(keys, KEY_A);
    assert(!periph_pad_eligible(keys));
    memset(keys, 0, sizeof keys);
    set(keys, BTN_TRIGGER);
    assert(periph_pad_eligible(keys));
    memset(keys, 0, sizeof keys);
    set(keys, BTN_DPAD_UP);
    set(keys, BTN_LEFT);
    assert(!periph_pad_eligible(keys));
    puts("PASS: a node is a controller with a joystick or gamepad button and no letter keys");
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

static void test_tls_backpressure(void)
{
    struct base_tls_io io = { .fd = -1, .ssl = &io, .write_wait = POLLOUT };
    /* A full send buffer on both sides must not stop either from reading.
     * Cross-direction TLS retries still take priority. */
    assert(base_tls_io_poll(&io, 1, 1, NULL) == (POLLIN | POLLOUT));
    io.write_wait = POLLIN;
    assert(base_tls_io_poll(&io, 1, 1, NULL) == POLLIN);
    io.write_wait = 0;
    io.read_wait = POLLOUT;
    assert(base_tls_io_poll(&io, 1, 1, NULL) == POLLOUT);
    puts("PASS: TLS can read through write backpressure and prioritizes cross-direction retries");
}

int main(void)
{
    test_tls_backpressure();
    test_wire();
    test_camera();
    test_pad_allowlist();
#ifdef __linux__
    test_status();
#else
    puts("SKIP: peripheral status PID checks require Linux /proc");
#endif
    return 0;
}
