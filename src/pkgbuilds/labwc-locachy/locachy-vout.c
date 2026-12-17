// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "locachy-vout.h"
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
#include "common/macros.h"
#include "labwc.h"
#include "output.h"
#include "output-virtual.h"

#define VOUT_CLIENT_TIMEOUT_MS 1000

static struct wl_event_loop *event_loop;
static struct wl_event_source *listener_source;
static int listener = -1;
static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static struct vout {
	struct wlr_output *output;
	struct wl_listener destroy;
} outputs[8];

static struct vout_client {
	int fd;
	struct wl_event_source *source, *timer;
} clients[8];

static void
on_vout_destroy(struct wl_listener *destroy, void *data)
{
	(void)data;
	struct vout *vout = wl_container_of(destroy, vout, destroy);
	wl_list_remove(&vout->destroy.link);
	vout->output = NULL;
}

static const char *
vout_request(const char *request, char reply[static LOCACHY_VOUT_NAME_MAX + 4])
{
	bool add = !strncmp(request, "add ", 4);
	if (!add && strncmp(request, "remove ", 7)) {
		return "error unknown command";
	}
	const char *name = request + (add ? 4 : 7);
	size_t len = strlen(name);
	if (add && (len <= LOCACHY_VOUT_PREFIX_LEN || len > LOCACHY_VOUT_NAME_MAX
			|| strncmp(name, LOCACHY_VOUT_PREFIX, LOCACHY_VOUT_PREFIX_LEN)
			|| strspn(name, LOCACHY_VOUT_NAME_CHARS) != len)) {
		return "error invalid output name";
	}

	struct vout *slot = NULL;
	for (size_t i = 0; i < ARRAY_SIZE(outputs); ++i) {
		struct wlr_output *output = outputs[i].output;
		if (!output) {
			slot = &outputs[i];
		} else if (!add && !strcmp(output->name, name)) {
			output_virtual_remove(name);
			return "ok";
		}
	}
	if (!add) {
		return "error not found";
	}
	if (!slot) {
		return "error too many virtual outputs";
	}

	/* labwc's input mapping resolves output names case-insensitively. */
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (output->wlr_output->name && !strcasecmp(output->wlr_output->name, name)) {
			return "error duplicate output name";
		}
	}
	struct wlr_output *created = NULL;
	output_virtual_add(name, &created);
	if (!created || !output_is_usable(output_from_wlr_output(created))) {
		if (created) {
			wlr_output_destroy(created);
		}
		return "error could not enable virtual output";
	}
	slot->output = created;
	slot->destroy.notify = on_vout_destroy;
	wl_signal_add(&created->events.destroy, &slot->destroy);
	snprintf(reply, LOCACHY_VOUT_NAME_MAX + 4, "ok %s", name);
	return reply;
}

static int
vout_client_close(void *data)
{
	struct vout_client *client = data;
	if (client->source) {
		wl_event_source_remove(client->source);
	}
	if (client->timer) {
		wl_event_source_remove(client->timer);
	}
	close(client->fd);
	*client = (struct vout_client){ 0 };
	return 0;
}

static int
on_vout_request(int fd, uint32_t mask, void *data)
{
	if (!(mask & WL_EVENT_READABLE)) {
		return vout_client_close(data);
	}
	char request[129];
	ssize_t len = recv(fd, request, sizeof request - 1, MSG_DONTWAIT | MSG_TRUNC);
	if (len < 0 && (errno == EAGAIN || errno == EINTR)
			&& !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
		return 0;
	}
	if (len >= 0) {
		char result[LOCACHY_VOUT_NAME_MAX + 4];
		const char *reply = "error invalid packet";
		if (len > 0 && (size_t)len < sizeof request && !memchr(request, '\0', (size_t)len)) {
			request[len] = '\0';
			reply = vout_request(request, result);
		}
		send(fd, reply, strlen(reply), MSG_DONTWAIT | MSG_NOSIGNAL);
	}
	return vout_client_close(data);
}

static int
on_vout_accept(int fd, uint32_t mask, void *data)
{
	(void)mask;
	(void)data;
	int peer = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (peer < 0) {
		return 0;
	}
	struct ucred cred;
	socklen_t size = sizeof cred;
	if (getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &cred, &size) == 0
			&& size == sizeof cred && cred.uid == geteuid()) {
		for (size_t i = 0; i < ARRAY_SIZE(clients); ++i) {
			struct vout_client *client = &clients[i];
			if (client->source) {
				continue;
			}
			/* connect() can wake labwc before the request has been sent. */
			client->fd = peer;
			client->source = wl_event_loop_add_fd(event_loop, peer, WL_EVENT_READABLE,
				on_vout_request, client);
			client->timer = wl_event_loop_add_timer(event_loop, vout_client_close, client);
			if (!client->source || !client->timer
					|| wl_event_source_timer_update(client->timer, VOUT_CLIENT_TIMEOUT_MS) < 0) {
				wlr_log_errno(WLR_ERROR, "Cannot watch LOCachy virtual output request");
				vout_client_close(client);
			}
			return 0;
		}
	}
	close(peer);
	return 0;
}

void
locachy_vout_init(struct wl_event_loop *loop)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	if (!runtime || runtime[0] != '/' || snprintf(address.sun_path, sizeof address.sun_path,
			"%s/" LOCACHY_VOUT_SOCKET, runtime) >= (int)sizeof address.sun_path) {
		wlr_log(WLR_ERROR, "Cannot open LOCachy virtual output socket: invalid XDG_RUNTIME_DIR");
		return;
	}
	listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (listener < 0 || (unlink(address.sun_path) < 0 && errno != ENOENT)) {
		goto fail;
	}
	mode_t old = umask(0177);
	int bound = bind(listener, (struct sockaddr *)&address, sizeof address);
	umask(old);
	if (bound < 0) {
		goto fail;
	}
	strcpy(socket_path, address.sun_path);
	if (chmod(socket_path, 0600) < 0 || listen(listener, ARRAY_SIZE(clients)) < 0) {
		goto fail;
	}
	event_loop = loop;
	listener_source = wl_event_loop_add_fd(loop, listener, WL_EVENT_READABLE, on_vout_accept, NULL);
	if (listener_source) {
		return;
	}
fail:
	wlr_log_errno(WLR_ERROR, "Cannot open LOCachy virtual output socket");
	locachy_vout_finish();
}

void
locachy_vout_finish(void)
{
	if (listener_source) {
		wl_event_source_remove(listener_source);
		listener_source = NULL;
	}
	if (listener >= 0) {
		close(listener);
		listener = -1;
	}
	if (socket_path[0]) {
		unlink(socket_path);
		socket_path[0] = '\0';
	}
	for (size_t i = 0; i < ARRAY_SIZE(clients); ++i) {
		if (clients[i].source) {
			vout_client_close(&clients[i]);
		}
	}
	for (size_t i = 0; i < ARRAY_SIZE(outputs); ++i) {
		if (outputs[i].output) {
			output_virtual_remove(outputs[i].output->name);
		}
	}
}
