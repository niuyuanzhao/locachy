/* Panel backlight control. One selector (panel_backlight) serves
 * base_brightness_get and base_brightness_set:
 *  1. the active machine profile's declarative USB hidraw rule,
 *     backlight_hidraw="VID:PID:READ:WRITE:MAX:SCALE" (machines/<profile>.conf,
 *     read through rc_read's layering), when a /dev/hidraw device with that
 *     vendor and product is present: an explicit per-machine statement wins;
 *  2. otherwise /sys/class/backlight, chosen by the kernel ABI's type order as
 *     gnome-settings-daemon does (find_sysfs_backlight).
 * Generic PCs without a machine profile only use /sys/class/backlight. The
 * last level set is kept as a percentage in /var/lib/locachy/brightness
 * (written through conf_transaction) and restored at boot. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/hidraw.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "file-io.h"

#define SAVED_BRIGHTNESS "/var/lib/locachy/brightness"

#ifndef BACKLIGHT_CLASS_DIR
#define BACKLIGHT_CLASS_DIR "/sys/class/backlight"
#endif

struct hidraw_bl_spec {
    int valid;
    unsigned int vid, pid, read_reg, write_reg, max_lvl, scale;
};

static void on_bl_rc(const char *name, const char *value, void *arg)
{
    struct hidraw_bl_spec *sp = arg;
    if (strcmp(name, "backlight_hidraw") == 0) {
        if (!value[0] || strcmp(value, "off") == 0) {
            sp->valid = 0;
            return;
        }
        unsigned int vid = 0, pid = 0, rreg = 0, wreg = 0, mx = 0, sc = 0;
        if (sscanf(value, "%x:%x:%u:%u:%u:%u", &vid, &pid, &rreg, &wreg, &mx, &sc) == 6 &&
            mx > 0 && mx <= 255 && sc > 0 && mx * sc <= 255) {
            *sp = (struct hidraw_bl_spec){ 1, vid, pid, rreg, wreg, mx, sc };
        }
    }
}

enum { BL_UNUSABLE, BL_RAW, BL_RAW_ENABLED, BL_PLATFORM, BL_FIRMWARE };

/* The panel backlight: the profile's hidraw device (hidraw >= 0, the caller
 * closes it), or the sysfs device in dir (ported from gnome-settings-daemon
 * gsd-backlight.c: firmware > platform > enabled raw > raw, tie-broken by
 * resolved sysfs path order). */
struct panel_backlight {
    int hidraw;
    struct hidraw_bl_spec spec;
    char dir[PATH_MAX];
    int max;
};

static int panel_backlight(struct panel_backlight *bl)
{
    bl->dir[0] = '\0';
    bl->hidraw = -1;
    bl->spec = (struct hidraw_bl_spec){ 0 };
    rc_read(on_bl_rc, &bl->spec);
    if (bl->spec.valid) {
        DIR *hd = opendir("/sys/class/hidraw");
        struct dirent *e;
        while (hd && (e = readdir(hd)) != NULL) {
            if (strncmp(e->d_name, "hidraw", 6) != 0) continue;
            char dev[96];
            snprintf(dev, sizeof dev, "/dev/%.64s", e->d_name);
            int fd = open(dev, O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            struct hidraw_devinfo info = { 0 };
            if (ioctl(fd, HIDIOCGRAWINFO, &info) == 0 &&
                (uint16_t)info.vendor == (uint16_t)bl->spec.vid &&
                (uint16_t)info.product == (uint16_t)bl->spec.pid) {
                closedir(hd);
                bl->hidraw = fd;
                bl->max = (int)bl->spec.max_lvl;
                return 0;
            }
            close(fd);
        }
        if (hd) closedir(hd);
    }
    DIR *d = opendir(BACKLIGHT_CLASS_DIR);
    struct dirent *e;
    int best_rank = BL_UNUSABLE, best_max = 0;
    char best_real[PATH_MAX] = "";
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char text[32];
        int rank = BL_UNUSABLE;
        if (base_read_attr(BACKLIGHT_CLASS_DIR, e->d_name, "type", text, sizeof text) == 0) {
            if (strcmp(text, "firmware") == 0) rank = BL_FIRMWARE;
            else if (strcmp(text, "platform") == 0) rank = BL_PLATFORM;
            else if (strcmp(text, "raw") == 0)
                rank = base_read_attr(BACKLIGHT_CLASS_DIR, e->d_name, "device/enabled", text, sizeof text) == 0 &&
                       strcmp(text, "enabled") == 0 ? BL_RAW_ENABLED : BL_RAW;
        }
        char path[PATH_MAX], real[PATH_MAX];
        if (rank == BL_UNUSABLE || rank < best_rank) continue;
        long long mv;
        if (base_read_attr_ll(BACKLIGHT_CLASS_DIR, e->d_name, "max_brightness", &mv) < 0 || mv <= 0 || mv > INT_MAX) continue;
        int n = snprintf(path, sizeof path, "%s/%s", BACKLIGHT_CLASS_DIR, e->d_name);
        if (n <= 0 || (size_t)n >= sizeof path || !realpath(path, real)) continue;
        if (rank == best_rank) {
            const char *a = real, *b = best_real;
            int cmp = 0;
            for (;;) {
                a += strspn(a, "/"); b += strspn(b, "/");
                size_t j = strcspn(a, "/"), k = strcspn(b, "/");
                if (!j || !k) { cmp = (j != 0) - (k != 0); break; }
                cmp = memcmp(a, b, j < k ? j : k);
                if (cmp || j != k) { if (!cmp) cmp = j < k ? -1 : 1; break; }
                a += j; b += k;
            }
            if (cmp >= 0) continue;
        }
        best_rank = rank; best_max = (int)mv;
        memcpy(best_real, real, sizeof best_real);
        memcpy(bl->dir, path, (size_t)n + 1);
    }
    if (d) closedir(d);
    bl->max = best_max;
    return best_max > 0 ? 0 : -1;
}

