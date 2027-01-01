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
 * with it; the screen the pointer is on, among several, has a green frame.
 * Instead of a lease it can get a view's screen (screen_take_view): the one
 * output's scanout is then memory shared with the link that sends the picture
 * to another computer.
 * Text is drawn pixel for pixel in the logical picture with a PSF1 or PSF2
 * console font: Terminus, TEXT_H pixels high times the first output's scale
 * (MONITORS_CONF, as on the shared display), so the cells, not the picture,
 * grow with the scale.
 */
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#include "config.h"
#include "control-center.h"
#include "file-io.h"
#include "fontmatch.h"
#include "internal.h"
#include "osk.h"
#include "panel.h"
#include "psf.h"
#include "reexec.h"
#include "status.h"
#include "monitor-layout.h"
#include "monitor-mode.h"
#include "include/monitor-profile.h"
#include "include/view-screen.h"
#include "include/wayland-backend.h"
#include "include/tty-backend.h"

/* Weak hooks so standalone screen.c unit tests and process 1 (musl) stay clean
 * without pulling the optional screenshot, OSK, Control Center, keys, status,
 * backlight or configuration modules unless linked. A file is linked whole:
 * osk_init answers for every osk_ function (direct_osk_ready), and cc_init for
 * every cc_ one (direct_cc_open). */
__attribute__((weak)) void keys_inject(int key, int mods, const char *utf8);
__attribute__((weak)) int keys_modifiers(void);
__attribute__((weak)) int key_action(int key, int mods);
__attribute__((weak)) int key_action_is_system(int key);
__attribute__((weak)) void panel_set_osk_state(int state);
__attribute__((weak)) void panel_set_locked(int locked);
__attribute__((weak)) int base_audio_key(int action_key, char *toast, size_t size);
__attribute__((weak)) void base_audio_set_persistent(int on);
__attribute__((weak)) int base_status_poll_prepare(struct pollfd *fds, int max, int *timeout_ms);
__attribute__((weak)) int base_status_poll_dispatch(const struct pollfd *fds, int n, int polled, int check_status);
__attribute__((weak)) int base_brightness_key(int action_key, char *toast, size_t size);
__attribute__((weak)) int control_send_fields(int sock, const char *const *fields);
__attribute__((weak)) void cc_init(struct cc_state *cc);
__attribute__((weak)) void cc_refresh(struct cc_state *cc, const struct cc_host *host);
__attribute__((weak)) void cc_layout_size(const struct cc_state *cc, uint32_t s120, int max_w_px, int max_h_px,
                                          int *out_w_px, int *out_h_px);
__attribute__((weak)) int cc_paint(struct cc_state *cc, uint32_t *px, int buf_w, int buf_h, int stride,
                                   int ox, int oy, int panel_w, int panel_h, uint32_t s120);
__attribute__((weak)) int cc_pointer(struct cc_state *cc, enum cc_pointer_ev ev, int px, int py);
__attribute__((weak)) int cc_rotation(int tablet_on, int *on, int toggle);
__attribute__((weak)) void osk_init(struct osk *osk, int dock);
__attribute__((weak)) int osk_load_rc(struct osk *osk, enum osk_policy *policy_out);
__attribute__((weak)) int osk_has_slot(const struct osk *osk, int32_t id);
__attribute__((weak)) int osk_action_to_syskey(enum osk_action act);
__attribute__((weak)) int cc_action_native(enum cc_action act, const char **program, const char **page);
__attribute__((weak)) int cc_toggle_control(struct cc_state *cc, enum cc_action act, int ctl_fd);
__attribute__((weak)) int osk_set_visibility(struct osk *osk, enum osk_vis_cmd cmd);
__attribute__((weak)) int osk_height(const struct osk *osk, int screen_w, int screen_h, int scale120);
__attribute__((weak)) void osk_set_size(struct osk *osk, int width, int height, int scale120);
__attribute__((weak)) int osk_touch(struct osk *osk, enum osk_touch_ev ev, int slot_id, int x, int y,
                                    long long now_ms, osk_emit_fn emit, void *arg);
__attribute__((weak)) int osk_nav(struct osk *osk, int key, osk_emit_fn emit, void *arg);
__attribute__((weak)) int osk_tick(struct osk *osk, long long now_ms, osk_emit_fn emit, void *arg);
__attribute__((weak)) int osk_next_deadline_ms(const struct osk *osk, long long now_ms);
__attribute__((weak)) void osk_draw(struct osk *osk, uint32_t *px, int w, int h, int stride, int y_offset);
__attribute__((weak)) int base_screenshot_save_rgb(const char *path, const uint32_t *pixels, size_t stride_px,
                                                    uint32_t w, uint32_t h, char *saved_path, size_t saved_size);
__attribute__((weak)) int base_screenshot_copy_rgb(const uint32_t *pixels, size_t stride_px,
                                                    uint32_t w, uint32_t h);

struct output_surface;
static int extended, selected_output = -1, painting_output = -1;
static int card = -1;                /* the DRM fd the shadow is shown on, or a view's memfd */
struct dumb_buffer {
    uint8_t *map;
    uint64_t map_size;
    uint32_t pitch, fb_id, handle;
};
enum flip_kind { FLIP_NONE, FLIP_DUMB, FLIP_PRIME };
struct pending_flip {
    enum flip_kind kind;
    uint32_t fb_id;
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
    struct dumb_buffer back;
    struct pending_flip pending;
    int shown;                       /* the CRTC shows a framebuffer of ours; 0: what another program left */
    int refused;                     /* no mode took our picture: off until the outputs are set up again */
    int shm_flip_broken;             /* 1 if driver refused PAGE_FLIP between dumb FBs */
    uint32_t dmabuf_fb_id;           /* zero-copy DRM PRIME scanout FB, currently on screen */
    uint32_t dmabuf_cache_fb[SCREEN_DMABUF_SLOTS]; /* cached DRM FBs indexed by worker VPP slot */
    uint32_t dmabuf_cache_gen;       /* generation matching dmabuf_cache_fb[] */
    int dmabuf_flip_broken;          /* 1 if driver refused PAGE_FLIP; fall back to SETCRTC */
    int soft_cursor;                 /* no cursor plane: drawn into the scanout */
    struct drm_clip_rect cursor_at;  /* where it was drawn there; empty if x1 == x2 */
    uint32_t lessee;                 /* process 1: the lease it is lent in; 0 if none */
    int idle_off;                    /* process 1 turned this connector off */
};
static struct output *outputs;
static uint32_t noutputs;
/* The view's screen this program has instead of a lease (screen_take_view):
 * its one output has no connector, CRTC or kernel buffer. Its front maps the
 * shared picture, its cursor is always drawn into that, and a picture is on
 * the screen once written (scanout, view_commit). */
static struct view {
    int on, writing;                 /* writing: its seq is odd */
    int event;
    struct view_screen_header *head;
    size_t size;
    uint32_t width, height, stride;  /* as checked, not as head has them now */
    char name[32];
    double scale;
} view = { .event = -1 };
static int lent;                     /* suppress scanout while a frontend owns DRM */
static uint32_t active_lessee;       /* a revocable lease, distinct from raw master handoff */
/* Programs: the desktop's screens as process 1 gives them ("screens"), by
 * connector name, in logical pixels; the one the pointer is on (hover_output,
 * an index of outputs; -1: none), framed when there are two or more. */
#define MAX_DESK 8
static struct desk { char name[32]; int x, y, w, h; } desk[MAX_DESK];
static int ndesk, hover_output = -1;
static char font_fallback[256];      /* when no Terminus of the size can be read */

struct bar_cache {
    int valid;
    struct panel_snapshot snap;
    struct panel_layout layout;
};

enum { DIRECT_OSK, DIRECT_CC, DIRECT_OVERLAY_COUNT };
struct cc_rect { int x, y, w, h; };

/* A connector keeps its canvas while its lease is released or it disconnects. */
struct output_surface {
    char name[32];
    uint32_t *pixels, width, height;
    uint32_t *presented;
    uint32_t presented_w, presented_h;
    int presented_valid;
    double scale;
    int redraw, drawn;               /* drawn: something was painted since it was made (touch) */
    int reserved_h;                  /* current keyboard layout reservation */
    struct cc_rect overlay_previous[DIRECT_OVERLAY_COUNT];
    struct drm_clip_rect dirty;
    struct psf_font psf;
    uint32_t glyph_w, glyph_h, glyph_mag;
    int cols, rows;
    uint32_t top, bar_h;
    struct bar_cache bar;
    struct output_surface *next;
};
static struct output_surface mirrored = { .glyph_mag = 1, .bar_h = PANEL_H };
static struct output_surface *surfaces, *drawing_surface = &mirrored;

static struct direct_overlay {
    uint32_t *under;
    size_t capacity;
} overlays[DIRECT_OVERLAY_COUNT];
static int direct_cc_output;

static int set_crtc_fb(int fd, struct output *o, uint32_t fb_id);
static void cursor_put(int fd);
static void soft_cursor_flush(struct output *o, int draw);
/* A scale as Wayland's fractional scale (120 = 1.0); 1.0 when unknown. */
static int scale120(double s)
{
    int v = (int)((s > 0 ? s : 1.0) * 120.0 + 0.5);
    return v > 0 ? v : 120;
}

/* Direct-mode overlay state (OSK and Control Center). */
static struct osk direct_osk;
static int direct_osk_ready;
static struct cc_state direct_cc;
static int direct_cc_ready, direct_cc_dirty, direct_cc_open, direct_cc_slot = -999;
static int direct_cc_is_home, direct_cc_is_locked, direct_cc_is_settings;
static struct cc_rect cc_rect;
static int direct_osk_strip(const struct output_surface *c);
static int direct_osk_reflow(void);
static struct cc_rect direct_cc_geometry(struct output_surface *c);
static int bar_show(int idx, const char *title, const char *ime);
static void direct_bar_refresh(int flush_now);
static void direct_cc_set(int open, int out_idx, int flush);
static void rect_union(struct drm_clip_rect *d, int x0, int y0, int x1, int y1, uint32_t w, uint32_t h);
static uint32_t hover_strips(const struct output *o, struct drm_clip_rect clips[4]);
static void hover_paint(struct output *o, const struct drm_clip_rect clips[4], struct drm_clip_rect limit);
static struct output_surface *direct_canvas(int idx)
{
    if (extended && noutputs && idx >= 0) {
        struct output_surface *s = outputs[(uint32_t)idx < noutputs ? idx : 0].surface;
        if (s) return s;
    }
    return drawing_surface;
}
static int direct_audio_held;
static int direct_poll_status_n = -1;
static long long direct_bar_tick; /* the clock's 5 s (base_wall_period) the bars were last read in */

int text_px(double scale)
{
    int want = (int)(TEXT_H * scale + 0.5), best = psf_terminus_px(0);
    for (int i = 1; i < PSF_TERMINUS_SIZES; i++) {
        if (abs(psf_terminus_px(i) - want) <= abs(best - want)) best = psf_terminus_px(i);
    }
    return best;
}

/* Terminus text_px(s) high (above 32, one of half the size drawn twice as
 * large); else the fallback font (the initramfs has only that). */
static const char *scaled_font(struct output_surface *surface, double s)
{
    int best = text_px(s);
    uint32_t mag = best > 32 ? 2 : 1;
    char bold[160], norm[160];
    snprintf(bold, sizeof bold, BASE_FONT_DIR "/ter-u%02db.psf", best / (int)mag);
    snprintf(norm, sizeof norm, BASE_FONT_DIR "/ter-u%02dn.psf", best / (int)mag);
    const char *tries[3] = { bold, norm, font_fallback }, *why = NULL;
    struct psf_font next;
    for (int i = 0; i < 3; i++) {
        why = psf_load(tries[i], &next);
        if (!why) {
            uint32_t m = i < 2 ? mag : 1;
            free(surface->psf.data);
            surface->psf = next;
            surface->glyph_mag = m;
            surface->glyph_w = next.w * m;
            surface->glyph_h = next.h * m;
            return NULL;
        }
    }
    return why;
}

static int usable_height(const struct output_surface *c)
{
    return (int)c->height - c->reserved_h;
}

static void layout_rows(struct output_surface *c)
{
    int h = usable_height(c) - (int)c->top;
    c->rows = h > 0 && c->glyph_h ? h / (int)c->glyph_h : 0;
    if (c->reserved_h && c->rows < 1) c->rows = 1;
}

static void layout(struct output_surface *surface)
{
    surface->bar_h = surface->glyph_h * 3 / 2; /* one and a half text rows of the current font */
    surface->top = surface->bar_h > surface->glyph_h ? surface->bar_h - surface->glyph_h : 0;
    surface->cols = surface->glyph_w ? (int)(surface->width / surface->glyph_w) : 0;
    layout_rows(surface);
    surface->bar.valid = 0;
}

static void copy_rows(void *dst, size_t dst_pitch, const void *src, size_t src_pitch,
                      size_t row_bytes, uint32_t rows)
{
    if (!row_bytes || !rows) return;
    if (dst_pitch == row_bytes && src_pitch == row_bytes) {
        memcpy(dst, src, row_bytes * rows);
        return;
    }
    for (uint32_t i = 0; i < rows; i++)
        memcpy((uint8_t *)dst + (size_t)i * dst_pitch, (const uint8_t *)src + (size_t)i * src_pitch, row_bytes);
}

static void drop_presented(struct output_surface *c)
{
    free(c->presented); c->presented = NULL; c->presented_w = c->presented_h = 0; c->presented_valid = 0;
}

/* Where b's pixels are written. The reader of a view's drops what it copies
 * from here until view_commit. */
static uint8_t *scanout(const struct dumb_buffer *b)
{
    if (view.on && !view.writing) {
        view_screen_begin(view.head);
        view.writing = 1;
    }
    return b->map;
}

/* What was written is whole: one event for all of it, none for nothing. Every
 * function that writes a scanout for its caller ends with this. */
static void view_commit(void)
{
    if (!view.writing) return;
    view.writing = 0;
    view_screen_end(view.head);
    const uint64_t one = 1;
    /* EAGAIN is a full counter: its reader has an event waiting already. */
    while (write(view.event, &one, sizeof one) < 0 && errno == EINTR) {
    }
}

static void dirty_fb(uint32_t fb_id, const struct drm_clip_rect *clips, uint32_t nclips)
{
    if (view.on) return;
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

enum surface_content { SURFACE_KEEP, SURFACE_CLEAR, SURFACE_PRESERVE, SURFACE_FIT };

static struct drm_clip_rect copy_picture(uint8_t *dst, uint32_t pitch, uint32_t dw, uint32_t dh,
                                        const uint32_t *src, uint32_t sw, uint32_t sh,
                                        struct drm_clip_rect dirty, int transform);

/* Match the pixel dimensions and text scale together. keep_font allows an
 * existing font to stay if a new scale cannot be loaded. */
static const char *surface_configure(struct output_surface *c, uint32_t w, uint32_t h, double scale,
                                     enum surface_content content, int keep_font, uint32_t *hidden)
{
    struct output_surface font = {0};
    int rescale = content != SURFACE_FIT && (!c->psf.data || scale < c->scale - 0.001 || scale > c->scale + 0.001);
    const char *why = rescale ? scaled_font(&font, scale) : NULL;
    if (why && (!keep_font || !c->psf.data)) return why;
    uint32_t bar = hidden ? (why || !rescale ? c->glyph_h : font.glyph_h) * 3 / 2 : 0;
    h += bar;
    if (!c->pixels || c->width != w || c->height != h || content == SURFACE_CLEAR || content == SURFACE_PRESERVE) {
        uint32_t *pixels = (uint64_t)w * h > SIZE_MAX / sizeof *pixels ? NULL : calloc((size_t)w * h, sizeof *pixels);
        if (!pixels) { free(font.psf.data); return "no memory for the output canvas"; }
        if (c->pixels && content == SURFACE_PRESERVE) {
            uint32_t cw = c->width < w ? c->width : w, ch = c->height < h ? c->height : h;
            copy_rows(pixels, w * sizeof *pixels, c->pixels, c->width * sizeof *pixels, cw * sizeof *pixels, ch);
        } else if (c->pixels && content == SURFACE_FIT) {
            copy_picture((uint8_t *)pixels, w * 4u, w, h, c->pixels, c->width, c->height,
                         (struct drm_clip_rect){ 0, 0, (unsigned short)c->width, (unsigned short)c->height }, 0);
        }
        free(c->pixels);
        c->pixels = pixels; c->width = w; c->height = h; c->drawn = c->reserved_h = 0;
        memset(c->overlay_previous, 0, sizeof c->overlay_previous);
        drop_presented(c);
    }
    if (rescale && !why) {
        free(c->psf.data);
        c->psf = font.psf;
        c->glyph_w = font.glyph_w;
        c->glyph_h = font.glyph_h;
        c->glyph_mag = font.glyph_mag;
        c->scale = scale;
    }
    if (hidden) *hidden = bar;
    layout(c);
    return NULL;
}

static const char *surface_for_output(struct output *o)
{
    struct monitor_conf sc;
    double s = view.on ? view.scale : (monitor_conf(o->name, &sc) && sc.scale > 0 ? sc.scale : 1.0);
    uint32_t cw, ch;
    output_canvas_size(o, &cw, &ch);
    struct output_surface *surface = surfaces;
    while (surface && strcmp(surface->name, o->name)) surface = surface->next;
    if (surface && surface->width == cw && surface->height == ch &&
        s > surface->scale - 0.001 && s < surface->scale + 0.001) {
        o->surface = surface;
        return NULL;
    }
    int fresh = surface == NULL;
    if (fresh && !(surface = calloc(1, sizeof *surface))) return "no memory for the output canvas";
    const char *why = surface_configure(surface, cw, ch, s, SURFACE_PRESERVE, 0, NULL);
    if (why) { if (fresh) free(surface); return why; }
    if (fresh) {
        base_copy_z(surface->name, sizeof surface->name, o->name);
        surface->next = surfaces;
        surfaces = surface;
    }
    surface->redraw = 1;
    surface->dirty = (struct drm_clip_rect){ 0, 0, (unsigned short)cw, (unsigned short)ch };
    o->surface = surface;
    return NULL;
}

/* The desktop rectangles of outputs[0..noutputs) (logical_width and
 * logical_height set), placed as monitors.conf has them, as the shared
 * display does (monitor_layout). Positions there are within 65536
 * (monitor_conf_parse), so no rectangle leaves the range of an int. */
static void place_outputs(struct monitor_rect *rects)
{
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        struct monitor_conf conf;
        int configured = monitor_conf(o->name, &conf), place = i == 0 ? MONITOR_ORIGIN : MONITOR_RIGHT;
        if (configured && (place = monitor_place_from_name(conf.place)) < 0) place = MONITOR_RIGHT;
        if (o->logical_width < 1) o->logical_width = 1;
        if (o->logical_height < 1) o->logical_height = 1;
        rects[i] = (struct monitor_rect){ .name = o->name, .width = o->logical_width, .height = o->logical_height,
            .place = place, .has_position = configured && conf.has_position,
            .x = configured ? conf.x : 0, .y = configured ? conf.y : 0 };
    }
    monitor_layout(rects, noutputs);
}

static const char *extended_layout(int prepare_fd)
{
    struct monitor_rect rects[32];
    if (noutputs > 32) return "too many output rectangles";
    const char *why = NULL;
    uint32_t used = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        const char *error = surface_for_output(o);
        if (error) {
            if (prepare_fd < 0) return error;
            why = error;
            say("screen: %s unavailable: %s", o->name, error);
            (void)set_crtc_fb(prepare_fd, o, 0);
            free(o->modes);
            continue;
        }
        monitor_logical_size(o->mode.hdisplay, o->mode.vdisplay, o->surface->scale, o->transform,
                             &o->logical_width, &o->logical_height);
        outputs[used++] = *o;
    }
    noutputs = used;
    if (why && !used) return why;
    place_outputs(rects);
    for (uint32_t i = 0; i < noutputs; i++) {
        /* A program with some of the screens: where they are on the desktop. */
        int di = base_text_index(desk, sizeof *desk, ndesk, outputs[i].name);
        const struct desk *d = di >= 0 ? &desk[di] : NULL;
        if (d) { rects[i].x = d->x; rects[i].y = d->y; }
        if (outputs[i].x != rects[i].x || outputs[i].y != rects[i].y) outputs[i].surface->redraw = 1;
        outputs[i].x = rects[i].x; outputs[i].y = rects[i].y;
    }
    return NULL;
}

