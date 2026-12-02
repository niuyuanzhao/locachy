/* FreeType content fonts, independent of screen.c's system text and bar. */
#include "font.h"
#include "base.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

int content_font_char_cells(uint32_t cp)
{
    return base_unicode_char_cells(cp);
}

/* Never read beyond the first NUL, even for a truncated multibyte sequence. */
static uint32_t next_cp(const unsigned char **text)
{
    const unsigned char *p = *text;
    uint32_t cp = *p;
    *text = p + 1;
    if (cp < 0x80) return cp;
    int bytes = cp >= 0xC2 && cp <= 0xDF ? 2 : cp >= 0xE0 && cp <= 0xEF ? 3 :
                cp >= 0xF0 && cp <= 0xF4 ? 4 : 0;
    if (!bytes) return 0xFFFD;
    cp &= (1u << (7 - bytes)) - 1;
    for (int i = 1; i < bytes; i++) {
        if (!p[i] || (p[i] & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if ((bytes == 2 && cp < 0x80) || (bytes == 3 && cp < 0x800) ||
        (bytes == 4 && cp < 0x10000) || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
        return 0xFFFD;
    *text = p + bytes;
    return cp;
}

int content_font_text_cells(const char *utf8)
{
    if (!utf8) return 0;
    const unsigned char *p = (const unsigned char *)utf8;
    int cells = 0;
    while (*p) {
        int n = content_font_char_cells(next_cp(&p));
        if (cells > INT_MAX - n) return INT_MAX;
        cells += n;
    }
    return cells;
}

#ifdef CONFIG_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_ADVANCES_H
#include <stdlib.h>
#include <string.h>

#include "fontmatch.h"

/* The regular face: fontconfig's match for monospace, or an explicit path's
 * face. Bold, oblique and bold oblique: the same family's real ones, as
 * fontconfig matches them. A character a face lacks comes from fontconfig's
 * fallbacks for that family and style (fontmatch.c, tools/FONTS.md). */
struct content_font {
    FT_Library library;
    FT_Face faces[4];                 /* regular, bold, oblique, bold oblique */
    FT_Face own;                      /* an explicit path's regular face; the others are the sets' */
    struct font_set *sets[4];         /* fontconfig's fonts for each style */
    FT_Face cjk[2];                   /* where CJK ideographs fall back, regular and real bold (no
                                         fake oblique): measured into the line, so wide text fits */
    int size_px, cell_w, cell_h, baseline;
    uint32_t *pixels;
    size_t capacity;
};

#define IDEOGRAPH 0x4E00 /* the first CJK unified ideograph, whose fallback the line fits */

static FT_Face open_face(FT_Library library, const char *path)
{
    FT_Face face = NULL;
    if (FT_New_Face(library, path, 0, &face)) return NULL;
    if (!FT_IS_FIXED_WIDTH(face) || FT_Select_Charmap(face, FT_ENCODING_UNICODE)) {
        FT_Done_Face(face);
        return NULL;
    }
    return face;
}

static int pixels_up(FT_Pos value) { return (int)((value + 63) / 64); }

/* A cell: a fixed-width face's advance; else (a monospace family whose own
 * flag says otherwise, as Noto Sans Mono's does) its widest printable ASCII
 * character. */
static int cell_width(FT_Face face)
{
    if (FT_IS_FIXED_WIDTH(face)) return pixels_up(face->size->metrics.max_advance);
    int width = 0;
    for (FT_ULong c = 0x21; c < 0x7F; c++) {
        FT_Fixed advance;
        FT_UInt glyph = FT_Get_Char_Index(face, c);
        if (glyph && !FT_Get_Advance(face, glyph, FT_LOAD_DEFAULT, &advance)) {
            int w = (int)((advance + 0xFFFF) >> 16);
            if (w > width) width = w;
        }
    }
    return width;
}

static void measure(struct content_font *font)
{
    int ascent = 0, descent = 0, height = 0, width = 0;
    for (int i = 0; i < 6; i++) {
        FT_Face face = i < 4 ? font->faces[i] : font->cjk[i - 4];
        if (!face) continue;
        FT_Size_Metrics *m = &face->size->metrics;
        int a = pixels_up(m->ascender), d = pixels_up(-m->descender);
        int h = pixels_up(m->height), w = i < 4 ? cell_width(face) : 0;
        if (a > ascent) ascent = a;
        if (d > descent) descent = d;
        if (h > height) height = h;
        if (w > width) width = w;
    }
    if (height < ascent + descent) height = ascent + descent;
    font->cell_w = width > 0 ? width : 1;
    font->cell_h = height > 0 ? height : 1;
    font->baseline = ascent + (font->cell_h - ascent - descent) / 2;
}

int content_font_set_size_px(struct content_font *font, int size_px)
{
    if (!font) return -1;
    if (size_px < CONTENT_FONT_MIN_PX) size_px = CONTENT_FONT_MIN_PX;
    if (size_px > CONTENT_FONT_MAX_PX) size_px = CONTENT_FONT_MAX_PX;
    if (font->size_px == size_px) return 0;
    for (int i = 0; i < 4; i++) {
        FT_Face face = font->faces[i];
        if (!face || !FT_Set_Pixel_Sizes(face, 0, (FT_UInt)size_px)) continue;
        /* Every face remains at the old size if the change cannot be made. */
        for (int j = 0; j < 4; j++) {
            FT_Face old = font->faces[j];
            if (old && font->size_px) FT_Set_Pixel_Sizes(old, 0, (FT_UInt)font->size_px);
        }
        return -1;
    }
    font->size_px = size_px;
    for (int i = 0; i < 2; i++) {
        FT_UInt glyph;
        font->cjk[i] = font_set_face(font->sets[i], IDEOGRAPH, size_px, &glyph);
    }
    measure(font);
    return 0;
}

struct content_font *content_font_new(const char *path, int size_px)
{
    struct content_font *font = calloc(1, sizeof *font);
    if (!font) return NULL;
    if (FT_Init_FreeType(&font->library)) {
        free(font);
        return NULL;
    }
    if (path && *path) {
        font->own = font->faces[0] = open_face(font->library, path);
        if (font->own) {
            font->sets[0] = font_set_new(font->library, font->own->family_name ?
                                         font->own->family_name : "monospace", 0, 0);
        }
    } else {
        font->sets[0] = font_set_new(font->library, "monospace", 0, 0);
        font->faces[0] = font_set_primary(font->sets[0]);
    }
    if (!font->faces[0] || !font->sets[0]) { content_font_free(font); return NULL; }
    const char *family = font->faces[0]->family_name;
    for (int i = 1; i < 4; i++) {
        font->sets[i] = font_set_new(font->library, family ? family : "monospace",
                                     i & CONTENT_FONT_BOLD, i & CONTENT_FONT_ITALIC);
        if (!font->sets[i]) { content_font_free(font); return NULL; }
        /* The family's own style only: never another family's, nor the
         * regular face standing in for it. */
        FT_Face face = font_set_primary(font->sets[i]);
        if (face && family && face->family_name && !strcmp(face->family_name, family) &&
            !(i & CONTENT_FONT_BOLD) == !(face->style_flags & FT_STYLE_FLAG_BOLD) &&
            !(i & CONTENT_FONT_ITALIC) == !(face->style_flags & FT_STYLE_FLAG_ITALIC)) {
            font->faces[i] = face;
        }
    }
    if (content_font_set_size_px(font, size_px)) { content_font_free(font); return NULL; }
    return font;
}

void content_font_free(struct content_font *font)
{
    if (!font) return;
    for (int i = 0; i < 4; i++) font_set_free(font->sets[i]);
    if (font->own) FT_Done_Face(font->own);
    FT_Done_FreeType(font->library);
    free(font->pixels);
    free(font);
}

int content_font_size_px(const struct content_font *font) { return font ? font->size_px : 0; }

void content_font_metrics(const struct content_font *font, int *cell_w, int *cell_h, int *baseline)
{
    if (cell_w) *cell_w = font ? font->cell_w : 0;
    if (cell_h) *cell_h = font ? font->cell_h : 0;
    if (baseline) *baseline = font ? font->baseline : 0;
}

static FT_Face style_face(const struct content_font *font, unsigned style)
{
    unsigned index = style & (CONTENT_FONT_BOLD | CONTENT_FONT_ITALIC);
    if (font->faces[index]) return font->faces[index];
    if ((index & CONTENT_FONT_BOLD) && font->faces[CONTENT_FONT_BOLD])
        return font->faces[CONTENT_FONT_BOLD];
    if ((index & CONTENT_FONT_ITALIC) && font->faces[CONTENT_FONT_ITALIC])
        return font->faces[CONTENT_FONT_ITALIC];
    return font->faces[0];
}

static FT_Face glyph_face(const struct content_font *font, FT_Face selected,
                          uint32_t cp, unsigned style, FT_UInt *glyph)
{
    *glyph = FT_Get_Char_Index(selected, cp);
    if (*glyph) return selected;
    if (selected != font->faces[0]) {
        *glyph = FT_Get_Char_Index(font->faces[0], cp);
        if (*glyph) return font->faces[0];
    }
    /* fontconfig's fallbacks, bold ones for bold text (CJK families have
     * real bold faces); no fake oblique. */
    FT_Face face = NULL;
    if (style & CONTENT_FONT_BOLD) face = font_set_face(font->sets[CONTENT_FONT_BOLD], cp, font->size_px, glyph);
    if (!face) face = font_set_face(font->sets[0], cp, font->size_px, glyph);
    if (face) return face;
    *glyph = 0;
    return selected;                   /* glyph 0 is its real .notdef */
}

static inline unsigned div255_round(unsigned c)
{
    unsigned v = c + 128u;
    return (v + (v >> 8)) >> 8;
}

static uint32_t blend(uint32_t fg, uint32_t bg, unsigned alpha)
{
    if (alpha == 255u) return fg & 0xFFFFFFu;
    if (alpha == 0u) return bg & 0xFFFFFFu;
    unsigned inv = 255u - alpha;
    unsigned r = div255_round(((fg >> 16) & 255u) * alpha + ((bg >> 16) & 255u) * inv);
    unsigned g = div255_round(((fg >> 8) & 255u) * alpha + ((bg >> 8) & 255u) * inv);
    unsigned b = div255_round((fg & 255u) * alpha + (bg & 255u) * inv);
    return (r << 16) | (g << 8) | b;
}

__attribute__((unused))
static unsigned coverage(const FT_Bitmap *bitmap, unsigned x, unsigned y)
{
    /* A negative pitch means the first stored row is the bottom row. */
    size_t pitch = bitmap->pitch < 0 ? (size_t)-(int64_t)bitmap->pitch : (size_t)bitmap->pitch;
    const unsigned char *row = bitmap->buffer +
        (bitmap->pitch < 0 ? bitmap->rows - 1 - y : y) * pitch;
    if (bitmap->pixel_mode == FT_PIXEL_MODE_MONO) return (row[x / 8] & (0x80u >> (x % 8))) ? 255 : 0;
    if (bitmap->pixel_mode == FT_PIXEL_MODE_GRAY && bitmap->num_grays > 1)
        return (unsigned)row[x] * 255 / (bitmap->num_grays - 1);
    return 0;
}

static int64_t max64(int64_t a, int64_t b) { return a > b ? a : b; }
static int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }

void content_font_draw(struct content_font *font, int x, int y, const char *utf8,
                       int clip_x, int clip_y, int clip_w, int clip_h,
                       uint32_t fg, uint32_t bg, unsigned style)
{
    if (!font || !utf8 || clip_w <= 0 || clip_h <= 0) return;
    int cells = content_font_text_cells(utf8), screen_w = 0, screen_h = 0;
    if (!cells) return;
    screen_pixels(&screen_w, &screen_h);
    int64_t left = max64(max64(x, clip_x), 0);
    int64_t top = max64(max64(y, clip_y), 0);
    int64_t right = min64(min64((int64_t)x + (int64_t)cells * font->cell_w,
                               (int64_t)clip_x + clip_w), screen_w);
    int64_t bottom = min64(min64((int64_t)y + font->cell_h, (int64_t)clip_y + clip_h), screen_h);
    if (right <= left || bottom <= top) return;
    int width = (int)(right - left), height = (int)(bottom - top);
    /* One fill per draw, as test-content-font.c counts it; the blit below covers the same rectangle. */
    screen_fill_px((int)left, (int)top, width, height, bg);
    if ((size_t)width > SIZE_MAX / sizeof *font->pixels / (size_t)height) return;
    size_t count = (size_t)width * (size_t)height;
    if (font->capacity < count) {
        uint32_t *pixels = realloc(font->pixels, count * sizeof *pixels);
        if (!pixels) return;
        font->pixels = pixels;
        font->capacity = count;
    }
    uint32_t bg_rgb = bg & 0xFFFFFFu;
    uint32_t fg_rgb = fg & 0xFFFFFFu;
    for (size_t i = 0; i < count; i++) font->pixels[i] = bg_rgb;
    FT_Face selected = style_face(font, style);
    int64_t pen = x, previous = x;
    int previous_cells = 1, have_previous = 0;
    const unsigned char *p = (const unsigned char *)utf8;
    while (*p) {
        uint32_t cp = next_cp(&p);
        if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) cp = 0xFFFD;
        int advance = content_font_char_cells(cp);
        int64_t origin = advance ? pen : previous;
        if (advance) {
            previous = pen;
            previous_cells = advance;
            have_previous = 1;
            pen += (int64_t)advance * font->cell_w;
        } else if (!have_previous) continue;
        /* Keep one cell of overhang at either clip edge for real italics. */
        if (origin >= right + font->cell_w) break;
        if (origin + (int64_t)previous_cells * font->cell_w < left - font->cell_w) continue;
        FT_UInt glyph;
        FT_Face face = glyph_face(font, selected, cp, style, &glyph);
        if (!advance && !glyph) continue; /* format/missing marks are not tofu */
        const struct font_glyph *g = font_face_glyph(font->sets[0], face, glyph, font->size_px);
        if (!g || !g->alpha) continue;
        int64_t gx = origin + g->left;
        /* FreeType's zero-advance accents have an origin after their base. */
        if (!advance && !g->has_advance) gx += (int64_t)previous_cells * font->cell_w;
        if (advance == 2) {
            int64_t delta = ((int64_t)2 * font->cell_w - g->advance_x) / 2;
            gx += delta;
        }
        int64_t gy = (int64_t)y + font->baseline - g->top;
        int64_t bx0 = max64(left, gx), by0 = max64(top, gy);
        int64_t bx1 = min64(right, gx + g->width), by1 = min64(bottom, gy + g->rows);
        if (bx0 >= bx1 || by0 >= by1) continue;
        size_t gw = (size_t)g->width;
        for (int64_t py = by0; py < by1; py++) {
            const uint8_t *arow = g->alpha + (size_t)(py - gy) * gw + (size_t)(bx0 - gx);
            uint32_t *dst = font->pixels + (size_t)(py - top) * (size_t)width + (size_t)(bx0 - left);
            size_t span = (size_t)(bx1 - bx0);
            for (size_t i = 0; i < span; i++) {
                unsigned alpha = arow[i];
                if (alpha == 255u) dst[i] = fg_rgb;
                else if (alpha) dst[i] = blend(fg_rgb, dst[i], alpha);
            }
        }
    }
    if (style & CONTENT_FONT_UNDERLINE) {
        int offset = pixels_up(-FT_MulFix(selected->underline_position, selected->size->metrics.y_scale));
        int thickness = pixels_up(FT_MulFix(selected->underline_thickness, selected->size->metrics.y_scale));
        if (thickness < 1) thickness = 1;
        int64_t uy = min64((int64_t)y + font->baseline + offset, (int64_t)y + font->cell_h - thickness);
        int64_t uy0 = max64(top, uy), uy1 = min64(bottom, uy + thickness);
        for (int64_t py = uy0; py < uy1; py++)
            for (int px = 0; px < width; px++)
                font->pixels[(size_t)(py - top) * (size_t)width + (size_t)px] = fg_rgb;
    }
    screen_blit((int)left, (int)top, width, height, font->pixels, width);
}

#else

struct content_font { int unavailable; };
struct content_font *content_font_new(const char *path, int size_px)
{ (void)path; (void)size_px; return NULL; }
void content_font_free(struct content_font *font) { (void)font; }
int content_font_set_size_px(struct content_font *font, int size_px)
{ (void)font; (void)size_px; return -1; }
int content_font_size_px(const struct content_font *font) { (void)font; return 0; }
void content_font_metrics(const struct content_font *font, int *cell_w, int *cell_h, int *baseline)
{
    (void)font;
    if (cell_w) *cell_w = 0;
    if (cell_h) *cell_h = 0;
    if (baseline) *baseline = 0;
}
void content_font_draw(struct content_font *font, int x, int y, const char *utf8,
                       int clip_x, int clip_y, int clip_w, int clip_h,
                       uint32_t fg, uint32_t bg, unsigned style)
{
    (void)font; (void)x; (void)y; (void)utf8;
    (void)clip_x; (void)clip_y; (void)clip_w; (void)clip_h;
    (void)fg; (void)bg; (void)style;
}
#endif
