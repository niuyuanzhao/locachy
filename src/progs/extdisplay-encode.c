/* FFmpeg encoders for the extended-display wire format. */
#include "extdisplay-encode.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/common.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
#if defined(CONFIG_VAAPI) || defined(CONFIG_EXTDISPLAY_VAAPI)
#define ENCODE_VAAPI 1
#include <unistd.h>
#endif

struct extdisplay_encoder {
    AVCodecContext *ctx;
    AVFrame *staging, *surface;
    AVPacket *packet;
    struct SwsContext *scale;
    uint8_t *annexb;
    size_t annexb_cap;
    int64_t pts;
};

const char *const extdisplay_enc_names[] = {
    [EXTDISPLAY_ENC_VAAPI] = "VA-API", [EXTDISPLAY_ENC_NVENC] = "NVENC", [EXTDISPLAY_ENC_SW] = "software",
};

void extdisplay_encode_close(struct extdisplay_encoder *enc)
{
    if (!enc) return;
    free(enc->annexb);
    sws_freeContext(enc->scale);
    av_packet_free(&enc->packet);
    av_frame_free(&enc->staging);
    av_frame_free(&enc->surface);
    avcodec_free_context(&enc->ctx);
    free(enc);
}

/* What a codec's level carries, in blocks of 16x16 luma samples: in one picture, and in a second. */
static const struct { uint32_t picture, second; } level_limits[] = {
    /* Level 5.2 (ITU-T H.264 table A-1), the highest that hardware decoders commonly take. */
    [EXTDISPLAY_CODEC_H264] = { 36864, 2073600 },
    /* Level 6.2 (ITU-T H.265 table A.8): 35651584 samples, 4278190080 a second. */
    [EXTDISPLAY_CODEC_HEVC] = { 139264, 16711680 },
};

void extdisplay_encode_fit(struct extdisplay_encode_cfg *cfg)
{
    const uint32_t w = FFMIN(cfg->width, EXTDISPLAY_DIM_MAX), h = FFMIN(cfg->height, EXTDISPLAY_DIM_MAX);
    uint32_t blocks;
    /* The largest n/256 of the size that fits, its proportions kept. */
    for (uint32_t n = 256;; n--) {
        cfg->width = FFMAX(w * n / 256, EXTDISPLAY_DIM_MIN) & ~1u;
        cfg->height = FFMAX(h * n / 256, EXTDISPLAY_DIM_MIN) & ~1u;
        blocks = ((cfg->width + 15) / 16) * ((cfg->height + 15) / 16);
        if (n == 1 || (blocks <= level_limits[cfg->codec].picture &&
                       extdisplay_dimensions(cfg->width, cfg->height, NULL) == 0)) break;
    }
    cfg->fps = FFMIN(FFMIN(cfg->fps, EXTDISPLAY_FPS_MAX), level_limits[cfg->codec].second / blocks);
}

uint32_t extdisplay_encode_kbps(const struct extdisplay_encode_cfg *cfg)
{
    /* The law of Moonlight's default (moonlight-qt, StreamingPreferences::getDefaultBitrate):
     * in proportion to the pixels, and to the rate up to 60 a second, above that to its square
     * root. Its scale here is 35 Mb/s for H.264 at 1920x1080 and 60: a desktop's small text
     * needs more than a game's picture. HEVC needs three quarters of it. */
    uint32_t rate = cfg->fps;
    if (rate > 60) for (rate = 60; rate * rate < 60 * cfg->fps;) rate++;
    uint64_t kbps = (uint64_t)cfg->width * cfg->height * rate * 35000 / (1920 * 1080 * 60);
    if (cfg->codec == EXTDISPLAY_CODEC_HEVC) kbps = kbps * 3 / 4;
    return (uint32_t)av_clip64((int64_t)kbps, 4000, 200000);
}

