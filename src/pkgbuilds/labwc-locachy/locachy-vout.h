/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LOCACHY_VOUT_H
#define LOCACHY_VOUT_H

#include <stdbool.h>

#define LOCACHY_VOUT_SOCKET "locachy-vout.sock"
#define LOCACHY_VOUT_PREFIX "EXTD-"
#define LOCACHY_VOUT_PREFIX_LEN (sizeof LOCACHY_VOUT_PREFIX - 1)
#define LOCACHY_VOUT_NAME_MAX 31
#define LOCACHY_VOUT_NAME_CHARS "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-"

struct wl_event_loop;
struct wlr_output;
struct wlr_pointer;

void locachy_vout_init(struct wl_event_loop *loop);
void locachy_vout_finish(void);

/*
 * Handle a new output that must stay dark or has a saved configuration.
 * True means labwc must skip its default auto-configuration.
 */
bool locachy_vout_configure(struct wlr_output *output, bool auto_enable);
void locachy_vout_output_destroy(struct wlr_output *output);

/*
 * Whether labwc can show anything on this DRM output: locachy-seat also gives it
 * the input devices alone, or starts it, while another program has the screens.
 * They come as new outputs once labwc has them.
 */
bool locachy_vout_master(struct wlr_output *output);

/* False before the next frame of a virtual output is due. */
bool locachy_vout_frame_due(const struct wlr_output *output);

/* Notify subscribed virtual-output holders when pointer lock state changes, and
 * turn absolute motion into deltas while the focused surface locks the pointer. */
void locachy_vout_pointer_lock_changed(void);
bool locachy_vout_locked_abs_delta(const struct wlr_pointer *pointer, double lx, double ly, double *dx, double *dy);
void locachy_vout_locked_abs_reset(void);

#endif
