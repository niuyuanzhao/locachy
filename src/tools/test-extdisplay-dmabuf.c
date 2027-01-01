/*
 * Host-side unit tests for tear-free extended-display presentation:
 *   1. Double-buffered SHM page-flip path in screen.c (screen_present_shm_flip):
 *      - Lazily creates a second dumb FB and never writes into the currently
 *        scanned-out front buffer while flipping.
 *      - Uses DRM_IOCTL_MODE_PAGE_FLIP with DRM_MODE_PAGE_FLIP_EVENT (never ASYNC),
 *        enforces single in-flight flip (EBUSY), swaps front/back on
 *        DRM_EVENT_FLIP_COMPLETE, and cleans up both buffers on screen_release().
 *      - Falls back cleanly to SETCRTC if PAGE_FLIP returns ENOTSUP.
 *   2. DMA-BUF slot cache and page-flip synchronization in screen.c:
 *      - Rejects overlapping flips with EBUSY until screen_flip_complete().
 *      - Caches FBs per (generation, slot) and returns ENOENT when invalidated.
 *      - Retires non-cached FBs only on FLIP_COMPLETE.
 *   3. FFmpeg libswscale render_frame() in extdisplay-decode.c:
 *      - Exact 1:1 VUYX conversion and correct 4:2:0 chroma alignment.
 *
 * Build on Linux:
 *   gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE \
 *       -DEXTDISPLAY_DECODE_TEST -ffunction-sections -fdata-sections \
 *       -Isrc/base/include -Isrc/base -Isrc/progs \
 *       $(pkg-config --cflags libavcodec libavutil libswscale json-c) \
 *       src/tools/test-extdisplay-dmabuf.c \
 *       src/progs/extdisplay-protocol.c src/base/key-action.c src/base/help.c \
 *       $(pkg-config --libs libavcodec libavutil libswscale json-c) -lm \
 *       -Wl,--gc-sections -o /tmp/test-extdisplay-dmabuf
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef EXTDISPLAY_DECODE_TEST
#include "../progs/extdisplay-decode.c"
#endif

static int mock_ioctl(int fd, unsigned long request, ...);
static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
static int mock_munmap(void *addr, size_t len);
static int mock_close(int fd);
static int mock_usleep(useconds_t usec);
static int mock_open(const char *path, int flags, ...);
static ssize_t mock_read(int fd, void *buf, size_t count);
static int mock_fcntl(int fd, int cmd, ...);

#define ioctl mock_ioctl
#define mmap mock_mmap
#define munmap mock_munmap
#define close mock_close
#define usleep mock_usleep
#define open mock_open
#define read mock_read
#define fcntl mock_fcntl
#define monitor_conf(n, o) test_monitor_conf(n, o)
#define monitor_internal test_monitor_internal
#define monitor_profiles_select_sysfs test_monitor_profiles_select_sysfs
#define control_fd test_control_fd
#include "../base/screen.c"
#include "../base/monitor-modes.c"
#undef monitor_profiles_select_sysfs
#undef monitor_internal
#undef monitor_conf
#undef ioctl
#undef mmap
#undef munmap
#undef close
#undef usleep
#undef open
#undef read
#undef fcntl

static char test_font[] = "/tmp/test-extdisplay-dmabuf-font-XXXXXX";
static int font_fd = -1;
static int buffers, fbs, mappings, closes;
static uint32_t next_fb_id = 1000, next_handle = 1;
static uint32_t active_crtc_fb, last_flip_fb, last_flip_flags;
static uint64_t last_flip_user_data;
static int flip_calls, setcrtc_calls, addfb2_calls, closefb_calls, lit; /* lit: the CRTC runs in the panel's mode already */
static int flip_fail_errno;
static int event_ready;
static struct drm_event_vblank pending_event;
static int fixture_turn = -1;
static int panel_orientation_val = -1; /* -1: no property; else 0..3 matching enum index */

static int mock_open(const char *path, int flags, ...)
{
    if (strcmp(path, test_font) == 0) return font_fd = open(path, flags);
    errno = ENOENT;
    return -1;
}

