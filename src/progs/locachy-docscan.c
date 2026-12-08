/*
 * locachy-docscan: sandboxed document text extractor for LOCachy search.
 *
 * Usage: locachy-docscan FILE
 *
 * Reads at most 8 MiB from a regular file (never following symlinks) and writes
 * at most 1 MiB of UTF-8 text to stdout. Exits 0 on success; on failure writes
 * at most one short line to stderr and exits non-zero.
 *
 * Supported formats:
 *   - Plain text (known text/code extensions or UTF-8 / NUL-free sniff;
 *     invalid UTF-8 bytes replaced by U+FFFD).
 *   - PDF via libmupdf (compiled in by default; disable with -DDOCSCAN_NO_MUPDF
 *     when libmupdf is absent).
 *   - DOCX (word/document.xml), ODT (content.xml), EPUB (*.xhtml / *.html)
 *     via libarchive plus an XML/HTML tag stripper and entity decoder.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "file-io.h"

#ifdef DOCSCAN_NO_MUPDF
#define HAVE_MUPDF 0
#else
#define HAVE_MUPDF 1
#include <mupdf/fitz.h>
#endif

/* Limits enforced by the search contract. */
#define MAX_INPUT_BYTES    (8u * 1024u * 1024u)
#define MAX_OUTPUT_BYTES   (1u * 1024u * 1024u)
#define MAX_MEMBER_BYTES   (16u * 1024u * 1024u)
#define MAX_UNPACKED_TOTAL (32u * 1024u * 1024u)
#define MAX_ZIP_ENTRIES    4096u
#define MAX_PDF_PAGES      2000
#define SNIFF_BYTES        8192u
#define RLIMIT_AS_BYTES    (512ull * 1024ull * 1024ull)
#define RLIMIT_CPU_SECS    10u

/* Exit codes (non-zero on any failure). */
enum {
    EXIT_OK          = 0,
    EXIT_ERR         = 1,
    EXIT_USAGE       = 2,
    EXIT_TOO_LARGE   = 3,
    EXIT_UNSUPPORTED = 4,
    EXIT_SANDBOX     = 5,
    EXIT_NOT_REGULAR = 6,
};

static const char docscan_usage[] = "usage: locachy-docscan FILE\n";

static int stderr_written;

__attribute__((format(printf, 2, 3), noreturn))
static void die(int code, const char *fmt, ...)
{
    if (!stderr_written && fmt && *fmt) {
        char line[512];
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        if (n < 0) n = 0;
        size_t len = (size_t)n < sizeof line - 1 ? (size_t)n : sizeof line - 1;
        /* Keep stderr strictly to one short line. */
        for (size_t i = 0; i < len; i++) {
            if (line[i] == '\n' || line[i] == '\r') line[i] = ' ';
        }
        line[len] = '\0';
        if (dprintf(STDERR_FILENO, "locachy-docscan: %s\n", line) < 0) {}
        stderr_written = 1;
    }
    _exit(code);
}

/* ---- Bounded stdout writer ---- */

struct outbuf {
    unsigned char buf[16384];
    size_t len;
    size_t total;
    int full;
    int pipe_closed;
};

static int out_flush(struct outbuf *o)
{
    size_t off = 0;
    while (off < o->len) {
        ssize_t w = write(STDOUT_FILENO, o->buf + off, o->len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EPIPE) {
                o->len = 0;
                o->pipe_closed = 1;
                return -1;
            }
            die(EXIT_ERR, "write stdout: %s", strerror(errno));
        }
        if (w == 0) {
            o->len = 0;
            o->pipe_closed = 1;
            return -1;
        }
        off += (size_t)w;
    }
    o->len = 0;
    return 0;
}

/* Write one complete UTF-8 byte sequence (len 1..4) without exceeding the
 * 1 MiB output cap or splitting a multi-byte character across the cap. */
static int out_put_bytes(struct outbuf *o, const unsigned char *p, size_t n)
{
    if (o->full || o->pipe_closed || n == 0) return o->pipe_closed ? -1 : 0;
    if (n > MAX_OUTPUT_BYTES - o->total) {
        o->full = 1;
        return 0;
    }
    if (o->len + n > sizeof o->buf && out_flush(o) < 0) return -1;
    if (n > sizeof o->buf) {
        for (size_t off = 0; off < n;) {
            size_t chunk = n - off;
            if (chunk > sizeof o->buf) chunk = sizeof o->buf;
            memcpy(o->buf, p + off, chunk);
            o->len = chunk;
            if (out_flush(o) < 0) return -1;
            off += chunk;
        }
    } else {
        memcpy(o->buf + o->len, p, n);
        o->len += n;
    }
    o->total += n;
    if (o->total >= MAX_OUTPUT_BYTES) o->full = 1;
    return 0;
}

