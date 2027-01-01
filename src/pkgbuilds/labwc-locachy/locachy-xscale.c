/* SPDX-License-Identifier: GPL-2.0-only */
#define _POSIX_C_SOURCE 200809L
#include "locachy-xscale.h"

#if HAVE_XWAYLAND

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pixman.h>
#include <wayland-server-core.h>
#include <xcb/xcb.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>
#include <wlr/xwayland.h>

#include "buffer.h"
#include "common/macros.h"
#include "common/mem.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "output.h"
#include "view.h"
#include "xdg-output-unstable-v1-protocol.h"
#include "xwayland.h"

#define XSCALE_XDG_OUTPUT_VERSION 3
#define XSCALE_MAX_COORD 32767
#define XSCALE_BASE_DPI 96.0
#define XSCALE_EPS 1e-4

struct xscale_output {
	struct wl_list link;
	struct wl_resource *resource;
	struct wl_resource *wl_output_resource;
	struct wlr_output *wlr_output;
	struct wl_listener wl_output_res_destroy;
	struct wl_listener wlr_output_destroy;
	struct wlr_box last_box;
	bool dirty;
};

struct xscale_surface {
	struct wl_list link;
	struct wlr_scene_buffer *buffer;
	struct wlr_surface *surface;
	wlr_scene_buffer_point_accepts_input_func_t orig_point_accepts_input;
	int stale_w, stale_h;
	double stale_scale;
	struct wl_listener commit;
	struct wl_listener destroy;
};

static struct wlr_xdg_output_manager_v1 *stock_xdg_output_mgr;
static struct wl_global *xdg_output_global;
static struct wl_list xdg_outputs;
static struct wl_list scaled_surfaces;

static struct xscale_layout {
	double scale;
	int x, y, width, height;
} xlayout = { .scale = 1.0 };

static struct xscale_x11 {
	/* X11 DPI / XSettings publisher state on Xwayland's display. */
	xcb_connection_t *conn;
	struct wl_event_source *source;
	xcb_window_t xsettings_win;
	xcb_atom_t atom_resource_manager;
	xcb_atom_t atom_xsettings_s0;
	xcb_atom_t atom_xsettings_settings;
	uint32_t xsettings_serial;
	bool xsettings_owned;
	bool xft_dpi_written;
} x11;

static struct xscale_cursor {
	/* Scaled cursor adapter for Xwayland's SHM cursor surfaces. */
	struct wlr_cursor *cursor;
	struct wlr_surface *surface;
	int32_t hx, hy;
	struct wl_listener commit, destroy;
	struct wl_event_source *frame_idle;
} xcursor;

static struct wl_client *
xwayland_client(void)
{
	return (server.xwayland && server.xwayland->server)
		? server.xwayland->server->client
		: NULL;
}

static bool
is_active_at(double scale)
{
	return scale > 1.0 + XSCALE_EPS;
}

double
locachy_xscale_factor(void)
{
	return xlayout.scale;
}

bool
locachy_xscale_active(void)
{
	return is_active_at(xlayout.scale);
}

bool
locachy_xscale_is_xwayland_surface(const struct wlr_surface *surface)
{
	if (!surface || !surface->resource) {
		return false;
	}
	struct wl_client *xw = xwayland_client();
	return xw && wl_resource_get_client(surface->resource) == xw;
}

/* ---- Coordinate conversions ---- */

static int
scale_size(int size, double scale, bool to_x)
{
	if (size <= 0) {
		return 0;
	}
	if (!is_active_at(scale)) {
		return size;
	}
	return MAX(1, (int)lround(to_x ? (double)size * scale : (double)size / scale));
}

static int
scale_position(int pos, int origin, double scale, bool to_x)
{
	if (!is_active_at(scale)) {
		return pos;
	}
	return to_x ? (int)lround((double)(pos - origin) * scale)
		: (int)lround((double)pos / scale) + origin;
}

/*
 * Shared-edge rounding: map both edges (l and l + size) and subtract so
 * adjacent outputs and maximized/fullscreen windows tile without 1-px seams.
 */
static struct wlr_box
scale_rect(struct wlr_box box, int ox, int oy, double scale, bool to_x)
{
	if (!is_active_at(scale)) {
		return box;
	}
	int x = scale_position(box.x, ox, scale, to_x);
	int y = scale_position(box.y, oy, scale, to_x);
	if (!to_x) {
		return (struct wlr_box){ x, y, scale_size(box.width, scale, false),
			scale_size(box.height, scale, false) };
	}
	return (struct wlr_box){ .x = x, .y = y,
		.width = box.width > 0 ? MAX(1, scale_position(box.x + box.width, ox, scale, true) - x) : 0,
		.height = box.height > 0 ? MAX(1, scale_position(box.y + box.height, oy, scale, true) - y) : 0,
	};
}

int
locachy_xscale_size_to_logical(int x_size)
{
	return scale_size(x_size, xlayout.scale, false);
}

int
locachy_xscale_size_to_x(int l_size)
{
	return scale_size(l_size, xlayout.scale, true);
}

