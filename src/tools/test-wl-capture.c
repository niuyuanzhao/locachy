/*
 * The captures of base/wl-capture.c.
 *
 *   test-wl-capture         the wl_shm formats, without a compositor
 *   test-wl-capture NAME    on the compositor of WAYLAND_DISPLAY (test-wl-capture.sh):
 *                           a full-screen window of patches, of which one changes
 *                           at a time, captured as the overview does (copied out),
 *                           into the capture's own memory, and into dma-bufs. The
 *                           last two go through the extended display's encoder and
 *                           the receiver's decoder: a patch that is late or stale
 *                           there is one in the stream. EXTDISPLAY_ZERO_COPY=1:
 *                           dma-bufs that the CPU has to read are a failure.
 */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysmacros.h>
#include <wayland-client.h>
#include <libavutil/log.h>

#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "base.h"
#include "extdisplay-decode.h"
#include "extdisplay-encode.h"
#include "file-io.h"
#include "test-extdisplay-patches.h"
#include "wl-capture.h"
#include "wl-client.h"

/* Every format gives what XRGB8888 does, under every turn of the screen. */
static int formats(void)
{
    enum { W = 7, H = 5, STRIDE = 9 };
    static const struct { uint32_t format; int bytes, red; } list[] = {
        { WL_SHM_FORMAT_ARGB8888, 4, 2 }, { WL_SHM_FORMAT_XBGR8888, 4, 0 }, { WL_SHM_FORMAT_ABGR8888, 4, 0 },
        { WL_SHM_FORMAT_RGB888, 3, 2 }, { WL_SHM_FORMAT_BGR888, 3, 0 },
    };
    uint32_t xrgb[H * STRIDE];
    uint8_t other[H * STRIDE * 4];
    struct wl_image should = { 0 }, is = { 0 };
    int failed = 0, resized;
    for (int i = 0; i < H * STRIDE; i++) xrgb[i] = (uint32_t)i * 0x9e3779b9u;
    for (size_t f = 0; f < sizeof list / sizeof list[0]; f++) {
        for (int i = 0; i < H * STRIDE; i++) {
            uint8_t *p = other + i * list[f].bytes;
            p[list[f].red] = (uint8_t)(xrgb[i] >> 16);
            p[1] = (uint8_t)(xrgb[i] >> 8);
            p[2 - list[f].red] = (uint8_t)xrgb[i];
            if (list[f].bytes == 4) p[3] = (uint8_t)i;
        }
        for (uint32_t turn = 0; turn < 4; turn++) {
            if (wl_image_from_shm(xrgb, W, H, STRIDE, WL_SHM_FORMAT_XRGB8888, turn, &should, &resized) == 0 &&
                wl_image_from_shm(other, W, H, STRIDE, list[f].format, turn, &is, &resized) == 0 &&
                is.w == should.w && is.h == should.h && !memcmp(is.px, should.px, (size_t)is.w * (size_t)is.h * 4)) continue;
            fprintf(stderr, "FAIL capture formats: %08x turned %u is not what XRGB8888 is\n", list[f].format, turn);
            failed = 1;
        }
    }
    if (wl_shm_format_bytes(WL_SHM_FORMAT_BGR888) != 3 || wl_shm_format_bytes(WL_SHM_FORMAT_XRGB8888) != 4 ||
        wl_image_from_shm(xrgb, W, H, STRIDE, WL_SHM_FORMAT_RGB565, 0, &is, &resized) != -1 || is.px) {
        fprintf(stderr, "FAIL capture formats: one that is not read here was\n");
        failed = 1;
    }
    wl_image_free(&should);
    wl_image_free(&is);
    if (!failed) puts("PASS capture formats: XRGB, ARGB, XBGR, ABGR8888, RGB888 and BGR888, each turned four ways, give the same picture");
    return failed;
}

static struct {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_output *output;
    struct xdg_wm_base *shell;
    struct ext_output_image_capture_source_manager_v1 *sources;
    struct ext_image_copy_capture_manager_v1 *copier;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct wl_surface *surface;
    int w, h, configured, shown;
    struct wl_buffer *buffers[2];
    uint32_t *px[2];
    struct patches patches;
    struct wl_capture capture;
    struct wl_image image;
    int pictures; /* ready was called so often */
    double changed; /* when the window last did */
} app;

