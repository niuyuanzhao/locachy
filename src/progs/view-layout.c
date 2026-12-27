/*
 * view-layout.c: see view-layout.h. Okular's numbers are from its
 * part/pageview.cpp (slotRelayoutPages, updateItemSize, updateZoom).
 */
#include <stdlib.h>
#include <math.h>
#include <errno.h>

#include "view-layout.h"

const double vl_zoom_values[16] = { 0.12, 0.25, 0.33, 0.50, 0.66, 0.75, 1.00, 1.25,
                                    1.50, 2.00, 4.00, 8.00, 16.00, 25.00, 50.00, 100.00 };

void vl_rotated(int rotate, float pw, float ph, float *w, float *h)
{
    int turned = rotate == 90 || rotate == 270;
    *w = turned ? ph : pw;
    *h = turned ? pw : ph;
}

struct vl_crop vl_crop_box(struct vl_crop b, int rotate, int margins)
{
    if (!isfinite(b.x0) || !isfinite(b.x1) || !isfinite(b.y0) || !isfinite(b.y1) ||
        b.x1 <= b.x0 || b.y1 <= b.y0) return (struct vl_crop){ 0, 0, 1, 1 };
    for (int r = 0; r < rotate; r += 90) {
        struct vl_crop a = b;
        b = (struct vl_crop){ 1 - a.y1, a.x0, 1 - a.y0, a.x1 };
    }
    double e = margins ? .04 * ((b.x1 - b.x0) + (b.y1 - b.y0)) / 2 : 0;
    double lo[] = { b.x0, b.y0 }, hi[] = { b.x1, b.y1 }, min = margins ? .5 : .2;
    for (int k = 0; k < 2; k++) {
        lo[k] = fmax(0, lo[k] - e); hi[k] = fmin(1, hi[k] + e);
        if (hi[k] - lo[k] < min) {
            lo[k] = fmax(0, fmin(1 - min, (lo[k] + hi[k] - min) / 2));
            hi[k] = lo[k] + min;
        }
    }
    return (struct vl_crop){lo[0], lo[1], hi[0], hi[1]};
}

struct vl_grid vl_grid(struct vl_params p, int n)
{
    int centered = p.facing == VL_FIRST_CENTERED && n >= 3;
    int cols = p.facing == VL_OVERVIEW ? (p.overview_cols > 0 ? p.overview_cols : 3) :
        (p.facing == VL_FACING && n > 1) || centered ? 2 : 1;
    if (cols > 8) cols = 8;
    if (n > 0 && n < cols) cols = n;
    int offset = centered ? cols - 1 : 0;
    return (struct vl_grid){ cols, offset, (n + offset + cols - 1) / cols };
}

int vl_page_row(struct vl_grid g, int page) { return (page + g.offset) / g.cols; }
int vl_row_page(struct vl_grid g, int row, int pages)
{
    int page = row * g.cols - g.offset;
    return page < 0 ? 0 : page >= pages ? pages - 1 : page;
}

struct vl_fit vl_fit(const struct vl_params *p, int cols, float w, float h)
{
    int aw = p->view_w / cols - p->col_margin, ah = p->view_h - p->row_margin;
    aw = aw < 1 ? 1 : aw;
    ah = ah < 1 ? 1 : ah;
    double zw = aw / (double)w, zh = ah / (double)h, rel = ((double)ah / aw) / ((double)h / w);
    double page = fmin(zw, zh);
    return (struct vl_fit){ aw, zw, page, p->paged && rel > 1.25 ? zh : rel < 1 / 1.25 ? zw : page };
}

