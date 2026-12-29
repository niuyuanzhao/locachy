/* Distribution FFmpeg only; optional VA-API hardware decode and VPP zero-copy
 * export over a pre-opened DRM render descriptor. */
#include "extdisplay-decode.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#ifdef CONFIG_EXTDISPLAY_VAAPI
#include <drm/drm_fourcc.h>
#ifdef CONFIG_EXTDISPLAY_GBM
#include <gbm.h>
#endif
#include <libavutil/hwcontext_vaapi.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
static VADisplay va_disp;
static AVBufferRef *va_hwctx;
#ifdef CONFIG_EXTDISPLAY_GBM
static struct gbm_device *va_gbm;
#endif
static uint32_t vpp_gen_seq;
#endif
struct extdisplay_decoder {
    AVCodecContext *context;
    AVFrame *frame, *ready, *sw_frame;
    struct SwsContext *scale;
    uint32_t width, height;
    int dmabuf_off;
#ifdef CONFIG_EXTDISPLAY_VAAPI
    VASurfaceID vpp_surf[EXTDISPLAY_DMABUF_SLOTS];
    /* Non-negative when VPP destination slots are backed by driver-agnostic
     * scanout BOs allocated through libgbm and imported with the memory type
     * the driver advertises (extdisplay_vpp_import_type). Keeping the PRIME fd
     * open preserves the BO for re-export (e.g. VT/lease restore) after
     * gbm_bo_destroy(). */
    int vpp_prime_fd[EXTDISPLAY_DMABUF_SLOTS];
    uint32_t vpp_pitch[EXTDISPLAY_DMABUF_SLOTS];
    uint32_t vpp_offset[EXTDISPLAY_DMABUF_SLOTS];
    uint64_t vpp_modifier[EXTDISPLAY_DMABUF_SLOTS];
    VAConfigID vpp_cfg;
    VAContextID vpp_ctx;
    uint32_t vpp_gen; /* zero until every slot and its context are initialized */
    uint32_t vpp_cs_mask; /* bit 0: BT.601, bit 1: BT.709 (0 = driver did not report) */
#endif
};
int extdisplay_vaapi_init(int render_fd, unsigned *hw_caps)
{
    if (hw_caps) *hw_caps = 0;
#ifdef CONFIG_EXTDISPLAY_VAAPI
    if (render_fd < 0) return -1;
    VADisplay vd = vaGetDisplayDRM(render_fd);
    int maj = 0, min = 0;
    if (!vd || vaInitialize(vd, &maj, &min) != VA_STATUS_SUCCESS) return -1;
    int maxp = vaMaxNumProfiles(vd);
    int maxep = vaMaxNumEntrypoints(vd);
    if (maxp <= 0 || maxp > 4096 || maxep <= 0 || maxep > 256) {
        vaTerminate(vd);
        return -1;
    }
    VAProfile *profs = calloc((size_t)maxp, sizeof *profs);
    VAEntrypoint *eps = calloc((size_t)maxep, sizeof *eps);
    int np = 0, has_vpp = 0;
    unsigned caps = 0;
    if (profs && eps && vaQueryConfigProfiles(vd, profs, &np) == VA_STATUS_SUCCESS && np > 0 && np <= maxp) {
        for (int i = 0; i < np; i++) {
            int nep = 0;
            if (vaQueryConfigEntrypoints(vd, profs[i], eps, &nep) != VA_STATUS_SUCCESS || nep <= 0 || nep > maxep) continue;
            for (int k = 0; k < nep; k++) {
                if (profs[i] == VAProfileNone && eps[k] == VAEntrypointVideoProc) has_vpp = 1;
                if (eps[k] != VAEntrypointVLD) continue;
                if (profs[i] == VAProfileH264High || profs[i] == VAProfileH264Main) caps |= 1u;
                else if (profs[i] == VAProfileHEVCMain) caps |= 2u;
                else if (profs[i] == VAProfileHEVCMain444) caps |= 4u;
            }
        }
    }
    free(profs);
    free(eps);
    AVBufferRef *hw = has_vpp && caps ? av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI) : NULL;
    if (hw) ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)hw->data)->hwctx)->display = vd;
    if (!hw || av_hwdevice_ctx_init(hw) < 0) {
        av_buffer_unref(&hw);
        vaTerminate(vd);
        return -1;
    }
    va_disp = vd;
    va_hwctx = hw;
