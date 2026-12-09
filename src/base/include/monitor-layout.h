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
/* wl_output transform (0..3) names ("normal", "90", "180", "270"), inverse
 * lookup (-1 when unknown), and KDE Plasma rotation cycle order
 * (-1 Automatic, 0 normal, 3 90° clockwise, 2 upside down, 1 90° CCW). */
const char *monitor_transform_name(int transform);
int monitor_transform_from_name(const char *name);
int monitor_transform_step(int current, int dir);

/* Place r[0..n) (x, y set): connector names determine same-side order, not
 * discovery or Wayland order. A missing origin falls back to the first name;
 * extra origins go right. The index of the anchor (origin). */
size_t monitor_layout(struct monitor_rect *r, size_t n);

/* The logical size of a mode_w x mode_h output at scale turned by transform
 * (wl_output's, 0..3): the pixels over the scale, truncated, 90 and 270
 * swapping the sides. */
void monitor_logical_size(int mode_w, int mode_h, double scale, int transform, int *w, int *h);
/* A point on an output's unturned axes, normalized (0..1, as a touch screen
 * or pen on it reports it), to the axes of its picture turned by transform:
 * wlroots' apply_output_transform (types/wlr_cursor.c), for 0..3. */
void monitor_transform_point(int transform, double *x, double *y);
/* monitor_transform_point for whole pixels (their centres), transform 0..3.
 * invert 0: pixel (*x, *y) of a buffer w x h (an output's own axes) to its
 * place in the turned picture; invert 1: pixel (*x, *y) of a picture w x h to
 * the buffer pixel that shows it. */
void monitor_transform_pixel(int transform, int invert, int w, int h, int *x, int *y);

#endif
