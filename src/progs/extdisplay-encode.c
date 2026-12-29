/*
 * FFmpeg encoders for the extended-display wire format, one picture at a time
 * on a thread of their own. How a dma-buf gets to the encoder of its own GPU:
 *
 *   VA-API: mapped as a surface (DRM PRIME), converted to NV12 by the video
 *   processor (libavfilter's hwmap and scale_vaapi, as neatvnc has them), encoded.
 *   A picture in memory is a surface itself (a user pointer), read where it is; a
 *   driver that takes no such memory gets it copied into one as it is.
 *
 *   NVENC: imported with EGL as an OpenGL ES renderbuffer, as wlroots draws into
 *   the same buffer, copied (and scaled) into a texture that CUDA has registered,
 *   and from there into an RGB picture of the encoder. CUDA itself imports no
 *   dma-buf, and maps no texture but its own OpenGL's (gpu-screen-recorder's and
 *   Sunshine's way too). A picture in memory goes up as a texture, and on like that.
 *
 * Another GPU's encoder gets it through memory: read back with OpenGL ES here, not
 * by the compositor, which stands still meanwhile. The CPU converts for its own
 * encoders, and where a GPU does not.
 */
#include "extdisplay-encode.h"
#include "file-io.h"
#include "view-screen.h"
#include "wl-capture.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <drm/drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#ifndef EGL_NO_X11
#define EGL_NO_X11 /* libglvnd's name for it, and Khronos' */
#endif
#ifndef EGL_NO_PLATFORM_SPECIFIC_TYPES
#define EGL_NO_PLATFORM_SPECIFIC_TYPES
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/common.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

/* The CPU's way: enough for the conversion of a large picture to take a few milliseconds. */
enum { CPU_THREADS = 4 };
/* Where a picture is, and what the encoder's GPU does with it. */
enum { IN_MEMORY, IN_DMABUF, PLACES };
enum { CONVERTS = 1, READS = 2 };

/* The pictures' GPU as EGL and OpenGL ES 3 have it. */
struct gl {
    EGLDisplay display;
    EGLContext context;
    PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC image_to_renderbuffer;
    /* The capture's buffers, each imported once. */
    struct { uint32_t serial; GLuint renderbuffer, framebuffer; } from[WL_CAPTURE_BUFFERS];
    unsigned next;
    struct { int w, h; GLuint texture, framebuffer; } up; /* for a picture in memory */
    GLuint texture, framebuffer; /* of the stream's size, and CUDA's (resource) */
    void *resource;
};

struct extdisplay_encoder {
    struct extdisplay_encode_cfg asked, cfg; /* cfg: as the encoder's GPU carries it */
    pthread_t thread;
    pthread_mutex_t lock; /* state to out, and closing */
    pthread_cond_t change;
    enum { OPENING, FREE, GIVEN, MADE, FAILED } state;
    int closing;
    char reason[256]; /* why it did not open */
    struct extdisplay_picture picture;
    int force_idr;
    uint64_t tag;
    struct { uint8_t *data; size_t cap; struct extdisplay_packet packet; } out[2];
    int side; /* the one of out being made; the other is the caller's */
    int event;
    atomic_int zero_copy;
    /* The thread's own from here on. */
    int backend;
    int gpu[PLACES]; /* the encoder's GPU converts the pictures from there; READS: and reads them there */
    int direct;      /* the CPU did not touch this picture */
    AVBufferRef *device, *drm, *from_frames;
    AVCodecContext *ctx;
    AVFrame *source, *staging, *surface; /* a picture in memory, in the encoder's format, and on its GPU */
    AVPacket *packet;
    SwsContext *scale;
    AVFilterGraph *graph; /* VA-API: from pictures like graph_from to NV12 of the stream's size */
    AVFilterContext *graph_in, *graph_out;
    struct { int w, h, dma; uint32_t format; uint64_t modifier; } graph_from;
    AVBufferRef *read_in_place; /* VA-API's surface that is the memory at read_at, for the graph's pictures */
    const void *read_at;
    int read_stride;
    struct gl gl;
    uint8_t *read; /* a dma-buf's pixels, read_size bytes */
    size_t read_size;
    int64_t pts;
};

const char *const extdisplay_enc_names[] = {
    [EXTDISPLAY_ENC_VAAPI] = "VA-API", [EXTDISPLAY_ENC_NVENC] = "NVENC", [EXTDISPLAY_ENC_SW] = "software",
};

/* What a codec's level carries, in blocks of 16x16 luma samples: in one picture, and in a second;
 * and the width of a screen's picture that takes all of it. */
static const struct { uint32_t picture, second, width; } level_limits[] = {
    /* Level 5.2 (ITU-T H.264 table A-1), the highest that hardware decoders commonly take. */
    [EXTDISPLAY_CODEC_H264] = { 36864, 2073600, 4096 },
    /* Level 6.2 (ITU-T H.265 table A.8): 35651584 samples, 4278190080 a second. */
    [EXTDISPLAY_CODEC_HEVC] = { 139264, 16711680, 8192 },
};

