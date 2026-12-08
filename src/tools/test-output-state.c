/* Read back compositor output state without requesting a configuration.
 * Reuse event decoders, not the controller's configuration callbacks. */
#define main controller_main
#include "../progs/labwc-control.c"
#undef main

static int got_state;

static void state_done(struct wl_heads *inv)
{
    (void)inv;
    got_state = 1;
}

static void state_global(void *data, struct wl_registry *registry, uint32_t name,
                         const char *interface, uint32_t version)
{
    (void)data;
    wl_heads_bind(&inventory, registry, name, interface, version);
}

int main(void)
{
    inventory.done = state_done;
    display = wl_display_connect(NULL);
    if (!display) return 1;
    struct wl_registry *registry = wl_display_get_registry(display);
    const struct wl_registry_listener listener = { state_global, global_remove };
    wl_registry_add_listener(registry, &listener, NULL);
    for (int i = 0; i < 3; i++) {
        if (wl_display_roundtrip(display) < 0) return 1;
    }
    if (!inventory.manager || !got_state) return 1;
    for (struct wl_head *h = inventory.first; h; h = h->next) {
        printf("%s %d %d %d %d %d %.6f %d\n", h->name, h->enabled, h->x, h->y,
               h->current ? h->current->width : 0, h->current ? h->current->height : 0,
               h->scale, h->transform);
    }
    wl_display_disconnect(display);
    return 0;
}
