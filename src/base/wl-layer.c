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
#include <poll.h>
#include <stdlib.h>
#include <string.h>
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

static void output_append(struct wl_overlay_globals *g, struct wl_layer_output *o)
{
    struct wl_layer_output **tail = &g->outputs;
    while (*tail) tail = &(*tail)->next;
    *tail = o;
}

static void overlay_output(struct wl_overlay_globals *g, struct wl_registry *r, uint32_t name, uint32_t version)
{
    const struct wl_overlay_spec *s = g->run_spec;
    struct wl_layer_output *o = calloc(1, s->output_size ? s->output_size : sizeof *o);
    if (o) {
        unsigned max = s->output_version ? s->output_version : s->output_ops ? 4 : 1;
        if (version > max) version = max;
        if (wl_output_watch(&o->watch, r, name, version, s->output_ops, o) == 0) {
            o->wl = o->watch.snapshot.output;
            o->global = name;
            output_append(g, o);
            return;
        }
        free(o);
    }
    g->registry_error = errno ? errno : ENOMEM;
}

static void overlay_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    struct wl_overlay_globals *g = data;
    const struct wl_overlay_spec *s = g->run_spec;
    unsigned want = s->required | s->optional;
    if (g->seat_devices) want |= WL_OVERLAY_SEAT;
    if (!(s->flags & WL_OVERLAY_CAPTURE_ONLY))
        want |= WL_OVERLAY_COMPOSITOR | WL_OVERLAY_LAYER_SHELL | WL_OVERLAY_OUTPUTS;
    const struct {
        const struct wl_interface *iface;
        unsigned bit, max;
        void *field;
    } globals[] = {
        { &wl_compositor_interface, WL_OVERLAY_COMPOSITOR, 4, &g->compositor },
        { &wl_shm_interface, WL_OVERLAY_SHM, 1, &g->shm },
        { &wl_seat_interface, WL_OVERLAY_SEAT, 4, &g->seat }, /* no pointer frames */
        { &zwlr_layer_shell_v1_interface, WL_OVERLAY_LAYER_SHELL, 4, &g->layer_shell },
        { &ext_foreign_toplevel_image_capture_source_manager_v1_interface, WL_OVERLAY_WINDOW_SOURCES, 1, &g->window_sources },
        { &ext_output_image_capture_source_manager_v1_interface, WL_OVERLAY_OUTPUT_SOURCES, 1, &g->output_sources },
        { &ext_image_copy_capture_manager_v1_interface, WL_OVERLAY_COPIER, 1, &g->copier },
        { &wp_fractional_scale_manager_v1_interface, WL_OVERLAY_SCALE, 1, &g->scale_mgr },
        { &wp_viewporter_interface, WL_OVERLAY_VIEWPORTER, 1, &g->viewporter },
    };
    for (size_t i = 0; i < sizeof globals / sizeof *globals; i++) {
        if (strcmp(iface, globals[i].iface->name)) continue;
        if (!(want & globals[i].bit) || (g->available & globals[i].bit)) return;
        unsigned max = globals[i].max;
        void *proxy = wl_registry_bind(r, name, globals[i].iface, version < max ? version : max);
        if (proxy) {
            memcpy(globals[i].field, &proxy, sizeof proxy);
            g->available |= globals[i].bit;
            if (globals[i].bit == WL_OVERLAY_SEAT) wl_seat_devices_attach(g->seat_devices, g->seat);
        }
        return;
    }
    if ((want & WL_OVERLAY_WINDOWS) && g->windows && wl_toplevel_list_bind(g->windows, r, name, iface, version))
        return;
    if ((want & WL_OVERLAY_LISTED) && wl_listed_bind(&g->listed, r, name, iface)) return;
    if (!strcmp(iface, wl_output_interface.name)) {
        /* The current capture batch and layer set are fixed at startup. */
        if (g->collecting_outputs && !g->registry_error && (want & WL_OVERLAY_OUTPUTS))
            overlay_output(g, r, name, version);
        return;
    }
    if (g->global) g->global(r, name, iface, version);
}

static void overlay_removed(void *data, struct wl_registry *r, uint32_t name)
{
    struct wl_overlay_globals *g = data;
    (void)r;
    if (g->removed) g->removed(name);
    for (struct wl_layer_output *o = g->outputs; o; o = o->next) {
        if (o->global == name && g->finished) *g->finished = 1;
    }
}

