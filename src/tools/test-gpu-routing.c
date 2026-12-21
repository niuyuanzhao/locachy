/* Synthetic hybrid topology; no DRM device is created, opened or queried.
 * base/screen.c is compiled here, with the base library's features
 * (BASE_CFLAGS, so that the library's screen.o is not linked as well) and
 * its device-node checks answered by the fixture below. The settings are a
 * fixture rc.conf: base/rc.c built with -DRC_CONF ahead of the base library,
 * which has the rest (monitors.c's internal-screen rule). Built by
 * tools/test-interaction-regressions.sh. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int fixture_lstat(const char *path, struct stat *st);
static int fixture_access(const char *path, int mode);
static int fixture_stat(const char *path, struct stat *st);
#define SCREEN_SYSFS_DRM "sys/class/drm"
#define SCREEN_DEV_DRI "dev/dri"
#define lstat fixture_lstat
#define access fixture_access
#define stat(...) fixture_stat(__VA_ARGS__)
#include "../base/screen.c"
#undef stat
#undef access
#undef lstat
#include "config.h"

static const char *const sysfs = SCREEN_SYSFS_DRM, *const dri = SCREEN_DEV_DRI;
static const char *const igpu = "sys/devices/pci0000:00/0000:00:02.0";
static const char *const apu = "sys/devices/pci0000:00/0000:00:08.1/0000:05:00.0";
static const char *const dgpu = "sys/devices/pci0000:00/0000:00:01.0/0000:01:00.0";
static int installed, accessible = 1, good_node = 1;
static const char *rc_card, *machine_policy, *user_policy, *internal_screen;

static int fixture_lstat(const char *path, struct stat *st)
{
    if (lstat(path, st) < 0) return -1;
    if (strncmp(path, "dev/dri/card", 12) == 0) {
        st->st_mode = S_IFCHR | 0600;
        st->st_rdev = makedev(226, good_node ? atoi(path + 12) : 255);
    }
    return 0;
}

static int fixture_access(const char *path, int mode)
{
    if (!accessible && strncmp(path, "dev/dri/card", 12) == 0) return -1;
    return access(path, mode);
}

static int fixture_stat(const char *path, struct stat *st)
{
    if (strcmp(path, "/usr/local/lib/locachy/level") != 0) return stat(path, st);
    st->st_mode = S_IFREG | 0644;
    return installed ? 0 : -1;
}

static void rc_line(char *text, size_t *n, const char *name, const char *value)
{
    if (!value) return;
    int k = snprintf(text + *n, 512 - *n, "%s=\"%s\"\n", name, value);
    assert(k > 0 && *n + (size_t)k < 512);
    *n += (size_t)k;
}

/* The fixture rc.conf of these settings. rc_read gives a machine profile's
 * values before rc.conf's, so the machine's policy is the first line. */
static void write_rc(void)
{
    char text[512];
    size_t n = 0;
    rc_line(text, &n, "gpu_graphics_policy", machine_policy);
    rc_line(text, &n, "gpu_graphics_policy", user_policy);
    rc_line(text, &n, "display_card", rc_card);
    rc_line(text, &n, "internal_screen", internal_screen);
    assert(conf_write_atomic(RC_CONF, text, n, 0644) == 0);
}

static void pathf(char *out, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, PATH_MAX, fmt, ap);
    va_end(ap);
    assert(n > 0 && n < PATH_MAX);
}

static void mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    pathf(tmp, "%s", path);
    for (char *p = tmp; ; p++) {
        if (*p == '/' || !*p) {
            char c = *p;
            *p = '\0';
            assert(mkdir(tmp, 0755) == 0 || errno == EEXIST);
            if (!c) break;
            *p = c;
        }
    }
}