#ifdef CONFIG_EXTDISPLAY_GBM
    /* Initialize libgbm before the worker enters Landlock + seccomp so Mesa can
     * load its driver backend once; subsequent gbm_bo_create() calls run inside
     * the sandbox using only DRM ioctls on render_fd. */
    va_gbm = gbm_create_device(render_fd);
#endif
    if (hw_caps) *hw_caps = caps;
    return 0;
#else
    (void)render_fd;
    return -1;
#endif
}
static const AVCodec *codec_for(enum extdisplay_codec codec)
{
    return avcodec_find_decoder(codec == EXTDISPLAY_CODEC_H264 ? AV_CODEC_ID_H264 :
                                codec == EXTDISPLAY_CODEC_HEVC ? AV_CODEC_ID_HEVC : AV_CODEC_ID_NONE);
}
#ifdef CONFIG_EXTDISPLAY_VAAPI
static enum AVPixelFormat pick_vaapi_or_sw(AVCodecContext *ctx, const enum AVPixelFormat *fmts)
{
    (void)ctx;
    for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++) if (*p == AV_PIX_FMT_VAAPI) return *p;
    return fmts[0];
}
#endif
static enum AVChromaLocation chroma_location(enum AVPixelFormat format, enum AVChromaLocation location)
{
    int h, v;
    if (av_pix_fmt_get_chroma_sub_sample(format, &h, &v) < 0 || (!h && !v)) return AVCHROMA_LOC_UNSPECIFIED;
    /* H.264/HEVC 4:2:0 defaults to Left (VUI type 0); swscale defaults to Center. */
    return location == AVCHROMA_LOC_UNSPECIFIED && h == 1 && v == 1 ? AVCHROMA_LOC_LEFT : location;
}
static int render_frame(struct extdisplay_decoder *d, const AVFrame *f, uint32_t * restrict dst)
{
    if (!d->scale) {
        if (!(d->scale = sws_alloc_context())) return -1;
        d->scale->flags = SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND;
    }
    /* Frame-based swscale reads the source chroma position on both axes. Keep
     * the same BT.709/BT.601 matrix selection and video-range default as VPP. */
    AVFrame src = *f;
    src.chroma_location = chroma_location(f->format, f->chroma_location);
    src.colorspace = f->colorspace == AVCOL_SPC_BT709 ? AVCOL_SPC_BT709 : AVCOL_SPC_BT470BG;
    src.color_range = f->color_range == AVCOL_RANGE_JPEG ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    AVFrame out = { .width = f->width, .height = f->height, .format = AV_PIX_FMT_RGB32,
                    .color_primaries = f->color_primaries, .color_trc = f->color_trc,
                    .flags = f->flags & AV_FRAME_FLAG_INTERLACED,
                    .data = { (uint8_t *)dst }, .linesize = { (int)d->width * 4 } };
    if (sws_scale_frame(d->scale, &out, &src) < 0) return -1;
    for (size_t i = 0, end = (size_t)d->width * d->height; i < end; i++) dst[i] &= 0x00ffffff;
    return 0;
}
#ifdef EXTDISPLAY_DECODE_TEST
/* Test hook only (tools/test-extdisplay-dmabuf.c): convert real AVFrames. */
int extdisplay_render_frame_for_test(const AVFrame *f, uint32_t *dst)
{
    struct extdisplay_decoder d = { .width = (uint32_t)f->width, .height = (uint32_t)f->height };
    int r = render_frame(&d, f, dst);
    sws_free_context(&d.scale);
    return r;
}
#endif
int extdisplay_decoder_available(enum extdisplay_codec codec) { return codec_for(codec) != NULL; }
void extdisplay_decoder_disable_dmabuf(struct extdisplay_decoder *d) { if (d) d->dmabuf_off = 1; }
#ifdef CONFIG_EXTDISPLAY_VAAPI
static void destroy_vpp_resources(struct extdisplay_decoder *d);
#endif
void extdisplay_decoder_close(struct extdisplay_decoder *d)
{
    if (!d) return;
#ifdef CONFIG_EXTDISPLAY_VAAPI
    if (va_disp)
        for (uint32_t i = 0; i < EXTDISPLAY_DMABUF_SLOTS; i++)
            if (d->vpp_surf[i] != VA_INVALID_ID) (void)vaSyncSurface(va_disp, d->vpp_surf[i]);
    destroy_vpp_resources(d);
    if (va_disp && d->vpp_cfg != VA_INVALID_ID) vaDestroyConfig(va_disp, d->vpp_cfg);
#endif
    sws_free_context(&d->scale);
    av_frame_free(&d->sw_frame);
    av_frame_free(&d->ready);
    av_frame_free(&d->frame);
    avcodec_free_context(&d->context);
    free(d);
}
struct extdisplay_decoder *extdisplay_decoder_open(enum extdisplay_codec codec, uint32_t w, uint32_t h)
{
    const AVCodec *c = codec_for(codec);
    if (!c || extdisplay_dimensions(w, h, NULL) < 0) { errno = ENOTSUP; return NULL; }
    struct extdisplay_decoder *d = calloc(1, sizeof *d);
    if (!d) return NULL;
#ifdef CONFIG_EXTDISPLAY_VAAPI
    for (uint32_t i = 0; i < EXTDISPLAY_DMABUF_SLOTS; i++) {
        d->vpp_surf[i] = VA_INVALID_ID;
        d->vpp_prime_fd[i] = -1;
    }
    d->vpp_cfg = VA_INVALID_ID;
    d->vpp_ctx = VA_INVALID_ID;
#endif
    d->context = avcodec_alloc_context3(c);
    d->frame = av_frame_alloc();
    d->ready = av_frame_alloc();
    d->width = w; d->height = h;
    if (!d->context || !d->frame || !d->ready) goto fail;
    av_log_set_level(AV_LOG_QUIET);
    d->context->width = (int)w; d->context->height = (int)h;
    d->context->max_pixels = EXTDISPLAY_PIXELS_MAX;
    d->context->thread_count = 1;
    d->context->flags |= AV_CODEC_FLAG_LOW_DELAY;
    d->context->err_recognition = AV_EF_CAREFUL;
#ifdef CONFIG_EXTDISPLAY_VAAPI
    if (va_hwctx) {
        d->context->hw_device_ctx = av_buffer_ref(va_hwctx);
        if (!d->context->hw_device_ctx) goto fail;
        d->context->get_format = pick_vaapi_or_sw;
    }
#endif
    if (avcodec_open2(d->context, c, NULL) < 0) goto fail;
    return d;
fail:
    extdisplay_decoder_close(d); errno = EINVAL; return NULL;
}
int extdisplay_decoder_step(struct extdisplay_decoder *d, const void *data, size_t n)
{
    if (!d || extdisplay_annex_b(data, n) < 0) return -1;
    AVPacket *packet = av_packet_alloc();
    if (!packet) return -1;
    /* av_new_packet supplies the padding required by FFmpeg's bit reader. */
    int r = av_new_packet(packet, (int)n);
    if (r >= 0) {
        memcpy(packet->data, data, n);
        r = avcodec_send_packet(d->context, packet);
    }
    av_packet_free(&packet);
    if (r < 0) return -1;
    int got = 0;
    while ((r = avcodec_receive_frame(d->context, d->frame)) >= 0) {
        if (d->frame->width != (int)d->width || d->frame->height != (int)d->height ||
            d->frame->crop_top || d->frame->crop_bottom || d->frame->crop_left || d->frame->crop_right)
            return -1;
        av_frame_unref(d->ready);
        av_frame_move_ref(d->ready, d->frame);
        got = 1;
    }
    return r == AVERROR(EAGAIN) || r == AVERROR(EOF) ? got : -1;
}
int extdisplay_decoder_size(const struct extdisplay_decoder *d, uint32_t *w, uint32_t *h)
{
    if (!d || !d->ready->buf[0]) return 0;
    if (w) *w = d->width;
    if (h) *h = d->height;
    return 1;
}
#ifdef CONFIG_EXTDISPLAY_VAAPI
/* The slots and their context; the VPP config stays until extdisplay_decoder_close. */
static void destroy_vpp_resources(struct extdisplay_decoder *d)
{
    if (va_disp && d->vpp_ctx != VA_INVALID_ID) vaDestroyContext(va_disp, d->vpp_ctx);
    d->vpp_ctx = VA_INVALID_ID;
    for (uint32_t i = 0; i < EXTDISPLAY_DMABUF_SLOTS; i++) {
        if (va_disp && d->vpp_surf[i] != VA_INVALID_ID) vaDestroySurfaces(va_disp, &d->vpp_surf[i], 1);
        d->vpp_surf[i] = VA_INVALID_ID;
        if (d->vpp_prime_fd[i] >= 0) close(d->vpp_prime_fd[i]);
        d->vpp_prime_fd[i] = -1;
        d->vpp_pitch[i] = d->vpp_offset[i] = 0;
        d->vpp_modifier[i] = 0;
    }
    d->vpp_gen = 0;
    d->vpp_cs_mask = 0;
}

