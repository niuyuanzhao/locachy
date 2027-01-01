/*
 * edit's search (edit-search.h) with PCRE2, as KTextEditor's search bar
 * searches (src/search/katesearchbar.cpp, kateregexpsearch.cpp,
 * kateplaintextsearch.cpp): plain text as it is typed; whole words as the
 * plain text between \b marks; escape sequences as plain text with Kate's
 * escapes read first; and regular expressions with Unicode properties for \w
 * and \b. Matching case is a choice. The text is matched a line at a time,
 * so that ^ and $ are a line's start and end and nothing matches a line
 * break, unless the pattern may match one (\n, \x...., \0...), as
 * KateRegExpSearch does; there, as in Kate, \s is [ \t].
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include "base.h"
#include "config.h"
#include "edit-search.h"

void search_free(struct search *s)
{
    pcre2_match_data_free(s->match);
    pcre2_code_free(s->re);
    s->re = s->match = NULL;
}

/* The output of buildReplacement, with its case conversion. */
enum { KEEP, UPPER, UPPER_FIRST, LOWER, LOWER_FIRST };
struct out {
    struct conf_buf bytes;
    int conv;
    int failed; /* a piece could not be added: the text is incomplete */
};

/* A piece of text, converted as the last \U \u \L \l \E says (\u and \l
 * only its first character, and then no more). */
static void out_text(struct out *o, const char *p, size_t n)
{
    if (n == 0 || o->failed) return;
    if (o->conv == KEEP) { if (conf_buf_add(&o->bytes, p, n) < 0) o->failed = 1; return; }
    const unsigned char *next = (const unsigned char *)p, *end = next + n;
    while (next < end && !o->failed) {
        const unsigned char *start = next;
        uint32_t cp = base_utf8_decode(&next, end);
        char e[4];
        size_t el = 1;
        if (next - start == 1 && *start >= 0x80) e[0] = (char)*start; /* keep malformed bytes */
        else {
            cp = (uint32_t)(o->conv == UPPER || o->conv == UPPER_FIRST ? towupper((wint_t)cp) : towlower((wint_t)cp));
            el = (size_t)base_utf8_encode(cp, e);
        }
        if (conf_buf_add(&o->bytes, e, el) < 0) o->failed = 1;
        if (o->conv == UPPER_FIRST || o->conv == LOWER_FIRST) {
            o->conv = KEEP;
            if (!o->failed && conf_buf_add(&o->bytes, (const char *)next, (size_t)(end - next)) < 0) o->failed = 1;
            return;
        }
    }
}

/* KateRegExpSearch::buildReplacement: goodies are the replacement's own
 * (case conversion, the counter); without them it reads escape sequences.
 * Returns a NUL-terminated buffer with *len bytes, or NULL on OOM. */
