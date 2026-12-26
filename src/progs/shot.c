/*
 * locachy-shot (/usr/local/bin): the shared display's screenshot tool,
 * modelled after KDE Spectacle.
 *
 * Modes and options (matching Spectacle):
 *   (none), -g, --gui               Interactive Rectangular Region & HUD overlay
 *   -r, --region                    Interactive Rectangular Region selection
 *   -f, --fullscreen                Capture entire desktop (all outputs stitched)
 *   -m, --current                   Capture current screen (focused output)
 *   -a, --activewindow              Capture currently active window
 *   -u, --windowundercursor         Capture window under cursor (click in UI, or
 *                                   active window in -b background mode)
 *   -b, --background                Save immediately without showing UI and exit
 *   -c, --copy-image                With -b: the image to the clipboard (image/png),
 *                                   not saved, unless -o is also given
 *   -C, --copy-path                 With -b: saved, and its path to the clipboard
 *   -n, --nonotify                  Accepted for Spectacle CLI compatibility
 *   -o, --output FILE               Save PNG to FILE instead of default path
 *
 * Default save path:
 *   ~/Pictures/Screenshots/Screenshot_YYYYMMDD_HHMMSS.png (owned by uid 1000,
 *   with _1, _2 collision suffixes if taken).
 *
 * Interactive overlay (zwlr_layer_shell_v1 OVERLAY, exclusive keyboard):
 *   - Frozen screen capture darkened outside the selection (VEIL) and full
 *     brightness inside the selection.
 *   - Drag anywhere to select a rectangular region; drag inside to move it;
 *     drag any of the 8 handles (4 corners + 4 midpoints) to resize it.
 *   - Shows a pixel size badge (WxH (X, Y)) next to the selection, and a
 *     magnifier loupe with crosshair and pixel coordinates while dragging a
 *     corner or edge.
 *   - Annotation tools drawn onto the capture:
 *       1: Arrow   2: Rectangle   3: Freehand/Pen   4: Highlighter   5: Number
 *       Ctrl+Z / u: Undo last annotation
 *   - Toolbar (draw_hud) & keyboard actions:
 *       Enter / double-click inside selection / Ctrl+C / [ Copy ]: the image
 *         to the clipboard & exit (with nothing selected: the whole desktop)
 *       Ctrl+S / [ Save ]: saved to the default path & exit
 *       v / [ Open in view ]: saved & opened in view via open_in_home
 *       F: Full Screen   M: Current Screen   A: Active Window   W: Pick Window
 *       Escape (also q / right-click): leaves Pick Window, deselects the
 *         tool, clears the selection, or exits, in that order as applicable.
 *   A failed copy or save keeps the overlay, said in the toolbar.
 *   While a drag or an annotation stroke lasts there is no toolbar (as in
 *   Spectacle), so it never catches the pointer or covers the selection.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <linux/input.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef SHOT_TEST
#include <poll.h>
#include <unistd.h>
#endif
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "base.h"
#include "clipboard.h"
#include "file-io.h"
#include "monitor-layout.h"
#include "png-write.h"
#include "wl-capture.h"
#include "wl-client.h"
#include "wl-layer.h"
#include "wl-output.h"
#include "wl-xkb.h"

#define TEXT       theme_argb(THEME_FG, 0xFFFCFCFCu)
#define DIM_TEXT   theme_argb(THEME_DIM, 0xFFA0A8B0u)
#define HIGHLIGHT  theme_argb(THEME_ACCENT, 0xFF3DAEE9u)
#define HUD_BG     theme_argb(THEME_PANEL, 0xE6202326u)
#define BTN_BG     theme_argb(THEME_CONTROL, 0xFF31363Bu)
#define BTN_HOVER  theme_argb(THEME_SELECTION, 0xFF4D545Eu)

/* The capture veil and the saved annotation pixels are not UI colors. */
#define VEIL       0xB3202326u
#define ANNO_RED   0xFFDA4453u
#define ANNO_YEL   0x80FDBC4Bu
#define ANNO_TEXT  0xFFFCFCFCu
#define HANDLE_R   5
/* Touch dimensions are in logical pixels. */
#define TOUCH_HANDLE_R      9
#define TOUCH_HANDLE_HIT_R 24
#define TOUCH_SLOP          6
#define MAX_ANNOS  256
#define MAX_PTS    2048
#define MAX_HITS   32

enum mode {
    MODE_GUI,
    MODE_REGION,
    MODE_FULLSCREEN,
    MODE_CURRENT,
    MODE_ACTIVEWIN,
    MODE_UNDERCURSOR,
};

enum tool {
    TOOL_NONE = 0,
    TOOL_ARROW = 1,
    TOOL_RECT = 2,
    TOOL_PEN = 3,
    TOOL_HILITE = 4,
    TOOL_NUMBER = 5,
};

enum drag_kind {
    DRAG_NONE = 0,
    DRAG_NEW,
    DRAG_MOVE,
    DRAG_NW, DRAG_N, DRAG_NE,
    DRAG_E,  DRAG_SE, DRAG_S,
    DRAG_SW, DRAG_W,
    DRAG_ANNO, DRAG_HUD,
};

enum hit_id { HIT_ESCAPE, HIT_COPY, HIT_SAVE, HIT_VIEW, HIT_CANCEL };

/* HUD order and keyboard bindings share the same command ids. Esc has no
 * button: the Cancel button leaves immediately, but Esc clears in stages. */
static const struct shot_command {
    const char *label;
    int key;
    enum key_action action, alternate;
    enum mode mode;
    enum tool tool;
    int row_break;
} commands[] = {
    [HIT_ESCAPE] = { .action = ACT_CANCEL },
    [HIT_COPY] = { N_("Copy"), '\n', ACT_COPY, .row_break = 1 },
    [HIT_SAVE] = { N_("Save"), .action = ACT_SAVE, .alternate = ACT_SAVE_AS },
    /* TRANSLATORS: view is the document viewer program; keep its name. */
    [HIT_VIEW] = { N_("Open in view"), 'v' },
    [HIT_CANCEL] = { N_("Cancel"), .action = ACT_QUIT },
    { N_("Rectangular region"), 'r', .mode = MODE_REGION, .row_break = 1 },
    { N_("Full screen"), 'f', .mode = MODE_FULLSCREEN },
    { N_("Current screen"), 'm', .mode = MODE_CURRENT },
    { N_("Active window"), 'a', .mode = MODE_ACTIVEWIN },
    { N_("Window under cursor"), 'w', .mode = MODE_UNDERCURSOR },
    { N_("Arrow"), '1', .tool = TOOL_ARROW, .row_break = 1 },
    { N_("Rectangle"), '2', .tool = TOOL_RECT },
    { N_("Freehand"), '3', .tool = TOOL_PEN },
    { N_("Highlighter"), '4', .tool = TOOL_HILITE },
    { N_("Number"), '5', .tool = TOOL_NUMBER },
    { N_("Undo"), .action = ACT_UNDO },
};

struct hit {
    int id;
    int x, y, w, h; /* in buffer pixels */
};

struct output {
    struct wl_layer_output lo; /* first: wl-layer.c's view of it */
    int lx, ly, lw, lh;       /* layout geometry from output management or configure */
    struct wl_image scaled;  /* captured output image scaled to drawn WxH */
    struct hit hits[MAX_HITS];
    int nhits, hovered_hit;
    int hud_y, touch_handles; /* top of the HUD in buffer pixels; last drawn handle style */
};

struct pt {
    int x, y;
};

/* -1 and +1 mark the selection edges moved by each handle; 0 is the midpoint. */
static const struct pt handle_edges[DRAG_ANNO + 1] = {
    [DRAG_NW] = { -1, -1 }, [DRAG_N] = { 0, -1 }, [DRAG_NE] = { 1, -1 }, [DRAG_E] = { 1, 0 },
    [DRAG_SE] = { 1, 1 }, [DRAG_S] = { 0, 1 }, [DRAG_SW] = { -1, 1 }, [DRAG_W] = { -1, 0 },
};

