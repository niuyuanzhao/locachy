/* Compute environment activity and idle detection (compute-activity.h).
 * Inspects cgroup v2 hierarchy, /proc, standard Linux DRM/accelerator and CDI
 * GPU device nodes, and guest systemd-inhibit locks — no guest agent or vendor
 * names in code. Linked by static musl process 1 and glibc locachy-config. */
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
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "compute-activity.h"
#include "daemon-helpers.h"
#include "file-io.h"
#include "internal.h"

#define GPU_MAX_DEVS 64
#define GPU_MAX_PATH 96
#define CDI_MAX_BYTES (1024 * 1024)
#define GPU_SCAN_MAX_PIDS 1024

struct gpu_devs {
    dev_t devs[GPU_MAX_DEVS];
    char paths[GPU_MAX_DEVS][GPU_MAX_PATH];
    int ndevs, npaths;
};

static struct compute_probe_paths resolve_paths(const struct compute_probe_paths *in)
{
    return (struct compute_probe_paths){
        .cgroup_root = (in && in->cgroup_root) ? in->cgroup_root : COMPUTE_CGROUP_DEFAULT,
        .proc_root = (in && in->proc_root) ? in->proc_root : "/proc",
        .dev_root = (in && in->dev_root) ? in->dev_root : "/dev",
        .cdi_dirs = {
            (in && in->cdi_dirs[0]) ? in->cdi_dirs[0] : "/etc/cdi",
            (in && in->cdi_dirs[1]) ? in->cdi_dirs[1] : "/var/run/cdi",
        },
    };
}

int compute_env_entry(const char *name)
{
    if (!name || !name[0] || strchr(name, '/')) return 0;
    return (!strncmp(name, "env-", 4) && name[4]) || (!strncmp(name, "vm-", 3) && name[3]);
}

static int dir_state(const char *dir, int check_populated)
{
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    if (!check_populated) return 1;
    char events[PATH_MAX];
    int n = snprintf(events, sizeof events, "%s/cgroup.events", dir);
    return n > 0 && (size_t)n < sizeof events && cgroup_populated(events);
}

static int ends_with(const char *s, const char *suf)
{
    size_t sl = strlen(s), fl = strlen(suf);
    return sl >= fl && !strcmp(s + sl - fl, suf);
}

static void trim_scalar(char *s)
{
    while (*s && isspace((unsigned char)*s)) memmove(s, s + 1, strlen(s));
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        memmove(s, s + 1, len - 2);
        s[len - 2] = '\0';
        return;
    }
    char *hash = strchr(s, '#');
    if (hash) *hash = '\0';
    len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
}

/* ---- GPU / Compute Accelerator discovery (DRM render, accel, CDI /gpu) ---- */

static void gpu_add_path(struct gpu_devs *g, const struct compute_probe_paths *p, const char *dev_path)
{
    if (!dev_path || strncmp(dev_path, "/dev/", 5) != 0 || strlen(dev_path) >= GPU_MAX_PATH) return;
    int seen = 0;
    for (int i = 0; i < g->npaths; i++)
        if (!strcmp(g->paths[i], dev_path)) { seen = 1; break; }
    if (!seen && g->npaths < GPU_MAX_DEVS)
        base_copy_z(g->paths[g->npaths++], GPU_MAX_PATH, dev_path);
    char host[PATH_MAX];
    int n = !strcmp(p->dev_root, "/dev")
        ? snprintf(host, sizeof host, "%s", dev_path)
        : snprintf(host, sizeof host, "%s/%s", p->dev_root, dev_path + 5);
    struct stat st;
    if (n <= 0 || (size_t)n >= sizeof host || stat(host, &st) != 0 || !S_ISCHR(st.st_mode)) return;
    for (int i = 0; i < g->ndevs; i++)
        if (g->devs[i] == st.st_rdev) return;
    if (g->ndevs < GPU_MAX_DEVS) g->devs[g->ndevs++] = st.st_rdev;
}

static int json_next_str(const char **pp, char *out, size_t size)
{
    const char *s = *pp;
    if (*s != '"') return 0;
    s++;
    size_t len = 0;
    while (*s && *s != '"') {
        if (*s == '\\' && s[1]) s++;
        if (out && len + 1 < size) out[len++] = *s;
        s++;
    }
    if (*s != '"') return 0;
    if (out && size) out[len] = '\0';
    *pp = s + 1;
    return 1;
}