void extdisplay_encode_fit(struct extdisplay_encode_cfg *cfg)
{
    uint32_t w = FFMIN(cfg->width, EXTDISPLAY_DIM_MAX), h = FFMIN(cfg->height, EXTDISPLAY_DIM_MAX), blocks;
    /* To the GPU's sides as a viewer does it that knows them: the nearest size, then down to an even one. */
    const double part = FFMIN(cfg->max_width ? (double)(cfg->max_width & ~1u) / FFMAX(w, 1) : 1,
                              cfg->max_height ? (double)(cfg->max_height & ~1u) / FFMAX(h, 1) : 1);
    if (part < 1) {
        w = (uint32_t)(w * part + 0.5);
        h = (uint32_t)(h * part + 0.5);
    }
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

void extdisplay_encode_most(const struct extdisplay_encode_cfg *cfg, uint32_t *w, uint32_t *h)
{
    *w = av_clip(cfg->max_width ? (int)(cfg->max_width & ~1u) : INT_MAX, EXTDISPLAY_DIM_MIN, (int)level_limits[cfg->codec].width);
    *h = FFMIN(level_limits[cfg->codec].picture / ((*w + 15) / 16) * 16, EXTDISPLAY_DIM_MAX);
    if (cfg->max_height) *h = av_clip((int)(cfg->max_height & ~1u), EXTDISPLAY_DIM_MIN, (int)*h);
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

/* FFmpeg's name of a DRM format that a capture brings (wl-capture.h). */
static enum AVPixelFormat pixel_format(uint32_t drm)
{
    switch (drm) {
    case DRM_FORMAT_XRGB8888: case DRM_FORMAT_ARGB8888: return AV_PIX_FMT_BGR0;
    case DRM_FORMAT_XBGR8888: case DRM_FORMAT_ABGR8888: return AV_PIX_FMT_RGB0;
    case DRM_FORMAT_RGB888: return AV_PIX_FMT_BGR24;
    case DRM_FORMAT_BGR888: return AV_PIX_FMT_RGB24;
    default: return AV_PIX_FMT_NONE;
    }
}

/* CUDA: libcuda.so.1 comes with NVIDIA's driver and is loaded only then, as
 * FFmpeg does it. Its types, by cuda.h: every handle a pointer. */
struct cuda_copy { /* CUDA_MEMCPY2D */
    size_t src_x, src_y;
    unsigned src_type;
    const void *src_host;
    unsigned long long src_device;
    void *src_array;
    size_t src_pitch, dst_x, dst_y;
    unsigned dst_type;
    void *dst_host;
    unsigned long long dst_device;
    void *dst_array;
    size_t dst_pitch, width, height;
};
enum { CUDA_DEVICE = 2, CUDA_ARRAY = 3, CUDA_READ_ONLY = 1 };
static struct cuda {
    int (*init)(unsigned flags);
    int (*count)(int *devices);
    int (*by_pci)(int *device, const char *address);
    int (*push)(void *context);
    int (*pop)(void **context);
    int (*register_image)(void **resource, unsigned texture, unsigned target, unsigned flags);
    int (*unregister)(void *resource);
    int (*map)(unsigned count, void **resources, void *stream);
    int (*unmap)(unsigned count, void **resources, void *stream);
    int (*array)(void **array, void *resource, unsigned index, unsigned level);
    int (*copy)(const struct cuda_copy *copy, void *stream);
} cuda;
/* The beginning of FFmpeg's AVCUDADeviceContext, whose header needs NVIDIA's cuda.h. */
struct cuda_context { void *context, *stream; };

static int cuda_load(void)
{
    static const struct { const char *name; size_t at; } entries[] = {
        { "cuInit", offsetof(struct cuda, init) }, { "cuDeviceGetCount", offsetof(struct cuda, count) },
        { "cuDeviceGetByPCIBusId", offsetof(struct cuda, by_pci) },
        { "cuCtxPushCurrent_v2", offsetof(struct cuda, push) }, { "cuCtxPopCurrent_v2", offsetof(struct cuda, pop) },
        { "cuGraphicsGLRegisterImage", offsetof(struct cuda, register_image) },
        { "cuGraphicsUnregisterResource", offsetof(struct cuda, unregister) },
        { "cuGraphicsMapResources", offsetof(struct cuda, map) }, { "cuGraphicsUnmapResources", offsetof(struct cuda, unmap) },
        { "cuGraphicsSubResourceGetMappedArray", offsetof(struct cuda, array) },
        { "cuMemcpy2DAsync_v2", offsetof(struct cuda, copy) },
    };
    static int loaded;
    if (loaded) return 0;
    void *library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) return AVERROR(ENOSYS);
    for (size_t i = 0; i < sizeof entries / sizeof *entries; i++)
        if (!(*(void **)((char *)&cuda + entries[i].at) = dlsym(library, entries[i].name))) return AVERROR(ENOSYS);
    if (cuda.init(0)) return AVERROR(ENODEV);
    loaded = 1;
    return 0;
}

/* The number of the CUDA device that a DRM device is. */
static int cuda_device(dev_t device)
{
    char link[64], target[PATH_MAX];
    int r = cuda_load(), number;
    if (r < 0) return r;
    snprintf(link, sizeof link, "/sys/dev/char/%u:%u/device", major(device), minor(device));
    ssize_t n = readlink(link, target, sizeof target - 1);
    if (n < 0) return AVERROR(errno);
    target[n] = '\0';
    const char *address = strrchr(target, '/'); /* .../0000:01:00.0 */
    return cuda.by_pci(&number, address ? address + 1 : target) ? AVERROR(ENODEV) : number;
}

/* NVENC's own words, as nvEncodeAPI.h 11.0 has them: what FFmpeg asks as well,
 * but only to refuse. A version counts for the interface and for each structure. */
#define NVENC_VERSION(structure) (11u | (structure) << 16 | 7u << 28)
struct nvenc_guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
struct nvenc_session { uint32_t version, type; void *device, *none; uint32_t interface, more[253]; void *rest[64]; };
struct nvenc_question { uint32_t version, what, more[62]; };
struct nvenc_calls {
    uint32_t version, none;
    void *before[7];
    int (*capability)(void *session, struct nvenc_guid codec, const struct nvenc_question *question, int *value);
    void *between[19];
    int (*close)(void *session);
    void *one;
    int (*open)(const struct nvenc_session *how, void **session);
    void *rest[288];
};

/* The sides NVENC takes at most, into max_width and max_height; both stay 0 when it does not say. */
static void nvenc_limits(const AVBufferRef *device, struct extdisplay_encode_cfg *cfg)
{
    static const struct nvenc_guid codecs[] = {
        [EXTDISPLAY_CODEC_H264] = { 0x6bc82762, 0x4e63, 0x4ca4, { 0xaa, 0x85, 0x1e, 0x50, 0xf3, 0x21, 0xf6, 0xbf } },
        [EXTDISPLAY_CODEC_HEVC] = { 0x790cdc88, 0x4522, 0x4d7b, { 0x94, 0x25, 0xbd, 0xa9, 0x97, 0x5f, 0x76, 0x03 } },
    };
    enum { CUDA_SESSION = 1, WIDTH_MAX = 16, HEIGHT_MAX = 17 };
    const struct cuda_context *c = ((AVHWDeviceContext *)device->data)->hwctx;
    const struct nvenc_session how = { .version = NVENC_VERSION(1), .type = CUDA_SESSION, .device = c->context, .interface = 11 };
    struct nvenc_calls calls = { .version = NVENC_VERSION(2) };
    int (*create)(struct nvenc_calls *), w = 0, h = 0;
    void *session = NULL, *library = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) return;
    if ((*(void **)&create = dlsym(library, "NvEncodeAPICreateInstance")) != NULL && !create(&calls) && !calls.open(&how, &session) &&
        !calls.capability(session, codecs[cfg->codec], &(struct nvenc_question){ NVENC_VERSION(1), WIDTH_MAX, { 0 } }, &w) &&
        !calls.capability(session, codecs[cfg->codec], &(struct nvenc_question){ NVENC_VERSION(1), HEIGHT_MAX, { 0 } }, &h) &&
        w > 0 && h > 0) {
        cfg->max_width = (uint32_t)w;
        cfg->max_height = (uint32_t)h;
    }
    if (session) calls.close(session);
    dlclose(library);
}

/* OpenGL ES 3 on the pictures' GPU, current on this thread, by EGL's device
 * platform as wlroots opens it (render/egl.c): no window system. NULL, or why not. */
/* An OpenGL ES 3 context, current, on what EGL calls device: NULL, or why not. */
static const char *gl_start(struct gl *gl, EGLDeviceEXT device)
{
    static const EGLint attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, device, NULL);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
        return "EGL does not start on its GPU";
    EGLContext context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    if (context != EGL_NO_CONTEXT && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
        gl->display = display;
        gl->context = context;
        return NULL;
    }
    if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
    return "its GPU has no usable OpenGL ES 3";
}

/* The driver of the GPU whose device the pictures are on. Every EGL there is
 * lists it (libglvnd asks NVIDIA's and Mesa's), and not all can use it: the
 * first that starts. */
