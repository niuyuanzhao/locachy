/*
 * The screen. Everything is drawn into a shadow buffer in ordinary memory;
 * screen_flush mirrors what changed into a dumb buffer for each connected
 * output on one DRM card and tells the driver (DIRTYFB). The first selected
 * output sets the logical size on each take; changing output or mode resizes
 * the picture for the program to redraw. Other sizes fit it with black
 * borders. Programs may opt into extended mode: each connector then keeps an
 * independent native canvas, text scale and desktop rectangle. A program keeps
 * its pictures while it does not have the screen.
 *
 * Process 1 opens a card with a connected output itself (it is the
 * DRM master) and lends connectors and CRTCs in DRM leases (which bring
 * their primary planes along): all of them in one, or, with several
 * screens, each program the screens it shows, the leases side by side. A
 * program started by process 1 gets its lease through the existing control
 * channel, and the desktop's layout (every screen's place, its own or not)
 * with it; the screen the pointer is on, among several, has a green frame. Text is drawn pixel for
 * pixel in the logical picture with a PSF1 or PSF2 console font: Terminus,
 * TEXT_H pixels high times the first output's scale (MONITORS_CONF, as on the
 * shared display), so the cells, not the picture, grow with the scale.
 */
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "control-center.h"
#include "file-io.h"
#include "fontmatch.h"
#include "internal.h"
#include "osk.h"
#include "panel.h"
#include "psf.h"
#include "monitor-layout.h"
#include "include/monitor-mode.h"
#include "include/monitor-profile.h"
#include "include/wayland-backend.h"
#include "include/tty-backend.h"

/* Weak hooks so standalone screen.c unit tests and process 1 (musl) stay clean
 * without pulling osk.c, control-center.c, keys.c, status.c, backlight.c or
 * rc.c unless linked. */
__attribute__((weak)) void keys_inject(int key, int mods, const char *utf8);
__attribute__((weak)) int keys_modifiers(void);
__attribute__((weak)) int key_action(int key, int mods);
__attribute__((weak)) int key_action_is_system(int key);
__attribute__((weak)) void panel_set_osk_state(int state);
__attribute__((weak)) int base_audio_key(int action_key, char *toast, size_t size);
__attribute__((weak)) void base_audio_set_persistent(int on);
__attribute__((weak)) int base_status_poll_prepare(struct pollfd *fds, int max, int *timeout_ms);
__attribute__((weak)) int base_status_poll_dispatch(const struct pollfd *fds, int n, int polled, int check_status);
__attribute__((weak)) int base_brightness_key(int action_key, char *toast, size_t size);
__attribute__((weak)) int rc_read(void (*fn)(const char *, const char *, void *), void *arg);
__attribute__((weak)) int control_send_fields(int sock, const char *const *fields);
__attribute__((weak)) void cc_init(struct cc_state *cc);
__attribute__((weak)) void cc_refresh(struct cc_state *cc, const struct cc_host *host);
__attribute__((weak)) void cc_layout_size(const struct cc_state *cc, uint32_t s120, int max_w_px, int max_h_px,
                                          int *out_w_px, int *out_h_px);
__attribute__((weak)) int cc_paint(struct cc_state *cc, uint32_t *px, int buf_w, int buf_h, int stride,
                                   int ox, int oy, int panel_w, int panel_h, uint32_t s120);
__attribute__((weak)) int cc_hover(struct cc_state *cc, int px, int py);
__attribute__((weak)) int cc_press(struct cc_state *cc, int px, int py);
__attribute__((weak)) int cc_drag(struct cc_state *cc, int px, int py);
__attribute__((weak)) int cc_release(struct cc_state *cc);
__attribute__((weak)) int cc_cancel(struct cc_state *cc);
__attribute__((weak)) int cc_rotation(int tablet_on, int *on, int toggle);
__attribute__((weak)) void osk_init(struct osk *osk, int dock);
__attribute__((weak)) void osk_set_dock(struct osk *osk, int dock);
__attribute__((weak)) void osk_set_row_height(struct osk *osk, int row_px);
__attribute__((weak)) int osk_collapse(struct osk *osk);
__attribute__((weak)) int osk_expand(struct osk *osk);
__attribute__((weak)) int osk_hide(struct osk *osk);
__attribute__((weak)) int osk_toggle(struct osk *osk);
__attribute__((weak)) int osk_height(const struct osk *osk, int screen_w, int screen_h, int scale120);
__attribute__((weak)) void osk_set_size(struct osk *osk, int width, int height, int scale120);
__attribute__((weak)) int osk_touch_down(struct osk *osk, int slot_id, int x, int y, long long now_ms,
                                         osk_emit_fn emit, void *arg);
__attribute__((weak)) int osk_touch_move(struct osk *osk, int slot_id, int x, int y, long long now_ms,
                                         osk_emit_fn emit, void *arg);
__attribute__((weak)) int osk_touch_up(struct osk *osk, int slot_id, long long now_ms,
                                       osk_emit_fn emit, void *arg);
__attribute__((weak)) int osk_touch_cancel(struct osk *osk);
__attribute__((weak)) int osk_tick(struct osk *osk, long long now_ms, osk_emit_fn emit, void *arg);
__attribute__((weak)) int osk_next_deadline_ms(const struct osk *osk, long long now_ms);
__attribute__((weak)) void osk_draw(struct osk *osk, uint32_t *px, int w, int h, int stride, int y_offset);

struct output_surface;
static uint32_t *shadow;             /* the current drawing target */
static uint32_t width, height;
static uint32_t *presented;          /* last flushed snapshot of shadow */
static uint32_t presented_w, presented_h;
static int presented_valid;
static int extended, selected_output = -1;
static struct output_surface *surfaces, *drawing_surface;
static int card = -1;                /* the DRM fd the shadow is shown on */
struct dumb_buffer {
    uint8_t *map;
    uint64_t map_size;
    uint32_t pitch, fb_id, handle;
};
struct output {
    char name[32];                   /* as the kernel names it: DP-3, eDP-1, HDMI-A-1 */
    uint32_t conn_id, crtc_id;
    uint32_t possible_crtcs, preferred_crtc;
    int internal;
    int transform;                   /* wl_output transform 0..3: monitors.conf, else panel orientation */
    int panel;                       /* the connector's panel orientation as a transform, read at discovery */
    int x, y, logical_width, logical_height;
    struct output_surface *surface;
    struct drm_mode_modeinfo mode;
    struct drm_mode_modeinfo current_mode; /* advertised active timing before this take */
    struct drm_mode_modeinfo *modes;
    uint32_t nmodes;
    /* Front always names the scanning dumb BO, back is allocated on demand.
     * Keep the individual field names used by the direct-inclusion fixtures. */
    union {
        struct dumb_buffer front;
        struct { uint8_t *map; uint64_t map_size; uint32_t pitch, fb_id, handle; };
    };
    union {
        struct dumb_buffer back;
        struct { uint8_t *back_map; uint64_t back_map_size; uint32_t back_pitch, back_fb_id, back_handle; };
    };
    int shm_flip_pending;            /* 1 while a PAGE_FLIP to back_fb_id is in flight */
    int shm_flip_broken;             /* 1 if driver refused PAGE_FLIP between dumb FBs */
    uint32_t dmabuf_fb_id;           /* zero-copy DRM PRIME scanout FB, currently on screen */
    uint32_t dmabuf_pending_fb_id;   /* async PAGE_FLIP target FB, waiting for FLIP_COMPLETE */
    uint32_t dmabuf_cache_fb[SCREEN_DMABUF_SLOTS]; /* cached DRM FBs indexed by worker VPP slot */
    uint32_t dmabuf_cache_gen;       /* generation matching dmabuf_cache_fb[] */
    int dmabuf_active_slot;          /* currently scanning cached slot, or -1 */
    int dmabuf_pending_slot;         /* in-flight cached slot, or -1 */
    int dmabuf_flip_pending;         /* 1 while a DRM_IOCTL_MODE_PAGE_FLIP is in flight */
    int dmabuf_flip_broken;          /* 1 if driver refused PAGE_FLIP; fall back to SETCRTC */
    int soft_cursor;                 /* no cursor plane: drawn into the scanout */
    struct drm_clip_rect cursor_at;  /* where it was drawn there; empty if x1 == x2 */
    uint32_t lessee;                 /* process 1: the lease it is lent in; 0 if none */
    int idle_off;                    /* process 1 turned this connector off */
};
static struct output *outputs;
static uint32_t noutputs;
static int lent;                     /* suppress scanout while a frontend owns DRM */
static uint32_t active_lessee;       /* a revocable lease, distinct from raw master handoff */
/* Programs: the desktop's screens as process 1 gives them ("screens"), by
 * connector name, in logical pixels; the one the pointer is on (hover_output,
 * an index of outputs; -1: none), framed when there are two or more. */
#define MAX_DESK 8
static struct desk { char name[32]; int x, y, w, h; } desk[MAX_DESK];
static int ndesk, hover_output = -1;
static struct drm_clip_rect dirty;   /* drawn since the last flush; empty if x1 == x2 */

static struct psf_font psf;          /* the text font (psf.h); psf.data NULL until one is read */
static uint32_t glyph_w, glyph_h;    /* a cell as drawn: the font's glyph times glyph_mag */
static uint32_t glyph_mag = 1;       /* each font pixel drawn as mag x mag */
static int cols, rows;
static uint32_t top;                 /* pixels above row 0: bar_h - glyph_h, row 0 within the bar */
static uint32_t bar_h = PANEL_H;     /* the top bar: one and a half text rows */
static double scale;                 /* the first output's; 0 until it is known */
static char font_fallback[256];      /* when no Terminus of the size can be read */

struct bar_cache {
    int valid;
    struct panel_snapshot snap;
    struct panel_layout layout;
    uint32_t bar_w, bar_h;
};
static struct bar_cache active_bar;

/* A connector keeps its canvas while its lease is released or it disconnects. */
struct output_surface {
    char name[32];
    uint32_t *pixels, width, height;
    uint32_t *presented;
    uint32_t presented_w, presented_h;
    int presented_valid;
    double scale;
    int redraw;
    struct drm_clip_rect dirty;
    struct psf_font psf;
    uint32_t glyph_w, glyph_h, glyph_mag;
    int cols, rows;
    uint32_t top, bar_h;
    struct bar_cache bar;
    struct output_surface *next;
};
static struct output_surface mirrored;

struct cc_frame_restore {
    uint32_t *pixels;
    uint32_t stride;
    int ox, oy, pw, ph;
};

static int direct_cc_output;

static void touch(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);
static void hover_frame(struct output *o);
static void cursor_put(int fd);
static void cursor_drop(int fd);
static void soft_cursor_flush(struct output *o, int draw);
/* A scale as Wayland's fractional scale (120 = 1.0); 1.0 when unknown. */
static int scale120(double s)
{
    int v = (int)((s > 0 ? s : 1.0) * 120.0 + 0.5);
    return v > 0 ? v : 120;
}

static void direct_osk_paint_surface(uint32_t *pixels, uint32_t w, uint32_t h, double s,
                                     struct drm_clip_rect *d);
static void direct_cc_begin_frame(uint32_t *pixels, uint32_t w, uint32_t h, double s, uint32_t tbar_h,
                                  struct drm_clip_rect *d, struct cc_frame_restore *rest);
static void direct_cc_end_frame(const struct cc_frame_restore *rest);
static void direct_cc_close(int flush);
static int bar_show(int idx, const char *title, const char *ime);
static void direct_bar_refresh(int flush_now);
static void direct_cc_expand_rect(struct drm_clip_rect *d, int x0, int y0, int x1, int y1, uint32_t w, uint32_t h);
static void direct_cc_target_surface(int idx, uint32_t **px, uint32_t *tw, uint32_t *th, double *ts,
                                     uint32_t *tbar_h, struct bar_cache **tbar, struct drm_clip_rect **tdirty);
static int direct_audio_held;
static int direct_tablet_fd = -1;
static int direct_poll_status_n = -1, direct_poll_tablet_idx = -1;
static long long direct_bar_tick; /* the clock's 5 s (base_wall_period) the bars were last read in */

#ifdef CONFIG_FREETYPE
/* What Terminus lacks (box drawing, symbols, CJK): fontconfig's monospace
 * and its fallbacks (fontmatch.c), shared with panel.c via font_mono_set(). */
static int ft_px; /* their size: the text's height, less a pixel above and below */

static void ft_size(void)
{
    ft_px = glyph_h > 2 ? (int)glyph_h - 2 : (int)glyph_h;
}

static void draw_ft_glyph(int col, int row, uint32_t cp, int wide, uint32_t fg, uint32_t bg)
{
    int cell_w = wide ? (int)glyph_w * 2 : (int)glyph_w;
    int bx0 = col * (int)glyph_w;
    int by0 = (int)top + row * (int)glyph_h;
    struct font_set *fs = ft_px > 0 ? font_mono_set() : NULL;
    const struct font_glyph *g = fs ? font_set_glyph(fs, cp, ft_px) : NULL;

    screen_fill_px(bx0, by0, cell_w, (int)glyph_h, bg);
    if (g == NULL || g->alpha == NULL || g->width == 0 || g->rows == 0) {
        return;
    }

    int x_off = bx0 + (wide ? (cell_w - (int)g->width) / 2 : (int)g->left);
    int baseline = by0 + (int)glyph_h - (int)glyph_h / 5;
    int y_off = baseline - (int)g->top;
    if (x_off < bx0) {
        x_off = bx0;
    }

    struct glyph_clip r = glyph_mask_blit(shadow, (int)width,
        (struct glyph_clip){ 0, row > 0 ? (int)bar_h : 0, (int)width, (int)height }, g, x_off, y_off, fg, &bg, 0);
    if (r.x0 == r.x1) return;
    if (r.y0 < (int)bar_h) active_bar.valid = 0;
    if (r.x0 < bx0 || r.x1 > bx0 + cell_w || r.y0 < by0 || r.y1 > by0 + (int)glyph_h)
        touch((uint32_t)r.x0, (uint32_t)r.y0, (uint32_t)r.x1, (uint32_t)r.y1);
}
#endif

/* The font in path; the current one stays if it cannot be used. */
static const char *load_font(const char *path)
{
    struct psf_font next;
    const char *why = psf_load(path, &next);
    if (why != NULL) {
        return why;
    }
    free(psf.data);
    psf = next;
    glyph_w = psf.w;
    glyph_h = psf.h;
    glyph_mag = 1;
    return NULL;
}

int text_px(double scale)
{
    int want = (int)(TEXT_H * scale + 0.5), best = psf_terminus_px(0);
    for (int i = 1; i < PSF_TERMINUS_SIZES; i++) {
        if (abs(psf_terminus_px(i) - want) <= abs(best - want)) {
            best = psf_terminus_px(i);
        }
    }
    return best;
}

/* Terminus text_px(s) high (above 32, one of half the size drawn twice as
 * large); else the fallback font (the initramfs has only that). */
static const char *scaled_font(double s)
{
    int best = text_px(s);
    uint32_t mag = best > 32 ? 2 : 1;
    char path[160];
    snprintf(path, sizeof path, BASE_FONT_DIR "/ter-u%02db.psf", best / (int)mag);
    if (load_font(path) != NULL) {
        /* bold, or normal where there is none (Terminus at 12) */
        snprintf(path, sizeof path, BASE_FONT_DIR "/ter-u%02dn.psf", best / (int)mag);
        if (load_font(path) != NULL) {
            return load_font(font_fallback);
        }
    }
    glyph_mag = mag;
    glyph_w *= mag;
    glyph_h *= mag;
    return NULL;
}

static void layout(void)
{
    bar_h = glyph_h * 3 / 2; /* one and a half text rows of the current font */
    top = bar_h > glyph_h ? bar_h - glyph_h : 0;
    cols = (int)(width / glyph_w);
    rows = height > top ? (int)((height - top) / glyph_h) : 0;
    active_bar.valid = 0;
#ifdef CONFIG_FREETYPE
    ft_size();
#endif
}

static uint32_t *alloc_canvas(uint32_t w, uint32_t h)
{
    return (uint64_t)w * h > SIZE_MAX / sizeof(uint32_t) ? NULL : calloc((size_t)w * h, sizeof(uint32_t));
}

static void drop_presented(uint32_t **buf, uint32_t *bw, uint32_t *bh, int *valid)
{
    free(*buf); *buf = NULL; *bw = *bh = 0; *valid = 0;
}

static void save_surface(struct output_surface *s)
{
    if (!s) s = drawing_surface ? drawing_surface : &mirrored;
    s->pixels = shadow; s->width = width; s->height = height; s->scale = scale; s->dirty = dirty;
    s->presented = presented; s->presented_w = presented_w; s->presented_h = presented_h;
    s->presented_valid = presented_valid;
    s->psf = psf; s->glyph_w = glyph_w; s->glyph_h = glyph_h; s->glyph_mag = glyph_mag;
    s->cols = cols; s->rows = rows; s->top = top; s->bar_h = bar_h;
    s->bar = active_bar;
}

static void use_surface(struct output_surface *s)
{
    shadow = s->pixels; width = s->width; height = s->height; scale = s->scale; dirty = s->dirty;
    presented = s->presented; presented_w = s->presented_w; presented_h = s->presented_h;
    presented_valid = s->presented_valid;
    psf = s->psf; glyph_w = s->glyph_w; glyph_h = s->glyph_h; glyph_mag = s->glyph_mag;
    cols = s->cols; rows = s->rows; top = s->top; bar_h = s->bar_h;
    active_bar = s->bar;
#ifdef CONFIG_FREETYPE
    ft_size();
#endif
}

static void output_source(const struct output *o, const uint32_t **src, uint32_t *sw, uint32_t *sh)
{
    const struct output_surface *s = extended ? o->surface : NULL;
    *src = s ? s->pixels : shadow;
    *sw = s ? s->width : width;
    *sh = s ? s->height : height;
}

static void dirty_fb(uint32_t fb_id, const struct drm_clip_rect *clips, uint32_t nclips)
{
    struct drm_mode_fb_dirty_cmd cmd = { .fb_id = fb_id, .num_clips = nclips, .clips_ptr = (uintptr_t)clips };
    (void)ioctl(card, DRM_IOCTL_MODE_DIRTYFB, &cmd);
}

static void output_canvas_size(const struct output *o, uint32_t *w, uint32_t *h)
{
    int cw, ch;
    monitor_logical_size(o->mode.hdisplay, o->mode.vdisplay, 1.0, o->transform, &cw, &ch);
    *w = (uint32_t)cw;
    *h = (uint32_t)ch;
}

/* monitors.conf's transform, else the runtime transform (automatic rotation),
 * else the panel orientation read when the connector was found (a fixed
 * property: no DRM fd needed afterwards). */
static int output_resolve_transform(const struct output *o, int configured, const struct monitor_conf *conf)
{
    if (configured && conf->transform >= 0) return conf->transform & 3;
    int runtime = monitor_runtime_transform(o->name);
    if (runtime >= 0) return runtime & 3;
    return o->panel;
}

static const char *surface_for_output(struct output *o)
{
    struct monitor_conf mc;
    double s = monitor_conf(o->name, &mc) && mc.scale > 0 ? mc.scale : 1.0;
    uint32_t cw, ch;
    output_canvas_size(o, &cw, &ch);
    struct output_surface *surface;
    for (surface = surfaces; surface; surface = surface->next) {
        if (strcmp(surface->name, o->name) == 0) break;
    }
    if (surface && surface->width == cw && surface->height == ch &&
        s > surface->scale - 0.001 && s < surface->scale + 0.001) {
        o->surface = surface;
        return NULL;
    }
    struct output_surface fresh = { .width = cw, .height = ch, .scale = s, .redraw = 1 };
    if (!(fresh.pixels = alloc_canvas(fresh.width, fresh.height))) return "no memory for the output canvas";
    save_surface(NULL);
    use_surface(&fresh);
    const char *why = scaled_font(s);
    if (why == NULL) {
        layout();
        dirty = (struct drm_clip_rect){ 0, 0, (unsigned short)width, (unsigned short)height };
        save_surface(&fresh);
    } else {
        fresh.psf.data = psf.data;
    }
    use_surface(drawing_surface ? drawing_surface : &mirrored);
    if (why != NULL) { free(fresh.pixels); free(fresh.psf.data); return why; }
    if (surface) {
        uint32_t copy_w = surface->width < fresh.width ? surface->width : fresh.width;
        uint32_t copy_h = surface->height < fresh.height ? surface->height : fresh.height;
        for (uint32_t y = 0; y < copy_h; y++)
            memcpy(fresh.pixels + (size_t)y * fresh.width, surface->pixels + (size_t)y * surface->width,
                   (size_t)copy_w * sizeof *fresh.pixels);
        free(surface->pixels); free(surface->presented); free(surface->psf.data);
        fresh.next = surface->next;
        *surface = fresh;
    } else {
        if (!(surface = malloc(sizeof *surface))) { free(fresh.pixels); free(fresh.psf.data); return "no memory for the output canvas"; }
        *surface = fresh;
        surface->next = surfaces;
        surfaces = surface;
    }
    base_copy_z(surface->name, sizeof surface->name, o->name);
    o->surface = surface;
    if (drawing_surface == surface) use_surface(surface);
    return NULL;
}

/* The desktop rectangles of outputs[0..noutputs) (logical_width and
 * logical_height set), placed as monitors.conf has them, as the shared
 * display does (monitor_layout); NULL, or why not. */
static const char *place_outputs(struct monitor_rect *rects)
{
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        struct monitor_conf conf;
        int configured = monitor_conf(o->name, &conf), place = i == 0 ? MONITOR_ORIGIN : MONITOR_RIGHT;
        if (configured) {
            place = monitor_place_from_name(conf.place);
            if (place < 0) place = MONITOR_RIGHT;
        }
        if (o->logical_width < 1) o->logical_width = 1;
        if (o->logical_height < 1) o->logical_height = 1;
        if (configured && conf.has_position &&
            ((int64_t)conf.x + o->logical_width - 1 > INT_MAX ||
             (int64_t)conf.y + o->logical_height - 1 > INT_MAX)) return "output rectangle exceeds coordinate limits";
        rects[i] = (struct monitor_rect){ .name = o->name, .width = o->logical_width,
            .height = o->logical_height, .place = place,
            .has_position = configured && conf.has_position, .x = configured ? conf.x : 0,
            .y = configured ? conf.y : 0 };
    }
    monitor_layout(rects, noutputs);
    return NULL;
}

static const char *extended_layout(void)
{
    struct monitor_rect rects[32];
    if (noutputs > 32) return "too many output rectangles";
    for (uint32_t i = 0; i < noutputs; i++) {
        const char *why = surface_for_output(&outputs[i]);
        if (why) return why;
        struct output *o = &outputs[i];
        monitor_logical_size(o->mode.hdisplay, o->mode.vdisplay, o->surface->scale, o->transform,
                             &o->logical_width, &o->logical_height);
    }
    const char *why = place_outputs(rects);
    if (why) return why;
    for (uint32_t i = 0; i < noutputs; i++) {
        /* A program with some of the screens: where they are on the desktop. */
        for (int k = 0; k < ndesk; k++) {
            if (strcmp(desk[k].name, outputs[i].name) == 0) {
                rects[i].x = desk[k].x; rects[i].y = desk[k].y;
                break;
            }
        }
        if (outputs[i].x != rects[i].x || outputs[i].y != rects[i].y) outputs[i].surface->redraw = 1;
        outputs[i].x = rects[i].x; outputs[i].y = rects[i].y;
    }
    return NULL;
}

static void select_available_surface(void)
{
    selected_output = noutputs ? 0 : -1;
    if (drawing_surface) {
        for (uint32_t i = 0; i < noutputs; i++) {
            if (strcmp(drawing_surface->name, outputs[i].name) == 0) selected_output = (int)i;
        }
    }
    if (selected_output >= 0) {
        drawing_surface = outputs[selected_output].surface;
        use_surface(drawing_surface);
    }
}

static void *array(uint32_t count, size_t each)
{
    return calloc(count ? count : 1, each);
}

/* An imported FB can be retired only after it leaves scanout and the cache. */
static void retire_dmabuf_fb(const struct output *o, uint32_t id)
{
    if (!id || id == o->dmabuf_fb_id || id == o->dmabuf_pending_fb_id) return;
    for (int i = 0; i < SCREEN_DMABUF_SLOTS; i++) if (o->dmabuf_cache_fb[i] == id) return;
    (void)ioctl(card, DRM_IOCTL_MODE_RMFB, &id);
}

static int has_any_dmabuf_fb(const struct output *o)
{
    if (o->dmabuf_fb_id != 0 || o->dmabuf_pending_fb_id != 0) return 1;
    for (int i = 0; i < SCREEN_DMABUF_SLOTS; i++) {
        if (o->dmabuf_cache_fb[i] != 0) return 1;
    }
    return 0;
}

static int set_crtc_fb(int fd, const struct output *o, uint32_t fb_id)
{
    struct drm_mode_crtc set = { .crtc_id = o->crtc_id, .fb_id = fb_id,
                                 .set_connectors_ptr = (uintptr_t)&o->conn_id,
                                 .count_connectors = 1, .mode = o->mode, .mode_valid = 1 };
    return ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set);
}

static int set_crtc(int fd, const struct output *o)
{
    return set_crtc_fb(fd, o, o->front.fb_id);
}

static int queue_flip(int fd, const struct output *o, uint32_t fb_id)
{
    struct drm_mode_crtc_page_flip flip = { .crtc_id = o->crtc_id, .fb_id = fb_id,
        .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = fb_id };
    return ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip);
}

/* Release any active, in-flight, or cached dma-buf framebuffers on output o.
 * restore_crtc != 0 restores the dumb framebuffer before RMFB. */
