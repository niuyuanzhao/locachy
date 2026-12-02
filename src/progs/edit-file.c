/*
 * edit's files (edit-file.h). Every file system call between file_as_user(1)
 * and file_as_user(0) has the user's permissions (fsuid and fsgid 1000, as
 * files.c's as_user): edit runs as root, and must not read or write what the
 * user could not.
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
 * helper does: a symbolic link is followed to its target, a new file
 * NAME.XXXXXX is written beside it, synced, given the old file's mode (and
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
#include <iconv.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/stat.h>
#include <unistd.h>

#include "edit-file.h"

void file_as_user(int on)
{
    setfsgid(on ? EDIT_USER : 0);
    setfsuid(on ? EDIT_USER : 0);
}

/* git's blob SHA-1: "blob SIZE" and a NUL, then the bytes. */
static GChecksum *blob_start(size_t size)
{
    GChecksum *c = g_checksum_new(G_CHECKSUM_SHA1);
    if (!c) {
        return NULL;
    }
    char header[40];
    int n = snprintf(header, sizeof header, "blob %zu", size);
    g_checksum_update(c, (const guchar *)header, (gssize)n + 1);
    return c;
}

static void blob_finish(GChecksum *c, uint8_t out[DIGEST_SIZE])
{
    gsize size = DIGEST_SIZE;
    g_checksum_get_digest(c, out, &size);
    g_checksum_free(c);
}

void file_blob_digest(const void *data, size_t len, uint8_t out[DIGEST_SIZE])
{
    GChecksum *c = blob_start(len);
    if (!c) {
        memset(out, 0, DIGEST_SIZE);
        return;
    }
    const unsigned char *p = data;
    while (len > 0) {
        size_t chunk = len > (size_t)G_MAXSSIZE ? (size_t)G_MAXSSIZE : len;
        g_checksum_update(c, p, (gssize)chunk);
        p += chunk;
        len -= chunk;
    }
    blob_finish(c, out);
}

void file_digest_hex(const uint8_t d[DIGEST_SIZE], char out[2 * DIGEST_SIZE + 1])
{
    for (int i = 0; i < DIGEST_SIZE; i++) {
        snprintf(out + 2 * i, 3, "%02x", d[i]);
    }
}

/* All of it valid UTF-8 (no overlong forms, surrogates or values past
 * U+10FFFF). */
static int valid_utf8(const unsigned char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        int n = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (n < 0 || i + (size_t)n >= len) {
            return 0;
        }
        uint32_t cp = c & (0x3Fu >> n);
        for (int k = 1; k <= n; k++) {
            if ((s[i + (size_t)k] & 0xC0) != 0x80) {
                return 0;
            }
            cp = (cp << 6) | (s[i + (size_t)k] & 0x3F);
        }
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return 0;
        }
        i += (size_t)n + 1;
    }
    return 1;
}

/* s in encoding from as encoding to through iconv, the one converter for
 * every encoding (UTF-16 too: a lone surrogate or an odd byte is an error,
 * and the byte order mark is the caller's). 0, else EILSEQ if a byte cannot
 * be read or a character cannot be written (or a sequence is cut at the
 * end), ENOMEM, or iconv_open's error. */
static int convert(const char *to, const char *from, const char *s, size_t len, char **out, size_t *out_len)
{
    iconv_t cd = iconv_open(to, from);
    if (cd == (iconv_t)-1) {
        return errno ? errno : EINVAL;
    }
    size_t size = len * 2 + 16;
    char *o = malloc(size);
    char *in = (char *)s, *p = o;
    size_t left = len, room = size - 1;
    int err = o ? 0 : ENOMEM;
    while (!err && left > 0) {
        if (iconv(cd, &in, &left, &p, &room) != (size_t)-1) {
            break;
        }
        if (errno != E2BIG) {
            err = EILSEQ; /* EILSEQ, or EINVAL: a sequence cut at the end */
            break;
        }
        size_t used = (size_t)(p - o);
        size *= 2;
        char *bigger = realloc(o, size);
        if (!bigger) {
            err = ENOMEM;
            break;
        }
        o = bigger;
        p = o + used;
        room = size - 1 - used;
    }
    if (!err && iconv(cd, NULL, NULL, &p, &room) == (size_t)-1) {
        err = EILSEQ;
    }
    iconv_close(cd);
    if (err) {
        free(o);
        return err;
    }
    *p = '\0';
    *out = o;
    *out_len = (size_t)(p - o);
    return 0;
}