static int mock_fcntl(int fd, int cmd, ...)
{
    if (fd == 8) {
        if (cmd == F_GETFL) return O_RDWR | O_NONBLOCK;
        return 0;
    }
    va_list ap;
    va_start(ap, cmd);
    int arg = va_arg(ap, int);
    va_end(ap);
    return fcntl(fd, cmd, arg);
}

static ssize_t mock_read(int fd, void *buf, size_t count)
{
    if (fd == 8) {
        if (!event_ready) {
            errno = EAGAIN;
            return -1;
        }
        assert(count >= sizeof pending_event);
        memcpy(buf, &pending_event, sizeof pending_event);
        event_ready = 0;
        return (ssize_t)sizeof pending_event;
    }
    return read(fd, buf, count);
}

static int mock_ioctl(int fd, unsigned long request, ...)
{
    assert(fd == 8);
    if (request == DRM_IOCTL_SET_MASTER || request == DRM_IOCTL_DROP_MASTER) return 0;
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (request == DRM_IOCTL_MODE_GETRESOURCES) {
        struct drm_mode_card_res *r = arg;
        if (r->count_connectors >= 1) *(uint32_t *)(uintptr_t)r->connector_id_ptr = 101;
        if (r->count_crtcs >= 1) *(uint32_t *)(uintptr_t)r->crtc_id_ptr = 201;
        r->count_connectors = 1;
        r->count_crtcs = 1;
    } else if (request == DRM_IOCTL_MODE_GETCONNECTOR) {
        struct drm_mode_get_connector *c = arg;
        c->connection = 1;
        c->connector_type = DRM_MODE_CONNECTOR_eDP;
        c->connector_type_id = 1;
        c->encoder_id = 301;
        if (c->count_modes >= 1) {
            struct drm_mode_modeinfo m = { .hdisplay = 16, .vdisplay = 8, .vrefresh = 60,
                                           .type = DRM_MODE_TYPE_PREFERRED };
            memcpy((void *)(uintptr_t)c->modes_ptr, &m, sizeof m);
        }
        if (c->count_encoders >= 1) *(uint32_t *)(uintptr_t)c->encoders_ptr = 301;
        c->count_modes = 1;
        c->count_encoders = 1;
    } else if (request == DRM_IOCTL_MODE_GETENCODER) {
        struct drm_mode_get_encoder *e = arg;
        e->possible_crtcs = 1;
        e->crtc_id = 201;
    } else if (request == DRM_IOCTL_MODE_GETCRTC) {
        struct drm_mode_crtc *c = arg;
        c->mode_valid = lit != 0;
        c->mode = (struct drm_mode_modeinfo){ .hdisplay = 16, .vdisplay = 8, .vrefresh = 60 };
    } else if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
        struct drm_mode_create_dumb *d = arg;
        d->pitch = (d->width * 4u + 63u) & ~63u;
        d->size = (uint64_t)d->pitch * d->height;
        d->handle = next_handle++;
        buffers++;
    } else if (request == DRM_IOCTL_MODE_ADDFB) {
        struct drm_mode_fb_cmd *f = arg;
        f->fb_id = next_fb_id++;
        fbs++;
    } else if (request == DRM_IOCTL_MODE_ADDFB2) {
        struct drm_mode_fb_cmd2 *f = arg;
        assert(f->width == 16 && f->height == 8);
        f->fb_id = next_fb_id++;
        fbs++;
        addfb2_calls++;
    } else if (request == DRM_IOCTL_PRIME_FD_TO_HANDLE) {
        struct drm_prime_handle *p = arg;
        assert((int)p->fd >= 0);
        p->handle = next_handle++;
    } else if (request == DRM_IOCTL_GEM_CLOSE) {
        /* PRIME handle closed after ADDFB2 */
    } else if (request == DRM_IOCTL_MODE_MAP_DUMB) {
        struct drm_mode_map_dumb *m = arg;
        m->offset = m->handle * 4096u;
    } else if (request == DRM_IOCTL_MODE_CLOSEFB) { /* never RMFB: that turns the screen off */
        assert(fbs > 0);
        fbs--;
        closefb_calls++;
    } else if (request == DRM_IOCTL_MODE_DESTROY_DUMB) {
        assert(buffers > 0);
        buffers--;
    } else if (request == DRM_IOCTL_MODE_SETCRTC) {
        struct drm_mode_crtc *s = arg;
        assert(s->fb_id != 0);
        active_crtc_fb = s->fb_id;
        setcrtc_calls++;
    } else if (request == DRM_IOCTL_MODE_PAGE_FLIP) {
        struct drm_mode_crtc_page_flip *fl = arg;
        flip_calls++;
        /* Must be vblank-synchronized with EVENT, never ASYNC. */
        assert((fl->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0);
        assert((fl->flags & DRM_MODE_PAGE_FLIP_ASYNC) == 0);
        if (flip_fail_errno) {
            errno = flip_fail_errno;
            return -1;
        }
        last_flip_fb = fl->fb_id;
        last_flip_flags = fl->flags;
        last_flip_user_data = fl->user_data;
    } else if (request == DRM_IOCTL_MODE_DIRTYFB || request == DRM_IOCTL_MODE_CURSOR2) {
        /* no-op; a take takes the last program's cursor off */
    } else if (request == DRM_IOCTL_MODE_OBJ_GETPROPERTIES) {
        struct drm_mode_obj_get_properties *l = arg;
        uint32_t n = panel_orientation_val >= 0 ? 1u : 0u;
        if (n && l->count_props >= 1) {
            ((uint32_t *)(uintptr_t)l->props_ptr)[0] = 55;
            ((uint64_t *)(uintptr_t)l->prop_values_ptr)[0] = (uint64_t)panel_orientation_val;
        }
        l->count_props = n;
    } else if (request == DRM_IOCTL_MODE_GETPROPERTY) {
        struct drm_mode_get_property *p = arg;
        assert(p->prop_id == 55);
        snprintf(p->name, sizeof p->name, "%s", "panel orientation");
        static const char *const names[4] = { "Normal", "Left Side Up", "Upside Down", "Right Side Up" };
        if (p->count_enum_blobs >= 4 && p->enum_blob_ptr) {
            struct drm_mode_property_enum *es = (struct drm_mode_property_enum *)(uintptr_t)p->enum_blob_ptr;
            for (int i = 0; i < 4; i++) {
                es[i].value = (uint64_t)i;
                snprintf(es[i].name, sizeof es[i].name, "%s", names[i]);
            }
        }
        p->count_enum_blobs = 4;
        p->count_values = 0;
    } else {
        assert(0 && "unexpected DRM ioctl");
    }
    return 0;
}