static void clear_dmabuf_fbs(int fd, struct output *o, int restore_crtc)
{
    int had_scanout = o->dmabuf_fb_id != 0 || o->dmabuf_pending_fb_id != 0;
    if (has_any_dmabuf_fb(o)) {
        if (restore_crtc && had_scanout && o->fb_id != 0 && fd >= 0) (void)set_crtc(fd, o);
        uint32_t ids[SCREEN_DMABUF_SLOTS + 2];
        int nids = 0;
        if (o->dmabuf_pending_fb_id != 0) ids[nids++] = o->dmabuf_pending_fb_id;
        if (o->dmabuf_fb_id != 0) ids[nids++] = o->dmabuf_fb_id;
        for (int i = 0; i < SCREEN_DMABUF_SLOTS; i++) {
            if (o->dmabuf_cache_fb[i] != 0) ids[nids++] = o->dmabuf_cache_fb[i];
            o->dmabuf_cache_fb[i] = 0;
        }
        for (int i = 0; fd >= 0 && i < nids; i++) {
            int dup = 0;
            for (int k = 0; k < i; k++) if (ids[k] == ids[i]) { dup = 1; break; }
            if (!dup) (void)ioctl(fd, DRM_IOCTL_MODE_RMFB, &ids[i]);
        }
    }
    o->dmabuf_pending_fb_id = o->dmabuf_fb_id = o->dmabuf_cache_gen = 0;
    o->dmabuf_active_slot = o->dmabuf_pending_slot = -1;
    o->dmabuf_flip_pending = 0;
}

/* Swap front and back dumb framebuffer metadata once a back-buffer flip lands. */
static void swap_dumb_buffers(struct output *o)
{
    struct dumb_buffer tmp = o->front; o->front = o->back; o->back = tmp;
}

/* A back-buffer PAGE_FLIP that got no vblank in time (CRTC off, event lost):
 * show its target now with a synchronous SETCRTC and make it the front. Front
 * and back bookkeeping then always match the CRTC, so a late flip event for the
 * old target can never land on the buffer that is being written next. */
static void shm_settle_target(struct output *o)
{
    o->shm_flip_pending = 0;
    if (card >= 0 && o->back_fb_id != 0 && set_crtc_fb(card, o, o->back_fb_id) == 0)
        swap_dumb_buffers(o);
}

static void dumb_destroy(int fd, struct dumb_buffer *b)
{
    if (b->map) munmap(b->map, (size_t)b->map_size);
    if (fd >= 0) {
        if (b->fb_id) ioctl(fd, DRM_IOCTL_MODE_RMFB, &b->fb_id);
        if (b->handle) {
            struct drm_mode_destroy_dumb d = { .handle = b->handle };
            ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
        }
    }
    *b = (struct dumb_buffer){ 0 };
}

/* Each successful step owns its resources immediately, including on failure. */
static const char *dumb_create(int fd, uint32_t w, uint32_t h, struct dumb_buffer *b)
{
    struct drm_mode_create_dumb dumb = { .width = w, .height = h, .bpp = 32 };
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0)
        return "DRM_IOCTL_MODE_CREATE_DUMB failed";
    *b = (struct dumb_buffer){ .handle = dumb.handle, .pitch = dumb.pitch, .map_size = dumb.size };
    const char *why = "invalid dumb buffer size";
    if (dumb.pitch < w * 4u || dumb.pitch % 4 != 0 ||
        dumb.size < (uint64_t)dumb.pitch * h || dumb.size > SIZE_MAX) {
        errno = EINVAL;
        goto fail;
    }
    struct drm_mode_fb_cmd f = { .width = w, .height = h, .pitch = dumb.pitch,
                                .bpp = 32, .depth = 24, .handle = dumb.handle };
    why = "DRM_IOCTL_MODE_ADDFB failed";
    if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &f) < 0) goto fail;
    b->fb_id = f.fb_id;
    struct drm_mode_map_dumb m = { .handle = dumb.handle };
    why = "DRM_IOCTL_MODE_MAP_DUMB failed";
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m) < 0) goto fail;
    void *p = mmap(NULL, (size_t)dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
    if (p != MAP_FAILED) { b->map = p; return NULL; }
    why = "cannot map the dumb buffer";
fail: {
        int err = errno;
        dumb_destroy(fd, b);
        errno = err;
        return why;
    }
}

static const char *create_output(int fd, struct output *o)
{
    return dumb_create(fd, o->mode.hdisplay, o->mode.vdisplay, &o->front);
}

static void destroy_output(int fd, struct output *o)
{
    clear_dmabuf_fbs(fd, o, 1);
    dumb_destroy(fd, &o->back);
    o->shm_flip_pending = o->shm_flip_broken = 0;
    dumb_destroy(fd, &o->front);
}

static void clear_outputs(int fd)
{
    if (extended) save_surface(NULL);
    cursor_drop(fd);
    for (uint32_t i = 0; i < noutputs; i++) {
        destroy_output(fd, &outputs[i]);
        free(outputs[i].modes);
    }
    free(outputs);
    outputs = NULL;
    noutputs = 0;
}

enum connector_probe { PROBE_CACHED, PROBE_LEASE, PROBE_FORCE };

/* 1: usable connector, 0: disconnected/unavailable, -1: allocation failed.
 * On a lease, GETENCODER filters possible_crtcs to the visible CRTC list.
 * Passing count_modes > 0 first uses DRM's cached mode list (drmModeGetConnectorCurrent
 * semantics), avoiding synchronous DDC/EDID probes on every task switch.
 * Probe immediately for discovery/refresh, try cached state for a lease
 * and fall back to probing, or use cached state only for the hybrid try. */
static int read_output(int fd, uint32_t id, struct output *o, enum connector_probe probe)
{
    for (int retry = 0; retry < 4; retry++) {
        struct drm_mode_modeinfo stack_modes[64];
        uint32_t stack_encs[8];
        struct drm_mode_get_connector c = { .connector_id = id };
        int used_stack = 0;
        if (probe != PROBE_FORCE) {
            c.count_modes = 64;
            c.modes_ptr = (uintptr_t)stack_modes;
            c.count_encoders = 8;
            c.encoders_ptr = (uintptr_t)stack_encs;
            used_stack = 1;
        }
        double t0 = base_monotonic();
        int got = ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
        double elapsed = base_monotonic() - t0;
        if (elapsed >= 0.1) {
            say("screen: connector %u: initial query %.0f ms (result %d, state %u)",
                id, elapsed * 1000, got, c.connection);
        }
        if (got < 0) {
            return 0;
        }
        if (used_stack && (c.connection == 3 || (c.connection == 1 && c.count_modes == 0))) {
            /* A hybrid preference is speculative; leave unknown connectors
             * to the existing fallback. On a lease, keep the old probe. */
            if (probe == PROBE_CACHED) return 0;
            c = (struct drm_mode_get_connector){ .connector_id = id };
            used_stack = 0;
            got = ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
            if (got < 0) {
                return 0;
            }
        }
        if (c.connection != 1 || c.count_modes == 0) {
            return 0; /* 1 = connected */
        }
        uint32_t nm = c.count_modes, ne = c.count_encoders;
        struct drm_mode_modeinfo *modes = array(nm, sizeof *modes);
        uint32_t *encs = array(ne, sizeof *encs);
        if (modes == NULL || encs == NULL) {
            free(modes);
            free(encs);
            return -1;
        }
        if (used_stack && nm <= 64 && ne <= 8) {
            memcpy(modes, stack_modes, nm * sizeof *modes);
            if (ne > 0) memcpy(encs, stack_encs, ne * sizeof *encs);
        } else {
            c.modes_ptr = (uintptr_t)modes;
            c.encoders_ptr = (uintptr_t)encs;
            c.count_props = 0;
            int ok = ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
            if (ok < 0 || c.connection != 1 || c.count_modes == 0) {
                free(modes);
                free(encs);
                return 0;
            }
            if (c.count_modes > nm || c.count_encoders > ne) {
                free(modes);
                free(encs);
                continue;
            }
        }
        *o = (struct output){ .conn_id = id, .dmabuf_active_slot = -1, .dmabuf_pending_slot = -1 };
        snprintf(o->name, sizeof o->name, "%s-%u", drm_connector_type_name(c.connector_type),
                 c.connector_type_id);
        o->internal = monitor_internal(o->name);
        struct monitor_conf conf;
        int configured = monitor_conf(o->name, &conf);
        int panel = drm_panel_transform(fd, id);
        o->panel = panel > 0 ? panel & 3 : 0;
        o->transform = output_resolve_transform(o, configured, &conf);
        /* Consider every encoder, not just the currently attached one. */
        for (uint32_t e = 0; e <= c.count_encoders; e++) {
            uint32_t eid = e == c.count_encoders ? c.encoder_id : encs[e];
            if (eid == 0) {
                continue;
            }
            struct drm_mode_get_encoder enc = { .encoder_id = eid };
            if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0) {
                o->possible_crtcs |= enc.possible_crtcs;
                if (eid == c.encoder_id) {
                    o->preferred_crtc = enc.crtc_id;
                    struct drm_mode_crtc current = { .crtc_id = enc.crtc_id };
                    if (enc.crtc_id && ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &current) == 0 && current.mode_valid) {
                        o->current_mode = current.mode;
                    }
                }
            }
        }
        int chosen = monitor_mode_choose(modes, c.count_modes, &o->current_mode,
                                         configured ? conf.width : 0, configured ? conf.height : 0,
                                         configured ? conf.refresh_mhz : 0);
        if (chosen < 0) {
            if (configured) say("screen: %s: saved mode %dx%d@%d mHz is not advertised; keeping an available mode",
                                o->name, conf.width, conf.height, conf.refresh_mhz);
            chosen = monitor_mode_choose(modes, c.count_modes, &o->current_mode, 0, 0, 0);
        }
        if (chosen >= 0) o->mode = modes[chosen];
        free(encs);
        if (!o->mode.hdisplay || !o->possible_crtcs) {
            free(modes);
            return 0;
        }
        o->modes = modes;
        o->nmodes = c.count_modes;
        return 1;
    }
    return 0;
}

/* Greedily use a free CRTC, then move earlier choices along augmenting paths.
 * This covers the maximum number of connectors without sharing a CRTC.
 * Internal panels have no matching priority; they only choose logical size. */
static int match_output(struct output *list, uint32_t index, const uint32_t *crtcs,
                        uint32_t count, uint32_t owners[32], uint32_t *seen)
{
    struct output *o = &list[index];
    uint32_t first = 0;
    for (uint32_t k = 0; k < count; k++) {
        if (crtcs[k] == o->preferred_crtc) {
            first = k;
            break;
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t j = 0; j < count; j++) {
            uint32_t k = (first + j) % count, bit = 1u << k;
            if (!(o->possible_crtcs & bit) || (*seen & bit) ||
                (pass == 0 && owners[k] != UINT32_MAX)) {
                continue;
            }
            *seen |= bit;
            if (owners[k] == UINT32_MAX ||
                match_output(list, owners[k], crtcs, count, owners, seen)) {
                owners[k] = index;
                o->crtc_id = crtcs[k];
                return 1;
            }
        }
    }
    return 0;
}

static const char *find_outputs(int fd, enum connector_probe probe)
{
    struct drm_mode_card_res res;
    uint32_t *connectors, *crtcs;
    const char *why = drm_read_resources(fd, &res, &connectors, &crtcs, 0);
    if (why != NULL) {
        return why;
    }
    struct output *list = array(res.count_connectors, sizeof *list);
    uint32_t count = 0;
    if (list == NULL) {
        why = "no memory for DRM outputs";
        goto done;
    }
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        int found = read_output(fd, connectors[i], &list[count], probe);
        if (found < 0) {
            why = "no memory for connector modes";
            goto done;
        }
        count += found != 0;
    }
    uint32_t owners[32]; /* possible_crtcs is a 32-bit mask, including on leases */
    for (uint32_t k = 0; k < 32; k++) {
        owners[k] = UINT32_MAX;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t seen = 0;
        match_output(list, i, crtcs, res.count_crtcs < 32 ? res.count_crtcs : 32,
                     owners, &seen);
    }
    uint32_t used = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (list[i].crtc_id != 0) {
            list[used++] = list[i];
        } else {
            say("screen: connector %u has no available CRTC", list[i].conn_id);
            free(list[i].modes);
            list[i].modes = NULL;
        }
    }
    if (used == 0) {
        why = "no connected output with a compatible CRTC";
        goto done;
    }
    /* Prefer the first selected internal panel only for logical size and the
     * single-output lease fallback. Keep resource order otherwise. */
    for (uint32_t i = 0; i < used; i++) {
        if (list[i].internal) {
            struct output first = list[i];
            memmove(list + 1, list, (size_t)i * sizeof *list);
            list[0] = first;
            break;
        }
    }
    outputs = list;
    noutputs = used;
    list = NULL;

done:
    if (list) {
        for (uint32_t i = 0; i < count; i++) free(list[i].modes);
    }
    free(list);
    free(connectors);
    free(crtcs);
    return why;
}

/* Log what a card is: its driver and every connector with its state, to see
 * why no output was found. */
static void describe_card(int fd, const char *path)
{
    static const char *const states[] = { "?", "connected", "disconnected", "unknown" };
    char name[32] = "";
    struct drm_version v = { .name = name, .name_len = sizeof name - 1 };
    struct drm_mode_card_res res = { 0 };
    char line[400];
    size_t len;

    ioctl(fd, DRM_IOCTL_VERSION, &v);
    len = (size_t)snprintf(line, sizeof line, "screen: %s is %s:", path, name[0] ? name : "?");
    uint32_t *connectors;
    const char *error = drm_read_resources(fd, &res, &connectors, NULL, 0);
    if (error) {
        say("%s %s", line, error);
        return;
    }
    for (uint32_t i = 0; i < res.count_connectors && len < sizeof line; i++) {
        struct drm_mode_get_connector c = { .connector_id = connectors[i] };
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) {
            continue;
        }
        len += (size_t)snprintf(line + len, sizeof line - len, " %s-%u %s (%u modes)",
                                drm_connector_type_name(c.connector_type), c.connector_type_id, c.connection < 4 ? states[c.connection] : "?",
                                c.count_modes);
    }
    say("%s%s", line, res.count_connectors ? "" : " no connectors");
    free(connectors);
}

static void mark_all(void)
{
    dirty = (struct drm_clip_rect){ 0, 0, (unsigned short)width, (unsigned short)height };
    presented_valid = 0;
    active_bar.valid = 0;
    if (extended) {
        for (uint32_t i = 0; i < noutputs; i++) {
            struct output_surface *s = outputs[i].surface;
            if (s) {
                s->dirty = (struct drm_clip_rect){ 0, 0, (unsigned short)s->width, (unsigned short)s->height };
                s->presented_valid = 0;
                s->bar.valid = 0;
            }
        }
    }
}

/* Tighten logical damage against the last-flushed snapshot so full-screen
 * redraws only upload rows and columns whose pixels actually changed. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static int present_diff(const uint32_t *src, uint32_t w, uint32_t h, struct drm_clip_rect clip,
                        const uint32_t *snap, uint32_t snap_w, uint32_t snap_h, int valid,
                        struct drm_clip_rect *out)
{
    uint32_t x0 = clip.x1 < w ? clip.x1 : w;
    uint32_t y0 = clip.y1 < h ? clip.y1 : h;
    uint32_t x1 = clip.x2 <= w ? clip.x2 : w;
    uint32_t y1 = clip.y2 <= h ? clip.y2 : h;
    if (x0 >= x1 || y0 >= y1) {
        return 0;
    }
    if (!valid || snap == NULL || snap_w != w || snap_h != h) {
        *out = (struct drm_clip_rect){ (unsigned short)x0, (unsigned short)y0,
                                       (unsigned short)x1, (unsigned short)y1 };
        return 1;
    }
    size_t row_bytes_n = (size_t)(x1 - x0) * sizeof *src;
    uint32_t dy0 = y0;
    while (dy0 < y1 &&
           memcmp(src + (size_t)dy0 * w + x0, snap + (size_t)dy0 * w + x0, row_bytes_n) == 0) {
        dy0++;
    }
    if (dy0 >= y1) {
        return 0;
    }
    uint32_t dy1 = y1;
    while (dy1 > dy0 + 1 &&
           memcmp(src + (size_t)(dy1 - 1) * w + x0, snap + (size_t)(dy1 - 1) * w + x0, row_bytes_n) == 0) {
        dy1--;
    }
    uint32_t dx0 = x1, dx1 = x0;
    for (uint32_t y = dy0; y < dy1; y++) {
        const uint32_t *a = src + (size_t)y * w;
        const uint32_t *b = snap + (size_t)y * w;
        if (dx0 > x0 && memcmp(a + x0, b + x0, (size_t)(dx0 - x0) * sizeof *src) != 0) {
            uint32_t x = x0;
            while (x < dx0 && a[x] == b[x]) x++;
            dx0 = x;
        }
        uint32_t rlim = dx1 > dx0 ? dx1 : dx0;
        if (rlim < x1 && memcmp(a + rlim, b + rlim, (size_t)(x1 - rlim) * sizeof *src) != 0) {
            uint32_t x = x1;
            while (x > rlim && a[x - 1] == b[x - 1]) x--;
            if (x > dx1) dx1 = x;
        } else if (dx1 <= dx0 && dx0 < x1) {
            dx1 = dx0 + 1;
        }
        if (dx0 == x0 && dx1 == x1) {
            break;
        }
    }
    *out = (struct drm_clip_rect){ (unsigned short)dx0, (unsigned short)dy0,
                                   (unsigned short)dx1, (unsigned short)dy1 };
    return 1;
}

static void present_commit(const uint32_t *src, uint32_t w, uint32_t h, struct drm_clip_rect rect,
                           uint32_t **snap, uint32_t *snap_w, uint32_t *snap_h, int *valid)
{
    uint64_t total = (uint64_t)w * h;
    if (total == 0 || total > SIZE_MAX / sizeof *src) {
        drop_presented(snap, snap_w, snap_h, valid);
        return;
    }
    if (*snap == NULL || *snap_w != w || *snap_h != h) {
        uint32_t *buf = malloc((size_t)total * sizeof *src);
        if (buf == NULL) {
            drop_presented(snap, snap_w, snap_h, valid);
            return;
        }
        free(*snap);
        *snap = buf;
        *snap_w = w;
        *snap_h = h;
        memcpy(buf, src, (size_t)total * sizeof *src);
        *valid = 1;
        return;
    }
    if (!*valid) {
        memcpy(*snap, src, (size_t)total * sizeof *src);
        *valid = 1;
        return;
    }
    uint32_t x0 = rect.x1 < w ? rect.x1 : w;
    uint32_t y0 = rect.y1 < h ? rect.y1 : h;
    uint32_t x1 = rect.x2 <= w ? rect.x2 : w;
    uint32_t y1 = rect.y2 <= h ? rect.y2 : h;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    if (x0 == 0 && x1 == w) {
        memcpy(*snap + (size_t)y0 * w, src + (size_t)y0 * w,
               (size_t)(y1 - y0) * w * sizeof *src);
        return;
    }
    size_t span_bytes = (size_t)(x1 - x0) * sizeof *src;
    for (uint32_t y = y0; y < y1; y++) {
        memcpy(*snap + (size_t)y * w + x0, src + (size_t)y * w + x0, span_bytes);
    }
}

/* Nonzero dimensions, aspect-preserving integer fit, centered in the output. */
static struct drm_clip_rect fit_rect(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
    uint32_t w = dw, h = dh;
    if ((uint64_t)dw * sh <= (uint64_t)dh * sw) {
        h = (uint32_t)((uint64_t)dw * sh / sw);
        if (h == 0) h = 1;
    } else {
        w = (uint32_t)((uint64_t)dh * sw / sh);
        if (w == 0) w = 1;
    }
    uint32_t x = (dw - w) / 2, y = (dh - h) / 2;
    return (struct drm_clip_rect){ (unsigned short)x, (unsigned short)y,
                                  (unsigned short)(x + w), (unsigned short)(y + h) };
}

/* Map a rectangle in logical picture-orientation output coordinates (pw x ph)
 * into native buffer coordinates (dw x dh) under wl_output transform 0..3.
 * Native pixel (nx, ny) displays picture-orientation pixel (tx, ty) where
 *   transform 0: tx = nx,            ty = ny
 *   transform 1: tx = pw - 1 - ny,   ty = nx            (90° CCW)
 *   transform 2: tx = pw - 1 - nx,   ty = ph - 1 - ny   (180°)
 *   transform 3: tx = ny,            ty = ph - 1 - nx   (270° CCW)
 * which matches monitor_transform_point on pixel centers ((x + 0.5) / N). */
static struct drm_clip_rect rect_to_native(struct drm_clip_rect r, uint32_t dw, uint32_t dh, int transform)
{
    if (r.x1 >= r.x2 || r.y1 >= r.y2) return (struct drm_clip_rect){ 0 };
    uint32_t x1 = r.x1, y1 = r.y1, x2 = r.x2, y2 = r.y2;
    switch (transform & 3) {
    case 1: return (struct drm_clip_rect){ (unsigned short)y1, (unsigned short)(dh - x2),
                                           (unsigned short)y2, (unsigned short)(dh - x1) };
    case 2: return (struct drm_clip_rect){ (unsigned short)(dw - x2), (unsigned short)(dh - y2),
                                           (unsigned short)(dw - x1), (unsigned short)(dh - y1) };
    case 3: return (struct drm_clip_rect){ (unsigned short)(dw - y2), (unsigned short)x1,
                                           (unsigned short)(dw - y1), (unsigned short)x2 };
    default: return r;
    }
}

/* Sample a single pixel from src (sw x sh) fitted into picture-orientation
 * output (pw x ph) at native buffer coordinates (nx, ny) under transform 0..3. */
static inline uint32_t sample_native_pixel(const uint32_t *src, uint32_t sw, uint32_t sh,
                                           uint32_t dw, uint32_t dh, struct drm_clip_rect fit,
                                           int transform, uint32_t nx, uint32_t ny)
{
    int px = (int)nx, py = (int)ny;
    monitor_transform_pixel(transform & 3, 0, (int)dw, (int)dh, &px, &py);
    uint32_t tx = (uint32_t)px, ty = (uint32_t)py;
    if (tx < fit.x1 || tx >= fit.x2 || ty < fit.y1 || ty >= fit.y2) return 0;
    uint32_t fw = fit.x2 - fit.x1, fh = fit.y2 - fit.y1;
    uint32_t sx = fw == sw ? (tx - fit.x1) : (uint32_t)((uint64_t)(tx - fit.x1) * sw / fw);
    uint32_t sy = fh == sh ? (ty - fit.y1) : (uint32_t)((uint64_t)(ty - fit.y1) * sh / fh);
    return src[(uint64_t)sy * sw + sx];
}

/* Copy a native-coordinate clip of a transformed output into its dumb buffer.
 * Writes are kept sequential per native row in cached RAM before memcpy to the
 * dumb buffer (often WC VRAM); 90/270 1:1 copies transpose in 32x32 tiles so
 * both source reads and destination writes stay cache-friendly. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static void copy_fit_clip_turned(uint8_t *dst, uint32_t pitch, uint32_t dw, uint32_t dh,
                                 const uint32_t *src, uint32_t sw, uint32_t sh,
                                 struct drm_clip_rect fit, struct drm_clip_rect nclip, int transform)
{
    if (nclip.x1 >= nclip.x2 || nclip.y1 >= nclip.y2) return;
    transform &= 3;
    uint32_t fw = fit.x2 - fit.x1, fh = fit.y2 - fit.y1;
    int one_to_one = fit.x1 == 0 && fit.y1 == 0 && fw == sw && fh == sh;
    uint32_t span = nclip.x2 - nclip.x1;
    if (transform == 0) {
        uint32_t size = span * sizeof *src;
        if (one_to_one && nclip.x2 <= sw && nclip.y2 <= sh) {
            for (uint32_t y = nclip.y1; y < nclip.y2; y++)
                memcpy(dst + (uint64_t)y * pitch + nclip.x1 * 4u, src + (uint64_t)y * sw + nclip.x1, size);
            return;
        }
        uint32_t left = nclip.x1 > fit.x1 ? nclip.x1 : fit.x1;
        uint32_t right = nclip.x2 < fit.x2 ? nclip.x2 : fit.x2;
        uint32_t fspan = right > left ? right - left : 0;
        uint32_t stack_xmap[4096], stack_row[4096];
        uint32_t *xmap = fspan <= 4096 ? stack_xmap : malloc((size_t)fspan * sizeof *xmap);
        uint32_t *row = size <= sizeof stack_row ? stack_row : malloc(size);
        for (uint32_t i = 0; xmap && i < fspan; i++) xmap[i] = (uint32_t)((uint64_t)(left - fit.x1 + i) * sw / fw);
        for (uint32_t y = nclip.y1; y < nclip.y2; y++) {
            uint32_t *line = (uint32_t *)(dst + (uint64_t)y * pitch + nclip.x1 * 4u);
            if (!fspan || y < fit.y1 || y >= fit.y2) { memset(line, 0, size); continue; }
            const uint32_t *s = src + (uint64_t)((uint64_t)(y - fit.y1) * sh / fh) * sw;
            uint32_t *out = row ? row : line;
            uint32_t start = left - nclip.x1, end = right - nclip.x1;
            if (start) memset(out, 0, start * sizeof *out);
            for (uint32_t i = 0; i < fspan; i++)
                out[start + i] = s[xmap ? xmap[i] : (uint64_t)(left - fit.x1 + i) * sw / fw];
            if (end * sizeof *out < size) memset(out + end, 0, size - end * sizeof *out);
            if (row) memcpy(line, row, size);
        }
        if (xmap != stack_xmap) free(xmap);
        if (row != stack_row) free(row);
        return;
    }
    if (one_to_one && (transform == 1 || transform == 3)) {
        enum { TILE = 32 };
        uint32_t tile[TILE][TILE];
        for (uint32_t ty0 = nclip.y1; ty0 < nclip.y2; ty0 += TILE) {
            uint32_t th = nclip.y2 - ty0 < TILE ? nclip.y2 - ty0 : TILE;
            for (uint32_t tx0 = nclip.x1; tx0 < nclip.x2; tx0 += TILE) {
                uint32_t tw = nclip.x2 - tx0 < TILE ? nclip.x2 - tx0 : TILE;
                if (transform == 1) {
                    /* nx -> sy = nx; ny -> sx = sw - 1 - ny */
                    for (uint32_t j = 0; j < tw; j++) {
                        const uint32_t *srow = src + (uint64_t)(tx0 + j) * sw;
                        for (uint32_t i = 0; i < th; i++) tile[i][j] = srow[sw - 1u - (ty0 + i)];
                    }
                } else {
                    /* nx -> sy = sh - 1 - nx; ny -> sx = ny */
                    for (uint32_t j = 0; j < tw; j++) {
                        const uint32_t *srow = src + (uint64_t)(sh - 1u - (tx0 + j)) * sw;
                        for (uint32_t i = 0; i < th; i++) tile[i][j] = srow[ty0 + i];
                    }
                }
                for (uint32_t i = 0; i < th; i++) {
                    memcpy(dst + (uint64_t)(ty0 + i) * pitch + (uint64_t)tx0 * 4u, tile[i], (size_t)tw * 4u);
                }
            }
        }
        return;
    }
    uint32_t stack_row[4096];
    uint32_t *row = span <= 4096 ? stack_row : malloc((size_t)span * sizeof *row);
    if (one_to_one && transform == 2) {
        for (uint32_t ny = nclip.y1; ny < nclip.y2; ny++) {
            const uint32_t *srow = src + (uint64_t)(sh - 1u - ny) * sw;
            uint32_t *line = (uint32_t *)(dst + (uint64_t)ny * pitch + (uint64_t)nclip.x1 * 4u);
            uint32_t *out = row ? row : line;
            for (uint32_t i = 0; i < span; i++) out[i] = srow[sw - 1u - (nclip.x1 + i)];
            if (row) memcpy(line, row, (size_t)span * 4u);
        }
    } else {
        for (uint32_t ny = nclip.y1; ny < nclip.y2; ny++) {
            uint32_t *line = (uint32_t *)(dst + (uint64_t)ny * pitch + (uint64_t)nclip.x1 * 4u);
            uint32_t *out = row ? row : line;
            for (uint32_t i = 0; i < span; i++) {
                out[i] = sample_native_pixel(src, sw, sh, dw, dh, fit, transform, nclip.x1 + i, ny);
            }
            if (row) memcpy(line, row, (size_t)span * 4u);
        }
    }
    if (row != stack_row) free(row);
}