/* ---- UTF-8 validation and sanitizing ---- */

/* Validate one strict UTF-8 sequence starting at s[0..n-1]. Returns its byte
 * length (1..4) if valid, or 0 if invalid. */
static size_t utf8_valid_seq(const unsigned char *s, size_t n)
{
    if (n == 0) return 0;
    const unsigned char *p = s;
    uint32_t cp = base_utf8_next(&p, s + n, BASE_UTF8_STRICT);
    if (cp == 0xFFFDu && (p - s != 3 || s[0] != 0xEF || s[1] != 0xBF || s[2] != 0xBD))
        return 0;
    return (size_t)(p - s);
}

/* Emit s[0..n-1] as valid UTF-8, replacing any invalid byte or NUL with U+FFFD.
 * When strip_bom is non-zero, skip a leading UTF-8 BOM. */
static int out_put_utf8_sanitized(struct outbuf *o, const unsigned char *s, size_t n, int strip_bom)
{
    static const unsigned char fffd[3] = { 0xEF, 0xBF, 0xBD };
    size_t i = (strip_bom && n >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) ? 3 : 0;
    while (i < n && !o->full && !o->pipe_closed) {
        if (s[i] == 0) {
            if (out_put_bytes(o, fffd, sizeof fffd) < 0) return -1;
            i++;
            continue;
        }
        size_t len = utf8_valid_seq(s + i, n - i);
        if (len > 0) {
            /* Batch consecutive valid non-NUL bytes for throughput. */
            size_t start = i;
            i += len;
            while (i < n && s[i] != 0) {
                size_t next = utf8_valid_seq(s + i, n - i);
                if (next == 0) break;
                i += next;
            }
            /* Emit per codepoint only near the output cap so we never split UTF-8. */
            size_t run = i - start;
            if (run <= MAX_OUTPUT_BYTES - o->total) {
                if (out_put_bytes(o, s + start, run) < 0) return -1;
            } else {
                for (size_t p = start; p < i && !o->full && !o->pipe_closed;) {
                    size_t clen = utf8_valid_seq(s + p, i - p);
                    if (clen == 0) break;
                    if (out_put_bytes(o, s + p, clen) < 0) return -1;
                    p += clen;
                }
            }
        } else {
            if (out_put_bytes(o, fffd, sizeof fffd) < 0) return -1;
            i++;
        }
    }
    return o->pipe_closed ? -1 : 0;
}

/* ---- File classification ---- */

static const char *file_extension(const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    return (!dot || dot == base) ? "" : dot + 1;
}

/* ---- XML / HTML tag stripper + entity decoder + whitespace collapser ---- */

enum xml_state {
    XS_TEXT = 0,
    XS_LT,          /* saw '<' */
    XS_TAG,         /* inside <...> */
    XS_TAG_SQ,      /* inside '...' in tag */
    XS_TAG_DQ,      /* inside "..." in tag */
    XS_BANG,        /* saw "<!" */
    XS_COMMENT,     /* inside <!-- ... --> */
    XS_CDATA,       /* inside <![CDATA[ ... ]]> */
    XS_PI,          /* inside <? ... ?> */
    XS_ENTITY,      /* inside &...; */
};

struct xml_stripper {
    struct outbuf *out;
    enum xml_state state;
    int html_mode;          /* skip <script>/<style> bodies in EPUB HTML/XHTML */
    int skip_tag;           /* 0=none, 1=script, 2=style */
    int need_space;         /* pending collapsed whitespace */
    int emitted_any;        /* whether any non-whitespace has been emitted */
    char tag_name[32];
    size_t tag_len;
    int tag_closing;
    int tag_self_closing;
    int tag_name_done;
    char bang_buf[12];
    size_t bang_len;
    int dash_count;         /* consecutive '-' in comment or ']' in CDATA */
    int prev_qmark;         /* saw '?' inside PI */
    char ent_buf[32];
    size_t ent_len;
};

static int xml_emit_utf8_bytes(struct xml_stripper *x, const unsigned char *p, size_t n)
{
    if (x->out->full || x->out->pipe_closed) return x->out->pipe_closed ? -1 : 0;
    if ((n == 1 && p[0] && strchr(" \t\n\r\f\v", p[0])) ||
        (n == 2 && p[0] == 0xC2u && p[1] == 0xA0u)) {
        if (x->emitted_any) x->need_space = 1;
        return 0;
    }
    if (x->need_space) {
        static const unsigned char sp = ' ';
        if (out_put_bytes(x->out, &sp, 1) < 0) return -1;
        x->need_space = 0;
        if (x->out->full) return 0;
    }
    x->emitted_any = 1;
    return out_put_bytes(x->out, p, n);
}

