/*
 * Fonts as fontconfig chooses them, as GTK, Qt and foot (fcft) find theirs:
 * a font set is fontconfig's sorted list for a family, a weight and a slant
 * (FcFontSort, after FcConfigSubstitute and FcDefaultSubstitute, so the
 * system's and the user's fonts.conf and the locale's language decide). Its
 * first font is the match; a character that font lacks comes from the first
 * font after it whose charset has it. fontconfig is initialised once per
 * process (FcInit), a set is sorted once, at its first use, a face opens when
 * a character first needs it, and which font has a character is remembered:
 * drawing looks nothing up again. Which fonts, and which of a CJK family's
 * variants a language gets, is fontconfig's configuration (tools/FONTS.md).
 */
#include "fontmatch.h"

#ifdef CONFIG_FREETYPE
#include "base.h"
#include FT_BITMAP_H
#include <fontconfig/fontconfig.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static inline unsigned div255_round(unsigned c)
{
    unsigned v = c + 128u;
    return (v + (v >> 8)) >> 8;
}

uint32_t glyph_mask_mix(uint32_t fg, uint32_t bg, unsigned a)
{
    if (a == 255u) return fg & 0xFFFFFFu;
    unsigned inv = 255u - a;
    unsigned r = div255_round(((fg >> 16) & 255u) * a + ((bg >> 16) & 255u) * inv);
    unsigned g = div255_round(((fg >> 8) & 255u) * a + ((bg >> 8) & 255u) * inv);
    unsigned b = div255_round((fg & 255u) * a + (bg & 255u) * inv);
    return (r << 16) | (g << 8) | b;
}

struct glyph_clip glyph_mask_blit(uint32_t *dst, int stride, struct glyph_clip clip,
                                  const struct font_glyph *g, int64_t x, int64_t y,
                                  uint32_t fg, const uint32_t *bg, uint32_t alpha_bits)
{
    if (!g || !g->alpha || x >= clip.x1 || y >= clip.y1) return (struct glyph_clip){ 0 };
    int64_t l = x > clip.x0 ? x : clip.x0, t = y > clip.y0 ? y : clip.y0;
    int64_t r = x + g->width < clip.x1 ? x + g->width : clip.x1;
    int64_t b = y + g->rows < clip.y1 ? y + g->rows : clip.y1;
    if (l >= r || t >= b) return (struct glyph_clip){ 0 };
    for (int64_t py = t; py < b; py++) {
        const uint8_t *mask = g->alpha + (size_t)(py - y) * g->width + (size_t)(l - x);
        uint32_t *line = dst + (size_t)py * (size_t)stride + (size_t)l;
        for (int64_t i = 0; i < r - l; i++)
            if (mask[i]) line[i] = alpha_bits | glyph_mask_mix(fg, bg ? *bg : line[i], mask[i]);
    }
    return (struct glyph_clip){ (int)l, (int)t, (int)r, (int)b };
}

#define SEEN 4096        /* code points remembered per set (direct mapped by cp % SEEN) */
#define GLYPH_CACHE 2048 /* rendered glyph bitmaps cached per set (4-way bucketed) */

struct glyph_entry {
    FT_Face face;
    FT_UInt glyph_id;
    int px;
    uint32_t stamp;
    uint8_t *alpha_buf;
    struct font_glyph glyph;
};

struct font_set {
    FT_Library library;
    FcPattern *pattern;  /* until sorted */
    FcFontSet *fonts;    /* sorted: NULL when there are none */
    FT_Face *faces;      /* each font's, once opened */
    unsigned char *tried;
    int sorted;
    struct { uint32_t key; int font; FT_UInt glyph; } seen[SEEN]; /* key: cp + 1 (0: empty); font -1: none has it */
    struct glyph_entry *glyphs;
    uint32_t glyph_clock;
};

