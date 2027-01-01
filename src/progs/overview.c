/*
 * locachy-overview (/usr/local/bin): the shared display's window overview,
 * as KDE's Overview is (KWin's overview effect: Main.qml, WindowHeap.qml,
 * WindowHeapDelegate.qml, expolayout.cpp). locachy-bar starts it when the
 * pointer is pushed into the top left corner; labwc's Super+W runs it; run
 * again while it is up, it closes it (as Meta+W does). --show and --hide
 * (libinput-gestures, lisgd: KWin's swipes up and down) only show or close.
 *
 * On every screen, over everything: the screen's own picture blurred under
 * the theme's background at 0.7, a search field at the top, and that
 * screen's windows, minimized ones too, as live pictures (ext-image-copy-
 * capture of ext-foreign-toplevel-list's windows, a frame asked for as soon
 * as one comes), laid out as KWin's ExpoLayout does: one scale for all, so
 * they keep their sizes relative to each other, at most their size on the
 * screen, in centred rows. Over each one's bottom edge its container's name
 * (where KDE puts the application's icon), under that its title.
 *   pointer over a window: framed, with a close button at its top right;
 *     touched, every window shows it (until the pointer moves)
 *   click a window: it is activated (brought back if minimized), and the
 *     overview ends; middle click or its close button: the window is closed
 *   drag a window to another screen: the window moves, the overview stays;
 *     Esc cancels the drag. Touch also supports dragging down to close on
 *     the window's own screen (0.6 of the way to the bottom of the windows)
 *   click elsewhere, Esc (the search cleared first if there is one), or run
 *     again (Super+W, the top left corner pushed again: the overview leaves
 *     that pixel to locachy-bar, whose corner it is): the overview ends
 *   typing: the search, which leaves the windows whose title, application or
 *     container has it ("No matching windows" if none); Backspace
 *   arrows: the selection moves to the window that way; Home, End: the
 *     first, last; Enter (Space while not searching): the selected one, or
 *     the only one left, activated; the keys go to the screen last
 *     interacted with
 * Activating and closing go through wlr-foreign-toplevel-management, whose
 * windows are paired with ext-foreign-toplevel-list's by application and
 * title. Moving uses the host-only window owner companion on the same
 * connection. Not here: the virtual desktop bar and grid, KRunner results,
 * and the opening/closing animation (window positions are not exposed).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "locachy-window-owner-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "base.h"
#include "file-io.h"
#include "wl-capture.h"
#include "wl-client.h"
#include "wl-layer.h"
#include "wl-xkb.h"

#define VEIL       0xB3202326u /* Keep the tint over the blurred desktop capture unchanged. */
#define TEXT       theme_argb(THEME_FG, 0xFFFCFCFCu)
#define DIM_TEXT   theme_argb(THEME_DIM, 0xFFA0A8B0u)
#define HIGHLIGHT  theme_argb(THEME_ACCENT, 0xFF3DAEE9u)
#define LABEL_BG   theme_argb(THEME_PANEL, 0xFF202326u)
#define FIELD_BG   theme_argb(THEME_BG, 0xFF141618u)
#define CLOSE_BG   theme_argb(THEME_ERROR, 0xFFDA4453u)
#define BLUR_DOWN  8           /* the background blurred at 1/8 of the screen's size */
#define MAX_SCALE  1.0         /* ExpoLayout never enlarges a window */
#define MAX_SHOWN  64

struct output {
    struct wl_layer_output lo; /* first: wl-layer.c's view of it */
    struct wl_shm_buf bufs[2];
    struct wl_image veiled;     /* blurred background upscaled at drawn size */
    int field_x, field_y, field_w, field_h; /* search field, in buffer pixels */
    int heap_bottom;          /* the windows' area's bottom, in the screen's pixels */
    int lx, ly, located;      /* origin in the compositor's logical layout */
    int selected, hovered, hover_close;
    /* Cached filtered window list and layout geometry for this output. */
    struct window *shown[MAX_SHOWN];
    int nshown, layout_dirty;
    uint32_t layout_w, layout_h, layout_scale;
};

struct window {
    struct wl_overlay_window ow;
    struct wl_image scaled;     /* at its place's size */
    int x, y, w, h;             /* its place on its screen, in the screen's pixels */
};

static struct wl_overlay_globals g;
static struct wl_cursor_state cursor;

#define OUTPUTS ((struct output *)g.outputs)
static struct wl_toplevel_list windows;
static void pointer_reset(void);
static void pointer_hover(void);
static void pointer_motion(struct wl_layer_pointer *lp, uint32_t time);
static void pointer_button(struct wl_layer_pointer *lp, uint32_t serial, uint32_t time, uint32_t button, uint32_t state);
static const char *const cursor_names[] = { "left_ptr", "default", NULL };
static struct wl_layer_pointer ptr = { .g = &g, .cursor = &cursor, .cursor_names = cursor_names,
    .reset = pointer_reset, .entered = pointer_hover, .motion = pointer_motion, .button = pointer_button };
#define pointer_output ((struct output *)ptr.out)
enum hit_region { HIT_BACKGROUND, HIT_SEARCH, HIT_WINDOW, HIT_LABEL, HIT_CLOSE };
struct hit {
    struct output *out;
    struct window *win;
    enum hit_region region;
    int index; /* for hover/keyboard selection, not part of hit identity */
};
static char search[128];
static int finished; /* a window activated, or the overview closed */
static void touch_reset(void);
static struct wl_layer_pointer touch = { .g = &g, .reset = touch_reset,
    .motion = pointer_motion, .button = pointer_button };
