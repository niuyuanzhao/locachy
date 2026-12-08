/*
 * Loading kernel modules, for process 1: the drivers for the devices there
 * are, as udev and modprobe would. The kernel is a distribution's, with its
 * drivers as modules under ROOT/lib/modules/VERSION:
 *   modules.alias   "alias PATTERN NAME": a device whose modalias matches
 *                   PATTERN (shell wildcards) wants module NAME
 *   modules.dep     "PATH: DEP...": a module's file and every module it needs
 *   modules.softdep "softdep NAME pre: ... post: ...": optional pre/post deps
 * Configuration follows kmod and systemd-modules-load precedence (/etc over
 * /usr/local/lib over /usr/lib, basename shadowing, lexicographical order):
 *   modprobe.d (.conf)     options, blacklist, softdep
 *   /proc/cmdline          modprobe.blacklist=mod1,mod2 and mod.param[=val]
 *   modules-load.d (.conf) modules loaded explicitly before coldplug
 * At start, explicit modules are loaded, then every device under /sys/devices
 * with a modalias gets its modules (coldplug); after that, devices that appear
 * are announced on a netlink socket (uevents), and get theirs the same way. A
 * module is loaded with finit_module; the kernel decompresses .ko.zst itself.
 * Firmware is the kernel's own business (firmware_class.path on its command line).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "internal.h"
#include "file-io.h"

#define MODULE_INIT_COMPRESSED_FILE 4

#ifndef MODLOAD_FINIT_MODULE
#define MODLOAD_FINIT_MODULE(fd, opts, flags) syscall(SYS_finit_module, (fd), (opts), (flags))
#endif

struct alias {
    char *pattern, *name;
};

struct module {
    char *name;   /* with '-' turned into '_' */
    char *path;   /* relative to the module directory */
    char **deps;  /* names */
    int ndeps;
    int state;    /* 0 not tried, 1 loading, 2 loaded (or built in), 3 failed */
};

struct mod_option {
    char *name;   /* normalised ('-' -> '_') */
    char *params; /* space-separated options passed to finit_module */
};

struct softdep {
    char *name;   /* normalised ('-' -> '_') */
    char **pre;
    int npre, cappre;
    char **post;
    int npost, cappost;
};

struct alias_bucket {
    char prefix[32]; /* subsystem prefix before ':', or "" for wildcard/other */
    int *indices;
    int count, cap;
};

static char dir[512];
static char *dep_buf;
static char *alias_buf;
static struct alias *aliases;
static int naliases;
static int aliases_indexed;
static struct alias_bucket *buckets;
static int nbuckets, capbuckets;
static int *wild_aliases;
static int nwild_aliases, capwild_aliases;
static struct module *modules;
static int nmodules;
static int *mod_hash; /* open-addressing table: entry = module index + 1, 0 = empty */
static int mod_hash_size;
static struct mod_option *mod_options;
static int nmod_options, capmod_options;
static char **blacklist;
static int nblacklist, capblacklist;
static struct softdep *softdeps;
static int nsoftdeps, capsoftdeps;
static const char *modload_cmdline_path = "/proc/cmdline";
static const char *modload_sysfs_devices = "/sys/devices";
static int modload_quiet_ms = 500;
static int uevents = -1;
static int input_changed;
static int loaded, unused, failed;

static int load(struct module *m);
static int load_for(const char *modalias);
static int load_named(const char *raw, int respect_blacklist);

enum mod_read_policy { MOD_INDEX, MOD_CONF, MOD_PROC };

/* Grow a heap array by doubling when *n == *cap; returns 0 or -1 on OOM. */
static int grow_array(void **arr, int n, int *cap, size_t elem, int init_cap)
{
    if (n < *cap) return 0;
    int next = *cap ? *cap * 2 : init_cap;
    void *p = realloc(*arr, elem * (size_t)next);
    if (!p) return -1;
    *arr = p;
    *cap = next;
    return 0;
}

/* Sized indexes, bounded regular .conf files, or a bounded procfs read
 * independent of st_size. Non-regular .conf overrides (e.g. /dev/null)
 * are intentionally quiet. */
