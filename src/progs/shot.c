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
 *       Escape: clears selection (or exits Pick Window) if present; second
 *               Escape (or q / right-click with no selection) cancels and exits.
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
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "base.h"
#include "clipboard.h"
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
    DRAG_ANNO,
};

enum hit_id {
    HIT_MODE_REGION = 1,
    HIT_MODE_FULL,
    HIT_MODE_CURRENT,
    HIT_MODE_ACTIVE,
    HIT_MODE_WINDOW,
    HIT_TOOL_ARROW,
    HIT_TOOL_RECT,
    HIT_TOOL_PEN,
    HIT_TOOL_HILITE,
    HIT_TOOL_NUMBER,
    HIT_UNDO,
    HIT_SAVE,
    HIT_COPY,
    HIT_VIEW,
    HIT_CANCEL,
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
    int hud_x, hud_y, hud_w, hud_h; /* in buffer pixels */
};

/* The screens and windows, linked through their first members (wl-layer.c's, wl-toplevel.c's). */
#define OUT_NEXT(o) ((struct output *)(o)->lo.next)
#define FIRST_WIN ((struct wl_overlay_window *)windows.first)
#define WIN_NEXT(w) ((struct wl_overlay_window *)(w)->tl.next)

struct pt {
    int x, y;
};

struct annotation {
    enum tool type;
    struct output *out;
    struct wl_overlay_window *win; /* NULL for screen annotations */
    int x0, y0, x1, y1; /* buffer pixels, relative to the window if any */
    int num;
    struct pt *pts;
    int npts, cap_pts;
};

static struct wl_overlay_globals g;
static struct wl_heads inventory;
static struct wl_seat_devices seat_dev;
static struct wl_cursor_state cursor;
static struct wl_xkb_state xkb;

#define OUTPUTS ((struct output *)g.outputs)
static struct wl_toplevel_list windows;
static void pointer_reset(void);
static const char *const cursor_names[] = { "crosshair", "left_ptr", "default", NULL };
static struct wl_layer_pointer ptr = { .g = &g, .cursor = &cursor, .cursor_names = cursor_names,
    .reset = pointer_reset };
#define pointer_output ((struct output *)ptr.out)
static uint32_t last_click_ms;
static int last_click_valid;
static double last_click_x, last_click_y;

static volatile sig_atomic_t stopping;
static int finished;
static int exit_code;

static enum mode opt_mode = MODE_GUI;
static int opt_background, opt_copy_image, opt_copy_path;
static const char *opt_output;

enum finish { FINISH_COPY, FINISH_SAVE, FINISH_VIEW };
static char status_msg[96]; /* a failed copy or save, in the toolbar */

/* Selection state (in buffer pixels of sel_out) */
static struct output *sel_out;
static int sel_has;
static int sel_x, sel_y, sel_w, sel_h;
static enum drag_kind drag_state = DRAG_NONE;
static struct output *drag_out;
static int drag_x0, drag_y0, drag_moved;
static int drag_orig_x, drag_orig_y, drag_orig_w, drag_orig_h;
static int cur_bx, cur_by; /* pointer in buffer pixels of active output */

/* Window picker mode ('W' or Window Under Cursor button) */
static int picking_window;
static struct wl_overlay_window *picked_window; /* if set, Save exports this window's image */

/* Annotations */
static enum tool active_tool = TOOL_NONE;
static struct annotation annos[MAX_ANNOS];
static int nannos;
static int next_badge_num = 1;

static int buf_w(const struct output *o)
{
    uint32_t s120 = wl_layer_scale(&o->lo);
    int w = wl_scale_pixels((int)o->lo.w, s120);
    return w > 0 ? w : (o->lo.bg.w > 0 ? o->lo.bg.w : 1280);
}

static int buf_h(const struct output *o)
{
    uint32_t s120 = wl_layer_scale(&o->lo);
    int h = wl_scale_pixels((int)o->lo.h, s120);
    return h > 0 ? h : (o->lo.bg.h > 0 ? o->lo.bg.h : 720);
}

/* Pixels and drawing primitives */

static void put_px(uint32_t *px, int W, int H, int x, int y, uint32_t argb)
{
    if (x >= 0 && x < W && y >= 0 && y < H) {
        px[y * W + x] = argb_blend(px[y * W + x], argb);
    }
}

static void draw_disc(uint32_t *px, int W, int H, int cx, int cy, int r, uint32_t argb)
{
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r * r) {
                put_px(px, W, H, cx + dx, cy + dy, argb);
            }
        }
    }
}

static void draw_thick_line(uint32_t *px, int W, int H, int x0, int y0, int x1, int y1, int rad, uint32_t argb)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        for (int oy = -rad; oy <= rad; oy++) {
            for (int ox = -rad; ox <= rad; ox++) {
                if (ox * ox + oy * oy <= rad * rad + 1) {
                    put_px(px, W, H, x0 + ox, y0 + oy, argb);
                }
            }
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void draw_arrow(uint32_t *px, int W, int H, int x0, int y0, int x1, int y1, int rad, uint32_t argb)
{
    draw_thick_line(px, W, H, x0, y0, x1, y1, rad, argb);
    double dx = x1 - x0, dy = y1 - y0;
    double len = hypot(dx, dy);
    if (len < 1.0) return;
    double angle = atan2(dy, dx);
    double head = fmax(14.0, rad * 7.0);
    double spread = 0.45;
    int ax = (int)(x1 - head * cos(angle - spread));
    int ay = (int)(y1 - head * sin(angle - spread));
    int bx = (int)(x1 - head * cos(angle + spread));
    int by = (int)(y1 - head * sin(angle + spread));
    draw_thick_line(px, W, H, x1, y1, ax, ay, rad, argb);
    draw_thick_line(px, W, H, x1, y1, bx, by, rad, argb);
}

static void render_annotations(uint32_t *px, int W, int H, const struct output *o, const struct wl_overlay_window *win)
{
    uint32_t s120 = o ? wl_layer_scale(&o->lo) : 120;
    /* Compose into the original window capture without resampling its pixels. */
    double sx = win ? (double)W / sel_w : 1, sy = win ? (double)H / sel_h : 1;
    double scale = fmin(sx, sy);
    int row = text_px(s120 / 120.0 * scale), cw = row / 2, ch = row;
    const struct panel_font *bold = panel_font(row, 1);
    panel_font_size(bold, &cw, &ch);
    int rad = (int)lround((s120 >= 180 ? 3 : 2) * scale);

    for (int i = 0; i < nannos; i++) {
        const struct annotation *a = &annos[i];
        if (a->out != o || a->win != win) continue;
        int x0 = (int)lround(a->x0 * sx), y0 = (int)lround(a->y0 * sy);
        int x1 = (int)lround(a->x1 * sx), y1 = (int)lround(a->y1 * sy);
        switch (a->type) {
        case TOOL_ARROW:
            draw_arrow(px, W, H, x0, y0, x1, y1, rad, ANNO_RED);
            break;
        case TOOL_RECT: {
            int rx = x0 < x1 ? x0 : x1, ry = y0 < y1 ? y0 : y1;
            int rw = abs(x1 - x0) + 1, rh = abs(y1 - y0) + 1;
            wl_draw_round_rect(px, W, H, rx, ry, rw, rh, 0, rad * 2, ANNO_RED);
            break;
        }
        case TOOL_PEN:
            if (a->npts == 1) {
                draw_disc(px, W, H, (int)lround(a->pts[0].x * sx),
                          (int)lround(a->pts[0].y * sy), rad, ANNO_RED);
            }
            for (int k = 1; k < a->npts; k++) {
                draw_thick_line(px, W, H, (int)lround(a->pts[k - 1].x * sx),
                                (int)lround(a->pts[k - 1].y * sy),
                                (int)lround(a->pts[k].x * sx), (int)lround(a->pts[k].y * sy), rad, ANNO_RED);
            }
            break;
        case TOOL_HILITE: {
            int rx = x0 < x1 ? x0 : x1, ry = y0 < y1 ? y0 : y1;
            int rw = abs(x1 - x0) + 1, rh = abs(y1 - y0) + 1;
            if (rh < row / 2) {
                ry -= (row / 2 - rh) / 2;
                rh = row / 2;
            }
            wl_draw_round_rect(px, W, H, rx, ry, rw, rh, 0, 0, ANNO_YEL);
            break;
        }
        case TOOL_NUMBER: {
            int r = row * 2 / 3;
            draw_disc(px, W, H, x0, y0, r + 1, 0xFFFFFFFFu);
            draw_disc(px, W, H, x0, y0, r, ANNO_RED);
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
}

/* PNG writing and user (uid 1000) file ownership */

static void chown_user(const char *path)
{
    struct passwd *pw = getpwuid(1000);
    if (pw) {
        if (chown(path, pw->pw_uid, pw->pw_gid) < 0) {
            /* ignore if unprivileged */
        }
    }
}

static void mkdir_p_user(const char *dir)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) == 0) chown_user(tmp);
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) == 0) chown_user(tmp);
}

