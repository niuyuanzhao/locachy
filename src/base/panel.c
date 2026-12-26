/*
 * The status bar, drawn the same way on the shared display (locachy-bar, a
 * layer surface per screen, at that screen's scale) and at the top of the
 * framebuffer programs (screen_bar): LOCachy and blocks of two rows. At the
 * left the title block (the container on the screen, or the program), memory
 * and CPU (dropped, in this order from the right, where the middle needs the
 * room); at the right the input method, volume, network, battery and clock.
 * What is between them is left to the caller (locachy-bar puts the window
 * list there).
 *
 * Fonts are Terminus (BASE_FONT_DIR/ter-uNN[nb].psf, 12 to 32 pixels high,
 * and above that one of half the size drawn twice as large), the largest
 * that fits, so that the bar is as sharp at 1.5 or 3 as at 1: PANEL_H (27)
 * pixels at scale 1 has rows of 12. Wide characters (CJK) come from
 * fontconfig's monospace and its fallbacks (fontmatch.c) through FreeType at
 * the same height; without FreeType (process 1), or without a font that has
 * them, they show as '?'.
 */
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "control-center.h"
#include "file-io.h"
#include "internal.h"
#include "panel.h"
#include "fontmatch.h"
#include "periph.h"
#include "psf.h"

/* A Terminus font as the bar draws it: as psf_load read it, but w and h as
 * drawn (each font pixel mag x mag); psf.glyphs NULL when it is not there. */
struct panel_font {
    int size, loaded, mag;
    struct psf_font psf;
#ifdef CONFIG_FREETYPE
    int ft_px; /* wide characters' size; 0: none */
#endif
};

static struct panel_font fonts[2 * PSF_TERMINUS_SIZES]; /* normal and bold of each size */

/* The largest size that fits, bold if asked and there is one (Terminus has
 * none at 12), else the normal one. */
const struct panel_font *panel_font(int height, int bold)
{
    int i = PSF_TERMINUS_SIZES - 1;
    while (i > 0 && psf_terminus_px(i) > height) i--;
    for (int k = 2 * i + (bold ? 1 : 0); k >= 0; k--) {
        struct panel_font *f = &fonts[k];
        if (!f->loaded) {
            char path[256];
            f->loaded = 1;
            f->size = psf_terminus_px(k / 2);
            f->mag = f->size > 32 ? 2 : 1;
            snprintf(path, sizeof path, BASE_FONT_DIR "/ter-u%02d%c.psf", f->size / f->mag, (k % 2) ? 'b' : 'n');
            if (!psf_load(path, &f->psf)) {
                f->psf.w *= (uint32_t)f->mag;
                f->psf.h *= (uint32_t)f->mag;
            }
#ifdef CONFIG_FREETYPE
            if (f->psf.glyphs && font_mono_set()) f->ft_px = (int)(f->psf.h > 16 ? f->psf.h - 2 : f->psf.h - 1);
#endif
        }
        if (f->psf.glyphs) return f;
    }
    return NULL;
}

void panel_font_size(const struct panel_font *f, int *w, int *h)
{
    *w = f ? (int)f->psf.w : 0;
    *h = f ? (int)f->psf.h : 0;
}

void panel_fill(uint32_t *px, int w, int h, int stride, int x0, int y0, int bw, int bh, uint32_t argb)
{
    for (int y = y0 < 0 ? 0 : y0; y < y0 + bh && y < h; y++)
        for (int x = x0 < 0 ? 0 : x0; x < x0 + bw && x < w; x++)
            px[(size_t)y * (size_t)stride + (size_t)x] = argb;
}

void panel_outline(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh, int t, uint32_t color)
{
    panel_fill(px, w, h, stride, x, y, bw, t, color);
    panel_fill(px, w, h, stride, x, y + bh - t, bw, t, color);
    panel_fill(px, w, h, stride, x, y, t, bh, color);
    panel_fill(px, w, h, stride, x + bw - t, y, t, bh, color);
}

struct icon_seg { uint8_t x0, y0, x1, y1; }; /* 0..48 half-grid on a 24x24 icon box */