int
locachy_xscale_pos_x_to_logical(int x)
{
	return scale_position(x, xlayout.x, xlayout.scale, false);
}

int
locachy_xscale_pos_y_to_logical(int y)
{
	return scale_position(y, xlayout.y, xlayout.scale, false);
}

struct wlr_box
locachy_xscale_rect_to_logical(struct wlr_box x_box)
{
	return scale_rect(x_box, xlayout.x, xlayout.y, xlayout.scale, false);
}

struct wlr_box
locachy_xscale_rect_to_x(struct wlr_box l_box)
{
	return scale_rect(l_box, xlayout.x, xlayout.y, xlayout.scale, true);
}

struct wlr_box
locachy_xscale_root_box_x(void)
{
	if (xlayout.width > 0 && xlayout.height > 0) {
		return (struct wlr_box){ .x = 0, .y = 0, .width = xlayout.width, .height = xlayout.height };
	}
	struct wlr_box lb = { 0 };
	if (server.output_layout) {
		wlr_output_layout_get_box(server.output_layout, NULL, &lb);
	}
	return scale_rect(lb, xlayout.x, xlayout.y, xlayout.scale, true);
}

void
locachy_xscale_adjust_size(int *w, int *h, int min_w, int min_h,
		int base_w, int base_h, int inc_w, int inc_h,
		int default_min_w, int default_min_h)
{
	struct {
		int *logical;
		int min, base, inc, default_min;
	} axes[] = {
		{ w, min_w, base_w, inc_w, default_min_w },
		{ h, min_h, base_h, inc_h, default_min_h },
	};
	int adjusted[ARRAY_SIZE(axes)];
	for (size_t i = 0; i < ARRAY_SIZE(axes); ++i) {
		int val = scale_size(*axes[i].logical, xlayout.scale, true);
		int min = axes[i].min ? axes[i].min : axes[i].base;
		int base = axes[i].base ? axes[i].base : min;
		int inc = axes[i].inc;
		if (base >= 0 && inc > 0) {
			val = base + (val - base + inc / 2) / inc * inc;
		}
		if (min < 1) {
			min = scale_size(axes[i].default_min, xlayout.scale, true);
		}
		adjusted[i] = scale_size(MAX(val, min), xlayout.scale, false);
	}
	*w = adjusted[0];
	*h = adjusted[1];
}

/* ---- Private zxdg_output_manager_v1 for Xwayland ---- */

static void
xscale_output_res_destroy(struct wl_resource *resource)
{
	struct xscale_output *xo = wl_resource_get_user_data(resource);
	if (!xo) {
		return;
	}
	wl_resource_set_user_data(resource, NULL);
	wl_list_remove(&xo->link);
	wl_list_remove(&xo->wl_output_res_destroy.link);
	wl_list_remove(&xo->wlr_output_destroy.link);
	free(xo);
}

static void
xscale_output_handle_destroy_req(struct wl_client *client,
		struct wl_resource *resource)
{
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zxdg_output_v1_interface xscale_output_impl = {
	.destroy = xscale_output_handle_destroy_req,
};

static void
xscale_output_wl_output_res_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct xscale_output *xo = wl_container_of(listener, xo, wl_output_res_destroy);
	wl_list_remove(&listener->link);
	wl_list_init(&listener->link);
	xo->wl_output_resource = NULL;
}

static void
xscale_output_wlr_output_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct xscale_output *xo = wl_container_of(listener, xo, wlr_output_destroy);
	/* Leave the protocol object inert until its client destroys it. */
	xscale_output_res_destroy(xo->resource);
}

static bool
xscale_output_send_box(struct xscale_output *xo, bool force)
{
	if (!server.output_layout) {
		return false;
	}
	struct wlr_box lb = { 0 };
	wlr_output_layout_get_box(server.output_layout, xo->wlr_output, &lb);
	if (wlr_box_empty(&lb)) {
		return false;
	}
	struct wlr_box xb = locachy_xscale_rect_to_x(lb);
	if (!force && wlr_box_equal(&xo->last_box, &xb)) {
		return false;
	}
	zxdg_output_v1_send_logical_position(xo->resource, xb.x, xb.y);
	zxdg_output_v1_send_logical_size(xo->resource, xb.width, xb.height);
	xo->last_box = xb;
	return true;
}

static void
xscale_output_send_done(struct xscale_output *xo)
{
	uint32_t ver = wl_resource_get_version(xo->resource);
	/* zxdg_output_v1.done is deprecated since v3; v3 uses wl_output.done. */
	if (ver >= 3) {
		if (xo->wl_output_resource
				&& wl_resource_get_version(xo->wl_output_resource)
					>= WL_OUTPUT_DONE_SINCE_VERSION) {
			wl_output_send_done(xo->wl_output_resource);
		}
	} else {
		zxdg_output_v1_send_done(xo->resource);
	}
}