static void cdi_parse(struct gpu_devs *g, const struct compute_probe_paths *p, const char *text, int is_json)
{
    if (is_json) {
        int is_gpu = 0;
        for (const char *s = text; *s;) {
            if (*s != '"') { s++; continue; }
            char key[64];
            if (!json_next_str(&s, key, sizeof key)) break;
            while (*s && isspace((unsigned char)*s)) s++;
            if (*s != ':') continue;
            s++;
            while (*s && isspace((unsigned char)*s)) s++;
            if (!strcmp(key, "kind") && *s == '"') {
                char val[128];
                if (json_next_str(&s, val, sizeof val) && ends_with(val, "/gpu")) { is_gpu = 1; break; }
            }
        }
        if (!is_gpu) return;
        for (const char *s = text; *s;) {
            if (*s != '"') { s++; continue; }
            char key[64];
            if (!json_next_str(&s, key, sizeof key)) break;
            while (*s && isspace((unsigned char)*s)) s++;
            if (*s != ':') continue;
            s++;
            while (*s && isspace((unsigned char)*s)) s++;
            if (strcmp(key, "deviceNodes") != 0 || *s != '[') continue;
            int depth = 1;
            for (s++; *s && depth > 0;) {
                if (*s == '[') { depth++; s++; continue; }
                if (*s == ']') { depth--; s++; continue; }
                if (*s != '"') { s++; continue; }
                char fk[64], val[GPU_MAX_PATH];
                if (!json_next_str(&s, fk, sizeof fk)) break;
                while (*s && isspace((unsigned char)*s)) s++;
                if (*s != ':') continue;
                s++;
                while (*s && isspace((unsigned char)*s)) s++;
                if (*s == '"' && json_next_str(&s, val, sizeof val) &&
                    (!strcmp(fk, "path") || !strcmp(fk, "hostPath")) && !strncmp(val, "/dev/", 5))
                    gpu_add_path(g, p, val);
            }
        }
        return;
    }

    int is_gpu = 0, in_dn = 0, dn_indent = 0;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && !is_gpu) return;
        for (const char *line = text; *line;) {
            const char *end = strchr(line, '\n');
            size_t len = end ? (size_t)(end - line) : strlen(line);
            const char *t = line;
            int indent = 0;
            while (len > 0 && *t == ' ') { t++; len--; indent++; }
            while (len > 0 && *t == '\t') { t++; len--; }
            if (len > 0 && t[len - 1] == '\r') len--;
            if (len > 0 && *t != '#') {
                if (pass == 0) {
                    if (len > 5 && !strncmp(t, "kind:", 5)) {
                        char val[128];
                        size_t n = len - 5 < sizeof val - 1 ? len - 5 : sizeof val - 1;
                        memcpy(val, t + 5, n);
                        val[n] = '\0';
                        trim_scalar(val);
                        if (ends_with(val, "/gpu")) { is_gpu = 1; break; }
                    }
                } else {
                    if (in_dn && (indent < dn_indent || (indent == dn_indent && *t != '-'))) in_dn = 0;
                    if (!in_dn) {
                        if (len >= 12 && !strncmp(t, "deviceNodes:", 12) &&
                            (len == 12 || t[12] == ' ' || t[12] == '\t' || t[12] == '#')) {
                            in_dn = 1;
                            dn_indent = indent;
                        }
                    } else {
                        if (*t == '-' && (len == 1 || t[1] == ' ' || t[1] == '\t')) {
                            t++; len--;
                            while (len > 0 && (*t == ' ' || *t == '\t')) { t++; len--; }
                        }
                        const char *vs = (len > 5 && !strncmp(t, "path:", 5)) ? t + 5 :
                                         (len > 9 && !strncmp(t, "hostPath:", 9)) ? t + 9 : NULL;
                        if (vs) {
                            size_t vl = (size_t)((t + len) - vs);
                            char val[GPU_MAX_PATH];
                            if (vl >= sizeof val) vl = sizeof val - 1;
                            memcpy(val, vs, vl);
                            val[vl] = '\0';
                            trim_scalar(val);
                            if (!strncmp(val, "/dev/", 5)) gpu_add_path(g, p, val);
                        }
                    }
                }
            }
            line = end ? end + 1 : line + len;
        }
    }
}

