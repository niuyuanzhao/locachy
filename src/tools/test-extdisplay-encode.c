/*
 * The extended display's encoder (progs/extdisplay-encode.c, included here for
 * its OpenGL ES): each picture is given, taken, decoded with the receiver's
 * decoder and looked at. In software everywhere; on every GPU of this machine
 * from dma-bufs, by its own encoder and read back by the CPU, and from memory by
 * its encoder, which has to convert it. Lines with SKIP say what this machine does
 * not have.
 *
 *   test-extdisplay-encode            all of it. EXTDISPLAY_ZERO_COPY=1: a GPU whose
 *                                     encoder does not take its dma-bufs is a failure
 *   test-extdisplay-encode --time W H FPS
 *                                     how long a HEVC picture takes, on each GPU, and
 *                                     what it costs the processor
 */
#include "../progs/extdisplay-encode.c"
#include "extdisplay-decode.h"
#include "test-extdisplay-patches.h"
#include <fcntl.h>
#include <sys/mman.h>
#ifdef CONFIG_GBM
#include <gbm.h>
#endif

enum { WIDTH = 320, HEIGHT = 240, STRIDE = WIDTH + 16, FPS = 30, FRAMES = 5, FORCED = 3 };
static const struct extdisplay_encode_cfg fixture = {
    .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = HEIGHT, .fps = FPS, .software = 1,
};
static const char *const codec_names[] = { [EXTDISPLAY_CODEC_H264] = "H.264", [EXTDISPLAY_CODEC_HEVC] = "HEVC" };

static uint32_t sample(int x, int y, int frame)
{
    static const uint32_t quadrants[] = { 0xb02020, 0x20b020, 0x2020b0, 0xb0b020 };
    int bar = 16 + frame * 62;
    if (x >= bar && x < bar + 24 && y >= 100 && y < 120) return 0xf0f0f0;
    return quadrants[2 * (y >= HEIGHT / 2) + (x >= WIDTH / 2)] +
           (uint32_t)(x * 20 / WIDTH + y * 20 / HEIGHT) * 0x010101u;
}

static int pixels_match(uint32_t actual, uint32_t expected)
{
    /* Quantization and RGB/YUV conversion may change each channel slightly. */
    for (int shift = 0; shift < 24; shift += 8) {
        int delta = (int)((actual >> shift) & 255) - (int)((expected >> shift) & 255);
        if (abs(delta) > 28) return 0;
    }
    return 1;
}

static int picture_matches(const uint32_t *rgb, int frame)
{
    for (int y = HEIGHT / 4; y < HEIGHT; y += HEIGHT / 2)
        for (int x = WIDTH / 4; x < WIDTH; x += WIDTH / 2)
            if (!pixels_match(rgb[y * WIDTH + x], sample(x, y, frame))) return 0;
    /* Check both the current position and the vacated positions: a stale
     * decoded picture can match every quadrant but not the moving bar. */
    for (int i = 0; i < FRAMES; i++) {
        int x = 28 + i * 62, y = 110;
        if (!pixels_match(rgb[y * WIDTH + x], sample(x, y, frame))) return 0;
    }
    return 1;
}

static uint64_t nal_types(const uint8_t *data, size_t len, int hevc)
{
    uint64_t types = 0;
    for (size_t i = 0; i + 4 < len; i++) {
        if (memcmp(data + i, "\0\0\0\1", 4)) continue;
        unsigned type = hevc ? (data[i + 4] >> 1) & 63u : data[i + 4] & 31u;
        types |= UINT64_C(1) << type;
        i += 3;
    }
    return types;
}

/* A packet or a failure waits: within ms. */
static int readable(const struct extdisplay_encoder *enc, int ms)
{
    struct pollfd p = { .fd = extdisplay_encode_fd(enc), .events = POLLIN };
    return poll(&p, 1, ms) == 1 && (p.revents & POLLIN);
}

/* The picture given, and its packet; 0 with why when that is not how it went. */
static int through(struct extdisplay_encoder *enc, const struct extdisplay_picture *picture, int force_idr, uint64_t tag,
                   struct extdisplay_packet *packet, const char **why)
{
    int r = extdisplay_encode_submit(enc, picture, force_idr, tag);
    if (r == 1) r = readable(enc, 20000) ? extdisplay_encode_take(enc, packet) : 0;
    *why = r < 0 ? "the encoder failed" : !r ? "no packet came" : packet->tag != tag ? "the packet has another tag" :
           extdisplay_annex_b(packet->data, packet->len) < 0 ? "the packet has no four-byte start codes" : NULL;
    return !*why;
}

