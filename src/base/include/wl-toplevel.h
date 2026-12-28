/*
 * Windows as the shared display's own clients see them: wlr-foreign-toplevel
 * (locachy-bar, labwc-control, locachy-overview, locachy-shot). Built in
 * base/wl-toplevel.c (window builds, CONFIG_WAYLAND).
 */
#ifndef LOCACHY_WL_TOPLEVEL_H
#define LOCACHY_WL_TOPLEVEL_H

#include <stddef.h>
#include <stdint.h>

#include "base.h"

struct wl_array;
struct wl_output;
struct wl_registry;
struct wl_seat;
struct zwlr_foreign_toplevel_handle_v1;
struct zwlr_foreign_toplevel_manager_v1;
struct locachy_window_owner_v1;

struct wl_listed;
struct wl_toplevel_list;

/* A wlr-foreign-toplevel window: the first member of each program's struct
 * window. The windows of a wl_toplevel_list are linked through next. */
#define WL_TOPLEVEL_OUTPUTS 4
struct wl_toplevel {
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    char title[256], app_id[128];
    char owned_by[OPEN_NAME];                       /* the managed app the compositor named; "" if none */
    int activated, minimized;
    struct wl_output *outputs[WL_TOPLEVEL_OUTPUTS]; /* the screens it is on, in the order it entered them */
    int noutputs;
    struct wl_listed *listed;                       /* its ext-foreign-toplevel-list twin */
    struct wl_toplevel *next;                       /* the list's next window */
    struct wl_toplevel_list *owner;                 /* the list it is in */
};

/* What a program adds to the shared wlr-foreign-toplevel listeners: its
 * window's size (struct wl_toplevel first), where a new window goes, and the
 * hooks it needs, each run after the shared handling (NULL: none). A closed
 * window is unlinked, on_closed run, and then its handle destroyed and it
 * freed; keep_closed: closed windows stay as
 * they are (a picture taken of them all once). A finished manager is
 * destroyed and l->mgr cleared. */
struct wl_toplevel_ops {
    size_t elem_size;
    int prepend;     /* 1: new windows first; 0: in the order they came */
    int keep_closed;
    int resolve_owner; /* opt in to the private compositor owner interface */
    void (*on_new)(struct wl_toplevel *t);
    void (*on_output_enter)(struct wl_toplevel *t, struct wl_output *o);
    void (*on_state)(struct wl_toplevel *t, int was_activated);
    void (*on_done)(struct wl_toplevel *t);
    void (*on_closed)(struct wl_toplevel *t);
};

/* A program's windows: its manager, the first window, and its ops (set
 * before the manager is bound). */
struct wl_toplevel_list {
    struct zwlr_foreign_toplevel_manager_v1 *mgr;
    struct locachy_window_owner_v1 *ownership;
    struct wl_toplevel *first;
    const struct wl_toplevel_ops *ops;
};

/* Bind a foreign toplevel manager (at most v3) or its private ownership
 * companion if requested. Return 1 for either recognized interface. */
int wl_toplevel_list_bind(struct wl_toplevel_list *l, struct wl_registry *r, uint32_t name, const char *iface,
                          uint32_t version);
/* With a live handle and seat, restore a minimized window before activating it. */
void wl_toplevel_activate(struct wl_toplevel *t, struct wl_seat *seat);

/* Remove the screen from every window in the list. */
void wl_toplevel_drop_output(struct wl_toplevel *first, struct wl_output *o);

/* The container t belongs to; "" for a native program's window (base_native_window_name) and one of no app. */
const char *wl_toplevel_container(const struct wl_toplevel *t);

#endif