static void field(const char *dir, const char *name, const char *value)
{
    char path[PATH_MAX];
    pathf(path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    assert(f && fputs(value, f) >= 0 && fclose(f) == 0);
}

static void link_at(const char *dir, const char *name, const char *target)
{
    char path[PATH_MAX];
    pathf(path, "%s/%s", dir, name);
    unlink(path);
    assert(symlink(target, path) == 0);
}

static void make_card(const char *name, const char *pci, const char *driver, const char *vendor)
{
    char card_dir[PATH_MAX], dev[32];
    mkdir_p(pci);
    link_at(pci, "subsystem", "../../../bus/pci");
    link_at(pci, "driver", driver);
    field(pci, "vendor", vendor);
    field(pci, "class", "0x030000\n");
    pathf(card_dir, "%s/%s", sysfs, name);
    mkdir_p(card_dir);
    char device[PATH_MAX];
    pathf(device, "../../../../%s", pci);
    link_at(card_dir, "device", device);
    snprintf(dev, sizeof dev, "226:%d\n", atoi(name + 4));
    field(card_dir, "dev", dev);
    field(dri, name, "");
}

static void connector(const char *card, const char *name, const char *status)
{
    char dir[PATH_MAX];
    pathf(dir, "%s/%s-%s", sysfs, card, name);
    mkdir_p(dir);
    field(dir, "status", status);
}

static void reset(void)
{
    assert(system("rm -rf -- sys dev") == 0);
    mkdir_p(sysfs);
    mkdir_p(dri);
    internal_screen = NULL;
}

static void check(int expected, const char *panel, const char *offload)
{
    struct screen_hybrid_route route = { "stale", "stale" };
    write_rc();
    assert(screen_hybrid_route_from(sysfs, dri, &route) == expected);
    assert(strcmp(route.panel_card, expected ? panel : "") == 0);
    assert(strcmp(route.offload_card, expected ? offload : "") == 0);
}

/* A built-in panel on an integrated GPU (card17) and a second GPU (card0)
 * whose vendor and driver do not matter: every pair routes alike. */
static void pair(const char *second_driver, const char *second_vendor, const char *panel_pci,
                 const char *panel_driver, const char *panel_vendor)
{
    reset();
    make_card("card0", dgpu, second_driver, second_vendor);
    make_card("card17", panel_pci, panel_driver, panel_vendor);
    field(dgpu, "removable", "fixed\n");
    connector("card17", "eDP-1", "connected\n");
    connector("card0", "DP-1", "disconnected\n");
    check(1, "dev/dri/card17", "dev/dri/card0");
}

/* No route under the fixture rc.conf of the settings now. */
static void no_route(void)
{
    struct screen_hybrid_route route;
    write_rc();
    assert(screen_hybrid_route(&route) == 0 && !route.panel_card[0]);
}

/* Test the installed and layered gates without probing the host's sysfs. */
static void check_policy(void)
{
    assert(unsetenv("LOCACHY_DRM_CARD") == 0);
    no_route();
    reset();
    make_card("card0", dgpu, "nouveau", "0x10de\n");
    make_card("card17", igpu, "i915", "0x8086\n");
    field(dgpu, "removable", "fixed\n");
    connector("card17", "eDP-1", "connected\n");
    installed = 1;
    machine_policy = "auto";
    write_rc();
    struct screen_hybrid_route route;
    assert(screen_hybrid_route(&route) == 1 && strcmp(route.panel_card, "dev/dri/card17") == 0);
    user_policy = "off";
    no_route();
    user_policy = "other";
    no_route();
    user_policy = "auto";
    rc_card = "i915";
    no_route();
    rc_card = "auto";
    assert(setenv("LOCACHY_DRM_CARD", "nouveau", 1) == 0);
    no_route();
}

int main(void)
{
    char root[] = "/tmp/locachy-gpu-routing-XXXXXX";
    assert(mkdtemp(root) && chdir(root) == 0);
    reset();
    make_card("card0", dgpu, "nvidia", "0x10de\n");
    make_card("card17", igpu, "i915", "0x8086\n");
    const char *panel = "sys/class/drm/card17-eDP-1";
    mkdir_p(panel);
    field(panel, "status", "connected\n");
    field(dgpu, "removable", "fixed\n");
    check(1, "dev/dri/card17", "dev/dri/card0"); /* the offload card first by card number and enumeration order */
    field(panel, "status", "disconnected\n");
    check(0, NULL, NULL);
    field(panel, "status", "connected\n");
    field(dgpu, "removable", "removable\n");
    check(0, NULL, NULL);
    field(dgpu, "removable", "unknown\n");
    check(0, NULL, NULL);
    const char *fwnode = "sys/devices/pci0000:00/0000:00:01.0/0000:01:00.0/firmware_node";
    mkdir_p(fwnode);
    field(fwnode, "adr", "0x00000000\n");
    check(1, "dev/dri/card17", "dev/dri/card0");
    const char *bridge = "sys/devices/pci0000:00/0000:00:01.0";
    field(bridge, "removable", "removable\n");
    check(0, NULL, NULL);
    field(bridge, "removable", "fixed\n");
    accessible = 0;
    check(0, NULL, NULL);
    accessible = 1;
    good_node = 0;
    check(0, NULL, NULL);
    good_node = 1;
    assert(unlink("dev/dri/card0") == 0);
    check(0, NULL, NULL);
    field(dri, "card0", "");
    mkdir_p("sys/class/drm/card28");
    check(0, NULL, NULL);
    assert(rmdir("sys/class/drm/card28") == 0);
    puts("PASS GPU topology and device node gates");

    pair("amdgpu", "0x1002\n", igpu, "i915", "0x8086\n");  /* integrated + another vendor's discrete */
    pair("amdgpu", "0x1002\n", apu, "amdgpu", "0x1002\n"); /* APU + discrete of the same vendor */
    field(apu, "device", "0x73bf\n");                     /* no device ID table is consulted */
    check(1, "dev/dri/card17", "dev/dri/card0");
    pair("xe", "0x8086\n", igpu, "i915", "0x8086\n");      /* integrated + discrete behind a bridge, same driver family */
    pair("nouveau", "0x10de\n", igpu, "xe", "0x8086\n");
    puts("PASS vendor-neutral pairs: integrated+other vendor, APU+discrete of the same vendor, same driver family");

    /* The machine profile names the built-in screen (internal_screen, here on
     * a DP connector); without it a DP connector is not built in. */
    reset();
    make_card("card0", dgpu, "amdgpu", "0x1002\n");
    make_card("card17", igpu, "i915", "0x8086\n");
    field(dgpu, "removable", "fixed\n");
    connector("card17", "DP-3", "connected\n");
    connector("card17", "LVDS-1", "disconnected\n");
    check(0, NULL, NULL);
    internal_screen = "DP-3";
    check(1, "dev/dri/card17", "dev/dri/card0");
    connector("card17", "DP-3", "disconnected\n");
    connector("card17", "LVDS-1", "connected\n");
    check(0, NULL, NULL); /* internal_screen replaces the connector-type rule */
    puts("PASS rc.conf internal_screen is the panel rule (monitor_internal)");

    /* A switch (MUX) that wires the panel to the discrete GPU: that card is
     * the panel card, the integrated one the offload card (fixed). */
    reset();
    make_card("card0", dgpu, "amdgpu", "0x1002\n");
    make_card("card17", igpu, "i915", "0x8086\n");
    field(igpu, "removable", "fixed\n");
    connector("card0", "eDP-1", "connected\n");
    check(1, "dev/dri/card0", "dev/dri/card17");
    connector("card17", "eDP-2", "connected\n");
    check(0, NULL, NULL); /* two built-in panels: ambiguous */
    puts("PASS the panel card is the one driving the panel; two panels route nowhere");

    check_policy();
    assert(chdir("/tmp") == 0);
    char cmd[80];
    snprintf(cmd, sizeof cmd, "rm -rf -- %s", root);
    assert(system(cmd) == 0);
    puts("PASS policy gates: installed root, layered gpu_graphics_policy, explicit card");
    return 0;
}