static struct drm_clip_rect copy_picture(uint8_t *dst, uint32_t pitch, uint32_t dw, uint32_t dh,
                                         const uint32_t *src, uint32_t sw, uint32_t sh,
                                         struct drm_clip_rect clip, int transform)
{
    transform &= 3;
    uint32_t pw = (transform & 1) ? dh : dw;
    uint32_t ph = (transform & 1) ? dw : dh;
    struct drm_clip_rect fit = fit_rect(sw, sh, pw, ph);
    uint32_t fw = fit.x2 - fit.x1, fh = fit.y2 - fit.y1;
    if (pw != sw || ph != sh) {
        if (clip.x1 == 0 && clip.y1 == 0 && clip.x2 >= sw && clip.y2 >= sh) {
            clip = (struct drm_clip_rect){ 0, 0, (unsigned short)pw, (unsigned short)ph };
        } else {
            uint32_t x0 = clip.x1 < sw ? clip.x1 : sw, x1 = clip.x2 < sw ? clip.x2 : sw;
            uint32_t y0 = clip.y1 < sh ? clip.y1 : sh, y1 = clip.y2 < sh ? clip.y2 : sh;
            clip = (struct drm_clip_rect){
                fit.x1 + ((uint64_t)x0 * fw + sw - 1) / sw,
                fit.y1 + ((uint64_t)y0 * fh + sh - 1) / sh,
                fit.x1 + ((uint64_t)x1 * fw + sw - 1) / sw,
                fit.y1 + ((uint64_t)y1 * fh + sh - 1) / sh,
            };
            if (clip.x1 >= clip.x2 || clip.y1 >= clip.y2) return (struct drm_clip_rect){0};
        }
    }
    struct drm_clip_rect nclip = rect_to_native(clip, dw, dh, transform);
    copy_fit_clip_turned(dst, pitch, dw, dh, src, sw, sh, fit, nclip, transform);
    return nclip;
}

/* Retry only advertised timings: first the previous active mode, then modes
 * with strictly lower pixel-clock demand. Desired configuration stays saved. */
static uint64_t mode_cost(const struct drm_mode_modeinfo *m)
{
    if (m->clock) return (uint64_t)m->clock * 1000000;
    return (uint64_t)m->hdisplay * m->vdisplay * (unsigned)monitor_mode_millihz(m);
}

static const char *enable_output(int fd, struct output *o)
{
    struct drm_mode_modeinfo requested = o->mode;
    uint64_t below = mode_cost(&requested);
    const char *error = NULL;
    int active = 1;
    for (uint32_t attempt = 0; attempt <= o->nmodes + 1; attempt++) {
        error = extended ? surface_for_output(o) : NULL;
        if (!error) error = create_output(fd, o);
        if (error) { destroy_output(fd, o); return error; }
        /* Never enable an unpopulated framebuffer, including fallback. */
        const uint32_t *src;
        uint32_t sw, sh;
        output_source(o, &src, &sw, &sh);
        copy_picture(o->map, o->pitch, o->mode.hdisplay, o->mode.vdisplay,
                     src, sw, sh, (struct drm_clip_rect){ 0, 0, (unsigned short)sw, (unsigned short)sh },
                     o->transform);
        if (set_crtc(fd, o) == 0) {
            if (!monitor_mode_same(&o->mode, &requested)) {
                say("screen: %s: requested %ux%u@%d mHz unavailable; using %ux%u@%d mHz (saved setting kept)",
                    o->name, requested.hdisplay, requested.vdisplay, monitor_mode_millihz(&requested),
                    o->mode.hdisplay, o->mode.vdisplay, monitor_mode_millihz(&o->mode));
            }
            return NULL;
        }
        error = "DRM_IOCTL_MODE_SETCRTC failed";
        destroy_output(fd, o);
        int next = -1;
        if (active && o->current_mode.hdisplay && !monitor_mode_same(&o->current_mode, &o->mode)) {
            next = monitor_mode_choose(o->modes, o->nmodes, NULL, o->current_mode.hdisplay,
                                       o->current_mode.vdisplay, monitor_mode_millihz(&o->current_mode));
        }
        if (next < 0) {
            uint64_t cost = 0;
            for (uint32_t i = 0; i < o->nmodes; i++) {
                const struct drm_mode_modeinfo *m = &o->modes[i];
                uint64_t demand = mode_cost(m);
                if (!m->hdisplay || !m->vdisplay || monitor_mode_same(m, &o->mode) || demand >= below) continue;
                if (next < 0 || demand > cost) { next = (int)i; cost = demand; }
            }
        }
        active = 0;
        if (next < 0) break;
        o->mode = o->modes[next];
        uint64_t demand = mode_cost(&o->mode);
        if (demand < below) below = demand;
    }
    return error;
}

/* Show the current picture on the outputs of this fd (native per-output
 * canvases in extended mode, one fitted canvas otherwise). */
static const char *show(int fd)
{
    const char *why = "no usable output buffers";
    uint32_t orig_noutputs = noutputs, used = 0;
    int resized_fallback = 0, any_mode_changed = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        int old_w = o->mode.hdisplay, old_h = o->mode.vdisplay;
        const char *error = enable_output(fd, o);
        if (error != NULL) {
            why = error;
            say("screen: connector %u unavailable: %s", o->conn_id, error);
            destroy_output(fd, o);
            free(o->modes); o->modes = NULL;
            continue;
        }
        if (old_w != o->mode.hdisplay || old_h != o->mode.vdisplay) {
            any_mode_changed = 1;
            if (used == 0) resized_fallback = 1;
        }
        outputs[used++] = *o;
    }
    noutputs = used;
    if (used == 0) { clear_outputs(fd); card = -1; return why; }
    card = fd; lent = 0;
    if (!extended && resized_fallback) {
        uint32_t w, h;
        output_canvas_size(&outputs[0], &w, &h);
        if (width != w || height != h) {
            uint32_t *picture = alloc_canvas(w, h);
            if (picture) {
                copy_picture((uint8_t *)picture, w * 4u, w, h, shadow, width, height,
                             (struct drm_clip_rect){ 0, 0, (unsigned short)width, (unsigned short)height }, 0);
                free(shadow);
                shadow = picture; width = w; height = h;
                drop_presented(&presented, &presented_w, &presented_h, &presented_valid);
                layout();
            } else {
                say("screen: fallback canvas allocation failed; fitting the previous canvas");
            }
        }
    }
    if (extended) {
        if (any_mode_changed || used != orig_noutputs) {
            const char *layout_error = extended_layout();
            if (layout_error) say("screen: fallback layout: %s", layout_error);
        }
        select_available_surface();
    }
    mark_all();
    screen_flush();
    cursor_put(fd);
    return NULL;
}

/* Refresh the outputs and match the drawing size to the first selected one.
 * A take is followed by K_SHOWN, so programs lay out and draw it again. */
static const char *prepare_outputs(int fd, enum connector_probe probe)
{
    monitor_profiles_select_sysfs();
    const char *why = find_outputs(fd, probe);
    if (why != NULL) return why;
    if (extended) {
        /* Never an output without a canvas: one whose canvas cannot be made
         * is dropped, as show drops one without a buffer; other errors leave
         * none. */
        uint32_t used = 0;
        for (uint32_t i = 0; i < noutputs; i++) {
            const char *error = surface_for_output(&outputs[i]);
            if (error != NULL) {
                why = error;
                say("screen: %s unavailable: %s", outputs[i].name, error);
                free(outputs[i].modes); outputs[i].modes = NULL;
                continue;
            }
            outputs[used++] = outputs[i];
        }
        noutputs = used;
        if (used > 0) why = extended_layout();
        if (why != NULL) clear_outputs(fd);
        return why;
    }
    uint32_t w, h;
    output_canvas_size(&outputs[0], &w, &h);
    if (shadow == NULL || width != w || height != h) {
        uint32_t *picture = alloc_canvas(w, h);
        if (picture == NULL) { clear_outputs(fd); return "no memory for the shadow buffer"; }
        struct monitor_conf mc;
        double s = noutputs > 0 && monitor_conf(outputs[0].name, &mc) && mc.scale > 0 ? mc.scale : 1.0;
        if ((why = scaled_font(s)) != NULL) { free(picture); clear_outputs(fd); return why; }
        free(shadow);
        shadow = picture; width = w; height = h; scale = s;
        drop_presented(&presented, &presented_w, &presented_h, &presented_valid);
        layout();
    }
    return NULL;
}

/* A window on the shared display (LOCACHY_BACKEND=wayland, wayland-backend.c)
 * instead of screens: one canvas, the window's size in pixels at its scale.
 * No DRM, lease or process-1 control is used; a new size is K_SHOWN. The
 * desktop has its own bar, so a window has none: the canvas keeps the top
 * bar's rows above the window (programs lay out as on a screen, their first
 * row of content at the window's top), screen_bar draws nothing, and those
 * rows are never shown. */
static int window_mode;
static uint32_t window_hidden; /* the top bar's pixel rows, above the window */

/* The terminal backend's own mode (tty-backend.c); none without it. */
static inline int tty_on(void)
{
#ifdef CONFIG_TTY
    return tty_backend_active() != TTY_MODE_NONE;
#else
    return 0;
#endif
}

static inline int tty_cell_mode(void)
{
#ifdef CONFIG_TTY
    return tty_backend_cell_mode();
#else
    return 0;
#endif
}

void screen_direct_only(void)
{
#ifdef CONFIG_TTY
    tty_backend_forbid_auto();
#endif
}

int screen_window_top(void)
{
    return window_mode ? (int)window_hidden : 0;
}

#if defined(CONFIG_TTY) || defined(CONFIG_WAYLAND)
/* One canvas of w x h pixels at scale s, for a terminal's pixel image or a
 * window; with_bar keeps the top bar's rows above it (a window: the
 * desktop's own bar is shown instead). The text at this scale first: the
 * hidden bar's height follows it. */
static int pixel_resize(int w, int h, double s, int with_bar)
{
    if (w < 1 || h < 1 || w > 16384 || h > 16384) return -1;
    if (s < 0.5 || s > 8) s = 1.0;
    if ((psf.data == NULL || s < scale - 0.001 || s > scale + 0.001) && scaled_font(s) != NULL &&
        psf.data == NULL) {
        return -1; /* no font at all; one that cannot be scaled stays */
    }
    uint32_t hidden = with_bar ? glyph_h * 3 / 2 : 0;
    uint32_t *picture = calloc((size_t)w * ((size_t)h + hidden), sizeof *picture);
    if (picture == NULL) {
        layout(); /* the old canvas, with the text as it is now */
        return -1;
    }
    free(shadow);
    shadow = picture;
    width = (uint32_t)w;
    height = (uint32_t)h + hidden;
    window_hidden = hidden;
    scale = s;
    drop_presented(&presented, &presented_w, &presented_h, &presented_valid);
    layout();
    mark_all();
    return 0;
}
#endif

#ifdef CONFIG_TTY
static int tty_pixel_resize(int w, int h, double s)
{
    return pixel_resize(w, h, s, 0);
}

static int tty_cell_resize(int c, int r)
{
    if (c < 1 || r < 1) return -1;
    free(shadow);
    shadow = NULL;
    drop_presented(&presented, &presented_w, &presented_h, &presented_valid);
    width = (uint32_t)c;
    height = (uint32_t)r;
    window_hidden = 0;
    glyph_w = 0;
    glyph_h = 0;
    top = 0;
    bar_h = 0;
    scale = 1.0;
    cols = c;
    rows = r;
    active_bar.valid = 0;
    return 0;
}
#endif

#ifdef CONFIG_WAYLAND
static int window_new_size;

static int window_resize(int w, int h, double s)
{
    if (pixel_resize(w, h, s, 1) < 0) return -1;
    window_new_size = 1;
    return 0;
}

static void window_frame(void)
{
    screen_flush();
}

int screen_window_shown(void)
{
    int shown = window_new_size;
    window_new_size = 0;
    return shown;
}
#endif

/* Pure-sysfs DRM card enumeration and selection helpers. None of these ever
 * open /dev/dri/card* so a discrete GPU kept suspended for compute workloads
 * is never woken during discovery or matching. */
static const char *drm_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int drm_valid_card_name(const char *name)
{
    if (!name || strncmp(name, "card", 4) != 0) return 0;
    const char *p = name + 4;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') p++;
    return *p == '\0' && (size_t)(p - name) < 16;
}

static int drm_selector_is_auto(const char *selector)
{
    return !selector || !*selector || strcmp(selector, "auto") == 0;
}

static int drm_selector_valid(const char *selector)
{
    if (drm_selector_is_auto(selector)) return 1;
    size_t len = strlen(selector);
    if (len >= 64) return 0;
    if (strcmp(selector, ".") == 0 || strcmp(selector, "..") == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)selector[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == ':' || c == '.')) {
            return 0;
        }
    }
    return 1;
}

static int drm_readlink_base(const char *path, char *out, size_t size)
{
    char target[PATH_MAX];
    ssize_t n = readlink(path, target, sizeof target - 1);
    if (n <= 0) {
        out[0] = '\0';
        return 0;
    }
    target[n] = '\0';
    while (n > 1 && target[n - 1] == '/') target[--n] = '\0';
    const char *base = drm_basename(target);
    if (!*base || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        out[0] = '\0';
        return 0;
    }
    int w = snprintf(out, size, "%s", base);
    if (w < 0 || (size_t)w >= size) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

static int drm_read_card_info(const char *sysfs_drm_dir, const char *card_name, struct screen_card_info *out)
{
    if (!sysfs_drm_dir || !*sysfs_drm_dir || !drm_valid_card_name(card_name) || !out) return 0;
    char card_dir[PATH_MAX];
    int n = snprintf(card_dir, sizeof card_dir, "%s/%s", sysfs_drm_dir, card_name);
    if (n <= 0 || (size_t)n >= sizeof card_dir) return 0;
    struct stat st;
    if (stat(card_dir, &st) < 0 || !S_ISDIR(st.st_mode)) return 0;

    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "%s", card_name);

    char link_path[PATH_MAX];
    if (snprintf(link_path, sizeof link_path, "%s/device/driver", card_dir) < (int)sizeof link_path) {
        drm_readlink_base(link_path, out->driver, sizeof out->driver);
    }
    if (snprintf(link_path, sizeof link_path, "%s/device", card_dir) < (int)sizeof link_path) {
        char resolved[PATH_MAX];
        if (realpath(link_path, resolved) != NULL) {
            const char *base = drm_basename(resolved);
            size_t blen = strlen(base);
            if (blen > 0 && blen < sizeof out->pci && strcmp(base, "device") != 0) {
                memcpy(out->pci, base, blen + 1);
            }
        }
        if (!out->pci[0]) {
            drm_readlink_base(link_path, out->pci, sizeof out->pci);
        }
    }

    int connected = drm_connected_each(sysfs_drm_dir, card_name, NULL, NULL);
    if (connected >= 0) out->connected_outputs = connected;
    return 1;
}

static int drm_card_info_matches(const struct screen_card_info *c, const char *selector)
{
    return strcmp(c->name, selector) == 0 ||
           (c->driver[0] && strcmp(c->driver, selector) == 0) ||
           (c->pci[0] && strcmp(c->pci, selector) == 0);
}

static int screen_list_cards_from(const char *sysfs_drm_dir, struct screen_card_info *out, int max)
{
    if (!sysfs_drm_dir || !*sysfs_drm_dir || !out || max <= 0) return 0;
    int count = 0;
    for (int n = 0; n < 8 && count < max; n++) {
        char name[16];
        snprintf(name, sizeof name, "card%d", n);
        if (drm_read_card_info(sysfs_drm_dir, name, &out[count])) count++;
    }
    return count;
}

int screen_list_cards(struct screen_card_info *out, int max)
{
    return screen_list_cards_from("/sys/class/drm", out, max);
}

static int screen_card_matches_from(const char *sysfs_drm_dir, const char *card_name_or_path, const char *selector)
{
    if (!card_name_or_path || !*card_name_or_path) return 0;
    const char *card_name = card_name_or_path;
    if (strncmp(card_name_or_path, "/dev/dri/", 9) == 0) card_name = card_name_or_path + 9;
    else if (strchr(card_name_or_path, '/') != NULL) return 0;
    if (!drm_valid_card_name(card_name)) return 0;
    if (drm_selector_is_auto(selector)) return 1;
    if (!drm_selector_valid(selector)) return 0;
    if (strcmp(card_name, selector) == 0) return 1;
    struct screen_card_info info;
    return drm_read_card_info(sysfs_drm_dir, card_name, &info) && drm_card_info_matches(&info, selector);
}

int screen_card_matches(const char *card_name_or_path, const char *selector)
{
    return screen_card_matches_from("/sys/class/drm", card_name_or_path, selector);
}

static int screen_select_card_path_from(const char *sysfs_drm_dir, const char *selector, char *out, size_t size)
{
    if (!out || size == 0 || drm_selector_is_auto(selector) || !drm_selector_valid(selector)) return -1;
    struct screen_card_info cards[8];
    int count = screen_list_cards_from(sysfs_drm_dir, cards, 8), best = -1;
    for (int i = 0; i < count; i++) {
        if (!drm_card_info_matches(&cards[i], selector)) continue;
        if (best < 0 || (cards[best].connected_outputs == 0 && cards[i].connected_outputs > 0)) best = i;
    }
    if (best < 0) return -1;
    int n = snprintf(out, size, "/dev/dri/%s", cards[best].name);
    return (n > 0 && (size_t)n < size) ? 0 : -1;
}

int screen_select_card_path(const char *selector, char *out, size_t size)
{
    return screen_select_card_path_from("/sys/class/drm", selector, out, size);
}

static void read_display_card_selector(char *out, size_t size)
{
    out[0] = '\0';
    const char *env = getenv("LOCACHY_DRM_CARD");
    if (env && *env) base_copy_z(out, size, env);
    else rc_get("display_card", out, size);
}

static int drm_hex_field(const char *s, size_t len)
{
    return strspn(s, "0123456789abcdef") >= len;
}

/* A connected built-in panel on card_name: a connector cardN-NAME whose NAME
 * is the computer's own screen (monitor_internal: rc.conf internal_screen,
 * else an eDP, LVDS or DSI connector) and whose cached status is connected. */
static int connected_panel(const char *entry, const char *name, void *arg)
{
    (void)entry;
    int *found = arg;
    return *found = monitor_internal(name);
}

/* Match the current character node to the sysfs object without opening it. */
static int drm_route_devnode(const char *sys_card, const char *dev_dri, const char *name,
                             char *out, size_t size)
{
    int n = snprintf(out, size, "%s/%s", dev_dri, name);
    struct stat st;
    char info[32], tail;
    unsigned int maj, min;
    return n > 0 && (size_t)n < size && lstat(out, &st) == 0 && S_ISCHR(st.st_mode) &&
           access(out, R_OK | W_OK) == 0 && base_read_attr(sys_card, NULL, "dev", info, sizeof info) == 0 &&
           sscanf(info, "%u:%u%c", &maj, &min, &tail) == 2 && maj == 226 &&
           major(st.st_rdev) == maj && minor(st.st_rdev) == min;
}

/* Exactly two DRM cards, both display-class PCI functions under one host
 * bridge. The integrated card is the one driving the connected built-in
 * panel; the other is the offload card, which must be a fixed, non-removable
 * device. No vendor, device ID, driver or slot is consulted, so every pair of
 * GPUs is routed alike. */
struct drm_route_card {
    char name[16];
    char sys[PATH_MAX], pci[PATH_MAX];
    size_t root_len;
};

static int drm_route_card(const char *sysfs_drm_dir, const char *name, struct drm_route_card *c)
{
    char attr[PATH_MAX], bus[16], buf[24], *end;
    if (snprintf(c->name, sizeof c->name, "%s", name) >= (int)sizeof c->name) return 0;
    int n = snprintf(c->sys, sizeof c->sys, "%s/%s", sysfs_drm_dir, name);
    if (n < 0 || (size_t)n >= sizeof c->sys) return 0;
    n = snprintf(attr, sizeof attr, "%s/device", c->sys);
    if (n < 0 || (size_t)n >= sizeof attr || !realpath(attr, c->pci)) return 0;
    /* Canonical PCI device path contains a host-bridge component, e.g. .../pci0000:00/... */
    const char *slot = drm_basename(c->pci);
    c->root_len = 0;
    if (strlen(slot) == 12 && drm_hex_field(slot, 4) && slot[4] == ':' &&
        drm_hex_field(slot + 5, 2) && slot[7] == ':' && drm_hex_field(slot + 8, 2) &&
        slot[10] == '.' && slot[11] >= '0' && slot[11] <= '7') {
        for (const char *p = c->pci, *e; (e = strchr(p, '/')) != NULL; p = e + 1) {
            if (e - p == 10 && strncmp(p, "pci", 3) == 0 && drm_hex_field(p + 3, 4) &&
                p[7] == ':' && drm_hex_field(p + 8, 2) && memcmp(p + 3, slot, 4) == 0) {
                c->root_len = (size_t)(e - c->pci);
                break;
            }
        }
    }
    n = snprintf(attr, sizeof attr, "%s/subsystem", c->pci);
    if (!c->root_len || n < 0 || (size_t)n >= sizeof attr ||
        !drm_readlink_base(attr, bus, sizeof bus) || strcmp(bus, "pci") != 0) return 0;
    if (base_read_attr(c->pci, NULL, "class", buf, sizeof buf) < 0) return 0;
    long cls = strtol(buf, &end, 16);
    return end != buf && !*end && cls >= 0 && cls <= INT_MAX && (cls >> 16) == 0x03;
}

int screen_hybrid_route_from(const char *sysfs_drm_dir, const char *dev_dri_dir,
                             struct screen_hybrid_route *out)
{
    if (!out) return 0;
    *out = (struct screen_hybrid_route){ 0 };
    if (!sysfs_drm_dir || !*sysfs_drm_dir || !dev_dri_dir || !*dev_dri_dir) return 0;
    DIR *dir = opendir(sysfs_drm_dir);
    if (!dir) return 0;
    struct drm_route_card cards[2];
    int count = 0, usable = 1;
    struct dirent *e;
    while (usable && (e = readdir(dir)) != NULL) {
        if (!drm_valid_card_name(e->d_name)) continue;
        /* An extra GPU must not disappear from Wayland's fixed list. */
        usable = count < 2 && drm_route_card(sysfs_drm_dir, e->d_name, &cards[count]);
        count++;
    }
    closedir(dir);
    if (!usable || count != 2) return 0;
    int panel0 = 0, panel1 = 0;
    drm_connected_each(sysfs_drm_dir, cards[0].name, connected_panel, &panel0);
    drm_connected_each(sysfs_drm_dir, cards[1].name, connected_panel, &panel1);
    if (panel0 == panel1) return 0; /* no panel, or two */
    const struct drm_route_card *panel = &cards[panel0 ? 0 : 1], *offload = &cards[panel0 ? 1 : 0];
    if (panel->root_len != offload->root_len || strncmp(panel->pci, offload->pci, panel->root_len) != 0 ||
        strcmp(panel->pci, offload->pci) == 0) return 0;
    /* Linux does not mark every internal PCI dev fixed. In that case require
     * the endpoint itself to be described by platform firmware (ACPI _ADR),
     * not merely an upstream bridge. Reject removable or ejectable ancestors. */
    char path[PATH_MAX], value[24];
    snprintf(path, sizeof path, "%s", offload->pci);
    if (!(base_read_attr(path, NULL, "removable", value, sizeof value) == 0 && strcmp(value, "fixed") == 0)) {
        struct stat st;
        int n = snprintf(path, sizeof path, "%s/firmware_node/adr", offload->pci);
        if (n < 0 || (size_t)n >= sizeof path || stat(path, &st) < 0) return 0;
        snprintf(path, sizeof path, "%s", offload->pci);
    }
    while (strlen(path) > offload->root_len) {
        if (base_read_attr(path, NULL, "removable", value, sizeof value) == 0 && strcmp(value, "removable") == 0) return 0;
        char eject[PATH_MAX];
        int n = snprintf(eject, sizeof eject, "%s/firmware_node/eject", path);
        if (n < 0 || (size_t)n >= sizeof eject || access(eject, F_OK) == 0) return 0;
        *strrchr(path, '/') = '\0';
    }
    struct screen_hybrid_route route = { 0 };
    if (!drm_route_devnode(panel->sys, dev_dri_dir, panel->name, route.panel_card, sizeof route.panel_card) ||
        !drm_route_devnode(offload->sys, dev_dri_dir, offload->name, route.offload_card,
                           sizeof route.offload_card)) return 0;
    *out = route;
    return 1;
}

