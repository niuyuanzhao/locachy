/* Logical output geometry (monitor-layout.h): the same placement for
 * settings, the compositor controller and the direct screen. */
#include <stddef.h>
#include <string.h>

#include "monitor-layout.h"

int monitor_place_from_name(const char *name)
{
    /* In enum monitor_place order. */
    static const char *const names[] = { "right", "left", "above", "below", "origin" };
    for (int i = 0; name && i < (int)(sizeof names / sizeof names[0]); i++) {
        if (strcmp(name, names[i]) == 0) return i;
    }
    return -1;
}

static const char *const transform_names[] = { "normal", "90", "180", "270" };

const char *monitor_transform_name(int transform)
{
    return transform >= 0 && transform < 4 ? transform_names[transform] : NULL;
}

int monitor_transform_from_name(const char *name)
{
    for (int t = 0; name && t < 4; t++) {
        if (strcmp(name, transform_names[t]) == 0) return t;
    }
    return -1;
}

int monitor_transform_step(int current, int dir)
{
    static const int order[] = { -1, 0, 3, 2, 1 };
    const int n = (int)(sizeof order / sizeof order[0]);
    int at = 0;
    for (int i = 0; i < n; i++) {
        if (order[i] == current) { at = i; break; }
    }
    return order[(at + (dir < 0 ? n - 1 : 1)) % n];
}

static int monitor_before(const struct monitor_rect *r, size_t a, size_t b)
{
    int cmp = strcmp(r[a].name, r[b].name);
    return cmp < 0 || (cmp == 0 && a < b);
}

size_t monitor_layout(struct monitor_rect *r, size_t n)
{
    if (!n) return n;
    size_t anchor = 0;
    for (size_t i = 1; i < n; i++) {
        if ((r[i].place == MONITOR_ORIGIN && r[anchor].place != MONITOR_ORIGIN) ||
            ((r[i].place == MONITOR_ORIGIN) == (r[anchor].place == MONITOR_ORIGIN) &&
             monitor_before(r, i, anchor))) anchor = i;
    }
    int min_x = 0, min_y = 0, explicit = 0;
    for (size_t i = 0; i < n; i++) explicit |= r[i].has_position;
    for (size_t i = 0; i < n; i++) {
        if (r[i].has_position) {
            if (r[i].x < min_x) min_x = r[i].x;
            if (r[i].y < min_y) min_y = r[i].y;
            continue;
        }
        r[i].x = r[i].y = 0;
        if (i == anchor) continue;
        int side = r[i].place;
        if (side < MONITOR_RIGHT || side > MONITOR_BELOW) side = MONITOR_RIGHT;
        if (side == MONITOR_LEFT) r[i].x = -r[i].width;
        else if (side == MONITOR_ABOVE) r[i].y = -r[i].height;
        else if (side == MONITOR_BELOW) r[i].y = r[anchor].height;
        else r[i].x = r[anchor].width;
        if (r[anchor].has_position) { r[i].x += r[anchor].x; r[i].y += r[anchor].y; }
        for (size_t j = 0; j < n; j++) {
            if (j == anchor || r[j].has_position || !monitor_before(r, j, i)) continue;
            int other = r[j].place;
            if (other < MONITOR_RIGHT || other > MONITOR_BELOW) other = MONITOR_RIGHT;
            if (other != side) continue;
            if (side == MONITOR_LEFT) r[i].x -= r[j].width;
            else if (side == MONITOR_ABOVE) r[i].y -= r[j].height;
            else if (side == MONITOR_BELOW) r[i].y += r[j].height;
            else r[i].x += r[j].width;
        }
        if (r[i].x < min_x) min_x = r[i].x;
        if (r[i].y < min_y) min_y = r[i].y;
    }
    if (!explicit) for (size_t i = 0; i < n; i++) {
        r[i].x -= min_x;
        r[i].y -= min_y;
    }
    return anchor;
}

void monitor_logical_size(int mode_w, int mode_h, double scale, int transform, int *w, int *h)
{
    if (!(scale > 0)) scale = 1;
    int turned = transform & 1;
    *w = (int)((turned ? mode_h : mode_w) / scale);
    *h = (int)((turned ? mode_w : mode_h) / scale);
}

void monitor_transform_point(int transform, double *x, double *y)
{
    double dx = *x, dy = *y;
    switch (transform & 3) {
    case 1: dx = 1.0 - *y; dy = *x; break;       /* WL_OUTPUT_TRANSFORM_90 */
    case 2: dx = 1.0 - *x; dy = 1.0 - *y; break; /* 180 */
    case 3: dx = *y; dy = 1.0 - *x; break;       /* 270 */
    default: break;
    }
    *x = dx;
    *y = dy;
}

void monitor_transform_pixel(int transform, int invert, int w, int h, int *x, int *y)
{
    int t = invert ? (4 - transform) & 3 : transform & 3, px = *x, py = *y;
    switch (t) {
    case 1: *x = h - 1 - py; *y = px; break;          /* 90 */
    case 2: *x = w - 1 - px; *y = h - 1 - py; break;  /* 180 */
    case 3: *x = py; *y = w - 1 - px; break;          /* 270 */
    default: break;
    }
}
