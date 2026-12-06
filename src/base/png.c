/* Shared RGB PNG writer. Static builds do not link a PNG codec. */
#ifdef CONFIG_PNG
#include <errno.h>
#include <stdlib.h>
#include <png.h>
#include "png-write.h"

int base_png_write_rgb(FILE *out, const uint32_t *pixels, size_t stride_px,
                       uint32_t w, uint32_t h, int compression_level)
{
    if (!out || !pixels || !w || !h || w > PNG_UINT_31_MAX || h > PNG_UINT_31_MAX ||
        stride_px < w || SIZE_MAX / stride_px / sizeof *pixels < h ||
        compression_level < -1 || compression_level > 9) {
        errno = EINVAL;
        return -1;
    }
    png_bytep row = malloc(3 * (size_t)w);
    if (!row) return -1;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    /* The error path also runs after libpng's nonlocal exit. */
    volatile int error = ENOMEM;
    if (info) {
        if (setjmp(png_jmpbuf(png))) error = EIO;
        else {
            png_init_io(png, out);
            png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                         PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
            png_set_compression_level(png, compression_level);
            png_write_info(png, info);
            for (uint32_t y = 0; y < h; y++) {
                const uint32_t *src = pixels + (size_t)y * stride_px;
                for (size_t x = 0; x < w; x++) {
                    uint32_t p = src[x];
                    row[3 * x] = (png_byte)(p >> 16);
                    row[3 * x + 1] = (png_byte)(p >> 8);
                    row[3 * x + 2] = (png_byte)p;
                }
                png_write_row(png, row);
            }
            png_write_end(png, info);
            error = fflush(out) == EOF ? errno : ferror(out) ? EIO : 0;
        }
    }
    if (png) png_destroy_write_struct(&png, &info);
    free(row);
    if (error) { errno = error; return -1; }
    return 0;
}
#endif
