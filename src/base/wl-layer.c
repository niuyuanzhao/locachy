/*
 * The full-screen overlay clients of the shared display (locachy-overview,
 * locachy-shot): their common globals, each screen's OVERLAY layer surface,
 * the keys' screen, and a surface's screen (wl-layer.h).
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#ifdef CONFIG_WAYLAND
#include <errno.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "base.h"
#include "wl-client.h"
#include "wl-layer.h"

static void overlay_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    struct wl_overlay_globals *g = data;
    const struct wl_overlay_spec *s = g->run_spec;
    unsigned want = s->required | s->optional;
    if (g->seat_devices) want |= WL_OVERLAY_SEAT;
    if (!(s->flags & WL_OVERLAY_CAPTURE_ONLY))
        want |= WL_OVERLAY_COMPOSITOR | WL_OVERLAY_LAYER_SHELL | WL_OVERLAY_OUTPUTS;
    const struct wl_binding globals[] = {
        { .type = &wl_compositor_interface, .max = 4, .bit = WL_OVERLAY_COMPOSITOR, .slot = &g->compositor },
        { .type = &wl_shm_interface, .max = 1, .bit = WL_OVERLAY_SHM, .slot = &g->shm },
        { .type = &wl_seat_interface, .max = 4, .bit = WL_OVERLAY_SEAT, .slot = &g->seat }, /* no pointer frames */
        { .type = &zwlr_layer_shell_v1_interface, .max = 4, .bit = WL_OVERLAY_LAYER_SHELL, .slot = &g->layer_shell },
        { .type = &ext_foreign_toplevel_image_capture_source_manager_v1_interface, .max = 1, .bit = WL_OVERLAY_WINDOW_SOURCES, .slot = &g->window_sources },
        { .type = &ext_output_image_capture_source_manager_v1_interface, .max = 1, .bit = WL_OVERLAY_OUTPUT_SOURCES, .slot = &g->output_sources },
        { .type = &ext_image_copy_capture_manager_v1_interface, .max = 1, .bit = WL_OVERLAY_COPIER, .slot = &g->copier },
        { .type = &wp_fractional_scale_manager_v1_interface, .max = 1, .bit = WL_OVERLAY_SCALE, .slot = &g->scale_mgr },
        { .type = &wp_viewporter_interface, .max = 1, .bit = WL_OVERLAY_VIEWPORTER, .slot = &g->viewporter },
    };
    const struct wl_binding *bound = wl_bind_table(r, name, iface, version, globals,
        sizeof globals / sizeof *globals, want & ~g->available);
    if (bound) {
        g->available |= bound->bit;
        if (bound->bit == WL_OVERLAY_SEAT) wl_seat_devices_attach(g->seat_devices, g->seat);
        return;
    }
    if ((want & WL_OVERLAY_WINDOWS) && g->windows && wl_toplevel_list_bind(g->windows, r, name, iface, version))
        return;
    if ((want & WL_OVERLAY_LISTED) && wl_listed_bind(&g->listed, r, name, iface)) return;
    if (!strcmp(iface, wl_output_interface.name)) {
        /* The current capture batch and layer set are fixed at startup. */
        if (g->collecting_outputs && !g->registry_error && (want & WL_OVERLAY_OUTPUTS)) {
            struct wl_layer_output *o = calloc(1, s->output_size ? s->output_size : sizeof *o);
            if (o) {
                unsigned max = s->output_version ? s->output_version : 1;
                if (version > max) version = max;
                if (wl_output_watch(&o->watch, r, name, version) == 0) {
                    o->wl = o->watch.snapshot.output;
                    struct wl_layer_output **tail = &g->outputs;
                    while (*tail) tail = &(*tail)->next;
                    *tail = o;
                    return;
                }
                free(o);
            }
            g->registry_error = errno ? errno : ENOMEM;
        }
        return;
    }
    if (g->global) g->global(r, name, iface, version);
}

static void overlay_removed(void *data, struct wl_registry *r, uint32_t name)
{
    struct wl_overlay_globals *g = data;
    (void)r;
    for (struct wl_layer_output *o = g->outputs; o; o = o->next) {
        if (o->watch.snapshot.global == name && g->finished) *g->finished = 1;
    }
}

static volatile sig_atomic_t overlay_stop, overlay_stop_fd = -1;

