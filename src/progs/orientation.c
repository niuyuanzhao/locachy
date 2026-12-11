/*
 * orientation (/usr/local/lib/locachy/orientation, service_orientation):
 * turns the computer's own screen with its accelerometer by writing
 * CONNECTOR="normal"|"90"|"180"|"270" into MONITOR_RUNTIME_CONF through
 * conf_transaction.
 *
 * iio-sensor-proxy is not used because it requires polkit only to authorise
 * a root client; instead, its orientation classifier, mount-matrix lookup
 * and location/scale selection are ported here with citations (GPL-3.0
 * upstream reference: https://gitlab.freedesktop.org/hadess/iio-sensor-proxy,
 * src/orientation.c, src/accel-mount-matrix.c, src/accel-attributes.c, and
 * systemd's hwdb.d/60-sensor.hwdb).
 *
 * Additions for noisy accelerometers that emit single-sample axis spikes:
 *  - componentwise median of the last 3 raw samples before matrix/angle math
 *  - settle hold (~0.75 s) so brief tilts do not flip the screen
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "config.h"
#include "file-io.h"
#include "monitor-layout.h"
#include "monitor-profile.h"

/* Overridable roots for unit tests. */
#ifndef ORIENTATION_IIO_DIR
#define ORIENTATION_IIO_DIR "/sys/bus/iio/devices"
#endif
#ifndef ORIENTATION_UDEV_DATA_DIR
#define ORIENTATION_UDEV_DATA_DIR "/run/udev/data"
#endif
#ifndef ORIENTATION_DRM_SYSFS
#define ORIENTATION_DRM_SYSFS "/sys/class/drm"
#endif
#ifndef ORIENTATION_RUNTIME_CONF
#define ORIENTATION_RUNTIME_CONF MONITOR_RUNTIME_CONF
#endif
#ifndef ORIENTATION_TABLET_STATE
#define ORIENTATION_TABLET_STATE TABLET_STATE
#endif
#ifndef ORIENTATION_RC_DIR
#define ORIENTATION_RC_DIR "/etc/locachy"
#endif
#ifndef ORIENTATION_RUN_DIR
#define ORIENTATION_RUN_DIR "/run/locachy"
#endif

/* Sampling and settle parameters. */
#define ORIENTATION_SAMPLE_MS 250
#define ORIENTATION_SETTLE_MS 750

/*
 * Orientation classifier ported from iio-sensor-proxy src/orientation.c
 * (Copyright (c) 2011, 2014 Bastien Nocera; orientation_calc from Nokia's
 * sensorfw 2009-2010):
 *   RADIANS_TO_DEGREES = 180.0 / M_PI
 *   SAME_AXIS_LIMIT    = 5
 *   THRESHOLD_LANDSCAPE = 35
 *   THRESHOLD_PORTRAIT  = 35
 *   SCALE(a) = (int)((double)in_a * scale_a * 256.0 / 9.81)
 */
#define ORIENT_RAD_TO_DEG (180.0 / 3.14159265358979323846)
#define ORIENT_SAME_AXIS_LIMIT 5
#define ORIENT_THRESHOLD_LANDSCAPE 35
#define ORIENT_THRESHOLD_PORTRAIT 35

enum orient_up {
    ORIENT_UNDEFINED = 0,
    ORIENT_NORMAL,
    ORIENT_BOTTOM_UP,
    ORIENT_LEFT_UP,
    ORIENT_RIGHT_UP,
};

enum accel_location {
    ACCEL_LOC_DISPLAY = 0,
    ACCEL_LOC_BASE = 1,
};

struct accel_vec3 {
    double x, y, z;
};

struct accel_device {
    char path[PATH_MAX];
    char name[64];
    enum accel_location location;
    struct accel_vec3 matrix[3];
    struct accel_vec3 scale;
};

static const struct accel_vec3 id_matrix[3] = {
    { 1.0, 0.0, 0.0 },
    { 0.0, 1.0, 0.0 },
    { 0.0, 0.0, 1.0 },
};

