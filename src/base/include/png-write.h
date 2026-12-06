#ifndef LOCACHY_PNG_WRITE_H
#define LOCACHY_PNG_WRITE_H

#ifdef CONFIG_PNG
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Write 8-bit RGB PNG from 0xXXRRGGBB pixels, ignoring the high byte.
 * Compression -1 selects libpng's default. The caller retains out. */
int base_png_write_rgb(FILE *out, const uint32_t *pixels, size_t stride_px,
                       uint32_t w, uint32_t h, int compression_level);
#endif

#endif