static void
xscale_mgr_get_xdg_output(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *output_resource)
{
	uint32_t ver = wl_resource_get_version(manager_resource);
	struct wl_resource *res = wl_resource_create(client,
		&zxdg_output_v1_interface, ver, id);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(res, &xscale_output_impl, NULL,
		xscale_output_res_destroy);

	struct wlr_output *wlr_output = wlr_output_from_resource(output_resource);
	if (!wlr_output) {
		return;
	}

	struct xscale_output *xo = znew(*xo);
	xo->resource = res;
	xo->wl_output_resource = output_resource;
	xo->wlr_output = wlr_output;
	xo->wl_output_res_destroy.notify = xscale_output_wl_output_res_destroy;
	wl_resource_add_destroy_listener(output_resource, &xo->wl_output_res_destroy);
	xo->wlr_output_destroy.notify = xscale_output_wlr_output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &xo->wlr_output_destroy);
	wl_list_insert(&xdg_outputs, &xo->link);
	wl_resource_set_user_data(res, xo);

	bool has_box = xscale_output_send_box(xo, true);
	if (ver >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION && wlr_output->name) {
		zxdg_output_v1_send_name(res, wlr_output->name);
	}
	if (ver >= ZXDG_OUTPUT_V1_DESCRIPTION_SINCE_VERSION && wlr_output->description) {
		zxdg_output_v1_send_description(res, wlr_output->description);
	}
	if (has_box) {
		xscale_output_send_done(xo);
	}
}

static const struct zxdg_output_manager_v1_interface xscale_mgr_impl = {
	.destroy = xscale_output_handle_destroy_req,
	.get_xdg_output = xscale_mgr_get_xdg_output,
};

static void
xscale_mgr_bind(struct wl_client *client, void *data, uint32_t version,
		uint32_t id)
{
	(void)data;
	struct wl_resource *res = wl_resource_create(client,
		&zxdg_output_manager_v1_interface, version, id);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(res, &xscale_mgr_impl, NULL, NULL);
}

/* ---- Scene buffer scaling and input hit-testing ---- */

static void
xscale_buffer_coordinates(const struct wlr_scene_buffer *buffer, const struct wlr_surface *surface,
		double *x, double *y, double fallback)
{
	int ww = surface->current.width, wh = surface->current.height;
	int dw = buffer->dst_width, dh = buffer->dst_height;
	if (ww > 0 && wh > 0 && dw > 0 && dh > 0) {
		if (fallback != 1.0 || dw != ww || dh != wh) {
			*x = *x * (double)ww / (double)dw;
			*y = *y * (double)wh / (double)dh;
		}
	} else {
		*x *= fallback;
		*y *= fallback;
	}
}

static bool
xscale_point_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buffer);
	if (!ss || !ss->surface || ss->surface->current.width <= 0 || ss->surface->current.height <= 0) {
		return false;
	}
	xscale_buffer_coordinates(buffer, ss->surface, sx, sy, 1.0);
	return wlr_surface_point_accepts_input(ss->surface, *sx, *sy);
}

static void
xscale_surface_apply(struct xscale_surface *xs)
{
	struct wlr_surface *surface = xs->surface;
	struct wlr_scene_buffer *buf = xs->buffer;
	int ww = surface->current.width;
	int wh = surface->current.height;

	if (xs->stale_w && (ww != xs->stale_w || wh != xs->stale_h)) {
		xs->stale_w = 0;
	}
	double eff_scale = xs->stale_w ? xs->stale_scale : xlayout.scale;

	bool scaled = is_active_at(eff_scale) || is_active_at(xlayout.scale);
	buf->point_accepts_input = scaled ? xscale_point_accepts_input : xs->orig_point_accepts_input;
	if (ww <= 0 || wh <= 0) {
		return;
	}

	int dw = scale_size(ww, eff_scale, false);
	int dh = scale_size(wh, eff_scale, false);
	if (buf->dst_width != dw || buf->dst_height != dh) {
		wlr_scene_buffer_set_dest_size(buf, dw, dh);
		if (!scaled) {
			wlr_scene_buffer_set_opaque_region(buf, &surface->opaque_region);
		}
	}
	if (!scaled) {
		return;
	}

	/*
	 * wlroots clips, rather than scales, opaque_region against dst_size.
	 * Only advertise full opacity if the entire W-space surface is opaque;
	 * otherwise clear it conservatively so alpha/shaped windows never smear.
	 */
	pixman_box32_t full = { 0, 0, ww, wh };
	pixman_region32_t opaque;
	if (pixman_region32_contains_rectangle(&surface->opaque_region, &full)
			== PIXMAN_REGION_IN) {
		pixman_region32_init_rect(&opaque, 0, 0, dw, dh);
	} else {
		pixman_region32_init(&opaque);
	}
	wlr_scene_buffer_set_opaque_region(buf, &opaque);
	pixman_region32_fini(&opaque);
}

void
locachy_xscale_surface_size_to_logical(const struct wlr_surface *surface,
		int ww, int wh, int *out_w, int *out_h)
{
	double eff_scale = xlayout.scale;
	if (xdg_output_global && surface) {
		struct xscale_surface *xs;
		wl_list_for_each(xs, &scaled_surfaces, link) {
			if (xs->surface != surface) {
				continue;
			}
			if (xs->stale_w && ww == xs->stale_w && wh == xs->stale_h) {
				eff_scale = xs->stale_scale;
			}
			break;
		}
	}
	*out_w = scale_size(ww, eff_scale, false);
	*out_h = scale_size(wh, eff_scale, false);
}