static char *mod_read_text(const char *path, enum mod_read_policy policy)
{
    int flags = O_RDONLY | O_CLOEXEC | (policy != MOD_INDEX ? (O_NONBLOCK | O_NOCTTY) : 0);
    int fd = open(path, flags);
    const char *action = "open";
    char *buf = NULL;
    if (fd < 0) {
        if (policy == MOD_PROC && errno == ENOENT) return NULL;
        goto failed;
    }
    size_t want = 64 * 1024;
    if (policy != MOD_PROC) {
        struct stat st;
        action = "stat";
        if (fstat(fd, &st) < 0) goto failed;
        if (policy == MOD_CONF && !S_ISREG(st.st_mode)) { close(fd); return NULL; }
        if (st.st_size < 0 || (uintmax_t)st.st_size > SSIZE_MAX) { errno = EFBIG; goto failed; }
        want = (size_t)st.st_size;
        if (policy == MOD_CONF && want > 1024 * 1024) want = 1024 * 1024;
    }
    action = "allocate buffer for";
    if (!(buf = malloc(want + 1))) goto failed;
    action = "read";
    ssize_t n = base_read_bytes_fd(fd, buf, want);
    if (n < 0) goto failed;
    close(fd);
    buf[n] = '\0';
    return buf;
failed:
    if (policy != MOD_INDEX) say("modules: cannot %s %s: %s", action, path, strerror(errno));
    if (fd >= 0) close(fd);
    free(buf);
    return NULL;
}

static void normalise(char *s)
{
    for (; *s; s++)
        if (*s == '-') *s = '_';
}

/* The module's name from its path: "kernel/a/b/foo-bar.ko.zst" -> "foo_bar". */
static char *name_of(const char *path)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char *name = strndup(base, strcspn(base, "."));
    if (name) normalise(name);
    return name;
}

