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

#ifdef CONFIG_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

#include "file-io.h"
#include "panel.h"
#include "fontmatch.h"
#include "psf.h"

/* A Terminus font as the bar draws it: glyphs, count, bytes and row_bytes as
 * psf_load read them, w and h drawn (each font pixel mag x mag). */
struct panel_font {
    int size, loaded, mag;
    uint8_t *data;
    const uint8_t *glyphs;
    uint32_t count, w, h, bytes, row_bytes;
    struct psf_unimap uni;
#ifdef CONFIG_FREETYPE
    int ft_px; /* wide characters' size; 0: none */
#endif
};

static struct panel_font fonts[2 * PSF_TERMINUS_SIZES]; /* normal and bold of each size */

#ifdef CONFIG_FREETYPE
static FT_Library ft_lib;
static struct font_set *ft_fonts;
static int ft_tried;
#endif

static int load_psf(struct panel_font *f, const char *path)
{
    struct psf_font p;
    if (psf_load(path, &p) != NULL) return -1;
    f->data = p.data;
    f->glyphs = p.glyphs;
    f->count = p.count;
    f->w = p.w;
    f->h = p.h;
    f->bytes = p.bytes;
    f->row_bytes = p.row_bytes;
    f->uni = p.uni;
    return 0;
}

/* The largest size that fits, bold if asked and there is one (Terminus has
 * none at 12), else the normal one. */
const struct panel_font *panel_font(int height, int bold)
{
    int i = PSF_TERMINUS_SIZES - 1;
    while (i > 0 && psf_terminus_px(i) > height) {
        i--;
    }
    for (int k = 2 * i + (bold ? 1 : 0); k >= 0; k--) {
        i = k / 2;
        bold = k % 2;
        struct panel_font *f = &fonts[k];
        if (!f->loaded) {
            char path[256];
            f->loaded = 1;
            f->size = psf_terminus_px(i);
            f->mag = f->size > 32 ? 2 : 1;
            snprintf(path, sizeof path, BASE_FONT_DIR "/ter-u%02d%c.psf", f->size / f->mag, bold ? 'b' : 'n');
            if (load_psf(f, path) < 0) {
                f->glyphs = NULL;
            } else {
                f->w *= (uint32_t)f->mag;
                f->h *= (uint32_t)f->mag;
            }
#ifdef CONFIG_FREETYPE
            if (!ft_tried) {
                ft_tried = 1;
                if (FT_Init_FreeType(&ft_lib) == 0) {
                    ft_fonts = font_set_new(ft_lib, "monospace", 0, 0);
                }
            }
            if (f->glyphs && ft_fonts) {
                f->ft_px = (int)(f->h > 16 ? f->h - 2 : f->h - 1);
            }
#endif
        }
        if (f->glyphs) {
            return f;
        }
    }
    return NULL;
}

void panel_font_size(const struct panel_font *f, int *w, int *h)
{
    *w = f ? (int)f->w : 0;
    *h = f ? (int)f->h : 0;
}


void panel_fill(uint32_t *px, int w, int h, int stride, int x0, int y0, int bw, int bh, uint32_t argb)
{
    for (int y = y0 < 0 ? 0 : y0; y < y0 + bh && y < h; y++) {
        for (int x = x0 < 0 ? 0 : x0; x < x0 + bw && x < w; x++) {
            px[(size_t)y * (size_t)stride + (size_t)x] = argb;
        }
    }
}

size_t panel_text_cut(const char *s, int width, const struct panel_font *f)
{
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s), *cut = p;
    int cells = f ? width / (int)f->w : 0, used = 0;
    while (p < end) {
        int w = base_unicode_char_cells(base_utf8_decode(&p, end));
        if (used + w > cells) {
            break;
        }
        used += w;
        cut = p;
    }
    return (size_t)(cut - (const uint8_t *)s);
}

void panel_text_fit(char *out, size_t size, const char *s, int width, const struct panel_font *f)
{
    base_copy_z(out, size, s);
    if (!f || panel_text_width(s, f) <= width) {
        return;
    }
    const char *more = psf_glyph_find(&f->uni, f->count, 0x2026) != PSF_NO_GLYPH ? "\xe2\x80\xa6" : "..";
    int room = width - (more[0] == '.' ? 2 : 1) * (int)f->w;
    snprintf(out, size, "%.*s%s", (int)panel_text_cut(s, room, f), s, room > 0 ? more : "");
}

int panel_text_width(const char *s, const struct panel_font *f)
{
    if (!f) return 0;
    int cells = base_utf8_cells(s, BASE_UTF8_TOLERANT);
    return cells > INT_MAX / (int)f->w ? INT_MAX : cells * (int)f->w;
}