static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    (void)addr; (void)prot; (void)flags; (void)off;
    assert(fd == 8);
    void *p = calloc(1, len);
    assert(p != NULL);
    mappings++;
    return p;
}

static int mock_munmap(void *addr, size_t len)
{
    (void)len;
    assert(mappings > 0);
    mappings--;
    free(addr);
    return 0;
}

static int mock_close(int fd)
{
    if (fd == font_fd) {
        font_fd = -1;
        return close(fd);
    }
    assert(fd == 8);
    closes++;
    return 0;
}

static int mock_usleep(useconds_t usec) { (void)usec; return 0; }

void say(const char *fmt, ...) { (void)fmt; }
int control_fd(void) { return -1; }
void control_wait_take(void) { abort(); }
int test_monitor_profiles_select_sysfs(void) { return 0; }
int test_monitor_internal(const char *name) { return strncmp(name, "eDP", 3) == 0; }
int test_monitor_conf(const char *name, struct monitor_conf *out)
{
    (void)name;
    memset(out, 0, sizeof *out);
    out->transform = fixture_turn;
    return fixture_turn >= 0;
}
int panel_containers(const char *name, unsigned long long *ram)
{
    (void)name;
    if (ram) *ram = 0;
    return 0;
}
const struct panel_font *panel_font(int h, int bold)
{
    (void)h; (void)bold;
    return NULL;
}
void panel_snapshot_take(struct panel_snapshot *s, const char *title, const char *sub, const char *ime, int compact)
{
    (void)s; (void)title; (void)sub; (void)ime; (void)compact;
    abort();
}
void panel_snapshot_draw(const struct panel_snapshot *s, uint32_t *px, int w, int h, int stride,
                         int reserve, struct panel_layout *layout)
{
    (void)s; (void)px; (void)w; (void)h; (void)stride; (void)reserve; (void)layout;
    abort();
}

