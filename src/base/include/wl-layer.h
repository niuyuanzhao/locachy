/*
 * The full-screen overlay clients of the shared display (locachy-overview,
 * locachy-shot): the globals they bind, one wlr-layer-shell OVERLAY surface
 * on each screen (struct wl_layer_output, the first member of each
 * program's struct output), which screen has the keys, and which screen a
 * surface is. Built in base/wl-layer.c.
 */
#ifndef LOCACHY_WL_LAYER_H
#define LOCACHY_WL_LAYER_H

#include <stddef.h>
#include <stdint.h>

#include "wl-capture.h"
#include "wl-client.h"
#include "wl-output.h"

struct pollfd;
struct wl_buffer;
struct wl_callback;
struct wl_compositor;
struct wl_display;
struct wl_layer_output;
struct wl_shm_buf;
struct wl_cursor_state;
struct wl_output;
struct wl_output_listener;
struct wl_pointer;
struct wl_registry;
struct wl_region;
struct wl_seat;
struct wl_shm;
struct wl_surface;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_viewport;
struct wp_viewporter;
struct zwlr_layer_shell_v1;
struct zwlr_layer_surface_v1;
struct ext_foreign_toplevel_image_capture_source_manager_v1;
struct ext_output_image_capture_source_manager_v1;
struct ext_image_copy_capture_manager_v1;

/* Set device, window and auxiliary registry callbacks before connecting. */
struct wl_overlay_globals {
    struct wl_display *display;
    struct wl_layer_output *outputs;
    int theme_fd;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wl_listed_list listed;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *window_sources;
    struct ext_output_image_capture_source_manager_v1 *output_sources;
    struct ext_image_copy_capture_manager_v1 *copier;
    struct wp_fractional_scale_manager_v1 *scale_mgr;
    struct wp_viewporter *viewporter;
    struct wl_seat_devices *seat_devices;
    struct wl_toplevel_list *windows;
    int (*global)(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version);
    void (*removed)(uint32_t name);
    void (*configured)(struct wl_layer_output *o, int resized);
    void (*scaled)(struct wl_layer_output *o);
    int *finished; /* set if the compositor closes any overlay */
    const struct wl_overlay_spec *run_spec; /* private to wl_overlay_run */
    unsigned available;
    int registry_error, collecting_outputs;
    struct wl_registry *registry;
};

enum wl_overlay_global {
    WL_OVERLAY_COMPOSITOR = 1u << 0, WL_OVERLAY_SHM = 1u << 1, WL_OVERLAY_SEAT = 1u << 2,
    WL_OVERLAY_LAYER_SHELL = 1u << 3, WL_OVERLAY_WINDOWS = 1u << 4, WL_OVERLAY_LISTED = 1u << 5,
    WL_OVERLAY_WINDOW_SOURCES = 1u << 6, WL_OVERLAY_OUTPUT_SOURCES = 1u << 7, WL_OVERLAY_COPIER = 1u << 8,
    WL_OVERLAY_SCALE = 1u << 9, WL_OVERLAY_VIEWPORTER = 1u << 10, WL_OVERLAY_OUTPUTS = 1u << 11,
};
enum { WL_OVERLAY_LIVE_CAPTURE = 1u << 0, WL_OVERLAY_CAPTURE_ONLY = 1u << 1,
       WL_OVERLAY_THEME = 1u << 2, WL_OVERLAY_INPUT_CORNER_HOLE = 1u << 3,
       WL_OVERLAY_STOP_SIGNALS = 1u << 4 };

struct wl_overlay_spec {
    const char *name;
    unsigned required, optional, flags;
    unsigned capture_ms;
    const struct wl_capture_ops *capture;
    size_t output_size; /* calloc'd, with struct wl_layer_output first */
    unsigned output_version; /* raw wl_output version cap (0: default) */
    const struct wl_output_ops *output_ops; /* optional metadata, arg is each wl_layer_output */
    struct wl_layer_output *(*focus)(struct wl_overlay_globals *g, void *arg); /* NULL callback: first output */
    struct wl_layer_pointer *pointer; /* optional cursor and shared pointer-focus state */
    /* After capture and before mapping: prepare app state. Nonzero ends the
     * run; a capture-only app can perform its export here. */
    int (*ready)(struct wl_overlay_globals *g, void *arg);
    /* After dispatch: update application state, next absolute uptime deadline
     * (-1: none) and extra poll slot (fd=-1: none). Positive stops, negative fails. */
    int (*tick)(struct wl_overlay_globals *g, void *arg, double *deadline, struct pollfd *extra);
    void (*draw)(struct wl_layer_output *o, void *arg);
    void (*events)(const struct pollfd *extra, void *arg); /* after pump if revents != 0 */
    /* Before disconnect, including setup errors; drop app-owned resources but
     * leave outputs, shared proxies and capture images for the runner to free.
     * Seat loss hooks run first, while app state is still intact. */
    void (*cleanup)(struct wl_overlay_globals *g, void *arg);
};

/* Fresh globals: set seat device listeners, windows and auxiliary registry
 * hooks before calling. Each configured output is drawn when dirty and not
 * paced. Outputs are discovered at startup; removing one ends the run so
 * capture/layout cannot retain stale references. Only one run may handle
 * stop signals per process. Returns 0, a ready callback's result, or -1 on error. */