void panel_text(uint32_t *px, int w, int h, int stride, int x, int y, const char *s,
                uint32_t fg, uint32_t bg, const struct panel_font *f)
{
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s);
    if (!f) return;
    const uint32_t fw = f->w, fh = f->h, fbytes = f->bytes, frow = f->row_bytes;
    const int fmag = f->mag > 0 ? f->mag : 1;
    const uint8_t *fglyphs = f->glyphs;
    while (p < end && x < w) {
        uint32_t cp = base_utf8_decode(&p, end);
        int cells = base_unicode_char_cells(cp);
        if (cells == 0) {
            continue; /* a combining mark or format character takes no cell */
        }
        int wide = cells == 2;
        int cell_w = wide ? (int)fw * 2 : (int)fw;
        if (x + cell_w <= 0) {
            x += cell_w;
            continue;
        }
#ifdef CONFIG_FREETYPE
        const struct font_glyph *fglyph = wide && f->ft_px > 0 ? font_set_glyph(ft_fonts, cp, f->ft_px) : NULL;
        if (fglyph) {
            panel_fill(px, w, h, stride, x, y, cell_w, (int)fh, bg);
            int x_off = x + (cell_w - (int)fglyph->width) / 2;
            int y_off = y + (int)fh - (int)fh / 6 - (int)fglyph->top;
            glyph_mask_blit(px, stride, (struct glyph_clip){ 0, 0, w, h },
                            fglyph, x_off, y_off, fg, &bg, 0xFF000000u);
            x += cell_w;
            continue;
        }
#endif
        if (x < 0) {
            x += cell_w;
            continue;
        }
        if (wide) {
            /* The PSF loop below covers one cell; the second one is the bar's background. */
            panel_fill(px, w, h, stride, x + (int)fw, y, (int)fw, (int)fh, bg);
        }
        const uint8_t *g = fglyphs + (uint64_t)psf_glyph(&f->uni, f->count, wide ? '?' : cp) * fbytes;
        if (y < h && y + (int)fh > 0) {
            int y0 = y < 0 ? 0 : y, y1 = y + (int)fh < h ? y + (int)fh : h;
            int span = w - x < (int)fw ? w - x : (int)fw;
            psf_blit(px + (size_t)y0 * (size_t)stride + (size_t)x, stride,
                     g, frow, (uint32_t)fmag, (uint32_t)(y0 - y), (uint32_t)span,
                     (uint32_t)(y1 - y0), fg, bg);
        }
        x += cell_w; /* Match width/cut even when the PSF fallback draws '?' in one cell. */
    }
}

int panel_fonts_reload(void)
{
#ifdef CONFIG_FREETYPE
    if (ft_fonts && font_config_reload() > 0) {
        struct font_set *fresh = font_set_new(ft_lib, "monospace", 0, 0);
        if (fresh) {
            font_set_free(ft_fonts);
            ft_fonts = fresh;
            return 1;
        }
    }
#endif
    return 0;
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
    static int cached_had_name;
    double now = base_monotonic();
    int want_name = name && name[0];
    if (now - panel_containers_cached_at < 1.0 &&
        ((!want_name && !cached_had_name) ||
         (want_name && cached_had_name && strcmp(name, cached_name) == 0))) {
        if (ram) *ram = cached_ram;
        return cached_frozen;
    }
    int frozen = 0;
    DIR *dir = opendir("/sys/fs/cgroup");
    struct dirent *e;
    unsigned long long found_ram = 0;
    while (dir && (e = readdir(dir)) != NULL) {
        char path[320], text[128];
        if (strncmp(e->d_name, "app_", 4) != 0) {
            continue;
        }
        snprintf(path, sizeof path, "/sys/fs/cgroup/%.200s/cgroup.events", e->d_name);
        frozen += cgroup_populated(path) && cgroup_frozen(path);
        if (want_name && strcmp(e->d_name + 4, name) == 0) {
            snprintf(path, sizeof path, "/sys/fs/cgroup/%.200s/memory.current", e->d_name);
            int in = open(path, O_RDONLY | O_CLOEXEC);
            ssize_t n = in >= 0 ? read(in, text, sizeof text - 1) : -1;
            if (in >= 0) close(in);
            text[n > 0 ? n : 0] = '\0';
            found_ram = strtoull(text, NULL, 10);
        }
    }
    if (dir) closedir(dir);
    panel_containers_cached_at = now;
    cached_frozen = frozen;
    cached_ram = found_ram;
    cached_had_name = want_name;
    if (want_name) snprintf(cached_name, sizeof cached_name, "%s", name);
    else cached_name[0] = '\0';
    if (ram) *ram = found_ram;
    return frozen;
}

/* Optional: production panels pull status.c in with HOOK_BAR. */
extern void base_status_fields(struct status_fields *out) __attribute__((weak));
extern void base_status(const char *ime_tag, char *out, size_t size) __attribute__((weak));