static void write_test_font(void)
{
    uint32_t h[8] = { PSF2_MAGIC, 0, 32, 0, 128, 2, 2, 2 };
    uint8_t bits[256] = { 0 };
    int fd = mkstemp(test_font);
    assert(fd >= 0 && write(fd, h, sizeof h) == sizeof h);
    assert(write(fd, bits, sizeof bits) == sizeof bits && close(fd) == 0);
    snprintf(font_fallback, sizeof font_fallback, "%s", test_font);
}

static void queue_flip_event(uint64_t user_data)
{
    memset(&pending_event, 0, sizeof pending_event);
    pending_event.base.type = DRM_EVENT_FLIP_COMPLETE;
    pending_event.base.length = sizeof pending_event;
    pending_event.user_data = user_data;
    active_crtc_fb = (uint32_t)user_data;
    event_ready = 1;
}

static void test_shm_double_buffer(void)
{
    write_test_font();
    assert(screen_take(8) && noutputs == 1);
    /* Ordinary take creates only 1 dumb buffer (no overhead for TUIs). */
    assert(buffers == 1 && fbs == 1 && mappings == 1);
    assert(outputs[0].back.map == NULL && outputs[0].back.fb_id == 0);
    uint32_t fb0 = outputs[0].fb_id;
    uint8_t *map0 = outputs[0].map;
    memset(map0, 0x11, (size_t)outputs[0].map_size);

    uint32_t frame1[16 * 8], frame2[16 * 8];
    for (int i = 0; i < 16 * 8; i++) {
        frame1[i] = 0x00AA0000u | (uint32_t)i;
        frame2[i] = 0x0000BB00u | (uint32_t)i;
    }

    /* Frame 1 writes into the lazily created back buffer, leaving front map0 untouched! */
    flip_calls = 0;
    assert(screen_present_shm_flip(frame1, 16, 8) == 1);
    assert(buffers == 2 && fbs == 2 && mappings == 2);
    assert(flip_calls == 1 && last_flip_fb == outputs[0].back.fb_id);
    assert(screen_flip_fd() == 8);
    assert(*(uint32_t *)map0 == 0x11111111u); /* live front buffer untouched */
    assert(*(uint32_t *)outputs[0].back.map == frame1[0]);

    /* A second present while flip is in flight is refused with EBUSY (never overwrites). */
    errno = 0;
    assert(screen_present_shm_flip(frame2, 16, 8) == -1 && errno == EBUSY);
    assert(*(uint32_t *)outputs[0].back.map == frame1[0]);

    /* Complete flip 1: front/back swap so map0 becomes the new back buffer. */
    uint32_t fb1 = outputs[0].back.fb_id;
    uint8_t *map1 = outputs[0].back.map;
    queue_flip_event(last_flip_user_data);
    assert(screen_flip_complete() == 1);
    assert(screen_flip_fd() == -1);
    assert(outputs[0].fb_id == fb1 && outputs[0].map == map1);
    assert(outputs[0].back.fb_id == fb0 && outputs[0].back.map == map0);

    /* Frame 2 writes into map0 (now off-screen back buffer), leaving map1 untouched! */
    assert(screen_present_shm_flip(frame2, 16, 8) == 1);
    assert(flip_calls == 2 && last_flip_fb == fb0);
    assert(*(uint32_t *)map1 == frame1[0]); /* live front buffer untouched */
    assert(*(uint32_t *)map0 == frame2[0]); /* back buffer has frame 2 */

    /* Complete flip 2: front returns to fb0/map0. */
    queue_flip_event(last_flip_user_data);
    assert(screen_flip_complete() == 1);
    assert(outputs[0].fb_id == fb0 && outputs[0].map == map0);

    /* A TUI redraw (screen_flush) on a double-buffered output draws the whole
     * shadow into the back buffer (fb1/map1) and flips to it: the front (map0,
     * scanned out) is never written. */
    for (int i = 0; i < 16 * 8; i++) drawing_surface->pixels[i] = 0x00CC0000u | (uint32_t)i;
    touch(0, 0, 16, 8);
    flip_calls = 0;
    uint32_t front_before = *(uint32_t *)map0;
    screen_flush();
    assert(flip_calls == 1 && last_flip_fb == fb1);
    assert(*(uint32_t *)map0 == front_before);
    assert(*(uint32_t *)map1 == drawing_surface->pixels[0]);
    assert(outputs[0].pending.kind == FLIP_DUMB);

    /* A second redraw while that flip has no vblank: the target is settled
     * synchronously (SETCRTC to fb1, which becomes the front) and the new frame
     * goes into the other buffer, so bookkeeping always matches the CRTC. */
    touch(0, 0, 16, 8);
    int prev_setcrtc = setcrtc_calls;
    screen_flush();
    assert(setcrtc_calls == prev_setcrtc + 1 && active_crtc_fb == fb1);
    assert(outputs[0].fb_id == fb1 && outputs[0].map == map1);
    assert(flip_calls == 2 && last_flip_fb == fb0);
    queue_flip_event(last_flip_user_data);
    assert(screen_flip_complete() == 1 && outputs[0].fb_id == fb0);

    /* If PAGE_FLIP returns ENOTSUP, falls back to SETCRTC and still swaps front/back. */
    flip_fail_errno = ENOTSUP;
    int prev_sets = setcrtc_calls;
    assert(screen_present_shm_flip(frame1, 16, 8) == 0);
    assert(setcrtc_calls == prev_sets + 1 && active_crtc_fb == fb1);
    assert(outputs[0].fb_id == fb1 && outputs[0].shm_flip_broken == 1);
    flip_fail_errno = 0;

    screen_release();
    assert(buffers == 0 && fbs == 0 && mappings == 0);
    free(drawing_surface->pixels);
    drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    unlink(test_font);
    puts("PASS: SHM double-buffered PAGE_FLIP never writes into live scanout buffer");
}