/*
 * Map iio-sensor-proxy orientation to wl_output transform 0..3.
 * Per systemd hwdb.d/60-sensor.hwdb, ACCEL_MOUNT_MATRIX aligns the sensor's
 * x/y axes to the display's native axes (not the casing), so the panel's
 * built-in orientation is NOT added here:
 *   normal    -> 0 ("normal")
 *   left-up   -> 1 ("90")
 *   bottom-up -> 2 ("180")
 *   right-up  -> 3 ("270")
 */
static int orient_to_transform(enum orient_up o)
{
    static const int8_t map[] = {
        [ORIENT_UNDEFINED] = -1,
        [ORIENT_NORMAL]    = 0,
        [ORIENT_BOTTOM_UP] = 2,
        [ORIENT_LEFT_UP]   = 1,
        [ORIENT_RIGHT_UP]  = 3,
    };
    return (unsigned)o < sizeof map / sizeof map[0] ? map[o] : -1;
}

static enum orient_up transform_to_orient(int transform)
{
    static const enum orient_up map[4] = {
        [0] = ORIENT_NORMAL,
        [1] = ORIENT_LEFT_UP,
        [2] = ORIENT_BOTTOM_UP,
        [3] = ORIENT_RIGHT_UP,
    };
    return transform >= 0 && transform < 4 ? map[transform] : ORIENT_UNDEFINED;
}

/*
 * Ported from iio-sensor-proxy src/orientation.c::orientation_calc().
 * Keeps prev when both portrait and landscape angles exceed 35 deg (common
 * border), when neither exceeds 35 deg (e.g. lying flat), or under the
 * SAME_AXIS_LIMIT guard.
 */
static enum orient_up orientation_calc(enum orient_up prev,
                                       double in_x, double in_y, double in_z,
                                       struct accel_vec3 scale)
{
    int x = (int)(in_x * scale.x * 256.0 / 9.81);
    int y = (int)(in_y * scale.y * 256.0 / 9.81);
    int z = (int)(in_z * scale.z * 256.0 / 9.81);
    enum orient_up ret = prev;

    /* Portrait rotation angle around the display X axis (degrees). */
    int portrait_rotation = (int)round(atan2((double)x, sqrt((double)y * y + (double)z * z)) * ORIENT_RAD_TO_DEG);
    /* Landscape rotation angle around the display Y axis (degrees). */
    int landscape_rotation = (int)round(atan2((double)y, sqrt((double)x * x + (double)z * z)) * ORIENT_RAD_TO_DEG);

    /* Do not change orientation on the common border of both thresholds. */
    if (abs(portrait_rotation) > ORIENT_THRESHOLD_PORTRAIT &&
        abs(landscape_rotation) > ORIENT_THRESHOLD_LANDSCAPE)
        return prev;

    if (abs(portrait_rotation) > ORIENT_THRESHOLD_PORTRAIT) {
        ret = (portrait_rotation > 0) ? ORIENT_LEFT_UP : ORIENT_RIGHT_UP;
        if ((prev == ORIENT_LEFT_UP || prev == ORIENT_RIGHT_UP) &&
            abs(portrait_rotation) < ORIENT_SAME_AXIS_LIMIT)
            ret = prev;
    } else if (abs(landscape_rotation) > ORIENT_THRESHOLD_LANDSCAPE) {
        ret = (landscape_rotation > 0) ? ORIENT_BOTTOM_UP : ORIENT_NORMAL;
        if ((prev == ORIENT_BOTTOM_UP || prev == ORIENT_NORMAL) &&
            abs(landscape_rotation) < ORIENT_SAME_AXIS_LIMIT)
            ret = prev;
    }
    return ret;
}

/*
 * Mount matrix parsing and application ported from iio-sensor-proxy
 * src/accel-mount-matrix.c (parse_mount_matrix, apply_mount_matrix).
 * Format: "a, b, c; d, e, f; g, h, i" (kernel IIO industrialio-core.c format).
 * Empty string yields the identity matrix. Rejects rows that are all zero or
 * malformed tokens.
 */
