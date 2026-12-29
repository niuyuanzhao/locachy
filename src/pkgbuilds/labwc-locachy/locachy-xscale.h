/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_LOCACHY_XSCALE_H
#define LABWC_LOCACHY_XSCALE_H

#include "config.h"
#include <stdbool.h>
#include <stdint.h>
#include <wlr/util/box.h>

struct wl_client;
struct wl_global;
struct wlr_cursor;
struct wlr_scene_buffer;
struct wlr_scene_node;
struct wlr_scene_tree;
struct wlr_surface;
struct wlr_xdg_output_manager_v1;

#if HAVE_XWAYLAND

/*
 * KWin-style global fractional native scaling for rootless Xwayland.
 *
 * When rc.xwayland_native_scale is false ("system"), S = 1.0 and every helper
 * is an identity pass-through matching stock labwc. When true ("native"),
 * S = max(1.0, active layout output scales): Xwayland receives S-scaled
 * zxdg_output_v1 geometries, X11 coordinates/workareas/struts and DPI
 * (RESOURCE_MANAGER Xft.dpi + _XSETTINGS_S0) match S, and mapped Xwayland
 * scene buffers are downscaled to 1/S in layout coordinates so a 1.5x or 2x
 * output displays X11 pixels 1:1 with zero compositor upscaling blur.
 */
void locachy_xscale_init(struct wlr_xdg_output_manager_v1 *stock_xdg_output);
void locachy_xscale_finish(void);

/* Global filter: expose our private zxdg_output_manager_v1 only to Xwayland. */
bool locachy_xscale_global_visible(const struct wl_client *client,
	const struct wl_global *global);

/* Lifecycle hooks. */
void locachy_xscale_xwayland_ready(void);
void locachy_xscale_xwayland_finish(void);
void locachy_xscale_update(bool force_outputs);
void locachy_xscale_reconfigure(void);

double locachy_xscale_factor(void);
bool locachy_xscale_active(void);
bool locachy_xscale_is_xwayland_surface(const struct wlr_surface *surface);

/* Coordinate conversions between labwc logical layout (L) and X11 space (X). */
int locachy_xscale_size_to_logical(int x_size);
void locachy_xscale_surface_size_to_logical(const struct wlr_surface *surface,
	int ww, int wh, int *out_w, int *out_h);
void locachy_xscale_clear_stale(const struct wlr_surface *surface);
int locachy_xscale_size_to_x(int l_size);
int locachy_xscale_pos_x_to_logical(int x);
int locachy_xscale_pos_y_to_logical(int y);
struct wlr_box locachy_xscale_rect_to_logical(struct wlr_box x_box);
struct wlr_box locachy_xscale_rect_to_x(struct wlr_box l_box);
struct wlr_box locachy_xscale_root_box_x(void);

/* Apply X11 size hints in X11 pixels, then map back to layout size. */
void locachy_xscale_adjust_size(int *w, int *h, int min_w, int min_h,
	int base_w, int base_h, int inc_w, int inc_h,
	int default_min_w, int default_min_h);

/* Scene buffer destination scaling and W-space input coordinate mapping. */
void locachy_xscale_attach_tree(struct wlr_scene_tree *tree);
void locachy_xscale_attach_buffer(struct wlr_scene_buffer *buffer);
void locachy_xscale_node_to_surface(struct wlr_scene_node *node,
	double dx, double dy, double *sx, double *sy);

/* Xwayland client cursor scaling (falls back to stock wlr_cursor_set_surface). */
void locachy_xscale_set_cursor(struct wlr_cursor *cursor,
	struct wlr_surface *surface, int32_t hotspot_x, int32_t hotspot_y);
void locachy_xscale_clear_cursor(void);

#else

#include <wlr/types/wlr_cursor.h>

static inline void
locachy_xscale_init(struct wlr_xdg_output_manager_v1 *stock_xdg_output)
{
	(void)stock_xdg_output;
}

static inline void
locachy_xscale_finish(void)
{
}

static inline bool
locachy_xscale_global_visible(const struct wl_client *client,
		const struct wl_global *global)
{
	(void)client;
	(void)global;
	return true;
}

static inline void
locachy_xscale_update(bool force_outputs)
{
	(void)force_outputs;
}

static inline void
locachy_xscale_reconfigure(void)
{
}

static inline double
locachy_xscale_factor(void)
{
	return 1.0;
}

static inline bool
locachy_xscale_active(void)
{
	return false;
}

static inline bool
locachy_xscale_is_xwayland_surface(const struct wlr_surface *surface)
{
	(void)surface;
	return false;
}

static inline void
locachy_xscale_node_to_surface(struct wlr_scene_node *node,
		double dx, double dy, double *sx, double *sy)
{
	(void)node;
	*sx = dx;
	*sy = dy;
}

static inline void
locachy_xscale_set_cursor(struct wlr_cursor *cursor,
		struct wlr_surface *surface, int32_t hotspot_x, int32_t hotspot_y)
{
	wlr_cursor_set_surface(cursor, surface, hotspot_x, hotspot_y);
}

static inline void
locachy_xscale_clear_cursor(void)
{
}

#endif /* HAVE_XWAYLAND */
#endif /* LABWC_LOCACHY_XSCALE_H */
