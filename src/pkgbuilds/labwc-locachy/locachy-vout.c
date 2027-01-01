// SPDX-License-Identifier: GPL-2.0-only
/*
 * Virtual outputs on request: "add NAME", "remove NAME" on a root-only socket
 * (labwc-control's). "add NAME only|extend" comes with a descriptor, the
 * connection of whoever asked: the output goes when that connection closes.
 * While there is an "only" output every other one is switched off through
 * labwc's own output management, which moves the windows; afterwards each is
 * switched on as it was.
 */
#define _GNU_SOURCE
#include "locachy-vout.h"
#include <drm.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/multi.h>
#include <wlr/config.h>
#if WLR_HAS_DRM_BACKEND
#include <wlr/backend/drm.h>
#else
#define wlr_backend_is_drm(backend) (false)
#endif
#if WLR_HAS_SESSION
#include <wlr/backend/session.h>
#endif
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>
#include "common/macros.h"
#include "labwc.h"
#include "output.h"
#include "output-virtual.h"
#include "view.h"

#define VOUT_CLIENT_TIMEOUT_MS 1000
#define NS_PER_S 1000000000LL

static struct wl_event_loop *event_loop;
static struct wl_event_source *listener_source;
static int listener = -1;
static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static struct vout {
	struct wlr_output *output; /* NULL: a free slot */
	bool only;
	/* Opt-in subscription, then the last lock state sent to the holder. */
	enum { POINTER_UNWATCHED, POINTER_UNLOCKED, POINTER_LOCKED } pointer_state;
	int holder; /* the connection it lasts as long as; -1: until "remove" */
	int clock_fd;
	bool ticking; /* the clock is asking for a frame now */
	int32_t refresh; /* the rate it counts, mHz */
	int64_t next; /* when its next frame is due: CLOCK_MONOTONIC, ns */
	int64_t rest; /* and the part of a nanosecond: in 1/refresh of one */
	struct wl_event_source *held, *clock;
	struct wl_listener destroy, commit, present;
} outputs[8];

static struct wl_listener pointer_focus;
static struct {
	const struct wlr_pointer *pointer; /* NULL before the first sample */
	double lx, ly;
} locked_abs;

static struct vout_client {
	int fd;
	struct wl_event_source *source, *timer;
} clients[8];

/*
 * The other screens while an "only" output is there (hiding): as they were
 * when it came, and those labwc would have switched on since (fresh).
 */
static struct screen {
	char name[64], description[128];
	dev_t card;
	bool on, fresh, fixed_mode, adaptive_sync;
	int x, y;
	int32_t width, height, refresh;
	float scale;
	enum wl_output_transform transform;
} screens[64];
static size_t nscreens;
static bool hiding;
static struct wl_event_source *restoring;
#if WLR_HAS_SESSION
static struct wl_listener session_active, session_destroy;
#endif

static bool
is_virtual(const struct wlr_output *output)
{
	return output->name && !strncmp(output->name, LOCACHY_VOUT_PREFIX, LOCACHY_VOUT_PREFIX_LEN);
}

/* Switched off by power management an output keeps its place in the layout. */
static bool
in_layout(struct output *output)
{
	return wlr_output_layout_get(server.output_layout, output->wlr_output);
}

static dev_t
output_card(const struct wlr_output *o)
{
	struct stat st;
	return wlr_backend_is_drm(o->backend)
		&& fstat(wlr_backend_get_drm_fd(o->backend), &st) == 0 ? st.st_rdev : 0;
}

static struct screen *
screen_find(const struct wlr_output *o)
{
	dev_t card = output_card(o);
	const char *description = o->description ? o->description : "";
	for (size_t i = 0; i < nscreens; ++i) {
		const struct screen *s = &screens[i];
		if (s->card == card && !strcmp(s->name, o->name)
				&& !strcmp(s->description, description)) {
			return &screens[i];
		}
	}
	return NULL;
}

static bool
backend_has_master(struct wlr_backend *backend)
{
	struct drm_auth none = { 0 };
	int fd = wlr_backend_get_drm_fd(backend);
	/* As libdrm's drmIsMaster(): only the master can authenticate. */
	return fd >= 0 && (ioctl(fd, DRM_IOCTL_AUTH_MAGIC, &none) == 0 || errno != EACCES);
}

#if WLR_HAS_SESSION
static void
check_drm_master(struct wlr_backend *backend, void *data)
{
	if (wlr_backend_is_drm(backend) && !backend_has_master(backend)) {
		*(bool *)data = false;
	}
}
#endif