static void overlay_on_stop(int sig)
{
    (void)sig;
    int error = errno;
    overlay_stop = 1;
    uint64_t wake = 1;
    if (overlay_stop_fd >= 0) {
        /* Wake poll even if the signal arrived before it started waiting. */
        while (write(overlay_stop_fd, &wake, sizeof wake) < 0 && errno == EINTR) {}
    }
    errno = error;
}

static int overlay_finished(const struct wl_overlay_globals *g)
{
    return *g->finished || ((g->run_spec->flags & WL_OVERLAY_STOP_SIGNALS) && overlay_stop != 0);
}

static int wl_overlay_pump(struct wl_overlay_globals *g, double deadline, struct pollfd *extra, int stop_fd)
{
    enum { DISPLAY, THEME, EXTRA, STOP };
    struct wl_display *d = g->display;
    struct pollfd p[] = {
        [THEME] = { g->theme_fd, POLLIN, 0 },
        [EXTRA] = extra ? *extra : (struct pollfd){ .fd = -1 },
        [STOP] = { stop_fd, POLLIN, 0 },
    };
    if (extra) extra->revents = 0;
    int prepared = wl_poll_prepare(d, &p[DISPLAY]);
    if (prepared) return prepared > 0 ? 0 : -1;
    double left = deadline < 0 ? -1 : (deadline - uptime()) * 1000;
    int timeout = deadline < 0 ? -1 : left <= 0 ? 0 : left >= INT_MAX ? INT_MAX : (int)left + 1;
    int r = poll(p, sizeof p / sizeof *p, timeout);
    if (wl_poll_finish(d, p[DISPLAY].revents, r) < 0 && !(r < 0 && errno == EINTR)) return -1;
    if ((p[THEME].revents & POLLIN) && theme_watch_read && theme_watch_read(g->theme_fd))
        wl_layer_dirty_all(g->outputs);
    if (p[THEME].revents & (POLLHUP | POLLERR | POLLNVAL)) {
        close(g->theme_fd);
        g->theme_fd = -1;
    }
    if (extra) extra->revents = p[EXTRA].revents;
    return 0;
}

void wl_layer_dirty_all(struct wl_layer_output *first)
{
    for (struct wl_layer_output *o = first; o; o = o->next) o->dirty = 1;
}

static int layer_input_region(struct wl_layer_output *o, int commit)
{
    int no_input = o->flags & WL_LAYER_NO_INPUT;
    if (!no_input && (!o->ops || !o->ops->input)) return 0;
    struct wl_region *region = wl_compositor_create_region(o->owner->compositor);
    if (!region) {
        say("Wayland: cannot set the layer input region: %s", strerror(errno));
        return -1;
    }
    if (!no_input) o->ops->input(o, region, o->arg);
    wl_surface_set_input_region(o->surf, region);
    wl_region_destroy(region);
    if (commit) wl_surface_commit(o->surf);
    return 0;
}

void wl_layer_refresh_input(struct wl_layer_output *o, int commit)
{
    if (o && o->surf) layer_input_region(o, commit);
}

static int layer_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                       union wl_argument *a)
{
    struct wl_layer_output *o = wl_proxy_get_user_data(target);
    (void)impl; (void)msg;
    if (opcode == 1) { /* closed */
        o->configured = 0;
        if (o->ops && o->ops->closed) o->ops->closed(o, o->arg);
        else if (o->owner->finished) *o->owner->finished = 1;
        return 0;
    }
    if (opcode != 0) return 0;
    zwlr_layer_surface_v1_ack_configure(target, a[0].u);
    uint32_t w = a[1].u, h = a[2].u;
    /* A zero component means the client can choose that dimension. Prefer the
     * explicit requested size over the previous size so resizes are not clipped. */
    int client_size = o->flags & WL_LAYER_CLIENT_SIZE;
    if (client_size) {
        if (w > INT_MAX) w = 0;
        if (h > INT_MAX) h = 0;
    } else {
        if (!w) w = o->requested_w ? o->requested_w : o->w ? o->w : o->fallback_width;
        if (!h) h = o->requested_h ? o->requested_h : o->h;
    }
    o->dirty = 1;
    if ((!client_size && (!w || !h)) || w > INT_MAX || h > INT_MAX) {
        o->configured = 0;
        return 0;
    }
    int resized = !o->configured || o->w != w || o->h != h;
    o->w = w;
    o->h = h;
    if (layer_input_region(o, 0) < 0) {
        o->configured = 0;
        return 0;
    }
    o->configured = 1;
    if (o->ops && o->ops->configured) o->ops->configured(o, resized, o->arg);
    else if (o->owner->configured) o->owner->configured(o, resized);
    return 0;
}

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *scale, uint32_t scale120)
{
    struct wl_layer_output *o = data;
    (void)scale;
    if (!(o->flags & WL_LAYER_CLIENT_SIZE) && (!scale120 || o->scale120 == scale120)) return;
    o->scale120 = scale120;
    o->dirty = 1;
    if (o->ops && o->ops->scaled) o->ops->scaled(o, o->arg);
}