static int round_trip(enum extdisplay_codec codec)
{
    static uint32_t input[HEIGHT * STRIDE], decoded[HEIGHT * WIDTH];
    static uint8_t before[EXTDISPLAY_WIRE_MAX];
    struct extdisplay_encode_cfg cfg = fixture;
    cfg.codec = codec;
    int hevc = codec == EXTDISPLAY_CODEC_HEVC;
    const uint64_t headers = hevc ? UINT64_C(7) << 32 : UINT64_C(3) << 7;
    const uint64_t idr = hevc ? UINT64_C(3) << 19 : UINT64_C(1) << 5;
    const uint64_t irap = hevc ? UINT64_C(63) << 16 : idr;
    const uint64_t inter = hevc ? UINT64_C(0x3ff) : UINT64_C(1) << 1;
    const struct extdisplay_picture picture = { .w = WIDTH, .h = HEIGHT, .px = input, .stride_px = STRIDE };
    struct extdisplay_encoder *enc = NULL;
    struct extdisplay_decoder *dec = NULL;
    struct extdisplay_packet packet = { 0 }, last;
    char err[256];
    const char *why = err;
    int frame = -1, backend = extdisplay_encode_open(&cfg, &enc, err, sizeof err);
    if (backend < 0) goto done;
    why = "expected the software encoder, under that name";
    if (backend != EXTDISPLAY_ENC_SW || strcmp(extdisplay_enc_names[backend], "software") ||
        extdisplay_encode_zero_copy(enc)) goto done;
    why = "a packet waits before a picture was given";
    if (readable(enc, 0) || extdisplay_encode_take(enc, &packet)) goto done;
    dec = extdisplay_decoder_open(codec, WIDTH, HEIGHT);
    if (!dec) {
        snprintf(err, sizeof err, "cannot open the receiver decoder: %s", strerror(errno));
        why = err;
        goto done;
    }
    for (frame = 0; frame < FRAMES; frame++) {
        for (int y = 0; y < HEIGHT; y++)
            for (int x = 0; x < WIDTH; x++) input[y * STRIDE + x] = sample(x, y, frame);
        last = packet;
        if (frame) memcpy(before, last.data, last.len);
        why = "the picture was not taken, or a second one while it was being encoded";
        if (extdisplay_encode_submit(enc, &picture, frame == FORCED, 100u + (unsigned)frame) != 1 ||
            extdisplay_encode_submit(enc, &picture, 0, 7)) goto done;
        why = "no packet came";
        if (!readable(enc, 20000)) goto done;
        why = "the packet taken before did not stay as it was";
        if (frame && memcmp(before, last.data, last.len)) goto done;
        why = "the packet is not this picture's";
        if (extdisplay_encode_submit(enc, &picture, 0, 7) || extdisplay_encode_take(enc, &packet) != 1 ||
            packet.tag != 100u + (unsigned)frame || packet.encode_us <= 0 ||
            packet.key != (frame == 0 || frame == FORCED)) goto done;
        why = "the packet can be taken twice";
        if (readable(enc, 0) || extdisplay_encode_take(enc, &(struct extdisplay_packet){ 0 })) goto done;
        why = "violates the four-byte Annex-B invariant";
        if (extdisplay_annex_b(packet.data, packet.len) < 0) goto done;
        uint64_t types = nal_types(packet.data, packet.len, hevc);
        why = "missing IDR or inline parameter sets";
        if (packet.key && ((types & headers) != headers || !(types & idr))) goto done;
        why = "expected a non-key video slice";
        if (!packet.key && ((types & irap) || !(types & inter))) goto done;
        uint32_t width, height;
        why = "receiver could not decode and render a 320x240 picture";
        if (extdisplay_decoder_step(dec, packet.data, packet.len) != 1 || extdisplay_decoder_size(dec, &width, &height) != 1 ||
            width != WIDTH || height != HEIGHT || extdisplay_decoder_render(dec, decoded) != 0) goto done;
        why = "decoded colors or moving bar do not match";
        if (!picture_matches(decoded, frame)) goto done;
    }
    why = NULL;
done:
    extdisplay_decoder_close(dec);
    extdisplay_encode_close(enc);
    if (why) {
        fprintf(stderr, "FAIL %s round-trip (picture %d): %s\n", codec_names[codec], frame, why);
        return 1;
    }
    printf("PASS %s round-trip (five pictures: one at a time, tags, a packet valid until the next, the forced IDR, "
           "sizes, colors and motion)\n", codec_names[codec]);
    return 0;
}

static int refused(struct extdisplay_encode_cfg cfg, struct extdisplay_encoder **enc, char *err, size_t size)
{
    return extdisplay_encode_open(&cfg, enc, err, size) == -1 && !*enc && err[0];
}