/* The memory type a linear one-plane DRM PRIME buffer is imported as, for a VPP
 * target, from the VASurfaceAttribMemoryType bits the driver advertises for the
 * VPP config (vaQuerySurfaceAttributes, libva va.h): DRM_PRIME_2, with a
 * VADRMPRIMESurfaceDescriptor; else the old DRM_PRIME, with a
 * VASurfaceAttribExternalBuffers ("only single objects with restricted memory
 * layout", va_drmcommon.h); else 0: no import, the driver's own surfaces are
 * exported instead. Each type has its own descriptor, and a driver reads the
 * descriptor as the type it knows (intel-vaapi-driver i965_CreateSurfaces2 takes
 * KERNEL_DRM and DRM_PRIME with VASurfaceAttribExternalBuffers only, and its
 * i965_QuerySurfaceAttributes advertises VA | KERNEL_DRM | DRM_PRIME), so a type
 * the driver did not advertise is never passed. This choice is unit-tested; the
 * import itself runs only on a GPU whose driver takes it. */
uint32_t extdisplay_vpp_import_type(uint32_t memory_types)
{
    return (memory_types & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) ? VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 :
           (memory_types & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) ? VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME : 0;
}

int extdisplay_decoder_prepare_dmabuf(struct extdisplay_decoder *d, uint32_t slot)
{
    if (!d || slot >= EXTDISPLAY_DMABUF_SLOTS || !d->ready->buf[0] || d->dmabuf_off || !va_disp ||
        d->ready->format != AV_PIX_FMT_VAAPI) return 0;
    if (!d->vpp_gen) {
        /* The VPP config first: the memory types its targets can be imported as are its own. */
        if (d->vpp_cfg == VA_INVALID_ID &&
            vaCreateConfig(va_disp, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &d->vpp_cfg) != VA_STATUS_SUCCESS) {
            d->vpp_cfg = VA_INVALID_ID;
            goto disable_dmabuf;
        }
        uint32_t import = 0;
#ifdef CONFIG_EXTDISPLAY_GBM
        if (va_gbm) {
            /* The memory types the driver takes for this config's surfaces (settable);
             * a NULL list asks for the count (va.h). */
            unsigned n = 0;
            uint32_t types = 0;
            VASurfaceAttrib *list = NULL;
            if (vaQuerySurfaceAttributes(va_disp, d->vpp_cfg, NULL, &n) == VA_STATUS_SUCCESS && n && n <= 256)
                list = calloc(n, sizeof *list);
            if (list && vaQuerySurfaceAttributes(va_disp, d->vpp_cfg, list, &n) == VA_STATUS_SUCCESS)
                for (unsigned i = 0; i < n; i++)
                    if (list[i].type == VASurfaceAttribMemoryType && (list[i].flags & VA_SURFACE_ATTRIB_SETTABLE) &&
                        list[i].value.type == VAGenericValueTypeInteger) types |= (uint32_t)list[i].value.value.i;
            free(list);
            import = extdisplay_vpp_import_type(types);
        }
#endif
        for (;; import = 0) {
            uint32_t made = 0;
#ifdef CONFIG_EXTDISPLAY_GBM
            /* Linear XRGB8888 scanout BOs from libgbm, imported as VPP targets with
             * that memory type. Each PRIME fd is kept for re-export. */
            for (; import && made < EXTDISPLAY_DMABUF_SLOTS; made++) {
                uint32_t i = made;
                struct gbm_bo *bo = gbm_bo_create(va_gbm, d->width, d->height, GBM_FORMAT_XRGB8888,
                                                  GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR);
                if (!bo) break;
                int prime_fd = d->vpp_prime_fd[i] = gbm_bo_get_plane_count(bo) == 1 ? gbm_bo_get_fd(bo) : -1;
                uint32_t pitch = gbm_bo_get_stride(bo), offset = gbm_bo_get_offset(bo, 0);
                uint64_t mod = gbm_bo_get_modifier(bo);
                gbm_bo_destroy(bo);
                if (prime_fd < 0 || !pitch) break;
                if (mod == DRM_FORMAT_MOD_INVALID) mod = DRM_FORMAT_MOD_LINEAR;
                off_t bo_sz = lseek(prime_fd, 0, SEEK_END);
                uint64_t min_sz = (uint64_t)offset + (uint64_t)pitch * d->height;
                uint64_t size = (bo_sz > 0 && (uint64_t)bo_sz >= min_sz) ? (uint64_t)bo_sz : min_sz;
                /* The old descriptor's one plane starts the buffer: i965_suface_external_memory
                 * derives it from pitches[0] and data_size and never reads offsets[0]. */
                if (size > UINT32_MAX || (import == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME && offset)) break;
                d->vpp_pitch[i] = pitch;
                d->vpp_offset[i] = offset;
                d->vpp_modifier[i] = mod;
                VADRMPRIMESurfaceDescriptor prime_2 = {
                    .fourcc = VA_FOURCC_BGRX, .width = d->width, .height = d->height, .num_objects = 1,
                    .objects = { { .fd = prime_fd, .size = (uint32_t)size, .drm_format_modifier = mod } },
                    .num_layers = 1,
                    .layers = { { .drm_format = DRM_FORMAT_XRGB8888, .num_planes = 1,
                                  .object_index = { 0 }, .offset = { offset }, .pitch = { pitch } } },
                };
                /* VA_FOURCC_BGRX is DRM_FORMAT_XRGB8888's byte order (B, G, R, X in memory). */
                uintptr_t handle = (uintptr_t)prime_fd;
                VASurfaceAttribExternalBuffers prime = {
                    .pixel_format = VA_FOURCC_BGRX, .width = d->width, .height = d->height,
                    .data_size = (uint32_t)size, .num_planes = 1, .pitches = { pitch }, .offsets = { offset },
                    .buffers = &handle, .num_buffers = 1,
                };
                VASurfaceAttrib attrs[2] = {
                    { .type = VASurfaceAttribMemoryType, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                      .value = { .type = VAGenericValueTypeInteger, .value = { .i = (int32_t)import } } },
                    { .type = VASurfaceAttribExternalBufferDescriptor, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                      .value = { .type = VAGenericValueTypePointer,
                                 .value = { .p = import == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 ?
                                                 (void *)&prime_2 : (void *)&prime } } },
                };
                if (vaCreateSurfaces(va_disp, VA_RT_FORMAT_RGB32, d->width, d->height,
                                     &d->vpp_surf[i], 1, attrs, 2) != VA_STATUS_SUCCESS) {
                    d->vpp_surf[i] = VA_INVALID_ID; /* none was made */
                    break;
                }
            }
#endif
            if (!import) {
                /* The driver's own surfaces, exported in the layout it chose: without
                 * libgbm, without an advertised DRM PRIME import, or after the driver
                 * refused one. */
                VASurfaceAttrib attrs[2] = {
                    { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                      .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_FOURCC_BGRX } } },
                    { .type = VASurfaceAttribUsageHint, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                      .value = { .type = VAGenericValueTypeInteger,
                                 .value = { .i = VA_SURFACE_ATTRIB_USAGE_HINT_VPP_WRITE |
                                                 VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY |
                                                 VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT } } },
                };
                if (vaCreateSurfaces(va_disp, VA_RT_FORMAT_RGB32, d->width, d->height,
                                     d->vpp_surf, EXTDISPLAY_DMABUF_SLOTS, attrs, 2) == VA_STATUS_SUCCESS)
                    made = EXTDISPLAY_DMABUF_SLOTS;
                else
                    for (uint32_t i = 0; i < EXTDISPLAY_DMABUF_SLOTS; i++) d->vpp_surf[i] = VA_INVALID_ID;
            }
            if (made == EXTDISPLAY_DMABUF_SLOTS &&
                vaCreateContext(va_disp, d->vpp_cfg, (int)d->width, (int)d->height, VA_PROGRESSIVE,
                                d->vpp_surf, EXTDISPLAY_DMABUF_SLOTS, &d->vpp_ctx) == VA_STATUS_SUCCESS) break;
            destroy_vpp_resources(d);
            if (!import) goto disable_dmabuf;
        }
        VAProcColorStandardType in_cs[VAProcColorStandardCount];
        VAProcColorStandardType out_cs[VAProcColorStandardCount];
        VAProcPipelineCaps caps = {
            .input_color_standards = in_cs,
            .num_input_color_standards = VAProcColorStandardCount,
            .output_color_standards = out_cs,
            .num_output_color_standards = VAProcColorStandardCount,
        };
        d->vpp_cs_mask = 0;
        if (vaQueryVideoProcPipelineCaps(va_disp, d->vpp_ctx, NULL, 0, &caps) == VA_STATUS_SUCCESS &&
            caps.input_color_standards) {
            for (unsigned i = 0; i < caps.num_input_color_standards; i++) {
                if (caps.input_color_standards[i] == VAProcColorStandardBT601) d->vpp_cs_mask |= 1u;
                else if (caps.input_color_standards[i] == VAProcColorStandardBT709) d->vpp_cs_mask |= 2u;
            }
        }
        if (++vpp_gen_seq == 0) vpp_gen_seq = 1;
        d->vpp_gen = vpp_gen_seq;
    }
    /* The VA surface's underlying pixel format determines whether siting matters.
     * Mapping follows FFmpeg's libavfilter/vaapi_vpp.c and libva's va_vpp.h. */
    const AVHWFramesContext *frames = (const AVHWFramesContext *)d->ready->hw_frames_ctx->data;
    const enum AVChromaLocation location = chroma_location(frames->sw_format, d->ready->chroma_location);
    static const uint8_t siting[AVCHROMA_LOC_NB] = {
        [AVCHROMA_LOC_UNSPECIFIED] = VA_CHROMA_SITING_UNKNOWN,
        [AVCHROMA_LOC_LEFT]       = VA_CHROMA_SITING_HORIZONTAL_LEFT   | VA_CHROMA_SITING_VERTICAL_CENTER,
        [AVCHROMA_LOC_CENTER]     = VA_CHROMA_SITING_HORIZONTAL_CENTER | VA_CHROMA_SITING_VERTICAL_CENTER,
        [AVCHROMA_LOC_TOPLEFT]    = VA_CHROMA_SITING_HORIZONTAL_LEFT   | VA_CHROMA_SITING_VERTICAL_TOP,
        [AVCHROMA_LOC_TOP]        = VA_CHROMA_SITING_HORIZONTAL_CENTER | VA_CHROMA_SITING_VERTICAL_TOP,
        [AVCHROMA_LOC_BOTTOMLEFT] = VA_CHROMA_SITING_HORIZONTAL_LEFT   | VA_CHROMA_SITING_VERTICAL_BOTTOM,
        [AVCHROMA_LOC_BOTTOM]     = VA_CHROMA_SITING_HORIZONTAL_CENTER | VA_CHROMA_SITING_VERTICAL_BOTTOM,
    };
    VASurfaceID src = (VASurfaceID)(uintptr_t)d->ready->data[3];
    VASurfaceID dst = d->vpp_surf[slot];
    VAProcColorStandardType cs = d->ready->colorspace == AVCOL_SPC_BT709
        ? VAProcColorStandardBT709 : VAProcColorStandardBT601;
    uint32_t cs_bit = cs == VAProcColorStandardBT709 ? 2u : 1u;
    /* Honor the driver's advertised VPP input color standards: if a driver only
     * reports BT.601, fall back to CPU swscale rather than miscoloring BT.709. */
    if (d->vpp_cs_mask && !(d->vpp_cs_mask & cs_bit)) goto disable_dmabuf;
    /* Crop explicitly to the visible frame: FFmpeg allocates VA decode surfaces
     * at 16-aligned coded dimensions, and without surface_region legacy VA VPP
     * resamples the padded coded surface into the visible output. */
    VARectangle region = { .x = 0, .y = 0, .width = (uint16_t)d->width, .height = (uint16_t)d->height };
    VAProcPipelineParameterBuffer param = {
        .surface = src,
        .surface_region = &region,
        .output_region = &region,
        .surface_color_standard = cs,
        .output_color_standard = cs,
        .input_color_properties = {
            .chroma_sample_location = (unsigned)location < AVCHROMA_LOC_NB ? siting[location] : VA_CHROMA_SITING_UNKNOWN,
            .color_range = d->ready->color_range == AVCOL_RANGE_JPEG ? VA_SOURCE_RANGE_FULL : VA_SOURCE_RANGE_REDUCED,
        },
        .output_color_properties = {
            .color_range = VA_SOURCE_RANGE_FULL,
        },
    };
    VABufferID vbuf = VA_INVALID_ID;
    if (vaCreateBuffer(va_disp, d->vpp_ctx, VAProcPipelineParameterBufferType, sizeof param, 1, &param, &vbuf) != VA_STATUS_SUCCESS)
        goto disable_dmabuf;
    /* d->ready keeps the decoded surface alive through VPP submission and
     * explicit completion. Sync before scanout even without implicit dma_resv
     * fences; on failure keep the frame for CPU rendering. */
    VAStatus st = vaBeginPicture(va_disp, d->vpp_ctx, dst);
    if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(va_disp, d->vpp_ctx, &vbuf, 1);
    if (st == VA_STATUS_SUCCESS) st = vaEndPicture(va_disp, d->vpp_ctx);
    vaDestroyBuffer(va_disp, vbuf);
    if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(va_disp, dst);
    if (st != VA_STATUS_SUCCESS) goto disable_dmabuf;
    av_frame_unref(d->ready);
    return 1;
