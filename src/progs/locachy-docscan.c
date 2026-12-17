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

__attribute__((format(printf, 2, 3), noreturn))
static void die(int code, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    if (vsnprintf(line, sizeof line, fmt, ap) < 0) line[0] = '\0';
    va_end(ap);
    /* Keep stderr strictly to one short line. */
    for (char *p = line; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';
    (void)dprintf(STDERR_FILENO, "locachy-docscan: %s\n", line);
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
    if (base_write_all(STDOUT_FILENO, o->buf, o->len, 0) < 0) {
        if (errno != EPIPE) die(EXIT_ERR, "write stdout: %s", strerror(errno));
        o->pipe_closed = 1;
        o->len = 0;
        return -1;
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
    size_t remaining = n;
    while (remaining) {
        size_t room = sizeof o->buf - o->len;
        size_t take = remaining < room ? remaining : room;
        memcpy(o->buf + o->len, p, take);
        p += take;
        o->len += take;
        remaining -= take;
        if (remaining && out_flush(o) < 0) return -1;
    }
    o->total += n;
    if (o->total >= MAX_OUTPUT_BYTES) o->full = 1;
    return 0;
}

/* ---- UTF-8 validation and sanitizing ---- */

static const unsigned char utf8_replacement[] = { 0xEF, 0xBF, 0xBD };

/* A literal U+FFFD takes three bytes; the strict decoder consumes only one
 * byte on error. Return zero for errors so callers can also replace NUL. */
static size_t utf8_valid_seq(const unsigned char *s, size_t n)
{
    const unsigned char *p = s;
    uint32_t cp = base_utf8_next(&p, s + n, BASE_UTF8_STRICT);
    return cp == 0xFFFDu && p - s == 1 ? 0 : (size_t)(p - s);
}

/* Emit s[0..n-1] as valid UTF-8, replacing any invalid byte or NUL with U+FFFD.
 * When strip_bom is non-zero, skip a leading UTF-8 BOM. */
static void out_put_utf8_sanitized(struct outbuf *o, const unsigned char *s, size_t n, int strip_bom)
{
    size_t start = strip_bom && n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3) ? 3 : 0;
    for (size_t i = start, end = start; i < n && !o->full; i = end) {
        size_t len = s[i] ? utf8_valid_seq(s + i, n - i) : 0;
        end = i + (len ? len : 1);
        if (len) {
            size_t room = MAX_OUTPUT_BYTES - o->total;
            while (end < n && end - i < room && s[end]) {
                size_t step = utf8_valid_seq(s + end, n - end);
                if (!step || step > room - (end - i)) break;
                end += step;
            }
            len = end - i;
        }
        if (out_put_bytes(o, len ? s + i : utf8_replacement,
                          len ? len : sizeof utf8_replacement) < 0) return;
    }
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

struct xml_stripper {
    struct outbuf *out;
    int html_mode;
    int need_space, emitted_any;
};

static int xml_emit_rune(struct xml_stripper *x, uint32_t cp)
{
    if (x->out->full || x->out->pipe_closed) return x->out->pipe_closed ? -1 : 0;
    if ((cp && cp < 0x80 && strchr(" \t\n\r\f\v", (int)cp)) || cp == 0xA0) {
        x->need_space = x->emitted_any;
        return 0;
    }
    if (x->need_space) {
        if (out_put_bytes(x->out, (const unsigned char *)" ", 1) < 0) return -1;
        x->need_space = 0;
        if (x->out->full) return 0;
    }
    char u[4];
    if (!cp || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    int n = base_utf8_encode(cp, u);
    x->emitted_any = 1;
    return out_put_bytes(x->out, (const unsigned char *)u, (size_t)n);
}

/* Scan one complete XML/XHTML member (already bounded to MAX_MEMBER_BYTES). */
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
        "line-break", "table-row", "table-cell", "list-item", NULL,
    };
    const unsigned char *p = buf, *end = buf + n;
    const char *skip_tag = NULL;
    if (n >= 3 && !memcmp(buf, "\xEF\xBB\xBF", 3)) p += 3;

    while (p < end && !x->out->full && !x->out->pipe_closed) {
        if (*p == '&') {
            const unsigned char *start = p++, *entity = p;
            while (p < end && p - entity < 31 && *p != ';' && *p != '<' && *p != '&' && !isspace(*p)) p++;
            int closed = p < end && *p == ';';
            if (skip_tag) { p += closed; continue; }
            uint32_t cp = UINT32_MAX;
            if (closed) {
                size_t len = (size_t)(p - entity);
                if (len && *entity == '#') {
                    const unsigned char *d = entity + 1;
                    unsigned base = 10;
                    if (d < p && (*d == 'x' || *d == 'X')) { base = 16; d++; }
                    uint32_t v = 0;
                    for (const unsigned char *digit = d; digit < p; digit++) {
                        unsigned char c = *digit;
                        unsigned val = c >= '0' && c <= '9' ? c - '0' :
                                       base == 16 && c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                                       base == 16 && c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
                        if (val >= base || (v = v * base + val) > 0x10FFFF) break;
                        if (digit + 1 == p) cp = v;
                    }
                } else {
                    for (size_t i = 0; i < sizeof named_ents / sizeof named_ents[0]; i++)
                        if (len == named_ents[i].len && !memcmp(entity, named_ents[i].name, len)) {
                            cp = named_ents[i].cp;
                            break;
                        }
                }
                p++;
            }
            if (cp != UINT32_MAX) {
                if (xml_emit_rune(x, cp) < 0) return -1;
            } else {
                /* Replay malformed entities byte for byte, including the delimiters. */
                while (start < p) if (xml_emit_rune(x, *start++) < 0) return -1;
            }
        } else if (*p != '<') {
            uint32_t cp = base_utf8_next(&p, end, BASE_UTF8_STRICT);
            if (!skip_tag && xml_emit_rune(x, cp) < 0) return -1;
        } else {
            if (++p == end) break;
            const char *terminator = NULL;
            int cdata = 0, name_done = 0, closing = 0, self_closing = 0;
            char name[32];
            size_t len = 0;
            if (*p == '?') { p++; terminator = "?>"; }
            else if (*p == '!') {
                if (end - p >= 3 && !memcmp(p, "!--", 3)) { p += 3; terminator = "-->"; }
                else if (end - p >= 8 && !memcmp(p, "![CDATA[", 8)) { p += 8; terminator = "]]>"; cdata = 1; }
                else {
                    name_done = 1;
                    p++;
                    if (p < end && *p == '-') p++;
                    else if (p < end && *p == '[')
                        for (const char *q = "[CDATA["; *q && p < end && *p == *q; q++) p++;
                }
            } else if (*p == '/') { closing = 1; p++; }
            else if (isalpha(*p) || *p == '_' || *p == ':') name[len++] = (char)*p++;
            else {
                if (*p == '>') p++;
                else if (!skip_tag && xml_emit_rune(x, '<') < 0) return -1;
                continue;
            }
            if (terminator) {
                size_t width = strlen(terminator);
                const unsigned char *stop = memmem(p, (size_t)(end - p), terminator, width);
                const unsigned char *after = stop ? stop + width : end;
                if (cdata && !skip_tag) {
                    if (!stop) {
                        stop = end;
                        /* A partial CDATA terminator is not text. */
                        for (int j = 0; j < 2 && stop > p && stop[-1] == ']'; j++) stop--;
                    }
                    while (p < stop && !x->out->full && !x->out->pipe_closed)
                        if (xml_emit_rune(x, base_utf8_next(&p, stop, BASE_UTF8_STRICT)) < 0) return -1;
                }
                p = after;
                continue;
            }

            while (p < end && *p != '>') {
                unsigned char c = *p++;
                if (c == '\'' || c == '"') {
                    name_done = 1;
                    self_closing = 0;
                    const unsigned char *quote = memchr(p, c, (size_t)(end - p));
                    p = quote ? quote + 1 : end;
                } else if (c == '/' || isspace(c)) {
                    if (len) name_done = 1;
                    if (c == '/') self_closing = 1;
                } else {
                    self_closing = 0;
                    if (!name_done && len < sizeof name - 1) name[len++] = (char)c;
                }
            }
            if (p == end) break;
            p++;
            name[len] = '\0';
            const char *colon = strchr(name, ':'), *local = colon ? colon + 1 : name;
            if (x->html_mode && !closing && !self_closing && !skip_tag) {
                if (!strcasecmp(local, "script")) skip_tag = "script";
                else if (!strcasecmp(local, "style")) skip_tag = "style";
            } else if (closing && skip_tag && !strcasecmp(local, skip_tag)) skip_tag = NULL;
            if (!skip_tag && x->emitted_any) {
                if (!strcasecmp(name, "text:s")) x->need_space = 1;
                for (size_t i = 0; !x->need_space && sep_tags[i]; i++)
                    if (!strcasecmp(local, sep_tags[i])) x->need_space = 1;
            }
        }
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

static void extract_zip_doc(const unsigned char *data, size_t size, enum zip_kind kind, struct outbuf *o)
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

    struct archive_entry *e = NULL;
    size_t entries = 0, total_unpacked = 0;
    int matched = 0, emitted = 0;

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
        if (kind == ZK_EPUB) {
            const char *ext = file_extension(name);
            if (strcasecmp(ext, "xhtml") && strcasecmp(ext, "html") && strcasecmp(ext, "htm")) continue;
        } else if (strcasecmp(name, kind == ZK_DOCX ? "word/document.xml" : "content.xml")) continue;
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
        matched = 1;
        struct xml_stripper xs = { .out = o, .html_mode = kind == ZK_EPUB,
                                   .emitted_any = emitted, .need_space = emitted };
        int sr = xml_strip_buffer(&xs, member_buf, member_len);
        free(member_buf);
        if (sr < 0 || kind != ZK_EPUB) break;
        emitted = xs.emitted_any;
    }

    archive_read_free(a);
    if (!matched) die(EXIT_UNSUPPORTED, "no extractable document content in archive");
}

/* ---- PDF extraction via libmupdf ---- */

#if HAVE_MUPDF
static void mupdf_silent_callback(void *user, const char *message)
{
    (void)user;
    (void)message;
}

static void extract_pdf(const unsigned char *data, size_t size, struct outbuf *o)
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
            if (tlen > 0) out_put_utf8_sanitized(o, txt, tlen, 0);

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
}
#endif

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    if (argc != 2 || !argv[1][0] || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        fputs("usage: locachy-docscan FILE\n", stderr);
        return EXIT_USAGE;
    }

    const char *path = argv[1];
    struct stat before = { 0 };
    struct base_child_sandbox sandbox = { .flags = BASE_SANDBOX_NNP };
    int dropped = getuid() == 0 || geteuid() == 0;
    /* Never read document bytes as root, including root-owned documents. */
    if (dropped) {
        if (lstat(path, &before) != 0) die(EXIT_ERR, "lstat: %s", strerror(errno));
        if (!S_ISREG(before.st_mode)) die(EXIT_NOT_REGULAR, "not a regular file");
        if (before.st_size < 0 || (uint64_t)before.st_size > MAX_INPUT_BYTES)
            die(EXIT_TOO_LARGE, "file exceeds 8 MiB limit");
        sandbox.uid = before.st_uid ? before.st_uid : (uid_t)65534;
        sandbox.gid = before.st_gid ? before.st_gid : (gid_t)65534;
        sandbox.flags |= BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS;
    }
    if (base_child_apply_sandbox(&sandbox, 0) < 0)
        die(EXIT_SANDBOX, "drop privileges (%u:%u): %s", (unsigned)sandbox.uid, (unsigned)sandbox.gid, strerror(errno));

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
    if (dropped && (st.st_uid != before.st_uid || st.st_gid != before.st_gid))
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

    static const struct zip_format { const char *ext; enum zip_kind kind; } zip_exts[] = {
        { "docx", ZK_DOCX }, { "odt", ZK_ODT }, { "epub", ZK_EPUB }, { NULL, 0 },
    };
    static const char *const text_exts[] = {
        "txt", "md", "markdown", "c", "h", "cc", "cpp", "hpp",
        "py", "sh", "conf", "ini", "toml", "yaml", "yml", "json",
        "csv", "tsv", "xml", "html", "htm", "tex", "log", "rs",
        "go", "js", "ts", "java", "kt", "php", "rb", "pl", "lua",
        "sql", "rst", "org", "srt", "vtt",
        NULL
    };
    const struct zip_format *zip = zip_exts;
    while (zip->ext && strcasecmp(ext, zip->ext)) zip++;
    const char *const *text = text_exts;
    while (*text && strcasecmp(ext, *text)) text++;

    if (zip->ext) {
        if (len < 4 || data[0] != 'P' || data[1] != 'K' ||
            !((data[2] == 0x03 && data[3] == 0x04) ||
              (data[2] == 0x05 && data[3] == 0x06) ||
              (data[2] == 0x07 && data[3] == 0x08))) {
            free(data);
            die(EXIT_ERR, "not a valid %s zip archive", zip->ext);
        }
        extract_zip_doc(data, len, zip->kind, &out);
    } else if (!strcasecmp(ext, "pdf") || (!*text && len >= 5 && !memcmp(data, "%PDF-", 5))) {
#if HAVE_MUPDF
        extract_pdf(data, len, &out);
#else
        die(EXIT_UNSUPPORTED, "PDF support not built in (libmupdf unavailable)");
#endif
    } else {
        if (!*text) {
            /* Sniff unknown types: no NUL and predominantly printable UTF-8. */
            size_t limit = len < SNIFF_BYTES ? len : SNIFF_BYTES;
            if (memchr(data, 0, limit)) die(EXIT_UNSUPPORTED, "unsupported binary file");
            size_t i = limit >= 3 && !memcmp(data, "\xEF\xBB\xBF", 3) ? 3 : 0;
            size_t bad = 0, controls = 0, units = 0;
            for (size_t step; i < limit; i += step, units++) {
                unsigned char c = data[i];
                step = c < 0x80 ? 1 : utf8_valid_seq(data + i, len - i);
                if (step == 0) { step = 1; bad++; }
                if ((c < 0x20 && c != 0x1B && !strchr("\t\n\r\f\v", c)) || c == 0x7F) controls++;
            }
            if (controls * 20u > units || bad * 20u > units) die(EXIT_UNSUPPORTED, "unsupported binary file");
        }
        out_put_utf8_sanitized(&out, data, len, 1);
    }

    free(data);
    if (!out.pipe_closed) (void)out_flush(&out);
    /* If stdout closed (SIGPIPE/EPIPE), exit quietly as required by contract. */
    return EXIT_OK;
}
