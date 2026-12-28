/* Inspect a display without changing keyboard focus or owning a surface. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "wl-toplevel.h"
#include <wayland-client.h>

struct observed_window {
    struct wl_toplevel tl;
    int done;
};

static void first_done(struct wl_toplevel *t)
{
    struct observed_window *window = (struct observed_window *)t;
    if (!window->done++) {
        printf("owner %s %s\n", t->app_id, t->owned_by);
        fflush(stdout);
    }
}

static const struct wl_toplevel_ops owner_ops = {
    .elem_size = sizeof(struct observed_window), .resolve_owner = 1, .on_done = first_done,
};

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    struct wl_toplevel_list *windows = data;
    if (windows && windows->ops) wl_toplevel_list_bind(windows, registry, name, interface, version);
    else printf("%s %u\n", interface, version);
}

static void removed(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

int main(int argc, char **argv)
{
    struct wl_toplevel_list windows = { .ops = argc > 1 && !strcmp(argv[1], "--owners") ? &owner_ops : NULL };
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) {
        perror("wayland-check: connect");
        return 1;
    }
    const struct wl_registry_listener listener = { global, removed };
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &listener, &windows);
    int result = wl_display_roundtrip(display);
    if (result >= 0 && windows.ops) {
        result = wl_display_roundtrip(display);
        if (result >= 0 && windows.mgr && windows.ownership) {
            puts("ready");
            fflush(stdout);
            while (wl_display_dispatch(display) >= 0) { }
        } else {
            result = -1;
        }
    }
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return result < 0;
}