static int default_shot_path(char *out, size_t size)
{
    struct passwd *pw = getpwuid(1000);
    const char *home = pw && pw->pw_dir && pw->pw_dir[0] ? pw->pw_dir : getenv("HOME");
    if (!home || !home[0]) home = "/tmp";

    char dir[512];
    snprintf(dir, sizeof dir, "%.480s/Pictures/Screenshots", home);
    mkdir_p_user(dir);

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", &tm);

    for (int suf = 0; suf < 1000; suf++) {
        int n = suf == 0 ? snprintf(out, size, "%s/Screenshot_%s.png", dir, stamp) :
                           snprintf(out, size, "%s/Screenshot_%s_%d.png", dir, stamp, suf);
        if (n < 0 || (size_t)n >= size) return -1;
        if (access(out, F_OK) != 0) return 0;
    }
    return -1;
}

/* The image as PNG into fp, which is closed (also finalizes open_memstream). */
static int write_png(FILE *fp, const uint32_t *px, int w, int h)
{
    int r = base_png_write_rgb(fp, px, (size_t)w, (uint32_t)w, (uint32_t)h, -1);
    return fclose(fp) == 0 ? r : -1;
}

static int write_png_file(const char *path, const uint32_t *px, int w, int h)
{
    if (w <= 0 || h <= 0 || !px) return -1;
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        mkdir_p_user(dir);
    }
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        say("locachy-shot: cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    if (write_png(fp, px, w, h) < 0) return -1;
    chmod(path, 0644);
    chown_user(path);
    return 0;
}

/* The image as image/png in the host clipboard (Spectacle's Copy). */
static int copy_png(const uint32_t *px, int w, int h)
{
    if (w <= 0 || h <= 0 || !px) return -1;
    char *data = NULL;
    size_t size = 0;
    FILE *fp = open_memstream(&data, &size);
    if (!fp) return -1;
    int r = write_png(fp, px, w, h) == 0 && clipboard_set_png(data, size) == CLIPBOARD_OK ? 0 : -1;
    if (r < 0) say("locachy-shot: could not copy the image to the clipboard");
    free(data);
    return r;
}

/* Capture via ext-image-copy-capture-v1 (wl-capture.c): one frame each. */

static void captured(struct wl_capture *c, int resized)
{
    (void)c;
    (void)resized;
    wl_layer_dirty_all(g.outputs);
}

static const struct wl_capture_ops capture_ops = { "locachy-shot", captured, NULL };

/* Windows: wl-toplevel.c's listeners keep them; shot keeps every window it
 * was given (a picture of each, taken once). */

static void win_new(struct wl_toplevel *t)
{
    ((struct wl_overlay_window *)t)->cap.done = 1;
}

static const struct wl_toplevel_ops win_ops = {
    .elem_size = sizeof(struct wl_overlay_window), .keep_closed = 1, .on_new = win_new,
};

/* wl_output & wlr-output-management for layout coordinates */

static void output_update(const struct wl_output_snapshot *snap, void *arg)
{
    struct output *o = arg;
    o->lx = snap->x;
    o->ly = snap->y;
    if (snap->valid && !o->lw && !o->lh) {
        monitor_logical_size(snap->w, snap->h, snap->scale > 0 ? snap->scale : 1, snap->transform, &o->lw, &o->lh);
    }
}

static const struct wl_output_ops output_ops = { .update = output_update };

static void sync_output_geometries(void)
{
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        for (struct wl_head *h = inventory.first; h; h = h->next) {
            if (h->enabled && h->name[0] && strcmp(o->lo.watch.snapshot.name, h->name) == 0) {
                o->lx = h->x;
                o->ly = h->y;
                if (h->scale > 0 && o->lo.bg.w > 0 && o->lo.bg.h > 0) {
                    o->lw = (int)(o->lo.bg.w / h->scale + 0.5);
                    o->lh = (int)(o->lo.bg.h / h->scale + 0.5);
                } else if (h->scale > 0 && o->lo.watch.snapshot.valid) {
                    monitor_logical_size(o->lo.watch.snapshot.w, o->lo.watch.snapshot.h, h->scale,
                                         o->lo.watch.snapshot.transform, &o->lw, &o->lh);
                }
            }
        }
        if (o->lw <= 0) o->lw = o->lo.bg.w > 0 ? o->lo.bg.w : 1280;
        if (o->lh <= 0) o->lh = o->lo.bg.h > 0 ? o->lo.bg.h : 720;
    }
}

static struct wl_overlay_window *active_window(void)
{
    for (struct wl_overlay_window *w = FIRST_WIN; w; w = WIN_NEXT(w)) {
        if (w->tl.activated) return w;
    }
    return FIRST_WIN;
}

static struct output *focused_output(void)
{
    if (pointer_output) return pointer_output;
    struct wl_overlay_window *w = active_window();
    if (w && w->tl.noutputs) {
        for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
            if (o->lo.wl == w->tl.outputs[0]) return o;
        }
    }
    return OUTPUTS;
}

