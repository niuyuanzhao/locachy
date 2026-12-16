/*
 * Windows of the shared display's own clients (wl-toplevel.h): the shared
 * wlr-foreign-toplevel manager and handle listeners, and the window's state,
 * title, screens and container.
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#ifdef CONFIG_WAYLAND
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "session.h"
#include "wl-toplevel.h"
#include "wl-client.h"

static void wl_toplevel_decode_state(struct wl_array *states, int *activated, int *minimized)
{
    uint32_t *s;
    *activated = *minimized = 0;
    wl_array_for_each(s, states) {
        if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) *activated = 1;
        else if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) *minimized = 1;
    }
}

static void wl_toplevel_resolve_owner(struct wl_toplevel *t)
{
#ifdef CONFIG_GIO
    if (t->owner->ops->resolve_owner) {
        const struct base_window_ref ref = { .app_id = t->app_id, .title = t->title };
        base_window_owner(&ref, t->container, sizeof t->container);
    }
#else
    (void)t;
#endif
}

static void wl_toplevel_output_enter(struct wl_toplevel *t, struct wl_output *o)
{
    for (int i = 0; i < t->noutputs; i++) {
        if (t->outputs[i] == o) return;
    }
    if (t->noutputs < WL_TOPLEVEL_OUTPUTS) t->outputs[t->noutputs++] = o;
}

static void wl_toplevel_output_leave(struct wl_toplevel *t, struct wl_output *o)
{
    for (int i = 0; i < t->noutputs; i++) {
        if (t->outputs[i] == o) {
            t->outputs[i] = t->outputs[--t->noutputs];
            break;
        }
    }
}

void wl_toplevel_drop_output(struct wl_toplevel *first, struct wl_output *o)
{
    for (struct wl_toplevel *t = first; t; t = t->next) {
        for (int i = t->noutputs - 1; i >= 0; i--) {
            if (t->outputs[i] != o) continue;
            memmove(t->outputs + i, t->outputs + i + 1, (size_t)(t->noutputs - i - 1) * sizeof *t->outputs);
            t->noutputs--;
        }
    }
}

struct wl_toplevel *wl_toplevel_next(struct wl_toplevel *t)
{
    return t->next;
}

void wl_toplevel_activate(struct wl_toplevel *t, struct wl_seat *seat)
{
    if (t->minimized) zwlr_foreign_toplevel_handle_v1_unset_minimized(t->handle);
    zwlr_foreign_toplevel_handle_v1_activate(t->handle, seat);
}

const char *wl_toplevel_container(const struct wl_toplevel *t, struct wl_toplevel *first, wl_toplevel_next_fn next)
{
    for (int depth = 0; t && depth < 8; depth++) {
        if (t->container[0]) return t->container;
        const struct wl_toplevel *parent = NULL;
        for (struct wl_toplevel *o = first; o && t->parent && !parent; o = next(o)) {
            parent = o->handle == t->parent ? o : NULL;
        }
        t = parent;
    }
    return "";
}

/* The shared handle listener: the window's state kept, then its program's hook. */
#define HOOK(t, name, ...) do { if ((t)->owner->ops->name) (t)->owner->ops->name(__VA_ARGS__); } while (0)

static void handle_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *title)
{
    struct wl_toplevel *t = data;
    (void)h;
    snprintf(t->title, sizeof t->title, "%s", title ? title : "");
    int qemu = open_window_qemu(t->app_id);
    if (qemu) wl_toplevel_resolve_owner(t);
    HOOK(t, on_title, t, qemu);
}

static void handle_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *id)
{
    struct wl_toplevel *t = data;
    (void)h;
    snprintf(t->app_id, sizeof t->app_id, "%s", id ? id : "");
    wl_toplevel_resolve_owner(t);
    HOOK(t, on_app_id, t);
}

static void handle_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o)
{
    struct wl_toplevel *t = data;
    (void)h;
    wl_toplevel_output_enter(t, o);
    HOOK(t, on_output_enter, t, o);
}

static void handle_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o)
{
    (void)h;
    wl_toplevel_output_leave(data, o);
}

static void handle_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *states)
{
    struct wl_toplevel *t = data;
    int was = t->activated;
    (void)h;
    wl_toplevel_decode_state(states, &t->activated, &t->minimized);
    HOOK(t, on_state, t, was);
}

static void handle_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    struct wl_toplevel *t = data;
    (void)h;
    HOOK(t, on_done, t);
}

static void handle_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    struct wl_toplevel *t = data;
    struct wl_toplevel_list *l = t->owner;
    if (l->ops->keep_closed) return;
    for (struct wl_toplevel **p = &l->first; *p; p = &(*p)->next) {
        if (*p == t) {
            *p = t->next;
            break;
        }
    }
    for (struct wl_toplevel *o = l->first; o; o = o->next) {
        if (o->parent == h) o->parent = NULL; /* its handle is gone with it */
    }
    HOOK(t, on_closed, t);
    zwlr_foreign_toplevel_handle_v1_destroy(h);
    free(t);
}

static void handle_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                          struct zwlr_foreign_toplevel_handle_v1 *parent)
{
    struct wl_toplevel *t = data;
    (void)h;
    t->parent = parent;
}

static const struct zwlr_foreign_toplevel_handle_v1_listener handle_listener = {
    .title = handle_title,
    .app_id = handle_app_id,
    .output_enter = handle_output_enter,
    .output_leave = handle_output_leave,
    .state = handle_state,
    .done = handle_done,
    .closed = handle_closed,
    .parent = handle_parent,
};

static void new_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *m,
                         struct zwlr_foreign_toplevel_handle_v1 *h)
{
    struct wl_toplevel_list *l = data;
    (void)m;
    struct wl_toplevel *t = wl_node_listen(&l->first, l->ops->elem_size, offsetof(struct wl_toplevel, next),
                                          l->ops->prepend, h, &handle_listener);
    if (!t) {
        zwlr_foreign_toplevel_handle_v1_destroy(h);
        return;
    }
    t->handle = h;
    t->owner = l;
    HOOK(t, on_new, t);
}

static void manager_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *m)
{
    struct wl_toplevel_list *l = data;
    if (l->ops->on_finished) {
        l->ops->on_finished(l);
        return;
    }
    zwlr_foreign_toplevel_manager_v1_destroy(m);
    l->mgr = NULL;
}

static const struct zwlr_foreign_toplevel_manager_v1_listener manager_listener = {
    .toplevel = new_toplevel,
    .finished = manager_finished,
};

int wl_toplevel_list_bind(struct wl_toplevel_list *l, struct wl_registry *r, uint32_t name, const char *iface,
                          uint32_t version)
{
    return wl_bind_once(r, name, iface, version, &zwlr_foreign_toplevel_manager_v1_interface, 3,
                        &l->mgr, &manager_listener, l);
}
#else
typedef int wl_toplevel_not_built;
#endif