void panel_snapshot_take(struct panel_snapshot *s, const char *title, const char *sub,
                         const char *ime, int compact_only)
{
    *s = (struct panel_snapshot){0};
    base_copy_z(s->title, sizeof s->title, title ? title : "");
    base_copy_z(s->sub, sizeof s->sub, sub ? sub : "");
    base_copy_z(s->ime, sizeof s->ime, ime ? ime : "");
    s->palette.bg = theme_argb(THEME_PANEL, PANEL_BG);
    s->palette.fg = theme_argb(THEME_FG, 0xFFD0D0D0u);
    s->palette.dim = theme_argb(THEME_DIM, 0xFF98A8C0u);
    s->palette.border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
    if (!compact_only && base_status_fields) {
        base_status_fields(&s->status_fields);
        s->have_status = 1;
    } else if (base_status) {
        base_status(ime, s->compact, sizeof s->compact);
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
    int bw, bh;
    panel_font_size(big, &bw, &bh);
    panel_text(px, w, h, stride, bw, (h - bh) / 2, "LOCachy", fg, bg, big);
    int lx = panel_text_width("LOCachy", big) + 2 * bw;
    hit(l, 0, lx < w ? lx : w, PANEL_BLOCK_LOCACHY); /* with the space on each side of it */
    l->mid_x0 = l->mid_x1 = lx;
    if (!row || s->compact[0]) {
        int x = w - panel_text_width(s->compact, big) - 2 * bw;
        if (s->compact[0] && x > lx) {
            panel_text(px, w, h, stride, x, (h - bh) / 2, s->compact, fg, bg, big);
            l->mid_x1 = x;
        }
        return;
    }
    int rw, rh;
    panel_font_size(row, &rw, &rh);
    int y0 = (h - 2 * rh) / 2;
    const struct status_fields *f = &s->status_fields;
    enum { RIGHT, LEFT };
    /* Placement order is also overflow priority: start at the right edge
     * with the clock, then fill the left from the logo towards the middle. */
    const struct {
        const char *top, *bottom;
        int side, min, visible; /* min in cells, so widths stay put as numbers change */
        enum panel_block id;
    } blocks[] = {
        { f->time, f->date, RIGHT, 14, s->have_status, PANEL_BLOCK_TIME },
        { f->battery, f->power, RIGHT, 12, s->have_status, PANEL_BLOCK_BATTERY },
        { f->network, f->address, RIGHT, 14, s->have_status, PANEL_BLOCK_NETWORK },
        { f->bluetooth, f->bt_device, RIGHT, 7, s->have_status && f->bluetooth[0], PANEL_BLOCK_BLUETOOTH },
        { f->volume, f->mic, RIGHT, 9, s->have_status, PANEL_BLOCK_VOLUME },
        { _("IME"), s->ime, RIGHT, 3, s->ime[0], PANEL_BLOCK_NONE }, /* the IME handles its own clicks */
        { s->title, s->sub, LEFT, 12, 1, PANEL_BLOCK_NONE },
        { f->memory, f->swap, LEFT, 14, s->have_status, PANEL_BLOCK_NONE },
        { f->cpu, f->temp, LEFT, 7, s->have_status, PANEL_BLOCK_NONE },
    };
    int right = w - rw, left = lx;
    int blocked[2] = {0};
    for (size_t i = 0; i < sizeof blocks / sizeof *blocks; i++) {
        int side = blocks[i].side;
        if (!blocks[i].visible || blocked[side]) continue;
        int width = blocks[i].min * rw;
        int top = panel_text_width(blocks[i].top, row), bottom = panel_text_width(blocks[i].bottom, row);
        if (top > width) width = top;
        if (bottom > width) width = bottom;
        int x = side == RIGHT ? right - width : left;
        if (side == RIGHT ? x < lx : x + width + gap > l->mid_x1 - (left > lx ? reserve : 0)) {
            blocked[side] = 1;
            continue;
        }
        hit(l, x, x + width, blocks[i].id);
        panel_text(px, w, h, stride, x, y0, blocks[i].top, fg, bg, row);
        panel_text(px, w, h, stride, x, y0 + rh, blocks[i].bottom, s->palette.dim, bg, row);
        if (side == RIGHT || left > lx) {
            int divider = x - (side == RIGHT ? gap - gap / 2 : gap / 2);
            panel_fill(px, w, h, stride, divider, inset, 1, h - 2 * inset, s->palette.border);
        }
        if (side == RIGHT) {
            l->mid_x1 = x;
            right = x - gap;
        } else {
            l->mid_x0 = left = x + width + gap;
        }
    }
}

/* Only panel_draw's compatibility adapter has a last-drawn layout. */
static struct panel_layout legacy_layout;

void panel_draw(uint32_t *px, int w, int h, int stride, const char *title, const char *sub,
                const char *ime, int reserve, int *mid_x0, int *mid_x1)
{
    struct panel_snapshot snapshot;
    panel_snapshot_take(&snapshot, title, sub, ime, !panel_font(h / 2, 0));
    panel_snapshot_draw(&snapshot, px, w, h, stride, reserve, &legacy_layout);
    *mid_x0 = legacy_layout.mid_x0;
    *mid_x1 = legacy_layout.mid_x1;
}

int panel_hits(struct panel_hit *out, int max)
{
    int n = legacy_layout.nhits < max ? legacy_layout.nhits : max;
    if (n > 0) memcpy(out, legacy_layout.hits, (size_t)n * sizeof *out);
    return n;
}
