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
 *   touch: a tap as a click; a window dragged follows the finger, fading,
 *     and let go 0.6 of the way down to the bottom of the windows, closes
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
 * title. Not here: KDE's virtual desktop bar, its grid of desktops and
 * moving a window to another desktop (there are no virtual desktops),
 * KRunner's results (no KRunner), dragging a window to another screen and
 * the 300 ms animation from the windows' places (no protocol lets a client
 * move a window, or tells it where windows are).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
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

#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "base.h"
#include "session.h"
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
    int selected, hovered, hover_close;
    /* Cached filtered window list and layout geometry for this output. */
    struct window *shown[MAX_SHOWN];
    int nshown, layout_dirty;
};

struct window {
    struct wl_overlay_window ow;
    struct wl_image scaled;     /* at its place's size */
    int x, y, w, h;             /* its place on its screen, in the screen's pixels */
};

/* The screens and windows, linked through their first members (wl-layer.c's, wl-toplevel.c's). */
#define OUT_NEXT(o) ((struct output *)(o)->lo.next)
#define FIRST_WIN ((struct window *)windows.first)
#define WIN_NEXT(w) ((struct window *)(w)->ow.tl.next)

static struct wl_overlay_globals g;
static struct wl_seat_devices seat_dev;
static struct wl_cursor_state cursor;
static struct wl_xkb_state xkb;

#define OUTPUTS ((struct output *)g.outputs)
static struct wl_toplevel_list windows;
static void pointer_reset(void);
static void pointer_hover(void);
static const char *const cursor_names[] = { "left_ptr", "default", NULL };
static struct wl_layer_pointer ptr = { .g = &g, .cursor = &cursor, .cursor_names = cursor_names,
    .reset = pointer_reset, .entered = pointer_hover };
#define pointer_output ((struct output *)ptr.out)
static struct {
    uint32_t button;
    struct output *output;
    struct window *win;
    int on_close, on_search;
} pressed;
static char search[128];
static volatile sig_atomic_t stopping;
static int finished; /* a window activated, or the overview closed */
/* Touch, as KDE's overview takes it: a tap is a click, and once the screen
 * is touched every window shows its close button (until the pointer moves);
 * a window dragged (more than Qt's 10 pixels) follows the finger, fading,
 * with "Drag Down To Close" on it, and let go more than 0.6 of the way from
 * where it was pressed to the bottom of the windows' area, it is closed. */
#define DRAG_START 10
static struct {
    int32_t id;                  /* the finger followed; -1: none */
    struct output *o;
    double x0, y0, x, y;         /* where it was pressed and is, logical */
    struct window *win;          /* the window pressed, or NULL */
    int on_close, on_search, dragging;
} touching = { .id = -1 };
static int touched;
static char pid_path[128];

static int window_on(const struct window *w, const struct output *o);

static void invalidate_layouts(void)
{
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        o->layout_dirty = 1;
        o->lo.dirty = 1;
    }
}

/* Pixels (rounded rectangles and text over them: wl-client.c's) */

/* The screen's picture as KDE shows the desktop under the overview: made
 * smaller, blurred (a box blur, three passes each way), and tinted with VEIL
 * before upscaling (64x fewer pixels than tinting at native resolution). */
static void blur(struct wl_image *im)
{
    struct wl_image small = { 0 };
    if (wl_image_resize(im, &small, im->w / BLUR_DOWN > 0 ? im->w / BLUR_DOWN : 1,
                    im->h / BLUR_DOWN > 0 ? im->h / BLUR_DOWN : 1, WL_IMAGE_SAMPLED_BOX) < 0) {
        return;
    }
    uint32_t *tmp = malloc((size_t)small.w * (size_t)small.h * 4);
    if (!tmp) {
        free(small.px);
        return;
    }
    const int r = 4;
    for (int pass = 0; pass < 3; pass++) {
        for (int dir = 0; dir < 2; dir++) {
            int len = dir ? small.h : small.w, lines = dir ? small.w : small.h;
            for (int l = 0; l < lines; l++) {
                for (int i = 0; i < len; i++) {
                    uint32_t sr = 0, sg = 0, sb = 0, n = 0;
                    for (int k = i - r; k <= i + r; k++) {
                        int c = k < 0 ? 0 : k >= len ? len - 1 : k;
                        uint32_t p = dir ? small.px[c * small.w + l] : small.px[l * small.w + c];
                        sr += p >> 16 & 255;
                        sg += p >> 8 & 255;
                        sb += p & 255;
                        n++;
                    }
                    tmp[dir ? i * small.w + l : l * small.w + i] = 0xFF000000u | (sr / n) << 16 | (sg / n) << 8 | sb / n;
                }
            }
            memcpy(small.px, tmp, (size_t)small.w * (size_t)small.h * 4);
        }
    }
    for (size_t i = 0; i < (size_t)small.w * (size_t)small.h; i++) {
        small.px[i] = argb_blend(small.px[i] | 0xFF000000u, VEIL);
    }
    free(tmp);
    wl_image_free(im);
    *im = small;
}

