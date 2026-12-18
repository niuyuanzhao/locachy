/* Internal interfaces between periphd, periph-hid, and periph-cam. */
#ifndef LOCACHY_PERIPH_INTERNAL_H
#define LOCACHY_PERIPH_INTERNAL_H

#include "periph.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#define PERIPH_MAX_DEVS      16
#define PERIPH_MAX_CAM_MODES 8
#define PERIPH_ID_MAX        32
#define PERIPH_NAME_MAX      128
#define PERIPH_PATH_MAX      128

/* Callback used by adapters to push framed messages onto the authenticated
 * TLS connection owned by periphd. Returns 0 on success, -1 on transport error. */
typedef int (*periph_send_fn)(void *ctx, uint8_t type, const void *payload, uint32_t len);

/* Adapter open calls with poll_fd store a borrowed descriptor on success.
 * The adapter owns it and closes it when destroyed. */

/* -------- Game controller adapter (periph-hid.c) -------- */

#include <linux/input.h>

enum { PERIPH_LONG_BITS = CHAR_BIT * sizeof(long) };

/* One input event node of a controller, holding only what periph_pad_allowed
 * passes: its buttons, its axes with their ranges and current values,
 * whether it is a motion sensor (INPUT_PROP_ACCELEROMETER) that stamps its
 * samples (MSC_TIMESTAMP), and how many rumble effects it holds. */
struct periph_pad_part {
    char name[PERIPH_NAME_MAX];
    char path[PERIPH_PATH_MAX];    /* exporter: /dev/input/eventN, or a test socket */
    uint32_t rdev_major, rdev_minor; /* exporter: the node's device number (0 for a test socket) */
    unsigned long keys[KEY_CNT / PERIPH_LONG_BITS];
    unsigned long abs[ABS_CNT / PERIPH_LONG_BITS];
    struct input_absinfo absinfo[ABS_HAT3Y + 1]; /* allowed axes end at ABS_HAT3Y */
    int accel, timestamp;
    unsigned effects;               /* FF_RUMBLE effects, at most PERIPH_PAD_EFFECTS; 0 without rumble */
};

/* A controller: its first part is the pad, the others its motion sensors. */
struct periph_hid_dev {
    char id[PERIPH_ID_MAX];         /* stable runtime id, "hid-N" after /dev/input/eventN */
    uint16_t bustype, vid, pid, version;
    struct periph_pad_part part[PERIPH_PAD_PARTS];
    unsigned nparts;
};

struct periph_hid_export;
struct periph_hid_import;

/* 1 if every part holds only allowed codes, the first is a pad and the
 * others motion sensors without buttons or rumble. */
int periph_hid_dev_valid(const struct periph_hid_dev *dev);

/* Scan local controllers: event nodes with joystick or gamepad buttons and
 * no letter keys, each with the motion sensor nodes of the same physical
 * device. Uinput devices (other programs' virtual controllers and those this
 * computer imports) are left out. NULL roots mean "/sys/class/input", "/dev/input". */
int periph_hid_scan(const char *sysfs_input, const char *dev_root,
                    struct periph_hid_dev *out, int max);

/* Export side: grabs the nodes while lent, sends their allowed events and
 * plays the rumble the other computer asks for. */
struct periph_hid_export *periph_hid_export_open(const struct periph_hid_dev *dev,
                                                 uint16_t slot,
                                                 int *poll_fd, periph_send_fn send_cb, void *send_ctx);
int periph_hid_export_poll(struct periph_hid_export *e);
int periph_hid_export_on_msg(struct periph_hid_export *e, uint8_t type,
                             const uint8_t *payload, uint32_t len);
void periph_hid_export_close(struct periph_hid_export *e);

/* Import side: one uinput device per part, accepting only the events each
 * part declared, and sending rumble requests back. */
struct periph_hid_import *periph_hid_import_open(const struct periph_hid_dev *meta,
                                                 uint16_t slot,
                                                 int *poll_fd, periph_send_fn send_cb, void *send_ctx);
int periph_hid_import_poll(struct periph_hid_import *im);
int periph_hid_import_on_msg(struct periph_hid_import *im, uint8_t type,
                             const uint8_t *payload, uint32_t len);
void periph_hid_import_close(struct periph_hid_import *im);

/* -------- Camera adapter (periph-cam.c) -------- */

struct periph_cam_mode {
    uint8_t fmt; /* enum periph_cam_fmt */
    uint16_t width, height, fps;
};

struct periph_cam_dev {
    char id[PERIPH_ID_MAX];       /* e.g. "cam-0" */
    char path[PERIPH_PATH_MAX];   /* /dev/videoN */
    char name[PERIPH_NAME_MAX];
    struct periph_cam_mode modes[PERIPH_MAX_CAM_MODES];
    int nmodes;
};

struct periph_cam_export;
struct periph_cam_import;

/* Scan local ordinary V4L2 capture cameras, strictly excluding IR / face-unlock
 * cameras and loopback devices. dev_root NULL -> "/dev". */
int periph_cam_scan(const char *dev_root, struct periph_cam_dev *out, int max);

/* Export side (V4L2 mmap capture -> PERIPH_MSG_CAM_FRAME with real UTC PTS). */
struct periph_cam_export *periph_cam_export_open(const struct periph_cam_dev *dev,
                                                 const struct periph_cam_mode *mode,
                                                 uint16_t slot,
                                                 int *poll_fd, periph_send_fn send_cb, void *send_ctx);
int periph_cam_export_poll(struct periph_cam_export *e, uint32_t clock_unc_us);
void periph_cam_export_close(struct periph_cam_export *e);

/* Import side (native PipeWire Video/Source when built with CONFIG_PERIPH_PIPEWIRE
 * + atomic timestamp sidecar file for 3D pose / multi-view sync). */
struct periph_cam_import *periph_cam_import_open(const char *peer_name,
                                                 const char *camera_id,
                                                 const struct periph_cam_mode *mode,
                                                 uint16_t slot,
                                                 const char *meta_dir);
int periph_cam_import_on_frame(struct periph_cam_import *im,
                               const uint8_t *payload, uint32_t len);
void periph_cam_import_close(struct periph_cam_import *im);

#endif /* LOCACHY_PERIPH_INTERNAL_H */
