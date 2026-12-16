/*
 * Pictures of screens and windows for the overlay clients (locachy-overview,
 * locachy-shot): the ext-image-copy-capture-v1 session and its frames in
 * wl_shm, and the ext-foreign-toplevel-list windows they are asked for by
 * (wl-capture.h).
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#ifdef CONFIG_WAYLAND
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "base.h"
#include "monitor-layout.h"
#include "wl-capture.h"
#include "wl-client.h"

void wl_image_free(struct wl_image *im)
{
    free(im->px);
    im->px = NULL;
    im->w = im->h = 0;
}

struct image_sample { int first, end; unsigned frac; };

static struct image_sample image_sample_at(int p, int src, int dst, enum wl_image_filter filter)
{
    if (filter == WL_IMAGE_BILINEAR) {
        /* Pixel centres, with Overview's 8-bit weights. Divide before the
         * shift so even the product of two full dimensions fits in int64_t. */
        int64_t n = ((int64_t)2 * p + 1) * src - dst, d = (int64_t)2 * dst;
        if (n <= 0) return (struct image_sample){ 0, src > 1, 0 };
        int first = (int)(n / d);
        if (first >= src - 1) return (struct image_sample){ src - 1, src - 1, 0 };
        return (struct image_sample){ first, first + 1, (unsigned)(n % d * 256 / d) };
    }
    int first = (int)((int64_t)p * src / dst);
    int end = filter == WL_IMAGE_SAMPLED_BOX ? (int)(((int64_t)p + 1) * src / dst) : first;
    return (struct image_sample){ first, end, 0 };
}

static uint32_t image_filtered(const uint32_t *src, int stride, struct image_sample x, struct image_sample y,
                               enum wl_image_filter filter)
{
    const uint32_t *row = src + (size_t)y.first * stride;
    if (filter == WL_IMAGE_NEAREST) return row[x.first];
    if (filter == WL_IMAGE_BILINEAR) {
        const uint32_t *next = src + (size_t)y.end * stride;
        uint32_t pixel = 0xFF000000u;
        for (int shift = 0; shift < 24; shift += 8) {
            unsigned a = ((row[x.first] >> shift & 255) * (256 - x.frac) +
                          (row[x.end] >> shift & 255) * x.frac) >> 8;
            unsigned b = ((next[x.first] >> shift & 255) * (256 - x.frac) +
                          (next[x.end] >> shift & 255) * x.frac) >> 8;
            pixel |= ((a * (256 - y.frac) + b * y.frac + 128) >> 8) << shift;
        }
        return pixel;
    }
    int dx = x.end - x.first, dy = y.end - y.first;
    unsigned r = 0, g = 0, b = 0, n = 0;
    /* Sample at most a small grid, even across a very large footprint. */
    for (int64_t sy = 0; sy < (dy > 0 ? dy : 1); sy += 1 + dy / 4) {
        for (int64_t sx = 0; sx < (dx > 0 ? dx : 1); sx += 1 + dx / 4) {
            uint32_t p = row[(size_t)sy * stride + x.first + (size_t)sx];
            r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255; n++;
        }
    }
    return 0xFF000000u | (r / n) << 16 | (g / n) << 8 | b / n;
}