struct font_set *font_set_new(FT_Library library, const char *family, int bold, int italic)
{
    struct font_set *set = calloc(1, sizeof *set);
    if (!set) return NULL;
    set->library = library;
    set->pattern = FcPatternCreate();
    if (!set->pattern || !FcPatternAddString(set->pattern, FC_FAMILY, (const FcChar8 *)family) ||
        (bold && !FcPatternAddInteger(set->pattern, FC_WEIGHT, FC_WEIGHT_BOLD)) ||
        (italic && !FcPatternAddInteger(set->pattern, FC_SLANT, FC_SLANT_ITALIC))) {
        font_set_free(set);
        return NULL;
    }
    return set;
}

void font_set_free(struct font_set *set)
{
    if (!set) return;
    if (set->glyphs) {
        for (int i = 0; i < GLYPH_CACHE; i++) {
            free(set->glyphs[i].alpha_buf);
        }
        free(set->glyphs);
    }
    for (int i = 0; set->faces && i < set->fonts->nfont; i++) {
        if (set->faces[i]) FT_Done_Face(set->faces[i]);
    }
    if (set->fonts) FcFontSetDestroy(set->fonts);
    if (set->pattern) FcPatternDestroy(set->pattern);
    free(set->faces);
    free(set->tried);
    free(set);
}

static int initialised; /* FcInit has read the configuration */

/* Reload changed configuration; existing sets still hold the old fonts. */
static int font_config_reload(void)
{
    if (!initialised || FcConfigUptoDate(NULL)) return 0;
    return FcInitReinitialize() ? 1 : -1;
}

static int sorted(struct font_set *set)
{
    if (set->sorted) return set->fonts != NULL;
    set->sorted = 1;
    FcResult result;
    if (!initialised) {
        if (!FcInit()) return 0;
        initialised = 1;
    }
    if (!FcConfigSubstitute(NULL, set->pattern, FcMatchPattern)) return 0;
    FcDefaultSubstitute(set->pattern);
    set->fonts = FcFontSort(NULL, set->pattern, FcTrue, NULL, &result);
    FcPatternDestroy(set->pattern);
    set->pattern = NULL;
    if (set->fonts && set->fonts->nfont > 0) {
        set->faces = calloc((size_t)set->fonts->nfont, sizeof *set->faces);
        set->tried = calloc((size_t)set->fonts->nfont, 1);
    }
    if (!set->faces || !set->tried) {
        free(set->faces);
        free(set->tried);
        set->faces = NULL;
        set->tried = NULL;
        if (set->fonts) FcFontSetDestroy(set->fonts);
        set->fonts = NULL;
    }
    return set->fonts != NULL;
}

static FT_Face open_font(struct font_set *set, int i)
{
    if (set->tried[i]) return set->faces[i];
    set->tried[i] = 1;
    FcPattern *font = set->fonts->fonts[i];
    FcChar8 *file;
    FcBool flag;
    int index = 0;
    if (FcPatternGetString(font, FC_FILE, 0, &file) != FcResultMatch ||
        (FcPatternGetBool(font, FC_SCALABLE, 0, &flag) == FcResultMatch && !flag) ||
        (FcPatternGetBool(font, FC_COLOR, 0, &flag) == FcResultMatch && flag)) {
        return NULL;
    }
    FcPatternGetInteger(font, FC_INDEX, 0, &index);
    FT_Face face;
    if (FT_New_Face(set->library, (const char *)file, index, &face) != 0) return NULL;
    if (FT_Select_Charmap(face, FT_ENCODING_UNICODE) != 0) {
        FT_Done_Face(face);
        return NULL;
    }
    return set->faces[i] = face;
}

FT_Face font_set_primary(struct font_set *set)
{
    if (!set || !sorted(set)) return NULL;
    for (int i = 0; i < set->fonts->nfont; i++) {
        FT_Face face = open_font(set, i);
        if (face) return face;
    }
    return NULL;
}

