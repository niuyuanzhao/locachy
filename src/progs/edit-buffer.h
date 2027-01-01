/* edit's text: a gap buffer of UTF-8 bytes with "\n" ending lines (the
 * file's own line ends and encoding are kept beside it, edit-file.c), and the
 * offset of every line's start. Offsets are bytes of the text, not counting
 * the gap. */
#ifndef LOCACHY_EDIT_BUFFER_H
#define LOCACHY_EDIT_BUFFER_H

#include <stddef.h>
#include <stdint.h>

/* Zero-initialize before use. A zeroed buffer is empty and has no index yet;
 * the first set or splice installs one (even for empty text). */
struct buffer {
    char *data;            /* [0, gap) and [gap_end, size): the text */
    size_t gap, gap_end, size;
    size_t *line;          /* line[i]: where line i starts */
    size_t lines, line_size;
};

/* One replacement of buffer_replace_many: from at, len bytes become text
 * (new_len bytes). They come in order and do not overlap. */
struct replacement {
    size_t at, len;
    const char *text;
    size_t new_len;
};

void buffer_free(struct buffer *b);
size_t buffer_length(const struct buffer *b);
/* Replace all text: 0, or -1 (no memory, buffer unchanged). With take set,
 * text is heap-allocated and this call takes ownership even on failure. */
int buffer_set(struct buffer *b, const char *text, size_t len, int take);
int buffer_splice(struct buffer *b, size_t at, size_t remove, const char *text, size_t len);
/* Many replacements in one pass over the text (replace all): 0, or -1. */
int buffer_replace_many(struct buffer *b, const struct replacement *r, size_t n);

int buffer_byte(const struct buffer *b, size_t at); /* -1 past the end */
void buffer_copy(const struct buffer *b, size_t at, size_t len, char *out);
/* A copy of len bytes from at with a NUL after them; NULL if no memory. */
char *buffer_dup(const struct buffer *b, size_t at, size_t len);
/* The bytes from at up to the gap or the end, *len of them, without copying. */
const char *buffer_chunk(const struct buffer *b, size_t at, size_t *len);
/* All text (the gap moved after it), followed by a NUL. Embedded NULs are data. */
const char *buffer_text(struct buffer *b);

size_t buffer_line_start(const struct buffer *b, size_t line);
size_t buffer_line_end(const struct buffer *b, size_t line);
size_t buffer_line_length(const struct buffer *b, size_t line); /* without its "\n" */
size_t buffer_line_of(const struct buffer *b, size_t at);
/* Line and the byte in it of a position. */
void buffer_line_col(const struct buffer *b, size_t at, size_t *line, size_t *col);

/* Characters as screen_text reads them: a complete UTF-8 sequence, else one
 * byte (drawn as "?"). Gives the code point and its byte count; at the end,
 * both are zero. */
uint32_t buffer_char(const struct buffer *b, size_t at, size_t *bytes);
/* Step one code point or combining/ZWJ cluster forward (dir > 0) or back. */
size_t buffer_step(const struct buffer *b, size_t at, int dir, int cluster);

#endif