struct annotation {
    enum tool type;
    struct output *out;
    struct wl_overlay_window *win; /* NULL for screen annotations */
    int x0, y0, x1, y1; /* buffer pixels, relative to the window if any */
    int num;
    struct pt *pts;
    int npts;
};

static struct wl_overlay_globals g;
static struct wl_heads inventory;
static struct wl_seat_devices seat_dev;
static struct wl_cursor_state cursor;
static struct wl_xkb_state xkb;

#define OUTPUTS ((struct output *)g.outputs)
static struct wl_toplevel_list windows;
static void pointer_reset(void);
static void pointer_motion(struct wl_layer_pointer *lp, uint32_t time);
static void pointer_button(struct wl_layer_pointer *lp, uint32_t serial, uint32_t time, uint32_t button, uint32_t state);
static const char *const cursor_names[] = { "crosshair", "left_ptr", "default", NULL };
static struct wl_layer_pointer ptr = { .g = &g, .cursor = &cursor, .cursor_names = cursor_names,
    .reset = pointer_reset, .motion = pointer_motion, .button = pointer_button };
#define pointer_output ((struct output *)ptr.out)
static int finished, exit_code;
static struct {
    enum mode mode;
    int background, copy_image, copy_path;
    const char *output;
} request;

enum finish { FINISH_COPY, FINISH_SAVE, FINISH_VIEW };
static char status_msg[96]; /* a failed copy or save, in the toolbar */

static struct {
    enum mode mode;
    struct output *out;
    struct wl_overlay_window *window; /* if set, export the window's image */
    int has_rect, x, y, w, h;          /* selection in output buffer pixels */
} target;
static struct {
    enum drag_kind kind;
    struct pt start, current;
    int moved, x, y, w, h; /* original selection for move/resize */
    struct { uint32_t ms; int valid; double x, y; } click;
    struct hit button; /* touch keeps the originally pressed bounds */
} gesture;

/* Annotations */
static enum tool active_tool = TOOL_NONE;
static struct annotation annos[MAX_ANNOS];
static int nannos;
static int next_badge_num = 1;

static void buffer_size(const struct output *o, int *w, int *h)
{
    uint32_t s120 = wl_layer_scale(&o->lo);
    *w = wl_scale_pixels((int)o->lo.w, s120);
    *h = wl_scale_pixels((int)o->lo.h, s120);
    if (*w <= 0) *w = o->lo.bg.w > 0 ? o->lo.bg.w : 1280;
    if (*h <= 0) *h = o->lo.bg.h > 0 ? o->lo.bg.h : 720;
}

static void draw_thick_line(uint32_t *px, int W, int H, int x0, int y0, int x1, int y1, int rad, uint32_t argb)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        for (int oy = -rad; oy <= rad; oy++) {
            int y = y0 + oy;
            if (y < 0 || y >= H) continue;
            for (int ox = -rad; ox <= rad; ox++) {
                int x = x0 + ox;
                if (x >= 0 && x < W && ox * ox + oy * oy <= rad * rad + 1)
                    px[y * W + x] = argb_blend(px[y * W + x], argb);
            }
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

enum { IMAGE_BLANK = 1u << 0, IMAGE_RESIZE_FOR_PAINT = 1u << 1 };

/* Return the original when no resize or paint is needed, otherwise use
 * caller-owned scratch. Only the preview allows a blank capture. */
static const struct wl_image *image_with_annotations(const struct wl_image *src, struct wl_image *scratch,
        int w, int h, const struct output *o, const struct wl_overlay_window *win, unsigned flags)
{
    int first = 0;
    while (o && first < nannos && (annos[first].out != o || annos[first].win != win)) first++;
    int paint = o && first < nannos;
    if (src->px) {
        if (!paint && ((flags & IMAGE_RESIZE_FOR_PAINT) || (src->w == w && src->h == h))) return src;
        if (wl_image_resize(src, scratch, w, h, WL_IMAGE_NEAREST) < 0) return NULL;
    } else {
        if (!(flags & IMAGE_BLANK) || w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / sizeof *scratch->px / (size_t)h) return NULL;
        *scratch = (struct wl_image){ .px = calloc((size_t)w * h, sizeof *scratch->px), .w = w, .h = h };
        if (!scratch->px) return NULL;
    }
    if (!paint) return scratch;
    uint32_t *px = scratch->px;
    int W = w, H = h;
    uint32_t s120 = wl_layer_scale(&o->lo);
    double sx = win ? (double)W / target.w : 1, sy = win ? (double)H / target.h : 1;
    double scale = fmin(sx, sy);
    int row = text_px(s120 / 120.0 * scale), cw = row / 2, ch = row;
    const struct panel_font *bold = panel_font(row, 1);
    panel_font_size(bold, &cw, &ch);
    int rad = (int)lround((s120 >= 180 ? 3 : 2) * scale);

    for (int i = first; i < nannos; i++) {
        const struct annotation *a = &annos[i];
        if (a->out != o || a->win != win) continue;
        int x0 = (int)lround(a->x0 * sx), y0 = (int)lround(a->y0 * sy);
        int x1 = (int)lround(a->x1 * sx), y1 = (int)lround(a->y1 * sy);
        switch (a->type) {
        case TOOL_ARROW: {
            draw_thick_line(px, W, H, x0, y0, x1, y1, rad, ANNO_RED);
            double dx = x1 - x0, dy = y1 - y0;
            if (hypot(dx, dy) < 1.0) break;
            double angle = atan2(dy, dx), head = fmax(14.0, rad * 7.0);
            for (int side = -1; side <= 1; side += 2) {
                double theta = angle + side * 0.45;
                int ax = (int)(x1 - head * cos(theta)), ay = (int)(y1 - head * sin(theta));
                draw_thick_line(px, W, H, x1, y1, ax, ay, rad, ANNO_RED);
            }
            break;
        }
        case TOOL_PEN:
            if (a->npts == 1) {
                int x = (int)lround(a->pts[0].x * sx), y = (int)lround(a->pts[0].y * sy);
                /* An odd square at full radius has a single integer centre. */
                wl_draw_round_rect(px, W, H, x - rad, y - rad, 2 * rad + 1, 2 * rad + 1, rad, 0, ANNO_RED);
            }
            for (int k = 1; k < a->npts; k++) {
                draw_thick_line(px, W, H, (int)lround(a->pts[k - 1].x * sx),
                                (int)lround(a->pts[k - 1].y * sy),
                                (int)lround(a->pts[k].x * sx), (int)lround(a->pts[k].y * sy), rad, ANNO_RED);
            }
            break;
        case TOOL_RECT:
        case TOOL_HILITE: {
            int rx = x0 < x1 ? x0 : x1, ry = y0 < y1 ? y0 : y1;
            int rw = abs(x1 - x0) + 1, rh = abs(y1 - y0) + 1;
            int hilite = a->type == TOOL_HILITE;
            if (hilite && rh < row / 2) {
                ry -= (row / 2 - rh) / 2;
                rh = row / 2;
            }
            wl_draw_round_rect(px, W, H, rx, ry, rw, rh, 0, hilite ? 0 : rad * 2, hilite ? ANNO_YEL : ANNO_RED);
            break;
        }
        case TOOL_NUMBER: {
            int r = row * 2 / 3;
            wl_draw_round_rect(px, W, H, x0 - r - 1, y0 - r - 1, 2 * r + 3, 2 * r + 3, r + 1, 0, 0xFFFFFFFFu);
            wl_draw_round_rect(px, W, H, x0 - r, y0 - r, 2 * r + 1, 2 * r + 1, r, 0, ANNO_RED);
            char num[16];
            snprintf(num, sizeof num, "%d", a->num);
            int tw = panel_text_width(num, bold);
            wl_draw_text_over(px, W, H, x0 - tw / 2, y0 - ch / 2, num, ANNO_TEXT, bold, ch, INT_MAX);
            break;
        }
        default:
            break;
        }
    }
    return scratch;
}

/* Capture via ext-image-copy-capture-v1 (wl-capture.c): one frame each. */

/* Capture finishes before mapping; the initial layer configure requests the draw. */
static const struct wl_capture_ops capture_ops = { .tag = "locachy-shot" };

/* Windows: wl-toplevel.c's listeners keep them; shot keeps every window it
 * was given (a picture of each, taken once). */

static void win_new(struct wl_toplevel *t)
{
    /* Windows announced during the initial capture were not in its batch. */
    ((struct wl_overlay_window *)t)->cap.done = 1;
}

static const struct wl_toplevel_ops win_ops = {
    .elem_size = sizeof(struct wl_overlay_window), .keep_closed = 1, .on_new = win_new,
};

/* arg, when supplied by a capture action, also receives the active window. */
static struct wl_layer_output *focused_output(struct wl_overlay_globals *globals, void *arg)
{
    struct wl_overlay_window **active = arg;
    if (ptr.out && !active) return ptr.out;
    struct wl_toplevel *w = windows.first;
    while (w && !w->activated) w = w->next;
    if (!w) w = windows.first;
    if (active) *active = (struct wl_overlay_window *)w;
    if (ptr.out) return ptr.out;
    for (struct wl_layer_output *o = globals->outputs; o; o = o->next)
        if (o->keyboard) return o;
    for (struct wl_layer_output *o = globals->outputs; w && w->noutputs && o; o = o->next)
        if (o->wl == w->outputs[0]) return o;
    return globals->outputs;
}

/* Stitch the captured outputs; wlr-output-management supplies fractional layout when available. */
static int stitch_fullscreen(struct wl_image *out)
{
    int64_t min_x = INT64_MAX, min_y = INT64_MAX, max_x = INT64_MIN, max_y = INT64_MIN;
    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next) {
        if (!o->lo.bg.px) continue;
        const struct wl_output_snapshot *snap = &o->lo.watch.snapshot;
        o->lx = snap->x;
        o->ly = snap->y;
        o->lw = o->lh = 0;
        if (snap->valid)
            monitor_logical_size(snap->w, snap->h, snap->scale > 0 ? snap->scale : 1, snap->transform, &o->lw, &o->lh);
        for (struct wl_head *h = inventory.first; h; h = h->next) {
            if (!h->enabled || !h->name[0] || strcmp(snap->name, h->name)) continue;
            o->lx = h->x;
            o->ly = h->y;
            if (h->scale > 0) {
                o->lw = (int)(o->lo.bg.w / h->scale + 0.5);
                o->lh = (int)(o->lo.bg.h / h->scale + 0.5);
            }
            break;
        }
        if (o->lw <= 0) o->lw = o->lo.bg.w;
        if (o->lh <= 0) o->lh = o->lo.bg.h;
        int64_t right = (int64_t)o->lx + o->lw, bottom = (int64_t)o->ly + o->lh;
        if (o->lx < min_x) min_x = o->lx;
        if (o->ly < min_y) min_y = o->ly;
        if (right > max_x) max_x = right;
        if (bottom > max_y) max_y = bottom;
    }
    if (min_x >= max_x || min_y >= max_y) return -1;
    int64_t width = max_x - min_x, height = max_y - min_y;
    if (width > INT_MAX || height > INT_MAX || (size_t)width > SIZE_MAX / sizeof(uint32_t) / (size_t)height) return -1;
    int W = (int)width, H = (int)height;
    size_t pixels = (size_t)W * H;
    uint32_t *px = malloc(pixels * sizeof *px);
    if (!px) return -1;
    for (size_t i = 0; i < pixels; i++) px[i] = 0xFF000000u;

    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next) {
        if (!o->lo.bg.px) continue;
        int w, h;
        buffer_size(o, &w, &h);
        struct wl_image annotated = { 0 };
        const struct wl_image *src = image_with_annotations(&o->lo.bg, &annotated, w, h, o, NULL, IMAGE_RESIZE_FOR_PAINT);
        if (!src) { free(px); return -1; }
        const struct wl_blit blit = { .sw = src->w, .sh = src->h, .dx = o->lx - min_x, .dy = o->ly - min_y,
            .dw = o->lw, .dh = o->lh, .alpha = 255 };
        int r = wl_image_blit(src, px, W, H, W, &blit);
        wl_image_free(&annotated);
        if (r < 0) { free(px); return -1; }
    }
    out->px = px;
    out->w = W;
    out->h = H;
    return 0;
}