static int gpu_graphics_policy_auto(const char *value)
{
    /* off (and any unknown value) leaves the old selection in place. */
    return value && strcmp(value, "auto") == 0;
}

int screen_hybrid_route(struct screen_hybrid_route *out)
{
    if (!out) return 0;
    *out = (struct screen_hybrid_route){ 0 };
    /* make.sh writes this only to the installed root. The same screen.c
     * is linked into PID 1 (before and after switch_root) and live tools. */
    struct stat st;
    if (stat("/usr/local/lib/locachy/level", &st) < 0 || !S_ISREG(st.st_mode)) return 0;
    char selector[64];
    read_display_card_selector(selector, sizeof selector);
    if (!drm_selector_is_auto(selector)) return 0;
    char policy[32];
    int enabled = !rc_get("gpu_graphics_policy", policy, sizeof policy) || gpu_graphics_policy_auto(policy);
    return enabled && screen_hybrid_route_from("/sys/class/drm", "/dev/dri", out);
}

static int drm_render_node_in_dir(const char *drm_dir, const char *dev_dri_dir, char *path, size_t size)
{
    DIR *d = opendir(drm_dir);
    if (!d) return -1;
    int found = -1;
    char best[32] = "";
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "renderD", 7) != 0 || strlen(e->d_name) >= sizeof best) continue;
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof cand, "%s/%s", dev_dri_dir, e->d_name);
        if (n <= 0 || (size_t)n >= sizeof cand || access(cand, R_OK | W_OK) != 0) continue;
        if (!best[0] || strcmp(e->d_name, best) < 0) {
            snprintf(best, sizeof best, "%.31s", e->d_name);
        }
    }
    closedir(d);
    if (best[0]) {
        int n = snprintf(path, size, "%s/%s", dev_dri_dir, best);
        if (n > 0 && (size_t)n < size) found = 0;
    }
    return found;
}

static int drm_open_card_fd(const char *path, int want_master)
{
    double opened_at = base_monotonic();
    int fd = open(path, O_RDWR | O_CLOEXEC);
    double opening = base_monotonic() - opened_at;
    if (opening >= 0.1) {
        say("screen: %s: open %.0f ms (fd %d)", path, opening * 1000, fd);
    }
    if (fd < 0) return -1;
    if (want_master && ioctl(fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

enum direct_probe { DIRECT_BOOT, DIRECT_RECONNECT };

static int probe_direct(enum direct_probe policy)
{
    int boot = policy == DIRECT_BOOT;
    char selector[64] = "";
    read_display_card_selector(selector, sizeof selector);
    int explicit_card = !drm_selector_is_auto(selector);
    if (explicit_card && !drm_selector_valid(selector)) {
        say("screen: invalid display_card=%s; using auto", selector);
        explicit_card = 0;
    }
    struct screen_hybrid_route route;
    if (drm_selector_is_auto(selector) && screen_hybrid_route(&route)) {
        /* One try using cached connector state. A failed preference must not stop
         * the existing probe (nor turn it into a retry loop of its own). */
        int hfd = drm_open_card_fd(route.panel_card, !boot);
        if (hfd >= 0) {
            const char *error = prepare_outputs(hfd, PROBE_CACHED);
            if (!error) error = show(hfd);
            if (!error) {
                for (uint32_t i = 0; i < noutputs; i++) {
                    if (outputs[i].internal) {
                        say("screen: on %s (hybrid graphics)", route.panel_card);
                        return 1;
                    }
                }
            }
            clear_outputs(hfd);
            card = -1;
            close(hfd);
        }
        say("screen: hybrid panel unavailable, using legacy card search");
    }
    int strict_tries = explicit_card ? (boot ? 20 : 1) : 0;
    int tries = boot ? 51 : strict_tries + 1;
    for (int attempt = 0; attempt < tries; attempt++) {
        int strict = attempt < strict_tries;
        if (strict_tries && attempt == strict_tries)
            say("screen: display_card=%s matched no connected output; falling back to auto", selector);
        for (int n = 0; n < 8; n++) {
            char path[32];
            snprintf(path, sizeof path, "/dev/dri/card%d", n);
            if (strict && !screen_card_matches(path, selector)) continue;
            int fd = drm_open_card_fd(path, !boot);
            if (fd < 0) continue;
            if (boot && attempt == tries - 1) {
                describe_card(fd, path);
            } else {
                double start = boot ? base_monotonic() : 0;
                const char *why = prepare_outputs(fd, PROBE_FORCE);
                double ready = boot ? base_monotonic() : 0;
                if (!why) {
                    why = show(fd);
                    double done = boot ? base_monotonic() : 0;
                    if (boot && (ready - start >= 0.1 || done - ready >= 0.1))
                        say("screen: %s: probe %.0f ms, modeset %.0f ms", path,
                            (ready - start) * 1000, (done - ready) * 1000);
                    if (!why) {
                        if (boot) say("screen: on %s after %d tries", path, attempt + 1);
                        return 1;
                    }
                    if (boot) {
                        close(fd);
                        say("screen: none: %s", why);
                        return 0;
                    }
                    say("screen: cannot enable reconnected %s: %s", path, why);
                } else if (boot && ready - start >= 0.1) {
                    say("screen: %s: probe %.0f ms: %s", path, (ready - start) * 1000, why);
                }
                if (!boot) { clear_outputs(fd); card = -1; }
            }
            close(fd);
        }
        if (boot && attempt + 1 < tries) usleep(100 * 1000);
    }
    if (boot) say("screen: none: no card with a connected output and a readable font");
    return 0;
}

#ifdef CONFIG_TTY
static int open_tty_backend(const char *err_msg)
{
    if (tty_backend_open(tty_pixel_resize, tty_cell_resize) == 0) {
        say("screen: terminal backend (%s), %ux%u, %dx%d cells",
            tty_backend_pixel_mode() ? "pixel-fb" : "ansi-cell", width, height, cols, rows);
        return 1;
    }
    say("%s", err_msg);
    exit(WL_EXIT_UNAVAILABLE);
}
#endif

int screen_open(const char *font_path)
{
    active_bar.valid = 0;
    if (theme_reload) theme_reload();
    base_copy_z(font_fallback, sizeof font_fallback, font_path);
#ifdef CONFIG_FREETYPE
    ft_size();
#endif

    /* An explicit backend request (wayland or tty) is met or ends the program:
     * it never falls back to opening DRM or the input devices itself. */
    const char *env_backend = getenv("LOCACHY_BACKEND");
    if (env_backend && strcmp(env_backend, "tty") == 0) {
#ifdef CONFIG_TTY
        return open_tty_backend("screen: LOCACHY_BACKEND=tty, but stdin/stdout is not a usable terminal");
#else
        say("screen: LOCACHY_BACKEND=tty, but this program is built without the terminal backend");
        exit(WL_EXIT_CONFIG);
#endif
    }

    int backend = wl_backend_requested();
    if (backend != 0) {
#ifdef CONFIG_WAYLAND
        if (backend > 0 && wl_backend_open) { /* only where the program links it (HOOK_WIN) */
            if (wl_backend_open(window_resize, window_frame) == 0) {
                window_mode = 1;
                say("screen: a window of %ux%u pixels, scale %.2f, font %ux%u, %dx%d cells", width, height,
                    scale, glyph_w, glyph_h, cols, rows);
                return 1;
            }
            say("screen: LOCACHY_BACKEND=wayland, but no window from the compositor (WAYLAND_DISPLAY=%s)",
                getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "unset");
            exit(WL_EXIT_UNAVAILABLE);
        }
#endif
        if (backend > 0) say("screen: LOCACHY_BACKEND=wayland, but this program is built without the window backend");
        else say("screen: LOCACHY_BACKEND=%s is not a backend (direct, wayland or tty)", getenv("LOCACHY_BACKEND"));
        exit(WL_EXIT_CONFIG);
    }

#ifdef CONFIG_TTY
    if (tty_backend_wanted())
        return open_tty_backend("screen: terminal session detected, but could not open terminal backend");
#endif

    if (control_fd() >= 0) {
        control_wait_take(); /* screen_take does the rest */
        return shadow != NULL;
    }
    return probe_direct(DIRECT_BOOT);
}

int screen_take(int lease)
{
    screen_release();
    active_bar.valid = 0;
    const char *why = prepare_outputs(lease, PROBE_LEASE);

#ifdef CONFIG_FREETYPE
    ft_size();
#endif
    if (why == NULL) {
        if (extended) {
            base_language_reload();
            if (theme_reload && theme_reload()) mark_all();
            for (uint32_t i = 0; i < noutputs; i++) {
                if (outputs[i].surface) outputs[i].surface->redraw = 0;
            }
        } else {
            screen_rescale();
        }
        why = show(lease);
    }
    if (why != NULL) {
        say("screen: cannot use the lease: %s", why);
        close(lease);
        return 0;
    }
    return 1;
}

/* Output idle power (internal.h's screen_idle_power): the DPMS property of
 * each connector this process owns as DRM master. Nothing here sets a mode,
 * disables a CRTC or touches a framebuffer or the backlight; an atomic driver
 * marks the CRTC inactive, keeping its mode and framebuffer, and active again
 * on DPMS on, with no mode set from here. */
#ifndef SCREEN_POWER_IOCTL
#define SCREEN_POWER_IOCTL ioctl /* tools/test-screen-power.c: a recording fake */
#endif

/* When changed is supplied, leave an already-dark connector alone. */
static int connector_power_change(int fd, const struct output *o, int on, int *changed)
{
    uint32_t prop;
    uint64_t mode = DRM_MODE_DPMS_ON;
    if (changed) *changed = 0;
    if (drm_object_property(fd, o->conn_id, DRM_MODE_OBJECT_CONNECTOR, "DPMS", &prop, &mode) < 0) {
        say("screen: %s: cannot list its properties: %m", o->name);
    } else if (prop == 0) {
        say("screen: %s has no DPMS property", o->name);
    } else {
        if (changed && !on && mode != DRM_MODE_DPMS_ON) return 0;
        struct drm_mode_obj_set_property set = { .value = on ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF,
            .prop_id = prop, .obj_id = o->conn_id, .obj_type = DRM_MODE_OBJECT_CONNECTOR };
        if (SCREEN_POWER_IOCTL(fd, DRM_IOCTL_MODE_OBJ_SETPROPERTY, &set) == 0) {
            if (changed) *changed = 1;
            return 0;
        }
        say("screen: %s: DPMS %s refused: %m", o->name, on ? "on" : "off");
    }
    return -1;
}

int screen_idle_power(int on)
{
    if (window_mode || card < 0 || !noutputs) return -1;
    if (!on) {
        for (uint32_t i = 0; i < noutputs; i++) {
            int changed;
            if (connector_power_change(card, &outputs[i], 0, &changed) < 0) {
                screen_idle_power(1);
                return -1;
            }
            outputs[i].idle_off |= changed;
        }
        return 0;
    }
    int result = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        if (!outputs[i].idle_off) continue;
        if (connector_power_change(card, &outputs[i], 1, NULL) == 0) outputs[i].idle_off = 0;
        else result = -1;
    }
    return result;
}

void screen_release(void)
{
    direct_cc_close(0);
    if (direct_audio_held) { direct_audio_held = 0; if (base_audio_set_persistent) base_audio_set_persistent(0); }
    if (direct_tablet_fd >= 0) close(direct_tablet_fd);
    direct_tablet_fd = -1;
    hover_output = -1;
    clear_outputs(card);
    if (card >= 0) {
        close(card); /* ends the lease; shadow remains for the next take */
        card = -1;
    }
    lent = 0;
    active_lessee = 0;
    presented_valid = 0;
    mirrored.presented_valid = 0;
    for (struct output_surface *s = surfaces; s; s = s->next) {
        s->presented_valid = 0;
    }
}

static int any_lent(void)
{
    for (uint32_t i = 0; i < noutputs; i++) {
        if (outputs[i].lessee) return 1;
    }
    return 0;
}

/* A lease of the outputs named (names NULL: all of them) not lent already. */
int screen_lend_outputs(const char *const *names, int n, uint32_t *lessee)
{
    *lessee = 0;
    if (card < 0 || noutputs == 0) {
        errno = ENODEV;
        return -1;
    }
    uint32_t *objects = array(noutputs, 2 * sizeof *objects), count = 0;
    uint32_t *which = array(noutputs, sizeof *which);
    if (objects == NULL || which == NULL) {
        free(objects);
        free(which);
        say("screen: no memory for lease objects");
        return -1;
    }
    for (uint32_t i = 0; i < noutputs; i++) {
        int wanted = names == NULL;
        for (int k = 0; !wanted && k < n; k++) wanted = strcmp(names[k], outputs[i].name) == 0;
        if (!wanted || outputs[i].lessee) continue;
        which[count / 2] = i;
        objects[count++] = outputs[i].conn_id;
        objects[count++] = outputs[i].crtc_id;
    }
    if (count == 0) {
        free(objects);
        free(which);
        errno = ENOENT;
        return -1;
    }
    for (int retry = 0; retry < 15; retry++) {
        if (ioctl(card, DRM_IOCTL_SET_MASTER, 0) == 0) {
            struct drm_mode_create_lease l = { .object_ids = (uintptr_t)objects,
                .object_count = count, .flags = O_CLOEXEC };
            int ok = ioctl(card, DRM_IOCTL_MODE_CREATE_LEASE, &l);
            int fallback = ok < 0 && count > 2;
            if (fallback) {
                l = (struct drm_mode_create_lease){ .object_ids = (uintptr_t)objects,
                    .object_count = 2, .flags = O_CLOEXEC };
                ok = ioctl(card, DRM_IOCTL_MODE_CREATE_LEASE, &l);
            }
            if (ok == 0) {
                lent = 1;
                active_lessee = l.lessee_id;
                *lessee = l.lessee_id;
                for (uint32_t k = 0; k < (fallback ? 1 : count / 2); k++) outputs[which[k]].lessee = l.lessee_id;
                if (fallback) {
                    say("screen: multi-output lease unavailable; lending connector %u only", objects[0]);
                }
                free(objects);
                free(which);
                return (int)l.fd;
            }
        }
        usleep(20000);
    }
    int error = errno;
    free(objects);
    free(which);
    errno = error;
    say("screen: cannot create a lease: %m");
    return -1;
}

/* All of them, the outputs rescanned first. */
int screen_lend(uint32_t *lessee)
{
    *lessee = 0;
    if (!any_lent() && (screen_refresh() <= 0 || noutputs == 0)) {
        return -1;
    }
    return screen_lend_outputs(NULL, 0, lessee);
}

int screen_places(struct screen_output *out, int max)
{
    struct monitor_rect rects[32];
    if (card < 0 || noutputs == 0 || noutputs > 32) return 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        struct monitor_conf conf;
        int configured = monitor_conf(o->name, &conf);
        double s = configured && conf.scale > 0 ? conf.scale : 1.0;
        o->transform = output_resolve_transform(o, configured, &conf);
        monitor_logical_size(o->mode.hdisplay, o->mode.vdisplay, s, o->transform,
                             &o->logical_width, &o->logical_height);
    }
    if (place_outputs(rects) != NULL) return 0;
    int n = 0;
    for (uint32_t i = 0; i < noutputs && n < max; i++, n++) {
        uint32_t pw, ph;
        output_canvas_size(&outputs[i], &pw, &ph);
        out[n] = (struct screen_output){
            .x = rects[i].x, .y = rects[i].y, .width = rects[i].width, .height = rects[i].height,
            .pixel_width = (int)pw, .pixel_height = (int)ph,
            .internal = outputs[i].internal,
            .transform = outputs[i].transform,
        };
        base_copy_z(out[n].name, sizeof out[n].name, outputs[i].name);
    }
    return n;
}

static int revoke_lease(int fd, uint32_t lessee, int *returned)
{
    if (fd < 0) { errno = ENODEV; return -1; }
    struct drm_mode_revoke_lease r = { .lessee_id = lessee };
    if (lessee && ioctl(fd, DRM_IOCTL_MODE_REVOKE_LEASE, &r) < 0 &&
        errno != ENOENT && errno != EINVAL) return -1;
    /* Lessee zero is raw master: only outputs not in another lease return. */
    for (uint32_t i = 0; i < noutputs; i++) {
        int match = outputs[i].lessee == lessee;
        if (returned && i < 32) returned[i] = match;
        if (match) outputs[i].lessee = 0;
    }
    active_lessee = 0;
    return 0;
}

static int retry_master_ioctl(unsigned long req, useconds_t delay_us)
{
    for (int retry = 0; retry < 15; retry++) {
        if (ioctl(card, req, 0) == 0) return 0;
        usleep(delay_us);
    }
    return -1;
}

int screen_drop_master(uint32_t lessee)
{
    return revoke_lease(card, lessee, NULL) < 0 ? -1 : retry_master_ioctl(DRM_IOCTL_DROP_MASTER, 15000);
}

int screen_take_back(uint32_t lessee)
{
    int back[32];
    if (revoke_lease(card, lessee, back) < 0) return -1;
    /* Revocation ended the lease even if raw master is returned later. A
     * timeout must not leave a stale lent bit preventing future retries. */
    lent = any_lent();
    if (retry_master_ioctl(DRM_IOCTL_SET_MASTER, 20000) < 0) return -1;
    int result = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        if (i < 32 && !back[i]) continue; /* still lent to another program */
        clear_dmabuf_fbs(card, &outputs[i], 0);
        if (set_crtc(card, &outputs[i]) < 0) {
            say("screen: master restored; connector %u needs rescan: %m", outputs[i].conn_id);
            result = 1;
        }
        if (extended && outputs[i].surface) {
            outputs[i].surface->presented_valid = 0;
            if (drawing_surface == outputs[i].surface) presented_valid = 0;
        }
    }
    if (!extended) presented_valid = 0;
    if (!lent) { mark_all(); screen_flush(); }
    return result;
}

/* Called by the owner only after reclaiming master and revoking its lease.
 * Keep the card open even with no connected outputs, for a later hotplug. */
int screen_refresh(void)
{
    if (active_lessee != 0 || any_lent()) {
        errno = EBUSY;
        return -1;
    }
    /* With no retained fd, probe again when a monitor is connected. */
    if (card < 0) return probe_direct(DIRECT_RECONNECT);
    if (ioctl(card, DRM_IOCTL_SET_MASTER, 0) < 0) {
        return -1;
    }
    lent = 0;
    direct_cc_close(0);
    int fd = card;
    clear_outputs(fd);
    const char *why = prepare_outputs(fd, PROBE_FORCE);
    if (why != NULL) {
        if (strcmp(why, "no connected output with a compatible CRTC") == 0) {
            return 0;
        }
        say("screen: cannot refresh outputs: %s", why);
        return -1;
    }
    why = show(fd);
    card = fd; /* show cleans failed buffers, but the owner retains its fd */
    if (why != NULL) {
        say("screen: cannot refresh outputs: %s", why);
        return -1;
    }
    return 1;
}

int screen_extended(int on)
{
    on = !!on;
    if (window_mode || tty_on()) return on ? -1 : 0; /* a window or terminal is one canvas */
    if (on == extended) return 0;
    direct_cc_close(0);
    for (uint32_t i = 0; i < noutputs; i++) soft_cursor_flush(&outputs[i], 0);
    if (on) {
        save_surface(&mirrored);
        const char *why = extended_layout();
        if (why) { say("screen: cannot extend outputs: %s", why); return -1; }
        extended = 1;
        selected_output = noutputs ? 0 : -1;
        drawing_surface = noutputs ? outputs[0].surface : NULL;
        if (drawing_surface) use_surface(drawing_surface);
    } else {
        save_surface(NULL);
        extended = 0;
        selected_output = -1;
        drawing_surface = NULL;
        use_surface(&mirrored);
    }
    mark_all();
    cursor_put(card);
    screen_flush();
    return 1;
}

int screen_is_extended(void)
{
    return extended;
}

int screen_output_current(void)
{
    if (window_mode || tty_on()) return 0;
    return noutputs ? extended ? selected_output : 0 : -1;
}

int screen_output_count(void)
{
    if (window_mode || tty_on()) return 1;
    return extended ? (int)noutputs : noutputs ? 1 : 0;
}

int screen_output_get(int index, struct screen_output *out)
{
    if (!out || index < 0 || index >= screen_output_count()) return -1;
    if (window_mode || tty_on()) {
        memset(out, 0, sizeof *out);
        snprintf(out->name, sizeof out->name, "%s", window_mode ? "window" : "tty");
        out->width = out->pixel_width = (int)width;
        out->height = out->pixel_height = (int)height;
        out->scale = scale;
        out->cols = cols;
        out->rows = rows;
        return 0;
    }
    const struct output *o = &outputs[index];
    const struct output_surface *s = extended ? o->surface : NULL;
    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "%s", o->name);
    out->x = extended ? o->x : 0; out->y = extended ? o->y : 0;
    out->width = extended ? o->logical_width : (int)width;
    out->height = extended ? o->logical_height : (int)height;
    out->pixel_width = s ? (int)s->width : (int)width;
    out->pixel_height = s ? (int)s->height : (int)height;
    out->scale = s ? s->scale : scale;
    out->cols = s ? s->cols : cols; out->rows = s ? s->rows : rows;
    out->internal = o->internal;
    out->transform = o->transform;
    return 0;
}

int screen_output_select(int index)
{
    if (index < 0 || index >= screen_output_count()) return -1;
    int previous = extended ? selected_output : 0;
    if (extended) {
        if (index == selected_output && drawing_surface == outputs[index].surface) {
            return previous;
        }
        save_surface(NULL);
        selected_output = index;
        drawing_surface = outputs[index].surface;
        use_surface(drawing_surface);
    }
    return previous;
}

void screen_draw_outputs(int input_output, void (*paint)(int output, int is_input, void *), void *arg)
{
    if (!paint) return;
    if (window_mode || tty_on() || !screen_is_extended()) {
        paint(screen_output_current(), 1, arg);
    } else {
        int count = screen_output_count();
        if (input_output < 0 || input_output >= count) input_output = screen_output_current();
        for (int i = 0; i < count; i++) {
            if (i != input_output && screen_output_select(i) >= 0) paint(i, 0, arg);
        }
        if (screen_output_select(input_output) >= 0) {
            paint(input_output, 1, arg);
            screen_output_select(input_output);
        }
    }
    screen_flush();
}

int screen_output_cell_at(int output, int lx, int ly, int *col, int *row)
{
    if (!col || !row) return -1;
    if (!extended) {
        if (output != 0) return -1;
        screen_cell_at(lx, ly, col, row);
        return 0;
    }
    if (output < 0 || (uint32_t)output >= noutputs || !outputs[output].surface) return -1;
    const struct output_surface *s = outputs[output].surface;
    uint32_t gw = (output == selected_output && drawing_surface == s) ? glyph_w : s->glyph_w;
    uint32_t gh = (output == selected_output && drawing_surface == s) ? glyph_h : s->glyph_h;
    uint32_t tp = (output == selected_output && drawing_surface == s) ? top : s->top;
    int64_t ry = (int64_t)ly - tp;
    *col = gw ? (int)((int64_t)lx / gw - ((int64_t)lx % gw < 0)) : 0;
    *row = gh ? (int)(ry / gh - (ry % gh < 0)) : 0;
    return 0;
}

int screen_output_at(int x, int y, int *local_x, int *local_y)
{
    if (!extended) {
        if (x < 0 || y < 0 || x >= (int)width || y >= (int)height) return -1;
        if (local_x) *local_x = x;
        if (local_y) *local_y = y;
        return noutputs || window_mode || tty_on() ? 0 : -1;
    }
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        if (x < o->x || y < o->y || (int64_t)x >= (int64_t)o->x + o->logical_width ||
            (int64_t)y >= (int64_t)o->y + o->logical_height) continue;
        if (local_x) *local_x = (int)((int64_t)(x - o->x) * o->surface->width / o->logical_width);
        if (local_y) *local_y = (int)((int64_t)(y - o->y) * o->surface->height / o->logical_height);
        return (int)i;
    }
    return -1;
}

