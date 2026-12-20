/*
 * Fonts as fontconfig chooses them (tools/FONTS.md), for the programs built
 * with FreeType (CONFIG_FREETYPE: glibc). Process 1 and the static musl
 * programs draw PSF fonts only and never link fontconfig.
 */
#ifndef FONTMATCH_H
#define FONTMATCH_H

/* Whether fontconfig has a font for the language lang (a tag as fontconfig
 * has them: "zh", "zh-cn", "ja"), as fc-list :lang=LANG lists them, with the
 * configuration read afresh, so fonts installed since are seen: 1 yes, 0 no,
 * -1 no fontconfig (a build without FreeType, or it cannot be read). */
int font_lang_present(const char *lang);

#ifdef CONFIG_FREETYPE
#include <stdint.h>
#include <ft2build.h>
#include FT_FREETYPE_H

struct font_set;

/* fontconfig's fonts for family ("monospace", or a family's name) of that
 * weight and slant, sorted as FcFontSort sorts them after the system's and
 * the user's configuration (fonts.conf) and the locale's language (FC_LANG,
 * LC_ALL, LC_CTYPE, LANG), trimmed to those that add characters. Sorted at
 * its first use, once. Its faces open when first needed, in library, and stay
 * open until font_set_free (before the library is done). NULL: no memory. */
struct font_set *font_set_new(FT_Library library, const char *family, int bold, int italic);
void font_set_free(struct font_set *set);

/* First usable fontconfig face (NULL if none), at px pixels (0: unchanged).
 * A non-NULL glyph requests cp: skip faces without it and return its glyph index
 * (0 on failure). Repeated searches for cp reuse the cached match or miss. */
FT_Face font_set_face(struct font_set *set, uint32_t cp, int px, FT_UInt *glyph);

struct font_glyph {
    uint16_t width;
    uint16_t rows;
    int16_t left;
    int16_t top;
    int16_t advance_x;     /* rounded up to integer pixels */
    uint8_t has_advance;   /* 1 if glyph slot advance.x != 0 */
    const uint8_t *alpha;  /* width * rows bytes, normalized 0..255; NULL when width==0 || rows==0 */
};

struct glyph_clip { int x0, y0, x1, y1; };
/* Clip against destination pixel bounds. NULL bg blends onto each pixel;
 * otherwise use the supplied background. Nonzero coverage sets alpha_bits
 * (opaque ARGB or zero for XRGB); zero coverage leaves the pixel alone.
 * Returns the clipped bounds or an empty rectangle. Stride is in pixels. */
struct glyph_clip glyph_mask_blit(uint32_t *dst, int stride, struct glyph_clip clip,
                                  const struct font_glyph *g, int64_t x, int64_t y,
                                  uint32_t fg, const uint32_t *bg, uint32_t alpha_bits);

const struct font_glyph *font_set_glyph(struct font_set *set, uint32_t cp, int px);
const struct font_glyph *font_face_glyph(struct font_set *set, FT_Face face, FT_UInt glyph, int px);
/* Shared "monospace" font set and FT_Library for screen_text and panel_text. */
struct font_set *font_mono_set(void);
int font_mono_reload(void);
#endif

#endif
