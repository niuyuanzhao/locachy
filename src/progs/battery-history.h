/*
 * System and peripheral battery readings (/sys/class/power_supply), physical
 * pack identity tracking, removable/dual-battery handoff detection, and
 * persistent history (/var/lib/locachy/battery/): curves cover the last
 * 7 days; a removed pack's files are kept until deleted by hand.
 *
 * Keying history by physical pack identity (vendor + model + serial) rather
 * than slot name ("BAT0") alone keeps separate curves and health records when
 * a user swaps batteries (hot-swap on AC or cold-swap across hibernate/off),
 * retains removed spare packs for inspection, marks uninserted intervals as
 * 'R' (removed) rather than sleep gaps, records slot/discharge handoffs in
 * events.tsv, and re-applies configured charge thresholds upon pack insertion.
 */
#ifndef BATTERY_HISTORY_H
#define BATTERY_HISTORY_H

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "power-supply.h"

#ifndef BATTERY_HISTORY_DIR
#define BATTERY_HISTORY_DIR "/var/lib/locachy/battery"
#endif

#define BAT_KEEP_SECONDS     (7 * 86400 + 7200) /* 7 days + 2 h margin */
#define BAT_COMPACT_BYTES    (512 * 1024L)
#define BAT_MAX_DEVICES      16
#define BAT_MAX_SAMPLES      12000
#define BAT_MAX_EVENTS       256
#define BAT_DEFAULT_HYSTERESIS 5

static inline int bat_default_start(int end)
{
    return end >= BAT_DEFAULT_HYSTERESIS ? end - BAT_DEFAULT_HYSTERESIS : 0;
}

enum bat_charge_behaviour {
    BAT_BEHAV_UNKNOWN = 0,
    BAT_BEHAV_AUTO,
    BAT_BEHAV_INHIBIT,
    BAT_BEHAV_OTHER,
};

enum bat_charge_control_kind {
    BAT_CTL_NONE = 0,
    BAT_CTL_HW_THRESHOLD,
    BAT_CTL_SW_BEHAVIOUR,
};

struct bat_device {
    char pack_id[96];        /* physical pack key: vendor_model_serial (or slot fallback) */
    char name[48];           /* kernel slot name ("BAT0", "BAT1"), or last slot for offline pack */
    char vendor[64];
    char model[64];
    char serial[64];
    char technology[32];
    char status[32];         /* Charging, Discharging, Not charging, Full, Removed, Unknown */
    int is_peripheral;       /* scope == "Device" (e.g. wireless mouse/keyboard) */
    int is_offline_pack;     /* 1: previously seen removable pack currently not in any slot */
    int64_t last_seen_ts;    /* epoch seconds when last present */
    int present;
    int capacity_pct;        /* 0..100 */
    int capacity_decipct;    /* 0..1000 (0.1% precision when energy/charge known) */
    double energy_now_wh;    /* < 0 when unknown */
    double energy_full_wh;
    double energy_design_wh;
    double health_pct;       /* energy_full / energy_design * 100, < 0 when unknown */
    double power_w;          /* >= 0, < 0 when unknown */
    double voltage_v;        /* < 0 when unknown */
    double voltage_design_v; /* < 0 when unknown */
    double temp_c;           /* < -100 when unknown */
    int cycles;              /* > 0 when reported, else -1 */
    int has_start_thresh, has_end_thresh;
    int start_thresh, end_thresh;
    char start_attr[40], end_attr[40];
    int has_charge_behaviour;              /* 1: charge_behaviour exposes auto + inhibit-charge */
    enum bat_charge_behaviour charge_behaviour;
    char charge_behaviour_active[32];      /* active token without brackets */
};

struct bat_sample {
    int64_t ts;       /* Unix epoch seconds */
    int decipct;      /* 0..1000 */
    int power_mw;     /* >= 0 */
    int energy_mwh;   /* >= 0 */
    int voltage_mv;   /* >= 0 */
    char state;       /* 'C' chg, 'D' dis, 'F' full, 'N' idle, 'R' removed, 'I' inserted, 'U' unk */
    int ac;           /* 0 or 1; may be inferred for display. */
    int ac_verified;  /* Measured at a system power input. */
};

/* Handoff event kinds in /var/lib/locachy/battery/events.tsv:
 *   SWAP      ts slot old_pack old_dpct new_pack new_dpct
 *   REMOVE    ts slot old_pack old_dpct -        ac
 *   INSERT    ts slot -        ac       new_pack new_dpct
 *   DISCHARGE ts slot from_pack from_dpct to_pack to_dpct   (slot = "BATx->BATy") */
struct bat_handoff_event {
    char kind[16];
    int64_t ts;
    char slot[48];
    char pack_a[96];
    int dpct_a;
    char pack_b[96];
    int dpct_b;
};

static inline const char *bat_history_dir(void)
{
    const char *env = getenv("LOCACHY_BATTERY_HISTORY_DIR");
    return env && env[0] ? env : BATTERY_HISTORY_DIR;
}

static inline const char *bat_supply_root(void)
{
    return power_supply_root();
}

/* The one path builder (a checked snprintf): 0, or -1 when empty or cut short. */
static inline __attribute__((format(printf, 3, 4))) int bat_path(char *out, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, size, fmt, ap);
    va_end(ap);
    return n > 0 && (size_t)n < size ? 0 : -1;
}

