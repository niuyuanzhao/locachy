/*
 * Pictures of screens and windows for the overlay clients (locachy-overview,
 * locachy-shot) and the extended display's sender: the
 * ext-image-copy-capture-v1 session and its frames in wl_shm or, for the
 * sender, in dma-bufs, and the ext-foreign-toplevel-list windows they are asked
 * for by (wl-capture.h).
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#ifdef CONFIG_WAYLAND
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wayland-client.h>
#include <drm/drm_fourcc.h>
#ifdef CONFIG_GBM
#include <fcntl.h>
#include <gbm.h>
#endif

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "base.h"
#include "file-io.h"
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
        const uint32_t *row = in + (size_t)sy.first * src->w;
        const uint32_t *next = in + (size_t)sy.end * src->w;
        int dy = sy.end - sy.first;
        for (int x = (int)x0; x < x1; x++) {
            struct image_sample sx = image_sample_at(x - b->dx, b->sw, b->dw, b->filter);
            uint32_t p;
            if (b->filter == WL_IMAGE_NEAREST) {
                p = row[sx.first];
            } else if (b->filter == WL_IMAGE_BILINEAR) {
                p = 0xFF000000u;
                for (int shift = 0; shift < 24; shift += 8) {
                    unsigned a = ((row[sx.first] >> shift & 255) * (256 - sx.frac) +
                                  (row[sx.end] >> shift & 255) * sx.frac) >> 8;
                    unsigned bv = ((next[sx.first] >> shift & 255) * (256 - sx.frac) +
                                   (next[sx.end] >> shift & 255) * sx.frac) >> 8;
                    p |= ((a * (256 - sy.frac) + bv * sy.frac + 128) >> 8) << shift;
                }
            } else {
                int dx = sx.end - sx.first;
                unsigned rv = 0, gv = 0, bv = 0, n = 0;
                for (int64_t ky = 0; ky < (dy > 0 ? dy : 1); ky += 1 + dy / 4)
                    for (int64_t kx = 0; kx < (dx > 0 ? dx : 1); kx += 1 + dx / 4) {
                        uint32_t sp = row[(size_t)ky * src->w + sx.first + (size_t)kx];
                        rv += sp >> 16 & 255; gv += sp >> 8 & 255; bv += sp & 255; n++;
                    }
                p = 0xFF000000u | (rv / n) << 16 | (gv / n) << 8 | bv / n;
            }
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

/* The formats read here, the one liked least first; bgr: red is the lowest byte.
 * wl_shm names them as DRM does, but for the last two. */
static const struct layout { uint32_t shm, drm; int bgr; } layouts[] = {
    { WL_SHM_FORMAT_RGB888, DRM_FORMAT_RGB888, 0 }, { WL_SHM_FORMAT_BGR888, DRM_FORMAT_BGR888, 1 },
    { WL_SHM_FORMAT_ABGR8888, DRM_FORMAT_ABGR8888, 1 }, { WL_SHM_FORMAT_XBGR8888, DRM_FORMAT_XBGR8888, 1 },
    { WL_SHM_FORMAT_ARGB8888, DRM_FORMAT_ARGB8888, 0 }, { WL_SHM_FORMAT_XRGB8888, DRM_FORMAT_XRGB8888, 0 },
};
enum { LAYOUTS = sizeof layouts / sizeof *layouts, FIRST_32BIT = 2 };

/* The rank of a format: its place in layouts, from 1; 0: not read here. */
static int layout_rank(uint32_t format, int drm)
{
    int i = LAYOUTS;
    while (i > 0 && (drm ? layouts[i - 1].drm : layouts[i - 1].shm) != format) i--;
    return i;
}