static const char *gl_open(struct gl *gl, dev_t device)
{
    if (gl->context) return NULL;
    PFNEGLQUERYDEVICESEXTPROC query = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC string = (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    gl->image_to_renderbuffer =
        (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
    EGLDeviceEXT devices[16];
    EGLint n = 0;
    if (!query || !string || !gl->image_to_renderbuffer || !query(16, devices, &n)) return "EGL lists no GPUs";
    const char *why = "EGL has no driver for its GPU";
    for (EGLint i = 0; i < n && why; i++) {
        static const EGLint files[] = { EGL_DRM_RENDER_NODE_FILE_EXT, EGL_DRM_DEVICE_FILE_EXT };
        int same = 0;
        for (int k = 0; k < 2; k++) {
            struct stat st;
            const char *file = string(devices[i], files[k]);
            same |= file && stat(file, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == device;
        }
        if (same) why = gl_start(gl, devices[i]);
    }
    return why;
}

/* A framebuffer to read the dma-buf from; 0: EGL does not import it. */
static GLuint gl_import(struct gl *gl, const struct wl_dmabuf *d)
{
    static const EGLAttrib names[4][5] = {
        { EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
          EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT },
        { EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
          EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT },
        { EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
          EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT },
        { EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
          EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT },
    };
    for (int i = 0; i < WL_CAPTURE_BUFFERS; i++)
        if (gl->from[i].framebuffer && gl->from[i].serial == d->serial) return gl->from[i].framebuffer;
    EGLAttrib a[6 + 4 * 10 + 1] = { EGL_WIDTH, d->w, EGL_HEIGHT, d->h, EGL_LINUX_DRM_FOURCC_EXT, d->format };
    int n = 6;
    for (int i = 0; i < d->planes; i++) {
        const EGLAttrib values[5] = { d->fd[i], d->offset[i], d->pitch[i], (EGLAttrib)(d->modifier & 0xffffffff),
                                      (EGLAttrib)(d->modifier >> 32) };
        for (int k = 0; k < (d->modifier == DRM_FORMAT_MOD_INVALID ? 3 : 5); k++) {
            a[n++] = names[i][k];
            a[n++] = values[k];
        }
    }
    a[n] = EGL_NONE;
    EGLImage image = eglCreateImage(gl->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
    if (image == EGL_NO_IMAGE) return 0;
    const unsigned slot = gl->next++ % WL_CAPTURE_BUFFERS;
    GLuint *renderbuffer = &gl->from[slot].renderbuffer, *framebuffer = &gl->from[slot].framebuffer;
    glDeleteFramebuffers(1, framebuffer); /* 0 is ignored */
    glDeleteRenderbuffers(1, renderbuffer);
    glGenRenderbuffers(1, renderbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, *renderbuffer);
    gl->image_to_renderbuffer(GL_RENDERBUFFER, image);
    eglDestroyImage(gl->display, image); /* the renderbuffer keeps it */
    glGenFramebuffers(1, framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, *framebuffer);
    glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, *renderbuffer);
    gl->from[slot].serial = d->serial;
    if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return *framebuffer;
    glDeleteFramebuffers(1, framebuffer);
    *framebuffer = 0;
    return 0;
}

/* A framebuffer to read a picture in memory from (blue first, as programs draw); 0: OpenGL ES takes none. */
static GLuint gl_upload(struct gl *gl, const struct wl_dmabuf *d)
{
    if (d->format != DRM_FORMAT_XRGB8888 && d->format != DRM_FORMAT_ARGB8888) return 0;
    if (!gl->up.texture) {
        glGenTextures(1, &gl->up.texture);
        glGenFramebuffers(1, &gl->up.framebuffer);
    }
    glBindTexture(GL_TEXTURE_2D, gl->up.texture);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, gl->up.framebuffer);
    if (gl->up.w != d->w || gl->up.h != d->h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, d->w, d->h, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, NULL);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl->up.texture, 0);
        if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return 0;
        gl->up.w = d->w;
        gl->up.h = d->h;
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, d->stride / 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, d->w, d->h, GL_BGRA_EXT, GL_UNSIGNED_BYTE, d->px);
    return gl->up.framebuffer;
}

/* A texture of the stream's size, of which CUDA makes the encoder's pictures. NULL, or why not. */
static const char *gl_target(struct extdisplay_encoder *enc)
{
    struct gl *gl = &enc->gl;
    const char *why = gl_open(gl, enc->cfg.device);
    if (why) return why;
    glGenTextures(1, &gl->texture);
    glBindTexture(GL_TEXTURE_2D, gl->texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, (GLsizei)enc->cfg.width, (GLsizei)enc->cfg.height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &gl->framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl->framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl->texture, 0);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return "its OpenGL ES makes no such texture";
    const struct cuda_context *c = ((AVHWDeviceContext *)enc->device->data)->hwctx;
    void *popped;
    if (cuda.push(c->context)) return "CUDA does not start";
    int bad = cuda.register_image(&gl->resource, gl->texture, GL_TEXTURE_2D, CUDA_READ_ONLY);
    cuda.pop(&popped);
    if (bad) gl->resource = NULL;
    return bad ? "CUDA does not take OpenGL's textures" : NULL;
}

/* The picture into surface, one of NVENC's. */
static int nvenc_load(struct extdisplay_encoder *enc, const struct wl_dmabuf *d)
{
    struct gl *gl = &enc->gl;
    const int w = enc->ctx->width, h = enc->ctx->height;
    GLuint from = d->planes ? gl_import(gl, d) : gl_upload(gl, d);
    enc->direct &= d->planes > 0;
    if (!from) return AVERROR(EINVAL);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl->framebuffer);
    glBlitFramebuffer(0, 0, d->w, d->h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, d->w == w && d->h == h ? GL_NEAREST : GL_LINEAR);
    if (glGetError() != GL_NO_ERROR) return AVERROR_EXTERNAL;
    int r = av_hwframe_get_buffer(enc->ctx->hw_frames_ctx, enc->surface, 0);
    if (r < 0) return r;
    /* CUDA waits for OpenGL's work at map, OpenGL for CUDA's at unmap, and
     * NVENC for what came before on its stream, which is this one (nvEncodeAPI.h). */
    const struct cuda_context *c = ((AVHWDeviceContext *)enc->device->data)->hwctx;
    struct cuda_copy copy = {
        .src_type = CUDA_ARRAY, .dst_type = CUDA_DEVICE, .dst_device = (uintptr_t)enc->surface->data[0],
        .dst_pitch = (size_t)enc->surface->linesize[0], .width = (size_t)w * 4, .height = (size_t)h,
    };
    void *popped;
    if (cuda.push(c->context)) return AVERROR_EXTERNAL;
    int bad = cuda.map(1, &gl->resource, c->stream);
    if (!bad) {
        bad = cuda.array(&copy.src_array, gl->resource, 0, 0) || cuda.copy(&copy, c->stream);
        bad |= cuda.unmap(1, &gl->resource, c->stream);
    }
    cuda.pop(&popped);
    return bad ? AVERROR_EXTERNAL : 0;
}

static int frames_new(AVBufferRef *device, enum AVPixelFormat format, enum AVPixelFormat memory, int w, int h,
                      AVBufferRef **out)
{
    AVBufferRef *ref = av_hwframe_ctx_alloc(device);
    if (!ref) return AVERROR(ENOMEM);
    AVHWFramesContext *frames = (AVHWFramesContext *)ref->data;
    frames->format = format;
    frames->sw_format = memory;
    frames->width = w;
    frames->height = h;
    int r = av_hwframe_ctx_init(ref);
    if (r < 0) av_buffer_unref(&ref);
    *out = ref;
    return r;
}

static VADisplay va_display(const AVBufferRef *device)
{
    return ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)device->data)->hwctx)->display;
}

/* Whether VA-API's driver encodes the codec, how large at most (into max_width and max_height, as FFmpeg asks
 * before it refuses), and whether its low-power fixed-function entrypoint should be used (1, 0, or an error).
 * Prefer EncSliceLP whenever it accepts YUV420 + CBR so encoding stays off the 3D/render EUs; otherwise use
 * EncSlice, falling back to non-CBR EncSliceLP only when EncSlice is absent. */