static int parse_double_token(const char *s, double *out)
{
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return 0;
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (end == s || errno == ERANGE || !isfinite(v)) return 0;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0') return 0;
    *out = v;
    return 1;
}

static int parse_mount_matrix(const char *mtx, struct accel_vec3 out[3])
{
    if (!mtx || !*mtx) {
        memcpy(out, id_matrix, sizeof id_matrix);
        return 1;
    }
    char copy[256];
    if (strlen(mtx) >= sizeof copy) return 0;
    strcpy(copy, mtx);

    struct accel_vec3 parsed[3];
    char *p = copy;
    for (int i = 0; i < 3; i++) {
        char *semi = strchr(p, ';');
        if ((i < 2) != (semi != NULL)) return 0;
        if (semi) *semi = '\0';

        double vals[3];
        char *rp = p;
        for (int j = 0; j < 3; j++) {
            char *comma = strchr(rp, ',');
            if ((j < 2) != (comma != NULL)) return 0;
            if (comma) *comma = '\0';
            if (!parse_double_token(rp, &vals[j])) return 0;
            if (comma) rp = comma + 1;
        }
        if (vals[0] == 0.0 && vals[1] == 0.0 && vals[2] == 0.0) return 0;
        parsed[i] = (struct accel_vec3){ vals[0], vals[1], vals[2] };
        if (semi) p = semi + 1;
    }
    memcpy(out, parsed, sizeof parsed);
    return 1;
}

static void apply_mount_matrix(const struct accel_vec3 m[3], struct accel_vec3 *v)
{
    *v = (struct accel_vec3){
        v->x * m[0].x + v->y * m[0].y + v->z * m[0].z,
        v->x * m[1].x + v->y * m[1].y + v->z * m[1].z,
        v->x * m[2].x + v->y * m[2].y + v->z * m[2].z,
    };
}

/*
 * Read a property from systemd-udevd's runtime database (/run/udev/data/cM:N
 * or +iio:iio:deviceN). Each property line is "E:KEY=VALUE".
 * Returns 1 if found, 0 if absent/unreadable.
 */
static int read_udev_property(const char *dev_path, const char *dev_name, const char *key,
                              char *out, size_t size)
{
    size_t klen = strlen(key);
    for (int pass = 0; pass < 2; pass++) {
        char db[PATH_MAX];
        if (pass == 0) {
            char devnum[32];
            unsigned maj = 0, min = 0;
            char tail = 0;
            if (base_read_attr(dev_path, NULL, "dev", devnum, sizeof devnum) != 0 ||
                sscanf(devnum, "%u:%u%c", &maj, &min, &tail) != 2 ||
                snprintf(db, sizeof db, "%s/c%u:%u", ORIENTATION_UDEV_DATA_DIR, maj, min) >= (int)sizeof db)
                continue;
        } else if (!dev_name || !*dev_name ||
                   snprintf(db, sizeof db, "%s/+iio:%s", ORIENTATION_UDEV_DATA_DIR, dev_name) >= (int)sizeof db) {
            continue;
        }
        FILE *f = fopen(db, "re");
        if (!f) continue;
        char line[512];
        int found = 0;
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "E:", 2) != 0 || strncmp(line + 2, key, klen) != 0 || line[2 + klen] != '=')
                continue;
            char *val = line + 2 + klen + 1;
            val[strcspn(val, "\r\n")] = '\0';
            base_copy_z(out, size, val);
            found = 1;
        }
        fclose(f);
        if (found) return 1;
    }
    return 0;
}

/*
 * Mount-matrix lookup order ported from iio-sensor-proxy
 * src/accel-mount-matrix.c::setup_mount_matrix():
 *   1. udev property ACCEL_MOUNT_MATRIX
 *   2. sysfs mount_matrix
 *   3. sysfs in_accel_mount_matrix
 *   4. sysfs in_mount_matrix
 *   5. identity matrix
 */
