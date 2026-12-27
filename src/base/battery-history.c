/*
 * Shared battery-history reader, pack-identity scanner, charge-control policy,
 * and history/handoff log loader (battery-history.h).
 *
 * Compiles cleanly under both glibc and static musl (zero external libraries).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "base.h"
#include "battery-history.h"
#include "file-io.h"
#include "power-supply.h"

int bat_default_start(int end)
{
    return end >= BAT_DEFAULT_HYSTERESIS ? end - BAT_DEFAULT_HYSTERESIS : 0;
}

const char *bat_history_dir(void)
{
    const char *env = getenv("LOCACHY_BATTERY_HISTORY_DIR");
    return env && env[0] ? env : BATTERY_HISTORY_DIR;
}

/* The one path builder (a checked snprintf): 0, or -1 when empty or cut short. */
int bat_path(char *out, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, size, fmt, ap);
    va_end(ap);
    return n > 0 && (size_t)n < size ? 0 : -1;
}

/* v (units) in rounded milli-units, or fallback when unknown: below 0, or 0
 * unless zero_ok. One rule for .meta, samples and the change check. */
int bat_milli(double v, int zero_ok, int fallback)
{
    return v > 0 || (zero_ok && v == 0) ? (int)(v * 1000.0 + 0.5) : fallback;
}

/* full / design in percent; -1 when either is unknown or the ratio is over 200. */
static double bat_health(double full, double design)
{
    double h = full > 0 && design > 0 ? (full / design) * 100.0 : -1.0;
    return h > 200.0 ? -1.0 : h;
}

/* An empty device: every measurement unknown. */
void bat_device_init(struct bat_device *b)
{
    memset(b, 0, sizeof *b);
    b->energy_now_wh = b->energy_full_wh = b->energy_design_wh = -1.0;
    b->health_pct = b->power_w = b->voltage_v = b->voltage_design_v = -1.0;
    b->temp_c = -1000.0;
    b->cycles = -1;
}

int bat_read_charge_status(struct bat_charge_status *status)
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

int64_t bat_now_ts(void)
{
    const char *ov = getenv("LOCACHY_NOW_TS");
    if (ov && ov[0]) {
        long long v = strtoll(ov, NULL, 10);
        if (v >= 946684800LL) return (int64_t)v;
    }
    return (int64_t)time(NULL);
}

int bat_safe_name(const char *s)
{
    return power_supply_safe_name(s) && !strchr(s, ':');
}

int bat_parse_charge_behaviour(const char *line, enum bat_charge_behaviour *behav_out,
                               char *active_out, size_t active_size)
{
    const char *normal = power_charge_mode(POWER_CHARGE_BEHAVIOUR, 0);
    const char *hold = power_charge_mode(POWER_CHARGE_BEHAVIOUR, 1);
    char active[32];
    int rc = power_charge_parse_modes(line, normal, hold, active);
    if (behav_out) *behav_out = rc < 0 ? BAT_BEHAV_UNKNOWN : !strcmp(active, normal) ? BAT_BEHAV_AUTO :
                               !strcmp(active, hold) ? BAT_BEHAV_INHIBIT : BAT_BEHAV_OTHER;
    if (active_out && active_size) snprintf(active_out, active_size, "%s", rc < 0 ? "" : active);
    return rc;
}

/* Unreadable or malformed: unknown. Controllable only with both modes listed. */
static void bat_probe_charge_behaviour(struct bat_device *b)
{
    enum bat_charge_behaviour mode = BAT_BEHAV_UNKNOWN;
    char buf[256];
    b->has_charge_behaviour = b->name[0] &&
        base_read_attr(power_supply_root(), b->name, power_charge_key(POWER_CHARGE_BEHAVIOUR), buf, sizeof buf) == 0 &&
        bat_parse_charge_behaviour(buf, &mode, NULL, 0) == 0;
    b->charge_behaviour = mode;
}

