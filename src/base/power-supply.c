/*
 * Canonical Linux /sys/class/power_supply reader.
 *
 * Implements the sysfs-class-power AC input classification rules shared by
 * battery-history, settings, status bar, process 1, and locachy-searchd:
 *   - System power inputs are Mains, USB* (including USB_PD / USB_C / USB_DCP),
 *     and Wireless with scope != "Device".
 *   - online > 0 (including 2 for USB-PD programmable supplies) is online.
 *   - Peripheral supplies (scope == "Device") are excluded from system AC.
 *
 * Compiles cleanly under both glibc and static musl (zero external libraries).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "file-io.h"
#include "power-supply.h"

const char *power_supply_root(void)
{
    const char *env = getenv("LOCACHY_POWER_SUPPLY_DIR");
    return env && env[0] ? env : POWER_SUPPLY_ROOT;
}

int power_supply_safe_name(const char *s)
{
    if (!s || !s[0] || s[0] == '.') return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.' || *p == ':')) return 0;
    }
    return 1;
}

int power_supply_read_line(const char *dir, const char *sub, const char *attr, char *out, size_t size)
{
    return base_read_attr(dir, sub, attr, out, size);
}

long long power_supply_read_ll(const char *dir, const char *sub, const char *attr, int *ok)
{
    long long n = 0;
    int read = base_read_attr_ll(dir, sub, attr, &n) == 0;
    if (ok) *ok = read;
    return n;
}

int power_supply_is_system_input(const char *type, const char *scope)
{
    if (!type || !type[0]) return 0;
    if (scope && strcmp(scope, "Device") == 0) return 0;
    return strcmp(type, "Mains") == 0 ||
           strncmp(type, "USB", 3) == 0 ||
           strcmp(type, "Wireless") == 0;
}

static int observe_adapter(struct power_supply_ac *ac, const char *root,
                                 const char *name, const char *type, int *incomplete)
{
    char scope[32] = "";
    (void)power_supply_read_line(root, name, "scope", scope, sizeof scope);
    if (!power_supply_is_system_input(type, scope)) return 0;

    int ok = 0;
    long long on = power_supply_read_ll(root, name, "online", &ok);
    if (!ok || on < 0) {
        if (incomplete) *incomplete = 1;
        return 0;
    }
    ac->any_adapter = 1;
    if (on > 0) {
        ac->system = POWER_AC_ONLINE;
        ac->online = 1;
        return 1;
    }
    if (ac->system == POWER_AC_UNKNOWN) ac->system = POWER_AC_OFFLINE;
    return 0;
}

static const struct {
    const char *attr;
    unsigned bit;
    long long min, max;
} limit_fields[] = {
    { "charge_control_start_threshold", POWER_LIMIT_START, 0, 100 },
    { "charge_control_end_threshold", POWER_LIMIT_END, 1, 100 },
    { "alarm", POWER_LIMIT_ALARM, 0, LLONG_MAX },
};

static void read_limits_fd(int dir, struct power_supply_limits *out, unsigned mask)
{
    *out = (struct power_supply_limits){ .start_pct = -1, .end_pct = -1, .alarm = -1 };
    for (size_t i = 0; i < sizeof limit_fields / sizeof limit_fields[0]; i++) {
        unsigned bit = limit_fields[i].bit;
        if (!(mask & bit)) continue;
        int fd = openat(dir, limit_fields[i].attr, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (errno != ENOENT) out->present |= bit;
            continue;
        }
        out->present |= bit;
        char text[64], *end;
        ssize_t n = base_read_bytes_fd(fd, text, sizeof text - 1);
        close(fd);
        if (n <= 0 || (size_t)n == sizeof text - 1 || memchr(text, '\0', (size_t)n)) continue;
        text[n] = '\0';
        errno = 0;
        long long v = strtoll(text, &end, 10);
        if (errno || end == text || end[strspn(end, " \t\r\n")] ||
            v < limit_fields[i].min || v > limit_fields[i].max) continue;
        if (bit == POWER_LIMIT_START) out->start_pct = (int)v;
        else if (bit == POWER_LIMIT_END) out->end_pct = (int)v;
        else out->alarm = v;
        out->valid |= bit;
    }
}

static int supply_dir(const char *root, const char *name)
{
    if (!power_supply_safe_name(name)) { errno = EINVAL; return -1; }
    if (!root || !*root) root = power_supply_root();
    char path[PATH_MAX];
    if (base_path_join(path, sizeof path, root, name) < 0) return -1;
    /* Class entries in sysfs are symlinks. Pin their target for the transaction. */
    return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

