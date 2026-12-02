/* Small file-reading, sealed memfd and /proc/self/mountinfo helpers (file-io.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "file-io.h"

int base_read_line(const char *path, char *out, size_t size)
{
    if (!out || size == 0) return -1;
    out[0] = '\0';
    if (!path || !path[0]) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(out, (int)(size > INT_MAX ? INT_MAX : size), f)) {
        fclose(f);
        out[0] = '\0';
        return -1;
    }
    fclose(f);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    return (int)n;
}

int base_read_ll(const char *path, long long *out)
{
    char buf[64];
    if (!out || base_read_line(path, buf, sizeof buf) <= 0) return -1;
    const char *p = buf;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) return -1;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(p, &end, 10);
    if (errno || end == p) return -1;
    while (*end == ' ' || *end == '\t') end++;
    if (*end != '\0') return -1;
    *out = v;
    return 0;
}

ssize_t base_read_bytes(const char *path, void *buf, size_t max)
{
    if (!path || !path[0] || (!buf && max > 0)) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t total = 0;
    unsigned char *dst = buf;
    while (total < max) {
        ssize_t r = read(fd, dst + total, max - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            errno = e;
            return -1;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    close(fd);
    return (ssize_t)total;
}

ssize_t base_read_text(const char *path, char *out, size_t size)
{
    if (!out || size == 0) return -1;
    out[0] = '\0';
    ssize_t n = base_read_bytes(path, out, size - 1);
    if (n < 0) return -1;
    out[n] = '\0';
    return n;
}

int base_memfd_sealed(const char *name, size_t size, const void *data)
{
    int fd = memfd_create(name ? name : "locachy", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (data && size > 0) {
        const unsigned char *p = data;
        size_t off = 0;
        while (off < size) {
            ssize_t w = write(fd, p + off, size - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                int e = errno;
                close(fd);
                errno = e;
                return -1;
            }
            off += (size_t)w;
        }
        if (lseek(fd, 0, SEEK_SET) < 0) {
            int e = errno;
            close(fd);
            errno = e;
            return -1;
        }
    } else if (ftruncate(fd, (off_t)size) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    int seals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    if (data) seals |= F_SEAL_WRITE;
    (void)fcntl(fd, F_ADD_SEALS, seals);
    return fd;
}

static void mount_unescape(const char *src, size_t slen, char *dst, size_t dsize)
{
    size_t i = 0, o = 0;
    if (!dsize) return;
    while (i < slen && o + 1 < dsize) {
        if (src[i] == '\\' && i + 3 < slen &&
            src[i + 1] >= '0' && src[i + 1] <= '3' &&
            src[i + 2] >= '0' && src[i + 2] <= '7' &&
            src[i + 3] >= '0' && src[i + 3] <= '7') {
            unsigned v = (unsigned)((src[i + 1] - '0') * 64 + (src[i + 2] - '0') * 8 + (src[i + 3] - '0'));
            dst[o++] = (char)v;
            i += 4;
        } else {
            dst[o++] = src[i++];
        }
    }
    dst[o] = '\0';
}

static const char *next_tok(const char *p, const char **tok, size_t *len)
{
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n' || *p == '\r') {
        *tok = p;
        *len = 0;
        return NULL;
    }
    *tok = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    *len = (size_t)(p - *tok);
    return p;
}

static void copy_tok(const char *tok, size_t len, char *dst, size_t dsize)
{
    if (!dsize) return;
    if (len >= dsize) len = dsize - 1;
    memcpy(dst, tok, len);
    dst[len] = '\0';
}

int base_mountinfo_each_path(const char *path,
                             int (*fn)(const struct base_mount_entry *e, void *arg),
                             void *arg)
{
    if (!fn) return -1;
    FILE *f = fopen(path && path[0] ? path : "/proc/self/mountinfo", "re");
    if (!f) return -1;
    char line[4096];
    int rc = 0;
    while (fgets(line, sizeof line, f)) {
        struct base_mount_entry e;
        memset(&e, 0, sizeof e);
        const char *p = line, *tok;
        size_t len;
        if (!(p = next_tok(p, &tok, &len))) continue;
        e.mount_id = (int)strtol(tok, NULL, 10);
        if (!(p = next_tok(p, &tok, &len))) continue;
        e.parent_id = (int)strtol(tok, NULL, 10);
        if (!(p = next_tok(p, &tok, &len))) continue;
        if (sscanf(tok, "%u:%u", &e.major, &e.minor) != 2) continue;
        if (!(p = next_tok(p, &tok, &len))) continue;
        mount_unescape(tok, len, e.root, sizeof e.root);
        if (!(p = next_tok(p, &tok, &len))) continue;
        mount_unescape(tok, len, e.mountpoint, sizeof e.mountpoint);
        if (!(p = next_tok(p, &tok, &len))) continue;
        copy_tok(tok, len, e.opts, sizeof e.opts);
        /* Skip optional tagged fields up to "-" separator. */
        int found_sep = 0;
        while ((p = next_tok(p, &tok, &len)) != NULL) {
            if (len == 1 && tok[0] == '-') {
                found_sep = 1;
                break;
            }
        }
        if (!found_sep) continue;
        if (!(p = next_tok(p, &tok, &len))) continue;
        copy_tok(tok, len, e.fstype, sizeof e.fstype);
        if (!(p = next_tok(p, &tok, &len))) continue;
        mount_unescape(tok, len, e.source, sizeof e.source);
        if ((p = next_tok(p, &tok, &len)) != NULL) {
            copy_tok(tok, len, e.super_opts, sizeof e.super_opts);
        }
        rc = fn(&e, arg);
        if (rc != 0) break;
    }
    fclose(f);
    return rc;
}

int base_mountinfo_each(int (*fn)(const struct base_mount_entry *e, void *arg), void *arg)
{
    return base_mountinfo_each_path(NULL, fn, arg);
}
