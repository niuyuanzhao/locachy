/*
 * The LOCachy sender protocol of the extended-display receiver
 * (tools/EXTDISPLAY.md): OpenDisplay pv 3 framing and hello/streamConfig shapes,
 * plus a mandatory LOCachy capability handshake and key/button/cancel input.
 * It is not VNC and not an unauthenticated OpenDisplay endpoint: it runs only
 * over a stream the broker has already paired.
 *
 * Every message, both ways: [uint32 big-endian payload length][payload].
 * A payload is a control message (JSON object, below 32 KiB, starting with
 * '{', no NUL) or a video access unit (H.264 or HEVC Annex-B, four-byte start
 * codes, after an optional OpenDisplay telemetry prefix that is skipped).
 */
#ifndef LOCACHY_EXTDISPLAY_PROTOCOL_H
#define LOCACHY_EXTDISPLAY_PROTOCOL_H
#include "tls.h"
#include <stddef.h>
#include <stdint.h>
#include "extdisplay-ipc.h"

#define EXTDISPLAY_WIRE_MAX (8u * 1024u * 1024u) /* one payload */
#define EXTDISPLAY_CONTROL_MAX 32767u            /* OpenDisplay's control demux limit */
#define EXTDISPLAY_PREFIX_MAX 256u               /* a telemetry prefix before the first start code */
#define EXTDISPLAY_DIM_MIN 64u
#define EXTDISPLAY_DIM_MAX 8192u
#define EXTDISPLAY_PIXELS_MAX (8192u * 4608u)
#define EXTDISPLAY_FPS_MAX 240
#define EXTDISPLAY_SENDER_VERSION 1
#define EXTDISPLAY_REQUEST_JSON "{\"type\":\"request\"}" /* lobby requests must use these exact bytes */
/* Receiver-paced frames (like RFB's pull pacing, RFC 6143 7.5.3): the receiver's
 * hello carries "frameAck":true, and it sends exactly one frameShown per video
 * message, in order, once that picture was presented (page flip or plane commit
 * done) or dropped (failed to decode, replaced by a newer one, screen off). A
 * receiver nobody can see (its window is covered) holds them back until it can
 * be seen, which pauses the pictures; there is no deadline for one. A
 * sender that saw frameAck keeps at most EXTDISPLAY_FRAME_WINDOW video messages
 * unacknowledged: the pipeline depth (one on the wire or decoding, one queued),
 * not a tuning value. Control messages are never paced. */
#define EXTDISPLAY_FRAME_WINDOW 2u
/* A computer that shows its screen elsewhere (extdisplay-sender.c) begins with
 * that many and measures what the path to its viewer needs: at most this. */
#define EXTDISPLAY_VIEW_WINDOW_MAX 16u
/* What a socket on a picture's way keeps that has not gone out yet, at most:
 * what waits there can no longer be replaced by a newer picture. */
#define EXTDISPLAY_UNSENT_MAX (64 * 1024)
#define EXTDISPLAY_FRAME_SHOWN_JSON "{\"type\":\"frameShown\"}"
/* The other direction (a view): the peer asks to see this computer's screen in
 * its TLS identity (extdisplay-broker-protocol.h) and is the display from then on:
 * its hello comes once viewing has gone out. refused ends the connection. */
#define EXTDISPLAY_VIEWING_JSON "{\"type\":\"viewing\"}"
#define EXTDISPLAY_UPDATING_JSON "{\"type\":\"updating\"}"
#define EXTDISPLAY_RELOADING_JSON "{\"type\":\"reloading\"}"
/* reason: off, busy or scope. */
#define EXTDISPLAY_REFUSED_JSON(reason) "{\"type\":\"refused\",\"reason\":\"" reason "\"}"
#define EXTDISPLAY_CANCEL_JSON "{\"type\":\"cancel\",\"scope\":\"all\"}"
/* Negotiated in hello/welcome: only the receiver sends capsLockToggle. */
#define EXTDISPLAY_CAPS_LOCK_TOGGLE_JSON "{\"type\":\"capsLockToggle\"}"