static void
screen_save(struct screen *s, struct wlr_output *o, struct screen initial)
{
	*s = initial;
	snprintf(s->name, sizeof s->name, "%s", o->name);
	snprintf(s->description, sizeof s->description, "%s", o->description ? o->description : "");
	s->card = output_card(o);
}

static bool
screens_off(void)
{
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
	if (!config) {
		return false;
	}
	bool first = !hiding;
	hiding = true;
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		struct wlr_output *o = output->wlr_output;
		if (is_virtual(o)) {
			continue;
		}
		bool on = in_layout(output);
		if (first && !screen_find(o) && nscreens < ARRAY_SIZE(screens)) {
			screen_save(&screens[nscreens++], o, (struct screen){
				.on = on,
				.fixed_mode = o->current_mode,
				.adaptive_sync = o->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED,
				.x = output->scene_output ? output->scene_output->x : 0,
				.y = output->scene_output ? output->scene_output->y : 0,
				.width = o->width, .height = o->height, .refresh = o->refresh,
				.scale = o->scale, .transform = o->transform,
			});
		}
		if (!on) {
			continue;
		}
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(config, o);
		if (!head) {
			wlr_output_configuration_v1_destroy(config);
			return false;
		}
		head->state.enabled = false;
	}
	if (wl_list_empty(&config->heads)) {
		wlr_output_configuration_v1_destroy(config);
		return true;
	}
	return output_apply_configuration(config);
}

static bool
screen_restore(struct output *output, const struct screen *s)
{
	struct wlr_output *o = output->wlr_output;
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
	struct wlr_output_configuration_head_v1 *head =
		config ? wlr_output_configuration_head_v1_create(config, o) : NULL;
	if (!head) {
		wlr_output_configuration_v1_destroy(config);
		wlr_log(WLR_ERROR, "Cannot restore output %s: out of memory", o->name);
		return false;
	}
	head->state.enabled = s->on;
	if (!s->on) {
		/* A recreated output can inherit a running CRTC from the last master. */
		wlr_output_state_finish(&output->pending);
		wlr_output_state_init(&output->pending);
		goto apply;
	}
	/* labwc takes the preferred mode for none: a new screen, or a mode that is gone. */
	head->state.mode = NULL;
	head->state.custom_mode.width = 0;
	head->state.custom_mode.height = 0;
	head->state.custom_mode.refresh = 0;
	if (s->fresh) {
		/* Right of the others, as labwc places a new one. */
		struct wlr_box box;
		wlr_output_layout_get_box(server.output_layout, NULL, &box);
		head->state.x = MAX(head->state.x, MAX(0, box.x + box.width));
	} else {
		head->state.x = s->x;
		head->state.y = s->y;
		head->state.scale = s->scale;
		head->state.transform = s->transform;
		head->state.adaptive_sync_enabled = s->adaptive_sync;
		if (!s->fixed_mode) {
			head->state.custom_mode.width = s->width;
			head->state.custom_mode.height = s->height;
			head->state.custom_mode.refresh = s->refresh;
		}
		struct wlr_output_mode *mode;
		wl_list_for_each(mode, &o->modes, link) {
			if (s->fixed_mode && mode->width == s->width && mode->height == s->height
					&& mode->refresh == s->refresh) {
				head->state.mode = mode;
				break;
			}
		}
	}
apply:
	if (!output_apply_configuration(config)
			|| (s->on ? !output_is_usable(output) : o->enabled || in_layout(output))) {
		wlr_log(WLR_ERROR, "Cannot restore output %s", o->name);
		return false;
	}
	if (s->on && !s->fresh) {
		/* Make the position explicit even if it equals the auto-layout position. */
		struct wlr_output_layout_output *lo = wlr_output_layout_get(server.output_layout, o);
		if (lo && lo->auto_configured) {
			wlr_output_layout_add(server.output_layout, o, s->x, s->y);
		}
	}
	return true;
}

/* Both the virtual output's removal and the DRM rescan finish before idle. */
static void
screens_restore(void *data)
{
	restoring = NULL;
	hiding = false;
	for (size_t i = 0; i < ARRAY_SIZE(outputs); ++i) {
		hiding |= outputs[i].only;
	}
	if (!server.backend) {
		return;
	}
	bool scanned = false;
#if WLR_HAS_SESSION
	if (server.session && server.session->active) {
		scanned = true;
		wlr_multi_for_each_backend(server.backend, check_drm_master, &scanned);
	}
#endif
	struct output *current[ARRAY_SIZE(screens)] = { 0 };
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		struct screen *s = is_virtual(output->wlr_output) ? NULL : screen_find(output->wlr_output);
		if (s) {
			current[s - screens] = output;
		}
	}
	size_t kept = 0;
	for (size_t i = 0; i < nscreens; ++i) {
		const struct screen *s = &screens[i];
		output = current[i];
		if (output ? hiding || !screen_restore(output, s) : s->card && !scanned) {
			screens[kept++] = *s;
		}
	}
	nscreens = kept;
}