static int export_shot(enum finish how, char *saved_path, size_t size)
{
    struct wl_image exp = { 0 };
    int built = -1;
    if (!((!request.background && target.mode == MODE_UNDERCURSOR) ||
          (target.has_rect && (target.w <= 0 || target.h <= 0 || !target.out)))) {
        if (target.window && target.has_rect && target.window->img.px) {
            const struct wl_image *img = &target.window->img;
            struct wl_image annotated = { 0 };
            const struct wl_image *src = image_with_annotations(img, &annotated, target.w, target.h, target.out, target.window,
                                                               IMAGE_RESIZE_FOR_PAINT);
            built = src ? wl_image_resize(src, &exp, img->w, img->h, WL_IMAGE_NEAREST) : -1;
            wl_image_free(&annotated);
        } else if (target.has_rect) {
            int W, H;
            buffer_size(target.out, &W, &H);
            int x0 = target.x < 0 ? 0 : target.x, y0 = target.y < 0 ? 0 : target.y;
            int x1 = target.x + target.w > W ? W : target.x + target.w;
            int y1 = target.y + target.h > H ? H : target.y + target.h;
            int cw = x1 - x0, ch = y1 - y0;
            struct wl_image full = { 0 };
            const struct wl_image *src = cw > 0 && ch > 0
                ? image_with_annotations(&target.out->lo.bg, &full, W, H, target.out, NULL, 0) : NULL;
            if (src) {
                if ((size_t)cw <= SIZE_MAX / sizeof *exp.px / (size_t)ch)
                    exp = (struct wl_image){ .px = malloc((size_t)cw * ch * sizeof *exp.px), .w = cw, .h = ch };
                const struct wl_blit blit = { .sx = x0, .sy = y0, .sw = cw, .sh = ch, .dw = cw, .dh = ch, .alpha = 255 };
                built = wl_image_blit(src, exp.px, cw, ch, cw, &blit);
                wl_image_free(&full);
                if (built < 0) wl_image_free(&exp);
            }
        } else {
            const struct wl_image *src = NULL;
            struct output *o = NULL;
            enum mode mode = request.background ? request.mode : target.mode;
            if (mode == MODE_ACTIVEWIN || mode == MODE_UNDERCURSOR) {
                struct wl_overlay_window *w;
                focused_output(&g, &w);
                if (w) src = &w->img;
            } else if (mode == MODE_CURRENT) {
                o = (struct output *)focused_output(&g, NULL);
                if (o) src = &o->lo.bg;
            }
            if (!src || !src->px) built = stitch_fullscreen(&exp);
            else {
                const struct wl_image *im = image_with_annotations(src, &exp, src->w, src->h, o, NULL, 0);
                built = !im ? -1 : im == &exp ? 0 : wl_image_resize(im, &exp, im->w, im->h, WL_IMAGE_NEAREST);
            }
        }
    }
    if (built < 0 || exp.w <= 0 || exp.h <= 0 || !exp.px) {
        free(exp.px);
        say("locachy-shot: nothing captured to %s", how == FINISH_COPY ? "copy" : "save");
        return -1;
    }
    int r;
    if (how == FINISH_COPY) {
        r = base_screenshot_copy_rgb(exp.px, exp.w, exp.w, exp.h);
        if (r == 0) {
            int pub = clipboard_published_wayland();
            if (pub != CLIPBOARD_OK) {
                r = -1;
                say("locachy-shot: clipboard did not publish the image to Wayland: %s", clipboard_error(pub));
            }
        } else say("locachy-shot: could not copy the image to the clipboard");
    } else {
        saved_path[0] = '\0';
        r = base_screenshot_save_rgb(request.output, exp.px, exp.w, exp.w, exp.h, saved_path, size);
        if (r < 0) say("locachy-shot: cannot open %s: %s",
                       request.output && *request.output ? request.output : saved_path, strerror(errno));
        else if (request.copy_path) clipboard_set(0, saved_path, strlen(saved_path));
    }
    wl_image_free(&exp);
    return r;
}

