/* Shared monitor settings and connected-topology profiles. */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "base.h"
#include "file-io.h"
#include "monitor-layout.h"
#include "monitor-profile.h"

int monitor_internal(const char *name)
{
    char named[32];
    if (rc_get("internal_screen", named, sizeof named) && named[0]) return !strcmp(name, named);
    return !strncmp(name, "eDP", 3) || !strncmp(name, "LVDS", 4) || !strncmp(name, "DSI", 3);
}

static int monitor_conf_parse(const char *value, struct monitor_conf *out)
{
    memset(out, 0, sizeof *out);
    snprintf(out->place, sizeof out->place, "right");
    out->transform = -1;
    char text[192], *save = NULL;
    snprintf(text, sizeof text, "%s", value);
    text[strcspn(text, "\r\n")] = '\0';
    char *place = strtok_r(text, ",", &save), *mode = strtok_r(NULL, ",", &save);
    char *scale = strtok_r(NULL, ",", &save), *x = NULL, *y = NULL;
    for (char *field; (field = strtok_r(NULL, ",", &save));) {
        if (!strncmp(field, "transform=", 10)) {
            int t = monitor_transform_from_name(field + 10);
            if (t >= 0) out->transform = t;
        } else if (!x) x = field;
        else if (!y) y = field;
    }
    if (!place) return 0;
    if (monitor_place_from_name(place) >= 0) snprintf(out->place, sizeof out->place, "%s", place);
    if (mode) {
        int end = 0;
        if (sscanf(mode, "%dx%d%n", &out->width, &out->height, &end) == 2 && out->width > 0 && out->height > 0) {
            if (mode[end] == '@') {
                char *last;
                long refresh = strtol(mode + end + 1, &last, 10);
                if (*last || refresh < 1 || refresh > 1000000) out->width = out->height = 0;
                else out->refresh_mhz = (int)refresh;
            } else if (mode[end]) out->width = out->height = 0;
        } else out->width = out->height = 0;
    }
    double s = scale ? strtod(scale, NULL) : 0;
    if (s >= .5 && s <= 4) out->scale = s;
    int px, py, ex = 0, ey = 0;
    if (x && y && sscanf(x, "%d%n", &px, &ex) == 1 && !x[ex] && sscanf(y, "%d%n", &py, &ey) == 1 && !y[ey] &&
        px >= -65536 && px <= 65536 && py >= -65536 && py <= 65536) {
        out->has_position = 1; out->x = px; out->y = py;
    }
    return 1;
}

static int monitor_conf_format(char *out, size_t size, const struct monitor_conf *c)
{
    char mode[64] = "preferred", position[48] = "";
    if (c->width > 0 && c->height > 0) {
        int m = snprintf(mode, sizeof mode, "%dx%d", c->width, c->height);
        if (c->refresh_mhz > 0 && m > 0 && (size_t)m < sizeof mode)
            snprintf(mode + m, sizeof mode - (size_t)m, "@%d", c->refresh_mhz);
    }
    if (c->has_position) snprintf(position, sizeof position, ",%d,%d", c->x, c->y);
    const char *tname = monitor_transform_name(c->transform);
    int n = snprintf(out, size, "%s,%s,%g%s%s%s", c->place, mode, c->scale > 0 ? c->scale : 1, position,
                     tname ? ",transform=" : "", tname ? tname : "");
    return n >= 0 && (size_t)n < size;
}

/* Two independently seeded 64-bit rolling hashes identify bytes, not an EDID
 * interpretation. This is matching metadata, not a security signature. */
static void hash_bytes(const unsigned char *data, size_t n, uint64_t *a, uint64_t *b)
{
    *a = base_fnv1a(*a, data, n);
    for (size_t i = 0; i < n; i++) *b = (*b ^ data[i]) * UINT64_C(14029467366897019727);
}

int drm_connected_each(const char *root, const char *card,
                       int (*visit)(const char *, const char *, void *), void *arg)
{
    DIR *d = opendir(root);
    if (!d) return -1;
    size_t len = card ? strlen(card) : 0;
    struct dirent *e;
    int count = 0;
    while ((e = readdir(d))) {
        const char *dash = strchr(e->d_name, '-');
        if (!dash || strncmp(e->d_name, "card", 4) ||
            (card && ((size_t)(dash - e->d_name) != len || strncmp(e->d_name, card, len)))) continue;
        char entry[PATH_MAX], status[32];
        int n = snprintf(entry, sizeof entry, "%s/%s", root, e->d_name);
        if (n < 0 || (size_t)n >= sizeof entry || base_read_attr(entry, NULL, "status", status, sizeof status) < 0 ||
            strcmp(status, "connected")) continue;
        count++;
        if (visit && visit(entry, dash + 1, arg)) break;
    }
    closedir(d);
    return count;
}