/* Capture: a screen's picture, once; a window's, kept up to date (KDE's
 * thumbnails are live): after each frame the next is asked for, which the
 * compositor sends when the window has changed. */

/* The screens to draw again: a window's, or all for a screen's picture. */
static void captured(struct wl_capture *c, int resized)
{
    struct window *win = c->ctx;
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        if (!win || window_on(win, o)) {
            if (resized) o->layout_dirty = 1;
            o->lo.dirty = 1;
        }
    }
}

/* A window's picture is scaled again when drawn, and the next asked for
 * after ~1/15 s (KDE's thumbnails are live); a screen's is taken once. */
static void capture_ready(struct wl_capture *c, int resized)
{
    struct window *win = c->ctx;
    if (win) wl_image_free(&win->scaled);
    captured(c, resized);
    if (win) c->next_at = uptime() + 0.066;
}

static void capture_failed(struct wl_capture *c)
{
    captured(c, 1);
}

static const struct wl_capture_ops capture_ops = { "locachy-overview", capture_ready, capture_failed };

/* Windows, as the two protocols list them: wl-toplevel.c keeps their state
 * and list; here, their containers, captures and the layouts they change. */

static void win_resolve_container(struct wl_toplevel *t)
{
    const struct base_window_ref ref = { .app_id = t->app_id, .title = t->title };
    base_window_owner(&ref, t->container, sizeof t->container);
}

static void win_new(struct wl_toplevel *t)
{
    ((struct window *)t)->ow.cap.done = 1;
    invalidate_layouts();
}

static void win_title(struct wl_toplevel *t, int qemu)
{
    if (qemu) win_resolve_container(t);
}

static void win_done(struct wl_toplevel *t)
{
    (void)t;
    invalidate_layouts();
}

static void win_closed(struct wl_toplevel *t)
{
    struct window *w = (struct window *)t;
    if (pressed.win == w) pressed.button = 0, pressed.win = NULL;
    if (touching.win == w) touching.id = -1, touching.win = NULL;
    wl_capture_free(&w->ow.cap);
    wl_image_free(&w->ow.img);
    wl_image_free(&w->scaled);
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        o->selected = o->hovered = -1;
    }
    invalidate_layouts();
}

static const struct wl_toplevel_ops win_ops = {
    .elem_size = sizeof(struct window), .on_new = win_new, .on_title = win_title,
    .on_app_id = win_resolve_container, .on_done = win_done, .on_closed = win_closed,
};

static const char *win_container(const struct window *w)
{
    return wl_toplevel_container(&w->ow.tl, windows.first, wl_toplevel_next);
}

/* Screens and their surfaces */

/* A window is on one screen, as in KWin's overview: the first it entered
 * (KWin: the one with most of it); on none (minimized), on the first. */
static int window_on(const struct window *w, const struct output *o)
{
    return w->ow.tl.noutputs ? w->ow.tl.outputs[0] == o->lo.wl : o == OUTPUTS;
}

static int matches(const struct window *w)
{
    return !search[0] || strcasestr(w->ow.tl.title, search) || strcasestr(w->ow.tl.app_id, search) ||
           strcasestr(win_container(w), search);
}

/* The windows of this screen that the search leaves, in order. */
static int shown_windows(const struct output *o, struct window **list)
{
    int n = 0;
    for (struct window *w = FIRST_WIN; w && n < MAX_SHOWN; w = WIN_NEXT(w)) {
        if (window_on(w, o) && matches(w)) list[n++] = w;
    }
    return n;
}

static void configured(struct wl_layer_output *lo, int resized)
{
    struct output *o = (struct output *)lo;
    if (resized) o->layout_dirty = 1;
}

static void scaled(struct wl_layer_output *lo)
{
    ((struct output *)lo)->layout_dirty = 1;
}

/* Layout, as KWin's ExpoLayout: the windows in order (KWin keeps them near
 * their places, which a client is not told), split into rows of about equal
 * width; one scale for all, the largest that lets every row fit the width
 * and the rows (with what is under each) the height, at most MAX_SCALE;
 * rows centred, each window centred in its row. In the screen's pixels; a
 * window's size is its picture's, which the compositor makes at its size in
 * the layout (wlroots' scene capture), times the screen's scale sc (a window
 * not pictured counts as 400x300). */
static double natural_px(int px, int none, double sc) { return (px > 0 ? px : none) * sc; }
static double natural_w(const struct window *w, double sc) { return natural_px(w->ow.img.w, 400, sc); }
static double natural_h(const struct window *w, double sc) { return natural_px(w->ow.img.h, 300, sc); }