static int touched;
#define DRAG_START 10 /* KDE/Qt drag threshold, in logical pixels */
static struct {
    struct wl_layer_pointer *input;
    struct hit origin;
    uint32_t button;
    enum { PRESS_ONLY, DRAG_WINDOW, DRAG_CLOSE } phase;
    double x0, y0, left, top, width, height; /* origin-surface coordinates */
} press;

static void cancel_press(void)
{
    if (press.phase != PRESS_ONLY) wl_layer_dirty_all(g.outputs);
    press.input = NULL;
    press.phase = PRESS_ONLY;
    press.origin = (struct hit){0};
}

static void heads_done(struct wl_heads *heads)
{
    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next) {
        const char *name = o->lo.watch.snapshot.name;
        const struct wl_head *h = heads->first;
        while (h && (!h->enabled || !name[0] || strcmp(name, h->name))) h = h->next;
        if ((h != NULL) != o->located || (h && (h->x != o->lx || h->y != o->ly))) cancel_press();
        o->located = h != NULL;
        if (h) { o->lx = h->x; o->ly = h->y; }
    }
}

static struct wl_heads heads = { .done = heads_done };

static int overview_global(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    return wl_heads_bind(&heads, r, name, iface, version);
}

/* Implicit grabs keep reporting origin-local coordinates even after crossing
 * a seam. Both the output-manager origin and layer configure size are logical;
 * rotation and fractional scale never enter the hit test. */
static struct output *output_at(struct output *first, struct output *origin, double x, double y)
{
    if (origin->lo.layer && origin->lo.configured && x >= 0 && y >= 0 && x < origin->lo.w && y < origin->lo.h)
        return origin;
    if (!origin->located) return NULL;
    for (struct output *o = first; o; o = (struct output *)o->lo.next) {
        if (o == origin || !o->located) continue;
        double lx = x + (double)origin->lx - o->lx, ly = y + (double)origin->ly - o->ly;
        if (o->lo.layer && o->lo.configured && lx >= 0 && ly >= 0 && lx < o->lo.w && ly < o->lo.h) return o;
    }
    return NULL;
}

static struct output *drop_target(struct output *first, struct output *origin, double x, double y)
{
    struct output *over = output_at(first, origin, x, y);
    return over != origin ? over : NULL;
}

/* A window belongs to the first screen it entered; if on none, the first screen. */
static int window_on(const struct window *w, const struct output *o)
{
    return w->ow.tl.noutputs ? w->ow.tl.outputs[0] == o->lo.wl : o == OUTPUTS;
}

/* Also used as the toplevel done hook: a window may have moved between outputs. */
static void invalidate_layouts(struct wl_toplevel *t)
{
    if (t && press.origin.win == (struct window *)t && !window_on(press.origin.win, press.origin.out)) cancel_press();
    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next)
        o->layout_dirty = o->lo.dirty = 1;
}

/* Capture: a screen's picture, once; a window's, kept up to date (KDE's
 * thumbnails are live): after each frame the next is asked for, which the
 * compositor sends when the window has changed. */

/* A new window frame invalidates its scaled copy and schedules another
 * capture. Failure (-1) invalidates only the layout, keeping the last image. */
static void capture_ready(struct wl_capture *c, int resized)
{
    struct window *win = c->ctx;
    if (win && resized >= 0) {
        wl_image_free(&win->scaled);
        c->next_at = uptime() + 0.066;
    }
    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next) {
        if (!win || window_on(win, o)) {
            if (resized) o->layout_dirty = 1;
            o->lo.dirty = 1;
        } else if (press.phase == DRAG_WINDOW && press.origin.win == win) o->lo.dirty = 1;
    }
}

static void capture_failed(struct wl_capture *c) { capture_ready(c, -1); }

static const struct wl_capture_ops capture_ops = {
    .tag = "locachy-overview", .ready = capture_ready, .failed = capture_failed,
};

static void win_new(struct wl_toplevel *t)
{
    ((struct window *)t)->ow.cap.done = 1;
    invalidate_layouts(t);
}

static void win_closed(struct wl_toplevel *t)
{
    struct window *w = (struct window *)t;
    if (press.origin.win == w) cancel_press();
    wl_capture_free(&w->ow.cap);
    wl_image_free(&w->ow.img);
    wl_image_free(&w->scaled);
    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next) o->selected = o->hovered = -1;
    invalidate_layouts(t);
}

static const struct wl_toplevel_ops win_ops = {
    .elem_size = sizeof(struct window), .resolve_owner = 1, .on_new = win_new,
    .on_done = invalidate_layouts, .on_closed = win_closed,
};

/* Layout, as KWin's ExpoLayout: the windows in order (KWin keeps them near
 * their places, which a client is not told), split into rows of about equal
 * width; one scale for all, the largest that lets every row fit the width
 * and the rows (with what is under each) the height, at most MAX_SCALE;
 * rows centred, each window centred in its row. In the screen's pixels; a
 * window's size is its picture's, which the compositor makes at its size in
 * the layout (wlroots' scene capture), times the screen's scale sc (a window
 * not pictured counts as 400x300). */