enum bat_charge_control_kind bat_charge_control_kind(const struct bat_device *b)
{
    if (!b) return BAT_CTL_NONE;
    switch (b->control.backend) {
    case POWER_CHARGE_THRESHOLD: case POWER_CHARGE_EC_SUSTAIN: return BAT_CTL_HW_THRESHOLD;
    case POWER_CHARGE_BEHAVIOUR: case POWER_CHARGE_EC_IDLE: return BAT_CTL_SW_BEHAVIOUR;
    case POWER_CHARGE_CURRENT: return BAT_CTL_SW_CURRENT_LIMIT;
    case POWER_CHARGE_PROFILE: return BAT_CTL_FIXED_PROFILE;
    default: return BAT_CTL_NONE;
    }
}

const char *bat_manual_charge_support(const struct bat_device *b)
{
    if (!b || !b->present || b->is_peripheral || b->is_offline_pack) return "unsupported";
    if (b->control.error) return "error";
    return b->control.backend ? NULL : "unsupported";
}

/* The caller also checks that this is the only system pack. */
const char *bat_charge_support(const struct bat_device *b)
{
    if (!b || !b->serial[0] || !strcmp(b->serial, "0") || !strcasecmp(b->serial, "unknown"))
        return "unsupported";
    const char *support = bat_manual_charge_support(b);
    if (!support && b->control.backend == POWER_CHARGE_THRESHOLD && !b->has_end_thresh) return "unsupported";
    return support;
}

static int bat_cmp_devices(const void *a, const void *b)
{
    const struct bat_device *x = a, *y = b;
    /* Order: inserted system packs -> offline removable packs -> peripherals */
    int rx = x->is_peripheral ? 2 : (x->is_offline_pack ? 1 : 0);
    int ry = y->is_peripheral ? 2 : (y->is_offline_pack ? 1 : 0);
    if (rx != ry) return rx - ry;
    int c = strcmp(x->name, y->name);
    return c != 0 ? c : strcmp(x->pack_id, y->pack_id);
}

static double bat_pack_pos(const struct power_supply_pack *p, enum power_supply_sample key)
{
    return (p->valid & (1u << key)) && p->raw[key] >= 1 ? (double)p->raw[key] / 1e6 : -1.0;
}

/* History keeps its cached design voltage/full charge between full scans.
 * Use the shared sample except where the cached reference or signed current
 * is needed for a charge-only pack. */
static void bat_decode_dynamic(const struct power_supply_pack *p, struct bat_device *b, int64_t now_ts)
{
    snprintf(b->status, sizeof b->status, "%s", p->status[0] ? p->status : "Unknown");
    b->present = 1;
    b->current_known = (p->valid & (1u << POWER_PACK_CURRENT_NOW)) != 0;
    b->current_ua = b->current_known ? p->raw[POWER_PACK_CURRENT_NOW] : 0;
    b->capacity_known = 0;
    b->last_seen_ts = now_ts;
    b->voltage_v = bat_pack_pos(p, POWER_PACK_VOLTAGE_NOW);
    double ref_v = b->voltage_design_v > 0 ? b->voltage_design_v : b->voltage_v;
    b->energy_now_wh = p->energy_uwh < 0 ? -1 : p->energy_uwh / 1e6;
    if ((p->valid & (1u << POWER_PACK_ENERGY_NOW)) && p->raw[POWER_PACK_ENERGY_NOW] >= 0) {
        /* Keep valid energy_now even when this sample had no energy_full. */
        b->energy_now_wh = (double)p->raw[POWER_PACK_ENERGY_NOW] / 1e6;
    } else if (ref_v > 0 && (p->valid & (1u << POWER_PACK_CHARGE_NOW)) && p->raw[POWER_PACK_CHARGE_NOW] >= 0) {
        b->energy_now_wh = (double)p->raw[POWER_PACK_CHARGE_NOW] * ref_v / 1e6;
    }
    b->power_w = p->power_uw < 0 ? -1 : p->power_uw / 1e6;
    if (b->power_w < 0 && (p->valid & (1u << POWER_PACK_CURRENT_NOW))) {
        double ua = (double)p->raw[POWER_PACK_CURRENT_NOW];
        double v = b->voltage_v > 0 ? b->voltage_v : ref_v;
        if (v > 0) b->power_w = (ua < 0 ? -ua : ua) * v / 1e6;
    }
    if (b->energy_now_wh >= 0 && b->energy_full_wh > 0.01) {
        double dp = (b->energy_now_wh / b->energy_full_wh) * 1000.0;
        b->capacity_decipct = dp < 0 ? 0 : dp > 1000 ? 1000 : (int)(dp + 0.5);
        b->capacity_pct = (b->capacity_decipct + 5) / 10;
        b->capacity_known = 1;
    } else if ((p->valid & (1u << POWER_PACK_CAPACITY)) && p->raw[POWER_PACK_CAPACITY] >= 0) {
        long long cap = p->raw[POWER_PACK_CAPACITY] > 100 ? 100 : p->raw[POWER_PACK_CAPACITY];
        b->capacity_pct = (int)cap;
        b->capacity_decipct = (int)cap * 10;
        b->capacity_known = 1;
    }
    bat_probe_charge_behaviour(b);
}