int wl_image_blit(const struct wl_image *src, uint32_t *dst, int dst_w, int dst_h, int dst_stride,
                  const struct wl_blit *b)
{
    if (!src || !src->px || !dst || !b || b->sx < 0 || b->sy < 0 || b->sw < 1 || b->sh < 1 ||
        (int64_t)b->sx + b->sw > src->w || (int64_t)b->sy + b->sh > src->h ||
        b->dw < 1 || b->dh < 1 || dst_w < 1 || dst_h < 1 || dst_stride < dst_w ||
        (size_t)src->w > SIZE_MAX / sizeof *src->px / (size_t)src->h ||
        (size_t)dst_stride > SIZE_MAX / sizeof *dst / (size_t)dst_h ||
        b->filter < WL_IMAGE_NEAREST || b->filter > WL_IMAGE_BILINEAR || b->alpha > 255) return -1;
    int64_t x0 = b->dx, y0 = b->dy, x1 = x0 + b->dw, y1 = y0 + b->dh;
    if (b->flags & WL_BLIT_CLIP) {
        if (x0 < b->clip_x) x0 = b->clip_x;
        if (y0 < b->clip_y) y0 = b->clip_y;
        if (x1 > (int64_t)b->clip_x + b->clip_w) x1 = (int64_t)b->clip_x + b->clip_w;
        if (y1 > (int64_t)b->clip_y + b->clip_h) y1 = (int64_t)b->clip_y + b->clip_h;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > dst_w) x1 = dst_w;
    if (y1 > dst_h) y1 = dst_h;
    if (!b->alpha || x1 <= x0 || y1 <= y0) return 0;
    const uint32_t *in = src->px + (size_t)b->sy * src->w + b->sx;
    int copy = b->alpha == 255 && !(b->flags & WL_BLIT_OPAQUE) && b->filter == WL_IMAGE_NEAREST &&
        b->sw == b->dw && b->sh == b->dh;
    for (int y = (int)y0; y < y1; y++) {
        uint32_t *out = dst + (size_t)y * dst_stride;
        if (copy) {
            memcpy(out + x0, in + (size_t)(y - b->dy) * src->w + (x0 - b->dx), (size_t)(x1 - x0) * sizeof *out);
            continue;
        }
        struct image_sample sy = image_sample_at(y - b->dy, b->sh, b->dh, b->filter);
        for (int x = (int)x0; x < x1; x++) {
            struct image_sample sx = image_sample_at(x - b->dx, b->sw, b->dw, b->filter);
            uint32_t p = image_filtered(in, src->w, sx, sy, b->filter);
            if (b->alpha < 255) p = argb_blend(out[x], (b->alpha << 24) | (p & 0xFFFFFFu));
            else if (b->flags & WL_BLIT_OPAQUE) p |= 0xFF000000u;
            out[x] = p;
        }
    }
    return 0;
}

int wl_image_resize(const struct wl_image *src, struct wl_image *dst, int w, int h, enum wl_image_filter filter)
{
    if (dst->px && dst->w == w && dst->h == h) return 0;
    wl_image_free(dst);
    if (w < 1 || h < 1 || !src->px || src->w < 1 || src->h < 1 || (size_t)w > SIZE_MAX / 4 / (size_t)h)
        return -1;
    if (!(dst->px = malloc((size_t)w * h * 4))) return -1;
    const struct wl_blit b = {
        .sw = src->w, .sh = src->h, .dw = w, .dh = h, .filter = filter, .alpha = 255,
        .flags = w == src->w && h == src->h ? 0 : WL_BLIT_OPAQUE,
    };
    if (wl_image_blit(src, dst->px, w, h, w, &b) < 0) {
        wl_image_free(dst);
        return -1;
    }
    dst->w = w;
    dst->h = h;
    return 0;
}

int wl_image_from_shm(const uint32_t *src, int w, int h, int stride, uint32_t format, uint32_t transform,
                      struct wl_image *dst, int *resized)
{
    if (!src || !dst || w < 1 || h < 1 || stride < w || transform > 3 ||
        (size_t)w > SIZE_MAX / sizeof *dst->px / (size_t)h) {
        if (dst) wl_image_free(dst);
        if (resized) *resized = 0;
        return -1;
    }
    unsigned t = transform;
    int swapped = (t & 1u) != 0;
    int dw = swapped ? h : w, dh = swapped ? w : h;
    int changed = dst->w != dw || dst->h != dh;
    if (!dst->px || changed) {
        free(dst->px);
        dst->px = malloc((size_t)dw * (size_t)dh * sizeof *dst->px);
    }
    if (!dst->px) {
        dst->w = dst->h = 0;
        if (resized) *resized = changed;
        return -1;
    }
    dst->w = dw;
    dst->h = dh;
    if (resized) *resized = changed;
    int bgr = format == WL_SHM_FORMAT_XBGR8888 || format == WL_SHM_FORMAT_ABGR8888;
    /* The compositor draws through the inverse output transform. Use its
     * origin and axis steps rather than reapplying the transform per pixel. */
    int ox = 0, oy = 0, xx = 1, xy = 0, yx = 0, yy = 1;
    monitor_transform_pixel((int)t, 1, dw, dh, &ox, &oy);
    monitor_transform_pixel((int)t, 1, dw, dh, &xx, &xy);
    monitor_transform_pixel((int)t, 1, dw, dh, &yx, &yy);
    int64_t col_step = xx - ox + (int64_t)(xy - oy) * stride;
    int64_t row_step = yx - ox + (int64_t)(yy - oy) * stride;
    int64_t offset = ox + (int64_t)oy * stride;
    for (int dy = 0; dy < dh; dy++, offset += row_step) {
        uint32_t *out = dst->px + (size_t)dy * (size_t)dw;
        for (int dx = 0; dx < dw; dx++) {
            uint32_t p = src[(size_t)(offset + dx * col_step)];
            out[dx] = bgr ? (0xFF000000u | (p & 0x0000FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu))
                          : (p | 0xFF000000u);
        }
    }
    return 0;
}