int wl_overlay_run(struct wl_overlay_globals *g, const struct wl_overlay_spec *spec, void *arg);
/* Whether the current WL_OVERLAY_STOP_SIGNALS run received SIGTERM or SIGINT. */
int wl_overlay_stop_requested(void);

/* First member of a window kept by an overlay; toplevel remains first. */
struct wl_overlay_window {
    struct wl_toplevel tl;
    struct wl_capture cap;
    struct wl_image img;
};
struct wl_layer_ops {
    /* Fill an initially empty region. With no hook, input is unrestricted
     * unless NO_INPUT is set. Recomputed before each valid configure hook. */
    void (*input)(struct wl_layer_output *o, struct wl_region *region, void *arg);
    void (*configured)(struct wl_layer_output *o, int resized, void *arg);
    void (*scaled)(struct wl_layer_output *o, void *arg);
    void (*closed)(struct wl_layer_output *o, void *arg);
};

enum { WL_LAYER_FRACTIONAL = 1u << 0, WL_LAYER_VIEWPORT = 1u << 1, WL_LAYER_NO_INPUT = 1u << 2 };
struct wl_layer_spec {
    const char *ns;
    struct wl_output *output; /* NULL lets the compositor choose */
    uint32_t layer, anchors, keyboard, width, height;
    uint32_t fallback_width; /* optional width if configure and requested width are zero */
    int32_t exclusive, margin[4]; /* top, right, bottom, left */
    unsigned flags;
    const struct wl_layer_ops *ops;
    void *arg;
};

/* Open a fresh surface and commit the initial bufferless state. Configure
 * is acknowledged here; hooks apply policy, not a second ACK. Objects in
 * g and ops remain live until close. Close does not release o->wl or bg. */
int wl_layer_surface_open(struct wl_layer_output *o, const struct wl_overlay_globals *g,
                          const struct wl_layer_spec *spec);
void wl_layer_surface_close(struct wl_layer_output *o);
/* Commit a size change; a zone-only change goes with the next commit.
 * Negative exclusive leaves the existing zone alone. */
void wl_layer_surface_resize(struct wl_layer_output *o, uint32_t w, uint32_t h, int32_t exclusive);
/* Update the input region for immediate commit or the caller's next frame. */
void wl_layer_refresh_input(struct wl_layer_output *o, int commit);

/* A screen's overlay: the first member of the program's struct output. The
 * program's screens are linked through next, in the order they came. */
struct wl_layer_output {
    struct wl_output *wl;
    struct wl_surface *surf;
    struct zwlr_layer_surface_v1 *layer;
    struct wp_fractional_scale_v1 *fscale;
    struct wp_viewport *viewport;
    struct wl_callback *frame_cb;
    struct wl_image bg;
    uint32_t w, h, scale120; /* logical size and scale times 120 */
    int configured, dirty, keyboard;
    const struct wl_overlay_globals *owner;
    struct wl_layer_output *next;
    struct wl_shm_frame_pace pace;
    const struct wl_layer_ops *ops;
    void *arg;
    unsigned flags;
    uint32_t requested_w, requested_h, fallback_width;
    int32_t requested_exclusive;
    uint32_t global;
    struct wl_output_watch watch;
};

/* Each screen from first on to be drawn again. */
void wl_layer_dirty_all(struct wl_layer_output *first);

/* The keys to target's surface (the screen last interacted with), none to
 * the others'; each drawn again (the change is committed with it). */
void wl_layer_keyboard_to(struct wl_layer_output *first, struct wl_layer_output *target);

/* The screen whose surface s is, or NULL. */
struct wl_layer_output *wl_layer_output_of(struct wl_layer_output *first, const struct wl_surface *s);

uint32_t wl_layer_scale(const struct wl_layer_output *o);
struct wl_layer_frame {
    struct wl_shm_buf *slot;
    struct wl_buffer *buffer;
    uint32_t *px;
    size_t size;
    int w, h;
    struct wl_shm_frame frame;
};
/* Configure a paint buffer. With a pair, wait for both frame pacing and an
 * available slot; with NULL, the buffer is released after its single use. */
int wl_layer_frame_begin(struct wl_layer_output *o, struct wl_layer_frame *f, struct wl_shm *shm,
                         struct wl_shm_buf *pair, int w, int h, const char *label);
void wl_layer_frame_end(struct wl_layer_output *o, struct wl_layer_frame *f);
void wl_layer_frame_cancel(struct wl_layer_output *o, struct wl_shm_buf *pair);

/* Listener data for shared pointer coordinates, focus and cursor. Motion
 * and button policy remain in the application. reset also runs on seat loss. */
struct wl_layer_pointer {
    struct wl_overlay_globals *g;
    struct wl_cursor_state *cursor;
    const char *const *cursor_names;
    struct wl_layer_output *out;
    double x, y;
    void (*entered)(void);
    void (*reset)(void);
    void (*motion)(struct wl_layer_pointer *lp, uint32_t time);
    void (*button)(struct wl_layer_pointer *lp, uint32_t serial, uint32_t time, uint32_t button, uint32_t state);
};
extern const struct wl_pointer_listener wl_layer_pointer_listener;
void wl_layer_pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                            int32_t x, int32_t y);
void wl_layer_pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s);

#endif
