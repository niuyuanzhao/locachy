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

#include <stddef.h>
#include <stdint.h>

#include "power-supply.h"

#ifndef BATTERY_HISTORY_DIR
#define BATTERY_HISTORY_DIR "/var/lib/locachy/battery"
#endif

#define BAT_KEEP_SECONDS       (7 * 86400 + 7200) /* 7 days + 2 h margin */
#define BAT_COMPACT_BYTES      (512 * 1024L)
#define BAT_MAX_DEVICES        16
#define BAT_MAX_SAMPLES        12000
#define BAT_MAX_EVENTS         256
#define BAT_DEFAULT_HYSTERESIS 5

/* Pre-suspend acknowledgement file written by battery-history after completing
 * its SIGUSR1 pre-sleep release and history flush (see handle_low_power).
 * Format: "<pid> <seq> <status>\n" where status is "ok" or "error". The sleep
 * hook (link/battery-sleep-hook) finds the service through BAT_SERVICE_PID_FILE,
 * which the daemon writes at start and removes at exit. */
#define BAT_SUSPEND_ACK_FILE "suspend-ack"
#define BAT_SERVICE_PID_FILE "service.pid"

#define BAT_CHARGE_FULL_SECONDS 86400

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
    BAT_CTL_SW_CURRENT_LIMIT,
    BAT_CTL_FIXED_PROFILE,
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
    struct power_charge control;
    int capacity_known;
    long long current_ua;
    int current_known;
    int has_start_thresh, has_end_thresh;
    int start_thresh, end_thresh;
    int has_charge_behaviour;              /* 1: charge_behaviour exposes auto + inhibit-charge */
    enum bat_charge_behaviour charge_behaviour;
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

int bat_default_start(int end);
const char *bat_history_dir(void);
int bat_path(char *out, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int bat_milli(double v, int zero_ok, int fallback);
void bat_device_init(struct bat_device *b);
int bat_read_charge_status(struct bat_charge_status *status);
int64_t bat_now_ts(void);
int bat_safe_name(const char *s);

int bat_parse_charge_behaviour(const char *line,
                               enum bat_charge_behaviour *behav_out,
                               char *active_out, size_t active_size);
enum bat_charge_control_kind bat_charge_control_kind(const struct bat_device *b);
const char *bat_manual_charge_support(const struct bat_device *b);
const char *bat_charge_support(const struct bat_device *b);

int bat_refresh_dynamic(struct bat_device *b, int64_t now_ts);
void bat_infer_ac_from_packs(struct power_supply_ac *ac, const struct bat_device *devs, int count);
void bat_read_identity(const char *root, const char *name, struct bat_device *b);
int bat_same_identity(const struct bat_device *a, const struct bat_device *b);

int bat_scan_live(struct bat_device *devs, int max, struct power_supply_ac *ac);
void bat_each_meta(int (*fn)(const struct bat_device *b, int inserted, void *arg), void *arg);
int bat_scan(struct bat_device *devs, int max, struct power_supply_ac *ac);

int bat_load_handoffs(int64_t since_ts, struct bat_handoff_event *out, int max);
void bat_sample_from_device(const struct bat_device *b, int ac_online,
                            int64_t now_ts, struct bat_sample *out);
int bat_load_history(const char *pack_id, const char *slot_fallback,
                     int64_t since_ts, struct bat_sample *out, int max);

#endif
