/* Unit tests for progs/orientation.c: iio-sensor-proxy orientation math,
 * 3-sample median spike rejection, settle timing, mount-matrix parsing and
 * lookup precedence (udev ACCEL_MOUNT_MATRIX -> mount_matrix ->
 * in_accel_mount_matrix -> in_mount_matrix -> identity), ACCEL_LOCATION
 * display vs base selection, scale fallback, policy activation (auto_rotate +
 * TABLET_STATE), and MONITOR_RUNTIME_CONF atomic updates; the service itself,
 * started before udev has described the sensor. No hardware or root. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char fx_root[1024];
static char fx_iio[1100];
static char fx_udev[1100];
static char fx_drm[1100];
static char fx_runtime[1100];
static char fx_tablet[1100];
static char fx_rc_dir[1100];
static char fx_run_dir[1100];

#define ORIENTATION_IIO_DIR fx_iio
#define ORIENTATION_UDEV_DATA_DIR fx_udev
#define ORIENTATION_DRM_SYSFS fx_drm
#define ORIENTATION_RUNTIME_CONF fx_runtime
#define ORIENTATION_TABLET_STATE fx_tablet
#define ORIENTATION_RC_DIR fx_rc_dir
#define ORIENTATION_RUN_DIR fx_run_dir
/* udev's events: [0] is udev's end, the service subscribes to [1]. */
static int fx_events[2];
static int fx_subscribe(unsigned int groups) { assert(groups == 2); return fcntl(fx_events[1], F_DUPFD_CLOEXEC, 0); }
#include "../base/include/base.h"
#define open_uevent_socket_groups fx_subscribe
#define main orientation_main
#include "../progs/orientation.c"
#undef main
#undef open_uevent_socket_groups
/* Use the shared base/monitors.c reader against this test's fixture path. */
#undef MONITOR_RUNTIME_CONF
#define MONITOR_RUNTIME_CONF fx_runtime
#include "../base/monitors.c"
#undef MONITOR_RUNTIME_CONF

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

static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static void write_attr(const char *dir, const char *name, const char *text)
{
    char path[1400];
    int n = snprintf(path, sizeof path, "%s/%s", dir, name);
    assert(n > 0 && (size_t)n < sizeof path);
    write_text(path, text);
}

static int read_all(const char *path, char *out, size_t size)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(out, 1, size - 1, f);
    out[n] = '\0';
    fclose(f);
    return (int)n;
}

static int near(double a, double b)
{
    return fabs(a - b) < 1e-6;
}

static void test_orientation_math(void)
{
    /* Scale matching mxc4005: 0.009582 m/s^2 per raw count (~1024 raw per 1G). */
    struct accel_vec3 sc = { 0.009582, 0.009582, 0.009582 };

    /* Cardinal directions (1G along each axis):
     *   normal:    y < 0 (y = -1024) -> landscape_rotation = -90 -> NORMAL -> transform 0
     *   bottom-up: y > 0 (y = +1024) -> landscape_rotation = +90 -> BOTTOM_UP -> transform 2
     *   left-up:   x > 0 (x = +1024) -> portrait_rotation  = +90 -> LEFT_UP -> transform 1
     *   right-up:  x < 0 (x = -1024) -> portrait_rotation  = -90 -> RIGHT_UP -> transform 3 */
    assert(orientation_calc(-1, 0, -1024, 0, sc) == 0);
    assert(orientation_calc(-1, 0, 1024, 0, sc) == 2);
    assert(orientation_calc(-1, 1024, 0, 0, sc) == 1);
    assert(orientation_calc(-1, -1024, 0, 0, sc) == 3);

    /* Flat on table (1G along Z): neither angle exceeds 35 deg -> keeps prev. */
    assert(orientation_calc(ORIENT_UNDEFINED, 0, 0, 1024, sc) == ORIENT_UNDEFINED);
    assert(orientation_calc(ORIENT_LEFT_UP, 0, 0, 1024, sc) == ORIENT_LEFT_UP);
    assert(orientation_calc(ORIENT_NORMAL, 0, 0, -1024, sc) == ORIENT_NORMAL);

    /* Boundary angles around 35 degrees:
     *   sin(34 deg) = 0.5592, cos(34 deg) = 0.8290 -> round(34) <= 35 -> keeps prev
     *   sin(35 deg) = 0.5736, cos(35 deg) = 0.8192 -> round(35) == 35 (not > 35) -> keeps prev
     *   sin(36 deg) = 0.5878, cos(36 deg) = 0.8090 -> round(36) == 36 (> 35) -> switches */
    assert(orientation_calc(ORIENT_NORMAL, 559, 0, 829, sc) == ORIENT_NORMAL);
    assert(orientation_calc(ORIENT_NORMAL, 574, 0, 819, sc) == ORIENT_NORMAL);
    assert(orientation_calc(ORIENT_NORMAL, 588, 0, 809, sc) == ORIENT_LEFT_UP);
    assert(orientation_calc(ORIENT_NORMAL, -588, 0, 809, sc) == ORIENT_RIGHT_UP);

    /* Same boundary on landscape axis. */
    assert(orientation_calc(ORIENT_LEFT_UP, 0, -574, 819, sc) == ORIENT_LEFT_UP);
    assert(orientation_calc(ORIENT_LEFT_UP, 0, -588, 809, sc) == ORIENT_NORMAL);
    assert(orientation_calc(ORIENT_LEFT_UP, 0, 588, 809, sc) == ORIENT_BOTTOM_UP);

    /* Common border: both |portrait| > 35 and |landscape| > 35 -> keeps prev.
     * x = 700, y = 700, z = 100 -> atan2(700, sqrt(700^2+100^2)) = 44.7 -> 45 deg (> 35 on both). */
    assert(orientation_calc(ORIENT_RIGHT_UP, 700, 700, 100, sc) == ORIENT_RIGHT_UP);
    assert(orientation_calc(ORIENT_UNDEFINED, 700, -700, 100, sc) == ORIENT_UNDEFINED);

    puts("PASS orientation_calc cardinal, flat, 35-degree boundary, common-border and transform mapping");
}