int base_brightness_get(int *cur, int *max_val)
{
    struct panel_backlight bl;
    int level = 0;
    if (panel_backlight(&bl) < 0) return -1;
    if (bl.hidraw >= 0) {
        uint8_t rep[2] = { (uint8_t)bl.spec.read_reg, 0 };
        int r = ioctl(bl.hidraw, HIDIOCGFEATURE(2), rep);
        close(bl.hidraw);
        if (r < 0) return -1;
        level = rep[1];
    } else {
        long long v;
        if (base_read_attr_ll(bl.dir, NULL, "brightness", &v) < 0) return -1;
        level = v < 0 ? 0 : v > bl.max ? bl.max : (int)v;
    }
    if (level > bl.max) level = bl.max;
    if (cur) *cur = level;
    if (max_val) *max_val = bl.max;
    return 0;
}

static int brightness_transform(const char *original, size_t length, int exists,
                                char **replacement, size_t *replacement_length, void *arg)
{
    int pct = *(const int *)arg;
    char text[32];
    int len = snprintf(text, sizeof text, "%d\n", pct);
    if (len < 0 || (size_t)len >= sizeof text) { errno = EINVAL; return -1; }
    if (exists && length == (size_t)len && memcmp(original, text, length) == 0) return 1;
    char *copy = malloc((size_t)len);
    if (!copy) return -1;
    memcpy(copy, text, (size_t)len);
    *replacement = copy;
    *replacement_length = (size_t)len;
    return 0;
}

int base_brightness_set(int target, int max_ref)
{
    struct panel_backlight bl;
    if (panel_backlight(&bl) < 0) return -1;
    int mv = bl.max, v;
    if (bl.hidraw >= 0) {
        v = max_ref > 0 && max_ref != mv ? (target * mv + max_ref / 2) / max_ref : target;
        v = base_clamp(v, 0, mv);
        uint8_t cmd[2] = { (uint8_t)bl.spec.write_reg, (uint8_t)(v * (int)bl.spec.scale) };
        ssize_t w = write(bl.hidraw, cmd, sizeof cmd);
        close(bl.hidraw);
        if (w != sizeof cmd) return -1;
    } else {
        char bpath[PATH_MAX + 16], out[32];
        v = max_ref > 0 && max_ref != mv ? (int)((long long)target * mv / max_ref) : target;
        if (v < 1 && mv > 1) v = 1;
        if (v > mv) v = mv;
        snprintf(bpath, sizeof bpath, "%s/brightness", bl.dir);
        int fd = open(bpath, O_WRONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        int len = snprintf(out, sizeof out, "%d\n", v);
        ssize_t w = write(fd, out, (size_t)len);
        close(fd);
        if (w <= 0) return -1;
    }
    int pct = (v * 100 + mv / 2) / mv;
    if ((mkdir("/var/lib/locachy", 0755) < 0 && errno != EEXIST) ||
        conf_transaction(SAVED_BRIGHTNESS, brightness_transform, &pct) < 0)
        say("Cannot save brightness: %s", strerror(errno));
    return 0;
}

int base_brightness_restore(void)
{
    long long pct;
    if (base_read_ll(SAVED_BRIGHTNESS, &pct) < 0 || pct < 0 || pct > 100) return -1;
    return base_brightness_set((int)pct, 100);
}

int base_brightness_key(int action_key, char *toast, size_t size)
{
    int cur = 0, mv = 0;
    if (action_key != K_BRI_UP && action_key != K_BRI_DOWN) return -1;
    if (base_brightness_get(&cur, &mv) < 0 || mv <= 0) return -1;
    int step = mv >= 20 ? (mv + 10) / 20 : 1;
    int next = action_key == K_BRI_UP ? cur + step : cur - step;
    int floor = mv <= 16 ? 0 : 1;
    if (next < floor) next = floor;
    if (next > mv) next = mv;
    if (base_brightness_set(next, mv) < 0) return -1;
    if (toast && size > 0) {
        int pct = (next * 100 + mv / 2) / mv;
        snprintf(toast, size, _(" [Brightness %d%%] "), pct);
    }
    return 0;
}