void
locachy_xscale_clear_stale(const struct wlr_surface *surface)
{
	if (!xdg_output_global || !surface) {
		return;
	}
	struct xscale_surface *xs;
	wl_list_for_each(xs, &scaled_surfaces, link) {
		if (xs->surface == surface) {
			xs->stale_w = 0;
		}
	}
}

static void
xscale_surface_handle_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct xscale_surface *xs = wl_container_of(listener, xs, commit);
	xscale_surface_apply(xs);
}

static void
xscale_surface_handle_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct xscale_surface *xs = wl_container_of(listener, xs, destroy);
	wl_list_remove(&xs->link);
	wl_list_remove(&xs->commit.link);
	wl_list_remove(&xs->destroy.link);
	free(xs);
}

void
locachy_xscale_attach_buffer(struct wlr_scene_buffer *buffer)
{
	if (!xdg_output_global || !buffer) {
		return;
	}
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buffer);
	if (!ss || !ss->surface) {
		return;
	}
	struct xscale_surface *existing;
	wl_list_for_each(existing, &scaled_surfaces, link) {
		if (existing->buffer == buffer) {
			xscale_surface_apply(existing);
			return;
		}
	}
	struct xscale_surface *xs = znew(*xs);
	xs->buffer = buffer;
	xs->surface = ss->surface;
	xs->orig_point_accepts_input = buffer->point_accepts_input;
	xs->commit.notify = xscale_surface_handle_commit;
	wl_signal_add(&ss->surface->events.commit, &xs->commit);
	xs->destroy.notify = xscale_surface_handle_destroy;
	wl_signal_add(&buffer->node.events.destroy, &xs->destroy);
	wl_list_insert(&scaled_surfaces, &xs->link);
	xscale_surface_apply(xs);
}

void
locachy_xscale_attach_tree(struct wlr_scene_tree *tree)
{
	if (!xdg_output_global || !tree) {
		return;
	}
	struct wlr_scene_node *node;
	wl_list_for_each(node, &tree->children, link) {
		if (node->type == WLR_SCENE_NODE_BUFFER) {
			locachy_xscale_attach_buffer(wlr_scene_buffer_from_node(node));
		} else if (node->type == WLR_SCENE_NODE_TREE) {
			locachy_xscale_attach_tree(wlr_scene_tree_from_node(node));
		}
	}
}

void
locachy_xscale_node_to_surface(struct wlr_scene_node *node,
		double dx, double dy, double *sx, double *sy)
{
	*sx = dx;
	*sy = dy;
	if (!node || node->type != WLR_SCENE_NODE_BUFFER || !is_active_at(xlayout.scale)) {
		return;
	}
	struct wlr_scene_buffer *buf = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buf);
	if (!ss || !ss->surface || !locachy_xscale_is_xwayland_surface(ss->surface)) {
		return;
	}
	xscale_buffer_coordinates(buf, ss->surface, sx, sy, xlayout.scale);
}

/* ---- Xwayland client cursor surface scaling ---- */

static void
xscale_cursor_frame_idle_cb(void *data)
{
	(void)data;
	xcursor.frame_idle = NULL;
	if (!xcursor.surface) {
		return;
	}
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_surface_send_frame_done(xcursor.surface, &now);
}

static void
xscale_cursor_apply(void)
{
	if (!xcursor.cursor || !xcursor.surface) {
		return;
	}
	if (!xcursor.surface->buffer) {
		wlr_cursor_unset_image(xcursor.cursor);
		return;
	}
	int32_t hx = (int32_t)lround((double)xcursor.hx / xlayout.scale);
	int32_t hy = (int32_t)lround((double)xcursor.hy / xlayout.scale);

	/*
	 * Copy SHM cursor pixels so we never keep Xwayland's reusable SHM buffer
	 * locked across frames, then deliver frame_done for animated cursors.
	 */
	struct lab_data_buffer *copy =
		buffer_create_from_wlr_buffer(&xcursor.surface->buffer->base);
	struct wlr_buffer *buf = copy ? &copy->base : &xcursor.surface->buffer->base;
	wlr_cursor_set_buffer(xcursor.cursor, buf, hx, hy, (float)xlayout.scale);
	if (copy) {
		wlr_buffer_drop(&copy->base);
	}

	if (!xcursor.frame_idle && server.wl_event_loop) {
		xcursor.frame_idle = wl_event_loop_add_idle(server.wl_event_loop,
			xscale_cursor_frame_idle_cb, NULL);
	}
}

static void
xscale_cursor_event(struct wl_listener *listener, void *data)
{
	(void)data;
	if (listener == &xcursor.destroy) {
		locachy_xscale_clear_cursor();
		return;
	}
	if (!xcursor.surface) {
		return;
	}
	xcursor.hx -= xcursor.surface->current.dx;
	xcursor.hy -= xcursor.surface->current.dy;
	xscale_cursor_apply();
}

