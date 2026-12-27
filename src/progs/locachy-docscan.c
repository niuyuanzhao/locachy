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
#include <linux/openat2.h>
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
#include "search-index.h"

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
    size_t total;
    int full;
    int pipe_closed;
};

/* Write whole UTF-8 characters without exceeding the 1 MiB output cap or
 * splitting one across it. 0, or -1 once the reader has closed stdout. */
static int out_put_bytes(struct outbuf *o, const unsigned char *p, size_t n)
{
    if (o->full || o->pipe_closed || n == 0) return o->pipe_closed ? -1 : 0;
    if (n > MAX_OUTPUT_BYTES - o->total) {
        o->full = 1;
        return 0;
    }
    /* ferror too: fwrite reports bytes it kept when only its flush failed. */
    if (fwrite(p, 1, n, stdout) != n || ferror(stdout)) {
        if (errno != EPIPE) die(EXIT_ERR, "write stdout: %s", strerror(errno));
        o->pipe_closed = 1;
        return -1;
    }
    o->total += n;
    if (o->total >= MAX_OUTPUT_BYTES) o->full = 1;
    return 0;
}

/* ---- UTF-8 validation and sanitizing ---- */

static const unsigned char utf8_replacement[] = { 0xEF, 0xBF, 0xBD };

/* Emit valid UTF-8, replacing invalid bytes and NUL. An error consumes one
 * byte in the strict decoder; a literal U+FFFD consumes three. */