void screen_output_project(int *x, int *y)
{
    if (!x || !y || screen_output_at(*x, *y, NULL, NULL) >= 0 || !noutputs) return;
    int64_t best = INT64_MAX;
    int nx = *x, ny = *y;
    for (uint32_t i = 0; i < (extended ? noutputs : 1); i++) {
        struct output *o = &outputs[i];
        int ox = extended ? o->x : 0, oy = extended ? o->y : 0;
        int ow = extended ? o->logical_width : (int)width, oh = extended ? o->logical_height : (int)height;
        int64_t right = (int64_t)ox + ow - 1, bottom = (int64_t)oy + oh - 1;
        int px = *x < ox ? ox : (int64_t)*x > right ? (int)right : *x;
        int py = *y < oy ? oy : (int64_t)*y > bottom ? (int)bottom : *y;
        int64_t dx = (int64_t)*x - px, dy = (int64_t)*y - py;
        uint64_t ax = (uint64_t)(dx < 0 ? -dx : dx), ay = (uint64_t)(dy < 0 ? -dy : dy);
        int64_t distance = ax > INT32_MAX || ay > INT32_MAX ? INT64_MAX : dx * dx + dy * dy;
        if (distance < best) { best = distance; nx = px; ny = py; }
    }
    *x = nx; *y = ny;
}

int screen_cols(void)
{
    return cols;
}

int screen_rows(void)
{
    return rows;
}

void screen_describe(void)
{
    say("screen: %ux%u canvas (%s), scale %.2f, font %ux%u, %dx%d cells, %u %s outputs",
        width, height, noutputs ? outputs[0].name : "-", scale, glyph_w, glyph_h, cols, rows, noutputs,
        extended ? "extended" : "mirrored");
}

int screen_rescale(void)
{
    direct_cc_close(0);
    base_language_reload(); /* settings changed the language, or anything else */
    active_bar.valid = 0;
    if (extended) {
        for (uint32_t i = 0; i < noutputs; i++) {
            if (outputs[i].surface) outputs[i].surface->bar.valid = 0;
        }
    }
    if (theme_reload && theme_reload()) mark_all();
    if (shadow == NULL || noutputs == 0) {
        return 0;
    }
    monitor_profiles_select_sysfs();
    if (extended) {
        save_surface(NULL);
        for (uint32_t i = 0; i < noutputs; i++) {
            struct monitor_conf conf;
            int configured = monitor_conf(outputs[i].name, &conf);
            int next_t = output_resolve_transform(&outputs[i], configured, &conf);
            if (next_t != outputs[i].transform) {
                outputs[i].transform = next_t;
                /* What was shown is of the old turn: every pixel goes out again. */
                if (outputs[i].surface) outputs[i].surface->redraw = 1, outputs[i].surface->presented_valid = 0;
            }
        }
        if (extended_layout() != NULL) return 0;
        int changed = 0;
        for (uint32_t i = 0; i < noutputs; i++) {
            changed |= outputs[i].surface->redraw;
            outputs[i].surface->redraw = 0;
        }
        select_available_surface();
        if (changed) {
            mark_all();
            cursor_put(card);
        }
        return changed;
    }
    int transform_changed = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        struct monitor_conf conf;
        int configured = monitor_conf(outputs[i].name, &conf);
        int next_t = output_resolve_transform(&outputs[i], configured, &conf);
        if (next_t != outputs[i].transform) {
            outputs[i].transform = next_t;
            transform_changed = 1;
        }
    }
    uint32_t want_w, want_h;
    output_canvas_size(&outputs[0], &want_w, &want_h);
    struct monitor_conf mc;
    double s = noutputs > 0 && monitor_conf(outputs[0].name, &mc) && mc.scale > 0 ? mc.scale : 1.0;
    int scale_changed = !(s > scale - 0.001 && s < scale + 0.001);
    int size_changed = width != want_w || height != want_h;
    if (!scale_changed && !size_changed && !transform_changed) return 0;
    /* Turned in place (0 and 180, 90 and 270): the picture is the same, the
     * screen is not, so nothing may be skipped as already shown. */
    if (transform_changed) presented_valid = 0;
    if (size_changed) {
        uint32_t *picture = alloc_canvas(want_w, want_h);
        if (picture == NULL) return 0;
        free(shadow);
        shadow = picture;
        width = want_w;
        height = want_h;
        drop_presented(&presented, &presented_w, &presented_h, &presented_valid);
    }
    if (scale_changed && scaled_font(s) != NULL) {
        if (!size_changed && !transform_changed) return 0; /* the current font stays */
    } else if (scale_changed) {
        scale = s;
    }
    layout();
    if (scale_changed || size_changed) memset(shadow, 0, (size_t)width * height * sizeof *shadow);
    mark_all();
    cursor_put(card); /* its size and orientation follow scale and transform */
    return 1;
}

static void touch(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    direct_cc_expand_rect(&dirty, (int)x0, (int)y0, (int)x1, (int)y1, width, height);
}

/* Name physical damage to drivers that show a copy (simpledrm); direct
 * scanout drivers ignore DIRTYFB. */
static void copy_to_output(const struct output *o, const struct dumb_buffer *b,
                           const uint32_t *pixels, uint32_t w, uint32_t h, struct drm_clip_rect diff)
{
    struct drm_clip_rect clip = copy_picture(b->map, b->pitch,
        o->mode.hdisplay, o->mode.vdisplay, pixels, w, h, diff, o->transform);
    if (clip.x1 < clip.x2 && clip.y1 < clip.y2) dirty_fb(b->fb_id, &clip, 1);
}

struct flush_state {
    struct drm_clip_rect *dirty;
    uint32_t **snapshot, *w, *h;
    int *valid;
};

/* Compare once per canvas. A backend holding the frame keeps damage queued;
 * a DRM mirror with no usable output clears damage without committing it. */
static void flush_canvas(const uint32_t *pixels, uint32_t w, uint32_t h, struct drm_clip_rect want,
                         struct flush_state state, struct output *output,
                         int (*submit)(const uint32_t *, int, int, int, int, int, int))
{
    if (!pixels || !w || !h || want.x1 == want.x2) return;
    struct drm_clip_rect diff;
    if (present_diff(pixels, w, h, want, *state.snapshot, *state.w, *state.h, *state.valid, &diff)) {
        int copied = 0;
        if (submit) {
            if (submit(pixels, (int)w, (int)h, diff.x1, diff.y1, diff.x2, diff.y2) != 0) return;
            copied = 1;
        } else if (output) {
            soft_cursor_flush(output, 0);
            copy_to_output(output, &output->front, pixels, w, h, diff);
            copied = 1;
        } else {
            for (uint32_t i = 0; i < noutputs; i++) {
                struct output *o = &outputs[i];
                if (!o->map) continue;
                if (o->shm_flip_pending) {
                    /* Drain or restore the front before a single-buffer redraw. */
                    (void)screen_flip_complete();
                    if (o->shm_flip_pending) {
                        o->shm_flip_pending = 0;
                        (void)set_crtc(card, o);
                    }
                }
                if (has_any_dmabuf_fb(o)) clear_dmabuf_fbs(card, o, 1);
                soft_cursor_flush(o, 0);
                copy_to_output(o, &o->front, pixels, w, h, diff);
                if (ndesk >= 2 && hover_output >= 0) hover_frame(o);
                soft_cursor_flush(o, 1);
                copied = 1;
            }
        }
        if (copied) present_commit(pixels, w, h, diff, state.snapshot, state.w, state.h, state.valid);
        state.dirty->x2 = state.dirty->x1;
        if (output) {
            if (ndesk >= 2 && hover_output >= 0) hover_frame(output);
            soft_cursor_flush(output, 1);
        }
    } else {
        state.dirty->x2 = state.dirty->x1;
    }
}

void screen_flush(void)
{
    struct flush_state state = { &dirty, &presented, &presented_w, &presented_h, &presented_valid };
#ifdef CONFIG_TTY
    if (tty_on()) {
        if (tty_cell_mode()) tty_cell_flush();
        else flush_canvas(shadow, width, height, dirty, state, NULL, tty_backend_flush_pixels);
        return;
    }
#endif
#ifdef CONFIG_WAYLAND
    if (window_mode) {
        /* Only rows below the hidden bar are submitted to the window. */
        if (!wl_backend_flush || !shadow || dirty.x1 == dirty.x2 || height <= window_hidden) return;
        uint32_t vh = height - window_hidden;
        uint32_t y0 = dirty.y1 > window_hidden ? dirty.y1 - window_hidden : 0;
        uint32_t y1 = dirty.y2 > window_hidden ? dirty.y2 - window_hidden : 0;
        if (y1 > vh) y1 = vh;
        if (y1 <= y0) { dirty.x2 = dirty.x1; return; }
        struct drm_clip_rect want = { dirty.x1, (unsigned short)y0, dirty.x2, (unsigned short)y1 };
        flush_canvas(shadow + (size_t)window_hidden * width, width, vh, want, state, NULL, wl_backend_flush);
        return;
    }
#endif
    if (extended) save_surface(NULL);
    if (card < 0 || !noutputs || lent) return;
    if (extended) {
        int osk_target = selected_output >= 0 && (uint32_t)selected_output < noutputs ? selected_output : 0;
        for (uint32_t i = 0; i < noutputs; i++) {
            struct output *o = &outputs[i];
            struct output_surface *s = o->surface;
            if (!o->map || !s) continue;
            if ((int)i == osk_target) direct_osk_paint_surface(s->pixels, s->width, s->height, s->scale, &s->dirty);
            struct cc_frame_restore cc_rest = { 0 };
            if ((int)i == direct_cc_output)
                direct_cc_begin_frame(s->pixels, s->width, s->height, s->scale, s->bar_h, &s->dirty, &cc_rest);
            struct flush_state per_output = { &s->dirty, &s->presented, &s->presented_w,
                                               &s->presented_h, &s->presented_valid };
            flush_canvas(s->pixels, s->width, s->height, s->dirty, per_output, o, NULL);
            direct_cc_end_frame(&cc_rest);
        }
        if (drawing_surface) {
            dirty = drawing_surface->dirty;
            presented = drawing_surface->presented;
            presented_w = drawing_surface->presented_w;
            presented_h = drawing_surface->presented_h;
            presented_valid = drawing_surface->presented_valid;
        }
        return;
    }
    direct_osk_paint_surface(shadow, width, height, screen_scale(), &dirty);
    struct cc_frame_restore cc_rest = { 0 };
    direct_cc_begin_frame(shadow, width, height, screen_scale(), bar_h, &dirty, &cc_rest);
    if (!shadow || dirty.x1 == dirty.x2) {
        direct_cc_end_frame(&cc_rest);
        return;
    }
    if (noutputs == 1 && outputs[0].back_map != NULL && !outputs[0].soft_cursor && ndesk < 2) {
        struct output *o = &outputs[0];
        /* Wait briefly for an in-flight SHM flip before writing the back buffer,
         * so a synchronous TUI redraw (extdisplay returning to setup_loop) never
         * drops a frame and never writes into the live front buffer. */
        if (o->shm_flip_pending && screen_flip_complete() <= 0 && o->shm_flip_pending) {
            struct pollfd p = { .fd = card, .events = POLLIN };
            if (poll(&p, 1, 50) > 0 && (p.revents & POLLIN)) (void)screen_flip_complete();
        }
        if (o->shm_flip_pending) shm_settle_target(o);
        if (screen_present_shm_flip(shadow, width, height) >= 0) {
            dirty.x2 = dirty.x1;
            direct_cc_end_frame(&cc_rest);
            return;
        }
    }
    for (uint32_t i = 0; i < noutputs; i++) {
        if (has_any_dmabuf_fb(&outputs[i]) || outputs[i].shm_flip_pending) {
            presented_valid = 0;
            break;
        }
    }
    flush_canvas(shadow, width, height, dirty, state, NULL, NULL);
    direct_cc_end_frame(&cc_rest);
}

/* The green frame around output o, when the pointer is on it and the desktop
 * has more screens than one: drawn into its scanout over the picture, as the
 * cursor is, after every copy of the picture there. */
#define HOVER_GREEN 0x30C850u
static uint32_t hover_thickness(const struct output *o)
{
    double s = extended && o->surface ? o->surface->scale : scale > 0 ? scale : 1.0;
    uint32_t w = o->mode.hdisplay, h = o->mode.vdisplay, t = (uint32_t)(3 * s + 0.5);
    if (t < 2) t = 2;
    return (2 * t < w && 2 * t < h) ? t : 0;
}

static int hover_strips(const struct output *o, struct drm_clip_rect clips[4])
{
    uint32_t w = o->mode.hdisplay, h = o->mode.vdisplay, t = hover_thickness(o);
    if (!t) return 0;
    clips[0] = (struct drm_clip_rect){ 0, 0, w, t };
    clips[1] = (struct drm_clip_rect){ 0, h - t, w, h };
    clips[2] = (struct drm_clip_rect){ 0, t, t, h - t };
    clips[3] = (struct drm_clip_rect){ w - t, t, w, h - t };
    return 1;
}

static int hover_active(const struct output *o)
{
    return ndesk >= 2 && hover_output >= 0 && (uint32_t)hover_output < noutputs && o == &outputs[hover_output] && !lent;
}

static void hover_paint(struct output *o, const struct drm_clip_rect clips[4], struct drm_clip_rect limit)
{
    for (int k = 0; k < 4; k++) {
        uint32_t x0 = clips[k].x1 > limit.x1 ? clips[k].x1 : limit.x1;
        uint32_t x1 = clips[k].x2 < limit.x2 ? clips[k].x2 : limit.x2;
        uint32_t y0 = clips[k].y1 > limit.y1 ? clips[k].y1 : limit.y1;
        uint32_t y1 = clips[k].y2 < limit.y2 ? clips[k].y2 : limit.y2;
        for (uint32_t y = y0; y < y1; y++) {
            uint32_t *line = (uint32_t *)(o->map + (uint64_t)y * o->pitch);
            for (uint32_t x = x0; x < x1; x++) line[x] = HOVER_GREEN;
        }
    }
}

static void hover_frame(struct output *o)
{
    struct drm_clip_rect clips[4];
    if (!o->map || !hover_active(o) || !hover_strips(o, clips)) return;
    hover_paint(o, clips, (struct drm_clip_rect){ 0, 0, o->mode.hdisplay, o->mode.vdisplay });
    dirty_fb(o->fb_id, clips, 4);
}

void screen_hover(int output)
{
    if (output == hover_output) return;
    int was = hover_output;
    hover_output = output;
    if (ndesk < 2 || card < 0 || lent) return;
    if (was >= 0 && (uint32_t)was < noutputs) {
        /* Restore only the 4 thin border strips of the previous output from its shadow buffer. */
        struct output *o = &outputs[was];
        struct drm_clip_rect clips[4];
        const uint32_t *src;
        uint32_t sw, sh;
        output_source(o, &src, &sw, &sh);
        if (o->map && hover_strips(o, clips) && src && sw && sh) {
            soft_cursor_flush(o, 0);
            uint32_t pw, ph;
            output_canvas_size(o, &pw, &ph);
            struct drm_clip_rect fit = fit_rect(sw, sh, pw, ph);
            for (int k = 0; k < 4; k++)
                copy_fit_clip_turned(o->map, o->pitch, o->mode.hdisplay, o->mode.vdisplay,
                                     src, sw, sh, fit, clips[k], o->transform);
            dirty_fb(o->fb_id, clips, 4);
            soft_cursor_flush(o, 1);
        }
    }
    if (output >= 0 && (uint32_t)output < noutputs) {
        struct output *o = &outputs[output];
        soft_cursor_flush(o, 0);
        hover_frame(o);
        soft_cursor_flush(o, 1);
    }
}

void screen_desk(char *const *fields, int n)
{
    ndesk = 0;
    for (int i = 0; i + 4 < n && ndesk < MAX_DESK; i += 5) {
        snprintf(desk[ndesk].name, sizeof desk[ndesk].name, "%s", fields[i]);
        desk[ndesk].x = atoi(fields[i + 1]);
        desk[ndesk].y = atoi(fields[i + 2]);
        desk[ndesk].w = atoi(fields[i + 3]);
        desk[ndesk].h = atoi(fields[i + 4]);
        if (desk[ndesk].w > 0 && desk[ndesk].h > 0) ndesk++;
    }
}

int screen_desk_count(void)
{
    return ndesk;
}

/* This program's picture, outside extended mode, is its first output's. */
static const struct desk *first_desk(void)
{
    for (int i = 0; noutputs && i < ndesk; i++) {
        if (strcmp(desk[i].name, outputs[0].name) == 0) return &desk[i];
    }
    return NULL;
}

int screen_to_desk(int x, int y, int *gx, int *gy)
{
    if (extended) {
        *gx = x;
        *gy = y;
        return 0;
    }
    const struct desk *d = first_desk();
    if (!d || !width || !height) return -1;
    *gx = d->x + (int)((int64_t)x * d->w / (int64_t)width);
    *gy = d->y + (int)((int64_t)y * d->h / (int64_t)height);
    return 0;
}

int screen_from_desk(int gx, int gy, int *x, int *y)
{
    if (extended) {
        *x = gx;
        *y = gy;
        return 0;
    }
    const struct desk *d = first_desk();
    if (!d) return -1;
    *x = (int)((int64_t)(gx - d->x) * (int64_t)width / d->w);
    *y = (int)((int64_t)(gy - d->y) * (int64_t)height / d->h);
    return 0;
}

int screen_desk_foreign(int gx, int gy)
{
    for (int i = 0; i < ndesk; i++) {
        const struct desk *d = &desk[i];
        if (gx < d->x || gy < d->y || (int64_t)gx >= (int64_t)d->x + d->w || (int64_t)gy >= (int64_t)d->y + d->h) {
            continue;
        }
        for (uint32_t k = 0; k < noutputs; k++) {
            if (strcmp(outputs[k].name, d->name) == 0) return 0;
        }
        return 1;
    }
    return 0;
}

void screen_fill(int col, int row, int ncols, int nrows, uint32_t rgb)
{
#ifdef CONFIG_TTY
    if (tty_cell_mode()) {
        tty_cell_fill(col, row, ncols, nrows, rgb);
        return;
    }
#endif
    if (shadow == NULL || col < 0 || row < 0 || col >= cols || row >= rows || ncols <= 0 || nrows <= 0) {
        return;
    }
    if (col + ncols > cols) {
        ncols = cols - col;
    }
    if (row + nrows > rows) {
        nrows = rows - row;
    }
    uint32_t x0 = (uint32_t)col * glyph_w, x1 = x0 + (uint32_t)ncols * glyph_w;
    uint32_t y0 = top + (uint32_t)row * glyph_h, y1 = y0 + (uint32_t)nrows * glyph_h;
    screen_fill_px((int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0), rgb);
}

/* A rectangle of pixels clipped to the picture, *sx and *sy what was cut
 * from its left and top; 0 if nothing is left. */
static int clip_px(int *x, int *y, int *w, int *h, int *sx, int *sy)
{
    *sx = *x < 0 ? -*x : 0;
    *sy = *y < 0 ? -*y : 0;
    int x0 = *x + *sx, y0 = *y + *sy;
    int x1 = *x + *w > (int)width ? (int)width : *x + *w;
    int y1 = *y + *h > (int)height ? (int)height : *y + *h;
    if (shadow == NULL || x0 >= x1 || y0 >= y1) {
        return 0;
    }
    *x = x0;
    *y = y0;
    *w = x1 - x0;
    *h = y1 - y0;
    return 1;
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
void screen_blit(int x, int y, int w, int h, const uint32_t *px, int stride)
{
    int sx, sy;
    if (px == NULL || stride < w || !clip_px(&x, &y, &w, &h, &sx, &sy)) {
        return;
    }
    if (y < (int)bar_h) active_bar.valid = 0;
    touch((uint32_t)x, (uint32_t)y, (uint32_t)(x + w), (uint32_t)(y + h));
#if defined(__AVX2__)
    const __m256i mask = _mm256_set1_epi32(0x00FFFFFF);
#elif defined(__SSE2__)
    const __m128i mask = _mm_set1_epi32(0x00FFFFFF);
#endif
    for (int r = 0; r < h; r++) {
        const uint32_t *from = px + (uint64_t)(sy + r) * (uint64_t)stride + sx;
        uint32_t *to = shadow + (uint64_t)(y + r) * width + (uint64_t)x;
        int c = 0;
#if defined(__AVX2__)
        for (; c + 8 <= w; c += 8) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(from + c));
            _mm256_storeu_si256((__m256i *)(to + c), _mm256_and_si256(v, mask));
        }
#elif defined(__SSE2__)
        for (; c + 4 <= w; c += 4) {
            __m128i v = _mm_loadu_si128((const __m128i *)(from + c));
            _mm_storeu_si128((__m128i *)(to + c), _mm_and_si128(v, mask));
        }
#endif
        for (; c < w; c++) {
            to[c] = from[c] & 0xFFFFFF;
        }
    }
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
void screen_fill_px(int x, int y, int w, int h, uint32_t rgb)
{
#ifdef CONFIG_TTY
    if (tty_cell_mode()) {
        /* Support full-canvas clears from files.c/search.c (screen_pixels -> screen_fill_px). */
        if (x <= 0 && y <= 0 && x + w >= cols && y + h >= rows) {
            tty_cell_fill(0, 0, cols, rows, rgb);
        }
        return;
    }
#endif
    int sx, sy;
    if (!clip_px(&x, &y, &w, &h, &sx, &sy)) {
        return;
    }
    if (y < (int)bar_h) active_bar.valid = 0;
    touch((uint32_t)x, (uint32_t)y, (uint32_t)(x + w), (uint32_t)(y + h));
    rgb &= 0xFFFFFF;
#if defined(__AVX2__)
    const __m256i fill = _mm256_set1_epi32((int)rgb);
#elif defined(__SSE2__)
    const __m128i fill = _mm_set1_epi32((int)rgb);
#endif
    for (int r = 0; r < h; r++) {
        uint32_t *to = shadow + (uint64_t)(y + r) * width + (uint64_t)x;
        int c = 0;
#if defined(__AVX2__)
        for (; c + 8 <= w; c += 8) {
            _mm256_storeu_si256((__m256i *)(to + c), fill);
        }
#elif defined(__SSE2__)
        for (; c + 4 <= w; c += 4) {
            _mm_storeu_si128((__m128i *)(to + c), fill);
        }
#endif
        for (; c < w; c++) {
            to[c] = rgb;
        }
    }
}

static int screen_render_node(char *path, size_t size)
{
    struct stat st;
    if (!path || size == 0 || window_mode || tty_on() || card < 0 || fstat(card, &st) < 0) return -1;
    /* No render node (simpledrm) or no PRIME import (cached per device number): no hardware path. */
    static dev_t prime_dev;
    static int prime_ok = -1;
    if (prime_ok < 0 || st.st_rdev != prime_dev) {
        struct drm_get_cap cap = { .capability = DRM_CAP_PRIME };
        prime_ok = ioctl(card, DRM_IOCTL_GET_CAP, &cap) == 0 && (cap.value & DRM_PRIME_CAP_IMPORT);
        prime_dev = st.st_rdev;
    }
    if (!prime_ok) return -1;
    char dir[128];
    snprintf(dir, sizeof dir, "/sys/dev/char/%u:%u/device/drm",
             (unsigned)major(st.st_rdev), (unsigned)minor(st.st_rdev));
    return drm_render_node_in_dir(dir, "/dev/dri", path, size);
}

static int screen_render_node_for_from(const char *sysfs_drm_dir, const char *dev_dri_dir,
                                       const char *selector, char *path, size_t size)
{
    if (!sysfs_drm_dir || !*sysfs_drm_dir || !dev_dri_dir || !*dev_dri_dir || !path || size == 0 ||
        !drm_selector_valid(selector)) return -1;
    struct screen_card_info cards[8];
    int count = screen_list_cards_from(sysfs_drm_dir, cards, 8);
    int is_auto = drm_selector_is_auto(selector), best_connected = -1, best_any = -1;
    for (int i = 0; i < count; i++) {
        if (!is_auto && !drm_card_info_matches(&cards[i], selector)) continue;
        /* Without an explicit selector only a card already driving a screen:
         * opening an idle GPU's render node would wake it. */
        if (is_auto && cards[i].connected_outputs == 0) continue;
        char drm_dir[PATH_MAX], cand[PATH_MAX];
        if (snprintf(drm_dir, sizeof drm_dir, "%s/%s/device/drm", sysfs_drm_dir, cards[i].name) >= (int)sizeof drm_dir)
            continue;
        if (drm_render_node_in_dir(drm_dir, dev_dri_dir, cand, sizeof cand) != 0) continue;
        if (cards[i].connected_outputs > 0 && best_connected < 0) best_connected = i;
        if (best_any < 0) best_any = i;
    }
    int pick = best_connected >= 0 ? best_connected : best_any;
    if (pick < 0) return -1;
    char drm_dir[PATH_MAX];
    if (snprintf(drm_dir, sizeof drm_dir, "%s/%s/device/drm", sysfs_drm_dir, cards[pick].name) >= (int)sizeof drm_dir)
        return -1;
    return drm_render_node_in_dir(drm_dir, dev_dri_dir, path, size);
}

int screen_render_node_for(const char *selector, char *path, size_t size)
{
    if (!path || size == 0 || window_mode || tty_on()) return -1;
    if (card >= 0) {
        /* A PRIME dma-buf imports only on the device it scans out from: with a
         * scanout card open, its own render node is the only one used. Another
         * selected card gives -1 (software decode), never a cross-device import. */
        char name[16] = "", link[128], matched[64];
        struct stat st;
        int have_name = fstat(card, &st) == 0 &&
            snprintf(link, sizeof link, "/sys/dev/char/%u:%u", (unsigned)major(st.st_rdev), (unsigned)minor(st.st_rdev)) > 0 &&
            drm_readlink_base(link, name, sizeof name);
        if (drm_selector_is_auto(selector) || (have_name && screen_card_matches(name, selector)))
            return screen_render_node(path, size);
        if (drm_selector_valid(selector) && screen_select_card_path(selector, matched, sizeof matched) != 0) {
            say("screen: %s matched no DRM card; using the scanout's render node", selector);
            return screen_render_node(path, size);
        }
        return -1;
    }
    return screen_render_node_for_from("/sys/class/drm", "/dev/dri",
                                       drm_selector_is_auto(selector) ? NULL : selector, path, size);
}