static unsigned int hash_str(const char *s)
{
    unsigned int h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

static struct module *find(const char *name)
{
    if (mod_hash && mod_hash_size > 0) {
        unsigned int mask = (unsigned int)(mod_hash_size - 1), slot = hash_str(name) & mask;
        for (int probes = 0; probes < mod_hash_size; probes++, slot = (slot + 1) & mask) {
            int entry = mod_hash[slot];
            if (entry == 0) return NULL;
            if (strcmp(modules[entry - 1].name, name) == 0) return &modules[entry - 1];
        }
        return NULL;
    }
    for (int i = 0; i < nmodules; i++)
        if (strcmp(modules[i].name, name) == 0) return &modules[i];
    return NULL;
}

static int is_wild(const char *s, size_t len)
{
    for (size_t i = 0; i < len && s[i]; i++)
        if (s[i] == '*' || s[i] == '?' || s[i] == '[') return 1;
    return 0;
}

static struct alias_bucket *find_bucket(const char *prefix, size_t len)
{
    for (int i = 0; i < nbuckets; i++)
        if (strlen(buckets[i].prefix) == len && memcmp(buckets[i].prefix, prefix, len) == 0)
            return &buckets[i];
    return NULL;
}

static const char *options_for(const char *name)
{
    for (int i = 0; i < nmod_options; i++)
        if (strcmp(mod_options[i].name, name) == 0) return mod_options[i].params;
    return "";
}

static void add_module_options(const char *raw_name, const char *params)
{
    while (*params == ' ' || *params == '\t') params++;
    size_t plen = strlen(params);
    while (plen > 0 && (params[plen - 1] == ' ' || params[plen - 1] == '\t' || params[plen - 1] == '\r'))
        plen--;
    if (!raw_name[0] || !plen) return;
    char *name = strdup(raw_name);
    if (!name) return;
    normalise(name);
    for (int i = 0; i < nmod_options; i++) {
        if (strcmp(mod_options[i].name, name) == 0) {
            size_t old_len = strlen(mod_options[i].params);
            char *joined = realloc(mod_options[i].params, old_len + 1 + plen + 1);
            if (joined) {
                joined[old_len] = ' ';
                memcpy(joined + old_len + 1, params, plen);
                joined[old_len + 1 + plen] = '\0';
                mod_options[i].params = joined;
            }
            free(name);
            return;
        }
    }
    char *copy = NULL;
    if (grow_array((void **)&mod_options, nmod_options, &capmod_options, sizeof *mod_options, 16) < 0 ||
        !(copy = strndup(params, plen))) {
        free(name);
        return;
    }
    mod_options[nmod_options++] = (struct mod_option){ .name = name, .params = copy };
}

static int is_blacklisted(const char *name)
{
    for (int i = 0; i < nblacklist; i++)
        if (strcmp(blacklist[i], name) == 0) return 1;
    return 0;
}

static void add_blacklist(const char *raw_name)
{
    if (!raw_name[0]) return;
    char *name = strdup(raw_name);
    if (!name) return;
    normalise(name);
    if (is_blacklisted(name) ||
        grow_array((void **)&blacklist, nblacklist, &capblacklist, sizeof *blacklist, 16) < 0) {
        free(name);
        return;
    }
    blacklist[nblacklist++] = name;
}

static struct softdep *find_softdep(const char *name)
{
    for (int i = 0; i < nsoftdeps; i++)
        if (strcmp(softdeps[i].name, name) == 0) return &softdeps[i];
    return NULL;
}

static void add_softdep_target(char ***list, int *n, int *cap, const char *raw_target)
{
    if (!raw_target[0]) return;
    for (int i = 0; i < *n; i++) {
        const char *a = (*list)[i], *b = raw_target;
        if (strcmp(a, b) == 0) return;
        if (!strchr(a, ':') && !strchr(b, ':')) {
            while (*a && *b && (*a == '-' ? '_' : *a) == (*b == '-' ? '_' : *b)) { a++; b++; }
            if (!*a && !*b) return;
        }
    }
    char *copy = NULL;
    if (grow_array((void **)list, *n, cap, sizeof **list, 4) < 0 || !(copy = strdup(raw_target))) return;
    (*list)[(*n)++] = copy;
}

struct conf_entry {
    char *base;
    char *path;
};

static int cmp_conf_entry(const void *a, const void *b)
{
    return strcmp(((const struct conf_entry *)a)->base, ((const struct conf_entry *)b)->base);
}

/* Split line parser for modprobe.d-style text (changed in place): blank and
 * # comment lines are skipped, a # comment is cut off. softdep_only: the
 * softdep keyword alone, as modules.softdep has it; else options and blacklist
 * too, as a modprobe.d file has them. */
static void parse_modprobe_text(char *text, int softdep_only)
{
    for (char *line = text; *line;) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *s = line + strspn(line, " \t\r");
        if (*s && *s != '#') {
            char *hash = strchr(s, '#');
            if (hash) *hash = '\0';
            if (!softdep_only && strncmp(s, "options", 7) == 0 && (s[7] == ' ' || s[7] == '\t')) {
                char *m = s + 7 + strspn(s + 7, " \t");
                size_t mlen = strcspn(m, " \t\r");
                if (mlen > 0 && m[mlen]) { m[mlen] = '\0'; add_module_options(m, m + mlen + 1); }
            } else if (!softdep_only && strncmp(s, "blacklist", 9) == 0 && (s[9] == ' ' || s[9] == '\t')) {
                char *m = s + 9 + strspn(s + 9, " \t");
                size_t mlen = strcspn(m, " \t\r");
                if (mlen > 0) { m[mlen] = '\0'; add_blacklist(m); }
            } else if (strncmp(s, "softdep", 7) == 0 && (s[7] == ' ' || s[7] == '\t')) {
                /* "<modulename> pre: ... post: ..." */
                char *m = s + 7 + strspn(s + 7, " \t");
                size_t mlen = strcspn(m, " \t\r");
                if (mlen > 0 && m[mlen]) {
                    m[mlen] = '\0';
                    struct softdep *sd = NULL;
                    int mode = 0; /* 1 = pre, 2 = post */
                    for (char *p = m + mlen + 1; *(p += strspn(p, " \t\r"));) {
                        size_t len = strcspn(p, " \t\r");
                        char saved = p[len];
                        p[len] = '\0';
                        if (strcmp(p, "pre:") == 0) mode = 1;
                        else if (strcmp(p, "post:") == 0) mode = 2;
                        else if (mode != 0) {
                            if (!sd) {
                                char *norm = strdup(m);
                                if (!norm) break;
                                normalise(norm);
                                sd = find_softdep(norm);
                                if (sd) free(norm);
                                else if (grow_array((void **)&softdeps, nsoftdeps, &capsoftdeps, sizeof *softdeps, 16) < 0) {
                                    free(norm);
                                    break;
                                } else {
                                    sd = &softdeps[nsoftdeps++];
                                    *sd = (struct softdep){ .name = norm };
                                }
                            }
                            if (mode == 1) add_softdep_target(&sd->pre, &sd->npre, &sd->cappre, p);
                            else add_softdep_target(&sd->post, &sd->npost, &sd->cappost, p);
                        }
                        if (!saved) break;
                        p += len + 1;
                    }
                }
            }
        }
        if (!nl) break;
        line = nl + 1;
    }
}