/* Copy (Enter, double-click, Ctrl+C), Save (Ctrl+S) or open in view (v).
 * What fails stays on the screen, said in the toolbar, to be tried again. */
static void finish_with(enum finish how)
{
    char path[PATH_MAX];
    if (export_shot(how, path, sizeof path) < 0) {
        snprintf(status_msg, sizeof status_msg, "%s",
                 how == FINISH_COPY ? _("Could not copy to the clipboard") : _("Could not save the file"));
        wl_layer_dirty_all(g.outputs);
        return;
    }
    if (how == FINISH_VIEW) open_in_home("view", path);
    exit_code = 0;
    finished = 1;
}

/* Mode switching inside the interactive HUD */

static void select_capture(struct output *o, struct wl_overlay_window *w)
{
    if (!o || (w && !w->img.px)) return;
    int W, H;
    buffer_size(o, &W, &H);
    target.window = w;
    target.mode = w ? MODE_ACTIVEWIN : MODE_CURRENT;
    target.out = o;
    target.has_rect = 1;
    target.w = w && w->img.w < W ? w->img.w : W;
    target.h = w && w->img.h < H ? w->img.h : H;
    target.x = (W - target.w) / 2;
    target.y = (H - target.h) / 2;
}

static void end_gesture(int click)
{
    gesture.kind = DRAG_NONE;
    gesture.click.valid = click;
    wl_layer_dirty_all(g.outputs); /* a drag may have hidden the HUD */
}

static void set_target(enum mode mode)
{
    target.mode = mode;
    target.window = NULL;
    if (mode == MODE_CURRENT || mode == MODE_ACTIVEWIN) {
        struct wl_overlay_window *w = NULL;
        struct output *o = (struct output *)focused_output(&g, mode == MODE_ACTIVEWIN ? &w : NULL);
        if (mode == MODE_CURRENT || w) select_capture(o, w);
    } else if (mode != MODE_REGION) target.has_rect = 0;
}

static void configured(struct wl_layer_output *lo, int resized)
{
    (void)resized;
    if (!target.has_rect && (target.mode == MODE_CURRENT || target.mode == MODE_ACTIVEWIN) && lo == focused_output(&g, NULL)) {
        set_target(target.mode);
        end_gesture(0);
    }
}

static struct pt handle_center(enum drag_kind handle)
{
    struct pt edge = handle_edges[handle];
    return (struct pt){ target.x + (edge.x < 0 ? 0 : edge.x ? target.w : target.w / 2),
                        target.y + (edge.y < 0 ? 0 : edge.y ? target.h : target.h / 2) };
}

/* The toolbar, like Spectacle's floating one: the actions, the capture modes,
 * the annotation tools and the keys, each group from a new row. Every item is
 * measured first; a row that does not fit the screen wraps, and the panel is
 * as wide as its widest row, so nothing is drawn outside it. Under the
 * selection, else over it, else inside it away from the handles;
 * with no selection, at the bottom of the screen. */
struct hud_item {
    const char *label;
    int id; /* HIT_*; 0: text */
    int active, strong, row_break;
    int x, y, w;
};

/* The window protocols do not expose desktop positions. Count eligible
 * windows, then use the same grid for painting and hit testing. */
static struct wl_overlay_window *window_picker(struct output *o, int bx, int by, uint32_t *px,
                                               const struct panel_font *font, int ch)
{
    int W, H, area_h = o->hud_y, n = 0, cols = 0, rows = 0;
    if (area_h <= 0) return NULL;
    buffer_size(o, &W, &H);
    int gap = ch > 4 ? ch / 4 : 1;
    for (int layout = 0; layout < 2; layout++) {
        int i = 0;
        for (struct wl_overlay_window *w = (struct wl_overlay_window *)windows.first; w; w = (struct wl_overlay_window *)w->tl.next) {
            if (!w->img.px) continue;
            int j = 0;
            while (j < w->tl.noutputs && w->tl.outputs[j] != o->lo.wl) j++;
            if (j == w->tl.noutputs) continue;
            if (!layout) { n++; continue; }
            int col = i % cols, row = i++ / cols;
            int x = col * W / cols + gap, y = row * area_h / rows + gap;
            int cw = (col + 1) * W / cols - gap - x, rh = (row + 1) * area_h / rows - gap - y;
            if (cw <= 0 || rh <= ch) continue;
            if (!px) {
                if (bx >= x && bx < x + cw && by >= y && by < y + rh) return w;
                continue;
            }
            wl_draw_round_rect(px, W, H, x, y, cw, rh, 0, 0, HUD_BG);
            double scale = fmin((double)cw / w->img.w, (double)(rh - ch) / w->img.h);
            int tw = (int)fmax(1, w->img.w * scale), th = (int)fmax(1, w->img.h * scale);
            const struct wl_blit blit = { .sw = w->img.w, .sh = w->img.h,
                .dx = x + (cw - tw) / 2, .dy = y + (rh - ch - th) / 2,
                .dw = tw, .dh = th, .alpha = 255 };
            wl_image_blit(&w->img, px, W, H, W, &blit);
            char title[160];
            panel_text_fit(title, sizeof title, w->tl.title[0] ? w->tl.title : w->tl.app_id, cw - 2 * gap, font);
            wl_draw_text_over(px, W, H, x + gap, y + rh - ch, title, TEXT, font, ch, cw - 2 * gap);
            wl_draw_round_rect(px, W, H, x, y, cw, rh, 0, 1, HIGHLIGHT);
        }
        if (layout || !n) break;
        cols = (int)ceil(sqrt((double)n * W / area_h));
        if (cols > n) cols = n;
        rows = (n + cols - 1) / cols;
    }
    return NULL;
}