static void ensure_layout(struct output *o)
{
    uint32_t s120 = wl_layer_scale(&o->lo);
    if (!o->layout_dirty && o->layout_w == o->lo.w && o->layout_h == o->lo.h && o->layout_scale == s120) return;
    int n = 0;
    for (struct window *w = (struct window *)windows.first; w && n < MAX_SHOWN; w = (struct window *)w->ow.tl.next) {
        if (!window_on(w, o)) continue;
        const char *cont = wl_toplevel_container(&w->ow.tl);
        if (!search[0] || strcasestr(w->ow.tl.title, search) ||
            strcasestr(w->ow.tl.app_id, search) || strcasestr(cont, search))
            o->shown[n++] = w;
    }
    o->nshown = n;
    if (!o->lo.configured || !o->lo.w || !o->lo.h) return;
    o->layout_dirty = 0;
    o->layout_w = o->lo.w;
    o->layout_h = o->lo.h;
    o->layout_scale = s120;
    int W = wl_scale_pixels((int)o->lo.w, s120), H = wl_scale_pixels((int)o->lo.h, s120);
    int row = text_px(s120 / 120.0), cw, ch;
    panel_font_size(panel_font(row, 0), &cw, &ch);
    int margin = row, field_w = cw * 40 < W - 2 * margin ? cw * 40 : W - 2 * margin, field_h = row * 3 / 2;
    o->field_x = (W - field_w) / 2;
    o->field_y = margin;
    o->field_w = field_w;
    o->field_h = field_h;
    int under = ch * 2 + ch / 2, gap = row;
    int ax = 2 * margin, ay = o->field_y + field_h + ax, aw = W - 2 * ax;
    o->heap_bottom = H - ax;
    int ah = o->heap_bottom - ay;
    if (n == 0) return;

    double sc = s120 / 120.0, nw[MAX_SHOWN], nh[MAX_SHOWN], total = 0, best = 0;
    struct window **list = o->shown;
    for (int i = 0; i < n; i++) {
        nw[i] = (list[i]->ow.img.w > 0 ? list[i]->ow.img.w : 400) * sc;
        nh[i] = (list[i]->ow.img.h > 0 ? list[i]->ow.img.h : 300) * sc;
        total += nw[i] + gap;
    }
    int starts[MAX_SHOWN + 1], best_starts[MAX_SHOWN + 1] = { 0, n }, best_made = 1;
    for (int rows = 1; rows <= n; rows++) {
        double row_w = 0, rw = 0, rh = 0, max_w = 0, sum_h = 0;
        int made = 0;
        starts[0] = 0;
        for (int i = 0; i <= n; i++) {
            double ww = i < n ? nw[i] + gap : 0;
            if (i == n || (row_w > 0 && row_w + ww / 2 > total / rows && made + 1 < rows)) {
                max_w = fmax(max_w, rw / (aw - gap * (i - starts[made] - 1)));
                sum_h += rh;
                starts[++made] = i;
                row_w = rw = rh = 0;
            }
            if (i < n) {
                row_w += ww;
                rw += nw[i];
                rh = fmax(rh, nh[i]);
            }
        }
        double scale = fmin(MAX_SCALE, fmin(1 / max_w, (ah - made * under - (made - 1) * gap) / sum_h));
        if (scale > best) {
            best = scale;
            best_made = made;
            memcpy(best_starts, starts, (size_t)(made + 1) * sizeof *starts);
        }
    }
    double heights = 0, row_w[MAX_SHOWN] = {0}, row_h[MAX_SHOWN] = {0};
    for (int r = 0; r < best_made; r++) {
        for (int i = best_starts[r]; i < best_starts[r + 1]; i++) {
            row_w[r] += nw[i] * best;
            row_h[r] = fmax(row_h[r], nh[i] * best);
        }
        heights += row_h[r] + under;
    }
    double gap_y = fmax(0, fmin(gap, (ah - heights) / (best_made + 1)));
    double y = ay + (ah - heights - gap_y * (best_made - 1)) / 2;
    for (int r = 0; r < best_made; r++) {
        int count = best_starts[r + 1] - best_starts[r];
        double gap_x = fmax(0, fmin(gap, (aw - row_w[r]) / (count + 1)));
        double x = ax + (aw - row_w[r] - gap_x * (count - 1)) / 2;
        for (int i = best_starts[r]; i < best_starts[r + 1]; i++) {
            struct window *w = list[i];
            double ww = nw[i] * best, hh = nh[i] * best;
            w->x = (int)x;
            w->y = (int)(y + (row_h[r] - hh) / 2);
            w->w = ww >= 1 ? (int)ww : 1;
            w->h = hh >= 1 ? (int)hh : 1;
            x += ww + gap_x;
        }
        y += row_h[r] + under + gap_y;
    }
}

/* Drawing */

static void close_button(const struct window *w, int row, int *cx, int *cy, int *r)
{
    int inset = row / 4;
    *r = row * 2 / 3;
    if (*r * 2 + inset > w->w || *r * 2 + inset > w->h) {
        inset = 0;
        int side = w->w < w->h ? w->w : w->h;
        if (*r > side / 2) *r = side / 2;
    }
    *cx = w->x + w->w - *r - inset;
    *cy = w->y + *r + inset;
}

/* A label on a rounded opaque ground, centred on cx, its top at y. */
static void label(uint32_t *px, int W, int H, int cx, int y, int width, const char *s, const struct panel_font *f,
                  int ch, uint32_t fg, uint32_t bg)
{
    char fit[192];
    int pad = ch / 3;
    panel_text_fit(fit, sizeof fit, s, width - 2 * pad, f);
    int tw = panel_text_width(fit, f) + 2 * pad;
    wl_draw_round_rect(px, W, H, cx - tw / 2, y, tw, ch + ch / 4, ch / 3, 0, bg);
    panel_text(px, W, H, W, cx - tw / 2 + pad, y + ch / 8, fit, fg, bg, f);
}