void
locachy_xscale_clear_cursor(void)
{
	if (xcursor.frame_idle) {
		wl_event_source_remove(xcursor.frame_idle);
	}
	if (xcursor.surface) {
		wl_list_remove(&xcursor.commit.link);
		wl_list_remove(&xcursor.destroy.link);
	}
	xcursor = (struct xscale_cursor){ 0 };
}

void
locachy_xscale_set_cursor(struct wlr_cursor *cursor,
		struct wlr_surface *surface, int32_t hotspot_x, int32_t hotspot_y)
{
	locachy_xscale_clear_cursor();
	if (!surface || !is_active_at(xlayout.scale)
			|| !locachy_xscale_is_xwayland_surface(surface)) {
		wlr_cursor_set_surface(cursor, surface, hotspot_x, hotspot_y);
		return;
	}
	xcursor.cursor = cursor;
	xcursor.surface = surface;
	xcursor.hx = hotspot_x;
	xcursor.hy = hotspot_y;
	xcursor.commit.notify = xscale_cursor_event;
	wl_signal_add(&surface->events.commit, &xcursor.commit);
	xcursor.destroy.notify = xscale_cursor_event;
	wl_signal_add(&surface->events.destroy, &xcursor.destroy);
	xscale_cursor_apply();
}

static void
xscale_update_root_cursor(void)
{
	if (!server.xwayland || !server.seat.xcursor_manager) {
		return;
	}
	float s = (float)(is_active_at(xlayout.scale) ? xlayout.scale : 1.0);
	wlr_xcursor_manager_load(server.seat.xcursor_manager, s);
	struct wlr_xcursor *theme_cursor = wlr_xcursor_manager_get_xcursor(
		server.seat.xcursor_manager, XCURSOR_DEFAULT, s);
	if (!theme_cursor || theme_cursor->image_count == 0) {
		return;
	}
	struct wlr_xcursor_image *image = theme_cursor->images[0];
	struct wlr_buffer *buf = wlr_xcursor_image_get_buffer(image);
	if (buf) {
		wlr_xwayland_set_cursor(server.xwayland, buf,
			image->hotspot_x, image->hotspot_y);
	}
}

/* ---- X11 RESOURCE_MANAGER (Xft.dpi) & _XSETTINGS_S0 publisher ---- */

static void
xconn_disconnect(void)
{
	if (x11.source) {
		wl_event_source_remove(x11.source);
	}
	if (x11.conn) {
		if (x11.xsettings_win != XCB_NONE) {
			xcb_destroy_window(x11.conn, x11.xsettings_win);
			xcb_flush(x11.conn);
		}
		xcb_disconnect(x11.conn);
	}
	uint32_t serial = x11.xsettings_serial;
	x11 = (struct xscale_x11){ .xsettings_serial = serial };
}

static void
xconn_update_xsettings(void)
{
	if (!x11.xsettings_owned || x11.xsettings_win == XCB_NONE
			|| x11.atom_xsettings_settings == XCB_ATOM_NONE) {
		return;
	}
	uint32_t serial = ++x11.xsettings_serial;
	int32_t dpi = (int32_t)lround(XSCALE_BASE_DPI
		* (is_active_at(xlayout.scale) ? xlayout.scale : 1.0) * 1024.0);
	/* Keep the integer window scale at one and carry fractional DPI separately. */
	const struct {
		char name[sizeof("Gdk/WindowScalingFactor")];
		int32_t value;
	} settings[] = {
		{ "Gdk/UnscaledDPI", dpi }, { "Gdk/WindowScalingFactor", 1 }, { "Xft/DPI", dpi },
	};
	const uint32_t count = ARRAY_SIZE(settings);
	uint8_t buf[12 + ARRAY_SIZE(settings) * (12 + ((sizeof(settings[0].name) + 3) & ~3u))] = { 0 };
	buf[0] = xcb_get_setup(x11.conn)->image_byte_order;
	memcpy(buf + 4, &serial, sizeof(serial));
	memcpy(buf + 8, &count, sizeof(count));
	uint8_t *next = buf + 12;
	for (size_t i = 0; i < count; ++i) {
		uint16_t len = strlen(settings[i].name);
		size_t padded = (len + 3u) & ~3u;
		/* The zero-initialized type byte identifies XSettingsTypeInteger. */
		memcpy(next + 2, &len, sizeof(len));
		memcpy(next + 4, settings[i].name, len);
		next += 4 + padded;
		memcpy(next, &serial, sizeof(serial));
		memcpy(next + 4, &settings[i].value, sizeof(settings[i].value));
		next += 8;
	}
	xcb_change_property(x11.conn, XCB_PROP_MODE_REPLACE, x11.xsettings_win,
		x11.atom_xsettings_settings, x11.atom_xsettings_settings, 8,
		(uint32_t)(next - buf), buf);
}