static void draw(struct wl_layer_output *lo, void *arg)
{
    struct output *o = (struct output *)lo;
    (void)arg;
    o->nhits = 0;
    uint32_t s120 = wl_layer_scale(&o->lo);
    int W, H;
    buffer_size(o, &W, &H);
    int row = text_px(s120 / 120.0), cw = row / 2, ch = row;
    const struct panel_font *font = panel_font(row, 0), *bold = panel_font(row, 1);
    panel_font_size(font, &cw, &ch);
    int line = s120 >= 180 ? 3 : 2;

    const struct wl_image *bg = &o->lo.bg;
    if (bg->px && (bg->w != W || bg->h != H) && wl_image_resize(bg, &o->scaled, W, H, WL_IMAGE_NEAREST) == 0)
        bg = &o->scaled;

    struct wl_shm_frame frame;
    const struct wl_shm_frame_spec spec = { .shm = g.shm, .surface = lo->surf, .viewport = lo->viewport,
        .logical_w = (int)lo->w, .logical_h = (int)lo->h, .w = W, .h = H,
        .format = WL_SHM_FORMAT_XRGB8888, .label = "locachy-shot" };
    int acquired = wl_shm_frame_begin(&frame, &spec, NULL);
    if (acquired < 0) say("%s: no %dx%d overlay buffer: %s", spec.label, W, H, strerror(errno));
    if (acquired) return;
    uint32_t *px = frame.px;
    o->touch_handles = ptr.touch;

    /* Base image with annotations */
    struct wl_image annotated = { 0 };
    const struct wl_image *src = image_with_annotations(bg, &annotated, W, H, o, NULL, IMAGE_BLANK);

    /* Darkened veil everywhere outside the selection; none with the whole
     * desktop chosen (Full screen), every screen outlined instead */
    int whole = target.mode == MODE_FULLSCREEN && !target.has_rect;
    for (size_t i = 0; i < frame.size / sizeof *px; i++) {
        uint32_t base = src ? src->px[i] : 0xFF000000u;
        px[i] = whole ? base | 0xFF000000u : argb_blend(base | 0xFF000000u, VEIL);
    }
    if (whole) wl_draw_round_rect(px, W, H, 0, 0, W, H, 0, 2 * line, HIGHLIGHT);

    /* Bright selection region */
    if (target.has_rect && target.out == o && target.w > 0 && target.h > 0) {
        if (target.window && target.window->img.px) {
            struct wl_image wsc = { 0 };
            const struct wl_image *win = image_with_annotations(&target.window->img, &wsc, target.w, target.h, o, target.window, 0);
            if (win) {
                const struct wl_blit blit = { .sw = target.w, .sh = target.h, .dx = target.x, .dy = target.y,
                    .dw = target.w, .dh = target.h, .alpha = 255 };
                wl_image_blit(win, px, W, H, W, &blit);
            }
            wl_image_free(&wsc);
        } else if (src) {
            const struct wl_blit blit = { .sw = W, .sh = H, .dw = W, .dh = H, .alpha = 255,
                .flags = WL_BLIT_CLIP, .clip_x = target.x, .clip_y = target.y, .clip_w = target.w, .clip_h = target.h };
            wl_image_blit(src, px, W, H, W, &blit);
        }

        /* Selection border and 8 resize handles */
        wl_draw_round_rect(px, W, H, target.x - line, target.y - line, target.w + 2 * line, target.h + 2 * line, 0, line, HIGHLIGHT);
        int hr = ptr.touch ? wl_scale_pixels(TOUCH_HANDLE_R, s120) : HANDLE_R * (s120 >= 180 ? 2 : 1);
        for (enum drag_kind i = DRAG_NW; active_tool == TOOL_NONE && i <= DRAG_W; i++) {
            struct pt p = handle_center(i);
            wl_draw_round_rect(px, W, H, p.x - hr - 1, p.y - hr - 1, 2 * hr + 3, 2 * hr + 3,
                               hr + 1, 0, theme_argb(THEME_BG, 0xFFFFFFFFu));
            wl_draw_round_rect(px, W, H, p.x - hr, p.y - hr, 2 * hr + 1, 2 * hr + 1, hr, 0, HIGHLIGHT);
        }

        /* Pixel size badge: WxH (X, Y) */
        char badge[96];
        snprintf(badge, sizeof badge, "%dx%d (%d, %d)", target.w, target.h, target.x, target.y);
        int pad = ch / 3;
        int bw = panel_text_width(badge, bold) + 2 * pad, bh = ch + ch / 3;
        int bx = target.x, by = target.y - bh - 6;
        if (by < 4) by = target.y + target.h + 6;
        if (by + bh > H - 4) by = target.y + 4;
        if (bx + bw > W - 4) bx = W - bw - 4;
        if (bx < 4) bx = 4;
        wl_draw_round_rect(px, W, H, bx, by, bw, bh, ch / 4, 0, HUD_BG);
        wl_draw_text_over(px, W, H, bx + pad, by + ch / 6, badge, TEXT, bold, ch, INT_MAX);
    }

    /* Magnifier loupe while dragging a new selection or resizing handles */
    if (src && src->px && target.out == o && pointer_output == o &&
        (gesture.kind == DRAG_NEW || ((!ptr.touch || gesture.moved) && gesture.kind >= DRAG_NW && gesture.kind <= DRAG_W))) {
        int cells = 9, zoom = 6, box = cells * zoom, cx = gesture.current.x, cy = gesture.current.y;
        int lx = cx + 24, ly = cy + 24;
        if (lx + box + 8 > W) lx = cx - box - 24;
        if (ptr.touch) {
            ly = cy - box - ch - 36;
            if (ly < 8) ly = cy + 24;
        } else if (ly + box + ch + 16 > H) ly = cy - box - ch - 24;
        if (lx < 4) lx = 4;
        if (ly < 4) ly = 4;
        wl_draw_round_rect(px, W, H, lx - 2, ly - 2, box + 4, box + ch + 8, 4, 0, HUD_BG);
        for (int gy = 0; gy < cells; gy++)
            for (int gx = 0; gx < cells; gx++) {
                int sx = cx + (gx - cells / 2), sy = cy + (gy - cells / 2);
                uint32_t col = sx >= 0 && sx < src->w && sy >= 0 && sy < src->h ? src->px[sy * src->w + sx] : 0xFF000000u;
                wl_draw_round_rect(px, W, H, lx + gx * zoom, ly + gy * zoom, zoom, zoom, 0, 0, col);
            }
        int mid = (cells / 2) * zoom;
        wl_draw_round_rect(px, W, H, lx + mid, ly, zoom, box, 0, 1, HIGHLIGHT);
        wl_draw_round_rect(px, W, H, lx, ly + mid, box, zoom, 0, 1, HIGHLIGHT);
        wl_draw_round_rect(px, W, H, lx - 2, ly - 2, box + 4, box + 4, 2, 2, TEXT);
        char coord[64];
        snprintf(coord, sizeof coord, "(%d, %d)", cx, cy);
        wl_draw_text_over(px, W, H, lx + (box - panel_text_width(coord, font)) / 2, ly + box + 2, coord, TEXT, font, ch, INT_MAX);
    }
    wl_image_free(&annotated);

    if (gesture.kind == DRAG_NONE || gesture.kind == DRAG_HUD) {
        enum { PICK = 1, SELECTED = 2, REGION = 4 };
        static const struct { const char *label; int group, row_break; } hints[] = {
            { N_("Click a window to capture it"), PICK, 1 },
            /* TRANSLATORS: Enter is the key; keep it. */
            { N_("Enter or double-click: copy"), SELECTED, 1 },
            /* TRANSLATORS: Ctrl+S and v are keys; keep them. */
            { N_("Ctrl+S: save   v: view   1..5: tools   Ctrl+Z: undo"), SELECTED, 0 },
            { N_("Drag the handles: resize"), SELECTED, 0 },
            /* TRANSLATORS: Esc is the key; keep it. */
            { N_("Esc: clear"), SELECTED, 0 },
            { N_("Drag: select a region"), REGION, 1 },
            /* TRANSLATORS: Enter and r/f/m/a/w are keys; keep them. */
            { N_("Enter: copy desktop   r/f/m/a/w: mode"), REGION, 0 },
            /* TRANSLATORS: Esc is the key; keep it. */
            { N_("Esc: cancel"), PICK | REGION, 0 },
        };
        int visible = target.mode == MODE_UNDERCURSOR ? PICK : target.has_rect ? SELECTED : REGION;
        enum mode active_mode = target.window ? MODE_ACTIVEWIN : visible == PICK ? MODE_UNDERCURSOR : whole ? MODE_FULLSCREEN :
                                target.mode == MODE_CURRENT ? (target.has_rect ? MODE_CURRENT : MODE_GUI) : MODE_REGION;
        struct hud_item it[sizeof commands / sizeof *commands + sizeof hints / sizeof *hints];
        int n = 0;
        for (int id = HIT_COPY; id < (int)(sizeof commands / sizeof *commands); id++) {
            const struct shot_command *c = &commands[id];
            it[n++] = (struct hud_item){ .label = _(c->label), .id = id, .strong = id == HIT_COPY,
                .active = (c->tool && c->tool == active_tool) || (c->mode && c->mode == active_mode), .row_break = c->row_break };
        }
        if (status_msg[0]) it[n++] = (struct hud_item){ .label = status_msg, .row_break = 1 };
        for (size_t i = 0; i < sizeof hints / sizeof *hints; i++)
            if (hints[i].group & visible)
                it[n++] = (struct hud_item){ .label = _(hints[i].label), .row_break = hints[i].row_break && !status_msg[0] };
        int pad = ch / 2, gap = ch / 3, item_h = ch + ch / 2, margin = row / 2;
        int maxw = W - 2 * margin - 2 * pad;
        if (maxw < 4 * ch) maxw = 4 * ch;
        int x = 0, y = 0, used = 0, widest = 0;
        for (int i = 0; i < n; i++) {
            const struct panel_font *f = it[i].strong ? bold : font;
            int w = panel_text_width(it[i].label, f) + (it[i].id ? 2 * pad : 0);
            int space = it[i].id ? gap : 2 * ch;
            if (w > maxw) w = maxw;
            if (used && (it[i].row_break || x + space + w > maxw)) { y += item_h + gap; x = used = 0; }
            if (used) x += space;
            it[i].x = x; it[i].y = y; it[i].w = w;
            x += w; used = 1;
            if (x > widest) widest = x;
        }
        int pw = widest + 2 * pad, ph = y + item_h + 2 * pad, px0, py0;
        if (target.has_rect && target.out == o) {
            /* Leave room for a finger before its first touch, without moving the HUD on down. */
            int clearance = wl_scale_pixels(TOUCH_HANDLE_HIT_R, s120) + 1;
            if (clearance < margin) clearance = margin;
            int below = target.y + target.h + clearance, above = target.y - clearance - ph;
            int inset = target.h - ph - clearance;
            if (inset < clearance) inset = (target.h - ph) / 2;
            py0 = below + ph <= H - margin ? below : above >= margin ? above : target.y + inset;
            px0 = target.x + target.w / 2 - pw / 2;
        } else { px0 = (W - pw) / 2; py0 = H - ph - row; }
        /* On an output smaller than the HUD, its top-left (title, buttons) stays shown. */
        px0 = base_clamp(px0, margin, W - margin - pw > margin ? W - margin - pw : margin);
        py0 = base_clamp(py0, margin, H - margin - ph > margin ? H - margin - ph : margin);
        o->hud_y = py0;
        wl_draw_round_rect(px, W, H, px0, py0, pw, ph, ch / 3, 0, HUD_BG);
        wl_draw_round_rect(px, W, H, px0, py0, pw, ph, ch / 3, 1, HIGHLIGHT);
        for (int i = 0; i < n; i++) {
            int bx = px0 + pad + it[i].x, by = py0 + pad + it[i].y;
            const struct panel_font *f = it[i].strong ? bold : font;
            if (!it[i].id) {
                uint32_t fg = it[i].label == status_msg ? theme_argb(THEME_ERROR, 0xFFDA4453u) : DIM_TEXT;
                wl_draw_text_over(px, W, H, bx, by + ch / 4, it[i].label, fg, f, ch, it[i].w);
                continue;
            }
            int pressed = gesture.kind == DRAG_HUD && pointer_output == o && gesture.button.id == it[i].id;
            uint32_t bg = pressed ? BTN_HOVER : it[i].active ? HIGHLIGHT : o->hovered_hit == it[i].id ? BTN_HOVER : BTN_BG;
            uint32_t fg = it[i].active && !pressed ? theme_argb(THEME_ON_ACCENT, 0xFF000000u) : TEXT;
            wl_draw_round_rect(px, W, H, bx, by, it[i].w, item_h, ch / 4, 0, bg);
            wl_draw_text_over(px, W, H, bx + pad, by + ch / 4, it[i].label, fg, f, ch, it[i].w - 2 * pad);
            if (o->nhits < MAX_HITS)
                o->hits[o->nhits++] = (struct hit){ .id = it[i].id, .x = bx, .y = by, .w = it[i].w, .h = item_h };
        }
    }
    if (target.mode == MODE_UNDERCURSOR) window_picker(o, 0, 0, px, font, ch);

    wl_shm_frame_end(&frame, NULL);
    lo->dirty = 0;
#ifdef SHOT_TEST
    const struct hit *copy = NULL, *cancel = NULL;
    for (int i = 0; i < o->nhits; i++) {
        if (o->hits[i].id == HIT_COPY) copy = &o->hits[i];
        if (o->hits[i].id == HIT_CANCEL) cancel = &o->hits[i];
    }
    if (copy && cancel) {
        int selected = target.has_rect && target.out == o;
        double sc = 120.0 / s120;
        printf("frame %ux%u %dx%d %.3f %.3f %.3f %.3f\n", lo->w, lo->h,
               selected ? target.w : 0, selected ? target.h : 0,
               (copy->x + copy->w / 2) * sc, (copy->y + copy->h / 2) * sc,
               (cancel->x + cancel->w / 2) * sc, (cancel->y + cancel->h / 2) * sc);
        fflush(stdout);
    }
#endif
}