static int xml_emit_rune(struct xml_stripper *x, uint32_t cp)
{
    char u[4];
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;
    int n = base_utf8_encode(cp, u);
    return xml_emit_utf8_bytes(x, (const unsigned char *)u, (size_t)n);
}

static int xml_flush_raw_entity(struct xml_stripper *x)
{
    if (!x->skip_tag) {
        if (xml_emit_rune(x, '&') < 0) return -1;
        for (size_t i = 0; i < x->ent_len; i++) {
            if (xml_emit_rune(x, (unsigned char)x->ent_buf[i]) < 0) return -1;
        }
    }
    x->ent_len = 0;
    return 0;
}

/* Emit one byte or valid UTF-8 sequence from buf[*i..n), advancing *i. */
static int xml_emit_next_char(struct xml_stripper *x, const unsigned char *buf, size_t n, size_t *i)
{
    static const unsigned char fffd[3] = { 0xEF, 0xBF, 0xBD };
    if (x->skip_tag) { (*i)++; return 0; }
    const unsigned char *p = buf + *i;
    size_t len = !*p ? 0 : *p < 0x80u ? 1 : utf8_valid_seq(p, n - *i);
    *i += len ? len : 1;
    return xml_emit_utf8_bytes(x, len ? p : fffd, len ? len : sizeof fffd);
}

