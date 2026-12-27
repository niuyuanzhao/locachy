/*
 * Pictures of screens and windows, an ext-image-copy-capture-v1 session. The
 * overlay clients (locachy-overview, locachy-shot) have each frame copied out
 * of wl_shm as XRGB8888 at once; the extended display's sender keeps its
 * pictures in the capture's own buffers, in GPU memory (dma-bufs) where the
 * compositor offers that. Built in base/wl-capture.c.
 */
#ifndef LOCACHY_WL_CAPTURE_H
#define LOCACHY_WL_CAPTURE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "wl-toplevel.h"

struct wl_buffer;
struct wl_registry;
struct wl_toplevel;
struct ext_foreign_toplevel_list_v1;
struct ext_foreign_toplevel_handle_v1;
struct wl_shm;
struct ext_image_capture_source_v1;
struct ext_image_copy_capture_manager_v1;
struct ext_image_copy_capture_session_v1;
struct ext_image_copy_capture_frame_v1;
struct zwp_linux_buffer_params_v1;
struct zwp_linux_dmabuf_v1;

struct wl_image {
    uint32_t *px;
    int w, h;
};

/* Release im->px and zero dimensions. */
void wl_image_free(struct wl_image *im);

enum wl_image_filter { WL_IMAGE_NEAREST, WL_IMAGE_SAMPLED_BOX, WL_IMAGE_BILINEAR };

enum { WL_BLIT_CLIP = 1u << 0, WL_BLIT_OPAQUE = 1u << 1 };
struct wl_blit {
    int sx, sy, sw, sh, dx, dy, dw, dh, clip_x, clip_y, clip_w, clip_h;
    enum wl_image_filter filter;
    unsigned alpha, flags; /* uniform opacity 0..255; source is XRGB */
};

/* Scale the in-bounds source rectangle into the destination rectangle,
 * limited by destination bounds and, with CLIP, the extra clip rectangle.
 * Stride is in pixels; source and destination must not overlap. At full
 * opacity nearest copies exact pixels unless OPAQUE forces the high byte.
 * Returns 0 (including an empty clip), or -1 for invalid geometry. */
int wl_image_blit(const struct wl_image *src, uint32_t *dst, int dst_w, int dst_h, int dst_stride,
                  const struct wl_blit *b);
/* With distinct src/dst, reuse a matching size; invalidate dst when src changes. */
int wl_image_resize(const struct wl_image *src, struct wl_image *dst, int w, int h, enum wl_image_filter filter);
/* Copy a wl_shm buffer (XRGB/ARGB/XBGR/ABGR8888, RGB/BGR888; stride in its
 * pixels) into dst as upright opaque XRGB8888, undoing transform
 * (wl_output.transform 0..3, the output's turn the compositor reports with the
 * frame; 90/270 swap sides). Reuses dst->px when dimensions match; sets
 * *resized if dst's size changed. Returns 0, or -1 for invalid arguments (a
 * flipped transform among them) or no memory. */
int wl_image_from_shm(const void *src, int w, int h, int stride, uint32_t format, uint32_t transform,
                      struct wl_image *dst, int *resized);

/* A picture in one of the capture's buffers: a dma-buf (planes > 0), or
 * wl_shm memory (px). Upright. The descriptors and the memory are the capture's. */
struct wl_dmabuf {
    int w, h;
    uint32_t format;              /* DRM fourcc: [XA]RGB8888, [XA]BGR8888; px also RGB888, BGR888 */
    int planes, fd[4];            /* every plane in one buffer object */
    uint32_t offset[4], pitch[4]; /* bytes */
    uint64_t modifier;            /* DRM_FORMAT_MOD_INVALID: the driver's own arrangement */
    const void *px;               /* readable for 16 bytes past the last pixel */
    int stride;                   /* px: bytes a row */
    uint32_t serial;              /* another one for each buffer made: what imports one can keep it by this */
};

/* The newest picture, the one being read, and the one the compositor writes. */
enum { WL_CAPTURE_BUFFERS = 3 };
struct wl_capture_buffer {
    struct wl_dmabuf picture;
    struct wl_buffer *buffer;
    void *mem;                    /* wl_shm: its pixels, with padding readable bytes after them, */
    size_t padding;
    struct wl_image upright;      /* and what they become where the screen is turned */
    uint32_t format;              /* the wl_shm format */
    int w, h;                     /* the buffer's; the picture's may be turned */
    int damage[4];                /* what changed since it was written: x0, y0, x1, y1 */
    int holds;
};

struct wl_capture;
struct wl_capture_ops {
    const char *tag;   /* the program: its log lines' prefix, and the buffers' memfd name */
    /* A frame is in c->into (resized: at another size than before), or, without into, in c->newest. */
    void (*ready)(struct wl_capture *c, int resized);
    /* No frame will come (the session or a frame failed); may be NULL. */
    void (*failed)(struct wl_capture *c);
    /* Whether what reads the pictures can do so in picture's arrangement (its
     * modifier) on device: one that it takes is preferred. NULL: any is as good. */
    int (*takes)(dev_t device, const struct wl_dmabuf *picture);
};

