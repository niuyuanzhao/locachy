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
#include <sys/fsuid.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "config.h"
#include "file-io.h"

int conf_valid_key(const char *name)
{
    if (!name || !*name) return 0;
    for (; *name; name++) if (!isalnum((unsigned char)*name) && *name != '_') return 0;
    return 1;
}

static int conf_parse(FILE *f, const char *file, int raw,
                      void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    if (!f) return -1;
    char fixed[CONF_LINE_MAX], *heap = NULL;
    size_t cap = 0;
    for (;;) {
        char *line = fixed;
        if (raw) {
            ssize_t n = getline(&heap, &cap, f);
            if (n < 0) break;
            while (n > 0 && (heap[n - 1] == '\n' || heap[n - 1] == '\r')) heap[--n] = '\0';
            char *eq = strchr(heap, '=');
            if (heap[0] != '#' && eq && eq != heap) { *eq = '\0'; fn(heap, eq + 1, arg); }
            continue;
        }
        if (!fgets(fixed, sizeof fixed, f)) break;
        if (!strchr(line, '\n') && !feof(f)) {
            say("%s: a line is longer than %d bytes; left out", file, CONF_LINE_MAX - 1);
            int c;
            while ((c = getc(f)) != '\n' && c != EOF) { }
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';
        char *s = line + strspn(line, " \t"), *name = s;
        if (!*s || *s == '#') continue;
        while (isalnum((unsigned char)*s) || *s == '_') s++;
        if (s == name || *s != '=') {
            say("%s: cannot read \"%s\"", file, line);
            continue;
        }
        *s = '\0';
        char *value = conf_assignment_value(s + 1);
        if (!value) {
            say("%s: cannot read the value of %s", file, name);
            continue;
        }
        fn(name, value, arg);
    }
    int rc = ferror(f) ? -1 : 0, saved = errno;
    free(heap);
    if (fclose(f) < 0 && rc == 0) return -1;
    errno = saved;
    return rc;
}

int conf_read(const char *path, void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    if (!path || !fn) { errno = EINVAL; return -1; }
    return conf_parse(fopen(path, "re"), base_path_name(path), 0, fn, arg);
}

int conf_kv_read(const char *path, void (*fn)(const char *key, const char *value, void *arg), void *arg)
{
    if (!path || !fn) { errno = EINVAL; return -1; }
    return conf_parse(fopen(path, "re"), path, 1, fn, arg);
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

/* What a machine profile says about itself (description, brand, arch, board,
 * machine), not a setting it lends rc.conf; locachy_config.py's PROFILE_ONLY. */
static void forward_machine_kv(const char *name, const char *value, void *arg)
{
    struct machine_pass *mp = arg;
    if (strcmp(name, "description") && strcmp(name, "brand") && strcmp(name, "arch") && strcmp(name, "board") &&
        strcmp(name, "machine"))
        mp->fn(name, value, mp->arg);
}

struct rc_kv { char *name, *value; };
struct rc_snapshot {
    struct rc_kv *items;
    size_t count, profile_start;
    int cap, error;
    struct stat rc_st, mach_st;
    char mach_path[256];
};

static struct rc_snapshot rc_cache;
static int rc_cache_valid, rc_cache_readers;

static void rc_snapshot_clear(struct rc_snapshot *s)
{
    for (size_t i = 0; i < s->count; i++) free(s->items[i].name);
    free(s->items);
    *s = (struct rc_snapshot){ 0 };
}

static void rc_cache_invalidate(void)
{
    rc_cache_valid = 0;
    if (!rc_cache_readers) rc_snapshot_clear(&rc_cache);
}

static void rc_list_append(const char *name, const char *value, void *arg)
{
    struct rc_snapshot *s = arg;
    if (s->error) return;
    size_t key_len = strlen(name) + 1, value_len = strlen(value) + 1;
    char *key = base_grow(&s->items, &s->cap, s->count + 1, sizeof *s->items) ?
                malloc(key_len + value_len) : NULL;
    if (!key) { s->error = errno; return; }
    memcpy(key, name, key_len);
    memcpy(key + key_len, value, value_len);
    s->items[s->count++] = (struct rc_kv){ key, key + key_len };
}

int rc_read(void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    const unsigned stamp = BASE_STAT_SIZE | BASE_STAT_MTIME;
    struct rc_snapshot next = { 0 }, *s = &rc_cache;
    if (stat(RC_CONF, &next.rc_st) < 0) { rc_cache_invalidate(); return -1; }
    if (rc_cache_valid && base_stat_matches(&next.rc_st, &s->rc_st, stamp)) {
        struct stat current;
        if (!s->mach_path[0]) goto replay;
        int present = stat(s->mach_path, &current) == 0;
        if (present ? s->mach_st.st_mode && base_stat_matches(&s->mach_st, &current, stamp) : !s->mach_st.st_mode)
            goto replay;
    }
    rc_cache_invalidate();
    if (conf_read(RC_CONF, rc_list_append, &next) < 0) goto failed;
    char machine[64] = "";
    struct conf_field field = { "machine", machine, sizeof machine, 0 };
    if (next.error) {
        if (conf_read_fields(RC_CONF, &field, 1) < 0) goto failed;
    } else for (size_t i = 0; i < next.count; i++) {
        if (!strcmp(next.items[i].name, "machine")) base_copy_z(machine, sizeof machine, next.items[i].value);
    }
    next.profile_start = next.count;
    if (machine[0] && !base_valid_app_name(machine, 1))
        say("rc.conf: machine=\"%s\" is not a profile name; no profile read", machine);
    else if (machine[0]) snprintf(next.mach_path, sizeof next.mach_path, "%s/%s.conf", MACHINES_DIR, machine);
    if (next.mach_path[0] && stat(next.mach_path, &next.mach_st) == 0) {
        struct machine_pass mp = { rc_list_append, &next };
        if (conf_read(next.mach_path, forward_machine_kv, &mp) < 0) next.mach_st.st_mode = 0;
    }
    if (next.error) {
        /* Keep configuration available on allocation failure, but do not
         * replay or cache a partial allocation. */
        struct machine_pass mp = { fn, arg };
        if (next.mach_path[0] && stat(next.mach_path, &next.mach_st) == 0)
            conf_read(next.mach_path, forward_machine_kv, &mp);
        int rc = conf_read(RC_CONF, fn, arg);
        rc_snapshot_clear(&next);
        return rc;
    }
    s = &next;
    if (!rc_cache_readers) {
        rc_cache = next;
        rc_cache_valid = 1;
        s = &rc_cache;
    }
replay:
    if (s == &rc_cache) rc_cache_readers++;
    for (size_t i = s->profile_start; i < s->count; i++) fn(s->items[i].name, s->items[i].value, arg);
    for (size_t i = 0; i < s->profile_start; i++) fn(s->items[i].name, s->items[i].value, arg);
    if (s == &next) rc_snapshot_clear(&next);
    else if (!--rc_cache_readers && !rc_cache_valid) rc_cache_invalidate();
    return 0;
failed:
    rc_snapshot_clear(&next);
    return -1;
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

struct conf_fields { struct conf_field *fields; size_t count; int trim; };

static void take_field(const char *name, const char *value, void *arg)
{
    struct conf_fields *d = arg;
    size_t len = strlen(value);
    if (d->trim) while (len && strchr(" \t\r", value[len - 1])) len--;
    for (size_t i = 0; i < d->count; i++) {
        struct conf_field *f = &d->fields[i];
        if (!f->name || strcmp(name, f->name)) continue;
        f->found = 1;
        if (!f->out) continue;
        if (f->size == CONF_FIELD_BOOL) *(int *)f->out = len == 1 && *value == '1';
        else if (f->size) {
            size_t n = len < f->size ? len : f->size - 1;
            memcpy(f->out, value, n);
            ((char *)f->out)[n] = '\0';
        }
    }
}

int rc_read_fields(struct conf_field *fields, size_t count)
{
    if (count && !fields) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
    struct conf_fields d = { .fields = fields, .count = count };
    return rc_read(take_field, &d);
}

int conf_read_fields(const char *path, struct conf_field *fields, size_t count)
{
    if (count && !fields) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
    struct conf_fields d = { .fields = fields, .count = count };
    return conf_read(path, take_field, &d);
}

int conf_kv_read_fields(const char *path, struct conf_field *fields, size_t count)
{
    if (count && !fields) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
    struct conf_fields d = { .fields = fields, .count = count, .trim = 1 };
    return conf_kv_read(path, take_field, &d);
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
        { "optional", out->optional, sizeof out->optional, 0 },
        { "microphone", &out->microphone, CONF_FIELD_BOOL, 0 },
        { "screencast", &out->screencast, CONF_FIELD_BOOL, 0 },
    };
    out->microphone = 1;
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
    if (count && !fields) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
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
    struct conf_fields d = { .fields = fields, .count = count };
    return conf_parse(fmemopen((void *)text, length, "r"), "configuration snapshot", 0, take_field, &d);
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

struct conf_bytes { const void *data; size_t length; };

static int transaction_inner(const char *path, mode_t mode, const struct conf_bytes *expected,
                             conf_transform transform, void *arg, struct conf_bytes output)
{
    if (!path || path[0] != '/') { errno = EINVAL; return -1; }
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1] || strlen(slash + 1) > NAME_MAX ||
        !strcmp(slash + 1, ".") || !strcmp(slash + 1, "..")) { errno = EINVAL; return -1; }
    char parent[PATH_MAX], dir[PATH_MAX], name[NAME_MAX + 1], real_path[PATH_MAX], lock_path[PATH_MAX];
    if (base_path_parent(path, parent, sizeof parent) < 0 || !realpath(parent, dir)) return -1;
    if (snprintf(name, sizeof name, "%s", slash + 1) >= (int)sizeof name ||
        snprintf(real_path, sizeof real_path, "%s/%s", dir, name) >= (int)sizeof real_path ||
        snprintf(lock_path, sizeof lock_path, "%s/%s.lock", dir, name) >= (int)sizeof lock_path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0) return -1;
    struct stat st;
    uid_t owner = (uid_t)setfsuid((uid_t)-1);
    int err = fstat(lock, &st) < 0 ? errno :
              (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != owner) ? EINVAL :
              (fchmod(lock, 0600) < 0 || flock(lock, LOCK_EX) < 0) ? errno : 0;
    if (err) { close(lock); errno = err; return -1; }

    char *original = NULL, *replacement = NULL;
    size_t length = 0;
    int exists = 0, result = -1;
    struct stat before = { 0 }, now;
    if (lstat(real_path, &before) < 0) {
        if (errno != ENOENT) goto done;
    } else if (!S_ISREG(before.st_mode)) {
        errno = EINVAL; goto done;
    } else {
        exists = 1;
        if (transform || expected) {
            int rfd = open(real_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (rfd < 0) goto done;
            struct stat opened;
            if (fstat(rfd, &opened) == 0) {
                if (!S_ISREG(opened.st_mode) || !base_stat_matches(&before, &opened, 0)) errno = ESTALE;
                else original = base_read_regular_alloc(rfd, &opened, CONF_TRANSACTION_LIMIT, &length);
            }
            base_close(rfd);
            if (!original) goto done;
            if (memchr(original, '\0', length)) { errno = EINVAL; goto done; }
        }
    }
    if (expected && (exists != (expected->data != NULL) ||
        (exists && (length != expected->length || memcmp(original, expected->data, length))))) {
        errno = ESTALE;
        goto done;
    }
    if (transform) {
        int action = transform(original ? original : "", length, exists, &replacement, &output.length, arg);
        if (action < 0) goto done;
        if (action == 1) { result = 0; goto done; }
        if (action != 0) { errno = EINVAL; goto done; }
        output.data = replacement;
    }
    if (output.length > CONF_TRANSACTION_LIMIT) { errno = EFBIG; goto done; }
    if ((output.length && !output.data) ||
        ((transform || expected) && output.length && memchr(output.data, '\0', output.length))) {
        errno = EINVAL;
        goto done;
    }
    if (!strcmp(path, RC_CONF)) rc_cache_invalidate();
    if (lstat(real_path, &now) < 0) {
        if (exists || errno != ENOENT) goto done;
    } else if (!exists || !base_stat_matches(&before, &now, BASE_STAT_CONTENT | BASE_STAT_MODE_OWNER)) {
        errno = ESTALE;
        goto done;
    }
    int dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dirfd < 0) goto done;
    char prefix[NAME_MAX + sizeof "..tmp."], tmp[sizeof prefix + 16];
    snprintf(prefix, sizeof prefix, ".%s.tmp.", name);
    int saved = 0, tfd = base_temp_open(dirfd, prefix, tmp, sizeof tmp, O_WRONLY, 0600);
    if (tfd < 0) { base_close(dirfd); goto done; }
    if (base_write_all(tfd, output.length ? output.data : "", output.length, 0) < 0) saved = errno;
    if (!saved && exists && fchown(tfd, before.st_uid, before.st_gid) < 0) saved = errno;
    if (!saved && fchmod(tfd, exists ? before.st_mode & 07777 : mode & 07777) < 0) saved = errno;
    if (!saved && fsync(tfd) < 0) saved = errno;
    if (close(tfd) < 0 && !saved) saved = errno;
    if (!saved) {
        if (fstatat(dirfd, name, &now, AT_SYMLINK_NOFOLLOW) < 0) {
            if (exists || errno != ENOENT) saved = ESTALE;
        } else if (!exists || !base_stat_matches(&before, &now, BASE_STAT_CONTENT | BASE_STAT_MODE_OWNER)) saved = ESTALE;
    }
    if (!saved && renameat(dirfd, tmp, dirfd, name) < 0) saved = errno;
    if (!saved && fsync(dirfd) < 0) saved = errno;
    if (saved) unlinkat(dirfd, tmp, 0);
    close(dirfd);
    if (saved) { errno = saved; goto done; }
    result = 0;
done: {
        int saved_err = errno;
        free(original);
        free(replacement);
        flock(lock, LOCK_UN);
        close(lock);
        errno = saved_err;
        return result;
    }
}

int conf_transaction_mode(const char *path, mode_t mode, conf_transform transform, void *arg)
{
    if (!transform) { errno = EINVAL; return -1; }
    return transaction_inner(path, mode, NULL, transform, arg, (struct conf_bytes){0});
}

int conf_transaction(const char *path, conf_transform transform, void *arg)
{
    return conf_transaction_mode(path, 0644, transform, arg);
}

int conf_write_atomic(const char *path, const void *data, size_t length, mode_t create_mode)
{
    if (length && !data) { errno = EINVAL; return -1; }
    return transaction_inner(path, create_mode, NULL, NULL, NULL, (struct conf_bytes){ data, length });
}

struct batch_arg { const struct conf_change *changes; size_t count; int raw; };

static int changes_apply(const char *original, size_t length, int exists, const struct conf_change *changes,
                         size_t count, int raw, char **replacement, size_t *replacement_length)
{
    struct conf_buf out = { 0 };
    unsigned char single = 0, *done = count <= 1 ? &single : calloc(count, 1);
    if (!done) return -1;
    for (size_t at = 0; at < length;) {
        const char *line = original + at, *end = memchr(line, '\n', length - at);
        size_t len = end ? (size_t)(end - line) : length - at;
        size_t span = len + (end != NULL), start = 0;
        while (start < len && (line[start] == ' ' || line[start] == '\t')) start++;
        const char *eq = memchr(line + start, '=', len - start);
        size_t i = 0, key_len = eq ? (size_t)(eq - (line + start)) : 0;
        for (; key_len && i < count; i++)
            if (strlen(changes[i].name) == key_len && !memcmp(changes[i].name, line + start, key_len)) break;
        if (!key_len || i == count) {
            if (conf_buf_add(&out, line, span) < 0) goto fail;
        } else if (!done[i]) {
            done[i] = 1;
            if (changes[i].value && (conf_buf_add(&out, changes[i].name, strlen(changes[i].name)) < 0 ||
                conf_buf_add(&out, raw ? "=" : "=\"", raw ? 1 : 2) < 0 ||
                conf_buf_add(&out, changes[i].value, strlen(changes[i].value)) < 0 ||
                conf_buf_add(&out, raw ? "\n" : "\"\n", raw ? 1 : 2) < 0)) goto fail;
        }
        at += span;
    }
    /* Shell assignments always end with a newline; raw updates add one only
     * before an appended value, and leave unchanged files alone. */
    for (size_t i = 0; i < count; i++) {
        if (done[i] || !changes[i].value) continue;
        if ((out.len && out.data[out.len - 1] != '\n' && conf_buf_add(&out, "\n", 1) < 0) ||
            conf_buf_add(&out, changes[i].name, strlen(changes[i].name)) < 0 ||
            conf_buf_add(&out, raw ? "=" : "=\"", raw ? 1 : 2) < 0 ||
            conf_buf_add(&out, changes[i].value, strlen(changes[i].value)) < 0 ||
            conf_buf_add(&out, raw ? "\n" : "\"\n", raw ? 1 : 2) < 0) goto fail;
    }
    if (!raw && out.len && out.data[out.len - 1] != '\n' && conf_buf_add(&out, "\n", 1) < 0) goto fail;
    if (done != &single) free(done);
    if ((!exists && !out.len) ||
        (raw && exists && out.len == length && (!length || !memcmp(original, out.data, length)))) {
        free(out.data);
        return 1;
    }
    *replacement = out.data; *replacement_length = out.len;
    return 0;
fail:
    if (done != &single) free(done);
    free(out.data);
    return -1;
}

int conf_changes_apply(const char *original, size_t length, int exists, const struct conf_change *changes,
                       size_t count, char **replacement, size_t *replacement_length)
{
    if (count && !changes) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < count; i++) {
        if (!conf_valid_key(changes[i].name) || (changes[i].value && strpbrk(changes[i].value, "\"\r\n"))) {
            errno = EINVAL; return -1;
        }
        for (size_t j = 0; j < i; j++)
            if (!strcmp(changes[i].name, changes[j].name)) { errno = EINVAL; return -1; }
    }
    return changes_apply(original, length, exists, changes, count, 0, replacement, replacement_length);
}

