/*
 * edit's files (edit-file.h). A privileged editor does path I/O under the
 * primary user's filesystem credentials. An unprivileged editor uses its
 * own credentials.
 *
 * The encoding is found in KTextEditor's order as far as it applies here
 * (TextBuffer::load, katetextbuffer.cpp): the default encoding, UTF-8, when
 * all of the file is valid UTF-8 (a leading byte order mark taken off and
 * remembered); else a byte order mark (UTF-16LE/BE), as its detection step
 * finds it; else the fallback encoding, which LOCachy's plan makes GB18030
 * (Kate's is ISO-8859-1; its encoding prober is not here). Bytes that
 * neither reads stay as they are and the document is read-only, as Kate does
 * with a broken encoding (the decoder's error, TextLoader::readLine); NUL
 * bytes are no error there, and nothing special here. The line ends are KTextEditor's loader's choice: \r\n
 * if there is one, else \n if there is one, else \r; all become "\n" here.
 * Lines longer than the limit are wrapped as its Line Length Limit wraps them:
 * after a space or punctuation in the limit's last tenth, else at the limit.
 *
 * KTextEditor writes into the file in place (TextBuffer::save). LOCachy's
 * plan wants Qt's QSaveFile instead, which is also what KTextEditor's root
 * helper does: a symbolic link is followed to its target, a temporary file
 * is written beside it, synced, given the old file's mode (and
 * its owner and group where the user may), and renamed over it. As writing
 * in place would, it refuses a file that the user may not write.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "edit-file.h"
#include "file-io.h"
#include "save.h"

int file_as_user(int on) { return geteuid() == 0 ? base_as_user(on) : 0; }

/* The file's digest (git blob SHA-1) from memory or from an open path. */
static int blob_digest(const void *data, size_t len, const char *path, uint8_t out[DIGEST_SIZE])
{
    int fd = -1, err = 0;
    struct stat st;
    if (path) {
        fd = base_user_open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK, 0);
        if (fd < 0 || fstat(fd, &st) < 0) err = errno;
        else if (!S_ISREG(st.st_mode)) err = EINVAL;
        else if (st.st_size < 0 || (uintmax_t)st.st_size > SIZE_MAX) err = EFBIG;
        else len = (size_t)st.st_size;
    }
    GChecksum *c = err ? NULL : g_checksum_new(G_CHECKSUM_SHA1);
    if (!err && !c) err = ENOMEM;
    if (!err) {
        char header[40];
        int n = snprintf(header, sizeof header, "blob %zu", len);
        g_checksum_update(c, (const guchar *)header, (gssize)n + 1);
        if (path) {
            char buf[65536];
            size_t total = 0;
            while (!err) {
                ssize_t got = base_read_bytes_fd(fd, buf, sizeof buf);
                if (got < 0) err = errno;
                else if (got == 0) break;
                else { g_checksum_update(c, (const guchar *)buf, (gssize)got); total += (size_t)got; }
            }
            if (!err && total != len) err = EAGAIN; /* changed while read */
        } else {
            for (const unsigned char *p = data; len > 0;) {
                size_t chunk = len > (size_t)G_MAXSSIZE ? (size_t)G_MAXSSIZE : len;
                g_checksum_update(c, p, (gssize)chunk);
                p += chunk; len -= chunk;
            }
        }
    }
    base_close(fd);
    if (!err) { gsize size = DIGEST_SIZE; g_checksum_get_digest(c, out, &size); }
    else if (!path) memset(out, 0, DIGEST_SIZE);
    if (c) g_checksum_free(c);
    return err;
}

void file_blob_digest(const void *data, size_t len, uint8_t out[DIGEST_SIZE]) { blob_digest(data, len, NULL, out); }
int file_digest(const char *path, uint8_t digest[DIGEST_SIZE]) { return blob_digest(NULL, 0, path, digest); }

size_t file_normalize_lf(char *text, size_t n, int unicode_seps, int *eol_out)
{
    size_t o = 0;
    int dos = 0, lf = 0, mac = 0;
    for (size_t i = 0; i < n; i++) {
        if (text[i] == '\r') {
            if (i + 1 < n && text[i + 1] == '\n') { dos = 1; i++; }
            else mac = 1;
            text[o++] = '\n';
        } else if (unicode_seps && (unsigned char)text[i] == 0xE2 && i + 2 < n &&
                   (unsigned char)text[i + 1] == 0x80 &&
                   ((unsigned char)text[i + 2] == 0xA8 || (unsigned char)text[i + 2] == 0xA9)) {
            text[o++] = '\n';
            i += 2; /* U+2028, U+2029 */
        } else {
            lf |= text[i] == '\n';
            text[o++] = text[i];
        }
    }
    text[o] = '\0';
    if (eol_out) *eol_out = dos ? EOL_CRLF : lf ? EOL_LF : mac ? EOL_CR : EOL_LF;
    return o;
}

/* The BOM belongs to the caller. Do not accept partial conversions, which
 * g_convert can return with a short bytes_read for an incomplete sequence. */