static void
queue_screens_restore(void)
{
	if (!restoring) {
		restoring = wl_event_loop_add_idle(event_loop, screens_restore, NULL);
		if (!restoring) {
			wlr_log(WLR_ERROR, "Cannot schedule restoration of hidden outputs");
		}
	}
}

void
locachy_vout_output_destroy(struct wlr_output *output)
{
	if (server.backend && nscreens && !is_virtual(output)) {
		queue_screens_restore();
	}
}

static void
on_vout_signal(struct wl_listener *listener, void *data)
{
	(void)data;
	if (listener == &pointer_focus) {
		locachy_vout_pointer_lock_changed();
		return;
	}
#if WLR_HAS_SESSION
	if (listener == &session_destroy) {
		wl_list_remove(&session_active.link);
		wl_list_remove(&session_destroy.link);
		session_active.notify = NULL;
		return;
	}
	if (nscreens && server.session->active) {
		queue_screens_restore();
	}
#endif
}

static void
output_darken(struct wlr_output *output)
{
	/* It may still show what the last DRM master left on it: black, then off. */
	for (int on = 1; on >= 0; --on) {
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, on);
		struct wlr_output_mode *mode = on ? wlr_output_preferred_mode(output) : NULL;
		if (mode) {
			wlr_output_state_set_mode(&state, mode);
		}
		if (!wlr_output_commit_state(output, &state)) {
			wlr_log(WLR_ERROR, "Cannot darken output %s", output->name);
		}
		wlr_output_state_finish(&state);
	}
}

bool
locachy_vout_configure(struct wlr_output *output, bool auto_enable)
{
	if (is_virtual(output)) {
		return false;
	}
	struct screen *s = screen_find(output);
	if (!hiding) {
		if (!s) {
			return false;
		}
		if (!s->on && wlr_backend_is_drm(output->backend)) {
			output_darken(output);
		}
		if (screen_restore(output->data, s)) {
			*s = screens[--nscreens];
			return true;
		}
		/* Don't enable an output whose saved state was off. */
		return !s->on;
	}
	if (!s && nscreens < ARRAY_SIZE(screens)) {
		screen_save(&screens[nscreens++], output, (struct screen){ .on = auto_enable, .fresh = true });
	}
	output_darken(output);
	/*
	 * labwc noted how the screen was when it came, with its mode. That is
	 * over, and screen_restore() would find that mode as one asked for.
	 */
	struct wlr_output_state *pending = &((struct output *)output->data)->pending;
	wlr_output_state_finish(pending);
	wlr_output_state_init(pending);
	return true;
}

bool
locachy_vout_master(struct wlr_output *output)
{
	return backend_has_master(output->backend);
}

static int64_t
monotonic_ns(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * NS_PER_S + now.tv_nsec;
}

bool
locachy_vout_frame_due(const struct wlr_output *output)
{
	for (size_t i = 0; i < ARRAY_SIZE(outputs); ++i) {
		if (outputs[i].output == output) {
			return monotonic_ns() >= outputs[i].next;
		}
	}
	return true;
}

static int32_t
vout_refresh(const struct vout *vout)
{
	return vout->output->refresh > 0 ? vout->output->refresh : 60000;
}

/* Use the exact refresh period, not the headless backend's whole milliseconds.
 * A late timer does not move later frames; a new commit after a pause starts afresh. */
static void
on_vout_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct vout *vout = wl_container_of(listener, vout, commit);
	int32_t refresh = vout_refresh(vout);
	int64_t period = 1000 * NS_PER_S / refresh, now = monotonic_ns();
	if (refresh != vout->refresh
			|| now > vout->next + (vout->ticking ? NS_PER_S : period)) {
		vout->refresh = refresh;
		vout->next = now;
		vout->rest = 0;
	}
	while (vout->next <= now) {
		vout->next += period;
		vout->rest += 1000 * NS_PER_S % refresh;
		if (vout->rest >= refresh) {
			vout->rest -= refresh;
			++vout->next;
		}
	}
	struct itimerspec at = {
		.it_value = { .tv_sec = vout->next / NS_PER_S, .tv_nsec = vout->next % NS_PER_S },
	};
	timerfd_settime(vout->clock_fd, TFD_TIMER_ABSTIME, &at, NULL);
}