static void buffer_free(struct wl_capture *c)
{
    if (c->buffer) wl_buffer_destroy(c->buffer);
    if (c->px) munmap(c->px, (size_t)c->bw * (size_t)c->bh * 4);
    c->buffer = NULL;
    c->px = NULL;
}

void wl_capture_free(struct wl_capture *c)
{
    if (c->frame) ext_image_copy_capture_frame_v1_destroy(c->frame);
    if (c->session) ext_image_copy_capture_session_v1_destroy(c->session);
    c->frame = NULL;
    c->session = NULL;
    buffer_free(c);
}

static void frame_transform(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t t)
{
    struct wl_capture *c = data;
    (void)f;
    c->transform = t;
}
static void frame_damage(void *data, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w,
                         int32_t h)
{ (void)data; (void)f; (void)x; (void)y; (void)w; (void)h; }
static void frame_time(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t hi, uint32_t lo, uint32_t ns)
{ (void)data; (void)f; (void)hi; (void)lo; (void)ns; }

static void frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *f)
{
    struct wl_capture *c = data;
    int resized = 0;
    if (wl_image_from_shm(c->px, c->bw, c->bh, c->bw, c->bformat, c->transform, c->into, &resized) < 0)
        say("%s: cannot unpack the frame (%dx%d, transform %u: only 0..3; or no memory)",
            c->ops ? c->ops->tag : "capture", c->bw, c->bh, c->transform);
    ext_image_copy_capture_frame_v1_destroy(f);
    c->frame = NULL;
    c->done = 1;
    if (!c->live) wl_capture_free(c);
    if (c->ops && c->ops->ready) c->ops->ready(c, resized);
}

static void give_up(struct wl_capture *c)
{
    c->done = 1;
    c->next_at = 0;
    wl_capture_free(c);
    if (c->ops && c->ops->failed) c->ops->failed(c);
}

static void frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason)
{
    struct wl_capture *c = data;
    if (c->live && reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
        ext_image_copy_capture_frame_v1_destroy(f);
        c->frame = NULL;
        c->next_at = 0;
        wl_capture_next_frame(c); /* the window's size changed: a buffer of the new size */
        return;
    }
    if (reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) {
        say("%s: a capture failed (%u)", c->ops ? c->ops->tag : "capture", reason);
    }
    give_up(c);
}

static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    frame_transform, frame_damage, frame_time, frame_ready, frame_failed,
};

static void session_size(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h)
{
    struct wl_capture *c = data;
    (void)s;
    c->w = (int)w;
    c->h = (int)h;
}

static void session_shm_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t format)
{
    struct wl_capture *c = data;
    (void)s;
    /* Lowest preference first; zero means no supported SHM format. */
    static const uint32_t formats[] = {
        WL_SHM_FORMAT_ABGR8888, WL_SHM_FORMAT_XBGR8888, WL_SHM_FORMAT_ARGB8888, WL_SHM_FORMAT_XRGB8888,
    };
    c->offered = format;
    for (int i = c->pending_rank; i < (int)(sizeof formats / sizeof *formats); i++) {
        if (formats[i] != format) continue;
        c->pending_rank = i + 1;
        c->pending = format;
        break;
    }
}

static void session_dmabuf_device(void *data, struct ext_image_copy_capture_session_v1 *s, struct wl_array *d)
{ (void)data; (void)s; (void)d; }
static void session_dmabuf_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t f,
                                  struct wl_array *m)
{ (void)data; (void)s; (void)f; (void)m; }

/* No frame can be asked for: done, and the program told. */
void wl_capture_next_frame(struct wl_capture *c)
{
    if (!c->session) return;
    int fresh = !c->buffer || c->bw != c->w || c->bh != c->h || c->bformat != c->format;
    if (fresh) {
        buffer_free(c);
        const char *label = c->ops && c->ops->tag ? c->ops->tag : "locachy-capture";
        c->buffer = c->rank ? wl_shm_alloc_buffer(c->shm, c->w, c->h, c->format, label, 0, &c->px) : NULL;
        if (!c->buffer) {
            give_up(c);
            return;
        }
        c->bw = c->w;
        c->bh = c->h;
        c->bformat = c->format;
    }
    c->transform = WL_OUTPUT_TRANSFORM_NORMAL;
    c->frame = ext_image_copy_capture_session_v1_create_frame(c->session);
    if (!c->frame) {
        give_up(c);
        return;
    }
    ext_image_copy_capture_frame_v1_add_listener(c->frame, &frame_listener, c);
    ext_image_copy_capture_frame_v1_attach_buffer(c->frame, c->buffer);
    if (fresh) ext_image_copy_capture_frame_v1_damage_buffer(c->frame, 0, 0, c->w, c->h);
    ext_image_copy_capture_frame_v1_capture(c->frame); /* the compositor adds what changed since */
}

