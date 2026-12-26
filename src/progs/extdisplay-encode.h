/*
 * Low-latency H.264 / HEVC Annex-B video encoder for the Linux extended
 * display sender (progs/extdisplay-sender.c). Prefers GPU hardware encoding
 * (VA-API / NVENC) when usable and falls back to software (libx264 / libx265)
 * with zero B-frames, inline parameter sets on every IDR, and guaranteed
 * 4-byte (00 00 00 01) Annex-B NAL start codes for extdisplay-decode.c.
 */
#ifndef LOCACHY_EXTDISPLAY_ENCODE_H
#define LOCACHY_EXTDISPLAY_ENCODE_H

#include "extdisplay-protocol.h"

#include <stddef.h>
#include <stdint.h>

struct extdisplay_encoder;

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
    uint32_t bitrate_kbps;       /* 0 -> extdisplay_encode_kbps */
    int software_only;           /* 1 -> skip hardware probes (deterministic tests / fallback) */
    const char *device;          /* the render node to encode on (VA-API); NULL -> the first that works */
};

/* Reduce cfg's size (even, its proportions kept; only a side below
 * EXTDISPLAY_DIM_MIN grows, to it) and then its rate to what the protocol and
 * the codec's level carry: H.264 up to level 5.2 (4096x2304; 3840x2160 at 64 a
 * second), HEVC up to level 6.2 (8192x4320 at 120). */
void extdisplay_encode_fit(struct extdisplay_encode_cfg *cfg);
/* The bit rate for cfg's size, rate and codec: 4 to 200 Mb/s. */
uint32_t extdisplay_encode_kbps(const struct extdisplay_encode_cfg *cfg);

/* Create an encoder matching cfg, which must already fit (extdisplay_encode_fit).
 * Returns the chosen backend, or -1 with reason in err. */
int extdisplay_encode_open(const struct extdisplay_encode_cfg *cfg,
                           struct extdisplay_encoder **out,
                           char *err, size_t err_size);

/* Encode one upright XRGB8888 (stride_px in 32-bit pixels) frame into a single
 * 4-byte Annex-B access unit owned by enc (valid until the next encode/close).
 * force_idr=1 requests an immediate IDR frame carrying parameter sets.
 * Returns 1 if an access unit is produced (*out_data / *out_len set),
 * 0 if buffered without output, or -1 on fatal encode error. */
int extdisplay_encode_frame(struct extdisplay_encoder *enc,
                            const uint32_t *xrgb_px, int stride_px,
                            int force_idr,
                            const uint8_t **out_data, size_t *out_len);

void extdisplay_encode_close(struct extdisplay_encoder *enc);

#endif /* LOCACHY_EXTDISPLAY_ENCODE_H */