int power_supply_read_limits(const char *root, const char *name, struct power_supply_limits *out)
{
    if (!out) { errno = EINVAL; return -1; }
    int dir = supply_dir(root, name);
    if (dir < 0) return -1;
    read_limits_fd(dir, out, POWER_LIMIT_START | POWER_LIMIT_END | POWER_LIMIT_ALARM);
    close(dir);
    return 0;
}

static int write_limit(int dir, size_t i, long long value)
{
    char text[40];
    int len = snprintf(text, sizeof text, "%lld\n", value);
    int fd = openat(dir, limit_fields[i].attr, O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n;
    do { n = write(fd, text, (size_t)len); } while (n < 0 && errno == EINTR);
    int error = n < 0 ? errno : n != len ? EIO : 0;
    if (close(fd) < 0 && !error) error = errno;
    if (error) { errno = error; return -1; }
    struct power_supply_limits readback;
    unsigned bit = limit_fields[i].bit;
    read_limits_fd(dir, &readback, bit);
    long long v = bit == POWER_LIMIT_START ? readback.start_pct :
                  bit == POWER_LIMIT_END ? readback.end_pct : readback.alarm;
    if (!(readback.valid & bit) || v != value) { errno = EIO; return -1; }
    return 0;
}

int power_supply_set_limits(const char *root, const char *name,
                            const struct power_supply_limits *desired, struct power_supply_limits *actual)
{
    const unsigned all = POWER_LIMIT_START | POWER_LIMIT_END | POWER_LIMIT_ALARM;
    if (!desired || (desired->valid & ~all)) { errno = EINVAL; return -1; }
    struct power_supply_limits wanted = *desired;
    if (actual) *actual = (struct power_supply_limits){ .start_pct = -1, .end_pct = -1, .alarm = -1 };
    int dir = supply_dir(root, name);
    if (dir < 0) return -1;
    int locked;
    do { locked = flock(dir, LOCK_EX); } while (locked < 0 && errno == EINTR);
    int error = locked < 0 ? errno : 0;
    if (!error) {
        struct power_supply_limits old;
        unsigned mask = wanted.valid;
        read_limits_fd(dir, &old, all);
        int start = mask & POWER_LIMIT_START ? wanted.start_pct : old.start_pct;
        int end = mask & POWER_LIMIT_END ? wanted.end_pct : old.end_pct;
        unsigned needed = mask;
        if (mask & (POWER_LIMIT_START | POWER_LIMIT_END))
            needed |= old.present & (POWER_LIMIT_START | POWER_LIMIT_END);
        if (mask & ~old.present) error = EOPNOTSUPP;
        else if (needed & ~old.valid) error = EIO;
        else if (((mask & POWER_LIMIT_START) && (start < 0 || start > 100)) ||
                 ((mask & POWER_LIMIT_END) && (end < 1 || end > 100)) ||
                 ((mask & POWER_LIMIT_ALARM) && wanted.alarm < 0) ||
                 ((mask & (POWER_LIMIT_START | POWER_LIMIT_END)) && start >= 0 && end >= 0 && start >= end))
            error = EINVAL;
        else if ((end > old.end_pct && write_limit(dir, 1, end) < 0) ||
                 (start != old.start_pct && write_limit(dir, 0, start) < 0) ||
                 (end < old.end_pct && write_limit(dir, 1, end) < 0) ||
                 ((mask & POWER_LIMIT_ALARM) && wanted.alarm != old.alarm && write_limit(dir, 2, wanted.alarm) < 0))
            error = errno;
        struct power_supply_limits after;
        read_limits_fd(dir, &after, all);
        if (!error && ((needed & ~after.valid) ||
            ((needed & POWER_LIMIT_START) && after.start_pct != start) ||
            ((needed & POWER_LIMIT_END) && after.end_pct != end) ||
            ((mask & POWER_LIMIT_ALARM) && after.alarm != wanted.alarm))) error = EIO;
        if (actual) *actual = after;
    }
    close(dir);
    if (error) { errno = error; return -1; }
    return 0;
}

static long long sample(struct power_supply_pack *pack, const char *root, const char *name,
                        enum power_supply_sample key, const char *attr)
{
    int ok;
    long long value = power_supply_read_ll(root, name, attr, &ok);
    if (ok) {
        pack->valid |= 1u << key;
        pack->raw[key] = value;
    }
    return ok && value >= 0 ? value : -1;
}

static int sample_pack(const char *root, const char *name, unsigned flags, struct power_supply_pack *pack)
{
    *pack = (struct power_supply_pack){ .energy_uwh = -1, .full_uwh = -1, .power_uw = -1, .capacity_pct = -1,
                                       .raw_now = -1, .raw_full = -1, .raw_rate = -1, .raw_alarm = -1,
                                       .limits = { .start_pct = -1, .end_pct = -1, .alarm = -1 } };
    char scope[32];
    pack->peripheral = power_supply_read_line(root, name, "scope", scope, sizeof scope) == 0 && !strcmp(scope, "Device");
    if ((pack->peripheral && !(flags & POWER_SCAN_PERIPHERALS)) ||
        sample(pack, root, name, POWER_PACK_PRESENT, "present") == 0) return 1;
    power_supply_read_line(root, name, "status", pack->status, sizeof pack->status);
    static const char *const states[] = { "Unknown", "Charging", "Discharging", "Full", "Not charging" };
    for (size_t i = 1; i < sizeof states / sizeof states[0]; i++)
        if (!strcmp(pack->status, states[i])) pack->state = (enum power_supply_state)i;
    double cap = sample(pack, root, name, POWER_PACK_CAPACITY, "capacity");
    if (flags & (POWER_SCAN_NORMALIZED | POWER_SCAN_RAW)) {
        double now = sample(pack, root, name, POWER_PACK_ENERGY_NOW, "energy_now");
        double total = sample(pack, root, name, POWER_PACK_ENERGY_FULL, "energy_full");
        double volts = sample(pack, root, name, POWER_PACK_VOLTAGE_NOW, "voltage_now");
        if (now < 0 || total <= 0 || (flags & POWER_SCAN_RAW)) {
            double charge = sample(pack, root, name, POWER_PACK_CHARGE_NOW, "charge_now");
            double charge_full = sample(pack, root, name, POWER_PACK_CHARGE_FULL, "charge_full");
            double reference = sample(pack, root, name, POWER_PACK_VOLTAGE_MIN_DESIGN, "voltage_min_design");
            if (reference <= 0) reference = volts;
            if ((now < 0 || total <= 0) && charge >= 0 && charge_full > 0 && reference > 0) {
                now = charge * reference / 1e6;
                total = charge_full * reference / 1e6;
            }
        }
        double rate = sample(pack, root, name, POWER_PACK_POWER_NOW, "power_now");
        if (rate < 0 || (flags & POWER_SCAN_RAW)) {
            double current = sample(pack, root, name, POWER_PACK_CURRENT_NOW, "current_now");
            if (rate < 0 && current >= 0 && volts > 0) rate = current * volts / 1e6;
        }
        pack->energy_uwh = now;
        pack->full_uwh = total;
        pack->power_uw = rate;
        if (cap < 0 && now >= 0 && total > 0) cap = now * 100.0 / total;
    }
    if (flags & POWER_SCAN_DESIGN) {
        if (!(pack->valid & (1u << POWER_PACK_VOLTAGE_MIN_DESIGN)))
            sample(pack, root, name, POWER_PACK_VOLTAGE_MIN_DESIGN, "voltage_min_design");
        sample(pack, root, name, POWER_PACK_VOLTAGE_MAX_DESIGN, "voltage_max_design");
        sample(pack, root, name, POWER_PACK_ENERGY_FULL_DESIGN, "energy_full_design");
        sample(pack, root, name, POWER_PACK_CHARGE_FULL_DESIGN, "charge_full_design");
    }
    if (flags & POWER_SCAN_LIMITS) {
        if (power_supply_read_limits(root, name, &pack->limits) < 0) return -1;
        if (pack->limits.valid & POWER_LIMIT_ALARM) {
            pack->valid |= 1u << POWER_PACK_ALARM;
            pack->raw[POWER_PACK_ALARM] = pack->limits.alarm;
        }
    } else if (flags & POWER_SCAN_ALARM) sample(pack, root, name, POWER_PACK_ALARM, "alarm");
    if (pack->valid & (1u << POWER_PACK_ALARM)) pack->raw_alarm = pack->raw[POWER_PACK_ALARM];
    if (flags & POWER_SCAN_RAW) {
        int energy = (pack->valid & (1u << POWER_PACK_ENERGY_NOW)) && pack->raw[POWER_PACK_ENERGY_NOW] >= 0 &&
                     (pack->valid & (1u << POWER_PACK_ENERGY_FULL)) && pack->raw[POWER_PACK_ENERGY_FULL] > 0;
        int charge = (pack->valid & (1u << POWER_PACK_CHARGE_NOW)) && pack->raw[POWER_PACK_CHARGE_NOW] >= 0 &&
                     (pack->valid & (1u << POWER_PACK_CHARGE_FULL)) && pack->raw[POWER_PACK_CHARGE_FULL] > 0;
        pack->unit_is_charge = !energy && charge;
        enum power_supply_sample keys[] = {
            charge && !energy ? POWER_PACK_CHARGE_NOW : POWER_PACK_ENERGY_NOW,
            charge && !energy ? POWER_PACK_CHARGE_FULL : POWER_PACK_ENERGY_FULL,
            charge && !energy ? POWER_PACK_CURRENT_NOW : POWER_PACK_POWER_NOW,
        };
        long long *raw[] = { &pack->raw_now, &pack->raw_full, &pack->raw_rate };
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
            if (pack->valid & (1u << keys[i])) *raw[i] = pack->raw[keys[i]];
    }
    if (cap >= 0 && cap <= 100) pack->capacity_pct = cap;
    return 0;
}

int power_supply_sample(const char *root, const char *name, unsigned flags, struct power_supply_pack *pack)
{
    if (!pack || !power_supply_safe_name(name)) { errno = EINVAL; return -1; }
    if (!root || !*root) root = power_supply_root();
    char type[32];
    if (power_supply_read_line(root, name, "type", type, sizeof type) < 0) return -1;
    return strcmp(type, "Battery") ? 1 : sample_pack(root, name, flags, pack);
}

int power_supply_snapshot(const char *root, unsigned flags, struct power_supply_snapshot *s,
                          power_supply_visit visit, void *arg)
{
    if (!s) { errno = EINVAL; return -1; }
    *s = (struct power_supply_snapshot){ .ac = { .voltage_v = -1, .current_a = -1 }, .max_raw_capacity = -1 };
    if (!root || !*root) root = power_supply_root();
    DIR *d = opendir(root);
    if (!d) return -1;
    int incomplete = 0, error = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) { error = errno; break; }
        const char *name = e->d_name;
        char type[32];
        if (!power_supply_safe_name(name) || power_supply_read_line(root, name, "type", type, sizeof type) < 0) continue;
        if (!strcmp(type, "Battery")) {
            struct power_supply_pack p;
            if (!(flags & POWER_SCAN_PACKS)) continue;
            int rc = sample_pack(root, name, flags, &p);
            if (rc < 0) { error = errno; break; }
            if (rc > 0) continue;
            s->batteries++;
            s->charging += p.state == PS_CHARGING;
            s->full += p.state == PS_FULL;
            if (p.capacity_pct >= 0) { s->capacity_sum += p.capacity_pct; s->capacities++; }
            long long cap = p.raw[POWER_PACK_CAPACITY];
            if ((p.valid & (1u << POWER_PACK_CAPACITY)) && cap > s->max_raw_capacity && cap <= 100)
                s->max_raw_capacity = (int)cap;
            if (p.energy_uwh >= 0) {
                s->energy_uwh += p.energy_uwh;
                s->energies++;
                if (p.full_uwh > 0) { s->full_uwh += p.full_uwh; s->weighted++; }
            }
            if (p.power_uw >= 0) { s->power_uw += p.power_uw; s->powers++; }
            if (visit) visit(name, &p, arg);
        } else if (observe_adapter(&s->ac, root, name, type, &incomplete) && (flags & POWER_SCAN_AC_TELEMETRY)) {
            int vok, iok;
            long long uv = power_supply_read_ll(root, name, "voltage_now", &vok);
            long long ua = power_supply_read_ll(root, name, "current_now", &iok);
            if (!iok) ua = power_supply_read_ll(root, name, "current_max", &iok);
            if (vok && uv > 0) s->ac.voltage_v = (double)uv / 1e6;
            if (iok && ua > 0) s->ac.current_a = (double)ua / 1e6;
        }
    }
    closedir(d);
    if ((incomplete || error) && s->ac.system == POWER_AC_OFFLINE) s->ac.system = POWER_AC_UNKNOWN;
    if (error) { errno = error; return -1; }
    return 0;
}

int power_supply_scan_ac(const char *root, struct power_supply_ac *ac, int read_telemetry)
{
    if (!ac) { errno = EINVAL; return -1; }
    struct power_supply_snapshot s;
    int rc = power_supply_snapshot(root, read_telemetry ? POWER_SCAN_AC_TELEMETRY : 0, &s, NULL, NULL);
    *ac = s.ac;
    return rc;
}