static void setup_mount_matrix(const char *dev_path, const char *dev_name, struct accel_vec3 out[3])
{
    char buf[256];
    if (read_udev_property(dev_path, dev_name, "ACCEL_MOUNT_MATRIX", buf, sizeof buf)) {
        if (parse_mount_matrix(buf, out)) return;
        fprintf(stderr, "orientation: %s: ignoring invalid udev ACCEL_MOUNT_MATRIX '%s'\n", dev_name, buf);
    }
    static const char *const attrs[] = { "mount_matrix", "in_accel_mount_matrix", "in_mount_matrix" };
    for (size_t i = 0; i < sizeof attrs / sizeof attrs[0]; i++) {
        if (base_read_attr(dev_path, NULL, attrs[i], buf, sizeof buf) == 0) {
            if (parse_mount_matrix(buf, out)) return;
            fprintf(stderr, "orientation: %s: ignoring invalid sysfs %s '%s'\n", dev_name, attrs[i], buf);
        }
    }
    memcpy(out, id_matrix, sizeof id_matrix);
}

static int read_accel_raw(const char *dev_path, struct accel_vec3 *out)
{
    static const char *const attrs[3] = { "in_accel_x_raw", "in_accel_y_raw", "in_accel_z_raw" };
    long long r[3];
    for (int i = 0; i < 3; i++) {
        if (base_read_attr_ll(dev_path, NULL, attrs[i], &r[i]) < 0) return -1;
    }
    if (out) *out = (struct accel_vec3){ (double)r[0], (double)r[1], (double)r[2] };
    return 0;
}

/*
 * Discover an IIO accelerometer under ORIENTATION_IIO_DIR with
 * in_accel_{x,y,z}_raw. Location lookup (iio-sensor-proxy accel-attributes.c:
 * udev ACCEL_LOCATION -> sysfs label -> sysfs location -> display) skips "base"
 * sensors; among display sensors, chooses the lowest lexicographical name.
 * Scale lookup: in_accel_{x,y,z}_scale -> in_accel_scale -> scale -> 1.0.
 * Returns 1 if found, 0 otherwise.
 */
