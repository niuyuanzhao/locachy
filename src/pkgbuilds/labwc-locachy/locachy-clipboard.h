/* SPDX-License-Identifier: GPL-2.0-only
 * LOCachy's clipboard freeze handover. Selection handlers call allowed()
 * synchronously while dispatching the client's protocol request. The same
 * pidfd-checked cgroup lookup supports private-file drops and window ownership. */
#ifndef LABWC_LOCACHY_CLIPBOARD_H
#define LABWC_LOCACHY_CLIPBOARD_H
#include <stdbool.h>
struct view;
struct wl_client;
void locachy_clipboard_init(void);
void locachy_clipboard_finish(void);
bool locachy_clipboard_allowed(bool primary);
bool locachy_client_app(struct wl_client *client, char name[64]);
void locachy_view_app(struct view *view, char name[64]);
bool locachy_owner_visible(const struct wl_client *client, const char *interface);
#endif
