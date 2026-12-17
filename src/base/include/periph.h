/*
 * OS-agnostic cross-machine peripheral exchange protocol (locachy-periph-v1),
 * USB HID report descriptor classifier/sizing, and live sharing state reader.
 *
 * Pure C99/POSIX (glibc and static musl clean): zero OS kernel structs appear
 * on the wire. Each operating system adapts this wire format to its native
 * subsystem (Linux: /dev/hidraw <-> /dev/uhid, V4L2 <-> PipeWire Video/Source;
 * macOS/Windows companions speak the exact same wire framing).
 */
#ifndef LOCACHY_PERIPH_H
#define LOCACHY_PERIPH_H

#include <stddef.h>
#include <stdint.h>

#define LOCACHY_PERIPH_ALPN         "locachy-periph-v1"
#define LOCACHY_PERIPH_DEFAULT_PORT 27185
#define LOCACHY_PERIPH_SOCK         "/run/locachy/periph.sock"
#define LOCACHY_PERIPH_STATE        "/run/locachy/periph-state"
#define LOCACHY_PERIPH_PID          "/run/locachy/periphd.pid"

/* Wire framing: [uint32 BE payload_len][uint8 msg_type][payload]. */
#define PERIPH_WIRE_HEADER  5u
#define PERIPH_CONTROL_MAX  32768u
#define PERIPH_FRAME_MAX    (4u * 1024u * 1024u)
#define PERIPH_HID_RDESC_MAX 4096u
#define PERIPH_HID_DATA_MAX  4096u

enum periph_msg_type {
    PERIPH_MSG_JSON                 = 1,
    PERIPH_MSG_HID_INPUT            = 2, /* [u16 slot][u8 rtype][u16 len][bytes] */
    PERIPH_MSG_HID_OUTPUT           = 3, /* [u16 slot][u8 rtype][u16 len][bytes] */
    PERIPH_MSG_HID_GET_REPORT       = 4, /* [u16 slot][u32 req_id][u8 rtype][u8 rnum][u16 max_len] */
    PERIPH_MSG_HID_GET_REPORT_REPLY = 5, /* [u16 slot][u32 req_id][u16 status][u16 len][bytes] */
    PERIPH_MSG_HID_SET_REPORT       = 6, /* [u16 slot][u32 req_id][u8 rtype][u8 rnum][u16 len][bytes] */
    PERIPH_MSG_HID_SET_REPORT_REPLY = 7, /* [u16 slot][u32 req_id][u16 status] */
    PERIPH_MSG_CAM_FRAME            = 8, /* [u16 slot][u32 seq][i64 capture_ns_utc][u32 clock_unc_us][u16 w][u16 h][u8 fmt][u8 flags][u32 len][bytes] */
};

/* HID report types on the wire (matches USB HID 1.11, independent of Linux UHID). */
enum periph_hid_rtype {
    PERIPH_HID_RT_INPUT   = 1,
    PERIPH_HID_RT_OUTPUT  = 2,
    PERIPH_HID_RT_FEATURE = 3,
};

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

/* Encoded binary header sizes (excluding the 5-byte wire frame header). */
#define PERIPH_HID_IO_HDR_LEN        5u  /* u16 slot + u8 rtype + u16 len */
#define PERIPH_HID_GET_HDR_LEN       10u /* u16 slot + u32 req_id + u8 rtype + u8 rnum + u16 max_len */
#define PERIPH_HID_GET_REPLY_HDR_LEN 10u /* u16 slot + u32 req_id + u16 status + u16 len */
#define PERIPH_HID_SET_HDR_LEN       10u /* u16 slot + u32 req_id + u8 rtype + u8 rnum + u16 len */
#define PERIPH_HID_SET_REPLY_HDR_LEN 8u  /* u16 slot + u32 req_id + u16 status */
#define PERIPH_CAM_FRAME_HDR_LEN     28u /* u16 slot + u32 seq + i64 ns + u32 unc + u16 w + u16 h + u8 fmt + u8 flags + u32 len */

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

/* Standard USB HID 1.11 report descriptor classification and report sizing. */
struct periph_hid_info {
    int valid;
    int safe;            /* every application and field passes the controller allowlist */
    int has_gamepad;     /* a Generic Desktop Joystick (0x04), Gamepad (0x05) or Multi-axis (0x08) application */
    int has_vendor;      /* an application on a vendor-defined Usage Page (0xFF00..0xFFFF) */
    int uses_report_ids; /* 1 if descriptor declares any non-zero Report ID */
    uint16_t max_input_len;
    uint16_t max_output_len;
    uint16_t max_feature_len;
};

/* Read or write a big-endian integer at an unaligned address (1-8 bytes). */
void periph_put_be(uint8_t *p, size_t n, uint64_t value);
uint64_t periph_get_be(const uint8_t *p, size_t n);

/* Wire frame header pack/unpack (big-endian). Returns 0 on valid frame, -1 on error. */
void periph_wire_put_hdr(uint8_t out[PERIPH_WIRE_HEADER], uint8_t type, uint32_t len);
int periph_wire_get_hdr(const uint8_t in[PERIPH_WIRE_HEADER], struct periph_frame_hdr *out);

void periph_cam_hdr_pack(uint8_t out[PERIPH_CAM_FRAME_HDR_LEN], const struct periph_cam_frame_hdr *h);
int periph_cam_hdr_unpack(const uint8_t in[PERIPH_CAM_FRAME_HDR_LEN], struct periph_cam_frame_hdr *h);

/* Parse a raw USB HID report descriptor cleanly without dynamic allocation.
 * Returns 0 if valid and populates *out; -1 if malformed or oversized.
 * info->safe is set only if, under the Linux hid-input mapping rules, no
 * field can produce a keyboard, system-control, consumer or pointer key, a
 * relative axis, an LED or a digitizer event (see periph.c). */
int periph_hid_classify(const uint8_t *rdesc, size_t len, struct periph_hid_info *out);

/* Return 1 if a classified descriptor may be shared as a game controller: it
 * must be safe and declare a joystick, gamepad or multi-axis application, or,
 * when vendor_interface_ok is nonzero, only vendor-defined applications. An
 * exporter passes local evidence that the same physical device is a game
 * controller (so a peer cannot drive an unrelated local vendor interface); an
 * importer passes 1 and decides from the descriptor alone. */
int periph_hid_controller_allowed(const struct periph_hid_info *info, int vendor_interface_ok);

/* Compute the exact byte length of report (rtype, rnum) from a HID report
 * descriptor, including the 1-byte report ID prefix when the descriptor uses
 * numbered reports. Returns 0 if not declared or malformed. */
size_t periph_hid_report_len(const uint8_t *rdesc, size_t len, uint8_t rtype, uint8_t rnum);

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