/* How far a window dragged by touch is on its way down: 0 where pressed, 1
 * at the bottom of the windows' area (KDE's downGestureProgress). */
static double down_progress(void)
{
    struct output *o = press.origin.out;
    double from = o->heap_bottom / (wl_layer_scale(&o->lo) / 120.0) - press.y0;
    return from <= 0 ? 0 : fmin(fmax((touch.y - press.y0) / from, 0), 1);
}

static void draw_picture(uint32_t *px, int W, int H, struct window *win, struct wl_blit box, int row)
{
    enum wl_image_filter filter = win->w > win->ow.img.w ? WL_IMAGE_BILINEAR : WL_IMAGE_SAMPLED_BOX;
    if (win->ow.img.px) wl_image_resize(&win->ow.img, &win->scaled, win->w, win->h, filter);
    const struct wl_image *src = &win->scaled;
    box.sw = src->w;
    box.sh = src->h;
    box.filter = box.sw == box.dw && box.sh == box.dh ? WL_IMAGE_NEAREST : WL_IMAGE_BILINEAR;
    if (wl_image_blit(src, px, W, H, W, &box) < 0)
        wl_draw_round_rect(px, W, H, box.dx, box.dy, box.dw, box.dh, row / 4, 0, LABEL_BG);
}

static void draw(struct wl_layer_output *lo, void *arg)
{
    struct output *o = (struct output *)lo;
    (void)arg;
    uint32_t s120 = wl_layer_scale(&o->lo);
    int W = wl_scale_pixels((int)o->lo.w, s120), H = wl_scale_pixels((int)o->lo.h, s120);
    struct wl_shm_frame frame;
    int acquired = wl_layer_frame_begin(&frame, lo, o->bufs, 2, W, H,
                                        WL_SHM_FORMAT_XRGB8888, WL_SHM_FRAME_THROTTLE, "locachy-overview");
    if (acquired < 0) say("locachy-overview: no %dx%d overlay buffer: %s", W, H, strerror(errno));
    if (acquired) return;
    int row = text_px(s120 / 120.0), cw, ch;
    const struct panel_font *font = panel_font(row, 0), *bold = panel_font(row, 1);
    panel_font_size(font, &cw, &ch);

    /* Bilinear scaling avoids visible blocks; the image cache reuses matching sizes. */
    if (o->lo.bg.px) wl_image_resize(&o->lo.bg, &o->veiled, W, H, WL_IMAGE_BILINEAR);
    uint32_t *px = frame.px;
    if (o->veiled.px) memcpy(px, o->veiled.px, frame.size);
    else panel_fill(px, W, H, W, 0, 0, W, H, theme_argb(THEME_DESKTOP, 0xFF16181Bu));

    /* The search field, at the top in the middle. */
    ensure_layout(o);
    int fx = o->field_x, fy = o->field_y, field_w = o->field_w, field_h = o->field_h;
    int line = s120 >= 180 ? 3 : 2;
    wl_draw_round_rect(px, W, H, fx, fy, field_w, field_h, row / 3, 0, FIELD_BG);
    if (o->lo.keyboard) wl_draw_round_rect(px, W, H, fx, fy, field_w, field_h, row / 3, line / 2 + 1, HIGHLIGHT);
    char text[192];
    panel_text_fit(text, sizeof text, search[0] ? search : _("Search..."), field_w - 2 * cw, font);
    panel_text(px, W, H, W, fx + cw, fy + (field_h - ch) / 2, text, search[0] ? TEXT : DIM_TEXT, FIELD_BG, font);

    /* The windows below it, each with its label (where KDE puts the icon)
     * over its bottom edge and its title under that. */
    double sc = s120 / 120.0;
    int n = o->nshown;
    struct window *dragged = press.phase != PRESS_ONLY ? press.origin.win : NULL;
    for (int i = 0; i < n; i++) {
        struct window *w = o->shown[i];
        if (w == dragged) continue;
        draw_picture(px, W, H, w, (struct wl_blit){ .dx = w->x, .dy = w->y,
            .dw = w->w, .dh = w->h, .alpha = 255 }, row);
        if (i == o->hovered || i == o->selected) {
            wl_draw_round_rect(px, W, H, w->x - 2 * line, w->y - 2 * line, w->w + 4 * line, w->h + 4 * line, row / 3,
                       line, HIGHLIGHT);
        }
        const char *cont = wl_toplevel_container(&w->ow.tl);
        const char *name = cont[0] ? cont : w->ow.tl.app_id[0] ? w->ow.tl.app_id : "?";
        int ly = w->y + w->h - ch / 2;
        int center = w->x + w->w / 2, lw = w->w + row;
        label(px, W, H, center, ly, lw, name, bold, ch, theme_argb(THEME_ON_ACCENT, 0xFF000000u), HIGHLIGHT);
        label(px, W, H, center, ly + ch + ch / 2, lw, w->ow.tl.title[0] ? w->ow.tl.title : name, font, ch, TEXT, LABEL_BG);
        if (i == o->hovered || touched) {
            int cx, cy, r;
            close_button(w, row, &cx, &cy, &r);
            if (!r) continue;
            int closing = i == o->hovered && o->hover_close;
            uint32_t cross = closing ? theme_argb(THEME_BG, 0xFFFCFCFCu) : TEXT;
            wl_draw_round_rect(px, W, H, cx - r, cy - r, 2 * r, 2 * r, r, 0, closing ? CLOSE_BG : LABEL_BG);
            for (int t = -r / 2; t <= r / 2; t++) { /* its cross */
                int half = line / 2;
                panel_fill(px, W, H, W, cx + t, cy + t - half, 1, 2 * half + 1, cross);
                panel_fill(px, W, H, W, cx + t, cy - t - half, 1, 2 * half + 1, cross);
            }
        }
    }
    if (dragged && (press.phase == DRAG_WINDOW ? o->located : o == press.origin.out)) {
        double x = press.left + press.input->x - press.x0 + (double)press.origin.out->lx - o->lx;
        double y = press.top + press.input->y - press.y0 + (double)press.origin.out->ly - o->ly;
        if (x < o->lo.w && y < o->lo.h && x + press.width > 0 && y + press.height > 0) {
            int dx = (int)lround(x * sc), dy = (int)lround(y * sc);
            int dw = (int)fmax(1, round(press.width * sc)), dh = (int)fmax(1, round(press.height * sc));
            unsigned alpha = press.phase == DRAG_CLOSE ? (unsigned)((1 - down_progress()) * 255) : 255;
            draw_picture(px, W, H, dragged, (struct wl_blit){ .dx = dx, .dy = dy,
                .dw = dw, .dh = dh, .alpha = alpha }, row);
            if (press.phase == DRAG_CLOSE)
                label(px, W, H, dx + dw / 2, dy + (dh - ch) / 2, W, _("Drag Down To Close"), font, ch, TEXT, LABEL_BG);
        }
    }
    if (press.phase == DRAG_WINDOW && drop_target(OUTPUTS, press.origin.out, press.input->x, press.input->y) == o)
        wl_draw_round_rect(px, W, H, line, line, W - 2 * line, H - 2 * line, row / 3, line, HIGHLIGHT);
    if (n == 0 && search[0]) {
        const char *none = _("No matching windows");
        int ay = fy + field_h + 2 * row, y = ay + (o->heap_bottom - ay) / 2 - ch / 2;
        if (theme_is_light()) {
            label(px, W, H, W / 2, y, W - 4 * row, none, font, ch, DIM_TEXT, LABEL_BG);
        } else {
            wl_draw_text_over(px, W, H, (W - panel_text_width(none, font)) / 2, y, none, DIM_TEXT, font, ch, INT_MAX);
        }
    }
    wl_shm_frame_end(&frame, NULL);
    lo->dirty = 0;
}

