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

void wl_toplevel_activate(struct wl_toplevel *t, struct wl_seat *seat)
{
    if (t->minimized) zwlr_foreign_toplevel_handle_v1_unset_minimized(t->handle);
    zwlr_foreign_toplevel_handle_v1_activate(t->handle, seat);
}

const char *wl_toplevel_container(const struct wl_toplevel *t, const struct wl_toplevel *first)
{
    for (int depth = 0; t && depth < 8; depth++) {
        if (t->container[0]) return t->container;
        if (!t->parent) break;
        const struct wl_toplevel *o = first;
        while (o && o->handle != t->parent) o = o->next;
        t = o;
    }
    return "";
}

static void handle_closed(struct wl_toplevel *t, struct zwlr_foreign_toplevel_handle_v1 *h)
{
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
    if (l->ops->on_closed) l->ops->on_closed(t);
    zwlr_foreign_toplevel_handle_v1_destroy(h);
    free(t);
}

/* zwlr_foreign_toplevel_handle_v1 events, in wire order: the window's state
 * kept, then its program's hook. */
static int handle_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                        union wl_argument *a)
{
    struct wl_toplevel *t = wl_proxy_get_user_data(target);
    const struct wl_toplevel_ops *ops = t->owner->ops;
    struct wl_output *o = opcode == 2 || opcode == 3 ? (struct wl_output *)a[0].o : NULL;
    (void)impl; (void)msg;
    switch (opcode) {
    case 0: { /* title */
        snprintf(t->title, sizeof t->title, "%s", a[0].s ? a[0].s : "");
        int qemu = open_window_qemu(t->app_id);
        if (qemu) wl_toplevel_resolve_owner(t);
        if (ops->on_title) ops->on_title(t, qemu);
        break;
    }
    case 1: /* app_id */
        snprintf(t->app_id, sizeof t->app_id, "%s", a[0].s ? a[0].s : "");
        wl_toplevel_resolve_owner(t);
        if (ops->on_app_id) ops->on_app_id(t);
        break;
    case 2: { /* output_enter */
        int seen = 0;
        for (int i = 0; i < t->noutputs && !seen; i++) seen = t->outputs[i] == o;
        if (!seen && t->noutputs < WL_TOPLEVEL_OUTPUTS) t->outputs[t->noutputs++] = o;
        if (ops->on_output_enter) ops->on_output_enter(t, o);
        break;
    }
    case 3: /* output_leave */
        for (int i = 0; i < t->noutputs; i++) {
            if (t->outputs[i] == o) { t->outputs[i] = t->outputs[--t->noutputs]; break; }
        }
        break;
    case 4: { /* state */
        int was = t->activated;
        uint32_t *s;
        t->activated = t->minimized = 0;
        wl_array_for_each(s, a[0].a) {
            if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) t->activated = 1;
            else if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) t->minimized = 1;
        }
        if (ops->on_state) ops->on_state(t, was);
        break;
    }
    case 5: if (ops->on_done) ops->on_done(t); break;
    case 6: handle_closed(t, target); break;
    case 7: t->parent = (struct zwlr_foreign_toplevel_handle_v1 *)a[0].o; break;
    }
    return 0;
}

static void new_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *m,
                         struct zwlr_foreign_toplevel_handle_v1 *h)
{
    struct wl_toplevel_list *l = data;
    (void)m;
    struct wl_toplevel *t = wl_node_listen(&l->first, l->ops->elem_size, offsetof(struct wl_toplevel, next),
                                          l->ops->prepend, h, handle_event);
    if (!t) {
        zwlr_foreign_toplevel_handle_v1_destroy(h);
        return;
    }
    t->handle = h;
    t->owner = l;
    if (l->ops->on_new) l->ops->on_new(t);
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