int wl_layer_surface_open(struct wl_layer_output *o, const struct wl_overlay_globals *g,
                          const struct wl_layer_spec *s)
{
    static const struct wp_fractional_scale_v1_listener scale_listener = { preferred_scale };
    if (!o || !g || !g->layer_shell || !g->compositor || !s || !s->ns || o->surf ||
        s->width > INT_MAX || s->height > INT_MAX || s->fallback_width > INT_MAX) { errno = EINVAL; return -1; }
    if (s->keyboard >= ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
        zwlr_layer_shell_v1_get_version(g->layer_shell) < 4) { errno = ENOTSUP; return -1; }
    o->owner = g;
    o->ops = s->ops;
    o->arg = s->arg;
    o->flags = s->flags;
    o->w = o->h = 0;
    o->requested_w = s->width;
    o->requested_h = s->height;
    o->fallback_width = s->fallback_width;
    o->requested_exclusive = s->exclusive;
    o->scale120 = 120;
    o->keyboard = s->keyboard != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
    o->pace = (struct wl_shm_frame_pace){ .pending = &o->frame_cb };
    struct wp_fractional_scale_manager_v1 *mgr = s->flags & WL_LAYER_FRACTIONAL ? g->scale_mgr : NULL;
    o->surf = wl_scaled_surface_create(g->compositor, mgr, g->viewporter, &o->fscale, &o->viewport,
                                       &scale_listener, o, s->flags & WL_LAYER_VIEWPORT);
    if (o->surf) o->layer = zwlr_layer_shell_v1_get_layer_surface(g->layer_shell, o->surf, s->output, s->layer, s->ns);
    int error = !o->layer ? errno : 0;
    if (!o->layer || wl_proxy_add_dispatcher((struct wl_proxy *)o->layer, layer_event, NULL, o) < 0) {
        if (o->layer) error = EIO;
        wl_layer_surface_close(o);
        errno = error;
        return -1;
    }
    zwlr_layer_surface_v1_set_anchor(o->layer, s->anchors);
    if (s->width || s->height) zwlr_layer_surface_v1_set_size(o->layer, s->width, s->height);
    zwlr_layer_surface_v1_set_exclusive_zone(o->layer, s->exclusive);
    zwlr_layer_surface_v1_set_margin(o->layer, s->margin[0], s->margin[1], s->margin[2], s->margin[3]);
    zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer, s->keyboard);
    if (!(s->flags & WL_LAYER_DEFER_COMMIT)) wl_surface_commit(o->surf);
    return 0;
}

void wl_layer_surface_close(struct wl_layer_output *o)
{
    if (!o) return;
    if (o->frame_cb) wl_callback_destroy(o->frame_cb);
    if (o->fscale) wp_fractional_scale_v1_destroy(o->fscale);
    if (o->viewport) wp_viewport_destroy(o->viewport);
    if (o->layer) zwlr_layer_surface_v1_destroy(o->layer);
    if (o->surf) wl_surface_destroy(o->surf);
    o->frame_cb = NULL;
    o->fscale = NULL;
    o->viewport = NULL;
    o->layer = NULL;
    o->surf = NULL;
    o->owner = NULL;
    o->ops = NULL;
    o->arg = NULL;
    o->configured = o->dirty = o->keyboard = 0;
}