static void select_available_surface(void)
{
    selected_output = noutputs ? 0 : -1;
    for (uint32_t i = 0; i < noutputs; i++)
        if (outputs[i].surface == drawing_surface) selected_output = (int)i;
    if (selected_output >= 0) drawing_surface = outputs[selected_output].surface;
}

/* Give up framebuffer id. One on the screen stays there until the next is set:
 * DRM_IOCTL_MODE_RMFB, and the end of a file that still has it, turn its CRTC
 * off instead, and the next picture then needs a full mode set. */
static void drop_fb(int fd, uint32_t id)
{
    static int refused;
    struct drm_mode_closefb c = { .fb_id = id };
    if (!refused) {
        if (ioctl(fd, DRM_IOCTL_MODE_CLOSEFB, &c) == 0 || errno == ENOENT) return;
        refused = 1;
        say("screen: the kernel cannot leave a picture on the screen (CLOSEFB: %m): it goes dark between two programs");
    }
    (void)ioctl(fd, DRM_IOCTL_MODE_RMFB, &id);
}

/* An imported FB can be retired only after it leaves scanout and the cache. */
static void retire_dmabuf_fb(const struct output *o, uint32_t id)
{
    if (!id || id == o->dmabuf_fb_id || (o->pending.kind == FLIP_PRIME && id == o->pending.fb_id)) return;
    for (int i = 0; i < SCREEN_DMABUF_SLOTS; i++) if (o->dmabuf_cache_fb[i] == id) return;
    drop_fb(card, id);
}

static int has_any_dmabuf_fb(const struct output *o)
{
    if (o->dmabuf_fb_id != 0 || o->pending.kind == FLIP_PRIME) return 1;
    for (int i = 0; i < SCREEN_DMABUF_SLOTS; i++)
        if (o->dmabuf_cache_fb[i] != 0) return 1;
    return 0;
}

/* o's CRTC shows framebuffer fb_id, in o's mode; 0: it goes off. */
static int set_crtc_fb(int fd, struct output *o, uint32_t fb_id)
{
    if (view.on) { o->shown = fb_id != 0; return 0; }
    struct drm_mode_crtc set = { .crtc_id = o->crtc_id };
    if (fb_id) set = (struct drm_mode_crtc){ .crtc_id = o->crtc_id, .fb_id = fb_id,
                                             .set_connectors_ptr = (uintptr_t)&o->conn_id,
                                             .count_connectors = 1, .mode = o->mode, .mode_valid = 1 };
    if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set) < 0) return -1;
    o->shown = fb_id != 0;
    return 0;
}

/* Release any active, in-flight, or cached dma-buf framebuffers on output o.
 * restore_crtc != 0 shows the dumb framebuffer first. */
static void clear_dmabuf_fbs(int fd, struct output *o, int restore_crtc)
{
    int had_scanout = o->dmabuf_fb_id != 0 || o->pending.kind == FLIP_PRIME;
    if (restore_crtc && had_scanout && o->fb_id && fd >= 0) (void)set_crtc_fb(fd, o, o->front.fb_id);
    uint32_t ids[SCREEN_DMABUF_SLOTS + 2] = {
        o->pending.kind == FLIP_PRIME ? o->pending.fb_id : 0, o->dmabuf_fb_id
    };
    memcpy(ids + 2, o->dmabuf_cache_fb, sizeof o->dmabuf_cache_fb);
    memset(o->dmabuf_cache_fb, 0, sizeof o->dmabuf_cache_fb);
    for (int i = 0; fd >= 0 && i < SCREEN_DMABUF_SLOTS + 2; i++) {
        if (!ids[i]) continue;
        int k = 0;
        while (k < i && ids[k] != ids[i]) k++;
        if (k == i) drop_fb(fd, ids[i]);
    }
    if (o->pending.kind == FLIP_PRIME) o->pending = (struct pending_flip){0};
    o->dmabuf_fb_id = o->dmabuf_cache_gen = 0;
}

/* A lost vblank can be settled synchronously on the target or abandoned
 * onto the old front. Only swap metadata when the back actually scans out. */
enum flip_finish { FLIP_EVENT, FLIP_SETTLE, FLIP_SET_BACK, FLIP_RESTORE_FRONT };
static int finish_dumb_flip(struct output *o, enum flip_finish how)
{
    uint32_t fb_id = how == FLIP_SETTLE ? o->pending.fb_id :
                     how == FLIP_SET_BACK ? o->back.fb_id :
                     how == FLIP_RESTORE_FRONT ? o->front.fb_id : 0;
    if (how == FLIP_EVENT || o->pending.kind == FLIP_DUMB) o->pending = (struct pending_flip){0};
    if (how != FLIP_EVENT && (card < 0 || !fb_id || set_crtc_fb(card, o, fb_id) < 0)) return -1;
    if (how != FLIP_RESTORE_FRONT) {
        struct dumb_buffer tmp = o->front; o->front = o->back; o->back = tmp;
    }
    return 0;
}

static void dumb_destroy(int fd, struct dumb_buffer *b)
{
    if (b->handle) { /* none: a view's picture, or no buffer */
        if (b->map) munmap(b->map, (size_t)b->map_size);
        if (fd >= 0) {
            if (b->fb_id) drop_fb(fd, b->fb_id);
            struct drm_mode_destroy_dumb d = { .handle = b->handle };
            ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
        }
    }
    *b = (struct dumb_buffer){ 0 };
}

/* Map b (its handle and size set) for writing. */
static const char *dumb_map(int fd, struct dumb_buffer *b)
{
    struct drm_mode_map_dumb m = { .handle = b->handle };
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m) < 0) return "DRM_IOCTL_MODE_MAP_DUMB failed";
    void *p = mmap(NULL, (size_t)b->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
    if (p == MAP_FAILED) return "cannot map the dumb buffer";
    b->map = p;
    return NULL;
}

/* Each successful step owns its resources immediately, including on failure. */
static const char *dumb_create(int fd, uint32_t w, uint32_t h, struct dumb_buffer *b, int scanout)
{
    struct drm_mode_create_dumb dumb = { .width = w, .height = h, .bpp = 32 };
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0)
        return "DRM_IOCTL_MODE_CREATE_DUMB failed";
    *b = (struct dumb_buffer){ .handle = dumb.handle, .pitch = dumb.pitch, .map_size = dumb.size };
    const char *why = "invalid dumb buffer size";
    if (dumb.pitch < w * 4u || dumb.pitch % 4 != 0 ||
        dumb.size < (uint64_t)dumb.pitch * h || dumb.size > SIZE_MAX ||
        (!scanout && dumb.pitch != w * 4u)) {
        errno = EINVAL;
        goto fail;
    }
    if (scanout) {
        struct drm_mode_fb_cmd f = { .width = w, .height = h, .pitch = dumb.pitch,
                                    .bpp = 32, .depth = 24, .handle = dumb.handle };
        why = "DRM_IOCTL_MODE_ADDFB failed";
        if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &f) < 0) goto fail;
        b->fb_id = f.fb_id;
    }
    if (!(why = dumb_map(fd, b))) return NULL;
fail: {
        int err = errno;
        dumb_destroy(fd, b);
        errno = err;
        return why;
    }
}

static void destroy_output(int fd, struct output *o)
{
    clear_dmabuf_fbs(fd, o, 0);
    o->pending = (struct pending_flip){0};
    dumb_destroy(fd, &o->back);
    o->shm_flip_broken = 0;
    dumb_destroy(fd, &o->front);
    o->shown = 0;
}

/* The cursor BO state (defined in cursor section below, reset by clear_outputs). */
static uint32_t cursor_bo_side[4];
static struct dumb_buffer cursor_bo[4]; /* per-transform cursor BOs (0..3) when outputs differ */
static int cursor_put_on; /* on the outputs of card: to take off again */
static int cursor_output = -1; /* extended mode: output currently holding the cursor */

static void clear_outputs(int fd)
{
    for (int t = 0; t < 4; t++) { dumb_destroy(fd, &cursor_bo[t]); cursor_bo_side[t] = 0; }
    cursor_put_on = 0; cursor_output = -1;
    for (uint32_t i = 0; i < noutputs; i++) {
        outputs[i].cursor_at = (struct drm_clip_rect){ 0 };
        destroy_output(fd, &outputs[i]);
        free(outputs[i].modes);
    }
    free(outputs);
    outputs = NULL;
    noutputs = 0;
}


/* Greedily use a free CRTC, then move earlier choices along augmenting paths.
 * This covers the maximum number of connectors without sharing a CRTC. */
static int match_output(struct output *list, uint32_t index, const uint32_t *crtcs,
                        uint32_t count, uint32_t owners[32], uint32_t *seen)
{
    struct output *o = &list[index];
    uint32_t first = 0;
    for (uint32_t k = 0; k < count; k++)
        if (crtcs[k] == o->preferred_crtc) { first = k; break; }
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t j = 0; j < count; j++) {
            uint32_t k = (first + j) % count, bit = 1u << k;
            if (!(o->possible_crtcs & bit) || (*seen & bit) || (pass == 0 && owners[k] != UINT32_MAX)) continue;
            *seen |= bit;
            if (owners[k] == UINT32_MAX || match_output(list, owners[k], crtcs, count, owners, seen)) {
                owners[k] = index; o->crtc_id = crtcs[k];
                return 1;
            }
        }
    }
    return 0;
}

static const char *find_outputs(int fd, enum drm_connector_probe probe)
{
    struct drm_mode_card_res res;
    uint32_t *connectors, *crtcs;
    const char *why = drm_read_resources(fd, &res, &connectors, &crtcs, 0);
    if (why != NULL) return why;
    struct output *list = calloc(res.count_connectors ? res.count_connectors : 1, sizeof *list);
    uint32_t count = 0;
    if (!list) { why = "no memory for DRM outputs"; goto done; }
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        uint32_t id = connectors[i];
        struct output *o = &list[count];
        struct drm_mode_get_connector c;
        struct drm_mode_modeinfo *modes;
        uint32_t *encs;
        double t0 = base_monotonic();
        int found = drm_read_connector(fd, id, probe, NULL, &c, &modes, &encs), error = errno;
        double elapsed = base_monotonic() - t0;
        if (elapsed >= 0.1) say("screen: connector %u: query %.0f ms (result %d)", id, elapsed * 1000, found);
        if (found < 0 && error == ENOMEM) { why = "no memory for connector modes"; goto done; }
        if (found <= 0) continue;
        *o = (struct output){ .conn_id = id };
        snprintf(o->name, sizeof o->name, "%s-%u", drm_connector_type_name(c.connector_type), c.connector_type_id);
        o->internal = monitor_internal(o->name);
        struct monitor_conf conf;
        int configured = monitor_conf(o->name, &conf), panel = drm_panel_transform(fd, id);
        o->panel = panel > 0 ? panel & 3 : 0;
        int rt = configured && conf.transform >= 0 ? conf.transform : monitor_runtime_transform(o->name);
        o->transform = rt >= 0 ? (rt & 3) : o->panel;
        for (uint32_t e = 0; e <= c.count_encoders; e++) {
            uint32_t eid = e == c.count_encoders ? c.encoder_id : encs[e];
            struct drm_mode_get_encoder enc = { .encoder_id = eid };
            if (!eid || ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) != 0) continue;
            o->possible_crtcs |= enc.possible_crtcs;
            if (eid != c.encoder_id) continue;
            o->preferred_crtc = enc.crtc_id;
            struct drm_mode_crtc current = { .crtc_id = enc.crtc_id };
            if (enc.crtc_id && ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &current) == 0 && current.mode_valid)
                o->current_mode = current.mode;
        }
        int chosen = monitor_mode_choose(modes, c.count_modes, &o->current_mode,
                                         configured ? conf.width : 0, configured ? conf.height : 0,
                                         configured ? conf.refresh_mhz : 0);
        if (chosen < 0) {
            if (configured) say("screen: %s: saved mode %dx%d@%d mHz is not advertised; keeping an available mode",
                                o->name, conf.width, conf.height, conf.refresh_mhz);
            chosen = monitor_mode_choose(modes, c.count_modes, &o->current_mode, 0, 0, 0);
        }
        /* The timing the CRTC runs, to the letter, where it is the one chosen: setting it is no mode set. */
        if (chosen >= 0) o->mode = monitor_mode_same(&modes[chosen], &o->current_mode) ? o->current_mode : modes[chosen];
        free(encs);
        if (!o->mode.hdisplay || !o->possible_crtcs) { free(modes); continue; }
        o->modes = modes; o->nmodes = c.count_modes;
        count++;
    }
    uint32_t owners[32];
    for (uint32_t k = 0; k < 32; k++) owners[k] = UINT32_MAX;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t seen = 0;
        match_output(list, i, crtcs, res.count_crtcs < 32 ? res.count_crtcs : 32, owners, &seen);
    }
    uint32_t used = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (list[i].crtc_id != 0) list[used++] = list[i];
        else { say("screen: connector %u has no available CRTC", list[i].conn_id); free(list[i].modes); list[i].modes = NULL; }
    }
    if (used == 0) { why = "no connected output with a compatible CRTC"; goto done; }
    for (uint32_t i = 0; i < used; i++) {
        if (list[i].internal) {
            struct output first = list[i];
            memmove(list + 1, list, (size_t)i * sizeof *list);
            list[0] = first;
            break;
        }
    }
    outputs = list; noutputs = used; list = NULL;
done:
    if (list) for (uint32_t i = 0; i < count; i++) free(list[i].modes);
    free(list); free(connectors); free(crtcs);
    return why;
}

static void mark_all(void)
{
    for (int i = -1; i < (extended ? (int)noutputs : 0); i++) {
        struct output_surface *c = i < 0 ? drawing_surface : outputs[i].surface;
        if (!c || (i >= 0 && c == drawing_surface)) continue;
        c->dirty = (struct drm_clip_rect){ 0, 0, (unsigned short)c->width, (unsigned short)c->height };
        c->presented_valid = c->bar.valid = 0;
    }
}

/* Tighten logical damage against the last-flushed snapshot so full-screen
 * redraws only upload rows and columns whose pixels actually changed. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static int present_diff(const uint32_t *src, uint32_t w, uint32_t h, struct drm_clip_rect clip,
                        const struct output_surface *surface, struct drm_clip_rect *out)
{
    uint32_t x0 = clip.x1 < w ? clip.x1 : w, y0 = clip.y1 < h ? clip.y1 : h;
    uint32_t x1 = clip.x2 <= w ? clip.x2 : w, y1 = clip.y2 <= h ? clip.y2 : h;
    if (x0 >= x1 || y0 >= y1) return 0;
    const uint32_t *snap = surface->presented;
    if (!surface->presented_valid || !snap || surface->presented_w != w || surface->presented_h != h) {
        *out = (struct drm_clip_rect){ (unsigned short)x0, (unsigned short)y0, (unsigned short)x1, (unsigned short)y1 };
        return 1;
    }
    size_t row_bytes_n = (size_t)(x1 - x0) * sizeof *src;
    uint32_t dy0 = y0, dy1 = y1;
    while (dy0 < y1 && memcmp(src + (size_t)dy0 * w + x0, snap + (size_t)dy0 * w + x0, row_bytes_n) == 0) dy0++;
    if (dy0 >= y1) return 0;
    while (dy1 > dy0 + 1 && memcmp(src + (size_t)(dy1 - 1) * w + x0, snap + (size_t)(dy1 - 1) * w + x0, row_bytes_n) == 0) dy1--;
    uint32_t dx0 = x1, dx1 = x0;
    for (uint32_t y = dy0; y < dy1; y++) {
        const uint32_t *a = src + (size_t)y * w, *b = snap + (size_t)y * w;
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
        } else if (dx1 <= dx0 && dx0 < x1) dx1 = dx0 + 1;
        if (dx0 == x0 && dx1 == x1) break;
    }
    *out = (struct drm_clip_rect){ (unsigned short)dx0, (unsigned short)dy0, (unsigned short)dx1, (unsigned short)dy1 };
    return 1;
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

/* Sample a single pixel from src (sw x sh) fitted into picture-orientation
 * output (pw x ph) at native buffer coordinates (nx, ny) under transform 0..3. */
static inline uint32_t sample_native_pixel(const uint32_t *src, uint32_t sw, uint32_t sh,
                                           uint32_t dw, uint32_t dh, struct drm_clip_rect fit,
                                           int transform, uint32_t nx, uint32_t ny)
{
    int px = (int)nx, py = (int)ny;
    if (transform & 3) monitor_transform_pixel(transform & 3, 0, (int)dw, (int)dh, &px, &py);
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
            copy_rows(dst + (size_t)nclip.y1 * pitch + nclip.x1 * sizeof *src, pitch,
                      src + (size_t)nclip.y1 * sw + nclip.x1, sw * sizeof *src, size, nclip.y2 - nclip.y1);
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
    if (one_to_one && (transform & 1) &&
        dh == sw && dw == sh && nclip.x2 <= dw && nclip.y2 <= dh) {
        enum { TILE = 32 };
        uint32_t tile[TILE][TILE];
        for (uint32_t ty0 = nclip.y1; ty0 < nclip.y2; ty0 += TILE) {
            uint32_t th = nclip.y2 - ty0 < TILE ? nclip.y2 - ty0 : TILE;
            for (uint32_t tx0 = nclip.x1; tx0 < nclip.x2; tx0 += TILE) {
                uint32_t tw = nclip.x2 - tx0 < TILE ? nclip.x2 - tx0 : TILE;
                /* Source coordinates of the tile's first native pixel. */
                int sx = (int)tx0, sy = (int)ty0, step = transform == 1 ? 1 : -1;
                monitor_transform_pixel(transform, 0, (int)dw, (int)dh, &sx, &sy);
                for (uint32_t j = 0; j < tw; j++) {
                    const uint32_t *srow = src + (size_t)(sy + (int)j * step) * sw;
                    for (uint32_t i = 0; i < th; i++) tile[i][j] = srow[sx - (int)i * step];
                }
                copy_rows(dst + (size_t)ty0 * pitch + tx0 * sizeof *src, pitch,
                          tile, sizeof tile[0], tw * sizeof *src, th);
            }
        }
        return;
    }
    uint32_t stack_row[4096];
    uint32_t *row = span <= 4096 ? stack_row : malloc((size_t)span * sizeof *row);
    for (uint32_t ny = nclip.y1; ny < nclip.y2; ny++) {
        uint32_t *line = (uint32_t *)(dst + (uint64_t)ny * pitch + nclip.x1 * sizeof *src);
        uint32_t *out = row ? row : line;
        if (one_to_one && transform == 2 && dw == sw && dh == sh && nclip.x2 <= sw && nclip.y2 <= sh) {
            const uint32_t *srow = src + (uint64_t)(sh - 1u - ny) * sw;
            for (uint32_t i = 0; i < span; i++) out[i] = srow[sw - 1u - (nclip.x1 + i)];
        } else {
            for (uint32_t i = 0; i < span; i++)
                out[i] = sample_native_pixel(src, sw, sh, dw, dh, fit, transform, nclip.x1 + i, ny);
        }
        if (row) memcpy(line, row, (size_t)span * sizeof *row);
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
        }
    }
    if (clip.x1 >= clip.x2 || clip.y1 >= clip.y2) return (struct drm_clip_rect){0};
    /* Convert picture-oriented damage to native buffer coordinates. */
    int x0 = clip.x1, y0 = clip.y1, x1 = clip.x2 - 1, y1 = clip.y2 - 1;
    monitor_transform_pixel(transform, 1, (int)pw, (int)ph, &x0, &y0);
    monitor_transform_pixel(transform, 1, (int)pw, (int)ph, &x1, &y1);
    struct drm_clip_rect nclip = { x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1,
                                  1 + (x0 > x1 ? x0 : x1), 1 + (y0 > y1 ? y0 : y1) };
    copy_fit_clip_turned(dst, pitch, dw, dh, src, sw, sh, fit, nclip, transform);
    return nclip;
}

static uint64_t mode_cost(const struct drm_mode_modeinfo *m)
{
    if (m->clock) return (uint64_t)m->clock * 1000000;
    return (uint64_t)m->hdisplay * m->vdisplay * (unsigned)monitor_mode_millihz(m);
}