/* Row starts for the list split into at most rows rows; the number made. */
static int split_rows(struct window **list, int n, int rows, double gap, double sc, int *starts)
{
    double total = 0, row_w = 0;
    int made = 1;
    for (int i = 0; i < n; i++) total += natural_w(list[i], sc) + gap;
    starts[0] = 0;
    for (int i = 0; i < n; i++) {
        double ww = natural_w(list[i], sc) + gap;
        if (row_w > 0 && row_w + ww / 2 > total / rows && made < rows) {
            starts[made++] = i;
            row_w = 0;
        }
        row_w += ww;
    }
    starts[made] = n;
    return made;
}

static void ensure_layout(struct output *o)
{
    if (!o->layout_dirty) return;
    o->nshown = shown_windows(o, o->shown);
    if (!o->lo.configured || !o->lo.w || !o->lo.h) return;
    o->layout_dirty = 0;
    uint32_t s120 = wl_layer_scale(&o->lo);
    int W = wl_scale_pixels((int)o->lo.w, s120), H = wl_scale_pixels((int)o->lo.h, s120);
    int row = text_px(s120 / 120.0), cw = row / 2, ch = row;
    const struct panel_font *font = panel_font(row, 0);
    panel_font_size(font, &cw, &ch);
    int margin = row, field_w = cw * 40 < W - 2 * margin ? cw * 40 : W - 2 * margin, field_h = row * 3 / 2;
    int fx = (W - field_w) / 2, fy = margin;
    o->field_x = fx;
    o->field_y = fy;
    o->field_w = field_w;
    o->field_h = field_h;
    int under = ch * 2 + ch / 2, gap = row;
    int ax = 2 * margin, ay = fy + field_h + 2 * margin, aw = W - 4 * margin, ah = H - ay - 2 * margin;
    o->heap_bottom = ay + ah;
    double sc = s120 / 120.0;
    struct window **list = o->shown;
    int n = o->nshown, starts[MAX_SHOWN + 1], best_rows = 1;
    double best = 0;
    if (n == 0) return;
    for (int rows = 1; rows <= n; rows++) {
        int made = split_rows(list, n, rows, gap, sc, starts);
        double max_w = 0, sum_h = 0;
        for (int r = 0; r < made; r++) {
            double row_w = 0, row_h = 0;
            for (int i = starts[r]; i < starts[r + 1]; i++) {
                row_w += natural_w(list[i], sc);
                row_h = fmax(row_h, natural_h(list[i], sc));
            }
            max_w = fmax(max_w, row_w / (aw - gap * (starts[r + 1] - starts[r] - 1)));
            sum_h += row_h;
        }
        double scale = fmin(MAX_SCALE, fmin(1 / max_w, (ah - made * under - (made - 1) * gap) / sum_h));
        if (scale > best) {
            best = scale;
            best_rows = rows;
        }
    }
    int made = split_rows(list, n, best_rows, gap, sc, starts);
    double heights = 0;
    for (int r = 0; r < made; r++) {
        double row_h = 0;
        for (int i = starts[r]; i < starts[r + 1]; i++) row_h = fmax(row_h, natural_h(list[i], sc) * best);
        heights += row_h + under;
    }
    double gap_y = fmax(0, fmin(gap, (ah - heights) / (made + 1)));
    double y = ay + (ah - heights - gap_y * (made - 1)) / 2;
    for (int r = 0; r < made; r++) {
        double width = 0, row_h = 0;
        int count = starts[r + 1] - starts[r];
        for (int i = starts[r]; i < starts[r + 1]; i++) {
            width += natural_w(list[i], sc) * best;
            row_h = fmax(row_h, natural_h(list[i], sc) * best);
        }
        double gap_x = fmax(0, fmin(gap, (aw - width) / (count + 1)));
        double x = ax + (aw - width - gap_x * (count - 1)) / 2;
        for (int i = starts[r]; i < starts[r + 1]; i++) {
            struct window *w = list[i];
            double ww = natural_w(w, sc) * best, hh = natural_h(w, sc) * best;
            w->x = (int)x;
            w->y = (int)(y + (row_h - hh) / 2);
            w->w = ww >= 1 ? (int)ww : 1;
            w->h = hh >= 1 ? (int)hh : 1;
            x += ww + gap_x;
        }
        y += row_h + under + gap_y;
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
    if ((bg >> 24) == 255) {
        panel_text(px, W, H, W, cx - tw / 2 + pad, y + ch / 8, fit, fg, bg, f);
    } else {
        wl_draw_text_over(px, W, H, cx - tw / 2 + pad, y + ch / 8, fit, fg, f, ch, INT_MAX);
    }
}

/* An image at (x, y), clipped to the buffer, at alpha (1: as it is). */
/* How far a window dragged by touch is on its way down: 0 where pressed, 1
 * at the bottom of the windows' area (KDE's downGestureProgress). */
static double down_progress(void)
{
    struct output *o = touching.o;
    double sc = wl_layer_scale(&o->lo) / 120.0, bottom = o->heap_bottom / sc;
    double from = bottom - touching.y0, now = bottom - touching.y;
    return from <= 0 ? 0 : 1 - fmin(fmax(now / from, 0), 1);
}

static void draw(struct wl_layer_output *lo, void *arg)
{
    struct output *o = (struct output *)lo;
    (void)arg;
    uint32_t s120 = wl_layer_scale(&o->lo);
    int W = wl_scale_pixels((int)o->lo.w, s120), H = wl_scale_pixels((int)o->lo.h, s120);
    struct wl_layer_frame frame;
    if (wl_layer_frame_begin(&o->lo, &frame, g.shm, o->bufs, W, H, "locachy-overview") < 0) return;
    int row = text_px(s120 / 120.0), cw = row / 2, ch = row;
    const struct panel_font *font = panel_font(row, 0), *bold = panel_font(row, 1);
    panel_font_size(font, &cw, &ch);

    /* Upscale the already-blurred, already-veiled 1/8 desktop capture once per size;
     * an absent capture uses the desktop color instead of treating it as a black image. */
    if (o->lo.bg.px && (!o->veiled.px || o->veiled.w != W || o->veiled.h != H)) {
        /* Bilinear scaling avoids visible blocks in the blurred background. */
        wl_image_resize(&o->lo.bg, &o->veiled, W, H, WL_IMAGE_BILINEAR);
    }
    uint32_t *px = frame.px;
    if (o->veiled.px) memcpy(px, o->veiled.px, frame.size);
    else panel_fill(px, W, H, W, 0, 0, W, H, theme_argb(THEME_DESKTOP, 0xFF16181Bu));

    /* The search field, at the top in the middle. */
    ensure_layout(o);
    int margin = row, field_w = o->field_w, field_h = o->field_h;
    int fx = o->field_x, fy = o->field_y, line = s120 >= 180 ? 3 : 2;
    wl_draw_round_rect(px, W, H, fx, fy, field_w, field_h, row / 3, 0, FIELD_BG);
    if (o->lo.keyboard) wl_draw_round_rect(px, W, H, fx, fy, field_w, field_h, row / 3, line / 2 + 1, HIGHLIGHT);
    char text[192];
    panel_text_fit(text, sizeof text, search[0] ? search : _("Search..."), field_w - 2 * cw, font);
    panel_text(px, W, H, W, fx + cw, fy + (field_h - ch) / 2, text, search[0] ? TEXT : DIM_TEXT, FIELD_BG, font);

    /* The windows below it, each with its label (where KDE puts the icon)
     * over its bottom edge and its title under that. */
    int gap = row;
    int ay = fy + field_h + 2 * margin, aw = W - 4 * margin, ah = H - ay - 2 * margin;
    double sc = s120 / 120.0;
    struct window **list = o->shown;
    int n = o->nshown;
    for (int pass = 0; pass < 2; pass++) { /* the window dragged over the others */
        for (int i = 0; i < n; i++) {
            struct window *w = list[i];
            int dragged = touching.id >= 0 && touching.dragging && touching.o == o && touching.win == w;
            if (dragged != pass) continue;
            int dx = dragged ? (int)((touching.x - touching.x0) * sc) : 0;
            int dy = dragged ? (int)((touching.y - touching.y0) * sc) : 0;
            enum wl_image_filter filter = w->w > w->ow.img.w ? WL_IMAGE_BILINEAR : WL_IMAGE_SAMPLED_BOX;
            if (w->ow.img.px && wl_image_resize(&w->ow.img, &w->scaled, w->w, w->h, filter) == 0) {
                const struct wl_blit blit = { .sw = w->w, .sh = w->h, .dx = w->x + dx, .dy = w->y + dy,
                    .dw = w->w, .dh = w->h, .alpha = dragged ? (unsigned)((1 - down_progress()) * 255) : 255 };
                wl_image_blit(&w->scaled, px, W, H, W, &blit);
            } else {
                wl_draw_round_rect(px, W, H, w->x + dx, w->y + dy, w->w, w->h, row / 4, 0, LABEL_BG);
            }
            if (dragged) {
                label(px, W, H, w->x + dx + w->w / 2, w->y + dy + (w->h - ch) / 2, W, _("Drag Down To Close"), font, ch,
                      TEXT, LABEL_BG); /* KDE's: as wide as its text */
                continue;
            }
            if (i == o->hovered || i == o->selected) {
                wl_draw_round_rect(px, W, H, w->x - 2 * line, w->y - 2 * line, w->w + 4 * line, w->h + 4 * line, row / 3,
                           line, HIGHLIGHT);
            }
            const char *name = win_container(w)[0] ? win_container(w) : w->ow.tl.app_id[0] ? w->ow.tl.app_id : "?";
            int ly = w->y + w->h - ch / 2;
            label(px, W, H, w->x + w->w / 2, ly, w->w + gap, name, bold, ch,
                  theme_argb(THEME_ON_ACCENT, 0xFF000000u), HIGHLIGHT);
            label(px, W, H, w->x + w->w / 2, ly + ch + ch / 2, w->w + gap, w->ow.tl.title[0] ? w->ow.tl.title : name, font, ch,
                  TEXT, LABEL_BG);
            if (i == o->hovered || touched) {
                int cx, cy, r;
                close_button(w, row, &cx, &cy, &r);
                if (!r) continue;
                int closing = i == o->hovered && o->hover_close;
                uint32_t cross = closing ? theme_argb(THEME_BG, 0xFFFCFCFCu) : TEXT;
                wl_draw_round_rect(px, W, H, cx - r, cy - r, 2 * r, 2 * r, r, 0, closing ? CLOSE_BG : LABEL_BG);
                for (int t = -r / 2; t <= r / 2; t++) { /* its cross */
                    for (int k = -line / 2; k <= line / 2; k++) {
                        int ya = cy + t + k, yb = cy - t + k, x = cx + t;
                        if (x >= 0 && x < W && ya >= 0 && ya < H) px[ya * W + x] = cross;
                        if (x >= 0 && x < W && yb >= 0 && yb < H) px[yb * W + x] = cross;
                    }
                }
            }

        }
    }
    if (n == 0 && search[0]) {
        const char *none = _("No matching windows");
        if (theme_is_light()) {
            label(px, W, H, W / 2, ay + ah / 2 - ch / 2, aw, none, font, ch, DIM_TEXT, LABEL_BG);
        } else {
            wl_draw_text_over(px, W, H, (W - panel_text_width(none, font)) / 2, ay + ah / 2 - ch / 2, none, DIM_TEXT,
                              font, ch, INT_MAX);
        }
    }
    wl_layer_frame_end(&o->lo, &frame);
}

/* Input */

static int search_at(const struct output *o, double lx, double ly)
{
    double x = lx * o->lo.scale120 / 120, y = ly * o->lo.scale120 / 120;
    return x >= o->field_x && x < o->field_x + o->field_w &&
           y >= o->field_y && y < o->field_y + o->field_h;
}

static int window_at(struct output *o, double lx, double ly, int *on_close)
{
    ensure_layout(o);
    uint32_t s120 = wl_layer_scale(&o->lo);
    double x = lx * s120 / 120.0, y = ly * s120 / 120.0;
    int n = o->nshown, row = text_px(s120 / 120.0);
    int under = row * 2 + row / 2;
    *on_close = 0;
    for (int i = 0; i < n; i++) {
        struct window *w = o->shown[i];
        if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h + under) {
            int cx, cy, r;
            close_button(w, row, &cx, &cy, &r);
            *on_close = r > 0 && (x - cx) * (x - cx) + (y - cy) * (y - cy) <= (double)r * r;
            return i;
        }
    }
    return -1;
}