/* v (units) in rounded milli-units, or fallback when unknown: below 0, or 0
 * unless zero_ok. One rule for .meta, samples and the change check. */
static inline int bat_milli(double v, int zero_ok, int fallback)
{
    return v > 0 || (zero_ok && v == 0) ? (int)(v * 1000.0 + 0.5) : fallback;
}

/* full / design in percent; -1 when either is unknown or the ratio is over 200. */
static inline double bat_health(double full, double design)
{
    double h = full > 0 && design > 0 ? (full / design) * 100.0 : -1.0;
    return h > 200.0 ? -1.0 : h;
}

/* An empty device: every measurement unknown. */
static inline void bat_device_init(struct bat_device *b)
{
    memset(b, 0, sizeof *b);
    b->energy_now_wh = b->energy_full_wh = b->energy_design_wh = -1.0;
    b->health_pct = b->power_w = b->voltage_v = b->voltage_design_v = -1.0;
    b->temp_c = -1000.0;
    b->cycles = -1;
}

/* Pre-suspend acknowledgement file written by battery-history after completing
 * its SIGUSR1 pre-sleep release and history flush (see handle_suspend_flush).
 * Format: "<pid> <seq> <status>\n" where status is "ok" or "error". The sleep
 * hook (link/battery-sleep-hook) finds the service through BAT_SERVICE_PID_FILE,
 * which the daemon writes at start and removes at exit. */
#define BAT_SUSPEND_ACK_FILE "suspend-ack"
#define BAT_SERVICE_PID_FILE "service.pid"

#define BAT_CHARGE_FULL_SECONDS 86400

struct bat_charge_slot_status {
    char slot[48];
    char pack_id[96];
    char state[16];
    int requested_end, actual_end; /* -1 when unknown or no target. */
    int64_t release_ts;
};

struct bat_charge_status {
    int adaptive;
    int64_t full_until; /* Active, not just requested. */
    int nslots;
    struct bat_charge_slot_status slots[BAT_MAX_DEVICES];
};

static inline int bat_read_charge_status(struct bat_charge_status *status)
{
    memset(status, 0, sizeof *status);
    char path[560];
    FILE *f = bat_path(path, sizeof path, "%s/charge-status", bat_history_dir()) == 0 ? fopen(path, "r") : NULL;
    if (!f) return -1;
    long long full;
    int ok = fscanf(f, "%d %lld %d", &status->adaptive, &full, &status->nslots) == 3 &&
             status->nslots >= 0 && status->nslots <= BAT_MAX_DEVICES;
    if (ok) status->full_until = full;
    for (int i = 0; ok && i < status->nslots; i++) {
        struct bat_charge_slot_status *s = &status->slots[i];
        long long release;
        ok = fscanf(f, "%47s %95s %15s %d %d %lld", s->slot, s->pack_id, s->state,
                    &s->requested_end, &s->actual_end, &release) == 6;
        if (ok) s->release_ts = release;
    }
    fclose(f);
    if (!ok) memset(status, 0, sizeof *status);
    return ok ? 0 : -1;
}

static inline int64_t bat_now_ts(void)
{
    const char *ov = getenv("LOCACHY_NOW_TS");
    if (ov && ov[0]) {
        long long v = strtoll(ov, NULL, 10);
        if (v >= 946684800LL) return (int64_t)v;
    }
    return (int64_t)time(NULL);
}

static inline int bat_safe_name(const char *s)
{
    if (!s || !s[0] || s[0] == '.') return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.')) return 0;
    }
    return 1;
}

static inline void bat_sanitize_token(const char *in, char *out, size_t size)
{
    size_t w = 0;
    int prev_us = 1;
    for (const unsigned char *p = (const unsigned char *)in; *p && w + 1 < size; p++) {
        if (isalnum(*p) || *p == '-') {
            out[w++] = (char)*p;
            prev_us = 0;
        } else if (!prev_us) {
            out[w++] = '_';
            prev_us = 1;
        }
    }
    while (w > 0 && out[w - 1] == '_') w--;
    out[w] = '\0';
}

/* Derive stable physical pack identifier from vendor + model + serial (+ design
 * capacity when serial is omitted). Falls back to slot name when none exist. */
static inline void bat_compute_pack_id(struct bat_device *b)
{
    char v[32] = "", m[36] = "", s[36] = "";
    bat_sanitize_token(b->vendor, v, sizeof v);
    bat_sanitize_token(b->model, m, sizeof m);
    bat_sanitize_token(b->serial, s, sizeof s);

    if (!v[0] && !m[0] && !s[0]) {
        snprintf(b->pack_id, sizeof b->pack_id, "%s", b->name);
        return;
    }
    char tail[64];
    if (s[0]) snprintf(tail, sizeof tail, "%s", s);
    else if (b->energy_design_wh > 0.5) snprintf(tail, sizeof tail, "%dWh_%s", (int)(b->energy_design_wh + 0.5), b->name);
    else snprintf(tail, sizeof tail, "%s", b->name);
    snprintf(b->pack_id, sizeof b->pack_id, "%s%s%s%s%s", v, v[0] && m[0] ? "_" : "", m, v[0] || m[0] ? "_" : "", tail);
    if (!bat_safe_name(b->pack_id)) snprintf(b->pack_id, sizeof b->pack_id, "%s", b->name);
}

static inline int bat_read_line(const char *dir, const char *sub, const char *attr,
                                char *out, size_t size)
{
    return power_supply_read_line(dir, sub, attr, out, size);
}