int vl_layout_crop(const struct vl_params *p, int n, const float *pw, const float *ph,
                   const struct vl_crop *crop, struct vl_item *items, int *full_w, int *full_h)
{
    *full_w = *full_h = 0;
    struct vl_grid g = vl_grid(*p, n);
    int cols = g.cols;
    int *rh = calloc((size_t)(g.rows > 0 ? g.rows : 1), sizeof *rh);
    int colw[8];
    if (!rh) return -1;
    for (int c = 0; c < cols; c++) colw[c] = p->view_w / cols;
    for (int i = 0; i < n; i++) {
        float w, h;
        vl_rotated(p->rotate, pw[i] > 0 ? pw[i] : 1, ph[i] > 0 ? ph[i] : 1, &w, &h);
        float fullw = w, fullh = h;
        struct vl_crop b = crop ? crop[i] : (struct vl_crop){ 0, 0, 1, 1 };
        w *= b.x1 - b.x0; h *= b.y1 - b.y0;
        struct vl_fit fit = vl_fit(p, cols, w, h);
        double z = p->mode == VL_FIT_WIDTH ? fit.width : p->mode == VL_FIT_PAGE ? fit.page :
                   p->mode == VL_FIT_AUTO ? fit.automatic : p->zoom;
        double edge = VL_RASTER_EDGE / fmax(fullw, fullh);
        if (!(b.x0 >= 0 && b.y0 >= 0 && b.x1 <= 1 && b.y1 <= 1 && w > 0 && h > 0 && edge > 0)) goto too_large;
        double requested = fmax(z, 1e-4);
        z = fmin(requested, edge);
        float zf = (float)z;
        if (fullw * zf > VL_RASTER_EDGE || fullh * zf > VL_RASTER_EDGE) z = zf = nextafterf(zf, 0);
        items[i].zoom = z;
        items[i].ox = (int)lround(b.x0 * fullw * zf);
        items[i].oy = (int)lround(b.y0 * fullh * zf);
        items[i].w = p->mode == VL_FIT_WIDTH && z == fit.width ? fit.w : (int)(w * zf + .5f);
        items[i].h = (int)(h * zf + .5f);
        if (items[i].w < 1) items[i].w = 1;
        if (items[i].h < 1) items[i].h = 1;
        int rendered_w = (int)(fullw * zf + .5f), rendered_h = (int)(fullh * zf + .5f);
        if (items[i].ox + items[i].w > rendered_w) items[i].ox = rendered_w - items[i].w;
        if (items[i].oy + items[i].h > rendered_h) items[i].oy = rendered_h - items[i].h;
        if (items[i].ox < 0) items[i].ox = 0;
        if (items[i].oy < 0) items[i].oy = 0;
        int c = (i + g.offset) % cols, r = vl_page_row(g, i);
        if (items[i].w + p->col_margin > colw[c]) colw[c] = items[i].w + p->col_margin;
        if (items[i].h + p->row_margin > rh[r]) rh[r] = items[i].h + p->row_margin;
    }
    int64_t width = 0, height = 0;
    for (int c = 0; c < cols; c++) width += colw[c];
    int current = p->current < 0 ? 0 : p->current >= n ? n - 1 : p->current;
    int selected_row = n ? vl_page_row(g, current) : 0;
    if (p->paged) height = rh[selected_row];
    else for (int r = 0; r < g.rows; r++) height += rh[r];
    if (width > VL_COORD_LIMIT || height > VL_COORD_LIMIT) goto too_large;
    *full_w = (int)width; *full_h = (int)height;
    int y0 = *full_h < p->view_h ? (p->view_h - *full_h) / 2 : 0, y = y0;
    for (int i = 0; i < n; i++) {
        int c = (i + g.offset) % cols, r = vl_page_row(g, i);
        items[i].hidden = p->paged && r != selected_row;
        int x = 0;
        for (int k = 0; k < c; k++) x += colw[k];
        /* Right to left (Okular's slotRelayoutPages): the facing pages swap
         * sides, the other columns are mirrored. */
        if (g.offset && (i == 0 || (i == n - 1 && n % 2 == 0)))
            items[i].x = (*full_w - items[i].w) / 2;
        else if (cols == 2 && p->facing != VL_OVERVIEW)
            items[i].x = (c == 0) != (p->rtl != 0) ? *full_w / 2 - items[i].w - 1 : *full_w / 2 + 1;
        else if (p->rtl) items[i].x = *full_w - x - colw[c] + (colw[c] - items[i].w) / 2;
        else items[i].x = x + (colw[c] - items[i].w) / 2;
        items[i].y = (p->paged ? y0 : y) + (rh[r] - items[i].h) / 2;
        if (!p->paged && c == cols - 1) y += rh[r];
    }
    free(rh);
    return 0;
too_large:
    free(rh);
    errno = EOVERFLOW;
    return -1;
}

void vl_point_to_item(int rotate, float pw, float ph, double z, double px, double py, double *x, double *y)
{
    *x = (rotate == 90 ? ph - py : rotate == 180 ? pw - px : rotate == 270 ? py : px) * z;
    *y = (rotate == 90 ? px : rotate == 180 ? ph - py : rotate == 270 ? pw - px : py) * z;
}

void vl_item_to_point(int rotate, float pw, float ph, double z, double x, double y, double *px, double *py)
{
    int turned = rotate == 90 || rotate == 270;
    vl_point_to_item(turned ? 360 - rotate : rotate, turned ? ph : pw, turned ? pw : ph,
                     1, x / z, y / z, px, py);
}

int vl_item_at(int n, const struct vl_item *items, int x, int y, int nearest)
{
    int best = -1;
    long long best_d = 0;
    for (int i = 0; i < n; i++) {
        if (items[i].hidden) continue;
        int ix = items[i].x, iy = items[i].y, iw = items[i].w, ih = items[i].h;
        long long dx = x < ix ? (long long)ix - x : x >= ix + iw ? (long long)x - (ix + iw - 1) : 0;
        long long dy = y < iy ? (long long)iy - y : y >= iy + ih ? (long long)y - (iy + ih - 1) : 0;
        if (dx == 0 && dy == 0) return i;
        long long d = dy * 1000000 + dx; /* the row first */
        if (nearest && (best < 0 || d < best_d)) {
            best = i;
            best_d = d;
        }
    }
    return best;
}