/* Every \r\n and \r of s as \n, in place, and which the file's are: as
 * KTextEditor's TextLoader sets it, \r\n wins over \n, which wins over \r. */
static size_t to_lf(char *s, size_t len, int *eol)
{
    size_t o = 0;
    int dos = 0, lf = 0, mac = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\r') {
            if (i + 1 < len && s[i + 1] == '\n') {
                dos = 1;
                i++;
            } else {
                mac = 1;
            }
            s[o++] = '\n';
        } else {
            lf |= s[i] == '\n';
            s[o++] = s[i];
        }
    }
    s[o] = '\0';
    *eol = dos ? EOL_CRLF : lf ? EOL_LF : mac ? EOL_CR : EOL_LF;
    return o;
}

/* Lines of s longer than limit characters wrapped (in a new text), as
 * KTextEditor's TextLoader does: after the last space or punctuation in
 * the limit's last tenth, else after limit characters. NULL if none was. */
static char *wrap_long(const char *s, size_t len, size_t limit, size_t *out_len, size_t *longest)
{
    *longest = 0;
    size_t chars = 0, extra = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || s[i] == '\n') {
            if (chars > limit) {
                extra += chars / limit + 1;
                *longest = chars > *longest ? chars : *longest;
            }
            chars = 0;
        } else if (((unsigned char)s[i] & 0xC0) != 0x80) {
            chars++;
        }
    }
    if (!*longest) {
        return NULL;
    }
    char *o = malloc(len + extra + 1);
    if (!o) {
        return NULL;
    }
    size_t n = 0;
    for (size_t start = 0; start <= len;) {
        size_t end = start;
        while (end < len && s[end] != '\n') {
            end++;
        }
        /* The line [start, end), cut while it is too long. */
        size_t at = start;
        for (;;) {
            size_t count = 0, k = at, cut_char = 0, cut = 0, last_good = 0;
            while (k < end && count < limit) {
                size_t next = k + 1;
                while (next < end && ((unsigned char)s[next] & 0xC0) == 0x80) {
                    next++;
                }
                unsigned char c = (unsigned char)s[k];
                if (count >= limit - limit / 10 && c < 0x80 && (isspace(c) || ispunct(c))) {
                    cut_char = count + 1;
                    last_good = next;
                }
                count++;
                k = next;
            }
            if (k >= end) {
                break;
            }
            cut = cut_char ? last_good : k;
            memcpy(o + n, s + at, cut - at);
            n += cut - at;
            o[n++] = '\n';
            at = cut;
        }
        memcpy(o + n, s + at, end - at);
        n += end - at;
        if (end < len) {
            o[n++] = '\n';
        }
        start = end + 1;
    }
    o[n] = '\0';
    *out_len = n;
    return o;
}

int file_load(const char *path, char **text, size_t *len, struct file_format *format, int *flags, struct stat *st,
              uint8_t digest[DIGEST_SIZE], size_t limit, size_t *longest)
{
    return file_load_encoding(path, text, len, format, flags, st, digest, limit, longest, -1);
}