/* Collect .conf entries in priority order (empty files and /dev/null links also
 * mask, matching kmod/modprobe.d and modules-load.d override precedence), then
 * parse in lexicographical basename order. */
static void load_conf_dir_set(const char *root, const char *subdir, int modules_load)
{
    static const char *const dirs[] = { "etc", "usr/local/lib", "usr/lib" };
    struct conf_entry *entries = NULL;
    int n = 0, cap = 0;
    char dirpath[1024];

    for (size_t di = 0; di < sizeof dirs / sizeof dirs[0]; di++) {
        snprintf(dirpath, sizeof dirpath, "%s/%s/%s", root, dirs[di], subdir);
        DIR *d = opendir(dirpath);
        if (!d) continue;
        for (struct dirent *e; (e = readdir(d)) != NULL;) {
            size_t len = strlen(e->d_name);
            if (e->d_name[0] == '.' || len <= 5 || strcmp(e->d_name + len - 5, ".conf") != 0) continue;
            int shadowed = 0;
            for (int i = 0; i < n && !shadowed; i++)
                shadowed = strcmp(entries[i].base, e->d_name) == 0;
            if (shadowed) continue;
            if (grow_array((void **)&entries, n, &cap, sizeof *entries, 16) < 0) break;
            char full[1024];
            if (snprintf(full, sizeof full, "%s/%s", dirpath, e->d_name) >= (int)sizeof full) continue;
            char *base = strdup(e->d_name), *path = strdup(full);
            if (!base || !path) { free(base); free(path); continue; }
            entries[n++] = (struct conf_entry){ .base = base, .path = path };
        }
        closedir(d);
    }
    if (n > 1) qsort(entries, (size_t)n, sizeof *entries, cmp_conf_entry);
    for (int i = 0; i < n; i++) {
        char *text = mod_read_text(entries[i].path, MOD_CONF);
        if (text && !modules_load) {
            parse_modprobe_text(text, 0);
        } else if (text) {
            for (char *line = text; *line;) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = '\0';
                char *s = line + strspn(line, " \t\r");
                if (*s && *s != '#' && *s != ';') {
                    s[strcspn(s, "#;")] = '\0';
                    size_t len = strlen(s);
                    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r'))
                        s[--len] = '\0';
                    if (len > 0) (void)load_named(s, 1);
                }
                if (!nl) break;
                line = nl + 1;
            }
        }
        free(text);
        free(entries[i].base);
        free(entries[i].path);
    }
    free(entries);
}

/* Load modprobe.d configuration and /proc/cmdline (modprobe.blacklist= and
 * <mod>.<param>[=<val>], matching libkmod's kcmdline handling; runs after
 * modprobe.d so kernel command-line parameters take precedence). */
static void load_modprobe_config(const char *root)
{
    load_conf_dir_set(root, "modprobe.d", 0);
    char *buf = mod_read_text(modload_cmdline_path, MOD_PROC);
    if (!buf) return;
    for (char *p = buf; *p;) {
        p += strspn(p, " \t\n\r");
        if (!*p) break;
        char *tok = p, *dst = p;
        int in_quote = 0;
        while (*p) {
            if (*p == '"') { in_quote = !in_quote; p++; continue; }
            if (!in_quote && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) { p++; break; }
            *dst++ = *p++;
        }
        *dst = '\0';
        if (strncmp(tok, "modprobe.blacklist=", 19) == 0) {
            for (char *q = tok + 19; *q;) {
                char *comma = strchr(q, ',');
                if (comma) *comma = '\0';
                add_blacklist(q);
                if (!comma) break;
                q = comma + 1;
            }
            continue;
        }
        char *eq = strchr(tok, '='), *dot = strchr(tok, '.');
        if (!dot || (eq && dot > eq)) continue;
        size_t mlen = (size_t)(dot - tok);
        const char *param = dot + 1;
        size_t plen = eq ? (size_t)(eq - param) : strlen(param);
        int ok = mlen > 0 && plen > 0;
        const char *parts[2] = { tok, param };
        size_t lens[2] = { mlen, plen };
        for (int k = 0; k < 2 && ok; k++)
            for (size_t i = 0; i < lens[k]; i++) {
                unsigned char c = (unsigned char)parts[k][i];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-')) { ok = 0; break; }
            }
        if (!ok || (mlen == 8 && memcmp(tok, "modprobe", 8) == 0)) continue;
        *dot = '\0';
        if (eq && strpbrk(eq + 1, " \t")) {
            /* Re-quote values containing whitespace so finit_module's parse_args keeps them intact. */
            size_t need = strlen(param) + 3;
            char *quoted = malloc(need);
            if (quoted) {
                snprintf(quoted, need, "%.*s=\"%s\"", (int)plen, param, eq + 1);
                add_module_options(tok, quoted);
                free(quoted);
            }
        } else {
            add_module_options(tok, param);
        }
    }
    free(buf);
}