static void test_dmabuf_flip_sync(void)
{
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-extdisplay-dmabuf-font-XXXXXX");
    write_test_font();
    assert(screen_take(8) && noutputs == 1);
    addfb2_calls = 0;
    flip_calls = 0;

    struct screen_dmabuf_planes p0 = {
        .fourcc = DRM_FORMAT_XRGB8888, .num_planes = 1, .slot = 0, .generation = 1,
        .pitches = { 64 }, .offsets = { 0 }, .modifiers = { DRM_FORMAT_MOD_LINEAR },
        .fds = { 42, -1, -1, -1 },
    };
    struct screen_dmabuf_planes p1 = p0;
    p1.slot = 1;

    /* First frame imports slot 0 and schedules PAGE_FLIP with EVENT. */
    assert(screen_present_dmabuf_planes(&p0, 16, 8) == 1);
    assert(addfb2_calls == 1 && flip_calls == 1 && screen_flip_fd() == 8);
    uint32_t slot0_fb = last_flip_fb;

    /* Overlapping present while flip 0 is in flight returns EBUSY. */
    errno = 0;
    assert(screen_present_dmabuf_planes(&p1, 16, 8) == -1 && errno == EBUSY);

    /* Stale/mismatched user_data event does not falsely complete slot 0's flip. */
    queue_flip_event(999999u);
    assert(screen_flip_complete() == 0 && screen_flip_fd() == 8);

    /* Matching FLIP_COMPLETE finishes flip 0 and moves slot 0 to active scanout. */
    queue_flip_event((uint64_t)slot0_fb);
    assert(screen_flip_complete() == 1 && screen_flip_fd() == -1);
    assert(outputs[0].dmabuf_fb_id == slot0_fb && outputs[0].dmabuf_cache_fb[0] == slot0_fb);

    /* Slot 1 imports and flips; cached slot 0 re-presents with num_planes==0 and no ADDFB2. */
    assert(screen_present_dmabuf_planes(&p1, 16, 8) == 1);
    assert(addfb2_calls == 2);
    queue_flip_event(last_flip_user_data);
    assert(screen_flip_complete() == 1);

    struct screen_dmabuf_planes cached0 = { .slot = 0, .generation = 1, .num_planes = 0 };
    assert(screen_present_dmabuf_planes(&cached0, 16, 8) == 1);
    assert(addfb2_calls == 2 && last_flip_fb == slot0_fb);
    queue_flip_event((uint64_t)slot0_fb);
    assert(screen_flip_complete() == 1);

    /* Transitioning from dmabuf to SHM flip cleanly clears cached dmabuf FBs. */
    uint32_t frame[16 * 8];
    memset(frame, 0, sizeof frame);
    int prev_close = closefb_calls;
    assert(screen_present_shm_flip(frame, 16, 8) == 0);
    assert(closefb_calls == prev_close + 2);
    assert(outputs[0].dmabuf_fb_id == 0 && outputs[0].dmabuf_cache_fb[0] == 0);

    /* Cached lookup after cache clear returns ENOENT so frontend triggers REFRESH. */
    errno = 0;
    assert(screen_present_dmabuf_planes(&cached0, 16, 8) == -1 && errno == ENOENT);

    /* screen_flip_reset clears a stuck pending flip without deadlocking. */
    assert(screen_present_dmabuf_planes(&p0, 16, 8) == 1);
    assert(screen_flip_fd() == 8);
    screen_flip_reset();
    assert(screen_flip_fd() == -1);

    screen_release();
    assert(buffers == 0 && fbs == 0 && mappings == 0);
    free(drawing_surface->pixels);
    drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    unlink(test_font);
    puts("PASS: DMA-BUF PAGE_FLIP sync, slot cache, user_data match, and dmabuf->SHM transition");
}