static int discover_accelerometer(struct accel_device *out)
{
    DIR *d = opendir(ORIENTATION_IIO_DIR);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    struct accel_device best;
    memset(&best, 0, sizeof best);

    static const struct { const char *key; int is_udev, is_label; } loc_src[3] = {
        { "ACCEL_LOCATION", 1, 0 },
        { "label",          0, 1 },
        { "location",       0, 0 },
    };

    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "iio:device", 10) != 0) continue;
        char path[PATH_MAX];
        if (base_path_join(path, sizeof path, ORIENTATION_IIO_DIR, e->d_name) < 0) continue;
        if (read_accel_raw(path, NULL) < 0) continue;

        enum accel_location loc = ACCEL_LOC_DISPLAY;
        char buf[64];
        for (int i = 0; i < 3; i++) {
            int ok = loc_src[i].is_udev
                ? read_udev_property(path, e->d_name, loc_src[i].key, buf, sizeof buf)
                : (base_read_attr(path, NULL, loc_src[i].key, buf, sizeof buf) == 0);
            if (!ok) continue;
            if (loc_src[i].is_label) {
                if (!strcmp(buf, "accel-display")) { loc = ACCEL_LOC_DISPLAY; break; }
                if (!strcmp(buf, "accel-base")) { loc = ACCEL_LOC_BASE; break; }
            } else {
                if (!buf[0] || !strcmp(buf, "display") || !strcmp(buf, "lid")) { loc = ACCEL_LOC_DISPLAY; break; }
                if (!strcmp(buf, "base")) { loc = ACCEL_LOC_BASE; break; }
                fprintf(stderr, "orientation: %s: ignoring invalid %s %s '%s'\n",
                        e->d_name, loc_src[i].is_udev ? "udev" : "sysfs", loc_src[i].key, buf);
            }
        }
        if (loc == ACCEL_LOC_BASE) continue;
        if (!found || strcmp(e->d_name, best.name) < 0) {
            memset(&best, 0, sizeof best);
            base_copy_z(best.path, sizeof best.path, path);
            base_copy_z(best.name, sizeof best.name, e->d_name);
            best.location = loc;
            found = 1;
        }
    }
    closedir(d);
    if (!found) return 0;

    setup_mount_matrix(best.path, best.name, best.matrix);

    static const char *const axis_scales[3] = { "in_accel_x_scale", "in_accel_y_scale", "in_accel_z_scale" };
    static const char *const single_scales[2] = { "in_accel_scale", "scale" };
    double sc[3] = { 1.0, 1.0, 1.0 }, s = 0.0;
    char sbuf[64];
    int all_axes = 1;
    for (int i = 0; i < 3; i++) {
        if (base_read_attr(best.path, NULL, axis_scales[i], sbuf, sizeof sbuf) < 0 ||
            !parse_double_token(sbuf, &sc[i]) || sc[i] == 0.0) {
            all_axes = 0;
            break;
        }
    }
    if (!all_axes) {
        sc[0] = sc[1] = sc[2] = 1.0;
        for (int i = 0; i < 2; i++) {
            if (base_read_attr(best.path, NULL, single_scales[i], sbuf, sizeof sbuf) == 0 &&
                parse_double_token(sbuf, &s) && s != 0.0) {
                sc[0] = sc[1] = sc[2] = s;
                break;
            }
        }
    }
    best.scale = (struct accel_vec3){ sc[0], sc[1], sc[2] };
    *out = best;
    return 1;
}

/*
 * 3-sample componentwise median filter + settle state machine.
 * Single-sample axis spikes are rejected by the median
 * before matrix/angle evaluation; a new classified orientation is adopted
 * only once it holds continuously for settle_ms.
 */
struct orient_filter {
    struct accel_vec3 ring[3];
    int count;
    int pos;
    enum orient_up settled;
    enum orient_up candidate;
    int64_t candidate_since_ms;
    int settle_ms;
};

static void orient_filter_reset(struct orient_filter *f, int settle_ms)
{
    memset(f, 0, sizeof *f);
    f->settled = ORIENT_UNDEFINED;
    f->candidate = ORIENT_UNDEFINED;
    f->settle_ms = settle_ms > 0 ? settle_ms : ORIENTATION_SETTLE_MS;
}

/*
 * Feed one raw sample at monotonic timestamp now_ms.
 * Applies the 3-sample median (once 3 samples have arrived; holds until 3
 * samples are available so a spike on sample 1-2 cannot jump), applies the
 * mount matrix, runs orientation_calc, and applies the settle hold.
 * Returns 1 if f->settled changed, 0 otherwise.
 */
static int orient_filter_step(struct orient_filter *f, const struct accel_vec3 m[3],
                              struct accel_vec3 scale, struct accel_vec3 raw, int64_t now_ms)
{
    f->ring[f->pos] = raw;
    f->pos = (f->pos + 1) % 3;
    if (f->count < 3) f->count++;
    if (f->count < 3) return 0;

    const double cols[3][3] = {
        { f->ring[0].x, f->ring[1].x, f->ring[2].x },
        { f->ring[0].y, f->ring[1].y, f->ring[2].y },
        { f->ring[0].z, f->ring[1].z, f->ring[2].z },
    };
    double med[3];
    for (int i = 0; i < 3; i++) {
        double a = cols[i][0], b = cols[i][1], c = cols[i][2], t;
        if (a > b) { t = a; a = b; b = t; }
        if (b > c) { t = b; b = c; c = t; }
        if (a > b) { t = a; a = b; b = t; }
        med[i] = b;
    }
    struct accel_vec3 v = { med[0], med[1], med[2] };
    apply_mount_matrix(m, &v);