/* Input */

static struct hit hit_at(struct output *o, double lx, double ly)
{
    ensure_layout(o);
    uint32_t s120 = wl_layer_scale(&o->lo);
    double x = lx * s120 / 120.0, y = ly * s120 / 120.0;
    if (x >= o->field_x && x < o->field_x + o->field_w && y >= o->field_y && y < o->field_y + o->field_h)
        return (struct hit){ o, NULL, HIT_SEARCH, -1 };
    int row = text_px(s120 / 120.0), under = row * 2 + row / 2;
    for (int i = 0; i < o->nshown; i++) {
        struct window *w = o->shown[i];
        if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h + under) {
            int cx, cy, r;
            close_button(w, row, &cx, &cy, &r);
            int close = r > 0 && (x - cx) * (x - cx) + (y - cy) * (y - cy) <= (double)r * r;
            return (struct hit){ o, w, close ? HIT_CLOSE : y < w->y + w->h ? HIT_WINDOW : HIT_LABEL, i };
        }
    }
    return (struct hit){ o, NULL, HIT_BACKGROUND, -1 };
}

static void choose_window(struct window *w, int close)
{
    if (!w) {
        if (!close) finished = 1;
        return;
    }
    struct wl_toplevel *t = &w->ow.tl;
    if (close) {
        zwlr_foreign_toplevel_handle_v1_close(t->handle);
        return;
    }
    if (finished || !g.seat) return;
    /* Unmap the exclusive surfaces so labwc clears its layer focus before
     * activation. The cleanup hook releases the buffers after the loop. */
    for (struct wl_layer_output *o = g.outputs; o; o = o->next) wl_layer_surface_close(o);
    wl_toplevel_activate(t, g.seat);
    finished = 1;
}

/* A release must still address the originating window (or the background). */
static void release_hit(struct hit from, struct hit to, int close)
{
    if (from.out && from.out == to.out && from.win == to.win && to.region != HIT_SEARCH &&
        (from.region == to.region || (close && from.win) ||
         (from.win && from.region != HIT_CLOSE && to.region != HIT_CLOSE)))
        choose_window(from.win, close || to.region == HIT_CLOSE);
}

static void pointer_hover(void)
{
    struct output *o = pointer_output;
    if (!o) return;
    struct hit h = hit_at(o, ptr.x, ptr.y);
    int close = h.region == HIT_CLOSE;
    if (h.index != o->hovered || close != o->hover_close) {
        o->hovered = h.index;
        o->hover_close = close;
        if (h.index >= 0) o->selected = h.index;
        o->lo.dirty = 1;
    }
}

/* As KDE's overview: the window under the pointer framed as soon as it is on a screen. */
static void pointer_reset(void)
{
    if (pointer_output) {
        pointer_output->hovered = -1;
        pointer_output->hover_close = 0;
        pointer_output->lo.dirty = 1;
    }
    ptr.out = NULL;
    if (press.input == &ptr) cancel_press();
}