/* Input enums on the wire (numbers): base.h's values, fixed here. */
enum { EXTDISPLAY_PHASE_NONE, EXTDISPLAY_PHASE_BEGIN, EXTDISPLAY_PHASE_UPDATE, EXTDISPLAY_PHASE_END, EXTDISPLAY_PHASE_CANCEL };
enum { EXTDISPLAY_SOURCE_NONE, EXTDISPLAY_SOURCE_WHEEL, EXTDISPLAY_SOURCE_FINGER, EXTDISPLAY_SOURCE_CONTINUOUS, EXTDISPLAY_SOURCE_TOUCH };
enum { EXTDISPLAY_EDGE_NONE, EXTDISPLAY_EDGE_LEFT, EXTDISPLAY_EDGE_RIGHT, EXTDISPLAY_EDGE_TOP, EXTDISPLAY_EDGE_BOTTOM };
/* key.modifiers bits (base.h KEYS_*): 1 Shift, 2 Ctrl, 4 Alt, 8 Meta, 16 AltGr,
 * 32 Caps Lock, 64 Num Lock. key.locks bits: 1 Caps Lock, 2 Num Lock. */
#define EXTDISPLAY_MOD_CAPS  32u
#define EXTDISPLAY_LOCK_CAPS 1u

/* Optional capabilities negotiated in hello.input and welcome.input. */
#define EXTDISPLAY_CAP_TOUCH_NAME  "touch"
#define EXTDISPLAY_CAP_TABLET_NAME "tablet"
#define EXTDISPLAY_CAP_CAPS_LOCK_NAME "capsLock"
#define EXTDISPLAY_CAP_SCREEN_STATE_NAME "screenState"
#define EXTDISPLAY_CAP_MOTION_NAME "motion" /* {"type":"motion","dx":..,"dy":..}: relative, in stream pixels */
#define EXTDISPLAY_CAP_GAMEPAD_NAME "gamepad"
#define EXTDISPLAY_CAP_POINTER_LOCK_NAME "pointerLock" /* {"type":"pointerLock","locked":bool}: sender -> viewer */
#define EXTDISPLAY_CAP_GESTURE_NAME "gesture"          /* high-level touchpad gesture superset + scroll edge */
#define EXTDISPLAY_INPUT_TOUCH        (1u << 0)
#define EXTDISPLAY_INPUT_TABLET       (1u << 1)
#define EXTDISPLAY_INPUT_CAPS_LOCK    (1u << 2)
#define EXTDISPLAY_INPUT_SCREEN_STATE (1u << 3)
#define EXTDISPLAY_INPUT_MOTION       (1u << 4) /* only a sender takes it: never in a receiver's offer here */
#define EXTDISPLAY_INPUT_GAMEPAD      (1u << 5) /* viewer only */
#define EXTDISPLAY_INPUT_POINTER_LOCK (1u << 6) /* viewer only, paired with motion */
#define EXTDISPLAY_INPUT_GESTURE      (1u << 7)
#define EXTDISPLAY_INPUT_ALL (EXTDISPLAY_INPUT_TOUCH | EXTDISPLAY_INPUT_TABLET | EXTDISPLAY_INPUT_CAPS_LOCK | \
                              EXTDISPLAY_INPUT_SCREEN_STATE | EXTDISPLAY_INPUT_GESTURE)
#define EXTDISPLAY_GAMEPADS_MAX 4u

/* Sizes, to a viewer only: a hello with "displayConfig":true is answered with it in
 * welcome, and there with "maxEncodeWide" and "maxEncodeHigh" (EXTDISPLAY_DIM_MIN to
 * _MAX), known because the encoder is open by then: every window within them gets a
 * picture pixel for pixel. A larger one gets a smaller picture of its shape, the
 * nearest size and then the next even one below, and the scale that goes with it. */

/* Sound, to a viewer only: hello lists its formats in "audio", welcome names the
 * one taken. A message begins with these four bytes, then the position of its
 * first sample (uint32 big-endian, frames, wraps), then the samples. It is
 * never acknowledged and waits for no picture. */
#define EXTDISPLAY_SOUND_FORMAT "pcm-s16le-48000-2"
#define EXTDISPLAY_SOUND_MAGIC  "LAU1"