static void test_filter_and_settle(void)
{
    struct accel_vec3 sc = { 0.009582, 0.009582, 0.009582 };
    struct orient_filter f;
    assert(ORIENTATION_SETTLE_MS == 750);
    orient_filter_reset(&f);

    /* Flat startup with mxc4005-style single-sample Z spikes (-1358 -> -737 -> -1286)
     * plus a brief X spike: median of 3 rejects the spike and orientation stays UNDEFINED. */
    struct accel_vec3 flat_with_spike[] = {
        { 10, -20, -1358 },
        { 950, -20, -737 },   /* huge single-sample X+Z spike! */
        { 12, -18, -1286 },
        { 14, -22, -1340 },
        { 10, -20, -1358 },
        { 950, -20, -737 },   /* another single-sample spike */
        { 11, -19, -1286 },
    };
    int64_t t = 0;
    for (size_t i = 0; i < sizeof flat_with_spike / sizeof flat_with_spike[0]; i++, t += 250) {
        assert(orient_filter_step(&f, id_matrix, sc, flat_with_spike[i], t) == 0);
        assert(f.settled == ORIENT_UNDEFINED);
    }

    /* Turn upright (normal: y = -1024, z = -100): needs 3 samples to populate median
     * and 750 ms of continuous hold to settle. */
    struct accel_vec3 normal_sample = { 0, -1024, -100 };
    assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0); t += 250; /* 1 of 3 in ring */
    assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0); /* 2 of 3 -> median is normal -> candidate starts at t */
    assert(f.candidate == ORIENT_NORMAL && f.settled == ORIENT_UNDEFINED);
    t += 250;
    assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0); /* 250 ms elapsed < 750 */
    t += 250;
    assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0); /* 500 ms elapsed < 750 */
    t += 250;
    assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 1); /* 750 ms elapsed -> settled! */
    assert(f.settled == ORIENT_NORMAL);

    /* Single-sample spike during steady NORMAL does not disturb settled state or start a candidate. */
    struct accel_vec3 spike = { 1024, 0, -737 };
    t += 250;
    assert(orient_filter_step(&f, id_matrix, sc, spike, t) == 0);
    assert(f.settled == ORIENT_NORMAL && f.candidate == ORIENT_UNDEFINED);
    t += 250;
    assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0);
    t += 250;
    assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0);
    assert(f.settled == ORIENT_NORMAL && f.candidate == ORIENT_UNDEFINED);

    /* Transient tilt to LEFT_UP lasting only 500 ms before returning to NORMAL must NOT flip. */
    struct accel_vec3 left_sample = { 1024, 0, -100 };
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, left_sample, t) == 0);
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, left_sample, t) == 0); /* candidate LEFT_UP starts */
    assert(f.candidate == ORIENT_LEFT_UP && f.settled == ORIENT_NORMAL);
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, left_sample, t) == 0); /* 250 ms */
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0); /* still 2 left in ring: 500 ms */
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, normal_sample, t) == 0); /* median back to normal -> cancelled */
    assert(f.settled == ORIENT_NORMAL && f.candidate == ORIENT_UNDEFINED);

    /* Sustained rotation to RIGHT_UP settles after 750 ms even with an embedded single-sample spike. */
    struct accel_vec3 right_sample = { -1024, 0, -100 };
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, right_sample, t) == 0);
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, right_sample, t) == 0); /* candidate starts at t */
    assert(f.candidate == ORIENT_RIGHT_UP);
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, spike, t) == 0);        /* spike masked by median3 */
    assert(f.candidate == ORIENT_RIGHT_UP);
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, right_sample, t) == 0); /* 500 ms */
    t += 250; assert(orient_filter_step(&f, id_matrix, sc, right_sample, t) == 1); /* 750 ms -> settled! */
    assert(f.settled == ORIENT_RIGHT_UP);

    puts("PASS 3-sample median rejects single-sample Z/X spikes and settle requires sustained hold");
}