static void test_dmabuf_turned_fallback(void)
{
    /* Native 16x8 panel turned 270 (Right Side Up) presents an 8x16 logical
     * picture. Zero-copy dma-buf scanout must be refused with ENOTSUP so
     * extdisplay falls back to the CPU copy path, which rotates pixels into the
     * 16x8 dumb buffer. */
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-extdisplay-dmabuf-font-XXXXXX");
    write_test_font();
    panel_orientation_val = 3; /* Right Side Up -> transform 3 (270) */
    fixture_turn = -1;
    assert(screen_take(8) && noutputs == 1);
    assert(outputs[0].transform == 3 && drawing_surface->width == 8 && drawing_surface->height == 16);
    struct screen_output info;
    assert(screen_output_get(0, &info) == 0 && info.transform == 3 && info.width == 8 && info.height == 16);

    addfb2_calls = 0;
    struct screen_dmabuf_planes p0 = {
        .fourcc = DRM_FORMAT_XRGB8888, .num_planes = 1, .slot = 0, .generation = 1,
        .pitches = { 64 }, .offsets = { 0 }, .modifiers = { DRM_FORMAT_MOD_LINEAR },
        .fds = { 42, -1, -1, -1 },
    };
    errno = 0;
    assert(screen_present_dmabuf_planes(&p0, 16, 8) == -1 && errno == ENOTSUP && addfb2_calls == 0);
    errno = 0;
    assert(screen_present_dmabuf_planes(&p0, 8, 16) == -1 && errno == ENOTSUP && addfb2_calls == 0);

    /* CPU SHM flip path still succeeds and rotates the 8x16 picture into the 16x8 dumb BO. */
    uint32_t frame[8 * 16];
    for (uint32_t y = 0; y < 16; y++)
        for (uint32_t x = 0; x < 8; x++)
            frame[y * 8 + x] = (y << 8) | x | 0x00100000u;
    assert(screen_present_shm_flip(frame, 8, 16) == 1);
    const uint8_t *back = outputs[0].back.map;
    uint32_t pitch = outputs[0].back.pitch;
    for (uint32_t ny = 0; ny < 8; ny++) {
        for (uint32_t nx = 0; nx < 16; nx++) {
            double u = (nx + 0.5) / 16.0, v = (ny + 0.5) / 8.0;
            monitor_transform_point(3, &u, &v);
            uint32_t sx = (uint32_t)(u * 8.0), sy = (uint32_t)(v * 16.0);
            uint32_t got = *(const uint32_t *)(back + (size_t)ny * pitch + (size_t)nx * 4);
            assert(got == frame[sy * 8 + sx]);
        }
    }
    queue_flip_event(last_flip_user_data);
    assert(screen_flip_complete() == 1);

    /* Explicit monitors.conf transform=0 overrides the panel's orientation and re-enables dma-buf. */
    screen_release();
    fixture_turn = 0;
    assert(screen_take(8) && outputs[0].transform == 0 && drawing_surface->width == 16 && drawing_surface->height == 8);
    assert(screen_present_dmabuf_planes(&p0, 16, 8) == 1 && addfb2_calls == 1);
    queue_flip_event(last_flip_user_data);
    assert(screen_flip_complete() == 1);

    screen_release();
    panel_orientation_val = -1;
    fixture_turn = -1;
    assert(buffers == 0 && fbs == 0 && mappings == 0);
    free(drawing_surface->pixels);
    drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    unlink(test_font);
    puts("PASS: turned output refuses zero-copy dma-buf with ENOTSUP and rotates via SHM copy path");
}