static void gpu_devs_collect(const struct compute_probe_paths *p, struct gpu_devs *g)
{
    memset(g, 0, sizeof *g);
    static const struct { const char *sub, *prefix; } dev_dirs[] = { { "dri", "renderD" }, { "accel", NULL } };
    for (size_t i = 0; i < sizeof dev_dirs / sizeof *dev_dirs; i++) {
        char dir[PATH_MAX];
        if (snprintf(dir, sizeof dir, "%s/%s", p->dev_root, dev_dirs[i].sub) >= (int)sizeof dir) continue;
        DIR *d = opendir(dir);
        for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
            if (e->d_name[0] == '.') continue;
            if (dev_dirs[i].prefix && strncmp(e->d_name, dev_dirs[i].prefix, strlen(dev_dirs[i].prefix)) != 0)
                continue;
            char full[GPU_MAX_PATH];
            if (snprintf(full, sizeof full, "/dev/%s/%s", dev_dirs[i].sub, e->d_name) < (int)sizeof full)
                gpu_add_path(g, p, full);
        }
        if (d) closedir(d);
    }
    for (int i = 0; i < 2; i++) {
        if (!p->cdi_dirs[i] || !p->cdi_dirs[i][0]) continue;
        int dfd = open(p->cdi_dirs[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd < 0) continue;
        DIR *d = fdopendir(dfd);
        if (!d) { base_close(dfd); continue; }
        for (struct dirent *e; (e = readdir(d)) != NULL;) {
            int is_json = ends_with(e->d_name, ".json");
            if (!is_json && !ends_with(e->d_name, ".yaml") && !ends_with(e->d_name, ".yml")) continue;
            int fd = openat(dfd, e->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= CDI_MAX_BYTES) {
                char *buf = malloc((size_t)st.st_size + 1);
                if (buf) {
                    size_t got = 0;
                    while (got < (size_t)st.st_size) {
                        ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
                        if (r < 0 && errno == EINTR) continue;
                        if (r <= 0) break;
                        got += (size_t)r;
                    }
                    buf[got] = '\0';
                    cdi_parse(g, p, buf, is_json);
                    free(buf);
                }
            }
            base_close(fd);
        }
        closedir(d);
    }
}

/* ---- Recursive cgroup process traversal ---- */

struct proc_walk {
    const struct compute_probe_paths *paths;
    const struct gpu_devs *gpu;
    int mode; /* 0: count procs, 1: detect sshd, 2: detect GPU fd, 3: non-conmon, 4: first pid */
    int count, found, unreadable, scanned;
    pid_t first;
};

static int visit_pid(pid_t pid, void *arg)
{
    struct proc_walk *w = arg;
    w->count++;
    if (w->mode == 4) { w->first = pid; return 1; }
    if (w->mode == 1 || w->mode == 3) {
        char path[PATH_MAX], comm[32];
        if (snprintf(path, sizeof path, "%s/%d/comm", w->paths->proc_root, (int)pid) >= (int)sizeof path ||
            base_read_line(path, comm, sizeof comm) < 0)
            return 0;
        if (w->mode == 1 && (!strcmp(comm, "sshd-session") || !strcmp(comm, "sshd"))) {
            w->found = 1;
            return 1;
        }
        if (w->mode == 3 && strcmp(comm, "conmon") != 0) w->found++;
        return 0;
    }
    if (w->mode != 2) return 0;
    if (w->found || w->scanned >= GPU_SCAN_MAX_PIDS) return 1;
    w->scanned++;
    char fddir[PATH_MAX];
    if (snprintf(fddir, sizeof fddir, "%s/%d/fd", w->paths->proc_root, (int)pid) >= (int)sizeof fddir) return 0;
    int dfd = open(fddir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        if (errno == EACCES || errno == EPERM) w->unreadable = 1;
        return 0;
    }
    DIR *d = fdopendir(dfd);
    if (!d) { base_close(dfd); return 0; }
    for (struct dirent *e; !w->found && (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.') continue;
        struct stat st;
        if (w->gpu->ndevs > 0 && fstatat(dfd, e->d_name, &st, 0) == 0 && S_ISCHR(st.st_mode)) {
            for (int i = 0; i < w->gpu->ndevs; i++)
                if (w->gpu->devs[i] == st.st_rdev) { w->found = 1; break; }
            if (w->found) break;
        }
        char target[PATH_MAX];
        ssize_t n = readlinkat(dfd, e->d_name, target, sizeof target - 1);
        if (n <= 0) continue;
        target[n] = '\0';
        static const char deleted[] = " (deleted)";
        if ((size_t)n > sizeof deleted - 1 && !strcmp(target + n - (sizeof deleted - 1), deleted))
            target[n - (sizeof deleted - 1)] = '\0';
        if (!strncmp(target, "/dev/dri/renderD", 16) || !strncmp(target, "/dev/accel/", 11)) {
            w->found = 1;
            break;
        }
        for (int i = 0; i < w->gpu->npaths; i++)
            if (!strcmp(target, w->gpu->paths[i])) { w->found = 1; break; }
    }
    closedir(d);
    return w->found ? 1 : 0;
}

static void walk_cgroup_procs(const char *dir, int depth, struct proc_walk *w)
{
    if (depth > 8 || (w->mode == 1 && w->found) || (w->mode == 2 && (w->found || w->scanned >= GPU_SCAN_MAX_PIDS)))
        return;
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return;
    (void)cgroup_procs_each(dfd, "cgroup.procs", visit_pid, w);
    if (depth < 0) { base_close(dfd); return; } /* depth < 0: direct procs only */
    DIR *d = fdopendir(dfd);
    if (!d) { base_close(dfd); return; }
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.') continue;
        if ((w->mode == 1 || w->mode == 2) && w->found) break;
        struct stat st;
        if (fstatat(dfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode)) continue;
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name) < (int)sizeof sub)
            walk_cgroup_procs(sub, depth + 1, w);
    }
    closedir(d);
}