static void ping(void *data, struct xdg_wm_base *shell, uint32_t serial) { (void)data; xdg_wm_base_pong(shell, serial); }
static void configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(surface, serial);
    app.configured = 1;
}
static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
    (void)data; (void)t; (void)w; (void)h; (void)states;
}
static void toplevel_close(void *data, struct xdg_toplevel *t) { (void)data; (void)t; }
static void toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h)
{
    (void)data; (void)t; (void)w; (void)h;
}
static void toplevel_capabilities(void *data, struct xdg_toplevel *t, struct wl_array *a) { (void)data; (void)t; (void)a; }
static void geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t subpixel,
                     const char *make, const char *model, int32_t turn)
{
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model; (void)turn;
}
static void mode(void *data, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh)
{
    (void)data; (void)o; (void)refresh;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    app.w = w;
    app.h = h;
}
static void done(void *data, struct wl_output *o) { (void)data; (void)o; }
static void scale(void *data, struct wl_output *o, int32_t factor) { (void)data; (void)o; (void)factor; }
static const struct wl_output_listener output_listener = { .geometry = geometry, .mode = mode, .done = done, .scale = scale };
static const struct xdg_wm_base_listener shell_listener = { .ping = ping };
static const struct xdg_surface_listener surface_listener = { .configure = configure };
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close, .configure_bounds = toplevel_bounds,
    .wm_capabilities = toplevel_capabilities,
};

static void global(void *data, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version)
{
    const struct { const struct wl_interface *type; void *slot; uint32_t max; const void *listener; } list[] = {
        { &wl_compositor_interface, &app.compositor, 4, NULL }, { &wl_shm_interface, &app.shm, 1, NULL },
        { &wl_output_interface, &app.output, 2, &output_listener }, { &xdg_wm_base_interface, &app.shell, 1, &shell_listener },
        { &ext_output_image_capture_source_manager_v1_interface, &app.sources, 1, NULL },
        { &ext_image_copy_capture_manager_v1_interface, &app.copier, 1, NULL },
        { &zwp_linux_dmabuf_v1_interface, &app.dmabuf, 4, NULL },
    };
    (void)data;
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++)
        if (wl_bind_once(r, id, iface, version, list[i].type, list[i].max, list[i].slot, list[i].listener, NULL)) return;
}
static void global_remove(void *data, struct wl_registry *r, uint32_t id) { (void)data; (void)r; (void)id; }
static const struct wl_registry_listener registry_listener = { global, global_remove };

/* Events until *until is at least want: 0 after ms without it. */
static int await(const int *until, int want, int ms)
{
    const double end = base_monotonic() + ms / 1000.0;
    while (*until < want) {
        struct pollfd p = { .fd = wl_display_get_fd(app.display), .events = POLLIN };
        const int left = (int)((end - base_monotonic()) * 1000);
        if (wl_display_dispatch_pending(app.display) < 0) return 0;
        if (*until >= want) break;
        if (wl_display_flush(app.display) < 0 || left <= 0) return 0;
        if (poll(&p, 1, left) > 0 && wl_display_dispatch(app.display) < 0) return 0;
    }
    return 1;
}

/* One patch takes its next colour, and only its place is damaged. */
static void change(void)
{
    static int n;
    const int patch = n % PATCHES, buffer = n % 2;
    const struct patch_box b = patch_box(patch, app.w, app.h);
    n++;
    app.patches.turn[patch]++;
    patches_paint(&app.patches, app.px[buffer], app.w, app.h, app.w);
    wl_surface_attach(app.surface, app.buffers[buffer], 0, 0);
    if (app.shown++) wl_surface_damage_buffer(app.surface, b.x, b.y, b.w, b.h);
    else wl_surface_damage_buffer(app.surface, 0, 0, app.w, app.h);
    wl_surface_commit(app.surface);
    app.changed = base_monotonic();
    wl_display_flush(app.display);
}

static void ready(struct wl_capture *c, int resized)
{
    (void)c; (void)resized;
    app.pictures++;
}
static const struct wl_capture_ops ops = { .tag = "test-wl-capture", .ready = ready, .takes = extdisplay_encode_takes };

static void start(struct wl_image *into)
{
    app.pictures = 0;
    wl_capture_start(&app.capture, app.copier, app.shm,
                     ext_output_image_capture_source_manager_v1_create_source(app.sources, app.output), into,
                     WL_CAPTURE_LIVE, NULL, &ops);
}

/* The next picture: asked for before the window changes, so it is the one with the change. */
static int next(void)
{
    const int before = app.pictures;
    wl_capture_next_frame(&app.capture);
    change();
    return await(&app.pictures, before + 1, 5000);
}

static int copied(const char *name)
{
    enum { COUNT = 24 };
    const char *why = NULL;
    start(&app.image);
    if (!await(&app.pictures, 1, 5000)) why = "no first picture";
    for (int n = 0; n < COUNT && !why; n++) {
        if (!next()) why = "no picture after a change";
        else if (app.image.w != app.w || app.image.h != app.h) why = "it has another size";
        else if (patches_wrong(&app.patches, app.image.px, app.w, app.h, name)) why = "a patch is not as shown";
    }
    wl_capture_free(&app.capture);
    wl_image_free(&app.image);
    if (why) fprintf(stderr, "FAIL %s, copied out: %s\n", name, why);
    else printf("PASS %s, copied out: %d changes, each in its picture\n", name, COUNT);
    return why != NULL;
}

