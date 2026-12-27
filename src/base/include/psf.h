/* PSF1 and PSF2 console fonts (the format of the kernel's console and of
 * kbd's consolefonts), psf.c: one loader with bounds checks, one code point
 * to glyph lookup, and the Terminus pixel sizes, for the direct screen
 * (screen.c) and the status bar (panel.c). */
#ifndef LOCACHY_PSF_H
#define LOCACHY_PSF_H

#include <stdint.h>

#define PSF1_MAGIC 0x0436u     /* bytes 36 04 */
#define PSF2_MAGIC 0x864AB572u /* bytes 72 b5 4a 86 */
#define PSF_MAP_MAX 2048       /* Unicode table entries kept */
#define PSF_NO_GLYPH UINT32_MAX

/* The font's Unicode table: code point to glyph index; ASCII also direct. */
struct psf_unimap {
    struct { uint32_t cp, g; } map[PSF_MAP_MAX];
    int n;
    uint16_t ascii[128];
    uint8_t ascii_ok[128];
};

struct psf_font {
    uint8_t *data;          /* the whole file (malloc); the caller frees it */
    const uint8_t *glyphs;  /* the bitmaps, inside data */
    uint32_t count, w, h;   /* glyphs, and their size in font pixels */
    uint32_t bytes, row_bytes;
    struct psf_unimap uni;
};

/* The font in path, into *out; NULL, or why not (then *out is untouched). */
const char *psf_load(const char *path, struct psf_font *out);
/* The Unicode table's glyph index (identity when the font lacks a table).
 * Missing: PSF_NO_GLYPH, or the font's '?' then glyph 0 with substitute. */
uint32_t psf_glyph(const struct psf_unimap *m, uint32_t count, uint32_t cp, int substitute);
struct psf_rect { int x0, y0, x1, y1; };
struct psf_cell {
    int x, y, w, h, cells, mag; /* w/h are the scaled dimensions of one cell */
    uint32_t cp, plain, fg, bg, alpha;
    int ft_px, narrow_fallback, trim_left, descender_divisor;
};
/* Draw one cell (or a wide pair), returning any fallback glyph overhang. */
struct psf_rect psf_draw_cell(uint32_t *dst, int stride, struct psf_rect clip,
                              const struct psf_font *font, const struct psf_cell *cell);
/* The Terminus heights the programs draw, smallest first (make.sh installs
 * ter-uNN[nb].psf; above 32, one of half the height is drawn twice as
 * large): PSF_TERMINUS_SIZES of them, the i-th (clamped to the range). */
#define PSF_TERMINUS_SIZES 15
int psf_terminus_px(int i);

#endif