static int direct_procs(const char *dir, const struct compute_probe_paths *p, int mode, pid_t *first_out)
{
    struct proc_walk w = { .paths = p, .mode = mode };
    walk_cgroup_procs(dir, -1, &w);
    if (first_out) *first_out = w.first;
    return mode == 3 ? w.found : w.count;
}

/* ---- Guest systemd-inhibit lock inspection ---- */

static void inhibit_scan(const struct compute_probe_paths *p, pid_t init_pid, struct compute_activity *out)
{
    if (init_pid <= 0) return;
    char dir[PATH_MAX];
    if (snprintf(dir, sizeof dir, "%s/%d/root/run/systemd/inhibit", p->proc_root, (int)init_pid) >= (int)sizeof dir)
        return;
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return;
    DIR *d = fdopendir(dfd);
    if (!d) { base_close(dfd); return; }
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.' || ends_with(e->d_name, ".ref")) continue;
        int fd = openat(dfd, e->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        struct stat st;
        char buf[4097];
        ssize_t r = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 4096)
            ? read(fd, buf, sizeof buf - 1) : -1;
        base_close(fd);
        if (r <= 0) continue;
        buf[r] = '\0';
        char mode[32] = "", what[256] = "";
        for (char *line = buf; *line;) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            if (!strncmp(line, "MODE=", 5)) base_copy_z(mode, sizeof mode, line + 5);
            else if (!strncmp(line, "WHAT=", 5)) base_copy_z(what, sizeof what, line + 5);
            line = nl ? nl + 1 : line + strlen(line);
        }
        trim_scalar(mode);
        trim_scalar(what);
        if (strcmp(mode, "block") != 0 && strcmp(mode, "block-weak") != 0) continue;
        int shut = 0, slp = 0;
        for (const char *tok = what; *tok;) {
            size_t len = strcspn(tok, ":");
            if (len == 8 && !strncmp(tok, "shutdown", 8)) shut = 1;
            else if (len == 5 && !strncmp(tok, "sleep", 5)) slp = 1;
            tok += len + (tok[len] == ':');
        }
        out->inhibit_shutdown += shut;
        out->inhibit_sleep += slp;
    }
    closedir(d);
}

/* ---- Structured container inspection (user.slice, user@, system ssh) ---- */

static int populated_children(const char *slice_dir)
{
    int count = 0;
    DIR *d = opendir(slice_dir);
    if (!d) return 1;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.') continue;
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof sub, "%s/%s", slice_dir, e->d_name) < (int)sizeof sub && dir_state(sub, 1))
            count++;
    }
    closedir(d);
    return count > 0 ? count : 1;
}