static void wl_overlay_disconnect(struct wl_overlay_globals *g)
{
    if (g->theme_fd >= 0) close(g->theme_fd);
    if (g->registry) wl_registry_destroy(g->registry);
    if (g->display) wl_display_disconnect(g->display);
    g->registry = NULL;
    g->display = NULL;
    g->theme_fd = -1;
}

static int wl_overlay_connect(struct wl_overlay_globals *g)
{
    static const struct wl_registry_listener listener = { overlay_global, overlay_removed };
    g->theme_fd = -1;
    g->display = wl_display_connect(NULL);
    if (!g->display) return -1;
    g->registry = wl_display_get_registry(g->display);
    if (g->registry && wl_registry_add_listener(g->registry, &listener, g) == 0 &&
        wl_display_roundtrip(g->display) >= 0 && wl_display_roundtrip(g->display) >= 0) return 0;
    return -1;
}

static void wl_overlay_watch_theme(struct wl_overlay_globals *g)
{
    if (g->theme_fd < 0 && theme_watch_open && theme_watch_read) g->theme_fd = theme_watch_open();
    if (theme_reload && theme_reload()) wl_layer_dirty_all(g->outputs);
}

static int wl_overlay_pump(struct wl_overlay_globals *g, double deadline, struct pollfd *extra)
{
    enum { DISPLAY, THEME, EXTRA };
    struct wl_display *d = g->display;
    struct pollfd p[] = {
        [THEME] = { g->theme_fd, POLLIN, 0 },
        [EXTRA] = extra ? *extra : (struct pollfd){ .fd = -1 },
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

static int wl_overlay_capture(struct wl_overlay_globals *g, const struct wl_capture_ops *ops, int live, double budget)
{
    struct wl_toplevel *first = g->windows ? g->windows->first : NULL;
    size_t n = 0, started = 0;
    for (struct wl_layer_output *o = g->outputs; o; o = o->next) n++;
    struct wl_capture *bg = n ? calloc(n, sizeof *bg) : NULL;
    if (n && !bg) return -1;
    int status;
    wl_toplevel_pair(&g->listed, first, wl_toplevel_next);
    for (struct wl_toplevel *t = first; t; t = t->next) {
        struct wl_overlay_window *w = (struct wl_overlay_window *)t;
        wl_capture_start(&w->cap, g->copier, g->shm, g->copier && t->listed && g->window_sources ?
            ext_foreign_toplevel_image_capture_source_manager_v1_create_source(g->window_sources, t->listed->handle) :
            NULL, &w->img, live, w, ops);
    }
    for (struct wl_layer_output *o = g->outputs; o && started < n; o = o->next) {
        wl_capture_start(&bg[started++], g->copier, g->shm, g->copier && g->output_sources ?
            ext_output_image_capture_source_manager_v1_create_source(g->output_sources, o->wl) : NULL,
            &o->bg, 0, NULL, ops);
    }
    double deadline = uptime() + budget;
    while ((status = wl_display_dispatch_pending(g->display)) >= 0) {
        int pending = 0;
        for (size_t i = 0; i < started; i++) pending |= !bg[i].done;
        for (struct wl_toplevel *t = g->windows ? g->windows->first : NULL; t; t = t->next)
            pending |= !((struct wl_overlay_window *)t)->cap.done;
        if (!pending || (g->finished && *g->finished) || uptime() >= deadline ||
            (status = wl_overlay_pump(g, deadline, NULL)) < 0) break;
    }
    for (size_t i = 0; i < started; i++) wl_capture_free(&bg[i]);
    free(bg);
    if (!live) {
        for (struct wl_toplevel *t = g->windows ? g->windows->first : NULL; t; t = t->next)
            wl_capture_free(&((struct wl_overlay_window *)t)->cap);
    }
    return status < 0 ? -1 : 0;
}

void wl_layer_dirty_all(struct wl_layer_output *first)
{
    for (struct wl_layer_output *o = first; o; o = o->next) o->dirty = 1;
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h)
{
    struct wl_layer_output *o = data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    /* A zero component means the client can choose that dimension. Use
     * the requested or previous size if there is one. */
    if (!w) w = o->w ? o->w : o->requested_w;
    if (!h) h = o->h ? o->h : o->requested_h;
    o->dirty = 1;
    if (!w || !h || w > INT_MAX || h > INT_MAX) {
        o->configured = 0;
        return;
    }
    int resized = !o->configured || o->w != w || o->h != h;
    o->w = w;
    o->h = h;
    if ((o->flags & WL_LAYER_NO_INPUT) || (o->ops && o->ops->input)) {
        struct wl_region *region = wl_compositor_create_region(o->owner->compositor);
        if (!region) {
            o->configured = 0;
            say("Wayland: cannot set the layer input region: %s", strerror(errno));
            return;
        }
        if (!(o->flags & WL_LAYER_NO_INPUT)) o->ops->input(o, region, o->arg);
        wl_surface_set_input_region(o->surf, region);
        wl_region_destroy(region);
    }
    o->configured = 1;
    if (o->ops && o->ops->configured) o->ops->configured(o, resized, o->arg);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer)
{
    struct wl_layer_output *o = data;
    (void)layer;
    o->configured = 0;
    if (o->ops && o->ops->closed) o->ops->closed(o, o->arg);
}

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *scale, uint32_t scale120)
{
    struct wl_layer_output *o = data;
    (void)scale;
    if (!scale120 || o->scale120 == scale120) return;
    o->scale120 = scale120;
    o->dirty = 1;
    if (o->ops && o->ops->scaled) o->ops->scaled(o, o->arg);
}

int wl_layer_surface_open(struct wl_layer_output *o, const struct wl_overlay_globals *g,
                          const struct wl_layer_spec *s)
{
    static const struct zwlr_layer_surface_v1_listener layer_listener = { layer_configure, layer_closed };
    static const struct wp_fractional_scale_v1_listener scale_listener = { preferred_scale };
    if (!o || !g || !g->layer_shell || !g->compositor || !s || !s->ns || o->surf ||
        s->width > INT_MAX || s->height > INT_MAX) { errno = EINVAL; return -1; }
    if (s->keyboard >= ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
        zwlr_layer_shell_v1_get_version(g->layer_shell) < 4) { errno = ENOTSUP; return -1; }
    o->owner = g;
    o->ops = s->ops;
    o->arg = s->arg;
    o->flags = s->flags;
    o->w = o->h = 0;
    o->requested_w = s->width;
    o->requested_h = s->height;
    o->scale120 = 120;
    o->keyboard = s->keyboard != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
    o->pace = (struct wl_shm_frame_pace){ .pending = &o->frame_cb };
    o->surf = wl_scaled_surface_create(g->compositor, s->flags & WL_LAYER_FRACTIONAL ? g->scale_mgr : NULL,
                                       g->viewporter, &o->fscale, &o->viewport, &scale_listener, o);
    if (o->surf && !o->viewport && (s->flags & WL_LAYER_VIEWPORT) && g->viewporter)
        o->viewport = wp_viewporter_get_viewport(g->viewporter, o->surf);
    if (o->surf) o->layer = zwlr_layer_shell_v1_get_layer_surface(g->layer_shell, o->surf, s->output, s->layer, s->ns);
    if (!o->layer) {
        int error = errno;
        wl_layer_surface_close(o);
        errno = error;
        return -1;
    }
    if (zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o) < 0) {
        wl_layer_surface_close(o);
        errno = EIO;
        return -1;
    }
    zwlr_layer_surface_v1_set_anchor(o->layer, s->anchors);
    if (s->width || s->height) zwlr_layer_surface_v1_set_size(o->layer, s->width, s->height);
    zwlr_layer_surface_v1_set_exclusive_zone(o->layer, s->exclusive);
    zwlr_layer_surface_v1_set_margin(o->layer, s->margin[0], s->margin[1], s->margin[2], s->margin[3]);
    zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer, s->keyboard);
    wl_surface_commit(o->surf);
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