static int va_limits(AVBufferRef *device, struct extdisplay_encode_cfg *cfg)
{
    const VADisplay va = va_display(device);
    const VAProfile profile = cfg->codec == EXTDISPLAY_CODEC_HEVC ? VAProfileHEVCMain : VAProfileH264High;
    VAEntrypoint kinds[32], kind = 0;
    VAConfigAttrib format = { .type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420 };
    VAConfigAttrib lp_attrs[2] = {
        { .type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420 },
        { .type = VAConfigAttribRateControl, .value = VA_RC_CBR },
    };
    VAConfigID config = VA_INVALID_ID;
    int n = 0, has_slice = 0, has_lp = 0;
    if (vaMaxNumEntrypoints(va) > (int)FF_ARRAY_ELEMS(kinds) || vaQueryConfigEntrypoints(va, profile, kinds, &n)) n = 0;
    while (n-- > 0) {
        if (kinds[n] == VAEntrypointEncSlice) has_slice = 1;
        else if (kinds[n] == VAEntrypointEncSliceLP) has_lp = 1;
    }
    if (has_lp) {
        VAConfigAttrib rc = { .type = VAConfigAttribRateControl };
        if (vaGetConfigAttributes(va, profile, VAEntrypointEncSliceLP, &rc, 1) == VA_STATUS_SUCCESS &&
            rc.value != VA_ATTRIB_NOT_SUPPORTED && (rc.value & VA_RC_CBR) &&
            vaCreateConfig(va, profile, VAEntrypointEncSliceLP, lp_attrs, 2, &config) == VA_STATUS_SUCCESS)
            kind = VAEntrypointEncSliceLP;
    }
    if (!kind && has_slice && vaCreateConfig(va, profile, VAEntrypointEncSlice, &format, 1, &config) == VA_STATUS_SUCCESS)
        kind = VAEntrypointEncSlice;
    if (!kind && has_lp && vaCreateConfig(va, profile, VAEntrypointEncSliceLP, &format, 1, &config) == VA_STATUS_SUCCESS)
        kind = VAEntrypointEncSliceLP;
    if (!kind) return AVERROR(ENOSYS);
    AVVAAPIHWConfig *question = av_hwdevice_hwconfig_alloc(device);
    if (question) question->config_id = config;
    AVHWFramesConstraints *most = question ? av_hwdevice_get_hwframe_constraints(device, question) : NULL;
    if (most) {
        cfg->max_width = (uint32_t)most->max_width;
        cfg->max_height = (uint32_t)most->max_height;
    }
    av_hwframe_constraints_free(&most);
    av_free(question);
    vaDestroyConfig(va, config);
    return kind == VAEntrypointEncSliceLP;
}

static uint32_t va_format(uint32_t drm)
{
    return drm == DRM_FORMAT_XRGB8888 ? VA_FOURCC_BGRX : drm == DRM_FORMAT_ARGB8888 ? VA_FOURCC_BGRA :
           drm == DRM_FORMAT_XBGR8888 ? VA_FOURCC_RGBX : VA_FOURCC_RGBA;
}

/* A surface that is somebody's memory: kind (VA_SURFACE_ATTRIB_MEM_TYPE_*), described by how. */
static VAStatus va_surface(VADisplay va, int w, int h, int kind, void *how, VASurfaceID *out)
{
    VASurfaceAttrib a[] = {
        { .type = VASurfaceAttribMemoryType, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypeInteger, .value = { .i = kind } } },
        { .type = VASurfaceAttribExternalBufferDescriptor, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypePointer, .value = { .p = how } } },
    };
    return vaCreateSurfaces(va, VA_RT_FORMAT_RGB32, (unsigned)w, (unsigned)h, out, 1, a, 2);
}

/* Whether VA-API's driver makes a surface of the dma-buf in the arrangement it has.
 * FFmpeg asks the same, but after a refusal it imports the buffer the old way, which
 * names none: a compressed picture then comes out black, and nothing says so. */
static int va_takes(const AVBufferRef *device, const struct wl_dmabuf *d)
{
    if (d->modifier == DRM_FORMAT_MOD_INVALID) return 1;
    const VADisplay va = va_display(device);
    const off_t size = lseek(d->fd[0], 0, SEEK_END);
    VADRMPRIMESurfaceDescriptor desc = {
        .fourcc = va_format(d->format),
        .width = (uint32_t)d->w, .height = (uint32_t)d->h, .num_objects = 1,
        .objects = { { .fd = d->fd[0], .size = size > 0 ? (uint32_t)size : 0, .drm_format_modifier = d->modifier } },
        .num_layers = 1, .layers = { { .drm_format = d->format, .num_planes = (uint32_t)d->planes } },
    };
    for (int i = 0; i < d->planes; i++) {
        desc.layers[0].offset[i] = d->offset[i];
        desc.layers[0].pitch[i] = d->pitch[i];
    }
    for (int plain = 0; plain < 2; plain++) {
        VASurfaceID made;
        if (va_surface(va, d->w, d->h, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &desc, &made) == VA_STATUS_SUCCESS) {
            vaDestroySurfaces(va, &made, 1);
            return !plain;
        }
        /* Was it this arrangement, or does the driver know none by name? */
        desc.objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
        desc.layers[0].num_planes = 1;
    }
    return d->planes == 1; /* the old way is its only one, and enough for a buffer without compression data */
}

int extdisplay_encode_takes(dev_t device, const struct wl_dmabuf *d)
{
    static AVBufferRef *va;
    static dev_t of;
    if (device != of) {
        char name[PATH_MAX];
        av_buffer_unref(&va);
        if (wl_dmabuf_node(device, name, sizeof name) == 0) (void)av_hwdevice_ctx_create(&va, AV_HWDEVICE_TYPE_VAAPI, name, NULL, 0);
        of = device;
    }
    return !va || va_takes(va, d); /* without VA-API EGL reads it, as it was drawn */
}

static void graph_close(struct extdisplay_encoder *enc)
{
    avfilter_graph_free(&enc->graph);
    av_buffer_unref(&enc->from_frames);
    av_buffer_unref(&enc->read_in_place);
    enc->read_at = NULL;
    enc->graph_from.format = 0;
}

/* VA-API's way for pictures of this size and format: a dma-buf is mapped, one in
 * memory comes in a surface (from_frames), and the video processor scales and
 * converts it. The colours as the CPU converts them: with the primaries unnamed
 * Intel's driver takes BT.601's matrix whatever is asked, and the transfer stays
 * unnamed, so that no driver maps gamma too. */
static int graph_open(struct extdisplay_encoder *enc, const struct wl_dmabuf *d)
{
    char scaling[160];
    const int w = d->w, h = d->h, dma = d->planes > 0, same = w == enc->ctx->width && h == enc->ctx->height;
    snprintf(scaling, sizeof scaling, "w=%d:h=%d:format=nv12:mode=%s:out_color_matrix=bt709:out_color_primaries=bt709:out_range=limited:out_chroma_location=%s",
             enc->ctx->width, enc->ctx->height, same ? "fast" : "hq", av_chroma_location_name(enc->ctx->chroma_sample_location));
    graph_close(enc);
    int r = frames_new(dma ? enc->drm : enc->device, dma ? AV_PIX_FMT_DRM_PRIME : AV_PIX_FMT_VAAPI, pixel_format(d->format), w, h,
                       &enc->from_frames);
    if (r < 0) return r;
    AVFilterGraph *g = enc->graph = avfilter_graph_alloc();
    AVBufferSrcParameters *p = av_buffersrc_parameters_alloc();
    AVFilterContext *map = NULL, *scale = NULL;
    r = AVERROR(ENOMEM);
    if (!g || !p) goto done;
    g->nb_threads = 1; /* the GPU does it */
    enc->graph_in = avfilter_graph_alloc_filter(g, avfilter_get_by_name("buffer"), "in");
    if (dma) map = avfilter_graph_alloc_filter(g, avfilter_get_by_name("hwmap"), "map");
    if (!enc->graph_in || (dma && (!map || !(map->hw_device_ctx = av_buffer_ref(enc->device))))) goto done;
    p->format = dma ? AV_PIX_FMT_DRM_PRIME : AV_PIX_FMT_VAAPI;
    p->width = w;
    p->height = h;
    p->time_base = enc->ctx->time_base;
    p->hw_frames_ctx = enc->from_frames;
    p->color_space = AVCOL_SPC_RGB;
    p->color_range = AVCOL_RANGE_JPEG;
    if ((r = av_buffersrc_parameters_set(enc->graph_in, p)) < 0 || (r = avfilter_init_str(enc->graph_in, NULL)) < 0 ||
        (map && (r = avfilter_init_str(map, "mode=read")) < 0) ||
        (r = avfilter_graph_create_filter(&scale, avfilter_get_by_name("scale_vaapi"), "scale", scaling, NULL, g)) < 0 ||
        (r = avfilter_graph_create_filter(&enc->graph_out, avfilter_get_by_name("buffersink"), "out", NULL, NULL, g)) < 0 ||
        (map && (r = avfilter_link(enc->graph_in, 0, map, 0)) < 0) ||
        (r = avfilter_link(map ? map : enc->graph_in, 0, scale, 0)) < 0 ||
        (r = avfilter_link(scale, 0, enc->graph_out, 0)) < 0 || (r = avfilter_graph_config(g, NULL)) < 0) goto done;
    enc->graph_from.w = w;
    enc->graph_from.h = h;
    enc->graph_from.dma = dma;
    enc->graph_from.format = d->format;
    enc->graph_from.modifier = d->modifier;
done:
    av_free(p);
    return r < 0 ? r : 0;
}

