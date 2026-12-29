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
	bool has_last_box;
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
static bool initialized;

static double xscale = 1.0;
static int origin_x;
static int origin_y;
static int root_w;
static int root_h;

/* X11 DPI / XSettings publisher state on Xwayland's display. */
static xcb_connection_t *xconn;
static struct wl_event_source *xconn_source;
static xcb_window_t xsettings_win;
static xcb_atom_t atom_resource_manager;
static xcb_atom_t atom_xsettings_s0;
static xcb_atom_t atom_xsettings_settings;
static xcb_atom_t atom_manager;
static uint32_t xsettings_serial;
static bool xsettings_owned;
static bool xft_dpi_written;

/* Scaled cursor adapter for Xwayland's SHM cursor surfaces. */
static struct wlr_cursor *cursor_cur;
static struct wlr_surface *cursor_surface;
static int32_t cursor_hx;
static int32_t cursor_hy;
static struct wl_listener cursor_commit;
static struct wl_listener cursor_destroy;
static struct wl_event_source *cursor_frame_idle;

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
	return xscale;
}

bool
locachy_xscale_active(void)
{
	return is_active_at(xscale);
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
size_to_logical_at(int x_size, double scale)
{
	if (x_size <= 0) {
		return 0;
	}
	if (!is_active_at(scale)) {
		return x_size;
	}
	int v = (int)lround((double)x_size / scale);
	return v < 1 ? 1 : v;
}

static int
size_to_x_at(int l_size, double scale)
{
	if (l_size <= 0) {
		return 0;
	}
	if (!is_active_at(scale)) {
		return l_size;
	}
	int v = (int)lround((double)l_size * scale);
	return v < 1 ? 1 : v;
}

static int
pos_to_logical_at(int x, int ox, double scale)
{
	if (!is_active_at(scale)) {
		return x;
	}
	return (int)lround((double)x / scale) + ox;
}

static int
pos_to_x_at(int l, int ox, double scale)
{
	if (!is_active_at(scale)) {
		return l;
	}
	return (int)lround((double)(l - ox) * scale);
}

/*
 * Shared-edge rounding: map both edges (l and l + size) and subtract so
 * adjacent outputs and maximized/fullscreen windows tile without 1-px seams.
 */
static struct wlr_box
rect_to_x_at(struct wlr_box l_box, int ox, int oy, double scale)
{
	if (!is_active_at(scale)) {
		return l_box;
	}
	int x1 = pos_to_x_at(l_box.x, ox, scale);
	int y1 = pos_to_x_at(l_box.y, oy, scale);
	int w = 0;
	int h = 0;
	if (l_box.width > 0) {
		int x2 = pos_to_x_at(l_box.x + l_box.width, ox, scale);
		w = x2 - x1;
		if (w < 1) {
			w = 1;
		}
	}
	if (l_box.height > 0) {
		int y2 = pos_to_x_at(l_box.y + l_box.height, oy, scale);
		h = y2 - y1;
		if (h < 1) {
			h = 1;
		}
	}
	return (struct wlr_box){ .x = x1, .y = y1, .width = w, .height = h };
}

static struct wlr_box
rect_to_logical_at(struct wlr_box x_box, int ox, int oy, double scale)
{
	if (!is_active_at(scale)) {
		return x_box;
	}
	return (struct wlr_box){
		.x = pos_to_logical_at(x_box.x, ox, scale),
		.y = pos_to_logical_at(x_box.y, oy, scale),
		.width = size_to_logical_at(x_box.width, scale),
		.height = size_to_logical_at(x_box.height, scale),
	};
}

int
locachy_xscale_size_to_logical(int x_size)
{
	return size_to_logical_at(x_size, xscale);
}

int
locachy_xscale_size_to_x(int l_size)
{
	return size_to_x_at(l_size, xscale);
}

int
locachy_xscale_pos_x_to_logical(int x)
{
	return pos_to_logical_at(x, origin_x, xscale);
}

int
locachy_xscale_pos_y_to_logical(int y)
{
	return pos_to_logical_at(y, origin_y, xscale);
}

struct wlr_box
locachy_xscale_rect_to_logical(struct wlr_box x_box)
{
	return rect_to_logical_at(x_box, origin_x, origin_y, xscale);
}

struct wlr_box
locachy_xscale_rect_to_x(struct wlr_box l_box)
{
	return rect_to_x_at(l_box, origin_x, origin_y, xscale);
}

struct wlr_box
locachy_xscale_root_box_x(void)
{
	if (root_w > 0 && root_h > 0) {
		return (struct wlr_box){ .x = 0, .y = 0, .width = root_w, .height = root_h };
	}
	struct wlr_box lb = { 0 };
	if (server.output_layout) {
		wlr_output_layout_get_box(server.output_layout, NULL, &lb);
	}
	return rect_to_x_at(lb, origin_x, origin_y, xscale);
}

static int
round_inc(int val, int base, int inc)
{
	if (base < 0 || inc <= 0) {
		return val;
	}
	return base + (val - base + inc / 2) / inc * inc;
}

void
locachy_xscale_adjust_size(int *w, int *h, int min_w, int min_h,
		int base_w, int base_h, int inc_w, int inc_h,
		int default_min_w, int default_min_h)
{
	int xw = size_to_x_at(*w, xscale);
	int xh = size_to_x_at(*h, xscale);

	if (!min_w) {
		min_w = base_w;
	} else if (!base_w) {
		base_w = min_w;
	}
	if (!min_h) {
		min_h = base_h;
	} else if (!base_h) {
		base_h = min_h;
	}

	xw = round_inc(xw, base_w, inc_w);
	xh = round_inc(xh, base_h, inc_h);

	if (min_w < 1) {
		min_w = size_to_x_at(default_min_w, xscale);
	}
	if (min_h < 1) {
		min_h = size_to_x_at(default_min_h, xscale);
	}
	if (xw < min_w) {
		xw = min_w;
	}
	if (xh < min_h) {
		xh = min_h;
	}
	*w = size_to_logical_at(xw, xscale);
	*h = size_to_logical_at(xh, xscale);
}

/* ---- Private zxdg_output_manager_v1 for Xwayland ---- */

static void
xscale_output_destroy_record(struct xscale_output *xo)
{
	wl_list_remove(&xo->link);
	if (xo->wl_output_res_destroy.link.next) {
		wl_list_remove(&xo->wl_output_res_destroy.link);
	}
	if (xo->wlr_output_destroy.link.next) {
		wl_list_remove(&xo->wlr_output_destroy.link);
	}
	if (xo->resource) {
		wl_resource_set_user_data(xo->resource, NULL);
	}
	free(xo);
}

static void
xscale_output_res_destroy(struct wl_resource *resource)
{
	struct xscale_output *xo = wl_resource_get_user_data(resource);
	if (!xo) {
		return;
	}
	xo->resource = NULL;
	xscale_output_destroy_record(xo);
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
	struct xscale_output *xo =
		wl_container_of(listener, xo, wl_output_res_destroy);
	wl_list_remove(&xo->wl_output_res_destroy.link);
	xo->wl_output_res_destroy.link.next = NULL;
	xo->wl_output_resource = NULL;
}

static void
xscale_output_wlr_output_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct xscale_output *xo =
		wl_container_of(listener, xo, wlr_output_destroy);
	wl_list_remove(&xo->wlr_output_destroy.link);
	xo->wlr_output_destroy.link.next = NULL;
	xo->wlr_output = NULL;
}