    enum orient_up next = orientation_calc(f->settled, v.x, v.y, v.z, scale);
    if (next == ORIENT_UNDEFINED || next == f->settled) {
        f->candidate = ORIENT_UNDEFINED;
        f->candidate_since_ms = 0;
        return 0;
    }
    if (next != f->candidate) {
        f->candidate = next;
        f->candidate_since_ms = now_ms;
        return 0;
    }
    if (now_ms - f->candidate_since_ms < f->settle_ms)
        return 0;

    f->settled = next;
    f->candidate = ORIENT_UNDEFINED;
    f->candidate_since_ms = 0;
    return 1;
}

/* Internal connector discovery: uses monitor_internal (honors rc.conf internal_screen). */
struct internal_pick {
    char name[64];
    int found;
};

static int pick_internal(const char *entry, const char *name, void *arg)
{
    (void)entry;
    struct internal_pick *p = arg;
    if (!monitor_internal(name)) return 0;
    if (!p->found || strcmp(name, p->name) < 0) {
        base_copy_z(p->name, sizeof p->name, name);
        p->found = 1;
    }
    return 0;
}

static int find_internal_connector(char *out, size_t size)
{
    struct internal_pick pick = { { 0 }, 0 };
    drm_connected_each(ORIENTATION_DRM_SYSFS, NULL, pick_internal, &pick);
    if (!pick.found) return 0;
    base_copy_z(out, size, pick.name);
    return 1;
}

/*
 * Atomic update of MONITOR_RUNTIME_CONF through conf_transaction (same
 * lock/fsync/rename protocol as conf_update; accepts connector names with '-'
 * such as "eDP-1" or "DSI-1").
 * Setting value == NULL removes connector's line (creating nothing if the file
 * does not exist).
 */
struct runtime_change {
    const char *connector;
    const char *value;
};

static int runtime_conf_transform(const char *original, size_t length, int exists,
                                  char **replacement, size_t *replacement_length, void *arg)
{
    const struct runtime_change *chg = arg;
    size_t clen = strlen(chg->connector);
    size_t vlen = chg->value ? strlen(chg->value) : 0;
    if (!exists && !chg->value) return 1;

    struct conf_buf out = { 0 };
    int replaced = 0;
    for (size_t at = 0; at < length;) {
        size_t end = at;
        while (end < length && original[end] != '\n') end++;
        size_t line_end = end < length ? end + 1 : end;
        size_t s = at;
        while (s < end && (original[s] == ' ' || original[s] == '\t')) s++;
        int match = (size_t)(end - s) > clen &&
                    memcmp(original + s, chg->connector, clen) == 0 &&
                    original[s + clen] == '=';
        if (!match) {
            if (conf_buf_add(&out, original + at, line_end - at) < 0) goto fail;
        } else if (!replaced) {
            replaced = 1;
            if (chg->value &&
                (conf_buf_add(&out, chg->connector, clen) < 0 ||
                 conf_buf_add(&out, "=\"", 2) < 0 ||
                 conf_buf_add(&out, chg->value, vlen) < 0 ||
                 conf_buf_add(&out, "\"\n", 2) < 0))
                goto fail;
        }
        at = line_end;
    }
    if (!replaced && chg->value) {
        if ((out.len > 0 && out.data[out.len - 1] != '\n' && conf_buf_add(&out, "\n", 1) < 0) ||
            conf_buf_add(&out, chg->connector, clen) < 0 ||
            conf_buf_add(&out, "=\"", 2) < 0 ||
            conf_buf_add(&out, chg->value, vlen) < 0 ||
            conf_buf_add(&out, "\"\n", 2) < 0)
            goto fail;
    }
    if ((!exists && out.len == 0) ||
        (exists && out.len == length && (length == 0 || memcmp(out.data, original, length) == 0))) {
        free(out.data);
        return 1;
    }
    *replacement = out.data;
    *replacement_length = out.len;
    return 0;
fail:
    free(out.data);
    return -1;
}