static int load_tables(void)
{
    char path[600];
    int cap_modules = 0, cap_aliases = 0;

    snprintf(path, sizeof path, "%s/modules.dep", dir);
    char *dep = mod_read_text(path, MOD_INDEX);
    snprintf(path, sizeof path, "%s/modules.alias", dir);
    char *alias = mod_read_text(path, MOD_INDEX);
    if (!dep || !alias) {
        free(dep);
        free(alias);
        say("modules: cannot read %s/modules.dep or modules.alias", dir);
        return -1;
    }
    dep_buf = dep;
    alias_buf = alias;
    for (char *line = strtok(dep, "\n"); line; line = strtok(NULL, "\n")) {
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        if (grow_array((void **)&modules, nmodules, &cap_modules, sizeof *modules, 1024) < 0) {
            say("modules: out of memory reading modules.dep");
            return -1;
        }
        struct module *m = &modules[nmodules++];
        *m = (struct module){ .path = line, .name = name_of(line) };
        if (!m->name) { nmodules--; continue; }
        int cap_deps = 0;
        for (char *d = colon + 1; *(d += strspn(d, " "));) {
            size_t len = strcspn(d, " ");
            char *one = strndup(d, len);
            if (!one) break;
            if (grow_array((void **)&m->deps, m->ndeps, &cap_deps, sizeof *m->deps, 4) < 0) {
                free(one);
                break;
            }
            char *dname = name_of(one);
            free(one);
            if (!dname) break;
            m->deps[m->ndeps++] = dname;
            d += len;
        }
    }
    for (char *line = strtok(alias, "\n"); line; line = strtok(NULL, "\n")) {
        char *pattern = NULL, *name = NULL;
        if (strncmp(line, "alias ", 6) != 0 || !(pattern = strtok_r(line + 6, " ", &name)) || !name || !*name)
            continue;
        normalise(name);
        if (grow_array((void **)&aliases, naliases, &cap_aliases, sizeof *aliases, 4096) < 0) {
            say("modules: out of memory reading modules.alias");
            return -1;
        }
        aliases[naliases++] = (struct alias){ pattern, name };
    }
    /* Build open-addressing module index (falls back to linear scan on OOM). */
    int hsize = 64;
    while (hsize < nmodules * 2) hsize *= 2;
    int *table = calloc((size_t)hsize, sizeof *table);
    if (table) {
        unsigned int mask = (unsigned int)(hsize - 1);
        for (int i = 0; i < nmodules; i++) {
            unsigned int slot = hash_str(modules[i].name) & mask;
            while (table[slot] != 0 && strcmp(modules[table[slot] - 1].name, modules[i].name) != 0)
                slot = (slot + 1) & mask;
            if (table[slot] == 0) table[slot] = i + 1;
        }
        free(mod_hash);
        mod_hash = table;
        mod_hash_size = hsize;
    }
    /* Bucket aliases by subsystem prefix before ':'. */
    aliases_indexed = 1;
    for (int i = 0; i < naliases; i++) {
        const char *pat = aliases[i].pattern, *colon = strchr(pat, ':');
        size_t plen = colon ? (size_t)(colon - pat) : 0;
        if (!colon || !plen || plen >= sizeof buckets[0].prefix || is_wild(pat, plen)) {
            if (grow_array((void **)&wild_aliases, nwild_aliases, &capwild_aliases, sizeof *wild_aliases, 32) < 0) {
                aliases_indexed = 0;
                break;
            }
            wild_aliases[nwild_aliases++] = i;
            continue;
        }
        struct alias_bucket *b = find_bucket(pat, plen);
        if (!b) {
            if (grow_array((void **)&buckets, nbuckets, &capbuckets, sizeof *buckets, 32) < 0) {
                aliases_indexed = 0;
                break;
            }
            b = &buckets[nbuckets++];
            memset(b, 0, sizeof *b);
            memcpy(b->prefix, pat, plen);
            b->prefix[plen] = '\0';
        }
        if (grow_array((void **)&b->indices, b->count, &b->cap, sizeof *b->indices, 32) < 0) {
            aliases_indexed = 0;
            break;
        }
        b->indices[b->count++] = i;
    }
    snprintf(path, sizeof path, "%s/modules.softdep", dir);
    char *softdep = mod_read_text(path, MOD_INDEX);
    if (softdep) {
        parse_modprobe_text(softdep, 1);
        free(softdep);
    }
    return 0;
}