static struct output *single_flip_output(void)
{
    return (card < 0 || noutputs != 1 || lent || window_mode || tty_on() || extended) ? NULL : &outputs[0];
}

int screen_flip_fd(void)
{
    struct output *o = single_flip_output();
    return o && (o->dmabuf_flip_pending || o->shm_flip_pending) ? card : -1;
}

int screen_flip_complete(void)
{
    struct output *o = single_flip_output();
    if (!o) return 0;
    int flags = fcntl(card, F_GETFL);
    if (flags >= 0 && !(flags & O_NONBLOCK)) (void)fcntl(card, F_SETFL, flags | O_NONBLOCK);
    int completed = 0;
    unsigned char buf[1024];
    for (;;) {
        ssize_t n = read(card, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return -1;
        }
        if (n == 0) break;
        size_t pos = 0;
        while (pos + sizeof(struct drm_event) <= (size_t)n) {
            struct drm_event ev;
            memcpy(&ev, buf + pos, sizeof ev);
            if (ev.length < sizeof ev || pos + ev.length > (size_t)n) break;
            if (ev.type == DRM_EVENT_FLIP_COMPLETE && ev.length >= sizeof(struct drm_event_vblank)) {
                struct drm_event_vblank vb;
                memcpy(&vb, buf + pos, sizeof vb);
                if (o->dmabuf_flip_pending &&
                    (vb.user_data == 0 || vb.user_data == (uint64_t)o->dmabuf_pending_fb_id)) {
                    uint32_t previous = o->dmabuf_fb_id;
                    o->dmabuf_fb_id = o->dmabuf_pending_fb_id;
                    o->dmabuf_pending_fb_id = 0;
                    o->dmabuf_active_slot = o->dmabuf_pending_slot;
                    o->dmabuf_pending_slot = -1;
                    o->dmabuf_flip_pending = 0;
                    retire_dmabuf_fb(o, previous);
                    completed = 1;
                } else if (o->shm_flip_pending &&
                           (vb.user_data == 0 || vb.user_data == (uint64_t)o->back_fb_id)) {
                    /* The back dumb buffer is now actively scanning out; swap so
                     * map/fb_id always tracks the front buffer and back_* is safe
                     * to render the next frame into. */
                    swap_dumb_buffers(o);
                    o->shm_flip_pending = 0;
                    completed = 1;
                }
            }
            pos += ev.length;
        }
    }
    return completed;
}

void screen_flip_reset(void)
{
    struct output *o = single_flip_output();
    if (!o || (!o->dmabuf_flip_pending && !o->shm_flip_pending)) return;
    if (screen_flip_complete() > 0) return;
    o->dmabuf_flip_pending = 0;
    o->dmabuf_pending_fb_id = 0;
    o->dmabuf_pending_slot = -1;
    if (o->shm_flip_pending) shm_settle_target(o);
}

static int flip_prepare_output(int valid, uint32_t w, uint32_t h, int need_dumb, struct output **out)
{
    if (!valid || window_mode || tty_on() || extended) { errno = EINVAL; return -1; }
    if (card < 0 || noutputs != 1 || lent) { errno = EAGAIN; return -1; }
    struct output *o = &outputs[0];
    /* Zero-copy PRIME dma-buf scanout is only used when transform == 0 (DRM
     * primary-plane rotation is not universally supported and is never assumed
     * here); turned outputs refuse dma-buf so extdisplay falls back to the CPU
     * copy path which rotates into the dumb buffer. */
    if (!need_dumb && (o->transform != 0 || o->mode.hdisplay != w || o->mode.vdisplay != h)) {
        errno = o->transform != 0 ? ENOTSUP : EINVAL;
        return -1;
    }
    if (need_dumb && (o->map == NULL || o->fb_id == 0)) { errno = ENOTSUP; return -1; }
    if (o->dmabuf_flip_pending || o->shm_flip_pending) {
        (void)screen_flip_complete();
        if (o->dmabuf_flip_pending || o->shm_flip_pending) { errno = EBUSY; return -1; }
    }
    *out = o;
    return 0;
}

int screen_present_dmabuf_planes(const struct screen_dmabuf_planes *p, uint32_t w, uint32_t h)
{
    int use_cache = p && p->generation != 0 && p->slot < SCREEN_DMABUF_SLOTS;
    int valid = p && p->num_planes <= SCREEN_DMABUF_MAX_PLANES &&
                (p->num_planes > 0 || use_cache) && !(p->generation != 0 && p->slot >= SCREEN_DMABUF_SLOTS);
    struct output *o;
    if (flip_prepare_output(valid, w, h, 0, &o) < 0) return -1;
    uint32_t fb_id = 0;
    if (use_cache && p->num_planes == 0) {
        if (o->dmabuf_cache_gen != p->generation || o->dmabuf_cache_fb[p->slot] == 0) { errno = ENOENT; return -1; }
        fb_id = o->dmabuf_cache_fb[p->slot];
    } else {
        struct drm_mode_fb_cmd2 fb = { .width = w, .height = h, .pixel_format = p->fourcc };
        uint32_t handles[SCREEN_DMABUF_MAX_PLANES] = { 0 }, unique_handles[SCREEN_DMABUF_MAX_PLANES] = { 0 };
        uint32_t nunique = 0;
        int use_modifiers = 0, added = -1;
        for (uint32_t i = 0; i < p->num_planes; i++) {
            if (p->fds[i] < 0) { errno = EINVAL; goto fail_handles; }
            /* Deduplicate imports when multiple planes share the same dmabuf fd. */
            uint32_t hnd = 0;
            for (uint32_t k = 0; k < i; k++) if (p->fds[k] == p->fds[i]) { hnd = handles[k]; break; }
            if (hnd == 0) {
                struct drm_prime_handle prime = { .fd = (uint32_t)p->fds[i] };
                if (ioctl(card, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) goto fail_handles;
                hnd = prime.handle;
                int seen = 0;
                for (uint32_t u = 0; u < nunique; u++) if (unique_handles[u] == hnd) { seen = 1; break; }
                if (!seen) unique_handles[nunique++] = hnd;
            }
            handles[i] = fb.handles[i] = hnd;
            fb.pitches[i] = p->pitches[i];
            fb.offsets[i] = p->offsets[i];
            if (p->modifiers[i] != 0 && p->modifiers[i] != DRM_FORMAT_MOD_INVALID) use_modifiers = 1;
        }
        if (use_modifiers) {
            fb.flags = DRM_MODE_FB_MODIFIERS;
            for (uint32_t i = 0; i < p->num_planes; i++) fb.modifier[i] = p->modifiers[i];
        }
        added = ioctl(card, DRM_IOCTL_MODE_ADDFB2, &fb);
    fail_handles:;
        int saved_errno = errno;
        /* ADDFB2 keeps its own kernel reference on each GEM object; drop handles on either outcome. */
        for (uint32_t u = 0; u < nunique; u++) {
            struct drm_gem_close gc = { .handle = unique_handles[u] };
            ioctl(card, DRM_IOCTL_GEM_CLOSE, &gc);
        }
        if (added < 0 || !fb.fb_id) { errno = added < 0 ? saved_errno : EINVAL; return -1; }
        fb_id = fb.fb_id;
        if (use_cache) {
            if (o->dmabuf_cache_gen != p->generation) {
                for (int k = 0; k < SCREEN_DMABUF_SLOTS; k++) {
                    uint32_t old = o->dmabuf_cache_fb[k];
                    o->dmabuf_cache_fb[k] = 0;
                    retire_dmabuf_fb(o, old);
                }
                o->dmabuf_cache_gen = p->generation;
            }
            uint32_t prev = o->dmabuf_cache_fb[p->slot];
            o->dmabuf_cache_fb[p->slot] = fb_id;
            retire_dmabuf_fb(o, prev);
        }
    }

    /* Non-blocking DRM page flip avoids blocking the main loop on vblank; the
     * previous FB is retired when DRM_EVENT_FLIP_COMPLETE arrives. */
    if (!o->dmabuf_flip_broken) {
        if (queue_flip(card, o, fb_id) == 0) {
            o->dmabuf_pending_fb_id = fb_id;
            o->dmabuf_pending_slot = use_cache ? (int)p->slot : -1;
            o->dmabuf_flip_pending = 1;
            active_bar.valid = 0; presented_valid = 0; dirty.x2 = dirty.x1;
            return 1;
        }
        int flip_err = errno;
        if (flip_err == EBUSY || flip_err == EACCES || flip_err == EPERM) {
            retire_dmabuf_fb(o, fb_id); errno = flip_err; return -1;
        }
        /* EINVAL/ENOTSUP (e.g. driver cannot flip between dumb FB and tiled/modifier
         * FB on the first frame, or lacks async page flip): fall back to SETCRTC.
         * Only latch dmabuf_flip_broken if already scanning out a dmabuf FB: a
         * driver may need one SETCRTC to go from a linear dumb FB to a tiled
         * (modifier) dmabuf FB before same-modifier PAGE_FLIPs work. */
        if (o->dmabuf_fb_id != 0) {
            o->dmabuf_flip_broken = 1;
            say("screen: DRM page flip refused (%s); using synchronous SETCRTC", strerror(flip_err));
        }
    }
    if (set_crtc_fb(card, o, fb_id) < 0) {
        int set_err = errno;
        if (use_cache && o->dmabuf_cache_fb[p->slot] == fb_id) o->dmabuf_cache_fb[p->slot] = 0;
        retire_dmabuf_fb(o, fb_id);
        errno = set_err;
        return -1;
    }
    uint32_t previous = o->dmabuf_fb_id;
    o->dmabuf_fb_id = fb_id;
    retire_dmabuf_fb(o, previous);
    o->dmabuf_active_slot = use_cache ? (int)p->slot : -1;
    o->dmabuf_pending_slot = -1;
    active_bar.valid = 0; presented_valid = 0; dirty.x2 = dirty.x1;
    return 0;
}

/* Tear-free double-buffered CPU presentation for single-output mirrored mode.
 * Writes directly into the inactive back dumb buffer and flips via
 * DRM_IOCTL_MODE_PAGE_FLIP + DRM_MODE_PAGE_FLIP_EVENT, bypassing shadow,
 * present_diff, and present_commit: for a 60 Hz full-screen video stream,
 * full-frame memcmp + memcpy against a shadow snapshot costs ~29 MB/frame of
 * extra memory bandwidth at 2560x1440 with no partial-damage benefit, because
 * every back buffer must hold a complete frame before the CRTC scans it out.
 * Never writes into the currently scanned-out front buffer. */
int screen_present_shm_flip(const uint32_t *pixels, uint32_t w, uint32_t h)
{
    struct output *o;
    if (flip_prepare_output(pixels && w > 0 && h > 0, w, h, 1, &o) < 0) return -1;
    if (!o->back.map || !o->back.fb_id) {
        dumb_destroy(card, &o->back);
        o->shm_flip_pending = o->shm_flip_broken = 0;
        if (dumb_create(card, o->mode.hdisplay, o->mode.vdisplay, &o->back) != NULL) return -1;
    }
    /* Copy the full frame (aspect-preserving fit with black borders when sizes
     * differ, or direct row memcpy when 1:1) into the inactive back buffer. */
    copy_to_output(o, &o->back, pixels, w, h, (struct drm_clip_rect){ 0, 0, (unsigned short)w, (unsigned short)h });
    /* Leaving dma-buf scanout: transition onto the populated back dumb FB with
     * SETCRTC first so cached/active dma-buf FBs can be safely removed without
     * blanking the CRTC or racing with an in-flight flip off a dma-buf FB. */
    int leaving_dmabuf = has_any_dmabuf_fb(o);
    if (!leaving_dmabuf && !o->shm_flip_broken) {
        if (queue_flip(card, o, o->back_fb_id) == 0) {
            o->shm_flip_pending = 1;
            if (pixels != shadow) active_bar.valid = 0;
            presented_valid = 0; dirty.x2 = dirty.x1;
            return 1;
        }
        int flip_err = errno;
        if (flip_err == EBUSY || flip_err == EACCES || flip_err == EPERM) { errno = flip_err; return -1; }
        o->shm_flip_broken = 1;
        say("screen: SHM DRM page flip refused (%s); using synchronous SETCRTC", strerror(flip_err));
    }
    if (set_crtc_fb(card, o, o->back_fb_id) < 0) return -1;
    swap_dumb_buffers(o);
    if (leaving_dmabuf) clear_dmabuf_fbs(card, o, 0);
    if (pixels != shadow) active_bar.valid = 0;
    presented_valid = 0; dirty.x2 = dirty.x1;
    return 0;
}

void screen_cells(int *w, int *h, int *t) { *w = (int)glyph_w; *h = (int)glyph_h; *t = (int)top; }

/* The font's glyph for cp (typographic quotes and dashes as their ASCII
 * look-alikes); PSF_NO_GLYPH if it has none. */
static uint32_t glyph_of(uint32_t cp)
{
    if (cp == 0x2018 || cp == 0x2019) cp = '\'';
    else if (cp == 0x201C || cp == 0x201D) cp = '"';
    else if (cp >= 0x2010 && cp <= 0x2015) cp = '-';
    else if (cp == 0x00A0) cp = ' ';
    return psf_glyph_find(&psf.uni, psf.count, cp);
}

static void glyph_draw(int col, int row, uint32_t gi, uint32_t fg, uint32_t bg)
{
    uint32_t *line = shadow + ((uint64_t)top + (uint64_t)row * glyph_h) * width + (uint64_t)col * glyph_w;
    psf_blit(line, width, psf.glyphs + (uint64_t)gi * psf.bytes, psf.row_bytes,
             glyph_mag, 0, glyph_w, glyph_h, fg, bg);
}

void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
#ifdef CONFIG_TTY
    if (tty_cell_mode()) { tty_cell_text(col, row, s, fg, bg); return; }
#endif
    if (shadow == NULL || row < 0 || row >= rows || s == NULL) return;
    uint32_t fg_rgb = fg & 0xFFFFFFu, bg_rgb = bg & 0xFFFFFFu;
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s);
    int span_start = -1, span_end = -1;
    for (; p < end && col < cols; col++) {
        uint32_t cp = base_utf8_decode(&p, end);
        int cells = screen_char_cells(cp);
        if (cells == 0) { col--; continue; } /* a combining mark or format character takes no cell */
        if (col < 0) { col += cells - 1; continue; }
#ifdef CONFIG_FREETYPE
        int wide = cells == 2;
        if (wide && col + 1 >= cols) continue;
        if (span_start < 0) span_start = col;
        uint32_t g = (wide || cp >= 0x2500) ? PSF_NO_GLYPH : glyph_of(cp);
        if (g != PSF_NO_GLYPH) glyph_draw(col, row, g, fg_rgb, bg_rgb);
        else draw_ft_glyph(col, row, cp, wide, fg_rgb, bg_rgb);
        if (wide) col++;
#else
        if (span_start < 0) span_start = col;
        uint32_t g = glyph_of(cp);
        glyph_draw(col, row, g != PSF_NO_GLYPH ? g : psf_glyph(&psf.uni, psf.count, '?'), fg_rgb, bg_rgb);
#endif
        span_end = col + 1;
    }
    if (span_start >= 0 && span_end > span_start) {
        uint32_t y0 = top + (uint32_t)row * glyph_h;
        if (y0 < bar_h) active_bar.valid = 0;
        touch((uint32_t)span_start * glyph_w, y0, (uint32_t)span_end * glyph_w, y0 + glyph_h);
    }
}

/* The cells screen_text gives cp, as the base's Unicode width table has
 * them (base_unicode_char_cells): none for a combining mark or format
 * character, 2 for a wide one where FreeType draws it, else 1 (without
 * FreeType a wide character is drawn as one '?'). */
int screen_char_cells(uint32_t cp)
{
    int cells = base_unicode_char_cells(cp);
#ifdef CONFIG_FREETYPE
    return cells;
#else
    return cells > 1 ? 1 : cells;
#endif
}

void screen_pixels(int *w, int *h) { *w = (int)width; *h = (int)height; }

void screen_cell_at(int x, int y, int *col, int *row)
{
    if (tty_cell_mode()) { *col = x; *row = y; return; }
    int64_t ry = (int64_t)y - top;
    *col = glyph_w ? (int)((int64_t)x / glyph_w - ((int64_t)x % glyph_w < 0)) : 0;
    *row = glyph_h ? (int)(ry / glyph_h - (ry % glyph_h < 0)) : 0;
}

static int direct_cc_is_home, direct_cc_is_locked, direct_cc_is_settings;
static int direct_cc_open;

void screen_bar(const char *title, const char *ime)
{
#ifdef CONFIG_TTY
    if (tty_cell_mode()) { tty_cell_bar(title, ime); return; }
#endif
    if (shadow == NULL || height < bar_h || window_mode) return; /* a window: the desktop's bar shows all this */
    if (!tty_on() && card >= 0 && !lent) {
        if (!direct_audio_held) { direct_audio_held = 1; if (base_audio_set_persistent) base_audio_set_persistent(1); }
        direct_bar_tick = base_wall_period(5, NULL);
    }
    bar_show(-1, title ? title : "", ime);
}

double screen_scale(void) { return scale > 0 ? scale : 1.0; }

/*
 * Direct KMS on-screen keyboard overlay (base/osk.c).
 * Active only in direct framebuffer mode (never in Wayland windows or TTY).
 */
static struct osk direct_osk;
static int direct_osk_ready;
static int direct_osk_dock = 1;
static int direct_osk_row_px = OSK_ROW_HEIGHT_DEF;
static int direct_osk_last_h;

static void direct_osk_on_rc(const char *name, const char *value, void *arg)
{
    (void)arg;
    if (strcmp(name, "osk_dock") == 0) {
        direct_osk_dock = strcmp(value, "0") != 0 && strcmp(value, "float") != 0;
    } else if (strcmp(name, "osk_height") == 0 && value && value[0]) {
        int v = atoi(value);
        if (v > 0) direct_osk_row_px = base_clamp(v, OSK_ROW_HEIGHT_MIN, OSK_ROW_HEIGHT_MAX);
    }
}

static int direct_osk_init(void)
{
    if (!osk_init) return 0;
    if (direct_osk_ready) return 1;
    direct_osk_ready = 1;
    if (rc_read) rc_read(direct_osk_on_rc, NULL);
    osk_init(&direct_osk, direct_osk_dock);
    if (osk_set_row_height) osk_set_row_height(&direct_osk, direct_osk_row_px);
    if (panel_set_osk_state) panel_set_osk_state((int)direct_osk.vis);
    return 1;
}

static void direct_send_cmd(const char *cmd, int fallback_key)
{
    if (control_fd() >= 0 && control_send_fields) {
        const char *msg[] = { cmd, NULL };
        control_send_fields(control_fd(), msg);
    } else if (keys_inject) {
        keys_inject(fallback_key, 0, NULL);
    }
}

static void direct_osk_paint_surface(uint32_t *pixels, uint32_t w, uint32_t h, double s,
                                     struct drm_clip_rect *d)
{
    if (!direct_osk_ready || !osk_draw || !osk_height || !osk_set_size || !pixels || !w || !h) return;
    if (direct_osk.vis == OSK_HIDDEN) return;
    int s120 = scale120(s);
    int kh = osk_height(&direct_osk, (int)w, (int)h, s120);
    if (kh <= 0) return;
    if (kh > (int)h) kh = (int)h;
    int y0 = (int)h - kh;
    if (direct_osk.width != (int)w || direct_osk.height != kh || direct_osk.scale120 != s120)
        osk_set_size(&direct_osk, (int)w, kh, s120);
    /* Repaint the OSK strip whenever it is dirty or the app touched rows under it. */
    if (direct_osk.dirty || (d->x1 != d->x2 && (int)d->y2 > y0)) {
        osk_draw(&direct_osk, pixels, (int)w, (int)h, (int)w, y0);
        direct_osk.dirty = 0;
        direct_cc_expand_rect(d, 0, y0, (int)w, (int)h, w, h);
    }
}

static void direct_osk_vis_updated(int prev_h)
{
    if (panel_set_osk_state) panel_set_osk_state((int)direct_osk.vis);
    active_bar.valid = 0;
    if (extended) {
        for (uint32_t i = 0; i < noutputs; i++) {
            if (outputs[i].surface) outputs[i].surface->bar.valid = 0;
        }
    }
    int cur_h = screen_osk_height();
    direct_osk.dirty = 1;
    direct_osk_last_h = cur_h;
    mark_all();
    screen_flush();
    if (cur_h != prev_h && keys_inject) keys_inject(K_REPAINT, 0, NULL);
}

static void direct_osk_emit(const struct osk_event *ev, void *arg)
{
    (void)arg;
    if (!ev) return;
    if (ev->kind == OSK_EV_KEY) {
        if (keys_inject) keys_inject(ev->key, (int)ev->mods, NULL);
    } else if (ev->kind == OSK_EV_TEXT) {
        if (keys_inject) keys_inject(0, (int)ev->mods, ev->text);
    } else if (ev->kind == OSK_EV_ACTION) {
        switch (ev->action) {
        case OSK_ACT_VOL_DOWN: case OSK_ACT_VOL_MUTE: case OSK_ACT_VOL_UP: case OSK_ACT_MIC_MUTE:
            if (base_audio_key)
                base_audio_key(ev->action == OSK_ACT_VOL_DOWN ? K_VOL_DOWN : ev->action == OSK_ACT_VOL_MUTE ?
                               K_VOL_MUTE : ev->action == OSK_ACT_VOL_UP ? K_VOL_UP : K_MIC_MUTE, NULL, 0);
            screen_bar_poll_dispatch(NULL, 0, 1);
            break;
        case OSK_ACT_BRI_DOWN: case OSK_ACT_BRI_UP:
            if (base_brightness_key) base_brightness_key(ev->action == OSK_ACT_BRI_DOWN ? K_BRI_DOWN : K_BRI_UP, NULL, 0);
            screen_bar_poll_dispatch(NULL, 0, 1);
            break;
        case OSK_ACT_IME_TOGGLE:
            if (keys_inject) keys_inject(K_CTRL_SPACE, 0, NULL);
            break;
        case OSK_ACT_HOME: direct_send_cmd("home", K_ACT_HOME); break;
        case OSK_ACT_LOCK: direct_send_cmd("lock", K_ACT_LOCK); break;
        case OSK_ACT_DOCK_TOGGLE:
            if (osk_set_dock) osk_set_dock(&direct_osk, ev->arg);
            direct_osk_dock = direct_osk.dock;
            direct_osk.dirty = 1;
            break;
        case OSK_ACT_VIS_CHANGED:
            direct_osk_vis_updated(direct_osk_last_h);
            break;
        default:
            break;
        }
    }
}

int screen_osk_height(void)
{
    if (window_mode || tty_on() || !direct_osk_ready || direct_osk.vis == OSK_HIDDEN || !osk_height)
        return 0;
    uint32_t *px, tw, th, tbar_h;
    double ts;
    struct bar_cache *tbar;
    struct drm_clip_rect *tdirty;
    int idx = extended && noutputs > 0 && selected_output >= 0 && (uint32_t)selected_output < noutputs ? selected_output : 0;
    direct_cc_target_surface(idx, &px, &tw, &th, &ts, &tbar_h, &tbar, &tdirty);
    if (!tw || !th) return 0;
    int kh = osk_height(&direct_osk, (int)tw, (int)th, scale120(ts));
    return kh > (int)th ? (int)th : kh > 0 ? kh : 0;
}

void screen_osk_set(int state)
{
    if (window_mode || tty_on() || !direct_osk_init()) return;
    if (!shadow && (!extended || !noutputs)) return;
    int prev_h = screen_osk_height();
    int changed = 0;
    if (state <= OSK_HIDDEN) {
        changed = osk_hide ? osk_hide(&direct_osk) : (direct_osk.vis != OSK_HIDDEN ? (direct_osk.vis = OSK_HIDDEN, 1) : 0);
    } else if (state == OSK_BAR) {
        changed = osk_collapse ? osk_collapse(&direct_osk) :
                  (direct_osk.vis != OSK_BAR ? (direct_osk.vis = OSK_BAR, direct_osk.dirty = 1, 1) : 0);
    } else {
        changed = osk_expand ? osk_expand(&direct_osk) : (direct_osk.vis != OSK_FULL ? (direct_osk.vis = OSK_FULL, 1) : 0);
    }
    if (changed || prev_h != screen_osk_height()) {
        direct_osk_vis_updated(prev_h);
    } else {
        if (panel_set_osk_state) panel_set_osk_state((int)direct_osk.vis);
        direct_osk.dirty = 1;
        screen_flush();
    }
}

void screen_osk_toggle(void)
{
    if (window_mode || tty_on() || !direct_osk_init() || !osk_toggle) return;
    int prev_h = screen_osk_height();
    osk_toggle(&direct_osk);
    direct_osk_vis_updated(prev_h);
}

/*
 * Direct KMS Control Center overlay (base/control-center.c).
 * Active only in direct framebuffer mode (never in Wayland windows, TTY, or lock screen).
 * Rendered non-destructively in screen_flush() by saving the pixels beneath it and
 * restoring them immediately after scanout upload so shadow never retains overlay pixels.
 */
static struct cc_state direct_cc;
static int direct_cc_ready;
static int direct_cc_dirty;
static int direct_cc_slot = -999;
static int direct_cc_ox, direct_cc_oy, direct_cc_pw, direct_cc_ph;
static int direct_cc_prev_ox, direct_cc_prev_oy, direct_cc_prev_pw, direct_cc_prev_ph;
static uint32_t *direct_cc_under;
static size_t direct_cc_under_cap;

static void direct_cc_on_action(enum cc_action act, void *arg);