int file_load_encoding(const char *path, char **text, size_t *len, struct file_format *format, int *flags,
                       struct stat *st, uint8_t digest[DIGEST_SIZE], size_t limit, size_t *longest, int encoding)
{
    *text = NULL;
    *len = 0;
    *flags = 0;
    *longest = 0;
    *format = (struct file_format){ ENC_UTF8, 0, EOL_LF };
    memset(st, 0, sizeof *st);
    file_blob_digest("", 0, digest);
    file_as_user(1);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    int err = fd < 0 ? errno : 0;
    if (fd >= 0 && fstat(fd, st) < 0) {
        err = errno;
    } else if (fd >= 0 && S_ISDIR(st->st_mode)) {
        err = EISDIR;
    } else if (fd >= 0 && !S_ISREG(st->st_mode)) {
        err = EINVAL; /* a device or a pipe is not read as a text */
    }
    unsigned char *raw = NULL;
    size_t n = 0;
    if (fd >= 0 && !err) {
        size_t size = (size_t)st->st_size + 1;
        raw = malloc(size + 1);
        while (raw) {
            ssize_t got = read(fd, raw + n, size - n);
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got < 0) {
                err = errno;
                break;
            }
            if (got == 0) {
                break;
            }
            n += (size_t)got;
            if (n == size) {
                unsigned char *more = realloc(raw, size * 2 + 1);
                if (!more) {
                    err = ENOMEM;
                    break;
                }
                raw = more;
                size *= 2;
            }
        }
        if (!raw) {
            err = ENOMEM;
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    file_as_user(0);
    if (err == ENOENT) {
        memset(st, 0, sizeof *st);
        *text = calloc(1, 1);
        return *text ? 0 : ENOMEM;
    }
    if (err) {
        free(raw);
        return err;
    }
    raw[n] = '\0';
    file_blob_digest(raw, n, digest);

    if (encoding >= ENC_COUNT) {
        free(raw);
        return EINVAL;
    }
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
    } else if (valid_utf8(raw + skip, n - skip)) {
        format->bom = skip != 0; /* UTF-8, asked for or found */
        as_is = 1;
    } else if (encoding < 0 && (utf16 >= 0 || !skip)) {
        enc = utf16 >= 0 ? utf16 : ENC_GB18030; /* a UTF-16 mark, else the fallback */
        mark = utf16 >= 0 ? 2 : 0;
    }
    if (enc > ENC_UTF8) {
        *format = (struct file_format){ enc, mark != 0, EOL_LF };
        convert("UTF-8", file_encoding_name(format), (const char *)raw + mark, n - mark, &t, &tl);
    }
    if (!t && !as_is) {
        /* Nothing reads it: its bytes as they are, as UTF-8. */
        *flags |= FILE_BROKEN;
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
    tl = to_lf(t, tl, &format->eol);
    if (limit > 0) {
        size_t wl;
        char *w = wrap_long(t, tl, limit, &wl, longest);
        if (w) {
            free(t);
            t = w;
            tl = wl;
            *flags |= FILE_WRAPPED;
        }
    }
    *text = t;
    *len = tl;
    return 0;
}

void file_resolve(const char *path, char *out, size_t size)
{
    char cur[PATH_MAX];
    snprintf(cur, sizeof cur, "%s", path);
    for (int depth = 0; depth < 128; depth++) {
        struct stat st;
        char target[PATH_MAX];
        if (lstat(cur, &st) < 0 || !S_ISLNK(st.st_mode)) {
            break;
        }
        ssize_t n = readlink(cur, target, sizeof target - 1);
        if (n <= 0) {
            break;
        }
        target[n] = '\0';
        if (target[0] == '/') {
            snprintf(cur, sizeof cur, "%s", target);
        } else {
            char *slash = strrchr(cur, '/');
            char joined[PATH_MAX];
            if (slash && snprintf(joined, sizeof joined, "%.*s/%s", (int)(slash - cur), cur, target) <
                             (int)sizeof joined) {
                snprintf(cur, sizeof cur, "%s", joined);
            } else if (!slash) {
                snprintf(cur, sizeof cur, "%s", target);
            } else {
                break;
            }
        }
    }
    snprintf(out, size, "%s", cur);
}

/* The bytes of the file for text: line ends, encoding and its mark (only
 * UTF-8 and UTF-16 have one: U+FEFF, which the converter writes in the
 * encoding's byte order). NULL with *err (convert's) if it cannot be
 * written. */
static char *encode(const char *text, size_t len, const struct file_format *f, size_t *out_len, int *err)
{
    size_t lines = 0;
    for (const char *q = text; (q = memchr(q, '\n', len - (size_t)(q - text))) != NULL; q++) {
        lines++;
    }
    size_t size = len + (f->eol == EOL_CRLF ? lines : 0) + 3;
    char *s = malloc(size + 1), *p = s;
    if (!s) {
        *err = ENOMEM;
        return NULL;
    }
    if (f->bom && f->encoding <= ENC_UTF16BE) {
        memcpy(p, "\xEF\xBB\xBF", 3);
        p += 3;
    }
    for (size_t i = 0; i < len; i++) {
        if (text[i] != '\n') {
            *p++ = text[i];
        } else if (f->eol == EOL_CRLF) {
            *p++ = '\r';
            *p++ = '\n';
        } else {
            *p++ = f->eol == EOL_CR ? '\r' : '\n';
        }
    }
    *out_len = (size_t)(p - s);
    if (f->encoding == ENC_UTF8) {
        return s;
    }
    char *o = NULL;
    *err = convert(file_encoding_name(f), "UTF-8", s, *out_len, &o, out_len);
    free(s);
    return o;
}

int file_save(const char *path, const char *text, size_t len, const struct file_format *format, struct stat *st,
              char *final, size_t final_size, uint8_t digest[DIGEST_SIZE])
{
    size_t n;
    int err = 0;
    char *bytes = encode(text, len, format, &n, &err);
    if (!bytes) {
        return err;
    }
    file_blob_digest(bytes, n, digest);
    char target[PATH_MAX], temp[PATH_MAX + 8];
    file_as_user(1);
    file_resolve(path, target, sizeof target);
    snprintf(final, final_size, "%s", target);
    struct stat old;
    int exists = stat(target, &old) == 0, fd = -1;
    if (exists && !S_ISREG(old.st_mode)) {
        err = S_ISDIR(old.st_mode) ? EISDIR : EINVAL;
    } else if (exists && (fd = open(target, O_WRONLY | O_CLOEXEC | O_NOCTTY)) < 0) {
        err = errno; /* the user may not write it: not replaced either */
    } else if (snprintf(temp, sizeof temp, "%s.XXXXXX", target) >= (int)sizeof temp) {
        err = ENAMETOOLONG;
    }
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
    if (!err && (fd = mkostemp(temp, O_CLOEXEC)) < 0) {
        err = errno;
    }
    if (!err) {
        mode_t mode;
        if (exists) {
            mode = old.st_mode & 07777;
        } else {
            mode_t mask = umask(022);
            umask(mask);
            mode = 0666 & ~mask;
        }
        for (size_t done = 0; done < n && !err;) {
            ssize_t w = write(fd, bytes + done, n - done);
            if (w < 0 && errno != EINTR) {
                err = errno;
            } else if (w > 0) {
                done += (size_t)w;
            }
        }
        if (!err && exists) {
            /* The old owner and group where the user may give them (the
             * group, if the user is in it); fchmod after, as chown clears
             * the set-id bits. */
            struct stat now;
            if (fstat(fd, &now) == 0 && (now.st_uid != old.st_uid || now.st_gid != old.st_gid) &&
                fchown(fd, old.st_uid, old.st_gid) < 0 && fchown(fd, (uid_t)-1, old.st_gid) < 0) {
                /* Neither: the user's own, as a new file of the user's. */
            }
        }
        if (!err && fchmod(fd, mode) < 0) {
            err = errno;
        }
        if (!err && fsync(fd) < 0) {
            err = errno;
        }
        if (close(fd) < 0 && !err) {
            err = errno;
        }
        if (!err && rename(temp, target) < 0) {
            err = errno;
        }
        if (err) {
            unlink(temp);
        }
    }
    if (!err && stat(target, st) < 0) {
        err = errno;
    }
    file_as_user(0);
    free(bytes);
    return err;
}

int file_digest(const char *path, uint8_t digest[DIGEST_SIZE])
{
    file_as_user(1);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY), err = 0;
    struct stat st;
    GChecksum *c = NULL;
    if (fd < 0) {
        err = errno;
    } else if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        err = EINVAL;
    } else if (!(c = blob_start((size_t)st.st_size))) {
        err = ENOMEM;
    }
    char buf[65536];
    ssize_t got;
    size_t total = 0;
    while (!err && (got = read(fd, buf, sizeof buf)) != 0) {
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            err = errno;
            break;
        }
        g_checksum_update(c, (const guchar *)buf, (gssize)got);
        total += (size_t)got;
    }
    if (fd >= 0) {
        close(fd);
    }
    file_as_user(0);
    if (!err && total != (size_t)st.st_size) {
        err = EAGAIN; /* it changed while read: read again later */
    }
    if (!err) {
        blob_finish(c, digest);
    } else if (c) {
        g_checksum_free(c);
    }
    return err;
}

/* As KTextEditor names them (QStringConverter's names). */
const char *file_encoding_name(const struct file_format *f)
{
    switch (f->encoding) {
    case ENC_UTF16LE:
        return "UTF-16LE";
    case ENC_UTF16BE:
        return "UTF-16BE";
    case ENC_GB18030:
        return "GB18030";
    case ENC_LATIN1:
        return "ISO-8859-1";
    case ENC_WINDOWS1252:
        return "WINDOWS-1252";
    default:
        return "UTF-8";
    }
}

const char *file_eol_name(int eol)
{
    return eol == EOL_CRLF ? "CRLF" : eol == EOL_CR ? "CR" : "LF";
}