/* Input handling */

static const struct hit *hud_hit(const struct output *o, int x, int y)
{
    for (int i = 0; i < o->nhits; i++) {
        const struct hit *h = &o->hits[i];
        if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) return h;
    }
    return NULL;
}

static void cancel_stage(void)
{
    if (target.mode == MODE_UNDERCURSOR) set_target(MODE_REGION);
    else if (active_tool != TOOL_NONE) active_tool = TOOL_NONE;
    else if (target.has_rect || target.mode == MODE_FULLSCREEN) {
        target.has_rect = 0;
        set_target(MODE_REGION);
    } else {
        exit_code = 1;
        finished = 1;
    }
    end_gesture(0);
}

/* Match HUD ids, shared list actions, or unmodified mode/tool shortcuts. */
static void dispatch_action(int id, enum key_action action, int shortcut)
{
    int hud = id > 0, count = sizeof commands / sizeof *commands;
    if (!hud) {
        for (id = 0; id < count; id++) {
            const struct shot_command *c = &commands[id];
            if ((action && (action == c->action || action == c->alternate)) || (shortcut && shortcut == c->key)) break;
        }
    }
    if (id >= count) return;
    const struct shot_command *c = &commands[id];
    if (c->mode) {
        if (hud && c->mode == MODE_REGION) active_tool = TOOL_NONE;
        set_target(c->mode);
        end_gesture(0);
    } else if (c->tool) {
        active_tool = active_tool == c->tool ? TOOL_NONE : c->tool;
        wl_layer_dirty_all(g.outputs);
    } else if (id == HIT_COPY || id == HIT_SAVE || id == HIT_VIEW) {
        finish_with(id == HIT_COPY ? FINISH_COPY : id == HIT_SAVE ? FINISH_SAVE : FINISH_VIEW);
    } else if (c->action == ACT_UNDO && nannos > 0) {
        struct annotation *a = &annos[--nannos];
        if (a->type == TOOL_NUMBER && next_badge_num > 1) next_badge_num--;
        free(a->pts);
        if (gesture.kind == DRAG_ANNO) end_gesture(0);
        else wl_layer_dirty_all(g.outputs);
    } else if (id == HIT_CANCEL) {
        exit_code = 1;
        finished = 1;
    } else if (id == HIT_ESCAPE) {
        cancel_stage();
    }
}

static void pointer_reset(void)
{
    if (pointer_output && pointer_output->hovered_hit) {
        pointer_output->hovered_hit = 0;
        pointer_output->lo.dirty = 1;
    }
    if (target.has_rect && target.out && target.out->touch_handles != ptr.touch) target.out->lo.dirty = 1;
    ptr.out = NULL;
    if (gesture.kind != DRAG_NONE) end_gesture(0);
    else gesture.click.valid = 0;
}

static void touch_lost(void)
{
    ptr.touch_active = ptr.touch = 0;
    pointer_reset();
}

