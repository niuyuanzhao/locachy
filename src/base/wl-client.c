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
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>

#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "base.h"
#include "file-io.h"
#include "wl-client.h"
#include "wl-xkb.h"

uint32_t argb_blend(uint32_t dst, uint32_t src)
{
    uint32_t a = src >> 24, out = 0xFF000000u;
    if (a == 255) return src;
    if (a == 0) return dst;
    for (int s = 0; s < 24; s += 8) {
        out |= (((src >> s & 255) * a + (dst >> s & 255) * (255 - a) + 127) / 255) << s;
    }
    return out;
}

int64_t wl_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void wl_noop_pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, int32_t value)
{
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}

/* How far (x, y) lies into a rounded rectangle's corner circle: 0 outside
 * the corners' squares. */
static int corner(int x, int y, int rx, int ry, int rw, int rh, int r, int *dx, int *dy)
{
    *dx = x < rx + r ? rx + r - x : x >= rx + rw - r ? x - (rx + rw - r - 1) : 0;
    *dy = y < ry + r ? ry + r - y : y >= ry + rh - r ? y - (ry + rh - r - 1) : 0;
    return *dx && *dy;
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
    if (w <= 0 || h <= 0) return;
    uint32_t alpha = argb >> 24;
    if (alpha == 0) return;
    int opaque = alpha == 255;
    if (r < 0) r = 0;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (line > 0 && (2 * line >= w || 2 * line >= h)) line = 0;

    if (line > 0) {
        int ir = r > line ? r - line : 0;
        int c = r > line ? r : line;
        int r2 = r * r, ir2 = ir * ir;
        /* Straight top and bottom strips between corners. */
        for (int yy = y; yy < y + line; yy++) {
            put_span(px, W, H, x + c, x + w - c, yy, argb, opaque);
        }
        for (int yy = y + h - line; yy < y + h; yy++) {
            put_span(px, W, H, x + c, x + w - c, yy, argb, opaque);
        }
        /* Straight left and right strips between corners. */
        for (int yy = y + c; yy < y + h - c; yy++) {
            put_span(px, W, H, x, x + line, yy, argb, opaque);
            put_span(px, W, H, x + w - line, x + w, yy, argb, opaque);
        }
        /* Four c x c corner boxes, clipped cleanly to [x, x+w) x [y, y+h). */
        int cxs[2] = { x, x + w - c };
        int cys[2] = { y, y + h - c };
        for (int cyi = 0; cyi < 2; cyi++) {
            int y0 = cys[cyi];
            int y1 = cys[cyi] + c;
            if (cyi == 1 && y0 < y + c) y0 = y + c;
            if (y0 < 0) y0 = 0;
            if (y1 > H) y1 = H;
            for (int cxi = 0; cxi < 2; cxi++) {
                int x0 = cxs[cxi];
                int x1 = cxs[cxi] + c;
                if (cxi == 1 && x0 < x + c) x0 = x + c;
                if (x0 < 0) x0 = 0;
                if (x1 > W) x1 = W;
                for (int yy = y0; yy < y1; yy++) {
                    uint32_t *row = px + (size_t)yy * (size_t)W;
                    for (int xx = x0; xx < x1; xx++) {
                        int dx, dy;
                        if (corner(xx, yy, x, y, w, h, r, &dx, &dy) && dx * dx + dy * dy > r2) continue;
                        int inside = xx >= x + line && xx < x + w - line && yy >= y + line && yy < y + h - line;
                        int idx, idy;
                        if (inside && !(corner(xx, yy, x + line, y + line, w - 2 * line, h - 2 * line, ir, &idx, &idy) &&
                                        idx * idx + idy * idy > ir2)) {
                            continue;
                        }
                        row[xx] = opaque ? argb : argb_blend(row[xx], argb);
                    }
                }
            }
        }
        return;
    }

    int y0 = y < 0 ? 0 : y, y1 = y + h < H ? y + h : H;
    int x0 = x < 0 ? 0 : x, x1 = x + w < W ? x + w : W;
    int r2 = r * r;
    for (int yy = y0; yy < y1; yy++) {
        if (yy >= y + r && yy < y + h - r) {
            put_span(px, W, H, x0, x1, yy, argb, opaque);
            continue;
        }
        uint32_t *row = px + (size_t)yy * (size_t)W;
        for (int xx = x0; xx < x1; xx++) {
            int dx, dy;
            if (corner(xx, yy, x, y, w, h, r, &dx, &dy) && dx * dx + dy * dy > r2) continue;
            row[xx] = opaque ? argb : argb_blend(row[xx], argb);
        }
    }
}