static int batch_transform(const char *original, size_t length, int exists, char **replacement,
                           size_t *replacement_length, void *arg)
{
    const struct batch_arg *batch = arg;
    if (batch->raw)
        return changes_apply(original, length, exists, batch->changes, batch->count, 1, replacement, replacement_length);
    return conf_changes_apply(original, length, exists, batch->changes, batch->count, replacement,
                              replacement_length);
}

int conf_update(const char *path, const struct conf_change *changes, size_t count)
{
    if (count && !changes) { errno = EINVAL; return -1; }
    struct batch_arg arg = { changes, count, 0 };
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
    struct batch_arg arg = { changes, count, 0 };
    return transaction_inner(path, 0644, &(struct conf_bytes){ expected, expected_length },
                             batch_transform, &arg, (struct conf_bytes){0});
}

int conf_compare_exchange(const char *path, const char *expected, size_t expected_length,
                          const char *replacement, size_t replacement_length)
{
    if ((expected_length && !expected) || (replacement_length && !replacement)) { errno = EINVAL; return -1; }
    return transaction_inner(path, 0644, &(struct conf_bytes){ expected, expected_length },
                             NULL, NULL, (struct conf_bytes){ replacement, replacement_length });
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

int conf_kv_set(const char *path, const char *key, const char *value)
{
    if (!path || !key || !key[0] || strpbrk(key, "=\r\n") || (value && strpbrk(value, "\r\n"))) {
        errno = EINVAL;
        return -1;
    }
    struct conf_change change = { key, value };
    struct batch_arg arg = { &change, 1, 1 };
    return conf_transaction(path, batch_transform, &arg);
}

static int aur_valid_name(const char *s)
{
    if (!s || !s[0] || s[0] == '-' || s[0] == '.') return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (!isalnum(*p) && !strchr("@._+-", *p)) return 0;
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

static int aur_key_parse(const char *line, struct aur_key *key)
{
    char more;
    uint8_t decoded[32];
    if (sscanf(line, "%63s%*[ \t]%64s %c", key->name, key->fpr, &more) != 2 || !aur_valid_name(key->name)) return 0;
    size_t len = strlen(key->fpr);
    if ((len != 40 && len != 64) || base_hex_decode(key->fpr, decoded, len / 2) < 0) return 0;
    for (size_t i = 0; i < len; i++) key->fpr[i] = (char)toupper((unsigned char)key->fpr[i]);
    return 1;
}

int aur_key_feed(struct aur_key **keys, int *count, int *capacity, const char *line)
{
    static const char prefix[] = "Source key to trust: ";
    struct aur_key key = {0};
    if (strncmp(line, prefix, sizeof prefix - 1) || !aur_key_parse(line + sizeof prefix - 1, &key)) return 0;
    for (int i = 0; i < *count; i++)
        if (!strcmp((*keys)[i].name, key.name) && !strcmp((*keys)[i].fpr, key.fpr)) return 0;
    if (!base_grow(keys, capacity, (size_t)*count + 1, sizeof **keys)) return -1;
    (*keys)[(*count)++] = key;
    return 1;
}

int aur_keys_refresh_untrusted(struct aur_key *keys, int count, const char *path)
{
    if (count <= 0) return 0;
    unsigned char *pending = calloc((size_t)count, 1);
    FILE *f = pending && path ? fopen(path, "re") : NULL;
    char *line = NULL;
    size_t cap = 0;
    /* Read through EOF: an incomplete or malformed snapshot cannot establish trust. */
    int valid = 1;
    for (ssize_t n; f && (n = getline(&line, &cap, f)) >= 0;) {
        if (memchr(line, '\0', (size_t)n)) { valid = 0; break; }
        if (strspn(line, " \t\r\n") == (size_t)n) continue;
        struct aur_key key;
        if (!aur_key_parse(line, &key)) { valid = 0; break; }
        for (int i = 0; i < count; i++) pending[i] |= !strcmp(key.fpr, keys[i].fpr);
    }
    int ok = valid && f && feof(f) && !ferror(f), changed = 0;
    if (f && fclose(f) < 0) ok = 0;
    for (int i = 0; i < count; i++) {
        int trusted = ok && !pending[i];
        changed |= keys[i].trusted != trusted;
        keys[i].trusted = trusted;
    }
    free(line);
    free(pending);
    return changed;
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