static void test_mount_matrix_parsing_and_order(void)
{
    struct accel_vec3 m[3];

    /* Empty string -> identity. */
    assert(parse_mount_matrix("", m));
    assert(near(m[0].x, 1) && near(m[1].y, 1) && near(m[2].z, 1));

    /* Standard 90-degree mount matrix with spaces. */
    assert(parse_mount_matrix("0, 1, 0; -1, 0, 0; 0, 0, 1", m));
    struct accel_vec3 v = { 100.0, 200.0, 300.0 };
    apply_mount_matrix(m, &v);
    assert(near(v.x, 200.0) && near(v.y, -100.0) && near(v.z, 300.0));

    /* Reject malformed strings and all-zero rows. */
    assert(!parse_mount_matrix("1,0,0;0,1,0", m));             /* missing 3rd row */
    assert(!parse_mount_matrix("1,0,0;0,1,0;0,0,1;0,0,1", m)); /* extra row */
    assert(!parse_mount_matrix("1,0;0,1,0;0,0,1", m));         /* missing column */
    assert(!parse_mount_matrix("1,0,0;0,0,0;0,0,1", m));       /* all-zero axis */
    assert(!parse_mount_matrix("1,foo,0;0,1,0;0,0,1", m));     /* garbage number */

    /* Fixture sysfs + udev lookup order:
     *   udev ACCEL_MOUNT_MATRIX > mount_matrix > in_accel_mount_matrix > in_mount_matrix > identity. */
    char dev[1400], db[1400];
    snprintf(dev, sizeof dev, "%s/iio:device0", fx_iio);
    mkdirs(dev);
    write_attr(dev, "dev", "245:0\n");
    write_attr(dev, "in_accel_x_raw", "0\n");
    write_attr(dev, "in_accel_y_raw", "-1024\n");
    write_attr(dev, "in_accel_z_raw", "0\n");

    /* 5. Fallback to identity when nothing is set. */
    setup_mount_matrix(dev, "iio:device0", m);
    assert(near(m[0].x, 1.0) && near(m[1].y, 1.0) && near(m[2].z, 1.0));

    /* 4. in_mount_matrix */
    write_attr(dev, "in_mount_matrix", "-1, 0, 0; 0, -1, 0; 0, 0, 1\n");
    setup_mount_matrix(dev, "iio:device0", m);
    assert(near(m[0].x, -1.0) && near(m[1].y, -1.0));

    /* 3. in_accel_mount_matrix overrides in_mount_matrix */
    write_attr(dev, "in_accel_mount_matrix", "0, -1, 0; 1, 0, 0; 0, 0, 1\n");
    setup_mount_matrix(dev, "iio:device0", m);
    assert(near(m[0].y, -1.0) && near(m[1].x, 1.0));

    /* 2. mount_matrix overrides in_accel_mount_matrix */
    write_attr(dev, "mount_matrix", "0, 1, 0; -1, 0, 0; 0, 0, 1\n");
    setup_mount_matrix(dev, "iio:device0", m);
    assert(near(m[0].y, 1.0) && near(m[1].x, -1.0));

    /* 1. udev ACCEL_MOUNT_MATRIX overrides all sysfs attributes. */
    snprintf(db, sizeof db, "%s/c245:0", fx_udev);
    write_text(db, "I:12345\nE:ACCEL_MOUNT_MATRIX=0, 0, 1; 0, 1, 0; -1, 0, 0\n");
    setup_mount_matrix(dev, "iio:device0", m);
    assert(near(m[0].z, 1.0) && near(m[2].x, -1.0));

    /* Invalid udev ACCEL_MOUNT_MATRIX falls through cleanly to sysfs mount_matrix. */
    write_text(db, "E:ACCEL_MOUNT_MATRIX=0, 0, 0; 0, 1, 0; 0, 0, 1\n");
    setup_mount_matrix(dev, "iio:device0", m);
    assert(near(m[0].y, 1.0) && near(m[1].x, -1.0));

    /* Clean up udev db file for next test. */
    unlink(db);

    puts("PASS mount-matrix parser, validation and udev/sysfs lookup order");
}