/* Anti-aliased round-cap segment into a single-channel coverage map (no libm). */
static void icon_cov_seg(uint8_t *cov, int sz, float ax, float ay, float bx, float by, float r)
{
    float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
    float outer = r + 0.5f, inner = r > 0.5f ? r - 0.5f : 0.0f;
    float out2 = outer * outer, in2 = inner * inner, span = out2 - in2;
    int x0 = (int)((ax < bx ? ax : bx) - outer), x1 = (int)((ax > bx ? ax : bx) + outer) + 1;
    int y0 = (int)((ay < by ? ay : by) - outer), y1 = (int)((ay > by ? ay : by) + outer) + 1;
    x0 = base_clamp(x0, 0, sz - 1); x1 = base_clamp(x1, 0, sz - 1);
    y0 = base_clamp(y0, 0, sz - 1); y1 = base_clamp(y1, 0, sz - 1);
    for (int y = y0; y <= y1; y++) {
        float py = (float)y + 0.5f;
        for (int x = x0; x <= x1; x++) {
            float px = (float)x + 0.5f, t = 0.0f;
            if (len2 > 1e-6f) {
                t = ((px - ax) * dx + (py - ay) * dy) / len2;
                if (t < 0.0f) t = 0.0f;
                else if (t > 1.0f) t = 1.0f;
            }
            float qx = ax + t * dx - px, qy = ay + t * dy - py, d2 = qx * qx + qy * qy;
            if (d2 >= out2) continue;
            uint8_t a = d2 <= in2 || span <= 1e-6f ? 255u : (uint8_t)((out2 - d2) * 255.0f / span + 0.5f);
            if (a > cov[y * sz + x]) cov[y * sz + x] = a;
        }
    }
}

/* 4x4 supersampled filled upward Shift arrow (tip_y .. wing_y .. base_y on 0..48 grid). */
static void icon_cov_shift(uint8_t *cov, int sz, float tip_y, float wing_y, float base_y)
{
    float scale = (float)sz / 48.0f, cx = 24.0f * scale, hw = 16.0f * scale, sw = 6.0f * scale;
    float ty = tip_y * scale, wy = wing_y * scale, by = base_y * scale, hh = wy - ty;
    if (hh <= 0.0f) return;
    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++) {
                float fy = (float)y + (float)(2 * sy + 1) * 0.125f;
                if (fy < ty || fy > by) continue;
                float lim = fy <= wy ? hw * (fy - ty) / hh : sw;
                for (int sx = 0; sx < 4; sx++) {
                    float fx = (float)x + (float)(2 * sx + 1) * 0.125f - cx;
                    if (fx >= -lim && fx <= lim) hits++;
                }
            }
            if (!hits) continue;
            uint8_t a = (uint8_t)(hits * 255 / 16);
            if (a > cov[y * sz + x]) cov[y * sz + x] = a;
        }
    }
}

void panel_icon(uint32_t *px, int w, int h, int stride, int x0, int y0, int bw, int bh,
                enum panel_icon icon, uint32_t fg)
{
    if (!px || icon == PANEL_ICON_NONE || bw <= 0 || bh <= 0 || w <= 0 || h <= 0) return;
    int side = bw < bh ? bw : bh;
    int sz = side * 58 / 100;
    if (sz > side - 4) sz = side - 4;
    if (sz > 48) sz = 48;
    if (sz < 8) return;