/* Nothing painted yet, another program's picture is on: it stays, and the
 * first frame is set on the CRTC, not flipped to (the formats may differ);
 * after the last frame the picture stays likewise. */
static void test_handover(void)
{
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-extdisplay-dmabuf-font-XXXXXX");
    write_test_font();
    struct screen_dmabuf_planes p0 = {
        .fourcc = DRM_FORMAT_XRGB8888, .num_planes = 1, .slot = 0, .generation = 1,
        .pitches = { 64 }, .offsets = { 0 }, .modifiers = { DRM_FORMAT_MOD_LINEAR },
        .fds = { 42, -1, -1, -1 },
    };
    lit = 1;
    for (int dmabuf = 0; dmabuf < 2; dmabuf++) {
        uint32_t frame[16 * 8] = { 0 };
        flip_calls = setcrtc_calls = 0;
        assert(screen_take(8) && noutputs == 1);
        screen_flush();
        assert(!setcrtc_calls && !outputs[0].shown);
        assert((dmabuf ? screen_present_dmabuf_planes(&p0, 16, 8) : screen_present_shm_flip(frame, 16, 8)) == 0);
        assert(setcrtc_calls == 1 && !flip_calls && outputs[0].shown);
        assert((dmabuf ? screen_present_dmabuf_planes(&p0, 16, 8) : screen_present_shm_flip(frame, 16, 8)) == 1);
        assert(setcrtc_calls == 1 && flip_calls == 1);
        queue_flip_event(last_flip_user_data);
        assert(screen_flip_complete() == 1);
        screen_release();
        assert(setcrtc_calls == 1 && buffers == 0 && fbs == 0 && mappings == 0);
    }
    lit = 0;
    free(drawing_surface->pixels);
    drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    unlink(test_font);
    puts("PASS: the first frame replaces the last program's picture without a flip, and the last one stays after the release");
}

#ifdef EXTDISPLAY_DECODE_TEST
static int render_fixture(const AVFrame *f, uint32_t *dst)
{
    struct extdisplay_decoder d = { .width = (uint32_t)f->width, .height = (uint32_t)f->height };
    int r = render_frame(&d, f, dst);
    sws_free_context(&d.scale);
    return r;
}

/* One 2560-pixel row: a white and a saturated red pixel at x=1280 and x=2550,
 * black elsewhere. Packed VUYX bytes are [V, U, Y, X] per pixel. FFmpeg's
 * libswscale with SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND must
 * place every output pixel 1:1 with no chroma bleed or horizontal shift. */