static void
on_vout_present(struct wl_listener *listener, void *data)
{
	/* Headless reports variable refresh; give clients the actual period. */
	struct vout *vout = wl_container_of(listener, vout, present);
	struct wlr_output_event_present *event = data;
	event->refresh = 1000 * NS_PER_S / vout_refresh(vout);
}

static void
on_vout_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct vout *vout = wl_container_of(listener, vout, destroy);
	wl_list_remove(&vout->destroy.link);
	wl_list_remove(&vout->commit.link);
	wl_list_remove(&vout->present.link);
	const struct { struct wl_event_source *source; int fd; } watches[] = {
		{ vout->clock, vout->clock_fd }, { vout->held, vout->holder },
	};
	for (size_t i = 0; i < ARRAY_SIZE(watches); ++i) {
		if (watches[i].source) {
			wl_event_source_remove(watches[i].source);
		}
		if (watches[i].fd >= 0) {
			close(watches[i].fd);
		}
	}
	bool only = vout->only;
	*vout = (struct vout){ 0 };
	locachy_vout_locked_abs_reset();
	if (only && server.backend) {
		queue_screens_restore();
	}
}

static void
vout_notify_pointer_lock(struct vout *vout, bool locked)
{
	if (vout->pointer_state == POINTER_UNWATCHED || vout->holder < 0
			|| (vout->pointer_state == POINTER_LOCKED) == locked) {
		return;
	}
	const char *msg = locked ? "pointer locked" : "pointer unlocked";
	size_t len = strlen(msg);
	if (send(vout->holder, msg, len, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)len) {
		vout->pointer_state = locked ? POINTER_LOCKED : POINTER_UNLOCKED;
	}
}

static struct wlr_output *
locked_constraint_output(void)
{
	struct seat *seat = &server.seat;
	struct wlr_pointer_constraint_v1 *c = seat->current_constraint;
	if (!c || c->type != WLR_POINTER_CONSTRAINT_V1_LOCKED || !seat->wlr_seat
			|| c->surface != seat->wlr_seat->pointer_state.focused_surface) {
		return NULL;
	}
	struct wlr_output *out = seat->cursor
		? wlr_output_layout_output_at(server.output_layout, seat->cursor->x, seat->cursor->y)
		: NULL;
	if (out) {
		return out;
	}
	if (server.active_view && server.active_view->surface == c->surface
			&& server.active_view->output) {
		return server.active_view->output->wlr_output;
	}
	if (seat->focused_layer && seat->focused_layer->surface == c->surface) {
		return seat->focused_layer->output;
	}
	return NULL;
}

static int
on_vout_clock(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct vout *vout = data;
	uint64_t ticks;
	if (read(fd, &ticks, sizeof ticks) == sizeof ticks) {
		vout->ticking = true;
		wlr_output_send_frame(vout->output);
		vout->ticking = false;
	}
	return 0;
}

static int
on_vout_holder(int fd, uint32_t mask, void *data)
{
	struct vout *vout = data;
	char request[32];
	ssize_t len = recv(fd, request, sizeof request - 1, MSG_DONTWAIT | MSG_TRUNC);
	if (len > 0) {
		if ((size_t)len < sizeof request && !memchr(request, '\0', (size_t)len)) {
			request[len] = '\0';
			if (!strcmp(request, "watch pointer")) {
				vout->pointer_state = POINTER_UNLOCKED;
				vout_notify_pointer_lock(vout, locked_constraint_output() == vout->output);
			}
		}
		return 0;
	}
	if (len < 0 && (errno == EAGAIN || errno == EINTR)
			&& !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
		return 0;
	}
	wlr_output_destroy(vout->output);
	return 0;
}

void
locachy_vout_pointer_lock_changed(void)
{
	locachy_vout_locked_abs_reset();
	struct wlr_output *locked = locked_constraint_output();
	for (size_t i = 0; i < ARRAY_SIZE(outputs); ++i) {
		if (outputs[i].output) {
			vout_notify_pointer_lock(&outputs[i], outputs[i].output == locked);
		}
	}
}

bool
locachy_vout_locked_abs_delta(const struct wlr_pointer *pointer, double lx, double ly, double *dx, double *dy)
{
	if (!pointer || locked_abs.pointer != pointer) {
		locked_abs.pointer = pointer;
		locked_abs.lx = lx;
		locked_abs.ly = ly;
		return false;
	}
	*dx = lx - locked_abs.lx;
	*dy = ly - locked_abs.ly;
	locked_abs.lx = lx;
	locked_abs.ly = ly;
	return *dx != 0 || *dy != 0;
}

void
locachy_vout_locked_abs_reset(void)
{
	locked_abs.pointer = NULL;
}

