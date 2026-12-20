/*
 * The growable buffer conf_transform callbacks build their replacement in
 * (config.h). Its own file, not rc.c: a program that appends to a buffer
 * links this and not rc.c's readers and writers.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "config.h"

int conf_buf_add(struct conf_buf *b, const char *data, size_t n)
{
    if (n == 0) return 0;
    if (n > SIZE_MAX - b->len - 1) { errno = EOVERFLOW; return -1; }
    size_t need = b->len + n + 1;
    if (need > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < need) {
            if (cap > SIZE_MAX / 2) { cap = need; break; }
            cap *= 2;
        }
        char *p = realloc(b->data, cap);
        if (!p) return -1;
        b->data = p; b->cap = cap;
    }
    memcpy(b->data + b->len, data, n);
    b->len += n; b->data[b->len] = '\0';
    return 0;
}

char *conf_assignment_value(char *value)
{
    char *end, *rest;
    if (*value == '"') {
        end = strchr(++value, '"');
        if (!end) return NULL;
        rest = end + 1;
    } else end = rest = value + strcspn(value, " \t#");
    rest += strspn(rest, " \t");
    if (*rest && *rest != '#') return NULL;
    *end = '\0';
    return value;
}

int conf_replace_text(const char *old, size_t length, int exists,
                      char **replacement, size_t *size, void *arg)
{
    const char *text = arg;
    *size = strlen(text);
    if (exists && length == *size && !memcmp(old, text, length)) return 1;
    *replacement = malloc(*size + 1);
    if (*replacement) memcpy(*replacement, text, *size + 1);
    return *replacement ? 0 : -1;
}