static void pointer_motion(struct wl_layer_pointer *lp, uint32_t time)
{
    (void)time;
    struct output *o = (struct output *)lp->out;
    if (!o) return;
    double sc = wl_layer_scale(&o->lo) / 120.0;
    if (target.has_rect && target.out && target.out->touch_handles != lp->touch) target.out->lo.dirty = 1;
    if (gesture.kind == DRAG_HUD) {
        const struct hit *h = &gesture.button;
        double x = lp->x * sc, y = lp->y * sc, slop = TOUCH_SLOP * sc;
        if (h->id && (!lp->touch || x < h->x - slop || x >= h->x + h->w + slop ||
                      y < h->y - slop || y >= h->y + h->h + slop)) {
            gesture.button.id = 0; /* sliding off disarms this press until the next down */
            o->lo.dirty = 1;
        }
        return;
    }

    const struct hit *h = !lp->touch && gesture.kind == DRAG_NONE ?
                          hud_hit(o, (int)floor(lp->x * sc), (int)floor(lp->y * sc)) : NULL;
    int hover = h ? h->id : 0;
    if (hover != o->hovered_hit) {
        o->hovered_hit = hover;
        o->lo.dirty = 1;
    }
    if (gesture.kind == DRAG_NONE) return;
    int bx = (int)lround(lp->x * sc), by = (int)lround(lp->y * sc);
    int W, H;
    buffer_size(o, &W, &H);
    gesture.current = (struct pt){ bx, by };

    if (gesture.kind == DRAG_ANNO && nannos > 0) {
        struct annotation *a = &annos[nannos - 1];
        if (a->out != o) return;
        int x = bx < 0 ? 0 : bx >= W ? W - 1 : bx;
        int y = by < 0 ? 0 : by >= H ? H - 1 : by;
        a->x1 = x - (a->win ? target.x : 0);
        a->y1 = y - (a->win ? target.y : 0);
        if (a->pts && a->npts < MAX_PTS) {
            a->pts[a->npts++] = (struct pt){ a->x1, a->y1 };
        }
        a->out->lo.dirty = 1;
        return;
    }

    if (target.out != o) return;
    if (lp->touch && !gesture.moved && gesture.kind != DRAG_NEW &&
        hypot(lp->x - gesture.click.x, lp->y - gesture.click.y) < TOUCH_SLOP) return;
    gesture.moved |= bx != gesture.start.x || by != gesture.start.y;

    int dx = bx - gesture.start.x, dy = by - gesture.start.y;
    if (gesture.kind == DRAG_MOVE) {
        int nx = gesture.x + dx, ny = gesture.y + dy;
        if (nx < 0) nx = 0;
        if (ny < 0) ny = 0;
        target.x = nx > W - target.w ? W - target.w : nx;
        target.y = ny > H - target.h ? H - target.h : ny;
    } else {
        int x0 = gesture.start.x, y0 = gesture.start.y, x1 = bx, y1 = by;
        if (gesture.kind != DRAG_NEW) {
            struct pt edge = handle_edges[gesture.kind];
            x0 = gesture.x + (edge.x < 0 ? dx : 0);
            x1 = gesture.x + gesture.w + (edge.x > 0 ? dx : 0);
            y0 = gesture.y + (edge.y < 0 ? dy : 0);
            y1 = gesture.y + gesture.h + (edge.y > 0 ? dy : 0);
        }
        x0 = base_clamp(x0, 0, W);
        x1 = base_clamp(x1, 0, W);
        y0 = base_clamp(y0, 0, H);
        y1 = base_clamp(y1, 0, H);
        target.x = x0 < x1 ? x0 : x1;
        target.y = y0 < y1 ? y0 : y1;
        target.w = abs(x1 - x0);
        target.h = abs(y1 - y0);
        if (gesture.kind == DRAG_NEW) {
            target.has_rect = target.w > 0 && target.h > 0;
        } else {
            if (target.w == 0) { target.w = 1; if (target.x == W) target.x--; }
            if (target.h == 0) { target.h = 1; if (target.y == H) target.y--; }
            if (target.w != gesture.w || target.h != gesture.h || target.x != gesture.x || target.y != gesture.y)
                set_target(MODE_REGION); /* resizing a captured window turns it into a region */
        }
    }
    o->lo.dirty = 1;
}

static void pointer_button(struct wl_layer_pointer *lp, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
    (void)serial;
    struct output *o = (struct output *)lp->out;
    if (target.has_rect && target.out && target.out->touch_handles != lp->touch) target.out->lo.dirty = 1;
    if (lp->touch && o) {
        for (struct output *p = OUTPUTS; p; p = (struct output *)p->lo.next) {
            if (!p->hovered_hit) continue;
            p->hovered_hit = 0;
            p->lo.dirty = 1;
        }
    }
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) {
        if (button == BTN_LEFT && gesture.kind == DRAG_HUD) {
            if (lp->touch_active) return;
            int id = lp->touch && o ? gesture.button.id : 0;
            end_gesture(0);
            if (id) dispatch_action(id, ACT_NONE, 0);
        } else if (button == BTN_LEFT && gesture.kind != DRAG_NONE) {
            end_gesture(gesture.kind == DRAG_MOVE && !gesture.moved && o && o == target.out &&
                        lp->x >= 0 && lp->y >= 0 && lp->x < o->lo.w && lp->y < o->lo.h);
            gesture.click.ms = time;
        }
        return;
    }
    if (finished || !o || gesture.kind != DRAG_NONE || lp->x < 0 || lp->y < 0 || lp->x >= o->lo.w || lp->y >= o->lo.h) return;
    wl_layer_keyboard_to(g.outputs, &o->lo);
    uint32_t s120 = wl_layer_scale(&o->lo);
    double sc = s120 / 120.0;
    int bx = (int)lround(lp->x * sc), by = (int)lround(lp->y * sc);
    gesture.current = (struct pt){ bx, by };

    int hx = (int)floor(lp->x * sc), hy = (int)floor(lp->y * sc);
    const struct hit *hit = hud_hit(o, hx, hy);
    if (hit) {
        gesture.click.valid = 0;
        if (button == BTN_LEFT) {
            if (lp->touch) {
                gesture.kind = DRAG_HUD;
                gesture.button = *hit;
                o->lo.dirty = 1;
            } else dispatch_action(hit->id, ACT_NONE, 0);
        }
        return;
    }
    if (button == BTN_RIGHT) {
        cancel_stage();
        return;
    }
    if (button != BTN_LEFT) return;

    if (target.mode == MODE_UNDERCURSOR) {
        int row = text_px(sc), cw = row / 2, ch = row;
        panel_font_size(panel_font(row, 0), &cw, &ch);
        struct wl_overlay_window *w = window_picker(o, hx, hy, NULL, NULL, ch);
        if (w) {
            select_capture(o, w);
            end_gesture(0);
        }
        return;
    }

    int inside = target.has_rect && target.out == o && bx >= target.x && bx < target.x + target.w && by >= target.y && by < target.y + target.h;
    /* Annotation tool active */
    if (active_tool != TOOL_NONE) {
        gesture.click.valid = 0;
        if (nannos >= MAX_ANNOS || (target.window && !inside)) return;
        struct annotation *a = &annos[nannos++];
        memset(a, 0, sizeof *a);
        a->type = active_tool;
        a->out = o;
        a->win = target.window;
        a->x0 = a->x1 = bx - (a->win ? target.x : 0);
        a->y0 = a->y1 = by - (a->win ? target.y : 0);
        if (active_tool == TOOL_NUMBER) {
            a->num = next_badge_num++;
            o->lo.dirty = 1;
            return;
        }
        if (active_tool == TOOL_PEN) {
            a->pts = malloc(MAX_PTS * sizeof *a->pts);
            if (a->pts) a->pts[a->npts++] = (struct pt){ a->x0, a->y0 };
        }
        gesture.kind = DRAG_ANNO;
        wl_layer_dirty_all(g.outputs); /* the toolbars leave every screen during the stroke */
        return;
    }

    /* On small boxes the handle hit circles can cover the whole selection.
     * Reserve a patch at the centre without making any edge a move target. */
    int slop = lp->touch ? wl_scale_pixels(TOUCH_SLOP, s120) : 0;
    int move_centre = lp->touch && inside &&
        abs(bx - (target.x + target.w / 2)) <= base_clamp(target.w / 4, 0, slop) &&
        abs(by - (target.y + target.h / 2)) <= base_clamp(target.h / 4, 0, slop);
    enum drag_kind handle = DRAG_NONE;
    if (target.has_rect && target.out == o && !move_centre) {
        int r = lp->touch ? wl_scale_pixels(TOUCH_HANDLE_HIT_R, s120) : (HANDLE_R + 4) * (s120 >= 180 ? 2 : 1);
        int64_t best_d2 = (int64_t)r * r + 1;
        for (enum drag_kind i = DRAG_NW; i <= DRAG_W; i++) {
            struct pt p = handle_center(i);
            int64_t dx = (int64_t)bx - p.x, dy = (int64_t)by - p.y, d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                handle = i;
                best_d2 = d2;
            }
        }
    }
    int copy = inside && handle == DRAG_NONE && gesture.click.valid && time - gesture.click.ms < 350 &&
               hypot(lp->x - gesture.click.x, lp->y - gesture.click.y) < (lp->touch ? 24 : 10);
    gesture.click.valid = 0;
    if (copy) {
        finish_with(FINISH_COPY);
        return;
    }
    gesture.click.x = lp->x;
    gesture.click.y = lp->y;
    gesture.moved = 0;
    gesture.start = gesture.current;

    if (handle != DRAG_NONE || inside) {
        gesture.kind = handle != DRAG_NONE ? handle : DRAG_MOVE;
        gesture.x = target.x;
        gesture.y = target.y;
        gesture.w = target.w;
        gesture.h = target.h;
    } else {
        target.out = o;
        target.has_rect = 0;
        set_target(MODE_REGION);
        gesture.kind = DRAG_NEW;
    }
    wl_layer_dirty_all(g.outputs);
}