/* A picture in memory as a frame. */
static void memory_frame(AVFrame *f, const struct wl_dmabuf *d)
{
    f->data[0] = (uint8_t *)d->px;
    f->linesize[0] = d->stride;
    f->format = pixel_format(d->format);
    f->width = d->w;
    f->height = d->h;
    f->colorspace = AVCOL_SPC_RGB;
    f->color_range = AVCOL_RANGE_JPEG;
}

static void surface_free(void *display, uint8_t *data)
{
    VASurfaceID id = (VASurfaceID)(uintptr_t)data;
    vaDestroySurfaces(display, &id, 1);
}

/* A picture in memory as a surface: the memory itself where the driver takes that, whole pages in
 * rows as it wants them, and the GPU then reads it; else copied into one. */
static int memory_surface(struct extdisplay_encoder *enc, const struct wl_dmabuf *d, AVFrame *f)
{
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    if (enc->gpu[IN_MEMORY] == READS && (uintptr_t)d->px % page == 0) {
        if (enc->read_at != d->px || enc->read_stride != d->stride) { /* kept: to pin the pages takes longer than to read them */
            uintptr_t from = (uintptr_t)d->px;
            VASurfaceAttribExternalBuffers how = {
                .pixel_format = va_format(d->format), .width = (unsigned)d->w, .height = (unsigned)d->h, .num_planes = 1,
                .data_size = (uint32_t)(((uintptr_t)d->stride * (uintptr_t)d->h + page - 1) / page * page),
                .pitches = { (uint32_t)d->stride }, .buffers = &from, .num_buffers = 1,
            };
            const VADisplay va = va_display(enc->device);
            VASurfaceID id;
            av_buffer_unref(&enc->read_in_place);
            if (va_surface(va, d->w, d->h, VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR, &how, &id) == VA_STATUS_SUCCESS &&
                !(enc->read_in_place = av_buffer_create((uint8_t *)(uintptr_t)id, 1, surface_free, va, 0))) vaDestroySurfaces(va, &id, 1);
            enc->read_at = d->px;
            enc->read_stride = d->stride;
        }
        if (enc->read_in_place) {
            f->buf[0] = av_buffer_ref(enc->read_in_place);
            f->hw_frames_ctx = av_buffer_ref(enc->from_frames);
            f->data[3] = enc->read_in_place->data;
            f->format = AV_PIX_FMT_VAAPI;
            f->width = d->w;
            f->height = d->h;
            return f->buf[0] && f->hw_frames_ctx ? 0 : AVERROR(ENOMEM);
        }
    }
    AVFrame memory = { 0 };
    memory_frame(&memory, d);
    enc->direct = 0;
    int r = av_hwframe_get_buffer(enc->from_frames, f, 0);
    return r < 0 ? r : av_hwframe_transfer_data(f, &memory, 0);
}

/* The picture into surface, an NV12 one of VA-API's. */
static int vaapi_load(struct extdisplay_encoder *enc, const struct wl_dmabuf *d)
{
    AVFrame *f = enc->source;
    int r = 0;
    if (d->w != enc->graph_from.w || d->h != enc->graph_from.h || d->format != enc->graph_from.format ||
        (d->planes > 0) != enc->graph_from.dma || d->modifier != enc->graph_from.modifier)
        r = d->planes && !va_takes(enc->device, d) ? AVERROR(EINVAL) : graph_open(enc, d);
    if (r < 0) return r;
    if (!d->planes) {
        if ((r = memory_surface(enc, d, f)) < 0) goto done;
    } else {
        r = AVERROR(ENOMEM);
        if (!(f->buf[0] = av_buffer_allocz(sizeof(AVDRMFrameDescriptor))) ||
            !(f->hw_frames_ctx = av_buffer_ref(enc->from_frames))) goto done;
        AVDRMFrameDescriptor *desc = (AVDRMFrameDescriptor *)f->buf[0]->data;
        off_t size = lseek(d->fd[0], 0, SEEK_END);
        desc->nb_objects = 1;
        desc->objects[0].fd = d->fd[0];
        desc->objects[0].size = size > 0 ? (size_t)size : 0;
        desc->objects[0].format_modifier = d->modifier;
        desc->nb_layers = 1;
        desc->layers[0].format = d->format;
        desc->layers[0].nb_planes = d->planes;
        for (int i = 0; i < d->planes; i++)
            desc->layers[0].planes[i] = (AVDRMPlaneDescriptor){ .offset = d->offset[i], .pitch = d->pitch[i] };
        f->data[0] = (uint8_t *)desc;
        f->format = AV_PIX_FMT_DRM_PRIME;
        f->width = d->w;
        f->height = d->h;
    }
    f->colorspace = AVCOL_SPC_RGB;
    f->color_range = AVCOL_RANGE_JPEG;
    f->pts = enc->pts;
    r = av_buffersrc_add_frame(enc->graph_in, f);
    if (r >= 0) r = av_buffersink_get_frame(enc->graph_out, enc->surface);
    /* Read by now, for who draws there next. */
    if (r >= 0 && !d->planes) vaSyncSurface(va_display(enc->device), (VASurfaceID)(uintptr_t)enc->surface->data[3]);
done:
    av_frame_unref(f);
    return r < 0 ? r : 0;
}

/* The dma-buf's pixels into read, upright, red first: the same picture in memory. NULL, or why not. */
static const char *gl_read(struct extdisplay_encoder *enc, const struct wl_dmabuf *d, struct wl_dmabuf *out)
{
    const char *why = gl_open(&enc->gl, enc->cfg.device);
    if (why) return why;
    const size_t size = (size_t)d->w * (size_t)d->h * 4;
    if (size > enc->read_size) {
        av_free(enc->read);
        enc->read_size = 0;
        if (!(enc->read = av_malloc(size + AV_INPUT_BUFFER_PADDING_SIZE))) return "no memory";
        enc->read_size = size;
    }
    GLuint from = gl_import(&enc->gl, d);
    if (!from) return "EGL does not import it";
    glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
    glReadPixels(0, 0, d->w, d->h, GL_RGBA, GL_UNSIGNED_BYTE, enc->read);
    *out = (struct wl_dmabuf){ .w = d->w, .h = d->h, .format = DRM_FORMAT_XBGR8888, .px = enc->read, .stride = d->w * 4 };
    return glGetError() == GL_NO_ERROR ? NULL : "OpenGL ES does not read it";
}

/* A picture in memory to the encoder's format and size by the CPU, and up to its GPU where it has one. */
static int memory_load(struct extdisplay_encoder *enc, const struct wl_dmabuf *d, AVFrame **out)
{
    int r = av_frame_make_writable(enc->staging);
    if (r < 0) return r;
    memory_frame(enc->source, d);
    r = sws_scale_frame(enc->scale, enc->staging, enc->source);
    av_frame_unref(enc->source);
    *out = enc->staging;
    if (r < 0 || !enc->ctx->hw_frames_ctx) return r;
    *out = enc->surface;
    if ((r = av_hwframe_get_buffer(enc->ctx->hw_frames_ctx, enc->surface, 0)) < 0) return r;
    return av_hwframe_transfer_data(enc->surface, enc->staging, 0);
}