/* Feed one complete XML/XHTML member buffer (already bounded to MAX_MEMBER_BYTES). */
static int xml_strip_buffer(struct xml_stripper *x, const unsigned char *buf, size_t n)
{
    static const struct { const char *name; size_t len; uint32_t cp; } named_ents[] = {
        { "amp", 3, '&' }, { "lt", 2, '<' }, { "gt", 2, '>' },
        { "quot", 4, '"' }, { "apos", 4, '\'' }, { "nbsp", 4, ' ' },
    };
    static const char *const sep_tags[] = {
        "p", "br", "cr", "tab", "tr", "tc", "td", "th",
        "div", "li", "h", "h1", "h2", "h3", "h4", "h5", "h6",
        "blockquote", "pre", "section", "article", "header", "footer",
        "nav", "aside", "dt", "dd", "caption", "title", "hr",
        "line-break", "table-row", "table-cell", "list-item",
        NULL
    };
    size_t i = (n >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) ? 3 : 0;

    while (i < n && !x->out->full && !x->out->pipe_closed) {
        unsigned char c = buf[i];
        switch (x->state) {
        case XS_TEXT:
            if (c == '<') {
                x->state = XS_LT;
                x->tag_len = 0;
                x->tag_closing = x->tag_self_closing = x->tag_name_done = 0;
                i++;
            } else if (c == '&') {
                x->state = XS_ENTITY;
                x->ent_len = 0;
                i++;
            } else if (xml_emit_next_char(x, buf, n, &i) < 0) {
                return -1;
            }
            break;

        case XS_ENTITY:
            if (c == ';') {
                if (!x->skip_tag) {
                    uint32_t cp = 0;
                    int ok = 0;
                    if (x->ent_len > 0 && x->ent_buf[0] == '#') {
                        size_t j = 1;
                        unsigned base = 10u;
                        if (j < x->ent_len && (x->ent_buf[j] == 'x' || x->ent_buf[j] == 'X')) { base = 16u; j++; }
                        if (j < x->ent_len) {
                            uint64_t v = 0;
                            ok = 1;
                            for (; j < x->ent_len; j++) {
                                unsigned char ec = (unsigned char)x->ent_buf[j];
                                unsigned d;
                                if (ec >= '0' && ec <= '9') d = (unsigned)(ec - '0');
                                else if (base == 16u && ec >= 'a' && ec <= 'f') d = (unsigned)(ec - 'a' + 10);
                                else if (base == 16u && ec >= 'A' && ec <= 'F') d = (unsigned)(ec - 'A' + 10);
                                else { ok = 0; break; }
                                v = v * base + d;
                                if (v > 0x10FFFFu) { ok = 0; break; }
                            }
                            if (ok) cp = (v == 0 || (v >= 0xD800u && v <= 0xDFFFu)) ? 0xFFFDu : (uint32_t)v;
                        }
                    } else {
                        for (size_t j = 0; j < sizeof named_ents / sizeof named_ents[0]; j++) {
                            if (x->ent_len == named_ents[j].len &&
                                memcmp(x->ent_buf, named_ents[j].name, x->ent_len) == 0) {
                                cp = named_ents[j].cp;
                                ok = 1;
                                break;
                            }
                        }
                    }
                    if (ok) {
                        if (xml_emit_rune(x, cp) < 0) return -1;
                    } else if (xml_flush_raw_entity(x) < 0 || xml_emit_rune(x, ';') < 0) {
                        return -1;
                    }
                }
                x->ent_len = 0;
                x->state = XS_TEXT;
                i++;
            } else if (c == '<' || c == '&' || isspace(c) || x->ent_len >= sizeof(x->ent_buf) - 1) {
                if (xml_flush_raw_entity(x) < 0) return -1;
                x->state = XS_TEXT;
                /* Reprocess current byte in XS_TEXT. */
            } else {
                x->ent_buf[x->ent_len++] = (char)c;
                i++;
            }
            break;

        case XS_LT:
            if (c == '!') {
                x->state = XS_BANG;
                x->bang_len = 0;
            } else if (c == '?') {
                x->state = XS_PI;
                x->prev_qmark = 0;
            } else if (c == '/' || isalpha(c) || c == '_' || c == ':') {
                if (c == '/') x->tag_closing = 1;
                else x->tag_name[x->tag_len++] = (char)c;
                x->state = XS_TAG;
            } else {
                x->state = XS_TEXT;
                if (c != '>') {
                    /* Stray '<': emit it and reprocess c as text. */
                    if (!x->skip_tag && xml_emit_rune(x, '<') < 0) return -1;
                    break;
                }
            }
            i++;
            break;

        case XS_TAG:
            if (c == '>') {
                x->tag_name[x->tag_len] = '\0';
                const char *colon = strchr(x->tag_name, ':');
                const char *local = colon ? colon + 1 : x->tag_name;
                if (x->html_mode) {
                    if (!x->tag_closing && !x->tag_self_closing && x->skip_tag == 0) {
                        if (strcasecmp(local, "script") == 0) x->skip_tag = 1;
                        else if (strcasecmp(local, "style") == 0) x->skip_tag = 2;
                    } else if (x->tag_closing &&
                               ((x->skip_tag == 1 && strcasecmp(local, "script") == 0) ||
                                (x->skip_tag == 2 && strcasecmp(local, "style") == 0))) {
                        x->skip_tag = 0;
                    }
                }
                /* Separate adjacent words on block/break tags without splitting inline spans. */
                if (x->skip_tag == 0 && x->emitted_any) {
                    if (strcasecmp(x->tag_name, "text:s") == 0) {
                        x->need_space = 1;
                    } else {
                        for (size_t j = 0; sep_tags[j]; j++) {
                            if (strcasecmp(local, sep_tags[j]) == 0) { x->need_space = 1; break; }
                        }
                    }
                }
                x->state = XS_TEXT;
            } else if (c == '\'' || c == '"') {
                x->tag_name_done = 1;
                x->tag_self_closing = 0;
                x->state = c == '\'' ? XS_TAG_SQ : XS_TAG_DQ;
            } else if (c == '/' || isspace(c)) {
                if (x->tag_len > 0) x->tag_name_done = 1;
                if (c == '/') x->tag_self_closing = 1;
            } else {
                x->tag_self_closing = 0;
                if (!x->tag_name_done && x->tag_len < sizeof(x->tag_name) - 1)
                    x->tag_name[x->tag_len++] = (char)c;
            }
            i++;
            break;

        case XS_TAG_SQ:
        case XS_TAG_DQ:
            if (c == (x->state == XS_TAG_SQ ? '\'' : '"')) x->state = XS_TAG;
            i++;
            break;

        case XS_BANG:
            if (x->bang_len < sizeof(x->bang_buf) - 1)
                x->bang_buf[x->bang_len++] = (char)c;
            if (x->bang_len == 2 && memcmp(x->bang_buf, "--", 2) == 0) {
                x->state = XS_COMMENT;
                x->dash_count = 0;
            } else if (x->bang_len == 7 && memcmp(x->bang_buf, "[CDATA[", 7) == 0) {
                x->state = XS_CDATA;
                x->dash_count = 0;
            } else if (c == '>') {
                x->state = XS_TEXT;
            } else if (x->bang_len >= 7 ||
                       (x->bang_len == 1 && c != '-' && c != '[') ||
                       (x->bang_len == 2 && x->bang_buf[0] == '-' && c != '-') ||
                       (x->bang_buf[0] == '[' && memcmp(x->bang_buf, "[CDATA[", x->bang_len) != 0)) {
                /* <!DOCTYPE ...> or other declaration: skip until '>'. */
                x->tag_len = 0;
                x->tag_name_done = 1;
                x->state = XS_TAG;
            }
            i++;
            break;

        case XS_COMMENT:
            if (c == '-') {
                if (x->dash_count < 2) x->dash_count++;
            } else if (c == '>' && x->dash_count >= 2) {
                x->state = XS_TEXT;
                x->dash_count = 0;
            } else {
                x->dash_count = 0;
            }
            i++;
            break;

        case XS_CDATA:
            if (c == ']') {
                if (x->dash_count < 2) x->dash_count++;
                else if (!x->skip_tag && xml_emit_rune(x, ']') < 0) return -1;
                i++;
            } else if (c == '>' && x->dash_count == 2) {
                x->dash_count = 0;
                x->state = XS_TEXT;
                i++;
            } else {
                while (x->dash_count > 0) {
                    if (!x->skip_tag && xml_emit_rune(x, ']') < 0) return -1;
                    x->dash_count--;
                }
                if (xml_emit_next_char(x, buf, n, &i) < 0) return -1;
            }
            break;

        case XS_PI:
            if (x->prev_qmark && c == '>') {
                x->state = XS_TEXT;
                x->prev_qmark = 0;
            } else {
                x->prev_qmark = (c == '?');
            }
            i++;
            break;
        }
    }

    if (x->state == XS_ENTITY && !x->out->full && !x->out->pipe_closed) {
        if (xml_flush_raw_entity(x) < 0) return -1;
        x->state = XS_TEXT;
    }
    return x->out->pipe_closed ? -1 : 0;
}

