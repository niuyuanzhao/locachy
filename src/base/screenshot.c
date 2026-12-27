/* Shared screenshot path, PNG save and clipboard copy helpers. Kept in its own
 * translation unit so pure base_png_write_rgb callers do not pull clipboard.o. */
#ifdef CONFIG_PNG
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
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
#include "save.h"

static int base_screenshot_default_path(char *out, size_t size)
{
    if (!out) { errno = EINVAL; return -1; }
    struct base_user user;
    const char *home = base_user(1000, &user) == 0 && user.home[0] ? user.home : getenv("HOME");
    if (!home || !*home) { errno = ENOENT; return -1; }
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
    char *out = saved_path ? saved_path : tmp;
    size_t out_size = saved_path ? saved_size : sizeof tmp;
    int is_default = !path || !*path;
    const char *dest = is_default ? out : path;
    if (is_default) {
        if (base_screenshot_default_path(out, out_size) < 0) return -1;
    } else if (saved_path) {
        size_t len = strlen(path);
        if (len >= saved_size) { errno = ENAMETOOLONG; return -1; }
        memmove(saved_path, path, len + 1);
        dest = saved_path;
    }
    if (base_path_parent(dest, parent, sizeof parent) < 0) return -1;
#ifdef __linux__
    int entered = base_user_enter();
    if (entered < 0) return -1;
#endif
    int made = base_mkdir_p(parent, 0755);
#ifdef __linux__
    made = base_user_leave(entered, made);
#endif
    if (made < 0) return -1;

    /* The shared save pins and publishes under the user's credentials, with
     * no root retry. Close the PNG stream before committing via its owner fd. */
    for (int attempt = 0; attempt < 1000; attempt++) {
        struct base_save save;
        int error = 0;
        if (base_save_pin(&save, dest) < 0) error = errno;
        else if (is_default && save.exists) error = EEXIST;
        else if (base_save_open(&save, 0644) < 0) error = errno;
        else {
            int fd = fcntl(save.fd, F_DUPFD_CLOEXEC, 3);
            FILE *fp = fd >= 0 ? fdopen(fd, "wb") : NULL;
            if (!fp) { error = errno; base_close(fd); }
            else {
                if (base_png_write_rgb(fp, pixels, stride_px, w, h, -1) < 0 || fflush(fp) < 0)
                    error = errno ? errno : EIO;
                if (fclose(fp) < 0 && !error) error = errno;
            }
            if (!error && base_save_commit(&save) < 0) error = errno;
        }
        base_save_close(&save);
        if (!error) return 0;
        if (!is_default || (error != EEXIST && error != ELOOP)) { errno = error; return -1; }
        if (base_screenshot_default_path(out, out_size) < 0) return -1;
    }
    errno = EEXIST;
    return -1;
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
