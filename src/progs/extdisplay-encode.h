/*
 * Low-latency H.264 / HEVC Annex-B video encoder of the extended display's
 * sender (progs/extdisplay-sender.c), with a thread of its own: a picture is
 * given, and its packet taken when the descriptor says so. It encodes on the
 * GPU the pictures are on (VA-API, NVENC), without the CPU touching a pixel,
 * else on another one; or, asked for, in software (libx264, libx265). What is in
 * memory the GPU converts too: VA-API's reads it there, NVENC's gets a copy. No
 * B-frames, no queue, parameter sets inline on every IDR, and 4-byte (00 00 00 01)
 * start codes for extdisplay-decode.c.
 */
#ifndef LOCACHY_EXTDISPLAY_ENCODE_H
#define LOCACHY_EXTDISPLAY_ENCODE_H

#include "extdisplay-protocol.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct extdisplay_encoder;
struct view_screen_header; /* view-screen.h */
struct wl_dmabuf;          /* wl-capture.h */

enum extdisplay_enc_backend {
    EXTDISPLAY_ENC_VAAPI,
    EXTDISPLAY_ENC_NVENC,
    EXTDISPLAY_ENC_SW,
};
/* What the log and the sender's panel call them: one word each. */
extern const char *const extdisplay_enc_names[];

struct extdisplay_encode_cfg {
    enum extdisplay_codec codec; /* EXTDISPLAY_CODEC_H264 or EXTDISPLAY_CODEC_HEVC */
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    int software;                /* 1: the CPU's encoder; 0: a GPU's, or none */
    dev_t device;                /* the GPU the pictures are on (wl_capture.device); 0: in memory */
    uint32_t max_width;          /* the sides the encoder's GPU takes at most; 0: not known */
    uint32_t max_height;
};

/* Reduce cfg's size (even, its proportions kept; only a side below
 * EXTDISPLAY_DIM_MIN grows, to it) and then its rate to what the protocol, the
 * GPU (max_width, max_height) and the codec's level carry: H.264 up to level 5.2 (4096x2304; 3840x2160 at 64 a
 * second), HEVC up to level 6.2 (8192x4320 at 120). */
void extdisplay_encode_fit(struct extdisplay_encode_cfg *cfg);
/* The largest sides of which any two together fit: the full width there is, and
 * the height that the level has room for at it. */
void extdisplay_encode_most(const struct extdisplay_encode_cfg *cfg, uint32_t *w, uint32_t *h);
/* The bit rate for cfg's size, rate and codec: 4 to 200 Mb/s. */
uint32_t extdisplay_encode_kbps(const struct extdisplay_encode_cfg *cfg);

/* A picture, upright: XRGB8888 at px (stride_px pixels a row, and 16 bytes past
 * the last readable, as swscale wants), or one of a capture's buffers, whichever
 * kind that is (dma). Of another size than the stream's it is scaled to it.
 * screen: a program may draw at px meanwhile, as this says; what is not whole
 * comes back as an empty packet. */
struct extdisplay_picture {
    int w, h;
    const uint32_t *px;
    int stride_px;
    const struct wl_dmabuf *dma;
    const struct view_screen_header *screen;
};

/* One access unit of picture tag. encode_us: from the picture's turn to its packet; load_us: of
 * that, to the encoder's own picture. Empty (len 0): it was drawn on meanwhile, and is not in the
 * stream; a keyframe asked for with it is still owed. */
struct extdisplay_packet {
    const uint8_t *data;
    size_t len;
    uint64_t tag;
    int key;
    int64_t encode_us, load_us;
};

/* Whether device's encoder reads a dma-buf of it in this arrangement (d->modifier),
 * as wl_capture_ops.takes asks: not, when VA-API's driver refuses it, which it does
 * with some of the compressed ones that the same GPU draws in. */
int extdisplay_encode_takes(dev_t device, const struct wl_dmabuf *d);

/* Create an encoder for cfg, which must already fit (extdisplay_encode_fit); its GPU
 * may still have room for less. *cfg becomes what it makes, with the GPU's limits.
 * Returns the chosen backend, or -1 with reason in err. */
int extdisplay_encode_open(struct extdisplay_encode_cfg *cfg,
                           struct extdisplay_encoder **out,
                           char *err, size_t err_size);

/* Give a picture; the first, and one with force_idr, becomes an IDR. Returns at
 * once: 1 taken, 0 busy (one is being encoded, or its packet waits: try after
 * it), -1 failed. The picture stays the encoder's until the packet with its tag
 * was taken, or the encoder closed. */
int extdisplay_encode_submit(struct extdisplay_encoder *enc, const struct extdisplay_picture *picture,
                             int force_idr, uint64_t tag);
/* Readable while a packet, or a failure, waits. */
int extdisplay_encode_fd(const struct extdisplay_encoder *enc);
/* 1 and the packet, valid until the next one is taken; 0 none yet; -1 failed: the
 * log says why, and only closing is left. A dma-buf that this GPU cannot even be
 * read from ends so too: capture into memory then (no wl_capture_dmabuf). */
int extdisplay_encode_take(struct extdisplay_encoder *enc, struct extdisplay_packet *packet);
/* Whether the last packet's picture never passed through the CPU; before the first
 * packet, whether a dma-buf of cfg->device will not. */
int extdisplay_encode_zero_copy(const struct extdisplay_encoder *enc);

/* With a picture under way, waits for it. NULL is fine. */
void extdisplay_encode_close(struct extdisplay_encoder *enc);

#endif /* LOCACHY_EXTDISPLAY_ENCODE_H */
