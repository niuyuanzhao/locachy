/* Text (base.h): UTF-8, natural order, case-insensitive search, URL schemes,
 * human-readable sizes and TSV splitting. */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

uint32_t base_utf8_next(const unsigned char **p, const unsigned char *end, enum base_utf8_policy policy)
{
    static const uint32_t minimum[] = { 0, 0x80, 0x800, 0x10000 };
    uint32_t bad = policy == BASE_UTF8_STRICT ? 0xFFFD : '?';
    if (*p >= end) return bad;
    unsigned char b = *(*p)++;
    if (b < 0x80) return b;
    int n = (b & 0xE0) == 0xC0 ? 1 : (b & 0xF0) == 0xE0 ? 2 : (b & 0xF8) == 0xF0 ? 3 : 0;
    if (!n || end - *p < n) return bad;
    uint32_t cp = b & (0x3Fu >> n);
    for (int i = 0; i < n; i++) {
        if (((*p)[i] & 0xC0) != 0x80) return bad;
        cp = (cp << 6) | ((*p)[i] & 0x3F);
    }
    if (policy == BASE_UTF8_STRICT && (cp < minimum[n] || cp > 0x10FFFF ||
                                      (cp >= 0xD800 && cp <= 0xDFFF))) return bad;
    *p += n;
    return cp;
}

uint32_t base_utf8_decode(const unsigned char **p, const unsigned char *end)
{
    return base_utf8_next(p, end, BASE_UTF8_TOLERANT);
}

int base_utf8_measure(const char *text, enum base_utf8_policy policy, int (*width)(uint32_t))
{
    if (!text) return 0;
    const unsigned char *p = (const unsigned char *)text, *end = p + strlen(text);
    int cells = 0;
    while (p < end) {
        int n = width(base_utf8_next(&p, end, policy));
        if (cells > INT_MAX - n) return INT_MAX;
        cells += n;
    }
    return cells;
}

int base_utf8_cells(const char *text, enum base_utf8_policy policy)
{
    return base_utf8_measure(text, policy, base_unicode_char_cells);
}

int base_utf8_encode(uint32_t cp, char *out)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    out[0] = '?';
    return 1;
}

const char *str_find_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) return NULL;
    size_t nlen = strlen(needle);
    for (const char *h = haystack; *h; h++) {
        size_t j = 0;
        while (j < nlen && h[j]) {
            unsigned char a = (unsigned char)h[j];
            unsigned char b = (unsigned char)needle[j];
            if (a < 0x80u) a = (unsigned char)tolower(a);
            if (b < 0x80u) b = (unsigned char)tolower(b);
            if (a != b) break;
            j++;
        }
        if (j == nlen) return h;
    }
    return NULL;
}

const char *base_label_lookup(const struct base_label *table, size_t n, const char *key, const char *fallback)
{
    for (size_t i = 0; key && i < n; i++)
        if (!strcmp(key, table[i].key)) return table[i].label;
    return fallback;
}

int url_has_scheme(const char *s)
{
    if (!s || !isalpha((unsigned char)*s)) return 0;
    while (isalnum((unsigned char)*s) || *s == '+' || *s == '-' || *s == '.') s++;
    return *s == ':';
}

int natural_cmp(const char *a, const char *b, int case_sens)
{
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            const char *x = a, *y = b;
            while (*x == '0') x++;
            while (*y == '0') y++;
            size_t nx = 0, ny = 0;
            while (isdigit((unsigned char)x[nx])) nx++;
            while (isdigit((unsigned char)y[ny])) ny++;
            if (nx != ny) return nx < ny ? -1 : 1;
            int c = strncmp(x, y, nx);
            if (c) return c;
            a = x + nx;
            b = y + ny;
            continue;
        }
        int ca = case_sens ? (unsigned char)*a : tolower((unsigned char)*a);
        int cb = case_sens ? (unsigned char)*b : tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

void text_human_size(long long n, char *out, size_t size)
{
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    if (!out || size == 0) return;
    double v = (double)n;
    int u = 0;
    while (v >= 1024 && u < 4) {
        v /= 1024;
        u++;
    }
    if (u == 0) snprintf(out, size, "%lld B", n);
    else snprintf(out, size, "%.1f %s", v, units[u]);
}

int base_split_tsv(char *line, char **out, int max)
{
    if (!line || !out || max <= 0) return 0;
    line[strcspn(line, "\r\n")] = '\0';
    int n = 0;
    char *p = line;
    while (n < max) {
        out[n++] = p;
        char *tab = strchr(p, '\t');
        if (!tab) break;
        *tab = '\0';
        p = tab + 1;
    }
    return n;
}