/* Touch point states on the wire (strings: "down", "move", "up", "cancel"). */
enum extdisplay_touch_state {
    EXTDISPLAY_TOUCH_DOWN,
    EXTDISPLAY_TOUCH_MOVE,
    EXTDISPLAY_TOUCH_UP,
    EXTDISPLAY_TOUCH_CANCEL,
};
#define EXTDISPLAY_TOUCH_POINTS_MAX 10u /* max contacts in one touch frame */
struct extdisplay_touch_point {
    int32_t id;
    enum extdisplay_touch_state state;
    double x, y;     /* normalized [0, 1] */
    double xmm, ymm; /* millimetres from device resolution */
};
struct extdisplay_touch_frame {
    struct extdisplay_touch_point points[EXTDISPLAY_TOUCH_POINTS_MAX];
    size_t count;
};
/* Append one contact change in order: 0, or -1 when the frame is full (send it first). */
int extdisplay_touch_frame_add(struct extdisplay_touch_frame *f, int32_t id, enum extdisplay_touch_state state,
                               double x, double y, double xmm, double ymm);

enum extdisplay_codec { EXTDISPLAY_CODEC_NONE, EXTDISPLAY_CODEC_H264, EXTDISPLAY_CODEC_HEVC };
enum extdisplay_message { EXTDISPLAY_MSG_UNKNOWN, EXTDISPLAY_MSG_WELCOME, EXTDISPLAY_MSG_CONFIG,
                   EXTDISPLAY_MSG_PING, EXTDISPLAY_MSG_PONG, EXTDISPLAY_MSG_CLOSING, EXTDISPLAY_MSG_VIDEO,
                   EXTDISPLAY_MSG_CAPS_LOCK_STATE, EXTDISPLAY_MSG_CAPS_LOCK_TOGGLE, EXTDISPLAY_MSG_SCREEN_STATE,
                   EXTDISPLAY_MSG_POINTER_LOCK, EXTDISPLAY_MSG_RELEASE, EXTDISPLAY_MSG_FRAME_SHOWN };
struct extdisplay_control {
    enum extdisplay_message type;
    enum extdisplay_codec codec;
    uint32_t width, height, fps;
    uint32_t input_caps; /* welcome and hello: EXTDISPLAY_INPUT_* bitmask */
    int caps_lock;      /* EXTDISPLAY_MSG_CAPS_LOCK_STATE: 0 or 1 */
    int screen_on;      /* EXTDISPLAY_MSG_SCREEN_STATE: 0 or 1 */
    int pointer_locked; /* EXTDISPLAY_MSG_POINTER_LOCK: 0 or 1 */
    int64_t timestamp;
    size_t video_offset; /* EXTDISPLAY_MSG_VIDEO: the first start code, after any prefix */
};

/* A callback consumes its borrowed buffer synchronously. Returning -1 poisons
 * the parser; returning 1 stops at that frame (feed returns 1 and discards the
 * remainder of that buffer). */
typedef int (*extdisplay_frame_fn)(void *, const unsigned char *, size_t);
struct extdisplay_parser {
    unsigned char header[4], *payload;
    struct base_be_framer frame;
    int failed;
    size_t limit; /* 0: EXTDISPLAY_WIRE_MAX; otherwise a smaller payload limit */
};
void extdisplay_parser_clear(struct extdisplay_parser *p);
int extdisplay_parser_feed(struct extdisplay_parser *p, const void *data, size_t size,
                    extdisplay_frame_fn receive, void *opaque);
/* Format JSON after a wire prefix in an existing buffer (room for NUL required).
 * Return total frame bytes excluding that NUL, or -1. */
