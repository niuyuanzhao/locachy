/*
 * edit's text (edit-buffer.h): a gap buffer, so that typing at one place
 * moves nothing but the gap, and the start of each line, so that a line is
 * found at once in a file of millions of them. An edit shifts the starts of
 * the lines after it: one addition each.
 */
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "edit-buffer.h"

#define MIN_GAP 4096

void buffer_free(struct buffer *b) { free(b->data); free(b->line); memset(b, 0, sizeof *b); }

size_t buffer_length(const struct buffer *b) { return b->size - (b->gap_end - b->gap); }

static void move_gap(struct buffer *b, size_t at)
{
    size_t gap = b->gap_end - b->gap;
    if (at < b->gap) memmove(b->data + at + gap, b->data + at, b->gap - at);
    if (at > b->gap) memmove(b->data + b->gap, b->data + b->gap_end, at - b->gap);
    b->gap = at; b->gap_end = at + gap;
}

/* The newlines of text: their count, and when line is not NULL the starts
 * of the lines after them (offset by at) stored from there on. */
static size_t newlines(const char *text, size_t len, size_t at, size_t *line)
{
    size_t n = 0;
    for (const char *q = text; (q = memchr(q, '\n', len - (size_t)(q - text))) != NULL; q++) {
        if (line) line[n] = at + (size_t)(q - text) + 1;
        n++;
    }
    return n;
}

static int lines_room(struct buffer *b, size_t more)
{
    size_t room = SIZE_MAX / sizeof *b->line;
    if (more > room - b->lines) return -1;
    size_t need = b->lines + more;
    if (need <= b->line_size) return 0;
    size_t size = need + need / 2 + 16;
    if (size > room) size = need;
    size_t *line = realloc(b->line, size * sizeof *line);
    if (!line) return -1;
    b->line = line; b->line_size = size;
    return 0;
}

/* data (size bytes, the text its first len) made all of the buffer, the gap
 * after the text, and the line starts indexed again: 0, or -1 with data
 * freed and the buffer as it was. */
static int install(struct buffer *b, char *data, size_t len, size_t size)
{
    struct buffer next = *b;
    next.data = data; next.gap = len; next.gap_end = next.size = size; next.lines = 1;
    if (lines_room(&next, newlines(data, len, 0, NULL)) < 0) { free(data); return -1; }
    next.line[0] = 0;
    next.lines += newlines(data, len, 0, next.line + 1);
    free(b->data);
    *b = next;
    return 0;
}

int buffer_set(struct buffer *b, const char *text, size_t len, int take)
{
    if (len > SIZE_MAX - MIN_GAP) { if (take) free((char *)text); return -1; }
    size_t size = len + MIN_GAP;
    char *data = take ? realloc((char *)text, size) : malloc(size);
    if (!data) { if (take) free((char *)text); return -1; }
    if (!take && len) memcpy(data, text, len);
    return install(b, data, len, size);
}

size_t buffer_line_of(const struct buffer *b, size_t at)
{
    size_t lo = 0, hi = b->lines;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (b->line[mid] <= at) lo = mid; else hi = mid;
    }
    return lo;
}

int buffer_splice(struct buffer *b, size_t at, size_t remove, const char *text, size_t len)
{
    size_t total = buffer_length(b);
    if (at > total) at = total;
    if (remove > total - at) remove = total - at;
    if (!b->data) return buffer_set(b, text, len, 0);
    if (len > SIZE_MAX - MIN_GAP - (total - remove)) return -1;
    size_t first = buffer_line_of(b, at), last = buffer_line_of(b, at + remove);
    size_t gone = last - first, added = len ? newlines(text, len, 0, NULL) : 0;
    if (b->gap_end - b->gap + remove <= len) {
        size_t need = total - remove + len, size = need + MIN_GAP;
        if (need / 2 <= SIZE_MAX - size) size += need / 2;
        char *data = realloc(b->data, size);
        if (!data) return -1;
        size_t tail = b->size - b->gap_end;
        if (tail) memmove(data + size - tail, data + b->gap_end, tail);
        b->data = data; b->gap_end = size - tail; b->size = size;
    }
    if (lines_room(b, added > gone ? added - gone : 0) < 0) return -1;
    move_gap(b, at);
    b->gap_end += remove;
    if (len) memcpy(b->data + b->gap, text, len);
    b->gap += len;
    if (added != gone) {
        if (last + 1 < b->lines)
            memmove(&b->line[first + 1 + added], &b->line[last + 1], (b->lines - last - 1) * sizeof *b->line);
        b->lines = b->lines - gone + added;
    }
    if (added) newlines(text, len, at, &b->line[first + 1]);
    for (size_t i = first + 1 + added; i < b->lines; i++) b->line[i] = b->line[i] - remove + len;
    return 0;
}