static void activate(struct window *w)
{
    if (finished || !g.seat) return;
    /* Unmap the exclusive overlay surfaces first so labwc clears
     * seat->focused_layer before handling request_activate. */
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        wl_layer_frame_cancel(&o->lo, o->bufs);
        wl_layer_surface_close(&o->lo);
    }
    /* Only the compositor: this client has no channel to process 1 (as the
     * bar's window list, which activates the same way). */
    if (w->ow.tl.minimized) zwlr_foreign_toplevel_handle_v1_unset_minimized(w->ow.tl.handle);
    zwlr_foreign_toplevel_handle_v1_activate(w->ow.tl.handle, g.seat);
    finished = 1;
}

static struct window *nth_shown(struct output *o, int i)
{
    ensure_layout(o);
    return i >= 0 && i < o->nshown ? o->shown[i] : NULL;
}

static void pointer_hover(void)
{
    struct output *o = pointer_output;
    if (!o) return;
    int on_close, i = window_at(o, ptr.x, ptr.y, &on_close);
    if (i != o->hovered || on_close != o->hover_close) {
        o->hovered = i;
        o->hover_close = on_close;
        if (i >= 0) o->selected = i;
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
    memset(&pressed, 0, sizeof pressed);
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)p;
    (void)time;
    ptr.x = wl_fixed_to_double(x);
    ptr.y = wl_fixed_to_double(y);
    struct output *o = pointer_output;
    if (!o) return;
    wl_layer_keyboard_to(g.outputs, &o->lo);
    if (touched) { /* KDE: the close buttons only under the pointer again */
        touched = 0;
        wl_layer_dirty_all(g.outputs);
    }
    pointer_hover();
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)data;
    (void)p;
    (void)serial;
    (void)time;
    if (finished || (button != BTN_LEFT && button != BTN_MIDDLE)) return;
    struct output *o = pointer_output;
    if (!o || !o->lo.layer || ptr.x < 0 || ptr.y < 0 || ptr.x >= o->lo.w || ptr.y >= o->lo.h) {
        if (pressed.button == button) memset(&pressed, 0, sizeof pressed);
        return;
    }
    int on_search = search_at(o, ptr.x, ptr.y), on_close = 0;
    int i = on_search ? -1 : window_at(o, ptr.x, ptr.y, &on_close);
    struct window *w = nth_shown(o, i);
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (pressed.button) return;
        wl_layer_keyboard_to(g.outputs, &o->lo);
        pressed.button = button;
        pressed.output = o;
        pressed.win = w;
        pressed.on_close = on_close;
        pressed.on_search = on_search;
        return;
    }
    if (pressed.button != button) return;
    int same = pressed.output == o && pressed.win == w && pressed.on_search == on_search &&
               (button == BTN_MIDDLE || pressed.on_close == on_close);
    memset(&pressed, 0, sizeof pressed);
    if (!same || on_search) return;
    if (!w) {
        if (button == BTN_LEFT) finished = 1; /* a click on nothing */
    } else if (button == BTN_MIDDLE || on_close) {
        zwlr_foreign_toplevel_handle_v1_close(w->ow.tl.handle);
    } else {
        activate(w);
    }
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = wl_layer_pointer_enter, .leave = wl_layer_pointer_leave, .motion = pointer_motion, .button = pointer_button,
    .axis = wl_noop_pointer_axis,
};

