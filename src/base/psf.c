/* PSF1 and PSF2 console fonts (psf.h): the loader, the glyph lookup and the
 * Terminus sizes shared by the direct screen and the status bar. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
#include "fontmatch.h"
#include "psf.h"

static const int terminus_px[] = { 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 56, 64 };
_Static_assert(sizeof terminus_px / sizeof terminus_px[0] == PSF_TERMINUS_SIZES, "PSF_TERMINUS_SIZES");

int psf_terminus_px(int i)
{
    return terminus_px[i < 0 ? 0 : i >= PSF_TERMINUS_SIZES ? PSF_TERMINUS_SIZES - 1 : i];
}

const char *psf_load(const char *path, struct psf_font *out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    off_t size = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
    uint8_t *buf = NULL;
    if (size < 4 || size > (off_t)(16 << 20) || (buf = malloc((size_t)size)) == NULL ||
        pread(fd, buf, (size_t)size, 0) != size) {
        if (fd >= 0) close(fd);
        free(buf);
        return "cannot read the font";
    }
    close(fd);
    uint32_t h[8], w, gh, count, bytes, offset, flags = 0;
    if ((buf[0] | buf[1] << 8) == PSF1_MAGIC) {
        w = 8;
        gh = buf[3];
        count = (buf[2] & 1) ? 512 : 256;
        bytes = gh;
        offset = 4;
    } else if ((size_t)size >= sizeof h && (memcpy(h, buf, sizeof h), h[0] == PSF2_MAGIC)) {
        /* magic, version, header size, flags, glyph count, bytes per glyph, height, width */
        offset = h[2];
        flags = h[3];
        count = h[4];
        bytes = h[5];
        gh = h[6];
        w = h[7];
    } else {
        free(buf);
        return "the font is not a PSF font";
    }
    uint32_t rb = (w + 7) / 8;
    if (w == 0 || w > 32 || gh == 0 || gh > 256 || count < 128 || (uint64_t)bytes < (uint64_t)rb * gh ||
        offset > (uint64_t)size || (uint64_t)offset + (uint64_t)count * bytes > (uint64_t)size) {
        free(buf);
        return "the font is truncated or has odd glyph sizes";
    }
    out->data = buf;
    out->glyphs = buf + offset;
    out->count = count;
    out->w = w;
    out->h = gh;
    out->bytes = bytes;
    out->row_bytes = rb;
    struct psf_unimap *m = &out->uni;
    m->n = 0;
    memset(m->ascii_ok, 0, sizeof m->ascii_ok);
    if (flags & 1) {
        /* Per glyph: UTF-8 code points, then 0xFE and sequences, up to 0xFF. */
        const uint8_t *u = out->glyphs + (uint64_t)count * bytes, *end = buf + size;
        for (uint32_t i = 0; i < count && u < end; i++) {
            while (u < end && *u != 0xFF) {
                if (*u == 0xFE) {
                    while (u < end && *u != 0xFF) u++;
                    break;
                }
                const uint8_t *at = u;
                uint32_t cp = base_utf8_decode(&u, end);
                if ((cp == '?' && *at != '?') || m->n >= PSF_MAP_MAX) continue; /* not UTF-8, or full */
                m->map[m->n].cp = cp;
                m->map[m->n++].g = i;
                if (cp < 128 && !m->ascii_ok[cp] && i <= UINT16_MAX) {
                    m->ascii[cp] = (uint16_t)i;
                    m->ascii_ok[cp] = 1;
                }
            }
            if (u < end) u++;
        }
    }
    return NULL;
}

uint32_t psf_glyph(const struct psf_unimap *m, uint32_t count, uint32_t cp, int substitute)
{
    uint32_t g;
    for (;;) {
        if (cp < 128 && m->ascii_ok[cp]) g = m->ascii[cp];
        else if (!m->n && cp < count) g = cp;
        else {
            int i = 0;
            while (i < m->n && m->map[i].cp != cp) i++;
            g = i < m->n ? m->map[i].g : PSF_NO_GLYPH;
        }
        if (!substitute || g != PSF_NO_GLYPH || cp == '?') break;
        cp = '?';
    }
    return !substitute || g < count ? g : 0;
}