static void
xconn_publish_dpi(bool sync)
{
	if (!x11.conn || xcb_connection_has_error(x11.conn)) {
		return;
	}
	const xcb_setup_t *setup = xcb_get_setup(x11.conn);
	xcb_screen_t *screen = xcb_setup_roots_iterator(setup).data;
	if (!screen) {
		return;
	}
	bool want_dpi = is_active_at(xlayout.scale);
	if (x11.atom_resource_manager != XCB_ATOM_NONE && (want_dpi || x11.xft_dpi_written)) {
		xcb_get_property_cookie_t cookie = xcb_get_property(x11.conn, 0, screen->root,
			x11.atom_resource_manager, XCB_ATOM_STRING, 0, 1u << 16);
		xcb_get_property_reply_t *reply = xcb_get_property_reply(x11.conn, cookie, NULL);
		const char *old = NULL;
		size_t old_len = 0;
		if (reply && reply->type == XCB_ATOM_STRING && reply->format == 8) {
			old = xcb_get_property_value(reply);
			old_len = (size_t)xcb_get_property_value_length(reply);
		}
		char *out = NULL;
		size_t out_len = 0;
		FILE *f = open_memstream(&out, &out_len);
		if (f) {
			/* Preserve every resource line other than our Xft.dpi entry. */
			for (size_t pos = 0; old && pos < old_len; ) {
				const char *nl = memchr(old + pos, '\n', old_len - pos);
				size_t line_len = nl ? (size_t)(nl - (old + pos)) : (old_len - pos);
				const char *line = old + pos;
				size_t skip = 0;
				while (skip < line_len && (line[skip] == ' ' || line[skip] == '\t')) {
					skip++;
				}
				if (line_len > 0 && !(line_len - skip >= 8 && !strncmp(line + skip, "Xft.dpi:", 8))) {
					fwrite(line, 1, line_len, f);
					fputc('\n', f);
				}
				pos += line_len + (nl ? 1 : 0);
			}
			if (want_dpi) {
				fprintf(f, "Xft.dpi:\t%ld\n", lround(XSCALE_BASE_DPI * xlayout.scale));
			}
			x11.xft_dpi_written = want_dpi;
			fclose(f);
		}
		free(reply);
		if (out) {
			if (out_len > 0) {
				xcb_change_property(x11.conn, XCB_PROP_MODE_REPLACE, screen->root,
					x11.atom_resource_manager, XCB_ATOM_STRING, 8,
					(uint32_t)out_len, out);
			} else {
				xcb_delete_property(x11.conn, screen->root, x11.atom_resource_manager);
			}
			free(out);
		}
	}
	xconn_update_xsettings();
	xcb_flush(x11.conn);
	if (sync) {
		free(xcb_get_input_focus_reply(x11.conn,
			xcb_get_input_focus(x11.conn), NULL));
	}
}

static int
xconn_handle_events(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)data;
	if (!x11.conn) {
		return 0;
	}
	if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
			|| xcb_connection_has_error(x11.conn)) {
		xconn_disconnect();
		return 0;
	}
	xcb_generic_event_t *ev;
	while ((ev = xcb_poll_for_event(x11.conn)) != NULL) {
		if ((ev->response_type & 0x7f) == XCB_SELECTION_CLEAR) {
			xcb_selection_clear_event_t *sc = (xcb_selection_clear_event_t *)ev;
			if (sc->selection == x11.atom_xsettings_s0
					&& sc->owner == x11.xsettings_win) {
				wlr_log(WLR_INFO,
					"locachy-xscale: yielding _XSETTINGS_S0 to another manager");
				x11.xsettings_owned = false;
			}
		}
		free(ev);
	}
	if (xcb_connection_has_error(x11.conn)) {
		xconn_disconnect();
	}
	return 0;
}

