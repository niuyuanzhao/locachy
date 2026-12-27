/*
 * Canonical Linux /sys/class/power_supply reader (base/power-supply.c).
 *
 * One source of truth for system AC input classification across process 1,
 * status bar, searchd, firmware guard, settings and battery-history:
 *   - System power inputs are supplies whose type is "Mains", "USB*" (USB,
 *     USB_DCP, USB_CDP, USB_ACA, USB_C, USB_PD, USB_PD_DRP, ...), or
 *     "Wireless", and whose scope is NOT "Device".
 *   - Per sysfs-class-power ABI, online > 0 (including 2 for USB-PD
 *     programmable power) means online; 0 means offline; unreadable/negative
 *     leaves the system AC state incomplete (unknown unless another system
 *     supply is confirmed online).
 *   - Peripheral supplies (scope == "Device") never affect system AC state.
 */
#ifndef LOCACHY_POWER_SUPPLY_H
#define LOCACHY_POWER_SUPPLY_H

#include <stddef.h>

#ifndef POWER_SUPPLY_ROOT
#define POWER_SUPPLY_ROOT "/sys/class/power_supply"
#endif

enum power_supply_ac_state {
    POWER_AC_UNKNOWN = 0,
    POWER_AC_OFFLINE = 1,
    POWER_AC_ONLINE  = 2,
};

struct power_supply_ac {
    int any_adapter;                  /* 1 if any system input supply reported a valid online value */
    int online;                       /* 1 if any system input supply has online > 0 */
    enum power_supply_ac_state system; /* Verified system AC input state (never inferred from batteries) */
    double voltage_v;                 /* Active adapter voltage_now in V, or < 0 if unknown */
    double current_a;                 /* Active adapter current_now/current_max in A, or < 0 if unknown */
};

/* Effective power_supply root directory: LOCACHY_POWER_SUPPLY_DIR or POWER_SUPPLY_ROOT. */
const char *power_supply_root(void);

/* Non-empty supply entry name with no path traversal or unsafe characters. */
int power_supply_safe_name(const char *name);

/* True when a supply of the given type and scope is a system power input
 * (Mains, USB*, or Wireless, and scope != "Device"). */
int power_supply_is_system_input(const char *type, const char *scope);

enum power_supply_sample {
    POWER_PACK_PRESENT, POWER_PACK_CAPACITY, POWER_PACK_ENERGY_NOW, POWER_PACK_ENERGY_FULL,
    POWER_PACK_CHARGE_NOW, POWER_PACK_CHARGE_FULL, POWER_PACK_VOLTAGE_NOW, POWER_PACK_VOLTAGE_MIN_DESIGN,
    POWER_PACK_POWER_NOW, POWER_PACK_CURRENT_NOW, POWER_PACK_ALARM,
    POWER_PACK_ENERGY_FULL_DESIGN, POWER_PACK_CHARGE_FULL_DESIGN, POWER_PACK_VOLTAGE_MAX_DESIGN,
    POWER_PACK_SAMPLE_COUNT
};

enum power_supply_flags {
    POWER_SCAN_PACKS = 1u,       /* status, presence, scope and raw capacity */
    POWER_SCAN_PERIPHERALS = 2u, /* include Device batteries in the visit/aggregates */
    POWER_SCAN_NORMALIZED = 4u,  /* energy, power and capacity, with charge/current fallback */
    POWER_SCAN_RAW = 8u,         /* also read both unit families and both rates unconditionally */
    POWER_SCAN_DESIGN = 16u,     /* design values for pack history */
    POWER_SCAN_ALARM = 32u,      /* raw alarm, in the pack's native unit */
    POWER_SCAN_AC_TELEMETRY = 64u
};

enum power_supply_state { PS_UNKNOWN, PS_CHARGING, PS_DISCHARGING, PS_FULL, PS_IDLE };
enum power_supply_limit { POWER_LIMIT_START = 1, POWER_LIMIT_END = 2 };
struct power_supply_limits {
    int start_pct, end_pct;
    unsigned present, valid;
    int inactive;  /* 0: bounds active, 1: disabled normally, <0: explicit EC mode. */
};

