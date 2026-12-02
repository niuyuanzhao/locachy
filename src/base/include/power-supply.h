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
    char name[48];                    /* First observed system input supply name */
    double voltage_v;                 /* Active adapter voltage_now in V, or < 0 if unknown */
    double current_a;                 /* Active adapter current_now/current_max in A, or < 0 if unknown */
};

/* Effective power_supply root directory: LOCACHY_POWER_SUPPLY_DIR or POWER_SUPPLY_ROOT. */
const char *power_supply_root(void);

/* Non-empty supply entry name with no path traversal or unsafe characters. */
int power_supply_safe_name(const char *name);

/* Read trimmed first line of <root>/<sub|->/<attr> into out. Returns 0 or -1. */
int power_supply_read_line(const char *root, const char *sub, const char *attr,
                           char *out, size_t size);

/* Read strict base-10 integer from <root>/<sub|->/<attr>. Sets *ok to 1 on success, 0 on error. */
long long power_supply_read_ll(const char *root, const char *sub, const char *attr, int *ok);

/* True when a supply of the given type and scope is a system power input
 * (Mains, USB*, or Wireless, and scope != "Device"). */
int power_supply_is_system_input(const char *type, const char *scope);

/* Reset *ac to empty/unknown defaults (voltage_v = current_a = -1.0). */
void power_supply_ac_init(struct power_supply_ac *ac);

/* Observe one non-Battery supply entry into *ac and *incomplete.
 * Returns 1 if this entry is an online system power input (so callers may read
 * optional adapter telemetry such as voltage_now/current_now), 0 otherwise. */
int power_supply_observe_adapter(struct power_supply_ac *ac, const char *root,
                                 const char *name, const char *type, int *incomplete);

/* Finalize *ac after scanning all supplies (downgrades OFFLINE to UNKNOWN if
 * any system input had an unreadable online attribute). */
void power_supply_ac_finish(struct power_supply_ac *ac, int incomplete);

/* Scan root (or power_supply_root() when root == NULL) for system AC inputs.
 * When read_telemetry is non-zero, also populates voltage_v and current_a from
 * online system inputs. Returns 0 on success, -1 if opendir(root) failed. */
int power_supply_scan_ac(const char *root, struct power_supply_ac *ac, int read_telemetry);

#endif