void wl_layer_surface_resize(struct wl_layer_output *o, uint32_t w, uint32_t h, int32_t exclusive)
{
    if (!o || !o->surf || !o->layer) return;
    if (w > INT_MAX || h > INT_MAX) {
        say("Wayland: invalid layer size %ux%u", w, h);
        return;
    }
    int resized = w != o->requested_w || h != o->requested_h;
    int exclusive_changed = exclusive >= 0 && exclusive != o->requested_exclusive;
    if (resized) {
        o->requested_w = w;
        o->requested_h = h;
        zwlr_layer_surface_v1_set_size(o->layer, w, h);
    }
    if (exclusive_changed) {
        o->requested_exclusive = exclusive;
        zwlr_layer_surface_v1_set_exclusive_zone(o->layer, exclusive);
    }
    if (resized || exclusive_changed) wl_surface_commit(o->surf);
}

static void overlay_corner_hole(struct wl_layer_output *o, struct wl_region *region, void *arg)
{
    (void)arg;
    wl_region_add(region, 0, 0, (int32_t)o->w, (int32_t)o->h);
    wl_region_subtract(region, 0, 0, 1, 1);
}

/* KWin's active screen is the one last interacted with: the pointer moved
 * or pressed on it, or touched; its surface alone keeps the keys. A screen
 * without a surface keeps none. */