static int input_guards(void)
{
    static const struct extdisplay_encode_cfg invalid[] = {
        { .codec = EXTDISPLAY_CODEC_H264, .width = 0, .height = HEIGHT, .fps = FPS, .software = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = 0, .fps = FPS, .software = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = EXTDISPLAY_DIM_MAX + 2, .height = HEIGHT, .fps = FPS, .software = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = 63, .height = HEIGHT, .fps = FPS, .software = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = 65, .height = HEIGHT, .fps = FPS, .software = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = HEIGHT, .fps = 0, .software = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = HEIGHT, .fps = EXTDISPLAY_FPS_MAX + 1, .software = 1 },
        { .codec = (enum extdisplay_codec)999, .width = WIDTH, .height = HEIGHT, .fps = FPS, .software = 1 },
        /* Above level 5.2: a picture of too many blocks, and too many blocks a second. */
        { .codec = EXTDISPLAY_CODEC_H264, .width = 5120, .height = 2880, .fps = FPS, .software = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = 3840, .height = 2160, .fps = 120, .software = 1 },
    };
    char err[256];
    struct extdisplay_encoder *enc = NULL;
    struct extdisplay_encode_cfg cfg = fixture;
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        if (!refused(invalid[i], &enc, err, sizeof err)) {
            fprintf(stderr, "FAIL invalid input guards: configuration %zu was not rejected with a reason\n", i);
            extdisplay_encode_close(enc);
            return 1;
        }
    }
    if (extdisplay_encode_open(NULL, &enc, err, sizeof err) != -1 || enc || !err[0] ||
        extdisplay_encode_open(&cfg, NULL, err, sizeof err) != -1 || !err[0]) {
        fprintf(stderr, "FAIL invalid input guards: missing configuration or output was accepted\n");
        extdisplay_encode_close(enc);
        return 1;
    }
    if (extdisplay_encode_open(&cfg, &enc, err, sizeof err) < 0) {
        fprintf(stderr, "FAIL invalid input guards: cannot open encoder: %s\n", err);
        return 1;
    }
    static const uint32_t px[HEIGHT * STRIDE + 4];
    const struct extdisplay_picture good = { .w = WIDTH, .h = HEIGHT, .px = px, .stride_px = STRIDE };
    struct extdisplay_picture none = good, narrow = good, wide = good, flat = good;
    none.px = NULL;
    narrow.stride_px = WIDTH - 1;
    wide.stride_px = INT_MAX;
    flat.h = 0;
    const struct wl_dmabuf unknown = { .w = WIDTH, .h = HEIGHT, .px = px, .stride = STRIDE * 4, .format = DRM_FORMAT_RGB565 };
    const struct wl_dmabuf empty = { .w = WIDTH, .h = HEIGHT, .format = DRM_FORMAT_XRGB8888 };
    struct extdisplay_packet packet;
    const char *why = NULL;
    int ok = extdisplay_encode_submit(NULL, &good, 0, 0) == -1 && extdisplay_encode_submit(enc, NULL, 0, 0) == -1 &&
        extdisplay_encode_submit(enc, &none, 0, 0) == -1 && extdisplay_encode_submit(enc, &narrow, 0, 0) == -1 &&
        extdisplay_encode_submit(enc, &wide, 0, 0) == -1 && extdisplay_encode_submit(enc, &flat, 0, 0) == -1 &&
        extdisplay_encode_submit(enc, &(struct extdisplay_picture){ .w = WIDTH, .h = HEIGHT, .dma = &unknown }, 0, 0) == -1 &&
        extdisplay_encode_submit(enc, &(struct extdisplay_picture){ .w = WIDTH, .h = HEIGHT, .dma = &empty }, 0, 0) == -1 &&
        extdisplay_encode_take(NULL, &packet) == -1 && extdisplay_encode_take(enc, NULL) == -1 &&
        extdisplay_encode_fd(NULL) == -1 && !extdisplay_encode_zero_copy(NULL) &&
        through(enc, &good, 0, 1, &packet, &why); /* none of that harmed it */
    extdisplay_encode_close(enc);
    if (!ok) {
        fprintf(stderr, "FAIL invalid input guards: %s\n", why ? why : "a bad argument was accepted");
        return 1;
    }
    puts("PASS invalid input guards");
    return 0;
}

/* Closed with a picture under way and with a packet that nobody took; and a
 * picture that no way leads from: a "dma-buf" on no GPU at all. */
static int endings(void)
{
    static const uint32_t px[HEIGHT * STRIDE + 4];
    const struct extdisplay_picture picture = { .w = WIDTH, .h = HEIGHT, .px = px, .stride_px = STRIDE };
    struct extdisplay_encoder *enc = NULL;
    struct extdisplay_encode_cfg cfg = fixture;
    struct extdisplay_packet packet;
    const char *why = NULL;
    char err[256];
    for (int waits = 0; waits < 2 && !why; waits++) {
        if (extdisplay_encode_open(&cfg, &enc, err, sizeof err) < 0) why = err;
        else if (extdisplay_encode_submit(enc, &picture, 0, 1) != 1 || (waits && !readable(enc, 20000)))
            why = "no picture was under way";
        extdisplay_encode_close(enc);
    }
    extdisplay_encode_close(NULL);
    if (!why) puts("PASS closed with a picture under way, and with its packet waiting");
    int file = memfd_create("not-a-dma-buf", MFD_CLOEXEC);
    const struct wl_dmabuf nowhere = { .w = WIDTH, .h = HEIGHT, .format = DRM_FORMAT_XRGB8888, .planes = 1, .fd = { file },
                                       .pitch = { WIDTH * 4 }, .serial = 1 };
    if (!why && extdisplay_encode_open(&cfg, &enc, err, sizeof err) < 0) why = err;
    if (!why) {
        if (extdisplay_encode_submit(enc, &(struct extdisplay_picture){ .w = WIDTH, .h = HEIGHT, .dma = &nowhere }, 0, 1) != 1 ||
            !readable(enc, 20000)) why = "a failure does not make the descriptor readable";
        else if (extdisplay_encode_take(enc, &packet) != -1 || extdisplay_encode_take(enc, &packet) != -1 ||
                 extdisplay_encode_submit(enc, &picture, 0, 2) != -1 || !readable(enc, 0)) why = "a failure does not last";
        extdisplay_encode_close(enc);
    }
    base_close(file);
    if (why) {
        fprintf(stderr, "FAIL endings: %s\n", why);
        return 1;
    }
    puts("PASS a picture that cannot be read: the encoder says so, until it is closed");
    return 0;
}

/* A picture that a program draws on: left, with an empty packet, while it does, and in the stream
 * once it is whole. The keyframe is the first that is. */
static int drawn_on(void)
{
    static const uint32_t px[HEIGHT * STRIDE + 4];
    static struct view_screen_header screen;
    const struct extdisplay_picture picture = { .w = WIDTH, .h = HEIGHT, .px = px, .stride_px = STRIDE, .screen = &screen };
    struct extdisplay_encoder *enc = NULL;
    struct extdisplay_encode_cfg cfg = fixture;
    struct extdisplay_packet packet;
    const char *why = NULL;
    char err[256];
    if (extdisplay_encode_open(&cfg, &enc, err, sizeof err) < 0) why = err;
    for (int n = 0; n < 4 && !why; n++) {
        const int drawing = n % 2 == 0;
        if (drawing) view_screen_begin(&screen);
        else view_screen_end(&screen);
        if (extdisplay_encode_submit(enc, &picture, 0, (uint64_t)n) != 1 || !readable(enc, 20000) ||
            extdisplay_encode_take(enc, &packet) != 1 || packet.tag != (uint64_t)n) why = "no packet of the picture came";
        else if (drawing != !packet.len) why = drawing ? "a picture that was being drawn is in the stream" : "a whole picture is not in the stream";
        else if (!drawing && packet.key != (n == 1)) why = "the first whole picture, and it alone, is no keyframe";
    }
    extdisplay_encode_close(enc);
    if (why) fprintf(stderr, "FAIL a picture that is drawn on: %s\n", why);
    else puts("PASS a picture that is drawn on is left, and the next whole one begins the stream");
    return why != NULL;
}

