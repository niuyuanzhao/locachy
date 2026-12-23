/*
 * test-fonts CASE: fontmatch.c, and the bar's wide characters (panel.c),
 * against the fixture configuration FONTCONFIG_FILE names (font-fixtures.sh
 * makes them, each with a fonts directory of its own): no font file's path
 * is known here. PRIMARY is the family the configuration makes monospace,
 * CJK part of the name of the family U+4E2D should come from ("-": none).
 * CASE reload: see reload().
 */
#include "../base/fontmatch.c"
#include "base.h"
#undef TABLET_STATE
#define TABLET_STATE "/nonexistent"
#include "../base/panel.c"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void base_status(const char *ime, char *out, size_t size)
{
    (void)ime;
    snprintf(out, size, "status");
}

int base_status_fields(struct status_fields *s)
{
    memset(s, 0, sizeof *s);
    return 0;
}

static const char *env(const char *name)
{
    const char *value = getenv(name);
    if (!value || !*value) {
        fprintf(stderr, "test-fonts: %s is not set\n", name);
        exit(2);
    }
    return value;
}

static int seen_font(const struct font_set *fs, uint32_t cp)
{
    unsigned slot = cp % SEEN;
    return fs->seen[slot].key == cp + 1 ? fs->seen[slot].font : -2;
}

/* A bar font as panel_font loads one (blank PSF glyphs), with the FreeType
 * part panel_font sets up. */
static struct panel_font *bar_font(void)
{
    static uint8_t blank[256 * 2 * 16];
    struct panel_font *f = &fonts[0];
    memset(f, 0, sizeof *f);
    f->loaded = 1;
    f->size = 16;
    f->mag = 1;
    f->psf.w = 8;
    f->psf.h = 16;
    f->psf.row_bytes = 1;
    f->psf.bytes = 16;
    f->psf.count = 256;
    f->psf.glyphs = blank;
    mono_tried = 1;
    assert(FT_Init_FreeType(&mono_lib) == 0);
    mono_set = font_set_new(mono_lib, "monospace", 0, 0);
    assert(mono_set);
    f->ft_px = (int)f->psf.h - 1;
    return f;
}

/* The pixels U+4E2D's two cells have inked. */
static int bar_ink(const struct panel_font *f)
{
    static uint32_t px[64 * 16];
    for (size_t i = 0; i < sizeof px / sizeof *px; i++) px[i] = 0xFF000000u;
    panel_text(px, 64, 16, 64, 0, 0, "\xE4\xB8\xAD" "A", 0xFFFFFFFFu, 0xFF000000u, f);
    int ink = 0;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) ink += px[y * 64 + x] != 0xFF000000u;
    assert(panel_text_width("\xE4\xB8\xAD" "A", f) == 3 * 8);
    return ink;
}

static void bar_done(void)
{
    font_set_free(mono_set);
    mono_set = NULL;
    FT_Done_FreeType(mono_lib);
    mono_lib = NULL;
    mono_tried = 0;
}

/* The bar draws a wide character from fontconfig's fonts at its rows'
 * height, or the PSF '?' (blank here) when no font has it. */
static void bar_text(const char *name, int want_cjk)
{
    int ink = bar_ink(bar_font());
    assert(want_cjk ? ink > 0 : ink == 0);
    printf("PASS %s: the bar draws U+4E2D in two cells %s\n", name,
           want_cjk ? "from fontconfig's CJK fallback" : "as its PSF '?' (no CJK font)");
    bar_done();
}

/* test-fonts reload: the configuration's fonts directory FONT_DIR has no CJK
 * font; once FONT_ADD is linked into it, the bar's SIGHUP (panel_fonts_reload)
 * reads fontconfig again and draws CJK, as after settings installed the CJK
 * fonts with Chinese Pinyin. */
static int reload(void)
{
    const char *dir = env("FONT_DIR"), *add = env("FONT_ADD");
    const struct panel_font *f = bar_font();
    assert(bar_ink(f) == 0);
    assert(panel_fonts_reload() == 0); /* nothing changed: the same fonts */
    /* fontconfig compares modification times in seconds with the time it
     * read its configuration. */
    time_t read_at = time(NULL);
    while (time(NULL) <= read_at + 1) usleep(100 * 1000);
    char link[4096];
    snprintf(link, sizeof link, "%s/cjk-added", dir);
    assert(symlink(add, link) == 0);
    assert(panel_fonts_reload() == 1);
    assert(bar_ink(f) > 0);
    assert(panel_fonts_reload() == 0);
    bar_done();
    puts("PASS reload: fonts installed after the bar started are drawn after its reload (SIGHUP)");
    puts("ALL PASSED");
    return 0;
}

