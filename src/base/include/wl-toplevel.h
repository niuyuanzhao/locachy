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
struct zwlr_foreign_toplevel_handle_v1;
struct zwlr_foreign_toplevel_manager_v1;

struct wl_listed;
struct wl_toplevel_list;

/* A wlr-foreign-toplevel window: the first member of each program's struct
 * window. The windows of a wl_toplevel_list are linked through next. */
#define WL_TOPLEVEL_OUTPUTS 4
struct wl_toplevel {
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    struct zwlr_foreign_toplevel_handle_v1 *parent; /* the window it is a dialog of */
    char title[256], app_id[128];
    char container[OPEN_NAME];                      /* whose app id it is; "" if none */
    int activated, minimized;
    struct wl_output *outputs[WL_TOPLEVEL_OUTPUTS]; /* the screens it is on, in the order it entered them */
    int noutputs;
    struct wl_listed *listed;                       /* its ext-foreign-toplevel-list twin */
    struct wl_toplevel *next;                       /* the list's next window */
    struct wl_toplevel_list *owner;                 /* the list it is in */
};

/* The program's window after t, NULL after the last. */
typedef struct wl_toplevel *(*wl_toplevel_next_fn)(struct wl_toplevel *t);

/* What a program adds to the shared wlr-foreign-toplevel listeners: its
 * window's size (struct wl_toplevel first), where a new window goes, and the
 * hooks it needs, each run after the shared handling (NULL: none). A closed
 * window is unlinked, its dialogs' parent cleared, on_closed run, and then
 * its handle destroyed and it freed; keep_closed: closed windows stay as
 * they are (a picture taken of them all once). on_finished replaces
 * destroying the manager (and clearing l->mgr) when it is finished. */
struct wl_toplevel_ops {
    size_t elem_size;
    int prepend;     /* 1: new windows first; 0: in the order they came */
    int keep_closed;
    void (*on_new)(struct wl_toplevel *t);
    void (*on_title)(struct wl_toplevel *t, int qemu); /* qemu: wl_toplevel_set_title's answer */
    void (*on_app_id)(struct wl_toplevel *t);
    void (*on_output_enter)(struct wl_toplevel *t, struct wl_output *o);
    void (*on_state)(struct wl_toplevel *t, int was_activated);
    void (*on_done)(struct wl_toplevel *t);
    void (*on_closed)(struct wl_toplevel *t);
    void (*on_finished)(struct wl_toplevel_list *l);
};

/* A program's windows: its manager, the first window, and its ops (set
 * before the manager is bound). */
struct wl_toplevel_list {
    struct zwlr_foreign_toplevel_manager_v1 *mgr;
    struct wl_toplevel *first;
    const struct wl_toplevel_ops *ops;
};

/* 1 when iface is zwlr_foreign_toplevel_manager_v1 (bound into l, at most
 * version 3, with the shared listeners, unless l has a manager), else 0. */
int wl_toplevel_list_bind(struct wl_toplevel_list *l, struct wl_registry *r, uint32_t name, const char *iface,
                          uint32_t version);
/* t->next: the wl_toplevel_next_fn of a wl_toplevel_list. */
struct wl_toplevel *wl_toplevel_next(struct wl_toplevel *t);

/* A zwlr_foreign_toplevel_handle_v1 state array: activated, minimized. */
void wl_toplevel_decode_state(struct wl_array *states, int *activated, int *minimized);

/* The title (NULL: none) and app id kept. set_title returns 1 when the
 * window's owner depends on its title (a VM's QEMU window, its -name). */
int wl_toplevel_set_title(struct wl_toplevel *t, const char *title);
void wl_toplevel_set_app_id(struct wl_toplevel *t, const char *app_id);

/* The window entered or left screen o. drop_output: screen o is gone,
 * taken out of each window from first on (the others' order kept). */
void wl_toplevel_output_enter(struct wl_toplevel *t, struct wl_output *o);
void wl_toplevel_output_leave(struct wl_toplevel *t, struct wl_output *o);
void wl_toplevel_drop_output(struct wl_toplevel *first, struct wl_output *o);

/* The container of t: the one its app id names (t->container), else its
 * parent window's (a dialog another program draws for it, as a portal's
 * file chooser), up to 8 deep; "" if none. */
const char *wl_toplevel_container(const struct wl_toplevel *t, struct wl_toplevel *first, wl_toplevel_next_fn next);

#endif