/* The picture as a frame that the encoder takes. */
static int picture_load(struct extdisplay_encoder *enc, const struct wl_dmabuf *d, AVFrame **out)
{
    const int place = d->planes ? IN_DMABUF : IN_MEMORY;
    struct wl_dmabuf copy;
    /* The compositor's drawing has ended when the buffer's write fences have
     * signalled: Mesa's drivers and wlroots' Vulkan renderer put them there. */
    struct pollfd drawn = { .fd = d->fd[0], .events = POLLIN };
    while (d->planes && poll(&drawn, 1, -1) < 0 && errno == EINTR) {}
    if (enc->gpu[place]) {
        int r = enc->backend == EXTDISPLAY_ENC_NVENC ? nvenc_load(enc, d) : vaapi_load(enc, d);
        if (r >= 0) {
            *out = enc->surface;
            return 0;
        }
        av_frame_unref(enc->surface);
        if (!d->planes && enc->gpu[place] == READS && enc->backend == EXTDISPLAY_ENC_VAAPI) {
            enc->gpu[place] = CONVERTS; /* memory that it may not read, say: copied it takes it */
            return picture_load(enc, d, out);
        }
        enc->gpu[place] = 0;
        av_log(NULL, AV_LOG_WARNING, "Extended display: %s does not take the pictures %s (%s); the CPU %s them\n",
               extdisplay_enc_names[enc->backend], d->planes ? "from their buffers" : "as they are in memory", av_err2str(r),
               d->planes ? "copies" : "converts");
    }
    enc->direct = 0;
    if (!d->planes) return memory_load(enc, d, out);
    const char *why = gl_read(enc, d, &copy);
    if (!why) return picture_load(enc, &copy, out);
    av_log(NULL, AV_LOG_ERROR, "Extended display: a picture cannot be read from its GPU: %s\n", why);
    return AVERROR(ENOSYS);
}

/* The access unit with 4-byte start codes into the free side of out. */
static int annex_b(struct extdisplay_encoder *enc)
{
    const uint8_t *data = enc->packet->data;
    size_t size = (size_t)enc->packet->size, nal = 0, len = 0;
    uint8_t **out = &enc->out[enc->side].data;
    size_t *cap = &enc->out[enc->side].cap;
    if (!data || size < 4 || size > EXTDISPLAY_WIRE_MAX) return AVERROR_INVALIDDATA;
    /* Each delimiter closes the preceding NAL; end of packet closes the last. */
    for (size_t i = 2; i <= size; i++) {
        if (i < size && (data[i] != 1 || data[i - 1] || data[i - 2])) continue;
        size_t start = i == size ? size : i - (i >= 3 && !data[i - 3] ? 3 : 2);
        if (!nal) {
            if (i == size) return AVERROR_INVALIDDATA;
            for (size_t j = 0; j < start; j++) if (data[j]) return AVERROR_INVALIDDATA;
        } else {
            if (start <= nal) return AVERROR_INVALIDDATA;
            size_t end = len + 4 + start - nal;
            if (end > EXTDISPLAY_WIRE_MAX) return AVERROR(EMSGSIZE);
            if (end > *cap) {
                size_t more = FFMIN(EXTDISPLAY_WIRE_MAX, FFMAX(end, *cap * 2));
                uint8_t *buf = realloc(*out, more);
                if (!buf) return AVERROR(ENOMEM);
                *out = buf;
                *cap = more;
            }
            memcpy(*out + len, "\0\0\0\1", 4);
            memcpy(*out + len + 4, data + nal, start - nal);
            len = end;
        }
        nal = i + 1;
    }
    enc->out[enc->side].packet.data = *out;
    enc->out[enc->side].packet.len = len;
    return 0;
}

/* One picture to its packet, in the free side of out. */
static int encode(struct extdisplay_encoder *enc, const struct extdisplay_picture *picture, int force_idr)
{
    const struct wl_dmabuf memory = { .w = picture->w, .h = picture->h, .format = DRM_FORMAT_XRGB8888, .px = picture->px,
                                      .stride = picture->stride_px * 4 }, *d = picture->dma ? picture->dma : &memory;
    const double begun = base_monotonic();
    struct extdisplay_packet *packet = &enc->out[enc->side].packet;
    AVFrame *f = NULL;
    uint32_t seq = 0;
    int whole = !picture->screen || view_screen_copy_begin(picture->screen, &seq);
    packet->len = 0;
    enc->direct = 1;
    int r = whole ? picture_load(enc, d, &f) : 0;
    packet->load_us = (int64_t)((base_monotonic() - begun) * 1e6);
    if (picture->screen && whole) whole = view_screen_copy_end(picture->screen, seq);
    if (r >= 0 && whole) {
        f->pts = enc->pts++;
        f->duration = 1;
        f->colorspace = enc->ctx->colorspace;
        f->color_range = enc->ctx->color_range;
        int key = force_idr || !f->pts;
        f->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        f->flags = (f->flags & ~AV_FRAME_FLAG_KEY) | (key ? AV_FRAME_FLAG_KEY : 0);
        r = avcodec_send_frame(enc->ctx, f);
        /* It comes at once: no encoder here is set up to keep pictures back. */
        if (r >= 0) r = avcodec_receive_packet(enc->ctx, enc->packet);
        if (r >= 0) r = annex_b(enc);
        packet->key = (enc->packet->flags & AV_PKT_FLAG_KEY) != 0;
        packet->encode_us = (int64_t)((base_monotonic() - begun) * 1e6);
        av_packet_unref(enc->packet);
    }
    /* The codec keeps its own reference until it no longer needs the surface. */
    av_frame_unref(enc->surface);
    if (r < 0) av_log(enc->ctx, AV_LOG_ERROR, "Extended display encode failed: %s\n", av_err2str(r));
    return r;
}