/* Composite all outputs into a single image according to layout coordinates */
static int stitch_fullscreen(struct wl_image *out)
{
    sync_output_geometries();
    int min_x = INT_MAX, min_y = INT_MAX, max_x = INT_MIN, max_y = INT_MIN;
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        if (!o->lo.bg.px) continue;
        if (o->lx < min_x) min_x = o->lx;
        if (o->ly < min_y) min_y = o->ly;
        int w = o->lw > 0 ? o->lw : o->lo.bg.w;
        int h = o->lh > 0 ? o->lh : o->lo.bg.h;
        if (o->lx + w > max_x) max_x = o->lx + w;
        if (o->ly + h > max_y) max_y = o->ly + h;
    }
    if (min_x >= max_x || min_y >= max_y) return -1;
    int W = max_x - min_x, H = max_y - min_y;
    uint32_t *px = calloc((size_t)W * (size_t)H, 4);
    if (!px) return -1;
    for (int i = 0; i < W * H; i++) px[i] = 0xFF000000u;

    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) {
        if (!o->lo.bg.px) continue;
        int ox = o->lx - min_x, oy = o->ly - min_y;
        int ow = o->lw > 0 ? o->lw : o->lo.bg.w;
        int oh = o->lh > 0 ? o->lh : o->lo.bg.h;
        struct wl_image annotated = { 0 };
        const struct wl_image *src = &o->lo.bg;
        for (int i = 0; i < nannos; i++) {
            if (annos[i].out == o && !annos[i].win) {
                if (wl_image_resize(src, &annotated, buf_w(o), buf_h(o), WL_IMAGE_NEAREST) < 0) {
                    free(px);
                    return -1;
                }
                render_annotations(annotated.px, annotated.w, annotated.h, o, NULL);
                src = &annotated;
                break;
            }
        }
        const struct wl_blit blit = { .sw = src->w, .sh = src->h, .dx = ox, .dy = oy,
            .dw = ow, .dh = oh, .alpha = 255 };
        int r = wl_image_blit(src, px, W, H, W, &blit);
        wl_image_free(&annotated);
        if (r < 0) {
            free(px);
            return -1;
        }
    }
    out->px = px;
    out->w = W;
    out->h = H;
    return 0;
}

/* Crop or build the target image for saving */
static int build_export_image(struct wl_image *out)
{
    memset(out, 0, sizeof *out);
    if (picking_window || (sel_has && (sel_w <= 0 || sel_h <= 0 || !sel_out))) return -1;
    if (picked_window && sel_has && picked_window->img.px) {
        const struct wl_image *img = &picked_window->img, *src = img;
        struct wl_image annotated = { 0 };
        for (int i = 0; i < nannos; i++) {
            if (annos[i].out == sel_out && annos[i].win == picked_window) {
                if (wl_image_resize(img, &annotated, sel_w, sel_h, WL_IMAGE_NEAREST) < 0) return -1;
                render_annotations(annotated.px, sel_w, sel_h, sel_out, picked_window);
                src = &annotated;
                break;
            }
        }
        int ret = wl_image_resize(src, out, img->w, img->h, WL_IMAGE_NEAREST);
        free(annotated.px);
        return ret;
    }
    if (sel_has) {
        int W = buf_w(sel_out), H = buf_h(sel_out);
        struct wl_image full = { 0 };
        if (wl_image_resize(&sel_out->lo.bg, &full, W, H, WL_IMAGE_NEAREST) < 0) return -1;
        render_annotations(full.px, W, H, sel_out, NULL);
        int x0 = sel_x < 0 ? 0 : sel_x, y0 = sel_y < 0 ? 0 : sel_y;
        int x1 = sel_x + sel_w > W ? W : sel_x + sel_w;
        int y1 = sel_y + sel_h > H ? H : sel_y + sel_h;
        int cw = x1 - x0, ch = y1 - y0;
        if (cw <= 0 || ch <= 0) {
            free(full.px);
            return -1;
        }
        out->px = malloc((size_t)cw * (size_t)ch * 4);
        if (!out->px) {
            free(full.px);
            return -1;
        }
        out->w = cw;
        out->h = ch;
        const struct wl_blit blit = { .sx = x0, .sy = y0, .sw = cw, .sh = ch,
            .dw = cw, .dh = ch, .alpha = 255 };
        int r = wl_image_blit(&full, out->px, cw, ch, cw, &blit);
        wl_image_free(&full);
        if (r < 0) wl_image_free(out);
        return r;
    }
    if (opt_mode == MODE_ACTIVEWIN || opt_mode == MODE_UNDERCURSOR) {
        struct wl_overlay_window *w = active_window();
        if (w && w->img.px) {
            out->px = malloc((size_t)w->img.w * (size_t)w->img.h * 4);
            if (!out->px) return -1;
            memcpy(out->px, w->img.px, (size_t)w->img.w * (size_t)w->img.h * 4);
            out->w = w->img.w;
            out->h = w->img.h;
            return 0;
        }
    }
    if (opt_mode == MODE_CURRENT) {
        struct output *o = focused_output();
        if (o && o->lo.bg.px) {
            int w = o->lo.bg.w, h = o->lo.bg.h;
            out->px = malloc((size_t)w * (size_t)h * 4);
            if (!out->px) return -1;
            memcpy(out->px, o->lo.bg.px, (size_t)w * (size_t)h * 4);
            render_annotations(out->px, w, h, o, NULL);
            out->w = w;
            out->h = h;
            return 0;
        }
    }
    return stitch_fullscreen(out);
}