int wl_image_from_shm(const void *src, int w, int h, int stride, uint32_t format, uint32_t transform,
                      struct wl_image *dst, int *resized)
{
    const int rank = layout_rank(format, 0);
    if (!src || !dst || !rank || w < 1 || h < 1 || stride < w || transform > 3 ||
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
    const int bytes = wl_shm_format_bytes(format), bgr = layouts[rank - 1].bgr, red = bgr ? 0 : 2;
    /* The compositor draws through the inverse output transform. Use its
     * origin and axis steps (in bytes) rather than reapplying the transform per pixel. */
    int ox = 0, oy = 0, xx = 1, xy = 0, yx = 0, yy = 1;
    monitor_transform_pixel((int)t, 1, dw, dh, &ox, &oy);
    monitor_transform_pixel((int)t, 1, dw, dh, &xx, &xy);
    monitor_transform_pixel((int)t, 1, dw, dh, &yx, &yy);
    int64_t col_step = (xx - ox + (int64_t)(xy - oy) * stride) * bytes;
    int64_t row_step = (yx - ox + (int64_t)(yy - oy) * stride) * bytes;
    int64_t offset = (ox + (int64_t)oy * stride) * bytes;
    for (int dy = 0; dy < dh; dy++, offset += row_step) {
        uint32_t *out = dst->px + (size_t)dy * (size_t)dw;
        const uint8_t *row = (const uint8_t *)src + offset;
        if (!bgr && bytes == 4 && col_step == 4) { /* an upright XRGB picture: the usual one, and a live capture has many */
            const uint32_t *in = (const uint32_t *)row;
            for (int dx = 0; dx < dw; dx++) out[dx] = in[dx] | 0xFF000000u;
            continue;
        }
        for (int dx = 0; dx < dw; dx++) {
            const uint8_t *p = row + dx * col_step;
            out[dx] = 0xFF000000u | (uint32_t)p[red] << 16 | (uint32_t)p[1] << 8 | p[2 - red];
        }
    }
    return 0;
}

/* The box around box and another one; one without width is empty. */
static void box_add(int box[4], int x0, int y0, int x1, int y1)
{
    if (x1 <= x0 || y1 <= y0) return;
    int empty = box[2] <= box[0];
    if (empty || x0 < box[0]) box[0] = x0;
    if (empty || y0 < box[1]) box[1] = y0;
    if (empty || x1 > box[2]) box[2] = x1;
    if (empty || y1 > box[3]) box[3] = y1;
}

static size_t shm_size(const struct wl_capture_buffer *b)
{
    return (size_t)b->w * (size_t)b->h * (size_t)wl_shm_format_bytes(b->format);
}

static void buffer_free(struct wl_capture *c, struct wl_capture_buffer *b)
{
    if (c->newest == &b->picture) c->newest = NULL;
    if (b->buffer) wl_buffer_destroy(b->buffer);
    if (b->mem) munmap(b->mem, shm_size(b) + b->padding);
    for (int i = 0; i < b->picture.planes; i++) base_close(b->picture.fd[i]);
    wl_image_free(&b->upright);
    memset(b, 0, sizeof *b);
}

/* The session and what is under way gone, and the buffers: with held, also
 * those somebody holds; else they go as they are released. */
static void session_end(struct wl_capture *c, int held)
{
    /* Its answer makes an object here (created's wl_buffer), which libwayland does
     * not note for a proxy that is gone: the next such number would end the
     * connection. So it stays until then, nobody's (params_event). */
    if (c->params) wl_proxy_set_user_data((struct wl_proxy *)c->params, NULL);
    if (c->frame) ext_image_copy_capture_frame_v1_destroy(c->frame);
    if (c->session) ext_image_copy_capture_session_v1_destroy(c->session);
    c->params = NULL;
    c->frame = NULL;
    c->session = NULL;
    c->writing = NULL;
    for (int i = 0; i < WL_CAPTURE_BUFFERS; i++) if (held || !c->buffers[i].holds) buffer_free(c, &c->buffers[i]);
    free(c->modifiers);
    c->modifiers = NULL;
    c->nmodifiers = 0;
}

void wl_capture_free(struct wl_capture *c)
{
    session_end(c, 1);
}

static void give_up(struct wl_capture *c)
{
    c->done = 1;
    c->next_at = 0;
    session_end(c, 0);
    if (c->ops->failed) c->ops->failed(c);
}

/* No dma-bufs in this capture from here on, but wl_shm. */
static void to_memory(struct wl_capture *c, const char *why, int error)
{
    static int said;
    if (!said++) say("%s: the pictures go through memory: %s%s%s", c->ops->tag, why, error ? ": " : "",
                     error ? strerror(error) : "");
    c->make = NULL;
    c->device = 0;
}

int wl_dmabuf_node(dev_t device, char *path, size_t size)
{
    /* The kernel's name of the device, below the bus device it is on (drm_sysfs.c). */
    char link[64], target[PATH_MAX];
    snprintf(link, sizeof link, "/sys/dev/char/%u:%u", major(device), minor(device));
    ssize_t n = readlink(link, target, sizeof target - 1);
    if (n < 0) return -1;
    target[n] = '\0';
    const char *name = strrchr(target, '/');
    int len = snprintf(path, size, "/dev/dri/%s", name ? name + 1 : target);
    if (len > 0 && (size_t)len < size) return 0;
    errno = ENAMETOOLONG;
    return -1;
}

static int capture_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                         union wl_argument *a);