static void scan_slices(const struct compute_probe_paths *p, const char *ctr, struct compute_activity *out)
{
    char user_slice[PATH_MAX], sys_slice[PATH_MAX];
    if (snprintf(user_slice, sizeof user_slice, "%s/user.slice", ctr) < (int)sizeof user_slice &&
        dir_state(user_slice, 1)) {
        if (direct_procs(user_slice, p, 0, NULL) > 0) out->detached++;
        DIR *ud = opendir(user_slice);
        for (struct dirent *ue; ud && (ue = readdir(ud)) != NULL;) {
            if (ue->d_name[0] == '.') continue;
            char udir[PATH_MAX];
            if (snprintf(udir, sizeof udir, "%s/%s", user_slice, ue->d_name) >= (int)sizeof udir || !dir_state(udir, 1))
                continue;
            if (strncmp(ue->d_name, "user-", 5) != 0) { out->detached++; continue; }
            if (direct_procs(udir, p, 0, NULL) > 0) out->detached++;
            DIR *sd = opendir(udir);
            for (struct dirent *se; sd && (se = readdir(sd)) != NULL;) {
                if (se->d_name[0] == '.') continue;
                char sdir[PATH_MAX];
                if (snprintf(sdir, sizeof sdir, "%s/%s", udir, se->d_name) >= (int)sizeof sdir || !dir_state(sdir, 1))
                    continue;
                if (!strncmp(se->d_name, "session-", 8) && ends_with(se->d_name, ".scope")) {
                    struct proc_walk w = { .paths = p, .mode = 1 };
                    walk_cgroup_procs(sdir, 0, &w);
                    if (w.found) out->ssh_sessions++;
                    else out->detached++;
                } else if (!strncmp(se->d_name, "user@", 5) && ends_with(se->d_name, ".service")) {
                    if (direct_procs(sdir, p, 0, NULL) > 0) out->user_services++;
                    DIR *md = opendir(sdir);
                    for (struct dirent *me; md && (me = readdir(md)) != NULL;) {
                        if (me->d_name[0] == '.' || !strcmp(me->d_name, "init.scope")) continue;
                        char mdir[PATH_MAX];
                        if (snprintf(mdir, sizeof mdir, "%s/%s", sdir, me->d_name) < (int)sizeof mdir &&
                            dir_state(mdir, 1))
                            out->user_services += ends_with(me->d_name, ".slice") ? populated_children(mdir) : 1;
                    }
                    if (md) closedir(md);
                } else {
                    out->detached++;
                }
            }
            if (sd) closedir(sd);
        }
        if (ud) closedir(ud);
    }

    if (snprintf(sys_slice, sizeof sys_slice, "%s/system.slice", ctr) >= (int)sizeof sys_slice) return;
    static const char *const units[] = { "ssh.service", "sshd.service" };
    for (size_t i = 0; i < sizeof units / sizeof *units; i++) {
        char udir[PATH_MAX];
        if (snprintf(udir, sizeof udir, "%s/%s", sys_slice, units[i]) >= (int)sizeof udir || !dir_state(udir, 0))
            continue;
        struct proc_walk w = { .mode = 0 };
        walk_cgroup_procs(udir, 0, &w);
        if (w.count > 1) out->ssh_sessions += w.count - 1;
    }
    static const char *const slices[] = { "system-ssh.slice", "system-sshd.slice" };
    for (size_t i = 0; i < sizeof slices / sizeof *slices; i++) {
        char sdir[PATH_MAX];
        if (snprintf(sdir, sizeof sdir, "%s/%s", sys_slice, slices[i]) < (int)sizeof sdir && dir_state(sdir, 1))
            out->ssh_sessions += populated_children(sdir);
    }
}

static int find_structured_container(const char *env_dir, char *ctr_out, size_t size)
{
    if (direct_procs(env_dir, NULL, 0, NULL) > 0) return 0;
    char podman[PATH_MAX];
    if (snprintf(podman, sizeof podman, "%s/podman", env_dir) >= (int)sizeof podman || !dir_state(podman, 0))
        return 0;
    if (direct_procs(podman, NULL, 0, NULL) > 0) return 0;
    DIR *d = opendir(podman);
    if (!d) return 0;
    char found[PATH_MAX] = "";
    int count = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "launcher")) continue;
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof sub, "%s/%s", podman, e->d_name) < (int)sizeof sub && dir_state(sub, 0))
            if (++count == 1) base_copy_z(found, sizeof found, sub);
    }
    closedir(d);
    if (count != 1) return 0;
    static const char *const required[] = { "init.scope", "system.slice", "user.slice" };
    for (size_t i = 0; i < sizeof required / sizeof *required; i++) {
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof sub, "%s/%s", found, required[i]) >= (int)sizeof sub || !dir_state(sub, 0))
            return 0;
    }
    base_copy_z(ctr_out, size, found);
    return 1;
}