static int export_shot(enum finish how, char *saved_path, size_t size)
{
    if (how != FINISH_COPY) {
        if (opt_output && opt_output[0]) snprintf(saved_path, size, "%s", opt_output);
        else if (default_shot_path(saved_path, size) < 0) return -1;
    }
    struct wl_image exp = { 0 };
    if (build_export_image(&exp) < 0) {
        say("locachy-shot: nothing captured to %s", how == FINISH_COPY ? "copy" : "save");
        return -1;
    }
    int r = how == FINISH_COPY ? copy_png(exp.px, exp.w, exp.h) : write_png_file(saved_path, exp.px, exp.w, exp.h);
    free(exp.px);
    if (r == 0 && how != FINISH_COPY && opt_copy_path) clipboard_set(0, saved_path, strlen(saved_path));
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

static void select_full_output(struct output *o)
{
    if (!o) o = focused_output();
    if (!o) return;
    picked_window = NULL;
    picking_window = 0;
    sel_out = o;
    sel_has = 1;
    sel_x = 0;
    sel_y = 0;
    sel_w = buf_w(o);
    sel_h = buf_h(o);
    wl_layer_dirty_all(g.outputs);
}

static void select_window(struct wl_overlay_window *w, struct output *o)
{
    if (!w || !w->img.px || !o) return;
    int W = buf_w(o), H = buf_h(o);
    picked_window = w;
    picking_window = 0;
    sel_out = o;
    sel_has = 1;
    sel_w = w->img.w <= W ? w->img.w : W;
    sel_h = w->img.h <= H ? w->img.h : H;
    sel_x = (W - sel_w) / 2;
    sel_y = (H - sel_h) / 2;
    wl_layer_dirty_all(g.outputs);
}

static void trigger_mode(enum mode m)
{
    opt_mode = m;
    drag_state = DRAG_NONE;
    drag_out = NULL;
    last_click_valid = 0;
    picked_window = NULL;
    picking_window = 0;
    if (m == MODE_FULLSCREEN) {
        sel_has = 0; /* the whole desktop, every screen: Enter copies it */
        wl_layer_dirty_all(g.outputs);
    } else if (m == MODE_CURRENT) {
        select_full_output(focused_output());
    } else if (m == MODE_ACTIVEWIN) {
        select_window(active_window(), focused_output());
    } else if (m == MODE_UNDERCURSOR) {
        picking_window = 1;
        sel_has = 0;
        wl_layer_dirty_all(g.outputs);
    } else if (m == MODE_REGION) {
        wl_layer_dirty_all(g.outputs);
    }
}

/* Layer shell & drawing */

static void configured(struct wl_layer_output *lo, int resized)
{
    struct output *o = (struct output *)lo;
    (void)resized;
    if (!o->lw) o->lw = (int)lo->w;
    if (!o->lh) o->lh = (int)lo->h;
    if (opt_mode == MODE_CURRENT && !sel_has && o == focused_output()) {
        select_full_output(o);
    } else if (opt_mode == MODE_ACTIVEWIN && !sel_has && o == focused_output()) {
        trigger_mode(MODE_ACTIVEWIN);
    }
}

static void get_handles(int x, int y, int w, int h, int hx[8], int hy[8])
{
    hx[0] = x;         hy[0] = y;         /* NW */
    hx[1] = x + w / 2; hy[1] = y;         /* N  */
    hx[2] = x + w;     hy[2] = y;         /* NE */
    hx[3] = x + w;     hy[3] = y + h / 2; /* E  */
    hx[4] = x + w;     hy[4] = y + h;     /* SE */
    hx[5] = x + w / 2; hy[5] = y + h;     /* S  */
    hx[6] = x;         hy[6] = y + h;     /* SW */
    hx[7] = x;         hy[7] = y + h / 2; /* W  */
}

/* The toolbar, like Spectacle's floating one: the actions, the capture modes,
 * the annotation tools and the keys, each group from a new row. Every item is
 * measured first; a row that does not fit the screen wraps, and the panel is
 * as wide as its widest row, so nothing is drawn outside it. Under the
 * selection, else over it, else inside it at the bottom; with no selection,
 * at the bottom of the screen. */
struct hud_item {
    const char *label;
    int id; /* HIT_*; 0: text */
    int active, strong, row_break;
    int x, y, w;
};

static void draw_hud(struct output *o, uint32_t *px, int W, int H, const struct panel_font *font,
                     const struct panel_font *bold, int ch, int row)
{
    struct hud_item it[32];
    int n = 0;
    int whole = opt_mode == MODE_FULLSCREEN && !sel_has && !picking_window;
#define ITEM(l, i, a, s, b) \
    if (n < (int)(sizeof it / sizeof it[0])) it[n++] = (struct hud_item){ .label = (l), .id = (i), \
        .active = (a), .strong = (s), .row_break = (b) }
    ITEM(_("Copy"), HIT_COPY, 0, 1, 1);
    ITEM(_("Save"), HIT_SAVE, 0, 0, 0);
    /* TRANSLATORS: view is the document viewer program; keep its name. */
    ITEM(_("Open in view"), HIT_VIEW, 0, 0, 0);
    ITEM(_("Cancel"), HIT_CANCEL, 0, 0, 0);
    ITEM(_("Rectangular region"), HIT_MODE_REGION, !picking_window && !picked_window && !whole &&
         opt_mode != MODE_CURRENT, 0, 1);
    ITEM(_("Full screen"), HIT_MODE_FULL, whole, 0, 0);
    ITEM(_("Current screen"), HIT_MODE_CURRENT, opt_mode == MODE_CURRENT && sel_has && !picked_window, 0, 0);
    ITEM(_("Active window"), HIT_MODE_ACTIVE, picked_window != NULL, 0, 0);
    ITEM(_("Window under cursor"), HIT_MODE_WINDOW, picking_window, 0, 0);
    ITEM(_("Arrow"), HIT_TOOL_ARROW, active_tool == TOOL_ARROW, 0, 1);
    ITEM(_("Rectangle"), HIT_TOOL_RECT, active_tool == TOOL_RECT, 0, 0);
    ITEM(_("Freehand"), HIT_TOOL_PEN, active_tool == TOOL_PEN, 0, 0);
    ITEM(_("Highlighter"), HIT_TOOL_HILITE, active_tool == TOOL_HILITE, 0, 0);
    ITEM(_("Number"), HIT_TOOL_NUMBER, active_tool == TOOL_NUMBER, 0, 0);
    ITEM(_("Undo"), HIT_UNDO, 0, 0, 0);
    if (status_msg[0]) ITEM(status_msg, 0, 0, 0, 1);
    int keys_row = !status_msg[0]; /* the keys from a new row, after a message's */
    if (picking_window) {
        ITEM(_("Click a window to capture it"), 0, 0, 0, keys_row);
        /* TRANSLATORS: Esc is the key; keep it. */
        ITEM(_("Esc: cancel"), 0, 0, 0, 0);
    } else if (sel_has) {
        /* TRANSLATORS: Enter is the key; keep it. */
        ITEM(_("Enter or double-click: copy"), 0, 0, 0, keys_row);
        /* TRANSLATORS: Ctrl+S and v are keys; keep them. */
        ITEM(_("Ctrl+S: save   v: view   1..5: tools   Ctrl+Z: undo"), 0, 0, 0, 0);
        ITEM(_("Drag the handles: resize"), 0, 0, 0, 0);
        /* TRANSLATORS: Esc is the key; keep it. */
        ITEM(_("Esc: clear"), 0, 0, 0, 0);
    } else {
        ITEM(_("Drag: select a region"), 0, 0, 0, keys_row);
        /* TRANSLATORS: Enter and r/f/m/a/w are keys; keep them. */
        ITEM(_("Enter: copy desktop   r/f/m/a/w: mode"), 0, 0, 0, 0);
        /* TRANSLATORS: Esc is the key; keep it. */
        ITEM(_("Esc: cancel"), 0, 0, 0, 0);
    }
#undef ITEM

    int pad = ch / 2, gap = ch / 3, item_h = ch + ch / 2, margin = row / 2;
    int maxw = W - 2 * margin - 2 * pad;
    if (maxw < 4 * ch) maxw = 4 * ch;
    int x = 0, y = 0, used = 0, widest = 0;
    for (int i = 0; i < n; i++) {
        const struct panel_font *f = it[i].strong ? bold : font;
        int w = panel_text_width(it[i].label, f) + (it[i].id ? 2 * pad : 0);
        int space = it[i].id ? gap : 2 * ch; /* keys apart from each other */
        if (w > maxw) w = maxw;
        if (used && (it[i].row_break || x + space + w > maxw)) {
            y += item_h + gap;
            x = 0;
            used = 0;
        }
        if (used) x += space;
        it[i].x = x;
        it[i].y = y;
        it[i].w = w;
        x += w;
        used = 1;
        if (x > widest) widest = x;
    }
    int pw = widest + 2 * pad, ph = y + item_h + 2 * pad;

    int px0, py0;
    if (sel_has && sel_out == o) {
        int below = sel_y + sel_h + margin, above = sel_y - margin - ph;
        py0 = below + ph <= H - margin ? below : above >= margin ? above : H - margin - ph;
        px0 = sel_x + sel_w / 2 - pw / 2;
    } else {
        px0 = (W - pw) / 2;
        py0 = H - ph - row;
    }
    if (px0 > W - margin - pw) px0 = W - margin - pw;
    if (px0 < margin) px0 = margin;
    if (py0 > H - margin - ph) py0 = H - margin - ph;
    if (py0 < margin) py0 = margin;

    o->hud_x = px0;
    o->hud_y = py0;
    o->hud_w = pw;
    o->hud_h = ph;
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
        uint32_t bg = it[i].active ? HIGHLIGHT : (o->hovered_hit == it[i].id ? BTN_HOVER : BTN_BG);
        uint32_t fg = it[i].active ? theme_argb(THEME_ON_ACCENT, 0xFF000000u) : TEXT;
        wl_draw_round_rect(px, W, H, bx, by, it[i].w, item_h, ch / 4, 0, bg);
        wl_draw_text_over(px, W, H, bx + pad, by + ch / 4, it[i].label, fg, f, ch, it[i].w - 2 * pad);
        if (o->nhits < MAX_HITS) {
            o->hits[o->nhits++] = (struct hit){ .id = it[i].id, .x = bx, .y = by, .w = it[i].w, .h = item_h };
        }
    }
}