    static const struct icon_seg s_left[] = { {38,24,10,24}, {10,24,22,12}, {10,24,22,36} };
    static const struct icon_seg s_right[] = { {10,24,38,24}, {38,24,26,12}, {38,24,26,36} };
    static const struct icon_seg s_up[] = { {24,38,24,10}, {24,10,12,22}, {24,10,36,22} };
    static const struct icon_seg s_down[] = { {24,10,24,38}, {24,38,12,26}, {24,38,36,26} };
    static const struct icon_seg s_return[] = { {38,12,38,28}, {38,28,10,28}, {10,28,20,18}, {10,28,20,38} };
    static const struct icon_seg s_bksp[] = {
        {6,24,16,12}, {16,12,41,12}, {41,12,41,36}, {41,36,16,36}, {16,36,6,24},
        {23,19,33,29}, {33,19,23,29},
    };
    static const struct icon_seg s_shift[] = {
        {24,8,8,26}, {8,26,18,26}, {18,26,18,39}, {18,39,30,39}, {30,39,30,26}, {30,26,40,26}, {40,26,24,8},
    };
    static const struct icon_seg s_lockbar[] = { {14,41,34,41} };
    static const struct icon_seg s_tab[] = { {8,24,32,24}, {32,24,22,14}, {32,24,22,34}, {38,12,38,36} };
    static const struct icon_seg s_cleft[] = { {30,10,16,24}, {16,24,30,38} };
    static const struct icon_seg s_cright[] = { {18,10,32,24}, {32,24,18,38} };
    static const struct icon_seg s_cdown[] = { {10,17,24,31}, {24,31,38,17} };
    static const struct icon_seg s_close[] = { {12,12,36,36}, {36,12,12,36} };
    static const struct icon_seg s_kbd[] = {
        {5,12,43,12}, {43,12,43,36}, {43,36,5,36}, {5,36,5,12},
        {11,19,15,19}, {22,19,26,19}, {33,19,37,19},
        {11,25,15,25}, {22,25,26,25}, {33,25,37,25},
        {16,31,32,31},
    };
    const struct icon_seg *segs = NULL;
    size_t nsegs = 0;
    #define ICON_SEGS(a) do { segs = (a); nsegs = sizeof(a) / sizeof((a)[0]); } while (0)
    switch (icon) {
    case PANEL_ICON_LEFT:          ICON_SEGS(s_left); break;
    case PANEL_ICON_RIGHT:         ICON_SEGS(s_right); break;
    case PANEL_ICON_UP:            ICON_SEGS(s_up); break;
    case PANEL_ICON_DOWN:          ICON_SEGS(s_down); break;
    case PANEL_ICON_RETURN:        ICON_SEGS(s_return); break;
    case PANEL_ICON_BACKSPACE:     ICON_SEGS(s_bksp); break;
    case PANEL_ICON_SHIFT:         ICON_SEGS(s_shift); break;
    case PANEL_ICON_SHIFT_LOCK:    ICON_SEGS(s_lockbar); break;
    case PANEL_ICON_TAB:           ICON_SEGS(s_tab); break;
    case PANEL_ICON_CHEVRON_LEFT:  ICON_SEGS(s_cleft); break;
    case PANEL_ICON_CHEVRON_RIGHT: ICON_SEGS(s_cright); break;
    case PANEL_ICON_CHEVRON_DOWN:  ICON_SEGS(s_cdown); break;
    case PANEL_ICON_CLOSE:         ICON_SEGS(s_close); break;
    case PANEL_ICON_KEYBOARD:      ICON_SEGS(s_kbd); break;
    default: break;
    }
    #undef ICON_SEGS

    uint8_t cov[48 * 48] = {0};
    float scale = (float)sz / 48.0f;
    float r = (float)sz * (icon == PANEL_ICON_KEYBOARD ? 0.045f : 0.055f);
    if (r < 0.72f) r = 0.72f;
    if (icon == PANEL_ICON_SHIFT_FILL) icon_cov_shift(cov, sz, 8.0f, 26.0f, 39.0f);
    else if (icon == PANEL_ICON_SHIFT_LOCK) icon_cov_shift(cov, sz, 6.0f, 22.0f, 34.0f);
    for (size_t i = 0; i < nsegs; i++) {
        icon_cov_seg(cov, sz, segs[i].x0 * scale, segs[i].y0 * scale,
                     segs[i].x1 * scale, segs[i].y1 * scale, r);
    }

    int ox = x0 + (bw - sz) / 2, oy = y0 + (bh - sz) / 2;
    uint32_t fr = (fg >> 16) & 0xFFu, fg_g = (fg >> 8) & 0xFFu, fb = fg & 0xFFu;
    for (int iy = 0; iy < sz; iy++) {
        int dy = oy + iy;
        if (dy < 0 || dy >= h) continue;
        uint32_t *row = px + (size_t)dy * (size_t)stride;
        for (int ix = 0; ix < sz; ix++) {
            uint8_t a = cov[iy * sz + ix];
            int dx = ox + ix;
            if (!a || dx < 0 || dx >= w) continue;
            uint32_t dst = row[dx];
            if (a == 255u) {
                row[dx] = (dst & 0xFF000000u) | (fg & 0xFFFFFFu);
            } else {
                uint32_t ia = 255u - a;
                uint32_t rr = (fr * a + ((dst >> 16) & 0xFFu) * ia + 127u) / 255u;
                uint32_t gg = (fg_g * a + ((dst >> 8) & 0xFFu) * ia + 127u) / 255u;
                uint32_t bb = (fb * a + (dst & 0xFFu) * ia + 127u) / 255u;
                row[dx] = (dst & 0xFF000000u) | (rr << 16) | (gg << 8) | bb;
            }
        }
    }
}

