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

/* Pick an unused default path, save (NULL or empty path uses the default),
 * or copy to the clipboard. Returns 0 on success, -1 with errno on error.
 * When supplied, saved_path receives the destination before the file is opened. */
int base_screenshot_default_path(char *out, size_t size);
int base_screenshot_save_rgb(const char *path, const uint32_t *pixels, size_t stride_px,
                             uint32_t w, uint32_t h, char *saved_path, size_t saved_size);
int base_screenshot_copy_rgb(const uint32_t *pixels, size_t stride_px,
                             uint32_t w, uint32_t h);
#endif

#endif
