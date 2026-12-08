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

static void output_done(void *data, struct wl_output *output)
{
    struct wl_output_watch *watch = data;
    (void)output;
    if (watch->ops && watch->ops->update) watch->ops->update(&watch->snapshot, watch->arg);
}

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t mm_w, int32_t mm_h, int32_t subpixel, const char *make,
                            const char *model, int32_t transform)
{
    struct wl_output_watch *watch = data;
    (void)mm_w; (void)mm_h; (void)subpixel; (void)make; (void)model;
    watch->snapshot.x = x;
    watch->snapshot.y = y;
    watch->snapshot.transform = transform;
    if (wl_output_get_version(output) < WL_OUTPUT_DONE_SINCE_VERSION) output_done(data, output);
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t w, int32_t h, int32_t refresh)
{
    struct wl_output_watch *watch = data;
    (void)refresh;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    watch->snapshot.w = w;
    watch->snapshot.h = h;
    watch->snapshot.valid = w > 0 && h > 0;
    if (wl_output_get_version(output) < WL_OUTPUT_DONE_SINCE_VERSION) output_done(data, output);
}

static void output_scale(void *data, struct wl_output *output, int32_t scale)
{
    struct wl_output_watch *watch = data;
    (void)output;
    watch->snapshot.scale = scale > 0 ? scale : 1;
}

static void output_name(void *data, struct wl_output *output, const char *name)
{
    struct wl_output_watch *watch = data;
    (void)output;
    snprintf(watch->snapshot.name, sizeof watch->snapshot.name, "%s", name);
}

static void output_description(void *data, struct wl_output *output, const char *description)
{
    (void)data; (void)output; (void)description;
}

int wl_output_watch(struct wl_output_watch *watch, struct wl_registry *registry, uint32_t global,
                    uint32_t version, const struct wl_output_ops *ops, void *arg)
{
    static const struct wl_output_listener listener = {
        output_geometry, output_mode, output_done, output_scale, output_name, output_description,
    };
    if (!watch || !registry || !version || watch->snapshot.output) { errno = EINVAL; return -1; }
    struct wl_output *output = wl_registry_bind(registry, global, &wl_output_interface, version < 4 ? version : 4);
    if (!output) return -1;
    *watch = (struct wl_output_watch){
        .snapshot = { .global = global, .output = output, .scale = 1 }, .ops = ops, .arg = arg,
    };
    if (wl_output_add_listener(output, &listener, watch) == 0) return 0;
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

static void head_name(void *data, struct zwlr_output_head_v1 *hd, const char *name)
{
    struct wl_head *h = data;
    (void)hd;
    if (strcmp(h->name, name)) h->owner->changed = 1;
    snprintf(h->name, sizeof h->name, "%s", name);
}

static void head_string(void *data, struct zwlr_output_head_v1 *hd, const char *s)
{
    (void)data; (void)hd; (void)s;
}

static void head_physical_size(void *data, struct zwlr_output_head_v1 *hd, int32_t w, int32_t h)
{
    (void)data; (void)hd; (void)w; (void)h;
}

static void head_mode(void *data, struct zwlr_output_head_v1 *hd, struct zwlr_output_mode_v1 *m)
{
    struct wl_head *h = data;
    (void)hd;
    struct wl_head_mode *mode = wl_node_listen(&h->modes, sizeof *mode, offsetof(struct wl_head_mode, next),
                                              1, m, &mode_listener);
    if (mode) *mode = (struct wl_head_mode){ .mode = m, .owner = h->owner, .head = h, .next = mode->next };
}

static void head_enabled(void *data, struct zwlr_output_head_v1 *hd, int32_t enabled)
{
    struct wl_head *h = data;
    (void)hd;
    if (h->enabled != enabled) h->owner->changed = 1;
    h->enabled = enabled;
}

static void head_current_mode(void *data, struct zwlr_output_head_v1 *hd,
                              struct zwlr_output_mode_v1 *m)
{
    struct wl_head *h = data;
    (void)hd;
    for (struct wl_head_mode *mode = h->modes; mode; mode = mode->next) {
        if (mode->mode == m) {
            if (h->current != mode) h->owner->changed = 1;
            h->current = mode;
        }
    }
}

static void head_position(void *data, struct zwlr_output_head_v1 *hd, int32_t x, int32_t y)
{
    struct wl_head *h = data;
    (void)hd;
    if (h->x != x || h->y != y) h->owner->changed = 1;
    h->x = x;
    h->y = y;
}

static void head_transform(void *data, struct zwlr_output_head_v1 *hd, int32_t transform)
{
    struct wl_head *h = data;
    (void)hd;
    if (h->transform != transform) h->owner->changed = 1;
    h->transform = transform;
}

static void head_scale(void *data, struct zwlr_output_head_v1 *hd, wl_fixed_t scale)
{
    struct wl_head *h = data;
    (void)hd;
    double value = wl_fixed_to_double(scale);
    if (h->scale != value) h->owner->changed = 1;
    h->scale = value;
}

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

static void head_adaptive_sync(void *data, struct zwlr_output_head_v1 *hd, uint32_t state)
{
    (void)data; (void)hd; (void)state;
}

static const struct zwlr_output_head_v1_listener head_listener = {
    .name = head_name,
    .description = head_string,
    .physical_size = head_physical_size,
    .mode = head_mode,
    .enabled = head_enabled,
    .current_mode = head_current_mode,
    .position = head_position,
    .transform = head_transform,
    .scale = head_scale,
    .finished = head_finished,
    .make = head_string,
    .model = head_string,
    .serial_number = head_string,
    .adaptive_sync = head_adaptive_sync,
};

static void new_head(void *data, struct zwlr_output_manager_v1 *m, struct zwlr_output_head_v1 *hd)
{
    struct wl_heads *inventory = data;
    (void)m;
    struct wl_head *h = wl_node_listen(&inventory->first, sizeof *h, offsetof(struct wl_head, next), 1, hd, &head_listener);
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