static void touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *s,
                       int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)t;
    (void)serial;
    (void)time;
    struct output *o = (struct output *)wl_layer_output_of(g.outputs, s);
    if (finished || touching.id >= 0 || !o || !o->lo.layer) return; /* one finger at a time */
    wl_layer_keyboard_to(g.outputs, &o->lo);
    touched = 1;
    touching.id = id;
    touching.o = o;
    touching.x0 = touching.x = wl_fixed_to_double(x);
    touching.y0 = touching.y = wl_fixed_to_double(y);
    touching.on_search = search_at(o, touching.x, touching.y);
    touching.on_close = 0;
    touching.win = touching.on_search ? NULL : nth_shown(o, window_at(o, touching.x, touching.y, &touching.on_close));
    touching.dragging = 0;
    o->hovered = -1;
    wl_layer_dirty_all(g.outputs); /* the close buttons */
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)t;
    (void)time;
    if (id != touching.id) return;
    touching.x = wl_fixed_to_double(x);
    touching.y = wl_fixed_to_double(y);
    if (!touching.dragging && touching.win &&
        hypot(touching.x - touching.x0, touching.y - touching.y0) > DRAG_START) {
        touching.dragging = 1;
    }
    if (touching.dragging) touching.o->lo.dirty = 1;
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
    (void)data;
    (void)t;
    (void)serial;
    (void)time;
    if (id != touching.id) return;
    struct window *w = touching.win;
    if (touching.dragging) {
        if (w && down_progress() > 0.6) zwlr_foreign_toplevel_handle_v1_close(w->ow.tl.handle);
    } else if (!w) {
        if (!touching.on_search) finished = 1; /* a tap on nothing */
    } else if (touching.on_close) {
        zwlr_foreign_toplevel_handle_v1_close(w->ow.tl.handle);
    } else {
        activate(w);
    }
    touching.o->lo.dirty = 1; /* the window dragged back in its place */
    touching.id = -1;
    touching.dragging = 0;
}

