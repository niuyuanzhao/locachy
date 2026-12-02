/* Logical output geometry shared by settings, the compositor controller and
 * the direct screen (monitor-layout.c). */
#ifndef LOCACHY_MONITOR_LAYOUT_H
#define LOCACHY_MONITOR_LAYOUT_H

#include <stddef.h>
#include <string.h>

enum monitor_place {
    MONITOR_RIGHT, MONITOR_LEFT, MONITOR_ABOVE, MONITOR_BELOW, MONITOR_ORIGIN
};

struct monitor_rect {
    const char *name;
    int width, height;
    int place;
    int x, y;
    int has_position;
};

/* The place a monitors.conf word names ("right", "left", "above", "below",
 * "origin"), or -1 for any other text. */
int monitor_place_from_name(const char *name);

/* Place r[0..n) (x, y set): connector names determine same-side order, not
 * discovery or Wayland order. A missing origin falls back to the first name;
 * extra origins go right. The index of the anchor (origin). */
size_t monitor_layout(struct monitor_rect *r, size_t n);

#endif