static void bitmap_coverage(FT_Library library, FT_Face face)
{
    assert(!FT_Load_Char(face, 'A', FT_LOAD_TARGET_MONO));
    assert(!FT_Render_Glyph(face->glyph, FT_RENDER_MODE_MONO));
    FT_Bitmap *mono = &face->glyph->bitmap;
    assert(mono->pixel_mode == FT_PIXEL_MODE_MONO);
    uint8_t *alpha = NULL;
    assert(!normalize_bitmap(library, mono, &alpha) && alpha);
    int ink = 0;
    for (size_t i = 0; i < (size_t)mono->width * mono->rows; i++) {
        assert(alpha[i] == 0 || alpha[i] == 255);
        ink += alpha[i] != 0;
    }
    assert(ink > 0);
    free(alpha);

    unsigned char reverse[] = { 5, 1, 99, 0, 3, 99 };
    FT_Bitmap gray = { .rows = 2, .width = 2, .pitch = -3, .buffer = reverse,
                       .num_grays = 7, .pixel_mode = FT_PIXEL_MODE_GRAY };
    assert(!normalize_bitmap(library, &gray, &alpha) && alpha);
    assert(!memcmp(alpha, (uint8_t[]){ 0, 127, 212, 42 }, 4));
    free(alpha);
    gray.pixel_mode = FT_PIXEL_MODE_LCD;
    assert(!normalize_bitmap(library, &gray, &alpha) && alpha);
    assert(!memcmp(alpha, (uint8_t[4]){0}, 4));
    free(alpha);
    puts("PASS bitmap coverage: real mono, padded bottom-up grayscale, and unsupported mode");
}

int main(int argc, char **argv)
{
    /* Release fontconfig's process-wide config on exit so LeakSanitizer reports real leaks only. */
    atexit(FcFini);
    if (argc != 2) {
        fprintf(stderr, "usage: test-fonts CASE\n");
        return 2;
    }
    if (strcmp(argv[1], "reload") == 0) return reload();
    const char *name = argv[1], *primary_family = env("PRIMARY"), *cjk_family = env("CJK");
    int want_cjk = strcmp(cjk_family, "-") != 0;
    FT_Library library;
    assert(FT_Init_FreeType(&library) == 0);

    struct font_set *mono = font_set_new(library, "monospace", 0, 0);
    assert(mono && !mono->sorted); /* nothing is read until a face is wanted */
    FT_Face primary = font_set_face(mono, 0, 0, NULL);
    assert(primary && primary->family_name);
    printf("%s: monospace is %s %s\n", name, primary->family_name, primary->style_name);
    assert(strcmp(primary->family_name, primary_family) == 0);
    FT_UInt glyph;
    assert(font_set_face(mono, 'A', 18, &glyph) == primary && glyph);
    assert(primary->size->metrics.y_ppem == 18);
    bitmap_coverage(library, primary);
    printf("PASS %s: the primary face is the configuration's monospace (%s)\n", name, primary_family);

    FT_Face cjk = font_set_face(mono, 0x4E2D, 20, &glyph);
    if (want_cjk) {
        assert(cjk && cjk != primary && glyph && cjk->family_name);
        printf("%s: U+4E2D from %s %s\n", name, cjk->family_name, cjk->style_name);
        assert(strstr(cjk->family_name, cjk_family));
        assert(cjk->size->metrics.y_ppem == 20);
        int font = seen_font(mono, 0x4E2D);
        assert(font >= 0 && mono->faces[font] == cjk); /* remembered */
        assert(font_set_face(mono, 0x6587, 20, &glyph) == cjk && glyph);
        assert(font_set_face(mono, 0x4E2D, 0, &glyph) == cjk && glyph);
        struct font_set *bold = font_set_new(library, "monospace", 1, 0);
        FT_Face bold_cjk = font_set_face(bold, 0x4E2D, 20, &glyph);
        assert(bold_cjk && glyph && strstr(bold_cjk->family_name, cjk_family));
        printf("%s: bold U+4E2D from %s %s\n", name, bold_cjk->family_name, bold_cjk->style_name);
        font_set_free(bold);
        printf("PASS %s: CJK comes from fontconfig's fallback (%s), remembered per character\n",
               name, cjk->family_name);
    } else {
        assert(!cjk && glyph == 0);
        assert(seen_font(mono, 0x4E2D) == -1); /* none has it: not looked up again */
        assert(!font_set_face(mono, 0x4E2D, 20, &glyph) && glyph == 0);
        printf("PASS %s: without a CJK font a CJK character has no face, and that is remembered\n", name);
    }
    /* No font has a noncharacter: looked up once, then remembered. */
    assert(!font_set_face(mono, 0x10FFFE, 20, &glyph) && glyph == 0 && seen_font(mono, 0x10FFFE) == -1);
    /* An unknown family still gives fontconfig's best match, never nothing. */
    struct font_set *unknown = font_set_new(library, "No Such Family 7f3a", 0, 0);
    assert(font_set_face(unknown, 0, 0, NULL));
    font_set_free(unknown);
    font_set_free(mono);
    FT_Done_FreeType(library);

    assert(font_lang_present("zh") == want_cjk);
    if (!want_cjk || strstr(cjk_family, "CJK")) assert(font_lang_present("zh-cn") == want_cjk);
    printf("PASS %s: fontconfig has a font for zh: %s\n", name, want_cjk ? "yes" : "no");
    bar_text(name, want_cjk);
    puts("ALL PASSED");
    return 0;
}