/* Whether b is a buffer for the session as it is now. */
static int fits(const struct wl_capture *c, const struct wl_capture_buffer *b)
{
    return b->buffer && b->w == c->w && b->h == c->h &&
           (c->make ? b->picture.planes && b->picture.format == c->drm_format
                    : !b->picture.planes && b->format == c->format);
}

/* The frame into b, of which the compositor writes what changed since b was
 * written, and what will have changed since the frame before (its own damage). */
static void capture_into(struct wl_capture *c, struct wl_capture_buffer *b)
{
    c->transform = WL_OUTPUT_TRANSFORM_NORMAL;
    memset(c->changed, 0, sizeof c->changed);
    c->frame = ext_image_copy_capture_session_v1_create_frame(c->session);
    if (!c->frame) {
        give_up(c);
        return;
    }
    c->writing = b;
    wl_proxy_add_dispatcher((struct wl_proxy *)c->frame, capture_event, c, c);
    ext_image_copy_capture_frame_v1_attach_buffer(c->frame, b->buffer);
    int x = b->damage[0] > 0 ? b->damage[0] : 0, y = b->damage[1] > 0 ? b->damage[1] : 0;
    int right = b->damage[2] < b->w ? b->damage[2] : b->w, bottom = b->damage[3] < b->h ? b->damage[3] : b->h;
    if (right > x && bottom > y) ext_image_copy_capture_frame_v1_damage_buffer(c->frame, x, y, right - x, bottom - y);
    ext_image_copy_capture_frame_v1_capture(c->frame);
}