void wl_layer_keyboard_to(struct wl_layer_output *first, struct wl_layer_output *target)
{
    if (!target || !target->layer || target->keyboard) return;
    for (struct wl_layer_output *e = first; e; e = e->next) {
        e->keyboard = e == target;
        if (!e->layer) continue;
        zwlr_layer_surface_v1_set_keyboard_interactivity(e->layer, e == target ?
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        e->dirty = 1; /* committed when drawn */
    }
}

struct wl_layer_output *wl_layer_output_of(struct wl_layer_output *first, const struct wl_surface *s)
{
    for (struct wl_layer_output *e = first; s && e; e = e->next) {
        if (e->surf == s) return e;
    }
    return NULL;
}

int wl_layer_frame_begin(struct wl_shm_frame *frame, struct wl_layer_output *o, struct wl_shm_buf *pool,
                         size_t count, int w, int h, uint32_t format, unsigned flags, const char *label)
{
    const struct wl_shm_frame_spec spec = {
        .shm = o->owner ? o->owner->shm : NULL, .surface = o->surf, .viewport = o->viewport,
        .pool = pool, .pool_count = count, .logical_w = (int)o->w, .logical_h = (int)o->h,
        .w = w, .h = h, .format = format, .flags = flags, .label = label,
    };
    if (!spec.shm) { *frame = (struct wl_shm_frame){0}; errno = EINVAL; return -1; }
    return wl_shm_frame_begin(frame, &spec, &o->pace);
}

uint32_t wl_layer_scale(const struct wl_layer_output *o)
{
    return o->viewport ? o->scale120 : 120;
}

int wl_overlay_run(struct wl_overlay_globals *g, const struct wl_overlay_spec *s, void *arg)
{
    static const struct wl_registry_listener reg_listener = { overlay_global, overlay_removed };
    if (!g || !s || !s->name || g->display || g->outputs ||
        (g->windows && (!g->windows->ops || g->windows->ops->elem_size < sizeof(struct wl_overlay_window))) ||
        (s->output_size && s->output_size < sizeof(struct wl_layer_output))) { errno = EINVAL; return -1; }
    int stop_signals = (s->flags & WL_OVERLAY_STOP_SIGNALS) != 0;
    if (stop_signals && overlay_stop_fd >= 0) { errno = EBUSY; return -1; }
    int stop_fd = -1, stop_installed = 0;
    const int signals[] = { SIGTERM, SIGINT };
    struct sigaction saved_signals[2];
    int local_finished = 0, *saved_finished = g->finished;
    if (!g->finished) g->finished = &local_finished;
    struct wl_layer_pointer *pointer = s->pointer;
    struct wl_cursor_state *cursor = pointer ? pointer->cursor : NULL;
    if (pointer) pointer->g = g;
    struct wl_seat_devices *devices = g->seat_devices;
    void *saved_pointer_data = devices ? devices->pointer_data : NULL;
    int share_touch = pointer && devices && devices->touch_listener == &wl_layer_touch_listener && !devices->touch_data;
    if (pointer && devices) devices->pointer_data = pointer;
    if (share_touch) devices->touch_data = pointer;
    g->run_spec = s;
    g->available = 0;
    g->registry_error = 0;
    g->collecting_outputs = 1;
    g->theme_fd = -1;
    int status = -1;
    if (stop_signals) {
        struct sigaction action = { .sa_handler = overlay_on_stop };
        sigemptyset(&action.sa_mask);
        overlay_stop = 0;
        stop_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (stop_fd >= 0) {
            overlay_stop_fd = stop_fd;
            for (; stop_installed < 2; stop_installed++) {
                if (sigaction(signals[stop_installed], &action, &saved_signals[stop_installed]) < 0) break;
            }
        }
        if (stop_installed != 2) {
            say("%s: cannot watch stop signals: %s", s->name, strerror(errno));
            goto done;
        }
    }
    g->display = wl_display_connect(NULL);
    g->registry = g->display ? wl_display_get_registry(g->display) : NULL;
    if (!g->registry || wl_registry_add_listener(g->registry, &reg_listener, g) != 0 ||
        wl_display_roundtrip(g->display) < 0 || wl_display_roundtrip(g->display) < 0) {
        if (stop_signals && overlay_stop) { status = 0; goto done; }
        say("%s: cannot connect to the compositor: %s", s->name, strerror(errno));
        goto done;
    }
    g->collecting_outputs = 0;
    if (stop_signals && overlay_stop) { status = 0; goto done; }
    unsigned have = g->available;
    if (g->windows && g->windows->mgr) have |= WL_OVERLAY_WINDOWS;
    if (g->listed.list) have |= WL_OVERLAY_LISTED;
    if (g->outputs) have |= WL_OVERLAY_OUTPUTS;
    if (g->registry_error) {
        say("%s: cannot bind an output: %s", s->name, strerror(g->registry_error));
        goto done;
    }
    unsigned missing = s->required & ~have;
    if (!(s->flags & WL_OVERLAY_CAPTURE_ONLY))
        missing |= (WL_OVERLAY_OUTPUTS | WL_OVERLAY_COMPOSITOR | WL_OVERLAY_LAYER_SHELL) & ~have;
    if (missing) {
        say("%s: compositor lacks required overlay globals (mask 0x%x)", s->name, missing);
        goto done;
    }
    if (cursor) {
        cursor->compositor = g->compositor;
        cursor->viewporter = g->viewporter;
    }
    if (s->capture_ms || s->capture) {
        struct wl_toplevel *first = g->windows ? g->windows->first : NULL;
        int live = s->flags & WL_OVERLAY_LIVE_CAPTURE, cap_rc = 0;
        wl_toplevel_pair(&g->listed, first);
        for (struct wl_toplevel *t = first; t; t = t->next) {
            struct wl_overlay_window *w = (struct wl_overlay_window *)t;
            wl_capture_start(&w->cap, g->copier, g->shm, g->copier && t->listed && g->window_sources ?
                ext_foreign_toplevel_image_capture_source_manager_v1_create_source(g->window_sources, t->listed->handle) :
                NULL, &w->img, live, w, s->capture);
        }
        for (struct wl_layer_output *o = g->outputs; o; o = o->next) {
            wl_capture_start(&o->bg_cap, g->copier, g->shm, g->copier && g->output_sources ?
                ext_output_image_capture_source_manager_v1_create_source(g->output_sources, o->wl) : NULL,
                &o->bg, 0, NULL, s->capture);
        }
        double deadline = uptime() + s->capture_ms / 1000.0;
        while (!overlay_finished(g) && (cap_rc = wl_display_dispatch_pending(g->display)) >= 0) {
            int pending = 0;
            for (struct wl_layer_output *o = g->outputs; o; o = o->next) pending |= !o->bg_cap.done;
            for (struct wl_toplevel *t = g->windows ? g->windows->first : NULL; t; t = t->next)
                pending |= !((struct wl_overlay_window *)t)->cap.done;
            if (!pending || overlay_finished(g) || uptime() >= deadline ||
                (cap_rc = wl_overlay_pump(g, deadline, NULL, stop_fd)) < 0) break;
        }
        for (struct wl_layer_output *o = g->outputs; o; o = o->next) wl_capture_free(&o->bg_cap);
        if (!live) {
            for (struct wl_toplevel *t = g->windows ? g->windows->first : NULL; t; t = t->next)
                wl_capture_free(&((struct wl_overlay_window *)t)->cap);
        }
        if (cap_rc < 0) {
            say("%s: initial capture failed: %s", s->name, strerror(errno));
            goto done;
        }
    }
    status = 0;
    if (overlay_finished(g)) goto done;
    if (s->ready) status = s->ready(g, arg);
    if (status || overlay_finished(g) || (s->flags & WL_OVERLAY_CAPTURE_ONLY)) goto done;
    struct wl_layer_output *focus = s->focus ? s->focus(g, arg) : g->outputs;
    const struct wl_layer_ops layer_ops = {
        .input = (s->flags & WL_OVERLAY_INPUT_CORNER_HOLE) ? overlay_corner_hole : NULL,
    };
    int mapped = 0;
    for (struct wl_layer_output *o = g->outputs; o && !overlay_finished(g); o = o->next) {
        const struct wl_layer_spec spec = {
            .ns = s->name, .output = o->wl, .layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
            .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                       ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
            .keyboard = o == focus ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE :
                                     ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE,
            .exclusive = -1, .flags = WL_LAYER_FRACTIONAL, .ops = &layer_ops,
        };
        if (wl_layer_surface_open(o, g, &spec) == 0) mapped++;
        else say("%s: cannot open a layer surface: %s", s->name, strerror(errno));
    }
    if (overlay_finished(g)) goto done;
    if (!mapped) { status = -1; goto done; }
    if (s->flags & WL_OVERLAY_THEME) {
        if (g->theme_fd < 0 && theme_watch_open && theme_watch_read) g->theme_fd = theme_watch_open();
        if (theme_reload && theme_reload()) wl_layer_dirty_all(g->outputs);
    }
    while (!overlay_finished(g)) {
        if (wl_display_dispatch_pending(g->display) < 0) { status = -1; break; }
        if (overlay_finished(g)) break;
        double deadline = -1;
        struct pollfd extra = { .fd = -1 };
        int tick = s->tick ? s->tick(g, arg, &deadline, &extra) : 0;
        if (tick < 0) status = -1;
        if (tick || overlay_finished(g)) break;
        for (struct wl_layer_output *o = g->outputs; s->draw && o && !overlay_finished(g); o = o->next) {
            if (o->dirty && o->configured && !o->frame_cb) s->draw(o, arg);
        }
        if (overlay_finished(g)) break;
        if (wl_overlay_pump(g, deadline, &extra, stop_fd) < 0) { status = -1; break; }
        if (!overlay_finished(g) && s->events && extra.revents) s->events(&extra, arg);
    }
    if (status < 0) say("%s: overlay loop failed: %s", s->name, strerror(errno));
done:
    wl_seat_devices_clear(devices);
    if (s->cleanup) s->cleanup(g, arg);
    wl_cursor_close(cursor);
    if (g->windows) {
        while (g->windows->first) {
            struct wl_toplevel *t = g->windows->first;
            struct wl_overlay_window *w = (struct wl_overlay_window *)t;
            g->windows->first = t->next;
            wl_capture_free(&w->cap);
            wl_image_free(&w->img);
            zwlr_foreign_toplevel_handle_v1_destroy(t->handle);
            free(w);
        }
        if (g->windows->mgr) zwlr_foreign_toplevel_manager_v1_destroy(g->windows->mgr);
        g->windows->mgr = NULL;
        if (g->windows->ownership) wl_proxy_destroy((struct wl_proxy *)g->windows->ownership);
        g->windows->ownership = NULL;
    }
    while (g->listed.first) {
        struct wl_listed *e = g->listed.first;
        g->listed.first = e->next;
        ext_foreign_toplevel_handle_v1_destroy(e->handle);
        free(e);
    }
    /* Disconnect is next; do not start another toplevel protocol exchange. */
    if (g->listed.list) wl_proxy_destroy((struct wl_proxy *)g->listed.list);
    g->listed.list = NULL;
    while (g->outputs) {
        struct wl_layer_output *o = g->outputs;
        g->outputs = o->next;
        wl_layer_surface_close(o);
        wl_output_unwatch(&o->watch);
        wl_image_free(&o->bg);
        free(o);
    }
    /* Manager/global lifetimes end with the connection. Drop the local
     * proxies now without sending a second set of shutdown requests. */
    void *globals[] = { g->copier, g->output_sources, g->window_sources, g->scale_mgr, g->viewporter,
                        g->layer_shell, g->seat, g->shm, g->compositor };
    for (size_t i = 0; i < sizeof globals / sizeof *globals; i++) {
        if (globals[i]) wl_proxy_destroy(globals[i]);
    }
    if (g->display && !wl_display_get_error(g->display)) wl_display_flush(g->display);
    if (g->theme_fd >= 0) close(g->theme_fd);
    if (g->registry) wl_registry_destroy(g->registry);
    if (g->display) wl_display_disconnect(g->display);
    *g = (struct wl_overlay_globals){
        .theme_fd = -1, .seat_devices = g->seat_devices, .windows = g->windows,
        .global = g->global, .configured = g->configured, .finished = saved_finished,
    };
    if (devices) devices->pointer_data = saved_pointer_data;
    if (share_touch) devices->touch_data = NULL;
    if (pointer) {
        pointer->out = NULL;
        pointer->touch = pointer->touch_active = 0;
    }
    while (stop_installed > 0) {
        --stop_installed;
        if (sigaction(signals[stop_installed], &saved_signals[stop_installed], NULL) < 0) {
            say("%s: cannot restore the stop signal handler: %s", s->name, strerror(errno));
            status = -1;
        }
    }
    if (stop_fd >= 0) {
        overlay_stop_fd = -1;
        overlay_stop = 0;
        close(stop_fd);
    }
    return status;
}

static void wl_layer_pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, int32_t x, int32_t y)
{
    struct wl_layer_pointer *ptr = data;
    ptr->touch = 0;
    ptr->out = wl_layer_output_of(ptr->g->outputs, s);
    if (!ptr->out) return;
    ptr->x = wl_fixed_to_double(x);
    ptr->y = wl_fixed_to_double(y);
    wl_layer_keyboard_to(ptr->g->outputs, ptr->out);
    if (ptr->entered) ptr->entered();
    wl_cursor_apply(ptr->cursor, ptr->g->shm, p, serial, ptr->out->scale120, ptr->cursor_names);
}

