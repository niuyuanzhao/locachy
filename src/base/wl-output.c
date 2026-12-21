/* Raw wl_output observations and the separate output-management inventory. */
#ifdef CONFIG_WAYLAND
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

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
    case 0: /* geometry */
        o->x = a[0].i; o->y = a[1].i; o->transform = a[7].i;
        break;
    case 1: /* mode */
        if (!(a[0].u & WL_OUTPUT_MODE_CURRENT)) return 0;
        o->w = a[1].i; o->h = a[2].i; o->valid = o->w > 0 && o->h > 0;
        break;
    case 2: /* done */
        break;
    case 3: o->scale = a[0].i > 0 ? a[0].i : 1; return 0;
    case 4: snprintf(o->name, sizeof o->name, "%s", a[0].s); return 0;
    default: return 0;
    }
    if ((opcode == 2 || wl_output_get_version(target) < WL_OUTPUT_DONE_SINCE_VERSION) &&
        watch->ops && watch->ops->update) watch->ops->update(o, watch->arg);
    return 0;
}

int wl_output_watch(struct wl_output_watch *watch, struct wl_registry *registry, uint32_t global,
                    uint32_t version, const struct wl_output_ops *ops, void *arg)
{
    if (!watch || !registry || !version || watch->snapshot.output) { errno = EINVAL; return -1; }
    struct wl_output *output = wl_registry_bind(registry, global, &wl_output_interface, version < 4 ? version : 4);
    if (!output) return -1;
    *watch = (struct wl_output_watch){
        .snapshot = { .global = global, .output = output, .scale = 1 }, .ops = ops, .arg = arg,
    };
    if (wl_proxy_add_dispatcher((struct wl_proxy *)output, output_event, NULL, watch) == 0) return 0;
    watch->ops = NULL;
    wl_output_unwatch(watch);
    errno = EIO;
    return -1;
}

void wl_output_unwatch(struct wl_output_watch *watch)
{
    if (!watch || !watch->snapshot.output) return;
    struct wl_output_watch old = *watch;
    old.snapshot.valid = 0;
    *watch = (struct wl_output_watch){0};
    if (old.ops && old.ops->remove) old.ops->remove(&old.snapshot, old.arg);
    if (wl_output_get_version(old.snapshot.output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
        wl_output_release(old.snapshot.output);
    else wl_output_destroy(old.snapshot.output);
}

int wl_scale_pixels(int logical, uint32_t scale120)
{
    if (logical <= 0) return 0;
    uint64_t pixels = ((uint64_t)logical * scale120 + 60) / 120;
    return pixels > INT_MAX ? INT_MAX : (int)pixels;
}

static void mode_size(void *data, struct zwlr_output_mode_v1 *m, int32_t width, int32_t height)
{
    struct wl_head_mode *mode = data;
    (void)m;
    if (mode->width != width || mode->height != height) mode->owner->changed = 1;
    mode->width = width;
    mode->height = height;
}

static void mode_refresh(void *data, struct zwlr_output_mode_v1 *m, int32_t refresh)
{
    struct wl_head_mode *mode = data;
    (void)m;
    if (mode->refresh != refresh) mode->owner->changed = 1;
    mode->refresh = refresh;
}

static void mode_preferred(void *data, struct zwlr_output_mode_v1 *m)
{
    struct wl_head_mode *mode = data;
    (void)m;
    mode->preferred = 1;
}

static void mode_finished(void *data, struct zwlr_output_mode_v1 *m)
{
    struct wl_head_mode *mode = data;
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
}

static const struct zwlr_output_mode_v1_listener mode_listener = {
    .size = mode_size,
    .refresh = mode_refresh,
    .preferred = mode_preferred,
    .finished = mode_finished,
};

static void head_finished(void *data, struct zwlr_output_head_v1 *hd)
{
    struct wl_head *h = data;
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
                                                  1, m, &mode_listener, NULL);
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
    case 9:
        head_finished(h, target);
        break;
    }
    return 0;
}

static void new_head(void *data, struct zwlr_output_manager_v1 *m, struct zwlr_output_head_v1 *hd)
{
    struct wl_heads *inventory = data;
    (void)m;
    struct wl_head *h = wl_node_listen(&inventory->first, sizeof *h, offsetof(struct wl_head, next), 1, hd, NULL, head_event);
    if (h) {
        *h = (struct wl_head){ .head = hd, .owner = inventory, .scale = 1.0, .next = h->next };
        inventory->changed = 1;
    }
}

static void heads_done(void *data, struct zwlr_output_manager_v1 *m, uint32_t serial)
{
    struct wl_heads *inventory = data;
    (void)m;
    inventory->serial = serial;
    if (inventory->done) inventory->done(inventory);
    inventory->changed = 0;
}

static void heads_finished(void *data, struct zwlr_output_manager_v1 *m)
{
    struct wl_heads *inventory = data;
    zwlr_output_manager_v1_destroy(m);
    inventory->manager = NULL;
}

int wl_heads_bind(struct wl_heads *inventory, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    static const struct zwlr_output_manager_v1_listener listener = { new_head, heads_done, heads_finished };
    return wl_bind_once(r, name, iface, version, &zwlr_output_manager_v1_interface, 4,
                        &inventory->manager, &listener, inventory);
}
#else
typedef int wl_output_not_built;
#endif