static void pointer_motion(struct wl_layer_pointer *lp, uint32_t time)
{
    (void)time;
    if (lp == &ptr && touched && (!press.input || press.input == lp)) {
        touched = 0;
        wl_layer_dirty_all(g.outputs);
    }
    if (press.input != lp) {
        if (lp == &ptr && !press.input) pointer_hover();
        return;
    }
    struct output *origin = press.origin.out;
    int can_move = windows.ownership && heads.manager && origin->located &&
        locachy_window_owner_v1_get_version(windows.ownership) >= LOCACHY_WINDOW_OWNER_V1_MOVE_TO_OUTPUT_SINCE_VERSION;
    if (press.phase == PRESS_ONLY && (press.origin.region == HIT_WINDOW || (lp == &touch && press.origin.region == HIT_LABEL)) &&
        press.button == BTN_LEFT &&
        (can_move || lp == &touch) && hypot(lp->x - press.x0, lp->y - press.y0) > DRAG_START) {
        press.phase = DRAG_WINDOW;
        origin->hovered = origin->selected = -1;
    }
    if (press.phase != PRESS_ONLY) {
        if (lp == &ptr && (!heads.manager || !origin->located)) { cancel_press(); return; }
        press.phase = lp == &touch && (!can_move || output_at(OUTPUTS, origin, lp->x, lp->y) == origin)
            ? DRAG_CLOSE : DRAG_WINDOW;
        wl_layer_dirty_all(g.outputs);
    } else if (lp == &ptr) pointer_hover();
}

static void pointer_button(struct wl_layer_pointer *lp, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
    (void)serial; (void)time;
    struct output *o = (struct output *)lp->out;
    if (finished || (button != BTN_LEFT && button != BTN_MIDDLE)) return;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (press.input || !o || !o->lo.layer || !o->lo.configured) return;
        wl_layer_keyboard_to(g.outputs, &o->lo);
        press.origin = hit_at(o, lp->x, lp->y);
        press.input = lp;
        press.button = button;
        press.x0 = lp->x;
        press.y0 = lp->y;
        if (press.origin.win) {
            double scale = wl_layer_scale(&o->lo) / 120.0;
            const struct window *w = press.origin.win;
            press.left = w->x / scale;
            press.top = w->y / scale;
            press.width = w->w / scale;
            press.height = w->h / scale;
        }
        if (lp == &touch) {
            touched = 1;
            o->hovered = -1;
            wl_layer_dirty_all(g.outputs);
        }
    } else if (press.input == lp && press.button == button) {
        struct hit from = press.origin;
        int close = press.phase == DRAG_CLOSE && down_progress() > 0.6;
        struct output *target = press.phase == DRAG_WINDOW && heads.manager
            ? drop_target(OUTPUTS, from.out, lp->x, lp->y) : NULL;
        int tap = press.phase == PRESS_ONLY;
        cancel_press();
        if (target) {
            uint32_t id = wl_proxy_get_id((struct wl_proxy *)from.win->ow.tl.handle);
            locachy_window_owner_v1_move_to_output(windows.ownership, id, target->lo.wl);
        } else if (close || (tap && lp == &touch)) {
            release_hit(from, from, close);
        } else if (tap && o == from.out && lp->x >= 0 && lp->y >= 0 && lp->x < o->lo.w && lp->y < o->lo.h) {
            release_hit(from, hit_at(o, lp->x, lp->y), button == BTN_MIDDLE);
        }
    }
}

static void touch_reset(void)
{
    touch.touch_active = 0;
    if (press.input == &touch) cancel_press();
    wl_layer_dirty_all(g.outputs);
}

/* A key on the keyboard (wl-client.c's listener keeps xkb's keymap and modifiers). */
static void kb_key(uint32_t sym, int mods, const char *utf8)
{
    int action = key_action(keys_sym_to_key(sym, 0, mods), mods);
    if (action == ACT_QUIT || (sym == XKB_KEY_Tab && mods == KEYS_META)) {
        finished = 1;
        return;
    }
    if (sym == XKB_KEY_Escape && press.phase != PRESS_ONLY) {
        cancel_press();
        return;
    }
    struct output *o = OUTPUTS;
    for (struct output *e = OUTPUTS; e; e = (struct output *)e->lo.next) if (e->lo.keyboard) o = e;
    if (finished || !o || !o->lo.layer) return;
    ensure_layout(o);
    struct window **list = o->shown;
    int n = o->nshown, sel = o->selected;
    if (sym == XKB_KEY_Escape) {
        if (search[0]) { search[0] = '\0'; invalidate_layouts(NULL); }
        else finished = 1; /* cancel the transient overlay, not the desktop */
        return;
    }
    switch (sym) {
    case XKB_KEY_space:
        if (search[0]) goto text;
        /* KDE: Space activates while the windows, not the search, have the keys. */
        /* fall through */
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        if (n == 1) sel = 0;
        if (sel >= 0 && sel < n) choose_window(list[sel], 0);
        return;
    case XKB_KEY_Left: case XKB_KEY_Right: case XKB_KEY_Up: case XKB_KEY_Down:
        if (n == 0) sel = -1;
        else if (o->selected < 0 || o->selected >= n) sel = 0;
        else {
            int dx = (sym == XKB_KEY_Right) - (sym == XKB_KEY_Left);
            int dy = (sym == XKB_KEY_Down) - (sym == XKB_KEY_Up);
            struct window *from = list[o->selected];
            double fx = from->x + from->w / 2.0, fy = from->y + from->h / 2.0, best = 1e18;
            for (int i = 0; i < n; i++) {
                double x = list[i]->x + list[i]->w / 2.0 - fx, y = list[i]->y + list[i]->h / 2.0 - fy;
                double along = x * dx + y * dy, across = fabs(x * dy) + fabs(y * dx);
                if (i != o->selected && along > 0 && along + 2 * across < best) {
                    best = along + 2 * across;
                    sel = i;
                }
            }
        }
        break;
    case XKB_KEY_Home: sel = n ? 0 : -1; break;
    case XKB_KEY_End: sel = n - 1; break;
    case XKB_KEY_BackSpace: {
        size_t len = strlen(search);
        if (!len) return;
        while (len > 1 && (search[len - 1] & 0xC0) == 0x80) len--; /* a whole character */
        search[len - 1] = '\0';
        goto search_changed;
    }
    default:
    text:
        if ((unsigned char)utf8[0] < 0x20 || utf8[0] == 0x7F || strlen(search) + strlen(utf8) >= sizeof search)
            return;
        strcat(search, utf8);
        goto search_changed;
    }
    if (sel != o->selected) {
        o->selected = sel;
        o->lo.dirty = 1;
    }
    return;
search_changed:
    o->selected = -1;
    invalidate_layouts(NULL);
}

