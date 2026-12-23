/* Panel backlight selection (base/backlight.c) over temporary
 * /sys/class/backlight fixtures: the kernel ABI's type order, a raw device's
 * DRM connector state, the device-path tie-break, that base_brightness_set
 * writes the device base_brightness_get reads, and the lowest level it sets. No machine profile: rc_read
 * gives no backlight_hidraw rule (the hidraw path needs the real device). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char class_dir[1024];
static char saved[32]; /* the percentage kept for the next boot */
#define BACKLIGHT_CLASS_DIR class_dir
static int fixture_mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
#define mkdir fixture_mkdir
#include "../base/backlight.c"
#undef mkdir
#include "i18n-stub.h"

int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    (void)fn;
    (void)arg;
    return -1; /* no rc.conf: no backlight_hidraw rule */
}

int conf_transaction(const char *path, conf_transform transform, void *arg)
{
    (void)path;
    (void)transform;
    snprintf(saved, sizeof saved, "%s", (const char *)arg);
    return 0;
}

static char case_dir[1024];

static void mkdirs(const char *path)
{
    char buf[1400];
    int n = snprintf(buf, sizeof buf, "%s", path);
    assert(n > 0 && (size_t)n < sizeof buf);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        assert(mkdir(buf, 0700) == 0 || errno == EEXIST);
        *p = '/';
    }
    assert(mkdir(buf, 0700) == 0 || errno == EEXIST);
}

static void write_file(const char *dir, const char *name, const char *value)
{
    char path[1400];
    int n = snprintf(path, sizeof path, "%s/%s", dir, name);
    assert(n > 0 && (size_t)n < sizeof path);
    FILE *f = fopen(path, "w");
    assert(f && fprintf(f, "%s\n", value) > 0 && fclose(f) == 0);
}

static void read_file(const char *dir, const char *name, char *out, size_t size)
{
    char path[1400];
    int n = snprintf(path, sizeof path, "%s/%s", dir, name);
    assert(n > 0 && (size_t)n < sizeof path);
    FILE *f = fopen(path, "r");
    assert(f && fgets(out, (int)size, f) && fclose(f) == 0);
    out[strcspn(out, "\n")] = '\0';
}

static void scenario(const char *root, const char *name)
{
    int n = snprintf(case_dir, sizeof case_dir, "%s/%s", root, name);
    assert(n > 0 && (size_t)n < sizeof case_dir && mkdir(case_dir, 0700) == 0);
    n = snprintf(class_dir, sizeof class_dir, "%s/class", case_dir);
    assert(n > 0 && (size_t)n < sizeof class_dir && mkdir(class_dir, 0700) == 0);
}

/* A backlight device at devices/<syspath> (its last component is its name in
 * the class), linked from class/<name>. connector: NULL for no parent device,
 * else the parent's "enabled" value; max NULL leaves max_brightness out. */
static void device(const char *name, const char *syspath, const char *type, const char *max,
                   const char *brightness, const char *connector)
{
    char dev[1400], link[1400], parent[1400];
    int n = snprintf(dev, sizeof dev, "%s/devices/%s", case_dir, syspath);
    assert(n > 0 && (size_t)n < sizeof dev);
    mkdirs(dev);
    write_file(dev, "type", type);
    if (max) write_file(dev, "max_brightness", max);
    write_file(dev, "brightness", brightness);
    if (connector) {
        n = snprintf(parent, sizeof parent, "%s", dev);
        assert(n > 0 && (size_t)n < sizeof parent);
        *strrchr(parent, '/') = '\0';
        write_file(parent, "enabled", connector);
        n = snprintf(link, sizeof link, "%s/device", dev);
        assert(n > 0 && (size_t)n < sizeof link && symlink("..", link) == 0);
    }
    n = snprintf(link, sizeof link, "%s/%s", class_dir, name);
    assert(n > 0 && (size_t)n < sizeof link && symlink(dev, link) == 0);
}

static void expect(int want_cur, int want_max)
{
    int cur = -7, max = -7;
    int r = base_brightness_get(&cur, &max);
    if (r != 0 || cur != want_cur || max != want_max)
        fprintf(stderr, "got %d: %d/%d, expected 0: %d/%d\n", r, cur, max, want_cur, want_max);
    assert(r == 0 && cur == want_cur && max == want_max);
}

/* A device of type and max: the level 0 % and any number of brightness-down
 * keys end at, and the same one after a boot (base_brightness_restore). */