static int pickable(const struct wl_overlay_window *w, const struct output *o)
{
    if (!w->img.px) return 0;
    for (int i = 0; i < w->tl.noutputs; i++) {
        if (w->tl.outputs[i] == o->lo.wl) return 1;
    }
    return 0;
}

/* The window protocols do not expose desktop positions. Use the same grid
 * for painting and hit testing, above the HUD and on each window's output. */
static struct wl_overlay_window *window_picker(struct output *o, int bx, int by, uint32_t *px,
                                    const struct panel_font *font, int ch)
{
    int n = 0, W = buf_w(o), H = buf_h(o), area_h = o->hud_y;
    for (struct wl_overlay_window *w = FIRST_WIN; w; w = WIN_NEXT(w)) n += pickable(w, o);
    if (!n || area_h <= 0) return NULL;
    int cols = (int)ceil(sqrt((double)n * W / area_h));
    if (cols > n) cols = n;
    int rows = (n + cols - 1) / cols, i = 0, gap = ch > 4 ? ch / 4 : 1;
    for (struct wl_overlay_window *w = FIRST_WIN; w; w = WIN_NEXT(w)) {
        if (!pickable(w, o)) continue;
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
        int tx = x + (cw - tw) / 2, ty = y + (rh - ch - th) / 2;
        const struct wl_blit blit = { .sw = w->img.w, .sh = w->img.h, .dx = tx, .dy = ty,
            .dw = tw, .dh = th, .alpha = 255 };
        wl_image_blit(&w->img, px, W, H, W, &blit);
        char title[160];
        panel_text_fit(title, sizeof title, w->tl.title[0] ? w->tl.title : w->tl.app_id, cw - 2 * gap, font);
        wl_draw_text_over(px, W, H, x + gap, y + rh - ch, title, TEXT, font, ch, cw - 2 * gap);
        wl_draw_round_rect(px, W, H, x, y, cw, rh, 0, 1, HIGHLIGHT);
    }
    return NULL;
}

/* Magnifier loupe near cursor when dragging selection or handle */
static void draw_magnifier(uint32_t *px, int W, int H, const struct wl_image *src, int cx, int cy,
                           const struct panel_font *font, int ch)
{
    if (!src->px) return;
    int cells = 9, zoom = 6;
    int box = cells * zoom;
    int lx = cx + 24, ly = cy + 24;
    if (lx + box + 8 > W) lx = cx - box - 24;
    if (ly + box + ch + 16 > H) ly = cy - box - ch - 24;
    if (lx < 4) lx = 4;
    if (ly < 4) ly = 4;

    wl_draw_round_rect(px, W, H, lx - 2, ly - 2, box + 4, box + ch + 8, 4, 0, HUD_BG);
    for (int gy = 0; gy < cells; gy++) {
        for (int gx = 0; gx < cells; gx++) {
            int sx = cx + (gx - cells / 2), sy = cy + (gy - cells / 2);
            uint32_t col = (sx >= 0 && sx < src->w && sy >= 0 && sy < src->h) ?
                           src->px[sy * src->w + sx] : 0xFF000000u;
            wl_draw_round_rect(px, W, H, lx + gx * zoom, ly + gy * zoom, zoom, zoom, 0, 0, col);
        }
    }
    /* Crosshair on center pixel */
    int mid = (cells / 2) * zoom;
    wl_draw_round_rect(px, W, H, lx + mid, ly, zoom, box, 0, 1, HIGHLIGHT);
    wl_draw_round_rect(px, W, H, lx, ly + mid, box, zoom, 0, 1, HIGHLIGHT);
    wl_draw_round_rect(px, W, H, lx - 2, ly - 2, box + 4, box + 4, 2, 2, TEXT);

    char coord[64];
    snprintf(coord, sizeof coord, "(%d, %d)", cx, cy);
    int tw = panel_text_width(coord, font);
    wl_draw_text_over(px, W, H, lx + (box - tw) / 2, ly + box + 2, coord, TEXT, font, ch, INT_MAX);
}

