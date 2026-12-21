/*
 * The shared display's own clients (locachy-bar, locachy-overview,
 * locachy-shot): blend, rounded rectangles and text over pixels, wl_shm
 * buffers and pairs, cursor, seat devices, the XKB keyboard listener and
 * scaled surfaces (wl-client.h).
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#ifdef CONFIG_WAYLAND
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "base.h"
#include "file-io.h"
#include "wl-client.h"
#include "wl-xkb.h"

int wl_bind_once(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version,
                 const struct wl_interface *type, uint32_t max, void *slot, const void *listener, void *data)
{
    if (strcmp(iface, type->name)) return 0;
    void *proxy;
    memcpy(&proxy, slot, sizeof proxy);
    if (!proxy) {
        proxy = wl_registry_bind(r, name, type, version < max ? version : max);
        if (proxy && listener) wl_proxy_add_listener(proxy, (void (**)(void))listener, data);
        memcpy(slot, &proxy, sizeof proxy);
    }
    return 1;
}

void *wl_node_listen(void *slot, size_t size, size_t next, int prepend, void *proxy,
                     const void *listener, wl_dispatcher_func_t dispatch)
{
    void *node = calloc(1, size), *old;
    if (!node) return NULL;
    int r = dispatch ? wl_proxy_add_dispatcher(proxy, dispatch, listener, node) :
                       wl_proxy_add_listener(proxy, (void (**)(void))listener, node);
    if (r < 0) { free(node); return NULL; }
    for (;;) {
        memcpy(&old, slot, sizeof old);
        if (prepend || !old) break;
        slot = (char *)old + next;
    }
    memcpy((char *)node + next, &old, sizeof old);
    memcpy(slot, &node, sizeof node);
    return node;
}

uint32_t argb_blend(uint32_t dst, uint32_t src)
{
    uint32_t a = src >> 24;
    return a == 255 ? src : a ? 0xFF000000u | theme_mix(dst, src, (int)a) : dst;
}

struct wl_display *wl_display_connect_wait(int retries, int step_ms)
{
    if (retries < 1 || step_ms < 0) { errno = EINVAL; return NULL; }
    for (int i = 0; i < retries; i++) {
        struct wl_display *d = wl_display_connect(NULL);
        if (d) return d;
        if (i + 1 < retries && step_ms) {
            struct timespec delay = { .tv_sec = step_ms / 1000, .tv_nsec = (step_ms % 1000) * 1000000L };
            while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
        }
    }
    return NULL;
}

/* The first pixel in a rounded row, using the same discrete circle on both edges. */
static int rounded_inset(int row, int height, int radius)
{
    int edge = row < height - 1 - row ? row : height - 1 - row;
    if (edge >= radius) return 0;
    int64_t dy = radius - edge;
    int64_t limit = (int64_t)radius * radius - dy * dy;
    int lo = 0, hi = radius;
    while (lo < hi) {
        int mid = lo + (hi - lo + 1) / 2;
        if ((int64_t)mid * mid <= limit) lo = mid;
        else hi = mid - 1;
    }
    return radius - lo;
}

static void put_span(uint32_t *px, int W, int H, int x0, int x1, int y, uint32_t argb, int opaque)
{
    if (y < 0 || y >= H) return;
    if (x0 < 0) x0 = 0;
    if (x1 > W) x1 = W;
    if (x0 >= x1) return;
    uint32_t *row = px + (size_t)y * (size_t)W;
    if (opaque) {
        for (int x = x0; x < x1; x++) row[x] = argb;
    } else {
        for (int x = x0; x < x1; x++) row[x] = argb_blend(row[x], argb);
    }
}