static void test_discovery_and_runtime_conf(void)
{
    /* Put a "base" sensor on iio:device0 and a "display" sensor on iio:device1;
     * discover_accelerometer must skip base and choose display. */
    char dev0[1400], dev1[1400], db0[1400], db1[1400];
    snprintf(dev0, sizeof dev0, "%s/iio:device0", fx_iio);
    snprintf(dev1, sizeof dev1, "%s/iio:device1", fx_iio);
    mkdirs(dev0);
    mkdirs(dev1);
    write_attr(dev0, "dev", "245:0\n");
    write_attr(dev0, "in_accel_x_raw", "0\n");
    write_attr(dev0, "in_accel_y_raw", "0\n");
    write_attr(dev0, "in_accel_z_raw", "1024\n");
    snprintf(db0, sizeof db0, "%s/c245:0", fx_udev);
    write_text(db0, "E:ACCEL_LOCATION=base\n");

    write_attr(dev1, "dev", "245:1\n");
    write_attr(dev1, "in_accel_x_raw", "0\n");
    write_attr(dev1, "in_accel_y_raw", "-1024\n");
    write_attr(dev1, "in_accel_z_raw", "0\n");
    write_attr(dev1, "in_accel_scale", "0.009582\n");
    snprintf(db1, sizeof db1, "%s/c245:1", fx_udev);
    write_text(db1, "E:ACCEL_LOCATION=display\nE:ACCEL_MOUNT_MATRIX=0, 1, 0; 1, 0, 0; 0, 0, 1\n");

    struct accel_device accel;
    assert(discover_accelerometer(&accel) == 1);
    assert(strcmp(accel.name, "iio:device1") == 0);
    assert(near(accel.scale.x, 0.009582) && near(accel.scale.y, 0.009582) && near(accel.scale.z, 0.009582));
    assert(near(accel.matrix[0].y, 1.0) && near(accel.matrix[1].x, 1.0));

    /* Per-axis scale overrides single in_accel_scale. */
    write_attr(dev1, "in_accel_x_scale", "0.01\n");
    write_attr(dev1, "in_accel_y_scale", "0.02\n");
    write_attr(dev1, "in_accel_z_scale", "0.03\n");
    assert(discover_accelerometer(&accel) == 1);
    assert(near(accel.scale.x, 0.01) && near(accel.scale.y, 0.02) && near(accel.scale.z, 0.03));

    /* Runtime conf atomic write and removal for connectors containing '-'. */
    char buf[512];
    /* Removal on an absent file creates nothing. */
    assert(write_runtime_transform("DSI-1", -1) == 0);
    assert(access(fx_runtime, F_OK) != 0);

    assert(write_runtime_transform("DSI-1", 1) == 0);
    assert(read_all(fx_runtime, buf, sizeof buf) > 0 && strcmp(buf, "DSI-1=\"90\"\n") == 0);
    assert(write_runtime_transform("eDP-1", 3) == 0);
    assert(read_all(fx_runtime, buf, sizeof buf) > 0 && strcmp(buf, "DSI-1=\"90\"\neDP-1=\"270\"\n") == 0);
    assert(write_runtime_transform("DSI-1", 0) == 0);
    assert(read_all(fx_runtime, buf, sizeof buf) > 0 && strcmp(buf, "DSI-1=\"normal\"\neDP-1=\"270\"\n") == 0);
    assert(write_runtime_transform("DSI-1", -1) == 0);
    assert(read_all(fx_runtime, buf, sizeof buf) > 0 && strcmp(buf, "eDP-1=\"270\"\n") == 0);

    /* Internal connector discovery via DRM sysfs. */
    char c_hdmi[1400], c_dsi[1400], conn[64];
    snprintf(c_hdmi, sizeof c_hdmi, "%s/card0-HDMI-A-1", fx_drm);
    snprintf(c_dsi, sizeof c_dsi, "%s/card0-DSI-1", fx_drm);
    mkdirs(c_hdmi);
    mkdirs(c_dsi);
    write_attr(c_hdmi, "status", "connected\n");
    write_attr(c_dsi, "status", "connected\n");
    assert(monitor_internal_connected(fx_drm, conn, sizeof conn) == 1 && strcmp(conn, "DSI-1") == 0);

    /* Active policy (RC_CONF is compiled to fixture path; TABLET_STATE is fx_tablet). */
    write_text(RC_CONF, "auto_rotate=\"off\"\n");
    write_text(fx_tablet, "tablet=\"1\"\ncapable=\"1\"\n");
    assert(orientation_policy() == ORIENT_LOCKED);

    write_text(RC_CONF, "auto_rotate=\"on\"\n");
    write_text(fx_tablet, "tablet=\"0\"\ncapable=\"1\"\n");
    assert(orientation_policy() == ORIENT_SAMPLING);

    write_text(RC_CONF, "auto_rotate=\"tablet\"\n");
    write_text(fx_tablet, "tablet=\"0\"\ncapable=\"1\"\n");
    assert(orientation_policy() == ORIENT_WAIT_TABLET);

    write_text(fx_tablet, "tablet=\"1\"\ncapable=\"1\"\n");
    assert(orientation_policy() == ORIENT_SAMPLING);

    /* Default (key absent) behaves as "off" (decoupled from tablet mode). */
    write_text(RC_CONF, "\n");
    assert(orientation_policy() == ORIENT_LOCKED);
    unlink(fx_tablet);
    assert(orientation_policy() == ORIENT_LOCKED);

    /* Rotation lock: turning auto_rotate="off" preserves the locked runtime transform,
     * and monitor_runtime_transform() reads it back so re-enabling seeds the filter without flicker. */
    assert(write_runtime_transform("DSI-1", 1) == 0);
    assert(monitor_runtime_transform("DSI-1") == 1);
    assert(monitor_runtime_transform("eDP-1") == 3);
    assert(monitor_runtime_transform("HDMI-A-1") == -1);
    struct orient_filter filter;
    orient_filter_reset(&filter);
    filter.settled = monitor_runtime_transform("DSI-1");
    assert(filter.settled == ORIENT_LEFT_UP);

    write_text(RC_CONF, "auto_rotate=\"off\"\n");
    assert(orientation_policy() == ORIENT_LOCKED);
    assert(monitor_runtime_transform("DSI-1") == 1);
    /* Exiting tablet mode while policy is "tablet" DOES clear the runtime transform. */
    write_text(RC_CONF, "auto_rotate=\"tablet\"\n");
    assert(orientation_policy() == ORIENT_WAIT_TABLET);
    assert(write_runtime_transform("DSI-1", -1) == 0);
    assert(monitor_runtime_transform("DSI-1") == -1);

    /* Parser edge cases via shared monitor_runtime_transform(): quoted, unquoted,
     * trailing comments, malformed/unterminated quotes, and unknown values. */
    write_text(fx_runtime,
               "# comment\n"
               "  DSI-1=\"180\" # trailing\n"
               "eDP-1=270 # unquoted\n"
               "DP-1=\"90\" trailing_junk\n"
               "DP-2=\"unterminated\n"
               "DP-3=\"bogus\"\n");
    assert(monitor_runtime_transform("DSI-1") == 2);
    assert(monitor_runtime_transform("eDP-1") == 3);
    assert(monitor_runtime_transform("DP-1") == -1);
    assert(monitor_runtime_transform("DP-2") == -1);
    assert(monitor_runtime_transform("DP-3") == -1);

    puts("PASS accelerometer discovery, location/scale lookup, runtime conf writes and active policy");
}