static struct cc_host direct_cc_host_spec(void)
{
    int have_ctl = control_fd() >= 0;
    return (struct cc_host){
        .can_lock = have_ctl && !direct_cc_is_locked,
        .can_home = have_ctl && !direct_cc_is_home && !direct_cc_is_locked,
        .can_overview = 0,
        .can_tools = have_ctl && !direct_cc_is_locked,
        .osk_open = direct_osk_ready && direct_osk.vis != OSK_HIDDEN,
        .osk_available = osk_init != NULL,
        .on_action = direct_cc_on_action,
        .arg = NULL,
    };
}

static void direct_cc_expand_rect(struct drm_clip_rect *d, int x0, int y0, int x1, int y1, uint32_t w, uint32_t h)
{
    if (!d || !w || !h) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)w) x1 = (int)w;
    if (y1 > (int)h) y1 = (int)h;
    if (x0 >= x1 || y0 >= y1) return;
    if (d->x1 == d->x2) {
        *d = (struct drm_clip_rect){ (unsigned short)x0, (unsigned short)y0,
                                     (unsigned short)x1, (unsigned short)y1 };
        return;
    }
    if ((uint32_t)x0 < d->x1) d->x1 = (unsigned short)x0;
    if ((uint32_t)y0 < d->y1) d->y1 = (unsigned short)y0;
    if ((uint32_t)x1 > d->x2) d->x2 = (unsigned short)x1;
    if ((uint32_t)y1 > d->y2) d->y2 = (unsigned short)y1;
}

static void direct_cc_geometry(uint32_t w, uint32_t h, double s, uint32_t tbar_h,
                               int *ox, int *oy, int *pw, int *ph)
{
    double eff = s > 0 ? s : 1.0;
    int s120 = scale120(s), margin = (int)(6.0 * eff + 0.5);
    if (margin < 4) margin = 4;
    int max_w = (int)w - 2 * margin, max_h = (int)h - (int)tbar_h - 2 * margin;
    if (max_w < 1) max_w = (int)w;
    if (max_h < 1) max_h = (int)h;
    int rw = 0, rh = 0;
    if (cc_layout_size) cc_layout_size(&direct_cc, (uint32_t)s120, max_w, max_h, &rw, &rh);
    rw = base_clamp(rw, 0, (int)w);
    rh = base_clamp(rh, 0, (int)h);
    int rx = (int)w - rw - margin, ry = (int)tbar_h + margin;
    if (ry + rh > (int)h) ry = (int)h - rh;
    *ox = rx > 0 ? rx : 0; *oy = ry > 0 ? ry : 0; *pw = rw; *ph = rh;
}

/* Output idx's canvas, scale, bar and damage; -1 (or a mirrored screen): the one drawn on. */
static void direct_cc_target_surface(int idx, uint32_t **px, uint32_t *tw, uint32_t *th, double *ts,
                                     uint32_t *tbar_h, struct bar_cache **tbar, struct drm_clip_rect **tdirty)
{
    if (extended && noutputs > 0 && idx >= 0) {
        if ((uint32_t)idx >= noutputs) idx = 0;
        struct output_surface *s = outputs[idx].surface;
        if (s && s != drawing_surface) {
            *px = s->pixels; *tw = s->width; *th = s->height; *tbar_h = s->bar_h;
            *tbar = &s->bar; *tdirty = &s->dirty;
            if (ts) *ts = s->scale > 0 ? s->scale : 1.0;
            return;
        }
    }
    *px = shadow; *tw = width; *th = height; *tbar_h = bar_h;
    *tbar = &active_bar; *tdirty = &dirty;
    if (ts) *ts = screen_scale();
}

/* Output idx's bar (-1: the one drawn on) with the status as it is now, for
 * title and ime, or (title NULL) for those it shows; drawn only where it
 * changed. Returns 1 if it was drawn. */
static int bar_show(int idx, const char *title, const char *ime)
{
    uint32_t *px, tw, th, tbar_h;
    struct bar_cache *tbar;
    struct drm_clip_rect *tdirty;
    direct_cc_target_surface(idx, &px, &tw, &th, NULL, &tbar_h, &tbar, &tdirty);
    if (!px || !tw || th < tbar_h || (!title && !tbar->valid)) return 0;
    struct panel_snapshot snap;
    char kept_title[sizeof snap.title], kept_ime[sizeof snap.ime], sub[32] = "";
    if (!title) {
        base_copy_z(kept_title, sizeof kept_title, tbar->snap.title);
        base_copy_z(kept_ime, sizeof kept_ime, tbar->snap.ime);
        title = kept_title;
        ime = kept_ime;
    } else { /* the program's own title: what its bars offer (no Control Center on the lock) */
        direct_cc_is_home = !strcmp(title, "home") || !strcmp(title, _("home"));
        direct_cc_is_locked = !strcmp(title, "locked") || !strcmp(title, _("locked"));
        direct_cc_is_settings = !strcmp(title, "settings") || !strcmp(title, _("settings"));
    }
    unsigned long long ram;
    int frozen = panel_containers(NULL, &ram);
    if (frozen) snprintf(sub, sizeof sub, P_("%d frozen", "%d frozen", frozen), frozen); /* TRANSLATORS: status bar: keep short. */
    panel_snapshot_take(&snap, title, sub, ime, !panel_font((int)tbar_h / 2, 0));
    snap.can_home = snap.can_close = control_fd() >= 0 && !direct_cc_is_home && !direct_cc_is_locked;
    snap.can_cc = !direct_cc_is_locked && cc_paint != NULL;
    snap.cc_open = direct_cc_open;
    if (tbar->valid && tbar->bar_w == tw && tbar->bar_h == tbar_h && !memcmp(&tbar->snap, &snap, sizeof snap))
        return 0;
    tbar->snap = snap;
    panel_snapshot_draw(&snap, px, (int)tw, (int)tbar_h, (int)tw, 0, &tbar->layout);
    tbar->bar_w = tw;
    tbar->bar_h = tbar_h;
    tbar->valid = 1;
    direct_cc_expand_rect(tdirty, 0, 0, (int)tw, (int)tbar_h, tw, th);
    return 1;
}

/* Every bar on the screen with the status now, drawn where it changed. */
static void direct_bar_refresh(int flush_now)
{
    int drawn = 0;
    for (int i = 0; i < (extended && noutputs > 0 ? (int)noutputs : 1); i++) drawn |= bar_show(i, NULL, NULL);
    if (flush_now && (drawn || direct_cc_dirty) && card >= 0 && noutputs && !lent && !window_mode && !tty_on())
        screen_flush();
}

static void direct_cc_begin_frame(uint32_t *pixels, uint32_t w, uint32_t h, double s, uint32_t tbar_h,
                                  struct drm_clip_rect *d, struct cc_frame_restore *rest)
{
    *rest = (struct cc_frame_restore){ 0 };
    if (!direct_cc_open || !cc_paint || !cc_layout_size || !pixels || !w || !h) return;
    int s120 = scale120(s), ox = 0, oy = 0, pw = 0, ph = 0;
    direct_cc_geometry(w, h, s, tbar_h, &ox, &oy, &pw, &ph);
    if (pw <= 0 || ph <= 0) return;
    direct_cc_ox = ox; direct_cc_oy = oy; direct_cc_pw = pw; direct_cc_ph = ph;

    int rect_changed = direct_cc_prev_ox != ox || direct_cc_prev_oy != oy ||
                       direct_cc_prev_pw != pw || direct_cc_prev_ph != ph;
    int overlaps = d->x1 != d->x2 &&
                   (int)d->x1 < ox + pw && (int)d->x2 > ox &&
                   (int)d->y1 < oy + ph && (int)d->y2 > oy;
    int full_flip = !extended && d->x1 != d->x2 && noutputs == 1 &&
                    outputs[0].back_map != NULL && !outputs[0].soft_cursor && ndesk < 2;
    if (!direct_cc_dirty && !rect_changed && !overlaps && !full_flip &&
        direct_cc_prev_pw > 0 && direct_cc_prev_ph > 0)
        return;

    size_t need = (size_t)pw * (size_t)ph;
    if (need > direct_cc_under_cap) {
        uint32_t *buf = realloc(direct_cc_under, need * sizeof *buf);
        if (!buf) return;
        direct_cc_under = buf;
        direct_cc_under_cap = need;
    }
    for (int r = 0; r < ph; r++) {
        memcpy(direct_cc_under + (size_t)r * (size_t)pw,
               pixels + (size_t)(oy + r) * (size_t)w + (size_t)ox,
               (size_t)pw * sizeof *pixels);
    }
    cc_paint(&direct_cc, pixels, (int)w, (int)h, (int)w, ox, oy, pw, ph, (uint32_t)s120);
    /* Mask out alpha byte so pixels match the 0x00RRGGBB shadow representation. */
    for (int r = 0; r < ph; r++) {
        uint32_t *row = pixels + (size_t)(oy + r) * (size_t)w + (size_t)ox;
        for (int c = 0; c < pw; c++) row[c] &= 0xFFFFFFu;
    }
    direct_cc_expand_rect(d, ox, oy, ox + pw, oy + ph, w, h);
    if (direct_cc_prev_pw > 0 && direct_cc_prev_ph > 0) {
        direct_cc_expand_rect(d, direct_cc_prev_ox, direct_cc_prev_oy,
                              direct_cc_prev_ox + direct_cc_prev_pw,
                              direct_cc_prev_oy + direct_cc_prev_ph, w, h);
    }
    direct_cc_prev_ox = ox; direct_cc_prev_oy = oy;
    direct_cc_prev_pw = pw; direct_cc_prev_ph = ph;
    direct_cc_dirty = 0;
    *rest = (struct cc_frame_restore){ .pixels = pixels, .stride = w,
                                       .ox = ox, .oy = oy, .pw = pw, .ph = ph };
}

static void direct_cc_end_frame(const struct cc_frame_restore *rest)
{
    if (!rest || !rest->pixels || rest->pw <= 0 || rest->ph <= 0 || !direct_cc_under) return;
    for (int r = 0; r < rest->ph; r++) {
        memcpy(rest->pixels + (size_t)(rest->oy + r) * (size_t)rest->stride + (size_t)rest->ox,
               direct_cc_under + (size_t)r * (size_t)rest->pw,
               (size_t)rest->pw * sizeof *rest->pixels);
    }
}

static void direct_cc_close(int flush)
{
    int was_open = direct_cc_open;
    int px0 = direct_cc_prev_ox, py0 = direct_cc_prev_oy;
    int pw = direct_cc_prev_pw, ph = direct_cc_prev_ph;
    direct_cc_open = 0;
    direct_cc_dirty = 0;
    direct_cc_slot = -999;
    direct_cc_ox = direct_cc_oy = direct_cc_pw = direct_cc_ph = 0;
    direct_cc_prev_ox = direct_cc_prev_oy = direct_cc_prev_pw = direct_cc_prev_ph = 0;
    direct_cc.sink_open = 0;
    if (direct_cc_ready && cc_cancel) cc_cancel(&direct_cc);
    free(direct_cc_under);
    direct_cc_under = NULL;
    direct_cc_under_cap = 0;
    if (!was_open) {
        direct_cc_output = 0;
        return;
    }
    if (flush) {
        direct_bar_refresh(0);
        if (pw > 0 && ph > 0) {
            uint32_t *px, tw, th, tbar_h;
            struct bar_cache *tbar;
            struct drm_clip_rect *tdirty;
            direct_cc_target_surface(direct_cc_output, &px, &tw, &th, NULL, &tbar_h, &tbar, &tdirty);
            if (px && tw && th) direct_cc_expand_rect(tdirty, px0, py0, px0 + pw, py0 + ph, tw, th);
        }
        if (card >= 0 && noutputs && !lent && !window_mode && !tty_on()) screen_flush();
    }
    direct_cc_output = 0;
}

static void direct_cc_open_at(int out_idx)
{
    if (window_mode || tty_on() || direct_cc_is_locked || !cc_init || !cc_refresh || !cc_paint || !cc_layout_size)
        return;
    if (!direct_cc_ready) { cc_init(&direct_cc); direct_cc_ready = 1; }
    direct_cc_output = (extended && out_idx >= 0 && (uint32_t)out_idx < noutputs) ? out_idx : 0;
    struct cc_host host = direct_cc_host_spec();
    cc_refresh(&direct_cc, &host);
    direct_cc_open = 1;
    direct_cc_dirty = 1;
    direct_cc_slot = -999;
    direct_bar_refresh(0);
    if (card >= 0 && noutputs && !lent) {
        screen_flush();
    } else {
        uint32_t *px, tw, th, tbar_h;
        double s;
        struct bar_cache *tbar;
        struct drm_clip_rect *tdirty;
        direct_cc_target_surface(direct_cc_output, &px, &tw, &th, &s, &tbar_h, &tbar, &tdirty);
        if (tw && th) {
            int ox = 0, oy = 0, pw = 0, ph = 0;
            direct_cc_geometry(tw, th, s, tbar_h, &ox, &oy, &pw, &ph);
            direct_cc_ox = ox; direct_cc_oy = oy; direct_cc_pw = pw; direct_cc_ph = ph;
            if (pw > 0 && ph > 0)
                cc_paint(&direct_cc, NULL, (int)tw, (int)th, (int)tw, ox, oy, pw, ph, (uint32_t)scale120(s));
        }
    }
}

/* A program of the native catalog and its settings page (program NULL: what
 * status block id opens, base_native_for_block), over this one ("call": back
 * here when it ends) or from home beside it ("open"); 0 if none is asked. */
static int direct_open(enum panel_block id, const char *program, const char *page)
{
    if (!program && !base_native_for_block(id, &program, &page)) return 0;
    const struct base_native_program *p = base_native_find(program);
    if (!p || direct_cc_is_locked || control_fd() < 0 || !control_send_fields) return 0;
    char arg[64];
    if (page) snprintf(arg, sizeof arg, "--page=%s", page);
    if (direct_cc_open) direct_cc_close(1);
    const char *msg[] = { direct_cc_is_home ? "open" : "call", p->binary, page ? arg : p->argument, NULL };
    control_send_fields(control_fd(), msg);
    return 1;
}

static void direct_cc_on_action(enum cc_action act, void *arg)
{
    (void)arg;
    switch (act) {
    case CC_ACT_CLOSE: direct_cc_close(1); break;
    case CC_ACT_CHANGED: direct_bar_refresh(0); direct_cc_dirty = 1; break;
    case CC_ACT_RELOAD_INIT: if (getpid() != 1 && !direct_cc_is_locked) (void)kill(1, SIGHUP); break;
    case CC_ACT_TABLET_TOGGLE:
        if (!direct_cc_is_locked && control_fd() >= 0 && control_send_fields) {
            static const char *const tablet_msg[] = { "tablet", "toggle", NULL };
            if (control_send_fields(control_fd(), tablet_msg) == 0) {
                direct_bar_refresh(0);
                direct_cc.tablet_on = !direct_cc.tablet_on;
                direct_cc_dirty = 1;
            }
        }
        break;
    case CC_ACT_OSK_TOGGLE: direct_cc_close(1); screen_osk_toggle(); break;
    case CC_ACT_LOCK: direct_cc_close(1); direct_send_cmd("lock", K_ACT_LOCK); break;
    case CC_ACT_HOME: direct_cc_close(1); direct_send_cmd("home", K_ACT_HOME); break;
    case CC_ACT_TOOL_MIXER: direct_cc_close(1); direct_open(PANEL_BLOCK_VOLUME, NULL, NULL); break;
    case CC_ACT_TOOL_BT: direct_cc_close(1); direct_open(PANEL_BLOCK_BLUETOOTH, NULL, NULL); break;
    case CC_ACT_TOOL_NET: direct_cc_close(1); direct_open(PANEL_BLOCK_NETWORK, NULL, NULL); break;
    case CC_ACT_TOOL_SETTINGS:
        direct_cc_close(1);
        if (!direct_cc_is_settings) direct_open(PANEL_BLOCK_NONE, "settings", NULL);
        break;
    case CC_ACT_TOOL_EDIT:
        direct_cc_close(1);
        direct_open(PANEL_BLOCK_NONE, "settings", "control-center");
        break;
    default: break;
    }
}

/* A bar on the screen, as screen_bar_poll_prepare last found: its events are read. */
static int direct_bar_shown;

int screen_bar_poll_prepare(struct pollfd *fds, int max, int *timeout_ms)
{
    *timeout_ms = -1;
    direct_poll_status_n = -1;
    direct_poll_tablet_idx = -1;
    direct_bar_shown = 0;
    for (int i = 0; !window_mode && !tty_on() && card >= 0 && !lent && i < (extended ? (int)noutputs : !!noutputs); i++) {
        uint32_t *px, w, h, bh;
        struct bar_cache *bar;
        struct drm_clip_rect *damage;
        direct_cc_target_surface(i, &px, &w, &h, NULL, &bh, &bar, &damage);
        direct_bar_shown |= bar->valid && px && h >= bh;
    }
    if (!direct_bar_shown) {
        if (direct_audio_held) { direct_audio_held = 0; if (base_audio_set_persistent) base_audio_set_persistent(0); }
        return 0;
    }
    if (!direct_audio_held) { direct_audio_held = 1; if (base_audio_set_persistent) base_audio_set_persistent(1); }
    int n = 0, st_ms = -1;
    if (base_status_poll_prepare && max > 0) {
        n = base_status_poll_prepare(fds, max > BASE_STATUS_POLL_MAX ? BASE_STATUS_POLL_MAX : max, &st_ms);
        direct_poll_status_n = n;
    }
    if (direct_tablet_fd == -1) {
        char dir[256];
        struct base_watch_spec spec = { dir, IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE | IN_MOVED_FROM };
        direct_tablet_fd = base_path_parent(TABLET_STATE, dir, sizeof dir) == 0 ? base_inotify_open(&spec, 1, NULL) : -2;
        if (direct_tablet_fd < 0) direct_tablet_fd = -2;
    }
    if (direct_tablet_fd >= 0 && n < max) {
        direct_poll_tablet_idx = n;
        fds[n++] = (struct pollfd){ .fd = direct_tablet_fd, .events = POLLIN };
    }
    int bar_ms;
    if (base_wall_period(5, &bar_ms) != direct_bar_tick) bar_ms = 0;
    if (st_ms >= 0 && st_ms < bar_ms) bar_ms = st_ms;
    *timeout_ms = bar_ms;
    return n;
}

void screen_bar_poll_dispatch(const struct pollfd *fds, int n, int polled)
{
    int changed = 0, active = polled >= 0 && direct_bar_shown;
    if (!fds && n == 0 && polled > 0) {
        changed = 1;
    } else {
        if (base_status_poll_dispatch && direct_poll_status_n >= 0) {
            int sn = direct_poll_status_n < n ? direct_poll_status_n : n;
            direct_poll_status_n = -1;
            changed |= base_status_poll_dispatch(fds, sn, polled, active);
        }
        if (polled > 0 && direct_poll_tablet_idx >= 0 && direct_poll_tablet_idx < n) {
            short ev = fds[direct_poll_tablet_idx].revents;
            if (ev & (POLLERR | POLLHUP | POLLNVAL)) {
                close(direct_tablet_fd); direct_tablet_fd = -1; changed = 1;
            } else if (ev & POLLIN) {
                const char *name = strrchr(TABLET_STATE, '/');
                changed |= base_inotify_name_changed(direct_tablet_fd, name ? name + 1 : TABLET_STATE);
            }
        }
        direct_poll_tablet_idx = -1;
    }
    if (!active) return;
    long long cur = base_wall_period(5, NULL);
    if (cur != direct_bar_tick) { direct_bar_tick = cur; changed = 1; }
    if (!changed) return;
    if (direct_cc_open && direct_cc_ready && cc_refresh) {
        struct cc_host host = direct_cc_host_spec();
        cc_refresh(&direct_cc, &host);
        direct_cc_dirty = 1;
    }
    direct_bar_refresh(1);
}

int screen_cc_key(int key)
{
    if (!direct_cc_open || window_mode || tty_on()) return 0;
    if (key == 27) {
        direct_cc_close(1);
        return 1;
    }
    if (key == K_SHOWN || key == K_REPAINT || key == K_POINTER) {
        return 0;
    }
    int mods = keys_modifiers ? keys_modifiers() : 0;
    int is_quit = key == K_CLOSE ||
                  (key_action ? key_action(key, mods) == ACT_QUIT : key == ('q' & 0x1F));
    if (is_quit || (key_action_is_system && key_action_is_system(key))) {
        direct_cc_close(1);
        return 0;
    }
    return 1;
}

static int direct_osk_owns_slot(int slot)
{
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        if (direct_osk.slots[i].active && direct_osk.slots[i].id == slot) return 1;
    }
    return 0;
}

static void direct_output_local(int out_idx, int x, int y, int *lx, int *ly)
{
    *lx = x; *ly = y;
    if (!extended || !noutputs) return;
    if (out_idx < 0 || (uint32_t)out_idx >= noutputs) out_idx = 0;
    const struct output *o = &outputs[out_idx];
    if (o->logical_width > 0 && o->logical_height > 0 && o->surface) {
        *lx = (int)((int64_t)(x - o->x) * (int64_t)o->surface->width / o->logical_width);
        *ly = (int)((int64_t)(y - o->y) * (int64_t)o->surface->height / o->logical_height);
    }
}

int screen_osk_pointer(enum screen_osk_ev ev, int slot, int x, int y)
{
    if (window_mode || tty_on()) return 0;
    if (ev == SCREEN_OSK_HOVER) {
        if (!direct_cc_open || !cc_hover) return 0;
        int hlx = x, hly = y, hout = 0;
        if (extended && noutputs > 0) hout = screen_output_at(x, y, &hlx, &hly);
        int inside = hout == direct_cc_output && hlx >= direct_cc_ox && hlx < direct_cc_ox + direct_cc_pw &&
                     hly >= direct_cc_oy && hly < direct_cc_oy + direct_cc_ph;
        if (cc_hover(&direct_cc, inside ? hlx - direct_cc_ox : -1, inside ? hly - direct_cc_oy : -1)) {
            direct_cc_dirty = 1;
            if (card >= 0 && noutputs && !lent) screen_flush();
        }
        return inside;
    }
    if (ev == SCREEN_OSK_CANCEL) {
        if (direct_cc_open) {
            direct_cc_slot = -999;
            if (cc_cancel && cc_cancel(&direct_cc)) {
                direct_cc_dirty = 1;
                screen_flush();
            }
        }
    } else if (direct_cc_open && ev == SCREEN_OSK_MOVE && slot == direct_cc_slot) {
        int clx, cly;
        direct_output_local(direct_cc_output, x, y, &clx, &cly);
        if (cc_drag && cc_drag(&direct_cc, clx - direct_cc_ox, cly - direct_cc_oy) && direct_cc_open) {
            direct_cc_dirty = 1;
            screen_flush();
        }
        return 1;
    } else if (direct_cc_open && ev == SCREEN_OSK_UP && slot == direct_cc_slot) {
        direct_cc_slot = -999;
        if (cc_release) (void)cc_release(&direct_cc);
        return 1;
    }

    int target = extended && noutputs > 0 && selected_output >= 0 && (uint32_t)selected_output < noutputs ? selected_output : 0;
    uint32_t *px, tw, th, tbar_h;
    double ts;
    struct bar_cache *tbar;
    struct drm_clip_rect *tdirty;
    direct_cc_target_surface(target, &px, &tw, &th, &ts, &tbar_h, &tbar, &tdirty);
    int lx = x, ly = y, click_out = target;
    int is_click = ev == SCREEN_OSK_DOWN || ev == SCREEN_OSK_MIDDLE;
    if (extended && noutputs > 0) {
        if (is_click) {
            click_out = screen_output_at(x, y, &lx, &ly);
            if (click_out < 0) {
                if (ev == SCREEN_OSK_DOWN && direct_cc_open) { direct_cc_close(1); return 1; }
                return 0;
            }
            direct_cc_target_surface(click_out, &px, &tw, &th, &ts, &tbar_h, &tbar, &tdirty);
        } else {
            direct_output_local(target, x, y, &lx, &ly);
        }
    }
    if (is_click && ly >= 0 && ly < (int)tbar_h && tbar && tbar->valid) {
        const struct panel_layout *pl = &tbar->layout;
        for (int i = 0; i < pl->nhits; i++) {
            if (lx < pl->hits[i].x0 || lx >= pl->hits[i].x1) continue;
            enum panel_block id = pl->hits[i].id;
            if (ev == SCREEN_OSK_MIDDLE)
                return id == PANEL_BLOCK_VOLUME ? direct_open(PANEL_BLOCK_VOLUME, NULL, NULL) : 0;
            if (id == PANEL_BLOCK_CC || id == PANEL_BLOCK_VOLUME) {
                if (!direct_cc_is_locked && cc_init && cc_paint) {
                    if (direct_cc_open) direct_cc_close(1);
                    else direct_cc_open_at(click_out);
                    return 1;
                }
            } else if (id == PANEL_BLOCK_HOME || (id == PANEL_BLOCK_LOCACHY && tbar->snap.can_home)) {
                if (direct_cc_open) direct_cc_close(1);
                direct_send_cmd("home", K_ACT_HOME);
                return 1;
            } else if (id == PANEL_BLOCK_CLOSE) {
                if (direct_cc_open) direct_cc_close(1);
                if (keys_inject) keys_inject(K_CLOSE, 0, NULL);
                return 1;
            } else if (id == PANEL_BLOCK_OSK) {
                if (direct_cc_open) direct_cc_close(1);
                screen_osk_toggle();
                return 1;
            } else if (id == PANEL_BLOCK_TABLET) {
                direct_cc_on_action(CC_ACT_TABLET_TOGGLE, NULL);
                return 1;
            } else if (id == PANEL_BLOCK_ROTATE) {
                int on;
                if (direct_cc_is_locked || !cc_rotation || !cc_rotation(tbar->snap.tablet_on, &on, 1)) return 0;
                direct_bar_refresh(1);
                return 1;
            } else if (direct_open(id, NULL, NULL)) {
                return 1;
            }
        }
    }
    if (ev == SCREEN_OSK_MIDDLE) return 0;
    if (ev == SCREEN_OSK_DOWN && direct_cc_open) {
        int on_cc_out = !extended || click_out == direct_cc_output;
        if (on_cc_out && lx >= direct_cc_ox && lx < direct_cc_ox + direct_cc_pw &&
            ly >= direct_cc_oy && ly < direct_cc_oy + direct_cc_ph) {
            direct_cc_slot = slot;
            if (cc_press) (void)cc_press(&direct_cc, lx - direct_cc_ox, ly - direct_cc_oy);
            if (direct_cc_dirty && direct_cc_open) screen_flush();
            return 1;
        }
        direct_cc_close(1);
        return 1;
    }
    if (extended && noutputs > 0 && ev == SCREEN_OSK_DOWN && click_out != target) return 0;
    if (!direct_osk_ready || direct_osk.vis == OSK_HIDDEN) return 0;
    int s120 = scale120(ts);
    int kh = osk_height ? osk_height(&direct_osk, (int)tw, (int)th, s120) : 0;
    if (kh <= 0 || !tw || !th) return 0;
    if (kh > (int)th) kh = (int)th;
    int y0 = (int)th - kh;
    if (osk_set_size && (direct_osk.width != (int)tw || direct_osk.height != kh || direct_osk.scale120 != s120))
        osk_set_size(&direct_osk, (int)tw, kh, s120);
    int prev_h = kh;
    direct_osk_last_h = prev_h;
    int changed = 0;
    if (ev == SCREEN_OSK_DOWN) {
        if (ly < y0) return 0;
        if (osk_touch_down)
            changed = osk_touch_down(&direct_osk, slot, lx, ly - y0, base_monotonic_ms(), direct_osk_emit, NULL);
    } else if (ev == SCREEN_OSK_MOVE) {
        if (!direct_osk_owns_slot(slot)) return 0;
        if (osk_touch_move)
            changed = osk_touch_move(&direct_osk, slot, lx, ly - y0, base_monotonic_ms(), direct_osk_emit, NULL);
    } else if (ev == SCREEN_OSK_UP) {
        if (!direct_osk_owns_slot(slot)) return 0;
        if (osk_touch_up)
            changed = osk_touch_up(&direct_osk, slot, base_monotonic_ms(), direct_osk_emit, NULL);
    } else if (ev == SCREEN_OSK_CANCEL) {
        if (osk_touch_cancel) changed = osk_touch_cancel(&direct_osk);
    } else {
        return 0;
    }
    if (changed || direct_osk.dirty) {
        direct_osk.dirty = 1;
        screen_flush();
    }
    return 1;
}