/* A buffer of the session's size in b: 1, 0 once the compositor has taken it, -1 none. */
static int buffer_make(struct wl_capture *c, struct wl_capture_buffer *b)
{
    static uint32_t serial;
    buffer_free(c, b);
    b->w = c->w;
    b->h = c->h;
    b->damage[2] = c->w;
    b->damage[3] = c->h;
    b->picture = (struct wl_dmabuf){ .w = c->w, .h = c->h, .serial = ++serial };
    if (c->make) {
        errno = 0;
        const char *why = c->make(c, b);
        if (!why) return 0;
        to_memory(c, why, errno);
        return buffer_make(c, b);
    }
    b->format = c->format;
    uint32_t *px = NULL;
    b->buffer = c->rank ? wl_shm_alloc_buffer(c->shm, c->w, c->h, c->format, c->ops->tag, 0, &px) : NULL;
    if (!b->buffer) return -1;
    b->mem = px;
    /* A page of nothing after it: vector code reads some bytes past the last
     * pixel (libswscale: 16), and the picture may end where its last page does. */
    const size_t size = shm_size(b), page = (size_t)sysconf(_SC_PAGESIZE);
    void *area = mmap(NULL, size + page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return -1;
    if (mremap(px, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, area) == MAP_FAILED) {
        munmap(area, size + page);
        return -1;
    }
    b->mem = area;
    b->padding = page;
    return 1;
}

void wl_capture_next_frame(struct wl_capture *c)
{
    if (!c->session || !c->known || c->frame || c->params) return; /* not known: the first frame comes by itself then */
    struct wl_capture_buffer *b = NULL;
    for (int i = 0; i < (c->into ? 1 : WL_CAPTURE_BUFFERS) && !(b && fits(c, b)); i++)
        if (!c->buffers[i].holds && (!b || fits(c, &c->buffers[i]))) b = &c->buffers[i];
    c->waiting = !b;
    if (!b) return;
    int made = fits(c, b) ? 1 : buffer_make(c, b);
    if (made > 0) capture_into(c, b);
    else if (made < 0) give_up(c); /* No frame can be asked for: done, and the program told. */
    else c->writing = b;
}

void wl_capture_hold(const struct wl_dmabuf *picture)
{
    ((struct wl_capture_buffer *)picture)->holds++;
}

void wl_capture_release(struct wl_capture *c, const struct wl_dmabuf *picture)
{
    struct wl_capture_buffer *b = (struct wl_capture_buffer *)picture;
    if (!b || !b->holds || --b->holds) return;
    if (!c->session) buffer_free(c, b);
    else if (c->waiting) wl_capture_next_frame(c);
}

/* A frame is in b. */
static void frame_ready(struct wl_capture *c, struct wl_capture_buffer *b)
{
    int resized = 0;
    for (int i = 0; i < WL_CAPTURE_BUFFERS; i++)
        if (c->buffers[i].buffer) box_add(c->buffers[i].damage, c->changed[0], c->changed[1], c->changed[2], c->changed[3]);
    memset(b->damage, 0, sizeof b->damage);
    if (b->picture.planes && c->transform) {
        /* Neither the encoders' import nor their scaler turns a picture. */
        to_memory(c, "the screen is turned", 0);
        wl_capture_next_frame(c);
        return;
    }
    struct wl_image *into = c->into ? c->into : c->transform ? &b->upright : NULL;
    int bad = into && wl_image_from_shm(b->mem, b->w, b->h, b->w, b->format, c->transform, into, &resized) < 0;
    if (bad)
        say("%s: cannot unpack the frame (%dx%d, transform %u: only 0..3; or no memory)",
            c->ops->tag, b->w, b->h, c->transform);
    if (!c->into) {
        if (bad) {
            give_up(c);
            return;
        }
        struct wl_dmabuf *p = &b->picture;
        if (into) {
            p->w = into->w;
            p->h = into->h;
            p->format = DRM_FORMAT_XRGB8888;
            p->px = into->px;
            p->stride = into->w * 4;
        } else if (!p->planes) {
            p->w = b->w;
            p->h = b->h;
            p->format = layouts[layout_rank(b->format, 0) - 1].drm;
            p->px = b->mem;
            p->stride = b->w * wl_shm_format_bytes(b->format);
        }
        c->newest = p;
    }
    c->done = 1;
    if (!c->live) wl_capture_free(c);
    if (c->ops->ready) c->ops->ready(c, resized);
}

/* No frame came into b. */
static void frame_failed(struct wl_capture *c, struct wl_capture_buffer *b, uint32_t reason)
{
    int constraints = reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS;
    b->damage[0] = b->damage[1] = 0;
    b->damage[2] = b->w;
    b->damage[3] = b->h;
    if (reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED && b->picture.planes && fits(c, b))
        to_memory(c, constraints ? "the compositor no longer takes its buffer" : "the compositor cannot draw into its buffer", 0);
    else if (!(c->live && constraints)) {
        if (reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED)
            say("%s: a capture failed (%u)", c->ops->tag, reason);
        give_up(c);
        return;
    }
    c->next_at = 0;
    wl_capture_next_frame(c); /* in memory, or the window's size changed: a buffer of the new size */
}

/* Its size and formats known (again after a change, which fails a frame
 * under way): the first frame. */
static int capture_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                         union wl_argument *a)
{
    struct wl_capture *c = wl_proxy_get_user_data(target);
    (void)msg;
    if (impl) {
        if (opcode == 0) c->transform = a[0].u;
        else if (opcode == 1) {
            int64_t right = (int64_t)a[0].i + a[2].i, bottom = (int64_t)a[1].i + a[3].i;
            box_add(c->changed, a[0].i, a[1].i, right < c->w ? (int)right : c->w, bottom < c->h ? (int)bottom : c->h);
        }
        else if (opcode == 2) c->at_ms = (int64_t)((uint64_t)a[0].u << 32 | a[1].u) * 1000 + a[2].u / 1000000;
        else if (opcode == 3 || opcode == 4) { /* ready, failed */
            struct wl_capture_buffer *b = c->writing;
            ext_image_copy_capture_frame_v1_destroy(target);
            c->frame = NULL;
            c->writing = NULL;
            if (opcode == 3) frame_ready(c, b);
            else frame_failed(c, b, a[0].u);
        }
    } else if (opcode == 0) {
        c->w = (int)a[0].u;
        c->h = (int)a[1].u;
    } else if (opcode == 1) {
        c->pending.offered = a[0].u;
        int rank = layout_rank(a[0].u, 0);
        if (rank > c->pending.rank) {
            c->pending.rank = rank;
            c->pending.format = a[0].u;
        }
    } else if (opcode == 2) { /* dmabuf_device: a dev_t */
        if (a[0].a->size == sizeof c->pending.device) memcpy(&c->pending.device, a[0].a->data, sizeof c->pending.device);
    } else if (opcode == 3) { /* dmabuf_format and its modifiers */
        int rank = layout_rank(a[0].u, 1), n = (int)(a[1].a->size / sizeof *c->modifiers);
        if (!c->make || rank <= FIRST_32BIT || rank <= c->pending.drm_rank) return 0;
        uint64_t *modifiers = n ? realloc(c->modifiers, (size_t)n * sizeof *modifiers) : NULL;
        if (!modifiers) return 0;
        memcpy(modifiers, a[1].a->data, (size_t)n * sizeof *modifiers);
        c->modifiers = modifiers;
        c->nmodifiers = n;
        c->drm_format = a[0].u;
        c->pending.drm_rank = rank;
    } else if (opcode == 4) {
        /* The final size and formats are known. Ask for the first frame. */
        c->rank = c->pending.rank;
        c->format = c->pending.format;
        if (c->make && (!c->pending.device || !c->pending.drm_rank))
            to_memory(c, "the compositor draws on no GPU that it names, or in no format read here", 0);
        if (c->make) c->device = c->pending.device;
        else if (!c->rank)
            say("%s: no picture format it reads (the compositor offers 0x%08x)", c->ops->tag, c->pending.offered);
        memset(&c->pending, 0, sizeof c->pending);
        c->known = 1;
        if (!c->done) wl_capture_next_frame(c);
    } else if (opcode == 5) {
        c->done = 1;
        session_end(c, 0);
    }
    return 0;
}