static void test_vuyx_exact_placement(void)
{
    enum { W = 2560, H = 2, STRIDE = W * 4 + 64 };
    static uint8_t src[H * STRIDE];
    static uint32_t out[W * H];
    memset(src, 0, sizeof src);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint8_t *p = src + (size_t)y * STRIDE + (size_t)x * 4;
            p[0] = 128; /* V */
            p[1] = 128; /* U */
            p[2] = 16;  /* Y: black, limited range */
            p[3] = 0;   /* X */
        }
    }
    /* white at 1280 (Y=235), saturated red at 2550 (Y=82, U=90, V=240) on both rows. */
    for (int y = 0; y < H; y++) {
        uint8_t *white = src + (size_t)y * STRIDE + (size_t)1280 * 4;
        white[2] = 235;
        uint8_t *red = src + (size_t)y * STRIDE + (size_t)2550 * 4;
        red[0] = 240; red[1] = 90; red[2] = 82;
    }
    AVFrame frame = { .width = W, .height = H, .format = AV_PIX_FMT_VUYX,
                      .color_primaries = AVCOL_PRI_UNSPECIFIED, .color_trc = AVCOL_TRC_UNSPECIFIED,
                      .color_range = AVCOL_RANGE_MPEG, .colorspace = AVCOL_SPC_BT470BG,
                      .data = { src }, .linesize = { STRIDE } };
    assert(render_fixture(&frame, out) == 0);
    for (int y = 0; y < H; y++) {
        const uint32_t *row = out + (size_t)y * W;
        assert(row[1280] == 0xFFFFFFu);
        assert(row[1279] == 0 && row[1281] == 0);
        assert(row[2550] == 0xFF0100u);
        assert(row[2549] == 0 && row[2551] == 0);
        for (int x = 0; x < W; x++) {
            if (x == 1280 || x == 2550) continue;
            assert(row[x] == 0);
        }
    }
    puts("PASS: libswscale VUYX render_frame places white and red 1:1 with no chroma bleed or shift");
}

static void test_420_chroma_placement(void)
{
    enum { W = 32, H = 8, X = W / 2, Y = H / 2 };
    uint32_t reference[W * H], out[W * H];
    AVFrame *f = av_frame_alloc();
    assert(f);
    f->width = W;
    f->height = H;
    f->format = AV_PIX_FMT_YUV420P;
    f->color_range = AVCOL_RANGE_MPEG;
    f->colorspace = AVCOL_SPC_BT709;
    f->chroma_location = AVCHROMA_LOC_LEFT;
    assert(av_frame_get_buffer(f, 0) == 0);
    for (int y = 0; y < H; y++) memset(f->data[0] + y * f->linesize[0], 128, W);
    for (int y = 0; y < H / 2; y++) {
        memset(f->data[1] + y * f->linesize[1], 128, W / 2);
        memset(f->data[2] + y * f->linesize[2], 128, W / 2);
        f->data[1][y * f->linesize[1] + X / 2] = 168;
    }
    assert(render_fixture(f, reference) == 0);
    const uint32_t *left = reference + Y * W;
    /* Only Cb changes. The unclipped blue peak sits on the even luma column,
     * with matching interpolated neighbors and no color two columns away. */
    assert((left[X] & 255) > (left[X - 1] & 255) && (left[X - 1] & 255) > (left[X - 2] & 255));
    assert(left[X - 1] == left[X + 1] && left[X - 2] == left[X + 2]);
    f->chroma_location = AVCHROMA_LOC_UNSPECIFIED;
    assert(render_fixture(f, out) == 0 && memcmp(reference, out, sizeof out) == 0);
    f->chroma_location = AVCHROMA_LOC_CENTER;
    assert(render_fixture(f, out) == 0);
    const uint32_t *center = out + Y * W;
    assert(center[X] == center[X + 1] && (center[X] & 255) < (left[X] & 255));
    av_frame_free(&f);
    puts("PASS: libswscale 4:2:0 Left aligns the chroma peak with even luma columns; Center shifts it half a pixel");
}
#endif

int main(void)
{
    setenv("LOCACHY_LANG", "C", 1); /* the bar's titles in English, not as this machine's rc.conf says */
    test_shm_double_buffer();
    test_dmabuf_flip_sync();
    test_dmabuf_turned_fallback();
    test_handover();
#ifdef EXTDISPLAY_DECODE_TEST
    test_vuyx_exact_placement();
    test_420_chroma_placement();
#endif
    puts("ALL PASSED");
    return 0;
}
