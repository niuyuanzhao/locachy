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
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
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
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "battery-controller.h"
#include "battery-history.h"
#include "battery-model-pins.h"
#include "battery-tflite.h"
#include "file-io.h"

/* Durability of an unlink in the history directory (writes go through
 * conf_write_atomic, which syncs the directory itself). */
static int bat_sync_history_dir(void)
{
    int fd = open(bat_history_dir(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

/* charge_behaviour has a separate software hysteresis and sleep-release policy. */
static int bat_write_charge_mode(const struct bat_device *b, const char *value,
                                 char *path, size_t size)
{
    char buf[40];
    int n = snprintf(buf, sizeof buf, "%s\n", value);
    if (n <= 0 || (size_t)n >= sizeof buf ||
        bat_path(path, size, "%s/%s/charge_behaviour", power_supply_root(), b->name) != 0)
        return -1;
    int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t written = write(fd, buf, (size_t)n);
    int closed = close(fd);
    return written == n && closed == 0 ? 0 : -1;
}

static const char *bat_charge_behaviour_name(enum bat_charge_behaviour bh)
{
    if (bh == BAT_BEHAV_AUTO) return "auto";
    if (bh == BAT_BEHAV_INHIBIT) return "inhibit-charge";
    return NULL;
}

/* Write "auto" or "inhibit-charge" to charge_behaviour, skipping the write when
 * already at target and verifying readback afterwards. Updates b's cached
 * charge_behaviour fields.
 *
 * A real kernel sysfs file receives a bare mode name ("auto\n" or
 * "inhibit-charge\n") and formats the full bracketed list on readback
 * ("auto [inhibit-charge]"). Device-free unit tests that back sysfs with plain
 * regular files may define BAT_CHARGE_BEHAVIOUR_AFTER_WRITE(path, mode) to
 * emulate that kernel readback formatting after the real write completes. */
#ifndef BAT_CHARGE_BEHAVIOUR_AFTER_WRITE
#define BAT_CHARGE_BEHAVIOUR_AFTER_WRITE(path, mode) ((void)0)
#endif

static int bat_write_charge_behaviour(struct bat_device *b,
                                      enum bat_charge_behaviour target)
{
    const char *mode = bat_charge_behaviour_name(target);
    char path[512];
    if (!b || !b->present || b->is_offline_pack || b->is_peripheral || !mode ||
        bat_probe_charge_behaviour(b, 1) != 0)
        return -1;
    if (b->charge_behaviour == target) return 0;
    if (bat_write_charge_mode(b, mode, path, sizeof path) != 0) return -1;
    BAT_CHARGE_BEHAVIOUR_AFTER_WRITE(path, mode);
    return bat_probe_charge_behaviour(b, 0) == 0 && b->charge_behaviour == target ? 0 : -1;
}

static int bat_save_pack_meta(const struct bat_device *b, int inserted, int64_t ts)
{
    if (!bat_safe_name(b->pack_id) || b->is_peripheral) return -1;
    (void)mkdir(bat_history_dir(), 0755);
    char path[560], buf[1024];
    if (bat_path(path, sizeof path, "%s/%s.meta", bat_history_dir(), b->pack_id) != 0) return -1;
    int len = snprintf(buf, sizeof buf,
                       "pack_id=%s\nslot=%s\ninserted=%d\nlast_seen=%lld\n"
                       "vendor=%s\nmodel=%s\nserial=%s\ntechnology=%s\n"
                       "capacity_decipct=%d\nenergy_now_mwh=%d\nenergy_full_mwh=%d\n"
                       "energy_design_mwh=%d\nvoltage_design_mv=%d\ncycles=%d\n",
                       b->pack_id, b->name, inserted ? 1 : 0, (long long)ts,
                       b->vendor, b->model, b->serial, b->technology,
                       b->capacity_decipct,
                       bat_milli(b->energy_now_wh, 1, -1), bat_milli(b->energy_full_wh, 0, -1),
                       bat_milli(b->energy_design_wh, 0, -1), bat_milli(b->voltage_design_v, 0, -1),
                       b->cycles);
    if (len <= 0 || (size_t)len >= sizeof buf) return -1;
    return conf_write_atomic(path, buf, (size_t)len, 0644);
}

/* Drop rows older than cutoff (column 1, or column 2 for events.tsv) and
 * republish the file through the one atomic writer. */
static void bat_compact_file(const char *path, int64_t cutoff)
{
    FILE *in = fopen(path, "r");
    if (!in) return;
    struct stat st;
    if (fstat(fileno(in), &st) != 0 || st.st_size < 0) {
        fclose(in);
        return;
    }
    size_t cap = (size_t)st.st_size + 1;
    char *buf = malloc(cap), line[256];
    if (!buf) {
        fclose(in);
        return;
    }
    size_t len = 0;
    int ok = 1;
    while (fgets(line, sizeof line, in)) {
        long long ts = 0;
        char kind[24];
        int keep = (sscanf(line, "%lld", &ts) == 1 && ts >= cutoff) ||
                   (sscanf(line, "%23[^\t]\t%lld", kind, &ts) == 2 && ts >= cutoff);
        if (!keep) continue;
        size_t n = strlen(line);
        if (len + n >= cap) { /* the file grew while compacting: keep it as it is */
            ok = 0;
            break;
        }
        memcpy(buf + len, line, n);
        len += n;
    }
    if (ferror(in)) ok = 0;
    fclose(in);
    if (ok && conf_write_atomic(path, buf, len, 0644) != 0)
        fprintf(stderr, "battery-history: cannot compact %s: %s\n", path, strerror(errno));
    free(buf);
}

/* The append writer of the sample and event logs: rows go to the end of
 * <history>/<name>.tsv (fopen "a", the directory created first); after the
 * rows, bat_append_close compacts a file past cap bytes through the one atomic
 * writer, keeping rows from ts - BAT_KEEP_SECONDS (no compaction for an
 * invalid ts). */
static FILE *bat_append_open(const char *name, char *path, size_t size)
{
    (void)mkdir(bat_history_dir(), 0755);
    return bat_path(path, size, "%s/%s.tsv", bat_history_dir(), name) == 0 ? fopen(path, "a") : NULL;
}

static int bat_append_close(FILE *f, int wrote, const char *path, int64_t ts, long cap)
{
    long pos = ftell(f);
    if (fclose(f) != 0 || !wrote) return -1;
    if (ts >= 946684800LL && pos > cap) bat_compact_file(path, ts - BAT_KEEP_SECONDS);
    return 0;
}

/* Append a batch of samples for pack_id in a single open/write/close. */
static int bat_append_samples_batch(const char *pack_id, const struct bat_sample *samples, int count)
{
    if (!bat_safe_name(pack_id)) return -1;
    if (count <= 0) return 0;
    char path[560];
    FILE *f = samples ? bat_append_open(pack_id, path, sizeof path) : NULL;
    if (!f) return -1;
    int64_t last_ts = 0;
    int rc = 0;
    for (int i = 0; i < count && rc >= 0; i++) {
        const struct bat_sample *s = &samples[i];
        if (s->ts < 946684800LL) continue;
        rc = fprintf(f, "%lld\t%d\t%d\t%d\t%d\t%c\t%d\t%d\n", (long long)s->ts, s->decipct, s->power_mw,
                     s->energy_mwh, s->voltage_mv, s->state, s->ac, !!s->ac_verified);
        if (rc >= 0) last_ts = s->ts;
    }
    return bat_append_close(f, rc >= 0, path, last_ts, BAT_COMPACT_BYTES);
}

static int bat_append_sample(const char *pack_id, const struct bat_sample *s)
{
    return s->ts < 946684800LL ? -1 : bat_append_samples_batch(pack_id, s, 1);
}

static int bat_append_handoff(const char *kind, int64_t ts, const char *slot,
                              const char *pack_a, int dpct_a,
                              const char *pack_b, int dpct_b)
{
    char path[560];
    FILE *f = ts >= 946684800LL ? bat_append_open("events", path, sizeof path) : NULL;
    if (!f) return -1;
    int rc = fprintf(f, "%s\t%lld\t%s\t%s\t%d\t%s\t%d\n",
                     kind, (long long)ts,
                     (slot && slot[0]) ? slot : "-",
                     (pack_a && pack_a[0]) ? pack_a : "-", dpct_a,
                     (pack_b && pack_b[0]) ? pack_b : "-", dpct_b);
    return bat_append_close(f, rc >= 0, path, ts, BAT_COMPACT_BYTES / 4);
}

#define BAT_FLUSH_INTERVAL_SEC 600   /* flush buffered .tsv samples every 10 min */
#define BAT_STATIC_REFRESH_SEC 1800  /* re-read static EC attrs every 30 min */
#define BAT_BUF_MAX 16               /* pending RAM samples per tracked pack */
#define BAT_POLL_ACTIVE_MS 60000     /* 60 s while charging/discharging */
#define BAT_POLL_SW_NEAR_CAP_MS 15000 /* 15 s only while SW-capped pack is actively charging near cap */
#define BAT_POLL_IDLE_AC_MS 300000   /* 5 min when AC online & all packs Full/Not charging */

static volatile sig_atomic_t stop_flag;
static volatile sig_atomic_t flush_flag;
static volatile sig_atomic_t reload_flag;

static void on_sig(int sig)
{
    if (sig == SIGUSR1) flush_flag = 1;
    else if (sig == SIGHUP) reload_flag = 1;
    else stop_flag = 1;
}

/* The fallback when no signalfd is available. */
static void install_signal_handlers(void)
{
    struct sigaction sa = { .sa_handler = on_sig };
    const int sigs[] = { SIGTERM, SIGINT, SIGUSR1, SIGHUP };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
}

struct slot_state {
    char slot[48];
    int occupied;
    int ever_seen;
    struct bat_device dev;
    int64_t last_sample_ts;
    char last_state;
    int last_ac, last_ac_verified;
    int meta_written;
    struct bat_device saved_meta;
    struct bat_sample pending[BAT_BUF_MAX];
    int npending;
    int64_t last_flush_ts;
    struct bat_charge_slot_status charge_status;
    int sw_target_end; /* active SW charge_behaviour cap (20..99) on AC, else -1 */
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
static int sw_near_cap_poll;
static int64_t last_full_scan_ts;
static int all_packs_idle_ac;
static int64_t last_observation, last_monotonic, last_boot_time;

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
static int alarm_wall_valid;
static double alarm_wall_boot;
static int64_t alarm_wall_ts;
static int64_t last_saved_hist[BAT_CTRL_SERIAL_MAX_I64];
static int last_saved_hist_len;

/* Boot-time seconds for the adaptive controller (monotonic, includes sleep).
 * Tests that inject LOCACHY_NOW_TS without LOCACHY_BOOT_SEC get a matching
 * synthetic boot clock so simulated time advances do not look like clock jumps;
 * tests that also set LOCACHY_BOOT_SEC control both axes independently. */
static double clock_sec(clockid_t clk)
{
    struct timespec ts;
    return clock_gettime(clk, &ts) == 0 ? (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 : -1.0;
}

static double current_boot_sec(int64_t wall_ts)
{
    const char *bov = getenv("LOCACHY_BOOT_SEC");
    if (bov && bov[0]) {
        char *end = NULL;
        errno = 0;
        double v = strtod(bov, &end);
        if (!errno && end != bov && *end == '\0' && isfinite(v) && v > 0.0) return v;
    }
    const char *wov = getenv("LOCACHY_NOW_TS");
    double v = (wov && wov[0]) ? (double)(wall_ts - 946684800LL) + 1.0 : clock_sec(CLOCK_BOOTTIME);
    return v > 1.0 ? v : 1.0;
}

/* Convert a controller boot-time deadline to Unix epoch seconds for charge-status.
 * Returns 0 when unbounded (target_boot_sec < 0 or non-finite). */
static int64_t boot_to_wall_ts(double target_boot_sec, int64_t now_wall_ts, double now_boot_sec)
{
    if (!isfinite(target_boot_sec) || target_boot_sec < 0.0) return 0;
    const char *wov = getenv("LOCACHY_NOW_TS"), *bov = getenv("LOCACHY_BOOT_SEC");
    double base_wall = (double)now_wall_ts, base_boot = now_boot_sec;
    if (!(wov && wov[0]) && !(bov && bov[0])) {
        double rt = clock_sec(CLOCK_REALTIME), bt = clock_sec(CLOCK_BOOTTIME);
        if (rt >= 0.0 && bt >= 0.0) { base_wall = rt; base_boot = bt; }
    }
    double delta = target_boot_sec - base_boot;
    if (!isfinite(delta)) return 0;
    int64_t ts = (int64_t)llround(base_wall + delta);
    return ts > 0 ? ts : 0;
}

struct charge_config {
    int start, end, adaptive;
    int64_t full_until;
};

static struct charge_config charge_cfg = { .start = -1, .end = -1 };
static int64_t cancelled_full_until;
static int intent_loaded, intent_error;
static unsigned long long suspend_ack_seq;

static void on_charge_rc(const char *name, const char *value, void *arg)
{
    struct charge_config *cfg = arg;
    if (!value || !value[0]) return;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(value, &end, 10);
    if (errno || end == value || *end != '\0') return;
    if (strcmp(name, "battery_charge_start") == 0 && v >= 0 && v <= 99) cfg->start = (int)v;
    else if (strcmp(name, "battery_charge_end") == 0 && v >= 20 && v <= 100) cfg->end = (int)v;
    else if (strcmp(name, "battery_charge_adaptive") == 0) cfg->adaptive = v == 1;
    else if (strcmp(name, "battery_charge_full_until") == 0 && v >= 0) cfg->full_until = v;
}

static void read_charge_config(void)
{
    struct charge_config cfg = { .start = -1, .end = -1 };
    const char *rc_path = getenv("LOCACHY_RC_CONF");
    int rc = (rc_path && rc_path[0])
             ? conf_read(rc_path, on_charge_rc, &cfg)
             : rc_read(on_charge_rc, &cfg);
    if (rc == 0 || errno == ENOENT) charge_cfg = cfg; /* a missing file means the defaults */
}

/* A baseline belongs to this pack in this slot, not to whichever pack is
 * inserted next. Keep it separate from historical .meta files, which are
 * rewritten for ordinary samples and are only keyed by pack.
 *
 * Line 4 format (backwards-compatible):
 *   Hardware threshold:  <start> <end> <start_attr|-> charge_control_end_threshold
 *   Software behaviour:  -1 -1 <saved_behaviour> charge_behaviour */
static const char charge_start_attr[] = "charge_control_start_threshold";
static const char charge_end_attr[] = "charge_control_end_threshold";

struct charge_baseline {
    int is_behaviour;
    int start, end;
};

/* Is the pack in the slot still the one the baseline was saved for? */
static int charge_identity_matches(const struct bat_device *b)
{
    const char *root = power_supply_root();
    int ok;
    long long present = power_supply_read_ll(root, b->name, "present", &ok);
    if (ok && present != 1) return 0;
    struct bat_device now;
    bat_device_init(&now);
    bat_read_identity(root, b->name, &now);
    return bat_same_identity(&now, b);
}

static int valid_saved_behaviour_token(const char *tok)
{
    if (!tok || !tok[0] || !isalnum((unsigned char)tok[0]) || strlen(tok) >= 32) return 0;
    for (const unsigned char *p = (const unsigned char *)tok; *p; p++) {
        if (!(isalnum(*p) || *p == '-' || *p == '_')) return 0;
    }
    return 1;
}

/* <history>/.charge-<slot>.<pack> into path, then the baseline in it:
 * 0 = not saved, 1 = valid saved baseline, -1 = unreadable/conflicting. */
static int load_charge_baseline(const struct bat_device *b, char *path, size_t size, struct charge_baseline *saved)
{
    memset(saved, 0, sizeof *saved);
    if (!bat_safe_name(b->name) || !bat_safe_name(b->pack_id) ||
        bat_path(path, size, "%s/.charge-%s.%s", bat_history_dir(), b->name, b->pack_id) != 0)
        return -1;
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    const char *want[3] = { b->vendor, b->model, b->serial };
    char line[66], start_attr[40], end_attr[40];
    int ok = 1;
    for (int i = 0; ok && i < 3; i++) {
        char *nl = fgets(line, sizeof line, f) ? strchr(line, '\n') : NULL;
        if (!nl) ok = 0;
        else { *nl = '\0'; ok = strcmp(line, want[i]) == 0; }
    }
    if (ok && (ok = fscanf(f, "%d %d %39s %39s", &saved->start, &saved->end, start_attr, end_attr) == 4)) {
        saved->is_behaviour = strcmp(end_attr, "charge_behaviour") == 0;
        ok = saved->is_behaviour
             ? saved->start == -1 && saved->end == -1 && valid_saved_behaviour_token(start_attr)
             : saved->start >= -1 && saved->start < saved->end && saved->end > 0 && saved->end <= 100 &&
               strcmp(end_attr, charge_end_attr) == 0 &&
               strcmp(start_attr, saved->start < 0 ? "-" : charge_start_attr) == 0;
    }
    fclose(f);
    return ok ? 1 : -1;
}

/* The one baseline writer: the identity lines, then "<start> <end> <a> <c>". */
static int write_baseline(const struct bat_device *b, const char *path, int start, int end,
                          const char *a, const char *c)
{
    char buf[320];
    int len = snprintf(buf, sizeof buf, "%s\n%s\n%s\n%d %d %s %s\n",
                       b->vendor, b->model, b->serial, start, end, a, c);
    return len > 0 && (size_t)len < sizeof buf ? conf_write_atomic(path, buf, (size_t)len, 0600) : -1;
}

/* ---- Model verification gate (fail closed) ---- */

static int sha512_matches_hex(const unsigned char *buf, size_t len, const char *expected_hex)
{
    unsigned char expected[64], actual[EVP_MAX_MD_SIZE];
    size_t expected_len, actual_len;
    return expected_hex && strlen(expected_hex) == 2 * sizeof expected &&
           OPENSSL_hexstr2buf_ex(expected, sizeof expected, &expected_len, expected_hex, '\0') &&
           expected_len == sizeof expected &&
           EVP_Q_digest(NULL, "SHA512", NULL, buf, len, actual, &actual_len) &&
           actual_len == sizeof expected && CRYPTO_memcmp(actual, expected, sizeof expected) == 0;
}

/* The one reader for pinned binary state: the regular file name (relative to
 * dirfd) whole into buf, 1..max bytes in a multiple of unit. O_NOFOLLOW refuses
 * symlinks; O_NONBLOCK avoids blocking on a planted FIFO. Returns the length,
 * or -1 with the reason in why; errno is ENOENT only for a missing file. */
static ssize_t read_regular_file(int dirfd, const char *name, void *buf, size_t max, size_t unit,
                                 char *why, size_t whysize)
{
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        snprintf(why, whysize, "%s", strerror(e));
        errno = e;
        return -1;
    }
    struct stat st;
    ssize_t n = -1;
    why[0] = '\0';
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
        snprintf(why, whysize, "not a regular file");
    else if (st.st_size <= 0 || (uintmax_t)st.st_size > (uintmax_t)max || (size_t)st.st_size % unit)
        snprintf(why, whysize, "unexpected size %lld bytes", (long long)st.st_size);
    else {
        n = base_read_regular_fd(fd, buf, (size_t)st.st_size + 1);
        if (n < 0) snprintf(why, whysize, "read error: %s", strerror(errno));
        else if (n != (ssize_t)st.st_size) snprintf(why, whysize, "truncated read");
    }
    close(fd);
    if (!why[0]) return n;
    errno = EINVAL;
    return -1;
}

static enum model_gate_state read_verified_artifact(int dirfd, const char *name,
                                                    size_t expected_size,
                                                    const char *expected_sha512,
                                                    unsigned char **out_buf)
{
    char why[96];
    *out_buf = NULL;
    if (!name || !name[0] || expected_size == 0)
        return MODEL_GATE_INVALID;
    unsigned char *buf = malloc(expected_size + 1);
    /* Without a buffer, max 0 still tells a missing file from any other. */
    ssize_t n = read_regular_file(dirfd, name, buf, buf ? expected_size : 0, 1, why, sizeof why);
    if (n < 0 && errno == ENOENT) {
        free(buf);
        return MODEL_GATE_MISSING;
    }
    if (n != (ssize_t)expected_size || !sha512_matches_hex(buf, expected_size, expected_sha512)) {
        free(buf);
        return MODEL_GATE_INVALID;
    }
    *out_buf = buf;
    return MODEL_GATE_READY;
}

/* Hold, release and failed-prediction state of the current plug. */
static void reset_plug_tracking(void)
{
    plug_phase = PLUG_IDLE;
    alarm_wall_valid = 0;
}

static void unload_adaptive_model(void)
{
    if (adaptive_model) bat_model_free(adaptive_model);
    adaptive_model = NULL;
    loaded_model_pins = NULL;
}

/* Verify both pinned artifacts in <history_dir>/model on startup, SIGHUP, and
 * each adaptive evaluation. Never downloads anything. Invalid takes precedence
 * over missing; any parse error in bat_model_load maps to MODEL_GATE_INVALID. */
static enum model_gate_state model_gate_check(int force_reload)
{
    const struct bat_model_pin_spec *pins = active_model_pins;
    char mdir[560];
    if (bat_path(mdir, sizeof mdir, "%s/model", bat_history_dir()) != 0) {
        unload_adaptive_model();
        return MODEL_GATE_INVALID;
    }
    int dfd = open(mdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) {
        unload_adaptive_model();
        return errno == ENOENT ? MODEL_GATE_MISSING : MODEL_GATE_INVALID;
    }

    unsigned char *tfl_buf = NULL, *pb_buf = NULL;
    enum model_gate_state r_tfl = read_verified_artifact(
        dfd, pins->tflite_name, pins->tflite_size, pins->tflite_sha512, &tfl_buf);
    enum model_gate_state r_pb = read_verified_artifact(
        dfd, pins->preproc_name, pins->preproc_size, pins->preproc_sha512, &pb_buf);
    close(dfd);

    enum model_gate_state r = MODEL_GATE_READY;
    struct bat_model *loaded = NULL;
    if (r_tfl == MODEL_GATE_INVALID || r_pb == MODEL_GATE_INVALID)
        r = MODEL_GATE_INVALID;
    else if (r_tfl == MODEL_GATE_MISSING || r_pb == MODEL_GATE_MISSING)
        r = MODEL_GATE_MISSING;
    else if ((force_reload || !adaptive_model || loaded_model_pins != pins) &&
             bat_model_load(&loaded, tfl_buf, pins->tflite_size, pb_buf, pins->preproc_size) != 0)
        r = MODEL_GATE_INVALID;
    else if (loaded) { /* replace the loaded model only with a verified, parsed one */
        unload_adaptive_model();
        adaptive_model = loaded;
        loaded_model_pins = pins;
    }
    free(tfl_buf);
    free(pb_buf);
    if (r != MODEL_GATE_READY) unload_adaptive_model();
    return r;
}

/* ---- Controller history persistence (/var/lib/locachy/battery/charge-history-<pack_id>.bin) ---- */

static int ctrl_history_path(const char *pack_id, char *path, size_t cap)
{
    return bat_safe_name(pack_id) ? bat_path(path, cap, "%s/charge-history-%s.bin", bat_history_dir(), pack_id) : -1;
}

static int save_ctrl_history(void)
{
    /* Persisted only while adaptive charging is opted in: users who have not
     * opted in get no new files, and their curves and limits are unchanged. */
    if (!charge_cfg.adaptive || !adaptive_ctrl_ready || !bat_safe_name(adaptive_ctrl_pack_id))
        return 0;

    int64_t buf[BAT_CTRL_SERIAL_MAX_I64];
    int n = bat_ctrl_serialize_history(&adaptive_ctrl, buf, BAT_CTRL_SERIAL_MAX_I64);
    if (n <= 0)
        return -1;
    if (n == last_saved_hist_len &&
        memcmp(buf, last_saved_hist, (size_t)n * sizeof(int64_t)) == 0)
        return 0;

    char path[560];
    if (ctrl_history_path(adaptive_ctrl_pack_id, path, sizeof path) != 0)
        return -1;

    (void)mkdir(bat_history_dir(), 0755);
    if (conf_write_atomic(path, buf, (size_t)n * sizeof(int64_t), 0600) != 0) {
        fprintf(stderr, "battery-history: cannot save %s: %s\n", path, strerror(errno));
        return -1;
    }
    memcpy(last_saved_hist, buf, (size_t)n * sizeof(int64_t));
    last_saved_hist_len = n;
    return 0;
}

/* Returns 1 if a valid persisted history was loaded into c, 0 if starting empty. */
static int load_ctrl_history(struct bat_ctrl *c, const char *pack_id,
                             const struct bat_ctrl_power *power,
                             int64_t wall_sec, double boot_sec)
{
    char path[560], why[96];
    if (ctrl_history_path(pack_id, path, sizeof path) != 0)
        return 0;
    /* Extra element provides the spare NUL byte required by base_read_regular_fd. */
    int64_t buf[BAT_CTRL_SERIAL_MAX_I64 + 1];
    ssize_t bytes = read_regular_file(AT_FDCWD, path, buf, BAT_CTRL_SERIAL_MAX_I64 * sizeof buf[0],
                                      sizeof buf[0], why, sizeof why);
    if (bytes < 0) {
        if (errno != ENOENT) fprintf(stderr, "battery-history: ignoring %s: %s\n", path, why);
        return 0;
    }
    size_t n_elems = (size_t)bytes / sizeof(int64_t);
    if (bat_ctrl_deserialize_history(c, buf, n_elems, power, wall_sec, boot_sec) != 0) {
        fprintf(stderr, "battery-history: ignoring %s: invalid charge history contents\n", path);
        return 0;
    }
    memcpy(last_saved_hist, buf, (size_t)bytes);
    last_saved_hist_len = (int)n_elems;
    return 1;
}

static void reset_adaptive_controller(int save_before_reset)
{
    if (save_before_reset && adaptive_ctrl_ready)
        (void)save_ctrl_history();
    memset(&adaptive_ctrl, 0, sizeof adaptive_ctrl);
    adaptive_ctrl_ready = 0;
    adaptive_ctrl_pack_id[0] = '\0';
    reset_plug_tracking();
    last_saved_hist_len = 0;
}

static void adaptive_cleanup(void)
{
    reset_adaptive_controller(0);
    unload_adaptive_model();
}

static struct bat_ctrl_power ctrl_power_from_device(const struct bat_device *b,
                                                    const struct power_supply_ac *ac)
{
    double pct = (double)b->capacity_decipct / 10.0;
    if (pct < 0.0) pct = 0.0;
    if (pct > 100.0) pct = 100.0;
    return (struct bat_ctrl_power){
        .ac_connected = (ac->system == POWER_AC_ONLINE),
        .battery_full = (strcmp(b->status, "Full") == 0),
        .battery_pct = pct,
        .display_battery_pct = pct,
    };
}

/* Ensure the single bat_ctrl instance is bound to pack b->pack_id.
 * Initializes with enabled=false so callers explicitly engage adaptive mode
 * via bat_ctrl_set_config once hardware support and the model gate both pass
 * (which also triggers initial evaluation when already plugged into AC). */
static void ensure_ctrl_for_pack(const struct bat_device *b,
                                 const struct bat_ctrl_power *pwr,
                                 int64_t wall_sec, double boot_sec)
{
    if (adaptive_ctrl_ready && strcmp(adaptive_ctrl_pack_id, b->pack_id) == 0) return;
    if (adaptive_ctrl_ready) reset_adaptive_controller(1);

    struct bat_ctrl_config cfg;
    bat_ctrl_default_config(&cfg);
    cfg.enabled = false;
    (void)bat_ctrl_init(&adaptive_ctrl, &cfg);
    snprintf(adaptive_ctrl_pack_id, sizeof adaptive_ctrl_pack_id, "%s", b->pack_id);
    adaptive_ctrl_ready = 1;
    if (!load_ctrl_history(&adaptive_ctrl, b->pack_id, pwr, wall_sec, boot_sec))
        (void)bat_ctrl_on_power(&adaptive_ctrl, pwr, wall_sec, boot_sec);
}

static void track_charge_decision(struct bat_ctrl_decision d)
{
    if (d.action == BAT_CTRL_ACTION_RESUME && plug_phase == PLUG_HOLD) plug_phase = PLUG_TOP_UP;
}

/* Build the 201 ChromiumOS RankerExample features, run inference, and deliver
 * the result to adaptive_ctrl. Any failure calls bat_ctrl_on_prediction(false)
 * (controller stop path -> normal/manual charging, never hold). */
static void run_adaptive_prediction(int64_t wall_sec, double boot_sec)
{
    struct bat_ctrl_context ctx;
    bat_ctrl_default_context(&ctx);
    time_t tt = (time_t)wall_sec;
    struct tm tmv;
    if ((int64_t)tt == wall_sec && localtime_r(&tt, &tmv) != NULL) {
        ctx.local_hour = tmv.tm_hour;
        ctx.local_minute = tmv.tm_min;
        ctx.day_of_week = tmv.tm_wday;
        ctx.day_of_month = tmv.tm_mday;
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

    struct bat_ctrl_decision d = bat_ctrl_on_prediction(&adaptive_ctrl, ok, ok ? probs : NULL, wall_sec, boot_sec);
    if (!ok) {
        plug_phase = PLUG_FAILED;
        fprintf(stderr, "battery-history: adaptive prediction failed (controller=%s); "
                        "falling back to manual/baseline limits\n",
                bat_ctrl_state_name(adaptive_ctrl.state));
    } else {
        track_charge_decision(d);
    }
}

/* The writer never edits rc.conf. A consumed request cannot re-arm after
 * replug, a daemon restart, or a clock step back through its expiry. */
static int64_t charge_full_until(const struct power_supply_ac *ac, int64_t now)
{
    if (!charge_cfg.full_until) return 0;
    char path[560];
    if (bat_path(path, sizeof path, "%s/charge-cancelled", bat_history_dir()) != 0) {
        intent_error = 1;
        return 0;
    }
    if (!intent_loaded || intent_error) {
        FILE *f = fopen(path, "r");
        if (!f) {
            intent_error = errno != ENOENT;
        } else {
            long long until;
            intent_error = fscanf(f, "%lld", &until) != 1 || until < 0;
            if (!intent_error && until > cancelled_full_until) cancelled_full_until = until;
            fclose(f);
        }
        intent_loaded = 1;
    }
    int64_t until = charge_cfg.full_until;
    if (intent_error || until <= cancelled_full_until) return 0;
    if (until > now && until - now <= BAT_CHARGE_FULL_SECONDS && ac->system == POWER_AC_ONLINE)
        return until;
    if (until - now > BAT_CHARGE_FULL_SECONDS) return 0;

    char text[32];
    int len = snprintf(text, sizeof text, "%lld\n", (long long)until);
    int ok = len > 0 && (size_t)len < sizeof text &&
             conf_write_atomic(path, text, (size_t)len, 0600) == 0;
    if (ok) cancelled_full_until = until;
    intent_error = !ok;
    return 0;
}

static struct slot_state *get_slot(const char *slot_name, int create)
{
    for (int i = 0; i < nslots; i++) {
        if (strcmp(slots[i].slot, slot_name) == 0) return &slots[i];
    }
    if (!create || nslots >= BAT_MAX_DEVICES) return NULL;
    struct slot_state *s = &slots[nslots++];
    memset(s, 0, sizeof *s);
    snprintf(s->slot, sizeof s->slot, "%s", slot_name);
    s->last_ac = -1;
    return s;
}

static int restore_slot(const struct bat_device *b, int ins, void *arg)
{
    (void)arg;
    if (!b->name[0]) return 0;
    any_prior_pack = 1;
    struct slot_state *sl = get_slot(b->name, 1);
    if (sl) sl->ever_seen = 1;
    if (ins && sl && (!sl->occupied || b->last_seen_ts >= sl->dev.last_seen_ts)) {
        sl->occupied = 1;
        sl->dev = *b;
        sl->dev.is_offline_pack = 0;
    }
    return 0;
}

/* Restore previously inserted packs per slot from .meta files so cold-swaps
 * across hibernate/reboot are detected on startup. */
static void load_previous_slots(void)
{
    bat_each_meta(restore_slot, NULL);
}

static int pack_meta_changed(const struct slot_state *sl, const struct bat_device *b)
{
    if (!sl->meta_written) return 1;
    const struct bat_device *m = &sl->saved_meta;
    return strcmp(m->pack_id, b->pack_id) != 0 ||
           strcmp(m->name, b->name) != 0 ||
           !bat_same_identity(m, b) ||
           strcmp(m->technology, b->technology) != 0 ||
           bat_milli(m->energy_full_wh, 0, -1) != bat_milli(b->energy_full_wh, 0, -1) ||
           bat_milli(m->energy_design_wh, 0, -1) != bat_milli(b->energy_design_wh, 0, -1) ||
           bat_milli(m->voltage_design_v, 0, -1) != bat_milli(b->voltage_design_v, 0, -1) ||
           m->cycles != b->cycles ||
           m->has_start_thresh != b->has_start_thresh ||
           m->has_end_thresh != b->has_end_thresh ||
           m->start_thresh != b->start_thresh ||
           m->end_thresh != b->end_thresh;
}

static void save_slot_meta(struct slot_state *sl, int inserted, int64_t ts)
{
    if (bat_save_pack_meta(&sl->dev, inserted, ts) == 0) {
        sl->meta_written = inserted ? 1 : 0;
        sl->saved_meta = sl->dev;
    }
}

static void flush_slot_samples(struct slot_state *sl, int64_t now_ts)
{
    if (sl->npending <= 0) return;
    if (bat_append_samples_batch(sl->dev.pack_id, sl->pending, sl->npending) == 0) {
        sl->npending = 0;
        sl->last_flush_ts = now_ts;
    }
}

static void flush_all_pending(int64_t now_ts)
{
    for (int j = 0; j < nslots; j++) {
        struct slot_state *sl = &slots[j];
        if (!sl->occupied) continue;
        flush_slot_samples(sl, now_ts);
        if (now_ts >= 946684800LL)
            save_slot_meta(sl, 1, sl->dev.last_seen_ts > 0 ? sl->dev.last_seen_ts : now_ts);
    }
    (void)save_ctrl_history();
}

static void note_sample(struct slot_state *sl, const struct bat_sample *s)
{
    sl->last_sample_ts = s->ts;
    sl->last_state = s->state;
    sl->last_ac = s->ac;
    sl->last_ac_verified = s->ac_verified;
}

/* Buffered in the daemon; written at once otherwise, when immediate, or when the
 * buffer stays full after a flush. */
static void queue_slot_sample(struct slot_state *sl, const struct bat_sample *s, int immediate)
{
    int buffered = daemon_mode && !immediate;
    if (buffered && sl->npending >= BAT_BUF_MAX) flush_slot_samples(sl, s->ts);
    if (buffered && sl->npending < BAT_BUF_MAX) {
        sl->pending[sl->npending++] = *s;
        note_sample(sl, s);
        if (sl->last_flush_ts == 0) sl->last_flush_ts = s->ts;
        if (sl->npending >= BAT_BUF_MAX || s->ts - sl->last_flush_ts >= BAT_FLUSH_INTERVAL_SEC)
            flush_slot_samples(sl, s->ts);
        return;
    }
    if (!buffered) flush_slot_samples(sl, s->ts);
    if (bat_append_sample(sl->dev.pack_id, s) == 0) {
        note_sample(sl, s);
        sl->last_flush_ts = s->ts;
    }
}

static void unlink_history_file(const char *name, int warn)
{
    char path[560];
    if (bat_path(path, sizeof path, "%s/%s", bat_history_dir(), name) == 0 &&
        unlink(path) != 0 && errno != ENOENT && warn)
        fprintf(stderr, "battery-history: cannot remove %s: %s\n", path, strerror(errno));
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
    char path[560], text[64 + BAT_MAX_DEVICES * 224];
    if (bat_path(path, sizeof path, "%s/charge-status", bat_history_dir()) != 0) return;
    size_t len = 0;
    int w = snprintf(text, sizeof text, "%d %lld %d\n", status->adaptive,
                     (long long)status->full_until, status->nslots);
    if (w <= 0 || (size_t)w >= sizeof text) return;
    len = (size_t)w;
    for (int i = 0; i < status->nslots; i++) {
        const struct bat_charge_slot_status *s = &status->slots[i];
        w = snprintf(text + len, sizeof text - len, "%s %s %s %d %d %lld\n", s->slot, s->pack_id,
                     s->state, s->requested_end, s->actual_end, (long long)s->release_ts);
        if (w <= 0 || (size_t)w >= sizeof text - len) return;
        len += (size_t)w;
    }
    if (conf_write_atomic(path, text, len, 0644) != 0)
        fprintf(stderr, "battery-history: cannot publish %s: %s\n", path, strerror(errno));
}

static void charge_sample(const struct bat_device *b, const struct power_supply_ac *ac,
                          int64_t now, struct bat_sample *s)
{
    bat_sample_from_device(b, ac->system == POWER_AC_UNKNOWN ? ac->online :
                           ac->system == POWER_AC_ONLINE, now, s);
    s->ac_verified = ac->system != POWER_AC_UNKNOWN;
}

/* Disable adaptive charging in the controller if it is currently enabled. */
static void ctrl_disable_if_enabled(int supported, int64_t now_ts, double boot_sec)
{
    if (!adaptive_ctrl_ready) return;
    if (adaptive_ctrl.cfg.enabled || adaptive_ctrl.cfg.supported != (supported != 0)) {
        struct bat_ctrl_config cfg = adaptive_ctrl.cfg;
        cfg.supported = (supported != 0);
        cfg.enabled = false;
        (void)bat_ctrl_set_config(&adaptive_ctrl, &cfg, now_ts, boot_sec);
    }
    reset_plug_tracking();
}

/* Limit changes share the base transaction; keep the slot's readback for
 * reporting even when an EC accepted only part of a requested change. */
static int bat_apply_thresholds_to(struct bat_device *b, int start, int end)
{
    if (!b->present || b->is_offline_pack || b->is_peripheral || start > 100 || end > 100) return -1;
    struct power_supply_limits wanted = { .start_pct = start, .end_pct = end };
    if (b->has_start_thresh && start >= 0) wanted.valid |= POWER_LIMIT_START;
    if (b->has_end_thresh && end > 0) wanted.valid |= POWER_LIMIT_END;
    if (!wanted.valid) return 0;
    struct power_supply_limits actual;
    int rc = power_supply_set_limits(NULL, b->name, &wanted, &actual);
    b->start_thresh = actual.start_pct;
    b->end_thresh = actual.end_pct;
    return rc;
}

/* Restore the manual limits over the saved EC baseline of the same pack, then
 * drop the baseline. 0, or -1 (the baseline stays). */
static int restore_hw_baseline(struct bat_device *b, const struct charge_baseline *saved, const char *path)
{
    int start = charge_cfg.start >= 0 ? charge_cfg.start : saved->start;
    int end = charge_cfg.end >= 0 ? charge_cfg.end : saved->end;
    if (saved->is_behaviour || !b->has_end_thresh || ((saved->start >= 0) != b->has_start_thresh) ||
        !charge_identity_matches(b) || bat_apply_thresholds_to(b, start, end) != 0)
        return -1;
    return unlink(path) != 0 || bat_sync_history_dir() != 0 ? -1 : 0;
}

/* Apply a managed threshold pair (HOLD, TOP-UP, or FULL) through the existing
 * EC-safe writer, saving the pack's pre-managed baseline on first write.
 * Returns 0 on success, -1 on readback/identity/baseline/write failure. */
static int apply_managed_thresholds(struct bat_device *b, int have,
                                    const struct charge_baseline *saved,
                                    const char *baseline_path,
                                    int start, int end,
                                    struct bat_charge_slot_status *s)
{
    s->requested_end = end;
    if (have && saved->is_behaviour)
        return -1;
    if (!b->has_start_thresh) start = -1;
    struct power_supply_limits current;
    unsigned required = POWER_LIMIT_END | (b->has_start_thresh ? POWER_LIMIT_START : 0);
    if (power_supply_read_limits(NULL, b->name, &current) < 0 || (required & ~current.valid) ||
        (b->has_start_thresh && current.start_pct >= current.end_pct))
        return -1;
    b->start_thresh = current.start_pct;
    b->end_thresh = current.end_pct;
    if ((b->has_start_thresh && b->start_thresh != start) || b->end_thresh != end) {
        int saved_start = b->has_start_thresh ? b->start_thresh : -1;
        if (!charge_identity_matches(b) || (have && ((saved->start >= 0) != b->has_start_thresh)) ||
            (!have && write_baseline(b, baseline_path, saved_start, b->end_thresh,
                                     saved_start < 0 ? "-" : charge_start_attr, charge_end_attr) != 0) ||
            bat_apply_thresholds_to(b, start, end) != 0)
            return -1;
    }
    return 0;
}

/* Release software charge_behaviour back to "auto" and unlink our .charge-*
 * baseline marker. When force_auto is 0, only an active inhibit-charge (e.g.
 * orphaned after a crash) or an owned baseline triggers a write to "auto". */
static int sw_release_behaviour(struct bat_device *b, int have,
                                const struct charge_baseline *saved,
                                const char *baseline_path, int force_auto)
{
    if ((have && !saved->is_behaviour) || bat_probe_charge_behaviour(b, 1) != 0) return -1;
    enum bat_charge_behaviour cur = b->charge_behaviour;

    /* Releasing an inhibit is always safe, so it is written before any identity
     * check; the baseline (keyed to this pack) is only removed for the same pack. */
    int need_auto = (cur == BAT_BEHAV_INHIBIT) || (cur != BAT_BEHAV_AUTO && (have || force_auto));
    if (need_auto && bat_write_charge_behaviour(b, BAT_BEHAV_AUTO) != 0) return -1;
    if (have && (!charge_identity_matches(b) || (unlink(baseline_path) != 0 && errno != ENOENT) ||
                 bat_sync_history_dir() != 0))
        return -1;
    return 0;
}

/* Software hysteresis enforcer for BAT_CTL_SW_BEHAVIOUR:
 *   pct >= end         -> inhibit-charge (recording .charge-* baseline first)
 *   pct <= start       -> auto (unlinking .charge-*)
 *   start < pct < end  -> preserve current auto / inhibit-charge (no chatter)
 * Never latches inhibit-charge when off AC, in --once mode, or at end >= 100. */
static int sw_enforce_cap(struct bat_device *b, const struct power_supply_ac *ac,
                          int have, const struct charge_baseline *saved,
                          const char *baseline_path, int start, int end,
                          int *actual_end_out)
{
    *actual_end_out = -1;
    if ((have && !saved->is_behaviour) || end < 20 || end > 100) return -1;

    if (ac->system != POWER_AC_ONLINE || !sw_behaviour_allow_inhibit || end >= 100) {
        if (sw_release_behaviour(b, have, saved, baseline_path, end >= 100) != 0) return -1;
        if (end >= 100 && ac->system == POWER_AC_ONLINE) *actual_end_out = 100;
        return 0;
    }

    if (start < 0) start = bat_default_start(end);
    if (start >= end) start = end - 1;
    if (bat_probe_charge_behaviour(b, 1) != 0) return -1;
    enum bat_charge_behaviour cur = b->charge_behaviour;
    int pct = b->capacity_pct;
    if (pct >= end || (pct > start && cur == BAT_BEHAV_INHIBIT)) {
        /* At the cap, or inhibited inside the band: hold inhibit-charge. The
         * baseline records what firmware reported before LOCachy took control. */
        if (cur != BAT_BEHAV_INHIBIT || !have) {
            const char *pre = cur == BAT_BEHAV_INHIBIT ? "auto" : b->charge_behaviour_active;
            if (!charge_identity_matches(b) ||
                (!have && (!valid_saved_behaviour_token(pre) ||
                           write_baseline(b, baseline_path, -1, -1, pre, "charge_behaviour") != 0)) ||
                (cur != BAT_BEHAV_INHIBIT && bat_write_charge_behaviour(b, BAT_BEHAV_INHIBIT) != 0))
                return -1;
        }
    } else if (pct <= start || cur != BAT_BEHAV_AUTO) {
        /* At the floor, or neither auto nor inhibit inside the band: release.
         * Auto inside the band writes nothing; a baseline stays for the next cap. */
        if (sw_release_behaviour(b, have, saved, baseline_path, 1) != 0) return -1;
    }
    *actual_end_out = end;
    return 0;
}

/* Fail-safe release for every occupied BAT_CTL_SW_BEHAVIOUR slot before sleep,
 * hibernate, or service exit so the EC is never left inhibiting charge.
 * Returns the number of slots whose release could not be confirmed; each
 * failure is logged with its slot and marked "error" in charge-status. */
static int release_all_sw_behaviour(void)
{
    int failures = 0;
    for (int j = 0; j < nslots; j++) {
        struct slot_state *sl = &slots[j];
        struct bat_device *b = &sl->dev;
        struct power_supply_limits limits;
        if (!sl->occupied || bat_charge_control_kind(b) != BAT_CTL_SW_BEHAVIOUR ||
            power_supply_read_limits(NULL, b->name, &limits) < 0 || (limits.present & POWER_LIMIT_END))
            continue;
        char path[560];
        struct charge_baseline saved = { 0 };
        int have = load_charge_baseline(b, path, sizeof path, &saved);
        if (have < 0 || (have && !saved.is_behaviour)) have = 0;
        if (sw_release_behaviour(b, have, &saved, path, have) != 0) {
            failures++;
            fprintf(stderr, "battery-history: %s: could not release inhibit-charge before sleep or exit; "
                            "charging may stay inhibited until the service runs again\n", b->name);
            snprintf(sl->charge_status.state, sizeof sl->charge_status.state, "error");
            sl->charge_status.actual_end = -1;
        }
        sl->sw_target_end = -1;
    }
    return failures;
}

/* Write a short status/pid text file under bat_history_dir() atomically. */
static int write_history_text(const char *name, const char *text, mode_t mode, const char *err_fmt)
{
    char path[560];
    if (bat_path(path, sizeof path, "%s/%s", bat_history_dir(), name) != 0) {
        if (err_fmt) fprintf(stderr, err_fmt, name, strerror(ENAMETOOLONG));
        return -1;
    }
    if (conf_write_atomic(path, text, strlen(text), mode) != 0) {
        if (err_fmt) fprintf(stderr, err_fmt, path, strerror(errno));
        return -1;
    }
    return 0;
}

/* Convert charge_alarm_at to a stable Unix timestamp, caching across routine
 * polls so sub-second realtime/boottime skew does not rewrite charge-status. */
static int64_t stable_release_ts(double charge_alarm_at, int64_t now_wall, double now_boot,
                                 int clock_stepped)
{
    if (!isfinite(charge_alarm_at) || charge_alarm_at < 0.0) {
        alarm_wall_valid = 0;
        return 0;
    }
    if (!alarm_wall_valid || clock_stepped || fabs(charge_alarm_at - alarm_wall_boot) > 0.5) {
        alarm_wall_boot = charge_alarm_at;
        alarm_wall_ts = boot_to_wall_ts(charge_alarm_at, now_wall, now_boot);
        alarm_wall_valid = 1;
    }
    return alarm_wall_ts;
}

enum charge_event { CHARGE_SAMPLE, CHARGE_SUSPEND };
enum charge_effect { CHARGE_NONE, CHARGE_MANUAL, CHARGE_CAP, CHARGE_FINISH, CHARGE_RELEASE, CHARGE_RESAMPLE };

struct charge_snapshot {
    const struct bat_device *dev;
    const struct power_supply_ac *ac;
    int64_t wall, full_until;
    double boot;
    bool reload_model, clock_stepped, single_pack, software_cap, broken_threshold, have_baseline, manual;
};

struct charge_plan {
    const char *state;
    enum charge_effect effect;
    int start, end;
    int64_t release_ts;
};

/* Plan from verified power and controller state before changing the pack. */
static struct charge_plan charge_plan(const struct charge_snapshot *x, enum charge_event event)
{
    int64_t now = x->wall;
    double boot = x->boot;
    if (event == CHARGE_SUSPEND) {
        (void)bat_ctrl_on_suspend(&adaptive_ctrl, now, boot);
        if (!adaptive_ctrl.prediction_requested || !charge_cfg.adaptive)
            return (struct charge_plan){0};
        if (model_gate_check(0) == MODEL_GATE_READY) run_adaptive_prediction(now, boot);
        else ctrl_disable_if_enabled(1, now, boot);
        return (struct charge_plan){ .effect = CHARGE_RESAMPLE };
    }

    const struct bat_device *b = x->dev;
    const char *state = NULL;
    struct charge_plan plan = { .end = -1 };
    if (charge_cfg.adaptive || x->full_until > 0)
        state = x->single_pack ? bat_charge_support(b) : "unsupported";
    if (state) {
        if (x->single_pack && adaptive_ctrl_ready && strcmp(adaptive_ctrl_pack_id, b->pack_id) == 0)
            ctrl_disable_if_enabled(0, now, boot);
        goto manual;
    }

    struct bat_ctrl_power power = ctrl_power_from_device(b, x->ac);
    bool bound = x->single_pack && x->ac->system != POWER_AC_UNKNOWN && bat_safe_name(b->pack_id);
    if (bound) ensure_ctrl_for_pack(b, &power, now, boot);
    bool full = x->full_until > 0 && power.ac_connected;
    enum model_gate_state model = !full && charge_cfg.adaptive ? model_gate_check(x->reload_model) : MODEL_GATE_READY;
    bool enabled = charge_cfg.adaptive && model == MODEL_GATE_READY;
    bool adaptive_ac = !full && enabled && power.ac_connected && bound;

    if (bound) {
        if (!full && !enabled) ctrl_disable_if_enabled(1, now, boot);
        bool enable = !full && enabled && (!adaptive_ctrl.cfg.enabled || !adaptive_ctrl.cfg.supported);
        if (adaptive_ac && (enable || !adaptive_ctrl.power.ac_connected)) reset_plug_tracking();
        struct bat_ctrl_decision power_dec = bat_ctrl_on_power(&adaptive_ctrl, &power, now, boot);
        if (enable) {
            struct bat_ctrl_config cfg;
            bat_ctrl_default_config(&cfg);
            (void)bat_ctrl_set_config(&adaptive_ctrl, &cfg, now, boot);
        } else if (adaptive_ac) {
            track_charge_decision(power_dec);
        }
        if (!enable || !adaptive_ac) {
            struct bat_ctrl_decision tick = bat_ctrl_tick(&adaptive_ctrl, now, boot);
            if (adaptive_ac) track_charge_decision(tick);
        }
        if (full && adaptive_ctrl.state != BAT_CTRL_STATE_USER_CANCELED)
            (void)bat_ctrl_charge_now(&adaptive_ctrl, now, boot);
        if (full) reset_plug_tracking();
        if (adaptive_ac && adaptive_ctrl.prediction_requested) run_adaptive_prediction(now, boot);
        (void)save_ctrl_history();
    }

    state = "inactive";
    if (full) return (struct charge_plan){ "full", CHARGE_FINISH, 99, 100, 0 };
    if (!charge_cfg.adaptive) {
        unload_adaptive_model();
        state = "manual";
    } else if (model != MODEL_GATE_READY) {
        state = model == MODEL_GATE_MISSING ? "model-missing" : "model-invalid";
    } else if (x->ac->system == POWER_AC_OFFLINE) {
        reset_plug_tracking();
        state = "on-battery";
    } else if (!adaptive_ac) {
        ctrl_disable_if_enabled(1, now, boot);
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_ACTIVE && adaptive_ctrl.is_sustain_set) {
        int cap = x->software_cap ? adaptive_ctrl.sustain_percent : b->capacity_pct;
        if (cap < adaptive_ctrl.cfg.hold_percent) cap = adaptive_ctrl.cfg.hold_percent;
        if (cap > 100) cap = 100;
        plug_phase = PLUG_HOLD;
        return (struct charge_plan){ "hold", CHARGE_CAP, bat_default_start(cap), cap,
            stable_release_ts(adaptive_ctrl.charge_alarm_at, now, boot, x->clock_stepped) };
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_INACTIVE && plug_phase == PLUG_TOP_UP) {
        return (struct charge_plan){ "top-up", CHARGE_FINISH, 99, 100, 0 };
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_HEURISTIC_DISABLED) {
        state = "learning";
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_USER_DISABLED) {
        state = "manual";
    } else if (adaptive_ctrl.state == BAT_CTRL_STATE_NOT_SUPPORTED) {
        state = "unsupported";
    }
manual:
    plan.state = state;
    if (x->software_cap) {
        if (strcmp(state, "error") != 0) {
            if (charge_cfg.end == 100)
                return (struct charge_plan){ state, CHARGE_FINISH, 99, 100, 0 };
            if (charge_cfg.end >= 20 && charge_cfg.end <= 99) {
                plan.end = charge_cfg.end;
                if (x->ac->system == POWER_AC_ONLINE) {
                    plan.effect = CHARGE_CAP;
                    plan.start = charge_cfg.start >= 0 && charge_cfg.start < plan.end
                                     ? charge_cfg.start : bat_default_start(plan.end);
                    return plan;
                }
            }
        }
        if (x->have_baseline || b->charge_behaviour == BAT_BEHAV_INHIBIT)
            plan.effect = CHARGE_RELEASE;
    } else if (x->broken_threshold && (x->have_baseline || charge_cfg.start >= 0 || charge_cfg.end >= 0)) {
        plan.state = "error";
    } else if (x->have_baseline || (x->manual && (charge_cfg.start >= 0 || charge_cfg.end >= 0))) {
        plan.effect = CHARGE_MANUAL;
        plan.start = charge_cfg.start;
        plan.end = charge_cfg.end;
    }
    return plan;
}

static void update_charge_slot(struct slot_state *sl, const struct power_supply_ac *ac,
                               int64_t now, double boot_sec, int64_t full_until,
                               int manual, int force_model_reload, int clock_stepped, int single_pack)
{
    struct bat_device *b = &sl->dev;
    struct bat_charge_slot_status *s = &sl->charge_status;
    memset(s, 0, sizeof *s); /* publish_charge_status compares the complete slot. */
    snprintf(s->slot, sizeof s->slot, "%s", b->name);
    snprintf(s->pack_id, sizeof s->pack_id, "%s", b->pack_id);
    sl->sw_target_end = -1;

    struct power_supply_limits limits;
    bool broken = !b->has_end_thresh &&
                  (power_supply_read_limits(NULL, b->name, &limits) < 0 || (limits.present & POWER_LIMIT_END));
    bool sw = !broken && bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR;
    char path[560];
    struct charge_baseline saved = {0};
    int have = load_charge_baseline(b, path, sizeof path, &saved), actual = -1, rc = 0;
    struct charge_snapshot snapshot = {
        .dev = b, .ac = ac, .wall = now, .full_until = full_until, .boot = boot_sec,
        .reload_model = force_model_reload, .clock_stepped = clock_stepped, .single_pack = single_pack,
        .software_cap = sw, .broken_threshold = broken, .have_baseline = have > 0, .manual = manual,
    };
    struct charge_plan plan = have < 0 ? (struct charge_plan){ .state = "error", .end = -1 }
                                      : charge_plan(&snapshot, CHARGE_SAMPLE);
    s->release_ts = plan.release_ts;

    s->requested_end = (sw || b->has_end_thresh) ? plan.end : -1;
    if (sw) {
        if (plan.effect == CHARGE_FINISH || plan.effect == CHARGE_RELEASE) {
            rc = sw_release_behaviour(b, have, &saved, path, plan.effect == CHARGE_FINISH || have);
            if (plan.effect == CHARGE_FINISH) actual = 100;
        } else if (plan.effect == CHARGE_CAP) {
            rc = sw_enforce_cap(b, ac, have, &saved, path, plan.start, plan.end, &actual);
            if (!rc && sw_behaviour_allow_inhibit && plan.end < 100) sl->sw_target_end = plan.end;
        }
    } else if (plan.effect == CHARGE_CAP || plan.effect == CHARGE_FINISH) {
        rc = apply_managed_thresholds(b, have, &saved, path, plan.start, plan.end, s);
    } else if (plan.effect == CHARGE_MANUAL) {
        if (have) {
            rc = restore_hw_baseline(b, &saved, path);
            if (rc) s->requested_end = -1;
        } else {
            rc = !charge_identity_matches(b) || bat_apply_thresholds_to(b, plan.start, plan.end) != 0;
        }
    }

    if (rc || (intent_error && charge_cfg.full_until)) plan.state = "error";
    s->actual_end = sw ? (strcmp(plan.state, "error") == 0 ? -1 : actual) : b->has_end_thresh ? b->end_thresh : -1;
    snprintf(s->state, sizeof s->state, "%s", plan.state);
}

static int scan_for_snapshot(int full_scan, int64_t now_ts, struct bat_device *live, struct power_supply_ac *ac)
{
    int have_occupied = 0, nlive = 0;
    for (int j = 0; j < nslots; j++) {
        if (slots[j].occupied) have_occupied++;
    }
    int full = full_scan || !daemon_mode || !have_occupied || last_full_scan_ts == 0 ||
               now_ts - last_full_scan_ts >= BAT_STATIC_REFRESH_SEC;
    /* Routine timer tick with no power_supply uevent: read only dynamic
     * attributes for tracked slots plus AC online state. Fall back to a full
     * scan immediately if any slot vanished or fails dynamic refresh. */
    if (!full && power_supply_scan_ac(NULL, ac, 0) == 0) {
        for (int j = 0; j < nslots && !full; j++) {
            if (!slots[j].occupied) continue;
            live[nlive] = slots[j].dev;
            full = bat_refresh_dynamic(&live[nlive++], now_ts) != 0;
        }
        if (!full) {
            bat_infer_ac_from_packs(ac, live, nlive);
            return nlive;
        }
    }
    last_full_scan_ts = now_ts;
    return bat_scan_live(live, BAT_MAX_DEVICES, ac);
}

/* A pack leaves its slot at rem_ts: its buffered rows are flushed, the removed
 * interval ('R') is appended, and its meta is saved as not inserted. */
static void close_slot_pack(struct slot_state *sl, int64_t rem_ts, int64_t now_ts, int ac_online)
{
    if (adaptive_ctrl_ready && strcmp(adaptive_ctrl_pack_id, sl->dev.pack_id) == 0)
        reset_adaptive_controller(1);
    flush_slot_samples(sl, now_ts);
    struct bat_sample rem = {
        .ts = rem_ts,
        .decipct = sl->dev.capacity_decipct,
        .power_mw = 0,
        .energy_mwh = bat_milli(sl->dev.energy_now_wh, 1, 0),
        .voltage_mv = 0,
        .state = 'R',
        .ac = ac_online ? 1 : 0,
    };
    (void)bat_append_sample(sl->dev.pack_id, &rem);
    save_slot_meta(sl, 0, sl->dev.last_seen_ts > 0 ? sl->dev.last_seen_ts : now_ts);
}

static int record_snapshot_ex(int force, int full_scan, int reapply_manual)
{
    struct bat_device live[BAT_MAX_DEVICES];
    struct power_supply_ac ac;
    int64_t now_ts = bat_now_ts();
    double boot_sec = current_boot_sec(now_ts);
    /* A short sleep or wall-clock adjustment can fit between normal samples.
     * Mark the boundary without scheduling any extra timer. */
    int continuity_break = 0;
    int woke_from_sleep = 0;
    if (daemon_mode) {
        struct timespec boot;
        int64_t mono_ms = base_monotonic_ms();
        if (mono_ms >= 0 && clock_gettime(CLOCK_BOOTTIME, &boot) == 0) {
            int64_t mono = mono_ms / 1000, elapsed = mono - last_monotonic;
            int64_t slept = boot.tv_sec - last_boot_time - elapsed;
            int64_t clock_step = now_ts - last_observation - elapsed;
            woke_from_sleep = last_observation && slept > 2;
            continuity_break = !last_observation || slept > 2 ||
                               clock_step > 2 || clock_step < -2;
            last_observation = now_ts;
            last_monotonic = mono;
            last_boot_time = boot.tv_sec;
        }
    }
    if (woke_from_sleep && adaptive_ctrl_ready)
        bat_ctrl_on_resume(&adaptive_ctrl, now_ts, boot_sec);

    int nlive = scan_for_snapshot(full_scan, now_ts, live, &ac);
    int manual_slots[BAT_MAX_DEVICES] = { 0 };
    int slot_seen[BAT_MAX_DEVICES] = { 0 };
    int sys_bats = 0;
    int force_all_samples = force;
    int transition = 0;
    int idle_ac = (ac.system == POWER_AC_ONLINE);

    /* 1. Match live system batteries against tracked slots (detect INSERT & SWAP) */
    for (int i = 0; i < nlive; i++) {
        if (live[i].is_peripheral) continue;
        sys_bats++;
        if (strcmp(live[i].status, "Full") != 0 && strcmp(live[i].status, "Not charging") != 0) {
            idle_ac = 0;
        }
        live[i].last_seen_ts = now_ts;
        struct slot_state *sl = get_slot(live[i].name, 1);
        if (!sl) continue;
        int sl_idx = (int)(sl - slots);
        slot_seen[sl_idx] = 1;

        if (sl->occupied && strcmp(sl->dev.pack_id, live[i].pack_id) == 0) {
            sl->dev = live[i];
            continue;
        }
        if (!sl->occupied) {
            /* Newly inserted pack (emit INSERT unless this is initial cold discovery) */
            if (sl->ever_seen || any_prior_pack)
                bat_append_handoff("INSERT", now_ts, sl->slot,
                                   "-", ac.online, live[i].pack_id, live[i].capacity_decipct);
            sl->occupied = sl->ever_seen = any_prior_pack = 1;
        } else {
            /* Physical battery pack swapped in the same slot (hot-swap or hibernate cold-swap)! */
            close_slot_pack(sl, sl->dev.last_seen_ts > 0 && sl->dev.last_seen_ts < now_ts
                                ? sl->dev.last_seen_ts + 1 : now_ts, now_ts, ac.online);
            bat_append_handoff("SWAP", now_ts, sl->slot,
                               sl->dev.pack_id, sl->dev.capacity_decipct,
                               live[i].pack_id, live[i].capacity_decipct);
        }
        manual_slots[sl_idx] = 1;
        sl->dev = live[i];
        sl->last_sample_ts = 0;
        sl->npending = 0;
        sl->meta_written = 0;
        force_all_samples = transition = 1;
    }

    /* 2. Detect slots whose battery pack was removed (hot-unplug on AC or removed while off) */
    for (int j = 0; j < nslots; j++) {
        if (!slots[j].occupied || slot_seen[j]) continue;
        struct slot_state *sl = &slots[j];
        close_slot_pack(sl, now_ts, now_ts, ac.online);
        bat_append_handoff("REMOVE", now_ts, sl->slot,
                           sl->dev.pack_id, sl->dev.capacity_decipct, "-", ac.online);
        if (strcmp(active_dis_slot, sl->slot) == 0) {
            active_dis_slot[0] = '\0';
            active_dis_pack[0] = '\0';
        }
        sl->occupied = 0;
        sl->last_sample_ts = 0;
        sl->npending = 0;
        force_all_samples = 1;
        transition = 1;
    }

    if (reapply_manual || transition || !daemon_mode) read_charge_config();
    /* On startup/SIGHUP with adaptive opted in, also refresh the model gate even
     * when no system battery slot is currently occupied. */
    if (reapply_manual && charge_cfg.adaptive && sys_bats == 0)
        (void)model_gate_check(1);
    if (sys_bats != 1 && adaptive_ctrl_ready)
        ctrl_disable_if_enabled(0, now_ts, boot_sec);

    struct bat_charge_status charge = {
        .adaptive = charge_cfg.adaptive,
        .full_until = charge_full_until(&ac, now_ts),
    };
    int full_applied = 0;
    int near_cap = 0;
    for (int j = 0; j < nslots; j++) {
        struct slot_state *sl = &slots[j];
        if (!sl->occupied) continue;
        if (continuity_break) {
            struct bat_sample gap;
            charge_sample(&sl->dev, &ac, now_ts, &gap);
            gap.ac_verified = 0;
            queue_slot_sample(sl, &gap, 1);
        }
        update_charge_slot(sl, &ac, now_ts, boot_sec, charge.full_until,
                           reapply_manual || manual_slots[j],
                           reapply_manual, continuity_break, sys_bats == 1);
        if (!strcmp(sl->charge_status.state, "full")) full_applied = 1;
        if (ac.system == POWER_AC_ONLINE &&
            bat_charge_control_kind(&sl->dev) == BAT_CTL_SW_BEHAVIOUR &&
            sl->sw_target_end >= 20 && sl->sw_target_end <= 99 &&
            strcmp(sl->dev.status, "Charging") == 0 &&
            sl->dev.charge_behaviour != BAT_BEHAV_INHIBIT &&
            sl->dev.capacity_pct < sl->sw_target_end &&
            sl->sw_target_end - sl->dev.capacity_pct <= 3) {
            near_cap = 1;
        }
        charge.slots[charge.nslots++] = sl->charge_status;
    }
    if (!full_applied) charge.full_until = 0;
    publish_charge_status(&charge);

    /* 3. Detect dual-battery active discharge handoff (e.g. BAT1 empty -> BAT0 discharging) */
    if (!ac.online) {
        const struct bat_device *cur_dis = NULL;
        for (int i = 0; i < nlive; i++) {
            if (!live[i].is_peripheral && strcmp(live[i].status, "Discharging") == 0) {
                cur_dis = &live[i];
                break;
            }
        }
        if (cur_dis) {
            if (active_dis_slot[0] && strcmp(active_dis_slot, cur_dis->name) != 0) {
                int old_dp = active_dis_dpct;
                for (int i = 0; i < nlive; i++) {
                    if (strcmp(live[i].name, active_dis_slot) == 0) {
                        old_dp = live[i].capacity_decipct;
                        break;
                    }
                }
                char pair[96];
                snprintf(pair, sizeof pair, "%s->%s", active_dis_slot, cur_dis->name);
                bat_append_handoff("DISCHARGE", now_ts, pair,
                                   active_dis_pack, old_dp,
                                   cur_dis->pack_id, cur_dis->capacity_decipct);
                force_all_samples = 1;
                transition = 1;
            }
            snprintf(active_dis_slot, sizeof active_dis_slot, "%s", cur_dis->name);
            snprintf(active_dis_pack, sizeof active_dis_pack, "%s", cur_dis->pack_id);
            active_dis_dpct = cur_dis->capacity_decipct;
        }
    } else {
        active_dis_slot[0] = '\0';
        active_dis_pack[0] = '\0';
    }

    /* 4. Buffer/append curve samples & write pack metadata only on change */
    if (now_ts >= 946684800LL) {
        for (int j = 0; j < nslots; j++) {
            if (!slots[j].occupied) continue;
            struct slot_state *sl = &slots[j];
            struct bat_sample s;
            charge_sample(&sl->dev, &ac, now_ts, &s);
            int changed = sl->last_sample_ts == 0 || sl->last_state != s.state ||
                          sl->last_ac != s.ac || sl->last_ac_verified != s.ac_verified;
            int64_t dt = now_ts - sl->last_sample_ts;
            if (!force_all_samples && !changed && dt >= 0 && dt < 55) continue;
            int immediate = force_all_samples || changed || transition;
            queue_slot_sample(sl, &s, immediate);
            if (pack_meta_changed(sl, &sl->dev)) {
                save_slot_meta(sl, 1, now_ts);
            }
        }
    }
    all_packs_idle_ac = (sys_bats > 0 && idle_ac);
    sw_near_cap_poll = near_cap;
    return sys_bats;
}

static int record_snapshot(int force)
{
    return record_snapshot_ex(force, 1, force);
}

/* Pre-suspend / SIGUSR1 hook: release any software inhibit-charge FIRST so
 * charging resumes during sleep/hibernate, flush low-power durations, run
 * synchronous SUSPEND prediction if running (without re-latching inhibit), and
 * persist history before sleep. */
static void handle_suspend_flush(void)
{
    int64_t now_ts = bat_now_ts();
    double boot_sec = current_boot_sec(now_ts);
    int release_failures = release_all_sw_behaviour();
    if (release_failures > 0) {
        struct bat_charge_status prev, charge = { .adaptive = charge_cfg.adaptive };
        if (bat_read_charge_status(&prev) == 0) charge.full_until = prev.full_until;
        for (int j = 0; j < nslots && charge.nslots < BAT_MAX_DEVICES; j++)
            if (slots[j].occupied && slots[j].charge_status.slot[0])
                charge.slots[charge.nslots++] = slots[j].charge_status;
        publish_charge_status(&charge);
    }
    int prev_allow = sw_behaviour_allow_inhibit;
    sw_behaviour_allow_inhibit = 0;
    if (adaptive_ctrl_ready) {
        struct charge_snapshot snapshot = { .wall = now_ts, .boot = boot_sec };
        if (charge_plan(&snapshot, CHARGE_SUSPEND).effect == CHARGE_RESAMPLE)
            (void)record_snapshot_ex(0, 0, 0);
        (void)save_ctrl_history();
    }
    sw_behaviour_allow_inhibit = prev_allow;
    flush_all_pending(now_ts);
    char ack[96];
    snprintf(ack, sizeof ack, "%ld %llu %s\n", (long)getpid(), ++suspend_ack_seq,
             release_failures == 0 ? "ok" : "error");
    (void)write_history_text(BAT_SUSPEND_ACK_FILE, ack, 0644, "battery-history: cannot write %s: %s\n");
}

/* Shutdown / SIGTERM hook: release any software inhibit-charge (both adaptive
 * and manual modes) and unlink its .charge-* baseline, flush low-power
 * durations, persist history, and release any active adaptive HW hold back to
 * manual/saved baseline so the EC is never left holding without a running
 * service. */
static void handle_shutdown(void)
{
    int64_t now_ts = bat_now_ts();
    double boot_sec = current_boot_sec(now_ts);
    (void)release_all_sw_behaviour();
    if (adaptive_ctrl_ready) {
        struct bat_ctrl_decision d = bat_ctrl_on_shutdown(&adaptive_ctrl, now_ts, boot_sec);
        (void)save_ctrl_history();
        if (d.action == BAT_CTRL_ACTION_RESUME) {
            for (int j = 0; j < nslots; j++) {
                struct slot_state *sl = &slots[j];
                if (!sl->occupied || strcmp(sl->dev.pack_id, adaptive_ctrl_pack_id) != 0) continue;
                char path[560];
                struct charge_baseline saved;
                if (bat_charge_control_kind(&sl->dev) == BAT_CTL_HW_THRESHOLD &&
                    load_charge_baseline(&sl->dev, path, sizeof path, &saved) == 1)
                    (void)restore_hw_baseline(&sl->dev, &saved, path);
                break;
            }
        }
    }
    flush_all_pending(now_ts);
    adaptive_cleanup();
}

static int compute_poll_timeout_ms(int sys_bats, int have_fds)
{
    int timeout_ms = sys_bats <= 0 ? (have_fds ? -1 : BAT_POLL_IDLE_AC_MS)
                   : sw_near_cap_poll ? BAT_POLL_SW_NEAR_CAP_MS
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

/* rc.conf (or LOCACHY_RC_CONF) is published by rename, so watch its directory
 * and match its name (base_inotify_name_changed): a saved setting reaches the
 * service without anyone signalling it. *name receives the file name. */
static int open_rc_watch(char *name, size_t size)
{
    const char *path = getenv("LOCACHY_RC_CONF");
    if (!path || !path[0]) path = RC_CONF;
    char dir[512];
    const char *slash = path[0] == '/' ? strrchr(path, '/') : NULL;
    if (!slash || !slash[1] || base_path_parent(path, dir, sizeof dir) < 0) {
        fprintf(stderr, "battery-history: cannot watch %s: not an absolute file path\n", path);
        return -1;
    }
    snprintf(name, size, "%s", slash + 1);
    const struct base_watch_spec spec = { dir, IN_MOVED_TO | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE };
    int fd = base_inotify_open(&spec, 1, NULL);
    if (fd < 0)
        fprintf(stderr, "battery-history: cannot watch %s for %s changes: %s; "
                        "settings reach the service only with SIGHUP\n", dir, name, strerror(errno));
    return fd;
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
    unlink_history_file("charge-status", 0);
    load_previous_slots();
    if (once) {
        int prev_allow = sw_behaviour_allow_inhibit;
        sw_behaviour_allow_inhibit = 0;
        record_snapshot(1);
        sw_behaviour_allow_inhibit = prev_allow;
        adaptive_cleanup();
        unlink_history_file("charge-status", 0);
        close(lockfd);
        return 0;
    }

    sw_behaviour_allow_inhibit = 1;
    daemon_mode = 1;

    sigset_t sigmask, oldmask;
    sigemptyset(&sigmask);
    const int sigs[] = { SIGTERM, SIGINT, SIGUSR1, SIGHUP };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaddset(&sigmask, sigs[i]);
    int sfd = -1;
    if (sigprocmask(SIG_BLOCK, &sigmask, &oldmask) == 0 &&
        (sfd = signalfd(-1, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC)) < 0)
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
    if (sfd < 0) install_signal_handlers();
    signal(SIGPIPE, SIG_IGN);

    int ufd = open_uevent_socket();
    char rc_name[256] = "", pid_text[32];
    int rcfd = open_rc_watch(rc_name, sizeof rc_name);
    int sys_bats = record_snapshot_ex(1, 1, 1);
    snprintf(pid_text, sizeof pid_text, "%ld\n", (long)getpid());
    (void)write_history_text(BAT_SERVICE_PID_FILE, pid_text, 0644,
                             "battery-history: cannot record the service pid in %s: %s; "
                             "the sleep hook will report sleeps without an acknowledgement\n");

    while (!stop_flag) {
        struct pollfd pfd[3] = {
            { .fd = ufd, .events = POLLIN },
            { .fd = sfd, .events = POLLIN },
            { .fd = rcfd, .events = POLLIN },
        };
        int r = poll(pfd, 3, compute_poll_timeout_ms(sys_bats, ufd >= 0 && sfd >= 0));
        if (r > 0 && rcfd >= 0 && (pfd[2].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) &&
            base_inotify_name_changed(rcfd, rc_name))
            reload_flag = 1;
        if (r > 0 && sfd >= 0) {
            if (pfd[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(sfd);
                sfd = -1;
                install_signal_handlers();
                sigprocmask(SIG_SETMASK, &oldmask, NULL);
            } else if (pfd[1].revents & POLLIN) {
                struct signalfd_siginfo si;
                for (;;) {
                    ssize_t nr = read(sfd, &si, sizeof si);
                    if (nr != (ssize_t)sizeof si) {
                        if (nr < 0 && errno == EINTR) continue;
                        break;
                    }
                    on_sig((int)si.ssi_signo);
                }
            }
        }
        if (stop_flag) break;
        int need_snapshot = (r == 0), full_scan = 0;
        if (r > 0 && ufd >= 0) {
            int overflow = 0;
            int uev = (pfd[0].revents & (POLLIN | POLLERR)) ? base_drain_uevents(ufd, "power_supply", &overflow) : 0;
            if (uev < 0 || (pfd[0].revents & (POLLHUP | POLLNVAL))) {
                close(ufd);
                ufd = -1;
                full_scan = need_snapshot = 1;
            } else if (uev > 0 || overflow || (pfd[0].revents & POLLERR)) {
                /* Give EC 150 ms to settle status/serial/thresholds after pack hot-swap or AC plug. */
                if (uev > 0 || overflow) poll(NULL, 0, 150);
                full_scan = need_snapshot = 1;
            }
        }
        if (reload_flag) {
            reload_flag = 0;
            sys_bats = record_snapshot_ex(0, 1, 1);
            flush_all_pending(bat_now_ts());
        } else if (need_snapshot) {
            sys_bats = record_snapshot_ex(0, full_scan, 0);
        }
        if (flush_flag) {
            flush_flag = 0;
            handle_suspend_flush();
        }
        if (r < 0 && errno != EINTR) poll(NULL, 0, 100);
    }
    unlink_history_file(BAT_SERVICE_PID_FILE, 1);
    handle_shutdown();
    unlink_history_file("charge-status", 0);
    if (rcfd >= 0) close(rcfd);
    if (sfd >= 0) {
        close(sfd);
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
    }
    if (lockfd >= 0) close(lockfd);
    return 0;
}