static int open_backend(const struct extdisplay_encode_cfg *cfg, enum extdisplay_enc_backend backend,
                        const char *node, struct extdisplay_encoder **out)
{
    static const char *const names[][2] = {
        [EXTDISPLAY_ENC_VAAPI] = { "h264_vaapi", "hevc_vaapi" },
        [EXTDISPLAY_ENC_NVENC] = { "h264_nvenc", "hevc_nvenc" },
        [EXTDISPLAY_ENC_SW] = { "libx264", "libx265" },
    };
    int hevc = cfg->codec == EXTDISPLAY_CODEC_HEVC;
    const AVCodec *codec = avcodec_find_encoder_by_name(names[backend][hevc]);
    if (!codec) return AVERROR_ENCODER_NOT_FOUND;
    struct extdisplay_encoder *enc = calloc(1, sizeof *enc);
    if (!enc) return AVERROR(ENOMEM);
    int r = AVERROR(ENOMEM);
    AVCodecContext *ctx = enc->ctx = avcodec_alloc_context3(codec);
    if (!ctx) goto fail;
    int kbps = (int)(cfg->bitrate_kbps ? cfg->bitrate_kbps : extdisplay_encode_kbps(cfg));
    enum AVPixelFormat staging = backend == EXTDISPLAY_ENC_SW ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;
    ctx->width = (int)cfg->width;
    ctx->height = (int)cfg->height;
    ctx->time_base = (AVRational){ 1, (int)cfg->fps };
    ctx->framerate = (AVRational){ (int)cfg->fps, 1 };
    ctx->gop_size = (int)cfg->fps * 2;
    ctx->max_b_frames = 0;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_CLOSED_GOP;
    ctx->pix_fmt = backend == EXTDISPLAY_ENC_VAAPI ? AV_PIX_FMT_VAAPI : staging;
    ctx->colorspace = AVCOL_SPC_BT709;
    ctx->color_range = AVCOL_RANGE_MPEG;
    ctx->bit_rate = ctx->rc_max_rate = kbps * 1000;
    /* No picture outgrows this buffer, and each must fit one payload. */
    ctx->rc_buffer_size = FFMIN(kbps * 1000, (int)(EXTDISPLAY_WIRE_MAX / 2 * 8));

    const char *opts;
    if (backend == EXTDISPLAY_ENC_VAAPI) {
#ifdef ENCODE_VAAPI
        AVBufferRef *device = NULL;
        if ((r = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0)) < 0) goto fail;
        ctx->hw_frames_ctx = av_hwframe_ctx_alloc(device);
        av_buffer_unref(&device);
        if (!ctx->hw_frames_ctx) { r = AVERROR(ENOMEM); goto fail; }
        AVHWFramesContext *frames = (AVHWFramesContext *)ctx->hw_frames_ctx->data;
        frames->format = ctx->pix_fmt;
        frames->sw_format = staging;
        frames->width = ctx->width;
        frames->height = ctx->height;
        if ((r = av_hwframe_ctx_init(ctx->hw_frames_ctx)) < 0) goto fail;
#else
        (void)node;
        r = AVERROR(ENOSYS);
        goto fail;
#endif
        opts = "async_depth=1";
    } else if (backend == EXTDISPLAY_ENC_NVENC) {
        /* NVENC repeats parameter sets on IDR when global headers are off. */
        opts = "preset=p1,tune=ull,zerolatency=1,delay=0,forced-idr=1";
    } else {
        /* libx265 takes keyint from ctx->gop_size. */
        opts = hevc ? "preset=ultrafast,tune=zerolatency,forced-idr=1,"
                      "x265-params=annexb=1:repeat-headers=1:bframes=0:scenecut=0:log-level=error"
                    : "preset=ultrafast,tune=zerolatency,forced-idr=1,"
                      "x264-params=annexb=1:repeat-headers=1:bframes=0:scenecut=0";
    }
    if ((r = av_opt_set_from_string(ctx->priv_data, opts, NULL, "=", ",")) < 0 ||
        (r = avcodec_open2(ctx, codec, NULL)) < 0) goto fail;

    r = AVERROR(ENOMEM);
    enc->packet = av_packet_alloc();
    enc->staging = av_frame_alloc();
    enc->scale = sws_getContext(ctx->width, ctx->height, AV_PIX_FMT_BGR0,
                                ctx->width, ctx->height, staging, SWS_BILINEAR, NULL, NULL, NULL);
    if (!enc->packet || !enc->staging || !enc->scale) goto fail;
    const int *coeffs = sws_getCoefficients(SWS_CS_ITU709);
    if ((r = sws_setColorspaceDetails(enc->scale, coeffs, 1, coeffs, 0, 0, 1 << 16, 1 << 16)) < 0)
        goto fail;
    enc->staging->format = staging;
    enc->staging->width = ctx->width;
    enc->staging->height = ctx->height;
    if ((r = av_frame_get_buffer(enc->staging, 0)) < 0) goto fail;
    if (ctx->hw_frames_ctx) {
        r = AVERROR(ENOMEM);
        enc->surface = av_frame_alloc();
        if (!enc->surface || (r = av_hwframe_get_buffer(ctx->hw_frames_ctx, enc->surface, 0)) < 0) goto fail;
    }
    *out = enc;
    return 0;