int screen_osk_tick_ms(void)
{
    if (window_mode || tty_on() || !direct_osk_ready || direct_osk.vis == OSK_HIDDEN ||
        !osk_tick || !osk_next_deadline_ms) {
        return -1;
    }
    long long now = base_monotonic_ms();
    int changed = osk_tick(&direct_osk, now, direct_osk_emit, NULL);
    if (changed || direct_osk.dirty) {
        direct_osk.dirty = 1;
        screen_flush();
    }
    if (direct_osk.vis == OSK_HIDDEN) return -1;
    return osk_next_deadline_ms(&direct_osk, base_monotonic_ms());
}

/*
 * The cursor: one ARGB buffer on the card, the cursor plane of every output's
 * CRTC (a lease brings them along, as process 1 does not ask for universal
 * planes). Where a driver has none (simpledrm), it is blended into that
 * output's scanout and the picture put back under it when it moves. Its
 * image is the cursor theme's (XCURSOR_THEME at XCURSOR_SIZE, as on the
 * shared display; theme_file), times the scale; or a drawn arrow.
 */
#define CURSOR_MAX 128
static int cursor_shape = CURSOR_ARROW, cursor_on, cursor_x, cursor_y;
static uint32_t cursor_image[CURSOR_MAX * CURSOR_MAX]; /* premultiplied ARGB */
static int cursor_w, cursor_h, hot_x, hot_y, cursor_loaded = -1;
static uint32_t cursor_handle, cursor_side;
static uint32_t *cursor_map;
static uint64_t cursor_map_size;
static struct dumb_buffer cursor_bo[4]; /* per-transform cursor BOs (0..3) when outputs differ */
static uint32_t cursor_bo_side[4];
static int cursor_put_on; /* on the outputs of card: to take off again */
static int cursor_output = -1; /* extended mode: output currently holding the cursor */

static const char *const arrow[] = {
    "X          ", "XX         ", "X.X        ", "X..X       ", "X...X      ", "X....X     ",
    "X.....X    ", "X......X   ", "X.......X  ", "X........X ", "X.....XXXXX", "X..X..X    ",
    "X.X X..X   ", "XX  X..X   ", "X    X..X  ", "     X..X  ", "      XX   ",
};
static const char *const beam[] = {
    "XXX XXX", "X..X..X", "XXX.XXX", "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ",
    "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ", "XXX.XXX", "X..X..X", "XXX XXX",
};

/* Cursor theme lookup as libwayland-cursor does it for the shared display
 * (cursor/xcursor.c, ported from libXcursor; wayland-backend.c loads the
 * window cursor through it): the theme XCURSOR_THEME ("default" when unset)
 * in each directory of XCURSOR_PATH, else of $XDG_DATA_HOME/icons (when
 * absolute) and ~/.icons:/usr/share/icons:/usr/share/pixmaps:~/.cursors:
 * /usr/share/cursors/xorg-x11:/usr/share/icons; then, depth first, the
 * themes the first index.theme found names in its first Inherits= line
 * (names split at ',', ';' and blanks), each theme once. */
#define CURSOR_THEME_DEPTH 8

static int cursor_find(const char *theme, const char *name, char *path, size_t size,
                       char visited[][64], int *nvisited, int depth)
{
    if (!theme[0] || strchr(theme, '/') || strlen(theme) >= 64 || depth > CURSOR_THEME_DEPTH) return 0;
    for (int i = 0; i < *nvisited; i++) {
        if (strcmp(visited[i], theme) == 0) return 0;
    }
    if (*nvisited < CURSOR_THEME_DEPTH * 4) snprintf(visited[(*nvisited)++], 64, "%s", theme);
    static const char *const fallback = "~/.icons:/usr/share/icons:/usr/share/pixmaps:~/.cursors:"
                                        "/usr/share/cursors/xorg-x11:/usr/share/icons";
    char search[2048], dir[PATH_MAX], inherits[512] = "";
    const char *env = getenv("XCURSOR_PATH"), *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (env) snprintf(search, sizeof search, "%s", env);
    else if (data && data[0] == '/') snprintf(search, sizeof search, "%s/icons:%s", data, fallback);
    else snprintf(search, sizeof search, "%s", fallback);
    int have_inherits = 0;
    for (const char *p = search; p != NULL;) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        dir[0] = '\0';
        if (len > 0 && p[0] == '~' && (len == 1 || p[1] == '/')) {
            if (home && home[0] == '/') snprintf(dir, sizeof dir, "%s%.*s", home, (int)(len - 1), p + 1);
        } else if (len > 0 && len < sizeof dir) {
            memcpy(dir, p, len);
            dir[len] = '\0';
        }
        p = colon ? colon + 1 : NULL;
        if (!dir[0]) continue;
        int n = snprintf(path, size, "%s/%s/cursors/%s", dir, theme, name);
        if (n > 0 && (size_t)n < size && access(path, R_OK) == 0) return 1;
        if (!have_inherits) {
            char index[PATH_MAX], line[1024];
            n = snprintf(index, sizeof index, "%s/%s/index.theme", dir, theme);
            FILE *f = n > 0 && (size_t)n < sizeof index ? fopen(index, "re") : NULL;
            while (f && !have_inherits && fgets(line, sizeof line, f)) {
                if (strncmp(line, "Inherits", 8) != 0) continue;
                const char *l = line + 8;
                while (*l == ' ') l++;
                if (*l++ != '=') continue;
                size_t out_n = 0;
                inherits[0] = '\0';
                while (*l) {
                    while (*l && strchr(",; \t\n", *l)) l++;
                    if (!*l) break;
                    size_t tlen = strcspn(l, ",; \t\n");
                    if (out_n + (out_n > 0) + tlen + 1 > sizeof inherits) break;
                    if (out_n > 0) inherits[out_n++] = ':';
                    memcpy(inherits + out_n, l, tlen);
                    out_n += tlen;
                    inherits[out_n] = '\0';
                    l += tlen;
                }
                have_inherits = 1;
            }
            if (f) fclose(f);
        }
    }
    for (const char *p = inherits; have_inherits && p != NULL;) {
        char parent[64];
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        if (len > 0 && len < sizeof parent) {
            memcpy(parent, p, len);
            parent[len] = '\0';
            if (cursor_find(parent, name, path, size, visited, nvisited, depth + 1)) return 1;
        }
        p = colon ? colon + 1 : NULL;
    }
    return 0;
}

/* An Xcursor file's image of the nominal size nearest want. */
static int xcursor(const char *name, int want)
{
    char path[256], visited[CURSOR_THEME_DEPTH * 4][64];
    int nvisited = 0;
    const char *theme = getenv("XCURSOR_THEME");
    if (!cursor_find(theme && theme[0] ? theme : "default", name, path, sizeof path, visited, &nvisited, 0)) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    off_t size = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
    uint8_t *buf = size >= 16 && size <= (4 << 20) ? malloc((size_t)size) : NULL;
    int ok = buf && pread(fd, buf, (size_t)size, 0) == size;
    if (fd >= 0) close(fd);
    uint32_t h[4], best = 0, best_size = 0;
    if (ok) memcpy(h, buf, sizeof h);
    if (!ok || h[0] != 0x72756358u || h[3] > 4096 || h[1] + (uint64_t)h[3] * 12 > (uint64_t)size) {
        free(buf);
        return 0;
    }
    for (uint32_t i = 0; i < h[3]; i++) {
        uint32_t toc[3];
        memcpy(toc, buf + h[1] + i * 12, sizeof toc);
        if (toc[0] != 0xFFFD0002u) continue; /* an image */
        if (!best || abs((int)toc[1] - want) < abs((int)best_size - want)) {
            best = toc[2];
            best_size = toc[1];
        }
    }
    uint32_t c[9];
    if (!best || best + sizeof c > (uint64_t)size) { free(buf); return 0; }
    memcpy(c, buf + best, sizeof c); /* header, type, size, version, w, h, xhot, yhot, delay */
    if (c[4] == 0 || c[5] == 0 || c[4] > CURSOR_MAX || c[5] > CURSOR_MAX || c[6] >= c[4] || c[7] >= c[5] ||
        best + c[0] + (uint64_t)c[4] * c[5] * 4 > (uint64_t)size) {
        free(buf);
        return 0;
    }
    cursor_w = (int)c[4]; cursor_h = (int)c[5]; hot_x = (int)c[6]; hot_y = (int)c[7];
    memcpy(cursor_image, buf + best + c[0], (size_t)cursor_w * cursor_h * 4);
    free(buf);
    return 1;
}

static void load_cursor_at(double s)
{
    if (s <= 0) s = 1.0;
    int key = cursor_shape * 1000 + (int)(s * 100);
    if (key == cursor_loaded) return;
    cursor_loaded = key;
    const char *env = getenv("XCURSOR_SIZE");
    int base = env ? atoi(env) : 0;
    int want = (int)((base > 0 && base <= 128 ? base : 24) * s + 0.5), text = cursor_shape == CURSOR_TEXT;
    if (!xcursor(text ? "xterm" : "left_ptr", want) && !xcursor(text ? "text" : "default", want)) {
        const char *const *rows_of = text ? beam : arrow;
        int n = text ? (int)(sizeof beam / sizeof beam[0]) : (int)(sizeof arrow / sizeof arrow[0]);
        int w = (int)strlen(rows_of[0]), k = (int)(s * 1.4 + 0.5);
        if (k < 1) k = 1;
        if (w * k > CURSOR_MAX || n * k > CURSOR_MAX) k = CURSOR_MAX / (n > w ? n : w);
        cursor_w = w * k;
        cursor_h = n * k;
        hot_x = text ? cursor_w / 2 : 0;
        hot_y = text ? cursor_h / 2 : 0;
        for (int y = 0; y < cursor_h; y++) {
            for (int x = 0; x < cursor_w; x++) {
                char c = rows_of[y / k][x / k];
                cursor_image[y * cursor_w + x] = c == 'X' ? 0xFF000000u : c == '.' ? 0xFFFFFFFFu : 0;
            }
        }
    }
}

/* Turned cursor image dimensions and hotspot in native buffer coordinates. */
static void cursor_turned_geom(int transform, int *tw, int *th, int *thx, int *thy)
{
    int t = transform & 3;
    *tw = (t & 1) ? cursor_h : cursor_w;
    *th = (t & 1) ? cursor_w : cursor_h;
    *thx = hot_x;
    *thy = hot_y;
    monitor_transform_pixel(t, 1, cursor_w, cursor_h, thx, thy);
}

/* Sample cursor_image turned by transform at native cursor pixel (nx, ny). */
static inline uint32_t cursor_sample_turned(int transform, int nx, int ny)
{
    int t = transform & 3, sx = nx, sy = ny;
    monitor_transform_pixel(t, 0, (t & 1) ? cursor_h : cursor_w, (t & 1) ? cursor_w : cursor_h, &sx, &sy);
    return cursor_image[sy * cursor_w + sx];
}

/* Where the cursor's hot spot is on output o, in native buffer pixels. */
static void cursor_place(const struct output *o, int *x, int *y)
{
    uint32_t pw, ph;
    output_canvas_size(o, &pw, &ph);
    int tx, ty;
    if (extended) {
        tx = (int)((int64_t)(cursor_x - o->x) * pw / o->logical_width);
        ty = (int)((int64_t)(cursor_y - o->y) * ph / o->logical_height);
    } else if (pw == width && ph == height) {
        tx = cursor_x;
        ty = cursor_y;
    } else {
        struct drm_clip_rect fit = fit_rect(width, height, pw, ph);
        tx = fit.x1 + (int)((int64_t)cursor_x * (fit.x2 - fit.x1) / (int64_t)width);
        ty = fit.y1 + (int)((int64_t)cursor_y * (fit.y2 - fit.y1) / (int64_t)height);
    }
    *x = tx;
    *y = ty;
    monitor_transform_pixel(o->transform & 3, 1, (int)pw, (int)ph, x, y);
}

/* Draw (or only take away, draw 0) the cursor in o's scanout, reading
 * background pixels from cached RAM (never WC VRAM) and writing sequentially. */
static void soft_cursor_flush(struct output *o, int draw)
{
    if (!o->soft_cursor || o->map == NULL) return;
    struct drm_clip_rect *r = &o->cursor_at;
    uint32_t dw = o->mode.hdisplay, dh = o->mode.vdisplay;
    uint32_t pw, ph;
    output_canvas_size(o, &pw, &ph);
    const uint32_t *src;
    uint32_t sw, sh;
    output_source(o, &src, &sw, &sh);
    struct drm_clip_rect fit = sw && sh ? fit_rect(sw, sh, pw, ph) : (struct drm_clip_rect){0};
    uint32_t hborder = hover_active(o) ? hover_thickness(o) : 0;
    if (r->x1 != r->x2) {
        if (src && sw && sh) {
            copy_fit_clip_turned(o->map, o->pitch, dw, dh, src, sw, sh, fit, *r, o->transform);
            struct drm_clip_rect strips[4];
            if (hborder && hover_strips(o, strips)) hover_paint(o, strips, *r);
            dirty_fb(o->fb_id, r, 1);
        }
        *r = (struct drm_clip_rect){ 0 };
    }
    if (!draw || !cursor_on || lent) return;
    if (extended) {
        if (screen_output_at(cursor_x, cursor_y, NULL, NULL) != (int)(o - outputs)) return;
        load_cursor_at(o->surface->scale);
    }
    int ox, oy, cw, ch, hx, hy;
    cursor_place(o, &ox, &oy);
    cursor_turned_geom(o->transform, &cw, &ch, &hx, &hy);
    int x0 = ox - hx, y0 = oy - hy;
    int x1 = x0 < 0 ? 0 : x0, y1 = y0 < 0 ? 0 : y0;
    int x2 = x0 + cw > (int)dw ? (int)dw : x0 + cw;
    int y2 = y0 + ch > (int)dh ? (int)dh : y0 + ch;
    if (x1 >= x2 || y1 >= y2) return;

    int same_size = (o->transform == 0 && dw == sw && dh == sh);
    uint32_t fw = fit.x2 - fit.x1, fh = fit.y2 - fit.y1;
    uint32_t row_buf[CURSOR_MAX];
    int span = x2 - x1;
    for (int y = y1; y < y2; y++) {
        const uint32_t *srow = NULL;
        if (o->transform == 0 && src && sw > 0 && sh > 0) {
            if (same_size) srow = src + (uint64_t)y * sw;
            else if ((uint32_t)y >= fit.y1 && (uint32_t)y < fit.y2 && fh > 0)
                srow = src + (uint64_t)((uint64_t)((uint32_t)y - fit.y1) * sh / fh) * sw;
        }
        int y_border = hborder > 0 && ((uint32_t)y < hborder || (uint32_t)y >= dh - hborder);
        const uint32_t *crow = o->transform == 0 ? cursor_image + (y - y0) * cursor_w + (x1 - x0) : NULL;
        for (int i = 0; i < span; i++) {
            int x = x1 + i;
            uint32_t d = 0;
            if (y_border || (hborder > 0 && ((uint32_t)x < hborder || (uint32_t)x >= dw - hborder))) d = HOVER_GREEN;
            else if (o->transform != 0 && src && sw > 0 && sh > 0)
                d = sample_native_pixel(src, sw, sh, dw, dh, fit, o->transform, (uint32_t)x, (uint32_t)y);
            else if (srow && same_size) d = srow[x];
            else if (srow && (uint32_t)x >= fit.x1 && (uint32_t)x < fit.x2 && fw > 0)
                d = srow[(uint64_t)((uint32_t)x - fit.x1) * sw / fw];
            uint32_t sp = crow ? crow[i] : cursor_sample_turned(o->transform, x - x0, y - y0), a = sp >> 24;
            if (a == 0) {
                row_buf[i] = d;
            } else if (a == 255) {
                row_buf[i] = sp & 0xFFFFFFu;
            } else {
                uint32_t inv = 255u - a, out = 0;
                for (int sh_c = 0; sh_c < 24; sh_c += 8) {
                    uint32_t dc = ((d >> sh_c) & 0xFFu) * inv + 128u;
                    uint32_t ch_v = ((sp >> sh_c) & 0xFFu) + ((dc + (dc >> 8)) >> 8);
                    out |= (ch_v > 255u ? 255u : ch_v) << sh_c;
                }
                row_buf[i] = out;
            }
        }
        memcpy(o->map + (uint64_t)y * o->pitch + (uint64_t)x1 * 4u, row_buf, (size_t)span * 4);
    }
    *r = (struct drm_clip_rect){ x1, y1, x2, y2 };
    dirty_fb(o->fb_id, r, 1);
}

static void cursor_drop(int fd)
{
    for (uint32_t i = 0; i < noutputs; i++) outputs[i].cursor_at = (struct drm_clip_rect){ 0 };
    for (int t = 0; t < 4; t++) {
        dumb_destroy(fd, &cursor_bo[t]);
        cursor_bo_side[t] = 0;
    }
    cursor_handle = 0; cursor_map = NULL; cursor_map_size = 0; cursor_side = 0;
    cursor_put_on = 0; cursor_output = -1;
}

static uint32_t cursor_prepare_bo_for(int fd, int transform)
{
    int t = transform & 3;
    int cw, ch, hx, hy;
    cursor_turned_geom(t, &cw, &ch, &hx, &hy);
    uint32_t side = cw > 64 || ch > 64 ? CURSOR_MAX : 64;
    if (cursor_bo[t].handle == 0 || side != cursor_bo_side[t]) {
        dumb_destroy(fd, &cursor_bo[t]);
        cursor_bo_side[t] = 0;
        struct drm_mode_create_dumb dumb = { .width = side, .height = side, .bpp = 32 };
        struct drm_mode_map_dumb m = { 0 };
        if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0) {
            cursor_bo[t].handle = dumb.handle;
            m.handle = dumb.handle;
            void *p = dumb.pitch == side * 4 && ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m) == 0 ?
                      mmap(NULL, (size_t)dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset) :
                      MAP_FAILED;
            if (p != MAP_FAILED) {
                cursor_bo[t].map = p;
                cursor_bo[t].map_size = dumb.size;
                cursor_bo[t].pitch = dumb.pitch;
                cursor_bo_side[t] = side;
            } else {
                dumb_destroy(fd, &cursor_bo[t]);
            }
        }
    }
    if (cursor_bo[t].map != NULL) {
        uint32_t *dst = (uint32_t *)cursor_bo[t].map;
        memset(dst, 0, (size_t)cursor_bo_side[t] * cursor_bo_side[t] * 4);
        if (t == 0) {
            for (int y = 0; y < cursor_h; y++)
                memcpy(dst + (size_t)y * cursor_bo_side[t], cursor_image + y * cursor_w, (size_t)cursor_w * 4);
        } else {
            for (int y = 0; y < ch; y++) {
                uint32_t *row = dst + (size_t)y * cursor_bo_side[t];
                for (int x = 0; x < cw; x++) row[x] = cursor_sample_turned(t, x, y);
            }
        }
    }
    /* Keep legacy single-BO globals reflecting the first output's transform for
     * direct-inclusion fixtures. */
    if (noutputs > 0 && t == (outputs[0].transform & 3)) {
        cursor_handle = cursor_bo[t].handle;
        cursor_map = (uint32_t *)cursor_bo[t].map;
        cursor_map_size = cursor_bo[t].map_size;
        cursor_side = cursor_bo_side[t];
    }
    return cursor_bo[t].handle;
}

static void cursor_move_output(struct output *o)
{
    if (o->soft_cursor) { soft_cursor_flush(o, 1); return; }
    int ox, oy, cw, ch, hx, hy;
    cursor_place(o, &ox, &oy);
    cursor_turned_geom(o->transform, &cw, &ch, &hx, &hy);
    struct drm_mode_cursor2 c = { .flags = DRM_MODE_CURSOR_MOVE, .crtc_id = o->crtc_id,
                                  .x = ox - hx, .y = oy - hy };
    ioctl(card, DRM_IOCTL_MODE_CURSOR2, &c);
}

/* The cursor as it should be on every output of fd: its image, or none. */
static void cursor_put(int fd)
{
    if (fd < 0 || lent || noutputs == 0) return;
    if (!cursor_on || cursor_shape == CURSOR_NONE) {
        if (!cursor_put_on) return;
        cursor_put_on = 0; cursor_output = -1;
        for (uint32_t i = 0; i < noutputs; i++) {
            struct output *o = &outputs[i];
            struct drm_mode_cursor2 c = { .flags = DRM_MODE_CURSOR_BO, .crtc_id = o->crtc_id };
            if (!o->soft_cursor) ioctl(fd, DRM_IOCTL_MODE_CURSOR2, &c);
            soft_cursor_flush(o, 0);
        }
        return;
    }
    int target = extended ? screen_output_at(cursor_x, cursor_y, NULL, NULL) : -1;
    double s = extended && target >= 0 && (uint32_t)target < noutputs && outputs[target].surface ?
               outputs[target].surface->scale : screen_scale();
    load_cursor_at(s);
    int prepared[4] = { 0 };
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        int show_here = !extended || (int)i == target;
        if (extended) soft_cursor_flush(o, 0);
        struct drm_mode_cursor2 c = { .flags = DRM_MODE_CURSOR_BO, .crtc_id = o->crtc_id };
        int t = o->transform & 3;
        if (show_here) {
            if (!prepared[t]) {
                cursor_prepare_bo_for(fd, t);
                prepared[t] = 1;
            }
            int x, y, cw, ch, hx, hy;
            cursor_place(o, &x, &y);
            cursor_turned_geom(t, &cw, &ch, &hx, &hy);
            c = (struct drm_mode_cursor2){ .flags = DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE,
                .crtc_id = o->crtc_id, .x = x - hx, .y = y - hy, .width = cursor_bo_side[t],
                .height = cursor_bo_side[t], .handle = cursor_bo[t].handle, .hot_x = hx, .hot_y = hy };
        }
        o->soft_cursor = (show_here && cursor_bo[t].map == NULL) || ioctl(fd, DRM_IOCTL_MODE_CURSOR2, &c) < 0;
        if (show_here) soft_cursor_flush(o, 1);
    }
    if (extended) cursor_output = target;
    cursor_put_on = 1;
}

void screen_cursor_move(int x, int y)
{
    cursor_x = x; cursor_y = y;
    if (card < 0 || lent || !cursor_on || cursor_shape == CURSOR_NONE) return;
    if (extended) {
        int target = screen_output_at(cursor_x, cursor_y, NULL, NULL);
        if (target != cursor_output) { cursor_put(card); return; }
        if (target >= 0 && (uint32_t)target < noutputs) cursor_move_output(&outputs[target]);
        return;
    }
    for (uint32_t i = 0; i < noutputs; i++) cursor_move_output(&outputs[i]);
}

void screen_cursor_visible(int on)
{
    if (on == cursor_on) return;
    cursor_on = on;
    cursor_put(card);
}

void screen_cursor(int shape)
{
    if (shape == cursor_shape) return;
    cursor_shape = shape;
#ifdef CONFIG_WAYLAND
    if (window_mode) wl_backend_cursor(shape); /* the compositor draws a window's cursor */
#endif
    cursor_put(card);
}