static int pick_internal(const char *entry, const char *name, void *arg)
{
    (void)entry;
    char *best = arg;
    if (monitor_internal(name) && (!best[0] || strcmp(name, best) < 0)) base_copy_z(best, NAME_MAX + 1, name);
    return 0;
}

int monitor_internal_connected(const char *sysfs, char *out, size_t size)
{
    if (!sysfs || !out || !size) return 0;
    char best[NAME_MAX + 1] = "";
    drm_connected_each(sysfs, NULL, pick_internal, best);
    if (!best[0] || strlen(best) >= size) { out[0] = '\0'; return 0; }
    base_copy_z(out, size, best);
    return 1;
}

static void monitor_identity_at(const char *entry, const char *connector, struct monitor_identity *out)
{
    memset(out, 0, sizeof *out);
    base_copy_z(out->connector, sizeof out->connector, connector);
    snprintf(out->fingerprint, sizeof out->fingerprint, "connector-%.54s", connector);
    if (!entry) return;
    char path[PATH_MAX];
    int len = snprintf(path, sizeof path, "%s/edid", entry);
    if (len < 0 || (size_t)len >= sizeof path) return;
    FILE *f = fopen(path, "rbe");
    uint64_t a = UINT64_C(14695981039346656037), b = UINT64_C(7809847782465536322);
    unsigned char data[512]; size_t n, total = 0;
    while (f && total < 32768 && (n = fread(data, 1, sizeof data, f)) > 0) { hash_bytes(data, n, &a, &b); total += n; }
    int good = f && !ferror(f) && total > 0 && total < 32768;
    if (f) fclose(f);
    if (good) snprintf(out->fingerprint, sizeof out->fingerprint, "edid-%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
}

#define DRM_SYSFS "/sys/class/drm"
void monitor_identity_sysfs(const char *connector, struct monitor_identity *out)
{
    DIR *d = opendir(DRM_SYSFS);
    struct dirent *e;
    char selected[sizeof DRM_SYSFS + 256] = "";
    int selected_connected = 0;
    while (d && (e = readdir(d))) {
        const char *dash = strchr(e->d_name, '-');
        if (strncmp(e->d_name, "card", 4) || !dash || strcmp(dash + 1, connector)) continue;
        char entry[sizeof selected], status[32];
        snprintf(entry, sizeof entry, DRM_SYSFS "/%s", e->d_name);
        int connected = base_read_attr(entry, NULL, "status", status, sizeof status) == 0 &&
                        !strcmp(status, "connected");
        if (connected > selected_connected || (connected == selected_connected &&
            (!selected[0] || strcmp(entry, selected) < 0))) {
            base_copy_z(selected, sizeof selected, entry);
            selected_connected = connected;
        }
    }
    if (d) closedir(d);
    monitor_identity_at(selected[0] ? selected : NULL, connector, out);
}

static struct monitor_identity active_ids[MONITOR_PROFILE_MAX];
static struct monitor_conf active_conf[MONITOR_PROFILE_MAX];
static int active_n, active_match;

static void identity_key(const struct monitor_identity *ids, int n, int i, char *out, size_t size)
{
    int duplicate = 0;
    for (int j = 0; j < n; j++) if (i != j && !strcmp(ids[i].fingerprint, ids[j].fingerprint)) duplicate = 1;
    snprintf(out, size, "%s%s%s", ids[i].fingerprint, duplicate ? "@" : "", duplicate ? ids[i].connector : "");
}

static int topology_key(const struct monitor_identity *ids, int n, char *out, size_t size)
{
    if (n < 1 || n > MONITOR_PROFILE_MAX) return 0;
    char keys[MONITOR_PROFILE_MAX][144], tmp[144];
    for (int i = 0; i < n; i++) identity_key(ids, n, i, keys[i], sizeof keys[i]);
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (strcmp(keys[i], keys[j]) > 0) {
        memcpy(tmp, keys[i], sizeof tmp); memcpy(keys[i], keys[j], sizeof tmp); memcpy(keys[j], tmp, sizeof tmp);
    }
    uint64_t a = UINT64_C(14695981039346656037), b = UINT64_C(7809847782465536322);
    for (int i = 0; i < n; i++) hash_bytes((unsigned char *)keys[i], strlen(keys[i]) + 1, &a, &b);
    snprintf(out, size, "%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
    return 1;
}

enum profile_line_kind { PROFILE_MEMBER, PROFILE_START, PROFILE_END };

static enum profile_line_kind profile_line(const char *line, size_t len)
{
    return len >= 8 && !memcmp(line, "profile=", 8) ? PROFILE_START :
           len == 3 && !memcmp(line, "end", 3) ? PROFILE_END : PROFILE_MEMBER;
}

int monitor_profiles_select(const struct monitor_identity *ids, int n)
{
    active_match = active_n = 0;
    char wanted[40];
    if (!topology_key(ids, n, wanted, sizeof wanted)) return 0;
    memcpy(active_ids, ids, (size_t)n * sizeof *ids); active_n = n;
    FILE *f = fopen(MONITOR_PROFILES_CONF, "r");
    char line[512]; int inside = 0, found[MONITOR_PROFILE_MAX] = {0};
    while (f && fgets(line, sizeof line, f)) {
        size_t len = strcspn(line, "\r\n");
        line[len] = '\0';
        enum profile_line_kind kind = profile_line(line, len);
        if (kind == PROFILE_START) { inside = !strcmp(line + 8, wanted); memset(found, 0, sizeof found); }
        else if (kind == PROFILE_END) {
            int count = 0; for (int i = 0; i < n; i++) count += found[i];
            if (inside && count == n) { active_match = 1; break; }
            inside = 0;
        } else if (inside) {
            char *fields[4];
            if (base_split_tsv(line, fields, 4) != 3) continue;
            for (int i = 0; i < n; i++) {
                char key[144]; identity_key(ids, n, i, key, sizeof key);
                if (!strcmp(key, fields[0]) && monitor_conf_parse(fields[2], &active_conf[i])) found[i] = 1;
            }
        }
    }
    if (f) fclose(f);
    return active_match;
}

struct connected_ids { struct monitor_identity *ids; int count, max; };

static int collect_connected(const char *entry, const char *name, void *arg)
{
    struct connected_ids *c = arg;
    monitor_identity_at(entry, name, &c->ids[c->count++]);
    return c->count >= c->max;
}

int monitor_profiles_connected(struct monitor_identity *ids, int max)
{
    struct connected_ids c = { .ids = ids, .max = max };
    if (max > 0) drm_connected_each(DRM_SYSFS, NULL, collect_connected, &c);
    return c.count;
}

int monitor_profiles_select_sysfs(void)
{
    struct monitor_identity ids[MONITOR_PROFILE_MAX];
    return monitor_profiles_select(ids, monitor_profiles_connected(ids, MONITOR_PROFILE_MAX));
}

int monitor_conf(const char *name, struct monitor_conf *out)
{
    if (active_match) for (int i = 0; i < active_n; i++) if (!strcmp(name, active_ids[i].connector)) { *out = active_conf[i]; return 1; }
    monitor_conf_parse("right,preferred,0", out);
    FILE *f = fopen(MONITORS_CONF, "r"); char line[256]; size_t len = strlen(name); int found = 0;
    while (f && !found && fgets(line, sizeof line, f)) if (len && !strncmp(line, name, len) && line[len] == '=') found = monitor_conf_parse(line + len + 1, out);
    if (f) fclose(f);
    return found;
}

int monitor_runtime_transform(const char *name)
{
    if (!name || !*name) return -1;
    FILE *f = fopen(MONITOR_RUNTIME_CONF, "re");
    if (!f) return -1;
    char line[256];
    size_t len = strlen(name);
    int result = -1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *s = line + strspn(line, " \t");
        if (!*s || *s == '#' || strncmp(s, name, len) != 0 || s[len] != '=') continue;
        char *value = s + len + 1, *end, *rest;
        if (*value == '"') {
            end = strchr(++value, '"');
            rest = end ? end + 1 : NULL;
        } else {
            end = rest = value + strcspn(value, " \t#");
        }
        if (rest) rest += strspn(rest, " \t");
        if (!rest || (*rest && *rest != '#')) continue;
        *end = '\0';
        int t = monitor_transform_from_name(value);
        if (t >= 0) result = t;
    }
    fclose(f);
    return result;
}

int monitor_transform(const char *name)
{
    struct monitor_conf c;
    if (monitor_conf(name, &c) && c.transform >= 0) return c.transform;
    int runtime = monitor_runtime_transform(name);
    if (runtime >= 0) return runtime;
    int panel = monitor_panel_transform(name);
    return panel > 0 ? panel : 0;
}

struct profile_save_arg {
    const struct monitor_profile_entry *entries;
    const struct monitor_identity *ids;
    int n;
    const char *key;
};

static int profile_save_transform(const char *original, size_t length, int exists,
                                  char **replacement, size_t *replacement_length, void *arg)
{
    const struct profile_save_arg *sa = arg;
    if (length > 256 * 1024) { errno = EFBIG; return -1; }
    size_t key_len = strlen(sa->key);
    struct conf_buf out = { 0 };
    int skip = 0;
    for (size_t at = 0; at < length;) {
        size_t end = at;
        while (end < length && original[end] != '\n') end++;
        size_t line_end = end < length ? end + 1 : end, trimmed = end;
        while (trimmed > at && (original[trimmed - 1] == '\r' || original[trimmed - 1] == '\n')) trimmed--;
        size_t tlen = trimmed - at;
        enum profile_line_kind kind = profile_line(original + at, tlen);
        if (kind == PROFILE_START) skip = tlen - 8 == key_len && !memcmp(original + at + 8, sa->key, key_len);
        if (!skip && conf_buf_add(&out, original + at, line_end - at) < 0) goto fail;
        if (kind == PROFILE_END) skip = 0;
        at = line_end;
    }
    if (out.len > 0 && out.data[out.len - 1] != '\n' && conf_buf_add(&out, "\n", 1) < 0) goto fail;
    char rec[512];
    int rlen = snprintf(rec, sizeof rec, "profile=%s\n", sa->key);
    if (rlen < 0 || (size_t)rlen >= sizeof rec || conf_buf_add(&out, rec, (size_t)rlen) < 0) {
        errno = EINVAL; goto fail;
    }
    for (int i = 0; i < sa->n; i++) {
        char id[144], value[192];
        identity_key(sa->ids, sa->n, i, id, sizeof id);
        if (!monitor_conf_format(value, sizeof value, &sa->entries[i].conf) ||
            (rlen = snprintf(rec, sizeof rec, "%s\t%s\t%s\n", id, sa->ids[i].connector, value)) < 0 ||
            (size_t)rlen >= sizeof rec || conf_buf_add(&out, rec, (size_t)rlen) < 0) {
            errno = EINVAL; goto fail;
        }
    }
    if (conf_buf_add(&out, "end\n", 4) < 0) goto fail;
    if (exists && out.len == length && (!length || !memcmp(out.data, original, length))) {
        free(out.data);
        return 1;
    }
    *replacement = out.data;
    *replacement_length = out.len;
    return 0;
fail:
    free(out.data);
    return -1;
}

int monitor_profiles_save(const struct monitor_profile_entry *entries, int n)
{
    struct monitor_identity ids[MONITOR_PROFILE_MAX];
    char key[40];
    if (n < 1 || n > MONITOR_PROFILE_MAX) { errno = EINVAL; return -1; }
    for (int i = 0; i < n; i++) ids[i] = entries[i].identity;
    if (!topology_key(ids, n, key, sizeof key)) { errno = EINVAL; return -1; }
    struct profile_save_arg arg = { entries, ids, n, key };
    if (conf_transaction(MONITOR_PROFILES_CONF, profile_save_transform, &arg) != 0) return -1;
    monitor_profiles_select(ids, n);
    return 0;
}

int monitor_profiles_set_transform(const char *connector, int transform)
{
    if (!connector || !connector[0] || transform < -1 || transform > 3) { errno = EINVAL; return -1; }
    struct monitor_identity ids[MONITOR_PROFILE_MAX];
    int n = monitor_profiles_connected(ids, MONITOR_PROFILE_MAX);
    if (n < 1) { errno = ENODEV; return -1; }
    monitor_profiles_select(ids, n);
    struct monitor_profile_entry entries[MONITOR_PROFILE_MAX];
    int matched = -1, any_configured = 0;
    for (int i = 0; i < n; i++) {
        entries[i].identity = ids[i];
        int found = monitor_conf(ids[i].connector, &entries[i].conf);
        any_configured |= found;
        if (!found) {
            snprintf(entries[i].conf.place, sizeof entries[i].conf.place, "right");
            entries[i].conf.scale = 1.0;
            entries[i].conf.transform = -1;
        }
        if (strcmp(ids[i].connector, connector) == 0) {
            entries[i].conf.transform = transform;
            matched = i;
        }
    }
    if (matched < 0) { errno = ENOENT; return -1; }
    if (!any_configured) snprintf(entries[matched].conf.place, sizeof entries[matched].conf.place, "origin");
    return monitor_profiles_save(entries, n);
}