fail:
    extdisplay_encode_close(enc);
    return r;
}

int extdisplay_encode_open(const struct extdisplay_encode_cfg *cfg, struct extdisplay_encoder **out,
                           char *err, size_t err_size)
{
    if (out) *out = NULL;
    if (err && err_size) *err = '\0';
    const char *why = NULL;
    if (!cfg || !out) why = "Encoder configuration and output are required";
    else if (cfg->codec != EXTDISPLAY_CODEC_H264 && cfg->codec != EXTDISPLAY_CODEC_HEVC)
        why = "Encoder codec must be H.264 or HEVC";
    else if (!cfg->fps || cfg->fps > EXTDISPLAY_FPS_MAX) why = "Encoder frame rate is outside the supported range";
    else {
        struct extdisplay_encode_cfg fit = *cfg;
        extdisplay_encode_fit(&fit);
        if (fit.width != cfg->width || fit.height != cfg->height || fit.fps != cfg->fps)
            why = "Encoder dimensions must be even and, with the frame rate, within the codec's limits";
        else if (cfg->bitrate_kbps > INT_MAX / 1000u) why = "Encoder bit rate is too large";
    }
    if (why) {
        if (err && err_size) snprintf(err, err_size, "%s", why);
        return -1;
    }
    int r;
    if (!cfg->software_only) {
#ifdef ENCODE_VAAPI
        r = AVERROR(ENODEV);
        for (int i = 128; i <= (cfg->device ? 128 : 135); i++) {
            char node[32];
            snprintf(node, sizeof node, "/dev/dri/renderD%d", i);
            const char *device = cfg->device ? cfg->device : node;
            if (access(device, F_OK) < 0 && errno == ENOENT) continue;
            if ((r = open_backend(cfg, EXTDISPLAY_ENC_VAAPI, device, out)) == 0) return EXTDISPLAY_ENC_VAAPI;
        }
        av_log(NULL, AV_LOG_WARNING, "Extended display: %s unavailable (%s); trying %s\n",
               extdisplay_enc_names[EXTDISPLAY_ENC_VAAPI], av_err2str(r), extdisplay_enc_names[EXTDISPLAY_ENC_NVENC]);
#endif
        if ((r = open_backend(cfg, EXTDISPLAY_ENC_NVENC, NULL, out)) == 0) return EXTDISPLAY_ENC_NVENC;
        av_log(NULL, AV_LOG_WARNING, "Extended display: %s unavailable (%s); trying %s\n",
               extdisplay_enc_names[EXTDISPLAY_ENC_NVENC], av_err2str(r), extdisplay_enc_names[EXTDISPLAY_ENC_SW]);
    }
    r = open_backend(cfg, EXTDISPLAY_ENC_SW, NULL, out);
    if (r < 0 && err && err_size)
        snprintf(err, err_size, "Cannot open %s software encoder: %s",
                 cfg->codec == EXTDISPLAY_CODEC_H264 ? "H.264" : "HEVC", av_err2str(r));
    return r < 0 ? -1 : EXTDISPLAY_ENC_SW;
}