enum power_charge_backend {
    POWER_CHARGE_NONE, POWER_CHARGE_THRESHOLD, POWER_CHARGE_EC_SUSTAIN,
    POWER_CHARGE_BEHAVIOUR, POWER_CHARGE_EC_IDLE, POWER_CHARGE_CURRENT, POWER_CHARGE_PROFILE,
    POWER_CHARGE_COUNT,
};

struct power_charge {
    enum power_charge_backend backend;
    int version, error;
    char supply[256];  /* Empty for a pack-local or character-device control. */
    struct power_supply_limits limits;
};

struct power_charge_value {
    int current, maximum;
    char mode[32];
};

/* Probe in priority order; allow_global is only for a single system pack.
 * A present, malformed threshold file blocks less precise controls. */
void power_charge_probe(const char *root, const char *pack, int allow_global, struct power_charge *out);
/* Read limits if desired is NULL; otherwise write its selected fields and read back. */
int power_charge_limits(const char *pack, const struct power_charge *ctl,
                        const struct power_supply_limits *desired, struct power_supply_limits *actual);
int power_charge_parse_modes(const char *line, const char *normal, const char *hold, char active[32]);
const char *power_charge_key(enum power_charge_backend backend);
const char *power_charge_mode(enum power_charge_backend backend, int hold);
int power_charge_read(const char *pack, const struct power_charge *ctl, struct power_charge_value *out);
int power_charge_set(const char *pack, const struct power_charge *ctl, const struct power_charge_value *value,
                     void (*fixture_write)(const char *, const char *));
/* Overrideable transport for the ioctl fixture, never called for an alternate
 * sysfs root unless the fixture explicitly supplies a character-device path. */
int power_charge_ec_ioctl(int fd, unsigned long request, void *message);
/* Test store override: 0 delegates, positive means handled, negative is errno. */
int power_charge_limit_store(int dir, const char *attr, const char *value);

struct power_supply_pack {
    int peripheral;
    char status[32]; /* empty if unreadable */
    unsigned valid;  /* bit indexed by power_supply_sample, even for negative raw values */
    long long raw[POWER_PACK_SAMPLE_COUNT];
    double energy_uwh, full_uwh, power_uw, capacity_pct; /* -1 when not known */
    long long raw_now, raw_full, raw_rate, raw_alarm; /* -1 if unavailable; see valid */
    int unit_is_charge; /* raw pack units: uAh/uA vs uWh/uW */
    enum power_supply_state state;
};

struct power_supply_snapshot {
    struct power_supply_ac ac; /* observed only, no battery-based inference */
    int batteries, charging, full;
    int capacities, energies, weighted, powers;
    int max_raw_capacity; /* -1 if no eligible pack reported capacity in [0,100] */
    double capacity_sum, energy_uwh, full_uwh, power_uw;
};

/* Read one live Battery entry; 0 for a sampled pack, 1 if it is absent,
 * of a different type or excluded by flags, -1 on an invalid/unreadable entry.
 * NULL/empty root uses power_supply_root(). */
/* Scan once, always collecting AC. POWER_SCAN_PACKS enables pack sampling;
 * visit (if given) is called once per accepted pack during that pass. */
typedef void (*power_supply_visit)(const char *name, const struct power_supply_pack *pack, void *arg);
int power_supply_sample(const char *root, const char *name, unsigned flags, struct power_supply_pack *pack);
int power_supply_snapshot(const char *root, unsigned flags, struct power_supply_snapshot *snapshot,
                          power_supply_visit visit, void *arg);
/* Write selected fields and report effective readback, including rounding.
 * On partial failure attempt to restore the previous pair under the same lock. */
int power_supply_set_limits(const char *root, const char *name,
                            const struct power_supply_limits *desired, struct power_supply_limits *actual);

#endif
