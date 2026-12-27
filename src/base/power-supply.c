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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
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

int power_supply_is_system_input(const char *type, const char *scope)
{
    if (!type || !type[0]) return 0;
    if (scope && strcmp(scope, "Device") == 0) return 0;
    return strcmp(type, "Mains") == 0 ||
           strncmp(type, "USB", 3) == 0 ||
           strcmp(type, "Wireless") == 0;
}

static const struct {
    const char *attr;
    unsigned bit;
    long long min;
} limit_fields[] = {
    { "charge_control_start_threshold", POWER_LIMIT_START, 0 },
    { "charge_control_end_threshold", POWER_LIMIT_END, 1 },
};

static int read_control_attr(int dir, const char *attr, char *text, size_t size)
{
    int fd = openat(dir, attr, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    ssize_t n = base_read_bytes_fd(fd, text, size - 1);
    int error = n < 0 ? errno : n == 0 || (size_t)n == size - 1 || memchr(text, 0, (size_t)n) ? EINVAL : 0;
    close(fd);
    if (error) { errno = error; return -1; }
    while (n > 0 && strchr(" \t\r\n", text[n - 1])) n--;
    text[n] = '\0';
    return 0;
}

static long long read_control_number(int dir, const char *attr)
{
    char text[64], *end;
    if (read_control_attr(dir, attr, text, sizeof text) < 0) return -1;
    errno = 0;
    long long v = strtoll(text, &end, 10);
    if (errno || end == text || end[strspn(end, " \t")] || v < 0) { errno = EINVAL; return -1; }
    return v;
}

static void read_limits_fd(int dir, struct power_supply_limits *out, unsigned mask)
{
    *out = (struct power_supply_limits){ .start_pct = -1, .end_pct = -1 };
    for (size_t i = 0; i < sizeof limit_fields / sizeof limit_fields[0]; i++) {
        unsigned bit = limit_fields[i].bit;
        if (!(mask & bit)) continue;
        long long v = read_control_number(dir, limit_fields[i].attr);
        if (v < 0 && errno == ENOENT) continue;
        out->present |= bit;
        if (v < limit_fields[i].min || v > 100) continue;
        *(bit == POWER_LIMIT_START ? &out->start_pct : &out->end_pct) = (int)v;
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

static int power_supply_read_limits(const char *root, const char *name, struct power_supply_limits *out)
{
    if (!out) { errno = EINVAL; return -1; }
    int dir = supply_dir(root, name);
    if (dir < 0) return -1;
    read_limits_fd(dir, out, POWER_LIMIT_START | POWER_LIMIT_END);
    close(dir);
    return 0;
}

/* Test fixtures can model a rounding or failing sysfs store without touching hardware. */
__attribute__((weak)) int power_charge_limit_store(int dir, const char *attr, const char *value)
{
    (void)dir; (void)attr; (void)value;
    return 0;
}

static int write_control_attr(int dir, const char *attr, const char *value)
{
    char text[40];
    int len = snprintf(text, sizeof text, "%s\n", value);
    if (len < 0 || (size_t)len >= sizeof text) { errno = EINVAL; return -1; }
    int fd = openat(dir, attr, O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    ssize_t n;
    do { n = write(fd, text, (size_t)len); } while (n < 0 && errno == EINTR);
    int error = n < 0 ? errno : n != len ? EIO : 0;
    if (close(fd) < 0 && !error) error = errno;
    if (error) { errno = error; return -1; }
    return 0;
}

static int charge_lock(int fd)
{
    int rc;
    do { rc = flock(fd, LOCK_EX); } while (rc < 0 && errno == EINTR);
    return rc;
}

static int limits_pair_valid(const struct power_supply_limits *limits)
{
    return limits->start_pct < 0 || limits->end_pct < 0 || limits->start_pct <= limits->end_pct;
}

/* Each store may round or change the other field. Order subsequent stores
 * by the effective pair, not by the original request. */
static int write_limits_fd(int dir, const struct power_supply_limits *target,
                           struct power_supply_limits *actual)
{
    unsigned pending = target->valid;
    while (pending) {
        int use_end = (pending & POWER_LIMIT_END) &&
                      (!(pending & POWER_LIMIT_START) || target->end_pct > actual->end_pct ||
                       target->start_pct > actual->end_pct);
        unsigned bit = use_end ? POWER_LIMIT_END : POWER_LIMIT_START;
        int value = use_end ? target->end_pct : target->start_pct;
        int prior = use_end ? actual->end_pct : actual->start_pct;
        pending &= ~bit;
        if (value == prior) continue;
        if ((use_end && actual->start_pct > value) ||
            (!use_end && actual->end_pct >= 0 && actual->end_pct < value)) { errno = EINVAL; return -1; }
        char text[16];
        snprintf(text, sizeof text, "%d", value);
        const char *attr = limit_fields[use_end].attr;
        int rc = power_charge_limit_store(dir, attr, text);
        if (!rc) rc = write_control_attr(dir, attr, text);
        int error = errno;
        read_limits_fd(dir, actual, POWER_LIMIT_START | POWER_LIMIT_END);
        if (rc < 0) { errno = error; return -1; }
        if ((actual->present & ~actual->valid) || !(actual->valid & bit) || !limits_pair_valid(actual)) {
            errno = EIO;
            return -1;
        }
    }
    return 0;
}

int power_supply_set_limits(const char *root, const char *name,
                            const struct power_supply_limits *desired, struct power_supply_limits *actual)
{
    const unsigned all = POWER_LIMIT_START | POWER_LIMIT_END;
    if (!desired || (desired->valid & ~all)) { errno = EINVAL; return -1; }
    struct power_supply_limits wanted = *desired;
    if (actual) *actual = (struct power_supply_limits){ .start_pct = -1, .end_pct = -1 };
    int dir = supply_dir(root, name);
    if (dir < 0) return -1;
    int error = charge_lock(dir) < 0 ? errno : 0;
    if (!error) {
        struct power_supply_limits old;
        unsigned mask = wanted.valid;
        read_limits_fd(dir, &old, all);
        struct power_supply_limits after = old;
        if (!(mask & POWER_LIMIT_START)) wanted.start_pct = old.start_pct;
        if (!(mask & POWER_LIMIT_END)) wanted.end_pct = old.end_pct;
        if (mask & ~old.present) error = EOPNOTSUPP;
        else if (mask && (old.present & ~old.valid)) error = EIO;
        else if (((mask & POWER_LIMIT_START) && (wanted.start_pct < 0 || wanted.start_pct > 100)) ||
                 ((mask & POWER_LIMIT_END) && (wanted.end_pct < 1 || wanted.end_pct > 100)) ||
                 (mask && !limits_pair_valid(&wanted))) error = EINVAL;
        else if (write_limits_fd(dir, &wanted, &after) < 0) {
            error = errno;
            if (write_limits_fd(dir, &old, &after) < 0 || after.start_pct != old.start_pct || after.end_pct != old.end_pct)
                error = EIO;
        }
        if (actual) *actual = after;
    }
    close(dir);
    if (error) { errno = error; return -1; }
    return 0;
}

/* Linux cros_ec_chardev.h / cros_ec_commands.h. ioctl uses native u32s;
 * the embedded-controller wire payload uses little-endian fields. */
struct ec_ioctl_header { uint32_t version, command, outsize, insize, result; };
struct ec_charge_req { uint8_t mode[4], cmd, flags; int8_t lower, upper; };
struct ec_charge_resp { uint8_t mode[4]; int8_t lower, upper; uint8_t flags, reserved; };
union ec_payload { uint8_t bytes[8]; struct ec_charge_req req; struct ec_charge_resp resp; };
struct ec_message { struct ec_ioctl_header header; union ec_payload data; };
_Static_assert(sizeof(struct ec_ioctl_header) == 20 && offsetof(struct ec_message, data) == 20 &&
               sizeof(struct ec_charge_req) == 8 && sizeof(struct ec_charge_resp) == 8, "embedded controller ABI");
#define EC_XCMD _IOWR(0xEC, 0, struct ec_ioctl_header)

enum { EC_GET_VERSIONS = 0x0008, EC_CHARGE_CONTROL = 0x0096, EC_ALTERNATE_CHARGE_LIMIT = 0x3e03 };

__attribute__((weak)) int power_charge_ec_ioctl(int fd, unsigned long request, void *message)
{
    return ioctl(fd, request, message);
}

static int ec_open(const char *root)
{
    const char *path = getenv("LOCACHY_CROS_EC_DEV");
    if (!path || !*path) {
        if (root && *root && strcmp(root, POWER_SUPPLY_ROOT)) { errno = ENOENT; return -1; }
        path = "/dev/cros_ec";
    }
    return open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
}

static int ec_xfer(int fd, uint32_t cmd, int version, union ec_payload *data, uint32_t out, uint32_t in)
{
    struct ec_message msg = { .header = { (uint32_t)version, cmd, out, in, 0 }, .data = *data };
    int n = power_charge_ec_ioctl(fd, EC_XCMD, &msg);
    if (n < 0) return -1;
    if (msg.header.result || (uint32_t)n != in) {
        /* Unknown command/parameter is how GET_CMD_VERSIONS reports absent commands. */
        errno = msg.header.result == 1 || msg.header.result == 3 ? EOPNOTSUPP : EIO;
        return -1;
    }
    *data = msg.data;
    return 0;
}

static int ec_versions(int fd, unsigned command, uint32_t *mask)
{
    union ec_payload data = { .bytes = { (uint8_t)command, (uint8_t)(command >> 8) } };
    *mask = 0;
    if (ec_xfer(fd, EC_GET_VERSIONS, 1, &data, 2, 4) < 0) return errno == EOPNOTSUPP ? 0 : -1;
    for (unsigned i = 0; i < 4; i++) *mask |= (uint32_t)data.bytes[i] << (8 * i);
    return 0;
}

static int ec_sustain_limits(int fd, int version, struct power_supply_limits *limits)
{
    union ec_payload data = { .req = { .cmd = 1 } };
    *limits = (struct power_supply_limits){ .start_pct = -1, .end_pct = -1,
                                             .present = POWER_LIMIT_START | POWER_LIMIT_END };
    if (ec_xfer(fd, EC_CHARGE_CONTROL, version, &data, sizeof data.req, sizeof data.resp) < 0) return -1;
    int start = data.resp.lower, end = data.resp.upper;
    if (data.resp.mode[0] > 2 || data.resp.mode[1] || data.resp.mode[2] || data.resp.mode[3]) { errno = EIO; return -1; }
    if (start == -1 && end == -1) {
        start = 0;
        end = 100;
        limits->inactive = data.resp.mode[0] ? -(int)data.resp.mode[0] : 1;
    }
    if (start < 0 || start > end || end > 100) { errno = EIO; return -1; }
    limits->start_pct = start;
    limits->end_pct = end;
    limits->valid = limits->present;
    return 0;
}

static int ec_sustain_set(int fd, int version, int start, int end, int off, struct power_supply_limits *actual)
{
    union ec_payload data = { .req = { .lower = off ? -1 : start, .upper = off ? -1 : end } };
    if (ec_xfer(fd, EC_CHARGE_CONTROL, version, &data, sizeof data.req, 0) < 0 ||
        ec_sustain_limits(fd, version, actual) < 0) return -1;
    if (off ? actual->inactive != 1 : actual->inactive || actual->end_pct < 1) { errno = EIO; return -1; }
    return 0;
}

int power_charge_limits(const char *pack, const struct power_charge *ctl,
                        const struct power_supply_limits *desired, struct power_supply_limits *actual)
{
    if (ctl->backend != POWER_CHARGE_EC_SUSTAIN)
        return desired ? power_supply_set_limits(NULL, pack, desired, actual) : power_supply_read_limits(NULL, pack, actual);
    struct power_supply_limits local;
    if (!actual) actual = &local;
    int fd = ec_open(power_supply_root()), rc = -1;
    *actual = (struct power_supply_limits){ .start_pct = -1, .end_pct = -1 };
    if (fd < 0) return -1;
    if (!desired || charge_lock(fd) == 0) {
        rc = ec_sustain_limits(fd, ctl->version, actual);
        if (desired && desired->valid) {
            const struct power_supply_limits old = *actual;
            int start = desired->valid & POWER_LIMIT_START ? desired->start_pct : old.start_pct;
            int end = desired->valid & POWER_LIMIT_END ? desired->end_pct : old.end_pct;
            int off = start == 0 && end == 100;
            /* Safe release is allowed even when the initial GET fails. */
            if ((rc == 0 || off) && (off || start != old.start_pct || end != old.end_pct)) {
                if (start < 0 || start > end || end < 1 || end > 100) { errno = EINVAL; rc = -1; }
                else if ((rc = ec_sustain_set(fd, ctl->version, start, end, off, actual)) < 0 && !off) {
                    int error = errno;
                    if (ec_sustain_set(fd, ctl->version, old.start_pct, old.end_pct, old.inactive || !old.end_pct, actual) < 0 ||
                        (!old.inactive && old.end_pct && (old.start_pct != actual->start_pct || old.end_pct != actual->end_pct)))
                        error = EIO;
                    errno = error;
                }
            }
        }
    }
    close(fd);
    return rc;
}

static const struct { const char *key, *normal, *hold; } charge_backends[POWER_CHARGE_COUNT] = {
    [POWER_CHARGE_THRESHOLD] = { "charge_control_end_threshold", NULL, NULL },
    [POWER_CHARGE_EC_SUSTAIN] = { "sustain", NULL, NULL },
    [POWER_CHARGE_BEHAVIOUR] = { "charge_behaviour", "auto", "inhibit-charge" },
    [POWER_CHARGE_EC_IDLE] = { "charge_idle", "auto", "inhibit-charge" },
    [POWER_CHARGE_CURRENT] = { "charge_control_limit", NULL, NULL },
    [POWER_CHARGE_PROFILE] = { "charge_types", "Standard", "Long_Life" },
};

const char *power_charge_key(enum power_charge_backend backend)
{
    return charge_backends[backend].key;
}

const char *power_charge_mode(enum power_charge_backend backend, int hold)
{
    return hold ? charge_backends[backend].hold : charge_backends[backend].normal;
}

int power_charge_parse_modes(const char *line, const char *normal, const char *hold, char active[32])
{
    unsigned found = 0, selected = 0;
    active[0] = '\0';
    if (!line) return -1;
    for (size_t n; *(line += strspn(line, " \t")); line += n) {
        n = strcspn(line, " \t");
        int bracket = line[0] == '[' || line[n - 1] == ']';
        if (bracket && (n < 3 || line[0] != '[' || line[n - 1] != ']' || selected++)) return -1;
        size_t len = n - (bracket ? 2u : 0u);
        if (len >= 32) return -1;
        char token[32];
        memcpy(token, line + bracket, len);
        token[len] = '\0';
        for (size_t k = 0; k < len; k++) {
            unsigned char c = (unsigned char)token[k];
            if (!(isalnum(c) || c == '-' || c == '_' || c == '/')) return -1;
        }
        if (!strcmp(token, normal)) found |= 1;
        if (!strcmp(token, hold)) found |= 2;
        if (bracket) memcpy(active, token, len + 1);
    }
    return !selected ? -1 : found != 3;
}

static int charge_read_fd(int fd, enum power_charge_backend backend, struct power_charge_value *out)
{
    const char *attr = power_charge_key(backend);
    if (backend != POWER_CHARGE_BEHAVIOUR && backend != POWER_CHARGE_PROFILE && backend != POWER_CHARGE_CURRENT) {
        errno = EOPNOTSUPP;
        return -1;
    }
    *out = (struct power_charge_value){0};
    if (backend == POWER_CHARGE_CURRENT) {
        long long current = read_control_number(fd, attr);
        if (current < 0 || current > INT_MAX) return -1;
        long long max = read_control_number(fd, "charge_control_limit_max");
        out->current = (int)current;
        out->maximum = max > 0 && max <= INT_MAX ? (int)max : -1;
        return 0;
    }
    char text[256];
    if (read_control_attr(fd, attr, text, sizeof text) < 0) return -1;
    int rc = power_charge_parse_modes(text, power_charge_mode(backend, 0), power_charge_mode(backend, 1), out->mode);
    if (rc) { errno = rc < 0 ? EINVAL : EOPNOTSUPP; return -1; }
    return 0;
}

int power_charge_read(const char *pack, const struct power_charge *ctl, struct power_charge_value *out)
{
    int fd = supply_dir(NULL, ctl->supply[0] ? ctl->supply : pack);
    if (fd < 0) return -1;
    int rc = charge_read_fd(fd, ctl->backend, out);
    close(fd);
    return rc;
}

int power_charge_set(const char *pack, const struct power_charge *ctl, const struct power_charge_value *value,
                     void (*fixture_write)(const char *, const char *))
{
    enum power_charge_backend backend = ctl->backend;
    if (backend == POWER_CHARGE_EC_IDLE) {
        int fd = ec_open(power_supply_root());
        if (fd < 0) return -1;
        union ec_payload data = { .req = { .mode = { !strcmp(value->mode, power_charge_mode(backend, 1)) } } };
        int rc = charge_lock(fd) == 0 ? ec_xfer(fd, EC_CHARGE_CONTROL, 1, &data, offsetof(struct ec_charge_req, cmd), 0) : -1;
        close(fd);
        return rc;
    }
    const char *attr = power_charge_key(backend), *text = value->mode;
    if (backend != POWER_CHARGE_BEHAVIOUR && backend != POWER_CHARGE_PROFILE && backend != POWER_CHARGE_CURRENT) {
        errno = EOPNOTSUPP;
        return -1;
    }
    const char *name = ctl->supply[0] ? ctl->supply : pack;
    int fd = supply_dir(NULL, name);
    if (fd < 0) return -1;
    if (charge_lock(fd) < 0) { close(fd); return -1; }
    char number[16];
    if (backend == POWER_CHARGE_CURRENT) {
        snprintf(number, sizeof number, "%d", value->current);
        text = number;
    }
    int rc = write_control_attr(fd, attr, text);
    if (!rc && fixture_write) {
        char path[PATH_MAX];
        int n = snprintf(path, sizeof path, "%s/%s/%s", power_supply_root(), name, attr);
        if (n > 0 && (size_t)n < sizeof path) fixture_write(path, text);
    }
    struct power_charge_value back;
    if (!rc && (charge_read_fd(fd, backend, &back) < 0 ||
        (backend == POWER_CHARGE_CURRENT ? back.current != value->current : strcmp(back.mode, text) != 0))) {
        errno = EIO;
        rc = -1;
    }
    close(fd);
    return rc;
}

static int charge_writable(int fd, const char *attr)
{
    struct stat st;
    return fstatat(fd, attr, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && (st.st_mode & S_IWUSR);
}

static int charge_available(int fd, enum power_charge_backend backend, int *error)
{
    struct power_charge_value value;
    if (charge_read_fd(fd, backend, &value) == 0)
        return (backend != POWER_CHARGE_CURRENT || value.maximum > 0) && charge_writable(fd, power_charge_key(backend));
    if (errno != ENOENT && errno != EOPNOTSUPP) *error = errno;
    return 0;
}

void power_charge_probe(const char *root, const char *pack, int allow_global, struct power_charge *out)
{
    *out = (struct power_charge){0};
    if (!root || !*root) root = power_supply_root();
    int dir = supply_dir(root, pack), ec = -1;
    if (dir < 0) { out->error = errno; return; }
    read_limits_fd(dir, &out->limits, POWER_LIMIT_START | POWER_LIMIT_END);
    if (out->limits.present & ~out->limits.valid) { out->error = EIO; goto done; }
    if (out->limits.present & POWER_LIMIT_END) {
        if (charge_writable(dir, limit_fields[1].attr) &&
            (!(out->limits.valid & POWER_LIMIT_START) || charge_writable(dir, limit_fields[0].attr)))
            out->backend = POWER_CHARGE_THRESHOLD;
        goto done;
    }
    uint32_t mask = 0, alternate;
    if (allow_global) {
        ec = ec_open(root);
        if (ec < 0) {
            if (errno != ENOENT && errno != ENODEV) out->error = errno;
        } else if (ec_versions(ec, EC_ALTERNATE_CHARGE_LIMIT, &alternate) < 0 ||
                   (!alternate && ec_versions(ec, EC_CHARGE_CONTROL, &mask) < 0)) out->error = errno;
    }
    if (mask & ((1u << 3) | (1u << 2))) {
        struct power_supply_limits limits;
        int version = mask & (1u << 3) ? 3 : 2;
        if (ec_sustain_limits(ec, version, &limits) == 0) {
            out->backend = POWER_CHARGE_EC_SUSTAIN;
            out->version = version;
            out->limits = limits;
            goto done;
        }
        /* A controller that names the version and refuses it has the older command; another error may pass. */
        if (errno != EOPNOTSUPP) { out->error = errno; goto done; }
    }
    if (charge_available(dir, POWER_CHARGE_BEHAVIOUR, &out->error)) out->backend = POWER_CHARGE_BEHAVIOUR;
    else if (mask & (1u << 1)) { out->backend = POWER_CHARGE_EC_IDLE; out->version = 1; }
    else if (charge_available(dir, POWER_CHARGE_CURRENT, &out->error)) out->backend = POWER_CHARGE_CURRENT;
    else {
        /* A system input can expose a shared charger control. Never pick one
         * of several unrelated controls or map a global control to two packs. */
        DIR *entries = allow_global ? opendir(root) : NULL;
        if (entries) {
            for (struct dirent *e; (e = readdir(entries));) {
                char type[32], scope[32] = "";
                if (!power_supply_safe_name(e->d_name) || base_read_attr(root, e->d_name, "type", type, sizeof type) < 0) continue;
                (void)base_read_attr(root, e->d_name, "scope", scope, sizeof scope);
                if (!power_supply_is_system_input(type, scope)) continue;
                int charger = supply_dir(root, e->d_name);
                if (charger < 0) continue;
                int available = charge_available(charger, POWER_CHARGE_CURRENT, &out->error);
                close(charger);
                if (!available) continue;
                if (out->supply[0]) { out->supply[0] = '\0'; break; }
                snprintf(out->supply, sizeof out->supply, "%s", e->d_name);
            }
            closedir(entries);
        }
        if (out->supply[0]) out->backend = POWER_CHARGE_CURRENT;
        else if (charge_available(dir, POWER_CHARGE_PROFILE, &out->error)) out->backend = POWER_CHARGE_PROFILE;
    }
    if (!out->backend && !out->error && (out->limits.valid & POWER_LIMIT_START) && charge_writable(dir, limit_fields[0].attr))
        out->backend = POWER_CHARGE_THRESHOLD;
    if (out->backend) out->error = 0;
done:
    if (ec >= 0) close(ec);
    close(dir);
}

static long long sample(struct power_supply_pack *pack, const char *root, const char *name,
                        enum power_supply_sample key, const char *attr)
{
    long long value;
    if (base_read_attr_ll(root, name, attr, &value) < 0) return -1;
    pack->valid |= 1u << key;
    pack->raw[key] = value;
    return value >= 0 ? value : -1;
}

/* What flows, in either direction: some drivers sign it (sbs-battery's
 * current_now is negative while discharging), and the status says which way. */
static double sample_rate(struct power_supply_pack *pack, const char *root, const char *name,
                          enum power_supply_sample key, const char *attr)
{
    long long value = sample(pack, root, name, key, attr);
    return pack->raw[key] < 0 ? -(double)pack->raw[key] : (double)value;
}

static int sample_pack(const char *root, const char *name, unsigned flags, struct power_supply_pack *pack)
{
    *pack = (struct power_supply_pack){ .energy_uwh = -1, .full_uwh = -1, .power_uw = -1, .capacity_pct = -1,
                                       .raw_now = -1, .raw_full = -1, .raw_rate = -1, .raw_alarm = -1 };
    char scope[32];
    pack->peripheral = base_read_attr(root, name, "scope", scope, sizeof scope) == 0 && !strcmp(scope, "Device");
    if ((pack->peripheral && !(flags & POWER_SCAN_PERIPHERALS)) ||
        sample(pack, root, name, POWER_PACK_PRESENT, "present") == 0) return 1;
    base_read_attr(root, name, "status", pack->status, sizeof pack->status);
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
        double rate = sample_rate(pack, root, name, POWER_PACK_POWER_NOW, "power_now");
        if (rate < 0 || (flags & POWER_SCAN_RAW)) {
            double current = sample_rate(pack, root, name, POWER_PACK_CURRENT_NOW, "current_now");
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
    if (flags & POWER_SCAN_ALARM) sample(pack, root, name, POWER_PACK_ALARM, "alarm");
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
    if (base_read_attr(root, name, "type", type, sizeof type) < 0) return -1;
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
        if (!power_supply_safe_name(name) || base_read_attr(root, name, "type", type, sizeof type) < 0) continue;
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
        } else {
            char scope[32] = "";
            (void)base_read_attr(root, name, "scope", scope, sizeof scope);
            if (!power_supply_is_system_input(type, scope)) continue;
            long long on;
            if (base_read_attr_ll(root, name, "online", &on) < 0 || on < 0) { incomplete = 1; continue; }
            s->ac.any_adapter = 1;
            if (on <= 0) { if (s->ac.system == POWER_AC_UNKNOWN) s->ac.system = POWER_AC_OFFLINE; continue; }
            s->ac.system = POWER_AC_ONLINE;
            s->ac.online = 1;
            if (flags & POWER_SCAN_AC_TELEMETRY) {
                long long uv, ua;
                if (base_read_attr_ll(root, name, "voltage_now", &uv) == 0 && uv > 0)
                    s->ac.voltage_v = (double)uv / 1e6;
                if ((base_read_attr_ll(root, name, "current_now", &ua) == 0 ||
                     base_read_attr_ll(root, name, "current_max", &ua) == 0) && ua > 0)
                    s->ac.current_a = (double)ua / 1e6;
            }
        }
    }
    closedir(d);
    if ((incomplete || error) && s->ac.system == POWER_AC_OFFLINE) s->ac.system = POWER_AC_UNKNOWN;
    if (error) { errno = error; return -1; }
    return 0;
}