void wl_capture_start(struct wl_capture *c, struct ext_image_copy_capture_manager_v1 *copier, struct wl_shm *shm,
                      struct ext_image_capture_source_v1 *source, struct wl_image *into, int live, void *ctx,
                      const struct wl_capture_ops *ops)
{
    memset(c, 0, sizeof *c);
    c->into = into;
    c->live = live & WL_CAPTURE_LIVE;
    c->ctx = ctx;
    c->ops = ops;
    c->shm = shm;
    if (source && copier)
        c->session = ext_image_copy_capture_manager_v1_create_session(copier, source, live & WL_CAPTURE_CURSOR ?
            EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0);
    if (source) ext_image_capture_source_v1_destroy(source); /* the session keeps what it needs */
    if (c->session) wl_proxy_add_dispatcher((struct wl_proxy *)c->session, capture_event, NULL, c);
    else c->done = 1;
}

#ifdef CONFIG_GBM
/* The compositor's answer to a dma-buf: its wl_buffer, or a refusal. */
static int params_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                        union wl_argument *a)
{
    struct wl_capture *c = wl_proxy_get_user_data(target);
    (void)impl; (void)msg;
    zwp_linux_buffer_params_v1_destroy(target);
    if (!c) { /* the session has ended */
        if (opcode == 0) wl_buffer_destroy((struct wl_buffer *)a[0].o);
        return 0;
    }
    struct wl_capture_buffer *b = c->writing;
    c->params = NULL;
    c->writing = NULL;
    if (opcode == 0) b->buffer = (struct wl_buffer *)a[0].o;
    else to_memory(c, "the compositor refuses its buffer", 0);
    /* Of the size asked for, unless that changed meanwhile. */
    if (fits(c, b)) capture_into(c, b);
    else wl_capture_next_frame(c);
    return 0;
}