static void out_put_utf8_sanitized(struct outbuf *o, const unsigned char *s, size_t n, int strip_bom)
{
    const unsigned char *end = s + n;
    if (strip_bom && n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) s += 3;
    while (s < end && !o->full) {
        const unsigned char *p = s, *next = s;
        size_t room = MAX_OUTPUT_BYTES - o->total;
        int replace = 0;
        while (p < end && (size_t)(p - s) < room) {
            next = p;
            uint32_t cp = base_utf8_next(&next, end, BASE_UTF8_STRICT);
            replace = !cp || (cp == 0xFFFDu && next - p == 1);
            if (replace || (size_t)(next - s) > room) break;
            p = next;
        }
        if (out_put_bytes(o, s, (size_t)(p - s)) < 0) return;
        if (replace) {
            if (out_put_bytes(o, utf8_replacement, sizeof utf8_replacement) < 0) return;
            p = next;
        } else if (next != p) {
            o->full = 1; /* The next complete character would exceed the cap. */
        }
        s = p;
    }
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
                if (*entity == '#') {
                    int hex = entity[1] == 'x' || entity[1] == 'X';
                    const char *digits = (const char *)entity + 1 + hex;
                    /* Digits up to the ';' only: strtoul alone would take a blank, a sign or "0x". */
                    size_t count = strspn(digits, hex ? "0123456789abcdefABCDEF" : "0123456789");
                    int valid = count && digits + count == (const char *)p;
                    unsigned long v = valid ? strtoul(digits, NULL, hex ? 16 : 10) : UINT32_MAX;
                    if (v <= 0x10FFFF) cp = (uint32_t)v;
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

/* The text of its one member named member, or (NULL: an EPUB) of every XHTML and HTML file in it. */
static void extract_zip_doc(const unsigned char *data, size_t size, const char *member, struct outbuf *o)
{
    struct archive *a = archive_read_new();
    if (!a) die(EXIT_ERR, "out of memory");

    /* Only enable ZIP format (no external filters or unexpected formats). */
    if (archive_read_support_format_zip(a) != ARCHIVE_OK)
        die(EXIT_ERR, "libarchive zip support unavailable");
    const char *prefix = "zip open failed", *fallback = "invalid archive";
    if (archive_read_open_memory(a, data, size) != ARCHIVE_OK) goto fail;

    struct archive_entry *e = NULL;
    size_t entries = 0, total_unpacked = 0;
    int matched = 0, emitted = 0;

    while (!o->full && !o->pipe_closed && entries < MAX_ZIP_ENTRIES) {
        int r = archive_read_next_header(a, &e);
        if (r == ARCHIVE_RETRY) continue;
        if (r == ARCHIVE_EOF) break;
        if (r < ARCHIVE_WARN) { prefix = "zip read failed"; fallback = "corrupt archive"; goto fail; }
        entries++;

        if (archive_entry_filetype_is_set(e) && archive_entry_filetype(e) != AE_IFREG) continue;
        const char *name = archive_entry_pathname_utf8(e);
        if (!name) name = archive_entry_pathname(e);
        if (!name) continue;
        while (name[0] == '.' && name[1] == '/') name += 2;
        while (name[0] == '/') name++;
        if (!*name) continue;
        if (!member) {
            const char *ext;
            (void)search_file_kind(name, &ext);
            if (strcasecmp(ext, "xhtml") && strcasecmp(ext, "html") && strcasecmp(ext, "htm")) continue;
        } else if (strcasecmp(name, member)) continue;
        if (archive_entry_is_encrypted(e)) die(EXIT_ERR, "archive member is encrypted");
        /* Reject obvious zip bombs before decompressing when header declares a huge size. */
        if (archive_entry_size_is_set(e) && archive_entry_size(e) > (la_int64_t)MAX_MEMBER_BYTES)
            die(EXIT_TOO_LARGE, "archive member exceeds size limit");
        if (total_unpacked >= MAX_UNPACKED_TOTAL) break;

        /* Room for the most it may have; only the pages written are used. */
        size_t cap = MAX_UNPACKED_TOTAL - total_unpacked, member_len = 0;
        if (cap > MAX_MEMBER_BYTES) cap = MAX_MEMBER_BYTES;
        unsigned char *member_buf = malloc(cap);
        if (!member_buf) die(EXIT_ERR, "out of memory");
        while (member_len < cap) {
            la_ssize_t nr = archive_read_data(a, member_buf + member_len, cap - member_len);
            if (nr < 0) { prefix = "zip member read failed"; fallback = "corrupt member"; goto fail; }
            if (nr == 0) break;
            member_len += (size_t)nr;
        }
        total_unpacked += member_len;
        matched = 1;
        struct xml_stripper xs = { .out = o, .html_mode = !member,
                                   .emitted_any = emitted, .need_space = emitted };
        int sr = xml_strip_buffer(&xs, member_buf, member_len);
        free(member_buf);
        if (sr < 0 || member) break;
        emitted = xs.emitted_any;
    }

    archive_read_free(a);
    if (!matched) die(EXIT_UNSUPPORTED, "no extractable document content in archive");
    return;
fail: {
    const char *err = archive_error_string(a);
    die(EXIT_ERR, "%s: %s", prefix, err ? err : fallback);
}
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

    fz_var(stm);
    fz_var(doc);
    fz_var(page);
    fz_var(stext);
    fz_var(dev);
    fz_var(buf);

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
        const char *m = fz_caught_message(ctx);
        die(EXIT_ERR, "pdf: %s", m && *m ? m : "extraction failed");
    }

    fz_drop_context(ctx);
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
    /* searchd can pass a metadata-only probe on stdin. Standalone scans
     * resolve their own probe, refusing symlinks in every path component. */
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    int probe = flags >= 0 && (flags & O_PATH) ? STDIN_FILENO : base_openat2(AT_FDCWD, path, O_PATH, RESOLVE_NO_SYMLINKS);
    /* Close inherited fds before doing any parsing, but pin the checked inode
     * across the privilege drop and the second path lookup. */
    struct base_fd_map keep_probe = { .src = probe, .dst = probe };
    if (probe >= 0 && base_child_prepare_fds(&keep_probe, 1, 3) < 0)
        die(EXIT_SANDBOX, "close inherited file descriptors: %s", strerror(errno));
    if (probe < 0) {
        if (errno == ELOOP || errno == ENOTDIR || errno == EISDIR)
            die(EXIT_NOT_REGULAR, "refusing to follow symlink or non-regular path");
        die(EXIT_ERR, "open: %s", strerror(errno));
    }
    struct stat before;
    if (fstat(probe, &before) < 0) die(EXIT_ERR, "fstat: %s", strerror(errno));
    if (!S_ISREG(before.st_mode)) die(EXIT_NOT_REGULAR, "not a regular file");
    if (before.st_size < 0 || (uint64_t)before.st_size > MAX_INPUT_BYTES)
        die(EXIT_TOO_LARGE, "file exceeds 8 MiB limit");

    int dropped = getuid() == 0 || geteuid() == 0;
    struct base_child_sandbox sandbox = { .flags = BASE_SANDBOX_NNP | BASE_SANDBOX_NONDUMPABLE };
    /* The O_PATH probe above already verifies type and size. Only the
     * primary user or nobody may open a root-probed document for reading. */
    if (dropped) {
        struct base_user primary;
        int have_primary = base_user(1000, &primary) == 0;
        uid_t puid = have_primary ? primary.uid : (uid_t)1000;
        gid_t pgid = have_primary ? primary.gid : (gid_t)1000;
        if (before.st_uid == puid) {
            sandbox.uid = puid;
            sandbox.gid = pgid;
        } else if (before.st_uid == 0 || (before.st_mode & S_IROTH)) {
            sandbox.uid = (uid_t)65534;
            sandbox.gid = (gid_t)65534;
        } else {
            die(EXIT_SANDBOX, "refusing file owned by system uid %u", (unsigned)before.st_uid);
        }
        sandbox.flags |= BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS |
                         BASE_SANDBOX_CLEAR_CAPS | BASE_SANDBOX_NEWNET;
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
    /* Inherited descriptor closure above leaves only the metadata probe. Use
     * the caller's path and current credentials for the data open. */
    int fd = base_open_regular_nofollow(path);
    if (fd < 0) {
        if (errno == ELOOP || errno == ENOTDIR || errno == EISDIR)
            die(EXIT_NOT_REGULAR, "refusing to follow symlink");
        die(EXIT_ERR, "open: %s", strerror(errno));
    }

    struct stat st;
    if (fstat(fd, &st) != 0) die(EXIT_ERR, "fstat: %s", strerror(errno));
    if (!S_ISREG(st.st_mode)) die(EXIT_NOT_REGULAR, "not a regular file");
    if (st.st_dev != before.st_dev || st.st_ino != before.st_ino ||
        (dropped && (st.st_uid != before.st_uid || st.st_gid != before.st_gid)))
        die(EXIT_SANDBOX, "file changed after privilege drop");
    base_close(probe);
    if (st.st_size < 0 || (uint64_t)st.st_size > MAX_INPUT_BYTES)
        die(EXIT_TOO_LARGE, "file exceeds 8 MiB limit");

    size_t cap = MAX_INPUT_BYTES + 1u;
    unsigned char *data = malloc(cap);
    if (!data) die(EXIT_ERR, "out of memory");
    ssize_t nread = base_read_regular_fd(fd, (char *)data, cap);
    base_close(fd);
    if (nread < 0) {
        if (errno == EFBIG) die(EXIT_TOO_LARGE, "file exceeds 8 MiB limit");
        if (errno == EINVAL) die(EXIT_NOT_REGULAR, "not a regular file");
        die(EXIT_ERR, "read: %s", strerror(errno));
    }
    size_t len = (size_t)nread;

    const char *ext;
    int is_text = search_file_kind(path, &ext) == SEARCH_KIND_TEXT;
    struct outbuf out = { 0 };

    static const struct zip_format { const char *ext, *member; } zip_exts[] = {
        { "docx", "word/document.xml" }, { "odt", "content.xml" }, { "epub", NULL }, { NULL, NULL },
    };
    const struct zip_format *zip = zip_exts;
    while (zip->ext && strcasecmp(ext, zip->ext)) zip++;

    if (zip->ext) {
        if (len < 4 || data[0] != 'P' || data[1] != 'K' ||
            !((data[2] == 0x03 && data[3] == 0x04) ||
              (data[2] == 0x05 && data[3] == 0x06) ||
              (data[2] == 0x07 && data[3] == 0x08)))
            die(EXIT_ERR, "not a valid %s zip archive", zip->ext);
        extract_zip_doc(data, len, zip->member, &out);
    } else if (!strcasecmp(ext, "pdf") || (!is_text && len >= 5 && !memcmp(data, "%PDF-", 5))) {
#if HAVE_MUPDF
        extract_pdf(data, len, &out);
#else
        die(EXIT_UNSUPPORTED, "PDF support not built in (libmupdf unavailable)");
#endif
    } else {
        if (!is_text) {
            /* Sniff unknown types: no NUL and predominantly printable UTF-8. */
            size_t limit = len < SNIFF_BYTES ? len : SNIFF_BYTES;
            if (memchr(data, 0, limit)) die(EXIT_UNSUPPORTED, "unsupported binary file");
            const unsigned char *p = data + (limit >= 3 && !memcmp(data, "\xEF\xBB\xBF", 3) ? 3 : 0);
            size_t bad = 0, controls = 0, units = 0;
            while (p < data + limit) {
                const unsigned char *start = p;
                uint32_t cp = base_utf8_next(&p, data + len, BASE_UTF8_STRICT);
                bad += cp == 0xFFFDu && p - start == 1;
                controls += (cp < 0x20 && cp != 0x1B && !strchr("\t\n\r\f\v", (int)cp)) || cp == 0x7F;
                units++;
            }
            if (controls * 20u > units || bad * 20u > units) die(EXIT_UNSUPPORTED, "unsupported binary file");
        }
        out_put_utf8_sanitized(&out, data, len, 1);
    }

    free(data);
    /* If stdout closed (SIGPIPE/EPIPE), exit quietly as required by contract. */
    if (!out.pipe_closed && fflush(stdout) != 0 && errno != EPIPE)
        die(EXIT_ERR, "write stdout: %s", strerror(errno));
    return EXIT_OK;
}