static void touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }

static void touch_cancel(void *data, struct wl_touch *t)
{
    (void)data;
    (void)t;
    touching.id = -1;
    touching.dragging = 0;
    wl_layer_dirty_all(g.outputs);
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = touch_up, .motion = touch_motion, .frame = touch_frame, .cancel = touch_cancel,
};

#ifdef OVERVIEW_TEST
/* Tests only (no virtual touch screen in wlroots): touch from standard
 * input, a line each, logical pixels: "down WxH X Y" (on the screen W by H
 * logical pixels large), "motion X Y", "up". 0 at its end. */
static int test_touch(void)
{
    static char buf[512];
    static size_t len;
    ssize_t got = read(0, buf + len, sizeof buf - 1 - len);
    if (got <= 0) return 0;
    len += (size_t)got;
    buf[len] = '\0';
    char *line = buf, *end;
    while ((end = strchr(line, '\n')) != NULL) {
        unsigned w, h;
        double x, y;
        *end = '\0';
        if (sscanf(line, "down %ux%u %lf %lf", &w, &h, &x, &y) == 4) {
            struct output *o = OUTPUTS;
            while (o && (o->lo.w != w || o->lo.h != h)) o = OUT_NEXT(o);
            if (o) touch_down(NULL, NULL, 0, 0, o->lo.surf, 1, wl_fixed_from_double(x), wl_fixed_from_double(y));
        } else if (sscanf(line, "motion %lf %lf", &x, &y) == 2) {
            touch_motion(NULL, NULL, 0, 1, wl_fixed_from_double(x), wl_fixed_from_double(y));
        } else if (strcmp(line, "up") == 0) {
            touch_up(NULL, NULL, 0, 0, 1);
        }
        line = end + 1;
    }
    len = strlen(line);
    memmove(buf, line, len + 1);
    return 1;
}
#endif