void
locachy_xscale_xwayland_ready(void)
{
	xconn_disconnect();
	if (!server.xwayland || !server.xwayland->display_name) {
		return;
	}
	x11.conn = xcb_connect(server.xwayland->display_name, NULL);
	if (!x11.conn || xcb_connection_has_error(x11.conn)) {
		wlr_log(WLR_ERROR,
			"locachy-xscale: cannot connect XCB to %s for DPI sync",
			server.xwayland->display_name);
		xconn_disconnect();
		return;
	}

	const xcb_setup_t *setup = xcb_get_setup(x11.conn);
	xcb_screen_t *screen = xcb_setup_roots_iterator(setup).data;
	if (!screen) {
		xconn_disconnect();
		return;
	}

	xcb_atom_t manager = XCB_ATOM_NONE;
	const struct { const char *name; xcb_atom_t *atom; } atoms[] = {
		{ "RESOURCE_MANAGER", &x11.atom_resource_manager },
		{ "_XSETTINGS_S0", &x11.atom_xsettings_s0 },
		{ "_XSETTINGS_SETTINGS", &x11.atom_xsettings_settings },
		{ "MANAGER", &manager },
	};
	xcb_intern_atom_cookie_t cookies[ARRAY_SIZE(atoms)];
	for (size_t i = 0; i < ARRAY_SIZE(atoms); ++i) {
		cookies[i] = xcb_intern_atom(x11.conn, 0, strlen(atoms[i].name), atoms[i].name);
	}
	for (size_t i = 0; i < ARRAY_SIZE(atoms); ++i) {
		xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(x11.conn, cookies[i], NULL);
		*atoms[i].atom = reply ? reply->atom : XCB_ATOM_NONE;
		free(reply);
	}

	/* Claim _XSETTINGS_S0 only if no other XSettings daemon owns it. */
	if (x11.atom_xsettings_s0 != XCB_ATOM_NONE
			&& x11.atom_xsettings_settings != XCB_ATOM_NONE) {
		xcb_get_selection_owner_reply_t *owner =
			xcb_get_selection_owner_reply(x11.conn,
				xcb_get_selection_owner(x11.conn, x11.atom_xsettings_s0), NULL);
		bool free_slot = !owner || owner->owner == XCB_NONE;
		free(owner);

		if (free_slot) {
			x11.xsettings_win = xcb_generate_id(x11.conn);
			uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
			xcb_create_window(x11.conn, XCB_COPY_FROM_PARENT, x11.xsettings_win,
				screen->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
				XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);
			xcb_set_selection_owner(x11.conn, x11.xsettings_win, x11.atom_xsettings_s0,
				XCB_CURRENT_TIME);
			owner = xcb_get_selection_owner_reply(x11.conn,
				xcb_get_selection_owner(x11.conn, x11.atom_xsettings_s0), NULL);
			if (owner && owner->owner == x11.xsettings_win) {
				x11.xsettings_owned = true;
				xconn_update_xsettings();
				if (manager != XCB_ATOM_NONE) {
					xcb_client_message_event_t msg = {
						.response_type = XCB_CLIENT_MESSAGE,
						.format = 32,
						.window = screen->root,
						.type = manager,
						.data.data32 = { XCB_CURRENT_TIME, x11.atom_xsettings_s0,
							x11.xsettings_win },
					};
					xcb_send_event(x11.conn, 0, screen->root,
						XCB_EVENT_MASK_STRUCTURE_NOTIFY,
						(const char *)&msg);
				}
			}
			free(owner);
		}
	}

	/* Commit initial RESOURCE_MANAGER and XSettings before xinitrc publishes DISPLAY. */
	xconn_publish_dpi(/* sync */ true);
	xscale_update_root_cursor();

	int fd = xcb_get_file_descriptor(x11.conn);
	if (fd >= 0 && server.wl_event_loop) {
		x11.source = wl_event_loop_add_fd(server.wl_event_loop, fd,
			WL_EVENT_READABLE, xconn_handle_events, NULL);
	}
}

void
locachy_xscale_xwayland_finish(void)
{
	locachy_xscale_clear_cursor();
	xconn_disconnect();
}

/* ---- Scale calculation and live updates ---- */

static struct xscale_layout
compute_target(void)
{
	double scale = 1.0;
	int min_x = 0, min_y = 0, max_x = INT_MIN, max_y = INT_MIN;

	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		/*
		 * Use outputs configured in the layout (scene_output != NULL),
		 * not raw wlr_output->enabled, so idle DPMS blanking never
		 * collapses Xwayland scale while the monitor sleeps.
		 */
		if (!output->scene_output || !server.output_layout) {
			continue;
		}
		struct wlr_box lb = { 0 };
		wlr_output_layout_get_box(server.output_layout,
			output->wlr_output, &lb);
		if (wlr_box_empty(&lb)) {
			continue;
		}
		min_x = MIN(min_x, lb.x);
		min_y = MIN(min_y, lb.y);
		max_x = MAX(max_x, lb.x + lb.width);
		max_y = MAX(max_y, lb.y + lb.height);
		if (rc.xwayland_native_scale && output->wlr_output->scale > scale) {
			scale = output->wlr_output->scale;
		}
	}

	if (is_active_at(scale)) {
		long rw = lround((double)(max_x - min_x) * scale);
		long rh = lround((double)(max_y - min_y) * scale);
		if (rw <= XSCALE_MAX_COORD && rh <= XSCALE_MAX_COORD) {
			return (struct xscale_layout){ scale, min_x, min_y, (int)rw, (int)rh };
		}
		wlr_log(WLR_ERROR,
			"locachy-xscale: scaled layout %ldx%ld exceeds X11 limit %d; falling back to 1.0",
			rw, rh, XSCALE_MAX_COORD);
	}
	return (struct xscale_layout){ .scale = 1.0, .width = MAX(0, max_x), .height = MAX(0, max_y) };
}

struct unmanaged_snapshot {
	struct xwayland_unmanaged *unmanaged;
	struct wlr_box logical;
};