/* Load a module by name or alias, respecting blacklist when requested. */
static int load_named(const char *raw, int respect_blacklist)
{
    if (!raw[0]) return -1;
    char *norm = strdup(raw);
    if (!norm) return -1;
    normalise(norm);
    if (respect_blacklist && is_blacklisted(norm)) { free(norm); return 0; }
    struct module *m = find(norm);
    if (m) { free(norm); return load(m); }
    int matched = load_for(raw);
    if (matched == 0 && !strchr(raw, ':') && strcmp(norm, raw) != 0) matched = load_for(norm);
    free(norm);
    return matched > 0 ? 0 : -1;
}

/* Load a module, its pre: softdeps, its hard dependencies, and its post: softdeps. */
static int load(struct module *m)
{
    if (m->state == 2 || m->state == 1) return 0;
    if (m->state == 3) return -1;
    m->state = 1;
    struct softdep *sd = find_softdep(m->name);
    if (sd)
        for (int i = 0; i < sd->npre; i++) (void)load_named(sd->pre[i], 1);
    for (int i = m->ndeps - 1; i >= 0; i--) {
        struct module *d = find(m->deps[i]);
        if (d && load(d) < 0) { m->state = 3; return -1; }
    }
    char path[1024];
    double t0 = uptime();
    int plen = snprintf(path, sizeof path, "%s/%s", dir, m->path);
    int fd = (plen < 0 || plen >= (int)sizeof path) ? -1 : open(path, O_RDONLY | O_CLOEXEC);
    if (plen < 0 || plen >= (int)sizeof path) errno = ENAMETOOLONG;
    int flags = strstr(m->path, ".ko.") ? MODULE_INIT_COMPRESSED_FILE : 0;
    const char *opts = options_for(m->name);
    int rc = fd < 0 ? -1 : (int)MODLOAD_FINIT_MODULE(fd, opts, flags);
    int err = errno;
    if (fd >= 0 && rc < 0 && err != EEXIST && opts[0]) {
        say("modules: %s with options \"%s\" failed (%s); retrying without options",
            m->name, opts, strerror(err));
        if (lseek(fd, 0, SEEK_SET) == 0) {
            rc = (int)MODLOAD_FINIT_MODULE(fd, "", flags);
            err = errno;
        }
    }
    if (fd < 0 || (rc < 0 && err != EEXIST)) {
        if (fd >= 0) close(fd);
        m->state = 3;
        if (err == ENODEV) unused++; /* matched, but the hardware it wants is not here */
        else { say("modules: %s: %s", m->name, strerror(err)); failed++; }
        return -1;
    }
    close(fd);
    m->state = 2;
    loaded++;
    double ms = (uptime() - t0) * 1000;
    if (ms >= 20) say("modules: %s took %.0f ms", m->name, ms); /* to see where boot time goes */
    if (sd)
        for (int i = 0; i < sd->npost; i++) (void)load_named(sd->post[i], 1);
    return 0;
}

static int match_alias(int idx, const char *modalias, size_t prefix)
{
    const char *p = aliases[idx].pattern;
    if ((modalias[prefix] == ':' && !is_wild(p, prefix) && strncmp(p, modalias, prefix) != 0) ||
        fnmatch(p, modalias, 0) != 0) return 0;
    if (!is_blacklisted(aliases[idx].name)) {
        struct module *m = find(aliases[idx].name);
        if (m) load(m);
    }
    return 1;
}