int vl_screen_to_page(const struct vl_params *p, int n, const struct vl_item *items, const float *pw,
                      const float *ph, int ax, int ay, int sx, int sy, int X, int Y, int page,
                      double *px, double *py)
{
    int cx = X - ax + sx, cy = Y - ay + sy;
    if (page < 0) page = vl_item_at(n, items, cx, cy, page == PAGE_NEAREST);
    if (page < 0 || page >= n) return -1;
    const struct vl_item *it = &items[page];
    double lx = fmin(fmax((double)(cx - it->x), 0.0), (double)it->w);
    double ly = fmin(fmax((double)(cy - it->y), 0.0), (double)it->h);
    vl_item_to_point(p->rotate, pw[page], ph[page], it->zoom, lx + it->ox, ly + it->oy, px, py);
    return page;
}

void vl_page_to_screen(const struct vl_params *p, const struct vl_item *it, float pw, float ph, int ax, int ay,
                       int sx, int sy, double px, double py, double *X, double *Y)
{
    double x, y;
    vl_point_to_item(p->rotate, pw, ph, it->zoom, px, py, &x, &y);
    *X = ax - sx + it->x + x - it->ox;
    *Y = ay - sy + it->y + y - it->oy;
}

int vl_visible(int n, const struct vl_item *items, int sx, int sy, int vw, int vh, int *out, int max)
{
    long long dist[256];
    int count = 0;
    if (max > 256) max = 256;
    for (int i = 0; i < n; i++) {
        const struct vl_item *it = &items[i];
        if (it->hidden || it->x >= sx + vw || it->x + it->w <= sx || it->y >= sy + vh || it->y + it->h <= sy) continue;
        long long dx = (long long)(it->x + it->w / 2) - (sx + vw / 2);
        long long dy = (long long)(it->y + it->h / 2) - (sy + vh / 2);
        long long d = dx * dx + dy * dy;
        int k = count < max ? count++ : max;
        if (k == max) {
            if (d >= dist[max - 1]) continue;
            k = max - 1;
        }
        while (k > 0 && dist[k - 1] > d) {
            dist[k] = dist[k - 1];
            out[k] = out[k - 1];
            k--;
        }
        dist[k] = d;
        out[k] = i;
    }
    return count;
}

int vl_priority(int n, const struct vl_item *items, int cols, int sx, int sy, int vw, int vh, int *out,
                int max, int *nvisible)
{
    int count = vl_visible(n, items, sx, sy, vw, vh, out, max);
    *nvisible = count;
    if (count == 0) return 0;
    int lo = out[0], hi = out[0];
    for (int i = 1; i < count; i++) {
        if (out[i] < lo) lo = out[i];
        if (out[i] > hi) hi = out[i];
    }
    if (cols < 1) cols = 1;
    int before = lo / cols * cols - cols, after = (hi / cols + 1) * cols;
    for (int pass = 0; pass < 2; pass++) {
        int from = pass == 0 ? before : after;
        for (int i = from; i < from + cols && count < max; i++) {
            if (i < 0 || i >= n) continue;
            int seen = 0;
            for (int k = 0; k < count; k++) seen |= out[k] == i;
            if (!seen) out[count++] = i;
        }
    }
    return count;
}

double vl_zoom_step(double cur, double fit_width, double fit_page, int in, int *mode)
{
    double next = in ? INFINITY : -INFINITY;
    for (int i = 0; i < 18; i++) {
        double z = i < 16 ? vl_zoom_values[i] : i == 16 ? fit_width : fit_page;
        if (in ? z > cur && z < next : z < cur && z > next) next = z;
    }
    if (!isfinite(next)) { *mode = -1; return cur; }
    if (next == fit_width) *mode = VL_FIT_WIDTH;
    else if (next == fit_page) *mode = VL_FIT_PAGE;
    else {
        *mode = VL_FIXED;
        next = next < VL_ZOOM_MIN ? VL_ZOOM_MIN : next > VL_ZOOM_MAX ? VL_ZOOM_MAX : next;
    }
    return next;
}

int vl_evict(const struct vl_lru *e, int n, uint64_t limit, uint64_t need, uint64_t keep, int *out)
{
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        if (e[i].used) total += e[i].bytes;
    }
    int count = 0;
    while (total + need > limit) {
        int best = -1;
        for (int i = 0; i < n; i++) {
            if (!e[i].used || e[i].used >= keep) continue;
            int taken = 0;
            for (int k = 0; k < count; k++) taken |= out[k] == i;
            if (!taken && (best < 0 || e[i].used < e[best].used)) best = i;
        }
        if (best < 0) return -1;
        out[count++] = best;
        total -= e[best].bytes;
    }
    return count;
}