/* Setup */

static int overview_ready(struct wl_overlay_globals *globals, void *arg)
{
    (void)globals; (void)arg;
    /* The initial head batch can precede wl_output.name. Both are now in. */
    heads_done(&heads);
    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next) {
        o->selected = o->hovered = -1;
        o->layout_dirty = o->lo.dirty = 1;
        /* Downscale, box-blur (3 passes each way) and tint with VEIL before upscaling. */
        struct wl_image *im = &o->lo.bg, small = { 0 };
        if (!im->px) continue;
        int w = im->w / BLUR_DOWN, h = im->h / BLUR_DOWN;
        if (wl_image_resize(im, &small, w > 0 ? w : 1, h > 0 ? h : 1, WL_IMAGE_SAMPLED_BOX) < 0) continue;
        size_t pixels = (size_t)small.w * (size_t)small.h;
        uint32_t *tmp = malloc(pixels * sizeof *tmp);
        if (!tmp) { wl_image_free(&small); continue; }
        for (int pass = 0; pass < 6; pass++) {
            int vertical = pass & 1, len = vertical ? small.h : small.w;
            int step = vertical ? small.w : 1, lines = vertical ? small.w : small.h;
            for (int l = 0; l < lines; l++) {
                size_t start = (size_t)l * (vertical ? 1 : small.w);
                for (int i = 0; i < len; i++) {
                    uint32_t sr = 0, sg = 0, sb = 0;
                    for (int k = -4; k <= 4; k++) {
                        size_t offset = (size_t)base_clamp(i + k, 0, len - 1) * step;
                        uint32_t p = small.px[start + offset];
                        sr += p >> 16 & 255; sg += p >> 8 & 255; sb += p & 255;
                    }
                    tmp[start + (size_t)i * step] = 0xFF000000u | (sr / 9) << 16 | (sg / 9) << 8 | sb / 9;
                }
            }
            uint32_t *previous = small.px;
            small.px = tmp;
            tmp = previous;
        }
        for (size_t i = 0; i < pixels; i++) small.px[i] = argb_blend(small.px[i] | 0xFF000000u, VEIL);
        free(tmp);
        wl_image_free(im);
        *im = small;
    }
    return 0;
}

static struct wl_layer_output *overview_focus(struct wl_overlay_globals *globals, void *arg)
{
    (void)arg;
    struct wl_output *focus = NULL;
    for (const struct wl_toplevel *w = windows.first; w; w = w->next)
        if (w->activated && w->noutputs) focus = w->outputs[0];
    for (struct wl_layer_output *o = globals->outputs; focus && o; o = o->next)
        if (o->wl == focus) return o;
    return globals->outputs;
}

#ifdef OVERVIEW_TEST
static int test_input = 1;

static int test_drop(void)
{
    struct output left = { .lo = { .layer = (void *)1, .configured = 1, .w = 480, .h = 854 },
        .lx = -480, .ly = 40, .located = 1 }; /* portrait, fractional scale */
    struct output right = { .lo = { .layer = (void *)1, .configured = 1, .w = 1280, .h = 720 }, .located = 1 };
    left.lo.next = &right.lo;
    if (output_at(&left, &left, 480, 0) != &right || output_at(&left, &right, -0.25, 40) != &left ||
        output_at(&left, &right, -0.25, 39.75) || output_at(&left, &left, 480, 700) ||
        drop_target(&left, &left, 0, 0) || drop_target(&left, &left, 480, 700) ||
        drop_target(&left, &left, 480, 0) != &right)
        return 1;
    right.lo.layer = NULL;
    if (output_at(&left, &left, 480, 0)) return 1;
    right.lo.layer = (void *)1;
    left.located = 0;
    if (output_at(&left, &left, 480, 0) || output_at(&left, &left, 0, 0) != &left) return 1;
    press.input = &ptr;
    press.origin.out = &left;
    press.phase = DRAG_WINDOW;
    cancel_press();
    return press.input || press.origin.out || press.phase != PRESS_ONLY;
}

/* Tests only (no virtual touch screen in wlroots): touch from stdin:
 * "down WxH X Y", "motion X Y", "up", "cancel". */