/* *holder, if it is taken, becomes -1. */
static const char *
vout_request(char *request, int *holder, char reply[static LOCACHY_VOUT_NAME_MAX + 4])
{
	bool add = !strncmp(request, "add ", 4);
	if (!add && strncmp(request, "remove ", 7)) {
		return "error unknown command";
	}
	char *name = request + (add ? 4 : 7), *mode = add ? strchr(name, ' ') : NULL;
	bool only = false;
	if (mode) {
		*mode++ = '\0';
		only = !strcmp(mode, "only");
		if ((!only && strcmp(mode, "extend")) || *holder < 0) {
			return "error invalid output mode";
		}
	}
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
			wlr_output_destroy(output);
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
	*slot = (struct vout){ .output = created, .only = only, .holder = -1, .clock_fd = -1 };
	slot->destroy.notify = on_vout_destroy;
	wl_signal_add(&created->events.destroy, &slot->destroy);
	slot->commit.notify = on_vout_commit;
	wl_signal_add(&created->events.commit, &slot->commit);
	slot->present.notify = on_vout_present;
	wl_signal_add(&created->events.present, &slot->present);
	slot->clock_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (slot->clock_fd >= 0) {
		slot->clock = wl_event_loop_add_fd(event_loop, slot->clock_fd,
			WL_EVENT_READABLE, on_vout_clock, slot);
	}
	if (mode) {
		slot->holder = *holder;
		*holder = -1;
		slot->held = wl_event_loop_add_fd(event_loop, slot->holder,
			WL_EVENT_READABLE, on_vout_holder, slot);
	}
	if (!slot->clock || (mode && !slot->held)) {
		wlr_output_destroy(created);
		return "error could not watch virtual output";
	}
	if (only && !screens_off()) {
		wlr_output_destroy(created);
		return "error could not switch the other outputs off";
	}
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
	union {
		struct cmsghdr align;
		char bytes[CMSG_SPACE(sizeof(int))];
	} control;
	struct iovec iov = { .iov_base = request, .iov_len = sizeof request - 1 };
	struct msghdr message = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = control.bytes, .msg_controllen = sizeof control.bytes,
	};
	ssize_t len = recvmsg(fd, &message, MSG_DONTWAIT | MSG_TRUNC | MSG_CMSG_CLOEXEC);
	if (len < 0 && (errno == EAGAIN || errno == EINTR)
			&& !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
		return 0;
	}
	int passed = -1;
	if (len >= 0) {
		struct cmsghdr *c = CMSG_FIRSTHDR(&message);
		if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
			/* Alignment leaves room for a second descriptor; keep the last. */
			for (size_t at = CMSG_LEN(0); at + sizeof(int) <= c->cmsg_len; at += sizeof(int)) {
				if (passed >= 0) {
					close(passed);
				}
				memcpy(&passed, (char *)c + at, sizeof passed);
			}
		}
		char result[LOCACHY_VOUT_NAME_MAX + 4];
		const char *reply = "error invalid packet";
		if (len > 0 && (size_t)len < sizeof request && !memchr(request, '\0', (size_t)len)) {
			request[len] = '\0';
			reply = vout_request(request, &passed, result);
		}
		send(fd, reply, strlen(reply), MSG_DONTWAIT | MSG_NOSIGNAL);
	}
	if (passed >= 0) {
		close(passed);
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
		if (server.seat.wlr_seat) {
			pointer_focus.notify = on_vout_signal;
			wl_signal_add(&server.seat.wlr_seat->pointer_state.events.focus_change, &pointer_focus);
		}
#if WLR_HAS_SESSION
		if (server.session) {
			session_active.notify = on_vout_signal;
			wl_signal_add(&server.session->events.active, &session_active);
			session_destroy.notify = on_vout_signal;
			wl_signal_add(&server.session->events.destroy, &session_destroy);
		}
#endif
		return;
	}
fail:
	wlr_log_errno(WLR_ERROR, "Cannot open LOCachy virtual output socket");
	locachy_vout_finish();
}

void
locachy_vout_finish(void)
{
	if (pointer_focus.notify) {
		wl_list_remove(&pointer_focus.link);
		pointer_focus = (struct wl_listener){ 0 };
	}
	locachy_vout_locked_abs_reset();
#if WLR_HAS_SESSION
	if (session_active.notify) {
		on_vout_signal(&session_destroy, NULL);
	}
#endif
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
			wlr_output_destroy(outputs[i].output);
		}
	}
	/* labwc ends: no screen comes back. */
	if (restoring) {
		wl_event_source_remove(restoring);
		restoring = NULL;
	}
}