/* Refresh only the dynamic attributes of a live battery pack already discovered
 * by bat_scan_live(); static identity, design and threshold fields are kept.
 * Returns 0, or -1 if the pack is no longer present. */
int bat_refresh_dynamic(struct bat_device *b, int64_t now_ts)
{
    struct power_supply_pack p;
    if (power_supply_sample(NULL, b->name, POWER_SCAN_PERIPHERALS | POWER_SCAN_RAW, &p) != 0)
        return -1;
    bat_decode_dynamic(&p, b, now_ts);
    return 0;
}

/* Infer display-only ac->online from Charging/Full system packs when no system
 * adapter supply exists in /sys/class/power_supply (leaves ac->system UNKNOWN). */
void bat_infer_ac_from_packs(struct power_supply_ac *ac,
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
void bat_read_identity(const char *root, const char *name, struct bat_device *b)
{
    base_read_attr(root, name, "manufacturer", b->vendor, sizeof b->vendor);
    base_read_attr(root, name, "model_name", b->model, sizeof b->model);
    base_read_attr(root, name, "serial_number", b->serial, sizeof b->serial);
}

int bat_same_identity(const struct bat_device *a, const struct bat_device *b)
{
    return !strcmp(a->vendor, b->vendor) && !strcmp(a->model, b->model) && !strcmp(a->serial, b->serial);
}

/* A device list being filled: from the live entries of root, then from .meta files. */
struct bat_fill {
    const char *root;
    struct bat_device *devs;
    int count, max;
    int64_t now_ts;
};

static void bat_scan_visit(const char *name, const struct power_supply_pack *p, void *arg)
{
    struct bat_fill *s = arg;
    if (s->count >= s->max) return;
    const char *root = s->root;
    struct bat_device *b = &s->devs[s->count++];
    bat_device_init(b);
    snprintf(b->name, sizeof b->name, "%.47s", name);
    b->is_peripheral = p->peripheral;
    bat_read_identity(root, name, b);
    base_read_attr(root, name, "technology", b->technology, sizeof b->technology);
    if (b->technology[0] && strcasecmp(b->technology, "Unknown") == 0) b->technology[0] = '\0';

    b->voltage_v = bat_pack_pos(p, POWER_PACK_VOLTAGE_NOW);
    b->voltage_design_v = bat_pack_pos(p, POWER_PACK_VOLTAGE_MIN_DESIGN);
    if (b->voltage_design_v < 0) b->voltage_design_v = bat_pack_pos(p, POWER_PACK_VOLTAGE_MAX_DESIGN);
    double ref_v = b->voltage_design_v > 0 ? b->voltage_design_v : b->voltage_v;
    b->energy_full_wh = bat_pack_pos(p, POWER_PACK_ENERGY_FULL);
    b->energy_design_wh = bat_pack_pos(p, POWER_PACK_ENERGY_FULL_DESIGN);
    double cfull = bat_pack_pos(p, POWER_PACK_CHARGE_FULL), cdes = bat_pack_pos(p, POWER_PACK_CHARGE_FULL_DESIGN);
    if (b->energy_full_wh < 0 && ref_v > 0) {
        if (cfull > 0) b->energy_full_wh = cfull * ref_v;
        if (cdes > 0) b->energy_design_wh = cdes * ref_v;
    }
    b->health_pct = bat_health(b->energy_full_wh, b->energy_design_wh);
    if (!(b->energy_full_wh > 0 && b->energy_design_wh > 0) && cfull > 0 && cdes > 0)
        b->health_pct = bat_health(cfull, cdes);

    bat_decode_dynamic(p, b, s->now_ts);

    long long v;
    if (base_read_attr_ll(root, name, "cycle_count", &v) == 0 && v > 0 && v < 60000) b->cycles = (int)v;
    if (base_read_attr_ll(root, name, "temp", &v) == 0 && v > -400 && v < 1200) b->temp_c = (double)v / 10.0;
    /* Derive stable physical pack identifier from vendor + model + serial (+ design
     * capacity when serial is omitted). Falls back to slot name when none exist. */
    char tok[3][36] = { "", "", "" };
    const char *src[3] = { b->vendor, b->model, b->serial };
    static const size_t cap[3] = { 32, 36, 36 };
    for (int k = 0; k < 3; k++) {
        size_t w = 0;
        int prev_us = 1;
        for (const unsigned char *q = (const unsigned char *)src[k]; *q && w + 1 < cap[k]; q++) {
            if (isalnum(*q) || *q == '-') { tok[k][w++] = (char)*q; prev_us = 0; }
            else if (!prev_us) { tok[k][w++] = '_'; prev_us = 1; }
        }
        while (w > 0 && tok[k][w - 1] == '_') w--;
        tok[k][w] = '\0';
    }
    if (!tok[0][0] && !tok[1][0] && !tok[2][0]) {
        snprintf(b->pack_id, sizeof b->pack_id, "%s", b->name);
    } else {
        char tail[64], id[sizeof tok + sizeof tail]; /* longer than pack_id, which cuts it */
        if (tok[2][0]) snprintf(tail, sizeof tail, "%s", tok[2]);
        else if (b->energy_design_wh > 0.5) snprintf(tail, sizeof tail, "%dWh_%s", (int)(b->energy_design_wh + 0.5), b->name);
        else snprintf(tail, sizeof tail, "%s", b->name);
        snprintf(id, sizeof id, "%s%s%s%s%s", tok[0], tok[0][0] && tok[1][0] ? "_" : "",
                 tok[1], tok[0][0] || tok[1][0] ? "_" : "", tail);
        base_copy_z(b->pack_id, sizeof b->pack_id, id);
        if (!bat_safe_name(b->pack_id)) snprintf(b->pack_id, sizeof b->pack_id, "%s", b->name);
    }
}

/* Scan live /sys/class/power_supply batteries and system AC in one pass. */
int bat_scan_live(struct bat_device *devs, int max, struct power_supply_ac *ac)
{
    struct power_supply_snapshot snap;
    struct bat_fill s = { power_supply_root(), devs, 0, max, bat_now_ts() };
    unsigned flags = POWER_SCAN_PACKS | POWER_SCAN_PERIPHERALS | POWER_SCAN_RAW | POWER_SCAN_DESIGN |
                     (ac ? POWER_SCAN_AC_TELEMETRY : 0u);
    int rc = power_supply_snapshot(s.root, flags, &snap, bat_scan_visit, &s);
    if (ac) *ac = snap.ac;
    if (rc < 0) return 0;
    int packs = snap.batteries;
    for (int i = 0; i < s.count; i++) packs -= devs[i].is_peripheral;
    for (int i = 0; i < s.count; i++) {
        struct bat_device *b = &devs[i];
        if (b->is_peripheral) continue;
        power_charge_probe(s.root, b->name, packs == 1, &b->control);
        const struct power_supply_limits *limits = &b->control.limits;
        b->has_start_thresh = !!(limits->valid & POWER_LIMIT_START);
        b->has_end_thresh = !!(limits->valid & POWER_LIMIT_END);
        b->start_thresh = limits->start_pct;
        b->end_thresh = limits->end_pct;
    }
    if (s.count > 1) qsort(devs, (size_t)s.count, sizeof devs[0], bat_cmp_devices);
    bat_infer_ac_from_packs(ac, devs, s.count);
    return s.count;
}

/* --- Persistent Pack Metadata (.meta) for Removable Pack Tracking --- */

/* Every saved pack in directory order; a nonzero visitor result stops. */
void bat_each_meta(int (*fn)(const struct bat_device *b, int inserted, void *arg), void *arg)
{
    const char *root = bat_history_dir();
    DIR *hd = opendir(root);
    if (!hd) return;
    struct dirent *e;
    while ((e = readdir(hd)) != NULL) {
        size_t len = strlen(e->d_name);
        char path[560], line[256];
        if (len <= 5 || strcmp(e->d_name + len - 5, ".meta") ||
            base_path_join(path, sizeof path, root, e->d_name) < 0) continue;
        FILE *f = fopen(path, "r");
        if (!f) continue;
        struct bat_device b;
        bat_device_init(&b);
        int ins = 0;
        const struct { const char *k; char *out; size_t sz; } strings[] = {
            { "pack_id", b.pack_id, sizeof b.pack_id }, { "slot", b.name, sizeof b.name },
            { "vendor", b.vendor, sizeof b.vendor }, { "model", b.model, sizeof b.model },
            { "serial", b.serial, sizeof b.serial }, { "technology", b.technology, sizeof b.technology },
        };
        const struct { const char *k; double *out; int min; } milli[] = {
            { "energy_now_mwh", &b.energy_now_wh, 0 }, { "energy_full_mwh", &b.energy_full_wh, 1 },
            { "energy_design_mwh", &b.energy_design_wh, 1 }, { "voltage_design_mv", &b.voltage_design_v, 1 },
        };
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq++ = '\0';
            int v = atoi(eq), handled = 0;
            for (size_t i = 0; !handled && i < sizeof strings / sizeof *strings; i++)
                if (!strcmp(line, strings[i].k)) { base_copy_z(strings[i].out, strings[i].sz, eq); handled = 1; }
            for (size_t i = 0; !handled && i < sizeof milli / sizeof *milli; i++)
                if (!strcmp(line, milli[i].k)) { if (v >= milli[i].min) *milli[i].out = v / 1000.0; handled = 1; }
            if (handled) continue;
            if (!strcmp(line, "inserted")) ins = v;
            else if (!strcmp(line, "last_seen")) b.last_seen_ts = strtoll(eq, NULL, 10);
            else if (!strcmp(line, "capacity_decipct") && v >= 0 && v <= 1000) {
                b.capacity_decipct = v;
                b.capacity_pct = (v + 5) / 10;
            } else if (!strcmp(line, "cycles") && v > 0) b.cycles = v;
        }
        fclose(f);
        if (!bat_safe_name(b.pack_id)) continue;
        b.health_pct = bat_health(b.energy_full_wh, b.energy_design_wh);
        base_copy_z(b.status, sizeof b.status, "Removed");
        b.is_offline_pack = 1;
        if (fn(&b, ins, arg)) break;
    }
    closedir(hd);
}

