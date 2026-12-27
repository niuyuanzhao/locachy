/*
 * battery-history: persistent battery history & handoff service (service_battery).
 *
 * Tracks physical battery packs by identity (vendor_model_serial) across
 * /sys/class/power_supply slots, detects hot-swaps on AC, cold-swaps across
 * hibernate/poweroff, and dual-battery discharge handoffs, re-applies saved
 * charge thresholds from rc.conf whenever a pack is inserted or swapped in,
 * runs opt-in ML adaptive charging (ChromiumOS ChargeHistory +
 * AdaptiveChargingController + TFLite inference, failing closed to manual or
 * saved baseline limits on every error), and records history curves in
 * /var/lib/locachy/battery/ (shown for 7 days; removed packs are never
 * deleted automatically).
 *
 * Run "battery-history --once" to process transitions and record one snapshot.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "battery-controller.h"
#include "battery-history.h"
#include "battery-model-pins.h"
#include "battery-tflite.h"
#include "file-io.h"

#define BAT_FLUSH_INTERVAL_SEC 600    /* flush buffered .tsv samples every 10 min */
#define BAT_STATIC_REFRESH_SEC 1800   /* re-read static EC attrs every 30 min */
#define BAT_BUF_MAX 16                /* pending RAM samples per tracked pack */
#define BAT_POLL_ACTIVE_MS 60000      /* 60 s while charging/discharging */
#define BAT_POLL_SW_NEAR_CAP_MS 15000 /* Approaching a cap, verifying a hold, or retrying a release. */
#define BAT_POLL_IDLE_AC_MS 300000    /* 5 min when AC online & all packs Full/Not charging */

enum { UNLINK_REL = 1, UNLINK_ALLOW_ENOENT = 2, UNLINK_SYNC_DIR = 4, UNLINK_WARN = 8 };

/* Unlink a history file (relative name when UNLINK_REL, else full path) and
 * optionally fsync the history directory for durability. */