struct wl_capture {
    struct ext_image_copy_capture_session_v1 *session;
    struct ext_image_copy_capture_frame_v1 *frame;
    struct wl_shm *shm;
    struct zwp_linux_dmabuf_v1 *dmabuf;        /* the program's (wl_capture_dmabuf) */
    struct zwp_linux_buffer_params_v1 *params; /* a dma-buf the compositor has not taken yet */
    /* Makes a dma-buf: NULL, or why it cannot. NULL itself: the buffers are wl_shm ones. */
    const char *(*make)(struct wl_capture *c, struct wl_capture_buffer *b);
    struct wl_capture_buffer buffers[WL_CAPTURE_BUFFERS], *writing;
    const struct wl_dmabuf *newest; /* without into: the last picture; NULL before one */
    dev_t device;              /* the GPU the pictures are on; 0: in memory. Known when ready is called */
    int known;                 /* the session's size and formats have come */
    int waiting;               /* a frame was asked for while every buffer was held */
    int w, h;                  /* the session's size */
    uint32_t format, drm_format; /* the session's: wl_shm, dma-buf */
    uint64_t *modifiers;       /* drm_format's */
    int nmodifiers;
    uint32_t transform;        /* the frame's wl_output.transform */
    int changed[4];            /* the frame's damage, as in wl_capture_buffer */
    int rank, done;            /* rank: format's (0: none read here); done: a first frame, or none to come */
    struct { uint32_t format, offered; int rank, drm_rank; dev_t device; } pending; /* the constraints being sent */
    int live;                  /* kept after a frame for the next (wl_capture_next_frame) */
    int64_t at_ms;             /* when the last frame was on its output (CLOCK_MONOTONIC) */
    double next_at;            /* the program's: when to ask for the next live frame; 0 none */
    struct wl_image *into;
    void *ctx;                 /* the program's (a window's capture: the window) */
    const struct wl_capture_ops *ops;
};

/* A capture of source (consumed) into into: one frame, or (live, WL_CAPTURE_LIVE) a
 * frame each time one is asked for; with WL_CAPTURE_CURSOR the pointer is in the
 * picture. ops always, with its tag. No copier or source: done at once.
 *
 * Without into (live only) the pictures stay in the capture's buffers:
 * c->newest, wl_capture_hold. */
enum { WL_CAPTURE_LIVE = 1, WL_CAPTURE_CURSOR = 2 };
void wl_capture_start(struct wl_capture *c, struct ext_image_copy_capture_manager_v1 *copier, struct wl_shm *shm,
                      struct ext_image_capture_source_v1 *source, struct wl_image *into, int live, void *ctx,
                      const struct wl_capture_ops *ops);

/* Right after wl_capture_start, without into: the buffers are in GPU memory, made
 * with GBM on the device the session names and given to the compositor through
 * dmabuf (version 3 or 4; NULL: it has none). Where there is no such device or
 * format, or one of the buffers is refused, they are wl_shm ones, and the log
 * says why, once.
 *
 * The compositor's drawing into a dma-buf may not have ended when ready is
 * called: whoever reads it waits until poll says that it is readable (its write
 * fences; linux/dma-buf.h). */
void wl_capture_dmabuf(struct wl_capture *c, struct zwp_linux_dmabuf_v1 *dmabuf);

/* A frame asked for, into a buffer of the session's size (made anew when
 * that changed) that nobody holds; with all of them held, as soon as one is
 * released. Nothing to do while one is under way. */
void wl_capture_next_frame(struct wl_capture *c);

/* The compositor does not write into picture (c->newest) again until each hold
 * was given back, also when the session's size changes meanwhile. */
void wl_capture_hold(const struct wl_dmabuf *picture);
void wl_capture_release(struct wl_capture *c, const struct wl_dmabuf *picture);

/* The device file of a DRM device ("/dev/dri/renderD128"), as the kernel names it. */
int wl_dmabuf_node(dev_t device, char *path, size_t size);

/* The session, its frame and buffers gone, the held ones too (into and ctx kept). */
void wl_capture_free(struct wl_capture *c);

/* The ext-foreign-toplevel-list windows, in the order they came. */
struct wl_listed {
    struct ext_foreign_toplevel_handle_v1 *handle;
    char title[128], app_id[64];
    int paired;
    struct wl_listed *next;
};

struct wl_listed_list {
    struct ext_foreign_toplevel_list_v1 *list;
    struct wl_listed *first;
};

/* 1 when iface is ext_foreign_toplevel_list_v1 (bound into l), else 0. */
int wl_listed_bind(struct wl_listed_list *l, struct wl_registry *r, uint32_t name, const char *iface);

/* Each window its twin in l: the first not yet taken with the same
 * application and title (both lists in the order windows came), else with
 * the same application. */
void wl_toplevel_pair(struct wl_listed_list *l, struct wl_toplevel *first);

#endif