#if defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline void psf_expand(uint32_t *dst, uint32_t stride, const uint8_t *bits, uint32_t row_bytes,
                              uint32_t mag, uint32_t top, uint32_t w, uint32_t h, uint32_t fg, uint32_t bg)
{
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = bits + (size_t)((y + top) / mag) * row_bytes;
        uint32_t *line = dst + (size_t)y * stride;
        for (uint32_t x = 0, fx = 0, repeat = 0; x < w; x++) {
            uint32_t sx = mag <= 2 ? x / mag : fx;
            line[x] = (row[sx >> 3] >> (7u - (sx & 7u))) & 1u ? fg : bg;
            if (mag > 2 && ++repeat == mag) { repeat = 0; fx++; }
        }
    }
}

/* Clip a scaled glyph to a left-aligned span, skipping top scaled rows. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static void psf_blit(uint32_t *dst, uint32_t stride, const uint8_t *bits, uint32_t row_bytes,
              uint32_t mag, uint32_t top, uint32_t w, uint32_t h, uint32_t fg, uint32_t bg)
{
    /* Constants specialize the common loop for the two usual magnifications. */
    if (mag == 1) psf_expand(dst, stride, bits, row_bytes, 1, top, w, h, fg, bg);
    else if (mag == 2) psf_expand(dst, stride, bits, row_bytes, 2, top, w, h, fg, bg);
    else if (mag) psf_expand(dst, stride, bits, row_bytes, mag, top, w, h, fg, bg);
}

struct psf_rect psf_draw_cell(uint32_t *dst, int stride, struct psf_rect clip,
                              const struct psf_font *font, const struct psf_cell *c)
{
    int x = c->x, y = c->y, w = c->w, h = c->h, wide = c->cells > 1;
    int y0 = y > clip.y0 ? y : clip.y0, y1 = y + h < clip.y1 ? y + h : clip.y1;
    int x1 = x + w * c->cells < clip.x1 ? x + w * c->cells : clip.x1;
    uint32_t cp = wide ? '?' : c->plain, g = psf_glyph(&font->uni, font->count, cp, 0);
#ifdef CONFIG_FREETYPE
    int x0 = x > clip.x0 ? x : clip.x0;
    int fallback = wide || (c->narrow_fallback && (c->cp >= 0x2500 || g == PSF_NO_GLYPH));
    if (fallback && c->ft_px > 0) {
        const struct font_glyph *fg = font_set_glyph(font_mono_set(), c->cp, c->ft_px);
        if (fg || c->narrow_fallback) {
            for (int j = y0; j < y1; j++)
                for (int i = x0; i < x1; i++) dst[(size_t)j * stride + i] = c->bg;
            if (!fg || !fg->alpha || !fg->width || !fg->rows) return (struct psf_rect){0};
            int left = wide ? (w * c->cells - (int)fg->width) / 2 : (int)fg->left;
            if (c->trim_left && left < 0) left = 0;
            struct glyph_clip r = glyph_mask_blit(dst, stride, (struct glyph_clip){ clip.x0, clip.y0, clip.x1, clip.y1 },
                fg, x + left, y + h - (c->descender_divisor > 0 ? h / c->descender_divisor : 0) - fg->top, c->fg, &c->bg, c->alpha);
            return (struct psf_rect){ r.x0, r.y0, r.x1, r.y1 };
        }
    }
#endif
    if (x < clip.x0 || x >= x1 || y0 >= y1) return (struct psf_rect){0};
    int right = x + w < x1 ? x + w : x1;
    if (g == PSF_NO_GLYPH) g = psf_glyph(&font->uni, font->count, cp, 1);
    psf_blit(dst + (size_t)y0 * stride + x, stride, font->glyphs + (size_t)g * font->bytes, font->row_bytes,
             c->mag, y0 - y, right - x, y1 - y0, c->fg, c->bg);
    for (int j = y0; j < y1; j++)
        for (int i = right; i < x1; i++) dst[(size_t)j * stride + i] = c->bg;
    return (struct psf_rect){0};
}