/* The shared list keys include q as Esc. Only plain letters and digits
 * act as shortcuts here, never with Ctrl, Alt or Super. */
static void kb_key(uint32_t sym, int mods, const char *utf8)
{
    (void)utf8;
    int key = keys_sym_to_key(sym, 0, mods);
    if (!key && sym < 0x80) key = (int)sym;
    if (key == K_INS || (key == 27 && sym < 0x80)) return; /* no Insert or Ctrl+[ binding */
    int shortcut = mods & (KEYS_CTRL | KEYS_ALT | KEYS_META) ? 0 : key;
    if (shortcut >= 'A' && shortcut <= 'Z') shortcut += 'a' - 'A';
    dispatch_action(0, key_list_action(key, mods), shortcut);
}

static struct wl_xkb_keyboard kbd = { .xkb = &xkb, .on_key = kb_key };

/* Registry & main loop */

static int shot_global(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    return wl_heads_bind(&inventory, r, name, iface, version);
}

static int shot_ready(struct wl_overlay_globals *globals, void *arg)
{
    (void)globals; (void)arg;
    if (request.background) {
        char path[PATH_MAX];
        return export_shot(request.copy_image && !request.output ? FINISH_COPY : FINISH_SAVE, path, sizeof path) < 0;
    }
    return 0;
}

static void shot_cleanup(struct wl_overlay_globals *globals, void *arg)
{
    (void)globals; (void)arg;
    for (struct output *o = OUTPUTS; o; o = (struct output *)o->lo.next) wl_image_free(&o->scaled);
}

#ifdef SHOT_TEST
static int test_input = 1;

/* wlroots has no virtual touch device. Send test events through the same
 * listener as a touchscreen, on the real overlay surfaces. */
static int shot_test_line(const char *line, size_t len, void *arg)
{
    (void)len; (void)arg;
    unsigned w, h;
    double x, y;
    uint32_t time = (uint32_t)base_monotonic_ms();
    const struct wl_touch_listener *touch = &wl_layer_touch_listener;
    if (sscanf(line, "down %ux%u %lf %lf", &w, &h, &x, &y) == 4) {
        struct wl_layer_output *o = g.outputs;
        while (o && (o->w != w || o->h != h)) o = o->next;
        if (o) touch->down(&ptr, NULL, 0, time, o->surf, 1, wl_fixed_from_double(x), wl_fixed_from_double(y));
    } else if (sscanf(line, "motion %lf %lf", &x, &y) == 2) {
        touch->motion(&ptr, NULL, time, 1, wl_fixed_from_double(x), wl_fixed_from_double(y));
    } else if (!strcmp(line, "up")) touch->up(&ptr, NULL, 0, time, 1);
    else if (!strcmp(line, "cancel")) touch->cancel(&ptr, NULL);
    return finished;
}

static void shot_test_events(const struct pollfd *extra, void *arg)
{
    (void)arg;
    static char line[128];
    static struct base_lines lines = { .buf = line, .cap = sizeof line,
        .flags = BASE_LINES_LF | BASE_LINES_DROP, .line = shot_test_line };
    char chunk[512];
    ssize_t n = read(extra->fd, chunk, sizeof chunk);
    if (n < 0 && errno == EINTR) return;
    if (n <= 0 || base_lines_feed(&lines, chunk, (size_t)n) != 0) test_input = 0;
}

static int shot_test_tick(struct wl_overlay_globals *globals, void *arg, double *deadline, struct pollfd *extra)
{
    (void)globals; (void)arg; (void)deadline;
    if (test_input) *extra = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
    return 0;
}
#endif

int main(int argc, char **argv)
{
    static const struct { const char *s, *l; enum mode mode; } modes[] = {
        { "-g", "--gui", MODE_GUI }, { "-r", "--region", MODE_REGION },
        { "-f", "--fullscreen", MODE_FULLSCREEN }, { "-m", "--current", MODE_CURRENT },
        { "-a", "--activewindow", MODE_ACTIVEWIN }, { "-u", "--windowundercursor", MODE_UNDERCURSOR },
    };
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        size_t k = 0;
        while (k < sizeof modes / sizeof *modes && strcmp(a, modes[k].s) && strcmp(a, modes[k].l)) k++;
        if (k < sizeof modes / sizeof *modes) request.mode = modes[k].mode;
        else if (!strcmp(a, "-b") || !strcmp(a, "--background")) request.background = 1;
        else if (!strcmp(a, "-n") || !strcmp(a, "--nonotify")) {}
        else if (!strcmp(a, "-c") || !strcmp(a, "--copy-image")) request.copy_image = 1;
        else if (!strcmp(a, "-C") || !strcmp(a, "--copy-path")) request.copy_path = 1;
        else if (!strcmp(a, "-o") || !strcmp(a, "--output")) {
            if (++i >= argc) return 2;
            request.output = argv[i];
        } else if (!strncmp(a, "--output=", 9)) request.output = a + 9;
        else {
            fprintf(stderr, "usage: locachy-shot [-g|-r|-f|-m|-a|-u] [-b [-c|-C]] [-n] [-o FILE]\n");
            return 2;
        }
    }
    if (!request.background) target.mode = request.mode;

    xkb.ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    g = (struct wl_overlay_globals){ .seat_devices = &seat_dev, .windows = &windows, .global = shot_global,
                                     .configured = configured, .finished = &finished };
    windows.ops = &win_ops;
    seat_dev = (struct wl_seat_devices){ .pointer_listener = &wl_layer_pointer_listener, .on_pointer_lost = ptr.reset,
        .keyboard_event = wl_xkb_keyboard_event, .keyboard_data = &kbd,
        .touch_listener = &wl_layer_touch_listener, .on_touch_lost = touch_lost };
    const struct wl_overlay_spec spec = {
        .name = "locachy-shot", .required = WL_OVERLAY_COMPOSITOR | WL_OVERLAY_SHM | WL_OVERLAY_COPIER | WL_OVERLAY_OUTPUTS,
        .optional = WL_OVERLAY_WINDOWS | WL_OVERLAY_LISTED | WL_OVERLAY_WINDOW_SOURCES |
            WL_OVERLAY_OUTPUT_SOURCES | WL_OVERLAY_SCALE | WL_OVERLAY_VIEWPORTER,
        .flags = WL_OVERLAY_STOP_SIGNALS | (request.background ? WL_OVERLAY_CAPTURE_ONLY : WL_OVERLAY_THEME),
        .capture_ms = 600, .capture = &capture_ops, .output_size = sizeof(struct output), .output_version = 4,
        .pointer = &ptr, .ready = shot_ready, .focus = focused_output,
        .draw = draw, .cleanup = shot_cleanup,
#ifdef SHOT_TEST
        .tick = shot_test_tick, .events = shot_test_events,
#endif
    };
    int r = wl_overlay_run(&g, &spec, NULL);
    return r < 0 ? 1 : r ? r : exit_code;
}