static void draw(struct wl_layer_output *lo, void *arg)
{
    struct output *o = (struct output *)lo;
    (void)arg;
    o->nhits = 0;
    uint32_t s120 = wl_layer_scale(&o->lo);
    int W = buf_w(o), H = buf_h(o);
    int row = text_px(s120 / 120.0), cw = row / 2, ch = row;
    const struct panel_font *font = panel_font(row, 0), *bold = panel_font(row, 1);
    panel_font_size(font, &cw, &ch);
    int line = s120 >= 180 ? 3 : 2;

    if (o->lo.bg.px) {
        wl_image_resize(&o->lo.bg, &o->scaled, W, H, WL_IMAGE_NEAREST);
    } else if (!o->scaled.px || o->scaled.w != W || o->scaled.h != H) {
        free(o->scaled.px);
        o->scaled.px = calloc((size_t)W * (size_t)H, 4);
        o->scaled.w = W;
        o->scaled.h = H;
    }

    struct wl_layer_frame frame;
    if (wl_layer_frame_begin(&o->lo, &frame, g.shm, NULL, W, H, "locachy-shot") < 0) return;
    uint32_t *px = frame.px;

    /* Base image with annotations */
    struct wl_image annotated = { .px = malloc(frame.size), .w = W, .h = H };
    if (annotated.px) {
        if (o->scaled.px) memcpy(annotated.px, o->scaled.px, frame.size);
        else memset(annotated.px, 0, frame.size);
        render_annotations(annotated.px, W, H, o, NULL);
    }

    /* Darkened veil everywhere outside the selection; none with the whole
     * desktop chosen (Full screen), every screen outlined instead */
    int whole = opt_mode == MODE_FULLSCREEN && !sel_has && !picking_window;
    for (int i = 0; i < W * H; i++) {
        uint32_t base = annotated.px ? annotated.px[i] : 0xFF000000u;
        px[i] = whole ? base | 0xFF000000u : argb_blend(base | 0xFF000000u, VEIL);
    }
    if (whole) wl_draw_round_rect(px, W, H, 0, 0, W, H, 0, 2 * line, HIGHLIGHT);

    /* Bright selection region */
    if (sel_has && sel_out == o && sel_w > 0 && sel_h > 0) {
        int x0 = sel_x < 0 ? 0 : sel_x, y0 = sel_y < 0 ? 0 : sel_y;
        int x1 = sel_x + sel_w > W ? W : sel_x + sel_w;
        int y1 = sel_y + sel_h > H ? H : sel_y + sel_h;
        if (picked_window && picked_window->img.px) {
            struct wl_image wsc = { 0 };
            if (wl_image_resize(&picked_window->img, &wsc, sel_w, sel_h, WL_IMAGE_NEAREST) == 0) {
                render_annotations(wsc.px, wsc.w, wsc.h, o, picked_window);
                const struct wl_blit blit = { .sw = sel_w, .sh = sel_h, .dx = sel_x, .dy = sel_y,
                    .dw = sel_w, .dh = sel_h, .alpha = 255 };
                wl_image_blit(&wsc, px, W, H, W, &blit);
                wl_image_free(&wsc);
            }
        } else if (annotated.px) {
            const struct wl_blit blit = { .sx = x0, .sy = y0, .sw = x1 - x0, .sh = y1 - y0,
                .dx = x0, .dy = y0, .dw = x1 - x0, .dh = y1 - y0, .alpha = 255 };
            wl_image_blit(&annotated, px, W, H, W, &blit);
        }

        /* Selection border and 8 resize handles */
        wl_draw_round_rect(px, W, H, sel_x - line, sel_y - line, sel_w + 2 * line, sel_h + 2 * line, 0, line, HIGHLIGHT);
        int hx[8], hy[8], hr = HANDLE_R * (s120 >= 180 ? 2 : 1);
        get_handles(sel_x, sel_y, sel_w, sel_h, hx, hy);
        for (int i = 0; i < 8; i++) {
            draw_disc(px, W, H, hx[i], hy[i], hr + 1, theme_argb(THEME_BG, 0xFFFFFFFFu));
            draw_disc(px, W, H, hx[i], hy[i], hr, HIGHLIGHT);
        }

        /* Pixel size badge: WxH (X, Y) */
        char badge[96];
        snprintf(badge, sizeof badge, "%dx%d (%d, %d)", sel_w, sel_h, sel_x, sel_y);
        int pad = ch / 3;
        int bw = panel_text_width(badge, bold) + 2 * pad, bh = ch + ch / 3;
        int bx = sel_x, by = sel_y - bh - 6;
        if (by < 4) by = sel_y + sel_h + 6;
        if (by + bh > H - 4) by = sel_y + 4;
        if (bx + bw > W - 4) bx = W - bw - 4;
        if (bx < 4) bx = 4;
        wl_draw_round_rect(px, W, H, bx, by, bw, bh, ch / 4, 0, HUD_BG);
        wl_draw_text_over(px, W, H, bx + pad, by + ch / 6, badge, TEXT, bold, ch, INT_MAX);
    }

    /* Magnifier loupe while dragging a new selection or resizing handles */
    if (drag_out == o && pointer_output == o &&
        (drag_state == DRAG_NEW || (drag_state >= DRAG_NW && drag_state <= DRAG_W))) {
        draw_magnifier(px, W, H, &annotated, cur_bx, cur_by, font, ch);
    }
    free(annotated.px);

    /* Like Spectacle's toolbars (allowToolbars is false while the selection
     * or an annotation is pressed): no toolbar during a drag, so it neither
     * hides the selection's edge nor catches the pointer on its way. */
    if (drag_state == DRAG_NONE) {
        draw_hud(o, px, W, H, font, bold, ch, row);
    } else {
        o->hud_w = o->hud_h = 0;
    }
    if (picking_window) window_picker(o, 0, 0, px, font, ch);

    wl_layer_frame_end(&o->lo, &frame);
}

/* Input handling */

static int hud_at(const struct output *o, int x, int y)
{
    return x >= o->hud_x && x < o->hud_x + o->hud_w && y >= o->hud_y && y < o->hud_y + o->hud_h;
}

static int hit_at(const struct output *o, int bx, int by)
{
    for (int i = 0; i < o->nhits; i++) {
        const struct hit *h = &o->hits[i];
        if (bx >= h->x && bx < h->x + h->w && by >= h->y && by < h->y + h->h) {
            return h->id;
        }
    }
    return -1;
}

static enum drag_kind handle_at(const struct output *o, int bx, int by)
{
    if (!sel_has || sel_out != o) return DRAG_NONE;
    uint32_t s120 = wl_layer_scale(&o->lo);
    int r = (HANDLE_R + 4) * (s120 >= 180 ? 2 : 1);
    int hx[8], hy[8];
    get_handles(sel_x, sel_y, sel_w, sel_h, hx, hy);
    static const enum drag_kind kinds[8] = {
        DRAG_NW, DRAG_N, DRAG_NE, DRAG_E, DRAG_SE, DRAG_S, DRAG_SW, DRAG_W
    };
    for (int i = 0; i < 8; i++) {
        int dx = bx - hx[i], dy = by - hy[i];
        if (dx * dx + dy * dy <= r * r) return kinds[i];
    }
    return DRAG_NONE;
}

static void normalize_rect(int x0, int y0, int x1, int y1, int W, int H, int *rx, int *ry, int *rw, int *rh)
{
    x0 = base_clamp(x0, 0, W);
    x1 = base_clamp(x1, 0, W);
    y0 = base_clamp(y0, 0, H);
    y1 = base_clamp(y1, 0, H);
    *rx = x0 < x1 ? x0 : x1;
    *ry = y0 < y1 ? y0 : y1;
    *rw = abs(x1 - x0);
    *rh = abs(y1 - y0);
}

static void undo_anno(void)
{
    if (nannos > 0) {
        if (drag_state == DRAG_ANNO) {
            drag_state = DRAG_NONE;
            drag_out = NULL;
        }
        nannos--;
        if (annos[nannos].type == TOOL_NUMBER && next_badge_num > 1) {
            next_badge_num--;
        }
        free(annos[nannos].pts);
        annos[nannos].pts = NULL;
        wl_layer_dirty_all(g.outputs);
    }
}

/* An annotation tool chosen, or put down when it is the one in hand. */
static void toggle_tool(enum tool t)
{
    active_tool = active_tool == t ? TOOL_NONE : t;
    wl_layer_dirty_all(g.outputs);
}

static void stop_drag(void)
{
    if (drag_out) wl_layer_dirty_all(g.outputs); /* the toolbars come back on every screen */
    drag_out = NULL;
    drag_state = DRAG_NONE;
    cur_bx = cur_by = -1;
}

static void cancel_stage(void)
{
    last_click_valid = 0;
    stop_drag();
    if (picking_window) {
        picking_window = 0;
        opt_mode = MODE_REGION;
    } else if (active_tool != TOOL_NONE) {
        active_tool = TOOL_NONE;
    } else if (sel_has) {
        sel_has = 0;
        picked_window = NULL;
        opt_mode = MODE_REGION;
    } else if (opt_mode == MODE_FULLSCREEN) {
        opt_mode = MODE_REGION;
    } else {
        exit_code = 1;
        finished = 1;
    }
    wl_layer_dirty_all(g.outputs);
}