FT_Face font_set_face(struct font_set *set, uint32_t cp, int px, FT_UInt *glyph)
{
    *glyph = 0;
    if (!set || !sorted(set)) return NULL;
    uint32_t key = cp + 1u;
    unsigned slot = cp % SEEN;
    int found = -1;
    FT_UInt gid = 0;
    if (set->seen[slot].key == key) {
        found = set->seen[slot].font;
        gid = set->seen[slot].glyph;
    } else {
        for (int i = 0; i < set->fonts->nfont && found < 0; i++) {
            FcCharSet *chars;
            if (FcPatternGetCharSet(set->fonts->fonts[i], FC_CHARSET, 0, &chars) != FcResultMatch ||
                !FcCharSetHasChar(chars, cp)) {
                continue;
            }
            FT_Face face = open_font(set, i);
            if (face) {
                FT_UInt g = FT_Get_Char_Index(face, cp);
                if (g) {
                    found = i;
                    gid = g;
                }
            }
        }
        set->seen[slot].key = key;
        set->seen[slot].font = found;
        set->seen[slot].glyph = gid;
    }
    if (found < 0) return NULL;
    FT_Face face = set->faces[found];
    if (px > 0 && face->size->metrics.y_ppem != px && FT_Set_Pixel_Sizes(face, 0, (FT_UInt)px) != 0) return NULL;
    *glyph = gid;
    return face;
}

static int normalize_bitmap(FT_Library library, const FT_Bitmap *bm, uint8_t **out_buf)
{
    *out_buf = NULL;
    if (bm->width == 0 || bm->rows == 0 || !bm->buffer) return 0;
    if (bm->width > UINT16_MAX || bm->rows > UINT16_MAX || bm->width > SIZE_MAX / bm->rows) return -1;
    size_t n = (size_t)bm->width * bm->rows;
    uint8_t *buf = malloc(n);
    if (!buf) return -1;
    unsigned denom = bm->pixel_mode == FT_PIXEL_MODE_MONO ? 1 :
                     bm->pixel_mode == FT_PIXEL_MODE_GRAY && bm->num_grays > 1 ? bm->num_grays - 1 : 0;
    if (denom) {
        FT_Bitmap target = {0};
        FT_Error error = FT_Bitmap_Convert(library, bm, &target, 1);
        if (!error) {
            size_t w = bm->width, r = bm->rows;
            size_t stride = target.pitch < 0 ? (size_t)-(int64_t)target.pitch : (size_t)target.pitch;
            for (size_t y = 0; y < r; y++) {
                const uint8_t *src = target.buffer + (target.pitch < 0 ? r - 1 - y : y) * stride;
                uint8_t *dst = buf + y * w;
                if (denom == 255) memcpy(dst, src, w);
                else for (size_t x = 0; x < w; x++) dst[x] = (uint8_t)(src[x] * 255u / denom);
            }
        }
        FT_Bitmap_Done(library, &target);
        if (error) { free(buf); return -1; }
    } else {
        memset(buf, 0, n);
    }
    *out_buf = buf;
    return 0;
}

