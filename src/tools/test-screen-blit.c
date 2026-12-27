/*
 * test-screen-blit: screen.c's pictures without a screen: screen_blit and
 * screen_fill_px clipped to its shadow buffer at every edge, screen_fill
 * where the last cells end before it, the alpha byte dropped, and
 * screen_char_cells as screen_text draws (the base's Unicode widths: 2 for
 * East Asian wide, 0 for combining marks, else 1). Built by
 * test-interaction-regressions.sh with the base library's features
 * (BASE_CFLAGS, with FreeType and fontconfig), as the base library builds
 * screen.c, so that the library's screen.o is not linked as well; the rest
 * of the base comes from the library.
 */
#include "../base/screen.c"
#include <assert.h>

static uint32_t at(int x, int y) { return drawing_surface->pixels[(size_t)y * drawing_surface->width + (size_t)x]; }

int main(void)
{
    drawing_surface->width = 64;
    drawing_surface->height = 48;
    drawing_surface->pixels = calloc((size_t)drawing_surface->width * drawing_surface->height, 4);
    uint32_t px[10 * 8];
    for (int i = 0; i < 10 * 8; i++) px[i] = 0xAB000000u | (uint32_t)(i + 1);

    screen_blit(5, 6, 10, 8, px, 10);
    assert(at(5, 6) == 1 && at(14, 6) == 10 && at(5, 13) == 71 && at(14, 13) == 80);
    assert(at(4, 6) == 0 && at(15, 6) == 0 && at(5, 5) == 0 && at(5, 14) == 0);
    puts("PASS a picture is drawn where it is put, without its alpha byte");

    memset(drawing_surface->pixels, 0, (size_t)drawing_surface->width * drawing_surface->height * 4);
    screen_blit(-3, -2, 10, 8, px, 10);
    assert(at(0, 0) == 2 * 10 + 4 && at(6, 5) == 7 * 10 + 10 && at(7, 0) == 0 && at(0, 6) == 0);
    screen_blit(60, 44, 10, 8, px, 10);
    assert(at(63, 47) == 3 * 10 + 4 && at(60, 44) == 1);
    screen_blit(-20, 0, 10, 8, px, 10);
    screen_blit(64, 0, 10, 8, px, 10);
    screen_blit(0, 48, 10, 8, px, 10);
    screen_blit(0, 0, 0, 8, px, 10);
    puts("PASS pictures cut at the left, top, right and bottom; wholly outside or empty: nothing");

    uint32_t wide[4 * 2] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    memset(drawing_surface->pixels, 0, (size_t)drawing_surface->width * drawing_surface->height * 4);
    screen_blit(0, 0, 2, 2, wide, 4);
    assert(at(0, 0) == 1 && at(1, 0) == 2 && at(0, 1) == 5 && at(1, 1) == 6 && at(2, 0) == 0);
    puts("PASS the stride: a part of a wider picture");

    screen_fill_px(-5, 40, 10, 20, 0xFF123456u);
    assert(at(0, 40) == 0x123456 && at(4, 47) == 0x123456 && at(5, 40) == 0 && at(0, 39) == 0);
    screen_fill_px(10, 10, -1, 5, 0x00FFFFFF);
    assert(at(10, 10) == 0);
    puts("PASS filled rectangles of pixels, clipped");

    /* 64x48 in cells of 10x9 under a top of 4: 6 columns and 4 rows, with 4 pixels beside and 8 below them. */
    struct output_surface *c = drawing_surface;
    memset(c->pixels, 0, (size_t)c->width * c->height * 4);
    c->glyph_w = 10; c->glyph_h = 9; c->top = 4;
    c->cols = 6;
    layout_rows(c);
    assert(c->rows == 4);
    screen_fill(0, 0, 6, 4, 0x111111);
    assert(at(0, 3) == 0 && at(0, 4) == 0x111111 && at(63, 4) == 0x111111 && at(0, 47) == 0x111111 && at(63, 47) == 0x111111);
    screen_fill(1, 1, 4, 1, 0x222222);
    assert(at(9, 13) == 0x111111 && at(10, 13) == 0x222222 && at(49, 21) == 0x222222 && at(50, 13) == 0x111111 && at(10, 22) == 0x111111);
    screen_fill(5, 2, 1, 1, 0x333333);
    assert(at(49, 22) == 0x111111 && at(50, 22) == 0x333333 && at(63, 30) == 0x333333 && at(63, 31) == 0x111111);
    screen_fill(0, 3, 6, 1, 0x444444);
    assert(at(63, 39) == 0x444444 && at(0, 40) == 0x111111);
    puts("PASS filled cells: the last column to the edge, a page to the end, a single row no higher than it is");

#ifdef CONFIG_FREETYPE
    assert(screen_char_cells(0x4E2D) == 2 && screen_char_cells(0xFF0C) == 2 && screen_char_cells(0x1F600) == 2);
#endif
    assert(screen_char_cells('a') == 1 && screen_char_cells(0xE9) == 1 && screen_char_cells(0x2500) == 1);
    assert(screen_char_cells(0x0301) == 0 && screen_char_cells(0x200D) == 0); /* combining acute, ZWJ */
    puts("PASS character cells as screen_text draws them");
    puts("ALL PASSED");
    return 0;
}
