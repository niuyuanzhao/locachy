/*
 * rc.conf and other NAME="VALUE" files.  conf_read is intentionally the
 * reader used by existing programs; the writers below are the one shared
 * transaction protocol used by C, Python and the shell client.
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
#ifdef __linux__
#include <sys/fsuid.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "config.h"
#include "file-io.h"

static int ascii_alnum(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static int conf_key_char(unsigned char c)
{
    return ascii_alnum(c) || c == '_';
}

int conf_valid_key(const char *name)
{
    if (!name || !*name) return 0;
    for (; *name; name++) if (!conf_key_char((unsigned char)*name)) return 0;
    return 1;
}

static int conf_read_stream(FILE *f, const char *file,
                            void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    char line[CONF_LINE_MAX];
    while (fgets(line, sizeof line, f)) {
        if (!strchr(line, '\n') && !feof(f)) {
            say("%s: a line is longer than %d bytes; left out", file, CONF_LINE_MAX - 1);
            int c;
            while ((c = getc(f)) != '\n' && c != EOF) { }
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';
        char *s = line + strspn(line, " \t"), *name = s;
        if (!*s || *s == '#') continue;
        while (conf_key_char((unsigned char)*s)) s++;
        char *value = s + 1;
        if (s == name || *s != '=') {
            say("%s: cannot read \"%s\"", file, line);
            continue;
        }
        *s = '\0';
        char *end, *rest;
        if (*value == '"') {
            end = strchr(++value, '"');
            rest = end ? end + 1 : NULL;
        } else {
            end = rest = value + strcspn(value, " \t#");
        }
        if (rest) rest += strspn(rest, " \t");
        if (!rest || (*rest && *rest != '#')) {
            say("%s: cannot read the value of %s", file, name);
            continue;
        }
        *end = '\0';
        fn(name, value, arg);
    }
    int rc = ferror(f) ? -1 : 0, saved = errno;
    if (fclose(f) < 0 && rc == 0) return -1;
    errno = saved;
    return rc;
}

int conf_read(const char *path, void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    if (!path || !fn) { errno = EINVAL; return -1; }
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    const char *name = strrchr(path, '/');
    return conf_read_stream(f, name ? name + 1 : path, fn, arg);
}

/* [A-Za-z0-9._-], 1..63 bytes, an ASCII letter or digit first (never a leading
 * '.' or '-'), no "..": a file name inside one directory, never a path. */
static int safe_component(const char *name)
{
    size_t len = name ? strlen(name) : 0;
    if (!len || len > 63 || !ascii_alnum((unsigned char)name[0]) || strstr(name, "..")) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (!ascii_alnum(*p) && *p != '.' && *p != '_' && *p != '-') return 0;
    return 1;
}

int base_valid_app_name(const char *name, int allow_window_prefix)
{
    return safe_component(name) && (allow_window_prefix || strncmp(name, "window-", 7) != 0);
}

static int preset_suffix(const struct dirent *entry)
{
    size_t len = strlen(entry->d_name);
    return len > 5 && len < OPEN_NAME + 5 && !strcmp(entry->d_name + len - 5, ".conf");
}

static int preset_order(const struct dirent **a, const struct dirent **b)
{
    /* Compare the stems, not the suffix: for example, a sorts before a-b. */
    size_t alen = strlen((*a)->d_name) - 5, blen = strlen((*b)->d_name) - 5;
    int order = strncmp((*a)->d_name, (*b)->d_name, alen < blen ? alen : blen);
    return order ? order : (alen > blen) - (alen < blen);
}

int base_presets_each(const char *dir, int (*visit)(const char *, const char *, void *), void *arg)
{
    if (!dir || !visit) { errno = EINVAL; return -1; }
    char root[PATH_MAX];
    if (strlen(dir) >= sizeof root) { errno = ENAMETOOLONG; return -1; }
    strcpy(root, dir);
    struct dirent **entries;
    int n = scandir(root, &entries, preset_suffix, preset_order), result = 0;
    if (n < 0) return errno == ENOENT ? 0 : -1;
    for (int i = 0; i < n; i++) {
        if (!result) {
            const char *file = entries[i]->d_name;
            char name[OPEN_NAME], path[PATH_MAX];
            struct stat st;
            snprintf(name, sizeof name, "%.*s", (int)strlen(file) - 5, file);
            if (base_valid_app_name(name, 0)) {
                int len = snprintf(path, sizeof path, "%s/%s", root, file);
                if (len < 0 || len >= (int)sizeof path) { errno = ENAMETOOLONG; result = -1; }
                else if (stat(path, &st) == 0) {
                    if (S_ISREG(st.st_mode)) result = visit(name, path, arg);
                } else if (errno != ENOENT && errno != ENOTDIR) result = -1;
            }
        }
        free(entries[i]);
    }
    free(entries);
    return result;
}

struct machine_pass {
    void (*fn)(const char *name, const char *value, void *arg);
    void *arg;
};

/* A machine profile's own description (description, brand, machine), not a
 * setting it lends rc.conf. */