/* The current picture on output o: its buffer made if it has none, the whole
 * canvas copied, the CRTC set to it. Only advertised timings are tried again:
 * first the previous active mode, then modes with strictly lower pixel-clock
 * demand; the desired configuration stays saved. An output that takes none is
 * turned off: what another program left there goes in any case. */
static const char *show_output(int fd, struct output *o)
{
    struct drm_mode_modeinfo requested = o->mode;
    uint64_t below = mode_cost(&requested);
    const char *error = NULL;
    for (uint32_t attempt = 0; attempt <= o->nmodes + 1; attempt++) {
        error = extended ? surface_for_output(o) : NULL;
        if (!error && !o->map) error = dumb_create(fd, o->mode.hdisplay, o->mode.vdisplay, &o->front, 1);
        if (error) break;
        struct output_surface *sc = extended ? o->surface : drawing_surface;
        copy_picture(scanout(&o->front), o->pitch, o->mode.hdisplay, o->mode.vdisplay, sc->pixels, sc->width, sc->height,
                     (struct drm_clip_rect){ 0, 0, sc->width, sc->height }, o->transform);
        if (set_crtc_fb(fd, o, o->front.fb_id) == 0) {
            if (!monitor_mode_same(&o->mode, &requested))
                say("screen: %s: requested %ux%u@%d mHz unavailable; using %ux%u@%d mHz (saved setting kept)",
                    o->name, requested.hdisplay, requested.vdisplay, monitor_mode_millihz(&requested),
                    o->mode.hdisplay, o->mode.vdisplay, monitor_mode_millihz(&o->mode));
            return NULL;
        }
        int next = -1, lost = errno == EACCES;
        error = lost ? "another program has the screen" : "DRM_IOCTL_MODE_SETCRTC failed";
        destroy_output(fd, o);
        if (lost) { o->refused = 1; return error; }
        if (attempt == 0 && o->current_mode.hdisplay && !monitor_mode_same(&o->current_mode, &o->mode))
            next = monitor_mode_choose(o->modes, o->nmodes, NULL, o->current_mode.hdisplay,
                                       o->current_mode.vdisplay, monitor_mode_millihz(&o->current_mode));
        if (next < 0) {
            uint64_t cost = 0;
            for (uint32_t m_i = 0; m_i < o->nmodes; m_i++) {
                const struct drm_mode_modeinfo *m = &o->modes[m_i];
                uint64_t demand = mode_cost(m);
                if (!m->hdisplay || !m->vdisplay || monitor_mode_same(m, &o->mode) || demand >= below) continue;
                if (next < 0 || demand > cost) { next = (int)m_i; cost = demand; }
            }
        }
        if (next < 0) break;
        o->mode = o->modes[next];
        uint64_t demand = mode_cost(&o->mode);
        if (demand < below) below = demand;
    }
    destroy_output(fd, o);
    o->refused = 1;
    int lit = set_crtc_fb(fd, o, 0) < 0;
    say("screen: connector %u unavailable: %s%s", o->conn_id, error, lit ? "; it cannot be turned off either" : "");
    return error;
}

/* The current picture on the outputs of this fd (native per-output canvases
 * in extended mode, one fitted canvas otherwise). A canvas nothing was painted
 * on yet waits for its first flush on a screen that is on in the same mode:
 * what is there stays until then. */
static const char *show(int fd)
{
    struct output_surface *c = drawing_surface;
    const char *why = "no usable output buffers";
    uint32_t orig_noutputs = noutputs, used = 0;
    int resized_fallback = 0, any_mode_changed = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        int old_w = o->mode.hdisplay, old_h = o->mode.vdisplay;
        int waits = !(extended ? o->surface : c)->drawn && o->crtc_id == o->preferred_crtc &&
                    monitor_mode_same(&o->mode, &o->current_mode) &&
                    (o->map || !dumb_create(fd, o->mode.hdisplay, o->mode.vdisplay, &o->front, 1));
        const char *error = waits ? NULL : show_output(fd, o);
        if (error != NULL) {
            why = error;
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
        if ((c->width != w || c->height != h) && surface_configure(c, w, h, c->scale, SURFACE_FIT, 0, NULL))
            say("screen: fallback canvas allocation failed; fitting the previous canvas");
    }
    if (extended) {
        if (any_mode_changed || used != orig_noutputs) {
            const char *layout_error = extended_layout(-1);
            if (layout_error) say("screen: fallback layout: %s", layout_error);
        }
        select_available_surface();
    }
    direct_osk_reflow(); /* take/hotplug already gets a redraw from its caller */
    mark_all();
    screen_flush();
    cursor_put_on = 1; /* another program's may still be there */
    cursor_put(fd);
    return NULL;
}

/* Refresh the outputs and match the drawing size to the first selected one.
 * A take is followed by K_SHOWN, so programs lay out and draw it again. */
static const char *prepare_outputs(int fd, enum drm_connector_probe probe)
{
    struct output_surface *c = drawing_surface;
    monitor_profiles_select_sysfs();
    const char *why;
    if (view.on) {
        /* Its only mode keeps the old picture until the new program draws. */
        struct output *o = calloc(1, sizeof *o);
        if (!o) return "no memory for the view's output";
        base_copy_z(o->name, sizeof o->name, view.name);
        o->mode.hdisplay = (uint16_t)view.width;
        o->mode.vdisplay = (uint16_t)view.height;
        o->current_mode = o->mode;
        o->front = (struct dumb_buffer){ .map = (uint8_t *)view.head + VIEW_SCREEN_PIXELS,
                                         .pitch = view.stride, .fb_id = 1 }; /* virtual fb */
        o->soft_cursor = 1;
        outputs = o;
        noutputs = 1;
    } else if ((why = find_outputs(fd, probe))) return why;
    if (extended) {
        /* Outputs with no usable canvas are dropped during initial setup. */
        why = extended_layout(fd);
        if (why != NULL) clear_outputs(fd);
        return why;
    }
    uint32_t w, h;
    output_canvas_size(&outputs[0], &w, &h);
    if (c->pixels == NULL || c->width != w || c->height != h) {
        struct monitor_conf sc;
        double s = view.on ? view.scale : (monitor_conf(outputs[0].name, &sc) && sc.scale > 0 ? sc.scale : 1.0);
        why = surface_configure(c, w, h, s, SURFACE_CLEAR, 0, NULL);
        if (why) { clear_outputs(fd); return why; }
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
static inline int tty_mode(void)
{
#ifdef CONFIG_TTY
    return tty_backend_active();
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

void screen_set_locked(int on)
{
    direct_cc_is_locked = !!on;
    if (panel_set_locked) panel_set_locked(direct_cc_is_locked);
    if (direct_cc_is_locked && direct_cc_open) direct_cc_set(0, 0, 0);
}

int screen_is_locked(void)
{
    return direct_cc_is_locked;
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
    struct output_surface *c = drawing_surface;
    if (w < 1 || h < 1 || w > 16384 || h > 16384) return -1;
    if (s < 0.5 || s > 8) s = 1.0;
    if (surface_configure(c, (uint32_t)w, (uint32_t)h, s, SURFACE_CLEAR, 1,
                          with_bar ? &window_hidden : NULL)) return -1;
    if (!with_bar) window_hidden = 0;
    mark_all();
    return 0;
}
#endif

#ifdef CONFIG_TTY
static int tty_cell_resize(int c, int r)
{
    struct output_surface *s = drawing_surface;
    if (c < 1 || r < 1) return -1;
    free(s->pixels);
    s->pixels = NULL; s->width = (uint32_t)c; s->height = (uint32_t)r; s->drawn = s->reserved_h = 0;
    memset(s->overlay_previous, 0, sizeof s->overlay_previous);
    drop_presented(s);
    window_hidden = s->glyph_w = s->glyph_h = s->top = s->bar_h = 0;
    s->scale = 1.0;
    s->cols = c;
    s->rows = r;
    s->bar.valid = 0;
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

int screen_window_shown(void)
{
    int shown = window_new_size;
    window_new_size = 0;
    return shown;
}
#endif

#ifndef SCREEN_SYSFS_DRM
#define SCREEN_SYSFS_DRM "/sys/class/drm"
#endif
#ifndef SCREEN_DEV_DRI
#define SCREEN_DEV_DRI "/dev/dri"
#endif

/* Pure-sysfs DRM card enumeration and selection helpers. None of these ever
 * open /dev/dri/card* so a discrete GPU kept suspended for compute workloads
 * is never woken during discovery or matching. */
static int drm_valid_card_name(const char *name)
{
    if (!name || strncmp(name, "card", 4) != 0) return 0;
    size_t digits = strspn(name + 4, "0123456789");
    return digits > 0 && digits < 12 && !name[4 + digits];
}

/* -1 invalid, 0 automatic, 1 explicit selector. */
static int drm_selector(const char *selector)
{
    if (!selector || !*selector || !strcmp(selector, "auto")) return 0;
    size_t len = strspn(selector, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-:.");
    return len < 64 && !selector[len] && strcmp(selector, ".") && strcmp(selector, "..") ? 1 : -1;
}

static int drm_readlink_base(const char *path, char *out, size_t size)
{
    char target[PATH_MAX];
    ssize_t n = readlink(path, target, sizeof target - 1);
    out[0] = '\0';
    if (n <= 0) return 0;
    target[n] = '\0';
    while (n > 1 && target[n - 1] == '/') target[--n] = '\0';
    const char *base = base_path_name(target);
    if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0 || strlen(base) >= size) return 0;
    return base_copy_z(out, size, base) > 0;
}

static int drm_read_card_info(const char *card_name, struct screen_card_info *out)
{
    if (!drm_valid_card_name(card_name) || !out) return 0;
    char card_dir[PATH_MAX];
    struct stat st;
    if (base_path_join(card_dir, sizeof card_dir, SCREEN_SYSFS_DRM, card_name) < 0 ||
        stat(card_dir, &st) < 0 || !S_ISDIR(st.st_mode)) return 0;

    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "%s", card_name);

    char link_path[PATH_MAX];
    if (base_path_join(link_path, sizeof link_path, card_dir, "device/driver") == 0) {
        drm_readlink_base(link_path, out->driver, sizeof out->driver);
    }
    if (base_path_join(link_path, sizeof link_path, card_dir, "device") == 0) {
        char resolved[PATH_MAX];
        if (realpath(link_path, resolved) != NULL) {
            const char *base = base_path_name(resolved);
            if (strlen(base) < sizeof out->pci && strcmp(base, "device") != 0) {
                base_copy_z(out->pci, sizeof out->pci, base);
            }
        }
        if (!out->pci[0]) {
            drm_readlink_base(link_path, out->pci, sizeof out->pci);
        }
    }

    int connected = drm_connected_each(SCREEN_SYSFS_DRM, card_name, NULL, NULL);
    if (connected >= 0) out->connected_outputs = connected;
    return 1;
}

static int drm_card_info_matches(const struct screen_card_info *c, const char *selector)
{
    return strcmp(c->name, selector) == 0 ||
           (c->driver[0] && strcmp(c->driver, selector) == 0) ||
           (c->pci[0] && strcmp(c->pci, selector) == 0);
}

int screen_list_cards(struct screen_card_info *out, int max)
{
    if (!out || max <= 0) return 0;
    int count = 0;
    for (int n = 0; n < 8 && count < max; n++) {
        char name[16];
        snprintf(name, sizeof name, "card%d", n);
        if (drm_read_card_info(name, &out[count])) count++;
    }
    return count;
}

int screen_card_matches(const char *card_name_or_path, const char *selector)
{
    if (!card_name_or_path || !*card_name_or_path) return 0;
    size_t len = strlen(SCREEN_DEV_DRI);
    const char *card_name = card_name_or_path;
    if (strncmp(card_name_or_path, SCREEN_DEV_DRI, len) == 0 && card_name_or_path[len] == '/')
        card_name += len + 1;
    if (!drm_valid_card_name(card_name)) return 0; /* nor another directory's: it has no slash */
    int kind = drm_selector(selector);
    if (kind <= 0) return kind == 0;
    if (strcmp(card_name, selector) == 0) return 1;
    struct screen_card_info info;
    return drm_read_card_info(card_name, &info) && drm_card_info_matches(&info, selector);
}

int screen_select_card_path(const char *selector, char *out, size_t size)
{
    if (!out || size == 0 || drm_selector(selector) != 1) return -1;
    struct screen_card_info cards[8];
    int count = screen_list_cards(cards, 8), best = -1;
    for (int i = 0; i < count; i++) {
        if (!drm_card_info_matches(&cards[i], selector)) continue;
        if (best < 0 || (cards[best].connected_outputs == 0 && cards[i].connected_outputs > 0)) best = i;
    }
    return best < 0 ? -1 : base_path_join(out, size, SCREEN_DEV_DRI, cards[best].name);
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
    if (base_path_join(c->sys, sizeof c->sys, sysfs_drm_dir, name) < 0 ||
        base_path_join(attr, sizeof attr, c->sys, "device") < 0 || !realpath(attr, c->pci)) return 0;
    /* Canonical PCI device path contains a host-bridge component, e.g. .../pci0000:00/... */
    const char *slot = base_path_name(c->pci);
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
    if (!c->root_len || base_path_join(attr, sizeof attr, c->pci, "subsystem") < 0 ||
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
        char adr[PATH_MAX];
        struct stat st;
        if (base_path_join(adr, sizeof adr, path, "firmware_node/adr") < 0 || stat(adr, &st) < 0) return 0;
    }
    while (strlen(path) > offload->root_len) {
        if (base_read_attr(path, NULL, "removable", value, sizeof value) == 0 && strcmp(value, "removable") == 0) return 0;
        char eject[PATH_MAX];
        if (base_path_join(eject, sizeof eject, path, "firmware_node/eject") < 0 || access(eject, F_OK) == 0) return 0;
        *strrchr(path, '/') = '\0';
    }
    struct screen_hybrid_route route = { 0 };
    /* Match the current character nodes to sysfs without opening the devices. */
    const struct drm_route_card *pair[] = { panel, offload };
    char *paths[] = { route.panel_card, route.offload_card };
    for (int i = 0; i < 2; i++) {
        struct stat st;
        char info[32], tail;
        unsigned int maj, min;
        if (base_path_join(paths[i], sizeof route.panel_card, dev_dri_dir, pair[i]->name) < 0 ||
            lstat(paths[i], &st) != 0 || !S_ISCHR(st.st_mode) ||
            access(paths[i], R_OK | W_OK) != 0 || base_read_attr(pair[i]->sys, NULL, "dev", info, sizeof info) != 0 ||
            sscanf(info, "%u:%u%c", &maj, &min, &tail) != 2 || maj != 226 ||
            major(st.st_rdev) != maj || minor(st.st_rdev) != min) return 0;
    }
    *out = route;
    return 1;
}

int screen_hybrid_route(struct screen_hybrid_route *out)
{
    if (!out) return 0;
    *out = (struct screen_hybrid_route){ 0 };
    /* make.sh writes this only to the installed root. The same screen.c
     * is linked into PID 1 (before and after switch_root) and live tools. */
    struct stat st;
    if (stat("/usr/local/lib/locachy/level", &st) < 0 || !S_ISREG(st.st_mode)) return 0;
    char selector[64] = "";
    const char *env = getenv("LOCACHY_DRM_CARD");
    if (env && *env) base_copy_z(selector, sizeof selector, env);
    else rc_get("display_card", selector, sizeof selector);
    if (drm_selector(selector) != 0) return 0;
    char policy[32];
    /* off (and any unknown value) leaves the old selection in place. */
    int enabled = !rc_get("gpu_graphics_policy", policy, sizeof policy) || strcmp(policy, "auto") == 0;
    return enabled && screen_hybrid_route_from(SCREEN_SYSFS_DRM, SCREEN_DEV_DRI, out);
}

static int drm_render_node_in_dir(const char *drm_dir, char *path, size_t size)
{
    DIR *d = opendir(drm_dir);
    if (!d) return -1;
    char best[32] = "";
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char cand[PATH_MAX];
        if (strncmp(e->d_name, "renderD", 7) != 0 || strlen(e->d_name) >= sizeof best ||
            base_path_join(cand, sizeof cand, SCREEN_DEV_DRI, e->d_name) < 0 || access(cand, R_OK | W_OK) != 0) continue;
        if (!best[0] || strcmp(e->d_name, best) < 0) {
            base_copy_z(best, sizeof best, e->d_name);
        }
    }
    closedir(d);
    return best[0] ? base_path_join(path, size, SCREEN_DEV_DRI, best) : -1;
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
    const char *env = getenv("LOCACHY_DRM_CARD");
    if (env && *env) base_copy_z(selector, sizeof selector, env);
    else rc_get("display_card", selector, sizeof selector);
    int kind = drm_selector(selector), explicit_card = kind > 0;
    if (kind < 0) {
        say("screen: invalid display_card=%s; using auto", selector);
    }
    struct screen_hybrid_route route;
    if (kind == 0 && screen_hybrid_route(&route)) {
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
            char path[PATH_MAX];
            int len = snprintf(path, sizeof path, "%s/card%d", SCREEN_DEV_DRI, n);
            if (len < 0 || (size_t)len >= sizeof path) continue;
            if (strict && !screen_card_matches(path, selector)) continue;
            int fd = drm_open_card_fd(path, !boot);
            if (fd < 0) continue;
            if (boot && attempt == tries - 1) {
                static const char *const states[] = { "?", "connected", "disconnected", "unknown" };
                char name[32] = "", line[400];
                struct drm_version v = { .name = name, .name_len = sizeof name - 1 };
                struct drm_mode_card_res res = { 0 };
                ioctl(fd, DRM_IOCTL_VERSION, &v);
                size_t len = (size_t)snprintf(line, sizeof line, "screen: %s is %s:", path, name[0] ? name : "?");
                uint32_t *connectors;
                const char *err = drm_read_resources(fd, &res, &connectors, NULL, 0);
                if (err) say("%s %s", line, err);
                else {
                    for (uint32_t i = 0; i < res.count_connectors && len < sizeof line; i++) {
                        struct drm_mode_get_connector c = { .connector_id = connectors[i] };
                        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) >= 0)
                            len += (size_t)snprintf(line + len, sizeof line - len, " %s-%u %s (%u modes)",
                                                    drm_connector_type_name(c.connector_type), c.connector_type_id,
                                                    c.connection < 4 ? states[c.connection] : "?", c.count_modes);
                    }
                    say("%s%s", line, res.count_connectors ? "" : " no connectors");
                    free(connectors);
                }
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

static int screen_open_mode(const char *font_path, int wait_take)
{
    drawing_surface->bar.valid = 0;
    if (theme_reload) theme_reload();
    base_copy_z(font_fallback, sizeof font_fallback, font_path);

    /* An explicit backend request (wayland or tty) is met or ends the program:
     * it never falls back to opening DRM or the input devices itself. */
    const char *env_backend = getenv("LOCACHY_BACKEND");
    int tty_requested = env_backend && strcmp(env_backend, "tty") == 0;
    int backend = tty_requested ? 0 : wl_backend_requested();
    if (backend != 0) {
#ifdef CONFIG_WAYLAND
        if (backend > 0 && wl_backend_open) { /* only where the program links it (HOOK_WIN) */
            if (wl_backend_open(window_resize, screen_flush) == 0) {
                window_mode = 1;
                say("screen: a window of %ux%u pixels, scale %.2f, font %ux%u, %dx%d cells", drawing_surface->width, drawing_surface->height,
                    drawing_surface->scale, drawing_surface->glyph_w, drawing_surface->glyph_h, drawing_surface->cols, drawing_surface->rows);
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
    if (tty_requested || tty_backend_wanted()) {
        if (tty_backend_open(pixel_resize, tty_cell_resize) == 0) {
            say("screen: terminal backend (%s), %ux%u, %dx%d cells",
                tty_mode() == TTY_MODE_CELL ? "ansi-cell" : "pixel-fb", drawing_surface->width, drawing_surface->height, drawing_surface->cols, drawing_surface->rows);
            return 1;
        }
        say("%s", tty_requested ? "screen: LOCACHY_BACKEND=tty, but stdin/stdout is not a usable terminal"
                               : "screen: terminal session detected, but could not open terminal backend");
        exit(WL_EXIT_UNAVAILABLE);
    }
#else
    if (tty_requested) {
        say("screen: LOCACHY_BACKEND=tty, but this program is built without the terminal backend");
        exit(WL_EXIT_CONFIG);
    }
#endif

    if (control_fd() >= 0) {
        if (wait_take) {
            control_wait_take(); /* screen_take does the rest */
            return drawing_surface->pixels != NULL;
        }
        /* Set up the font without a canvas. The first take adds pixels and
         * configures the actual scale; before that there is no output. */
        const char *why = scaled_font(drawing_surface, 1.0);
        if (why) say("screen: %s; no font until an output is taken", why);
        else {
            drawing_surface->scale = 1.0;
            layout(drawing_surface);
        }
        return 1;
    }
    return probe_direct(DIRECT_BOOT);
}

int screen_open(const char *font_path) { return screen_open_mode(font_path, 1); }
int screen_open_deferred(const char *font_path) { return screen_open_mode(font_path, 0); }

/* A program that ends leaves its picture for the next one (drop_fb), as one
 * that gives the screen back does; not a child it forked. */
static pid_t taker;
static void leave_picture(void)
{
    if (getpid() == taker) clear_outputs(card);
}

/* Show the shadow on fd, a lease or a view's memfd, unless why says already
 * what is wrong with it: 1, or 0 with fd closed. */
static int take_screen(int fd, const char *why)
{
    if (!taker) atexit(leave_picture);
    taker = getpid();
    drawing_surface->bar.valid = 0;
    if (why == NULL) why = prepare_outputs(fd, PROBE_LEASE);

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
        why = show(fd);
    }
    if (why != NULL) {
        struct drm_mode_get_lease gl = { 0 };
        int held = view.on || (ioctl(fd, DRM_IOCTL_MODE_GET_LEASE, &gl) == 0 && gl.count_objects);
        say("screen: cannot use the %s: %s", view.on ? "view's screen" : "lease", held ? why : "it was taken back before");
        if (held && control_fd() >= 0) control_send_fields(control_fd(), (const char *const[]){ "take-failed", NULL });
        close(fd);
        if (view.head) munmap(view.head, view.size);
        if (view.event >= 0) close(view.event);
        view = (struct view){ .event = -1 };
        return 0;
    }
    return 1;
}

int screen_take(int lease)
{
    screen_release();
    return take_screen(lease, NULL);
}

int screen_take_view(const char *name, int memfd, int eventfd, uint32_t w, uint32_t h, double scale)
{
    screen_release();
    char message[160];
    const char *why = NULL;
    struct view_screen_header head;
    view = (struct view){ .on = 1, .event = eventfd, .scale = scale >= 0.5 && scale <= 8 ? scale : 1.0 };
    base_copy_z(view.name, sizeof view.name, name);
    if (eventfd < 0) why = "no event descriptor";
    else if (!(view.size = view_screen_check(memfd, &head))) {
        snprintf(message, sizeof message, "its header, size or seals are wrong (%s)", strerror(errno));
        why = message;
    } else if (head.width != w || head.height != h) {
        snprintf(message, sizeof message, "its picture is %ux%u, not %ux%u", head.width, head.height, w, h);
        why = message;
    } else {
        void *map = mmap(NULL, view.size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
        if (map == MAP_FAILED) why = "cannot map its picture";
        else {
            view.head = map;
            view.width = w; view.height = h; view.stride = head.stride;
        }
    }
    return take_screen(memfd, why);
}

/* Output power (internal.h's screen_idle_power): the DPMS property of each
 * connector this process owns as DRM master or holds in its lease. Nothing
 * here sets a mode, disables a CRTC or touches a framebuffer or the backlight;
 * an atomic driver marks the CRTC inactive, keeping its mode and framebuffer,
 * and active again on DPMS on, with no mode set from here. */
#ifndef SCREEN_POWER_IOCTL
#define SCREEN_POWER_IOCTL ioctl /* tools/test-screen-power.c: a recording fake */
#endif

int screen_idle_power(int on)
{
    if (window_mode || view.on || card < 0 || !noutputs) return -1;
    int result = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        if (on && !o->idle_off) continue;
        uint32_t prop;
        uint64_t mode = DRM_MODE_DPMS_ON;
        if (drm_object_property(card, o->conn_id, DRM_MODE_OBJECT_CONNECTOR, "DPMS", &prop, &mode) < 0) {
            say("screen: %s: cannot list its properties: %m", o->name);
        } else if (!prop) {
            say("screen: %s has no DPMS property", o->name);
        } else {
            if (!on && mode != DRM_MODE_DPMS_ON) continue; /* Leave an already-dark connector alone. */
            struct drm_mode_obj_set_property set = { .value = on ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF,
                .prop_id = prop, .obj_id = o->conn_id, .obj_type = DRM_MODE_OBJECT_CONNECTOR };
            if (SCREEN_POWER_IOCTL(card, DRM_IOCTL_MODE_OBJ_SETPROPERTY, &set) == 0) {
                o->idle_off = !on;
                continue;
            }
            say("screen: %s: DPMS %s refused: %m", o->name, on ? "on" : "off");
        }
        if (!on) { screen_idle_power(1); return -1; }
        result = -1;
    }
    return result;
}

void screen_release(void)
{
    direct_cc_set(0, 0, 0);
    free(overlays[DIRECT_OSK].under);
    overlays[DIRECT_OSK] = (struct direct_overlay){ 0 };
    if (direct_audio_held) { direct_audio_held = 0; if (base_audio_set_persistent) base_audio_set_persistent(0); }
    hover_output = -1;
    clear_outputs(card);
    if (card >= 0) {
        close(card); /* ends the lease; shadow remains for the next take */
        card = -1;
    }
    if (view.head) munmap(view.head, view.size);
    if (view.event >= 0) close(view.event);
    view = (struct view){ .event = -1 };
    lent = 0;
    active_lessee = 0;
    mirrored.presented_valid = 0;
    for (struct output_surface *s = surfaces; s; s = s->next) {
        s->presented_valid = 0;
    }
}

/* Process 1: how many outputs are in a lease. */
static int lent_outputs(void)
{
    int n = 0;
    for (uint32_t i = 0; i < noutputs; i++) n += outputs[i].lessee != 0;
    return n;
}

/* A lease of the named outputs, or all unleased outputs after a rescan. */
int screen_lend_outputs(const char *const *names, int n, uint32_t *lessee)
{
    *lessee = 0;
    if (!names && !lent_outputs() && (screen_refresh() <= 0 || noutputs == 0)) return -1;
    if (card < 0 || noutputs == 0) {
        errno = ENODEV;
        return -1;
    }
    /* At most 32 outputs: each has a CRTC of its own (match_output). */
    uint32_t objects[64] = { 0 }, which[32] = { 0 }, count = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        int wanted = names == NULL;
        for (int k = 0; !wanted && k < n; k++) wanted = strcmp(names[k], outputs[i].name) == 0;
        if (!wanted || outputs[i].lessee) continue;
        which[count / 2] = i;
        objects[count++] = outputs[i].conn_id;
        objects[count++] = outputs[i].crtc_id;
    }
    if (count == 0) {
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
                for (uint32_t k = 0; k < (fallback ? 1 : count / 2); k++) {
                    struct output *o = &outputs[which[k]];
                    struct output_surface *s = extended ? o->surface : drawing_surface;
                    o->lessee = l.lessee_id;
                    /* Our page has served: never to be shown again as it was. */
                    if (s && s->drawn) memset(s->pixels, 0, (size_t)s->width * s->height * sizeof *s->pixels);
                    if (s) s->drawn = 0;
                }
                if (fallback) {
                    say("screen: multi-output lease unavailable; lending connector %u only", objects[0]);
                }
                return (int)l.fd;
            }
        }
        usleep(20000);
    }
    say("screen: cannot create a lease: %m");
    return -1;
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
        int rt = configured && conf.transform >= 0 ? conf.transform : monitor_runtime_transform(o->name);
        o->transform = rt >= 0 ? (rt & 3) : o->panel;
        monitor_logical_size(o->mode.hdisplay, o->mode.vdisplay, s, o->transform,
                             &o->logical_width, &o->logical_height);
    }
    place_outputs(rects);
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
        if (match) { outputs[i].lessee = 0; outputs[i].shown = 0; }
    }
    active_lessee = 0;
    return 0;
}