static int unlink_history(const char *target, int flags)
{
    char buf[560];
    if (flags & UNLINK_REL) {
        if (bat_path(buf, sizeof buf, "%s/%s", bat_history_dir(), target) != 0) return -1;
        target = buf;
    }
    if (unlink(target) != 0 && (!(flags & UNLINK_ALLOW_ENOENT) || errno != ENOENT)) {
        if (flags & UNLINK_WARN) fprintf(stderr, "battery-history: cannot remove %s: %s\n", target, strerror(errno));
        return -1;
    }
    if (!(flags & UNLINK_SYNC_DIR)) return 0;
    int fd = open(bat_history_dir(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc == 0 ? 0 : -1;
}

/* Tests emulate sysfs readback for writes to regular fixture files. */
#ifndef BAT_CHARGE_FIXTURE_WRITE
#define BAT_CHARGE_FIXTURE_WRITE NULL
#endif

/* Append rows to <history>/<name>.tsv and, once past cap bytes (for a valid ts),
 * drop rows older than ts - BAT_KEEP_SECONDS through the one atomic writer. */
static int bat_append_tsv(const char *name, const char *text, size_t len, int64_t ts, long cap)
{
    char path[560];
    (void)mkdir(bat_history_dir(), 0755);
    FILE *f = bat_path(path, sizeof path, "%s/%s.tsv", bat_history_dir(), name) == 0
            ? fopen(path, "a") : NULL;
    if (!f) return -1;
    int wrote = len == 0 || fwrite(text, 1, len, f) == len;
    long pos = ftell(f);
    if (fclose(f) != 0 || !wrote) return -1;
    if (ts < 946684800LL || pos <= cap) return 0;

    FILE *in = fopen(path, "r");
    struct stat st;
    if (!in) return 0;
    size_t ccap = fstat(fileno(in), &st) == 0 && st.st_size >= 0 ? (size_t)st.st_size + 1 : 0, clen = 0;
    char *buf = ccap ? malloc(ccap) : NULL, line[256];
    int64_t cutoff = ts - BAT_KEEP_SECONDS;
    int ok = buf != NULL;
    while (ok && fgets(line, sizeof line, in)) {
        long long rts = 0;
        char kind[24];
        if ((sscanf(line, "%lld", &rts) != 1 || rts < cutoff) &&
            (sscanf(line, "%23[^\t]\t%lld", kind, &rts) != 2 || rts < cutoff)) continue;
        size_t n = strlen(line);
        if (clen + n >= ccap) { ok = 0; break; }
        memcpy(buf + clen, line, n);
        clen += n;
    }
    if (ferror(in)) ok = 0;
    fclose(in);
    if (ok && conf_write_atomic(path, buf, clen, 0644) != 0)
        fprintf(stderr, "battery-history: cannot compact %s: %s\n", path, strerror(errno));
    free(buf);
    return 0;
}

/* Append a batch (count > 0) of samples for pack_id in a single open/write/close. */
static int bat_append_samples_batch(const char *pack_id, const struct bat_sample *samples, int count)
{
    if (!bat_safe_name(pack_id)) return -1;
    char buf[BAT_BUF_MAX * 96];
    size_t len = 0;
    int64_t last_ts = 0;
    for (int i = 0; i < count; i++) {
        const struct bat_sample *s = &samples[i];
        if (s->ts < 946684800LL) continue;
        int w = snprintf(buf + len, sizeof buf - len, "%lld\t%d\t%d\t%d\t%d\t%c\t%d\t%d\n",
                         (long long)s->ts, s->decipct, s->power_mw,
                         s->energy_mwh, s->voltage_mv, s->state, s->ac, !!s->ac_verified);
        if (w <= 0 || (size_t)w >= sizeof buf - len) return -1;
        len += (size_t)w;
        last_ts = s->ts;
    }
    return bat_append_tsv(pack_id, buf, len, last_ts, BAT_COMPACT_BYTES);
}

static int bat_append_handoff(const char *kind, int64_t ts, const char *slot,
                              const char *pack_a, int dpct_a,
                              const char *pack_b, int dpct_b)
{
    char row[384];
    int n = ts < 946684800LL ? -1 : snprintf(row, sizeof row, "%s\t%lld\t%s\t%s\t%d\t%s\t%d\n",
                     kind, (long long)ts, (slot && *slot) ? slot : "-",
                     (pack_a && *pack_a) ? pack_a : "-", dpct_a,
                     (pack_b && *pack_b) ? pack_b : "-", dpct_b);
    return n > 0 && (size_t)n < sizeof row
         ? bat_append_tsv("events", row, (size_t)n, ts, BAT_COMPACT_BYTES / 4) : -1;
}

struct pending_signals { bool stop, flush, reload, resume; };

static void dispatch_signal(int sig, void *arg)
{
    struct pending_signals *pending = arg;
    if (sig == SIGUSR1) pending->flush = true;
    else if (sig == SIGUSR2) pending->resume = true;
    else if (sig == SIGHUP) pending->reload = true;
    else pending->stop = true;
}

enum { SLOT_META_SIZE = 1024 };

struct slot_state {
    char slot[48];
    int occupied;
    struct bat_device dev;
    int64_t last_sample_ts;
    char last_state;
    int last_ac, last_ac_verified;
    char saved_meta[SLOT_META_SIZE];
    int saved_limits[4];
    struct bat_sample pending[BAT_BUF_MAX];
    int npending;
    int64_t last_flush_ts;
    struct bat_charge_slot_status charge_status;
    bool charge_initialized, current_rejected, hold_pending;
};

static struct slot_state slots[BAT_MAX_DEVICES];
static int nslots;
static int any_prior_pack;
static char active_dis_slot[48];
static char active_dis_pack[96];
static int active_dis_dpct;

/* Daemon-only caches (only engaged by main()'s daemon loop; direct callers
 * such as test-battery-handoff.c invoking record_snapshot() get immediate
 * full scans & writes). */
static int daemon_mode;
/* Software charge_behaviour latching is allowed in daemon mode and in-process
 * tests, never in --once mode (which exits immediately without a service loop
 * to release inhibit-charge). */
static int sw_behaviour_allow_inhibit = 1;
static bool charge_suspending;
static int sw_near_cap_poll;
static int64_t last_full_scan_ts;
static int all_packs_idle_ac;

/* ---- Adaptive charging runtime (single controller + fail-closed model gate) ---- */

enum model_gate_state {
    MODEL_GATE_MISSING = 0,
    MODEL_GATE_INVALID,
    MODEL_GATE_READY,
};

struct bat_model_pin_spec {
    const char *tflite_name;
    size_t tflite_size;
    const char *tflite_sha512;
    const char *preproc_name;
    size_t preproc_size;
    const char *preproc_sha512;
};

static const struct bat_model_pin_spec prod_model_pins = {
    .tflite_name    = BAT_MODEL_TFLITE_NAME,
    .tflite_size    = BAT_MODEL_TFLITE_SIZE,
    .tflite_sha512  = BAT_MODEL_TFLITE_SHA512,
    .preproc_name   = BAT_MODEL_PREPROC_NAME,
    .preproc_size   = BAT_MODEL_PREPROC_SIZE,
    .preproc_sha512 = BAT_MODEL_PREPROC_SHA512,
};

static const struct bat_model_pin_spec *active_model_pins = &prod_model_pins;

/* Optional prediction override used only by in-process unit tests. */
static int (*bat_predict_override)(const struct bat_model *m,
                                   const struct bat_feature *feats,
                                   size_t n,
                                   double out[BAT_ADAPTIVE_OUTPUTS]);

static struct bat_model *adaptive_model;
static const struct bat_model_pin_spec *loaded_model_pins;
static struct bat_ctrl adaptive_ctrl;
static int adaptive_ctrl_ready;
static char adaptive_ctrl_pack_id[96];
enum charge_phase { PLUG_IDLE, PLUG_HOLD, PLUG_TOP_UP, PLUG_FAILED };
static enum charge_phase plug_phase;
/* The adaptive regression reads this diagnostic directly. */
#define adaptive_pred_failed (plug_phase == PLUG_FAILED)
static int64_t last_saved_hist[BAT_CTRL_SERIAL_MAX_I64];
static int last_saved_hist_len;

struct bat_clocks {
    double boot, wall;
    int64_t actual_boot;
};

/* BOOTTIME includes sleep; the unmodified reading detects suspend even
 * with injected controller times. A wall-only override drives both clocks. */
static struct bat_clocks bat_clocks_now(int64_t wall_ts, bool precise_wall)
{
    const char *w = getenv("LOCACHY_NOW_TS"), *b = getenv("LOCACHY_BOOT_SEC");
    bool inject_wall = w && *w, inject_boot = b && *b;
    struct timespec ts;
    struct bat_clocks clocks = { .boot = 1.0, .wall = (double)wall_ts, .actual_boot = -1 };
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0) {
        clocks.actual_boot = ts.tv_sec;
        clocks.boot = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    }
    if (inject_wall) clocks.boot = (double)(wall_ts - 946684800LL) + 1.0;
    if (clocks.boot < 1.0) clocks.boot = 1.0;
    if (inject_boot) {
        char *end;
        errno = 0;
        double value = strtod(b, &end);
        if (!errno && end != b && !*end && isfinite(value) && value > 0.0) clocks.boot = value;
    } else if (precise_wall && !inject_wall && clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        clocks.wall = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    }
    return clocks;
}

static double current_boot_sec(int64_t wall_ts)
{
    return bat_clocks_now(wall_ts, false).boot;
}

struct charge_config {
    int start, end, adaptive;
    int64_t full_until;
};

static struct charge_config charge_cfg = { .start = -1, .end = -1 };
static int64_t cancelled_full_until;
static int intent_loaded, intent_error;

static void on_charge_rc(const char *name, const char *value, void *arg)
{
    struct charge_config *cfg = arg;
    if (!value || !value[0]) return;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(value, &end, 10);
    if (errno || end == value || *end != '\0') return;
    if (!strcmp(name, "battery_charge_start") && v >= 0 && v <= 99) cfg->start = (int)v;
    else if (!strcmp(name, "battery_charge_end") && v >= 20 && v <= 100) cfg->end = (int)v;
    else if (!strcmp(name, "battery_charge_adaptive")) cfg->adaptive = v == 1;
    else if (!strcmp(name, "battery_charge_full_until") && v >= 0) cfg->full_until = v;
}

static const char charge_start_attr[] = "charge_control_start_threshold";

/* The journal remains keyed to the actuator after a pack disappears. Pack
 * identity authorizes replay of a saved pack-local value, not safe release. */
struct charge_baseline {
    struct power_charge ctl;
    int start, end, retry;
    char source[256], slot[48], vendor[64], model[64], serial[64];
};

static bool global_charge(const struct power_charge *ctl)
{
    return ctl->version || ctl->supply[0];
}

static bool same_charge(const struct power_charge *a, const struct power_charge *b)
{
    return a->backend == b->backend && a->version == b->version && !strcmp(a->supply, b->supply);
}

static int charge_baseline_path(const struct bat_device *b, char *path, size_t size)
{
    if (b->control.version) return bat_path(path, size, "%s/.charge-@ec", bat_history_dir());
    if (b->control.supply[0]) return bat_path(path, size, "%s/.charge-@%s", bat_history_dir(), b->control.supply);
    if (!bat_safe_name(b->name) || !bat_safe_name(b->pack_id)) { errno = EINVAL; return -1; }
    return bat_path(path, size, "%s/.charge-%s.%s", bat_history_dir(), b->name, b->pack_id);
}

static int charge_identity_matches(const struct bat_device *b)
{
    const char *root = power_supply_root();
    long long present;
    if (base_read_attr_ll(root, b->name, "present", &present) == 0 && present != 1) return 0;
    struct bat_device now;
    bat_device_init(&now);
    bat_read_identity(root, b->name, &now);
    return bat_same_identity(&now, b);
}

/* The original four lines also decode old pack-keyed records. The last line
 * pins the actuator's slot/protocol without relying on a probe or a live pack. */
static int save_baseline(const struct bat_device *b, const char *path,
                         const struct charge_baseline *saved, const char *source)
{
    const struct power_charge *ctl = b ? &b->control : &saved->ctl;
    char buf[600];
    int n = snprintf(buf, sizeof buf, "%s\n%s\n%s\n%d %d %s %s\n%s %d %d\n",
                     b ? b->vendor : saved->vendor, b ? b->model : saved->model, b ? b->serial : saved->serial,
                     saved->start, saved->end, source, power_charge_key(ctl->backend), b ? b->name : saved->slot,
                     ctl->version, saved->retry);
    return n > 0 && (size_t)n < sizeof buf ? conf_write_atomic(path, buf, (size_t)n, 0600) : -1;
}

static int load_baseline(const char *path, struct charge_baseline *saved)
{
    memset(saved, 0, sizeof *saved);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    char text[600];
    ssize_t n = base_read_regular_fd(fd, text, sizeof text);
    close(fd);
    if (n < 0) return -1;
    char *p = text;
    char *identity[] = { saved->vendor, saved->model, saved->serial };
    for (size_t i = 0; i < sizeof identity / sizeof *identity; i++) {
        char *nl = strchr(p, '\n');
        if (!nl || nl - p >= 64) goto invalid;
        memcpy(identity[i], p, (size_t)(nl - p));
        p = nl + 1;
    }
    char key[40];
    long long start, end;
    int off;
    if (sscanf(p, "%11lld %11lld %255s %39s%n", &start, &end, saved->source, key, &off) != 4 ||
        start < -1 || start > 100 || end < -1 || end > INT_MAX) goto invalid;
    for (int k = 1; k < POWER_CHARGE_COUNT; k++)
        if (!strcmp(key, power_charge_key(k))) { saved->ctl.backend = k; break; }
    if (!saved->ctl.backend) goto invalid;
    saved->start = (int)start;
    saved->end = (int)end;
    if (sscanf(p + off, "%47s %d %d", saved->slot, &saved->ctl.version, &saved->retry) < 2) {
        const char *name = strrchr(path, '/');
        name = name ? name + sizeof "/.charge-" - 1 : NULL;
        const char *dot = name ? strchr(name, '.') : NULL;
        if (!dot || dot == name || dot - name >= (int)sizeof saved->slot) goto invalid;
        memcpy(saved->slot, name, (size_t)(dot - name));
        saved->ctl.version = saved->ctl.backend == POWER_CHARGE_EC_IDLE ? 1 :
                             saved->ctl.backend == POWER_CHARGE_EC_SUSTAIN ? 3 : 0;
    }
    if (!bat_safe_name(saved->slot)) goto invalid;
    switch (saved->ctl.backend) {
    case POWER_CHARGE_EC_SUSTAIN:
        if (saved->ctl.version < 2 || saved->ctl.version > 3) goto invalid;
        /* fall through */
    case POWER_CHARGE_THRESHOLD:
        if (end < 0 || end > 100 || start > end || strcmp(saved->source, start < 0 ? "-" : charge_start_attr)) goto invalid;
        return 1;
    case POWER_CHARGE_CURRENT:
        if (start != -1 || end <= 0 || !power_supply_safe_name(saved->source)) goto invalid;
        if (strcmp(saved->source, "-")) base_copy_z(saved->ctl.supply, sizeof saved->ctl.supply, saved->source);
        return 1;
    default:
        if (start != -1 || end != -1 || strlen(saved->source) >= sizeof ((struct power_charge_value *)0)->mode) goto invalid;
        return 1;
    }
invalid:
    errno = EINVAL;
    return -1;
}

static bool baseline_owner(const struct charge_baseline *saved, const struct bat_device *b)
{
    return b && !strcmp(saved->slot, b->name) && !strcmp(saved->vendor, b->vendor) &&
           !strcmp(saved->model, b->model) && !strcmp(saved->serial, b->serial);
}

/* ---- Model verification gate (fail closed) ---- */

static int sha512_matches_hex(const unsigned char *buf, size_t len, const char *expected_hex)
{
    unsigned char expected[64], actual[EVP_MAX_MD_SIZE];
    size_t actual_len;
    return base_hex_decode(expected_hex, expected, sizeof expected) == 0 &&
           EVP_Q_digest(NULL, "SHA512", NULL, buf, len, actual, &actual_len) &&
           actual_len == sizeof expected && CRYPTO_memcmp(actual, expected, sizeof expected) == 0;
}

/* Read a nonempty regular file in whole units, with space for the base
 * reader's terminator. Refuse symlinks and never block opening a FIFO. */
static ssize_t read_regular_file(int dirfd, const char *name, void *buf, size_t size, size_t unit)
{
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = buf ? base_read_regular_fd(fd, buf, size) : -1;
    int error = !buf ? ENOMEM : n < 0 ? errno : !n || (size_t)n % unit ? EINVAL : 0;
    close(fd);
    if (error) { errno = error; return -1; }
    return n;
}

enum { ADAPTIVE_SAVE = 1, ADAPTIVE_FREE_MODEL = 2, ADAPTIVE_RESET = 4 };
static void adaptive_reset(int flags);

/* Verify both pinned artifacts in <history_dir>/model on startup, SIGHUP, and
 * each adaptive evaluation. Never downloads anything. Invalid takes precedence
 * over missing; any parse error in bat_model_load maps to MODEL_GATE_INVALID. */
static enum model_gate_state model_gate_check(int force_reload)
{
    const struct bat_model_pin_spec *pins = active_model_pins;
    const struct { const char *name; size_t size; const char *sha512; } spec[] = {
        { pins->tflite_name, pins->tflite_size, pins->tflite_sha512 },
        { pins->preproc_name, pins->preproc_size, pins->preproc_sha512 },
    };
    unsigned char *bufs[sizeof spec / sizeof *spec] = {0};
    enum model_gate_state r = MODEL_GATE_INVALID;
    char mdir[560];
    int dfd = -1;
    if (bat_path(mdir, sizeof mdir, "%s/model", bat_history_dir()) != 0) goto out;
    dfd = open(mdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) {
        if (errno == ENOENT) r = MODEL_GATE_MISSING;
        goto out;
    }

    r = MODEL_GATE_READY;
    for (size_t i = 0; i < sizeof spec / sizeof *spec; i++) {
        if (!spec[i].name || !spec[i].name[0] || !spec[i].size || spec[i].size == SIZE_MAX) {
            r = MODEL_GATE_INVALID;
            continue;
        }
        unsigned char *b = bufs[i] = malloc(spec[i].size + 1);
        /* Even without a buffer, distinguish an absent file from a bad one. */
        ssize_t n = read_regular_file(dfd, spec[i].name, b, spec[i].size + 1, 1);
        if (n < 0 && errno == ENOENT) {
            if (r == MODEL_GATE_READY) r = MODEL_GATE_MISSING;
        } else if (n < 0 || (size_t)n != spec[i].size || !sha512_matches_hex(b, spec[i].size, spec[i].sha512)) {
            r = MODEL_GATE_INVALID;
        }
    }

    if (r == MODEL_GATE_READY && (force_reload || !adaptive_model || loaded_model_pins != pins)) {
        struct bat_model *loaded;
        if (bat_model_load(&loaded, bufs[0], spec[0].size, bufs[1], spec[1].size) != 0) r = MODEL_GATE_INVALID;
        else { bat_model_free(adaptive_model); adaptive_model = loaded; loaded_model_pins = pins; }
    }

out:
    if (dfd >= 0) close(dfd);
    for (size_t i = 0; i < sizeof spec / sizeof *spec; i++) free(bufs[i]);
    if (r != MODEL_GATE_READY) adaptive_reset(ADAPTIVE_FREE_MODEL);
    return r;
}

/* ---- Controller history persistence (/var/lib/locachy/battery/charge-history-<pack_id>.bin) ---- */

/* Publish one history record through the atomic writer. An optional diagnostic
 * distinguishes status and controller persistence without copying I/O. */
static int write_history(const char *name, const void *text, size_t len, mode_t mode, const char *error)
{
    char path[560];
    int ok = bat_path(path, sizeof path, "%s/%s", bat_history_dir(), name) == 0;
    if (ok && conf_write_atomic(path, text, len, mode) == 0) return 0;
    if (error) fprintf(stderr, error, ok ? path : name, strerror(ok ? errno : ENAMETOOLONG));
    return -1;
}

static int save_ctrl_history(void)
{
    if (!charge_cfg.adaptive || !adaptive_ctrl_ready || !bat_safe_name(adaptive_ctrl_pack_id)) return 0;
    int64_t buf[BAT_CTRL_SERIAL_MAX_I64];
    int n = bat_ctrl_serialize_history(&adaptive_ctrl, buf, BAT_CTRL_SERIAL_MAX_I64);
    if (n <= 0) return -1;
    if (n == last_saved_hist_len && memcmp(buf, last_saved_hist, (size_t)n * sizeof(int64_t)) == 0) return 0;
    char name[sizeof adaptive_ctrl_pack_id + sizeof "charge-history-.bin"];
    snprintf(name, sizeof name, "charge-history-%s.bin", adaptive_ctrl_pack_id);
    (void)mkdir(bat_history_dir(), 0755);
    if (write_history(name, buf, (size_t)n * sizeof *buf, 0600, "battery-history: cannot save %s: %s\n") != 0)
        return -1;
    memcpy(last_saved_hist, buf, (size_t)n * sizeof(int64_t));
    last_saved_hist_len = n;
    return 0;
}

static void adaptive_reset(int flags)
{
    if (flags & ADAPTIVE_SAVE) (void)save_ctrl_history();
    if (flags & ADAPTIVE_RESET) {
        memset(&adaptive_ctrl, 0, sizeof adaptive_ctrl);
        adaptive_ctrl_ready = last_saved_hist_len = 0;
        adaptive_ctrl_pack_id[0] = '\0';
        plug_phase = PLUG_IDLE;
    }
    if (flags & ADAPTIVE_FREE_MODEL) {
        bat_model_free(adaptive_model);
        adaptive_model = NULL;
        loaded_model_pins = NULL;
    }
}

static void run_adaptive_prediction(int64_t wall_sec, double boot_sec)
{
    struct bat_ctrl_context ctx;
    bat_ctrl_default_context(&ctx);
    time_t tt = (time_t)wall_sec;
    struct tm tmv;
    if ((int64_t)tt == wall_sec && localtime_r(&tt, &tmv)) {
        ctx.local_hour = tmv.tm_hour; ctx.local_minute = tmv.tm_min;
        ctx.day_of_week = tmv.tm_wday; ctx.day_of_month = tmv.tm_mday;
    }
    int cur = 0, max_val = 0;
    if (base_brightness_get(&cur, &max_val) == 0 && max_val > 0 && cur >= 0) {
        if (cur > max_val) cur = max_val;
        ctx.screen_brightness_pct = (int)(((long long)cur * 100 + max_val / 2) / max_val);
    }
    ctx.reason = adaptive_ctrl.prediction_reason;
    struct bat_feature feats[BAT_CTRL_FEATURE_COUNT];
    int nf = bat_ctrl_features(&adaptive_ctrl, &ctx, wall_sec, boot_sec, feats, BAT_CTRL_FEATURE_COUNT);
    double probs[BAT_ADAPTIVE_OUTPUTS];
    bool ok = nf == BAT_CTRL_FEATURE_COUNT &&
              (bat_predict_override ? bat_predict_override(adaptive_model, feats, (size_t)nf, probs) == 0
                                    : adaptive_model && bat_model_predict(adaptive_model, feats, (size_t)nf, probs) == 0);
    enum bat_ctrl_action action = bat_ctrl_on_prediction(&adaptive_ctrl, ok, ok ? probs : NULL, wall_sec, boot_sec);
    if (!ok) {
        plug_phase = PLUG_FAILED;
        static const char *const states[] = {
            [BAT_CTRL_STATE_ACTIVE] = "ACTIVE", [BAT_CTRL_STATE_INACTIVE] = "INACTIVE",
            [BAT_CTRL_STATE_HEURISTIC_DISABLED] = "HEURISTIC_DISABLED", [BAT_CTRL_STATE_USER_CANCELED] = "USER_CANCELED",
            [BAT_CTRL_STATE_USER_DISABLED] = "USER_DISABLED", [BAT_CTRL_STATE_SHUTDOWN] = "SHUTDOWN",
            [BAT_CTRL_STATE_NOT_SUPPORTED] = "NOT_SUPPORTED",
        };
        unsigned state = (unsigned)adaptive_ctrl.state;
        fprintf(stderr, "battery-history: adaptive prediction failed (controller=%s); "
                        "falling back to manual/baseline limits\n",
                state < sizeof states / sizeof *states ? states[state] : "UNKNOWN");
    } else if (action == BAT_CTRL_ACTION_RESUME && plug_phase == PLUG_HOLD) plug_phase = PLUG_TOP_UP;
}

/* Restore previously inserted packs per slot from .meta files so cold-swaps
 * across hibernate/reboot are detected on startup. */
static int restore_slot(const struct bat_device *b, int ins, void *arg)
{
    (void)arg;
    if (!b->name[0]) return 0;
    any_prior_pack = 1;
    int created;
    struct slot_state *sl = base_named_slot(slots, &nslots, BAT_MAX_DEVICES, sizeof *slots,
                                            offsetof(struct slot_state, slot), sizeof sl->slot, b->name, 1, &created);
    if (created) sl->last_ac = -1;
    if (ins && sl && (!sl->occupied || b->last_seen_ts >= sl->dev.last_seen_ts)) {
        sl->occupied = 1;
        sl->dev = *b;
        sl->dev.is_offline_pack = 0;
    }
    return 0;
}

/* The sampled capacity, energy and timestamp are written on metadata changes
 * or a forced flush, not merely because another curve sample was recorded. */
static void save_slot_meta(struct slot_state *sl, int inserted, int64_t ts, int force)
{
    const struct bat_device *b = &sl->dev;
    char name[sizeof b->pack_id + sizeof ".meta"], buf[SLOT_META_SIZE];
    if (!bat_safe_name(b->pack_id) || b->is_peripheral) return;
    int stable = snprintf(buf, sizeof buf,
                          "pack_id=%s\nslot=%s\ninserted=%d\n"
                          "vendor=%s\nmodel=%s\nserial=%s\ntechnology=%s\n"
                          "energy_full_mwh=%d\nenergy_design_mwh=%d\nvoltage_design_mv=%d\ncycles=%d\n",
                          b->pack_id, b->name, inserted, b->vendor, b->model, b->serial, b->technology,
                          bat_milli(b->energy_full_wh, 0, -1), bat_milli(b->energy_design_wh, 0, -1),
                          bat_milli(b->voltage_design_v, 0, -1), b->cycles);
    int limits[] = { b->has_start_thresh, b->has_end_thresh, b->start_thresh, b->end_thresh };
    if (stable <= 0 || (size_t)stable >= sizeof buf ||
        (!force && !strcmp(sl->saved_meta, buf) && !memcmp(sl->saved_limits, limits, sizeof limits))) return;
    int sample = snprintf(buf + stable, sizeof buf - (size_t)stable,
                          "last_seen=%lld\ncapacity_decipct=%d\nenergy_now_mwh=%d\n",
                          (long long)ts, b->capacity_decipct, bat_milli(b->energy_now_wh, 1, -1));
    if (sample <= 0 || (size_t)sample >= sizeof buf - (size_t)stable) return;
    snprintf(name, sizeof name, "%s.meta", b->pack_id);
    (void)mkdir(bat_history_dir(), 0755);
    if (write_history(name, buf, (size_t)(stable + sample), 0644, NULL) == 0) {
        buf[stable] = '\0';
        base_copy_z(sl->saved_meta, sizeof sl->saved_meta, buf);
        memcpy(sl->saved_limits, limits, sizeof limits);
    }
}

/* Flush sl's pending samples, or (when sl == NULL) flush every occupied slot,
 * rewrite its .meta and persist the adaptive controller history. */
static void flush_pending(struct slot_state *sl, int64_t now_ts)
{
    if (sl) {
        if (sl->npending > 0 && bat_append_samples_batch(sl->dev.pack_id, sl->pending, sl->npending) == 0) {
            sl->npending = 0;
            sl->last_flush_ts = now_ts;
        }
        return;
    }
    for (int j = 0; j < nslots; j++) {
        if (!slots[j].occupied) continue;
        flush_pending(&slots[j], now_ts);
        if (now_ts >= 946684800LL)
            save_slot_meta(&slots[j], 1, slots[j].dev.last_seen_ts > 0 ? slots[j].dev.last_seen_ts : now_ts, 1);
    }
    (void)save_ctrl_history();
}

/* Buffered in the daemon; written at once otherwise, when immediate, or when full. */
static void queue_slot_sample(struct slot_state *sl, const struct bat_sample *s, int immediate)
{
    int buffered = daemon_mode && !immediate;
    if (!buffered || sl->npending >= BAT_BUF_MAX) flush_pending(sl, s->ts);
    if (buffered && sl->npending < BAT_BUF_MAX) {
        sl->pending[sl->npending++] = *s;
        if (!sl->last_flush_ts) sl->last_flush_ts = s->ts;
        if (sl->npending >= BAT_BUF_MAX || s->ts - sl->last_flush_ts >= BAT_FLUSH_INTERVAL_SEC)
            flush_pending(sl, s->ts);
    } else {
        if (s->ts < 946684800LL || bat_append_samples_batch(sl->dev.pack_id, s, 1) != 0) return;
        sl->last_flush_ts = s->ts;
    }
    sl->last_sample_ts = s->ts;
    sl->last_state = s->state;
    sl->last_ac = s->ac;
    sl->last_ac_verified = s->ac_verified;
}

/* Rewritten only when it changes. Slots are built zeroed, so equal bytes are
 * equal fields; a difference in unused bytes costs one rewrite, never a miss. */
static void publish_charge_status(const struct bat_charge_status *status)
{
    struct bat_charge_status previous;
    if (bat_read_charge_status(&previous) == 0 && previous.adaptive == status->adaptive &&
        previous.full_until == status->full_until && previous.nslots == status->nslots &&
        memcmp(previous.slots, status->slots, (size_t)status->nslots * sizeof status->slots[0]) == 0)
        return;
    char text[64 + BAT_MAX_DEVICES * 224];
    int w = snprintf(text, sizeof text, "%d %lld %d\n", status->adaptive,
                     (long long)status->full_until, status->nslots);
    if (w <= 0 || (size_t)w >= sizeof text) return;
    size_t len = (size_t)w;
    for (int i = 0; i < status->nslots; i++) {
        const struct bat_charge_slot_status *s = &status->slots[i];
        w = snprintf(text + len, sizeof text - len, "%s %s %s %d %d %lld\n", s->slot, s->pack_id,
                     s->state, s->requested_end, s->actual_end, (long long)s->release_ts);
        if (w <= 0 || (size_t)w >= sizeof text - len) return;
        len += (size_t)w;
    }
    write_history("charge-status", text, len, 0644, "battery-history: cannot publish %s: %s\n");
}

/* Disable adaptive charging in the controller if it is currently enabled. */
static void ctrl_disable_if_enabled(int supported, int64_t now_ts, double boot_sec)
{
    if (!adaptive_ctrl_ready) return;
    if (adaptive_ctrl.cfg.enabled || adaptive_ctrl.cfg.supported != (supported != 0)) {
        struct bat_ctrl_config cfg = adaptive_ctrl.cfg;
        cfg.supported = (supported != 0);
        cfg.enabled = false;
        bat_ctrl_set_config(&adaptive_ctrl, &cfg, now_ts, boot_sec);
    }
    plug_phase = PLUG_IDLE;
}

/* Limit changes share the base transaction; keep the slot's readback for
 * reporting even when an EC accepted only part of a requested change. */
static int apply_hw_limits(struct bat_device *b, int start, int end)
{
    if (!charge_identity_matches(b)) { errno = ESTALE; return -1; }
    if (b->control.backend == POWER_CHARGE_EC_SUSTAIN && end > 0) {
        if (end == 100) start = 0;
        else if (start < 0 || start > end) start = bat_default_start(end);
    }
    struct power_supply_limits wanted = { .start_pct = start, .end_pct = end };
    if (b->has_start_thresh && start >= 0) wanted.valid |= POWER_LIMIT_START;
    if (b->has_end_thresh && end > 0) wanted.valid |= POWER_LIMIT_END;
    if (!wanted.valid) return 0;
    struct power_supply_limits actual;
    int rc = power_charge_limits(b->name, &b->control, &wanted, &actual);
    b->start_thresh = actual.start_pct;
    b->end_thresh = actual.end_pct;
    return rc;
}

static bool charge_stopped(const struct bat_device *b)
{
    return b->current_known && b->current_ua == 0 &&
           (!strcmp(b->status, "Not charging") || !strcmp(b->status, "Full") || !strcmp(b->status, "Idle"));
}

/* Release by journalled actuator, even if the live pack or probe changed. */
static int release_charge(struct slot_state *sl, const struct charge_baseline *saved,
                          const char *path, bool standard, bool restore_limits)
{
    const struct bat_device *b = sl ? &sl->dev : NULL;
    const struct power_charge *ctl = saved ? &saved->ctl : &b->control;
    const char *slot = saved ? saved->slot : b->name;
    enum power_charge_backend backend = ctl->backend;
    bool same_pack = saved && baseline_owner(saved, b) && charge_identity_matches(b);
    int rc = 0;
    if (backend == POWER_CHARGE_THRESHOLD || backend == POWER_CHARGE_EC_SUSTAIN) {
        if (backend == POWER_CHARGE_THRESHOLD && !same_pack) return 0;
        struct power_supply_limits wanted = { .start_pct = 0, .end_pct = 100,
                                               .valid = POWER_LIMIT_START | POWER_LIMIT_END };
        if (same_pack && restore_limits) {
            wanted.start_pct = charge_cfg.start >= 0 ? charge_cfg.start : saved->start;
            wanted.end_pct = charge_cfg.end >= 0 ? charge_cfg.end : saved->end;
        }
        if (saved->start < 0) wanted.valid &= ~POWER_LIMIT_START;
        if (backend == POWER_CHARGE_EC_SUSTAIN && (wanted.start_pct < 0 || wanted.start_pct > wanted.end_pct))
            wanted.start_pct = bat_default_start(wanted.end_pct);
        struct power_supply_limits actual;
        rc = power_charge_limits(slot, ctl, &wanted, &actual);
        if (!rc && sl && same_charge(ctl, &b->control)) {
            sl->dev.start_thresh = actual.start_pct;
            sl->dev.end_thresh = actual.end_pct;
        }
    } else {
        struct power_charge_value current = { .current = -1, .maximum = -1 }, target = {0};
        int read = backend == POWER_CHARGE_EC_IDLE ? -1 : power_charge_read(slot, ctl, &current);
        if (backend == POWER_CHARGE_CURRENT) {
            if (!saved) return standard && (read < 0 || !current.current) ? (errno = EBUSY, -1) : 0;
            target.current = same_pack || global_charge(ctl) ? saved->end : current.maximum;
            if (target.current <= 0) { errno = ENODATA; return -1; }
            if (current.maximum > 0 && target.current > current.maximum) {
                fprintf(stderr, "battery-history: %s: restoring %d uA instead of %d uA (new maximum)\n",
                        slot, current.maximum, target.current);
                target.current = current.maximum;
            }
            if (read < 0 || target.current != current.current)
                rc = power_charge_set(slot, ctl, &target, BAT_CHARGE_FIXTURE_WRITE);
        } else {
            const char *normal = power_charge_mode(backend, 0);
            const char *hold = power_charge_mode(backend, 1);
            const char *mode = backend == POWER_CHARGE_PROFILE && same_pack && !standard ? saved->source : normal;
            if (strspn(mode, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-/") != strlen(mode)) {
                errno = EINVAL;
                return -1;
            }
            base_copy_z(target.mode, sizeof target.mode, mode);
            bool change = backend == POWER_CHARGE_EC_IDLE ? saved || !sl->charge_initialized :
                          strcmp(current.mode, target.mode) && (saved || standard || !strcmp(current.mode, hold));
            if (change) rc = power_charge_set(slot, ctl, &target, BAT_CHARGE_FIXTURE_WRITE);
            if (!change && read < 0 && backend != POWER_CHARGE_EC_IDLE) rc = -1;
        }
    }
    if (rc) {
        int error = errno;
        if (saved && !saved->retry) {
            struct charge_baseline retry = *saved;
            retry.retry = 1;
            if (save_baseline(NULL, path, &retry, retry.source) < 0)
                fprintf(stderr, "battery-history: could not flag %s for retry: %s\n", path, strerror(errno));
        }
        errno = error;
        return -1;
    }
    if (sl) { sl->charge_initialized = true; sl->hold_pending = false; }
    return saved ? unlink_history(path, UNLINK_ALLOW_ENOENT | UNLINK_SYNC_DIR) : 0;
}

enum charge_effect { CHARGE_NONE, CHARGE_MANUAL, CHARGE_CAP, CHARGE_FINISH, CHARGE_RELEASE };

struct charge_snapshot {
    const struct bat_device *dev;
    const struct power_supply_ac *ac;
    int64_t wall, full_until;
    struct bat_clocks clocks;
    bool reload_model, clock_stepped, single_pack, software_cap, have_baseline, manual;
};

struct charge_plan {
    const char *state;
    enum charge_effect effect;
    int start, end;
    int64_t release_ts;
};

/* Plan from verified power and controller state before changing the pack. */
static struct charge_plan charge_plan(const struct charge_snapshot *x)
{
    int64_t now = x->wall;
    double boot = x->clocks.boot;
    const struct bat_device *b = x->dev;
    const char *state = NULL;
    struct charge_plan plan = { .end = -1 };
    const char *manual_support = !x->single_pack && (b->control.version || b->control.supply[0])
                                 ? "unsupported" : bat_manual_charge_support(b);
    bool full_supported = !manual_support && (b->control.backend != POWER_CHARGE_THRESHOLD || b->has_end_thresh);
    if (x->full_until > 0 && x->ac->system == POWER_AC_ONLINE && full_supported &&
        (!x->single_pack || bat_charge_support(b))) {
        state = "full";
        goto finish;
    }
    if (charge_cfg.adaptive || x->full_until > 0)
        state = x->single_pack ? bat_charge_support(b) : "unsupported";
    else if (manual_support && (b->control.error || charge_cfg.end >= 0 || charge_cfg.start >= 0))
        state = manual_support;
    if (state) {
        if (x->single_pack && adaptive_ctrl_ready && strcmp(adaptive_ctrl_pack_id, b->pack_id) == 0)
            ctrl_disable_if_enabled(0, now, boot);
        goto manual;
    }

    double pct = (double)b->capacity_decipct / 10.0;
    if (pct < 0.0) pct = 0.0;
    if (pct > 100.0) pct = 100.0;
    struct bat_ctrl_power power = {
        .ac_connected = (x->ac->system == POWER_AC_ONLINE),
        .battery_full = (strcmp(b->status, "Full") == 0),
        .battery_pct = pct,
        .display_battery_pct = pct,
    };
    bool bound = x->single_pack && !bat_charge_support(b) &&
                 x->ac->system != POWER_AC_UNKNOWN && bat_safe_name(b->pack_id);
    if (bound && (!adaptive_ctrl_ready || strcmp(adaptive_ctrl_pack_id, b->pack_id) != 0)) {
        if (adaptive_ctrl_ready) adaptive_reset(ADAPTIVE_SAVE | ADAPTIVE_RESET);
        struct bat_ctrl_config cfg;
        bat_ctrl_default_config(&cfg);
        cfg.enabled = false;
        (void)bat_ctrl_init(&adaptive_ctrl, &cfg);
        snprintf(adaptive_ctrl_pack_id, sizeof adaptive_ctrl_pack_id, "%s", b->pack_id);
        adaptive_ctrl_ready = 1;
        char hpath[560];
        int loaded = 0;
        if (bat_path(hpath, sizeof hpath, "%s/charge-history-%s.bin", bat_history_dir(), b->pack_id) == 0) {
            /* Extra element provides the spare NUL byte required by base_read_regular_fd. */
            int64_t hbuf[BAT_CTRL_SERIAL_MAX_I64 + 1];
            ssize_t bytes = read_regular_file(AT_FDCWD, hpath, hbuf,
                                              BAT_CTRL_SERIAL_MAX_I64 * sizeof hbuf[0] + 1, sizeof hbuf[0]);
            if (bytes < 0) {
                if (errno != ENOENT) fprintf(stderr, "battery-history: ignoring %s: %s\n", hpath, strerror(errno));
            } else if (bat_ctrl_deserialize_history(&adaptive_ctrl, hbuf, (size_t)bytes / sizeof(int64_t),
                                                    &power, now, boot) != 0) {
                fprintf(stderr, "battery-history: ignoring %s: invalid charge history contents\n", hpath);
            } else {
                memcpy(last_saved_hist, hbuf, (size_t)bytes);
                last_saved_hist_len = (int)((size_t)bytes / sizeof(int64_t));
                loaded = 1;
            }
        }
        if (!loaded) (void)bat_ctrl_on_power(&adaptive_ctrl, &power, now, boot);
    }
    bool full = x->full_until > 0 && power.ac_connected;
    enum model_gate_state model = !full && charge_cfg.adaptive ? model_gate_check(x->reload_model) : MODEL_GATE_READY;
    bool enabled = charge_cfg.adaptive && model == MODEL_GATE_READY;
    bool adaptive_ac = !full && enabled && power.ac_connected && bound;

    if (bound) {
        if (!full && !enabled) ctrl_disable_if_enabled(1, now, boot);
        bool enable = !full && enabled && (!adaptive_ctrl.cfg.enabled || !adaptive_ctrl.cfg.supported);
        if (adaptive_ac && (enable || !adaptive_ctrl.power.ac_connected)) plug_phase = PLUG_IDLE;
        enum bat_ctrl_action power_action = bat_ctrl_on_power(&adaptive_ctrl, &power, now, boot);
        if (enable) {
            struct bat_ctrl_config cfg;
            bat_ctrl_default_config(&cfg);
            bat_ctrl_set_config(&adaptive_ctrl, &cfg, now, boot);
        }
        enum bat_ctrl_action tick = enable && adaptive_ac ? BAT_CTRL_ACTION_NONE : bat_ctrl_tick(&adaptive_ctrl, now, boot);
        if (adaptive_ac && plug_phase == PLUG_HOLD &&
            (power_action == BAT_CTRL_ACTION_RESUME || tick == BAT_CTRL_ACTION_RESUME))
            plug_phase = PLUG_TOP_UP;
        if (full) {
            if (adaptive_ctrl.state != BAT_CTRL_STATE_USER_CANCELED) (void)bat_ctrl_charge_now(&adaptive_ctrl, now, boot);
            plug_phase = PLUG_IDLE;
        }
        if (adaptive_ac && adaptive_ctrl.prediction_requested) run_adaptive_prediction(now, boot);
        (void)save_ctrl_history();
    }

    state = "inactive";
    if (full) { state = "full"; goto finish; }
    if (!charge_cfg.adaptive) {
        adaptive_reset(ADAPTIVE_FREE_MODEL);
        state = "manual";
    } else if (model != MODEL_GATE_READY) {
        state = model == MODEL_GATE_MISSING ? "model-missing" : "model-invalid";
    } else if (x->ac->system == POWER_AC_OFFLINE) {
        plug_phase = PLUG_IDLE;
        state = "on-battery";
    } else if (!adaptive_ac) {
        ctrl_disable_if_enabled(1, now, boot);
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_ACTIVE && adaptive_ctrl.is_sustain_set) {
        int cap = base_clamp(x->software_cap ? adaptive_ctrl.sustain_percent : b->capacity_pct,
                             adaptive_ctrl.cfg.hold_percent, 100);
        int new_hold = plug_phase != PLUG_HOLD;
        plug_phase = PLUG_HOLD;
        static double alarm_wall_boot = -1.0;
        static int64_t alarm_wall_ts;
        int64_t release_ts = 0;
        double alarm_at = adaptive_ctrl.charge_alarm_at;
        if (!isfinite(alarm_at) || alarm_at < 0.0) {
            alarm_wall_boot = -1.0;
        } else {
            if (new_hold || alarm_wall_boot < 0.0 || x->clock_stepped || fabs(alarm_at - alarm_wall_boot) > 0.5) {
                double delta = alarm_at - boot;
                int64_t ts = isfinite(delta) ? (int64_t)llround(x->clocks.wall + delta) : 0;
                alarm_wall_boot = alarm_at;
                alarm_wall_ts = ts > 0 ? ts : 0;
            }
            release_ts = alarm_wall_ts;
        }
        return (struct charge_plan){ "hold", CHARGE_CAP, bat_default_start(cap), cap, release_ts };
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_INACTIVE && plug_phase == PLUG_TOP_UP) {
        state = "top-up";
        goto finish;
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_HEURISTIC_DISABLED) state = "learning";
    else if (adaptive_ctrl.state == BAT_CTRL_STATE_USER_DISABLED) state = "manual";
    else if (adaptive_ctrl.state == BAT_CTRL_STATE_NOT_SUPPORTED) state = "unsupported";
manual:
    plan.state = state;
    if (x->software_cap) {
        if (!manual_support && charge_cfg.end == 100 && x->ac->system == POWER_AC_ONLINE) goto finish;
        if (charge_cfg.end >= 20 && charge_cfg.end <= 99) plan.end = charge_cfg.end;
        plan.effect = CHARGE_RELEASE;
        if (!manual_support && plan.end > 0 && x->ac->system == POWER_AC_ONLINE) {
            plan.effect = CHARGE_CAP;
            plan.start = charge_cfg.start >= 0 && charge_cfg.start < plan.end
                         ? charge_cfg.start : bat_default_start(plan.end);
        }
    } else if (!manual_support && (x->have_baseline || (x->manual && (charge_cfg.start >= 0 || charge_cfg.end >= 0)))) {
        plan.effect = CHARGE_MANUAL;
        plan.start = charge_cfg.start;
        plan.end = charge_cfg.end;
    }
    return plan;
finish:
    return (struct charge_plan){ state, CHARGE_FINISH, 99, 100, 0 };
}

/* The same planner drives all actuators. Only the fixed profile ignores the
 * thresholds, and legacy mode is verified by battery telemetry, not ioctl. */
static int apply_software(struct slot_state *sl, struct charge_plan *plan, bool online, int have,
                          const struct charge_baseline *saved, char *path, int *actual, bool *near)
{
    struct bat_device *b = &sl->dev;
    enum power_charge_backend backend = b->control.backend;
    bool legacy = backend == POWER_CHARGE_EC_IDLE, current = backend == POWER_CHARGE_CURRENT;
    bool profile = backend == POWER_CHARGE_PROFILE;
    const char *hold = power_charge_mode(backend, 1);
    struct power_charge_value cur = {0}, target = {0};
    if (!legacy && power_charge_read(b->name, &b->control, &cur) < 0) {
        int error = errno;
        if (have && release_charge(sl, saved, path, false, false) < 0) return -1;
        errno = error;
        return -1;
    }
    if ((legacy || current) && !sl->charge_initialized) {
        if (release_charge(sl, have ? saved : NULL, path, false, false) < 0) return -1;
        if (current && have && power_charge_read(b->name, &b->control, &cur) < 0) return -1;
        /* With no owned current limit, recovery deliberately does not write.
         * It is still complete before this snapshot can acquire ownership. */
        sl->charge_initialized = true;
        have = 0;
    }
    bool finish = plan->effect == CHARGE_FINISH || (plan->effect == CHARGE_CAP && plan->end == 100);
    bool cap = plan->effect == CHARGE_CAP && !finish && online && sw_behaviour_allow_inhibit;
    if (cap && !profile && !b->capacity_known) {
        plan->state = "error";
        cap = false;
    }
    if ((current || legacy) && (sl->current_rejected || (current && !have && (!cur.current || cur.maximum <= 0))) && cap) {
        plan->state = "unsupported";
        return release_charge(sl, have ? saved : NULL, path, false, false);
    }
    bool holding = legacy ? have > 0 : current ? cur.current == 0 : !strcmp(cur.mode, hold);
    bool inhibited = cap && (profile || b->capacity_pct >= plan->end || (holding && b->capacity_pct > plan->start));
    /* After an existing zero write, the next sampled battery must show it
     * stopped; a zero readback alone could mean 'unlimited'. */
    if ((current || (legacy && !strcmp(b->status, "Charging"))) && inhibited && holding && have &&
        !charge_stopped(b) && !sl->hold_pending) {
        sl->current_rejected = true;
        plan->state = "unsupported";
        fprintf(stderr, "battery-history: %s: battery telemetry did not confirm that the hold stopped charging\n", b->name);
        return release_charge(sl, saved, path, false, false);
    }
    bool profile_finish = profile && finish && online && sw_behaviour_allow_inhibit;
    if (!inhibited && !profile_finish) {
        if (release_charge(sl, have ? saved : NULL, path, !profile && (finish || cap), false) < 0) return -1;
        if (finish && sw_behaviour_allow_inhibit && !legacy && !profile && !current) *actual = 100;
    } else if ((profile_finish ? strcmp(cur.mode, power_charge_mode(backend, 0)) != 0 : !holding || !have)) {
        const char *mode = profile_finish ? power_charge_mode(backend, 0) : hold;
        const char *source = current ? (b->control.supply[0] ? b->control.supply : "-") : profile ? cur.mode : hold;
        struct charge_baseline before = { .start = -1, .end = current ? cur.current : -1 };
        if (!have && save_baseline(b, path, &before, source) < 0) return -1;
        if (!current) base_copy_z(target.mode, sizeof target.mode, mode);
        if ((!holding || profile_finish) && power_charge_set(b->name, &b->control, &target, BAT_CHARGE_FIXTURE_WRITE) < 0) {
            int rejection = errno;
            /* Treat an unverified SET as possibly applied; release using its
             * durable ownership even when the current value is unreadable. */
            struct charge_baseline rollback;
            if (load_baseline(path, &rollback) != 1 || release_charge(sl, &rollback, path, false, false) < 0) return -1;
            errno = rejection;
            if (!current && !legacy) return -1;
            sl->current_rejected = true;
            plan->state = "unsupported";
            fprintf(stderr, "battery-history: %s: hold command was not accepted: %s\n", b->name, strerror(rejection));
            return 0;
        }
    }
    if (profile) return 0;
    if ((current || legacy) && inhibited) {
        if (holding && charge_stopped(b)) *actual = plan->end;
        else if (!holding || sl->hold_pending) *near = true;
        sl->hold_pending = !holding;
    } else if (cap) *actual = plan->end;
    *near |= cap && !inhibited && !strcmp(b->status, "Charging") &&
             b->capacity_pct < plan->end && plan->end - b->capacity_pct <= 3;
    return 0;
}

/* A lifecycle release has no status projection; the caller reports its own result.
 * Returns whether the slot needs fast polling. */
static bool apply_charge_plan(struct slot_state *sl, struct charge_plan plan, bool sw,
                              bool online, int have, const struct charge_baseline *saved, char *path)
{
    struct bat_device *b = &sl->dev;
    struct bat_charge_slot_status *s = &sl->charge_status;
    int actual = -1, rc = 0;
    if (plan.state) {
        s->release_ts = plan.release_ts;
        s->requested_end = (sw || b->has_end_thresh) ? plan.end : -1;
    }
    bool near = false;
    if (sw && plan.effect != CHARGE_NONE) {
        if (plan.effect != CHARGE_RELEASE && !charge_identity_matches(b)) { errno = ESTALE; rc = -1; }
        else rc = apply_software(sl, &plan, online, have, saved, path, &actual, &near);
    } else if (plan.effect == CHARGE_CAP || plan.effect == CHARGE_FINISH) {
        /* Apply a managed threshold pair (HOLD, TOP-UP, or FULL), saving the
         * pack's pre-managed baseline on first write. */
        s->requested_end = plan.end;
        int st = !b->has_start_thresh ? -1 : plan.effect == CHARGE_FINISH &&
                  b->control.backend == POWER_CHARGE_EC_SUSTAIN ? 0 : plan.start;
        struct power_supply_limits cur_lim;
        unsigned required = POWER_LIMIT_END | (b->has_start_thresh ? POWER_LIMIT_START : 0);
        bool finish = plan.effect == CHARGE_FINISH;
        if (power_charge_limits(b->name, &b->control, NULL, &cur_lim) < 0 || (required & ~cur_lim.valid)) {
            rc = -1;
        } else {
            b->start_thresh = cur_lim.start_pct;
            b->end_thresh = cur_lim.end_pct;
            if (finish || (b->has_start_thresh && b->start_thresh != st) || b->end_thresh != plan.end) {
                struct charge_baseline w = { .start = b->has_start_thresh ? b->start_thresh : -1, .end = b->end_thresh };
                if (!charge_identity_matches(b) ||
                    (!have && save_baseline(b, path, &w, w.start < 0 ? "-" : charge_start_attr) != 0) ||
                    apply_hw_limits(b, st, plan.end) != 0) rc = -1;
                if (!rc && finish && b->control.backend == POWER_CHARGE_THRESHOLD && b->has_charge_behaviour) {
                    struct power_charge ctl = { .backend = POWER_CHARGE_BEHAVIOUR };
                    struct power_charge_value cur;
                    const char *normal = power_charge_mode(ctl.backend, 0);
                    if (power_charge_read(b->name, &ctl, &cur) < 0 || strcmp(cur.mode, normal)) {
                        base_copy_z(cur.mode, sizeof cur.mode, normal);
                        rc = power_charge_set(b->name, &ctl, &cur, BAT_CHARGE_FIXTURE_WRITE);
                    }
                }
                if (rc) {
                    int error = errno;
                    struct charge_baseline rollback;
                    if (load_baseline(path, &rollback) == 1) (void)release_charge(sl, &rollback, path, false, true);
                    errno = error;
                }
            }
        }
    } else if (plan.effect == CHARGE_MANUAL) {
        bool raw = b->control.backend == POWER_CHARGE_EC_SUSTAIN;
        if (have && (!raw || (plan.start < 0 && plan.end < 0))) rc = release_charge(sl, saved, path, false, true);
        else {
            if (b->has_end_thresh) s->requested_end = plan.end;
            if (raw && !have) {
                struct power_supply_limits previous;
                if (power_charge_limits(b->name, &b->control, NULL, &previous) < 0) rc = -1;
                else {
                    struct charge_baseline w = { .start = previous.start_pct, .end = previous.end_pct };
                    if (!charge_identity_matches(b) || save_baseline(b, path, &w, charge_start_attr) < 0) rc = -1;
                }
            }
            if (!rc) rc = apply_hw_limits(b, plan.start, plan.end);
            if (rc && raw) {
                int error = errno;
                struct charge_baseline rollback;
                if (load_baseline(path, &rollback) == 1) (void)release_charge(sl, &rollback, path, false, false);
                errno = error;
            }
        }
    }

    if (plan.state) {
        if (rc) fprintf(stderr, "battery-history: %s: could not apply charging control: %s\n", b->name, strerror(errno));
        if (rc || (intent_error && charge_cfg.full_until)) plan.state = "error";
        if (b->control.backend == POWER_CHARGE_PROFILE ||
            (b->control.backend == POWER_CHARGE_CURRENT && plan.effect == CHARGE_FINISH)) s->requested_end = -1;
        s->actual_end = sw ? (strcmp(plan.state, "error") == 0 ? -1 : actual) : b->has_end_thresh ? b->end_thresh : -1;
        base_copy_z(s->state, sizeof s->state, plan.state);
    }
    return near || rc != 0;
}

static bool software_charge_control(const struct bat_device *b)
{
    return b->control.backend >= POWER_CHARGE_BEHAVIOUR;
}

/* Immediate release at a topology transition, plus journal reconciliation
 * below for interfaces that did not respond or are no longer selected. */
static int release_slot_software(struct slot_state *sl, bool topology)
{
    if (!sl->occupied) return 0;
    const struct bat_device *b = &sl->dev;
    char path[560];
    struct charge_baseline saved;
    int have = charge_baseline_path(b, path, sizeof path) == 0 ? load_baseline(path, &saved) : -1;
    if (have > 0 && (topology || saved.ctl.backend >= POWER_CHARGE_BEHAVIOUR)) {
        if (global_charge(&saved.ctl) || charge_identity_matches(b))
            return release_charge(sl, &saved, path, false, !topology || !global_charge(&saved.ctl));
        return 0;
    }
    if (!topology && !have && software_charge_control(b)) return release_charge(sl, NULL, path, false, false);
    return have < 0 ? -1 : 0;
}

enum charge_recovery { CHARGE_RECOVER_STALE, CHARGE_RECOVER_SLEEP, CHARGE_RECOVER_EXIT };
static int recovery_failures;

/* Reconcile the on-disk owners independently of the selected backends, before
 * any new plan, and retry on every snapshot until readback allows removal. */
static int recover_charging(enum charge_recovery mode)
{
    DIR *dir = opendir(bat_history_dir());
    if (!dir) return errno == ENOENT ? 0 : -1;
    int failures = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { if (errno) failures++; break; }
        size_t len = strlen(entry->d_name);
        if (strncmp(entry->d_name, ".charge-", sizeof ".charge-" - 1) ||
            (len > 5 && !strcmp(entry->d_name + len - 5, ".lock"))) continue;
        char path[560], selected[560];
        struct charge_baseline saved;
        if (base_path_join(path, sizeof path, bat_history_dir(), entry->d_name) < 0) { failures++; continue; }
        int have = load_baseline(path, &saved);
        if (!have) continue;
        struct slot_state *sl = NULL;
        if (have > 0) for (int j = 0; j < nslots; j++)
            if (slots[j].occupied && !strcmp(slots[j].slot, saved.slot)) { sl = &slots[j]; break; }
        bool owner = sl && baseline_owner(&saved, &sl->dev);
        bool unchanged = owner && same_charge(&sl->dev.control, &saved.ctl) &&
                         charge_baseline_path(&sl->dev, selected, sizeof selected) == 0 && !strcmp(selected, path);
        bool software = have > 0 && saved.ctl.backend >= POWER_CHARGE_BEHAVIOUR;
        if (have > 0 && unchanged && !saved.retry &&
            (mode == CHARGE_RECOVER_STALE || (mode == CHARGE_RECOVER_SLEEP && !software))) continue;
        /* A pack-local actuator that disappeared has nothing to write yet.
         * Retain its journal and try when the slot returns. */
        if (have > 0 && !global_charge(&saved.ctl) && !sl) {
            char type[32];
            if (base_read_attr(power_supply_root(), saved.slot, "type", type, sizeof type) < 0 || strcmp(type, "Battery")) continue;
        }
        if (have < 0 || release_charge(sl, &saved, path, false, owner && (!global_charge(&saved.ctl) || unchanged)) < 0) {
            failures++;
            fprintf(stderr, "battery-history: could not release charging control %s: %s\n", entry->d_name, strerror(errno));
            if (sl) base_copy_z(sl->charge_status.state, sizeof sl->charge_status.state, "error");
        }
    }
    closedir(dir);
    return failures;
}

/* Returns whether this slot needs fast polling as it approaches a software cap. */
static bool update_charge_slot(struct slot_state *sl, const struct power_supply_ac *ac,
                               int64_t now, struct bat_clocks clocks, int64_t full_until, int manual,
                               int force_model_reload, int clock_stepped, int single_pack)
{
    struct bat_device *b = &sl->dev;
    struct bat_charge_slot_status *s = &sl->charge_status;
    memset(s, 0, sizeof *s); /* publish_charge_status compares the complete slot. */
    snprintf(s->slot, sizeof s->slot, "%s", b->name);
    snprintf(s->pack_id, sizeof s->pack_id, "%s", b->pack_id);

    bool sw = software_charge_control(b);
    char path[560];
    struct charge_baseline saved = {0};
    int have = charge_baseline_path(b, path, sizeof path) == 0 ? load_baseline(path, &saved) : -1;
    if (have > 0 && (!same_charge(&saved.ctl, &b->control) || !baseline_owner(&saved, b))) have = -1;
    struct charge_snapshot snapshot = {
        .dev = b, .ac = ac, .wall = now, .full_until = full_until, .clocks = clocks,
        .reload_model = force_model_reload, .clock_stepped = clock_stepped, .single_pack = single_pack,
        .software_cap = sw, .have_baseline = have > 0, .manual = manual,
    };
    struct charge_plan plan = have < 0 || recovery_failures ? (struct charge_plan){ .state = "error", .end = -1 }
                                                           : charge_plan(&snapshot);
    if (charge_suspending && plan.effect != CHARGE_RELEASE && plan.effect != CHARGE_NONE) {
        plan.state = "suspended";
        plan.effect = sw ? CHARGE_RELEASE : CHARGE_NONE;
    }
    if (have < 0) {
        fprintf(stderr, "battery-history: %s: could not load charging baseline: %s\n", b->name, strerror(errno));
        have = 0;
    }
    return apply_charge_plan(sl, plan, sw, ac->system == POWER_AC_ONLINE, have, &saved, path);
}

/* A pack leaves its slot at rem_ts: its buffered rows are flushed, the removed
 * interval ('R') is appended, and its meta is saved as not inserted. */
static void close_slot_pack(struct slot_state *sl, int64_t rem_ts, int64_t now_ts, int ac_online)
{
    if (release_slot_software(sl, true) != 0)
        fprintf(stderr, "battery-history: %s: could not release charger after pack removal: %s\n", sl->slot, strerror(errno));
    sl->charge_initialized = sl->current_rejected = sl->hold_pending = false;
    if (adaptive_ctrl_ready && strcmp(adaptive_ctrl_pack_id, sl->dev.pack_id) == 0)
        adaptive_reset(ADAPTIVE_SAVE | ADAPTIVE_RESET);
    flush_pending(sl, now_ts);
    struct bat_sample rem = {
        .ts = rem_ts,
        .decipct = sl->dev.capacity_decipct,
        .power_mw = 0,
        .energy_mwh = bat_milli(sl->dev.energy_now_wh, 1, 0),
        .voltage_mv = 0,
        .state = 'R',
        .ac = ac_online ? 1 : 0,
    };
    if (rem.ts >= 946684800LL)
        (void)bat_append_samples_batch(sl->dev.pack_id, &rem, 1);
    save_slot_meta(sl, 0, sl->dev.last_seen_ts > 0 ? sl->dev.last_seen_ts : now_ts, 1);
}

/* The in-process tests use 0 for a scan and 1 for the startup sample. */
enum snapshot_mode { SNAPSHOT_SCAN = 0, SNAPSHOT_INITIAL = 1, SNAPSHOT_TICK, SNAPSHOT_RELOAD, SNAPSHOT_NONE };

static int record_snapshot(enum snapshot_mode mode)
{
    bool reapply_manual = mode == SNAPSHOT_INITIAL || mode == SNAPSHOT_RELOAD;
    struct bat_device live[BAT_MAX_DEVICES];
    struct power_supply_ac ac;
    int64_t now_ts = bat_now_ts();
    struct bat_clocks clocks = bat_clocks_now(now_ts, true);
    double boot_sec = clocks.boot;
    /* A short sleep or wall-clock adjustment can fit between normal samples.
     * Mark the boundary without scheduling any extra timer. */
    int continuity_break = 0;
    int woke_from_sleep = 0;
    if (daemon_mode) {
        static int64_t last_observation, last_monotonic, last_boot_time;
        int64_t mono_ms = base_monotonic_ms();
        if (mono_ms >= 0 && clocks.actual_boot >= 0) {
            int64_t mono = mono_ms / 1000, elapsed = mono - last_monotonic;
            int64_t slept = clocks.actual_boot - last_boot_time - elapsed;
            int64_t clock_step = now_ts - last_observation - elapsed;
            woke_from_sleep = last_observation && slept > 2;
            continuity_break = !last_observation || slept > 2 ||
                               clock_step > 2 || clock_step < -2;
            last_observation = now_ts;
            last_monotonic = mono;
            last_boot_time = clocks.actual_boot;
        }
    }
    if (woke_from_sleep) {
        charge_suspending = false;
        reapply_manual = true;
        if (adaptive_ctrl_ready) bat_ctrl_on_resume(&adaptive_ctrl, now_ts, boot_sec);
    }

    /* Routine timer tick with no power_supply uevent: read only dynamic
     * attributes for tracked slots plus AC online state. Fall back to a full
     * scan immediately if any slot vanished or fails dynamic refresh. */
    int have_occupied = 0, nlive = 0;
    for (int j = 0; j < nslots; j++)
        if (slots[j].occupied) have_occupied++;
    int full = (mode != SNAPSHOT_TICK) || woke_from_sleep || !daemon_mode || !have_occupied || last_full_scan_ts == 0 ||
               now_ts - last_full_scan_ts >= BAT_STATIC_REFRESH_SEC;
    struct power_supply_snapshot snap;
    if (!full && power_supply_snapshot(NULL, 0, &snap, NULL, NULL) == 0) {
        ac = snap.ac;
        for (int j = 0; j < nslots && !full; j++) {
            if (!slots[j].occupied) continue;
            live[nlive] = slots[j].dev;
            full = bat_refresh_dynamic(&live[nlive++], now_ts) != 0;
        }
        if (!full) bat_infer_ac_from_packs(&ac, live, nlive);
    } else {
        full = 1;
    }
    if (full) {
        last_full_scan_ts = now_ts;
        nlive = bat_scan_live(live, BAT_MAX_DEVICES, &ac);
    }

    enum { SLOT_ABSENT, SLOT_UNCHANGED, SLOT_CHANGED } observed[BAT_MAX_DEVICES] = {0};
    int sys_bats = 0;
    int transition = 0, blocked_release = 0;
    int idle_ac = (ac.system == POWER_AC_ONLINE);

    /* 1. Match live system batteries against tracked slots (detect INSERT & SWAP) */
    for (int i = 0; i < nlive; i++) {
        if (live[i].is_peripheral) continue;
        sys_bats++;
        if (strcmp(live[i].status, "Full") && strcmp(live[i].status, "Not charging")) idle_ac = 0;
        live[i].last_seen_ts = now_ts;
        int created;
        struct slot_state *sl = base_named_slot(slots, &nslots, BAT_MAX_DEVICES, sizeof *slots,
                                                offsetof(struct slot_state, slot), sizeof sl->slot, live[i].name, 1, &created);
        if (created) sl->last_ac = -1;
        if (!sl) continue;
        int sl_idx = (int)(sl - slots);
        if (sl->occupied && !strcmp(sl->dev.pack_id, live[i].pack_id)) {
            bool changed = !same_charge(&sl->dev.control, &live[i].control);
            if (changed && release_slot_software(sl, true) != 0) {
                fprintf(stderr, "battery-history: %s: could not release previous charger: %s\n", sl->slot, strerror(errno));
                blocked_release = 1;
                observed[sl_idx] = SLOT_UNCHANGED;
                continue;
            }
            if (changed) sl->charge_initialized = sl->current_rejected = sl->hold_pending = false;
            if (observed[sl_idx] == SLOT_ABSENT) observed[sl_idx] = changed ? SLOT_CHANGED : SLOT_UNCHANGED;
            sl->dev = live[i];
            continue;
        }
        if (!sl->occupied) {
            if (any_prior_pack)
                bat_append_handoff("INSERT", now_ts, sl->slot, "-", ac.online, live[i].pack_id, live[i].capacity_decipct);
            sl->occupied = any_prior_pack = 1;
        } else {
            close_slot_pack(sl, sl->dev.last_seen_ts > 0 && sl->dev.last_seen_ts < now_ts
                                ? sl->dev.last_seen_ts + 1 : now_ts, now_ts, ac.online);
            bat_append_handoff("SWAP", now_ts, sl->slot, sl->dev.pack_id, sl->dev.capacity_decipct,
                               live[i].pack_id, live[i].capacity_decipct);
        }
        observed[sl_idx] = SLOT_CHANGED;
        sl->dev = live[i];
        sl->last_sample_ts = sl->npending = sl->saved_meta[0] = 0;
        transition = 1;
    }

    /* 2. Detect slots whose battery pack was removed (hot-unplug on AC or removed while off) */
    for (int j = 0; j < nslots; j++) {
        struct slot_state *sl = &slots[j];
        if (!sl->occupied || observed[j] != SLOT_ABSENT) continue;
        close_slot_pack(sl, now_ts, now_ts, ac.online);
        bat_append_handoff("REMOVE", now_ts, sl->slot, sl->dev.pack_id, sl->dev.capacity_decipct, "-", ac.online);
        if (!strcmp(active_dis_slot, sl->slot)) active_dis_slot[0] = active_dis_pack[0] = '\0';
        sl->occupied = sl->last_sample_ts = sl->npending = 0;
        transition = 1;
    }

    if (reapply_manual || transition || !daemon_mode) {
        struct charge_config cfg = { .start = -1, .end = -1 };
        const char *rc_path = getenv("LOCACHY_RC_CONF");
        if ((rc_path && *rc_path ? conf_read(rc_path, on_charge_rc, &cfg) : rc_read(on_charge_rc, &cfg)) == 0 ||
            errno == ENOENT) charge_cfg = cfg;
    }
    if (reapply_manual && charge_cfg.adaptive && sys_bats == 0) (void)model_gate_check(1);
    if (sys_bats != 1 && adaptive_ctrl_ready) ctrl_disable_if_enabled(0, now_ts, boot_sec);

    /* One-time Charge to Full Now: consumed requests never re-arm after replug/restart/clock step. */
    int64_t active_full_until = 0;
    if (charge_cfg.full_until) {
        char cpath[560];
        if (bat_path(cpath, sizeof cpath, "%s/charge-cancelled", bat_history_dir()) != 0) {
            intent_error = 1;
        } else {
            if (!intent_loaded || intent_error) {
                long long until;
                int rc = base_read_ll(cpath, &until);
                intent_error = rc < 0 ? errno != ENOENT : until < 0;
                if (rc == 0 && until > cancelled_full_until) cancelled_full_until = until;
                intent_loaded = 1;
            }
            int64_t until = charge_cfg.full_until;
            if (!intent_error && until > cancelled_full_until && until - now_ts <= BAT_CHARGE_FULL_SECONDS) {
                if (until > now_ts && ac.system == POWER_AC_ONLINE) active_full_until = until;
                else {
                    char text[32];
                    int len = snprintf(text, sizeof text, "%lld\n", (long long)until);
                    intent_error = len <= 0 || (size_t)len >= sizeof text ||
                                   conf_write_atomic(cpath, text, (size_t)len, 0600) != 0;
                    if (!intent_error) cancelled_full_until = until;
                }
            }
        }
    }

    recovery_failures = recover_charging(CHARGE_RECOVER_STALE);
    if (blocked_release) recovery_failures = 1;
    struct bat_charge_status charge = { .adaptive = charge_cfg.adaptive, .full_until = active_full_until };
    int sample_ac = ac.system == POWER_AC_UNKNOWN ? ac.online : ac.system == POWER_AC_ONLINE;
    int full_applied = 0;
    bool near_cap = false;
    for (int j = 0; j < nslots; j++) {
        struct slot_state *sl = &slots[j];
        if (!sl->occupied) continue;
        if (continuity_break) {
            struct bat_sample gap;
            bat_sample_from_device(&sl->dev, sample_ac, now_ts, &gap);
            gap.ac_verified = 0;
            queue_slot_sample(sl, &gap, 1);
        }
        near_cap |= update_charge_slot(sl, &ac, now_ts, clocks, charge.full_until,
                                       reapply_manual || observed[j] == SLOT_CHANGED,
                                       reapply_manual, continuity_break, sys_bats == 1);
        if (!strcmp(sl->charge_status.state, "full")) full_applied = 1;
        charge.slots[charge.nslots++] = sl->charge_status;
    }
    if (!full_applied) charge.full_until = 0;
    publish_charge_status(&charge);

    /* 3. Detect dual-battery active discharge handoff (e.g. BAT1 empty -> BAT0 discharging) */
    if (!ac.online) {
        const struct bat_device *cur_dis = NULL;
        for (int i = 0; i < nlive && !cur_dis; i++)
            if (!live[i].is_peripheral && !strcmp(live[i].status, "Discharging")) cur_dis = &live[i];
        if (cur_dis) {
            if (active_dis_slot[0] && strcmp(active_dis_slot, cur_dis->name)) {
                int old_dp = active_dis_dpct;
                for (int i = 0; i < nlive; i++)
                    if (!strcmp(live[i].name, active_dis_slot)) { old_dp = live[i].capacity_decipct; break; }
                char pair[96];
                snprintf(pair, sizeof pair, "%s->%s", active_dis_slot, cur_dis->name);
                bat_append_handoff("DISCHARGE", now_ts, pair, active_dis_pack, old_dp,
                                   cur_dis->pack_id, cur_dis->capacity_decipct);
                transition = 1;
            }
            base_copy_z(active_dis_slot, sizeof active_dis_slot, cur_dis->name);
            base_copy_z(active_dis_pack, sizeof active_dis_pack, cur_dis->pack_id);
            active_dis_dpct = cur_dis->capacity_decipct;
        }
    } else active_dis_slot[0] = active_dis_pack[0] = '\0';

    /* 4. Buffer/append curve samples & write pack metadata only on change */
    if (now_ts >= 946684800LL) {
        bool force_all_samples = mode == SNAPSHOT_INITIAL || transition;
        for (int j = 0; j < nslots; j++) {
            struct slot_state *sl = &slots[j];
            if (!sl->occupied) continue;
            struct bat_sample s;
            bat_sample_from_device(&sl->dev, sample_ac, now_ts, &s);
            s.ac_verified = ac.system != POWER_AC_UNKNOWN;
            int changed = !sl->last_sample_ts || sl->last_state != s.state ||
                          sl->last_ac != s.ac || sl->last_ac_verified != s.ac_verified;
            int64_t dt = now_ts - sl->last_sample_ts;
            if (!force_all_samples && !changed && dt >= 0 && dt < 55) continue;
            queue_slot_sample(sl, &s, force_all_samples || changed);
            save_slot_meta(sl, 1, now_ts, 0);
        }
    }
    all_packs_idle_ac = (sys_bats > 0 && idle_ac);
    sw_near_cap_poll = near_cap || recovery_failures;
    return sys_bats;
}

/* Latch before releasing: later uevents or configuration writes may arrive
 * while process 1 is still waiting for other pre-sleep hooks. */
static int handle_low_power(enum bat_low_power event)
{
    charge_suspending = true;
    int64_t now_ts = bat_now_ts();
    double boot_sec = current_boot_sec(now_ts);
    bool suspending = event == BAT_LOW_POWER_SUSPEND;
    for (int j = 0; j < nslots; j++) if (slots[j].occupied && software_charge_control(&slots[j].dev))
        base_copy_z(slots[j].charge_status.state, sizeof slots[j].charge_status.state, "suspended");
    int release_failures = recover_charging(suspending ? CHARGE_RECOVER_SLEEP : CHARGE_RECOVER_EXIT);
    for (int j = 0; j < nslots; j++) {
        struct slot_state *sl = &slots[j];
        if (!sl->occupied || !software_charge_control(&sl->dev)) continue;
        sl->charge_status.actual_end = -1;
        if (!strcmp(sl->charge_status.state, "error")) continue;
        if (release_slot_software(sl, false) < 0) {
            release_failures = 1;
            base_copy_z(sl->charge_status.state, sizeof sl->charge_status.state, "error");
            fprintf(stderr, "battery-history: %s: could not release charging control before sleep or exit: %s\n",
                    sl->slot, strerror(errno));
        }
    }
    if (suspending) {
        struct bat_charge_status charge = { .adaptive = charge_cfg.adaptive };
        for (int j = 0; j < nslots && charge.nslots < BAT_MAX_DEVICES; j++)
            if (slots[j].occupied && slots[j].charge_status.slot[0])
                charge.slots[charge.nslots++] = slots[j].charge_status;
        publish_charge_status(&charge);
    }
    int prev_allow = sw_behaviour_allow_inhibit;
    if (suspending) sw_behaviour_allow_inhibit = 0;
    if (adaptive_ctrl_ready) {
        enum bat_ctrl_action action = bat_ctrl_enter_low_power(&adaptive_ctrl, event, now_ts, boot_sec);
        if (suspending && adaptive_ctrl.prediction_requested && charge_cfg.adaptive) {
            if (model_gate_check(0) == MODEL_GATE_READY) run_adaptive_prediction(now_ts, boot_sec);
            else ctrl_disable_if_enabled(1, now_ts, boot_sec);
            (void)record_snapshot(SNAPSHOT_TICK);
        }
        (void)save_ctrl_history();
        if (action == BAT_CTRL_ACTION_RESUME) {
            for (int j = 0; j < nslots; j++) {
                struct slot_state *sl = &slots[j];
                if (!sl->occupied || strcmp(sl->dev.pack_id, adaptive_ctrl_pack_id) != 0) continue;
                char path[560];
                struct charge_baseline saved;
                if (bat_charge_control_kind(&sl->dev) == BAT_CTL_HW_THRESHOLD &&
                    charge_baseline_path(&sl->dev, path, sizeof path) == 0 && load_baseline(path, &saved) == 1 &&
                    release_charge(sl, &saved, path, false, true) < 0) release_failures = 1;
                break;
            }
        }
    }
    if (suspending) sw_behaviour_allow_inhibit = prev_allow;
    flush_pending(NULL, now_ts);
    if (!suspending) {
        adaptive_reset(ADAPTIVE_RESET | ADAPTIVE_FREE_MODEL);
        return release_failures != 0;
    }
    static unsigned long long suspend_ack_seq;
    char ack[96];
    snprintf(ack, sizeof ack, "%ld %llu %s\n", (long)getpid(), ++suspend_ack_seq,
             release_failures == 0 ? "ok" : "error");
    write_history(BAT_SUSPEND_ACK_FILE, ack, strlen(ack), 0644, "battery-history: cannot write %s: %s\n");
    return release_failures != 0;
}

static int compute_poll_timeout_ms(int sys_bats, int have_fds)
{
    int timeout_ms = sw_near_cap_poll ? BAT_POLL_SW_NEAR_CAP_MS
                   : sys_bats <= 0 ? (have_fds ? -1 : BAT_POLL_IDLE_AC_MS)
                   : all_packs_idle_ac ? BAT_POLL_IDLE_AC_MS : BAT_POLL_ACTIVE_MS;
    if (!adaptive_ctrl_ready) return timeout_ms;
    double earliest = adaptive_ctrl.charge_alarm_at, recheck = adaptive_ctrl.recheck_alarm_at;
    if (recheck >= 0.0 && (earliest < 0.0 || recheck < earliest)) earliest = recheck;
    if (earliest < 0.0) return timeout_ms;
    double rem_ms = (earliest - current_boot_sec(bat_now_ts())) * 1000.0;
    if (rem_ms >= (double)BAT_POLL_IDLE_AC_MS) return timeout_ms;
    int alarm_ms = rem_ms <= 0.0 ? 100 : (int)rem_ms + 100;
    return timeout_ms < 0 || alarm_ms < timeout_ms ? alarm_ms : timeout_ms;
}

int main(int argc, char **argv)
{
    int once = argc > 1 && strcmp(argv[1], "--once") == 0;
    if (!getenv("LOCACHY_BATTERY_HISTORY_DIR")) (void)mkdir("/var/lib/locachy", 0755);
    (void)mkdir(bat_history_dir(), 0755);
    char lockpath[560];
    int lockfd = bat_path(lockpath, sizeof lockpath, "%s/.charge.lock", bat_history_dir()) == 0 ?
                 open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600) : -1;
    if (lockfd < 0 || flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "battery-history: cannot acquire charge writer lock\n");
        return 1;
    }
    (void)unlink_history("charge-status", UNLINK_REL | UNLINK_ALLOW_ENOENT);
    bat_each_meta(restore_slot, NULL);
    if (once) {
        int prev_allow = sw_behaviour_allow_inhibit;
        sw_behaviour_allow_inhibit = 0;
        record_snapshot(SNAPSHOT_INITIAL);
        sw_behaviour_allow_inhibit = prev_allow;
        adaptive_reset(ADAPTIVE_RESET | ADAPTIVE_FREE_MODEL);
        (void)unlink_history("charge-status", UNLINK_REL | UNLINK_ALLOW_ENOENT);
        close(lockfd);
        return 0;
    }

    sw_behaviour_allow_inhibit = 1;
    daemon_mode = 1;

    const int sigs[] = { SIGTERM, SIGINT, SIGUSR1, SIGUSR2, SIGHUP };
    int sfd = base_signalfd_open(sigs, sizeof sigs / sizeof *sigs, 1, NULL);
    if (sfd < 0) {
        fprintf(stderr, "battery-history: cannot open signal fd: %s\n", strerror(errno));
        close(lockfd);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);

    int ufd = open_uevent_socket();
    /* rc.conf (or LOCACHY_RC_CONF) is published by rename, so watch its directory
     * and match its name (base_inotify_name_changed): a saved setting reaches the
     * service without anyone signalling it. */
    char rc_name[256] = "", rc_dir[512], pid_text[32];
    const char *rc_path = getenv("LOCACHY_RC_CONF");
    if (!rc_path || !rc_path[0]) rc_path = RC_CONF;
    const char *rc_slash = rc_path[0] == '/' ? strrchr(rc_path, '/') : NULL;
    int rcfd = -1;
    if (!rc_slash || !rc_slash[1] || base_path_parent(rc_path, rc_dir, sizeof rc_dir) < 0) {
        fprintf(stderr, "battery-history: cannot watch %s: not an absolute file path\n", rc_path);
    } else {
        snprintf(rc_name, sizeof rc_name, "%s", rc_slash + 1);
        const struct base_watch_spec spec = { rc_dir, IN_MOVED_TO | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE };
        if ((rcfd = base_inotify_open(&spec, 1, NULL)) < 0)
            fprintf(stderr, "battery-history: cannot watch %s for %s changes: %s; "
                            "settings reach the service only with SIGHUP\n", rc_dir, rc_name, strerror(errno));
    }
    int sys_bats = record_snapshot(SNAPSHOT_INITIAL);
    snprintf(pid_text, sizeof pid_text, "%ld\n", (long)getpid());
    write_history(BAT_SERVICE_PID_FILE, pid_text, strlen(pid_text), 0644,
                             "battery-history: cannot record the service pid in %s: %s; "
                             "the sleep hook will report sleeps without an acknowledgement\n");

    int result = 0;
    int64_t rescan_at = 0;
    bool reload_after_debounce = false;
    for (;;) {
        struct pending_signals pending = {0};
        struct pollfd pfd[3] = {
            { .fd = ufd, .events = POLLIN },
            { .fd = sfd, .events = POLLIN },
            { .fd = rcfd, .events = POLLIN },
        };
        int timeout = compute_poll_timeout_ms(sys_bats, ufd >= 0);
        if (rescan_at) {
            int64_t left = rescan_at - base_monotonic_ms();
            int debounce = left <= 0 ? 0 : left > 150 ? 150 : (int)left;
            if (timeout < 0 || debounce < timeout) timeout = debounce;
        }
        int r = poll(pfd, 3, timeout);
        if (r > 0 && rcfd >= 0 && (pfd[2].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) &&
            base_inotify_name_changed(rcfd, rc_name))
            pending.reload = true;
        if (r > 0 && (pfd[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            fprintf(stderr, "battery-history: signal fd poll failed (events %#x)\n", (unsigned)pfd[1].revents);
            result = 1;
            break;
        }
        if (r > 0 && (pfd[1].revents & POLLIN) && base_signalfd_drain(sfd, dispatch_signal, &pending) < 0) {
            fprintf(stderr, "battery-history: cannot read pending signals: %s\n", strerror(errno));
            result = 1;
            break;
        }
        if (pending.stop) break;
        if (pending.resume) charge_suspending = false;
        if (pending.flush) charge_suspending = true;
        enum snapshot_mode next = r == 0 && !rescan_at ? SNAPSHOT_TICK : SNAPSHOT_NONE;
        if (r > 0 && ufd >= 0) {
            int overflow = 0;
            int uev = (pfd[0].revents & (POLLIN | POLLERR)) ? base_drain_uevents(ufd, "power_supply", &overflow) : 0;
            if (uev < 0 || (pfd[0].revents & (POLLHUP | POLLNVAL))) {
                close(ufd);
                ufd = -1;
                next = SNAPSHOT_SCAN;
            } else if (uev > 0 || overflow || (pfd[0].revents & POLLERR)) {
                /* Debounce the burst: firmware can publish the slot's identity,
                 * status and thresholds at different times around one event. */
                int64_t now = base_monotonic_ms();
                if (now >= 0) rescan_at = now + 150;
                else next = SNAPSHOT_SCAN;
            }
        }
        if (rescan_at && base_monotonic_ms() >= rescan_at) { rescan_at = 0; next = SNAPSHOT_SCAN; }
        reload_after_debounce |= pending.reload || pending.resume;
        if (!rescan_at && reload_after_debounce) next = SNAPSHOT_RELOAD;
        if (next != SNAPSHOT_NONE) sys_bats = record_snapshot(next);
        if (next == SNAPSHOT_RELOAD) {
            reload_after_debounce = false;
            flush_pending(NULL, bat_now_ts());
        }
        if (pending.flush) handle_low_power(BAT_LOW_POWER_SUSPEND);
        if (r < 0 && errno != EINTR) poll(NULL, 0, 100);
    }
    (void)unlink_history(BAT_SERVICE_PID_FILE, UNLINK_REL | UNLINK_ALLOW_ENOENT | UNLINK_WARN);
    if (handle_low_power(BAT_LOW_POWER_SHUTDOWN) != 0) result = 1;
    (void)unlink_history("charge-status", UNLINK_REL | UNLINK_ALLOW_ENOENT);
    base_close(rcfd);
    base_close(ufd);
    close(sfd);
    close(lockfd);
    return result;
}