static void forward_machine_kv(const char *name, const char *value, void *arg)
{
    struct machine_pass *mp = arg;
    if (strcmp(name, "description") && strcmp(name, "brand") && strcmp(name, "machine"))
        mp->fn(name, value, mp->arg);
}

struct rc_kv { char *name, *value; };
struct rc_kv_list { struct rc_kv *items; size_t count, cap; int oom; };

static struct {
    int valid, iterating, pending_invalidate, has_mach;
    struct stat rc_st, mach_st;
    char mach_path[256];
    struct rc_kv_list list;
} rc_cache;

static void rc_list_clear(struct rc_kv_list *list)
{
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].name);
        free(list->items[i].value);
    }
    free(list->items);
    *list = (struct rc_kv_list){ 0 };
}

static void rc_cache_invalidate(void)
{
    rc_cache.valid = 0;
    if (rc_cache.iterating) { rc_cache.pending_invalidate = 1; return; }
    rc_cache.pending_invalidate = rc_cache.has_mach = 0;
    rc_cache.mach_path[0] = '\0';
    rc_list_clear(&rc_cache.list);
}

static void rc_cache_replay(void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    rc_cache.iterating++;
    for (size_t i = 0; i < rc_cache.list.count; i++)
        fn(rc_cache.list.items[i].name, rc_cache.list.items[i].value, arg);
    if (!--rc_cache.iterating && rc_cache.pending_invalidate) rc_cache_invalidate();
}

static void rc_list_append(const char *name, const char *value, void *arg)
{
    struct rc_kv_list *list = arg;
    if (list->oom) return;
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 64;
        struct rc_kv *p = realloc(list->items, ncap * sizeof *p);
        if (!p) { list->oom = 1; return; }
        list->items = p;
        list->cap = ncap;
    }
    char *kn = strdup(name), *kv = strdup(value);
    if (!kn || !kv) { free(kn); free(kv); list->oom = 1; return; }
    list->items[list->count++] = (struct rc_kv){ kn, kv };
}

/* Whether a and b describe the same file state. Always: device, inode, size
 * and modification time. strict also: change time, mode, owner and group, so
 * a writer that changed the file in place (or re-owned it) is seen. */
static int same_stat(const struct stat *a, const struct stat *b, int strict)
{
#ifdef __APPLE__
    int mtime = a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec &&
                a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec;
    int ctime = a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec &&
                a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
#else
    int mtime = a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
    int ctime = a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
#endif
    if (!mtime || a->st_dev != b->st_dev || a->st_ino != b->st_ino || a->st_size != b->st_size) return 0;
    return !strict || (ctime && a->st_mode == b->st_mode && a->st_uid == b->st_uid && a->st_gid == b->st_gid);
}

int rc_read(void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    struct stat cur_rc, cur_mach;
    if (stat(RC_CONF, &cur_rc) < 0) { rc_cache_invalidate(); return -1; }
    if (rc_cache.valid && same_stat(&cur_rc, &rc_cache.rc_st, 0)) {
        int exists = rc_cache.mach_path[0] ? stat(rc_cache.mach_path, &cur_mach) == 0 : 0;
        if (!rc_cache.mach_path[0] ||
            (exists == rc_cache.has_mach && (!exists || same_stat(&cur_mach, &rc_cache.mach_st, 0)))) {
            rc_cache_replay(fn, arg);
            return 0;
        }
    }

    /* Single-pass parse of RC_CONF into memory, extract machine=, prepend machine conf, then RC_CONF. */
    struct rc_kv_list rc_only = { 0 };
    if (conf_read(RC_CONF, rc_list_append, &rc_only) < 0) {
        rc_list_clear(&rc_only);
        rc_cache_invalidate();
        return -1;
    }
    char mach[64] = "", mpath[256] = "";
    int uncached = rc_only.oom;
    if (uncached) {
        struct conf_field field = { "machine", mach, sizeof mach, 0 };
        if (conf_read_fields(RC_CONF, &field, 1) < 0) { rc_list_clear(&rc_only); rc_cache_invalidate(); return -1; }
    } else for (size_t i = 0; i < rc_only.count; i++)
        if (!strcmp(rc_only.items[i].name, "machine")) base_copy_z(mach, sizeof mach, rc_only.items[i].value);

    struct rc_kv_list combined = { 0 };
    int has_mach = 0;
    struct stat mst = { 0 };
    if (mach[0] && !safe_component(mach))
        say("rc.conf: machine=\"%s\" is not a profile name; no profile read", mach);
    else if (mach[0]) {
        struct machine_pass mp = { uncached ? fn : rc_list_append, uncached ? arg : &combined };
        snprintf(mpath, sizeof mpath, "%s/%s.conf", MACHINES_DIR, mach);
        has_mach = stat(mpath, &mst) == 0 && conf_read(mpath, forward_machine_kv, &mp) == 0;
    }
    if (uncached) {
        rc_list_clear(&rc_only);
        rc_cache_invalidate();
        return conf_read(RC_CONF, fn, arg);
    }
    for (size_t i = 0; i < rc_only.count; i++)
        rc_list_append(rc_only.items[i].name, rc_only.items[i].value, &combined);
    rc_list_clear(&rc_only);

    if (!combined.oom && !rc_cache.iterating) {
        rc_cache_invalidate();
        rc_cache.valid = 1;
        rc_cache.rc_st = cur_rc;
        rc_cache.has_mach = has_mach;
        snprintf(rc_cache.mach_path, sizeof rc_cache.mach_path, "%s", mpath);
        rc_cache.mach_st = mst;
        rc_cache.list = combined;
        rc_cache_replay(fn, arg);
        return 0;
    }
    for (size_t i = 0; i < combined.count; i++)
        fn(combined.items[i].name, combined.items[i].value, arg);
    rc_list_clear(&combined);
    return 0;
}