/* Everything the thread made, so that another encoder can be tried. */
static void backend_close(struct extdisplay_encoder *enc)
{
    struct gl *gl = &enc->gl;
    if (gl->resource) {
        const struct cuda_context *c = ((AVHWDeviceContext *)enc->device->data)->hwctx;
        void *popped;
        if (!cuda.push(c->context)) {
            cuda.unregister(gl->resource);
            cuda.pop(&popped);
        }
    }
    if (gl->context) {
        /* Its framebuffers and textures go with it. The display stays: it is the
         * process's, and opening it is what takes long. */
        eglMakeCurrent(gl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(gl->display, gl->context);
        eglReleaseThread();
    }
    memset(gl, 0, sizeof *gl);
    graph_close(enc);
    sws_free_context(&enc->scale);
    av_packet_free(&enc->packet);
    av_frame_free(&enc->source);
    av_frame_free(&enc->staging);
    av_frame_free(&enc->surface);
    avcodec_free_context(&enc->ctx);
    av_buffer_unref(&enc->drm);
    av_buffer_unref(&enc->device);
    enc->gpu[IN_MEMORY] = enc->gpu[IN_DMABUF] = 0;
}

/* The codec of backend: its pictures in frames (on its GPU) or, without, in memory. low_power: va_limits. */
static int codec_open(struct extdisplay_encoder *enc, enum extdisplay_enc_backend backend, AVBufferRef *frames, int low_power)
{
    static const char *const names[][2] = {
        [EXTDISPLAY_ENC_VAAPI] = { "h264_vaapi", "hevc_vaapi" },
        [EXTDISPLAY_ENC_NVENC] = { "h264_nvenc", "hevc_nvenc" },
        [EXTDISPLAY_ENC_SW] = { "libx264", "libx265" },
    };
    const struct extdisplay_encode_cfg *cfg = &enc->cfg;
    int hevc = cfg->codec == EXTDISPLAY_CODEC_HEVC;
    const AVCodec *codec = avcodec_find_encoder_by_name(names[backend][hevc]);
    if (!codec) return AVERROR_ENCODER_NOT_FOUND;
    AVCodecContext *ctx = enc->ctx = avcodec_alloc_context3(codec);
    if (!ctx || (frames && !(ctx->hw_frames_ctx = av_buffer_ref(frames)))) return AVERROR(ENOMEM);
    enum AVPixelFormat staging = frames ? ((AVHWFramesContext *)frames->data)->sw_format : AV_PIX_FMT_YUV420P;
    const int rgb = staging == AV_PIX_FMT_RGB0;
    ctx->width = (int)cfg->width;
    ctx->height = (int)cfg->height;
    ctx->time_base = (AVRational){ 1, (int)cfg->fps };
    ctx->framerate = (AVRational){ (int)cfg->fps, 1 };
    /* Keyframes when they are asked for: nothing is lost on the way, and each costs
     * the bits of several pictures. Not every VA-API driver takes INT_MAX (Sunshine's limit). */
    ctx->gop_size = INT16_MAX;
    ctx->max_b_frames = 0;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_CLOSED_GOP;
    ctx->pix_fmt = frames ? ((AVHWFramesContext *)frames->data)->format : staging;
    int chroma_w, chroma_h;
    /* Match H.264/HEVC's 4:2:0 default, rather than swscale's centered default. */
    if (av_pix_fmt_get_chroma_sub_sample(staging, &chroma_w, &chroma_h) == 0 && chroma_w == 1 && chroma_h == 1)
        ctx->chroma_sample_location = AVCHROMA_LOC_LEFT;
    /* NVENC converts RGB itself, by BT.601, and FFmpeg writes that into the stream (nvenc.c). */
    ctx->colorspace = rgb ? AVCOL_SPC_BT470BG : AVCOL_SPC_BT709;
    ctx->color_range = AVCOL_RANGE_MPEG;
    ctx->bit_rate = ctx->rc_max_rate = (int64_t)extdisplay_encode_kbps(cfg) * 1000;
    /* What one picture may take at most, five times its share (about a bit a
     * pixel): sharp at once when all of it changes, as nothing refines it once the
     * screen rests, and paid back within five pictures, so that neither the
     * delay nor the quality swings for longer. Each must also fit one payload. */
    ctx->rc_buffer_size = (int)FFMIN(ctx->bit_rate * 5 / cfg->fps, (int64_t)(EXTDISPLAY_WIRE_MAX / 2 * 8));

    const char *opts;
    if (backend == EXTDISPLAY_ENC_VAAPI) {
        opts = low_power ? "async_depth=1,low_power=1" : "async_depth=1";
        /* The driver's highest level is its fastest (va.h); FFmpeg brings this
         * down to it, with a warning, which is why warnings wait for the opening's end. */
        ctx->compression_level = INT_MAX;
        ctx->log_level_offset = AV_LOG_VERBOSE - AV_LOG_WARNING;
    }
    /* NVENC repeats parameter sets on IDR when global headers are off. The first
     * pass, over a quarter of the pixels, is what keeps a changed picture in its share. */
    else if (backend == EXTDISPLAY_ENC_NVENC)
        opts = "preset=p1,tune=ull,rc=cbr,multipass=qres,zerolatency=1,delay=0,forced-idr=1";
    /* libx265 takes keyint from ctx->gop_size. */
    else opts = hevc ? "preset=ultrafast,tune=zerolatency,forced-idr=1,"
                       "x265-params=annexb=1:repeat-headers=1:bframes=0:scenecut=0:log-level=error"
                     : "preset=ultrafast,tune=zerolatency,forced-idr=1,"
                       "x264-params=annexb=1:repeat-headers=1:bframes=0:scenecut=0";
    int r;
    if ((r = av_opt_set_from_string(ctx->priv_data, opts, NULL, "=", ",")) < 0 ||
        (r = avcodec_open2(ctx, codec, NULL)) < 0) return r;
    ctx->log_level_offset = 0;

    enc->packet = av_packet_alloc();
    enc->source = av_frame_alloc();
    enc->staging = av_frame_alloc();
    enc->surface = av_frame_alloc();
    enc->scale = sws_alloc_context();
    if (!enc->packet || !enc->source || !enc->staging || !enc->surface || !enc->scale) return AVERROR(ENOMEM);
    enc->scale->flags = SWS_BILINEAR;
    /* Keep the phase-aware filter: the fast RGB paths can pre-average pairs. */
    if (ctx->chroma_sample_location != AVCHROMA_LOC_UNSPECIFIED)
        enc->scale->flags |= SWS_FULL_CHR_H_INP | SWS_ACCURATE_RND;
    enc->scale->threads = CPU_THREADS;
    enc->staging->format = staging;
    enc->staging->width = ctx->width;
    enc->staging->height = ctx->height;
    enc->staging->colorspace = rgb ? AVCOL_SPC_RGB : ctx->colorspace;
    enc->staging->color_range = rgb ? AVCOL_RANGE_JPEG : ctx->color_range;
    enc->staging->chroma_location = ctx->chroma_sample_location;
    enc->backend = backend;
    return av_frame_get_buffer(enc->staging, 0);
}

/* The encoder of a GPU: VA-API's at a device file, or NVENC of a CUDA device,
 * by its number, for the size asked for or what it has room for. own: the pictures are on it. */
static int gpu_open(struct extdisplay_encoder *enc, enum extdisplay_enc_backend backend, const char *name, int own)
{
    const int nvenc = backend == EXTDISPLAY_ENC_NVENC;
    AVBufferRef *frames = NULL;
    int low_power = 0;
    enc->cfg = enc->asked;
    int r = av_hwdevice_ctx_create(&enc->device, nvenc ? AV_HWDEVICE_TYPE_CUDA : AV_HWDEVICE_TYPE_VAAPI, name, NULL, 0);
    if (r >= 0 && nvenc) nvenc_limits(enc->device, &enc->cfg);
    else if (r >= 0) r = low_power = va_limits(enc->device, &enc->cfg);
    extdisplay_encode_fit(&enc->cfg);
    const int w = (int)enc->cfg.width, h = (int)enc->cfg.height;
    if (r >= 0) r = frames_new(enc->device, nvenc ? AV_PIX_FMT_CUDA : AV_PIX_FMT_VAAPI,
                               nvenc ? AV_PIX_FMT_RGB0 : AV_PIX_FMT_NV12, w, h, &frames);
    if (r >= 0) r = codec_open(enc, backend, frames, low_power);
    if (r < 0 && !nvenc && low_power && !enc->packet) {
        avcodec_free_context(&enc->ctx);
        r = codec_open(enc, backend, frames, 0);
    }
    av_buffer_unref(&frames);
    if (r < 0) {
        backend_close(enc);
        return r;
    }
    if (nvenc && !own) return 0;
    /* Whether it takes the pictures as they are, too; for VA-API in the usual format, until another comes. */
    const struct wl_dmabuf usual = { .w = w, .h = h, .format = DRM_FORMAT_XRGB8888, .planes = own };
    const char *why = NULL;
    if (nvenc) why = gl_target(enc);
    else if ((own && (r = av_hwdevice_ctx_create(&enc->drm, AV_HWDEVICE_TYPE_DRM, name, NULL, 0)) < 0) ||
             (r = graph_open(enc, &usual)) < 0) why = "its video processor does not take them";
    enc->gpu[IN_MEMORY] = why ? 0 : READS;
    enc->gpu[IN_DMABUF] = own && !why;
    if (why) av_log(NULL, AV_LOG_WARNING, "Extended display: the CPU converts the pictures for %s: %s%s%s\n",
                    extdisplay_enc_names[backend], why, r < 0 ? ": " : "", r < 0 ? av_err2str(r) : "");
    return 0;
}

/* The pictures' own GPU, then the others (with their buffers through the CPU); or software. */
static int backend_open(struct extdisplay_encoder *enc)
{
    const struct extdisplay_encode_cfg *cfg = &enc->asked;
    char name[PATH_MAX];
    int va = AVERROR(ENODEV), nv = AVERROR(ENODEV), own = -1, devices = 0;
    if (cfg->software) {
        int r = codec_open(enc, EXTDISPLAY_ENC_SW, NULL, 0);
        if (r < 0) backend_close(enc);
        return r;
    }
    if (cfg->device) {
        va = wl_dmabuf_node(cfg->device, name, sizeof name) < 0 ? AVERROR(errno) : gpu_open(enc, EXTDISPLAY_ENC_VAAPI, name, 1);
        if (va == 0) return 0;
        nv = own = cuda_device(cfg->device);
        if (own >= 0) {
            snprintf(name, sizeof name, "%d", own);
            if ((nv = gpu_open(enc, EXTDISPLAY_ENC_NVENC, name, 1)) == 0) return 0;
        }
        av_log(NULL, AV_LOG_WARNING, "Extended display: the GPU the pictures are on does not encode them (%s: %s; %s: %s); "
               "the CPU copies them to another encoder\n", extdisplay_enc_names[EXTDISPLAY_ENC_VAAPI], av_err2str(va),
               extdisplay_enc_names[EXTDISPLAY_ENC_NVENC], av_err2str(nv));
        va = AVERROR(ENODEV);
    }
    for (int i = 128; i <= 135; i++) {
        struct stat st;
        snprintf(name, sizeof name, "/dev/dri/renderD%d", i);
        if (stat(name, &st) < 0 || st.st_rdev == cfg->device) continue;
        if ((va = gpu_open(enc, EXTDISPLAY_ENC_VAAPI, name, 0)) == 0) return 0;
    }
    if ((nv = cuda_load()) == 0 && (cuda.count(&devices) || !devices)) nv = AVERROR(ENODEV);
    for (int i = 0; i < devices; i++) {
        if (i == own) continue;
        snprintf(name, sizeof name, "%d", i);
        if ((nv = gpu_open(enc, EXTDISPLAY_ENC_NVENC, name, 0)) == 0) return 0;
    }
    av_log(NULL, AV_LOG_WARNING, "Extended display: no GPU encodes %s: %s: %s; %s: %s\n",
           cfg->codec == EXTDISPLAY_CODEC_HEVC ? "HEVC" : "H.264", extdisplay_enc_names[EXTDISPLAY_ENC_VAAPI], av_err2str(va),
           extdisplay_enc_names[EXTDISPLAY_ENC_NVENC], av_err2str(nv));
    return nv;
}

/* The state, and who waits for it: the caller at its descriptor, or either at the condition. Locked. */
static void set_state(struct extdisplay_encoder *enc, int state)
{
    enc->state = state;
    if (state == MADE || state == FAILED) (void)eventfd_write(enc->event, 1);
    pthread_cond_broadcast(&enc->change);
}

static void *encoder_thread(void *arg)
{
    struct extdisplay_encoder *enc = arg;
    int r = backend_open(enc);
    pthread_mutex_lock(&enc->lock);
    if (r < 0) snprintf(enc->reason, sizeof enc->reason, "Cannot open %s %s encoder: %s", enc->cfg.software ? "the CPU's" : "a GPU's",
                        enc->cfg.codec == EXTDISPLAY_CODEC_H264 ? "H.264" : "HEVC", av_err2str(r));
    atomic_store(&enc->zero_copy, enc->gpu[IN_DMABUF]);
    set_state(enc, r < 0 ? FAILED : FREE);
    while (r >= 0) {
        while (!enc->closing && enc->state != GIVEN) pthread_cond_wait(&enc->change, &enc->lock);
        if (enc->closing) break;
        const struct extdisplay_picture picture = enc->picture;
        const int force_idr = enc->force_idr;
        pthread_mutex_unlock(&enc->lock);
        r = encode(enc, &picture, force_idr);
        pthread_mutex_lock(&enc->lock);
        enc->out[enc->side].packet.tag = enc->tag;
        atomic_store(&enc->zero_copy, enc->direct);
        set_state(enc, r < 0 ? FAILED : MADE);
    }
    pthread_mutex_unlock(&enc->lock);
    backend_close(enc);
    av_free(enc->read);
    return NULL;
}

void extdisplay_encode_close(struct extdisplay_encoder *enc)
{
    if (!enc) return;
    pthread_mutex_lock(&enc->lock);
    enc->closing = 1;
    pthread_cond_broadcast(&enc->change);
    pthread_mutex_unlock(&enc->lock);
    pthread_join(enc->thread, NULL);
    pthread_cond_destroy(&enc->change);
    pthread_mutex_destroy(&enc->lock);
    base_close(enc->event);
    free(enc->out[0].data);
    free(enc->out[1].data);
    free(enc);
}

static int refuse(char *err, size_t err_size, const char *why)
{
    if (err && err_size) snprintf(err, err_size, "%s", why);
    return -1;
}

int extdisplay_encode_open(struct extdisplay_encode_cfg *cfg, struct extdisplay_encoder **out, char *err, size_t err_size)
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
    }
    if (why) return refuse(err, err_size, why);
    struct extdisplay_encoder *enc = calloc(1, sizeof *enc);
    if (!enc) return refuse(err, err_size, "No memory for the encoder");
    enc->asked = enc->cfg = *cfg;
    pthread_mutex_init(&enc->lock, NULL);
    pthread_cond_init(&enc->change, NULL);
    enc->event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    /* Signals are the caller's threads'. */
    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    int error = enc->event < 0 ? errno : pthread_create(&enc->thread, NULL, encoder_thread, enc);
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    if (error) {
        base_close(enc->event);
        pthread_cond_destroy(&enc->change);
        pthread_mutex_destroy(&enc->lock);
        free(enc);
        return refuse(err, err_size, "Cannot start the encoder's thread");
    }
    pthread_mutex_lock(&enc->lock);
    while (enc->state == OPENING) pthread_cond_wait(&enc->change, &enc->lock);
    const int backend = enc->state == FAILED ? -1 : enc->backend;
    pthread_mutex_unlock(&enc->lock);
    if (backend < 0) {
        refuse(err, err_size, enc->reason);
        extdisplay_encode_close(enc);
        return -1;
    }
    *cfg = enc->cfg;
    *out = enc;
    return backend;
}