int compute_activity_probe(const struct compute_probe_paths *paths, const char *entry,
                           struct compute_activity *out)
{
    if (!out || !compute_env_entry(entry)) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof *out);
    struct compute_probe_paths p = resolve_paths(paths);
    char env_dir[PATH_MAX];
    int n = snprintf(env_dir, sizeof env_dir, "%s/%s", p.cgroup_root, entry);
    if (n <= 0 || (size_t)n >= sizeof env_dir) { errno = ENAMETOOLONG; return -1; }
    if (!dir_state(env_dir, 1)) return 0;
    out->populated = 1;
    if (strncmp(entry, "env-", 4) != 0 ||
        !find_structured_container(env_dir, out->container_dir, sizeof out->container_dir)) {
        out->busy_restart = 1;
        out->busy_sleep = 1;
        return 0;
    }
    out->structured = 1;

    char sub[PATH_MAX];
    if (snprintf(sub, sizeof sub, "%s/podman/launcher", env_dir) < (int)sizeof sub)
        out->local_exec += direct_procs(sub, &p, 3, NULL);
    out->local_exec += direct_procs(out->container_dir, &p, 0, NULL);
    if (snprintf(sub, sizeof sub, "%s/init.scope", out->container_dir) < (int)sizeof sub)
        (void)direct_procs(sub, &p, 4, &out->init_pid);

    scan_slices(&p, out->container_dir, out);
    inhibit_scan(&p, out->init_pid, out);

    struct gpu_devs gpu;
    gpu_devs_collect(&p, &gpu);
    struct proc_walk gw = { .paths = &p, .gpu = &gpu, .mode = 2 };
    walk_cgroup_procs(out->container_dir, 0, &gw);
    out->gpu_procs = gw.found ? 1 : 0;
    out->gpu_unreadable = gw.unreadable;

    int active = out->ssh_sessions > 0 || out->detached > 0 || out->user_services > 0 ||
                 out->local_exec > 0 || out->gpu_procs > 0;
    out->busy_restart = active || out->inhibit_shutdown > 0;
    out->busy_sleep = active || out->inhibit_sleep > 0;
    return 0;
}