/* An encoder and the receiver's decoder, for pictures that must show the patches
 * as they are now. dec NULL: they are only timed (us). */
struct run {
    struct extdisplay_encoder *enc;
    struct extdisplay_decoder *dec;
    struct extdisplay_encode_cfg cfg;
    struct patches patches;
    uint32_t *decoded;
    int64_t *us;
};

static int run_open(struct run *run, const struct extdisplay_encode_cfg *cfg, int decode, char *err, size_t size)
{
    *run = (struct run){ .cfg = *cfg };
    av_log_set_level(AV_LOG_WARNING); /* why something is not used */
    int backend = extdisplay_encode_open(&run->cfg, &run->enc, err, size);
    if (backend < 0 || !decode) return backend;
    run->dec = extdisplay_decoder_open(run->cfg.codec, run->cfg.width, run->cfg.height);
    av_log_set_level(AV_LOG_WARNING); /* the decoder turned it off */
    run->decoded = malloc((size_t)run->cfg.width * run->cfg.height * 4);
    if (run->dec && run->decoded) return backend;
    snprintf(err, size, "no decoder");
    return -1;
}

static void run_close(struct run *run)
{
    extdisplay_encode_close(run->enc);
    extdisplay_decoder_close(run->dec);
    free(run->decoded);
}

static const char *run_picture(struct run *run, const struct extdisplay_picture *picture, int n, const char *what)
{
    struct extdisplay_packet packet;
    const char *why;
    if (!through(run->enc, picture, 0, (uint64_t)n, &packet, &why)) return why;
    if (run->us) run->us[n] = packet.encode_us;
    if (!run->dec) return NULL;
    if (extdisplay_decoder_step(run->dec, packet.data, packet.len) != 1 || extdisplay_decoder_render(run->dec, run->decoded) != 0)
        return "the receiver does not decode it";
    return patches_wrong(&run->patches, run->decoded, (int)run->cfg.width, (int)run->cfg.height, what) ?
           "a patch has another colour" : NULL;
}

/* The wl_shm pictures of a capture as they are, in every format it reads, also
 * twice the stream's size, each ending 16 bytes before memory that is not there. */