void wl_draw_round_rect(uint32_t *px, int W, int H, int x, int y, int w, int h, int r, int line, uint32_t argb)
{
    if (w <= 0 || h <= 0 || !(argb >> 24)) return;
    int max_r = (w < h ? w : h) / 2;
    r = base_clamp(r, 0, max_r);
    if (line <= 0 || line >= w - line || line >= h - line) line = 0;
    int inner_r = r > line ? r - line : 0, opaque = (argb >> 24) == 255;
    int y0 = y < 0 ? 0 : y, y1 = y + h < H ? y + h : H;
    for (int yy = y0; yy < y1; yy++) {
        int inset = rounded_inset(yy - y, h, r);
        int left = x + inset, right = x + w - inset;
        if (line && yy - y >= line && yy - y < h - line) {
            int inner = line + rounded_inset(yy - y - line, h - 2 * line, inner_r);
            if (inner > inset) {
                put_span(px, W, H, left, x + inner, yy, argb, opaque);
                left = x + w - inner;
            } else continue; /* the inner row covers the entire outer row */
        }
        put_span(px, W, H, left, right, yy, argb, opaque);
    }
}

/* Text over whatever is drawn there: rendered white on black, which is then
 * how much of fg covers each pixel. */
void wl_draw_text_over(uint32_t *px, int W, int H, int x, int y, const char *s, uint32_t fg,
                       const struct panel_font *f, int ch, int maxw)
{
    int tw = panel_text_width(s, f), cut = maxw < tw ? maxw : tw;
    if (tw <= 0 || ch <= 0 || cut <= 0 || W <= 0 || H <= 0 || x >= W || y >= H ||
        (int64_t)x + cut <= 0 || (int64_t)y + ch <= 0) return;
    uint32_t *mask = calloc((size_t)tw * (size_t)ch, 4);
    if (!mask) return;
    panel_text(mask, tw, ch, tw, 0, 0, s, 0xFFFFFFFFu, 0xFF000000u, f);
    uint32_t rgb = fg & 0xFFFFFFu;
    int y0 = y < 0 ? -y : 0, y1 = (int64_t)y + ch > H ? H - y : ch;
    int x0 = x < 0 ? -x : 0, x1 = (int64_t)x + cut > W ? W - x : cut;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *dst_row = px + (size_t)(y + yy) * (size_t)W;
        const uint32_t *m_row = mask + (size_t)yy * (size_t)tw;
        for (int xx = x0; xx < x1; xx++) {
            uint32_t cov = (m_row[xx] >> 8) & 255u;
            if (!cov) continue;
            dst_row[x + xx] = cov == 255u ? (0xFF000000u | rgb) : argb_blend(dst_row[x + xx], (cov << 24) | rgb);
        }
    }
    free(mask);
}

static void buffer_destroy_on_release(void *data, struct wl_buffer *b)
{
    (void)data;
    wl_buffer_destroy(b);
}

static const struct wl_buffer_listener one_shot_listener = { .release = buffer_destroy_on_release };

struct wl_buffer *wl_shm_alloc_buffer(struct wl_shm *shm, int w, int h, uint32_t format, const char *label,
                                      int auto_release, uint32_t **out_px)
{
    if (out_px) *out_px = NULL;
    if (!shm || w < 1 || h < 1 || (uint64_t)w * h * 4 > INT32_MAX) { errno = EINVAL; return NULL; }
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    int fd = base_memfd_sealed(label && label[0] ? label : "locachy-shm", size, NULL);
    if (fd < 0) return NULL;
    uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        int error = errno;
        close(fd);
        errno = error;
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    struct wl_buffer *buffer = pool ? wl_shm_pool_create_buffer(pool, 0, w, h, stride, format) : NULL;
    int error = errno;
    if (pool) wl_shm_pool_destroy(pool);
    close(fd);
    if (!buffer || !out_px) munmap(px, size);
    if (!buffer) { errno = error ? error : ENOMEM; return NULL; }
    if (auto_release && wl_buffer_add_listener(buffer, &one_shot_listener, NULL) < 0) {
        wl_buffer_destroy(buffer);
        if (out_px) munmap(px, size);
        errno = EIO;
        return NULL;
    }
    if (out_px) *out_px = px;
    return buffer;
}

static void shm_buf_release(void *data, struct wl_buffer *wl_buffer)
{
    struct wl_shm_buf *s = data;
    (void)wl_buffer;
    s->busy = 0;
    if (s->on_release) s->on_release();
}

static const struct wl_buffer_listener shm_buf_listener = { .release = shm_buf_release };

static void shm_buf_free(struct wl_shm_buf *s)
{
    if (!s) return;
    if (s->buf) wl_buffer_destroy(s->buf);
    if (s->px) munmap(s->px, s->size);
    memset(s, 0, sizeof *s);
}