size_t panel_text_cut(const char *s, int width, const struct panel_font *f)
{
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s), *cut = p;
    int cells = f ? width / (int)f->psf.w : 0, used = 0;
    while (p < end) {
        int w = base_unicode_char_cells(base_utf8_decode(&p, end));
        if (used + w > cells) break;
        used += w;
        cut = p;
    }
    return (size_t)(cut - (const uint8_t *)s);
}

void panel_text_fit(char *out, size_t size, const char *s, int width, const struct panel_font *f)
{
    base_copy_z(out, size, s);
    if (!f || panel_text_width(s, f) <= width) return;
    const char *more = psf_glyph(&f->psf.uni, f->psf.count, 0x2026, 0) != PSF_NO_GLYPH ? "\xe2\x80\xa6" : "..";
    int room = width - (more[0] == '.' ? 2 : 1) * (int)f->psf.w;
    snprintf(out, size, "%.*s%s", (int)panel_text_cut(s, room, f), s, room > 0 ? more : "");
}

int panel_text_width(const char *s, const struct panel_font *f)
{
    if (!f) return 0;
    int cells = base_utf8_cells(s, BASE_UTF8_TOLERANT);
    return cells > INT_MAX / (int)f->psf.w ? INT_MAX : cells * (int)f->psf.w;
}

void panel_text(uint32_t *px, int w, int h, int stride, int x, int y, const char *s,
                uint32_t fg, uint32_t bg, const struct panel_font *f)
{
    if (!f) return;
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s), *fglyphs = f->psf.glyphs;
    const uint32_t fw = f->psf.w, fh = f->psf.h, fbytes = f->psf.bytes, frow = f->psf.row_bytes;
    const int fmag = f->mag > 0 ? f->mag : 1;
    while (p < end && x < w) {
        uint32_t cp = base_utf8_decode(&p, end);
        int cells = base_unicode_char_cells(cp);
        if (!cells) continue; /* a combining mark or format character takes no cell */
        int wide = cells == 2, cell_w = wide ? (int)fw * 2 : (int)fw;
        if (x + cell_w <= 0) { x += cell_w; continue; }
#ifdef CONFIG_FREETYPE
        const struct font_glyph *fglyph = wide && f->ft_px > 0 ? font_set_glyph(font_mono_set(), cp, f->ft_px) : NULL;
        if (fglyph) {
            panel_fill(px, w, h, stride, x, y, cell_w, (int)fh, bg);
            glyph_mask_blit(px, stride, (struct glyph_clip){ 0, 0, w, h }, fglyph,
                            x + (cell_w - (int)fglyph->width) / 2,
                            y + (int)fh - (int)fh / 6 - (int)fglyph->top, fg, &bg, 0xFF000000u);
            x += cell_w;
            continue;
        }
#endif
        if (x >= 0) {
            if (wide) /* The PSF loop below covers one cell; the second one is the bar's background. */
                panel_fill(px, w, h, stride, x + (int)fw, y, (int)fw, (int)fh, bg);
            const uint8_t *g = fglyphs + (uint64_t)psf_glyph(&f->psf.uni, f->psf.count, wide ? '?' : cp, 1) * fbytes;
            if (y < h && y + (int)fh > 0) {
                int y0 = y < 0 ? 0 : y, y1 = y + (int)fh < h ? y + (int)fh : h;
                int span = w - x < (int)fw ? w - x : (int)fw;
                psf_blit(px + (size_t)y0 * (size_t)stride + (size_t)x, stride, g, frow, (uint32_t)fmag,
                         (uint32_t)(y0 - y), (uint32_t)span, (uint32_t)(y1 - y0), fg, bg);
            }
        }
        x += cell_w; /* Match width/cut even when the PSF fallback draws '?' in one cell. */
    }
}

int panel_fonts_reload(void)
{
#ifdef CONFIG_FREETYPE
    return font_mono_reload();
#else
    return 0;
#endif
}

static double panel_containers_cached_at = -10.0;

void panel_containers_invalidate(void)
{
    panel_containers_cached_at = -10.0;
}