static void
reconfigure_all_xwayland(struct xscale_layout old)
{
	/* Snapshot unmanaged surfaces in L under old mapping before updating them. */
	size_t nunmanaged = wl_list_length(&server.unmanaged_surfaces);
	struct unmanaged_snapshot *snaps = nunmanaged
		? xzalloc(nunmanaged * sizeof(*snaps)) : NULL;
	size_t n = 0;
	struct xwayland_unmanaged *u;
	wl_list_for_each(u, &server.unmanaged_surfaces, link) {
		if (!u->xwayland_surface || !u->node) {
			continue;
		}
		struct wlr_xwayland_surface *xs = u->xwayland_surface;
		struct wlr_box old_x = { xs->x, xs->y, xs->width, xs->height };
		snaps[n].unmanaged = u;
		snaps[n].logical = scale_rect(old_x, old.x, old.y, old.scale, false);
		n++;
	}

	/* Update all tracked scene buffers, holding old-scale dest size until resized. */
	struct xscale_surface *surf;
	wl_list_for_each(surf, &scaled_surfaces, link) {
		if (fabs(xlayout.scale - old.scale) > XSCALE_EPS
				&& surf->surface->current.width > 0
				&& surf->surface->current.height > 0
				&& !surf->stale_w) {
			surf->stale_w = surf->surface->current.width;
			surf->stale_h = surf->surface->current.height;
			surf->stale_scale = old.scale;
		}
		xscale_surface_apply(surf);
	}

	/* Reconfigure managed Xwayland views (both mapped and pending-unmapped). */
	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		if (view->type != LAB_XWAYLAND_VIEW) {
			continue;
		}
		if (!view->mapped && wlr_box_empty(&view->pending)) {
			continue;
		}
		view->impl->configure(view, view->pending);
	}

	/* Reconfigure mapped unmanaged Xwayland popups/menus into the new X space. */
	for (size_t i = 0; i < n; i++) {
		struct xwayland_unmanaged *um = snaps[i].unmanaged;
		struct wlr_box new_x = locachy_xscale_rect_to_x(snaps[i].logical);
		wlr_xwayland_surface_configure(um->xwayland_surface,
			new_x.x, new_x.y, new_x.width, new_x.height);
		wlr_scene_node_set_position(um->node,
			snaps[i].logical.x, snaps[i].logical.y);
	}
	free(snaps);

	xwayland_update_workarea();
	xscale_update_root_cursor();
	xconn_publish_dpi(/* sync */ false);
	xwayland_flush();
}

static bool
update_layout(bool force_outputs)
{
	if (!xdg_output_global) {
		return false;
	}
	struct xscale_layout old = xlayout;
	xlayout = compute_target();
	bool changed = fabs(xlayout.scale - old.scale) > XSCALE_EPS || xlayout.x != old.x || xlayout.y != old.y;
	if (changed) {
		wlr_log(WLR_INFO,
			"locachy-xscale: mode=%s scale=%.4f origin=%d,%d root=%dx%d",
			rc.xwayland_native_scale ? "native" : "system",
			xlayout.scale, xlayout.x, xlayout.y, xlayout.width, xlayout.height);
	}

	struct xscale_output *xo;
	wl_list_for_each(xo, &xdg_outputs, link) {
		xo->dirty = xscale_output_send_box(xo, force_outputs || changed);
	}
	wl_list_for_each(xo, &xdg_outputs, link) {
		if (xo->dirty) {
			xscale_output_send_done(xo);
			xo->dirty = false;
		}
	}
	if (changed) {
		reconfigure_all_xwayland(old);
		cursor_update_focus();
		cursor_update_image(&server.seat);
	}
	return changed;
}

void
locachy_xscale_update(bool force_outputs)
{
	update_layout(force_outputs);
}

void
locachy_xscale_reconfigure(void)
{
	if (update_layout(false)) {
		output_update_all_usable_areas(/* layout_changed */ false);
	}
}

bool
locachy_xscale_global_visible(const struct wl_client *client,
		const struct wl_global *global)
{
	if (!xdg_output_global || !stock_xdg_output_mgr) {
		return true;
	}
	struct wl_client *xw = xwayland_client();
	if (global == xdg_output_global) {
		return client && client == xw;
	}
	if (global == stock_xdg_output_mgr->global) {
		return !xw || client != xw;
	}
	return true;
}

void
locachy_xscale_init(struct wlr_xdg_output_manager_v1 *stock_xdg_output)
{
	wl_list_init(&xdg_outputs);
	wl_list_init(&scaled_surfaces);
	stock_xdg_output_mgr = stock_xdg_output;
	xlayout = (struct xscale_layout){ .scale = 1.0 };

	xdg_output_global = wl_global_create(server.wl_display,
		&zxdg_output_manager_v1_interface, XSCALE_XDG_OUTPUT_VERSION,
		NULL, xscale_mgr_bind);
	if (!xdg_output_global) {
		wlr_log(WLR_ERROR,
			"locachy-xscale: failed to create private zxdg_output_manager_v1; keeping system scaling");
	}
}

void
locachy_xscale_finish(void)
{
	locachy_xscale_xwayland_finish();

	struct xscale_surface *xs, *xs_tmp;
	wl_list_for_each_safe(xs, xs_tmp, &scaled_surfaces, link) {
		xscale_surface_handle_destroy(&xs->destroy, NULL);
	}

	struct xscale_output *xo, *xo_tmp;
	wl_list_for_each_safe(xo, xo_tmp, &xdg_outputs, link) {
		xscale_output_res_destroy(xo->resource);
	}

	if (xdg_output_global) {
		wl_global_destroy(xdg_output_global);
		xdg_output_global = NULL;
	}
	stock_xdg_output_mgr = NULL;
}

#endif /* HAVE_XWAYLAND */