int screen_drop_master(uint32_t lessee)
{
    if (revoke_lease(card, lessee, NULL) < 0) return -1;
    for (int retry = 0; retry < 15; retry++) { if (ioctl(card, DRM_IOCTL_DROP_MASTER, 0) == 0) return 0; usleep(15000); }
    return -1;
}

int screen_take_back(uint32_t lessee)
{
    int back[32];
    if (revoke_lease(card, lessee, back) < 0) return -1;
    /* Revocation ended the lease even if raw master is returned later. A
     * timeout must not leave a stale lent bit preventing future retries. */
    lent = lent_outputs() != 0;
    int got_master = 0;
    for (int retry = 0; retry < 15 && !got_master; retry++) { if (ioctl(card, DRM_IOCTL_SET_MASTER, 0) == 0) got_master = 1; else usleep(20000); }
    if (!got_master) return -1;
    for (uint32_t i = 0; i < noutputs; i++) {
        if (i < 32 && !back[i]) continue; /* still lent to another program */
        struct output *o = &outputs[i];
        struct drm_mode_crtc now = { .crtc_id = o->crtc_id };
        /* The program may have set another mode (monitors.conf changed): ours is that one now. */
        if (ioctl(card, DRM_IOCTL_MODE_GETCRTC, &now) == 0 && now.mode_valid && !monitor_mode_same(&now.mode, &o->mode)) {
            o->mode = now.mode;
            dumb_destroy(card, &o->front);
            if (extended) (void)surface_for_output(o);
        }
    }
    mark_all();
    cursor_put_on = 1; /* the program's may still be there */
    return 0;
}

int screen_show(void)
{
    screen_flush();
    cursor_put(card);
    for (uint32_t i = 0; i < noutputs; i++)
        if (outputs[i].refused && !outputs[i].lessee) return -1;
    return 0;
}

const char *screen_changed(void)
{
    static char what[64];
    if (card < 0 || !noutputs) return "no screen is on";
    struct output *was = outputs;
    uint32_t n = noutputs;
    outputs = NULL; noutputs = 0;
    const char *why = find_outputs(card, PROBE_FORCE), *change = NULL;
    for (uint32_t i = 0; !change && i < n + noutputs; i++) {
        const struct output *a = i < n ? &was[i] : &outputs[i - n], *b = i < n ? outputs : was;
        uint32_t k = 0, count = i < n ? noutputs : n;
        while (k < count && b[k].conn_id != a->conn_id) k++;
        change = k == count ? i < n ? "went" : "came" : a->refused ? "took no mode" :
                 a->nmodes != b[k].nmodes || memcmp(a->modes, b[k].modes, a->nmodes * sizeof *a->modes) ? "has other modes" : NULL;
        if (change) snprintf(what, sizeof what, "%s %s%s%s", a->name, change, why ? ": " : "", why ? why : "");
    }
    for (uint32_t i = 0; i < noutputs; i++) free(outputs[i].modes);
    free(outputs);
    outputs = was; noutputs = n;
    return change ? what : NULL;
}

/* Called by the owner only after reclaiming master and revoking its lease.
 * Keep the card open even with no connected outputs, for a later hotplug.
 * Outputs that have not changed are left as they are, with what they show. */
int screen_refresh(void)
{
    if (active_lessee != 0 || lent_outputs()) {
        errno = EBUSY;
        return -1;
    }
    /* With no retained fd, probe again when a monitor is connected. */
    if (card < 0) return probe_direct(DIRECT_RECONNECT);
    if (ioctl(card, DRM_IOCTL_SET_MASTER, 0) < 0) {
        return -1;
    }
    lent = 0;
    enum drm_connector_probe probe = noutputs ? PROBE_LEASE : PROBE_FORCE; /* screen_changed probes what there is */
    const char *why = screen_changed();
    if (!why) return 1;
    if (noutputs) say("screen: the outputs are set up again: %s", why);
    direct_cc_set(0, 0, 0);
    int fd = card;
    struct output was[32] = { 0 };
    uint32_t n = noutputs;
    for (uint32_t i = 0; i < n; i++) was[i].crtc_id = outputs[i].crtc_id; /* at most 32 (match_output) */
    clear_outputs(fd);
    why = prepare_outputs(fd, probe);
    while (n--) { /* one that drives no output any more would keep its picture */
        uint32_t i = 0;
        while (i < noutputs && outputs[i].crtc_id != was[n].crtc_id) i++;
        if (i == noutputs) (void)set_crtc_fb(fd, &was[n], 0);
    }
    if (why && !strcmp(why, "no connected output with a compatible CRTC")) return 0;
    if (!why) {
        why = show(fd);
        card = fd; /* show cleans failed buffers, but the owner retains its fd */
    }
    if (!why) return 1;
    say("screen: cannot refresh outputs: %s", why);
    return -1;
}

/* Process 1 replacing itself (reexec.h). DRM master, the leases lent from
 * it, the framebuffers and the dumb buffer handles all belong to the open
 * card file, which execve keeps: only the outputs list and the buffers'
 * mappings, this process's memory, go. Process 1 draws with DIRTYFB, so no
 * page flip is pending, and it scans out no dma-buf. */
_Static_assert(sizeof (struct drm_mode_modeinfo) == sizeof ((struct screen_handover *)0)->mode,
               "struct drm_mode_modeinfo is the kernel's ABI");

int screen_handover_export(struct screen_handover *out, int max, int *count)
{
    *count = 0;
    if (window_mode || card < 0) return -1;
    for (uint32_t i = 0; i < noutputs && *count < max; i++) {
        const struct output *o = &outputs[i];
        struct screen_handover *h = &out[(*count)++];
        *h = (struct screen_handover){ .conn_id = o->conn_id, .crtc_id = o->crtc_id, .lessee = o->lessee,
                                       .idle_off = o->idle_off };
        base_copy_z(h->name, sizeof h->name, o->name);
        memcpy(h->mode, &o->mode, sizeof h->mode);
        const struct dumb_buffer *b[2] = { &o->front, &o->back };
        for (int k = 0; k < 2; k++) {
            h->handle[k] = b[k]->handle;
            h->fb_id[k] = b[k]->fb_id;
            h->pitch[k] = b[k]->pitch;
            h->size[k] = b[k]->map_size;
        }
    }
    return card;
}

/* The connectors as the kernel has them now (cached, no probe), each given
 * back the CRTC, mode, lease, power and buffers it had: nothing is set on an
 * output. A connector that went has its buffers freed; one that came, or one
 * whose buffers cannot be mapped, makes the caller rescan the displays. */
int screen_handover_adopt(int fd, const struct screen_handover *in, int count, const char *font)
{
    if (fd < 0) return -1;
    base_copy_z(font_fallback, sizeof font_fallback, font);
    if (theme_reload) theme_reload();
    card = fd;
    monitor_profiles_select_sysfs();
    int same = find_outputs(fd, PROBE_CACHED) == NULL;
    uint32_t matched = 0;
    for (int r = 0; r < count; r++) {
        const struct screen_handover *h = &in[r];
        struct output *o = NULL, gone = { 0 };
        uint32_t i = 0;
        while (i < noutputs && outputs[i].conn_id != h->conn_id) i++;
        if (i < noutputs) o = &outputs[i];
        struct output *t = o ? o : &gone;
        const char *why = NULL;
        for (int k = 0; k < 2; k++) {
            struct dumb_buffer *b = k ? &t->back : &t->front;
            *b = (struct dumb_buffer){ .handle = h->handle[k], .fb_id = h->fb_id[k], .pitch = h->pitch[k],
                                       .map_size = h->size[k] };
            if (o && b->handle && !why) why = h->size[k] > SIZE_MAX ? "invalid dumb buffer size" : dumb_map(fd, b);
        }
        if (!o || why) {
            say("screen: %s %s; the outputs are set up again", h->name[0] ? h->name : "a connector",
                why ? why : "has gone");
            destroy_output(fd, t);
            same = 0;
            if (!o) continue;
        }
        o->crtc_id = h->crtc_id;
        memcpy(&o->mode, h->mode, sizeof o->mode);
        o->lessee = h->lessee;
        o->idle_off = h->idle_off;
        if (i < 32) matched |= 1u << i;
    }
    for (uint32_t i = 0; i < noutputs; i++) {
        if (i >= 32 || !(matched >> i & 1)) same = 0;
        if (outputs[i].lessee) active_lessee = outputs[i].lessee;
    }
    lent = lent_outputs() != 0;
    return same && noutputs ? 1 : 0;
}

int screen_extended(int on)
{
    on = !!on;
    if (window_mode || tty_mode()) return on ? -1 : 0; /* a window or terminal is one canvas */
    if (on == extended) return 0;
    direct_cc_set(0, 0, 0);
    const char *why = on ? extended_layout(-1) : NULL;
    if (why) { say("screen: cannot extend outputs: %s", why); return -1; }
    for (uint32_t i = 0; i < noutputs; i++) soft_cursor_flush(&outputs[i], 0);
    extended = on;
    if (on) {
        select_available_surface();
    } else {
        selected_output = -1;
        drawing_surface = &mirrored;
    }
    if (direct_osk_reflow() && keys_inject) keys_inject(K_SHOWN, 0, NULL);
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
    if (window_mode || tty_mode()) return 0;
    return noutputs ? extended ? (painting_output >= 0 ? painting_output : selected_output) : 0 : -1;
}

int screen_output_count(void)
{
    if (window_mode || tty_mode()) return 1;
    return extended ? (int)noutputs : !!noutputs;
}

int screen_output_get(int index, struct screen_output *out)
{
    if (!out || index < 0 || index >= screen_output_count()) return -1;
    const struct output *o = window_mode || tty_mode() ? NULL : &outputs[index];
    const struct output_surface *s = direct_canvas(index);
    *out = (struct screen_output){
        .x = extended && o ? o->x : 0, .y = extended && o ? o->y : 0,
        .width = extended && o ? o->logical_width : (int)s->width,
        .height = extended && o ? o->logical_height : (int)s->height,
        .pixel_width = (int)s->width, .pixel_height = (int)s->height,
        .scale = s->scale, .cols = s->cols, .rows = s->rows,
        .internal = o ? o->internal : 0, .transform = o ? o->transform : 0,
    };
    base_copy_z(out->name, sizeof out->name, o ? o->name : window_mode ? "window" : "tty");
    return 0;
}

int screen_output_select(int index)
{
    if (index < 0 || index >= screen_output_count()) return -1;
    int previous = extended ? selected_output : 0;
    if (extended) {
        selected_output = index;
        drawing_surface = outputs[index].surface;
        if (previous != index && direct_osk_reflow() && keys_inject) keys_inject(K_SHOWN, 0, NULL);
    }
    return previous;
}

void screen_draw_outputs(int input_output, void (*paint)(int output, int is_input, void *), void *arg)
{
    if (!paint) return;
    if (!extended || !noutputs) {
        paint(screen_output_current(), 1, arg);
    } else {
        if (input_output < 0 || (uint32_t)input_output >= noutputs) input_output = selected_output;
        if (screen_output_select(input_output) < 0) return;
        for (uint32_t i = 0; i < noutputs; i++) {
            if ((int)i == input_output || !outputs[i].surface) continue;
            /* UI hit tables need the output being painted, not a new OSK target. */
            painting_output = (int)i;
            drawing_surface = outputs[i].surface;
            paint((int)i, 0, arg);
            painting_output = -1;
        }
        screen_output_select(input_output);
        paint(input_output, 1, arg);
    }
    screen_flush();
}

int screen_output_cell_at(int output, int lx, int ly, int *col, int *row)
{
    if (!col || !row) return -1;
    const struct output_surface *s = drawing_surface;
    if (output != -1) {
        if (extended) {
            if (output < 0 || (uint32_t)output >= noutputs || !outputs[output].surface) return -1;
            s = outputs[output].surface;
        } else if (output != 0) return -1;
    }
    if ((output == -1 || !extended) && tty_mode() == TTY_MODE_CELL) {
        *col = lx; *row = ly;
        return 0;
    }
    int64_t ry = (int64_t)ly - s->top;
    *col = s->glyph_w ? (int)((int64_t)lx / s->glyph_w - ((int64_t)lx % s->glyph_w < 0)) : 0;
    *row = s->glyph_h ? (int)(ry / s->glyph_h - (ry % s->glyph_h < 0)) : 0;
    return 0;
}