int panel_containers(const char *name, unsigned long long *ram)
{
    static int cached_frozen;
    static unsigned long long cached_ram;
    static char cached_name[200];
    double now = base_monotonic();
    int want_name = name && name[0];
    if (now - panel_containers_cached_at < 1.0 && !strcmp(want_name ? name : "", cached_name)) {
        if (ram) *ram = cached_ram;
        return cached_frozen;
    }
    int frozen = 0;
    DIR *dir = opendir("/sys/fs/cgroup");
    struct dirent *e;
    unsigned long long found_ram = 0;
    while (dir && (e = readdir(dir))) {
        char path[320], text[128];
        if (strncmp(e->d_name, "app_", 4)) continue;
        snprintf(path, sizeof path, "/sys/fs/cgroup/%.200s/cgroup.events", e->d_name);
        struct cgroup_events events;
        frozen += cgroup_events_at(AT_FDCWD, path, &events) == 0 && events.populated == 1 && events.frozen == 1;
        if (want_name && !strcmp(e->d_name + 4, name)) {
            snprintf(path, sizeof path, "/sys/fs/cgroup/%.200s/memory.current", e->d_name);
            if (base_read_text(path, text, sizeof text) < 0) text[0] = '\0';
            found_ram = strtoull(text, NULL, 10);
        }
    }
    if (dir) closedir(dir);
    panel_containers_cached_at = now;
    cached_frozen = frozen;
    cached_ram = found_ram;
    base_copy_z(cached_name, sizeof cached_name, want_name ? name : "");
    if (ram) *ram = found_ram;
    return frozen;
}

/* Optional: production panels pull status.c in with HOOK_BAR. */
extern int base_status_fields(struct status_fields *out) __attribute__((weak));
extern void base_status(const char *ime_tag, char *out, size_t size) __attribute__((weak));
extern int base_periph_status(const char *state_path, const char *pid_path,
                              struct periph_status *out) __attribute__((weak));

/* The Control Center's view of automatic rotation (control-center.c). */
extern int cc_rotation(int tablet_on, int *on, int toggle) __attribute__((weak));

static int panel_osk_state; /* 0 = off, 1 = bar, 2 = full */

void panel_set_osk_state(int state)
{
    panel_osk_state = base_clamp(state, 0, 2);
}

void panel_snapshot_take(struct panel_snapshot *s, const char *title, const char *sub,
                         const char *ime, int compact_only)
{
    *s = (struct panel_snapshot){0};
    base_copy_z(s->title, sizeof s->title, title);
    base_copy_z(s->sub, sizeof s->sub, sub);
    base_copy_z(s->ime, sizeof s->ime, ime);
    s->palette.bg = theme_argb(THEME_PANEL, PANEL_BG);
    s->palette.fg = theme_argb(THEME_FG, 0xFFD0D0D0u);
    s->palette.dim = theme_argb(THEME_DIM, 0xFF98A8C0u);
    s->palette.border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
    if (!compact_only && base_status_fields) {
        base_status_fields(&s->status_fields);
        s->have_status = 1;
        base_tablet_state(TABLET_STATE, &s->tablet_capable, &s->tablet_on);
        s->awake_on = access(KEEP_AWAKE_STATE, F_OK) == 0;
        s->osk_state = panel_osk_state;
        /* The keyboard's and rotation's shortcuts belong to tablet mode, as
         * Windows shows its touch keyboard button in tablet posture; an osk
         * policy of manual or on, or a navigation gamepad, also exposes the keyboard. */
        char policy[32] = "";
        (void)rc_get("osk", policy, sizeof policy);
        s->osk_capable = strcmp(policy, "off") && (s->tablet_on || (gamepad_enabled() && gamepad_present()) ||
                                                 !strcmp(policy, "manual") || !strcmp(policy, "on"));
        if (s->tablet_on && cc_rotation) s->rotate_capable = cc_rotation(1, &s->rotate_on, 0);
    } else {
        if (base_status) base_status(ime, s->compact, sizeof s->compact);
        struct periph_status ps = {0};
        if (base_periph_status) base_periph_status(NULL, NULL, &ps);
        if (ps.active == 1) base_copy_z(s->status_fields.periph, sizeof s->status_fields.periph, ps.label);
    }
}

static void hit(struct panel_layout *l, int x0, int x1, enum panel_block id)
{
    if (x0 < x1 && id != PANEL_BLOCK_NONE && l->nhits < PANEL_HITS_MAX)
        l->hits[l->nhits++] = (struct panel_hit){ .x0 = x0, .x1 = x1, .id = id };
}

