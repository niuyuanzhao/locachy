/*
 * Pictures of screens and windows for the overlay clients (locachy-overview,
 * locachy-shot): an ext-image-copy-capture-v1 session into wl_shm, each
 * frame copied out as XRGB8888 at once (the compositor may write the next
 * frame into the buffer as soon as that is asked for). Built in
 * base/wl-capture.c.
 */
#ifndef LOCACHY_WL_CAPTURE_H
#define LOCACHY_WL_CAPTURE_H

#include <stdint.h>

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
/* Copy a wl_shm buffer (XRGB/ARGB/XBGR/ABGR8888) into dst as upright opaque
 * XRGB8888, undoing transform (wl_output.transform 0..3, the output's turn
 * the compositor reports with the frame; 90/270 swap sides). Reuses dst->px
 * when dimensions match; sets *resized if dst's size changed. Returns 0, or
 * -1 for invalid arguments (a flipped transform among them) or no memory. */
int wl_image_from_shm(const uint32_t *src, int w, int h, int stride, uint32_t format, uint32_t transform,
                      struct wl_image *dst, int *resized);

struct wl_capture;
struct wl_capture_ops {
    const char *tag;   /* the program: its log lines' prefix, and the buffers' memfd name */
    /* A frame is in c->into (resized: at another size than before). */
    void (*ready)(struct wl_capture *c, int resized);
    /* No frame will come (the session or a frame failed); may be NULL. */
    void (*failed)(struct wl_capture *c);
};

struct wl_capture {
    struct ext_image_copy_capture_session_v1 *session;
    struct ext_image_copy_capture_frame_v1 *frame;
    struct wl_buffer *buffer;
    struct wl_shm *shm;
    uint32_t *px;
    int w, h;                  /* the session's size */
    int bw, bh;                /* the buffer's */
    uint32_t format, bformat;  /* the session's wl_shm format, and the buffer's */
    uint32_t transform;        /* the frame's wl_output.transform */
    int rank, done;            /* rank: format's (0: none read here); done: a first frame, or none to come */
    uint32_t pending, offered; /* the format of the constraints being sent; the last offered */
    int pending_rank;
    int live;                  /* kept after a frame for the next (wl_capture_next_frame) */
    int64_t at_ms;             /* when the last frame was on its output (CLOCK_MONOTONIC) */
    double next_at;            /* the program's: when to ask for the next live frame; 0 none */
    struct wl_image *into;
    void *ctx;                 /* the program's (a window's capture: the window) */
    const struct wl_capture_ops *ops;
};

/* A capture of source (consumed) into into: one frame, or (live, WL_CAPTURE_LIVE) a
 * frame each time one is asked for; with WL_CAPTURE_CURSOR the pointer is in the
 * picture. ops always, with its tag. No copier or source: done at once. */
enum { WL_CAPTURE_LIVE = 1, WL_CAPTURE_CURSOR = 2 };
void wl_capture_start(struct wl_capture *c, struct ext_image_copy_capture_manager_v1 *copier, struct wl_shm *shm,
                      struct ext_image_capture_source_v1 *source, struct wl_image *into, int live, void *ctx,
                      const struct wl_capture_ops *ops);

/* A frame asked for, into a buffer of the session's size (made anew when
 * that changed). */
void wl_capture_next_frame(struct wl_capture *c);

/* The session, its frame and buffer gone (into and ctx kept). */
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