char *search_replacement(struct search *s, struct buffer *b, const char *in, int counter, size_t *out_len)
{
    size_t len = strlen(in);
    int goodies = s != NULL;
    if (goodies && ((s->mode != SEARCH_REGEX && s->mode != SEARCH_ESCAPES) || !strchr(in, '\\'))) {
        *out_len = len;
        return strdup(in);
    }
    struct out out = {0}, *o = &out;
    for (size_t i = 0; !o->failed && i < len;) {
        size_t literal = strcspn(in + i, "\\");
        if (literal || i + 1 == len) {
            if (!literal) literal = 1;
            out_text(o, in + i, literal); i += literal; continue;
        }
        char c = in[i + 1];
        int cap = -1;
        size_t digits_from = 0, digits_to = 0; /* a \{nnn} number, as text when it names no group */
        if (c == '0') {
            /* \0ooo (first digit 0..3), else the whole match */
            if (i + 4 < len && in[i + 2] >= '0' && in[i + 2] <= '3' && in[i + 3] >= '0' &&
                in[i + 3] <= '7' && in[i + 4] >= '0' && in[i + 4] <= '7') {
                char e[4];
                uint32_t v = (uint32_t)((in[i + 2] - '0') * 64 + (in[i + 3] - '0') * 8 + (in[i + 4] - '0'));
                out_text(o, e, (size_t)base_utf8_encode(v, e));
                i += 5; continue;
            }
            cap = 0; i += 2;
        } else if (c >= '1' && c <= '9') {
            cap = c - '0'; i += 2;
        } else if (c == '{') {
            /* \{nnn}: any group. A number past int names no group: cap goes
             * to -1 and its digits are copied as text. */
            size_t k = i + 2;
            digits_from = k; cap = 0;
            while (k < len && in[k] >= '0' && in[k] <= '9') {
                cap = cap >= 0 && cap <= (INT_MAX - 9) / 10 ? cap * 10 + (in[k] - '0') : -1;
                k++;
            }
            digits_to = k;
            if (k < len && in[k] == '}') k++;
            i = k;
        } else if (strchr("ELlUu", c)) {
            if (!goodies) out_text(o, in + i + 1, 1);
            else o->conv = c == 'L' ? LOWER : c == 'l' ? LOWER_FIRST : c == 'U' ? UPPER : c == 'u' ? UPPER_FIRST : KEEP;
            i += 2; continue;
        } else if (c == '#') {
            if (!goodies) { out_text(o, "#", 1); i += 2; continue; }
            int width = 1;
            while (i + 1 + (size_t)width < len && in[i + 1 + width] == '#') width++;
            char num[16];
            int n = snprintf(num, sizeof num, "%d", counter), sign = counter < 0;
            int saved = o->conv; o->conv = KEEP;
            if (sign) out_text(o, "-", 1);
            for (int pad = n - sign; pad < width; pad++) out_text(o, "0", 1);
            out_text(o, num + sign, (size_t)(n - sign));
            o->conv = saved;
            i += 1 + (size_t)width; continue;
        } else if (strchr("afnrtv", c)) {
            static const char codes[] = "\a\f\n\r\t\v", names[] = "afnrtv";
            out_text(o, &codes[strchr(names, c) - names], 1);
            i += 2; continue;
        } else if (c == 'x') {
            if (i + 5 < len) {
                char hex[] = { in[i + 2], in[i + 3], in[i + 4], in[i + 5], '\0' };
                uint8_t bytes[2];
                if (base_hex_decode(hex, bytes, sizeof bytes) == 0) {
                    uint32_t v = (uint32_t)bytes[0] << 8 | bytes[1];
                    char e[4];
                    out_text(o, e, (size_t)base_utf8_encode(v, e));
                    i += 6; continue;
                }
            }
            out_text(o, "x", 1); i += 2; continue;
        } else {
            const unsigned char *start = (const unsigned char *)in + i + 1, *next = start;
            base_utf8_decode(&next, (const unsigned char *)in + len);
            out_text(o, (const char *)start, (size_t)(next - start));
            i = (size_t)((const char *)next - in); continue;
        }
        /* A group: its text, or its number when there is no such group. */
        if (s && b && cap >= 0 && cap < s->groups && cap < SEARCH_GROUPS) {
            if (s->group_start[cap] != (size_t)-1) {
                char *t = buffer_dup(b, s->group_start[cap], s->group_end[cap] - s->group_start[cap]);
                if (t) { out_text(o, t, s->group_end[cap] - s->group_start[cap]); free(t); }
                else o->failed = 1;
            }
        } else {
            int saved = o->conv; o->conv = KEEP;
            if (cap < 0) {
                size_t z = digits_from;
                while (z + 1 < digits_to && in[z] == '0') z++;
                out_text(o, in + z, digits_to - z);
            } else {
                char num[16];
                out_text(o, num, (size_t)snprintf(num, sizeof num, "%d", cap));
            }
            o->conv = saved;
        }
    }
    if (o->failed) { free(o->bytes.data); return NULL; }
    *out_len = o->bytes.len;
    return o->bytes.data ? o->bytes.data : strdup("");
}

int search_valid(const char *pattern, int mode)
{
    size_t n = strlen(pattern);
    if (n == 0 || mode != SEARCH_WORDS) return n > 0;
    return pattern[0] != ' ' && pattern[0] != '\t' && pattern[n - 1] != ' ' && pattern[n - 1] != '\t';
}