struct program_visitor { void (*visit)(const char *, const char *, void *); void *arg; };

static void on_program(const char *key, const char *value, void *arg)
{
    struct program_visitor *p = arg;
    if (strncmp(key, "program_", 8) != 0) return;
    const char *name = key + 8;
    if (base_valid_app_name(name, 0) && strcmp(name, "desktop") && strcmp(name, "files") &&
        value[strspn(value, " \t")]) p->visit(name, value, p->arg);
}

int base_programs_each(void (*visit)(const char *, const char *, void *), void *arg)
{
    if (!visit) { errno = EINVAL; return -1; }
    struct program_visitor p = { visit, arg };
    return rc_read(on_program, &p);
}

struct conf_fields { struct conf_field *fields; size_t count; };

static void take_field(const char *name, const char *value, void *arg)
{
    struct conf_fields *d = arg;
    for (size_t i = 0; i < d->count; i++) {
        struct conf_field *f = &d->fields[i];
        if (!f->name || strcmp(name, f->name)) continue;
        f->found = 1;
        if (!f->out) continue;
        if (f->size == CONF_FIELD_BOOL) *(int *)f->out = !strcmp(value, "1");
        else if (f->size) snprintf(f->out, f->size, "%s", value);
    }
}

static int clear_fields(struct conf_field *fields, size_t count)
{
    if (count && !fields) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
    return 0;
}

int rc_read_fields(struct conf_field *fields, size_t count)
{
    if (clear_fields(fields, count) < 0) return -1;
    struct conf_fields d = { fields, count };
    return rc_read(take_field, &d);
}

int conf_read_fields(const char *path, struct conf_field *fields, size_t count)
{
    if (clear_fields(fields, count) < 0) return -1;
    struct conf_fields d = { fields, count };
    return conf_read(path, take_field, &d);
}

int base_container_conf_read(const char *path, struct base_container_conf *out)
{
    if (!out) { errno = EINVAL; return -1; }
    char command[CONF_LINE_MAX] = "", tor_port[CONF_LINE_MAX] = "";
    struct conf_field fields[] = {
        { "directories", out->directories, sizeof out->directories, 0 },
        { "package", out->package, sizeof out->package, 0 },
        { "extras", out->extras, sizeof out->extras, 0 },
        { "command", command, sizeof command, 0 },
        { "arguments", out->arguments, sizeof out->arguments, 0 },
        { "desktop", out->desktop, sizeof out->desktop, 0 },
        { "vm_kind", out->vm_kind, sizeof out->vm_kind, 0 },
        { "vm_name", out->vm_name, sizeof out->vm_name, 0 },
        { "own_tor_port", tor_port, sizeof tor_port, 0 },
        { "preset", out->preset, sizeof out->preset, 0 },
        { "network", &out->network, CONF_FIELD_BOOL, 0 }, { "camera", &out->camera, CONF_FIELD_BOOL, 0 },
        { "host", &out->host, CONF_FIELD_BOOL, 0 }, { "vm", &out->vm, CONF_FIELD_BOOL, 0 },
        { "x11", &out->x11, CONF_FIELD_BOOL, 0 }, { "tor", &out->tor, CONF_FIELD_BOOL, 0 },
        { "own_tor", &out->own_tor, CONF_FIELD_BOOL, 0 },
    };
    int r = conf_read_fields(path, fields, sizeof fields / sizeof *fields);
    if (fields[3].found) base_copy_z(out->command, sizeof out->command,
                                     strlen(command) < sizeof out->command ? command : "");
    if (fields[8].found) base_copy_z(out->tor_port, sizeof out->tor_port,
                                     strlen(tor_port) < sizeof out->tor_port ? tor_port : "invalid");
    out->directories_found = r == 0 && fields[0].found;
    return r;
}

