/*
 * The full-screen overlay clients of the shared display (locachy-overview,
 * locachy-shot): the globals they bind, one wlr-layer-shell OVERLAY surface
 * on each screen (struct wl_layer_output, the first member of each
 * program's struct output), which screen has the keys, and which screen a
 * surface is. Built in base/wl-layer.c.
 */
#ifndef LOCACHY_WL_LAYER_H
#define LOCACHY_WL_LAYER_H

#include <stdint.h>

#include "wl-capture.h"

struct wl_compositor;
struct wl_cursor_state;
struct wl_output;
struct wl_pointer;
struct wl_registry;
struct wl_seat;
struct wl_shm;
struct wl_surface;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_fractional_scale_v1_listener;
struct wp_viewport;
struct wp_viewporter;
struct zwlr_layer_shell_v1;
struct zwlr_layer_surface_v1;
struct zwlr_layer_surface_v1_listener;
struct ext_foreign_toplevel_image_capture_source_manager_v1;
struct ext_output_image_capture_source_manager_v1;
struct ext_image_copy_capture_manager_v1;

/* The globals both bind (wl_overlay_global). Set seat_devices and windows
 * before the first roundtrip: the seat's devices are attached to the seat,
 * and the windows' manager is bound into windows. global() gets every other
 * global (the screens: each program keeps its own), which it returns 1 for
 * when it bound it. */
struct wl_overlay_globals {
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
};

void wl_overlay_global(struct wl_overlay_globals *g, struct wl_registry *r, uint32_t name, const char *iface,
                       uint32_t version);

/* A screen's overlay: the first member of the program's struct output. The
 * program's screens are linked through next, in the order they came. */
struct wl_layer_output {
    struct wl_output *wl;
    struct wl_surface *surf;
    struct zwlr_layer_surface_v1 *layer;
    struct wp_fractional_scale_v1 *fscale;
    struct wp_viewport *viewport;
    uint32_t scale120; /* the screen's scale, times 120 */
    int dirty, keyboard;
    struct wl_layer_output *next;
};

/* The program's next screen after o, NULL after the last (o->next). */
typedef struct wl_layer_output *(*wl_layer_next_fn)(struct wl_layer_output *o);
struct wl_layer_output *wl_layer_next(struct wl_layer_output *o);

/* Each screen from first on to be drawn again. */
void wl_layer_dirty_all(struct wl_layer_output *first);

/* o's surface on the whole screen o->wl, over everything (namespace ns),
 * the keys exclusively its when keyboard_here; the listeners get data.
 * 0, or -1 with nothing left made. */
int wl_layer_overlay_create(struct wl_layer_output *o, const struct wl_overlay_globals *g, const char *ns,
                            int keyboard_here, const struct wp_fractional_scale_v1_listener *scale_listener,
                            const struct zwlr_layer_surface_v1_listener *layer_listener, void *data);
void wl_layer_overlay_destroy(struct wl_layer_output *o);

/* The keys to target's surface (the screen last interacted with), none to
 * the others'; each drawn again (the change is committed with it). */
void wl_layer_keyboard_to(struct wl_layer_output *first, wl_layer_next_fn next, struct wl_layer_output *target);

/* The screen whose surface s is, or NULL. */
struct wl_layer_output *wl_layer_output_of(struct wl_layer_output *first, wl_layer_next_fn next,
                                           const struct wl_surface *s);

/* Return the entered screen, setting the pointer position, running on_enter
 * if set, and applying the cursor at that screen's scale. Return NULL if unmatched. */
struct wl_layer_output *wl_layer_pointer_enter(struct wl_layer_output *first, wl_layer_next_fn next,
                                               const struct wl_surface *s, double x, double y, double *pointer_x,
                                               double *pointer_y, void (*on_enter)(struct wl_layer_output *o),
                                               struct wl_cursor_state *cursor, struct wl_shm *shm, struct wl_pointer *p,
                                               uint32_t serial, const char *const *cursor_names);

#endif