static int write_runtime_transform(const char *connector, int transform)
{
    if (!connector || !*connector) return -1;
    const char *val = monitor_transform_name(transform);
    if (val) (void)base_mkdir_p(ORIENTATION_RUN_DIR, 0755);
    struct runtime_change chg = { connector, val };
    if (conf_transaction(ORIENTATION_RUNTIME_CONF, runtime_conf_transform, &chg) < 0) {
        fprintf(stderr, "orientation: cannot update %s for %s: %s\n",
                ORIENTATION_RUNTIME_CONF, connector, strerror(errno));
        return -1;
    }
    return 0;
}

enum orient_policy { ORIENT_OFF = 0, ORIENT_TABLET = 1, ORIENT_ON = 2 };

/*
 * Policy from rc.conf auto_rotate:
 *   "on"                     -> ORIENT_ON
 *   "tablet"                 -> ORIENT_TABLET
 *   "off" or absent / empty  -> ORIENT_OFF (rotation lock: keep current angle)
 */
static enum orient_policy orientation_policy(void)
{
    char mode[32] = "";
    if (!rc_get("auto_rotate", mode, sizeof mode) || !mode[0]) return ORIENT_OFF;
    if (!strcmp(mode, "on")) return ORIENT_ON;
    if (!strcmp(mode, "off")) return ORIENT_OFF;
    if (!strcmp(mode, "tablet")) return ORIENT_TABLET;
    return ORIENT_OFF;
}

static int orientation_should_clear_on_stop(enum orient_policy pol)
{
    return pol != ORIENT_OFF;
}

/*
 * Active policy:
 *   auto_rotate == "on"                       -> active
 *   auto_rotate == "tablet" and tablet=="1"   -> active
 *   auto_rotate == "off" (default, or other)  -> inactive
 */
static int orientation_should_be_active(void)
{
    enum orient_policy pol = orientation_policy();
    if (pol == ORIENT_ON) return 1;
    if (pol != ORIENT_TABLET) return 0;

    int tablet = 0;
    return base_tablet_state(ORIENTATION_TABLET_STATE, NULL, &tablet) == 0 && tablet;
}

struct watch_state {
    int changed;
};

static void on_watch_event(const struct inotify_event *ev, void *arg)
{
    struct watch_state *w = arg;
    if (ev->mask & (IN_Q_OVERFLOW | IN_IGNORED)) {
        w->changed = 1;
        return;
    }
    if (!ev->len) return;
    const char *rc_base = strrchr(RC_CONF, '/');
    const char *tab_base = strrchr(ORIENTATION_TABLET_STATE, '/');
    if (!strcmp(ev->name, rc_base ? rc_base + 1 : RC_CONF) ||
        !strcmp(ev->name, tab_base ? tab_base + 1 : ORIENTATION_TABLET_STATE))
        w->changed = 1;
}

static volatile sig_atomic_t stop;

static void on_term(int sig)
{
    (void)sig;
    stop = 1;
}