static int convert(const char *to, const char *from, const char *s, size_t len, char **out, size_t *out_len)
{
    if (len > G_MAXSSIZE) return EFBIG;
    GError *error = NULL;
    gsize read, written;
    char *text = g_convert(s, (gssize)len, to, from, &read, &written, &error);
    if (!text || read != len) {
        int e = g_error_matches(error, G_CONVERT_ERROR, G_CONVERT_ERROR_NO_CONVERSION) ? EINVAL :
                g_error_matches(error, G_CONVERT_ERROR, G_CONVERT_ERROR_NO_MEMORY) ? ENOMEM : EILSEQ;
        g_clear_error(&error);
        g_free(text);
        return e;
    }
    *out = text;
    *out_len = written;
    return 0;
}

/* Use the same byte ranges for measuring and copying. The first pass also
 * measures the original line lengths for the read-only warning. */
static size_t wrap_lines(const char *text, size_t len, size_t limit, char *out, size_t *longest)
{
    size_t written = 0;
    for (size_t start = 0; start < len;) {
        const char *nl = memchr(text + start, '\n', len - start);
        size_t end = nl ? (size_t)(nl - text) : len, at = start, chars = 0;
        while (at < end) {
            size_t k = at, count = 0, last_good = 0, split_chars = 0;
            while (k < end && count < limit) {
                unsigned char c = (unsigned char)text[k++];
                while (k < end && ((unsigned char)text[k] & 0xC0) == 0x80) k++;
                if (count >= limit - limit / 10 && c < 0x80 && (isspace(c) || ispunct(c))) {
                    last_good = k; split_chars = count + 1;
                }
                count++;
            }
            if (k < end && last_good) { k = last_good; count = split_chars; }
            chars += count;
            if (out) memcpy(out + written, text + at, k - at);
            written += k - at;
            if (k < end) { if (out) out[written] = '\n'; written++; }
            at = k;
        }
        if (chars > limit && longest && chars > *longest) *longest = chars;
        if (nl) { if (out) out[written] = '\n'; written++; }
        start = end + (nl != NULL);
    }
    return written;
}

int file_load_fd(int fd, size_t max_bytes, int encoding, size_t line_limit, struct edit_file_image *out)
{
    *out = (struct edit_file_image){0};
    file_blob_digest("", 0, out->digest);
    if (fstat(fd, &out->st) < 0) return errno;
    if (S_ISDIR(out->st.st_mode)) return EISDIR;
    size_t bound = max_bytes < SSIZE_MAX ? max_bytes : (size_t)SSIZE_MAX - 1, n = 0;
    unsigned char *raw = (unsigned char *)base_read_regular_alloc(fd, &out->st, bound, &n);
    if (!raw) return errno;
    file_blob_digest(raw, n, out->digest);
    struct file_format *format = &out->format;
    if (encoding >= ENC_COUNT) { free(raw); return EINVAL; }
    /* skip: the bytes of a byte order mark that are not the text as it is
     * (UTF-8's, or that of the UTF-16 asked for); mark: those the converter
     * is not given (that of a UTF-16 found, too). */
    char *t = NULL;
    size_t tl = 0, skip = n >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF ? 3 : 0, mark = skip;
    int utf16 = n >= 2 && raw[0] == 0xFF && raw[1] == 0xFE ? ENC_UTF16LE :
                n >= 2 && raw[0] == 0xFE && raw[1] == 0xFF ? ENC_UTF16BE : -1;
    int enc = encoding, as_is = 0;
    if (encoding > ENC_UTF8) {
        skip = mark = encoding == utf16 ? 2 : 0;
    } else {
        if (base_utf8_valid(raw + skip, n - skip)) {
            format->bom = skip != 0; /* UTF-8, asked for or found */
            as_is = 1;
        } else if (encoding < 0 && (utf16 >= 0 || !skip)) {
            enc = utf16 >= 0 ? utf16 : ENC_GB18030; /* a UTF-16 mark, else the fallback */
            mark = utf16 >= 0 ? 2 : 0;
        }
    }
    if (enc > ENC_UTF8) {
        *format = (struct file_format){ enc, mark != 0, EOL_LF };
        convert("UTF-8", file_encoding_name(format), (const char *)raw + mark, n - mark, &t, &tl);
    }
    if (!t && !as_is) {
        /* Nothing reads it: its bytes as they are, as UTF-8. */
        out->flags |= FILE_BROKEN;
        *format = (struct file_format){ encoding >= 0 ? encoding : ENC_UTF8, skip != 0, EOL_LF };
    }
    if (!t) {
        /* The bytes after the mark are the text. */
        t = (char *)raw;
        tl = n - skip;
        memmove(t, t + skip, tl + 1);
        raw = NULL;
    }
    free(raw);
    /* Every \r\n and \r as \n, in place: \r\n wins over \n, which wins over \r. */
    tl = file_normalize_lf(t, tl, 0, &format->eol);
    if (tl > max_bytes) { free(t); return EFBIG; }
    if (line_limit > 0) {
        /* Each inserted newline follows at least one source byte. */
        if (tl > (SIZE_MAX - 1) / 2) { free(t); return EFBIG; }
        size_t wl = wrap_lines(t, tl, line_limit, NULL, &out->longest);
        if (wl != tl) {
            char *w = malloc(wl + 1);
            if (!w) { free(t); return ENOMEM; }
            wrap_lines(t, tl, line_limit, w, NULL);
            w[wl] = '\0';
            free(t); t = w; tl = wl; out->flags |= FILE_WRAPPED;
        }
    }
    out->text = t;
    out->length = tl;
    return 0;
}