void wl_shm_buf_free_pair(struct wl_shm_buf bufs[2])
{
    for (int i = 0; i < 2; i++) shm_buf_free(&bufs[i]);
}

static int shm_pool_acquire(struct wl_shm *shm, struct wl_shm_buf *pool, size_t count, int w, int h,
                            uint32_t format, const char *label, struct wl_shm_buf **out)
{
    *out = NULL;
    if (!shm || !pool || !count || w < 1 || h < 1 || (uint64_t)w * h * 4 > INT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    struct wl_shm_buf *s = NULL;
    for (size_t i = 0; i < count; i++) {
        struct wl_shm_buf *slot = &pool[i];
        if (slot->busy || slot->reserved) continue;
        if (slot->buf && slot->w == w && slot->h == h && slot->format == format) {
            *out = slot;
            return 0;
        }
        if (!s) s = slot;
    }
    if (!s) return 1;
    uint32_t *px;
    struct wl_buffer *buffer = wl_shm_alloc_buffer(shm, w, h, format, label, 0, &px);
    if (!buffer) return -1;
    shm_buf_free(s);
    *s = (struct wl_shm_buf){ .buf = buffer, .px = px, .size = (size_t)w * h * 4, .w = w, .h = h,
                             .format = format };
    if (wl_buffer_add_listener(buffer, &shm_buf_listener, s) < 0) {
        shm_buf_free(s);
        errno = EIO;
        return -1;
    }
    *out = s;
    return 0;
}

static void commit_buffer(struct wl_surface *surf, struct wp_viewport *viewport, struct wl_buffer *buf,
                          int lw, int lh, const int damage[4])
{
    wl_surface_attach(surf, buf, 0, 0);
    if (viewport) wp_viewport_set_destination(viewport, lw, lh);
    wl_surface_damage_buffer(surf, damage[0], damage[1], damage[2], damage[3]);
    wl_surface_commit(surf);
}

static void shm_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    struct wl_shm_frame_pace *pace = data;
    (void)time;
    wl_callback_destroy(cb);
    *pace->pending = NULL;
    if (pace->ready) pace->ready();
}

int wl_shm_frame_begin(struct wl_shm_frame *frame, const struct wl_shm_frame_spec *spec,
                       struct wl_shm_frame_pace *pace)
{
    *frame = (struct wl_shm_frame){0};
    if (!(spec->flags & WL_SHM_FRAME_THROTTLE)) pace = NULL;
    else if (!pace || !pace->pending) { errno = EINVAL; return -1; }
    if (!spec->surface || spec->logical_w < 1 || spec->logical_h < 1 ||
        (spec->pool != NULL) != (spec->pool_count != 0)) { errno = EINVAL; return -1; }
    if (pace && *pace->pending) return 1;
    struct wl_shm_buf *slot = NULL;
    struct wl_buffer *buffer;
    uint32_t *px;
    if (spec->pool) {
        int r = shm_pool_acquire(spec->shm, spec->pool, spec->pool_count, spec->w, spec->h,
                                 spec->format, spec->label, &slot);
        if (r && !(spec->flags & WL_SHM_FRAME_FALLBACK_ONESHOT)) return r;
    }
    if (slot) {
        slot->reserved = 1;
        buffer = slot->buf;
        px = slot->px;
    } else {
        buffer = wl_shm_alloc_buffer(spec->shm, spec->w, spec->h, spec->format, spec->label, 1, &px);
        if (!buffer) return -1;
    }
    *frame = (struct wl_shm_frame){
        .slot = slot, .buffer = buffer, .px = px, .size = (size_t)spec->w * spec->h * 4,
        .w = spec->w, .h = spec->h, .surface = spec->surface, .viewport = spec->viewport,
        .logical_w = spec->logical_w, .logical_h = spec->logical_h, .pace = pace,
    };
    return 0;
}