int main(void)
{
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    (void)base_mkdir_p(ORIENTATION_RUN_DIR, 0755);

    const struct base_watch_spec specs[] = {
        { ORIENTATION_RC_DIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE },
        { ORIENTATION_RUN_DIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE },
    };
    int watch = base_inotify_open(specs, 2, NULL);
    if (watch < 0) {
        fprintf(stderr, "orientation: cannot watch %s and %s: %s\n",
                ORIENTATION_RC_DIR, ORIENTATION_RUN_DIR, strerror(errno));
        watch = base_inotify_open(specs, 1, NULL);
        if (watch < 0) {
            fprintf(stderr, "orientation: cannot watch %s: %s\n",
                    ORIENTATION_RC_DIR, strerror(errno));
        }
    }

    struct accel_device accel;
    int has_accel = discover_accelerometer(&accel);
    char connector[64] = "";
    int active = 0;
    int applied_transform = -1;
    struct orient_filter filter;
    orient_filter_reset(&filter, ORIENTATION_SETTLE_MS);

    int check_policy = 1;
    int64_t next_sample_ms = 0;

    /* Never exit on absence of an accelerometer (process 1 restarts exited
     * services): when inactive or without a sensor, timeout_ms stays -1 so
     * poll() blocks with zero wakeups until rc.conf or TABLET_STATE changes
     * (process 1 writes TABLET_STATE when a late-loaded sensor appears). */
    while (!stop) {
        if (check_policy) {
            check_policy = 0;
            enum orient_policy pol = orientation_policy();
            int want = orientation_should_be_active();
            if (want && !has_accel) has_accel = discover_accelerometer(&accel);
            if (want && has_accel && !active) {
                if (!find_internal_connector(connector, sizeof connector)) {
                    fprintf(stderr, "orientation: no connected internal screen found under %s\n",
                            ORIENTATION_DRM_SYSFS);
                } else {
                    active = 1;
                    applied_transform = monitor_runtime_transform(connector);
                    orient_filter_reset(&filter, ORIENTATION_SETTLE_MS);
                    filter.settled = transform_to_orient(applied_transform);
                    next_sample_ms = base_monotonic_ms();
                }
            } else if (!want) {
                int clear = orientation_should_clear_on_stop(pol) &&
                            (active ? (connector[0] != '\0') : find_internal_connector(connector, sizeof connector));
                if (active) {
                    active = 0;
                    orient_filter_reset(&filter, ORIENTATION_SETTLE_MS);
                }
                if (clear) {
                    write_runtime_transform(connector, -1);
                    applied_transform = -1;
                }
            }
        }

        if (active) {
            int64_t now = base_monotonic_ms();
            if (now >= next_sample_ms) {
                struct accel_vec3 raw;
                if (read_accel_raw(accel.path, &raw) < 0) {
                    fprintf(stderr, "orientation: %s: cannot read accelerometer: %s\n",
                            accel.name, strerror(errno));
                } else if (orient_filter_step(&filter, accel.matrix, accel.scale, raw, now)) {
                    int t = orient_to_transform(filter.settled);
                    if (t >= 0 && t != applied_transform) {
                        char cur_conn[64];
                        if (find_internal_connector(cur_conn, sizeof cur_conn)) {
                            if (connector[0] && strcmp(connector, cur_conn) != 0 && applied_transform >= 0)
                                write_runtime_transform(connector, -1);
                            base_copy_z(connector, sizeof connector, cur_conn);
                        }
                        if (connector[0] && write_runtime_transform(connector, t) == 0)
                            applied_transform = t;
                    }
                }
                next_sample_ms = now + ORIENTATION_SAMPLE_MS;
            }
        }

        int timeout_ms = -1;
        if (active) {
            int64_t left = next_sample_ms - base_monotonic_ms();
            timeout_ms = left > 0 ? (int)left : 0;
        }

        if (watch >= 0) {
            struct pollfd p = { .fd = watch, .events = POLLIN };
            int r = poll(&p, 1, timeout_ms);
            if (r < 0) {
                if (errno == EINTR) continue;
                fprintf(stderr, "orientation: poll failed: %s\n", strerror(errno));
                break;
            }
            if (r > 0 && (p.revents & POLLIN)) {
                struct watch_state ws = { 0 };
                if (base_inotify_drain(watch, 8, on_watch_event, &ws) < 0)
                    fprintf(stderr, "orientation: inotify read error: %s\n", strerror(errno));
                if (ws.changed) check_policy = 1;
            }
        } else {
            if (timeout_ms < 0) pause();
            else usleep((useconds_t)timeout_ms * 1000u);
        }
    }

    if (applied_transform >= 0 && connector[0] && orientation_should_clear_on_stop(orientation_policy()))
        write_runtime_transform(connector, -1);
    if (watch >= 0) close(watch);
    return 0;
}