/* The device the compositor named last, kept open: a capture starts anew at every size. */
static struct gbm_device *gpu_open(dev_t device)
{
    static dev_t open_device;
    static int fd = -1;
    static struct gbm_device *gbm;
    char path[PATH_MAX];
    if (gbm && open_device == device) return gbm;
    if (gbm) gbm_device_destroy(gbm);
    base_close(fd);
    gbm = NULL;
    fd = wl_dmabuf_node(device, path, sizeof path) < 0 ? -1 : open(path, O_RDWR | O_CLOEXEC);
    if (fd >= 0) gbm = gbm_create_device(fd);
    open_device = device;
    return gbm;
}

/* As wlroots makes its own buffers (render/allocator/gbm.c): with the best of the
 * session's first n modifiers, else, if implied, as the driver likes. NULL, or why not. */
static const char *dma_alloc(struct wl_capture *c, struct gbm_device *gbm, struct wl_dmabuf *p, int n, int implied)
{
    const uint32_t w = (uint32_t)c->w, h = (uint32_t)c->h;
    struct gbm_bo *bo = n ? gbm_bo_create_with_modifiers2(gbm, w, h, c->drm_format, c->modifiers, (unsigned)n,
                                                          GBM_BO_USE_RENDERING) : NULL;
    p->modifier = bo ? gbm_bo_get_modifier(bo) : DRM_FORMAT_MOD_INVALID;
    if (!bo && implied) bo = gbm_bo_create(gbm, w, h, c->drm_format, GBM_BO_USE_RENDERING);
    if (!bo) return "its GPU's driver makes no buffer in a format the compositor takes";
    const char *why = NULL;
    p->format = c->drm_format;
    for (int i = 0, planes = gbm_bo_get_plane_count(bo); i < planes && !why; i++) {
        /* VA-API takes one object with all planes (FFmpeg, hwcontext_vaapi.c). */
        if (i == 4 || gbm_bo_get_handle_for_plane(bo, i).u32 != gbm_bo_get_handle_for_plane(bo, 0).u32)
            why = "its GPU's driver spreads a picture over several buffers";
        else if ((p->fd[i] = gbm_bo_get_fd_for_plane(bo, i)) < 0) why = "its GPU's driver does not share buffers";
        else p->planes = i + 1;
        if (why) break;
        p->offset[i] = gbm_bo_get_offset(bo, i);
        p->pitch[i] = gbm_bo_get_stride_for_plane(bo, i);
    }
    gbm_bo_destroy(bo); /* the descriptors keep it */
    return why || p->planes ? why : "its GPU's driver makes no buffer";
}