int extdisplay_encode_submit(struct extdisplay_encoder *enc, const struct extdisplay_picture *p, int force_idr, uint64_t tag)
{
    if (!enc || !p) return -1;
    const struct wl_dmabuf *d = p->dma;
    if (d ? d->w < 1 || d->h < 1 || d->planes < 0 || d->planes > 4 || (!d->planes && !d->px) ||
            pixel_format(d->format) == AV_PIX_FMT_NONE
          : !p->px || p->w < 1 || p->h < 1 || p->stride_px < p->w || p->stride_px > INT_MAX / 4) return -1;
    pthread_mutex_lock(&enc->lock);
    int r = enc->state == FAILED ? -1 : enc->state == FREE;
    if (r > 0) {
        enc->picture = *p;
        enc->force_idr = force_idr;
        enc->tag = tag;
        set_state(enc, GIVEN);
    }
    pthread_mutex_unlock(&enc->lock);
    return r;
}

int extdisplay_encode_fd(const struct extdisplay_encoder *enc)
{
    return enc ? enc->event : -1;
}

int extdisplay_encode_take(struct extdisplay_encoder *enc, struct extdisplay_packet *packet)
{
    if (!enc || !packet) return -1;
    pthread_mutex_lock(&enc->lock);
    int r = enc->state == FAILED ? -1 : enc->state == MADE;
    if (r > 0) {
        eventfd_t made;
        (void)eventfd_read(enc->event, &made);
        *packet = enc->out[enc->side].packet;
        enc->side ^= 1; /* the next picture goes into the other one */
        set_state(enc, FREE);
    }
    pthread_mutex_unlock(&enc->lock);
    return r;
}

int extdisplay_encode_zero_copy(const struct extdisplay_encoder *enc)
{
    return enc && atomic_load(&enc->zero_copy);
}