int buffer_replace_many(struct buffer *b, const struct replacement *r, size_t n)
{
    size_t len = buffer_length(b);
    if (!n) return 0;
    size_t out = len, from = 0;
    for (size_t i = 0; i < n; i++) {
        if (r[i].at < from || r[i].at > len || r[i].len > len - r[i].at ||
            r[i].new_len > SIZE_MAX - (out - r[i].len)) return -1;
        out = out - r[i].len + r[i].new_len;
        from = r[i].at + r[i].len;
    }
    if (out > SIZE_MAX - MIN_GAP) return -1;
    char *data = malloc(out + MIN_GAP), *to = data;
    if (!data) return -1;
    from = 0;
    for (size_t i = 0; i < n; i++) {
        buffer_copy(b, from, r[i].at - from, to);
        to += r[i].at - from;
        if (r[i].new_len) memcpy(to, r[i].text, r[i].new_len);
        to += r[i].new_len;
        from = r[i].at + r[i].len;
    }
    buffer_copy(b, from, len - from, to);
    return install(b, data, out, out + MIN_GAP);
}

const char *buffer_chunk(const struct buffer *b, size_t at, size_t *len)
{
    size_t total = buffer_length(b);
    if (at >= total) { *len = 0; return ""; }
    if (at < b->gap) { *len = b->gap - at; return b->data + at; }
    *len = total - at;
    return b->data + (at + (b->gap_end - b->gap));
}

int buffer_byte(const struct buffer *b, size_t at)
{
    size_t n;
    const char *p = buffer_chunk(b, at, &n);
    return n ? (unsigned char)*p : -1;
}

void buffer_copy(const struct buffer *b, size_t at, size_t len, char *out)
{
    for (size_t n; len; at += n, out += n, len -= n) {
        const char *p = buffer_chunk(b, at, &n);
        if (!n) break;
        if (n > len) n = len;
        memcpy(out, p, n);
    }
}

char *buffer_dup(const struct buffer *b, size_t at, size_t len)
{
    size_t total = buffer_length(b);
    if (at > total || len > total - at || len == SIZE_MAX) return NULL;
    char *s = malloc(len + 1);
    if (s) { buffer_copy(b, at, len, s); s[len] = '\0'; }
    return s;
}

const char *buffer_text(struct buffer *b)
{
    move_gap(b, buffer_length(b));
    if (!b->data) return "";
    b->data[b->gap] = '\0';
    return b->data;
}

void buffer_line_col(const struct buffer *b, size_t at, size_t *line, size_t *col)
{
    *line = buffer_line_of(b, at);
    *col = at - buffer_line_start(b, *line);
}

size_t buffer_line_start(const struct buffer *b, size_t line)
{
    return line < b->lines ? b->line[line] : buffer_length(b);
}

size_t buffer_line_end(const struct buffer *b, size_t line)
{
    return line < b->lines && line + 1 < b->lines ? b->line[line + 1] - 1 : buffer_length(b);
}

size_t buffer_line_length(const struct buffer *b, size_t line)
{
    return buffer_line_end(b, line) - buffer_line_start(b, line);
}

uint32_t buffer_char(const struct buffer *b, size_t at, size_t *bytes)
{
    unsigned char s[4];
    size_t total = buffer_length(b);
    if (at >= total) { *bytes = 0; return 0; }
    size_t n = total - at < sizeof s ? total - at : sizeof s;
    buffer_copy(b, at, n, (char *)s);
    const unsigned char *p = s;
    uint32_t cp = base_utf8_decode(&p, s + n);
    *bytes = (size_t)(p - s);
    return cp;
}

size_t buffer_step(const struct buffer *b, size_t at, int dir, int cluster)
{
    size_t total = buffer_length(b), n;
    if (dir > 0) {
        if (at >= total) return total;
        uint32_t cp = buffer_char(b, at, &n);
        at += n;
        if (!cluster || cp == '\n') return at;
        while (at < total) {
            uint32_t next = buffer_char(b, at, &n);
            if (base_unicode_char_cells(next) != 0 && !(cp == 0x200D && next != '\n')) break;
            cp = next; at += n;
        }
        return at;
    }
    while (at > 0) {
        size_t p = at - 1;
        /* The lead byte up to three back whose sequence ends here; else one byte. */
        for (size_t k = 2; k <= 4 && k <= at; k++) {
            if ((buffer_byte(b, at - k + 1) & 0xC0) != 0x80) break;
            if ((buffer_byte(b, at - k) & 0xC0) != 0x80) {
                buffer_char(b, at - k, &n);
                if (n == k) p = at - k;
                break;
            }
        }
        at = p;
        if (!cluster) return at;
        uint32_t cp = buffer_char(b, at, &n);
        if (cp == '\n' || base_unicode_char_cells(cp) != 0) {
            if (at > 0 && buffer_char(b, buffer_step(b, at, -1, 0), &n) == 0x200D && cp != '\n') continue;
            break;
        }
    }
    return at;
}
