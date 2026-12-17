/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LOCACHY_VOUT_H
#define LOCACHY_VOUT_H

#define LOCACHY_VOUT_SOCKET "locachy-vout.sock"
#define LOCACHY_VOUT_PREFIX "EXTD-"
#define LOCACHY_VOUT_PREFIX_LEN (sizeof LOCACHY_VOUT_PREFIX - 1)
#define LOCACHY_VOUT_NAME_MAX 31
#define LOCACHY_VOUT_NAME_CHARS "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-"

struct wl_event_loop;

void locachy_vout_init(struct wl_event_loop *loop);
void locachy_vout_finish(void);

#endif
