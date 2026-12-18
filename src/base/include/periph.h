/*
 * OS-agnostic cross-machine peripheral exchange protocol (locachy-periph-v2),
 * the shared game controller event allowlist, and live sharing state reader.
 *
 * Pure C99/POSIX (glibc and static musl clean): zero OS kernel structs appear
 * on the wire. Each operating system adapts this wire format to its native
 * subsystem (Linux: evdev <-> uinput, V4L2 <-> PipeWire Video/Source;
 * macOS/Windows companions speak the exact same wire framing).
 */
#ifndef LOCACHY_PERIPH_H
#define LOCACHY_PERIPH_H

#include <stddef.h>
#include <stdint.h>

#define LOCACHY_PERIPH_ALPN         "locachy-periph-v2"
#define LOCACHY_PERIPH_DEFAULT_PORT 27185
#define LOCACHY_PERIPH_SOCK         "/run/locachy/periph.sock"
#define LOCACHY_PERIPH_STATE        "/run/locachy/periph-state"
#define LOCACHY_PERIPH_PID          "/run/locachy/periphd.pid"

/* Wire framing: [uint32 BE payload_len][uint8 msg_type][payload]. */
#define PERIPH_WIRE_HEADER  5u
#define PERIPH_CONTROL_MAX  32768u
#define PERIPH_FRAME_MAX    (4u * 1024u * 1024u)

/* A shared game controller crosses as the events its own driver produces on
 * the computer it is plugged into, numbered as linux/input-event-codes.h
 * numbers them (other systems' adapters translate to and from these). One
 * controller has up to PERIPH_PAD_PARTS parts: the pad and its motion sensors. */
#define PERIPH_PAD_PARTS      4u
#define PERIPH_PAD_EVENTS_MAX 128u /* events in one PERIPH_MSG_PAD_EVENTS frame */
#define PERIPH_PAD_EFFECTS    16u  /* rumble effects one part can hold */

enum periph_msg_type {
    PERIPH_MSG_JSON       = 1,
    PERIPH_MSG_PAD_EVENTS = 2, /* [u16 slot][u8 part][u8 n][n x ([u16 type][u16 code][i32 value])], one input frame */
    PERIPH_MSG_PAD_RUMBLE = 3, /* [u16 slot][u8 part][u8 effect][u8 op][u16 strong][u16 weak][u16 length_ms][u16 delay_ms][i32 count] */
    PERIPH_MSG_CAM_FRAME  = 4, /* [u16 slot][u32 seq][i64 capture_ns_utc][u32 clock_unc_us][u16 w][u16 h][u8 fmt][u8 flags][u32 len][bytes] */
};

/* Rumble requests go from the computer using the controller to the one it is
 * plugged into: SET stores effect (strong, weak, length, delay), PLAY starts
 * it count times (0 stops it), ERASE drops it. */
enum periph_rumble_op { PERIPH_RUMBLE_SET = 1, PERIPH_RUMBLE_PLAY = 2, PERIPH_RUMBLE_ERASE = 3 };

/* Camera pixel / bitstream formats on the wire. */
enum periph_cam_fmt {
    PERIPH_CAM_FMT_MJPEG = 1,
    PERIPH_CAM_FMT_YUYV  = 2,
    PERIPH_CAM_FMT_NV12  = 3,
    PERIPH_CAM_FMT_H264  = 4,
    PERIPH_CAM_FMT_HEVC  = 5,
};

#define PERIPH_CAM_FLAG_SOE          (1u << 0) /* capture_ns_utc is start-of-exposure */
#define PERIPH_CAM_FLAG_KEYFRAME     (1u << 1)
#define PERIPH_CAM_FLAG_CLOCK_SYNCED (1u << 2) /* peer clock verified within sub-ms / NTP */

/* Encoded binary sizes (excluding the 5-byte wire frame header). */
#define PERIPH_PAD_EVENTS_HDR_LEN 4u  /* u16 slot + u8 part + u8 n */
#define PERIPH_PAD_EVENT_LEN      8u  /* u16 type + u16 code + i32 value */
#define PERIPH_PAD_EVENTS_MAX_LEN (PERIPH_PAD_EVENTS_HDR_LEN + PERIPH_PAD_EVENTS_MAX * PERIPH_PAD_EVENT_LEN)
#define PERIPH_PAD_RUMBLE_LEN     17u /* u16 slot + u8 part + u8 effect + u8 op + 4 x u16 + i32 count */
#define PERIPH_CAM_FRAME_HDR_LEN  28u /* u16 slot + u32 seq + i64 ns + u32 unc + u16 w + u16 h + u8 fmt + u8 flags + u32 len */

struct periph_frame_hdr {
    uint32_t len;
    uint8_t type;
};

struct periph_cam_frame_hdr {
    uint16_t slot;
    uint32_t seq;
    int64_t capture_ns_utc;
    uint32_t clock_unc_us;
    uint16_t width;
    uint16_t height;
    uint8_t fmt;
    uint8_t flags;
    uint32_t data_len;
};

/* Read or write a big-endian integer at an unaligned address (1-8 bytes). */
void periph_put_be(uint8_t *p, size_t n, uint64_t value);
uint64_t periph_get_be(const uint8_t *p, size_t n);

/* Wire frame header pack/unpack (big-endian). Returns 0 on valid frame, -1 on error. */
void periph_wire_put_hdr(uint8_t out[PERIPH_WIRE_HEADER], uint8_t type, uint32_t len);
int periph_wire_get_hdr(const uint8_t in[PERIPH_WIRE_HEADER], struct periph_frame_hdr *out);

void periph_cam_hdr_pack(uint8_t out[PERIPH_CAM_FRAME_HDR_LEN], const struct periph_cam_frame_hdr *h);
int periph_cam_hdr_unpack(const uint8_t in[PERIPH_CAM_FRAME_HDR_LEN], struct periph_cam_frame_hdr *h);

/* 1 if a shared controller may carry event (type, code): EV_KEY joystick,
 * gamepad, wheel shifter, d-pad and extra trigger buttons; EV_ABS stick,
 * trigger, throttle, rudder, wheel, pedal and hat axes; EV_MSC MSC_TIMESTAMP;
 * EV_FF FF_RUMBLE. Never a keyboard, system, consumer, pointer, touch or
 * tool button, a relative, multitouch, pressure or tilt axis, a switch or an
 * LED. Both computers apply it: the one the controller is plugged into to
 * what it offers, the one using it to what it accepts. */
int periph_pad_allowed(unsigned type, unsigned code);

/* 1 if an event node's EV_KEY bitmap (KEY_CNT bits) makes it a game
 * controller: a joystick or gamepad button, and no letter keys. */
int periph_pad_eligible(const unsigned long *keys);

/* Runtime live sharing state written atomically by periphd and read by the top
 * bar (base/status.c) and settings. Always checks daemon PID liveness so a
 * crashed daemon never leaves a stale "active" indicator. */
struct periph_status {
    int active;       /* 1 if at least one live export or import session is running */
    int exports_hid;
    int exports_cam;
    int imports_hid;
    int imports_cam;
    char label[24];   /* short top-bar badge, e.g. "Share HID", "Share CAM", "Share 2" */
    char detail[48];  /* peer/direction summary */
};

int base_periph_status(const char *state_path, const char *pid_path, struct periph_status *out);

#endif /* LOCACHY_PERIPH_H */