void wl_shm_frame_end(struct wl_shm_frame *frame, const int damage[4])
{
    static const struct wl_callback_listener listener = { .done = shm_frame_done };
    if (!frame->buffer) return;
    if (frame->pace) {
        struct wl_callback *cb = wl_surface_frame(frame->surface);
        if (cb && wl_callback_add_listener(cb, &listener, frame->pace) < 0) {
            wl_callback_destroy(cb);
            cb = NULL;
            errno = EIO;
        }
        if (!cb) say("Wayland: cannot request a frame callback: %s; committing without pacing", strerror(errno));
        *frame->pace->pending = cb;
    }
    if (frame->slot) {
        frame->slot->reserved = 0;
        frame->slot->busy = 1;
    } else {
        munmap(frame->px, frame->size);
    }
    const int full_damage[] = { 0, 0, frame->w, frame->h };
    commit_buffer(frame->surface, frame->viewport, frame->buffer, frame->logical_w, frame->logical_h,
                  damage ? damage : full_damage);
    *frame = (struct wl_shm_frame){0};
}

void wl_shm_frame_abort(struct wl_shm_frame *frame)
{
    if (frame->slot) {
        frame->slot->reserved = 0;
    } else if (frame->buffer) {
        wl_buffer_destroy(frame->buffer);
        munmap(frame->px, frame->size);
    }
    *frame = (struct wl_shm_frame){0};
}

/* Logical hotspot and the matching buffer scale, even for odd image sizes. */
static int cursor_geometry(const struct wl_cursor_image *image, int scale, int logical,
                           int viewport, int lazy_surface, int *x, int *y)
{
    if (viewport) {
        *x = (int)((uint64_t)image->hotspot_x * logical / image->width);
        *y = (int)((uint64_t)image->hotspot_y * logical / image->height);
        return 1;
    }
    /* Windows find the largest divisor; overlays retain their 1x fallback. */
    while (image->width % scale || image->height % scale) scale = lazy_surface ? scale - 1 : 1;
    *x = (int)(image->hotspot_x / scale);
    *y = (int)(image->hotspot_y / scale);
    return scale;
}

void wl_cursor_close(struct wl_cursor_state *st)
{
    if (!st) return;
    if (st->viewport) wp_viewport_destroy(st->viewport);
    if (st->surface) wl_surface_destroy(st->surface);
    if (st->theme) wl_cursor_theme_destroy(st->theme);
    *st = (struct wl_cursor_state){0};
}

void wl_cursor_apply(struct wl_cursor_state *st, struct wl_shm *shm, struct wl_pointer *p, uint32_t serial,
                     uint32_t scale120, const char *const *names)
{
    if (!st || !p) return;
    if (!names) {
        wl_pointer_set_cursor(p, serial, NULL, 0, 0);
        return;
    }
    if (!shm || (!st->surface && !st->compositor)) return;
    int scale = (int)(scale120 / 120 + (scale120 % 120 != 0));
    scale = scale < 1 ? 1 : scale > 4 ? 4 : scale;
    const char *env = getenv("XCURSOR_SIZE");
    int logical = env ? atoi(env) : 0;
    if (logical < 1 || logical > 128) logical = 24;
    int size = logical * scale;
    if (!st->theme || st->size != size) {
        if (st->theme) wl_cursor_theme_destroy(st->theme);
        st->theme = wl_cursor_theme_load(getenv("XCURSOR_THEME"), size, shm);
        st->size = size;
    }
    if (!st->theme) return;
    struct wl_cursor *cursor = NULL;
    for (int i = 0; names[i] && !cursor; i++) cursor = wl_cursor_theme_get_cursor(st->theme, names[i]);
    if (!cursor || !cursor->image_count) return;
    struct wl_cursor_image *image = cursor->images[0];
    if (!image->width || !image->height) return;
    struct wl_buffer *buffer = wl_cursor_image_get_buffer(image);
    if (!buffer) return;
    if (!st->surface) st->surface = wl_compositor_create_surface(st->compositor);
    if (!st->surface) return;
    if (st->viewporter && !st->viewport)
        st->viewport = wp_viewporter_get_viewport(st->viewporter, st->surface);
    int x, y;
    scale = cursor_geometry(image, scale, logical, st->viewport != NULL, st->compositor != NULL, &x, &y);
    wl_surface_set_buffer_scale(st->surface, scale);
    commit_buffer(st->surface, st->viewport, buffer, logical, logical, (int[]){ 0, 0, (int)image->width, (int)image->height });
    wl_pointer_set_cursor(p, serial, st->surface, x, y);
}