/* The runtime rotation within a time, or what it is at its end. */
static int transform_within(int want, int ms)
{
    int got = monitor_runtime_transform("DSI-1");
    for (; got != want && ms > 0; ms -= 50, got = monitor_runtime_transform("DSI-1"))
        nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
    return got;
}

static void udev_event(const char *subsystem)
{
    char msg[64] = "libudev";
    int n = 8 + snprintf(msg + 8, sizeof msg - 8, "SUBSYSTEM=%s", subsystem) + 1;
    assert(send(fx_events[0], msg, (size_t)n, 0) == n);
}

/* A tablet whose sensor has its Y axis up in the casing and whose panel is
 * mounted left side up. At the start of the system the service runs before udev
 * has described the sensor: it waits for udev's event of it, however long. */
static void test_service_follows_udev(void)
{
    char dev[1400], db[1400];
    snprintf(dev, sizeof dev, "%s/iio:device1", fx_iio);
    snprintf(db, sizeof db, "%s/c245:1", fx_udev);
    unlink(db);
    unlink(fx_runtime);
    write_attr(dev, "in_accel_x_raw", "0\n");
    write_attr(dev, "in_accel_y_raw", "1024\n");
    write_attr(dev, "in_accel_z_raw", "0\n");
    write_text(RC_CONF, "auto_rotate=\"tablet\"\n");
    write_text(fx_tablet, "tablet=\"1\"\ncapable=\"1\"\n");
    assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fx_events) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) _exit(orientation_main());

    udev_event("iio"); /* of another device: no record of this one yet */
    assert(transform_within(-2, 1500) == -1);
    write_text(db, "I:7394308\nE:ACCEL_MOUNT_MATRIX=0, 1, 0; -1, 0, 0; 0, 0, -1\n");
    assert(transform_within(-2, 1500) == -1); /* it does not look by itself: udev says when */
    udev_event("iio");
    assert(transform_within(ORIENT_LEFT_UP, 4000) == ORIENT_LEFT_UP);
    write_attr(dev, "in_accel_x_raw", "1024\n"); /* a quarter turn to the left */
    write_attr(dev, "in_accel_y_raw", "0\n");
    assert(transform_within(ORIENT_NORMAL, 4000) == ORIENT_NORMAL);

    /* Out of tablet mode and into it again: the record is there, and read anew. */
    write_text(fx_tablet, "tablet=\"0\"\ncapable=\"1\"\n");
    assert(transform_within(-1, 2000) == -1);
    write_text(db, "I:7394308\nE:ACCEL_MOUNT_MATRIX=-1, 0, 0; 0, -1, 0; 0, 0, -1\n");
    write_text(fx_tablet, "tablet=\"1\"\ncapable=\"1\"\n");
    assert(transform_within(ORIENT_RIGHT_UP, 4000) == ORIENT_RIGHT_UP);

    int status;
    assert(kill(pid, SIGTERM) == 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    puts("PASS the service turns nothing until udev says it has described the sensor, and reads the record each time turning starts");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    snprintf(fx_root, sizeof fx_root, "%s", argv[1]);
    assert(fx_root[0] == '/');
    mkdirs(fx_root);
    snprintf(fx_iio, sizeof fx_iio, "%s/iio", fx_root);
    snprintf(fx_udev, sizeof fx_udev, "%s/udev", fx_root);
    snprintf(fx_drm, sizeof fx_drm, "%s/drm", fx_root);
    snprintf(fx_rc_dir, sizeof fx_rc_dir, "%s/etc", fx_root);
    snprintf(fx_run_dir, sizeof fx_run_dir, "%s/run", fx_root);
    snprintf(fx_runtime, sizeof fx_runtime, "%s/run/monitor-runtime", fx_root);
    snprintf(fx_tablet, sizeof fx_tablet, "%s/run/tablet", fx_root);
    mkdirs(fx_iio);
    mkdirs(fx_udev);
    mkdirs(fx_drm);
    mkdirs(fx_rc_dir);
    mkdirs(fx_run_dir);
    write_text(RC_CONF, "\n");

    test_orientation_math();
    test_filter_and_settle();
    test_mount_matrix_parsing_and_order();
    test_discovery_and_runtime_conf();
    test_service_follows_udev();
    return 0;
}