void compute_activity_watch(const struct compute_probe_paths *paths, const char *entry,
                            const struct compute_activity *act, int watch_fd)
{
    if (watch_fd < 0 || !compute_env_entry(entry)) return;
    struct compute_probe_paths p = resolve_paths(paths);
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s/cgroup.events", p.cgroup_root, entry) < (int)sizeof path)
        (void)inotify_add_watch(watch_fd, path, IN_MODIFY | IN_DELETE_SELF);
    if (strncmp(entry, "env-", 4) != 0) return;
    if (snprintf(path, sizeof path, "%s/%s/podman", p.cgroup_root, entry) < (int)sizeof path)
        (void)inotify_add_watch(watch_fd, path, IN_CREATE | IN_DELETE | IN_ONLYDIR);
    if (!act || !act->structured || !act->container_dir[0]) return;
    (void)inotify_add_watch(watch_fd, act->container_dir, IN_CREATE | IN_DELETE | IN_ONLYDIR);

    char user_slice[PATH_MAX];
    if (snprintf(user_slice, sizeof user_slice, "%s/user.slice", act->container_dir) < (int)sizeof user_slice) {
        (void)inotify_add_watch(watch_fd, user_slice, IN_CREATE | IN_DELETE | IN_ONLYDIR);
        if (snprintf(path, sizeof path, "%s/cgroup.events", user_slice) < (int)sizeof path)
            (void)inotify_add_watch(watch_fd, path, IN_MODIFY | IN_DELETE_SELF);
        DIR *ud = opendir(user_slice);
        for (struct dirent *ue; ud && (ue = readdir(ud)) != NULL;) {
            if (ue->d_name[0] == '.') continue;
            char udir[PATH_MAX];
            if (snprintf(udir, sizeof udir, "%s/%s", user_slice, ue->d_name) >= (int)sizeof udir || !dir_state(udir, 0))
                continue;
            (void)inotify_add_watch(watch_fd, udir, IN_CREATE | IN_DELETE | IN_ONLYDIR);
            if (snprintf(path, sizeof path, "%s/cgroup.events", udir) < (int)sizeof path)
                (void)inotify_add_watch(watch_fd, path, IN_MODIFY | IN_DELETE_SELF);
            DIR *sd = opendir(udir);
            for (struct dirent *se; sd && (se = readdir(sd)) != NULL;) {
                if (se->d_name[0] == '.') continue;
                char sdir[PATH_MAX];
                if (snprintf(sdir, sizeof sdir, "%s/%s", udir, se->d_name) >= (int)sizeof sdir || !dir_state(sdir, 0))
                    continue;
                if (snprintf(path, sizeof path, "%s/cgroup.events", sdir) < (int)sizeof path)
                    (void)inotify_add_watch(watch_fd, path, IN_MODIFY | IN_DELETE_SELF);
                if (!strncmp(se->d_name, "user@", 5) && ends_with(se->d_name, ".service")) {
                    (void)inotify_add_watch(watch_fd, sdir, IN_CREATE | IN_DELETE | IN_ONLYDIR);
                    DIR *md = opendir(sdir);
                    for (struct dirent *me; md && (me = readdir(md)) != NULL;) {
                        if (me->d_name[0] == '.' || !strcmp(me->d_name, "init.scope")) continue;
                        char mdir[PATH_MAX];
                        if (snprintf(mdir, sizeof mdir, "%s/%s", sdir, me->d_name) >= (int)sizeof mdir || !dir_state(mdir, 0))
                            continue;
                        (void)inotify_add_watch(watch_fd, mdir, IN_CREATE | IN_DELETE | IN_ONLYDIR);
                        if (snprintf(path, sizeof path, "%s/cgroup.events", mdir) < (int)sizeof path)
                            (void)inotify_add_watch(watch_fd, path, IN_MODIFY | IN_DELETE_SELF);
                    }
                    if (md) closedir(md);
                }
            }
            if (sd) closedir(sd);
        }
        if (ud) closedir(ud);
    }

    if (act->init_pid > 0 &&
        snprintf(path, sizeof path, "%s/%d/root/run/systemd/inhibit", p.proc_root, (int)act->init_pid) < (int)sizeof path)
        (void)inotify_add_watch(watch_fd, path, IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE_SELF);

    if (act->gpu_procs > 0 && !act->ssh_sessions && !act->detached && !act->user_services && !act->local_exec) {
        struct gpu_devs gpu;
        gpu_devs_collect(&p, &gpu);
        for (int i = 0; i < gpu.npaths; i++) {
            int n = !strcmp(p.dev_root, "/dev")
                ? snprintf(path, sizeof path, "%s", gpu.paths[i])
                : snprintf(path, sizeof path, "%s/%s", p.dev_root, gpu.paths[i] + 5);
            if (n > 0 && (size_t)n < sizeof path)
                (void)inotify_add_watch(watch_fd, path, IN_CLOSE_WRITE | IN_CLOSE_NOWRITE);
        }
    }
}

void compute_activity_summary(const struct compute_activity *act, int for_sleep,
                              char *out, size_t size)
{
    if (!out || !size) return;
    out[0] = '\0';
    if (!act || !act->populated) return;
    if (!act->structured) {
        base_copy_z(out, size, "running");
        return;
    }
    const struct { int n; const char *one, *many; } parts[] = {
        { act->ssh_sessions, "%d SSH", "%d SSH" },
        { act->detached, "%d detached", "%d detached" },
        { act->user_services, "%d user service", "%d user services" },
        { act->local_exec, "%d local shell", "%d local shells" },
        { act->gpu_procs, "GPU active", "GPU active" },
        { for_sleep ? act->inhibit_sleep : act->inhibit_shutdown, "inhibited", "inhibited" },
    };
    size_t used = 0;
    for (size_t i = 0; i < sizeof parts / sizeof *parts; i++) {
        if (parts[i].n <= 0) continue;
        char piece[64];
        const char *fmt = parts[i].n == 1 ? parts[i].one : parts[i].many;
        if (strstr(fmt, "%d")) snprintf(piece, sizeof piece, fmt, parts[i].n);
        else base_copy_z(piece, sizeof piece, fmt);
        int w = snprintf(out + used, size - used, "%s%s", used ? "; " : "", piece);
        if (w > 0 && (size_t)w < size - used) used += (size_t)w;
    }
    if (!used)
        base_copy_z(out, size, act->gpu_unreadable ? "idle (GPU unchecked)" : "idle");
}