int extdisplay_encode_frame(struct extdisplay_encoder *enc, const uint32_t *xrgb_px, int stride_px,
                            int force_idr, const uint8_t **out_data, size_t *out_len)
{
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0;
    if (!enc || !xrgb_px || !out_data || !out_len || stride_px < enc->ctx->width || stride_px > INT_MAX / 4)
        return -1;
    AVFrame *f = enc->staging;
    int r = av_frame_make_writable(f);
    if (r < 0) goto fail;
    const uint8_t *src[4] = { (const uint8_t *)xrgb_px };
    int strides[4] = { stride_px * 4 };
    r = sws_scale(enc->scale, src, strides, 0, f->height, f->data, f->linesize);
    if (r != f->height) { r = r < 0 ? r : AVERROR(EIO); goto fail; }
    if (enc->surface) {
        f = enc->surface;
        if (!f->buf[0] && (r = av_hwframe_get_buffer(enc->ctx->hw_frames_ctx, f, 0)) < 0) goto fail;
        if ((r = av_hwframe_transfer_data(f, enc->staging, 0)) < 0) goto fail;
    }
    f->pts = enc->pts++;
    f->duration = 1;
    f->colorspace = enc->ctx->colorspace;
    f->color_range = enc->ctx->color_range;
    int key = force_idr || !f->pts;
    f->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    f->flags = (f->flags & ~AV_FRAME_FLAG_KEY) | (key ? AV_FRAME_FLAG_KEY : 0);
    r = avcodec_send_frame(enc->ctx, f);
    /* The codec keeps its own reference until it no longer needs the surface. */
    if (enc->surface) av_frame_unref(enc->surface);
    if (r < 0) goto fail;
    r = avcodec_receive_packet(enc->ctx, enc->packet);
    if (r == AVERROR(EAGAIN)) return 0;
    if (r < 0) goto fail;
    const uint8_t *data = enc->packet->data;
    size_t size = (size_t)enc->packet->size, nal = 0, len = 0;
    if (!data || size < 4 || size > EXTDISPLAY_WIRE_MAX) r = AVERROR_INVALIDDATA;
    /* Each delimiter closes the preceding NAL; end of packet closes the last. */
    for (size_t i = 2; r >= 0 && i <= size; i++) {
        if (i < size && (data[i] != 1 || data[i - 1] || data[i - 2])) continue;
        size_t start = i == size ? size : i - (i >= 3 && !data[i - 3] ? 3 : 2);
        if (!nal) {
            if (i == size) { r = AVERROR_INVALIDDATA; break; }
            for (size_t j = 0; j < start; j++) if (data[j]) { r = AVERROR_INVALIDDATA; break; }
        } else {
            if (start <= nal) { r = AVERROR_INVALIDDATA; break; }
            size_t end = len + 4 + start - nal;
            if (end > EXTDISPLAY_WIRE_MAX) { r = AVERROR(EMSGSIZE); break; }
            if (end > enc->annexb_cap) {
                size_t cap = FFMIN(EXTDISPLAY_WIRE_MAX, FFMAX(end, enc->annexb_cap * 2));
                uint8_t *buf = realloc(enc->annexb, cap);
                if (!buf) { r = AVERROR(ENOMEM); break; }
                enc->annexb = buf;
                enc->annexb_cap = cap;
            }
            memcpy(enc->annexb + len, "\0\0\0\1", 4);
            memcpy(enc->annexb + len + 4, data + nal, start - nal);
            len = end;
        }
        nal = i + 1;
    }
    av_packet_unref(enc->packet);
    if (r < 0) goto fail;
    *out_len = len;
    *out_data = enc->annexb;
    return 1;
fail:
    av_log(enc->ctx, AV_LOG_ERROR, "Extended display encode failed: %s\n", av_err2str(r));
    return -1;
}