static void wl_layer_pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    struct wl_layer_pointer *ptr = data;
    (void)p; (void)serial; (void)s;
    if (ptr->reset) ptr->reset();
    ptr->out = NULL;
}

static void layer_pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    struct wl_layer_pointer *lp = data;
    (void)p;
    lp->touch = 0;
    lp->x = wl_fixed_to_double(x);
    lp->y = wl_fixed_to_double(y);
    if (lp->out) wl_layer_keyboard_to(lp->g->outputs, lp->out);
    if (lp->motion) lp->motion(lp, time);
}

static void layer_pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                                 uint32_t state)
{
    struct wl_layer_pointer *lp = data;
    (void)p;
    if (lp->button) lp->button(lp, serial, time, button, state);
}

const struct wl_pointer_listener wl_layer_pointer_listener = {
    .enter = wl_layer_pointer_enter, .leave = wl_layer_pointer_leave,
    .motion = layer_pointer_motion, .button = layer_pointer_button,
};

static void layer_touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                             struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    struct wl_layer_pointer *lp = data;
    (void)t;
    if (lp->touch_active) return;
    struct wl_layer_output *out = wl_layer_output_of(lp->g->outputs, s);
    if (!out) return;
    lp->touch = lp->touch_active = 1;
    lp->touch_id = id;
    lp->out = out;
    lp->x = wl_fixed_to_double(x);
    lp->y = wl_fixed_to_double(y);
    wl_layer_keyboard_to(lp->g->outputs, out);
    if (lp->button) lp->button(lp, serial, time, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
}

static void layer_touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
    struct wl_layer_pointer *lp = data;
    (void)t;
    if (!lp->touch_active || id != lp->touch_id) return;
    lp->touch_active = 0;
    if (lp->button) lp->button(lp, serial, time, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
}

static void layer_touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    struct wl_layer_pointer *lp = data;
    (void)t;
    if (!lp->touch_active || id != lp->touch_id) return;
    lp->x = wl_fixed_to_double(x);
    lp->y = wl_fixed_to_double(y);
    if (lp->motion) lp->motion(lp, time);
}

static void layer_touch_cancel(void *data, struct wl_touch *t)
{
    struct wl_layer_pointer *lp = data;
    (void)t;
    lp->touch_active = lp->touch = 0;
    if (lp->reset) lp->reset();
}

const struct wl_touch_listener wl_layer_touch_listener = {
    .down = layer_touch_down, .up = layer_touch_up,
    .motion = layer_touch_motion, .cancel = layer_touch_cancel,
};

#else
typedef int wl_layer_not_built;
#endif
