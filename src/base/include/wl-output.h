#ifndef LOCACHY_WL_OUTPUT_H
#define LOCACHY_WL_OUTPUT_H

#include <stdint.h>

struct wl_registry;
struct wl_output;

struct wl_output_snapshot {
    uint32_t global;
    struct wl_output *output;
    char name[64];
    int x, y;               /* wl_output.geometry position */
    int w, h;               /* current mode, in untransformed physical pixels */
    int scale, transform;   /* integer scale and wl_output.transform */
    int valid;              /* a current mode was reported */
};

struct wl_output_ops {
    void (*update)(const struct wl_output_snapshot *snapshot, void *arg);
    void (*remove)(const struct wl_output_snapshot *snapshot, void *arg);
};

struct wl_output_watch {
    struct wl_output_snapshot snapshot;
    const struct wl_output_ops *ops;
    void *arg;
};

/* Observe one wl_output global. v2+ publishes at done; v1 publishes as
 * events arrive. Start with a zeroed watch. Call unwatch on registry
 * removal or teardown. Callbacks borrow the snapshot; remove sees valid=0.
 * Keep the watch and ops alive until unwatch. */
int wl_output_watch(struct wl_output_watch *watch, struct wl_registry *registry, uint32_t global,
                    uint32_t version, const struct wl_output_ops *ops, void *arg);
void wl_output_unwatch(struct wl_output_watch *watch);

/* Positive logical lengths rounded to the nearest pixel (ties up), with
 * scale in 120ths. Zero lengths stay zero; overflow saturates at INT_MAX. */
int wl_scale_pixels(int logical, uint32_t scale120);

struct zwlr_output_manager_v1;
struct zwlr_output_head_v1;
struct zwlr_output_mode_v1;
struct wl_head;
struct wl_heads;

struct wl_head_mode {
    struct zwlr_output_mode_v1 *mode;
    struct wl_heads *owner;
    struct wl_head *head; /* NULL once the head is gone */
    int width, height, refresh, preferred;
    struct wl_head_mode *next;
};

struct wl_head {
    struct zwlr_output_head_v1 *head;
    struct wl_heads *owner;
    char name[64];
    int enabled, x, y, transform;
    double scale;
    struct wl_head_mode *modes, *current;
    struct wl_head *next;
};

struct wl_heads {
    struct zwlr_output_manager_v1 *manager;
    struct wl_head *first;
    uint32_t serial;
    int changed; /* from the first change through the done callback */
    void (*done)(struct wl_heads *inventory);
};

/* Bind the output manager global; return whether iface matched. The
 * inventory stays alive until the display is disconnected. */
int wl_heads_bind(struct wl_heads *inventory, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version);
#endif