int base_tsv_next(char **cursor, char **fields, int cap)
{
    if (!cursor || !*cursor || !**cursor || !fields || cap <= 0) return 0;
    char *line = *cursor, *nl = strchr(line, '\n');
    *cursor = nl ? nl + 1 : NULL;
    return base_split_tsv(line, fields, cap);
}

size_t base_copy_z(char *dst, size_t size, const char *src)
{
    if (!size) return 0;
    size_t n = 0;
    if (src) {
        while (n < size - 1 && src[n]) n++;
        memmove(dst, src, n);
    }
    dst[n] = '\0';
    return n;
}

void base_append(char *out, size_t size, const char *sep, const char *fmt, ...)
{
    size_t n = strlen(out);
    if (n) n += base_copy_z(out + n, size - n, sep);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + n, size - n, fmt, ap);
    va_end(ap);
}

/* The pointer is read and written through memcpy: it may be of any type. */
int base_grow(void *array, int *cap, size_t need, size_t element)
{
    if (need <= (size_t)*cap) return 1;
    if (need > INT_MAX) { errno = EOVERFLOW; return 0; }
    size_t next = *cap ? (size_t)*cap * 2 : 4;
    if (next < need || next > INT_MAX) next = need;
    void *items;
    memcpy(&items, array, sizeof items);
    if (!(items = reallocarray(items, next, element))) return 0;
    memcpy(array, &items, sizeof items);
    *cap = (int)next;
    return 1;
}

int base_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

uint32_t theme_mix(uint32_t a, uint32_t b, int amount255)
{
    unsigned amount = (unsigned)base_clamp(amount255, 0, 255);
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        unsigned from = (a >> shift) & 255, to = (b >> shift) & 255;
        rgb |= ((from * (255 - amount) + to * amount + 127) / 255) << shift;
    }
    return rgb;
}

int base_hex_nibble(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

int base_percent_path_encode(const char *src, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    if (!cap) return -1;
    for (; *src; src++) {
        unsigned char c = (unsigned char)*src;
        int plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || strchr("/-._~", c) != NULL;
        if (cap - n <= (plain ? 1u : 3u)) { out[0] = '\0'; return -1; }
        if (plain) out[n++] = (char)c;
        else {
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    out[n] = '\0';
    return 0;
}

int base_percent_path_decode(const char *src, char *out, size_t cap)
{
    size_t n = 0;
    if (!cap) return -1;
    for (; *src; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '%') {
            int hi = base_hex_nibble(src[1]), lo;
            if (hi >= 0 && (lo = base_hex_nibble(src[2])) >= 0) { c = (unsigned char)(hi * 16 + lo); src += 2; }
        }
        if (!c || cap - n <= 1) { out[0] = '\0'; return -1; }
        out[n++] = (char)c;
    }
    out[n] = '\0';
    return 0;
}

void *base_named_slot(void *items, int *count, int max, size_t stride,
                      size_t name_off, size_t name_sz, const char *name, int create, int *created)
{
    if (created) *created = 0;
    if (!items || !count || *count < 0 || *count > max || !name ||
        name_off > stride || name_sz > stride - name_off || !name_sz ||
        (size_t)max > SIZE_MAX / stride || strlen(name) >= name_sz) return NULL;
    char *item = items;
    for (int i = 0; i < *count; i++, item += stride)
        if (!strncmp(item + name_off, name, name_sz)) return item;
    if (!create || *count == max) return NULL;
    memset(item, 0, stride);
    base_copy_z(item + name_off, name_sz, name);
    ++*count;
    if (created) *created = 1;
    return item;
}

int base_text_index(const void *rows, size_t stride, int n, const char *text)
{
    for (int i = 0; text && i < n; i++) {
        const char *row = stride ? (const char *)rows + (size_t)i * stride : ((const char *const *)rows)[i];
        if (!strcmp(row, text)) return i;
    }
    return -1;
}

void base_hex_encode(const uint8_t *data, size_t len, char *hex)
{
    static const char digits[] = "0123456789abcdef";
    while (len--) { *hex++ = digits[*data >> 4]; *hex++ = digits[*data++ & 15]; }
    *hex = 0;
}

int base_hex_decode(const char *hex, uint8_t *out, size_t len)
{
    if (!hex || len > SIZE_MAX / 2 || strlen(hex) != len * 2 || (len && !out)) return -1;
    for (size_t i = 0; i < len; i++) {
        int hi = base_hex_nibble(*hex++), lo = base_hex_nibble(*hex++);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)(hi * 16 + lo);
    }
    return 0;
}