/* Load every module whose alias matches this modalias. */
static int load_for(const char *modalias)
{
    size_t prefix = strcspn(modalias, ":");
    int matched = 0;

    if (!aliases_indexed) {
        for (int i = 0; i < naliases; i++) matched += match_alias(i, modalias, prefix);
        return matched;
    }
    if (modalias[prefix] == ':' && prefix > 0 && prefix < sizeof buckets[0].prefix) {
        struct alias_bucket *b = find_bucket(modalias, prefix);
        if (b)
            for (int i = 0; i < b->count; i++) matched += match_alias(b->indices[i], modalias, prefix);
    } else {
        for (int bi = 0; bi < nbuckets; bi++) {
            struct alias_bucket *b = &buckets[bi];
            if (strncmp(b->prefix, modalias, prefix) != 0) continue;
            for (int i = 0; i < b->count; i++) matched += match_alias(b->indices[i], modalias, prefix);
        }
    }
    for (int i = 0; i < nwild_aliases; i++) matched += match_alias(wild_aliases[i], modalias, prefix);
    return matched;
}

/* Every modalias file under path. */
static void coldplug(const char *path, int depth)
{
    DIR *d = opendir(path);
    char sub[1024];

    if (!d || depth > 24) {
        if (d) closedir(d);
        return;
    }
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.' || snprintf(sub, sizeof sub, "%s/%s", path, e->d_name) >= (int)sizeof sub) continue;
        unsigned char dt = e->d_type;
        if (dt == DT_UNKNOWN) {
            struct stat st;
            if (lstat(sub, &st) == 0)
                dt = S_ISDIR(st.st_mode) ? DT_DIR : S_ISREG(st.st_mode) ? DT_REG : DT_UNKNOWN;
        }
        if (dt == DT_DIR) {
            coldplug(sub, depth + 1);
        } else if (dt == DT_REG && strcmp(e->d_name, "modalias") == 0) {
            char *alias = mod_read_text(sub, MOD_INDEX);
            if (alias) {
                alias[strcspn(alias, "\n")] = '\0';
                if (alias[0]) load_for(alias);
                free(alias);
            }
        }
    }
    closedir(d);
}

enum mod_event_field {
    EVT_DRM = 1, EVT_POWER = 2, EVT_ACTION = 4, EVT_HOTPLUG = 8, EVT_LEASE = 16, EVT_SYNTHETIC = 32
};

struct mod_event { int fields, changed; };

static void mod_event_field(const char *header, int udev, const char *field, void *arg)
{
    struct mod_event *event = arg;
    if (!field) {
        if (!udev && header) {
            int f = event->fields;
            /* Leases and replays are not DRM topology changes. Replayed
             * battery events do count and replayed adds still load modules. */
            if ((f & EVT_DRM) && (f & (EVT_ACTION | EVT_HOTPLUG)) && !(f & (EVT_LEASE | EVT_SYNTHETIC)))
                event->changed |= MODULES_DISPLAY;
            if ((f & EVT_POWER) && (f & EVT_ACTION)) event->changed |= MODULES_POWER;
        }
        event->fields = 0;
        return;
    }
    /* Processed udev events only wake input after rules have tagged it. */
    if (!strcmp(field, "SUBSYSTEM=input") && (udev || header)) input_changed = 1;
    if (udev || !header) return;
    static const struct { const char *name; int flag; } fields[] = {
        { "SUBSYSTEM=drm", EVT_DRM }, { "SUBSYSTEM=power_supply", EVT_POWER },
        { "ACTION=add", EVT_ACTION }, { "ACTION=change", EVT_ACTION }, { "ACTION=remove", EVT_ACTION },
        { "HOTPLUG=1", EVT_HOTPLUG }, { "LEASE=1", EVT_LEASE },
    };
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++)
        if (!strcmp(field, fields[i].name)) { event->fields |= fields[i].flag; return; }
    if (!strncmp(field, "SYNTH_UUID=", 11)) event->fields |= EVT_SYNTHETIC;
    if (!strncmp(header, "add@", 4) && !strncmp(field, "MODALIAS=", 9)) load_for(field + 9);
}

