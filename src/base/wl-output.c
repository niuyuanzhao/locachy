/* Raw wl_output observations and the separate output-management inventory. */
#ifdef CONFIG_WAYLAND
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

#include "panel.h"
#include "wl-output.h"
#include "wl-client.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"

static int output_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                        union wl_argument *a)
{
    struct wl_output_watch *watch = wl_proxy_get_user_data(target);
    struct wl_output_snapshot *o = &watch->snapshot;
    (void)impl; (void)msg;
    switch (opcode) {
    case 0: o->x = a[0].i; o->y = a[1].i; o->transform = a[7].i; break; /* geometry */
    case 1: /* mode */
        if (!(a[0].u & WL_OUTPUT_MODE_CURRENT)) break;
        o->w = a[1].i; o->h = a[2].i; o->valid = o->w > 0 && o->h > 0;
        break;
    case 3: o->scale = a[0].i > 0 ? a[0].i : 1; break;
    case 4: snprintf(o->name, sizeof o->name, "%s", a[0].s); break;
    }
    return 0;
}

int wl_output_watch(struct wl_output_watch *watch, struct wl_registry *registry, uint32_t global, uint32_t version)
{
    if (!watch || !registry || !version || watch->snapshot.output) { errno = EINVAL; return -1; }
    struct wl_output *output = wl_registry_bind(registry, global, &wl_output_interface, version < 4 ? version : 4);
    if (!output) return -1;
    watch->snapshot = (struct wl_output_snapshot){ .global = global, .output = output, .scale = 1 };
    if (wl_proxy_add_dispatcher((struct wl_proxy *)output, output_event, NULL, watch) == 0) return 0;
    wl_output_unwatch(watch);
    errno = EIO;
    return -1;
}

void wl_output_unwatch(struct wl_output_watch *watch)
{
    if (!watch || !watch->snapshot.output) return;
    struct wl_output *output = watch->snapshot.output;
    *watch = (struct wl_output_watch){0};
    if (wl_output_get_version(output) >= WL_OUTPUT_RELEASE_SINCE_VERSION) wl_output_release(output);
    else wl_output_destroy(output);
}

int wl_scale_pixels(int logical, uint32_t scale120)
{
    return base_scale120(logical, scale120);
}

/* zwlr_output_mode_v1 events, in wire order. */
static int mode_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                      union wl_argument *a)
{
    struct wl_head_mode *mode = wl_proxy_get_user_data(target);
    (void)impl; (void)msg;
    switch (opcode) {
    case 0: /* size */
        if (mode->width != a[0].i || mode->height != a[1].i) mode->owner->changed = 1;
        mode->width = a[0].i;
        mode->height = a[1].i;
        break;
    case 1: /* refresh */
        if (mode->refresh != a[0].i) mode->owner->changed = 1;
        mode->refresh = a[0].i;
        break;
    case 2: mode->preferred = 1; break;
    case 3: { /* finished */
        struct zwlr_output_mode_v1 *m = target;
        struct wl_head *h = mode->head;
        mode->owner->changed = 1;
        for (struct wl_head_mode **p = h ? &h->modes : NULL; p && *p; p = &(*p)->next) {
            if (*p == mode) {
                *p = mode->next;
                if (h->current == mode) h->current = NULL;
                break;
            }
        }
        if (zwlr_output_mode_v1_get_version(m) >= ZWLR_OUTPUT_MODE_V1_RELEASE_SINCE_VERSION)
            zwlr_output_mode_v1_release(m);
        else zwlr_output_mode_v1_destroy(m);
        free(mode);
        break;
    }
    }
    return 0;
}

/* zwlr_output_head_v1 events, in wire order. Inventory ignores descriptions,
 * physical size, make/model/serial and adaptive sync. */
static int head_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                      union wl_argument *a)
{
    struct wl_head *h = wl_proxy_get_user_data(target);
    (void)impl; (void)msg;
    switch (opcode) {
    case 0:
        if (strcmp(h->name, a[0].s)) h->owner->changed = 1;
        snprintf(h->name, sizeof h->name, "%s", a[0].s);
        break;
    case 3: {
        struct zwlr_output_mode_v1 *m = (struct zwlr_output_mode_v1 *)a[0].o;
        struct wl_head_mode *mode = wl_node_listen(&h->modes, sizeof *mode, offsetof(struct wl_head_mode, next),
                                                  1, m, mode_event);
        if (mode) *mode = (struct wl_head_mode){ .mode = m, .owner = h->owner, .head = h, .next = mode->next };
        break;
    }
    case 4:
        if (h->enabled != a[0].i) h->owner->changed = 1;
        h->enabled = a[0].i;
        break;
    case 5:
        for (struct wl_head_mode *mode = h->modes; mode; mode = mode->next) {
            if (mode->mode == (struct zwlr_output_mode_v1 *)a[0].o) {
                if (h->current != mode) h->owner->changed = 1;
                h->current = mode;
            }
        }
        break;
    case 6:
        if (h->x != a[0].i || h->y != a[1].i) h->owner->changed = 1;
        h->x = a[0].i;
        h->y = a[1].i;
        break;
    case 7:
        if (h->transform != a[0].i) h->owner->changed = 1;
        h->transform = a[0].i;
        break;
    case 8: {
        double value = wl_fixed_to_double(a[0].f);
        if (h->scale != value) h->owner->changed = 1;
        h->scale = value;
        break;
    }
    case 9: { /* finished */
        struct zwlr_output_head_v1 *hd = target;
        for (struct wl_head **p = &h->owner->first; *p; p = &(*p)->next) {
            if (*p == h) {
                *p = h->next;
                break;
            }
        }
        for (struct wl_head_mode *mode = h->modes; mode; mode = mode->next) {
            mode->head = NULL; /* freed on its own finished event */
        }
        if (zwlr_output_head_v1_get_version(hd) >= ZWLR_OUTPUT_HEAD_V1_RELEASE_SINCE_VERSION)
            zwlr_output_head_v1_release(hd);
        else zwlr_output_head_v1_destroy(hd);
        h->owner->changed = 1;
        free(h);
        break;
    }
    }
    return 0;
}

static int heads_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                       union wl_argument *a)
{
    struct wl_heads *inventory = wl_proxy_get_user_data(target);
    (void)impl; (void)msg;
    if (opcode == 0) { /* head */
        struct zwlr_output_head_v1 *hd = (struct zwlr_output_head_v1 *)a[0].o;
        struct wl_head *h = wl_node_listen(&inventory->first, sizeof *h, offsetof(struct wl_head, next), 1, hd, head_event);
        if (h) {
            *h = (struct wl_head){ .head = hd, .owner = inventory, .scale = 1.0, .next = h->next };
            inventory->changed = 1;
        }
    } else if (opcode == 1) { /* done */
        inventory->serial = a[0].u;
        if (inventory->done) inventory->done(inventory);
        inventory->changed = 0;
    } else if (opcode == 2) { /* finished */
        zwlr_output_manager_v1_destroy(target);
        inventory->manager = NULL;
    }
    return 0;
}

int wl_heads_bind(struct wl_heads *inventory, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    int bound = inventory->manager != NULL;
    int match = wl_bind_once(r, name, iface, version, &zwlr_output_manager_v1_interface, 4,
                            &inventory->manager, NULL, NULL);
    if (match && !bound && inventory->manager &&
        wl_proxy_add_dispatcher((struct wl_proxy *)inventory->manager, heads_event, NULL, inventory) < 0) {
        zwlr_output_manager_v1_destroy(inventory->manager);
        inventory->manager = NULL;
    }
    return match;
}
#endif