ssize_t extdisplay_frame_printf(void *out, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
/* Push a nonempty bounded payload with its four-byte wire prefix. */
int extdisplay_tx_push(struct base_tx_queue *queue, const void *data, size_t len, size_t max, unsigned tag);
int extdisplay_parser_eof(const struct extdisplay_parser *p); /* 0: ended between payloads */

/* 0 and *bytes (ARGB) for a picture within the limits; -1 otherwise. */
int extdisplay_dimensions(uint32_t width, uint32_t height, size_t *bytes);
/* Find the next three- or four-byte Annex-B delimiter from *end (initially
 * zero). Return its start and advance *end past it, or set both to size. */
size_t extdisplay_annex_b_next(const unsigned char *data, size_t size, size_t *end);
/* Every NAL starts with a four-byte code (OpenDisplay 5.1); 0 or -1. */
int extdisplay_annex_b(const unsigned char *data, size_t size);

/* Unknown control types are EXTDISPLAY_MSG_UNKNOWN (ignored); a malformed control,
 * a known type with invalid fields, or video that is not Annex-B is -1. */
int extdisplay_control_parse(const unsigned char *data, size_t size, struct extdisplay_control *out);
struct json_object;
/* A strict JSON control object, or NULL. The caller owns the result. */
struct json_object *extdisplay_json_control(const void *data, size_t size);
/* Negotiated input capabilities in a parsed hello or welcome object. */
int extdisplay_input_caps(struct json_object *object, uint32_t *caps);
/* Required and selected input names as a JSON list's contents. */
int extdisplay_input_names(char *out, size_t size, uint32_t caps);
/* Derive the offer from the actual hello the worker will send to the peer. */
int extdisplay_hello_input_caps(const char *data, size_t size, uint32_t *caps);

/* Video codec capability flags for hello.videoCaps.
 * "h264" and "hevc" (which older senders treat as HEVC 4:4:4) keep legacy
 * interoperability; "hevc420" and "hevc444" express exact chroma profiles so
 * senders pick the highest hardware-decoded format on any GPU. */
#define EXTDISPLAY_VCAP_H264    (1u << 0)
#define EXTDISPLAY_VCAP_HEVC    (1u << 1)
#define EXTDISPLAY_VCAP_HEVC420 (1u << 2)
#define EXTDISPLAY_VCAP_HEVC444 (1u << 3)

/* Derive hello videoCaps bitmask from worker READY flags (bit 0 sw H.264,
 * bit 1 sw HEVC, bit 2 hw H.264, bit 3 hw HEVC 4:2:0, bit 4 hw HEVC 4:4:4)
 * and decode_mode: "auto" (hardware profiles when VA-API decodes any, else
 * software H.264 and HEVC 4:2:0), "hw" (hardware-decoded profiles only; 0 when
 * VA-API decodes none), "sw" (every software codec). */
uint32_t extdisplay_select_video_caps(uint32_t worker_caps, const char *decode_mode);

/* The receiver's messages: their length, or -1 (invalid or does not fit).
 * hello always announces frameAck (EXTDISPLAY_FRAME_WINDOW above). fps: the
 * panel's refresh rate, the most pictures a second worth sending. */
int extdisplay_hello_full(char *out, size_t size, uint32_t width, uint32_t height, double scale, uint32_t fps,
                    uint32_t video_caps, const char *host, const char *model, uint32_t input_caps);
#define EXTDISPLAY_HOST_NAME_MAX 64
/* This machine's name as a label: gethostname, else /etc/hostname. The one
 * source for hello "host", the LAN TXT name= and pairing records. */
size_t extdisplay_host_name(char *out, size_t size);
/* Encode one input event as JSON and optionally classify its private IPC
 * delivery. Only motion/updates may be shed. On failure, *op is unchanged. */
struct pointer_raw_event;
struct extdisplay_input_event {
    enum { EXTDISPLAY_INPUT_EVENT_KEY, EXTDISPLAY_INPUT_EVENT_BUTTON, EXTDISPLAY_INPUT_EVENT_POINTER,
           EXTDISPLAY_INPUT_EVENT_SCROLL, EXTDISPLAY_INPUT_EVENT_TABLET, EXTDISPLAY_INPUT_EVENT_TOUCH,
           EXTDISPLAY_INPUT_EVENT_GESTURE } kind;
    union {
        struct { uint32_t device, code, sym, mods, locks; int state; } key;
        struct { uint32_t code; int pressed; double x, y; } button;
        struct { double x, y; int delta; double dx, dy; } pointer;
        struct { double dx, dy; int phase, source, edge; } scroll;
        struct { const struct pointer_raw_event *event; double x, y; } tablet;
        struct { const struct extdisplay_touch_point *points; size_t count; } touch;
        const struct pointer_raw_event *gesture;
    };
};
int extdisplay_input_json(char *out, size_t size, enum extdisplay_ipc_op *op, const struct extdisplay_input_event *event);
#endif