/* ---- ZIP container extraction (DOCX / ODT / EPUB) via libarchive ---- */

enum zip_kind {
    ZK_DOCX = 1,
    ZK_ODT  = 2,
    ZK_EPUB = 3,
};

__attribute__((noreturn))
static void archive_die(struct archive *a, const char *prefix, const char *fallback)
{
    const char *err = archive_error_string(a);
    char msg[256];
    snprintf(msg, sizeof msg, "%s: %s", prefix, err ? err : fallback);
    archive_read_free(a);
    die(EXIT_ERR, "%s", msg);
}

static int extract_zip_doc(const unsigned char *data, size_t size, enum zip_kind kind, struct outbuf *o)
{
    struct archive *a = archive_read_new();
    if (!a) die(EXIT_ERR, "out of memory");

    /* Only enable ZIP format (no external filter programs, no unexpected formats). */
    if (archive_read_support_format_zip(a) != ARCHIVE_OK) {
        archive_read_free(a);
        die(EXIT_ERR, "libarchive zip support unavailable");
    }
    if (archive_read_open_memory(a, data, size) != ARCHIVE_OK)
        archive_die(a, "zip open failed", "invalid archive");

    struct xml_stripper xs = { .out = o, .html_mode = (kind == ZK_EPUB) };
    struct archive_entry *e = NULL;
    size_t entries = 0, matched = 0, total_unpacked = 0;

    while (!o->full && !o->pipe_closed && entries < MAX_ZIP_ENTRIES) {
        int r = archive_read_next_header(a, &e);
        if (r == ARCHIVE_RETRY) continue;
        if (r == ARCHIVE_EOF) break;
        if (r < ARCHIVE_WARN) archive_die(a, "zip read failed", "corrupt archive");
        entries++;

        if (archive_entry_filetype_is_set(e) && archive_entry_filetype(e) != AE_IFREG) continue;
        const char *name = archive_entry_pathname_utf8(e);
        if (!name) name = archive_entry_pathname(e);
        if (!name) continue;
        while (name[0] == '.' && name[1] == '/') name += 2;
        while (name[0] == '/') name++;
        if (!*name) continue;
        int want_member = kind == ZK_DOCX ? strcasecmp(name, "word/document.xml") == 0 :
                          kind == ZK_ODT  ? strcasecmp(name, "content.xml") == 0 : 0;
        if (kind == ZK_EPUB) {
            const char *mext = file_extension(name);
            want_member = strcasecmp(mext, "xhtml") == 0 || strcasecmp(mext, "html") == 0 || strcasecmp(mext, "htm") == 0;
        }
        if (!want_member) continue;
        if (archive_entry_is_encrypted(e)) {
            archive_read_free(a);
            die(EXIT_ERR, "archive member is encrypted");
        }
        /* Reject obvious zip bombs before decompressing when header declares a huge size. */
        if (archive_entry_size_is_set(e) && archive_entry_size(e) > (la_int64_t)MAX_MEMBER_BYTES) {
            archive_read_free(a);
            die(EXIT_TOO_LARGE, "archive member exceeds size limit");
        }
        if (total_unpacked >= MAX_UNPACKED_TOTAL) break;

        size_t cap = 16384, member_len = 0;
        unsigned char *member_buf = malloc(cap);
        if (!member_buf) { archive_read_free(a); die(EXIT_ERR, "out of memory"); }
        for (;;) {
            if (member_len == cap) {
                if (cap >= MAX_MEMBER_BYTES) break;
                size_t ncap = cap * 2u > MAX_MEMBER_BYTES ? MAX_MEMBER_BYTES : cap * 2u;
                unsigned char *nbuf = realloc(member_buf, ncap);
                if (!nbuf) { free(member_buf); archive_read_free(a); die(EXIT_ERR, "out of memory"); }
                member_buf = nbuf;
                cap = ncap;
            }
            size_t want = cap - member_len;
            if (want > MAX_UNPACKED_TOTAL - total_unpacked) want = MAX_UNPACKED_TOTAL - total_unpacked;
            if (want == 0) break;
            la_ssize_t nr = archive_read_data(a, member_buf + member_len, want);
            if (nr < 0) { free(member_buf); archive_die(a, "zip member read failed", "corrupt member"); }
            if (nr == 0) break;
            member_len += (size_t)nr;
            total_unpacked += (size_t)nr;
            if (member_len >= MAX_MEMBER_BYTES || total_unpacked >= MAX_UNPACKED_TOTAL) break;
        }
        matched++;
        xs = (struct xml_stripper){ .out = xs.out, .html_mode = xs.html_mode,
            .emitted_any = xs.emitted_any, .need_space = xs.emitted_any != 0 };
        int sr = xml_strip_buffer(&xs, member_buf, member_len);
        free(member_buf);
        if (sr < 0) {
            archive_read_free(a);
            return -1;
        }
        if (kind == ZK_DOCX || kind == ZK_ODT) break; /* Single primary XML payload already extracted. */
    }

    archive_read_free(a);
    if (matched == 0) die(EXIT_UNSUPPORTED, "no extractable document content in archive");
    return 0;
}