static void overview_events(const struct pollfd *extra, void *arg)
{
    (void)arg;
    if (!(extra->revents & (POLLIN | POLLHUP))) return;
    static char buf[512];
    static size_t len;
    ssize_t got = read(0, buf + len, sizeof buf - 1 - len);
    if (got <= 0) { test_input = 0; return; }
    len += (size_t)got;
    buf[len] = '\0';
    char *line = buf, *end;
    while ((end = strchr(line, '\n')) != NULL) {
        unsigned w, h;
        double x, y;
        *end = '\0';
        if (sscanf(line, "down %ux%u %lf %lf", &w, &h, &x, &y) == 4) {
            struct output *o = OUTPUTS;
            while (o && (o->lo.w != w || o->lo.h != h)) o = (struct output *)o->lo.next;
            if (o) wl_layer_touch_listener.down(&touch, NULL, 0, 0, o->lo.surf, 1, wl_fixed_from_double(x), wl_fixed_from_double(y));
        } else if (sscanf(line, "motion %lf %lf", &x, &y) == 2) {
            wl_layer_touch_listener.motion(&touch, NULL, 0, 1, wl_fixed_from_double(x), wl_fixed_from_double(y));
        } else if (strcmp(line, "up") == 0) {
            wl_layer_touch_listener.up(&touch, NULL, 0, 0, 1);
        } else if (strcmp(line, "cancel") == 0) {
            wl_layer_touch_listener.cancel(&touch, NULL);
        }
        line = end + 1;
    }
    len = strlen(line);
    memmove(buf, line, len + 1);
}
#endif

static int overview_tick(struct wl_overlay_globals *globals, void *arg, double *deadline, struct pollfd *extra)
{
    (void)globals; (void)arg; (void)extra;
    double now = uptime(); /* the runner's absolute deadlines use CLOCK_BOOTTIME */
    for (struct window *w = (struct window *)windows.first; w; w = (struct window *)w->ow.tl.next) {
        struct wl_capture *c = &w->ow.cap;
        if (!c->session || c->frame || c->next_at <= 0) continue;
        if (now >= c->next_at) {
            /* Wait until the window's output has presented its previous frame. */
            int busy = 0;
            for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next)
                if (window_on(w, o) && o->lo.frame_cb) busy = 1;
            if (!busy) { c->next_at = 0; wl_capture_next_frame(c); }
        } else if (*deadline < 0 || c->next_at < *deadline) {
            *deadline = c->next_at;
        }
    }
#ifdef OVERVIEW_TEST
    if (test_input) *extra = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
#endif
    return 0;
}

static void overview_cleanup(struct wl_overlay_globals *globals, void *arg)
{
    (void)arg;
    for (struct output *o = (struct output *)globals->outputs; o; o = (struct output *)o->lo.next) {
        wl_shm_buf_free_pair(o->bufs);
        wl_image_free(&o->veiled);
    }
    for (struct window *w = (struct window *)windows.first; w; w = (struct window *)w->ow.tl.next) wl_image_free(&w->scaled);
}

int main(int argc, char **argv)
{
    const char *how = argc > 1 ? argv[1] : NULL;
#ifdef OVERVIEW_TEST
    if (how && !strcmp(how, "--test-drop")) return test_drop();
#endif
    int show = how && strcmp(how, "--show") == 0, hide = how && strcmp(how, "--hide") == 0;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char pid_path[128];
    long long pid, checked;
    snprintf(pid_path, sizeof pid_path, "%s/locachy-overview.pid", runtime && runtime[0] ? runtime : "/tmp");
    /* Do not act on a PID from a file replaced during the comm check. */
    if (base_read_ll(pid_path, &pid) == 0 && pid > 0 && pid <= INT_MAX && pid != getpid() &&
        base_pidfile_running(pid_path, "locachy-overvie") && base_read_ll(pid_path, &checked) == 0 && pid == checked) {
        if (!show) kill((pid_t)pid, SIGTERM);
        return 0;
    }
    if (hide) return 0;
    FILE *f = fopen(pid_path, "w");
    if (f) { fprintf(f, "%d\n", getpid()); fclose(f); }

    struct wl_xkb_state xkb = { .ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS) };
    struct wl_xkb_keyboard kbd = { .xkb = &xkb, .on_key = kb_key, .text = 1 };
    struct wl_seat_devices seat_dev = { .pointer_listener = &wl_layer_pointer_listener, .on_pointer_lost = ptr.reset,
        .keyboard_event = wl_xkb_keyboard_event, .keyboard_data = &kbd,
        .touch_listener = &wl_layer_touch_listener, .touch_data = &touch, .on_touch_lost = touch_reset };
    g = (struct wl_overlay_globals){ .seat_devices = &seat_dev, .windows = &windows,
        .global = overview_global, .finished = &finished };
    windows.ops = &win_ops;
    const struct wl_overlay_spec spec = {
        .name = "locachy-overview", .required = WL_OVERLAY_SHM | WL_OVERLAY_WINDOWS,
        .optional = WL_OVERLAY_LISTED | WL_OVERLAY_WINDOW_SOURCES | WL_OVERLAY_OUTPUT_SOURCES |
            WL_OVERLAY_COPIER | WL_OVERLAY_SCALE | WL_OVERLAY_VIEWPORTER,
        /* Keep the top-left pixel on locachy-bar so the next push closes us. */
        .flags = WL_OVERLAY_LIVE_CAPTURE | WL_OVERLAY_THEME | WL_OVERLAY_INPUT_CORNER_HOLE | WL_OVERLAY_STOP_SIGNALS,
        .capture_ms = 500, .capture = &capture_ops, .output_size = sizeof(struct output), .output_version = 4,
        .pointer = &ptr, .ready = overview_ready, .focus = overview_focus, .tick = overview_tick,
        .draw = draw, .cleanup = overview_cleanup,
#ifdef OVERVIEW_TEST
        .events = overview_events,
#endif
    };
    int r = wl_overlay_run(&g, &spec, NULL);
    g.seat_devices = NULL;
    unlink(pid_path);
    return r < 0 ? 1 : r;
}