static int project_axis(int value, int from_origin, int from_span, int to_origin, int to_span)
{
    return to_origin + (int)(((int64_t)value - from_origin) * to_span / from_span);
}

static void output_local(const struct output *o, int x, int y, uint32_t w, uint32_t h, int *lx, int *ly)
{
    if (o->logical_width <= 0 || o->logical_height <= 0) return;
    if (lx) *lx = project_axis(x, o->x, o->logical_width, 0, (int)w);
    if (ly) *ly = project_axis(y, o->y, o->logical_height, 0, (int)h);
}

int screen_output_at(int x, int y, int *local_x, int *local_y)
{
    if (!extended) {
        if (x < 0 || y < 0 || x >= (int)drawing_surface->width || y >= (int)drawing_surface->height) return -1;
        if (local_x) *local_x = x;
        if (local_y) *local_y = y;
        return noutputs || window_mode || tty_mode() ? 0 : -1;
    }
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        if (x < o->x || y < o->y || (int64_t)x >= (int64_t)o->x + o->logical_width ||
            (int64_t)y >= (int64_t)o->y + o->logical_height) continue;
        if (o->surface) output_local(o, x, y, o->surface->width, o->surface->height, local_x, local_y);
        return (int)i;
    }
    return -1;
}

void screen_output_project(int *x, int *y)
{
    if (!x || !y || screen_output_at(*x, *y, NULL, NULL) >= 0 || !noutputs) return;
    int64_t best = INT64_MAX;
    int nx = *x, ny = *y;
    struct screen_output o;
    for (int i = 0; screen_output_get(i, &o) == 0; i++) {
        int64_t right = (int64_t)o.x + o.width - 1, bottom = (int64_t)o.y + o.height - 1;
        int px = *x < o.x ? o.x : (int64_t)*x > right ? (int)right : *x;
        int py = *y < o.y ? o.y : (int64_t)*y > bottom ? (int)bottom : *y;
        int64_t dx = (int64_t)*x - px, dy = (int64_t)*y - py;
        uint64_t ax = (uint64_t)(dx < 0 ? -dx : dx), ay = (uint64_t)(dy < 0 ? -dy : dy);
        int64_t distance = ax > INT32_MAX || ay > INT32_MAX ? INT64_MAX : dx * dx + dy * dy;
        if (distance < best) { best = distance; nx = px; ny = py; }
    }
    *x = nx; *y = ny;
}

int screen_cols(void)
{
    return drawing_surface->cols;
}

int screen_rows(void)
{
    return drawing_surface->rows;
}

void screen_describe(void)
{
    struct output_surface *c = drawing_surface;
    say("screen: %ux%u canvas (%s), scale %.2f, font %ux%u, %dx%d cells, %u %s outputs",
        c->width, c->height, noutputs ? outputs[0].name : "-", c->scale, c->glyph_w, c->glyph_h, c->cols, c->rows, noutputs,
        extended ? "extended" : "mirrored");
}

int screen_rescale(void)
{
    struct output_surface *c = drawing_surface;
    direct_cc_set(0, 0, 0);
    base_language_reload(); /* settings changed the language, or anything else */
    c->bar.valid = 0;
    for (uint32_t i = 0; extended && i < noutputs; i++)
        if (outputs[i].surface) outputs[i].surface->bar.valid = 0;
    if (theme_reload && theme_reload()) mark_all();
    if (c->pixels == NULL || noutputs == 0) {
        return 0;
    }
    monitor_profiles_select_sysfs();
    int transform_changed = 0;
    for (uint32_t i = 0; i < noutputs; i++) {
        struct output *o = &outputs[i];
        struct monitor_conf conf;
        int configured = monitor_conf(o->name, &conf);
        int rt = configured && conf.transform >= 0 ? conf.transform : monitor_runtime_transform(o->name);
        int next = rt >= 0 ? (rt & 3) : o->panel;
        if (next == o->transform) continue;
        o->transform = next;
        transform_changed = 1;
        /* What was shown is of the old turn: every pixel goes out again. */
        if (extended && o->surface) { o->surface->redraw = 1; o->surface->presented_valid = 0; }
    }
    if (extended) {
        if (extended_layout(-1) != NULL) return 0;
        int changed = 0;
        for (uint32_t i = 0; i < noutputs; i++) {
            changed |= outputs[i].surface->redraw;
            outputs[i].surface->redraw = 0;
        }
        select_available_surface();
        changed |= direct_osk_reflow();
        if (changed) {
            mark_all();
            cursor_put(card);
        }
        return changed;
    }
    uint32_t want_w, want_h;
    output_canvas_size(&outputs[0], &want_w, &want_h);
    struct monitor_conf sc;
    double s = view.on ? view.scale : (monitor_conf(outputs[0].name, &sc) && sc.scale > 0 ? sc.scale : 1.0);
    int scale_changed = !(s > c->scale - 0.001 && s < c->scale + 0.001);
    int size_changed = c->width != want_w || c->height != want_h;
    if (!scale_changed && !size_changed && !transform_changed) return 0;
    /* Turned in place (0 and 180, 90 and 270): the picture is the same, the
     * screen is not, so nothing may be skipped as already shown. */
    if (transform_changed) c->presented_valid = 0;
    double old_scale = c->scale;
    if (surface_configure(c, want_w, want_h, s, SURFACE_KEEP, 1, NULL)) return 0;
    if (!size_changed && !transform_changed && c->scale == old_scale) return 0;
    direct_osk_reflow(); /* control already reports this rescale as K_SHOWN */
    if (scale_changed || size_changed) memset(c->pixels, 0, (size_t)c->width * c->height * sizeof *c->pixels);
    mark_all();
    cursor_put(card); /* its size and orientation follow scale and transform */
    return 1;
}

static void touch(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    drawing_surface->drawn = 1;
    rect_union(&drawing_surface->dirty, (int)x0, (int)y0, (int)x1, (int)y1, drawing_surface->width, drawing_surface->height);
}

/* Compare once per canvas. A backend holding the frame keeps damage queued;
 * a DRM mirror with no usable output clears damage without committing it. */
static void flush_canvas(const uint32_t *pixels, uint32_t w, uint32_t h, struct drm_clip_rect want,
                         struct output_surface *surface, struct output *output,
                         int (*submit)(const uint32_t *, int, int, int, int, int, int))
{
    if (!pixels || !w || !h || want.x1 == want.x2) return;
    struct drm_clip_rect diff;
    if (present_diff(pixels, w, h, want, surface, &diff)) {
        int copied = 0;
        uint32_t cursor_mask = 0;
        if (submit) {
            if (submit(pixels, (int)w, (int)h, diff.x1, diff.y1, diff.x2, diff.y2) != 0) return;
            copied = 1;
        } else {
            uint32_t i = output ? (uint32_t)(output - outputs) : 0;
            uint32_t end = output ? i + 1 : noutputs;
            for (; i < end; i++) {
                struct output *o = &outputs[i];
                if (o->lessee || o->refused || (o->shown ? !o->map : !surface->drawn)) continue;
                if (!output && o->pending.kind == FLIP_DUMB) {
                    /* Drain or restore the front before a single-buffer redraw. */
                    (void)screen_flip_complete();
                    if (o->pending.kind == FLIP_DUMB)
                        (void)finish_dumb_flip(o, FLIP_RESTORE_FRONT);
                }
                if (!output && has_any_dmabuf_fb(o)) clear_dmabuf_fbs(card, o, 1);
                if (!o->shown) {
                    const char *why = show_output(card, o);
                    if (why) {
                        uint32_t k = 0;
                        while (k < noutputs && outputs[k].refused) k++;
                        if (k == noutputs) {
                            struct drm_mode_get_lease gl = { 0 };
                            int held = view.on || (ioctl(card, DRM_IOCTL_MODE_GET_LEASE, &gl) == 0 && gl.count_objects);
                            say("screen: cannot use the %s: %s", view.on ? "view's screen" : "lease", held ? why : "it was taken back before");
                            if (held && control_fd() >= 0) control_send_fields(control_fd(), (const char *const[]){ "take-failed", NULL });
                        }
                        continue;
                    }
                    if (surface->pixels != pixels) { /* another mode: laid out and drawn again */
                        surface->dirty = (struct drm_clip_rect){ 0, 0, surface->width, surface->height };
                        direct_osk_reflow();
                        if (keys_inject) keys_inject(K_SHOWN, 0, NULL);
                        return;
                    }
                } else {
                    soft_cursor_flush(o, 0);
                    struct drm_clip_rect clip = copy_picture(scanout(&o->front), o->front.pitch,
                        o->mode.hdisplay, o->mode.vdisplay, pixels, w, h, diff, o->transform);
                    if (clip.x1 < clip.x2 && clip.y1 < clip.y2) dirty_fb(o->front.fb_id, &clip, 1);
                }
                struct drm_clip_rect hclips[4];
                if (!output && o->map && o->shown && ndesk >= 2 && !lent && (int)(o - outputs) == hover_output && hover_strips(o, hclips)) {
                    hover_paint(o, hclips, (struct drm_clip_rect){ 0, 0, o->mode.hdisplay, o->mode.vdisplay });
                    dirty_fb(o->fb_id, hclips, 4);
                }
                if (o->soft_cursor) cursor_mask |= 1u << i; /* one CRTC per output, at most 32 */
                copied = 1;
            }
        }
        if (copied) {
            size_t bytes = (size_t)w * h * sizeof *pixels;
            if (surface->presented_w != w || surface->presented_h != h) {
                drop_presented(surface);
                if ((surface->presented = malloc(bytes)) != NULL) { surface->presented_w = w; surface->presented_h = h; }
            }
            if (surface->presented_valid) {
                size_t off = (size_t)diff.y1 * w + diff.x1, pitch = w * sizeof *pixels;
                copy_rows(surface->presented + off, pitch, pixels + off, pitch,
                          (diff.x2 - diff.x1) * sizeof *pixels, diff.y2 - diff.y1);
            } else if (surface->presented) {
                memcpy(surface->presented, pixels, bytes);
                surface->presented_valid = 1;
            }
        }
        struct drm_clip_rect hclips[4];
        if (output && output->map && output->shown && ndesk >= 2 && !lent && (int)(output - outputs) == hover_output && hover_strips(output, hclips)) {
            hover_paint(output, hclips, (struct drm_clip_rect){ 0, 0, output->mode.hdisplay, output->mode.vdisplay });
            dirty_fb(output->fb_id, hclips, 4);
        }
        for (uint32_t i = 0; cursor_mask; i++, cursor_mask >>= 1)
            if (cursor_mask & 1u) soft_cursor_flush(&outputs[i], 1);
    }
    surface->dirty.x2 = surface->dirty.x1;
}

/* Save-under uses the same rectangle and stride in either direction. */
static int overlay_copy(struct output_surface *c, struct cc_rect r, struct direct_overlay *layer, int restore)
{
    size_t count = (size_t)r.w * (size_t)r.h;
    if (!restore && count > layer->capacity) {
        uint32_t *p = realloc(layer->under, count * sizeof *p);
        if (!p) { say("screen: cannot compose overlay: %s", strerror(errno)); return 0; }
        *layer = (struct direct_overlay){ p, count };
    }
    uint32_t *at = c->pixels + (size_t)r.y * c->width + r.x;
    size_t row = (size_t)r.w * sizeof *at, stride = (size_t)c->width * sizeof *at;
    if (restore) copy_rows(at, stride, layer->under, row, row, (uint32_t)r.h);
    else copy_rows(layer->under, row, at, stride, row, (uint32_t)r.h);
    return 1;
}

static void overlay_restore(struct output_surface *c, const struct cc_rect *rects, unsigned saved)
{
    for (int i = DIRECT_OVERLAY_COUNT - 1; i >= 0; i--)
        if (saved & (1u << i)) overlay_copy(c, rects[i], &overlays[i], 1);
}

/* Paint bottom-to-top for scanout only; restore in reverse before capture. */
static unsigned overlay_compose(struct output_surface *c, const struct cc_rect *rects, int full_flip)
{
    int *const dirty[] = { &direct_osk.dirty, &direct_cc_dirty };
    const struct drm_clip_rect *d = &c->dirty;
    unsigned saved = 0;
    int w = (int)c->width, h = (int)c->height;
    for (int i = 0; i < DIRECT_OVERLAY_COUNT; i++) {
        struct cc_rect r = rects[i];
        if (r.w <= 0 || r.h <= 0 || (!full_flip &&
            (d->x1 >= r.x + r.w || d->x2 <= r.x || d->y1 >= r.y + r.h || d->y2 <= r.y))) continue;
        if (!overlay_copy(c, r, &overlays[i], 0)) continue;
        saved |= 1u << i;
        if (i == DIRECT_OSK) osk_draw(&direct_osk, c->pixels, w, h, w, r.y);
        else {
            cc_paint(&direct_cc, c->pixels, w, h, w, r.x, r.y, r.w, r.h, (uint32_t)scale120(c->scale));
            uint32_t *at = c->pixels + (size_t)r.y * c->width + r.x;
            for (int y = 0; y < r.h; y++)
                for (int x = 0; x < r.w; x++) at[(size_t)y * c->width + x] &= 0xFFFFFFu;
        }
        c->overlay_previous[i] = r;
        *dirty[i] = 0;
    }
    return saved;
}

static void flush_direct(struct output_surface *c, struct output *out, int cc)
{
    uint32_t *pixels = c->pixels;
    if (!pixels || !c->width || !c->height) return;
    struct drm_clip_rect *d = &c->dirty;
    int kh = direct_osk_strip(c);
    struct cc_rect rects[DIRECT_OVERLAY_COUNT] = { 0 };
    if (kh) rects[DIRECT_OSK] = (struct cc_rect){ 0, (int)c->height - kh, (int)c->width, kh };
    if (cc && direct_cc_open) rects[DIRECT_CC] = cc_rect = direct_cc_geometry(c);
    for (int i = 0; i < DIRECT_OVERLAY_COUNT; i++) {
        struct cc_rect r = rects[i], old = c->overlay_previous[i];
        int dirty = i == DIRECT_OSK ? direct_osk.dirty : direct_cc_dirty;
        if (dirty || old.x != r.x || old.y != r.y || old.w != r.w || old.h != r.h) {
            rect_union(d, r.x, r.y, r.x + r.w, r.y + r.h, c->width, c->height);
            rect_union(d, old.x, old.y, old.x + old.w, old.y + old.h, c->width, c->height);
        }
        if (r.w <= 0 || r.h <= 0) c->overlay_previous[i] = (struct cc_rect){ 0 };
    }
    int changed = d->x1 != d->x2, flipped = 0;
    int full_flip = changed && !out && noutputs == 1 && outputs[0].back.map && !outputs[0].soft_cursor && ndesk < 2;
    unsigned saved = changed ? overlay_compose(c, rects, full_flip) : 0;
    if (full_flip) {
        struct output *o = &outputs[0];
        /* Avoid writing into a live front buffer during a synchronous redraw. */
        if (o->pending.kind == FLIP_DUMB && screen_flip_complete() <= 0 && o->pending.kind == FLIP_DUMB) {
            struct pollfd p = { .fd = card, .events = POLLIN };
            if (poll(&p, 1, 50) > 0 && (p.revents & POLLIN)) (void)screen_flip_complete();
        }
        if (o->pending.kind == FLIP_DUMB) (void)finish_dumb_flip(o, FLIP_SETTLE);
        flipped = screen_present_shm_flip(c->pixels, c->width, c->height) >= 0;
    }
    if (changed && !flipped) {
        for (uint32_t i = 0; !out && i < noutputs; i++) {
            if (has_any_dmabuf_fb(&outputs[i]) || outputs[i].pending.kind == FLIP_DUMB) {
                c->presented_valid = 0;
                break;
            }
        }
        flush_canvas(c->pixels, c->width, c->height, c->dirty, c, out, NULL);
    }
    if (c->pixels != pixels) return; /* a modeset replaced the canvas */
    overlay_restore(c, rects, saved);
}

void screen_flush(void)
{
    struct output_surface *c = drawing_surface;
#ifdef CONFIG_TTY
    int mode = tty_mode();
    if (mode) {
        if (mode == TTY_MODE_CELL) tty_cell_flush();
        else flush_canvas(c->pixels, c->width, c->height, c->dirty, c, NULL, tty_backend_flush_pixels);
        return;
    }
#endif
#ifdef CONFIG_WAYLAND
    if (window_mode) {
        /* Only rows below the hidden bar are submitted to the window. */
        if (!wl_backend_flush || !c->pixels || c->dirty.x1 == c->dirty.x2 || c->height <= window_hidden) return;
        uint32_t vh = c->height - window_hidden;
        uint32_t y0 = c->dirty.y1 > window_hidden ? c->dirty.y1 - window_hidden : 0;
        uint32_t y1 = c->dirty.y2 > window_hidden ? c->dirty.y2 - window_hidden : 0;
        if (y1 > vh) y1 = vh;
        if (y1 <= y0) { c->dirty.x2 = c->dirty.x1; return; }
        struct drm_clip_rect want = { c->dirty.x1, (unsigned short)y0, c->dirty.x2, (unsigned short)y1 };
        flush_canvas(c->pixels + (size_t)window_hidden * c->width, c->width, vh, want, c, NULL, wl_backend_flush);
        return;
    }
#endif
    int away = lent_outputs();
    if (card < 0 || !noutputs || (lent && (!away || away == (int)noutputs))) return; /* none is ours */
    if (!extended) flush_direct(c, NULL, 1);
    for (uint32_t i = 0; extended && i < noutputs; i++) {
        struct output *o = &outputs[i];
        if (!o->lessee && o->surface) flush_direct(o->surface, o, (int)i == direct_cc_output);
    }
    view_commit();
}

/* The green frame around output o, when the pointer is on it and the desktop
 * has more screens than one: drawn into its scanout over the picture, as the
 * cursor is, after every copy of the picture there. */
#define HOVER_GREEN 0x30C850u
static uint32_t hover_strips(const struct output *o, struct drm_clip_rect clips[4])
{
    double s = extended && o->surface ? o->surface->scale : screen_scale();
    uint32_t w = o->mode.hdisplay, h = o->mode.vdisplay, t = (uint32_t)(3 * s + 0.5);
    if (t < 2) t = 2;
    if (2 * t >= w || 2 * t >= h) return 0;
    clips[0] = (struct drm_clip_rect){ 0, 0, w, t };
    clips[1] = (struct drm_clip_rect){ 0, h - t, w, h };
    clips[2] = (struct drm_clip_rect){ 0, t, t, h - t };
    clips[3] = (struct drm_clip_rect){ w - t, t, w, h - t };
    return t;
}

static void hover_paint(struct output *o, const struct drm_clip_rect clips[4], struct drm_clip_rect limit)
{
    uint8_t *to = scanout(&o->front);
    for (int k = 0; k < 4; k++) {
        uint32_t x0 = clips[k].x1 > limit.x1 ? clips[k].x1 : limit.x1;
        uint32_t x1 = clips[k].x2 < limit.x2 ? clips[k].x2 : limit.x2;
        uint32_t y0 = clips[k].y1 > limit.y1 ? clips[k].y1 : limit.y1;
        uint32_t y1 = clips[k].y2 < limit.y2 ? clips[k].y2 : limit.y2;
        for (uint32_t y = y0; y < y1; y++) {
            uint32_t *line = (uint32_t *)(to + (uint64_t)y * o->pitch);
            for (uint32_t x = x0; x < x1; x++) line[x] = HOVER_GREEN;
        }
    }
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
        struct output_surface *c = direct_canvas((int)(o - outputs));
        const uint32_t *pixels = c->presented_valid ? c->presented : c->pixels;
        if (o->map && o->shown && hover_strips(o, clips) && pixels && c->width && c->height) {
            soft_cursor_flush(o, 0);
            uint32_t pw, ph;
            output_canvas_size(o, &pw, &ph);
            struct drm_clip_rect fit = fit_rect(c->width, c->height, pw, ph);
            for (int k = 0; k < 4; k++)
                copy_fit_clip_turned(scanout(&o->front), o->pitch, o->mode.hdisplay, o->mode.vdisplay,
                                     pixels, c->width, c->height, fit, clips[k], o->transform);
            dirty_fb(o->fb_id, clips, 4);
            soft_cursor_flush(o, 1);
        }
    }
    if (output >= 0 && (uint32_t)output < noutputs) {
        struct output *o = &outputs[output];
        soft_cursor_flush(o, 0);
        struct drm_clip_rect hclips[4];
        if (o->map && o->shown && hover_strips(o, hclips)) {
            hover_paint(o, hclips, (struct drm_clip_rect){ 0, 0, o->mode.hdisplay, o->mode.vdisplay });
            dirty_fb(o->fb_id, hclips, 4);
        }
        soft_cursor_flush(o, 1);
    }
    view_commit();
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