static void overlay_configured(struct wl_layer_output *o, int resized, void *arg)
{
    (void)arg;
    if (o->owner->configured) o->owner->configured(o, resized);
}

static void overlay_scaled(struct wl_layer_output *o, void *arg)
{
    (void)arg;
    if (o->owner->scaled) o->owner->scaled(o);
}

static void overlay_closed(struct wl_layer_output *o, void *arg)
{
    (void)arg;
    if (o->owner->finished) *o->owner->finished = 1;
}

static void overlay_corner_hole(struct wl_layer_output *o, struct wl_region *region, void *arg)
{
    (void)arg;
    wl_region_add(region, 0, 0, (int32_t)o->w, (int32_t)o->h);
    wl_region_subtract(region, 0, 0, 1, 1);
}

static int wl_layer_overlay_create(struct wl_layer_output *o, const struct wl_overlay_globals *g, const char *ns,
                            int keyboard_here)
{
    static const struct wl_layer_ops ops[] = {
        { .configured = overlay_configured, .scaled = overlay_scaled, .closed = overlay_closed },
        { .configured = overlay_configured, .scaled = overlay_scaled, .closed = overlay_closed,
          .input = overlay_corner_hole },
    };
    int hole = g && g->run_spec && (g->run_spec->flags & WL_OVERLAY_INPUT_CORNER_HOLE);
    const struct wl_layer_spec spec = {
        .ns = ns, .output = o ? o->wl : NULL, .layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
        .anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
        .keyboard = keyboard_here ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE :
                                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE,
        .exclusive = -1, .flags = WL_LAYER_FRACTIONAL, .ops = &ops[hole],
    };
    return wl_layer_surface_open(o, g, &spec);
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

uint32_t wl_layer_scale(const struct wl_layer_output *o)
{
    return o->viewport ? o->scale120 : 120;
}

int wl_layer_frame_begin(struct wl_layer_output *o, struct wl_layer_frame *f, struct wl_shm *shm,
                         struct wl_shm_buf *pair, int w, int h, const char *label)
{
    if (!o->configured || o->frame_cb) return -1;
    const struct wl_shm_frame_spec spec = {
        .shm = shm, .surface = o->surf, .viewport = o->viewport, .pool = pair, .pool_count = pair ? 2 : 0,
        .logical_w = (int)o->w, .logical_h = (int)o->h, .w = w, .h = h,
        .format = WL_SHM_FORMAT_XRGB8888, .flags = pair ? WL_SHM_FRAME_THROTTLE : 0, .label = label,
    };
    struct wl_shm_frame frame;
    int r = wl_shm_frame_begin(&frame, &spec, &o->pace);
    if (r < 0) say("%s: no %dx%d overlay buffer: %s", label, w, h, strerror(errno));
    if (r) return -1;
    *f = (struct wl_layer_frame){ .slot = frame.slot, .buffer = frame.buffer, .px = frame.px,
        .size = frame.size, .w = frame.w, .h = frame.h, .frame = frame };
    return 0;
}

void wl_layer_frame_end(struct wl_layer_output *o, struct wl_layer_frame *f)
{
    if (!o->configured || o->surf != f->frame.surface || (int)o->w != f->frame.logical_w ||
        (int)o->h != f->frame.logical_h) {
        wl_shm_frame_abort(&f->frame);
        return;
    }
    wl_shm_frame_end(&f->frame, NULL);
    o->dirty = 0;
}

void wl_layer_frame_cancel(struct wl_layer_output *o, struct wl_shm_buf *pair)
{
    if (o->frame_cb) wl_callback_destroy(o->frame_cb);
    o->frame_cb = NULL;
    wl_shm_buf_free_pair(pair);
}

static void overlay_clear(struct wl_overlay_globals *g, struct wl_cursor_state *cursor)
{
    if (cursor) {
        if (cursor->viewport) wp_viewport_destroy(cursor->viewport);
        if (cursor->surface) wl_surface_destroy(cursor->surface);
        if (cursor->theme) wl_cursor_theme_destroy(cursor->theme);
        *cursor = (struct wl_cursor_state){0};
    }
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
}

int wl_overlay_run(struct wl_overlay_globals *g, const struct wl_overlay_spec *s, void *arg)
{
    if (!g || !s || !s->name || g->display || g->outputs ||
        (g->windows && (!g->windows->ops || g->windows->ops->elem_size < sizeof(struct wl_overlay_window))) ||
        (s->output_size && s->output_size < sizeof(struct wl_layer_output))) { errno = EINVAL; return -1; }
    int local_finished = 0, *saved_finished = g->finished;
    if (!g->finished) g->finished = &local_finished;
    struct wl_layer_pointer *pointer = s->pointer;
    struct wl_cursor_state *cursor = pointer ? pointer->cursor : NULL;
    if (pointer) pointer->g = g;
    struct wl_seat_devices *devices = g->seat_devices;
    void *saved_pointer_data = devices ? devices->pointer_data : NULL;
    if (pointer && devices) devices->pointer_data = pointer;
    g->run_spec = s;
    g->available = 0;
    g->registry_error = 0;
    g->collecting_outputs = 1;
    int status = -1;
    if (wl_overlay_connect(g) < 0) {
        say("%s: cannot connect to the compositor: %s", s->name, strerror(errno));
        goto done;
    }
    g->collecting_outputs = 0;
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
    if ((s->capture_ms || s->capture) &&
        wl_overlay_capture(g, s->capture, s->flags & WL_OVERLAY_LIVE_CAPTURE, s->capture_ms / 1000.0) < 0) {
        say("%s: initial capture failed: %s", s->name, strerror(errno));
        goto done;
    }
    status = 0;
    if (*g->finished) goto done;
    if (s->ready) status = s->ready(g, arg);
    if (status || *g->finished || (s->flags & WL_OVERLAY_CAPTURE_ONLY)) goto done;
    struct wl_layer_output *focus = s->focus ? s->focus(g, arg) : g->outputs;
    int mapped = 0;
    for (struct wl_layer_output *o = g->outputs; o; o = o->next) {
        if (wl_layer_overlay_create(o, g, s->name, o == focus) == 0) mapped++;
        else say("%s: cannot open a layer surface: %s", s->name, strerror(errno));
    }
    if (!mapped) { status = -1; goto done; }
    if (s->flags & WL_OVERLAY_THEME) wl_overlay_watch_theme(g);
    while (!*g->finished) {
        if (wl_display_dispatch_pending(g->display) < 0) { status = -1; break; }
        if (*g->finished) break;
        double deadline = -1;
        struct pollfd extra = { .fd = -1 };
        int tick = s->tick ? s->tick(g, arg, &deadline, &extra) : 0;
        if (tick < 0) status = -1;
        if (tick || *g->finished) break;
        for (struct wl_layer_output *o = g->outputs; s->draw && o && !*g->finished; o = o->next) {
            if (o->dirty && o->configured && !o->frame_cb) s->draw(o, arg);
        }
        if (*g->finished) break;
        if (wl_overlay_pump(g, deadline, &extra) < 0) { status = -1; break; }
        if (s->events && extra.revents) s->events(&extra, arg);
    }
    if (status < 0) say("%s: overlay loop failed: %s", s->name, strerror(errno));
done:
    wl_seat_devices_clear(devices);
    if (s->cleanup) s->cleanup(g, arg);
    overlay_clear(g, cursor);
    if (g->display && !wl_display_get_error(g->display)) wl_display_flush(g->display);
    wl_overlay_disconnect(g);
    *g = (struct wl_overlay_globals){
        .theme_fd = -1, .seat_devices = g->seat_devices, .windows = g->windows,
        .global = g->global, .removed = g->removed, .configured = g->configured, .scaled = g->scaled,
        .finished = saved_finished,
    };
    if (devices) devices->pointer_data = saved_pointer_data;
    if (pointer) pointer->out = NULL;
    return status;
}

void wl_layer_pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, int32_t x, int32_t y)
{
    struct wl_layer_pointer *ptr = data;
    ptr->out = wl_layer_output_of(ptr->g->outputs, s);
    if (!ptr->out) return;
    ptr->x = wl_fixed_to_double(x);
    ptr->y = wl_fixed_to_double(y);
    if (ptr->entered) ptr->entered();
    wl_cursor_apply(ptr->cursor, ptr->g->shm, p, serial, ptr->out->scale120, ptr->cursor_names);
}

void wl_layer_pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    struct wl_layer_pointer *ptr = data;
    (void)p; (void)serial; (void)s;
    if (ptr->reset) ptr->reset();
    ptr->out = NULL;
}

#else
typedef int wl_layer_not_built;
#endif