int file_load(const char *path, int encoding, size_t line_limit, struct edit_file_image *out)
{
    *out = (struct edit_file_image){0};
    int fd = base_user_open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK, 0);
    int err = fd < 0 ? errno : file_load_fd(fd, SIZE_MAX, encoding, line_limit, out);
    base_close(fd);
    if (fd < 0) file_blob_digest("", 0, out->digest);
    if (err == ENOENT) {
        out->text = calloc(1, 1);
        err = out->text ? 0 : ENOMEM;
    }
    return err;
}

int file_resolve(const char *path, char *out, size_t size)
{
    char cur[PATH_MAX], target[PATH_MAX];
    if (strlen(path) >= sizeof cur) { errno = ENAMETOOLONG; return -1; }
    base_copy_z(cur, sizeof cur, path);
    for (int depth = 0; depth < 128; depth++) {
        struct stat st;
        ssize_t n;
        int exists = lstat(cur, &st) == 0;
        if (!exists && errno != ENOENT) return -1;
        if (!exists || !S_ISLNK(st.st_mode)) {
            if (strlen(cur) >= size) { errno = ENAMETOOLONG; return -1; }
            base_copy_z(out, size, cur);
            return 0;
        }
        n = readlink(cur, target, sizeof target);
        if (n < 0) return -1;
        if ((size_t)n == sizeof target) { errno = ENAMETOOLONG; return -1; }
        target[n] = '\0';
        const char *slash = target[0] == '/' ? NULL : strrchr(cur, '/');
        size_t prefix = slash ? (size_t)(slash - cur) + 1 : 0;
        if ((size_t)n >= sizeof cur - prefix) { errno = ENAMETOOLONG; return -1; }
        memcpy(cur + prefix, target, (size_t)n + 1);
    }
    errno = ELOOP;
    return -1;
}

int file_save(const char *path, const char *text, size_t len, const struct file_format *format, int must_be_new,
              struct stat *st, char *final, size_t final_size, uint8_t digest[DIGEST_SIZE])
{
    /* Encode line ends, optional BOM (UTF-8 / UTF-16), and target encoding. */
    size_t lines = 0;
    if (format->eol == EOL_CRLF) {
        for (const char *q = text; (q = memchr(q, '\n', len - (size_t)(q - text))) != NULL; q++) lines++;
    }
    if (len > SIZE_MAX - 4 || lines > SIZE_MAX - 4 - len) return EFBIG;
    char *s = malloc(len + lines + 4), *p = s;
    if (!s) return ENOMEM;
    if (format->bom && format->encoding <= ENC_UTF16BE) { memcpy(p, "\xEF\xBB\xBF", 3); p += 3; }
    for (size_t i = 0; i < len; i++) {
        if (text[i] != '\n') *p++ = text[i];
        else if (format->eol == EOL_CRLF) { *p++ = '\r'; *p++ = '\n'; }
        else *p++ = format->eol == EOL_CR ? '\r' : '\n';
    }
    size_t n = (size_t)(p - s);
    char *bytes = s;
    int err = 0;
    if (format->encoding != ENC_UTF8) {
        bytes = NULL;
        err = convert(file_encoding_name(format), "UTF-8", s, n, &bytes, &n);
        free(s);
        if (!bytes) return err;
    }
    file_blob_digest(bytes, n, digest);
    if (must_be_new) {
        if (strlen(path) >= final_size) err = ENAMETOOLONG;
        else base_copy_z(final, final_size, path);
    } else if (file_as_user(1) < 0) err = errno;
    else {
        if (file_resolve(path, final, final_size) < 0) err = errno;
        if (file_as_user(0) < 0) err = errno;
    }
    struct base_save save;
    if (!err && base_save_pin(&save, final) < 0) err = must_be_new && errno == ELOOP ? EEXIST : errno;
    else if (!err) {
        if (must_be_new && save.exists) err = EEXIST;
        else if (base_save_open(&save, 0666) < 0 || base_write_all(save.fd, bytes, n, 0) < 0 ||
                 base_save_commit(&save) < 0) err = errno;
        else *st = save.old;
        base_save_close(&save);
    }
    free(bytes);
    return err;
}

/* As KTextEditor names them (QStringConverter's names). */
const char *file_encoding_name(const struct file_format *f)
{
    static const char *const names[ENC_COUNT] = {
        [ENC_UTF8] = "UTF-8", [ENC_UTF16LE] = "UTF-16LE", [ENC_UTF16BE] = "UTF-16BE",
        [ENC_GB18030] = "GB18030", [ENC_LATIN1] = "ISO-8859-1", [ENC_WINDOWS1252] = "WINDOWS-1252",
    };
    return (unsigned)f->encoding < ENC_COUNT ? names[f->encoding] : "UTF-8";
}