int screen_desk_project(int to_desk, int x, int y, int *ox, int *oy)
{
    if (extended) {
        *ox = x;
        *oy = y;
        return 0;
    }
    int di = noutputs ? base_text_index(desk, sizeof *desk, ndesk, outputs[0].name) : -1;
    const struct desk *d = di >= 0 ? &desk[di] : NULL;
    if (!d || (to_desk && (!drawing_surface->width || !drawing_surface->height))) return -1;
    int sw = (int)drawing_surface->width, sh = (int)drawing_surface->height;
    *ox = to_desk ? project_axis(x, 0, sw, d->x, d->w) : project_axis(x, d->x, d->w, 0, sw);
    *oy = to_desk ? project_axis(y, 0, sh, d->y, d->h) : project_axis(y, d->y, d->h, 0, sh);
    return 0;
}

int screen_desk_foreign(int gx, int gy)
{
    uint32_t placed = 0;
    while (placed < noutputs && base_text_index(desk, sizeof *desk, ndesk, outputs[placed].name) < 0) placed++;
    if (placed == noutputs) return 0; /* none of ours is on the desktop: no edge leads there */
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
    struct output_surface *c = drawing_surface;
#ifdef CONFIG_TTY
    if (tty_mode() == TTY_MODE_CELL) {
        tty_cell_fill(col, row, ncols, nrows, rgb);
        return;
    }
#endif
    if (c->pixels == NULL || col < 0 || row < 0 || col >= c->cols || row >= c->rows || ncols <= 0 || nrows <= 0) {
        return;
    }
    if (col + ncols > c->cols) {
        ncols = c->cols - col;
    }
    if (nrows > c->rows - row) nrows = c->rows - row;
    /* What is less than a cell belongs to the last column, and below the last row to a page that ends there. */
    uint32_t x0 = (uint32_t)col * c->glyph_w, x1 = col + ncols == c->cols ? c->width : x0 + (uint32_t)ncols * c->glyph_w;
    uint32_t y0 = c->top + (uint32_t)row * c->glyph_h, y1 = y0 + (uint32_t)nrows * c->glyph_h;
    if (row + nrows == c->rows && (c->reserved_h || (ncols == c->cols && nrows > 1))) y1 = (uint32_t)usable_height(c);
    screen_fill_px((int)x0, (int)y0, (int)(x1 - x0), (int)y1 - (int)y0, rgb);
}

/* Clip once, then either copy packed RGB pixels or fill with a solid color. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static void paint_pixels(int x, int y, int w, int h, const uint32_t *px, int stride, uint32_t rgb)
{
    if (!drawing_surface->pixels || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int64_t right = (int64_t)x + w, bottom = (int64_t)y + h;
    int x1 = right > drawing_surface->width ? (int)drawing_surface->width : (int)right;
    int limit = usable_height(drawing_surface);
    int y1 = bottom > limit ? limit : (int)bottom;
    if (x0 >= x1 || y0 >= y1) return;
    if (y0 < (int)drawing_surface->bar_h) drawing_surface->bar.valid = 0;
    touch((uint32_t)x0, (uint32_t)y0, (uint32_t)x1, (uint32_t)y1);
    if (px) px += (size_t)((int64_t)y0 - y) * (size_t)stride + (size_t)((int64_t)x0 - x);
    w = x1 - x0;
    rgb &= 0xFFFFFFu;
#if defined(__AVX2__)
    const __m256i mask = _mm256_set1_epi32(0xFFFFFF), fill = _mm256_set1_epi32((int)rgb);
#elif defined(__SSE2__)
    const __m128i mask = _mm_set1_epi32(0xFFFFFF), fill = _mm_set1_epi32((int)rgb);
#endif
    for (int r = y0; r < y1; r++) {
        uint32_t *to = drawing_surface->pixels + (size_t)r * drawing_surface->width + x0;
        const uint32_t *from = px ? px + (size_t)(r - y0) * (size_t)stride : NULL;
        int c = 0;
#if defined(__AVX2__)
        for (; c + 8 <= w; c += 8) {
            __m256i v = from ? _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(from + c)), mask) : fill;
            _mm256_storeu_si256((__m256i *)(to + c), v);
        }
#elif defined(__SSE2__)
        for (; c + 4 <= w; c += 4) {
            __m128i v = from ? _mm_and_si128(_mm_loadu_si128((const __m128i *)(from + c)), mask) : fill;
            _mm_storeu_si128((__m128i *)(to + c), v);
        }
#endif
        for (; c < w; c++) to[c] = from ? from[c] & 0xFFFFFFu : rgb;
    }
}

void screen_blit(int x, int y, int w, int h, const uint32_t *px, int stride)
{
    if (px && stride >= w) paint_pixels(x, y, w, h, px, stride, 0);
}

void screen_fill_px(int x, int y, int w, int h, uint32_t rgb)
{
#ifdef CONFIG_TTY
    if (tty_mode() == TTY_MODE_CELL) {
        /* Cell terminals support a full-canvas clear via the pixel API. */
        if (x <= 0 && y <= 0 && (int64_t)x + w >= drawing_surface->cols && (int64_t)y + h >= drawing_surface->rows)
            tty_cell_fill(0, 0, drawing_surface->cols, drawing_surface->rows, rgb);
        return;
    }
#endif
    paint_pixels(x, y, w, h, NULL, 0, rgb);
}

int screen_render_node_for(const char *selector, char *path, size_t size)
{
    if (!path || size == 0 || window_mode || tty_mode() || view.on) return -1; /* these scan out no dma-buf */
    if (card < 0) {
        int kind = drm_selector(selector);
        if (kind < 0) return -1;
        struct screen_card_info cards[8];
        int count = screen_list_cards(cards, 8), is_auto = kind == 0;
        /* A card driving a screen first. Without an explicit selector no other:
         * opening an idle GPU's render node would wake it. */
        for (int driving = 1; driving >= is_auto; driving--) {
            for (int i = 0; i < count; i++) {
                char drm_dir[PATH_MAX];
                if ((cards[i].connected_outputs > 0) != driving || (!is_auto && !drm_card_info_matches(&cards[i], selector))) continue;
                if (snprintf(drm_dir, sizeof drm_dir, "%s/%s/device/drm", SCREEN_SYSFS_DRM, cards[i].name) < (int)sizeof drm_dir &&
                    drm_render_node_in_dir(drm_dir, path, size) == 0) return 0;
            }
        }
        return -1;
    }
    /* PRIME can import only on the scanout device; no cross-device fallback. */
    struct stat st;
    if (fstat(card, &st) < 0) return -1;
    dev_t dev = st.st_rdev;
    char sysdev[64], link[128];
    snprintf(sysdev, sizeof sysdev, "/sys/dev/char/%u:%u", (unsigned)major(dev), (unsigned)minor(dev));
    int kind = drm_selector(selector);
    if (kind != 0) {
        char name[16], matched[64];
        if (!drm_readlink_base(sysdev, name, sizeof name) || !screen_card_matches(name, selector)) {
            if (kind < 0 || screen_select_card_path(selector, matched, sizeof matched) == 0)
                return -1;
            say("screen: %s matched no DRM card; using the scanout's render node", selector);
        }
    }
    /* No render node (simpledrm) or no PRIME import (cached per device number): no hardware path. */
    static dev_t prime_dev;
    static int prime_ok = -1;
    if (prime_ok < 0 || dev != prime_dev) {
        struct drm_get_cap cap = { .capability = DRM_CAP_PRIME };
        prime_ok = ioctl(card, DRM_IOCTL_GET_CAP, &cap) == 0 && (cap.value & DRM_PRIME_CAP_IMPORT);
        prime_dev = dev;
    }
    if (!prime_ok) return -1;
    snprintf(link, sizeof link, "%s/device/drm", sysdev);
    return drm_render_node_in_dir(link, path, size);
}

static struct output *single_flip_output(void)
{
    return (card < 0 || noutputs != 1 || lent || window_mode || tty_mode() || view.on || extended) ? NULL : &outputs[0];
}