int conf_read_fields_text(const char *text, size_t length, struct conf_field *fields, size_t count)
{
    if (clear_fields(fields, count) < 0) return -1;
    if (!length) return 0;
    if (!text || memchr(text, '\0', length)) { errno = EINVAL; return -1; }
    /* The launcher decodes its snapshot as UTF-8 and rejects invalid bytes.
     * Do not accept a different kind by parsing a snapshot it cannot read. */
    if (!base_utf8_valid(text, length)) { errno = EILSEQ; return -1; }
    /* The stream parser skips overlong lines; a verified snapshot may
     * not silently lose an assignment the launcher would see. */
    const char *end = text + length;
    for (const char *line = text; line < end;) {
        const char *lf = memchr(line, '\n', (size_t)(end - line));
        if ((lf ? lf : end) - line >= CONF_LINE_MAX - 1) { errno = EOVERFLOW; return -1; }
        line = lf ? lf + 1 : end;
    }
    FILE *f = fmemopen((void *)text, length, "r");
    if (!f) return -1;
    struct conf_fields d = { fields, count };
    return conf_read_stream(f, "configuration snapshot", take_field, &d);
}

int rc_get(const char *key, char *out, size_t size)
{
    if (out && size) out[0] = '\0';
    if (!key || !*key) return 0;
    struct conf_field f = { key, out, size, 0 };
    return rc_read_fields(&f, 1) == 0 && f.found;
}

int rc_has(const char *key)
{
    char v[16];
    return rc_get(key, v, sizeof v) && v[strspn(v, " \t")] != '\0';
}

struct path_info {
    char dir[PATH_MAX], name[NAME_MAX + 1], path[PATH_MAX], lock[PATH_MAX];
};

static int open_target_lock(const char *path, struct path_info *out)
{
    if (!path || path[0] != '/') { errno = EINVAL; return -1; }
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1] || strlen(slash + 1) > NAME_MAX ||
        !strcmp(slash + 1, ".") || !strcmp(slash + 1, "..")) { errno = EINVAL; return -1; }
    char parent[PATH_MAX];
    if (base_path_parent(path, parent, sizeof parent) < 0 || !realpath(parent, out->dir)) return -1;
    if (snprintf(out->name, sizeof out->name, "%s", slash + 1) >= (int)sizeof out->name ||
        snprintf(out->path, sizeof out->path, "%s/%s", out->dir, out->name) >= (int)sizeof out->path ||
        snprintf(out->lock, sizeof out->lock, "%s/%s.lock", out->dir, out->name) >= (int)sizeof out->lock) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = open(out->lock, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    struct stat st;
    /* Match filesystem uid so a root program writing as the user (setfsuid) owns its lock. */
#ifdef __linux__
    uid_t owner = (uid_t)setfsuid((uid_t)-1);
#else
    uid_t owner = geteuid();
#endif
    int err = fstat(fd, &st) < 0 ? errno :
              (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != owner) ? EINVAL :
              (fchmod(fd, 0600) < 0 || flock(fd, LOCK_EX) < 0) ? errno : 0;
    if (err) { close(fd); errno = err; return -1; }
    return fd;
}