static void floor_case(const char *root, const char *name, const char *type, const char *max, int lowest)
{
    scenario(root, name);
    device("panel", "soc/panel", type, max, max, NULL);
    int mv = atoi(max), slider = base_brightness_set(0, 100), again = base_brightness_set(atoi(saved), 100);
    expect(lowest, mv);
    assert(base_brightness_set(mv, mv) == mv);
    for (int i = 0; i < 30; i++) assert(base_brightness_key(K_BRI_DOWN, NULL, 0) == 0);
    expect(lowest, mv);
    assert(slider == lowest && again == lowest);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *root = argv[1];
    assert(mkdir(root, 0700) == 0);

    scenario(root, "firmware-over-raw");
    device("gpu_backlight", "pci0/card0/card0-eDP-1/gpu_backlight", "raw", "120000", "60000", "enabled");
    device("video0", "pci0/firmware/video0", "firmware", "15", "7", NULL);
    expect(7, 15);
    puts("PASS firmware device beats a raw device with a larger max_brightness");

    char text[64];
    assert(base_brightness_set(12, 15) == 12);
    read_file(class_dir, "video0/brightness", text, sizeof text);
    assert(strcmp(text, "12") == 0);
    read_file(class_dir, "gpu_backlight/brightness", text, sizeof text);
    assert(strcmp(text, "60000") == 0);
    expect(12, 15);
    puts("PASS base_brightness_set writes the device base_brightness_get reads");

    scenario(root, "platform-over-raw");
    device("gpu_backlight", "pci0/card0/card0-eDP-1/gpu_backlight", "raw", "1000", "500", "enabled");
    device("vendor_backlight", "platform/vendor/vendor_backlight", "platform", "15", "3", NULL);
    expect(3, 15);
    puts("PASS platform device beats a raw device");

    scenario(root, "raw-enabled-connector");
    device("a_raw", "pci0/card0/card0-DP-1/a_raw", "raw", "100", "10", "disabled");
    device("b_raw", "pci1/card1/card1-eDP-1/b_raw", "raw", "50", "25", "enabled");
    expect(25, 50);
    puts("PASS raw device on an enabled connector beats a raw device on a disabled one");

    scenario(root, "raw-first-path");
    device("a_raw", "pci1/card1/card1-eDP-1/a_raw", "raw", "100", "40", NULL);
    device("b_raw", "pci0/card0/card0-eDP-1/b_raw", "raw", "100", "30", NULL);
    expect(30, 100);
    puts("PASS without an enabled connector, the first raw device by device path");

    /* Class names and plain string order both favour a_fw; udev's
     * component-wise device path order puts .../b/ before .../b-c/. */
    scenario(root, "firmware-tie");
    device("a_fw", "pci/b-c/a_fw", "firmware", "10", "1", NULL);
    device("b_fw", "pci/b/b_fw", "firmware", "10", "2", NULL);
    expect(2, 10);
    puts("PASS two firmware devices: the first by resolved device path");

    scenario(root, "none-readable");
    device("zero_max", "pci0/firmware/zero_max", "firmware", "0", "0", NULL);
    device("no_max", "pci0/card0/card0-eDP-1/no_max", "raw", NULL, "5", "enabled");
    device("bad_max", "platform/bad_max", "platform", "garbage", "5", NULL);
    device("no_type", "platform/no_type", "unknown", "100", "5", NULL);
    int cur = -7, max = -7;
    assert(base_brightness_get(&cur, &max) == -1 && cur == -7 && max == -7);
    assert(base_brightness_set(5, 10) == -1);
    puts("PASS no device with a readable positive max_brightness and a known type: -1");

    /* A PWM panel's 1 of 1023 is as good as dark. */
    floor_case(root, "floor-pwm", "raw", "1023", 10);
    floor_case(root, "floor-gpu", "raw", "19393", 194);
    floor_case(root, "floor-firmware", "firmware", "15", 1);
    floor_case(root, "floor-raw-few", "raw", "50", 0);
    puts("PASS never below the lowest visible level, by slider, keys or at boot: 1 %, at least 1; 0 on a raw device of few levels");

    scenario(root, "every-level");
    device("panel", "soc/panel", "firmware", "15", "7", NULL);
    for (int level = 1; level <= 15; level++)
        assert(base_brightness_set(level, 15) == level && base_brightness_set(atoi(saved), 100) == level);
    puts("PASS each of 15 levels comes back at the next boot as it was");

    puts("ALL PASSED");
    return 0;
}
