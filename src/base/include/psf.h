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
/* The glyph index of cp: from the Unicode table, or, in a font without one,
 * the code itself; PSF_NO_GLYPH if the font does not have it. */
uint32_t psf_glyph_find(const struct psf_unimap *m, uint32_t count, uint32_t cp);
/* As psf_glyph_find, with the font's '?' (else glyph 0) for a missing one. */
uint32_t psf_glyph(const struct psf_unimap *m, uint32_t count, uint32_t cp);
/* Copy a left-aligned, clipped span of a scaled glyph. top is the number
 * of scaled source rows skipped; w, h and destination stride are pixels. */
void psf_blit(uint32_t *dst, uint32_t stride, const uint8_t *bits, uint32_t row_bytes,
              uint32_t mag, uint32_t top, uint32_t w, uint32_t h, uint32_t fg, uint32_t bg);
/* The Terminus heights the programs draw, smallest first (make.sh installs
 * ter-uNN[nb].psf; above 32, one of half the height is drawn twice as
 * large): PSF_TERMINUS_SIZES of them, the i-th (clamped to the range). */
#define PSF_TERMINUS_SIZES 15
int psf_terminus_px(int i);

#endif