/* Text over whatever is drawn there: rendered white on black, which is then
 * how much of fg covers each pixel. */
void wl_draw_text_over(uint32_t *px, int W, int H, int x, int y, const char *s, uint32_t fg,
                       const struct panel_font *f, int ch, int maxw)
{
    int tw = panel_text_width(s, f);
    uint32_t *mask = tw > 0 && ch > 0 ? calloc((size_t)tw * (size_t)ch, 4) : NULL;
    if (!mask) return;
    panel_text(mask, tw, ch, tw, 0, 0, s, 0xFFFFFFFFu, 0xFF000000u, f);
    uint32_t rgb = fg & 0xFFFFFFu;
    int cut = maxw < tw ? maxw : tw;
    int y0 = y < 0 ? -y : 0, y1 = y + ch > H ? H - y : ch;
    int x0 = x < 0 ? -x : 0, x1 = x + cut > W ? W - x : cut;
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
    if (!shm || w < 1 || h < 1) return NULL;
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    int fd = base_memfd_sealed(label && label[0] ? label : "locachy-shm", size, NULL);
    uint32_t *px = fd < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        if (fd >= 0) close(fd);
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    struct wl_buffer *buffer = pool ? wl_shm_pool_create_buffer(pool, 0, w, h, stride, format) : NULL;
    if (pool) wl_shm_pool_destroy(pool);
    close(fd);
    if (!buffer || !out_px) munmap(px, size);
    if (!buffer) return NULL;
    if (auto_release) wl_buffer_add_listener(buffer, &one_shot_listener, NULL);
    if (out_px) *out_px = px;
    return buffer;
}

static void shm_buf_release(void *data, struct wl_buffer *wl_buffer)
{
    struct wl_shm_buf *s = data;
    (void)wl_buffer;
    if (s) s->busy = 0;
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
    shm_buf_free(&bufs[0]);
    shm_buf_free(&bufs[1]);
}

struct wl_shm_buf *wl_shm_buf_acquire(struct wl_shm *shm, struct wl_shm_buf bufs[2], int w, int h, uint32_t format,
                                      const char *label)
{
    if (!shm || !bufs || w < 1 || h < 1) return NULL;
    struct wl_shm_buf *s = NULL;
    for (int i = 0; i < 2 && !s; i++) {
        if (!bufs[i].busy && bufs[i].buf && bufs[i].w == w && bufs[i].h == h) s = &bufs[i];
    }
    for (int i = 0; i < 2 && !s; i++) {
        if (!bufs[i].busy) s = &bufs[i];
    }
    if (!s) return NULL;
    if (s->buf && s->w == w && s->h == h) return s;
    shm_buf_free(s);
    uint32_t *px;
    struct wl_buffer *buffer = wl_shm_alloc_buffer(shm, w, h, format, label, 0, &px);
    if (!buffer) return NULL;
    s->buf = buffer;
    s->px = px;
    s->size = (size_t)w * (size_t)h * 4;
    s->w = w;
    s->h = h;
    s->busy = 0;
    wl_buffer_add_listener(s->buf, &shm_buf_listener, s);
    return s;
}

void wl_surface_commit_buffer(struct wl_surface *surf, struct wp_viewport *viewport, struct wl_buffer *buf,
                              int lw, int lh, int bw, int bh)
{
    wl_surface_attach(surf, buf, 0, 0);
    if (viewport) wp_viewport_set_destination(viewport, lw, lh);
    wl_surface_damage_buffer(surf, 0, 0, bw, bh);
    wl_surface_commit(surf);
}

void wl_cursor_apply(struct wl_cursor_state *st, struct wl_shm *shm, struct wl_pointer *p, uint32_t serial,
                     uint32_t scale120, const char *const *names)
{
    if (!st || !st->surface || !shm || !p || !names) return;
    int scale = (int)((scale120 + 119) / 120);
    scale = scale < 1 ? 1 : scale > 4 ? 4 : scale;
    const char *env = getenv("XCURSOR_SIZE");
    int size = env ? atoi(env) : 0;
    size = (size > 0 && size <= 128 ? size : 24) * scale;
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
    struct wl_buffer *buffer = wl_cursor_image_get_buffer(image);
    if (!buffer) return;
    if (image->width % scale || image->height % scale) scale = 1;
    wl_surface_set_buffer_scale(st->surface, scale);
    wl_surface_commit_buffer(st->surface, NULL, buffer, 0, 0, (int)image->width, (int)image->height);
    wl_pointer_set_cursor(p, serial, st->surface, (int32_t)image->hotspot_x / scale,
                          (int32_t)image->hotspot_y / scale);
}