int screen_flip_fd(void)
{
    struct output *o = single_flip_output();
    return o && (o->pending.kind != FLIP_NONE) ? card : -1;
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
                struct pending_flip flip = o->pending;
                if (flip.kind != FLIP_NONE && (vb.user_data == 0 || vb.user_data == flip.fb_id)) {
                    if (flip.kind == FLIP_PRIME) {
                        o->pending = (struct pending_flip){0};
                        uint32_t prev = o->dmabuf_fb_id; o->dmabuf_fb_id = flip.fb_id; retire_dmabuf_fb(o, prev);
                    } else (void)finish_dumb_flip(o, FLIP_EVENT);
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
    if (!o || o->pending.kind == FLIP_NONE || screen_flip_complete() > 0) return;
    if (o->pending.kind == FLIP_DUMB) (void)finish_dumb_flip(o, FLIP_SETTLE);
    else o->pending = (struct pending_flip){0};
}

static struct output *flip_prepare_output(int valid, uint32_t w, uint32_t h, int need_dumb)
{
    if (!valid || window_mode || tty_mode() || extended) { errno = EINVAL; return NULL; }
    if (view.on) { errno = ENOTSUP; return NULL; } /* no flips: the caller draws on the canvas */
    struct output *o = single_flip_output();
    if (!o) { errno = EAGAIN; return NULL; }
    /* Zero-copy PRIME dma-buf scanout is only used when transform == 0 (DRM
     * primary-plane rotation is not universally supported and is never assumed
     * here); turned outputs refuse dma-buf so extdisplay falls back to the CPU
     * copy path which rotates into the dumb buffer. */
    if (!need_dumb && (o->transform != 0 || o->mode.hdisplay != w || o->mode.vdisplay != h)) {
        errno = o->transform != 0 ? ENOTSUP : EINVAL;
        return NULL;
    }
    if (need_dumb && (o->map == NULL || o->fb_id == 0)) { errno = ENOTSUP; return NULL; }
    if (o->pending.kind != FLIP_NONE) (void)screen_flip_complete();
    if (o->pending.kind != FLIP_NONE) { errno = EBUSY; return NULL; }
    return o;
}

static int submit_page_flip(struct output *o, enum flip_kind kind, uint32_t fb_id, int *broken, const char *label)
{
    if (*broken) return 0;
    struct drm_mode_crtc_page_flip flip = { .crtc_id = o->crtc_id, .fb_id = fb_id,
        .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = fb_id };
    if (ioctl(card, DRM_IOCTL_MODE_PAGE_FLIP, &flip) == 0) {
        o->pending = (struct pending_flip){ kind, fb_id };
        return 1;
    }
    int flip_err = errno;
    if (flip_err == EBUSY || flip_err == EACCES || flip_err == EPERM) { errno = flip_err; return -1; }
    if (kind == FLIP_DUMB || o->dmabuf_fb_id != 0) {
        *broken = 1;
        say("screen: %s (%s); using synchronous SETCRTC", label, strerror(flip_err));
    }
    return 0;
}

int screen_present_dmabuf_planes(const struct screen_dmabuf_planes *p, uint32_t w, uint32_t h)
{
    int use_cache = p && p->generation != 0 && p->slot < SCREEN_DMABUF_SLOTS;
    int valid = p && p->num_planes <= SCREEN_DMABUF_MAX_PLANES &&
                (p->generation ? use_cache : p->num_planes > 0);
    struct output *o = flip_prepare_output(valid, w, h, 0);
    if (!o) return -1;
    uint32_t fb_id = 0;
    if (use_cache && p->num_planes == 0) {
        if (o->dmabuf_cache_gen != p->generation || o->dmabuf_cache_fb[p->slot] == 0) { errno = ENOENT; return -1; }
        fb_id = o->dmabuf_cache_fb[p->slot];
    } else {
        struct drm_mode_fb_cmd2 fb = { .width = w, .height = h, .pixel_format = p->fourcc };
        uint32_t unique_handles[SCREEN_DMABUF_MAX_PLANES] = { 0 };
        uint32_t nunique = 0;
        int use_modifiers = 0, added = -1;
        for (uint32_t i = 0; i < p->num_planes; i++) {
            if (p->fds[i] < 0) { errno = EINVAL; goto fail_handles; }
            /* Deduplicate imports when multiple planes share the same dmabuf fd. */
            uint32_t hnd = 0;
            for (uint32_t k = 0; k < i; k++) if (p->fds[k] == p->fds[i]) { hnd = fb.handles[k]; break; }
            if (hnd == 0) {
                struct drm_prime_handle prime = { .fd = (uint32_t)p->fds[i] };
                if (ioctl(card, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) goto fail_handles;
                hnd = prime.handle;
                int seen = 0;
                for (uint32_t u = 0; u < nunique; u++) if (unique_handles[u] == hnd) { seen = 1; break; }
                if (!seen) unique_handles[nunique++] = hnd;
            }
            fb.handles[i] = hnd;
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

    /* Keep the previous FB until the non-blocking flip completes. */
    int flipped = !o->shown ? 0 : submit_page_flip(o, FLIP_PRIME, fb_id, &o->dmabuf_flip_broken, "DRM page flip refused");
    if (flipped < 0) { int err = errno; retire_dmabuf_fb(o, fb_id); errno = err; return -1; }
    if (!flipped) {
        if (set_crtc_fb(card, o, fb_id) < 0) {
            int set_err = errno;
            if (use_cache && o->dmabuf_cache_fb[p->slot] == fb_id) o->dmabuf_cache_fb[p->slot] = 0;
            retire_dmabuf_fb(o, fb_id);
            errno = set_err;
            return -1;
        }
        uint32_t prev = o->dmabuf_fb_id; o->dmabuf_fb_id = fb_id; retire_dmabuf_fb(o, prev);
    }
    drawing_surface->bar.valid = 0; drawing_surface->presented_valid = 0; drawing_surface->dirty.x2 = drawing_surface->dirty.x1;
    return o->pending.kind == FLIP_PRIME;
}

/* Tear-free double-buffered CPU presentation for single-output mirrored mode.
 * Writes directly into the inactive back dumb buffer and flips via
 * DRM_IOCTL_MODE_PAGE_FLIP + DRM_MODE_PAGE_FLIP_EVENT, bypassing shadow,
 * present_diff, and present_commit. Never writes into the scanned-out front. */
int screen_present_shm_flip(const uint32_t *pixels, uint32_t w, uint32_t h)
{
    struct output *o = flip_prepare_output(pixels && w > 0 && h > 0, w, h, 1);
    if (!o) return -1;
    if (!o->back.map || !o->back.fb_id) {
        dumb_destroy(card, &o->back);
        o->shm_flip_broken = 0;
        if (dumb_create(card, o->mode.hdisplay, o->mode.vdisplay, &o->back, 1) != NULL) return -1;
    }
    struct drm_clip_rect clip = copy_picture(scanout(&o->back), o->back.pitch,
        o->mode.hdisplay, o->mode.vdisplay, pixels, w, h, (struct drm_clip_rect){ 0, 0, (unsigned short)w, (unsigned short)h }, o->transform);
    if (clip.x1 < clip.x2 && clip.y1 < clip.y2) dirty_fb(o->back.fb_id, &clip, 1);
    int leaving_dmabuf = has_any_dmabuf_fb(o);
    if (!leaving_dmabuf && o->shown) { /* from another program's picture, perhaps of another format, it is no flip */
        int flipped = submit_page_flip(o, FLIP_DUMB, o->back.fb_id, &o->shm_flip_broken, "SHM DRM page flip refused");
        if (flipped < 0) return -1;
    }
    if (o->pending.kind != FLIP_DUMB) {
        if (finish_dumb_flip(o, FLIP_SET_BACK) < 0) return -1;
        if (leaving_dmabuf) clear_dmabuf_fbs(card, o, 0);
    }
    if (pixels != drawing_surface->pixels) drawing_surface->bar.valid = 0;
    drawing_surface->presented_valid = 0; drawing_surface->dirty.x2 = drawing_surface->dirty.x1;
    return o->pending.kind == FLIP_DUMB;
}

void screen_cells(int *w, int *h, int *t) { *w = (int)drawing_surface->glyph_w; *h = (int)drawing_surface->glyph_h; *t = (int)drawing_surface->top; }

void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    struct output_surface *c = drawing_surface;
#ifdef CONFIG_TTY
    if (tty_mode() == TTY_MODE_CELL) { tty_cell_text(col, row, s, fg, bg); return; }
#endif
    if (c->pixels == NULL || row < 0 || row >= c->rows || s == NULL) return;
    uint32_t y = c->top + (uint32_t)row * c->glyph_h, h = (uint32_t)usable_height(c);
    if (y > h || c->glyph_h > h - y) return;
    uint32_t fg_rgb = fg & 0xFFFFFFu, bg_rgb = bg & 0xFFFFFFu;
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s);
    int span_start = -1, span_end = -1;
    for (; p < end && col < c->cols; col++) {
        uint32_t cp = base_utf8_decode(&p, end);
        int cells = screen_char_cells(cp);
        if (cells == 0) { col--; continue; } /* no space for a combining mark or format character */
        if (col < 0) { col += cells - 1; continue; }
        if (cells > c->cols - col) continue;
        if (span_start < 0) span_start = col;
        uint32_t plain = cp, x = (uint32_t)col * c->glyph_w;
        if (cp == 0x2018 || cp == 0x2019) plain = '\'';
        else if (cp == 0x201C || cp == 0x201D) plain = '"';
        else if (cp >= 0x2010 && cp <= 0x2015) plain = '-';
        else if (cp == 0x00A0) plain = ' ';
        int gh = (int)c->glyph_h, gw = (int)c->glyph_w;
        struct psf_cell cell = { .x = (int)x, .y = (int)y, .w = gw, .h = gh, .cells = cells, .mag = (int)c->glyph_mag,
            .cp = cp, .plain = plain, .fg = fg_rgb, .bg = bg_rgb, .ft_px = gh > 2 ? gh - 2 : gh,
            .narrow_fallback = 1, .trim_left = 1, .descender_divisor = 5 };
        struct psf_rect r = psf_draw_cell(c->pixels, (int)c->width,
            (struct psf_rect){ 0, row > 0 ? (int)c->bar_h : 0, (int)c->width, (int)h }, &c->psf, &cell);
        if (r.x0 != r.x1) {
            if (r.y0 < (int)c->bar_h) c->bar.valid = 0;
            if (r.x0 < (int)x || r.x1 > (int)x + cells * gw || r.y0 < (int)y || r.y1 > (int)y + gh)
                touch(r.x0, r.y0, r.x1, r.y1);
        }
        col += cells - 1;
        span_end = col + 1;
    }
    if (span_end > span_start) {
        if (y < c->bar_h) c->bar.valid = 0;
        touch((uint32_t)span_start * c->glyph_w, y, (uint32_t)span_end * c->glyph_w, y + c->glyph_h);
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

void screen_pixels(int *w, int *h) { *w = (int)drawing_surface->width; *h = usable_height(drawing_surface); }

void screen_cell_at(int x, int y, int *col, int *row) { screen_output_cell_at(-1, x, y, col, row); }

void screen_bar(const char *title, const char *ime)
{
#ifdef CONFIG_TTY
    if (tty_mode() == TTY_MODE_CELL) { tty_cell_bar(title, ime); return; }
#endif
    if (drawing_surface->pixels == NULL || drawing_surface->height < drawing_surface->bar_h || window_mode) return; /* a window: the desktop's bar shows all this */
    if (!tty_mode() && card >= 0 && !lent) {
        if (!direct_audio_held) { direct_audio_held = 1; if (base_audio_set_persistent) base_audio_set_persistent(1); }
        direct_bar_tick = base_wall_period(5, NULL);
    }
    bar_show(-1, title ? title : "", ime);
}

double screen_scale(void) { return drawing_surface->scale > 0 ? drawing_surface->scale : 1.0; }

int screen_mode_millihz(void)
{
    int i = window_mode || tty_mode() ? -1 : screen_output_current();
    return i >= 0 && (uint32_t)i < noutputs ? monitor_mode_millihz(&outputs[i].mode) : 0;
}

/*
 * Direct KMS on-screen keyboard overlay (base/osk.c).
 * Active only in direct framebuffer mode (never in Wayland windows or TTY).
 */
static int direct_osk_init(void)
{
    if (!osk_init) return 0;
    if (direct_osk_ready) return 1;
    direct_osk_ready = 1;
    osk_init(&direct_osk, 1);
    (void)osk_load_rc(&direct_osk, NULL);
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

/* The same strip supplies reserved space, painted pixels, and input coordinates. */
static int direct_osk_strip(const struct output_surface *c)
{
    if (!direct_osk_ready || direct_osk.vis == OSK_HIDDEN || window_mode || tty_mode() ||
        !c->width || !c->height || c != direct_canvas(selected_output >= 0 ? selected_output : 0)) return 0;
    int h = (int)c->height, min_app = base_clamp((int)(c->bar_h + c->glyph_h), 1, h);
    return base_clamp(osk_height(&direct_osk, (int)c->width, h, scale120(c->scale)),
                      0, direct_osk.dock ? h - min_app : h);
}

/* Reflow only at visibility, mode or output transitions, not on every frame. */
static int direct_osk_reflow(void)
{
    if (!direct_osk_ready) return 0;
    struct output_surface *target = direct_canvas(selected_output >= 0 ? selected_output : 0);
    int kh = direct_osk_strip(target), changed = 0;
    if (kh) osk_set_size(&direct_osk, (int)target->width, kh, scale120(target->scale));
    for (struct output_surface *c = &mirrored; c; c = c == &mirrored ? surfaces : c->next) {
        int reserve = c == target && direct_osk.dock ? kh : 0;
        if (c->reserved_h == reserve) continue;
        int old_y = usable_height(c);
        c->reserved_h = reserve;
        int y = usable_height(c);
        layout_rows(c);
        rect_union(&c->dirty, 0, y < old_y ? y : old_y, (int)c->width, (int)c->height, c->width, c->height);
        changed = 1;
    }
    return changed;
}

static void direct_take_screenshot(int out_idx)
{
    if (window_mode || tty_mode() || direct_cc_is_locked || !base_screenshot_save_rgb) return;
    struct output_surface *c = direct_canvas(out_idx);
    /* A docked strip has not been painted by the app in its current layout.
     * Capture the usable area; a floating keyboard never changes the shadow. */
    if (c->pixels && c->width && c->height) {
        uint32_t h = (uint32_t)usable_height(c);
        char saved[PATH_MAX] = "";
        if (base_screenshot_save_rgb(NULL, c->pixels, c->width, c->width, h, saved, sizeof saved) == 0) {
            if (base_screenshot_copy_rgb && base_screenshot_copy_rgb(c->pixels, c->width, c->width, h) < 0)
                say("screen: cannot copy screenshot: %s", strerror(errno));
            say("screen: saved screenshot %s", saved);
        } else {
            say("screen: cannot save screenshot: %s", strerror(errno));
        }
    }
    if (direct_osk_ready && direct_osk.vis != OSK_HIDDEN) screen_osk_set(OSK_HIDDEN);
}

static void direct_osk_emit(const struct osk_event *ev, void *arg)
{
    (void)arg;
    if (!ev) return;
    if (ev->kind == OSK_EV_KEY) {
        if (ev->code == KEY_SYSRQ) direct_take_screenshot(selected_output < 0 ? 0 : selected_output);
        else if (keys_inject) keys_inject(ev->key, (int)ev->mods, NULL);
    } else if (ev->kind == OSK_EV_TEXT) {
        if (keys_inject) keys_inject(0, (int)ev->mods, ev->text);
    } else if (ev->kind == OSK_EV_ACTION) {
        int key = osk_action_to_syskey(ev->action);
        if (key) {
            if (direct_cc_is_locked) return;
            if (key == K_BRI_DOWN || key == K_BRI_UP) {
                if (base_brightness_key) base_brightness_key(key, NULL, 0);
            } else if (base_audio_key) base_audio_key(key, NULL, 0);
            screen_bar_poll_dispatch(NULL, 0, 1);
            return;
        }
        switch (ev->action) {
        case OSK_ACT_IME_TOGGLE:
            if (direct_cc_is_locked) return;
            if (keys_inject) keys_inject(K_CTRL_SPACE, 0, NULL);
            break;
        case OSK_ACT_HOME: case OSK_ACT_LOCK:
            if (direct_cc_is_locked) return;
            direct_send_cmd(ev->action == OSK_ACT_HOME ? "home" : "lock",
                            ev->action == OSK_ACT_HOME ? K_ACT_HOME : K_ACT_LOCK);
            break;
        case OSK_ACT_DOCK_TOGGLE: /* osk.c has already changed the mode. */
        case OSK_ACT_VIS_CHANGED:
            if (panel_set_osk_state) panel_set_osk_state((int)direct_osk.vis);
            if (direct_osk.vis == OSK_HIDDEN) { free(overlays[DIRECT_OSK].under); overlays[DIRECT_OSK] = (struct direct_overlay){ 0 }; }
            { int resized = direct_osk_reflow(); direct_bar_refresh(0); if (keys_inject) keys_inject(resized ? K_SHOWN : K_REPAINT, 0, NULL); }
            break;
        default:
            break;
        }
    }
}

int screen_osk_height(void)
{
    return direct_osk_strip(direct_canvas(selected_output < 0 ? 0 : selected_output));
}

void screen_osk_set(int state)
{
    if (window_mode || tty_mode() || !direct_osk_init()) return;
    if (!drawing_surface->pixels && (!extended || !noutputs)) return;
    if (osk_set_visibility(&direct_osk, state <= OSK_HIDDEN ? OSK_VIS_HIDE :
                                       state == OSK_BAR ? OSK_VIS_COLLAPSE : OSK_VIS_EXPAND)) {
        if (panel_set_osk_state) panel_set_osk_state((int)direct_osk.vis);
        if (direct_osk.vis == OSK_HIDDEN) { free(overlays[DIRECT_OSK].under); overlays[DIRECT_OSK] = (struct direct_overlay){ 0 }; }
        int resized = direct_osk_reflow();
        direct_bar_refresh(0);
        if (keys_inject) keys_inject(resized ? K_SHOWN : K_REPAINT, 0, NULL);
    }
    screen_flush();
}

void screen_osk_toggle(void)
{
    if (window_mode || tty_mode() || !direct_osk_init()) return;
    screen_osk_set(direct_osk.vis == OSK_HIDDEN ? OSK_FULL : OSK_HIDDEN);
}

/*
 * Direct KMS Control Center overlay (base/control-center.c).
 * Active only in direct framebuffer mode (never in Wayland windows, TTY, or lock screen).
 * Rendered non-destructively in screen_flush() by saving the pixels beneath it and
 * restoring them immediately after scanout upload so shadow never retains overlay pixels.
 */
static void direct_cc_on_action(enum cc_action act, void *arg);

static void direct_cc_refresh(void)
{
    int have_ctl = control_fd() >= 0;
    const struct cc_host host = {
        .can_lock = have_ctl && !direct_cc_is_locked,
        .can_home = have_ctl && !direct_cc_is_home && !direct_cc_is_locked,
        .can_overview = 0,
        .can_screenshot = !direct_cc_is_locked && base_screenshot_save_rgb != NULL,
        .can_tools = have_ctl && !direct_cc_is_locked,
        .osk_open = direct_osk_ready && direct_osk.vis != OSK_HIDDEN,
        .osk_available = osk_init != NULL,
        .on_action = direct_cc_on_action,
        .arg = NULL,
    };
    cc_refresh(&direct_cc, &host);
    direct_cc_dirty = 1;
}

static void rect_union(struct drm_clip_rect *d, int x0, int y0, int x1, int y1, uint32_t w, uint32_t h)
{
    x0 = base_clamp(x0, 0, (int)w); x1 = base_clamp(x1, 0, (int)w);
    y0 = base_clamp(y0, 0, (int)h); y1 = base_clamp(y1, 0, (int)h);
    if (x0 >= x1 || y0 >= y1) return;
    int empty = d->x1 == d->x2;
    if (empty || x0 < d->x1) d->x1 = (unsigned short)x0;
    if (empty || y0 < d->y1) d->y1 = (unsigned short)y0;
    if (empty || x1 > d->x2) d->x2 = (unsigned short)x1;
    if (empty || y1 > d->y2) d->y2 = (unsigned short)y1;
}

static struct cc_rect direct_cc_geometry(struct output_surface *c)
{
    uint32_t w = c->width, h = (uint32_t)usable_height(c), tbar_h = c->bar_h;
    int s120 = scale120(c->scale), margin = base_scale120(6, (uint32_t)s120);
    if (margin < 4) margin = 4;
    int max_w = (int)w - 2 * margin, max_h = (int)h - (int)tbar_h - 2 * margin;
    if (max_w < 1) max_w = (int)w;
    if (max_h < 1) max_h = (int)h;
    int rw = 0, rh = 0;
    cc_layout_size(&direct_cc, (uint32_t)s120, max_w, max_h, &rw, &rh);
    rw = base_clamp(rw, 0, (int)w);
    rh = base_clamp(rh, 0, (int)h);
    int rx = (int)w - rw - margin, ry = (int)tbar_h + margin;
    if (ry + rh > (int)h) ry = (int)h - rh;
    return (struct cc_rect){ rx > 0 ? rx : 0, ry > 0 ? ry : 0, rw, rh };
}

/* Output idx's bar (-1: the one drawn on) with the status as it is now, for
 * title and ime, or (title NULL) for those it shows; drawn only where it
 * changed. Returns 1 if it was drawn. */
static int bar_show(int idx, const char *title, const char *ime)
{
    struct output_surface *c = direct_canvas(idx);
    struct bar_cache *tbar = &c->bar;
    if (!c->pixels || !c->width || c->height < c->bar_h || (!title && !tbar->valid)) return 0;
    struct panel_snapshot snap;
    char kept_title[sizeof snap.title], kept_ime[sizeof snap.ime], sub[32] = "";
    if (!title) {
        base_copy_z(kept_title, sizeof kept_title, tbar->snap.title);
        base_copy_z(kept_ime, sizeof kept_ime, tbar->snap.ime);
        title = kept_title;
        ime = kept_ime;
    } else { /* the program's own title: what its bars offer (lock mode comes from screen_set_locked) */
        direct_cc_is_home = !strcmp(title, "home") || !strcmp(title, _("home"));
        direct_cc_is_settings = !strcmp(title, "settings") || !strcmp(title, _("settings"));
    }
    if (!direct_cc_is_locked) {
        unsigned long long ram;
        int frozen = panel_containers(NULL, &ram);
        if (frozen) snprintf(sub, sizeof sub, P_("%d frozen", "%d frozen", frozen), frozen); /* TRANSLATORS: status bar: keep short. */
    }
    panel_snapshot_take(&snap, title, sub, ime, !panel_font((int)c->bar_h / 2, 0));
    if (direct_cc_is_locked) snap.locked = 1;
    snap.can_home = snap.can_close = control_fd() >= 0 && !direct_cc_is_home && !direct_cc_is_locked;
    snap.can_cc = !direct_cc_is_locked && cc_paint != NULL;
    snap.cc_open = direct_cc_open;
    if (tbar->valid && !memcmp(&tbar->snap, &snap, sizeof snap)) /* a new size ends valid (layout) */
        return 0;
    /* What the program itself shows of tablet mode changes with the bar. */
    if (title == kept_title && snap.tablet_on != tbar->snap.tablet_on && keys_inject) keys_inject(K_REPAINT, 0, NULL);
    tbar->snap = snap;
    panel_snapshot_draw(&snap, c->pixels, (int)c->width, (int)c->bar_h, (int)c->width, 0, &tbar->layout);
    tbar->valid = 1;
    rect_union(&c->dirty, 0, 0, (int)c->width, (int)c->bar_h, c->width, c->height);
    return 1;
}

/* Every bar on the screen with the status now, drawn where it changed. */
static void direct_bar_refresh(int flush_now)
{
    int drawn = 0;
    for (int i = 0; i < (extended && noutputs > 0 ? (int)noutputs : 1); i++) drawn |= bar_show(i, NULL, NULL);
    if (flush_now && card >= 0 && noutputs && !lent && !window_mode && !tty_mode() &&
        (drawn || direct_cc_dirty || direct_canvas(direct_cc_output)->overlay_previous[DIRECT_CC].w))
        screen_flush();
}

static void direct_cc_set(int open, int out_idx, int flush)
{
    if (!open) {
        int was_open = direct_cc_open;
        direct_cc_open = direct_cc_dirty = 0;
        direct_cc_slot = -999;
        cc_rect = (struct cc_rect){ 0 };
        direct_cc.sink_open = 0;
        if (direct_cc_ready) cc_pointer(&direct_cc, CC_POINTER_CANCEL, 0, 0);
        free(overlays[DIRECT_CC].under);
        overlays[DIRECT_CC] = (struct direct_overlay){ 0 };
        if (was_open && flush) direct_bar_refresh(1);
        direct_cc_output = 0;
        return;
    }
    if (window_mode || tty_mode() || direct_cc_is_locked || !cc_init) return;
    if (!direct_cc_ready) { cc_init(&direct_cc); direct_cc_ready = 1; }
    direct_cc_output = (extended && out_idx >= 0 && (uint32_t)out_idx < noutputs) ? out_idx : 0;
    direct_cc_refresh();
    direct_cc_open = 1;
    direct_cc_slot = -999;
    direct_bar_refresh(0);
    if (card >= 0 && noutputs && !lent) { screen_flush(); return; }
    struct output_surface *c = direct_canvas(direct_cc_output);
    if (!c->width || !c->height) return;
    struct cc_rect r = cc_rect = direct_cc_geometry(c);
    if (r.w > 0 && r.h > 0)
        cc_paint(&direct_cc, NULL, (int)c->width, (int)c->height, (int)c->width, r.x, r.y, r.w, r.h, (uint32_t)scale120(c->scale));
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
    if (direct_cc_open) direct_cc_set(0, 0, 1);
    const char *msg[] = { direct_cc_is_home ? "open" : "call", p->binary, page ? arg : p->argument, NULL };
    control_send_fields(control_fd(), msg);
    return 1;
}

static void direct_cc_on_action(enum cc_action act, void *arg)
{
    (void)arg;
    switch (act) {
    case CC_ACT_CHANGED: direct_bar_refresh(0); direct_cc_dirty = 1; return;
    case CC_ACT_RELOAD_INIT: if (getpid() != 1 && !direct_cc_is_locked) (void)kill(1, SIGHUP); return;
    case CC_ACT_TABLET_TOGGLE:
    case CC_ACT_AWAKE_TOGGLE:
        if (!direct_cc_is_locked && cc_toggle_control(&direct_cc, act, control_fd())) {
            direct_bar_refresh(0);
            direct_cc_dirty = 1;
        }
        return;
    case CC_ACT_NONE: case CC_ACT_OVERVIEW: return;
    default: break;
    }
    if (act < CC_ACT_CLOSE || act > CC_ACT_TOOL_EDIT) return;
    int out_idx = direct_cc_output;
    direct_cc_set(0, 0, 1);
    const char *program, *page;
    if (act == CC_ACT_SCREENSHOT) direct_take_screenshot(out_idx);
    else if ((act != CC_ACT_TOOL_SETTINGS || !direct_cc_is_settings) && cc_action_native(act, &program, &page))
        direct_open(PANEL_BLOCK_NONE, program, page);
    else if (act == CC_ACT_OSK_TOGGLE) screen_osk_toggle();
    else if (act == CC_ACT_LOCK || act == CC_ACT_HOME)
        direct_send_cmd(act == CC_ACT_LOCK ? "lock" : "home", act == CC_ACT_LOCK ? K_ACT_LOCK : K_ACT_HOME);
}

/* A bar on the screen, as screen_bar_poll_prepare last found: its events are read. */
static int direct_bar_shown;

int screen_bar_poll_prepare(struct pollfd *fds, int max, int *timeout_ms)
{
    *timeout_ms = -1;
    direct_poll_status_n = -1;
    direct_bar_shown = 0;
    for (int i = 0; !window_mode && !tty_mode() && card >= 0 && !lent && i < (extended ? (int)noutputs : !!noutputs); i++) {
        struct output_surface *c = direct_canvas(i);
        direct_bar_shown |= c->bar.valid && c->pixels && c->height >= c->bar_h;
    }
    if (direct_audio_held != direct_bar_shown) { direct_audio_held = direct_bar_shown; if (base_audio_set_persistent) base_audio_set_persistent(direct_bar_shown); }
    if (!direct_bar_shown) return 0;
    int n = 0, st_ms = -1;
    if (base_status_poll_prepare && max > 0) {
        n = base_status_poll_prepare(fds, max > BASE_STATUS_POLL_MAX ? BASE_STATUS_POLL_MAX : max, &st_ms);
        direct_poll_status_n = n;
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
        changed = BASE_STATUS_CHANGED;
    } else {
        if (base_status_poll_dispatch && direct_poll_status_n >= 0) {
            int sn = direct_poll_status_n < n ? direct_poll_status_n : n;
            direct_poll_status_n = -1;
            changed |= base_status_poll_dispatch(fds, sn, polled, active);
        }
    }
    if (!active) return;
    long long cur = base_wall_period(5, NULL);
    if (cur != direct_bar_tick) { direct_bar_tick = cur; changed |= BASE_STATUS_CHANGED; }
    if (!(changed & (BASE_STATUS_CHANGED | BASE_STATUS_TABLET | BASE_STATUS_AWAKE))) return;
    if (direct_cc_open) direct_cc_refresh();
    direct_bar_refresh(1);
}

int screen_cc_key(int key)
{
    if (window_mode || tty_mode()) return 0;
    if (direct_cc_open) {
        if (key == 27 || key == K_ACT_CC) {
            direct_cc_set(0, 0, 1);
            return 1;
        }
        if (key == K_SHOWN || key == K_REPAINT || key == K_POINTER) return 0;
        int mods = keys_modifiers ? keys_modifiers() : 0;
        int is_quit = key == K_CLOSE ||
                      (key_action ? key_action(key, mods) == ACT_QUIT : key == ('q' & 0x1F));
        if (is_quit || (key_action_is_system && key_action_is_system(key))) {
            direct_cc_set(0, 0, 1);
            return 0;
        }
        return 1;
    }
    if (key == K_ACT_CC) {
        if (drawing_surface->bar.valid) direct_cc_set(1, 0, 0);
        return 1;
    }
    if (key == K_ACT_OSK) {
        char policy[32] = "";
        (void)rc_get("osk", policy, sizeof policy);
        if (strcmp(policy, "off")) {
            if (direct_osk_ready && direct_osk.vis != OSK_HIDDEN) {
                direct_osk.nav_active = 0;
                screen_osk_set(OSK_HIDDEN);
            } else if (direct_osk_init()) {
                direct_osk.nav_active = 1;
                direct_osk.nav_row = 1;
                direct_osk.nav_col = 4;
                screen_osk_set(OSK_FULL);
            }
        }
        return 1;
    }
    if (direct_osk_ready && direct_osk.vis == OSK_FULL && direct_osk.nav_active &&
        osk_nav(&direct_osk, key, direct_osk_emit, NULL)) {
        if (direct_osk.dirty) screen_flush();
        return 1;
    }
    return 0;
}

int screen_osk_pointer(enum screen_osk_ev ev, int slot, int x, int y)
{
    if (window_mode || tty_mode()) return 0;
    if (direct_cc_open && ev != SCREEN_OSK_HOVER && (ev == SCREEN_OSK_CANCEL || slot == direct_cc_slot)) {
        int changed = 0;
        switch (ev) {
        case SCREEN_OSK_CANCEL:
            direct_cc_slot = -999;
            changed = cc_pointer(&direct_cc, CC_POINTER_CANCEL, 0, 0);
            break;
        case SCREEN_OSK_MOVE: {
            int clx = x, cly = y;
            if (extended && noutputs) {
                uint32_t out = (uint32_t)direct_cc_output;
                const struct output *o = &outputs[out < noutputs ? out : 0];
                if (o->surface) output_local(o, x, y, o->surface->width, o->surface->height, &clx, &cly);
            }
            changed = cc_pointer(&direct_cc, CC_POINTER_DRAG, clx - cc_rect.x, cly - cc_rect.y) && direct_cc_open;
            break;
        }
        case SCREEN_OSK_UP:
            direct_cc_slot = -999;
            (void)cc_pointer(&direct_cc, CC_POINTER_RELEASE, 0, 0);
            return 1;
        default: break;
        }
        if (changed) { direct_cc_dirty = 1; screen_flush(); }
        if (ev == SCREEN_OSK_MOVE) return 1;
    }

    int target = extended && noutputs > 0 && selected_output >= 0 && (uint32_t)selected_output < noutputs ? selected_output : 0;
    int lx = x, ly = y, at = target;
    int is_click = ev == SCREEN_OSK_DOWN || ev == SCREEN_OSK_MIDDLE;
    if (extended && noutputs > 0) {
        if (is_click || ev == SCREEN_OSK_HOVER) {
            at = screen_output_at(x, y, &lx, &ly);
        } else {
            const struct output *o = &outputs[target];
            if (o->surface) output_local(o, x, y, o->surface->width, o->surface->height, &lx, &ly);
        }
    }
    struct output_surface *c = direct_canvas(at);
    int cc_hit = direct_cc_open && at == direct_cc_output && lx >= cc_rect.x && lx < cc_rect.x + cc_rect.w &&
                 ly >= cc_rect.y && ly < cc_rect.y + cc_rect.h;
    if (ev == SCREEN_OSK_HOVER) {
        if (direct_cc_open && cc_pointer(&direct_cc, CC_POINTER_HOVER, cc_hit ? lx - cc_rect.x : -1,
                                        cc_hit ? ly - cc_rect.y : -1)) {
            direct_cc_dirty = 1;
            if (card >= 0 && noutputs && !lent) screen_flush();
        }
        return cc_hit || (at == target && c->reserved_h && ly >= usable_height(c) && ly < (int)c->height);
    }
    if (at < 0) {
        if (ev == SCREEN_OSK_DOWN && direct_cc_open) { direct_cc_set(0, 0, 1); return 1; }
        return 0;
    }
    struct bar_cache *tbar = &c->bar;
    if (is_click && ly >= 0 && ly < (int)c->bar_h && tbar->valid) {
        const struct panel_layout *pl = &tbar->layout;
        for (int i = 0; i < pl->nhits; i++) {
            if (lx < pl->hits[i].x0 || lx >= pl->hits[i].x1) continue;
            enum panel_block id = pl->hits[i].id;
            if (ev == SCREEN_OSK_MIDDLE)
                return id == PANEL_BLOCK_VOLUME ? direct_open(PANEL_BLOCK_VOLUME, NULL, NULL) : 0;
            if (id == PANEL_BLOCK_CC || id == PANEL_BLOCK_VOLUME) {
                if (!direct_cc_is_locked && cc_init) {
                    direct_cc_set(!direct_cc_open, at, 1);
                    return 1;
                }
            } else if (id == PANEL_BLOCK_HOME || (id == PANEL_BLOCK_LOCACHY && tbar->snap.can_home) ||
                       id == PANEL_BLOCK_CLOSE || id == PANEL_BLOCK_OSK) {
                if (direct_cc_open) direct_cc_set(0, 0, 1);
                if (id == PANEL_BLOCK_OSK) screen_osk_toggle();
                else if (id != PANEL_BLOCK_CLOSE) direct_send_cmd("home", K_ACT_HOME);
                else if (keys_inject) keys_inject(K_CLOSE, 0, NULL);
                return 1;
            } else if (id == PANEL_BLOCK_TABLET) {
                direct_cc_on_action(CC_ACT_TABLET_TOGGLE, NULL);
                return 1;
            } else if (id == PANEL_BLOCK_ROTATE) {
                int on;
                if (!cc_rotation || !cc_rotation(tbar->snap.tablet_on, &on, 1)) return 0;
                direct_bar_refresh(1);
                return 1;
            } else if (direct_open(id, NULL, NULL)) {
                return 1;
            }
        }
    }
    if (ev == SCREEN_OSK_MIDDLE) return c->reserved_h && ly >= usable_height(c) && ly < (int)c->height;
    if (ev == SCREEN_OSK_DOWN && direct_cc_open) {
        if (cc_hit) {
            direct_cc_slot = slot;
            (void)cc_pointer(&direct_cc, CC_POINTER_PRESS, lx - cc_rect.x, ly - cc_rect.y);
            if (direct_cc_dirty && direct_cc_open) screen_flush();
            return 1;
        }
        direct_cc_set(0, 0, 1);
        if (!c->reserved_h || ly < usable_height(c) || ly >= (int)c->height) return 1;
    }
    int kh = direct_osk_strip(c);
    if (!kh) return 0;
    int y0 = (int)c->height - kh, changed;
    if (ev == SCREEN_OSK_CANCEL) {
        changed = osk_touch(&direct_osk, OSK_TOUCH_CANCEL, 0, 0, 0, 0, NULL, NULL);
    } else {
        enum osk_touch_ev phase;
        if (ev == SCREEN_OSK_DOWN) {
            if (lx < 0 || lx >= (int)c->width || ly < y0 || ly >= (int)c->height) return 0;
            phase = OSK_TOUCH_DOWN;
        } else if (ev == SCREEN_OSK_MOVE || ev == SCREEN_OSK_UP) {
            if (!osk_has_slot(&direct_osk, slot)) return 0;
            phase = ev == SCREEN_OSK_MOVE ? OSK_TOUCH_MOVE : OSK_TOUCH_UP;
        } else return 0;
        changed = osk_touch(&direct_osk, phase, slot, lx, ly - y0, base_monotonic_ms(), direct_osk_emit, NULL);
    }
    if (changed || direct_osk.dirty) {
        direct_osk.dirty = 1;
        screen_flush();
    }
    return 1;
}

int screen_osk_tick_ms(void)
{
    if (window_mode || tty_mode() || !direct_osk_ready || direct_osk.vis == OSK_HIDDEN) return -1;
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
 * planes). Where a driver has none (simpledrm), and on a view's screen, it is
 * blended into that output's scanout and the picture put back under it when it
 * moves. Its image is the cursor theme's (XCURSOR_THEME at XCURSOR_SIZE, as on
 * the shared display; theme_file), times the scale; or a drawn arrow.
 */
#define CURSOR_MAX 128
static int cursor_shape = CURSOR_ARROW, cursor_on, cursor_x, cursor_y;
static uint32_t cursor_image[CURSOR_MAX * CURSOR_MAX]; /* premultiplied ARGB */
static int cursor_w, cursor_h, hot_x, hot_y, cursor_loaded = -1;

static const char *const arrow[] = {
    "X          ", "XX         ", "X.X        ", "X..X       ", "X...X      ", "X....X     ",
    "X.....X    ", "X......X   ", "X.......X  ", "X........X ", "X.....XXXXX", "X..X..X    ",
    "X.X X..X   ", "XX  X..X   ", "X    X..X  ", "     X..X  ", "      XX   ",
};
static const char *const beam[] = {
    "XXX XXX", "X..X..X", "XXX.XXX", "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ",
    "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ", "  X.X  ", "XXX.XXX", "X..X..X", "XXX XXX",
};

/* A theme's file of at most 4 MiB, malloc'd and terminated; only a regular file, without waiting on others. */
static char *cursor_read(const char *path, size_t *size)
{
    struct stat st;
    char *buf = NULL;
    ssize_t got = -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= (4 << 20) &&
        (buf = malloc((size_t)st.st_size + 1)) != NULL) got = base_read_regular_fd(fd, buf, (size_t)st.st_size + 1);
    close(fd);
    if (got < 0) { free(buf); return NULL; }
    *size = (size_t)got;
    return buf;
}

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
            char index[PATH_MAX];
            size_t got;
            n = snprintf(index, sizeof index, "%s/%s/index.theme", dir, theme);
            char *body = n > 0 && (size_t)n < sizeof index ? cursor_read(index, &got) : NULL;
            char *save = NULL;
            for (char *line = body ? strtok_r(body, "\n", &save) : NULL;
                 line; line = strtok_r(NULL, "\n", &save)) {
                if (strncmp(line, "Inherits", 8)) continue;
                char *value = line + 8 + strspn(line + 8, " ");
                if (*value != '=') continue;
                char *items = NULL;
                size_t used = 0;
                for (char *item = strtok_r(value + 1, ",; \t\r", &items); item;
                     item = strtok_r(NULL, ",; \t\r", &items)) {
                    size_t len = strlen(item);
                    if (used + (used > 0) + len >= sizeof inherits) break;
                    if (used) inherits[used++] = ':';
                    memcpy(inherits + used, item, len + 1);
                    used += len;
                }
                have_inherits = 1;
                break;
            }
            free(body);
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

static void load_cursor_at(double s)
{
    if (s <= 0) s = 1.0;
    int key = cursor_shape * 1000 + (int)(s * 100);
    if (key == cursor_loaded) return;
    cursor_loaded = key;
    const char *env = getenv("XCURSOR_SIZE"), *theme = getenv("XCURSOR_THEME");
    int base = env ? atoi(env) : 0;
    int want = (int)((base > 0 && base <= 128 ? base : 24) * s + 0.5), text = cursor_shape == CURSOR_TEXT;
    const char *names[2] = { text ? "xterm" : "left_ptr", text ? "text" : "default" };
    for (int ni = 0; ni < 2; ni++) {
        char path[256], visited[CURSOR_THEME_DEPTH * 4][64];
        int nvisited = 0;
        if (!cursor_find(theme && theme[0] ? theme : "default", names[ni], path, sizeof path, visited, &nvisited, 0)) continue;
        size_t size = 0;
        char *buf = cursor_read(path, &size);
        int ok = size >= 16;
        uint32_t h[4], best = 0, best_size = 0, c[9];
        if (ok) memcpy(h, buf, sizeof h);
        if (ok && h[0] == 0x72756358u && h[3] <= 4096 && h[1] + (uint64_t)h[3] * 12 <= (uint64_t)size) {
            for (uint32_t i = 0; i < h[3]; i++) {
                uint32_t toc[3];
                memcpy(toc, buf + h[1] + i * 12, sizeof toc);
                if (toc[0] == 0xFFFD0002u && (!best || llabs((long long)toc[1] - want) < llabs((long long)best_size - want))) {
                    best = toc[2]; best_size = toc[1];
                }
            }
        }
        if (best && best + sizeof c <= (uint64_t)size) {
            memcpy(c, buf + best, sizeof c);
            if (c[4] && c[5] && c[4] <= CURSOR_MAX && c[5] <= CURSOR_MAX && c[6] < c[4] && c[7] < c[5] &&
                (uint64_t)best + c[0] + (uint64_t)c[4] * c[5] * 4 <= (uint64_t)size) {
                cursor_w = (int)c[4]; cursor_h = (int)c[5]; hot_x = (int)c[6]; hot_y = (int)c[7];
                memcpy(cursor_image, buf + best + c[0], (size_t)cursor_w * cursor_h * 4);
                free(buf);
                return;
            }
        }
        free(buf);
    }
    const char *const *rows_of = text ? beam : arrow;
    int n = text ? (int)(sizeof beam / sizeof beam[0]) : (int)(sizeof arrow / sizeof arrow[0]);
    int w = (int)strlen(rows_of[0]), k = (int)(s * 1.4 + 0.5);
    if (k < 1) k = 1;
    if (w * k > CURSOR_MAX || n * k > CURSOR_MAX) k = CURSOR_MAX / (n > w ? n : w);
    cursor_w = w * k; cursor_h = n * k;
    hot_x = text ? cursor_w / 2 : 0; hot_y = text ? cursor_h / 2 : 0;
    for (int y = 0; y < cursor_h; y++)
        for (int x = 0; x < cursor_w; x++) {
            char ch = rows_of[y / k][x / k];
            cursor_image[y * cursor_w + x] = ch == 'X' ? 0xFF000000u : ch == '.' ? 0xFFFFFFFFu : 0;
        }
}

/* The cursor on output o in native buffer pixels: the place and size of its
 * turned image, and the hot spot in that. */
struct cursor_box { int x, y, w, h, hot_x, hot_y; };

static struct cursor_box cursor_place(const struct output *o)
{
    uint32_t pw, ph;
    output_canvas_size(o, &pw, &ph);
    int tx = cursor_x, ty = cursor_y, t = o->transform & 3;
    if (extended) {
        output_local(o, tx, ty, pw, ph, &tx, &ty);
    } else if (drawing_surface->width && drawing_surface->height &&
               (pw != drawing_surface->width || ph != drawing_surface->height)) {
        struct drm_clip_rect fit = fit_rect(drawing_surface->width, drawing_surface->height, pw, ph);
        tx = project_axis(tx, 0, (int)drawing_surface->width, fit.x1, fit.x2 - fit.x1);
        ty = project_axis(ty, 0, (int)drawing_surface->height, fit.y1, fit.y2 - fit.y1);
    }
    struct cursor_box b = { .w = (t & 1) ? cursor_h : cursor_w, .h = (t & 1) ? cursor_w : cursor_h,
                            .hot_x = hot_x, .hot_y = hot_y };
    monitor_transform_pixel(t, 1, (int)pw, (int)ph, &tx, &ty);
    monitor_transform_pixel(t, 1, cursor_w, cursor_h, &b.hot_x, &b.hot_y);
    b.x = tx - b.hot_x;
    b.y = ty - b.hot_y;
    return b;
}

/* Draw (or only take away, draw 0) the cursor in o's scanout, reading
 * background pixels from cached RAM (never WC VRAM) and writing sequentially.
 * Before o shows a picture of ours there is nothing to draw it on: the first
 * one brings it (flush_canvas). */
static void soft_cursor_flush(struct output *o, int draw)
{
    if (!o->soft_cursor || o->map == NULL || !o->shown) return;
    struct drm_clip_rect *r = &o->cursor_at;
    uint32_t dw = o->mode.hdisplay, dh = o->mode.vdisplay;
    uint32_t pw, ph;
    output_canvas_size(o, &pw, &ph);
    struct output_surface *c = direct_canvas((int)(o - outputs));
    const uint32_t *src = c->presented_valid ? c->presented : c->pixels;
    uint32_t sw = c->width, sh = c->height;
    struct drm_clip_rect fit = sw && sh ? fit_rect(sw, sh, pw, ph) : (struct drm_clip_rect){0};
    struct drm_clip_rect strips[4];
    uint32_t hborder = ndesk >= 2 && !lent && (int)(o - outputs) == hover_output ? hover_strips(o, strips) : 0;
    if (r->x1 != r->x2) {
        if (src && sw && sh) {
            copy_fit_clip_turned(scanout(&o->front), o->pitch, dw, dh, src, sw, sh, fit, *r, o->transform);
            if (hborder) hover_paint(o, strips, *r);
            dirty_fb(o->fb_id, r, 1);
        }
        *r = (struct drm_clip_rect){ 0 };
    }
    if (!draw || !cursor_on || cursor_shape == CURSOR_NONE || lent) return;
    if (extended) {
        if (screen_output_at(cursor_x, cursor_y, NULL, NULL) != (int)(o - outputs)) return;
        load_cursor_at(o->surface->scale);
    }
    struct cursor_box at = cursor_place(o);
    int x1 = at.x < 0 ? 0 : at.x, y1 = at.y < 0 ? 0 : at.y;
    int x2 = at.x + at.w > (int)dw ? (int)dw : at.x + at.w;
    int y2 = at.y + at.h > (int)dh ? (int)dh : at.y + at.h;
    if (x1 >= x2 || y1 >= y2) return;

    int same_size = (o->transform == 0 && dw == sw && dh == sh);
    uint32_t row_buf[CURSOR_MAX];
    uint8_t *to = scanout(&o->front);
    int span = x2 - x1;
    for (int y = y1; y < y2; y++) {
        const uint32_t *srow = src && same_size ? src + (uint64_t)y * sw : NULL;
        int y_border = hborder > 0 && ((uint32_t)y < hborder || (uint32_t)y >= dh - hborder);
        const uint32_t *crow = o->transform == 0 ? cursor_image + (y - at.y) * cursor_w + (x1 - at.x) : NULL;
        for (int i = 0; i < span; i++) {
            int x = x1 + i;
            uint32_t d = 0;
            if (y_border || (hborder > 0 && ((uint32_t)x < hborder || (uint32_t)x >= dw - hborder))) d = HOVER_GREEN;
            else if (srow) d = srow[x];
            else if (src && sw > 0 && sh > 0)
                d = sample_native_pixel(src, sw, sh, dw, dh, fit, o->transform, (uint32_t)x, (uint32_t)y);
            int sx = x - at.x, sy = y - at.y;
            if (!crow) monitor_transform_pixel(o->transform, 0, at.w, at.h, &sx, &sy);
            uint32_t sp = crow ? crow[i] : cursor_image[sy * cursor_w + sx];
            row_buf[i] = base_argb_over(d | 0xFF000000u, sp) & 0xFFFFFFu;
        }
        memcpy(to + (uint64_t)y * o->pitch + (uint64_t)x1 * 4u, row_buf, (size_t)span * 4);
    }
    *r = (struct drm_clip_rect){ x1, y1, x2, y2 };
    dirty_fb(o->fb_id, r, 1);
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
        view_commit();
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
        if (view.on) { soft_cursor_flush(o, show_here); continue; }
        if (extended) soft_cursor_flush(o, 0);
        struct drm_mode_cursor2 c = { .flags = DRM_MODE_CURSOR_BO, .crtc_id = o->crtc_id };
        int t = o->transform & 3;
        if (show_here) {
            struct cursor_box at = cursor_place(o);
            struct dumb_buffer *b = &cursor_bo[t];
            if (!prepared[t]) {
                uint32_t side = at.w > 64 || at.h > 64 ? CURSOR_MAX : 64;
                if (!b->map || side != cursor_bo_side[t]) {
                    dumb_destroy(fd, b);
                    cursor_bo_side[t] = dumb_create(fd, side, side, b, 0) ? 0 : side;
                }
                if (b->map) {
                    memset(b->map, 0, (size_t)b->pitch * side);
                    copy_fit_clip_turned(b->map, b->pitch, at.w, at.h, cursor_image, cursor_w, cursor_h,
                                         (struct drm_clip_rect){ 0, 0, cursor_w, cursor_h },
                                         (struct drm_clip_rect){ 0, 0, at.w, at.h }, t);
                }
                prepared[t] = 1;
            }
            c.flags |= DRM_MODE_CURSOR_MOVE;
            c.x = at.x; c.y = at.y;
            c.width = c.height = cursor_bo_side[t];
            c.handle = b->handle; c.hot_x = at.hot_x; c.hot_y = at.hot_y;
        }
        o->soft_cursor = (show_here && cursor_bo[t].map == NULL) || ioctl(fd, DRM_IOCTL_MODE_CURSOR2, &c) < 0;
        if (show_here) soft_cursor_flush(o, 1);
    }
    if (extended) cursor_output = target;
    cursor_put_on = 1;
    view_commit();
}

void screen_cursor_move(int x, int y)
{
    cursor_x = x; cursor_y = y;
    if (card < 0 || lent || !cursor_on || cursor_shape == CURSOR_NONE) return;
    uint32_t first = 0, end = noutputs;
    if (extended) {
        int target = screen_output_at(cursor_x, cursor_y, NULL, NULL);
        if (target != cursor_output) { cursor_put(card); return; }
        if (target < 0 || (uint32_t)target >= noutputs) return;
        first = (uint32_t)target;
        end = first + 1;
    }
    for (uint32_t i = first; i < end; i++) {
        struct output *o = &outputs[i];
        if (o->soft_cursor) { soft_cursor_flush(o, 1); continue; }
        struct cursor_box at = cursor_place(o);
        struct drm_mode_cursor2 c = { .flags = DRM_MODE_CURSOR_MOVE, .crtc_id = o->crtc_id, .x = at.x, .y = at.y };
        ioctl(card, DRM_IOCTL_MODE_CURSOR2, &c);
    }
    view_commit();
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