static int read_target(const struct path_info *info, char **data, size_t *length,
                       int *exists, struct stat *before)
{
    *data = NULL; *length = 0; *exists = 0;
    if (lstat(info->path, before) < 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(before->st_mode)) { errno = EINVAL; return -1; }
    int fd = open(info->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat opened = { 0 };
    char *buf = NULL;
    int err = 0;
    if (fstat(fd, &opened) < 0) err = errno;
    else if (opened.st_dev != before->st_dev || opened.st_ino != before->st_ino) err = ESTALE;
    size_t cap = !err && opened.st_size > 0 && (uintmax_t)opened.st_size < SIZE_MAX - 1 ?
                 (size_t)opened.st_size + 1 : 4096, used = 0;
    if (!err && !(buf = malloc(cap ? cap : 1))) err = errno;
    while (!err) {
        if (used == cap) {
            size_t next = cap < 4096 ? 4096 : cap > SIZE_MAX / 2 ? SIZE_MAX : cap * 2;
            char *larger = next > cap ? realloc(buf, next) : NULL;
            if (!larger) { err = next > cap ? errno : EFBIG; break; }
            buf = larger; cap = next;
        }
        ssize_t n = read(fd, buf + used, cap - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { err = errno; break; }
        if (!n) break;
        used += (size_t)n;
    }
    close(fd);
    if (!err && memchr(buf, '\0', used)) err = EINVAL;
    if (err) { free(buf); errno = err; return -1; }
    buf[used] = '\0';
    *data = buf; *length = used; *exists = 1;
    return 0;
}

static int write_published(const struct path_info *info, const char *data, size_t length,
                           int existed, const struct stat *before, mode_t create_mode)
{
    struct stat now;
    if (lstat(info->path, &now) < 0) {
        if (existed || errno != ENOENT) return -1;
    } else if (!existed || !same_stat(before, &now, 1)) {
        errno = ESTALE;
        return -1;
    }
    int dirfd = open(info->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dirfd < 0) return -1;
    static unsigned serial;
    char tmp[PATH_MAX];
    int fd = -1, saved = 0;
    for (unsigned tries = 0; tries < 100; tries++) {
        if (snprintf(tmp, sizeof tmp, ".%s.tmp.%ld.%u", info->name, (long)getpid(), serial++) >= (int)sizeof tmp) {
            saved = ENAMETOOLONG; break;
        }
        fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) { saved = errno; break; }
    }
    if (fd < 0) { close(dirfd); errno = saved ? saved : EEXIST; return -1; }
    if (base_write_all(fd, data, length, 0) < 0) saved = errno;
    if (!saved && existed && fchown(fd, before->st_uid, before->st_gid) < 0) saved = errno;
    if (!saved && fchmod(fd, existed ? before->st_mode & 07777 : create_mode & 07777) < 0) saved = errno;
    if (!saved && fsync(fd) < 0) saved = errno;
    if (close(fd) < 0 && !saved) saved = errno;
    if (!saved) {
        if (fstatat(dirfd, info->name, &now, AT_SYMLINK_NOFOLLOW) < 0) {
            if (existed || errno != ENOENT) saved = ESTALE;
        } else if (!existed || !same_stat(before, &now, 1)) saved = ESTALE;
    }
    if (!saved && renameat(dirfd, tmp, dirfd, info->name) < 0) saved = errno;
    if (!saved && fsync(dirfd) < 0) saved = errno;
    if (saved) unlinkat(dirfd, tmp, 0);
    close(dirfd);
    if (saved) { errno = saved; return -1; }
    return 0;
}

static int transaction_inner(const char *path, const char *expected, size_t expected_length,
                             int expected_exists, mode_t mode, conf_transform transform, void *arg)
{
    struct path_info info;
    int lock = open_target_lock(path, &info);
    if (lock < 0) return -1;
    char *original = NULL, *replacement = NULL;
    size_t length = 0, replacement_length = 0;
    int exists = 0, result = -1;
    struct stat before = { 0 };
    if (read_target(&info, &original, &length, &exists, &before) < 0) goto done;
    if (expected_exists != -1 && (exists != expected_exists ||
        (exists && (length != expected_length || memcmp(original, expected, length) != 0)))) {
        errno = ESTALE;
        goto done;
    }
    int action = transform(original ? original : "", length, exists, &replacement, &replacement_length, arg);
    if (action < 0) goto done;
    if (action == 1) { result = 0; goto done; }
    if (action != 0 || (replacement_length && !replacement) ||
        (replacement && memchr(replacement, '\0', replacement_length))) {
        errno = EINVAL;
        goto done;
    }
    if (!strcmp(path, RC_CONF)) rc_cache_invalidate();
    result = write_published(&info, replacement ? replacement : "", replacement_length, exists, &before, mode);
done:
    free(original);
    free(replacement);
    { int saved = errno; flock(lock, LOCK_UN); close(lock); errno = saved; }
    return result;
}

int conf_transaction_mode(const char *path, mode_t mode, conf_transform transform, void *arg)
{
    if (!transform) { errno = EINVAL; return -1; }
    return transaction_inner(path, NULL, 0, -1, mode, transform, arg);
}

int conf_transaction(const char *path, conf_transform transform, void *arg)
{
    return conf_transaction_mode(path, 0644, transform, arg);
}

int conf_write_atomic(const char *path, const void *data, size_t length, mode_t create_mode)
{
    if (length && !data) { errno = EINVAL; return -1; }
    struct path_info info;
    int lock = open_target_lock(path, &info);
    if (lock < 0) return -1;
    struct stat before = { 0 };
    int existed = 0, result = -1;
    if (lstat(info.path, &before) == 0) existed = 1;
    else if (errno != ENOENT) goto done;
    if (existed && !S_ISREG(before.st_mode)) { errno = EINVAL; goto done; }
    if (!strcmp(path, RC_CONF)) rc_cache_invalidate();
    result = write_published(&info, length ? data : "", length, existed, &before, create_mode);
done:
    { int saved = errno; flock(lock, LOCK_UN); close(lock); errno = saved; }
    return result;
}

struct batch_arg { const struct conf_change *changes; size_t count; };

static int append_assignment(struct conf_buf *out, const struct conf_change *c)
{
    return conf_buf_add(out, c->name, strlen(c->name)) < 0 || conf_buf_add(out, "=\"", 2) < 0 ||
           conf_buf_add(out, c->value, strlen(c->value)) < 0 || conf_buf_add(out, "\"\n", 2) < 0 ? -1 : 0;
}

int conf_changes_apply(const char *original, size_t length, int exists, const struct conf_change *changes,
                       size_t count, char **replacement, size_t *replacement_length)
{
    if (count && !changes) { errno = EINVAL; return -1; }
    struct conf_buf out = { 0 };
    unsigned char *done = calloc(count ? count : 1, 1);
    if (!done) return -1;
    for (size_t i = 0; i < count; i++) {
        if (!conf_valid_key(changes[i].name) || (changes[i].value && strpbrk(changes[i].value, "\"\r\n"))) {
            errno = EINVAL; goto fail;
        }
        for (size_t j = i + 1; j < count; j++)
            if (!strcmp(changes[i].name, changes[j].name)) { errno = EINVAL; goto fail; }
    }
    for (size_t at = 0; at < length;) {
        size_t end = at;
        while (end < length && original[end] != '\n') end++;
        size_t line_end = end < length ? end + 1 : end, s = at;
        while (s < end && (original[s] == ' ' || original[s] == '\t')) s++;
        size_t name_end = s;
        while (name_end < end && conf_key_char((unsigned char)original[name_end])) name_end++;
        int idx = -1;
        if (name_end > s && name_end < end && original[name_end] == '=')
            for (size_t i = 0; i < count; i++)
                if (strlen(changes[i].name) == name_end - s &&
                    !memcmp(changes[i].name, original + s, name_end - s)) { idx = (int)i; break; }
        if (idx < 0) {
            if (conf_buf_add(&out, original + at, line_end - at) < 0) goto fail;
        } else if (!done[idx]) {
            done[idx] = 1;
            if (changes[idx].value && append_assignment(&out, &changes[idx]) < 0) goto fail;
        }
        at = line_end;
    }
    if (out.len && out.data[out.len - 1] != '\n' && conf_buf_add(&out, "\n", 1) < 0) goto fail;
    for (size_t i = 0; i < count; i++)
        if (!done[i] && changes[i].value && append_assignment(&out, &changes[i]) < 0) goto fail;
    free(done);
    if (!exists && !out.len) {
        free(out.data);
        return 1; /* only removals from an absent file: nothing to create */
    }
    *replacement = out.data; *replacement_length = out.len;
    return 0;
fail:
    free(done); free(out.data); return -1;
}

static int batch_transform(const char *original, size_t length, int exists, char **replacement,
                           size_t *replacement_length, void *arg)
{
    const struct batch_arg *batch = arg;
    return conf_changes_apply(original, length, exists, batch->changes, batch->count, replacement,
                              replacement_length);
}

int conf_update(const char *path, const struct conf_change *changes, size_t count)
{
    if (count && !changes) { errno = EINVAL; return -1; }
    struct batch_arg arg = { changes, count };
    return conf_transaction(path, batch_transform, &arg);
}

int rc_update(const struct conf_change *changes, size_t count)
{
    return conf_update(RC_CONF, changes, count);
}

int conf_compare_update(const char *path, const char *expected, size_t expected_length,
                        const struct conf_change *changes, size_t count)
{
    if ((expected_length && !expected) || (count && !changes)) { errno = EINVAL; return -1; }
    struct batch_arg arg = { changes, count };
    return transaction_inner(path, expected, expected_length, expected ? 1 : 0, 0644, batch_transform, &arg);
}

struct exchange_arg { const char *data; size_t length; };
static int exchange_transform(const char *original, size_t length, int exists, char **replacement,
                              size_t *replacement_length, void *arg)
{
    (void)original; (void)length; (void)exists;
    struct exchange_arg *x = arg;
    *replacement = x->length ? malloc(x->length) : NULL;
    if (x->length && !*replacement) return -1;
    if (x->length) memcpy(*replacement, x->data, x->length);
    *replacement_length = x->length;
    return 0;
}

int conf_compare_exchange(const char *path, const char *expected, size_t expected_length,
                          const char *replacement, size_t replacement_length)
{
    if ((expected_length && !expected) || (replacement_length && !replacement)) { errno = EINVAL; return -1; }
    struct exchange_arg arg = { replacement, replacement_length };
    return transaction_inner(path, expected, expected_length, expected ? 1 : 0, 0644, exchange_transform, &arg);
}

/* Compatibility wrapper. It now has the shared lock and durable publish. */
int conf_set(const char *path, const char *name, const char *value)
{
    struct conf_change change = { name, value };
    return conf_update(path, &change, 1);
}

int rc_set(const char *name, const char *value)
{
    return conf_set(RC_CONF, name, value);
}

int conf_kv_read(const char *path, void (*fn)(const char *key, const char *value, void *arg), void *arg)
{
    if (!path || !fn) { errno = EINVAL; return -1; }
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq || eq == line) continue;
        *eq++ = '\0';
        fn(line, eq, arg);
    }
    int rc = ferror(f) ? -1 : 0, saved = errno;
    free(line);
    if (fclose(f) < 0 && rc == 0) return -1;
    errno = saved;
    return rc;
}