int wl_poll_prepare(struct wl_display *display, struct pollfd *slot)
{
    if (wl_display_prepare_read(display) < 0) return errno == EAGAIN ? 1 : -1;
    *slot = (struct pollfd){ .fd = wl_display_get_fd(display), .events = POLLIN };
    if (wl_display_flush(display) < 0) {
        if (errno == EAGAIN || errno == EINTR) slot->events |= POLLOUT;
        else return wl_poll_finish(display, 0, -1);
    }
    return 0;
}

int wl_poll_finish(struct wl_display *display, short revents, int poll_result)
{
    if (poll_result > 0 && (revents & (POLLIN | POLLHUP | POLLERR))) return wl_display_read_events(display);
    int error = errno;
    wl_display_cancel_read(display);
    if (revents & POLLNVAL) { errno = EBADF; return -1; }
    errno = error;
    return poll_result < 0 ? -1 : 0;
}

/* wl_pointer and wl_touch events in wayland.xml; call only provided handlers. */
static int seat_input_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                            union wl_argument *a)
{
    (void)msg;
    if (strcmp(wl_proxy_get_class(target), "wl_touch") == 0) {
        const struct wl_touch_listener *l = impl;
        switch (opcode) {
        case 0: l->down(NULL, target, a[0].u, a[1].u, (struct wl_surface *)a[2].o, a[3].i, a[4].f, a[5].f); break;
        case 1: l->up(NULL, target, a[0].u, a[1].u, a[2].i); break;
        case 2: l->motion(NULL, target, a[0].u, a[1].i, a[2].f, a[3].f); break;
        case 4: l->cancel(NULL, target); break;
        }
        return 0;
    }
    const struct wl_pointer_listener *l = impl;
    void *d = wl_proxy_get_user_data(target);
    switch (opcode) {
    case 0: l->enter(d, target, a[0].u, (struct wl_surface *)a[1].o, a[2].f, a[3].f); break;
    case 1: l->leave(d, target, a[0].u, (struct wl_surface *)a[1].o); break;
    case 2: l->motion(d, target, a[0].u, a[1].f, a[2].f); break;
    case 3: l->button(d, target, a[0].u, a[1].u, a[2].u, a[3].u); break;
    case 4: if (l->axis) l->axis(d, target, a[0].u, a[1].u, a[2].f); break;
    case 5: if (l->frame) l->frame(d, target); break;
    case 6: if (l->axis_source) l->axis_source(d, target, a[0].u); break;
    case 7: if (l->axis_stop) l->axis_stop(d, target, a[0].u, a[1].u); break;
    case 8: if (l->axis_discrete) l->axis_discrete(d, target, a[0].u, a[1].i); break;
    case 9: if (l->axis_value120) l->axis_value120(d, target, a[0].u, a[1].i); break;
    }
    return 0;
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct wl_seat_devices *dev = data;
    if (!dev) return;
    if (seat && dev->pointer_listener && (caps & WL_SEAT_CAPABILITY_POINTER) && !dev->pointer) {
        dev->pointer = wl_seat_get_pointer(seat);
        if (dev->pointer) {
            wl_proxy_add_dispatcher((struct wl_proxy *)dev->pointer, seat_input_event, dev->pointer_listener,
                                    dev->pointer_data);
            if (dev->on_pointer_made) dev->on_pointer_made(dev->pointer);
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && dev->pointer) {
        if (dev->on_pointer_lost) dev->on_pointer_lost();
        if (wl_pointer_get_version(dev->pointer) >= WL_POINTER_RELEASE_SINCE_VERSION) wl_pointer_release(dev->pointer);
        else wl_pointer_destroy(dev->pointer);
        dev->pointer = NULL;
    }
    if (seat && (dev->keyboard_event || dev->keyboard_listener) && (caps & WL_SEAT_CAPABILITY_KEYBOARD) && !dev->keyboard) {
        dev->keyboard = wl_seat_get_keyboard(seat);
        if (dev->keyboard) {
            if (dev->keyboard_event)
                wl_proxy_add_dispatcher((struct wl_proxy *)dev->keyboard, dev->keyboard_event, NULL, dev->keyboard_data);
            else wl_keyboard_add_listener(dev->keyboard, dev->keyboard_listener, dev->keyboard_data);
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && dev->keyboard) {
        if (dev->on_keyboard_lost) dev->on_keyboard_lost();
        if (wl_keyboard_get_version(dev->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) wl_keyboard_release(dev->keyboard);
        else wl_keyboard_destroy(dev->keyboard);
        dev->keyboard = NULL;
    }
    if (seat && dev->touch_listener && (caps & WL_SEAT_CAPABILITY_TOUCH) && !dev->touch) {
        dev->touch = wl_seat_get_touch(seat);
        if (dev->touch) wl_proxy_add_dispatcher((struct wl_proxy *)dev->touch, seat_input_event,
                                                 dev->touch_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && dev->touch) {
        if (dev->on_touch_lost) dev->on_touch_lost();
        if (wl_touch_get_version(dev->touch) >= WL_TOUCH_RELEASE_SINCE_VERSION) wl_touch_release(dev->touch);
        else wl_touch_destroy(dev->touch);
        dev->touch = NULL;
    }
}

void wl_seat_devices_clear(struct wl_seat_devices *dev)
{
    seat_capabilities(dev, NULL, 0);
}

static int seat_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                      union wl_argument *a)
{
    (void)impl; (void)msg;
    if (opcode == 0) seat_capabilities(wl_proxy_get_user_data(target), target, a[0].u); /* capabilities */
    return 0;
}

void wl_seat_devices_attach(struct wl_seat_devices *dev, struct wl_seat *seat)
{
    if (dev && seat) wl_proxy_add_dispatcher((struct wl_proxy *)seat, seat_event, NULL, dev);
}

int wl_xkb_keyboard_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                          union wl_argument *a)
{
    struct wl_xkb_keyboard *kb = wl_proxy_get_user_data(target);
    struct wl_xkb_state *xkb = kb ? kb->xkb : NULL;
    (void)impl; (void)msg;
    switch (opcode) {
    case 0: /* keymap; the XKB helper owns the fd even if xkb is NULL */
        wl_xkb_keymap(xkb, a[0].u, a[1].h, a[2].u);
        break;
    case 3: { /* key */
        struct xkb_state *st = xkb ? xkb->st : NULL;
        if (!st || !kb->on_key || a[3].u != WL_KEYBOARD_KEY_STATE_PRESSED) break;
        uint32_t key = a[2].u + 8;
        int mods = wl_xkb_effective_mods(st);
        char utf8[16] = "";
        if (kb->text && !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META)))
            xkb_state_key_get_utf8(st, key, utf8, sizeof utf8);
        kb->on_key(xkb_state_key_get_one_sym(st, key), mods, utf8);
        break;
    }
    case 4: /* modifiers */
        wl_xkb_modifiers(xkb, a[1].u, a[2].u, a[3].u, a[4].u);
        break;
    }
    return 0;
}

struct wl_surface *wl_scaled_surface_create(struct wl_compositor *compositor,
                                            struct wp_fractional_scale_manager_v1 *scale_mgr,
                                            struct wp_viewporter *viewporter, struct wp_fractional_scale_v1 **fscale,
                                            struct wp_viewport **viewport,
                                            const struct wp_fractional_scale_v1_listener *listener, void *data,
                                            int integer_viewport)
{
    *fscale = NULL;
    *viewport = NULL;
    struct wl_surface *surf = compositor ? wl_compositor_create_surface(compositor) : NULL;
    if (!surf || !viewporter) return surf;
    if (scale_mgr) *fscale = wp_fractional_scale_manager_v1_get_fractional_scale(scale_mgr, surf);
    if (*fscale || integer_viewport) *viewport = wp_viewporter_get_viewport(viewporter, surf);
    if (*fscale && !*viewport) {
        wp_fractional_scale_v1_destroy(*fscale);
        *fscale = NULL;
        if (integer_viewport) *viewport = wp_viewporter_get_viewport(viewporter, surf);
    }
    if (*fscale && listener) wp_fractional_scale_v1_add_listener(*fscale, listener, data);
    return surf;
}
#else
typedef int wl_client_not_built;
#endif