/* <root>/<slot>/<attr> in micro-units, scaled to units; -1 when unreadable or below min. */
static inline double bat_read_micro(const char *root, const char *name, const char *attr, long long min)
{
    int ok;
    long long v = power_supply_read_ll(root, name, attr, &ok);
    return ok && v >= min ? (double)v / 1e6 : -1.0;
}

/* Durability of an unlink in the history directory (writes go through
 * conf_write_atomic, which syncs the directory itself). */
static inline int bat_sync_history_dir(void)
{
    int fd = open(bat_history_dir(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

static inline int bat_read_threshold(const struct bat_device *b, const char *attr, int min, int *out)
{
    int ok;
    long long val = power_supply_read_ll(bat_supply_root(), b->name, attr, &ok);
    *out = ok && val >= min && val <= 100 ? (int)val : -1;
    return *out < 0 ? -1 : 0;
}

/* The one sysfs attribute writer: "<value>\n" into <supply root>/<slot>/<attr>,
 * which must exist (never created); path receives its path. 0, or -1. */
static inline int bat_write_attr(const struct bat_device *b, const char *attr, const char *value,
                                 char *path, size_t size)
{
    char buf[40];
    int n = snprintf(buf, sizeof buf, "%s\n", value);
    if (n <= 0 || (size_t)n >= sizeof buf || bat_path(path, size, "%s/%s/%s", bat_supply_root(), b->name, attr) != 0)
        return -1;
    int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t written = write(fd, buf, (size_t)n);
    int closed = close(fd);
    return written == n && closed == 0 ? 0 : -1;
}

/* A threshold write counts only when it reads back. */
static inline int bat_write_threshold(const struct bat_device *b, const char *attr, int val)
{
    char path[512], text[16];
    int actual;
    snprintf(text, sizeof text, "%d", val);
    return bat_write_attr(b, attr, text, path, sizeof path) == 0 &&
           bat_read_threshold(b, attr, 0, &actual) == 0 && actual == val ? 0 : -1;
}

/* Write only changed values in EC-safe order, then report the actual readback.
 * The manual path still allows batteries exposing just one threshold. */
static inline int bat_apply_thresholds_to(struct bat_device *b, int new_start, int new_end)
{
    if (!b->present || b->is_offline_pack || b->is_peripheral ||
        new_start > 100 || new_end > 100) return -1;
    int ret = 0;
    if (b->has_start_thresh && bat_read_threshold(b, b->start_attr, 0, &b->start_thresh) != 0) return -1;
    if (b->has_end_thresh && bat_read_threshold(b, b->end_attr, 1, &b->end_thresh) != 0) return -1;
    int s = new_start >= 0 && b->has_start_thresh ? new_start : b->start_thresh;
    int e = new_end > 0 && b->has_end_thresh ? new_end : b->end_thresh;
    if (b->has_start_thresh && b->has_end_thresh && s >= e) return -1;

    if (b->has_end_thresh && e > b->end_thresh && bat_write_threshold(b, b->end_attr, e) != 0)
        ret = -1;
    if (!ret && b->has_start_thresh && s != b->start_thresh && bat_write_threshold(b, b->start_attr, s) != 0)
        ret = -1;
    if (!ret && b->has_end_thresh && e < b->end_thresh && bat_write_threshold(b, b->end_attr, e) != 0)
        ret = -1;
    if (b->has_start_thresh && (bat_read_threshold(b, b->start_attr, 0, &b->start_thresh) != 0 || b->start_thresh != s))
        ret = -1;
    if (b->has_end_thresh && (bat_read_threshold(b, b->end_attr, 1, &b->end_thresh) != 0 || b->end_thresh != e))
        ret = -1;
    return ret;
}

static inline const char *bat_charge_behaviour_name(enum bat_charge_behaviour bh)
{
    if (bh == BAT_BEHAV_AUTO) return "auto";
    if (bh == BAT_BEHAV_INHIBIT) return "inhibit-charge";
    return NULL;
}

/* Parse a kernel charge_behaviour token list such as
 * "[auto] inhibit-charge force-discharge".
 * Returns:
 *   0  valid and controllable (exactly 1 [active] token, and both "auto"
 *      and "inhibit-charge" appear in the token list)
 *   1  well-formed (exactly 1 [active] token) but missing "auto" or
 *      "inhibit-charge" (not controllable for charge capping)
 *  -1  malformed (empty, invalid chars, unmatched brackets, 0 or >1 active) */
static inline int bat_parse_charge_behaviour(const char *line,
                                             enum bat_charge_behaviour *behav_out,
                                             char *active_out, size_t active_size)
{
    if (behav_out) *behav_out = BAT_BEHAV_UNKNOWN;
    if (active_out && active_size > 0) active_out[0] = '\0';
    if (!line || !line[0]) return -1;

    int active_count = 0, has_auto = 0, has_inhibit = 0;
    char active_tok[32] = "";
    const char *p = line;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - start);
        int bracketed = 0;
        const char *tok = start;
        size_t tlen = len;
        if (start[0] == '[' || start[len - 1] == ']') {
            if (len < 3 || start[0] != '[' || start[len - 1] != ']')
                return -1;
            bracketed = 1;
            tok = start + 1;
            tlen = len - 2;
        }
        if (tlen == 0 || tlen >= sizeof active_tok) return -1;
        for (size_t i = 0; i < tlen; i++) {
            unsigned char c = (unsigned char)tok[i];
            if (!(isalnum(c) || c == '-' || c == '_')) return -1;
        }
        if (tlen == 4 && memcmp(tok, "auto", 4) == 0) has_auto = 1;
        else if (tlen == 14 && memcmp(tok, "inhibit-charge", 14) == 0) has_inhibit = 1;
        if (bracketed) {
            active_count++;
            if (active_count > 1) return -1;
            memcpy(active_tok, tok, tlen);
            active_tok[tlen] = '\0';
        }
    }
    if (active_count != 1) return -1;

    enum bat_charge_behaviour bh = BAT_BEHAV_OTHER;
    if (strcmp(active_tok, "auto") == 0) bh = BAT_BEHAV_AUTO;
    else if (strcmp(active_tok, "inhibit-charge") == 0) bh = BAT_BEHAV_INHIBIT;
    if (behav_out) *behav_out = bh;
    if (active_out && active_size > 0)
        snprintf(active_out, active_size, "%s", active_tok);
    return (has_auto && has_inhibit) ? 0 : 1;
}

static inline int bat_read_charge_behaviour(const struct bat_device *b,
                                            enum bat_charge_behaviour *behav_out,
                                            char *active_out, size_t active_size)
{
    if (behav_out) *behav_out = BAT_BEHAV_UNKNOWN;
    if (active_out && active_size > 0) active_out[0] = '\0';
    if (!b || !b->name[0]) return -1;
    char buf[256];
    if (bat_read_line(bat_supply_root(), b->name, "charge_behaviour", buf, sizeof buf) != 0)
        return -1;
    return bat_parse_charge_behaviour(buf, behav_out, active_out, active_size);
}

/* Read charge_behaviour into b's cached fields; returns the parse result.
 * strict: a list that is not controllable (1) clears the cache as an
 * unreadable one (-1) does, for callers about to act on it. */
static inline int bat_probe_charge_behaviour(struct bat_device *b, int strict)
{
    enum bat_charge_behaviour bh = BAT_BEHAV_UNKNOWN;
    char active[32] = "";
    int rc = bat_read_charge_behaviour(b, &bh, active, sizeof active);
    int keep = rc == 0 || (rc > 0 && !strict);
    b->has_charge_behaviour = rc == 0;
    b->charge_behaviour = keep ? bh : BAT_BEHAV_UNKNOWN;
    snprintf(b->charge_behaviour_active, sizeof b->charge_behaviour_active, "%s", keep ? active : "");
    return rc;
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

static inline int bat_write_charge_behaviour(struct bat_device *b,
                                             enum bat_charge_behaviour target)
{
    const char *mode = bat_charge_behaviour_name(target);
    char path[512];
    if (!b || !b->present || b->is_offline_pack || b->is_peripheral || !mode ||
        bat_probe_charge_behaviour(b, 1) != 0)
        return -1;
    if (b->charge_behaviour == target) return 0;
    if (bat_write_attr(b, "charge_behaviour", mode, path, sizeof path) != 0) return -1;
    BAT_CHARGE_BEHAVIOUR_AFTER_WRITE(path, mode);
    return bat_probe_charge_behaviour(b, 0) == 0 && b->charge_behaviour == target ? 0 : -1;
}

/* Hardware charge_control_end_threshold always takes precedence over
 * charge_behaviour so standard EC threshold controls stay authoritative. */
static inline enum bat_charge_control_kind bat_charge_control_kind(const struct bat_device *b)
{
    if (!b) return BAT_CTL_NONE;
    if (b->has_end_thresh) return BAT_CTL_HW_THRESHOLD;
    if (!b->has_end_thresh && b->has_charge_behaviour) return BAT_CTL_SW_BEHAVIOUR;
    return BAT_CTL_NONE;
}

/* Check whether <power_supply>/<slot>/<attr> exists as a regular file.
 * Returns 1 if regular file, 0 if ENOENT, -1 on error or non-regular file. */
static inline int bat_present_charge_attr(const struct bat_device *b, const char *attr)
{
    if (!b || !b->name[0] || !attr || !attr[0]) return -1;
    char path[512];
    struct stat st;
    if (bat_path(path, sizeof path, "%s/%s/%s", bat_supply_root(), b->name, attr) != 0) return -1;
    if (stat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    return S_ISREG(st.st_mode) ? 1 : -1;
}

/* Single authoritative managed-charging support policy (shared by
 * battery-history and settings-power.inc):
 *   - Requires a usable pack serial number (non-empty, not "0" or "unknown").
 *   - Uses standard Linux power_supply ABI only:
 *     charge_control_end_threshold (+ charge_control_start_threshold when present),
 *     failing with "error" if either exists on sysfs but is unreadable/malformed
 *     (never silently falling back to charge_behaviour);
 *     otherwise controllable charge_behaviour (auto + inhibit-charge).
 * Returns NULL when supported, or "unsupported" / "error". */
static inline const char *bat_charge_support(const struct bat_device *b)
{
    if (!b || !b->serial[0] || !strcmp(b->serial, "0") || !strcasecmp(b->serial, "unknown"))
        return "unsupported";
    if (b->has_end_thresh) {
        if (!b->has_start_thresh && bat_present_charge_attr(b, "charge_control_start_threshold") != 0)
            return "error";
        return NULL;
    }
    if (bat_present_charge_attr(b, "charge_control_end_threshold") != 0)
        return "error";
    if (b->has_charge_behaviour)
        return NULL;
    int behav_present = bat_present_charge_attr(b, "charge_behaviour");
    if (behav_present == 0) return "unsupported";
    if (behav_present < 0) return "error";
    enum bat_charge_behaviour bh = BAT_BEHAV_UNKNOWN;
    int rc = bat_read_charge_behaviour(b, &bh, NULL, 0);
    if (rc == 0) return NULL;
    return rc > 0 ? "unsupported" : "error";
}

static inline char bat_state_code(const char *status)
{
    if (!status || !status[0]) return 'U';
    if (strcmp(status, "Charging") == 0) return 'C';
    if (strcmp(status, "Discharging") == 0) return 'D';
    if (strcmp(status, "Full") == 0) return 'F';
    if (strcmp(status, "Not charging") == 0 || strcmp(status, "Idle") == 0) return 'N';
    if (strcmp(status, "Removed") == 0) return 'R';
    return 'U';
}

static inline int bat_cmp_devices(const void *a, const void *b)
{
    const struct bat_device *x = a, *y = b;
    /* Order: inserted system packs -> offline removable packs -> peripherals */
    int rx = x->is_peripheral ? 2 : (x->is_offline_pack ? 1 : 0);
    int ry = y->is_peripheral ? 2 : (y->is_offline_pack ? 1 : 0);
    if (rx != ry) return rx - ry;
    int c = strcmp(x->name, y->name);
    return c != 0 ? c : strcmp(x->pack_id, y->pack_id);
}

/* Shared dynamic attribute decoder used by both bat_scan_live() and
 * bat_refresh_dynamic(): status, voltage_now, energy_now/charge_now,
 * power_now/current_now, capacity, and charge_behaviour.
 * Caller has already populated b->name and (when known) b->voltage_design_v
 * and b->energy_full_wh. */
static inline void bat_read_dynamic(const char *root, struct bat_device *b, int64_t now_ts)
{
    if (bat_read_line(root, b->name, "status", b->status, sizeof b->status) != 0)
        snprintf(b->status, sizeof b->status, "Unknown");
    b->present = 1;
    b->last_seen_ts = now_ts;

    b->voltage_v = bat_read_micro(root, b->name, "voltage_now", 1);
    double ref_v = b->voltage_design_v > 0 ? b->voltage_design_v : b->voltage_v;
    /* A pack that reports charge only: charge_now at its design voltage. */
    b->energy_now_wh = bat_read_micro(root, b->name, "energy_now", 0);
    double cnow = b->energy_now_wh < 0 && ref_v > 0 ? bat_read_micro(root, b->name, "charge_now", 0) : -1.0;
    if (cnow >= 0) b->energy_now_wh = cnow * ref_v;

    b->power_w = bat_read_micro(root, b->name, "power_now", 0);
    if (b->power_w < 0) {
        int iok = 0;
        long long ua = power_supply_read_ll(root, b->name, "current_now", &iok);
        double v = b->voltage_v > 0 ? b->voltage_v : ref_v;
        if (iok && ua < 0) ua = -ua;
        if (iok && ua >= 0 && v > 0) b->power_w = ((double)ua / 1e6) * v;
    }

    if (b->energy_now_wh >= 0 && b->energy_full_wh > 0.01) {
        double dp = (b->energy_now_wh / b->energy_full_wh) * 1000.0;
        if (dp < 0) dp = 0;
        if (dp > 1000) dp = 1000;
        b->capacity_decipct = (int)(dp + 0.5);
        b->capacity_pct = (b->capacity_decipct + 5) / 10;
    } else {
        int cap_ok = 0;
        long long cap = power_supply_read_ll(root, b->name, "capacity", &cap_ok);
        if (cap_ok && cap >= 0) {
            if (cap > 100) cap = 100;
            b->capacity_pct = (int)cap;
            b->capacity_decipct = (int)cap * 10;
        }
    }
    (void)bat_probe_charge_behaviour(b, 0);
}

/* A supply that reports present=0 has no pack in its slot. */
static inline int bat_pack_present(const char *root, const char *name)
{
    int ok = 0;
    long long present = power_supply_read_ll(root, name, "present", &ok);
    return !(ok && present == 0);
}

/* Refresh only the dynamic attributes of a live battery pack already discovered
 * by bat_scan_live(); static identity, design and threshold fields are kept.
 * Returns 0, or -1 if the pack is no longer present. */
static inline int bat_refresh_dynamic(struct bat_device *b, int64_t now_ts)
{
    const char *root = bat_supply_root();
    char dir[512];
    if (bat_path(dir, sizeof dir, "%s/%s", root, b->name) != 0 || access(dir, F_OK) != 0 ||
        !bat_pack_present(root, b->name))
        return -1;
    bat_read_dynamic(root, b, now_ts);
    return 0;
}

/* Infer display-only ac->online from Charging/Full system packs when no system
 * adapter supply exists in /sys/class/power_supply (leaves ac->system UNKNOWN). */
static inline void bat_infer_ac_from_packs(struct power_supply_ac *ac,
                                           const struct bat_device *devs, int count)
{
    if (!ac || ac->any_adapter || count <= 0) return;
    for (int i = 0; i < count; i++) {
        if (!devs[i].is_peripheral &&
            (strcmp(devs[i].status, "Charging") == 0 || strcmp(devs[i].status, "Full") == 0)) {
            ac->online = 1;
            return;
        }
    }
}

/* Pack identity as sysfs reports it (vendor, model, serial), and its comparison. */
static inline void bat_read_identity(const char *root, const char *name, struct bat_device *b)
{
    bat_read_line(root, name, "manufacturer", b->vendor, sizeof b->vendor);
    bat_read_line(root, name, "model_name", b->model, sizeof b->model);
    bat_read_line(root, name, "serial_number", b->serial, sizeof b->serial);
}

static inline int bat_same_identity(const struct bat_device *a, const struct bat_device *b)
{
    return !strcmp(a->vendor, b->vendor) && !strcmp(a->model, b->model) && !strcmp(a->serial, b->serial);
}

/* Scan live /sys/class/power_supply batteries; the system AC state and adapter
 * telemetry come from the shared reader (power_supply_scan_ac). */
static inline int bat_scan_live(struct bat_device *devs, int max, struct power_supply_ac *ac)
{
    const char *root = bat_supply_root();
    if (ac) (void)power_supply_scan_ac(root, ac, 1);
    DIR *d = opendir(root);
    if (!d) return 0;
    int count = 0;
    int64_t now_ts = bat_now_ts();
    struct dirent *e;
    while (count < max && (e = readdir(d)) != NULL) {
        const char *name = e->d_name;
        char type[32] = "", scope[32] = "";
        if (!power_supply_safe_name(name) || bat_read_line(root, name, "type", type, sizeof type) != 0 ||
            strcmp(type, "Battery") != 0 || !bat_pack_present(root, name))
            continue;
        struct bat_device *b = &devs[count];
        bat_device_init(b);
        snprintf(b->name, sizeof b->name, "%.47s", name);
        b->is_peripheral = bat_read_line(root, name, "scope", scope, sizeof scope) == 0 && strcmp(scope, "Device") == 0;
        bat_read_identity(root, name, b);
        bat_read_line(root, name, "technology", b->technology, sizeof b->technology);
        if (b->technology[0] && strcasecmp(b->technology, "Unknown") == 0) b->technology[0] = '\0';

        b->voltage_v = bat_read_micro(root, name, "voltage_now", 1);
        b->voltage_design_v = bat_read_micro(root, name, "voltage_min_design", 1);
        if (b->voltage_design_v < 0) b->voltage_design_v = bat_read_micro(root, name, "voltage_max_design", 1);
        double ref_v = b->voltage_design_v > 0 ? b->voltage_design_v : b->voltage_v;
        b->energy_full_wh = bat_read_micro(root, name, "energy_full", 1);
        b->energy_design_wh = bat_read_micro(root, name, "energy_full_design", 1);
        if (b->energy_full_wh < 0 && ref_v > 0) { /* charge_* at the reference voltage */
            double cfull = bat_read_micro(root, name, "charge_full", 1);
            double cdes = bat_read_micro(root, name, "charge_full_design", 1);
            if (cfull > 0) b->energy_full_wh = cfull * ref_v;
            if (cdes > 0) b->energy_design_wh = cdes * ref_v;
        }
        b->health_pct = bat_health(b->energy_full_wh, b->energy_design_wh);
        if (!(b->energy_full_wh > 0 && b->energy_design_wh > 0)) {
            int cfok = 0, cdok = 0;
            long long cfull = power_supply_read_ll(root, name, "charge_full", &cfok);
            long long cdes = power_supply_read_ll(root, name, "charge_full_design", &cdok);
            if (cfok && cdok && cfull > 0 && cdes > 0) b->health_pct = bat_health((double)cfull, (double)cdes);
        }

        bat_read_dynamic(root, b, now_ts);

        int ok = 0;
        long long cyc = power_supply_read_ll(root, name, "cycle_count", &ok);
        if (ok && cyc > 0 && cyc < 60000) b->cycles = (int)cyc;
        long long t10 = power_supply_read_ll(root, name, "temp", &ok);
        if (ok && t10 > -400 && t10 < 1200) b->temp_c = (double)t10 / 10.0;
        long long sv = power_supply_read_ll(root, name, "charge_control_start_threshold", &ok);
        if (ok && sv >= 0 && sv <= 100) {
            b->has_start_thresh = 1;
            b->start_thresh = (int)sv;
            snprintf(b->start_attr, sizeof b->start_attr, "charge_control_start_threshold");
        }
        long long ev = power_supply_read_ll(root, name, "charge_control_end_threshold", &ok);
        if (ok && ev > 0 && ev <= 100) {
            b->has_end_thresh = 1;
            b->end_thresh = (int)ev;
            snprintf(b->end_attr, sizeof b->end_attr, "charge_control_end_threshold");
        }
        bat_compute_pack_id(b);
        count++;
    }
    closedir(d);
    if (count > 1) qsort(devs, (size_t)count, sizeof devs[0], bat_cmp_devices);
    bat_infer_ac_from_packs(ac, devs, count);
    return count;
}

/* --- Persistent Pack Metadata (.meta) for Removable Pack Tracking --- */

static inline int bat_save_pack_meta(const struct bat_device *b, int inserted, int64_t ts)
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

static inline int bat_load_pack_meta(const char *meta_path, struct bat_device *b, int *inserted_out)
{
    FILE *f = fopen(meta_path, "r");
    if (!f) return -1;
    bat_device_init(b);
    int ins = 0;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = '\0';
        int v = atoi(eq);
        if (strcmp(line, "pack_id") == 0) snprintf(b->pack_id, sizeof b->pack_id, "%s", eq);
        else if (strcmp(line, "slot") == 0) snprintf(b->name, sizeof b->name, "%s", eq);
        else if (strcmp(line, "inserted") == 0) ins = v;
        else if (strcmp(line, "last_seen") == 0) b->last_seen_ts = strtoll(eq, NULL, 10);
        else if (strcmp(line, "vendor") == 0) snprintf(b->vendor, sizeof b->vendor, "%s", eq);
        else if (strcmp(line, "model") == 0) snprintf(b->model, sizeof b->model, "%s", eq);
        else if (strcmp(line, "serial") == 0) snprintf(b->serial, sizeof b->serial, "%s", eq);
        else if (strcmp(line, "technology") == 0) snprintf(b->technology, sizeof b->technology, "%s", eq);
        else if (strcmp(line, "capacity_decipct") == 0 && v >= 0 && v <= 1000) {
            b->capacity_decipct = v;
            b->capacity_pct = (v + 5) / 10;
        } else if (strcmp(line, "energy_now_mwh") == 0 && v >= 0) b->energy_now_wh = v / 1000.0;
        else if (strcmp(line, "energy_full_mwh") == 0 && v > 0) b->energy_full_wh = v / 1000.0;
        else if (strcmp(line, "energy_design_mwh") == 0 && v > 0) b->energy_design_wh = v / 1000.0;
        else if (strcmp(line, "voltage_design_mv") == 0 && v > 0) b->voltage_design_v = v / 1000.0;
        else if (strcmp(line, "cycles") == 0 && v > 0) b->cycles = v;
    }
    fclose(f);
    if (!bat_safe_name(b->pack_id)) return -1;
    b->health_pct = bat_health(b->energy_full_wh, b->energy_design_wh);
    snprintf(b->status, sizeof b->status, "Removed");
    b->is_offline_pack = 1;
    if (inserted_out) *inserted_out = ins;
    return 0;
}

/* Every pack recorded in a .meta file of the history directory, loaded, in
 * directory order; fn returns nonzero to stop early. */
static inline void bat_each_meta(int (*fn)(const struct bat_device *b, int inserted, void *arg), void *arg)
{
    DIR *hd = opendir(bat_history_dir());
    if (!hd) return;
    struct dirent *e;
    while ((e = readdir(hd)) != NULL) {
        size_t len = strlen(e->d_name);
        char mpath[560];
        struct bat_device b;
        int ins = 0;
        if (len > 5 && strcmp(e->d_name + len - 5, ".meta") == 0 &&
            bat_path(mpath, sizeof mpath, "%s/%s", bat_history_dir(), e->d_name) == 0 &&
            bat_load_pack_meta(mpath, &b, &ins) == 0 && fn(&b, ins, arg))
            break;
    }
    closedir(hd);
}

struct bat_meta_scan {
    struct bat_device *devs;
    int count, max;
    int64_t now_ts;
};

/* bat_scan's visitor: a removed pack seen within BAT_KEEP_SECONDS and not live. */
static inline int bat_scan_add_offline(const struct bat_device *saved, int inserted, void *arg)
{
    struct bat_meta_scan *s = arg;
    (void)inserted;
    if (!(s->now_ts >= 946684800LL && saved->last_seen_ts > 0 &&
          s->now_ts - saved->last_seen_ts > BAT_KEEP_SECONDS)) {
        int i = 0;
        while (i < s->count && (s->devs[i].is_peripheral || strcmp(s->devs[i].pack_id, saved->pack_id) != 0)) i++;
        if (i == s->count) s->devs[s->count++] = *saved;
    }
    return s->count >= s->max;
}

/* Scan live devices AND append any recently seen offline removable battery
 * packs from .meta files in the history directory that are not inserted. */
static inline int bat_scan(struct bat_device *devs, int max, struct power_supply_ac *ac)
{
    struct bat_meta_scan s = { devs, bat_scan_live(devs, max, ac), max, bat_now_ts() };
    if (s.count < max) bat_each_meta(bat_scan_add_offline, &s);
    if (s.count > 1) qsort(devs, (size_t)s.count, sizeof devs[0], bat_cmp_devices);
    return s.count;
}

/* --- Sample & Handoff Event I/O --- */

static inline int bat_parse_sample_line(const char *line, struct bat_sample *out)
{
    long long ts = 0;
    int dp = 0, pmw = 0, emwh = 0, vmv = 0, ac = 0, off = 0;
    char st = 'U';
    if (sscanf(line, "%lld\t%d\t%d\t%d\t%d\t%c\t%d%n",
               &ts, &dp, &pmw, &emwh, &vmv, &st, &ac, &off) != 7) {
        return -1;
    }
    if (ts < 946684800LL || dp < 0 || dp > 1000) return -1;
    out->ts = (int64_t)ts;
    out->decipct = dp;
    out->power_mw = pmw < 0 ? 0 : pmw;
    out->energy_mwh = emwh < 0 ? 0 : emwh;
    out->voltage_mv = vmv < 0 ? 0 : vmv;
    out->state = st;
    out->ac = ac ? 1 : 0;
    /* An eighth column is optional for old graph readers. Missing provenance
     * in pre-adaptive logs does not establish an observed interval. */
    out->ac_verified = (ac == 0 || ac == 1) && line[off] == '\t' && line[off + 1] == '1' &&
                       (line[off + 2] == '\n' || line[off + 2] == '\r' || !line[off + 2]);
    return 0;
}

/* Drop rows older than cutoff (column 1, or column 2 for events.tsv) and
 * republish the file through the one atomic writer. */
static inline void bat_compact_file(const char *path, int64_t cutoff)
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
static inline FILE *bat_append_open(const char *name, char *path, size_t size)
{
    (void)mkdir(bat_history_dir(), 0755);
    return bat_path(path, size, "%s/%s.tsv", bat_history_dir(), name) == 0 ? fopen(path, "a") : NULL;
}

static inline int bat_append_close(FILE *f, int wrote, const char *path, int64_t ts, long cap)
{
    long pos = ftell(f);
    if (fclose(f) != 0 || !wrote) return -1;
    if (ts >= 946684800LL && pos > cap) bat_compact_file(path, ts - BAT_KEEP_SECONDS);
    return 0;
}

/* Append a batch of samples for pack_id in a single open/write/close. */
static inline int bat_append_samples_batch(const char *pack_id, const struct bat_sample *samples, int count)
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

static inline int bat_append_sample(const char *pack_id, const struct bat_sample *s)
{
    return s->ts < 946684800LL ? -1 : bat_append_samples_batch(pack_id, s, 1);
}

static inline int bat_append_handoff(const char *kind, int64_t ts, const char *slot,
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

static inline int bat_load_handoffs(int64_t since_ts, struct bat_handoff_event *out, int max)
{
    if (max <= 0) return 0;
    char path[560], line[384];
    FILE *f = bat_path(path, sizeof path, "%s/events.tsv", bat_history_dir()) == 0 ? fopen(path, "r") : NULL;
    if (!f) return 0;
    int count = 0;
    while (fgets(line, sizeof line, f)) {
        struct bat_handoff_event ev;
        memset(&ev, 0, sizeof ev);
        long long ts = 0;
        if (sscanf(line, "%15[^\t]\t%lld\t%47[^\t]\t%95[^\t]\t%d\t%95[^\t\r\n]\t%d",
                   ev.kind, &ts, ev.slot, ev.pack_a, &ev.dpct_a, ev.pack_b, &ev.dpct_b) != 7) {
            continue;
        }
        ev.ts = (int64_t)ts;
        if (ev.ts < since_ts) continue;
        if (count == max) {
            memmove(out, out + 1, (size_t)(max - 1) * sizeof out[0]);
            count = max - 1;
        }
        out[count++] = ev;
    }
    fclose(f);
    return count;
}

static inline void bat_sample_from_device(const struct bat_device *b, int ac_online,
                                          int64_t now_ts, struct bat_sample *out)
{
    out->ts = now_ts;
    out->decipct = b->capacity_decipct;
    out->power_mw = bat_milli(b->power_w, 1, 0);
    out->energy_mwh = bat_milli(b->energy_now_wh, 1, 0);
    out->voltage_mv = bat_milli(b->voltage_v, 0, 0);
    out->state = bat_state_code(b->status);
    out->ac = ac_online ? 1 : 0;
    out->ac_verified = 0;
}

/* Curves need chronological samples; charging needs the actual append order
 * so clock reversals cannot disappear. */
static inline int bat_load_samples(const char *pack_id, const char *slot_fallback,
                                   int64_t since_ts, struct bat_sample *out, int max,
                                   int append_order)
{
    if (!bat_safe_name(pack_id) || max <= 0) return 0;
    char path[560], line[256];
    if (bat_path(path, sizeof path, "%s/%s.tsv", bat_history_dir(), pack_id) != 0) return 0;
    FILE *f = fopen(path, "r");
    if (!f && slot_fallback && bat_safe_name(slot_fallback) && strcmp(pack_id, slot_fallback) != 0 &&
        bat_path(path, sizeof path, "%s/%s.tsv", bat_history_dir(), slot_fallback) == 0)
        f = fopen(path, "r");
    if (!f) return 0;
    struct bat_sample prev = { 0 };
    int has_prev = 0, count = 0;
    while (fgets(line, sizeof line, f)) {
        struct bat_sample s;
        if (bat_parse_sample_line(line, &s) != 0) continue;
        if (append_order && s.ts < since_ts) {
            /* A backdated observation invalidates any eligible earlier rows. */
            count = 0;
            continue;
        }
        if (s.ts < since_ts) {
            prev = s;
            has_prev = 1;
            continue;
        }
        if (has_prev && count == 0 && (prev.state == 'R' || since_ts - prev.ts <= 600)) {
            out[count++] = prev;
            has_prev = 0;
        }
        if (!append_order && count > 0 && s.ts < out[count - 1].ts) continue;
        if (count == max) {
            memmove(out, out + 1, (size_t)(max - 1) * sizeof out[0]);
            count = max - 1;
        }
        out[count++] = s;
    }
    if (count == 0 && has_prev && prev.state == 'R') out[count++] = prev;
    if (append_order && ferror(f)) count = 0;
    fclose(f);
    return count;
}

static inline int bat_load_history(const char *pack_id, const char *slot_fallback,
                                   int64_t since_ts, struct bat_sample *out, int max)
{
    return bat_load_samples(pack_id, slot_fallback, since_ts, out, max, 0);
}

#endif