struct kv_change { const char *key, *value; };

static int change_kv_line(const char *original, size_t length, int exists,
                          char **replacement, size_t *replacement_length, void *arg)
{
    const struct kv_change *change = arg;
    if (!exists && !change->value) return 1;
    FILE *out = open_memstream(replacement, replacement_length);
    if (!out) return -1;
    size_t klen = strlen(change->key), at = 0;
    int ok = 1, newline = 1, matched = 0;
    while (at < length) {
        size_t end = at, key = at;
        while (end < length && original[end] != '\n') end++;
        if (end < length) end++;
        while (key < end && (original[key] == ' ' || original[key] == '\t')) key++;
        if (end - key > klen && !memcmp(original + key, change->key, klen) && original[key + klen] == '=') {
            if (!matched && change->value) {
                if (fprintf(out, "%s=%s\n", change->key, change->value) < 0) ok = 0;
                newline = 1;
            }
            matched = 1;
        } else {
            if (fwrite(original + at, 1, end - at, out) != end - at) ok = 0;
            newline = original[end - 1] == '\n';
        }
        at = end;
    }
    if (!matched && change->value && ((!newline && fputc('\n', out) == EOF) ||
        fprintf(out, "%s=%s\n", change->key, change->value) < 0)) ok = 0;
    if (fclose(out) != 0) ok = 0;
    if (ok && exists && *replacement_length == length && (!length || !memcmp(original, *replacement, length))) return 1;
    return ok ? 0 : -1;
}