void panel_snapshot_draw(const struct panel_snapshot *s, uint32_t *px, int w, int h, int stride,
                         int reserve, struct panel_layout *l)
{
    const struct panel_font *row = panel_font(h / 2, 0), *big = panel_font(h * 2 / 3, 1);
    int gap = h * 5 / 9, inset = h / 9;
    uint32_t bg = s->palette.bg, fg = s->palette.fg;
    *l = (struct panel_layout){0};
    panel_fill(px, w, h, stride, 0, 0, w, h, bg);
    if (!big) return;
    int bw, bh, rw, rh;
    panel_font_size(big, &bw, &bh);
    panel_text(px, w, h, stride, bw, (h - bh) / 2, "LOCachy", fg, bg, big);
    int lx = panel_text_width("LOCachy", big) + 2 * bw;
    hit(l, 0, lx < w ? lx : w, PANEL_BLOCK_LOCACHY); /* with the space on each side of it */
    l->mid_x0 = l->mid_x1 = lx;
    const struct status_fields *f = &s->status_fields;
    int compact = !row || s->compact[0], full = !compact && s->have_status;
    if (compact) row = big;
    panel_font_size(row, &rw, &rh);
    int nrows = compact ? 1 : 2;
    int y0 = (h - nrows * rh) / 2, right = w - (compact ? 2 * rw : rw), left = lx, blocked[2] = {0};
    int sharing_width = (full || compact) && f->periph[0] ? panel_text_width(f->periph, row) : 0;
    int keep_share = sharing_width ? sharing_width + gap : 0;
    if (!compact && (s->tablet_on || s->can_cc || s->can_notes)) {
        const struct panel_font *btnf = panel_font(h / 2, 1);
        if (!btnf) btnf = row;
        int bfw = rw, bfh = rh, by = inset > 1 ? inset : 1, bh_box = h - 2 * by;
        panel_font_size(btnf, &bfw, &bfh);
        int pad_b = bfw / 2 > 4 ? bfw / 2 : 4, nav_full = 0;
        uint32_t ctrl_bg = theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
        uint32_t acc_bg = theme_argb(THEME_ACCENT, 0xFF46669Au);
        uint32_t on_acc = theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu);
        char notes_lbl[24];
        if (s->notes_dnd && s->notes_unread > 0) {
            /* TRANSLATORS: top bar button: Do Not Disturb with unread count; keep very short. */
            snprintf(notes_lbl, sizeof notes_lbl, C_("panel", "DND %d"), s->notes_unread);
        } else if (s->notes_dnd) {
            /* TRANSLATORS: top bar button: Do Not Disturb; keep very short. */
            snprintf(notes_lbl, sizeof notes_lbl, "%s", C_("panel", "DND"));
        } else if (s->notes_unread > 0) {
            /* TRANSLATORS: top bar button: Notification Center with unread count; keep very short. */
            snprintf(notes_lbl, sizeof notes_lbl, C_("panel", "Notif %d"), s->notes_unread);
        } else {
            /* TRANSLATORS: top bar button: Notification Center; keep very short. */
            snprintf(notes_lbl, sizeof notes_lbl, "%s", C_("panel", "Notif"));
        }
        uint32_t notes_fg = s->notes_open ? on_acc :
                            s->notes_critical ? theme_argb(THEME_BG, 0xFF101820u) :
                            s->notes_unread > 0 && !s->notes_dnd ? on_acc :
                            s->notes_dnd ? fg : s->palette.dim;
        uint32_t notes_bg = s->notes_open ? acc_bg :
                            s->notes_critical ? theme_argb(THEME_WARNING, 0xFFFFD17Au) :
                            s->notes_unread > 0 && !s->notes_dnd ? acc_bg : ctrl_bg;
        /* While Keep awake is on, the closed Control Center's button names it, lit. */
        int awake = s->awake_on && !s->cc_open, cc_lit = s->awake_on || s->cc_open;
        const struct { const char *label; int visible, at_right; enum panel_block id; uint32_t fg, bg; } btns[] = {
            /* TRANSLATORS: status bar button: return to Home; keep short. */
            { C_("nav", "Home"), s->tablet_on && s->can_home, 0, PANEL_BLOCK_HOME, fg, ctrl_bg },
            /* TRANSLATORS: status bar button: close focused window/program; keep short. */
            { _("Close"), s->tablet_on && s->can_close, 0, PANEL_BLOCK_CLOSE, fg, ctrl_bg },
            /* TRANSLATORS: top bar button: opens/closes Control Center; "Awake" while Keep awake is on; keep very short. */
            { awake ? C_("panel", "Awake") : C_("panel", "Ctrl"), s->can_cc, 1, PANEL_BLOCK_CC,
              cc_lit ? on_acc : fg, cc_lit ? acc_bg : ctrl_bg },
            { notes_lbl, s->can_notes, 1, PANEL_BLOCK_NOTES, notes_fg, notes_bg },
        };
        for (size_t i = 0; i < sizeof btns / sizeof *btns; i++) {
            if (!btns[i].visible || bh_box <= 2 || (!btns[i].at_right && nav_full)) continue;
            if (btns[i].at_right && left > lx && l->mid_x0 == lx) {
                left += gap > 4 ? gap / 4 : 2;
                l->mid_x0 = left;
            }
            int nbw = panel_text_width(btns[i].label, btnf) + 2 * pad_b;
            int bx = btns[i].at_right ? right - nbw : left;
            if (btns[i].at_right ? bx <= left || bx - left < keep_share : left + nbw + gap + keep_share > right) {
                nav_full = !btns[i].at_right;
                continue;
            }
            panel_fill(px, w, h, stride, bx, by, nbw, bh_box, btns[i].bg);
            panel_outline(px, w, h, stride, bx, by, nbw, bh_box, 1, s->palette.border);
            panel_text(px, w, h, stride, bx + pad_b, by + (bh_box - bfh) / 2, btns[i].label, btns[i].fg, btns[i].bg, btnf);
            hit(l, bx, bx + nbw, btns[i].id);
            if (btns[i].at_right) { l->mid_x1 = bx; right = bx - (gap > 3 ? gap / 2 : 2); }
            else left += nbw + (gap > 3 ? gap / 3 : 2);
        }
        if (left > lx && l->mid_x0 == lx) { left += gap > 4 ? gap / 4 : 2; l->mid_x0 = left; }
    }
    char res_top[80] = "", res_bot[80] = "";
    if (full) {
        int mc = base_utf8_cells(f->memory, BASE_UTF8_TOLERANT);
        int sc = base_utf8_cells(f->swap, BASE_UTF8_TOLERANT);
        int col1 = mc > sc ? mc : sc;
        if (f->memory[0] && f->cpu[0])
            snprintf(res_top, sizeof res_top, "%s%*s%s", f->memory, col1 - mc + 2, "", f->cpu);
        else base_copy_z(res_top, sizeof res_top, f->memory[0] ? f->memory : f->cpu);
        if (f->swap[0] && f->temp[0])
            snprintf(res_bot, sizeof res_bot, "%s%*s%s", f->swap, col1 - sc + 2, "", f->temp);
        else if (f->temp[0] && col1 > 0)
            snprintf(res_bot, sizeof res_bot, "%*s%s", col1 + 2, "", f->temp);
        else base_copy_z(res_bot, sizeof res_bot, f->swap[0] ? f->swap : f->temp);
    }
    enum { RIGHT, LEFT };
    /* Placement order is also overflow priority: keep live sharing ahead of
     * routine status. The compact layout uses the same badge and hit box. */
    const struct {
        const char *top, *bottom;
        int side, min, max, visible, essential; /* min/max in cells (0 = uncapped) */
        enum panel_block id;
    } blocks[] = {
        { f->periph, compact ? "" : f->periph_detail, RIGHT, 0, 18, (s->have_status || compact) && f->periph[0], 1, PANEL_BLOCK_PERIPH },
        { s->compact, "", RIGHT, 0, 0, compact && s->compact[0], 0, PANEL_BLOCK_NONE },
        { f->time, f->date, RIGHT, 14, 0, full, 0, PANEL_BLOCK_TIME },
        /* An update taking effect, while not idle; the compact line carries it itself. */
        { f->update, f->update_detail, RIGHT, 0, 18, full && f->update[0], 0, PANEL_BLOCK_UPDATE },
        { f->battery, f->power, RIGHT, 12, 0, full, 0, PANEL_BLOCK_BATTERY },
        { f->network, f->address, RIGHT, 14, 18, full, 0, PANEL_BLOCK_NETWORK },
        { f->bluetooth, f->bt_device, RIGHT, 7, 0, full && f->bluetooth[0], 0, PANEL_BLOCK_BLUETOOTH },
        { f->volume, f->mic, RIGHT, 9, 0, full, 1, PANEL_BLOCK_VOLUME },
        /* TRANSLATORS: status bar: keep short. */
        { _("Kbd"), s->osk_state == 2 ? _("on") : s->osk_state == 1 ? _("bar") : _("off"), RIGHT, 4, 0, full && s->osk_capable, s->tablet_on, PANEL_BLOCK_OSK },
        /* TRANSLATORS: status bar block in tablet mode: screen rotation, then auto or lock below it; keep short. */
        { _("Rotate"), s->rotate_on ? _("auto") : C_("rotation", "lock"), RIGHT, 6, 0, full && s->rotate_capable && s->can_cc, s->tablet_on, PANEL_BLOCK_ROTATE },
        { _("IME"), s->ime, RIGHT, 3, 0, !compact && s->ime[0], 0, PANEL_BLOCK_NONE }, /* the IME handles its own clicks */
        { s->title, s->sub, LEFT, 0, 18, !compact && (s->title[0] || s->sub[0]), 0, PANEL_BLOCK_NONE },
        { res_top, res_bot, LEFT, 0, 32, full && (res_top[0] || res_bot[0]), 0, PANEL_BLOCK_MONITOR },
    };
    int left_start = left, widths[sizeof blocks / sizeof *blocks], essential_reserve = 0;
    int min_taskbar = reserve > 0 ? (reserve < 16 * rw ? reserve : 16 * rw) : 0;
    for (size_t i = 0; i < sizeof blocks / sizeof *blocks; i++) {
        if (!blocks[i].visible) continue;
        int bw_i = blocks[i].min * rw, tw_i = panel_text_width(blocks[i].top, row), bw_b = panel_text_width(blocks[i].bottom, row);
        if (tw_i > bw_i) bw_i = tw_i;
        if (bw_b > bw_i) bw_i = bw_b;
        if (blocks[i].max > 0 && bw_i > blocks[i].max * rw) bw_i = blocks[i].max * rw;
        widths[i] = bw_i;
        if ((s->tablet_on || reserve > 0) && blocks[i].essential)
            essential_reserve += (essential_reserve ? gap : 0) + bw_i;
    }
    for (size_t i = 0; i < sizeof blocks / sizeof *blocks; i++) {
        int side = blocks[i].side;
        if (!blocks[i].visible || blocked[side]) continue;
        enum panel_block id = blocks[i].id;
        int sharing = id == PANEL_BLOCK_PERIPH;
        int width = widths[i], cap = blocks[i].max > 0 ? blocks[i].max * rw : 0;
        if (sharing) {
            /* Prefer the badge to its details or the right-hand margin. */
            if (right - left < sharing_width && w - left >= sharing_width) right = w;
            if (right - left < sharing_width) continue;
            width = base_clamp(width, sharing_width, right - left);
        }
        int x = side == RIGHT ? right - width : left;
        if (side == RIGHT) {
            if (!blocks[i].essential && (s->tablet_on || reserve > 0)) {
                int need_right = (id == PANEL_BLOCK_TIME || id == PANEL_BLOCK_BATTERY ||
                                  id == PANEL_BLOCK_NETWORK || id == PANEL_BLOCK_BLUETOOTH) ? essential_reserve : 0;
                int floor_x = left + min_taskbar + (need_right > 0 ? need_right + gap : 0);
                /* Keep an active non-RAW IME indicator if it fits at all. */
                int active_ime = id == PANEL_BLOCK_NONE && strcmp(blocks[i].bottom, "RAW") != 0;
                if (x < floor_x && !active_ime && (need_right > 0 || reserve > 0)) continue;
            }
        }
        int keep = (reserve > 0 || left > left_start) ? reserve : 0;
        if (side == RIGHT ? x < left || (compact && x == left && !sharing) : x + width + gap > l->mid_x1 - keep) {
            blocked[side] = 1;
            continue;
        }
        hit(l, x, x + width, id);
        const char *text[] = { blocks[i].top, blocks[i].bottom };
        uint32_t fill = sharing ? theme_argb(THEME_ACCENT, 0xFF46669Au) : bg;
        uint32_t ink = sharing ? theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu) : fg;
        if (sharing) panel_fill(px, w, h, stride, x, y0, width, nrows * rh, fill);
        for (int r = 0; r < nrows; r++) {
            char fit[128];
            if (cap > 0) panel_text_fit(fit, sizeof fit, text[r], width, row);
            panel_text(px, w, h, stride, x, y0 + r * rh, cap > 0 ? fit : text[r],
                       r && !sharing ? s->palette.dim : ink, fill, row);
        }
        if (!compact && (side == RIGHT || left > lx))
            panel_fill(px, w, h, stride, x - (side == RIGHT ? gap - gap / 2 : gap / 2),
                       inset, 1, h - 2 * inset, s->palette.border);
        if (side == RIGHT) { l->mid_x1 = x; right = x - gap; }
        else l->mid_x0 = left = x + width + gap;
    }
}
