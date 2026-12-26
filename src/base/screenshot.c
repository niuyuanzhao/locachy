/* Shared screenshot path, PNG save and clipboard copy helpers. Kept in its own
 * translation unit so pure base_png_write_rgb callers do not pull clipboard.o. */
#ifdef CONFIG_PNG
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "base.h"
#include "clipboard.h"
#include "file-io.h"
#include "png-write.h"

int base_screenshot_default_path(char *out, size_t size)
{
    if (!out) { errno = EINVAL; return -1; }
    struct base_user user;
    const char *home = base_user(1000, &user) == 0 && user.home[0] ? user.home : getenv("HOME");
    if (!home || !*home) home = "/tmp";
    char stamp[32];
    time_t now = time(NULL);
    struct tm tm;
    if (now == (time_t)-1 || !localtime_r(&now, &tm)) return -1;
    if (!strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", &tm)) { errno = EOVERFLOW; return -1; }
    for (int suffix = 0; suffix < 1000; suffix++) {
        int n = suffix ? snprintf(out, size, "%s/Pictures/Screenshots/Screenshot_%s_%d.png", home, stamp, suffix) :
                         snprintf(out, size, "%s/Pictures/Screenshots/Screenshot_%s.png", home, stamp);
        if (n < 0) return -1;
        if ((size_t)n >= size) { errno = ENAMETOOLONG; return -1; }
        struct stat st;
        if (lstat(out, &st) < 0) return errno == ENOENT ? 0 : -1;
    }
    errno = EEXIST;
    return -1;
}

int base_screenshot_save_rgb(const char *path, const uint32_t *pixels, size_t stride_px,
                             uint32_t w, uint32_t h, char *saved_path, size_t saved_size)
{
    if (!pixels || !w || !h || w > 0x7FFFFFFFu || h > 0x7FFFFFFFu ||
        stride_px < w || SIZE_MAX / stride_px / sizeof *pixels < h) {
        errno = EINVAL;
        return -1;
    }
    char tmp[PATH_MAX], parent[PATH_MAX];
    const char *dest = path;
    if (!path || !*path) {
        char *out = saved_path ? saved_path : tmp;
        if (base_screenshot_default_path(out, saved_path ? saved_size : sizeof tmp) < 0) return -1;
        dest = out;
    } else if (saved_path) {
        size_t len = strlen(path);
        if (len >= saved_size) { errno = ENAMETOOLONG; return -1; }
        memmove(saved_path, path, len + 1);
        dest = saved_path;
    }
    if (base_path_parent(dest, parent, sizeof parent) < 0) return -1;
    struct base_user user;
    int has_user = geteuid() == 0 && base_user(1000, &user) == 0;
    struct stat st;
    if (stat(parent, &st) < 0) {
        if (errno != ENOENT) return -1;
        if (!has_user) {
            if (base_mkdir_p(parent, 0755) < 0) return -1;
        } else {
            /* Only directories created here change owner; existing parents do not. */
            for (char *p = parent + 1;; p++) {
                if (*p && *p != '/') continue;
                char sep = *p;
                *p = '\0';
                if (mkdir(parent, 0755) == 0) {
                    if (chown(parent, user.uid, user.gid) < 0) return -1;
                } else if (errno != EEXIST) return -1;
                if (!sep) break;
                *p = sep;
            }
        }
    }
    FILE *fp = fopen(dest, "wb");
    if (!fp) return -1;
    int fd = fileno(fp);
    int error = 0;
    if (base_png_write_rgb(fp, pixels, stride_px, w, h, -1) < 0 || fflush(fp) < 0 ||
        fchmod(fd, 0644) < 0 || (has_user && fchown(fd, user.uid, user.gid) < 0)) error = errno;
    if (fclose(fp) < 0 && !error) error = errno;
    /* Do not unlink on error: the path may name an existing file or device. */
    if (error) { errno = error; return -1; }
    return 0;
}

int base_screenshot_copy_rgb(const uint32_t *pixels, size_t stride_px,
                             uint32_t w, uint32_t h)
{
    char *data = NULL;
    size_t dsize = 0;
    FILE *fp = open_memstream(&data, &dsize);
    if (!fp) return -1;
    int error = base_png_write_rgb(fp, pixels, stride_px, w, h, -1) < 0 ? errno : 0;
    if (fclose(fp) < 0 && !error) error = errno;
    if (!error) {
        errno = 0;
        if (clipboard_set_png(data, dsize) != CLIPBOARD_OK) error = errno ? errno : EIO;
    }
    free(data);
    if (error) { errno = error; return -1; }
    return 0;
}
#endif