/* The window that way from the selected one ((dx, dy) the direction): the
 * nearest whose centre lies that way, nearness along it counting less than
 * across it. None selected: the first. */
static int select_toward(struct output *o, int dx, int dy)
{
    ensure_layout(o);
    struct window **list = o->shown;
    int n = o->nshown, pick;
    if (n == 0) return -1;
    if (o->selected < 0 || o->selected >= n) return 0;
    struct window *from = list[o->selected];
    double fx = from->x + from->w / 2.0, fy = from->y + from->h / 2.0, best = 1e18;
    pick = o->selected;
    for (int i = 0; i < n; i++) {
        double x = list[i]->x + list[i]->w / 2.0 - fx, y = list[i]->y + list[i]->h / 2.0 - fy;
        double along = x * dx + y * dy, across = fabs(x * dy) + fabs(y * dx);
        if (i != o->selected && along > 0 && along + 2 * across < best) {
            best = along + 2 * across;
            pick = i;
        }
    }
    return pick;
}

static void key_pressed(struct output *o, xkb_keysym_t sym, const char *utf8)
{
    ensure_layout(o);
    struct window **list = o->shown;
    int n = o->nshown;
    int sel = o->selected;
    switch (sym) {
    case XKB_KEY_Escape:
        if (search[0]) {
            search[0] = '\0';
            invalidate_layouts();
        } else {
            finished = 1;
        }
        return;
    case XKB_KEY_space:
        if (search[0]) goto text;
        /* KDE: Space activates while the windows, not the search, have the keys. */
        /* fall through */
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        if (o->selected >= 0 && o->selected < n) activate(list[o->selected]);
        else if (n == 1) activate(list[0]);
        return;
    case XKB_KEY_Left: sel = select_toward(o, -1, 0); break;
    case XKB_KEY_Right: sel = select_toward(o, 1, 0); break;
    case XKB_KEY_Up: sel = select_toward(o, 0, -1); break;
    case XKB_KEY_Down: sel = select_toward(o, 0, 1); break;
    case XKB_KEY_Home: sel = n ? 0 : -1; break;
    case XKB_KEY_End: sel = n - 1; break;
    case XKB_KEY_BackSpace:
        if (search[0]) {
            size_t len = strlen(search);
            while (len > 1 && (search[len - 1] & 0xC0) == 0x80) len--; /* a whole character */
            search[len - 1] = '\0';
            o->selected = -1;
            invalidate_layouts();
        }
        return;
    default:
    text:
        if ((unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7F && strlen(search) + strlen(utf8) < sizeof search) {
            strcat(search, utf8);
            o->selected = -1;
            invalidate_layouts();
        }
        return;
    }
    if (sel != o->selected) {
        o->selected = sel;
        o->lo.dirty = 1;
    }
}

/* A key on the keyboard (wl-client.c's listener keeps xkb's keymap and modifiers). */
static void kb_key(uint32_t sym, int mods, const char *utf8)
{
    if (key_action(keys_sym_to_key(sym, 0, mods), mods) == ACT_QUIT ||
        (sym == XKB_KEY_Tab && mods == KEYS_META)) {
        finished = 1;
        return;
    }
    struct output *o = OUTPUTS;
    for (struct output *e = OUTPUTS; e; e = OUT_NEXT(e)) {
        if (e->lo.keyboard) o = e;
    }
    if (!finished && o && o->lo.layer) key_pressed(o, sym, utf8);
}

static struct wl_xkb_keyboard kbd = { .xkb = &xkb, .on_key = kb_key, .text = 1 };

/* Setup */

static void on_stop(int sig)
{
    (void)sig;
    stopping = 1;
}

/* One running already: it is ended (not with --show), and this ends too
 * (run again, it closes). None: this one runs (not with --hide), its pid
 * written down. --show and --hide are KWin's gestures' ways: swiped up, it
 * shows; down, it closes. */
static int toggle(const char *how)
{
    int show = how && strcmp(how, "--show") == 0, hide = how && strcmp(how, "--hide") == 0;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char comm[64], path[64];
    long long pid;
    snprintf(pid_path, sizeof pid_path, "%s/locachy-overview.pid", runtime && runtime[0] ? runtime : "/tmp");
    if (base_read_ll(pid_path, &pid) == 0 && pid > 0 && pid <= INT_MAX && pid != getpid()) {
        snprintf(path, sizeof path, "/proc/%lld/comm", pid);
        if (base_read_line(path, comm, sizeof comm) > 0 && strcmp(comm, "locachy-overvie") == 0) {
            if (!show) kill((pid_t)pid, SIGTERM);
            return 1;
        }
    }
    if (hide) return 1;
    FILE *f = fopen(pid_path, "w");
    if (f) {
        fprintf(f, "%d\n", getpid());
        fclose(f);
    }
    return 0;
}

static int overview_ready(struct wl_overlay_globals *globals, void *arg)
{
    (void)globals; (void)arg;
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        if (o->lo.bg.px) blur(&o->lo.bg);
        o->selected = o->hovered = -1;
    }
    invalidate_layouts();
    return 0;
}