int conf_kv_set(const char *path, const char *key, const char *value)
{
    if (!path || !key || !key[0] || strpbrk(key, "=\r\n") || (value && strpbrk(value, "\r\n"))) {
        errno = EINVAL;
        return -1;
    }
    struct kv_change change = { key, value };
    return conf_transaction(path, change_kv_line, &change);
}

static int aur_valid_name(const char *s)
{
    if (!s || !s[0] || s[0] == '-' || s[0] == '.') return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (!ascii_alnum(*p) && !strchr("@._+-", *p)) return 0;
    return 1;
}

static struct aur_prov_need *aur_prov_find_or_add(struct aur_prov_list *list,
                                                  const char *cap, const char *spec, const char *previous)
{
    if (!list || !aur_valid_name(cap)) return NULL;
    int created;
    struct aur_prov_need *p = base_named_slot(list->items, &list->count, AUR_PROV_MAX, sizeof *p,
            offsetof(struct aur_prov_need, cap), sizeof p->cap, cap, 1, &created);
    if (p && (created || (spec && *spec))) base_copy_z(p->spec, sizeof p->spec, spec && *spec ? spec : cap);
    if (p && previous && *previous) base_copy_z(p->previous, sizeof p->previous, previous);
    return p;
}

static void aur_prov_on_kv(const char *key, const char *value, void *arg)
{
    struct aur_prov_list *list = arg;
    if (!key[0] || !value[0]) return;
    struct aur_prov_need *p = base_named_slot(list->items, &list->count, AUR_PROV_MAX, sizeof *p,
            offsetof(struct aur_prov_need, cap), sizeof p->cap, key, 0, NULL);
    for (int k = 0; p && k < p->nopts; k++)
        if (!strcmp(p->opts[k].name, value)) { base_copy_z(p->chosen, sizeof p->chosen, value); break; }
}

int aur_prov_feed(struct aur_prov_list *list, const char *line)
{
    if (!list || !line) return 0;
    if (strncmp(line, "AUR provider to choose: ", 24) == 0) {
        char need_cap[64], spec[128], prev[64], more;
        int got = sscanf(line + 24, "%63s %127s %63s %c", need_cap, spec, prev, &more);
        if (got == 2 || got == 3)
            aur_prov_find_or_add(list, need_cap, spec, got == 3 && aur_valid_name(prev) ? prev : NULL);
        return 1;
    }
    if (strncmp(line, "AUR provider option: ", 21) == 0) {
        char buf[1024], *fields[6];
        base_copy_z(buf, sizeof buf, line + 21);
        int nf = base_split_tsv(buf, fields, 6);
        if (nf < 5 || !aur_valid_name(fields[1])) return 1;
        struct aur_prov_need *p = aur_prov_find_or_add(list, fields[0], NULL, NULL);
        if (!p || p->nopts >= AUR_PROV_OPTS_MAX) return 1;
        for (int k = 0; k < p->nopts; k++)
            if (strcmp(p->opts[k].name, fields[1]) == 0) return 1;
        struct aur_prov_opt *o = &p->opts[p->nopts++];
        memset(o, 0, sizeof *o);
        base_copy_z(o->name, sizeof o->name, fields[1]);
        base_copy_z(o->version, sizeof o->version, fields[2]);
        o->votes = atoi(fields[3]);
        o->out_of_date = atoi(fields[4]) != 0;
        if (nf >= 6) base_copy_z(o->desc, sizeof o->desc, fields[5]);
        return 1;
    }
    return 0;
}

int aur_prov_refresh(struct aur_prov_list *list, const char *path)
{
    if (!list || list->count <= 0) return 0;
    char prev[AUR_PROV_MAX][64];
    for (int i = 0; i < list->count; i++) {
        base_copy_z(prev[i], sizeof prev[i], list->items[i].chosen);
        list->items[i].chosen[0] = '\0';
    }
    if (path && path[0]) conf_kv_read(path, aur_prov_on_kv, list);
    int changed = 0;
    for (int i = 0; i < list->count; i++) changed |= strcmp(prev[i], list->items[i].chosen) != 0;
    return changed;
}