int modules_event(void)
{
    struct mod_event event = { 0 };
    int overflow;
    input_changed = 0;
    if (base_uevent_drain(uevents, mod_event_field, &event, &overflow) < 0 && errno != EBADF && errno != EPROTO)
        say("modules: cannot drain uevents: %s", strerror(errno));
    if (overflow) {
        say("modules: lost or truncated uevents; refreshing input, displays and power");
        input_changed = 1;
        event.changed |= MODULES_DISPLAY | MODULES_POWER;
    }
    return event.changed;
}

int modules_input_changed(void) { return input_changed; }
int modules_fd(void) { return uevents; }

static void __attribute__((unused)) modload_reset_for_test(void)
{
    if (uevents >= 0) { close(uevents); uevents = -1; }
    for (int i = 0; i < nmodules; i++) {
        free(modules[i].name);
        for (int j = 0; j < modules[i].ndeps; j++) free(modules[i].deps[j]);
        free(modules[i].deps);
    }
    free(modules); modules = NULL; nmodules = 0;
    free(mod_hash); mod_hash = NULL; mod_hash_size = 0;
    free(aliases); aliases = NULL; naliases = 0; aliases_indexed = 0;
    for (int i = 0; i < nbuckets; i++) free(buckets[i].indices);
    free(buckets); buckets = NULL; nbuckets = capbuckets = 0;
    free(wild_aliases); wild_aliases = NULL; nwild_aliases = capwild_aliases = 0;
    for (int i = 0; i < nmod_options; i++) { free(mod_options[i].name); free(mod_options[i].params); }
    free(mod_options); mod_options = NULL; nmod_options = capmod_options = 0;
    for (int i = 0; i < nblacklist; i++) free(blacklist[i]);
    free(blacklist); blacklist = NULL; nblacklist = capblacklist = 0;
    for (int i = 0; i < nsoftdeps; i++) {
        free(softdeps[i].name);
        for (int j = 0; j < softdeps[i].npre; j++) free(softdeps[i].pre[j]);
        free(softdeps[i].pre);
        for (int j = 0; j < softdeps[i].npost; j++) free(softdeps[i].post[j]);
        free(softdeps[i].post);
    }
    free(softdeps); softdeps = NULL; nsoftdeps = capsoftdeps = 0;
    free(dep_buf); dep_buf = NULL;
    free(alias_buf); alias_buf = NULL;
    dir[0] = '\0';
    input_changed = 0;
    loaded = unused = failed = 0;
    modload_cmdline_path = "/proc/cmdline";
    modload_sysfs_devices = "/sys/devices";
    modload_quiet_ms = 500;
}

int modules_start(const char *root)
{
    struct utsname u;

    uname(&u);
    snprintf(dir, sizeof dir, "%s/lib/modules/%s", root, u.release);
    load_modprobe_config(root);
    if (load_tables() < 0) return -1;
    /* Listen first, so that nothing that appears while we walk is missed:
     * kernel events load drivers (group 1); udev's processed events (group 2)
     * make newly tagged devices available to libinput in an already-running
     * framebuffer front (base/uevent.c's socket). */
    uevents = open_uevent_socket_groups(1u | 2u);
    if (uevents < 0)
        say("modules: no uevent socket (%s): devices that appear later get no driver", strerror(errno));
    load_conf_dir_set(root, "modules-load.d", 1);
    double t0 = uptime();
    coldplug(modload_sysfs_devices, 0);
    double t1 = uptime();
    /* Devices the new drivers made (USB devices, sound codecs, ...): until
     * nothing new has come for half a second. Late lid and power devices are
     * not rescanned here: process 1 rescans its system inputs only once one is
     * lost, as it always has. */
    struct pollfd p = { .fd = uevents, .events = POLLIN };
    while (uevents >= 0 && modload_quiet_ms > 0 && poll(&p, 1, modload_quiet_ms) > 0)
        modules_event();
    say("modules: coldplug %.0f ms, then new devices until quiet %.0f ms (the last %d ms of it waiting)",
        (t1 - t0) * 1000, (uptime() - t1) * 1000, modload_quiet_ms);
    say("modules: %s: %d modules, %d aliases; loaded %d, %d failed (%d found no device)", u.release,
        nmodules, naliases, loaded, failed, unused);
    return 0;
}