/* Its size and formats known (again after a change, which fails a frame
 * under way): the first frame. */
static void session_done(void *data, struct ext_image_copy_capture_session_v1 *s)
{
    struct wl_capture *c = data;
    (void)s;
    c->rank = c->pending_rank;
    c->format = c->pending;
    c->pending_rank = 0;
    if (!c->rank) {
        say("%s: no picture format it reads (the compositor offers 0x%08x)", c->ops ? c->ops->tag : "capture",
            c->offered);
    }
    if (!c->frame && !c->buffer) wl_capture_next_frame(c);
}

static void session_stopped(void *data, struct ext_image_copy_capture_session_v1 *s)
{
    struct wl_capture *c = data;
    (void)s;
    c->done = 1;
    wl_capture_free(c);
}

static const struct ext_image_copy_capture_session_v1_listener session_listener = {
    session_size, session_shm_format, session_dmabuf_device, session_dmabuf_format, session_done, session_stopped,
};

void wl_capture_start(struct wl_capture *c, struct ext_image_copy_capture_manager_v1 *copier, struct wl_shm *shm,
                      struct ext_image_capture_source_v1 *source, struct wl_image *into, int live, void *ctx,
                      const struct wl_capture_ops *ops)
{
    memset(c, 0, sizeof *c);
    c->into = into;
    c->live = live;
    c->ctx = ctx;
    c->ops = ops;
    c->shm = shm;
    if (source && copier) c->session = ext_image_copy_capture_manager_v1_create_session(copier, source, 0);
    if (source) ext_image_capture_source_v1_destroy(source); /* the session keeps what it needs */
    if (c->session) ext_image_copy_capture_session_v1_add_listener(c->session, &session_listener, c);
    else c->done = 1;
}

/* The windows a picture is asked for by: ext-foreign-toplevel-list's, each
 * the twin of a wlr-foreign-toplevel window. */

static void listed_noop(void *data, struct ext_foreign_toplevel_handle_v1 *h) { (void)data; (void)h; }

static void listed_title(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *t)
{
    struct wl_listed *e = data;
    (void)h;
    base_copy_z(e->title, sizeof e->title, t);
}

static void listed_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *id)
{
    struct wl_listed *e = data;
    (void)h;
    base_copy_z(e->app_id, sizeof e->app_id, id);
}

static void listed_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *id)
{ (void)data; (void)h; (void)id; }

static const struct ext_foreign_toplevel_handle_v1_listener listed_listener = {
    listed_noop, listed_noop, listed_title, listed_app_id, listed_identifier,
};

static void list_toplevel(void *data, struct ext_foreign_toplevel_list_v1 *list,
                          struct ext_foreign_toplevel_handle_v1 *h)
{
    struct wl_listed_list *l = data;
    (void)list;
    struct wl_listed *e = wl_node_listen(&l->first, sizeof *e, offsetof(struct wl_listed, next), 0, h, &listed_listener);
    if (e) e->handle = h;
    else ext_foreign_toplevel_handle_v1_destroy(h);
}

static void list_finished(void *data, struct ext_foreign_toplevel_list_v1 *list) { (void)data; (void)list; }

static const struct ext_foreign_toplevel_list_v1_listener list_listener = { list_toplevel, list_finished };

int wl_listed_bind(struct wl_listed_list *l, struct wl_registry *r, uint32_t name, const char *iface)
{
    return wl_bind_once(r, name, iface, 1, &ext_foreign_toplevel_list_v1_interface, 1, &l->list, &list_listener, l);
}

void wl_toplevel_pair(struct wl_listed_list *l, struct wl_toplevel *first, wl_toplevel_next_fn next)
{
    for (int loose = 0; loose < 2; loose++) {
        for (struct wl_toplevel *t = first; t; t = next(t)) {
            if (t->listed) continue;
            for (struct wl_listed *e = l->first; e; e = e->next) {
                if (e->paired || strcmp(e->app_id, t->app_id) || (!loose && strcmp(e->title, t->title))) continue;
                e->paired = 1;
                t->listed = e;
                break;
            }
        }
    }
}

#else
typedef int wl_capture_not_built;
#endif