int search_compile(struct search *s, const char *pattern, int mode, int match_case)
{
    search_free(s);
    s->error[0] = '\0'; s->mode = mode; s->match_case = match_case;
    uint32_t options = PCRE2_UTF | PCRE2_UCP | PCRE2_MATCH_INVALID_UTF | PCRE2_MULTILINE | (match_case ? 0 : PCRE2_CASELESS);
    struct conf_buf p = {0};
    int fail = 0;
    if (mode == SEARCH_REGEX) {
        /* KateRegExpSearch::repairPattern: \s as [ \t], and whether the pattern may
         * match a line break (\n, \x...., \0...). */
        size_t len = strlen(pattern);
        int in_class = 0;
        s->multiline = 0;
        for (size_t i = 0; !fail && i < len;) {
            if (pattern[i] == '\\' && i + 1 < len) {
                char c = pattern[i + 1];
                size_t take = 2;
                if (c == 'x' || c == '0') {
                    s->multiline = 1;
                    take = c == 'x' ? (i + 5 < len ? 6 : 2) : (i + 4 < len ? 5 : 2);
                } else if (c == 's') {
                    const char *with = in_class ? " \\t" : "[ \\t]";
                    fail = conf_buf_add(&p, with, strlen(with)) < 0;
                    i += 2; continue;
                } else if (c == 'n') s->multiline = 1;
                fail = conf_buf_add(&p, pattern + i, take) < 0;
                i += take; continue;
            }
            if (!in_class && pattern[i] == '[') in_class = 1;
            else if (in_class && pattern[i] == ']') in_class = 0;
            fail = conf_buf_add(&p, pattern + i++, 1) < 0;
        }
    } else {
        /* Plain text: the characters as they are, between \b for words. */
        size_t n = strlen(pattern);
        char *owned = mode == SEARCH_ESCAPES ? search_replacement(NULL, NULL, pattern, 0, &n) : NULL;
        const char *text = owned ? owned : pattern;
        fail = mode == SEARCH_ESCAPES && !owned;
        if (!fail) fail = conf_buf_add(&p, mode == SEARCH_WORDS ? "\\b\\Q" : "\\Q", mode == SEARCH_WORDS ? 4 : 2) < 0;
        for (size_t i = 0; !fail && i < n; i++) {
            if (text[i] == '\\' && i + 1 < n && text[i + 1] == 'E') fail = conf_buf_add(&p, "\\E\\\\\\Q", 6) < 0;
            else if (text[i] == '\n') fail = conf_buf_add(&p, "\\E\\n\\Q", 6) < 0;
            else fail = conf_buf_add(&p, text + i, 1) < 0;
        }
        if (!fail) fail = conf_buf_add(&p, mode == SEARCH_WORDS ? "\\E\\b" : "\\E", mode == SEARCH_WORDS ? 4 : 2) < 0;
        s->multiline = !fail && memchr(text, '\n', n) != NULL;
        free(owned);
    }
    if (fail) { free(p.data); base_copy_z(s->error, sizeof s->error, _("No memory")); return -1; }
    int code;
    PCRE2_SIZE offset;
    s->re = pcre2_compile((PCRE2_SPTR)(p.data ? p.data : ""), p.len, options, &code, &offset, NULL);
    free(p.data);
    if (!s->re) {
        PCRE2_UCHAR msg[120] = {0};
        pcre2_get_error_message(code, msg, sizeof msg);
        base_copy_z(s->error, sizeof s->error, (char *)msg);
        return -1;
    }
    pcre2_jit_compile(s->re, PCRE2_JIT_COMPLETE);
    s->match = pcre2_match_data_create_from_pattern(s->re, NULL);
    if (!s->match) { search_free(s); base_copy_z(s->error, sizeof s->error, _("No memory")); return -1; }
    uint32_t count = 0;
    pcre2_pattern_info(s->re, PCRE2_INFO_CAPTURECOUNT, &count);
    s->groups = mode == SEARCH_REGEX ? (int)count + 1 : 1;
    return 0;
}

/* Walk the same subjects and capture offsets for Find and Find All. A
 * backwards search retains the last nonoverlapping match in its first
 * matching subject, since PCRE2 itself always searches forwards. */
int search_walk(struct search *s, struct buffer *b, size_t at, int backwards, size_t lo, size_t hi,
                size_t *start, size_t *end,
                int (*emit)(struct search *, size_t, size_t, void *), void *context)
{
    if (!s->re) return 0;
    size_t total = buffer_length(b);
    if (hi > total) hi = total;
    if (lo > hi) return 0;
    if (at < lo) at = lo;
    if (at > hi) at = hi;
    const char *text = buffer_text(b);
    size_t first = buffer_line_of(b, at);
    for (size_t l = first; l < b->lines || (!b->lines && l == 0);) {
        size_t ls = s->multiline ? 0 : buffer_line_start(b, l), le = s->multiline ? hi : buffer_line_end(b, l);
        if (ls > hi || le < lo) break;
        size_t stop = le < hi ? le : hi, from = backwards ? (ls < lo ? lo : ls) : (l == first && at > ls ? at : ls);
        size_t limit = backwards && l == first ? at : stop;
        int found = 0;
        for (; from <= limit;) {
            int groups = pcre2_match(s->re, (PCRE2_SPTR)text + ls, stop - ls, from - ls, 0, s->match, NULL);
            if (groups <= 0) break;
            PCRE2_SIZE *ov = pcre2_get_ovector_pointer(s->match);
            size_t a = ls + ov[0], e = ls + ov[1];
            if (e > limit || a > limit) break;
            for (int g = 0; g < SEARCH_GROUPS; g++) {
                s->group_start[g] = g < groups && ov[2 * g] != PCRE2_UNSET ? ls + ov[2 * g] : SIZE_MAX;
                s->group_end[g] = g < groups && ov[2 * g + 1] != PCRE2_UNSET ? ls + ov[2 * g + 1] : SIZE_MAX;
            }
            found = 1;
            if (!backwards) {
                if (!emit) {
                    if (start) *start = a;
                    if (end) *end = e;
                    return 1;
                }
                int result = emit(s, a, e, context);
                if (result) return result;
            }
            from = e > a ? e : buffer_step(b, a, 1, 0);
            if (from == a && a == e) break;
        }
        if (backwards && found) {
            if (start) *start = s->group_start[0];
            if (end) *end = s->group_end[0];
            return 1;
        }
        if (s->multiline || (backwards && !l)) break;
        l = backwards ? l - 1 : l + 1;
    }
    return 0;
}
