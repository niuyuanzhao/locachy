/* Eight flat patches of known colours, to see after encoding and decoding that a
 * stream names the matrix it was made with: read with the other one of BT.601 and
 * BT.709, the five saturated ones are 11 to 28 off in a channel. A patch takes the
 * next colour with each turn. */
#ifndef LOCACHY_TEST_EXTDISPLAY_PATCHES_H
#define LOCACHY_TEST_EXTDISPLAY_PATCHES_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { PATCH_COLUMNS = 4, PATCHES = 8, PATCH_TOLERANCE = 7 };
struct patches { unsigned char turn[PATCHES]; };
struct patch_box { int x, y, w, h; };

static inline uint32_t patch_colour(const struct patches *p, int i)
{
    static const uint32_t colours[PATCHES] = { 0xc82828, 0xffffff, 0x28c828, 0x101010, 0x2828c8, 0xc8c828, 0x808080, 0x28c8c8 };
    return colours[(i + p->turn[i]) % PATCHES];
}

static inline struct patch_box patch_box(int i, int w, int h)
{
    const int column = i % PATCH_COLUMNS, row = i / PATCH_COLUMNS, rows = PATCHES / PATCH_COLUMNS;
    const int x = w * column / PATCH_COLUMNS, y = h * row / rows;
    return (struct patch_box){ x, y, w * (column + 1) / PATCH_COLUMNS - x, h * (row + 1) / rows - y };
}

static inline void patches_paint(const struct patches *p, uint32_t *px, int w, int h, int stride)
{
    for (int i = 0; i < PATCHES; i++) {
        const struct patch_box b = patch_box(i, w, h);
        for (int y = b.y; y < b.y + b.h; y++)
            for (int x = b.x; x < b.x + b.w; x++) px[(size_t)y * (size_t)stride + (size_t)x] = patch_colour(p, i);
    }
}

/* Each patch in its middle and near its corners: 0, or, with a line that says which, 1. */
static inline int patches_wrong(const struct patches *p, const uint32_t *px, int w, int h, const char *what)
{
    for (int i = 0; i < PATCHES; i++) {
        const struct patch_box b = patch_box(i, w, h);
        for (int k = 0; k < 5; k++) {
            const int x = b.x + (k == 4 ? b.w / 2 : k & 1 ? b.w - 9 : 8), y = b.y + (k == 4 ? b.h / 2 : k & 2 ? b.h - 9 : 8);
            const uint32_t is = px[(size_t)y * (size_t)w + (size_t)x] & 0xffffff, should = patch_colour(p, i);
            for (int shift = 0; shift < 24; shift += 8) {
                if (abs((int)(is >> shift & 255) - (int)(should >> shift & 255)) <= PATCH_TOLERANCE) continue;
                fprintf(stderr, "%s: patch %d is %06x at %d,%d, not %06x\n", what, i, is, x, y, should);
                return 1;
            }
        }
    }
    return 0;
}

#endif