disable_dmabuf:
    /* A submitted or exported slot may still be in use; destroy at close. */
    d->dmabuf_off = 1;
    return 0;
}
int extdisplay_decoder_export_slot(struct extdisplay_decoder *d, uint32_t slot, int *fds, struct extdisplay_dmabuf *info)
{
    if (!d || slot >= EXTDISPLAY_DMABUF_SLOTS || d->dmabuf_off || !va_disp || !d->vpp_gen) return 0;
    for (uint32_t i = 0; i < EXTDISPLAY_DMABUF_MAX_PLANES; i++) fds[i] = -1;
    if (d->vpp_prime_fd[slot] >= 0) {
        int dup_fd = fcntl(d->vpp_prime_fd[slot], F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) goto disable_dmabuf;
        *info = (struct extdisplay_dmabuf){
            .fourcc = DRM_FORMAT_XRGB8888, .num_planes = 1, .num_objects = 1,
            .slot = slot, .generation = d->vpp_gen,
            .pitches = { d->vpp_pitch[slot] }, .offsets = { d->vpp_offset[slot] },
            .modifiers = { d->vpp_modifier[slot] },
        };
        fds[0] = dup_fd;
        return 1;
    }
    VADRMPRIMESurfaceDescriptor prime = {0};
    if (vaExportSurfaceHandle(va_disp, d->vpp_surf[slot], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                              VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &prime) != VA_STATUS_SUCCESS)
        goto disable_dmabuf;
    int valid = prime.num_objects >= 1 && prime.num_objects <= EXTDISPLAY_DMABUF_MAX_PLANES &&
                prime.num_layers == 1 &&
                prime.layers[0].num_planes >= 1 && prime.layers[0].num_planes <= EXTDISPLAY_DMABUF_MAX_PLANES;
    for (uint32_t i = 0; valid && i < prime.num_objects; i++)
        if (prime.objects[i].fd < 0) valid = 0;
    for (uint32_t i = 0; valid && i < prime.layers[0].num_planes; i++)
        if (prime.layers[0].object_index[i] >= prime.num_objects) valid = 0;
    if (!valid) {
        for (uint32_t i = 0; i < prime.num_objects && i < 4; i++)
            if (prime.objects[i].fd >= 0) close(prime.objects[i].fd);
        goto disable_dmabuf;
    }
    *info = (struct extdisplay_dmabuf){
        .fourcc = prime.layers[0].drm_format,
        .num_planes = prime.layers[0].num_planes,
        .num_objects = prime.num_objects,
        .slot = slot,
        .generation = d->vpp_gen,
    };
    for (uint32_t i = 0; i < prime.num_objects; i++) fds[i] = prime.objects[i].fd;
    for (uint32_t i = 0; i < prime.layers[0].num_planes; i++) {
        uint32_t oi = prime.layers[0].object_index[i];
        info->object_index[i] = oi;
        info->pitches[i] = prime.layers[0].pitch[i];
        info->offsets[i] = prime.layers[0].offset[i];
        info->modifiers[i] = prime.objects[oi].drm_format_modifier;
    }
    return 1;
disable_dmabuf:
    d->dmabuf_off = 1;
    return 0;
}
uint32_t extdisplay_decoder_dmabuf_gen(const struct extdisplay_decoder *d) { return d && !d->dmabuf_off ? d->vpp_gen : 0; }
#else
int extdisplay_decoder_prepare_dmabuf(struct extdisplay_decoder *d, uint32_t slot) { (void)d; (void)slot; return 0; }
int extdisplay_decoder_export_slot(struct extdisplay_decoder *d, uint32_t slot, int *fds, struct extdisplay_dmabuf *info)
{ (void)d; (void)slot; (void)fds; (void)info; return 0; }
uint32_t extdisplay_decoder_dmabuf_gen(const struct extdisplay_decoder *d) { (void)d; return 0; }
#endif
int extdisplay_decoder_render(struct extdisplay_decoder *d, uint32_t *dst)
{
    if (!d || !d->ready->buf[0] || !dst) return -1;
    const AVFrame *src = d->ready;
#ifdef CONFIG_EXTDISPLAY_VAAPI
    if (d->ready->format == AV_PIX_FMT_VAAPI) {
        if (!d->sw_frame && !(d->sw_frame = av_frame_alloc())) return -1;
        av_frame_unref(d->sw_frame);
        if (av_hwframe_transfer_data(d->sw_frame, d->ready, 0) < 0) return -1;
        if (av_frame_copy_props(d->sw_frame, d->ready) < 0) return -1;
        src = d->sw_frame;
    }
#endif
    int r = render_frame(d, src, dst);
    av_frame_unref(d->ready);
    if (d->sw_frame) av_frame_unref(d->sw_frame);
    return r;
}