/* A held picture through the encoder and the decoder, against the window as it was. */
static const char *streamed(struct extdisplay_encoder *enc, struct extdisplay_decoder *dec, uint32_t *decoded,
                            const struct wl_dmabuf *d, const struct patches *patches, const char *what, int64_t *us)
{
    struct extdisplay_packet packet;
    struct pollfd p = { .fd = extdisplay_encode_fd(enc), .events = POLLIN };
    if (extdisplay_encode_submit(enc, &(struct extdisplay_picture){ .w = d->w, .h = d->h, .dma = d }, 0, 1) != 1 ||
        poll(&p, 1, 10000) != 1 || extdisplay_encode_take(enc, &packet) != 1) return "the encoder gave no packet";
    *us = packet.encode_us;
    if (extdisplay_decoder_step(dec, packet.data, packet.len) != 1 || extdisplay_decoder_render(dec, decoded) != 0)
        return "the receiver does not decode it";
    return patches_wrong(patches, decoded, app.w, app.h, what) ? "a patch is not as shown" : NULL;
}

static int kept(const char *name, int gpu)
{
    enum { COUNT = 120 };
    struct extdisplay_encoder *enc = NULL;
    struct extdisplay_decoder *dec = NULL;
    uint32_t *decoded = malloc((size_t)app.w * (size_t)app.h * 4);
    const struct wl_dmabuf *held[WL_CAPTURE_BUFFERS] = { NULL }, *keep[2] = { NULL };
    struct patches then[WL_CAPTURE_BUFFERS] = { 0 };
    const char *why = NULL, *must = getenv("EXTDISPLAY_ZERO_COPY");
    char err[256], what[96];
    int stale = 0, backend = -1, direct = 0;
    int64_t us = 0, encoding = 0;
    double latency = 0;
    start(NULL);
    if (gpu) wl_capture_dmabuf(&app.capture, app.dmabuf);
    if (!decoded) why = "no memory";
    else if (!await(&app.pictures, 1, 5000) || !app.capture.newest) why = "no first picture";
    const dev_t device = app.capture.device;
    snprintf(what, sizeof what, "%s, %s", name, !device ? "in memory" : "dma-bufs");
    if (!why) {
        struct extdisplay_encode_cfg cfg = { .codec = EXTDISPLAY_CODEC_HEVC, .width = (uint32_t)app.w, .height = (uint32_t)app.h,
                                             .fps = 60, .software = !gpu, .device = device };
        av_log_set_level(AV_LOG_WARNING);
        backend = extdisplay_encode_open(&cfg, &enc, err, sizeof err);
        if (backend < 0 && gpu && !(must && *must == '1')) { /* a GPU that draws, but does not encode */
            cfg.software = 1;
            backend = extdisplay_encode_open(&cfg, &enc, err, sizeof err);
        }
        dec = extdisplay_decoder_open(cfg.codec, cfg.width, cfg.height);
        av_log_set_level(AV_LOG_WARNING);
        if (backend < 0) why = err;
        else if (!dec) why = "no decoder";
        else if (device && !app.capture.newest->planes) why = "it names a device, and has no dma-buf";
    }
    /* The last two stay held, so that all three buffers take turns, and each
     * gets what changed while the others were written. */
    for (int n = 0; n < COUNT && !why; n++) {
        if (!next()) why = "no picture after a change";
        if (why) break;
        const struct wl_dmabuf *d = app.capture.newest;
        wl_capture_hold(d);
        const char *bad = streamed(enc, dec, decoded, d, &app.patches, what, &us);
        wl_capture_release(&app.capture, keep[n % 2]);
        keep[n % 2] = d;
        latency += base_monotonic() - app.changed;
        encoding += us;
        direct += extdisplay_encode_zero_copy(enc);
        if (bad && !strcmp(bad, "a patch is not as shown")) stale++;
        else why = bad;
    }
    for (int i = 0; i < 2; i++) wl_capture_release(&app.capture, keep[i]);
    /* With all three held none is written, however much changes; then one comes back. */
    for (int i = 0; i < WL_CAPTURE_BUFFERS && !why && !stale; i++) {
        if (!next()) why = "no picture while others are held";
        else {
            wl_capture_hold(held[i] = app.capture.newest);
            then[i] = app.patches;
        }
    }
    if (!why && !stale) {
        const int before = app.pictures;
        wl_capture_next_frame(&app.capture);
        for (int i = 0; i < 4; i++) {
            change();
            await(&app.pictures, before + 1, 40);
        }
        if (app.pictures != before) why = "a picture came into a held buffer";
        for (int i = 0; i < WL_CAPTURE_BUFFERS && !why; i++) why = streamed(enc, dec, decoded, held[i], &then[i], what, &us);
        wl_capture_release(&app.capture, held[1]);
        if (!why && !await(&app.pictures, before + 1, 5000)) why = "none came after a release";
        else if (!why) why = streamed(enc, dec, decoded, app.capture.newest, &app.patches, what, &us);
    }
    if (!why && stale) why = "old pictures";
    if (!why && gpu && must && *must == '1' && direct != COUNT) why = "the CPU touched pictures";
    extdisplay_encode_close(enc);
    extdisplay_decoder_close(dec);
    wl_capture_free(&app.capture);
    free(decoded);
    if (why) fprintf(stderr, "FAIL %s: %s (%d of %d pictures were not as shown)\n", what, why, stale, COUNT);
    else printf("PASS %s (device %u:%u), %dx%d by %s%s: %d changes, each in its picture; %.1f ms from the change to the packet, "
                "%.1f ms of them encoding; held buffers stay\n", what, major(device), minor(device), app.w, app.h,
                extdisplay_enc_names[backend], direct == COUNT ? " without the CPU" : "", COUNT, latency * 1000 / COUNT,
                (double)encoding / 1000 / COUNT);
    return why != NULL;
}