int aur_prov_finalize(struct aur_prov_list *list, const char *path)
{
    if (!list) return 0;
    int kept = 0;
    for (int i = 0; i < list->count; i++) {
        if (list->items[i].nopts > 0) {
            if (kept != i) list->items[kept] = list->items[i];
            kept++;
        }
    }
    list->count = kept;
    if (kept > 0) aur_prov_refresh(list, path);
    return kept;
}

int aur_prov_unresolved(const struct aur_prov_list *list)
{
    if (!list) return 0;
    int n = 0;
    for (int i = 0; i < list->count; i++) n += !list->items[i].chosen[0];
    return n;
}

void aur_prov_format_opt(const struct aur_prov_opt *opt, const char *ood_tag, char *out, size_t size)
{
    if (!out || !size) return;
    if (!opt) { out[0] = '\0'; return; }
    snprintf(out, size, "%-28.28s %-18.18s %5d %s %.120s",
             opt->name, opt->version, opt->votes, ood_tag ? ood_tag : "", opt->desc);
}

void aur_prov_names(const struct aur_prov_need *need, char *out, size_t size)
{
    if (!out || !size) return;
    out[0] = '\0';
    if (!need) return;
    size_t len = 0;
    for (int k = 0; k < need->nopts && len + 4 < size; k++)
        len += (size_t)snprintf(out + len, size - len, "%s%s", k ? ", " : "", need->opts[k].name);
}

void aur_prov_command(const struct aur_prov_list *list, const char *tool, char *out, size_t size)
{
    const char *cap = "CAPABILITY";
    for (int i = 0; list && i < list->count; i++)
        if (!list->items[i].chosen[0]) { cap = list->items[i].cap; break; }
    snprintf(out, size, "%s --set-provider %s PACKAGE", tool, cap);
}

int aur_key_feed(struct aur_key **keys, int *count, int *capacity, const char *line)
{
    static const char prefix[] = "Source key to trust: ";
    if (strncmp(line, prefix, sizeof prefix - 1)) return 0;
    struct aur_key key = {0};
    char more;
    uint8_t decoded[32];
    if (sscanf(line + sizeof prefix - 1, "%63s%*[ \t]%64s %c", key.name, key.fpr, &more) != 2 ||
        !aur_valid_name(key.name)) return 0;
    size_t len = strlen(key.fpr);
    if ((len != 40 && len != 64) || base_hex_decode(key.fpr, decoded, len / 2) < 0) return 0;
    for (size_t i = 0; i < len; i++) key.fpr[i] = (char)toupper((unsigned char)key.fpr[i]);
    for (int i = 0; i < *count; i++)
        if (!strcmp((*keys)[i].name, key.name) && !strcmp((*keys)[i].fpr, key.fpr)) return 0;
    if (*count == *capacity) {
        if (*capacity > INT_MAX / 2 || (size_t)*capacity > SIZE_MAX / 2 / sizeof **keys) {
            errno = EOVERFLOW;
            return -1;
        }
        int next = *capacity ? *capacity * 2 : 32;
        struct aur_key *grown = realloc(*keys, (size_t)next * sizeof *grown);
        if (!grown) return -1;
        *keys = grown;
        *capacity = next;
    }
    (*keys)[(*count)++] = key;
    return 1;
}

int aur_key_command(const struct aur_key *keys, int count, const char *tool, int sorted, char **command)
{
    *command = NULL;
    int first = 0;
    while (first < count && keys[first].trusted) first++;
    if (first >= count) return 0;
    const char **fprs = calloc((size_t)(count - first), sizeof *fprs);
    if (!fprs) return -1;
    int n = 0;
    for (int i = first; i < count; i++) {
        if (keys[i].trusted) continue;
        int k = 0, cmp = 0;
        for (; k < n; k++) {
            cmp = strcmp(keys[i].fpr, fprs[k]);
            if (!cmp || (sorted && cmp < 0)) break;
        }
        if (k < n && !cmp) continue;
        if (k < n) memmove(fprs + k + 1, fprs + k, (size_t)(n - k) * sizeof *fprs);
        fprs[k] = keys[i].fpr;
        n++;
    }
    size_t size;
    FILE *out = open_memstream(command, &size);
    int ok = 0;
    if (out) {
        ok = fprintf(out, "%s --trust-key", tool) >= 0;
        for (int i = 0; ok && i < n; i++) ok = fprintf(out, " %s", fprs[i]) >= 0;
        int error = errno;
        if (fclose(out) != 0 && ok) { error = errno; ok = 0; }
        if (!ok) errno = error;
    }
    free(fprs);
    if (!ok) { free(*command); *command = NULL; return -1; }
    return 1;
}

int base_tablet_state(const char *path, int *capable, int *on)
{
    int cap = 0, tab = 0;
    struct conf_field fields[] = {
        { "capable", &cap, CONF_FIELD_BOOL, 0 },
        { "tablet", &tab, CONF_FIELD_BOOL, 0 },
    };
    int ok = conf_read_fields(path ? path : TABLET_STATE, fields, 2) == 0;
    if (capable) *capable = ok && fields[0].found && cap;
    if (on) *on = ok && fields[1].found && tab;
    return ok ? 0 : -1;
}