void wl_seat_apply_caps(struct wl_seat_devices *dev, struct wl_seat *seat, uint32_t caps)
{
    if (!dev || !seat) return;
    if (dev->pointer_listener && (caps & WL_SEAT_CAPABILITY_POINTER) && !dev->pointer) {
        dev->pointer = wl_seat_get_pointer(seat);
        if (dev->pointer) {
            wl_pointer_add_listener(dev->pointer, dev->pointer_listener, NULL);
            if (dev->on_pointer_made) dev->on_pointer_made(dev->pointer);
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && dev->pointer) {
        if (dev->on_pointer_lost) dev->on_pointer_lost();
        wl_pointer_destroy(dev->pointer);
        dev->pointer = NULL;
    }
    if (dev->keyboard_listener && (caps & WL_SEAT_CAPABILITY_KEYBOARD) && !dev->keyboard) {
        dev->keyboard = wl_seat_get_keyboard(seat);
        if (dev->keyboard) wl_keyboard_add_listener(dev->keyboard, dev->keyboard_listener, dev->keyboard_data);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && dev->keyboard) {
        wl_keyboard_destroy(dev->keyboard);
        dev->keyboard = NULL;
    }
    if (dev->touch_listener && (caps & WL_SEAT_CAPABILITY_TOUCH) && !dev->touch) {
        dev->touch = wl_seat_get_touch(seat);
        if (dev->touch) wl_touch_add_listener(dev->touch, dev->touch_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && dev->touch) {
        wl_touch_destroy(dev->touch);
        dev->touch = NULL;
    }
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    wl_seat_apply_caps(data, seat, caps);
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = { .capabilities = seat_capabilities, .name = seat_name };

void wl_seat_devices_attach(struct wl_seat_devices *dev, struct wl_seat *seat)
{
    if (dev && seat) wl_seat_add_listener(seat, &seat_listener, dev);
}

static void kb_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
    struct wl_xkb_keyboard *kb = data;
    (void)k;
    wl_xkb_keymap(kb ? kb->xkb : NULL, format, fd, size);
}

static void kb_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys)
{ (void)data; (void)k; (void)serial; (void)s; (void)keys; }
static void kb_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{ (void)data; (void)k; (void)serial; (void)s; }

static void kb_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
    struct wl_xkb_keyboard *kb = data;
    (void)k; (void)serial; (void)time;
    if (kb && kb->on_key) kb->on_key(kb->ctx, key, state);
}

static void kb_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat,
                         uint32_t lock, uint32_t group)
{
    struct wl_xkb_keyboard *kb = data;
    (void)k; (void)serial;
    wl_xkb_modifiers(kb ? kb->xkb : NULL, dep, lat, lock, group);
}

static void kb_repeat(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay)
{ (void)data; (void)k; (void)rate; (void)delay; }

const struct wl_keyboard_listener wl_xkb_keyboard_listener = {
    kb_keymap, kb_enter, kb_leave, kb_key, kb_modifiers, kb_repeat,
};

struct wl_surface *wl_scaled_surface_create(struct wl_compositor *compositor,
                                            struct wp_fractional_scale_manager_v1 *scale_mgr,
                                            struct wp_viewporter *viewporter, struct wp_fractional_scale_v1 **fscale,
                                            struct wp_viewport **viewport,
                                            const struct wp_fractional_scale_v1_listener *listener, void *data)
{
    *fscale = NULL;
    *viewport = NULL;
    struct wl_surface *surf = compositor ? wl_compositor_create_surface(compositor) : NULL;
    if (!surf || !scale_mgr || !viewporter) return surf;
    *fscale = wp_fractional_scale_manager_v1_get_fractional_scale(scale_mgr, surf);
    *viewport = wp_viewporter_get_viewport(viewporter, surf);
    if (!*fscale || !*viewport) {
        if (*fscale) wp_fractional_scale_v1_destroy(*fscale);
        if (*viewport) wp_viewport_destroy(*viewport);
        *fscale = NULL;
        *viewport = NULL;
    } else if (listener) {
        wp_fractional_scale_v1_add_listener(*fscale, listener, data);
    }
    return surf;
}
#else
typedef int wl_client_not_built;
#endif