/* A session that ends while the compositor is asked for a buffer, as when the
 * other end changes the size: the answer comes later, and the next session works. */
static int cut_short(const char *name)
{
    enum { TIMES = 4 };
    int asked = 0;
    const char *why = NULL;
    for (int n = 0; n < TIMES && !why; n++) {
        start(NULL);
        wl_capture_dmabuf(&app.capture, app.dmabuf);
        wl_capture_next_frame(&app.capture); /* before it knows of what size: nothing yet */
        if (!app.capture.session || app.capture.done) why = "a frame asked for early ends the session";
        while (!why && !app.capture.params && !app.capture.frame && !app.capture.done)
            if (wl_display_dispatch(app.display) < 0) why = "the connection ended";
        asked += app.capture.params != NULL;
        wl_capture_free(&app.capture);
    }
    if (!why) {
        start(NULL);
        wl_capture_dmabuf(&app.capture, app.dmabuf);
        if (!await(&app.pictures, 1, 5000)) why = wl_display_get_error(app.display) ? "the connection ended" : "no picture";
        wl_capture_free(&app.capture);
    }
    if (why) fprintf(stderr, "FAIL %s, sessions cut short: %s\n", name, why);
    else printf("PASS %s, sessions cut short, %d of %d while a dma-buf was asked for: the next one works\n", name, asked, TIMES);
    return why != NULL;
}

static int live(const char *name)
{
    if (!(app.display = wl_display_connect(NULL))) {
        fprintf(stderr, "FAIL %s: no compositor at WAYLAND_DISPLAY\n", name);
        return 1;
    }
    wl_registry_add_listener(wl_display_get_registry(app.display), &registry_listener, NULL);
    wl_display_roundtrip(app.display);
    wl_display_roundtrip(app.display);
    if (!app.compositor || !app.shm || !app.output || !app.shell || !app.sources || !app.copier || app.w < 64 || app.h < 64) {
        fprintf(stderr, "FAIL %s: the compositor lacks a global, or has no screen\n", name);
        return 1;
    }
    app.surface = wl_compositor_create_surface(app.compositor);
    struct xdg_surface *surface = xdg_wm_base_get_xdg_surface(app.shell, app.surface);
    struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(surface);
    xdg_surface_add_listener(surface, &surface_listener, NULL);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_fullscreen(toplevel, NULL);
    wl_surface_commit(app.surface);
    for (int i = 0; i < 2; i++)
        if (!(app.buffers[i] = wl_shm_alloc_buffer(app.shm, app.w, app.h, WL_SHM_FORMAT_XRGB8888, "test-wl-capture", 0, &app.px[i]))) {
            fprintf(stderr, "FAIL %s: no wl_shm buffer: %s\n", name, strerror(errno));
            return 1;
        }
    if (!await(&app.configured, 1, 5000)) {
        fprintf(stderr, "FAIL %s: the window is never configured\n", name);
        return 1;
    }
    /* Shown, and whatever the compositor draws at a new window has been drawn. */
    const int never = 0;
    for (int i = 0; i < 4; i++) {
        change();
        await(&never, 1, 100);
    }
    int failed = copied(name) || cut_short(name);
    failed |= kept(name, 0);
    failed |= kept(name, 1);
    wl_display_disconnect(app.display);
    return failed;
}

int main(int argc, char **argv)
{
    return (argc > 1 ? live(argv[1]) : formats()) ? EXIT_FAILURE : EXIT_SUCCESS;
}