static int memory_formats(void)
{
    static const struct { uint32_t format; int bytes, red; const char *name; } formats[] = {
        { DRM_FORMAT_XRGB8888, 4, 2, "XRGB8888" }, { DRM_FORMAT_XBGR8888, 4, 0, "XBGR8888" },
        { DRM_FORMAT_RGB888, 3, 2, "RGB888" }, { DRM_FORMAT_BGR888, 3, 0, "BGR888" },
    };
    int failed = 0;
    for (size_t i = 0; i < 2 * sizeof formats / sizeof formats[0]; i++) {
        const int large = i % 2, w = WIDTH << large, h = HEIGHT << large, bytes = formats[i / 2].bytes, red = formats[i / 2].red;
        const size_t page = (size_t)sysconf(_SC_PAGESIZE), size = (size_t)w * (size_t)h * (size_t)bytes;
        const size_t pages = (size + 16 + page - 1) / page * page;
        uint8_t *area = mmap(NULL, pages + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint32_t *px = malloc((size_t)w * (size_t)h * 4);
        struct run run;
        char err[256], what[64];
        snprintf(what, sizeof what, "%s in memory, %dx%d", formats[i / 2].name, w, h);
        const char *why = area == MAP_FAILED || !px || mprotect(area + pages, page, PROT_NONE) < 0 ? "no memory" : NULL;
        if (!why && run_open(&run, &fixture, 1, err, sizeof err) < 0) why = err;
        else if (!why) {
            uint8_t *to = area + pages - 16 - size;
            const struct wl_dmabuf d = { .w = w, .h = h, .format = formats[i / 2].format, .px = to, .stride = w * bytes };
            for (int n = 0; n < 3 && !why; n++) {
                run.patches.turn[n]++;
                patches_paint(&run.patches, px, w, h, w);
                for (size_t k = 0; k < (size_t)w * (size_t)h; k++) {
                    to[k * (size_t)bytes + (size_t)red] = (uint8_t)(px[k] >> 16);
                    to[k * (size_t)bytes + 1] = (uint8_t)(px[k] >> 8);
                    to[k * (size_t)bytes + (size_t)(2 - red)] = (uint8_t)px[k];
                }
                why = run_picture(&run, &(struct extdisplay_picture){ .w = w, .h = h, .dma = &d }, n, what);
            }
            run_close(&run);
        }
        if (why) fprintf(stderr, "FAIL %s: %s\n", what, why);
        else printf("PASS %s: every patch has its colour\n", what);
        failed |= why != NULL;
        if (area != MAP_FAILED) munmap(area, pages + page);
        free(px);
    }
    return failed;
}

/* A GPU of this machine, and dma-bufs on it that this program draws, in one of the
 * arrangements that its EGL draws in, as a compositor's session offers them. */
enum { DMA_BUFFERS = 2 };
struct gpu {
    char node[32];
    dev_t device;
    struct gl gl;
    uint64_t modifiers[128];
    int nmodifiers;
    struct wl_dmabuf buffers[DMA_BUFFERS];
    int taken; /* its encoder says that it reads them */
};

static const char *gpu_arrangements(struct gpu *gpu)
{
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    EGLuint64KHR modifiers[128];
    EGLBoolean external[128];
    EGLint n = 0;
    if (!query || !query(gpu->gl.display, DRM_FORMAT_XRGB8888, 128, modifiers, external, &n)) return "EGL names no modifiers";
    for (EGLint i = 0; i < n; i++) if (!external[i]) gpu->modifiers[gpu->nmodifiers++] = modifiers[i];
    return gpu->nmodifiers ? NULL : "its EGL draws in no arrangement";
}

static const char *gpu_buffer(struct gpu *gpu, int fd, int w, int h, uint64_t modifier, struct wl_dmabuf *d)
{
#ifdef CONFIG_GBM
    static uint32_t serial;
    struct gbm_device *gbm = gbm_create_device(fd);
    if (!gbm) return "it has no GBM";
    struct gbm_bo *bo = gbm_bo_create_with_modifiers2(gbm, (uint32_t)w, (uint32_t)h, DRM_FORMAT_XRGB8888, &modifier, 1,
                                                      GBM_BO_USE_RENDERING);
    if (bo) {
        *d = (struct wl_dmabuf){ .w = w, .h = h, .format = DRM_FORMAT_XRGB8888, .planes = gbm_bo_get_plane_count(bo),
                                 .modifier = gbm_bo_get_modifier(bo), .serial = ++serial };
        for (int i = 0; i < d->planes && i < 4; i++) {
            d->fd[i] = gbm_bo_get_fd_for_plane(bo, i);
            d->offset[i] = gbm_bo_get_offset(bo, i);
            d->pitch[i] = gbm_bo_get_stride_for_plane(bo, i);
        }
        gbm_bo_destroy(bo);
    }
    gbm_device_destroy(gbm);
    if (!bo) return "its GBM makes no buffer";
    return gl_import(&gpu->gl, d) ? NULL : "its EGL does not draw into its buffers";
#else
    (void)gpu; (void)fd; (void)w; (void)h; (void)modifier; (void)d;
    return "this is a build without libgbm";
#endif
}

static void gpu_buffers_close(struct gpu *gpu)
{
    for (int i = 0; i < DMA_BUFFERS; i++) {
        for (int k = 0; k < gpu->buffers[i].planes; k++) base_close(gpu->buffers[i].fd[k]);
        gpu->buffers[i].planes = 0;
    }
}

static const char *gpu_buffers(struct gpu *gpu, int w, int h, uint64_t modifier)
{
    const char *why = NULL;
    int fd = open(gpu->node, O_RDWR | O_CLOEXEC);
    if (fd < 0) return "it cannot be opened";
    for (int i = 0; i < DMA_BUFFERS && !why; i++) why = gpu_buffer(gpu, fd, w, h, modifier, &gpu->buffers[i]);
    base_close(fd);
    gpu->taken = !why && extdisplay_encode_takes(gpu->device, &gpu->buffers[0]);
    return why;
}

static void gpu_paint(struct gpu *gpu, const struct wl_dmabuf *d, const struct patches *patches)
{
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl_import(&gpu->gl, d));
    glEnable(GL_SCISSOR_TEST);
    for (int i = 0; i < PATCHES; i++) {
        const struct patch_box b = patch_box(i, d->w, d->h);
        const uint32_t c = patch_colour(patches, i);
        glScissor(b.x, b.y, b.w, b.h);
        glClearColor((GLfloat)(c >> 16 & 255) / 255, (GLfloat)(c >> 8 & 255) / 255, (GLfloat)(c & 255) / 255, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glDisable(GL_SCISSOR_TEST);
    glFinish();
}

/* Six pictures in two buffers, each changed after it was read: an import that is
 * kept must show what is in the buffer now. */
static int gpu_case(struct gpu *gpu, enum extdisplay_codec codec, int software, int w, int h)
{
    struct extdisplay_encode_cfg cfg = fixture;
    cfg.codec = codec;
    cfg.device = gpu->device;
    cfg.software = software;
    struct run run;
    char err[256], what[128];
    snprintf(what, sizeof what, "%s, %s of a %dx%d dma-buf arranged as 0x%llx", gpu->node, codec_names[codec], w, h,
             (unsigned long long)gpu->buffers[0].modifier);
    const char *why = NULL;
    int backend = run_open(&run, &cfg, 1, err, sizeof err), direct = 0;
    const char *must = getenv("EXTDISPLAY_ZERO_COPY");
    if (backend < 0 && !software && !(must && *must == '1')) {
        printf("SKIP %s: %s\n", what, err);
        run_close(&run);
        return 0;
    }
    if (backend < 0) why = err;
    for (int n = 0; n < 6 && !why; n++) {
        const struct wl_dmabuf *d = &gpu->buffers[n % DMA_BUFFERS];
        run.patches.turn[n]++;
        gpu_paint(gpu, d, &run.patches);
        why = run_picture(&run, &(struct extdisplay_picture){ .w = w, .h = h, .dma = d }, n, what);
        direct += extdisplay_encode_zero_copy(run.enc);
    }
    run_close(&run);
    if (!why && !software && must && *must == '1' && gpu->taken && direct != 6) why = "the CPU touched pictures";
    if (!why && !gpu->taken && direct) why = "its encoder read what it says it does not take";
    if (why) fprintf(stderr, "FAIL %s: %s\n", what, why);
    else printf("PASS %s by %s: every patch has its colour; %s\n", what, extdisplay_enc_names[backend],
                direct == 6 ? "the CPU touched no picture" : "the CPU read the pictures back");
    return why != NULL;
}

/* Pictures in memory by a GPU's encoder: it converts them, with the software encoder's colours, and one larger
 * than it encodes becomes as large as it does, not the CPU's work. The memory: a program's own, a screen's that is
 * shared (view-screen.h), or one that the GPU may not map. */
enum memory_kind { MEMORY_OWN, MEMORY_SHARED, MEMORY_READ_ONLY };
static int gpu_memory(struct gpu *gpu, enum extdisplay_codec codec, int w, int h, enum memory_kind kind)
{
    static const char *const kinds[] = { "its own memory", "shared memory", "read-only memory" };
    struct extdisplay_encode_cfg cfg = { .codec = codec, .width = (uint32_t)w, .height = (uint32_t)h, .fps = FPS, .device = gpu->device };
    struct run run;
    char err[256], what[128];
    snprintf(what, sizeof what, "%s, %s of %dx%d in %s", gpu->node, codec_names[codec], w, h, kinds[kind]);
    const char *why = NULL, *must = getenv("EXTDISPLAY_ZERO_COPY");
    const int backend = run_open(&run, &cfg, 1, err, sizeof err);
    if (backend < 0 && !(must && *must == '1')) {
        printf("SKIP %s: %s\n", what, err);
        run_close(&run);
        return 0;
    }
    const size_t page = (size_t)sysconf(_SC_PAGESIZE), size = ((size_t)w * (size_t)h * 4 + 16 + page - 1) / page * page;
    const int file = memfd_create("picture", MFD_CLOEXEC);
    uint32_t most_w = 0, most_h = 0, *to = file < 0 || ftruncate(file, (off_t)size) < 0 ? MAP_FAILED :
        mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    uint32_t *px = to == MAP_FAILED ? NULL : kind == MEMORY_OWN ? malloc(size) : kind == MEMORY_SHARED ? to :
        mmap(NULL, size, PROT_READ, MAP_SHARED, file, 0);
    if (backend < 0) why = err;
    else if (!px || px == MAP_FAILED) why = "no memory";
    else {
        extdisplay_encode_most(&run.cfg, &most_w, &most_h);
        const double skew = (double)run.cfg.width / w - (double)run.cfg.height / h;
        const int fits = (uint32_t)w <= most_w && (uint32_t)h <= most_h;
        if (backend == EXTDISPLAY_ENC_SW) why = "the CPU encodes";
        else if (!run.cfg.max_width || !run.cfg.max_height) why = "the GPU's limits are not known";
        else if (fits ? run.cfg.width != (uint32_t)w || run.cfg.height != (uint32_t)h :
                 run.cfg.width > run.cfg.max_width || run.cfg.height > run.cfg.max_height || skew > 0.002 || skew < -0.002)
            why = "it is not made to the size that there is room for";
    }
    int file2 = -1;
    for (int n = 0; n < 3 && !why; n++) {
        run.patches.turn[n]++;
        /* The last from other memory at the same place, as after a new screen of the same size. */
        if (n == 2 && kind == MEMORY_SHARED && ((file2 = memfd_create("picture", MFD_CLOEXEC)) < 0 || ftruncate(file2, (off_t)size) < 0 ||
                                                mmap(to, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, file2, 0) != to)) why = "no memory";
        if (why) break;
        patches_paint(&run.patches, kind == MEMORY_OWN ? px : to, w, h, w);
        why = run_picture(&run, &(struct extdisplay_picture){ .w = w, .h = h, .px = px, .stride_px = w }, n, what);
        if (!why && !run.enc->gpu[IN_MEMORY]) why = "the CPU converts";
        /* Not from malloc's memory, which begins anywhere; NVENC gets a copy. */
        if (!why && kind == MEMORY_SHARED && backend == EXTDISPLAY_ENC_VAAPI && !extdisplay_encode_zero_copy(run.enc))
            why = "the GPU does not read the memory itself";
    }
    if (why) fprintf(stderr, "FAIL %s: %s\n", what, why);
    else printf("PASS %s by %s: %ux%u (it takes %ux%u at most), converted by the GPU, every patch has its colour\n", what,
                extdisplay_enc_names[backend], run.cfg.width, run.cfg.height, run.cfg.max_width, run.cfg.max_height);
    run_close(&run);
    if (px && px != MAP_FAILED && px != to) {
        if (kind == MEMORY_OWN) free(px);
        else munmap(px, size);
    }
    if (to != MAP_FAILED) munmap(to, size);
    base_close(file);
    base_close(file2);
    return why != NULL;
}

static double processor_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static int by_time(const void *a, const void *b)
{
    const int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int gpu_time(struct gpu *gpu, const struct extdisplay_encode_cfg *asked)
{
    enum { PICTURES = 120 };
    struct extdisplay_encode_cfg cfg = *asked;
    const int w = (int)cfg.width, h = (int)cfg.height;
    int64_t us[PICTURES] = { 0 };
    uint32_t *px = malloc((size_t)w * (size_t)h * 4 + 16);
    int failed = !px;
    cfg.device = gpu->device;
    for (int memory = 0; memory < 2 && px; memory++) {
        struct run run;
        char err[256];
        const char *why = NULL;
        int backend = run_open(&run, &cfg, 0, err, sizeof err);
        if (backend < 0) why = err;
        run.us = us;
        double spent = 0;
        for (int n = 0; n < PICTURES && !why; n++) {
            const struct wl_dmabuf *d = &gpu->buffers[n % DMA_BUFFERS];
            run.patches.turn[n % PATCHES]++;
            if (memory) patches_paint(&run.patches, px, w, h, w);
            else gpu_paint(gpu, d, &run.patches);
            spent -= processor_ms();
            why = run_picture(&run, &(struct extdisplay_picture){ .w = w, .h = h, .px = memory ? px : NULL, .stride_px = w,
                                                                 .dma = memory ? NULL : d }, n, gpu->node);
            spent += processor_ms();
        }
        const int direct = extdisplay_encode_zero_copy(run.enc);
        run_close(&run);
        qsort(us, PICTURES, sizeof us[0], by_time);
        if (why) fprintf(stderr, "FAIL %s: %s\n", gpu->node, why);
        else printf("TIME %s, %dx%d at %u a second, from %s, by %s%s: median %.1f ms, 95 of 100 within %.1f ms, worst %.1f ms; "
                    "%.1f ms of the processor's a picture\n",
                    gpu->node, w, h, cfg.fps, memory ? "memory" : "a dma-buf", extdisplay_enc_names[backend],
                    memory ? "" : direct ? " without the CPU" : " through the CPU", (double)us[PICTURES / 2] / 1000,
                    (double)us[PICTURES * 95 / 100] / 1000, (double)us[PICTURES - 1] / 1000, spent / PICTURES);
        failed |= why != NULL;
    }
    free(px);
    return failed;
}

static int gpus(const struct extdisplay_encode_cfg *timed)
{
    int failed = 0, found = 0;
    for (int i = 128; i <= 135; i++) {
        struct gpu gpu = { 0 };
        struct stat st;
        snprintf(gpu.node, sizeof gpu.node, "/dev/dri/renderD%d", i);
        if (stat(gpu.node, &st) < 0) continue;
        found = 1;
        gpu.device = st.st_rdev;
        char name[PATH_MAX];
        if (wl_dmabuf_node(gpu.device, name, sizeof name) < 0 || strcmp(name, gpu.node)) {
            fprintf(stderr, "FAIL %s: its device number does not lead back to it\n", gpu.node);
            failed = 1;
        }
        const char *why = gl_open(&gpu.gl, gpu.device);
        if (!why) why = gpu_arrangements(&gpu);
        int made = 0;
        for (int at = 0; at < gpu.nmodifiers * 2 && !(timed && made); at++) {
            const int large = at & 1;
            const int w = timed ? (int)timed->width : WIDTH << large, h = timed ? (int)timed->height : HEIGHT << large;
            const char *none = gpu_buffers(&gpu, w, h, gpu.modifiers[at / 2]);
            if (none) why = none;
            else if (timed && gpu.taken) failed |= gpu_time(&gpu, timed);
            else if (!timed) {
                failed |= gpu_case(&gpu, EXTDISPLAY_CODEC_H264, 0, w, h);
                failed |= gpu_case(&gpu, EXTDISPLAY_CODEC_HEVC, 0, w, h);
                failed |= gpu_case(&gpu, EXTDISPLAY_CODEC_H264, 1, w, h);
            }
            made += !none && (!timed || gpu.taken);
            gpu_buffers_close(&gpu);
        }
        if (!timed) {
            failed |= gpu_memory(&gpu, EXTDISPLAY_CODEC_H264, WIDTH, HEIGHT, MEMORY_OWN);
            failed |= gpu_memory(&gpu, EXTDISPLAY_CODEC_H264, 1284, 722, MEMORY_SHARED);
            failed |= gpu_memory(&gpu, EXTDISPLAY_CODEC_HEVC, 1000, 700, MEMORY_SHARED);
            failed |= gpu_memory(&gpu, EXTDISPLAY_CODEC_HEVC, 1282, 720, MEMORY_READ_ONLY);
            failed |= gpu_memory(&gpu, EXTDISPLAY_CODEC_HEVC, 6016, 3268, MEMORY_SHARED);
        }
        if (!made) printf("SKIP %s: no dma-buf to encode: %s\n", gpu.node, why ? why : "its encoder takes none");
        if (gpu.gl.context) {
            eglMakeCurrent(gpu.gl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(gpu.gl.display, gpu.gl.context);
        }
    }
    if (!found) puts("SKIP the GPUs' encoders: this machine has no render node");
    return failed;
}

/* What is asked for, what a codec can carry of it, and its bit rate. */
static int limits(void)
{
    static const struct { enum extdisplay_codec codec; uint32_t ask[3], fit[3], kbps; } cases[] = {
        { EXTDISPLAY_CODEC_H264, { 1920, 1080, 60 }, { 1920, 1080, 60 }, 35000 },
        { EXTDISPLAY_CODEC_HEVC, { 1920, 1080, 60 }, { 1920, 1080, 60 }, 26250 },
        { EXTDISPLAY_CODEC_HEVC, { 1920, 1080, 240 }, { 1920, 1080, 240 }, 52500 }, /* four times the rate, twice the bits */
        { EXTDISPLAY_CODEC_H264, { 3840, 2160, 60 }, { 3840, 2160, 60 }, 140000 },
        { EXTDISPLAY_CODEC_H264, { 3840, 2160, 120 }, { 3840, 2160, 64 }, 0 }, /* 2073600 blocks a second */
        { EXTDISPLAY_CODEC_H264, { 4096, 2304, 60 }, { 4096, 2304, 56 }, 0 },  /* 36864 blocks, the whole of level 5.2 */
        { EXTDISPLAY_CODEC_HEVC, { 5120, 2880, 120 }, { 5120, 2880, 120 }, 200000 },
        { EXTDISPLAY_CODEC_HEVC, { 8192, 4320, 240 }, { 8192, 4320, 120 }, 200000 },
        { EXTDISPLAY_CODEC_HEVC, { 641, 481, 1000 }, { 640, 480, EXTDISPLAY_FPS_MAX }, 0 },
        { EXTDISPLAY_CODEC_HEVC, { 1, 1, 1 }, { EXTDISPLAY_DIM_MIN, EXTDISPLAY_DIM_MIN, 1 }, 4000 },
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct extdisplay_encode_cfg cfg = { .codec = cases[i].codec, .width = cases[i].ask[0], .height = cases[i].ask[1],
                                             .fps = cases[i].ask[2] };
        extdisplay_encode_fit(&cfg);
        uint32_t kbps = extdisplay_encode_kbps(&cfg);
        if (cfg.width == cases[i].fit[0] && cfg.height == cases[i].fit[1] && cfg.fps == cases[i].fit[2] &&
            (!cases[i].kbps || kbps == cases[i].kbps)) continue;
        fprintf(stderr, "FAIL codec limits: case %zu became %ux%u at %u, %u kb/s\n", i, cfg.width, cfg.height, cfg.fps, kbps);
        failed = 1;
    }
    /* A GPU's own limits, as a viewer applies them that was told; and the largest window for each. */
    static const struct { enum extdisplay_codec codec; uint32_t max[2], ask[2], fit[2], most[2]; } hardware[] = {
        { EXTDISPLAY_CODEC_HEVC, { 4096, 4096 }, { 6016, 3268 }, { 4096, 2224 }, { 4096, 4096 } },
        { EXTDISPLAY_CODEC_HEVC, { 4096, 4096 }, { 2560, 1600 }, { 2560, 1600 }, { 4096, 4096 } },
        { EXTDISPLAY_CODEC_HEVC, { 4096, 2304 }, { 2160, 3840 }, { 1296, 2304 }, { 4096, 2304 } },
        { EXTDISPLAY_CODEC_H264, { 4096, 4096 }, { 2304, 4096 }, { 2304, 4096 }, { 4096, 2304 } },
        { EXTDISPLAY_CODEC_H264, { 1920, 1088 }, { 2560, 1440 }, { 1920, 1080 }, { 1920, 1088 } },
        { EXTDISPLAY_CODEC_HEVC, { INT_MAX, INT_MAX }, { 7680, 4320 }, { 7680, 4320 }, { 8192, 4352 } },
        { EXTDISPLAY_CODEC_HEVC, { 0, 0 }, { 7680, 4320 }, { 7680, 4320 }, { 8192, 4352 } },
        { EXTDISPLAY_CODEC_H264, { 0, 0 }, { 1920, 1080 }, { 1920, 1080 }, { 4096, 2304 } },
    };
    for (size_t i = 0; i < sizeof hardware / sizeof hardware[0]; i++) {
        struct extdisplay_encode_cfg cfg = { .codec = hardware[i].codec, .width = hardware[i].ask[0], .height = hardware[i].ask[1],
                                             .fps = 30, .max_width = hardware[i].max[0], .max_height = hardware[i].max[1] }, whole = cfg;
        uint32_t w, h;
        extdisplay_encode_fit(&cfg);
        extdisplay_encode_most(&cfg, &w, &h);
        whole.width = w;
        whole.height = h;
        extdisplay_encode_fit(&whole);
        if (cfg.width == hardware[i].fit[0] && cfg.height == hardware[i].fit[1] && w == hardware[i].most[0] && h == hardware[i].most[1] &&
            whole.width == w && whole.height == h) continue;
        fprintf(stderr, "FAIL codec limits: a GPU of %ux%u makes %ux%u of %ux%u, and takes %ux%u at most\n", hardware[i].max[0],
                hardware[i].max[1], cfg.width, cfg.height, hardware[i].ask[0], hardware[i].ask[1], w, h);
        failed = 1;
    }
    /* What does not fit is made smaller in its own proportions, and by no more than it has to. */
    static const uint32_t large[][2] = { { 5120, 2880 }, { 8192, 8192 }, { 3000, 8192 }, { UINT32_MAX, UINT32_MAX } };
    for (size_t i = 0; i < sizeof large / sizeof large[0]; i++) {
        struct extdisplay_encode_cfg cfg = { .codec = EXTDISPLAY_CODEC_H264, .width = large[i][0], .height = large[i][1], .fps = 60 };
        double w = large[i][0] > EXTDISPLAY_DIM_MAX ? EXTDISPLAY_DIM_MAX : large[i][0];
        double h = large[i][1] > EXTDISPLAY_DIM_MAX ? EXTDISPLAY_DIM_MAX : large[i][1];
        extdisplay_encode_fit(&cfg);
        uint32_t blocks = (cfg.width + 15) / 16 * ((cfg.height + 15) / 16);
        double skew = cfg.width / w - cfg.height / h;
        if (blocks <= 36864 && blocks >= 36864 * 97 / 100 && skew < 0.002 && skew > -0.002 &&
            !(cfg.width & 1) && !(cfg.height & 1)) continue;
        fprintf(stderr, "FAIL codec limits: %ux%u became %ux%u\n", large[i][0], large[i][1], cfg.width, cfg.height);
        failed = 1;
    }
    if (!failed) puts("PASS codec limits: size, then rate, by each codec's level and the GPU's sides; the bit rate by size, rate and codec");
    return failed;
}

int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "--time")) {
        struct extdisplay_encode_cfg cfg = { .codec = EXTDISPLAY_CODEC_HEVC, .width = (uint32_t)atoi(argv[2]),
                                             .height = (uint32_t)atoi(argv[3]), .fps = (uint32_t)atoi(argv[4]) };
        extdisplay_encode_fit(&cfg);
        return gpus(&cfg) ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    int failed = round_trip(EXTDISPLAY_CODEC_H264);
    failed |= round_trip(EXTDISPLAY_CODEC_HEVC);
    failed |= input_guards();
    failed |= endings();
    failed |= drawn_on();
    failed |= memory_formats();
    failed |= limits();
    failed |= gpus(NULL);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