const struct font_glyph *font_face_glyph(struct font_set *set, FT_Face face, FT_UInt glyph, int px)
{
    if (!set || !face) return NULL;
    int eff_px = px > 0 ? px : (face->size ? (int)face->size->metrics.y_ppem : 0);
    if (!set->glyphs) {
        set->glyphs = calloc(GLYPH_CACHE, sizeof *set->glyphs);
        if (!set->glyphs) return NULL;
    }
    uintptr_t fp = (uintptr_t)face;
    uint64_t x = (uint64_t)(fp >> 3) ^ ((uint64_t)glyph * 2654435761ull) ^ ((uint64_t)(uint32_t)eff_px * 40503ull);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    unsigned h = (unsigned)x & (GLYPH_CACHE - 1);
    struct glyph_entry *victim = &set->glyphs[h];
    for (unsigned step = 0; step < 4; step++) {
        struct glyph_entry *e = &set->glyphs[(h + step) & (GLYPH_CACHE - 1)];
        if (e->face == face && e->glyph_id == glyph && e->px == eff_px) {
            e->stamp = ++set->glyph_clock;
            return &e->glyph;
        }
        if (!e->face) {
            victim = e;
            break;
        }
        if (victim->face && (int32_t)(e->stamp - victim->stamp) < 0) {
            victim = e;
        }
    }
    if (px > 0 && (!face->size || face->size->metrics.y_ppem != px)) {
        if (FT_Set_Pixel_Sizes(face, 0, (FT_UInt)px) != 0) return NULL;
    }
    if (FT_Load_Glyph(face, glyph, FT_LOAD_DEFAULT) != 0 ||
        FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0) {
        return NULL;
    }
    FT_GlyphSlot slot = face->glyph;
    FT_Bitmap *bm = &slot->bitmap;
    uint8_t *buf = NULL;
    if (normalize_bitmap(set->library, bm, &buf) != 0) return NULL;
    free(victim->alpha_buf);
    victim->face = face;
    victim->glyph_id = glyph;
    victim->px = eff_px;
    victim->stamp = ++set->glyph_clock;
    victim->alpha_buf = buf;
    victim->glyph.width = buf ? (uint16_t)bm->width : 0;
    victim->glyph.rows = buf ? (uint16_t)bm->rows : 0;
    victim->glyph.left = base_clamp(slot->bitmap_left, INT16_MIN, INT16_MAX);
    victim->glyph.top = base_clamp(slot->bitmap_top, INT16_MIN, INT16_MAX);
    FT_Pos advance = slot->advance.x / 64 + (slot->advance.x % 64 > 0);
    victim->glyph.advance_x = advance < INT16_MIN ? INT16_MIN : advance > INT16_MAX ? INT16_MAX : advance;
    victim->glyph.has_advance = slot->advance.x != 0 ? 1 : 0;
    victim->glyph.alpha = buf;
    return &victim->glyph;
}

const struct font_glyph *font_set_glyph(struct font_set *set, uint32_t cp, int px)
{
    FT_UInt glyph = 0;
    FT_Face face = font_set_face(set, cp, px, &glyph);
    if (!face) return NULL;
    return font_face_glyph(set, face, glyph, px);
}

static FT_Library mono_lib;
static struct font_set *mono_set;
static int mono_tried;

struct font_set *font_mono_set(void)
{
    if (!mono_tried) {
        mono_tried = 1;
        if (FT_Init_FreeType(&mono_lib) == 0)
            mono_set = font_set_new(mono_lib, "monospace", 0, 0);
    }
    return mono_set;
}

int font_mono_reload(void)
{
    if (mono_set && font_config_reload() > 0) {
        struct font_set *fresh = font_set_new(mono_lib, "monospace", 0, 0);
        if (fresh) {
            font_set_free(mono_set);
            mono_set = fresh;
            return 1;
        }
    }
    return 0;
}

int font_lang_present(const char *lang)
{
    FcConfig *config = FcInitLoadConfigAndFonts();
    if (!config) return -1;
    FcPattern *pattern = FcPatternCreate();
    FcLangSet *langs = FcLangSetCreate();
    FcObjectSet *objects = FcObjectSetBuild(FC_FILE, (char *)NULL);
    int present = -1;
    if (pattern && langs && objects && FcLangSetAdd(langs, (const FcChar8 *)lang) &&
        FcPatternAddLangSet(pattern, FC_LANG, langs)) {
        FcFontSet *fonts = FcFontList(config, pattern, objects);
        present = fonts && fonts->nfont > 0;
        if (fonts) FcFontSetDestroy(fonts);
    }
    if (objects) FcObjectSetDestroy(objects);
    if (langs) FcLangSetDestroy(langs);
    if (pattern) FcPatternDestroy(pattern);
    FcConfigDestroy(config);
    return present;
}

#else

int font_lang_present(const char *lang)
{
    (void)lang;
    return -1;
}

#endif