static bool
xscale_output_compute_box(struct xscale_output *xo, struct wlr_box *out)
{
	if (!xo->wlr_output || !server.output_layout) {
		return false;
	}
	struct wlr_box lb = { 0 };
	wlr_output_layout_get_box(server.output_layout, xo->wlr_output, &lb);
	if (wlr_box_empty(&lb)) {
		return false;
	}
	*out = rect_to_x_at(lb, origin_x, origin_y, xscale);
	return true;
}

static void
xscale_output_send_done(struct xscale_output *xo)
{
	if (!xo->resource) {
		return;
	}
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
xscale_output_send_all(bool force)
{
	struct xscale_output *xo;
	wl_list_for_each(xo, &xdg_outputs, link) {
		xo->dirty = false;
		if (!xo->resource) {
			continue;
		}
		struct wlr_box xb = { 0 };
		if (!xscale_output_compute_box(xo, &xb)) {
			continue;
		}
		if (!force && xo->has_last_box && wlr_box_equal(&xo->last_box, &xb)) {
			continue;
		}
		zxdg_output_v1_send_logical_position(xo->resource, xb.x, xb.y);
		zxdg_output_v1_send_logical_size(xo->resource, xb.width, xb.height);
		xo->last_box = xb;
		xo->has_last_box = true;
		xo->dirty = true;
	}
	wl_list_for_each(xo, &xdg_outputs, link) {
		if (xo->dirty) {
			xscale_output_send_done(xo);
			xo->dirty = false;
		}
	}
}

static void
xscale_mgr_destroy_req(struct wl_client *client, struct wl_resource *resource)
{
	(void)client;
	wl_resource_destroy(resource);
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

	struct wlr_box xb = { 0 };
	bool has_box = xscale_output_compute_box(xo, &xb);
	if (has_box) {
		zxdg_output_v1_send_logical_position(res, xb.x, xb.y);
		zxdg_output_v1_send_logical_size(res, xb.width, xb.height);
		xo->last_box = xb;
		xo->has_last_box = true;
	}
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
	.destroy = xscale_mgr_destroy_req,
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

static bool
xscale_point_accepts_input(struct wlr_scene_buffer *buffer,
		double *sx, double *sy)
{
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buffer);
	if (!ss || !ss->surface) {
		return false;
	}
	int ww = ss->surface->current.width;
	int wh = ss->surface->current.height;
	int dw = buffer->dst_width;
	int dh = buffer->dst_height;
	if (ww <= 0 || wh <= 0) {
		return false;
	}
	if (dw > 0 && dh > 0 && (dw != ww || dh != wh)) {
		*sx = (*sx) * (double)ww / (double)dw;
		*sy = (*sy) * (double)wh / (double)dh;
	}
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
		xs->stale_h = 0;
		xs->stale_scale = 0.0;
	}
	double eff_scale = xs->stale_w ? xs->stale_scale : xscale;

	if (!is_active_at(eff_scale) && !is_active_at(xscale)) {
		buf->point_accepts_input = xs->orig_point_accepts_input;
		if (ww > 0 && wh > 0 && (buf->dst_width != ww || buf->dst_height != wh)) {
			wlr_scene_buffer_set_dest_size(buf, ww, wh);
			wlr_scene_buffer_set_opaque_region(buf, &surface->opaque_region);
		}
		return;
	}

	buf->point_accepts_input = xscale_point_accepts_input;
	if (ww <= 0 || wh <= 0) {
		return;
	}

	int dw = size_to_logical_at(ww, eff_scale);
	int dh = size_to_logical_at(wh, eff_scale);
	if (buf->dst_width != dw || buf->dst_height != dh) {
		wlr_scene_buffer_set_dest_size(buf, dw, dh);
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
	double eff_scale = xscale;
	if (initialized && surface) {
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
	*out_w = size_to_logical_at(ww, eff_scale);
	*out_h = size_to_logical_at(wh, eff_scale);
}

void
locachy_xscale_clear_stale(const struct wlr_surface *surface)
{
	if (!initialized || !surface) {
		return;
	}
	struct xscale_surface *xs;
	wl_list_for_each(xs, &scaled_surfaces, link) {
		if (xs->surface == surface) {
			xs->stale_w = 0;
			xs->stale_h = 0;
			xs->stale_scale = 0.0;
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
	if (!initialized || !buffer) {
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
	if (!initialized || !tree) {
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
	if (!node || node->type != WLR_SCENE_NODE_BUFFER || !is_active_at(xscale)) {
		return;
	}
	struct wlr_scene_buffer *buf = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buf);
	if (!ss || !ss->surface || !locachy_xscale_is_xwayland_surface(ss->surface)) {
		return;
	}
	int ww = ss->surface->current.width;
	int wh = ss->surface->current.height;
	int dw = buf->dst_width;
	int dh = buf->dst_height;
	if (ww > 0 && wh > 0 && dw > 0 && dh > 0) {
		*sx = dx * (double)ww / (double)dw;
		*sy = dy * (double)wh / (double)dh;
	} else {
		*sx = dx * xscale;
		*sy = dy * xscale;
	}
}

/* ---- Xwayland client cursor surface scaling ---- */

static void
xscale_cursor_frame_idle_cb(void *data)
{
	(void)data;
	cursor_frame_idle = NULL;
	if (!cursor_surface) {
		return;
	}
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_surface_send_frame_done(cursor_surface, &now);
}

static void
xscale_cursor_apply(void)
{
	if (!cursor_cur || !cursor_surface) {
		return;
	}
	if (!cursor_surface->buffer) {
		wlr_cursor_unset_image(cursor_cur);
		return;
	}
	int32_t hx = (int32_t)lround((double)cursor_hx / xscale);
	int32_t hy = (int32_t)lround((double)cursor_hy / xscale);

	/*
	 * Copy SHM cursor pixels so we never keep Xwayland's reusable SHM buffer
	 * locked across frames, then deliver frame_done for animated cursors.
	 */
	struct lab_data_buffer *copy =
		buffer_create_from_wlr_buffer(&cursor_surface->buffer->base);
	if (copy) {
		wlr_cursor_set_buffer(cursor_cur, &copy->base, hx, hy, (float)xscale);
		wlr_buffer_drop(&copy->base);
	} else {
		wlr_cursor_set_buffer(cursor_cur, &cursor_surface->buffer->base,
			hx, hy, (float)xscale);
	}

	if (!cursor_frame_idle && server.wl_event_loop) {
		cursor_frame_idle = wl_event_loop_add_idle(server.wl_event_loop,
			xscale_cursor_frame_idle_cb, NULL);
	}
}

static void
xscale_cursor_handle_commit(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	if (!cursor_surface) {
		return;
	}
	cursor_hx -= cursor_surface->current.dx;
	cursor_hy -= cursor_surface->current.dy;
	xscale_cursor_apply();
}

static void
xscale_cursor_handle_destroy(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	locachy_xscale_clear_cursor();
}

void
locachy_xscale_clear_cursor(void)
{
	if (cursor_frame_idle) {
		wl_event_source_remove(cursor_frame_idle);
		cursor_frame_idle = NULL;
	}
	if (cursor_surface) {
		wl_list_remove(&cursor_commit.link);
		wl_list_remove(&cursor_destroy.link);
		cursor_surface = NULL;
	}
	cursor_cur = NULL;
	cursor_hx = 0;
	cursor_hy = 0;
}

void
locachy_xscale_set_cursor(struct wlr_cursor *cursor,
		struct wlr_surface *surface, int32_t hotspot_x, int32_t hotspot_y)
{
	locachy_xscale_clear_cursor();
	if (!surface || !is_active_at(xscale)
			|| !locachy_xscale_is_xwayland_surface(surface)) {
		wlr_cursor_set_surface(cursor, surface, hotspot_x, hotspot_y);
		return;
	}
	cursor_cur = cursor;
	cursor_surface = surface;
	cursor_hx = hotspot_x;
	cursor_hy = hotspot_y;
	cursor_commit.notify = xscale_cursor_handle_commit;
	wl_signal_add(&surface->events.commit, &cursor_commit);
	cursor_destroy.notify = xscale_cursor_handle_destroy;
	wl_signal_add(&surface->events.destroy, &cursor_destroy);
	xscale_cursor_apply();
}

static void
xscale_update_root_cursor(void)
{
	if (!server.xwayland || !server.seat.xcursor_manager) {
		return;
	}
	float s = (float)(is_active_at(xscale) ? xscale : 1.0);
	wlr_xcursor_manager_load(server.seat.xcursor_manager, s);
	struct wlr_xcursor *xcursor = wlr_xcursor_manager_get_xcursor(
		server.seat.xcursor_manager, XCURSOR_DEFAULT, s);
	if (!xcursor || xcursor->image_count == 0) {
		return;
	}
	struct wlr_xcursor_image *image = xcursor->images[0];
	struct wlr_buffer *buf = wlr_xcursor_image_get_buffer(image);
	if (buf) {
		wlr_xwayland_set_cursor(server.xwayland, buf,
			image->hotspot_x, image->hotspot_y);
	}
}

/* ---- X11 RESOURCE_MANAGER (Xft.dpi) & _XSETTINGS_S0 publisher ---- */

static xcb_atom_t
xconn_intern(const char *name)
{
	xcb_intern_atom_cookie_t c = xcb_intern_atom(xconn, 0, strlen(name), name);
	xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xconn, c, NULL);
	xcb_atom_t atom = r ? r->atom : XCB_ATOM_NONE;
	free(r);
	return atom;
}

static void
xconn_disconnect(void)
{
	if (xconn_source) {
		wl_event_source_remove(xconn_source);
		xconn_source = NULL;
	}
	if (xconn) {
		if (xsettings_win != XCB_NONE) {
			xcb_destroy_window(xconn, xsettings_win);
			xcb_flush(xconn);
		}
		xcb_disconnect(xconn);
		xconn = NULL;
	}
	xsettings_win = XCB_NONE;
	atom_resource_manager = XCB_ATOM_NONE;
	atom_xsettings_s0 = XCB_ATOM_NONE;
	atom_xsettings_settings = XCB_ATOM_NONE;
	atom_manager = XCB_ATOM_NONE;
	xsettings_owned = false;
	xft_dpi_written = false;
}

static void
xsettings_append_int(uint8_t **buf, size_t *len, size_t *cap,
		const char *name, uint32_t serial, int32_t value)
{
	uint16_t nlen = (uint16_t)strlen(name);
	size_t padded = (nlen + 3u) & ~3u;
	size_t need = 4u + padded + 8u;
	if (*len + need > *cap) {
		size_t ncap = (*cap ? *cap : 256u) + need;
		*buf = xrealloc(*buf, ncap);
		*cap = ncap;
	}
	uint8_t *p = *buf + *len;
	memset(p, 0, need);
	p[0] = 0; /* XSettingsTypeInteger */
	p[1] = 0;
	memcpy(p + 2, &nlen, sizeof(nlen));
	memcpy(p + 4, name, nlen);
	memcpy(p + 4 + padded, &serial, sizeof(serial));
	memcpy(p + 4 + padded + 4, &value, sizeof(value));
	*len += need;
}

static void
xconn_update_resource_manager(xcb_window_t root)
{
	if (atom_resource_manager == XCB_ATOM_NONE) {
		return;
	}
	bool want_dpi = is_active_at(xscale);
	if (!want_dpi && !xft_dpi_written) {
		return;
	}

	xcb_get_property_cookie_t cookie = xcb_get_property(xconn, 0, root,
		atom_resource_manager, XCB_ATOM_STRING, 0, 1u << 16);
	xcb_get_property_reply_t *reply = xcb_get_property_reply(xconn, cookie, NULL);

	const char *old = NULL;
	size_t old_len = 0;
	if (reply && reply->type == XCB_ATOM_STRING && reply->format == 8) {
		old = xcb_get_property_value(reply);
		old_len = (size_t)xcb_get_property_value_length(reply);
	}

	char *out = NULL;
	size_t out_len = 0;
	FILE *f = open_memstream(&out, &out_len);
	if (!f) {
		free(reply);
		return;
	}

	/* Preserve every resource line other than our Xft.dpi entry. */
	size_t pos = 0;
	while (old && pos < old_len) {
		const char *nl = memchr(old + pos, '\n', old_len - pos);
		size_t line_len = nl ? (size_t)(nl - (old + pos)) : (old_len - pos);
		const char *line = old + pos;
		size_t skip = 0;
		while (skip < line_len && (line[skip] == ' ' || line[skip] == '\t')) {
			skip++;
		}
		bool is_xft_dpi = line_len - skip >= 8
			&& !strncmp(line + skip, "Xft.dpi:", 8);
		if (!is_xft_dpi && line_len > 0) {
			fwrite(line, 1, line_len, f);
			fputc('\n', f);
		}
		pos += line_len + (nl ? 1 : 0);
	}
	free(reply);

	if (want_dpi) {
		long dpi = lround(XSCALE_BASE_DPI * xscale);
		fprintf(f, "Xft.dpi:\t%ld\n", dpi);
		xft_dpi_written = true;
	} else {
		xft_dpi_written = false;
	}
	fclose(f);

	if (out) {
		if (out_len > 0) {
			xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, root,
				atom_resource_manager, XCB_ATOM_STRING, 8,
				(uint32_t)out_len, out);
		} else {
			xcb_delete_property(xconn, root, atom_resource_manager);
		}
		free(out);
	}
}

static void
xconn_update_xsettings(xcb_window_t root)
{
	if (!xsettings_owned || xsettings_win == XCB_NONE
			|| atom_xsettings_settings == XCB_ATOM_NONE) {
		return;
	}
	(void)root;
	uint32_t serial = ++xsettings_serial;
	uint32_t count = 3;
	int32_t dpi_1024 = (int32_t)lround(XSCALE_BASE_DPI
		* (is_active_at(xscale) ? xscale : 1.0) * 1024.0);

	uint8_t *buf = xmalloc(256);
	size_t cap = 256;
	size_t len = 12;
	memset(buf, 0, len);
	buf[0] = xcb_get_setup(xconn)->image_byte_order;
	memcpy(buf + 4, &serial, sizeof(serial));
	memcpy(buf + 8, &count, sizeof(count));

	/*
	 * Keep Gdk/WindowScalingFactor at 1 so GTK/JUCE never multiply an
	 * integer factor on top of fractional DPI; carry the full scale in
	 * Xft/DPI and Gdk/UnscaledDPI.
	 */
	xsettings_append_int(&buf, &len, &cap, "Gdk/UnscaledDPI", serial, dpi_1024);
	xsettings_append_int(&buf, &len, &cap, "Gdk/WindowScalingFactor", serial, 1);
	xsettings_append_int(&buf, &len, &cap, "Xft/DPI", serial, dpi_1024);

	xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, xsettings_win,
		atom_xsettings_settings, atom_xsettings_settings, 8,
		(uint32_t)len, buf);
	free(buf);
}

static void
xconn_publish_dpi(bool sync)
{
	if (!xconn || xcb_connection_has_error(xconn)) {
		return;
	}
	const xcb_setup_t *setup = xcb_get_setup(xconn);
	xcb_screen_t *screen = xcb_setup_roots_iterator(setup).data;
	if (!screen) {
		return;
	}
	xconn_update_resource_manager(screen->root);
	xconn_update_xsettings(screen->root);
	xcb_flush(xconn);
	if (sync) {
		free(xcb_get_input_focus_reply(xconn,
			xcb_get_input_focus(xconn), NULL));
	}
}

static int
xconn_handle_events(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)data;
	if (!xconn) {
		return 0;
	}
	if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
			|| xcb_connection_has_error(xconn)) {
		xconn_disconnect();
		return 0;
	}
	xcb_generic_event_t *ev;
	while ((ev = xcb_poll_for_event(xconn)) != NULL) {
		uint8_t type = ev->response_type & 0x7f;
		if (type == XCB_SELECTION_CLEAR) {
			xcb_selection_clear_event_t *sc =
				(xcb_selection_clear_event_t *)ev;
			if (sc->selection == atom_xsettings_s0
					&& sc->owner == xsettings_win) {
				wlr_log(WLR_INFO,
					"locachy-xscale: yielding _XSETTINGS_S0 to another manager");
				xsettings_owned = false;
			}
		}
		free(ev);
	}
	if (xcb_connection_has_error(xconn)) {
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
	xconn = xcb_connect(server.xwayland->display_name, NULL);
	if (!xconn || xcb_connection_has_error(xconn)) {
		wlr_log(WLR_ERROR,
			"locachy-xscale: cannot connect XCB to %s for DPI sync",
			server.xwayland->display_name);
		xconn_disconnect();
		return;
	}

	const xcb_setup_t *setup = xcb_get_setup(xconn);
	xcb_screen_t *screen = xcb_setup_roots_iterator(setup).data;
	if (!screen) {
		xconn_disconnect();
		return;
	}

	atom_resource_manager = xconn_intern("RESOURCE_MANAGER");
	atom_xsettings_s0 = xconn_intern("_XSETTINGS_S0");
	atom_xsettings_settings = xconn_intern("_XSETTINGS_SETTINGS");
	atom_manager = xconn_intern("MANAGER");

	/* Claim _XSETTINGS_S0 only if no other XSettings daemon owns it. */
	if (atom_xsettings_s0 != XCB_ATOM_NONE
			&& atom_xsettings_settings != XCB_ATOM_NONE) {
		xcb_get_selection_owner_reply_t *owner =
			xcb_get_selection_owner_reply(xconn,
				xcb_get_selection_owner(xconn, atom_xsettings_s0), NULL);
		bool free_slot = !owner || owner->owner == XCB_NONE;
		free(owner);

		if (free_slot) {
			xsettings_win = xcb_generate_id(xconn);
			uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
			xcb_create_window(xconn, XCB_COPY_FROM_PARENT, xsettings_win,
				screen->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
				XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);
			xcb_set_selection_owner(xconn, xsettings_win, atom_xsettings_s0,
				XCB_CURRENT_TIME);
			owner = xcb_get_selection_owner_reply(xconn,
				xcb_get_selection_owner(xconn, atom_xsettings_s0), NULL);
			if (owner && owner->owner == xsettings_win) {
				xsettings_owned = true;
				xconn_update_xsettings(screen->root);
				if (atom_manager != XCB_ATOM_NONE) {
					xcb_client_message_event_t msg = { 0 };
					msg.response_type = XCB_CLIENT_MESSAGE;
					msg.format = 32;
					msg.window = screen->root;
					msg.type = atom_manager;
					msg.data.data32[0] = XCB_CURRENT_TIME;
					msg.data.data32[1] = atom_xsettings_s0;
					msg.data.data32[2] = xsettings_win;
					xcb_send_event(xconn, 0, screen->root,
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

	int fd = xcb_get_file_descriptor(xconn);
	if (fd >= 0 && server.wl_event_loop) {
		xconn_source = wl_event_loop_add_fd(server.wl_event_loop, fd,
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

static void
compute_target(double *out_scale, int *out_ox, int *out_oy,
		int *out_rw, int *out_rh)
{
	double scale = 1.0;
	int min_x = INT_MAX, min_y = INT_MAX;
	int max_x = INT_MIN, max_y = INT_MIN;
	bool any = false;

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
		any = true;
		if (lb.x < min_x) {
			min_x = lb.x;
		}
		if (lb.y < min_y) {
			min_y = lb.y;
		}
		if (lb.x + lb.width > max_x) {
			max_x = lb.x + lb.width;
		}
		if (lb.y + lb.height > max_y) {
			max_y = lb.y + lb.height;
		}
		if (rc.xwayland_native_scale && output->wlr_output->scale > scale) {
			scale = output->wlr_output->scale;
		}
	}

	if (!rc.xwayland_native_scale || !any || !is_active_at(scale)) {
		*out_scale = 1.0;
		*out_ox = 0;
		*out_oy = 0;
		*out_rw = any ? MAX(0, max_x) : 0;
		*out_rh = any ? MAX(0, max_y) : 0;
		return;
	}

	int ox = min_x < 0 ? min_x : 0;
	int oy = min_y < 0 ? min_y : 0;
	long rw = lround((double)(max_x - ox) * scale);
	long rh = lround((double)(max_y - oy) * scale);
	if (rw > XSCALE_MAX_COORD || rh > XSCALE_MAX_COORD) {
		wlr_log(WLR_ERROR,
			"locachy-xscale: scaled layout %ldx%ld exceeds X11 limit %d; falling back to 1.0",
			rw, rh, XSCALE_MAX_COORD);
		*out_scale = 1.0;
		*out_ox = 0;
		*out_oy = 0;
		*out_rw = MAX(0, max_x);
		*out_rh = MAX(0, max_y);
		return;
	}

	*out_scale = scale;
	*out_ox = ox;
	*out_oy = oy;
	*out_rw = (int)rw;
	*out_rh = (int)rh;
}

struct unmanaged_snapshot {
	struct xwayland_unmanaged *unmanaged;
	struct wlr_box logical;
};

static void
reconfigure_all_xwayland(double old_scale, int old_ox, int old_oy)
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
		snaps[n].logical = rect_to_logical_at(old_x, old_ox, old_oy, old_scale);
		n++;
	}

	/* Update all tracked scene buffers, holding old-scale dest size until resized. */
	struct xscale_surface *surf;
	wl_list_for_each(surf, &scaled_surfaces, link) {
		if (fabs(xscale - old_scale) > XSCALE_EPS
				&& surf->surface->current.width > 0
				&& surf->surface->current.height > 0
				&& !surf->stale_w) {
			surf->stale_w = surf->surface->current.width;
			surf->stale_h = surf->surface->current.height;
			surf->stale_scale = old_scale;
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

void
locachy_xscale_update(bool force_outputs)
{
	if (!initialized) {
		return;
	}
	double new_scale;
	int new_ox, new_oy, new_rw, new_rh;
	compute_target(&new_scale, &new_ox, &new_oy, &new_rw, &new_rh);

	bool changed = fabs(new_scale - xscale) > XSCALE_EPS
		|| new_ox != origin_x || new_oy != origin_y;
	double old_scale = xscale;
	int old_ox = origin_x;
	int old_oy = origin_y;

	xscale = new_scale;
	origin_x = new_ox;
	origin_y = new_oy;
	root_w = new_rw;
	root_h = new_rh;

	if (changed) {
		wlr_log(WLR_INFO,
			"locachy-xscale: mode=%s scale=%.4f origin=%d,%d root=%dx%d",
			rc.xwayland_native_scale ? "native" : "system",
			xscale, origin_x, origin_y, root_w, root_h);
	}

	xscale_output_send_all(force_outputs || changed);

	if (changed) {
		reconfigure_all_xwayland(old_scale, old_ox, old_oy);
		cursor_update_focus();
		cursor_update_image(&server.seat);
	}
}

void
locachy_xscale_reconfigure(void)
{
	if (!initialized) {
		return;
	}
	double old_scale = xscale;
	int old_ox = origin_x;
	int old_oy = origin_y;
	locachy_xscale_update(/* force_outputs */ false);
	if (fabs(xscale - old_scale) > XSCALE_EPS
			|| origin_x != old_ox || origin_y != old_oy) {
		output_update_all_usable_areas(/* layout_changed */ false);
	}
}

bool
locachy_xscale_global_visible(const struct wl_client *client,
		const struct wl_global *global)
{
	if (!initialized || !xdg_output_global || !stock_xdg_output_mgr) {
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
	xscale = 1.0;
	origin_x = 0;
	origin_y = 0;
	root_w = 0;
	root_h = 0;

	xdg_output_global = wl_global_create(server.wl_display,
		&zxdg_output_manager_v1_interface, XSCALE_XDG_OUTPUT_VERSION,
		NULL, xscale_mgr_bind);
	if (!xdg_output_global) {
		wlr_log(WLR_ERROR,
			"locachy-xscale: failed to create private zxdg_output_manager_v1; keeping system scaling");
		return;
	}
	initialized = true;
}

void
locachy_xscale_finish(void)
{
	locachy_xscale_xwayland_finish();

	struct xscale_surface *xs, *xs_tmp;
	wl_list_for_each_safe(xs, xs_tmp, &scaled_surfaces, link) {
		wl_list_remove(&xs->link);
		wl_list_remove(&xs->commit.link);
		wl_list_remove(&xs->destroy.link);
		free(xs);
	}

	struct xscale_output *xo, *xo_tmp;
	wl_list_for_each_safe(xo, xo_tmp, &xdg_outputs, link) {
		xscale_output_destroy_record(xo);
	}

	if (xdg_output_global) {
		wl_global_destroy(xdg_output_global);
		xdg_output_global = NULL;
	}
	stock_xdg_output_mgr = NULL;
	initialized = false;
}

#endif /* HAVE_XWAYLAND */