/* ---- PDF extraction via libmupdf ---- */

#if HAVE_MUPDF
static void mupdf_silent_callback(void *user, const char *message)
{
    (void)user;
    (void)message;
}

static int extract_pdf(const unsigned char *data, size_t size, struct outbuf *o)
{
    fz_context *ctx = fz_new_context(NULL, NULL, 64u << 20);
    if (!ctx) die(EXIT_ERR, "cannot initialize MuPDF");

    /* Silence MuPDF's stderr diagnostics so stderr obeys the one-line contract. */
    fz_set_warning_callback(ctx, mupdf_silent_callback, NULL);
    fz_set_error_callback(ctx, mupdf_silent_callback, NULL);

    fz_stream *stm = NULL;
    fz_document *doc = NULL;
    fz_page *page = NULL;
    fz_stext_page *stext = NULL;
    fz_device *dev = NULL;
    fz_buffer *buf = NULL;
    int err_code = 0;
    char err_msg[256] = "";

    fz_var(stm);
    fz_var(doc);
    fz_var(page);
    fz_var(stext);
    fz_var(dev);
    fz_var(buf);
    fz_var(err_code);

    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        stm = fz_open_memory(ctx, data, size);
        doc = fz_open_document_with_stream(ctx, "application/pdf", stm);
        if (fz_needs_password(ctx, doc))
            fz_throw(ctx, FZ_ERROR_UNSUPPORTED, "PDF requires a password");
        int npages = fz_count_pages(ctx, doc);
        if (npages > MAX_PDF_PAGES) npages = MAX_PDF_PAGES;

        for (int i = 0; i < npages && !o->full && !o->pipe_closed; i++) {
            page = fz_load_page(ctx, doc, i);
            fz_rect box = fz_bound_page(ctx, page);
            fz_stext_options opts;
            fz_init_stext_options(ctx, &opts);
            stext = fz_new_stext_page(ctx, box);
            dev = fz_new_stext_device(ctx, stext, &opts);
            fz_run_page(ctx, page, dev, fz_identity, NULL);
            fz_close_device(ctx, dev);
            fz_drop_device(ctx, dev);
            dev = NULL;

            buf = fz_new_buffer_from_stext_page(ctx, stext);
            unsigned char *txt = NULL;
            size_t tlen = fz_buffer_storage(ctx, buf, &txt);
            if (i > 0 && o->total > 0 && tlen > 0) {
                static const unsigned char nl = '\n';
                (void)out_put_bytes(o, &nl, 1);
            }
            if (tlen > 0) (void)out_put_utf8_sanitized(o, txt, tlen, 0);

            fz_drop_buffer(ctx, buf);
            buf = NULL;
            fz_drop_stext_page(ctx, stext);
            stext = NULL;
            fz_drop_page(ctx, page);
            page = NULL;
        }
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, buf);
        fz_drop_device(ctx, dev);
        fz_drop_stext_page(ctx, stext);
        fz_drop_page(ctx, page);
        fz_drop_document(ctx, doc);
        fz_drop_stream(ctx, stm);
    }
    fz_catch(ctx) {
        err_code = 1;
        const char *m = fz_caught_message(ctx);
        snprintf(err_msg, sizeof err_msg, "pdf: %s", m && *m ? m : "extraction failed");
        fz_ignore_error(ctx);
    }

    fz_drop_context(ctx);
    if (err_code) die(EXIT_ERR, "%s", err_msg);
    return o->pipe_closed ? -1 : 0;
}
#else
static int extract_pdf(const unsigned char *data, size_t size, struct outbuf *o)
{
    (void)data;
    (void)size;
    (void)o;
    die(EXIT_UNSUPPORTED, "PDF support not built in (libmupdf unavailable)");
}
#endif

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    if (argc != 2 || !argv[1][0] || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        fputs(docscan_usage, stderr);
        return EXIT_USAGE;
    }

    const char *path = argv[1];
    uid_t expect_uid = 0;
    gid_t expect_gid = 0;
    int dropped = 0;

    /* Drop privileges (if root) and enter sandbox BEFORE opening the target file. */
    if (getuid() == 0 || geteuid() == 0) {
        struct stat lst;
        if (lstat(path, &lst) != 0) die(EXIT_ERR, "lstat: %s", strerror(errno));
        if (!S_ISREG(lst.st_mode)) die(EXIT_NOT_REGULAR, "not a regular file");
        if (lst.st_size < 0 || (uint64_t)lst.st_size > MAX_INPUT_BYTES)
            die(EXIT_TOO_LARGE, "file exceeds 8 MiB limit");
        expect_uid = lst.st_uid;
        expect_gid = lst.st_gid;

        /* Never parse untrusted document bytes as UID/GID 0: if the target file
         * is owned by root, drop to nobody (65534:65534) so only world-readable
         * files can be opened and parsers always run unprivileged. */
        uid_t run_uid = lst.st_uid == 0 ? (uid_t)65534 : lst.st_uid;
        gid_t run_gid = lst.st_gid == 0 ? (gid_t)65534 : lst.st_gid;
        const struct base_child_sandbox sandbox = { .uid = run_uid, .gid = run_gid,
            .flags = BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_NNP };
        if (base_child_apply_sandbox(&sandbox, 0) < 0)
            die(EXIT_SANDBOX, "drop privileges (%u:%u): %s", (unsigned)run_uid, (unsigned)run_gid, strerror(errno));
        dropped = 1;
    } else if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        die(EXIT_SANDBOX, "PR_SET_NO_NEW_PRIVS: %s", strerror(errno));
    }

    static const struct { int res; rlim_t val; const char *name; } rlimits[] = {
        { RLIMIT_AS, (rlim_t)RLIMIT_AS_BYTES, "RLIMIT_AS" },
        { RLIMIT_CPU, (rlim_t)RLIMIT_CPU_SECS, "RLIMIT_CPU" },
    };
    for (size_t i = 0; i < sizeof rlimits / sizeof rlimits[0]; i++) {
        struct rlimit rl;
        rlim_t target = rlimits[i].val;
        if (getrlimit(rlimits[i].res, &rl) == 0 && rl.rlim_max != RLIM_INFINITY && rl.rlim_max < target)
            target = rl.rlim_max; /* Only lower or match an existing stricter hard limit. */
        rl.rlim_cur = rl.rlim_max = target;
        if (setrlimit(rlimits[i].res, &rl) != 0)
            die(EXIT_SANDBOX, "setrlimit(%s): %s", rlimits[i].name, strerror(errno));
    }
    if (base_child_prepare_fds(NULL, 0, 3) < 0) {
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
        for (int fd = 3; fd < (int)max_fd; fd++) (void)close(fd);
    }

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ELOOP) die(EXIT_NOT_REGULAR, "refusing to follow symlink");
        die(EXIT_ERR, "open: %s", strerror(errno));
    }

    struct stat st;
    if (fstat(fd, &st) != 0) die(EXIT_ERR, "fstat: %s", strerror(errno));
    if (!S_ISREG(st.st_mode)) die(EXIT_NOT_REGULAR, "not a regular file");
    if (dropped && (st.st_uid != expect_uid || st.st_gid != expect_gid))
        die(EXIT_SANDBOX, "file owner changed after privilege drop");
    if (st.st_size < 0 || (uint64_t)st.st_size > MAX_INPUT_BYTES)
        die(EXIT_TOO_LARGE, "file exceeds 8 MiB limit");

    size_t cap = MAX_INPUT_BYTES + 1u;
    unsigned char *data = malloc(cap);
    if (!data) die(EXIT_ERR, "out of memory");
    ssize_t nread = base_read_regular_fd(fd, (char *)data, cap);
    close(fd);
    if (nread < 0) {
        int err = errno;
        free(data);
        if (err == EFBIG) die(EXIT_TOO_LARGE, "file exceeds 8 MiB limit");
        if (err == EINVAL) die(EXIT_NOT_REGULAR, "not a regular file");
        die(EXIT_ERR, "read: %s", strerror(err));
    }
    size_t len = (size_t)nread;

    const char *ext = file_extension(path);
    struct outbuf out = { 0 };

    static const struct { const char *ext; enum zip_kind kind; } zip_exts[] = {
        { "docx", ZK_DOCX }, { "odt", ZK_ODT }, { "epub", ZK_EPUB },
    };
    static const char *const text_exts[] = {
        "txt", "md", "markdown", "c", "h", "cc", "cpp", "hpp",
        "py", "sh", "conf", "ini", "toml", "yaml", "yml", "json",
        "csv", "tsv", "xml", "html", "htm", "tex", "log", "rs",
        "go", "js", "ts", "java", "kt", "php", "rb", "pl", "lua",
        "sql", "rst", "org", "srt", "vtt",
        NULL
    };
    enum zip_kind zkind = 0;
    const char *zname = "";
    for (size_t i = 0; i < sizeof zip_exts / sizeof zip_exts[0]; i++) {
        if (strcasecmp(ext, zip_exts[i].ext) == 0) {
            zkind = zip_exts[i].kind;
            zname = zip_exts[i].ext;
            break;
        }
    }
    int is_text_ext = 0;
    for (size_t i = 0; *ext && text_exts[i]; i++) {
        if (strcasecmp(ext, text_exts[i]) == 0) { is_text_ext = 1; break; }
    }

    int rc = 0;
    if (strcasecmp(ext, "pdf") == 0) {
        rc = extract_pdf(data, len, &out);
    } else if (zkind) {
        if (len < 4 || data[0] != 'P' || data[1] != 'K' ||
            !((data[2] == 0x03 && data[3] == 0x04) ||
              (data[2] == 0x05 && data[3] == 0x06) ||
              (data[2] == 0x07 && data[3] == 0x08))) {
            free(data);
            die(EXIT_ERR, "not a valid %s zip archive", zname);
        }
        rc = extract_zip_doc(data, len, zkind, &out);
    } else if (is_text_ext) {
        rc = out_put_utf8_sanitized(&out, data, len, 1);
    } else if (len >= 5 && memcmp(data, "%PDF-", 5) == 0) {
        rc = extract_pdf(data, len, &out);
    } else {
        /* Sniff up to SNIFF_BYTES: no NUL bytes and predominantly valid UTF-8 / printable text. */
        int looks_text = 1;
        size_t limit = len < SNIFF_BYTES ? len : SNIFF_BYTES;
        if (limit > 0 && memchr(data, 0, limit) != NULL) {
            looks_text = 0;
        } else if (limit > 0) {
            size_t i = (limit >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) ? 3 : 0;
            size_t bad_utf8 = 0, ctrl_bytes = 0, total_units = 0;
            while (i < limit) {
                unsigned c = data[i];
                if (c < 0x80u) {
                    if ((c < 0x20u && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v' && c != 0x1Bu) ||
                        c == 0x7Fu)
                        ctrl_bytes++;
                    total_units++;
                    i++;
                } else {
                    size_t slen = utf8_valid_seq(data + i, limit - i);
                    if (slen > 0) {
                        total_units++;
                        i += slen;
                    } else if (limit < len && limit - i < 4 && utf8_valid_seq(data + i, len - i) > 0) {
                        total_units++;
                        break;
                    } else {
                        bad_utf8++;
                        total_units++;
                        i++;
                    }
                }
            }
            if (total_units > 0 && (ctrl_bytes * 20u > total_units || bad_utf8 * 20u > total_units))
                looks_text = 0;
        }
        if (looks_text) {
            rc = out_put_utf8_sanitized(&out, data, len, 1);
        } else {
            free(data);
            die(EXIT_UNSUPPORTED, "unsupported binary file");
        }
    }

    free(data);
    if (rc == 0 && !out.pipe_closed) (void)out_flush(&out);
    /* If stdout closed (SIGPIPE/EPIPE), exit quietly as required by contract. */
    return EXIT_OK;
}
