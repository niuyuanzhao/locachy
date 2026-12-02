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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int power_supply_read_line(const char *dir, const char *sub, const char *attr,
                           char *out, size_t size)
{
    if (!dir || !attr || !out || size == 0) return -1;
    char path[512];
    int n = sub ? snprintf(path, sizeof path, "%s/%s/%s", dir, sub, attr)
                : snprintf(path, sizeof path, "%s/%s", dir, attr);
    if (n <= 0 || (size_t)n >= sizeof path) {
        out[0] = '\0';
        return -1;
    }
    FILE *f = fopen(path, "re");
    if (!f) {
        out[0] = '\0';
        return -1;
    }
    if (!fgets(out, (int)size, f)) {
        fclose(f);
        out[0] = '\0';
        return -1;
    }
    fclose(f);
    out[strcspn(out, "\r\n")] = '\0';
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t')) out[--len] = '\0';
    char *st = out;
    while (*st == ' ' || *st == '\t') st++;
    if (st != out) memmove(out, st, strlen(st) + 1);
    return 0;
}

long long power_supply_read_ll(const char *dir, const char *sub, const char *attr, int *ok)
{
    char buf[64], *end = NULL;
    if (ok) *ok = 0;
    if (power_supply_read_line(dir, sub, attr, buf, sizeof buf) != 0 || !buf[0]) return 0;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (errno || end == buf || *end != '\0') return 0;
    if (ok) *ok = 1;
    return v;
}

int power_supply_is_system_input(const char *type, const char *scope)
{
    if (!type || !type[0]) return 0;
    if (scope && strcmp(scope, "Device") == 0) return 0;
    return strcmp(type, "Mains") == 0 ||
           strncmp(type, "USB", 3) == 0 ||
           strcmp(type, "Wireless") == 0;
}

void power_supply_ac_init(struct power_supply_ac *ac)
{
    if (!ac) return;
    memset(ac, 0, sizeof *ac);
    ac->system = POWER_AC_UNKNOWN;
    ac->voltage_v = -1.0;
    ac->current_a = -1.0;
}

int power_supply_observe_adapter(struct power_supply_ac *ac, const char *root,
                                 const char *name, const char *type, int *incomplete)
{
    if (!ac || !root || !name || !type) return 0;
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
    if (!ac->name[0]) snprintf(ac->name, sizeof ac->name, "%.47s", name);
    if (on > 0) {
        ac->system = POWER_AC_ONLINE;
        ac->online = 1;
        return 1;
    }
    if (ac->system == POWER_AC_UNKNOWN) ac->system = POWER_AC_OFFLINE;
    return 0;
}

void power_supply_ac_finish(struct power_supply_ac *ac, int incomplete)
{
    if (!ac) return;
    if (incomplete && ac->system == POWER_AC_OFFLINE) ac->system = POWER_AC_UNKNOWN;
}

int power_supply_scan_ac(const char *root, struct power_supply_ac *ac, int read_telemetry)
{
    if (!ac) return -1;
    if (!root || !root[0]) root = power_supply_root();
    power_supply_ac_init(ac);
    DIR *d = opendir(root);
    if (!d) return -1;
    int incomplete = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *name = e->d_name;
        char type[32] = "";
        if (!power_supply_safe_name(name)) continue;
        if (power_supply_read_line(root, name, "type", type, sizeof type) != 0) continue;
        if (strcmp(type, "Battery") == 0) continue;
        if (power_supply_observe_adapter(ac, root, name, type, &incomplete) && read_telemetry) {
            int vok = 0, iok = 0;
            long long uv = power_supply_read_ll(root, name, "voltage_now", &vok);
            long long ua = power_supply_read_ll(root, name, "current_now", &iok);
            if (!iok) ua = power_supply_read_ll(root, name, "current_max", &iok);
            if (vok && uv > 0) ac->voltage_v = (double)uv / 1e6;
            if (iok && ua > 0) ac->current_a = (double)ua / 1e6;
        }
    }
    closedir(d);
    power_supply_ac_finish(ac, incomplete);
    return 0;
}