static const char *dma_make(struct wl_capture *c, struct wl_capture_buffer *b)
{
    struct wl_dmabuf *p = &b->picture;
    struct gbm_device *gbm = gpu_open(c->device);
    if (!gbm) return "its GPU cannot be opened";
    int n = 0, implied = 0;
    for (int i = 0; i < c->nmodifiers; i++) {
        if (c->modifiers[i] == DRM_FORMAT_MOD_INVALID) implied = 1;
        else c->modifiers[n++] = c->modifiers[i];
    }
    /* The best that ops->takes takes; those it does not go to the end. */
    int taken = c->ops->takes ? n : 0;
    while (taken && (dma_alloc(c, gbm, p, taken, 0) || !c->ops->takes(c->device, p))) {
        while (p->planes) base_close(p->fd[--p->planes]);
        int i = 0;
        while (i < taken - 1 && c->modifiers[i] != p->modifier) i++;
        c->modifiers[i] = c->modifiers[--taken];
        c->modifiers[taken] = p->modifier;
    }
    const char *why = taken ? NULL : dma_alloc(c, gbm, p, n, implied);
    if (taken) n = taken; /* the next buffer's, too */
    if (implied) c->modifiers[n++] = DRM_FORMAT_MOD_INVALID;
    c->nmodifiers = n;
    if (!why && !(c->params = zwp_linux_dmabuf_v1_create_params(c->dmabuf))) why = "no memory";
    if (why) return why;
    wl_proxy_add_dispatcher((struct wl_proxy *)c->params, params_event, NULL, c);
    for (int i = 0; i < p->planes; i++)
        zwp_linux_buffer_params_v1_add(c->params, p->fd[i], (uint32_t)i, p->offset[i], p->pitch[i],
                                       (uint32_t)(p->modifier >> 32), (uint32_t)p->modifier);
    /* Not create_immed: a refusal ends the whole connection there. */
    zwp_linux_buffer_params_v1_create(c->params, c->w, c->h, c->drm_format, 0);
    return NULL;
}
#endif

void wl_capture_dmabuf(struct wl_capture *c, struct zwp_linux_dmabuf_v1 *dmabuf)
{
    if (!c->session) return;
    c->dmabuf = dmabuf;
#ifdef CONFIG_GBM
    if (dmabuf) c->make = dma_make;
    else to_memory(c, "the compositor takes no GPU buffers", 0);
#else
    to_memory(c, "this is a build without libgbm", 0);
#endif
}

/* The windows a picture is asked for by: ext-foreign-toplevel-list's, each
 * the twin of a wlr-foreign-toplevel window. */

static int listed_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                        union wl_argument *a)
{
    struct wl_listed *e = wl_proxy_get_user_data(target);
    (void)impl; (void)msg;
    if (opcode == 2) base_copy_z(e->title, sizeof e->title, a[0].s);
    if (opcode == 3) base_copy_z(e->app_id, sizeof e->app_id, a[0].s);
    return 0;
}

static int list_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                      union wl_argument *a)
{
    (void)impl; (void)msg;
    if (opcode == 0) { /* toplevel */
        struct wl_listed_list *l = wl_proxy_get_user_data(target);
        struct ext_foreign_toplevel_handle_v1 *h = (struct ext_foreign_toplevel_handle_v1 *)a[0].o;
        struct wl_listed *e = wl_node_listen(&l->first, sizeof *e, offsetof(struct wl_listed, next), 0, h, listed_event);
        if (e) e->handle = h;
        else ext_foreign_toplevel_handle_v1_destroy(h);
    }
    return 0;
}

int wl_listed_bind(struct wl_listed_list *l, struct wl_registry *r, uint32_t name, const char *iface)
{
    int bound = l->list != NULL;
    if (!wl_bind_once(r, name, iface, 1, &ext_foreign_toplevel_list_v1_interface, 1, &l->list, NULL, NULL)) return 0;
    if (!bound && l->list) wl_proxy_add_dispatcher((struct wl_proxy *)l->list, list_event, NULL, l);
    return 1;
}

void wl_toplevel_pair(struct wl_listed_list *l, struct wl_toplevel *first)
{
    for (int loose = 0; loose < 2; loose++) {
        for (struct wl_toplevel *t = first; t; t = t->next) {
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
