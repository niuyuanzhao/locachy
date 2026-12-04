/*
 * The full-screen overlay clients of the shared display (locachy-overview,
 * locachy-shot): their common globals, each screen's OVERLAY layer surface,
 * the keys' screen, and a surface's screen (wl-layer.h).
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#if defined(CONFIG_WAYLAND) && CONFIG_WAYLAND
#include <string.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wl-client.h"
#include "wl-layer.h"

void wl_overlay_global(struct wl_overlay_globals *g, struct wl_registry *r, uint32_t name, const char *iface,
                       uint32_t version)
{
#define IS(i) (strcmp(iface, i##_interface.name) == 0)
    if (IS(wl_compositor)) {
        g->compositor = wl_registry_bind(r, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (IS(wl_shm)) {
        g->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (IS(wl_seat)) {
        if (g->seat) return;
        g->seat = wl_registry_bind(r, name, &wl_seat_interface, version < 4 ? version : 4); /* no pointer frames */
        if (g->seat && g->seat_devices) wl_seat_devices_attach(g->seat_devices, g->seat);
    } else if (IS(zwlr_layer_shell_v1)) {
        g->layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (g->windows && wl_toplevel_list_bind(g->windows, r, name, iface, version)) {
        return;
    } else if (wl_listed_bind(&g->listed, r, name, iface)) {
        return;
    } else if (IS(ext_foreign_toplevel_image_capture_source_manager_v1)) {
        g->window_sources = wl_registry_bind(r, name, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    } else if (IS(ext_output_image_capture_source_manager_v1)) {
        g->output_sources = wl_registry_bind(r, name, &ext_output_image_capture_source_manager_v1_interface, 1);
    } else if (IS(ext_image_copy_capture_manager_v1)) {
        g->copier = wl_registry_bind(r, name, &ext_image_copy_capture_manager_v1_interface, 1);
    } else if (IS(wp_fractional_scale_manager_v1)) {
        g->scale_mgr = wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (IS(wp_viewporter)) {
        g->viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    } else if (g->global) {
        g->global(r, name, iface, version);
    }
#undef IS
}

struct wl_layer_output *wl_layer_next(struct wl_layer_output *o)
{
    return o ? o->next : NULL;
}

void wl_layer_dirty_all(struct wl_layer_output *first)
{
    for (struct wl_layer_output *o = first; o; o = o->next) o->dirty = 1;
}

int wl_layer_overlay_create(struct wl_layer_output *o, const struct wl_overlay_globals *g, const char *ns,
                            int keyboard_here, const struct wp_fractional_scale_v1_listener *scale_listener,
                            const struct zwlr_layer_surface_v1_listener *layer_listener, void *data)
{
    if (!o || !g || !g->layer_shell) return -1;
    o->scale120 = 120;
    o->keyboard = keyboard_here != 0;
    o->surf = wl_scaled_surface_create(g->compositor, g->scale_mgr, g->viewporter, &o->fscale, &o->viewport,
                                       scale_listener, data);
    if (!o->surf) return -1;
    o->layer = zwlr_layer_shell_v1_get_layer_surface(g->layer_shell, o->surf, o->wl, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                                                     ns);
    if (!o->layer) {
        wl_layer_overlay_destroy(o);
        return -1;
    }
    zwlr_layer_surface_v1_set_anchor(o->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer, keyboard_here ?
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    if (layer_listener) zwlr_layer_surface_v1_add_listener(o->layer, layer_listener, data);
    wl_surface_commit(o->surf);
    return 0;
}

void wl_layer_overlay_destroy(struct wl_layer_output *o)
{
    if (!o) return;
    if (o->fscale) wp_fractional_scale_v1_destroy(o->fscale);
    if (o->viewport) wp_viewport_destroy(o->viewport);
    if (o->layer) zwlr_layer_surface_v1_destroy(o->layer);
    if (o->surf) wl_surface_destroy(o->surf);
    o->fscale = NULL;
    o->viewport = NULL;
    o->layer = NULL;
    o->surf = NULL;
    o->keyboard = 0;
}

/* KWin's active screen is the one last interacted with: the pointer moved
 * or pressed on it, or touched; its surface alone keeps the keys. A screen
 * without a surface keeps none. */
void wl_layer_keyboard_to(struct wl_layer_output *first, wl_layer_next_fn next, struct wl_layer_output *target)
{
    if (!target || !target->layer || target->keyboard) return;
    for (struct wl_layer_output *e = first; e; e = next(e)) {
        e->keyboard = e == target;
        if (!e->layer) continue;
        zwlr_layer_surface_v1_set_keyboard_interactivity(e->layer, e == target ?
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        e->dirty = 1; /* committed when drawn */
    }
}

struct wl_layer_output *wl_layer_output_of(struct wl_layer_output *first, wl_layer_next_fn next,
                                           const struct wl_surface *s)
{
    for (struct wl_layer_output *e = first; s && e; e = next(e)) {
        if (e->surf == s) return e;
    }
    return NULL;
}

struct wl_layer_output *wl_layer_pointer_enter(struct wl_layer_output *first, wl_layer_next_fn next,
                                               const struct wl_surface *s, double x, double y, double *pointer_x,
                                               double *pointer_y, void (*on_enter)(struct wl_layer_output *o),
                                               struct wl_cursor_state *cursor, struct wl_shm *shm, struct wl_pointer *p,
                                               uint32_t serial, const char *const *cursor_names)
{
    struct wl_layer_output *o = wl_layer_output_of(first, next, s);
    if (!o) return NULL;
    *pointer_x = x;
    *pointer_y = y;
    if (on_enter) on_enter(o);
    wl_cursor_apply(cursor, shm, p, serial, o->scale120, cursor_names);
    return o;
}

#else
typedef int wl_layer_not_built;
#endif