/* bat_scan's visitor: a removed pack seen within BAT_KEEP_SECONDS and not live. */
static int bat_scan_add_offline(const struct bat_device *saved, int inserted, void *arg)
{
    struct bat_fill *s = arg;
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
int bat_scan(struct bat_device *devs, int max, struct power_supply_ac *ac)
{
    struct bat_fill s = { NULL, devs, bat_scan_live(devs, max, ac), max, bat_now_ts() };
    if (s.count < max) bat_each_meta(bat_scan_add_offline, &s);
    if (s.count > 1) qsort(devs, (size_t)s.count, sizeof devs[0], bat_cmp_devices);
    return s.count;
}

/* --- Sample & Handoff Event Readers --- */

int bat_load_handoffs(int64_t since_ts, struct bat_handoff_event *out, int max)
{
    if (max <= 0) return 0;
    char path[560], line[384];
    FILE *f = bat_path(path, sizeof path, "%s/events.tsv", bat_history_dir()) == 0 ? fopen(path, "r") : NULL;
    if (!f) return 0;
    int count = 0;
    while (fgets(line, sizeof line, f)) {
        struct bat_handoff_event ev = { 0 };
        long long ts = 0;
        if (sscanf(line, "%15[^\t]\t%lld\t%47[^\t]\t%95[^\t]\t%d\t%95[^\t\r\n]\t%d",
                   ev.kind, &ts, ev.slot, ev.pack_a, &ev.dpct_a, ev.pack_b, &ev.dpct_b) != 7) continue;
        ev.ts = (int64_t)ts;
        if (ev.ts < since_ts) continue;
        if (count == max) { memmove(out, out + 1, (size_t)(max - 1) * sizeof out[0]); count = max - 1; }
        out[count++] = ev;
    }
    fclose(f);
    return count;
}

void bat_sample_from_device(const struct bat_device *b, int ac_online,
                            int64_t now_ts, struct bat_sample *out)
{
    static const struct { const char *name; char code; } states[] = {
        { "Charging", 'C' }, { "Discharging", 'D' }, { "Full", 'F' },
        { "Not charging", 'N' }, { "Idle", 'N' }, { "Removed", 'R' },
    };
    char code = 'U';
    for (size_t i = 0; b->status[0] && i < sizeof states / sizeof *states; i++)
        if (strcmp(b->status, states[i].name) == 0) { code = states[i].code; break; }
    *out = (struct bat_sample){
        .ts = now_ts,
        .decipct = b->capacity_decipct,
        .power_mw = bat_milli(b->power_w, 1, 0),
        .energy_mwh = bat_milli(b->energy_now_wh, 1, 0),
        .voltage_mv = bat_milli(b->voltage_v, 0, 0),
        .state = code,
        .ac = ac_online ? 1 : 0,
        .ac_verified = 0,
    };
}

/* Curves need chronological samples: skip rows backdated by a clock reversal. */
int bat_load_history(const char *pack_id, const char *slot_fallback,
                     int64_t since_ts, struct bat_sample *out, int max)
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
        long long ts = 0;
        int dp = 0, pmw = 0, emwh = 0, vmv = 0, ac = 0, off = 0;
        char st = 'U';
        if (sscanf(line, "%lld\t%d\t%d\t%d\t%d\t%c\t%d%n",
                   &ts, &dp, &pmw, &emwh, &vmv, &st, &ac, &off) != 7 ||
            ts < 946684800LL || dp < 0 || dp > 1000) continue;
        /* An eighth column is optional for old graph readers. Missing provenance
         * in pre-adaptive logs does not establish an observed interval. */
        struct bat_sample s = {
            .ts = (int64_t)ts, .decipct = dp,
            .power_mw = pmw < 0 ? 0 : pmw, .energy_mwh = emwh < 0 ? 0 : emwh,
            .voltage_mv = vmv < 0 ? 0 : vmv, .state = st, .ac = ac ? 1 : 0,
            .ac_verified = (ac == 0 || ac == 1) && line[off] == '\t' && line[off + 1] == '1' &&
                           (line[off + 2] == '\n' || line[off + 2] == '\r' || !line[off + 2]),
        };
        if (s.ts < since_ts) { prev = s; has_prev = 1; continue; }
        if (has_prev && count == 0 && (prev.state == 'R' || since_ts - prev.ts <= 600)) {
            out[count++] = prev;
            has_prev = 0;
        }
        if (count > 0 && s.ts < out[count - 1].ts) continue;
        if (count == max) { memmove(out, out + 1, (size_t)(max - 1) * sizeof out[0]); count = max - 1; }
        out[count++] = s;
    }
    if (count == 0 && has_prev && prev.state == 'R') out[count++] = prev;
    fclose(f);
    return count;
}