static struct wl_layer_output *overview_focus(struct wl_overlay_globals *globals, void *arg)
{
    (void)arg;
    struct wl_output *focus = NULL;
    for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w)) {
        if (w->ow.tl.activated && w->ow.tl.noutputs) focus = w->ow.tl.outputs[0];
    }
    for (struct wl_layer_output *o = globals->outputs; focus && o; o = o->next) {
        if (o->wl == focus) return o;
    }
    return globals->outputs;
}

#ifdef OVERVIEW_TEST
static int test_input = 1;

static void overview_events(const struct pollfd *extra, void *arg)
{
    (void)arg;
    if (extra->revents & (POLLIN | POLLHUP)) test_input = test_touch();
}
#endif

static int overview_tick(struct wl_overlay_globals *globals, void *arg, double *deadline, struct pollfd *extra)
{
    (void)globals; (void)arg; (void)extra;
    if (stopping) return 1;
    double now = uptime(); /* the runner's absolute deadlines use CLOCK_BOOTTIME */
    for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w)) {
        struct wl_capture *c = &w->ow.cap;
        if (!c->session || c->frame || c->next_at <= 0) continue;
        if (now >= c->next_at) {
            /* Wait until the window's output has presented its previous frame. */
            int busy = 0;
            for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
                if (window_on(w, o) && o->lo.frame_cb) busy = 1;
            }
            if (!busy) {
                c->next_at = 0;
                wl_capture_next_frame(c);
            }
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
    (void)globals; (void)arg;
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        wl_layer_frame_cancel(&o->lo, o->bufs);
        wl_image_free(&o->veiled);
    }
    for (struct window *w = FIRST_WIN; w; w = WIN_NEXT(w)) wl_image_free(&w->scaled);
}

int main(int argc, char **argv)
{
    if (toggle(argc > 1 ? argv[1] : NULL)) return 0;
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    g = (struct wl_overlay_globals){ .seat_devices = &seat_dev, .windows = &windows, .configured = configured,
                                     .scaled = scaled, .finished = &finished };
    windows.ops = &win_ops;
    seat_dev = (struct wl_seat_devices){ .pointer_listener = &pointer_listener, .on_pointer_lost = ptr.reset,
        .keyboard_listener = &wl_xkb_keyboard_listener, .keyboard_data = &kbd, .touch_listener = &touch_listener };
    xkb.ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    const struct wl_overlay_spec spec = {
        .name = "locachy-overview", .required = WL_OVERLAY_SHM | WL_OVERLAY_WINDOWS,
        .optional = WL_OVERLAY_LISTED | WL_OVERLAY_WINDOW_SOURCES | WL_OVERLAY_OUTPUT_SOURCES |
            WL_OVERLAY_COPIER | WL_OVERLAY_SCALE | WL_OVERLAY_VIEWPORTER,
        /* Keep the top-left pixel on locachy-bar so the next push closes us. */
        .flags = WL_OVERLAY_LIVE_CAPTURE | WL_OVERLAY_THEME | WL_OVERLAY_INPUT_CORNER_HOLE,
        .capture_ms = 500, .capture = &capture_ops, .output_size = sizeof(struct output),
        .pointer = &ptr, .ready = overview_ready, .focus = overview_focus, .tick = overview_tick,
        .draw = draw, .cleanup = overview_cleanup,
#ifdef OVERVIEW_TEST
        .events = overview_events,
#endif
    };
    int r = wl_overlay_run(&g, &spec, NULL);
    unlink(pid_path);
    return r < 0 ? 1 : r;
}