/* Match HUD ids, shared list actions, or unmodified mode/tool shortcuts. */
static void dispatch_action(int id, int action, int shortcut)
{
    static const struct { int key, action, alternate; } bindings[] = {
        [HIT_MODE_REGION] = { .key = 'r' }, [HIT_MODE_FULL] = { .key = 'f' }, [HIT_MODE_CURRENT] = { .key = 'm' },
        [HIT_MODE_ACTIVE] = { .key = 'a' }, [HIT_MODE_WINDOW] = { .key = 'w' },
        [HIT_TOOL_ARROW] = { .key = '1' }, [HIT_TOOL_RECT] = { .key = '2' }, [HIT_TOOL_PEN] = { .key = '3' },
        [HIT_TOOL_HILITE] = { .key = '4' }, [HIT_TOOL_NUMBER] = { .key = '5' },
        [HIT_COPY] = { .key = '\n', .action = ACT_COPY }, [HIT_SAVE] = { .action = ACT_SAVE, .alternate = ACT_SAVE_AS },
        [HIT_VIEW] = { .key = 'v' }, [HIT_UNDO] = { .action = ACT_UNDO }, [HIT_CANCEL] = { .action = ACT_QUIT },
        [0] = { .action = ACT_CANCEL }, /* Esc is staged; the Cancel button always leaves. */
    };
    int hud = id > 0;
    if (!hud) {
        for (id = 0; id < (int)(sizeof bindings / sizeof *bindings); id++) {
            if ((action && (action == bindings[id].action || action == bindings[id].alternate)) ||
                (shortcut && shortcut == bindings[id].key)) break;
        }
    }
    if (id >= HIT_MODE_REGION && id <= HIT_MODE_WINDOW) {
        if (hud && id == HIT_MODE_REGION) active_tool = TOOL_NONE;
        trigger_mode((enum mode)(MODE_REGION + id - HIT_MODE_REGION));
    } else if (id >= HIT_TOOL_ARROW && id <= HIT_TOOL_NUMBER) {
        toggle_tool((enum tool)(TOOL_ARROW + id - HIT_TOOL_ARROW));
    } else if (id == HIT_COPY || id == HIT_SAVE || id == HIT_VIEW) {
        finish_with(id == HIT_COPY ? FINISH_COPY : id == HIT_SAVE ? FINISH_SAVE : FINISH_VIEW);
    } else if (id == HIT_UNDO) {
        undo_anno();
    } else if (id == HIT_CANCEL) {
        exit_code = 1;
        finished = 1;
    } else if (id == 0) {
        cancel_stage();
    }
}

static void pointer_reset(void)
{
    if (pointer_output && pointer_output->hovered_hit >= 0) {
        pointer_output->hovered_hit = -1;
        pointer_output->lo.dirty = 1;
    }
    ptr.out = NULL;
    last_click_valid = 0;
    stop_drag();
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)p; (void)time;
    ptr.x = wl_fixed_to_double(x);
    ptr.y = wl_fixed_to_double(y);
    struct output *o = pointer_output;
    if (!o) return;
    wl_layer_keyboard_to(g.outputs, &o->lo);
    double sc = wl_layer_scale(&o->lo) / 120.0;
    int bx = (int)lround(ptr.x * sc), by = (int)lround(ptr.y * sc);
    int W = buf_w(o), H = buf_h(o);
    int hx = (int)floor(ptr.x * sc), hy = (int)floor(ptr.y * sc);
    /* During a drag there is no toolbar: every motion moves the drag. */
    int h = drag_state == DRAG_NONE && hud_at(o, hx, hy) ? hit_at(o, hx, hy) : -1;
    if (h != o->hovered_hit) {
        o->hovered_hit = h;
        o->lo.dirty = 1;
    }
    if (drag_state == DRAG_NONE) return;
    cur_bx = bx;
    cur_by = by;

    if (drag_state == DRAG_ANNO && nannos > 0) {
        struct annotation *a = &annos[nannos - 1];
        if (a->out != o) return;
        int x = bx < 0 ? 0 : bx >= W ? W - 1 : bx;
        int y = by < 0 ? 0 : by >= H ? H - 1 : by;
        a->x1 = x - (a->win ? sel_x : 0);
        a->y1 = y - (a->win ? sel_y : 0);
        if (a->type == TOOL_PEN && a->pts && a->npts < a->cap_pts) {
            a->pts[a->npts++] = (struct pt){ a->x1, a->y1 };
        }
        a->out->lo.dirty = 1;
        return;
    }

    if (drag_out != o || sel_out != o) return;
    drag_moved |= bx != drag_x0 || by != drag_y0;

    if (drag_state == DRAG_NEW) {
        normalize_rect(drag_x0, drag_y0, bx, by, W, H, &sel_x, &sel_y, &sel_w, &sel_h);
        sel_has = sel_w > 0 && sel_h > 0;
    } else if (drag_state == DRAG_MOVE) {
        int nx = drag_orig_x + (bx - drag_x0);
        int ny = drag_orig_y + (by - drag_y0);
        if (nx < 0) nx = 0;
        if (ny < 0) ny = 0;
        if (nx + sel_w > W) nx = W - sel_w;
        if (ny + sel_h > H) ny = H - sel_h;
        sel_x = nx;
        sel_y = ny;
    } else {
        int x0 = drag_orig_x, y0 = drag_orig_y;
        int x1 = drag_orig_x + drag_orig_w, y1 = drag_orig_y + drag_orig_h;
        int dx = bx - drag_x0, dy = by - drag_y0;
        if (drag_state == DRAG_NW || drag_state == DRAG_W || drag_state == DRAG_SW) x0 += dx;
        if (drag_state == DRAG_NE || drag_state == DRAG_E || drag_state == DRAG_SE) x1 += dx;
        if (drag_state == DRAG_NW || drag_state == DRAG_N || drag_state == DRAG_NE) y0 += dy;
        if (drag_state == DRAG_SW || drag_state == DRAG_S || drag_state == DRAG_SE) y1 += dy;
        normalize_rect(x0, y0, x1, y1, W, H, &sel_x, &sel_y, &sel_w, &sel_h);
        if (sel_w == 0) { sel_w = 1; if (sel_x == W) sel_x--; }
        if (sel_h == 0) { sel_h = 1; if (sel_y == H) sel_y--; }
        if (sel_w != drag_orig_w || sel_h != drag_orig_h || sel_x != drag_orig_x || sel_y != drag_orig_y) {
            picked_window = NULL; /* resizing a captured window turns it into a region */
            opt_mode = MODE_REGION;
        }
    }
    o->lo.dirty = 1;
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)data; (void)p; (void)serial;
    struct output *o = pointer_output;
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) {
        if (button == BTN_LEFT && drag_out) {
            last_click_valid = drag_state == DRAG_MOVE && !drag_moved && o == drag_out &&
                               ptr.x >= 0 && ptr.y >= 0 && ptr.x < o->lo.w && ptr.y < o->lo.h;
            last_click_ms = time;
            stop_drag();
        }
        return;
    }
    if (finished || !o || drag_out || ptr.x < 0 || ptr.y < 0 || ptr.x >= o->lo.w || ptr.y >= o->lo.h) return;
    wl_layer_keyboard_to(g.outputs, &o->lo);
    double sc = wl_layer_scale(&o->lo) / 120.0;
    int bx = (int)lround(ptr.x * sc), by = (int)lround(ptr.y * sc);
    cur_bx = bx;
    cur_by = by;

    int hx = (int)floor(ptr.x * sc), hy = (int)floor(ptr.y * sc);
    if (hud_at(o, hx, hy)) {
        last_click_valid = 0;
        if (button == BTN_LEFT) dispatch_action(hit_at(o, hx, hy), 0, 0);
        return;
    }
    if (button == BTN_RIGHT) {
        cancel_stage();
        return;
    }
    if (button != BTN_LEFT) return;

    if (picking_window) {
        uint32_t s120 = wl_layer_scale(&o->lo);
        int row = text_px(s120 / 120.0), cw = row / 2, ch = row;
        panel_font_size(panel_font(row, 0), &cw, &ch);
        select_window(window_picker(o, hx, hy, NULL, NULL, ch), o);
        return;
    }

    int inside = sel_has && sel_out == o && bx >= sel_x && bx < sel_x + sel_w && by >= sel_y && by < sel_y + sel_h;
    /* Annotation tool active */
    if (active_tool != TOOL_NONE) {
        last_click_valid = 0;
        if (nannos >= MAX_ANNOS || (picked_window && !inside)) return;
        struct annotation *a = &annos[nannos++];
        memset(a, 0, sizeof *a);
        a->type = active_tool;
        a->out = o;
        a->win = picked_window;
        a->x0 = a->x1 = bx - (a->win ? sel_x : 0);
        a->y0 = a->y1 = by - (a->win ? sel_y : 0);
        if (active_tool == TOOL_NUMBER) {
            a->num = next_badge_num++;
            o->lo.dirty = 1;
            return;
        }
        if (active_tool == TOOL_PEN) {
            a->cap_pts = MAX_PTS;
            a->pts = malloc((size_t)a->cap_pts * sizeof *a->pts);
            if (a->pts) a->pts[a->npts++] = (struct pt){ a->x0, a->y0 };
        }
        drag_state = DRAG_ANNO;
        drag_out = o;
        wl_layer_dirty_all(g.outputs); /* the toolbars leave every screen during the stroke */
        return;
    }

    enum drag_kind hk = handle_at(o, bx, by);
    int copy = inside && hk == DRAG_NONE && last_click_valid && time - last_click_ms < 350 &&
               hypot(ptr.x - last_click_x, ptr.y - last_click_y) < 10;
    last_click_valid = 0;
    if (copy) {
        finish_with(FINISH_COPY);
        return;
    }
    last_click_x = ptr.x;
    last_click_y = ptr.y;
    drag_out = o;
    drag_moved = 0;
    drag_x0 = bx;
    drag_y0 = by;

    /* Resize handle? */
    if (hk != DRAG_NONE) {
        drag_state = hk;
        drag_orig_x = sel_x;
        drag_orig_y = sel_y;
        drag_orig_w = sel_w;
        drag_orig_h = sel_h;
        wl_layer_dirty_all(g.outputs);
        return;
    }

    /* Move existing selection? */
    if (inside) {
        drag_state = DRAG_MOVE;
        drag_orig_x = sel_x;
        drag_orig_y = sel_y;
        wl_layer_dirty_all(g.outputs);
        return;
    }

    /* Start a new selection rectangle */
    sel_out = o;
    sel_has = 0;
    picked_window = NULL;
    opt_mode = MODE_REGION;
    drag_state = DRAG_NEW;
    wl_layer_dirty_all(g.outputs);
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = wl_layer_pointer_enter, .leave = wl_layer_pointer_leave, .motion = pointer_motion, .button = pointer_button,
    .axis = wl_noop_pointer_axis,
};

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

static void on_stop(int sig)
{
    (void)sig;
    stopping = 1;
}

static int parse_args(int argc, char **argv)
{
    static const struct { const char *s, *l; enum mode mode; } modes[] = {
        { "-g", "--gui", MODE_GUI }, { "-r", "--region", MODE_REGION },
        { "-f", "--fullscreen", MODE_FULLSCREEN }, { "-m", "--current", MODE_CURRENT },
        { "-a", "--activewindow", MODE_ACTIVEWIN }, { "-u", "--windowundercursor", MODE_UNDERCURSOR },
    };
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        size_t k = 0;
        while (k < sizeof modes / sizeof *modes && strcmp(a, modes[k].s) != 0 && strcmp(a, modes[k].l) != 0) k++;
        if (k < sizeof modes / sizeof *modes) {
            opt_mode = modes[k].mode;
        } else if (strcmp(a, "-b") == 0 || strcmp(a, "--background") == 0) {
            opt_background = 1;
        } else if (strcmp(a, "-n") == 0 || strcmp(a, "--nonotify") == 0) {
            /* accepted for Spectacle CLI compatibility */
        } else if (strcmp(a, "-c") == 0 || strcmp(a, "--copy-image") == 0) {
            opt_copy_image = 1;
        } else if (strcmp(a, "-C") == 0 || strcmp(a, "--copy-path") == 0) {
            opt_copy_path = 1;
        } else if (strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0) {
            if (++i >= argc) return -1;
            opt_output = argv[i];
        } else if (strncmp(a, "--output=", 9) == 0) {
            opt_output = a + 9;
        } else {
            fprintf(stderr, "usage: locachy-shot [-g|-r|-f|-m|-a|-u] [-b [-c|-C]] [-n] [-o FILE]\n");
            return -1;
        }
    }
    return 0;
}

static int shot_ready(struct wl_overlay_globals *globals, void *arg)
{
    (void)globals; (void)arg;
    sync_output_geometries();
    /* Background mode (-b): saved, or with -c (and no -o) only copied. */
    if (opt_background) {
        char path[PATH_MAX];
        return export_shot(opt_copy_image && !opt_output ? FINISH_COPY : FINISH_SAVE, path, sizeof path) < 0;
    }
    picking_window = opt_mode == MODE_UNDERCURSOR;
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) o->hovered_hit = -1;
    return 0;
}

static struct wl_layer_output *shot_focus(struct wl_overlay_globals *globals, void *arg)
{
    (void)globals; (void)arg;
    return (struct wl_layer_output *)focused_output();
}

static int shot_tick(struct wl_overlay_globals *globals, void *arg, double *deadline, struct pollfd *extra)
{
    (void)globals; (void)arg; (void)deadline; (void)extra;
    return stopping != 0;
}

static void shot_cleanup(struct wl_overlay_globals *globals, void *arg)
{
    (void)globals; (void)arg;
    for (struct output *o = OUTPUTS; o; o = OUT_NEXT(o)) wl_image_free(&o->scaled);
}

int main(int argc, char **argv)
{
    if (parse_args(argc, argv) < 0) return 2;
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);

    xkb.ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    g = (struct wl_overlay_globals){ .seat_devices = &seat_dev, .windows = &windows, .global = shot_global,
                                     .configured = configured, .finished = &finished };
    windows.ops = &win_ops;
    seat_dev = (struct wl_seat_devices){ .pointer_listener = &pointer_listener, .on_pointer_lost = ptr.reset,
        .keyboard_listener = &wl_xkb_keyboard_listener, .keyboard_data = &kbd };
    const struct wl_overlay_spec spec = {
        .name = "locachy-shot", .required = WL_OVERLAY_COMPOSITOR | WL_OVERLAY_SHM | WL_OVERLAY_COPIER | WL_OVERLAY_OUTPUTS,
        .optional = WL_OVERLAY_WINDOWS | WL_OVERLAY_LISTED | WL_OVERLAY_WINDOW_SOURCES |
            WL_OVERLAY_OUTPUT_SOURCES | WL_OVERLAY_SCALE | WL_OVERLAY_VIEWPORTER,
        .flags = opt_background ? WL_OVERLAY_CAPTURE_ONLY : WL_OVERLAY_THEME,
        .capture_ms = 600, .capture = &capture_ops, .output_size = sizeof(struct output), .output_ops = &output_ops,
        .pointer = &ptr, .ready = shot_ready, .focus = shot_focus, .tick = shot_tick,
        .draw = draw, .cleanup = shot_cleanup,
    };
    int r = wl_overlay_run(&g, &spec, NULL);
    return r < 0 ? 1 : r ? r : exit_code;
}
