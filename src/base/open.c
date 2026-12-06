/*
 * Opening files and addresses: which container opens what (base.h).
 *
 * A target is an absolute path or a URL. Its type is a MIME type,
 * inode/directory for a folder, or x-scheme-handler/SCHEME for a URL.
 * The containers that can open a type are those whose installed .desktop
 * files list it, or its major type with a * (image/ then *), in MimeType.
 * OPEN_RULES holds the user's choices, TYPE=CONTAINER or TYPE=ask, a line
 * per type (a major type with * too); settings and the choosers write it.
 *
 * Only files in the shared user directories (rc.conf's user_dirs, in the
 * home of the user, uid 1000) are in every container, at the same path.
 *
 * Types are found and related as GIO does it (glib's content types, over
 * shared-mime-info's database): a file's type from its name, else its first
 * bytes; a type opened by what opens a type it is a kind of.
 *
 * Builds with GIO only (CONFIG_GIO, glibc's base library): the musl build
 * for process 1 and the static binaries, which open nothing, has none of it.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#ifdef CONFIG_GIO
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <gio/gio.h>
#include <limits.h>

#include "base.h"
#include "config.h"
#include "file-io.h"
#include "session.h"

#ifndef OPEN_CONTAINERS
#define OPEN_CONTAINERS "/var/lib/locachy/containers" /* their state: locachy-app's CONT_BASE */
#endif

void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize)
{
    struct passwd *pw = getpwuid(1000);
    char list[256] = "Documents Downloads Music Pictures Videos";
    struct conf_field f = { "user_dirs", list, sizeof list, 0 };
    snprintf(home, hsize, "%s", pw && pw->pw_dir ? pw->pw_dir : "");
    rc_read_fields(&f, 1);
    snprintf(dirs, dsize, "%s Drives", list); /* USB drives (drives.c), shared too */
}

int open_shared(const char *path, char *why, size_t size)
{
    char home[256], dirs[256], list[256], real[4096];
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    snprintf(list, sizeof list, "%s", dirs);
    if (!home[0] || realpath(path, real) == NULL) {
        snprintf(why, size, "%s does not exist", path);
        return 0;
    }
    size_t hlen = strlen(home);
    if (strncmp(real, home, hlen) == 0 && real[hlen] == '/') {
        const char *rest = real + hlen + 1;
        for (char *d = strtok(dirs, " "); d; d = strtok(NULL, " ")) {
            size_t dlen = strlen(d);
            if (strncmp(rest, d, dlen) == 0 && (rest[dlen] == '/' || rest[dlen] == '\0')) {
                return 1;
            }
        }
    }
    snprintf(why, size, "%s is not in a shared folder of %s (%s)", path,
             home[0] ? home : "the user", list);
    return 0;
}

int open_normalize(const char *target, char *out, size_t size)
{
    int r = -1;
    if (strncmp(target, "file://", 7) == 0) {
        const char *s = target + 7;
        if (strncmp(s, "localhost/", 10) == 0) s += 9;
        if (*s == '/') r = base_percent_path_decode(s, out, size);
    } else if (target[0] == '/' || isalpha((unsigned char)target[0])) {
        base_copy_z(out, size, target);
        r = 0;
    }
    return r == 0 && !strpbrk(out, "\r\n") ? 0 : -1;
}

struct dir_stamp {
    int exists;
    dev_t dev;
    ino_t ino;
    time_t mtime_sec;
    long mtime_nsec;
    time_t ctime_sec;
    long ctime_nsec;
};

static struct dir_stamp make_stamp(const struct stat *st)
{
    return (struct dir_stamp){ 1, st->st_dev, st->st_ino,
        st->st_mtim.tv_sec, st->st_mtim.tv_nsec, st->st_ctim.tv_sec, st->st_ctim.tv_nsec };
}

static struct dir_stamp read_stamp(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? make_stamp(&st) : (struct dir_stamp){ 0 };
}

static int stamp_same(const struct dir_stamp *a, const struct dir_stamp *b)
{
    if (a->exists != b->exists) return 0;
    if (!a->exists) return 1;
    return a->dev == b->dev && a->ino == b->ino &&
           a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec &&
           a->ctime_sec == b->ctime_sec && a->ctime_nsec == b->ctime_nsec;
}

/* A stamp taken within the last two seconds cannot show a later change made in
 * the same clock tick (file times move in jiffies), so it keeps no answer. */
static int stamp_racy(const struct dir_stamp *s)
{
    time_t now = time(NULL);
    return s->exists && (s->mtime_sec >= now - 2 || s->ctime_sec >= now - 2);
}

/* Cached mount table for slow-mount detection, refreshed at most every 5 s or
 * when /proc/self/mounts signals a mount-table change via POLLERR/POLLPRI. */
static struct {
    struct base_mounts *mounts;
    double loaded_at;
    int loaded;
    int watch_fd;
} mount_cache = { .watch_fd = -1 };

static int mount_table_changed(void)
{
    if (mount_cache.watch_fd < 0) {
        mount_cache.watch_fd = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
        return 0;
    }
    struct pollfd p = { .fd = mount_cache.watch_fd, .events = POLLPRI | POLLERR };
    return poll(&p, 1, 0) > 0 && (p.revents & (POLLPRI | POLLERR)) != 0;
}

static void mount_cache_refresh(double now)
{
    if (mount_cache.watch_fd >= 0) {
        /* Linux /proc/self/mounts POLLPRI|POLLERR stays latched until rewound/reopened. */
        close(mount_cache.watch_fd);
    }
    mount_cache.watch_fd = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
    base_mount_free(mount_cache.mounts);
    mount_cache.mounts = base_mount_load(NULL);
    if (!mount_cache.mounts) say("open: cannot read mount table; not sniffing files: %s", strerror(errno));
    mount_cache.loaded = 1;
    mount_cache.loaded_at = now;
}

static int path_is_slow_mount(const char *path)
{
    double now = base_monotonic();
    if (!mount_cache.loaded || now - mount_cache.loaded_at >= 5.0 || mount_table_changed()) {
        mount_cache_refresh(now);
    }
    if (!mount_cache.mounts) return 1;
    struct base_mount_entry entry;
    /* Avoid resolving a path already known to be on a slow mount. */
    if (base_mount_query(mount_cache.mounts, path, &entry) == 1) {
        enum base_mount_kind kind = base_mount_kind(&entry);
        if (kind == BASE_MOUNT_FUSE || kind == BASE_MOUNT_NETWORK || kind == BASE_MOUNT_AUTOMOUNT) return 1;
    }
    char resolved[PATH_MAX];
    if (base_mount_query(mount_cache.mounts, realpath(path, resolved) ? resolved : path, &entry) != 1)
        return 1;
    enum base_mount_kind kind = base_mount_kind(&entry);
    return kind == BASE_MOUNT_FUSE || kind == BASE_MOUNT_NETWORK || kind == BASE_MOUNT_AUTOMOUNT;
}

/* The type GIO gives a local file (g_file_query_info's content type): its
 * name's, by the globs, unless that is none or more than one; then its first
 * bytes', by the magic (shared-mime-info's "Recommended checking order"). */
static int file_type(const char *path, const struct stat *st, char *type, size_t size)
{
    const char *kind = S_ISDIR(st->st_mode) ? "inode/directory" : S_ISFIFO(st->st_mode) ? "inode/fifo" :
                       S_ISCHR(st->st_mode) ? "inode/chardevice" : S_ISBLK(st->st_mode) ? "inode/blockdevice" :
                       S_ISSOCK(st->st_mode) ? "inode/socket" : NULL;
    if (kind) {
        snprintf(type, size, "%s", kind);
        return 0;
    }
    /* Fast path: check filename globs first. When GIO is certain (the vast
     * majority of files with extensions), skip mount checks and content reads. */
    gboolean uncertain = TRUE;
    gchar *guess = g_content_type_guess(path, NULL, 0, &uncertain);
    if (!uncertain && guess && strchr(guess, '/')) {
        int ok = snprintf(type, size, "%s", guess) < (int)size;
        g_free(guess);
        return ok ? 0 : -1;
    }
    g_free(guess);
    /* As KIO's slow mounts: drawing a type must not download every cloud
     * file. Match the actual enclosing mount, not a folder named Drives. */
    int slow = path_is_slow_mount(path);
    guchar data[4096]; /* GIO's sniffing length for local files */
    int fd = slow ? -1 : open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    ssize_t n = fd >= 0 ? read(fd, data, sizeof data) : -1;
    if (fd >= 0) {
        close(fd);
    }
    guess = g_content_type_guess(path, data, n > 0 ? (gsize)n : 0, NULL);
    int ok = guess && strchr(guess, '/') && snprintf(type, size, "%s", guess) < (int)size;
    g_free(guess);
    return ok ? 0 : -1;
}

int open_type(const char *target, char *type, size_t size)
{
    struct stat st;
    if (url_has_scheme(target)) {
        snprintf(type, size, "x-scheme-handler/%.*s", (int)strcspn(target, ":"), target);
        for (char *p = type; *p; p++) {
            *p = (char)tolower((unsigned char)*p);
        }
        return 0;
    }
    if (target[0] != '/' || stat(target, &st) != 0) {
        return -1;
    }
    return file_type(target, &st, type, size);
}

/* Does the MimeType line (a;b;c;) list type, a type it is a kind of (GIO's
 * g_content_type_is_a: aliases, subclasses, a major type with a star), or a
 * URL's scheme? */
static int lists(char *const *entries, const char *type)
{
    int scheme = strncmp(type, "x-scheme-handler/", 17) == 0;
    for (; entries && *entries; entries++)
        if (**entries && (scheme ? !strcmp(*entries, type) : g_content_type_is_a(type, *entries))) return 1;
    return 0;
}

static void program_conf(const char *name, struct base_container_conf *c)
{
    char path[256];
    memset(c, 0, sizeof *c);
    snprintf(path, sizeof path, CONTAINERS_CONF "/%s.conf", name);
    base_container_conf_read(path, c);
}

int open_host(const char *name)
{
    struct base_container_conf c;
    if (!base_valid_app_name(name, 0)) {
        return 0;
    }
    program_conf(name, &c);
    return c.host;
}

int open_vm(const char *name)
{
    struct base_container_conf c;
    if (!base_valid_app_name(name, 0)) {
        return 0;
    }
    program_conf(name, &c);
    return c.vm;
}

/* A framebuffer program's name without "program:", or NULL if name is not
 * one's (program_desktop and program_files are not home's programs). */
static const char *program_name(const char *name)
{
    size_t len = strlen(OPEN_PROGRAM);
    const char *p = name + len;
    return strncmp(name, OPEN_PROGRAM, len) == 0 && base_valid_app_name(p, 0) &&
           strcmp(p, "desktop") != 0 && strcmp(p, "files") != 0 ? p : NULL;
}

int open_program(const char *name, const char *target, char *spec, size_t size, char *argv[], int max)
{
    const char *prog = program_name(name);
    char key[OPEN_NAME + 8];
    int argc = 0;
    if (!prog || max < 3 || snprintf(key, sizeof key, "program_%s", prog) >= (int)sizeof key) {
        return 0;
    }
    struct conf_field f = { key, spec, size, 0 };
    if (rc_read_fields(&f, 1) < 0 || !f.found || !spec[0]) {
        return 0;
    }
    for (char *w = strtok(spec, " \t"); w && argc < max - 2; w = strtok(NULL, " \t")) {
        argv[argc++] = w;
    }
    if (argc == 0) {
        return 0;
    }
    argv[argc++] = (char *)target;
    argv[argc] = NULL;
    return argc;
}

/* The .desktop files of name: a host program's, those its desktop= names in
 * /usr/share/applications (not all of them: they are every program's); a
 * container's, those in its upper (what its own packages added); a
 * framebuffer program's, its own in OPEN_PROGRAM_DESKTOP. */
static int desktop_files(const char *name, char paths[][512], int max)
{
    struct base_container_conf c;
    int n = 0;
    const char *program = program_name(name);
    if (max <= 0) return 0;
    if (program) {
        snprintf(paths[0], 512, OPEN_PROGRAM_DESKTOP "/%s.desktop", program);
        return 1;
    }
    program_conf(name, &c);
    if (c.host) {
        char *save = NULL;
        for (char *f = strtok_r(c.desktop, " ", &save); f && n < max; f = strtok_r(NULL, " ", &save)) {
            size_t len = strlen(f);
            if (len > 8 && !strchr(f, '/') && strcmp(f + len - 8, ".desktop") == 0) {
                snprintf(paths[n++], 512, "/usr/share/applications/%s", f);
            }
        }
        return n;
    }
    char dir_path[256];
    snprintf(dir_path, sizeof dir_path, OPEN_CONTAINERS "/%s/upper/usr/share/applications", name);
    DIR *dir = opendir(dir_path);
    struct dirent *e;
    while (dir && (e = readdir(dir)) != NULL && n < max) {
        size_t len = strlen(e->d_name);
        if (len > 8 && strcmp(e->d_name + len - 8, ".desktop") == 0) {
            snprintf(paths[n++], 512, "%s/%s", dir_path, e->d_name);
        }
    }
    if (dir) {
        closedir(dir);
    }
    return n;
}

/* A bounded cache keyed by the opened file, shared by MIME and window lookups.
 * Read from that same descriptor: a concurrent rename cannot associate metadata
 * from one file with the stamp of another. */
static struct desktop_slot { struct dir_stamp stamp; struct base_desktop_entry entry; } desktops[64];
static size_t desktop_next;

void base_desktop_clear(struct base_desktop_entry *e)
{
    if (!e) return;
    g_free(e->name);
    g_free(e->startup_wm_class);
    g_strfreev(e->mime_types);
    *e = (struct base_desktop_entry){ 0 };
}

int base_desktop_load_at(int dirfd, const char *path, struct base_desktop_entry *out)
{
    if (!path || !*path || !out) { errno = EINVAL; return -1; }
    *out = (struct base_desktop_entry){ 0 };
    int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    int error = 0;
    if (fstat(fd, &st) < 0) error = errno;
    else if (!S_ISREG(st.st_mode)) error = EINVAL;
    else if (st.st_size < 0 || st.st_size > 1024 * 1024) error = EFBIG;
    if (error) goto fail;
    struct dir_stamp stamp = make_stamp(&st);
    int cacheable = !stamp_racy(&stamp);
    for (size_t i = 0; cacheable && i < sizeof desktops / sizeof desktops[0]; i++) {
        const struct desktop_slot *slot = &desktops[i];
        if (!stamp_same(&stamp, &slot->stamp)) continue;
        out->name = g_strdup(slot->entry.name);
        out->startup_wm_class = g_strdup(slot->entry.startup_wm_class);
        out->mime_types = g_strdupv(slot->entry.mime_types);
        close(fd);
        return 0;
    }
    size_t cap = (size_t)st.st_size + 1;
    char *text = malloc(cap);
    if (!text) { error = errno; goto fail; }
    ssize_t len = base_read_regular_fd(fd, text, cap);
    if (len < 0) { error = errno; free(text); goto fail; }
    GKeyFile *key = g_key_file_new();
    const char *group = G_KEY_FILE_DESKTOP_GROUP;
    if (!memchr(text, '\0', (size_t)len) &&
        g_key_file_load_from_data(key, text, (size_t)len, G_KEY_FILE_NONE, NULL) && g_key_file_has_group(key, group)) {
        out->name = g_key_file_get_string(key, group, G_KEY_FILE_DESKTOP_KEY_NAME, NULL);
        out->mime_types = g_key_file_get_string_list(key, group, G_KEY_FILE_DESKTOP_KEY_MIME_TYPE, NULL, NULL);
        out->startup_wm_class = g_key_file_get_string(key, group, G_KEY_FILE_DESKTOP_KEY_STARTUP_WM_CLASS, NULL);
    } else error = EINVAL;
    g_key_file_unref(key);
    free(text);
    struct stat after;
    if (!error && cacheable && fstat(fd, &after) == 0) {
        struct dir_stamp end = make_stamp(&after);
        if (stamp_same(&end, &stamp)) {
            struct desktop_slot *slot = &desktops[desktop_next++ % (sizeof desktops / sizeof desktops[0])];
            base_desktop_clear(&slot->entry);
            *slot = (struct desktop_slot){ stamp, { g_strdup(out->name), g_strdup(out->startup_wm_class),
                                                  g_strdupv(out->mime_types) } };
        }
    }
fail:
    close(fd);
    if (error) { errno = error; return -1; }
    return 0;
}

static struct {
    double valid_since;
    int valid;
    struct dir_stamp conf_dir_stamp;
    struct dir_stamp apps_dir_stamp;
    struct dir_stamp prog_dir_stamp;
    char (*containers)[OPEN_NAME];
    int ncontainers;
    int containers_valid;
} open_cache;

void base_window_owner_invalidate(void)
{
    for (size_t i = 0; i < sizeof desktops / sizeof desktops[0]; i++) {
        base_desktop_clear(&desktops[i].entry);
        desktops[i].stamp.exists = 0;
    }
    desktop_next = 0;
    open_cache.valid = 0;
    open_cache.containers_valid = 0;
}

static void open_cache_check(void)
{
    double now = base_monotonic();
    struct dir_stamp conf_st = read_stamp(CONTAINERS_CONF);
    struct dir_stamp apps_st = read_stamp("/usr/share/applications");
    struct dir_stamp prog_st = read_stamp(OPEN_PROGRAM_DESKTOP);
    if (!open_cache.valid || now - open_cache.valid_since >= 5.0 ||
        !stamp_same(&conf_st, &open_cache.conf_dir_stamp) ||
        !stamp_same(&apps_st, &open_cache.apps_dir_stamp) ||
        !stamp_same(&prog_st, &open_cache.prog_dir_stamp)) {
        open_cache.containers_valid = 0;
        open_cache.conf_dir_stamp = conf_st;
        open_cache.apps_dir_stamp = apps_st;
        open_cache.prog_dir_stamp = prog_st;
        open_cache.valid_since = now;
        open_cache.valid = !(stamp_racy(&conf_st) || stamp_racy(&apps_st) || stamp_racy(&prog_st));
    }
}

/* Name of the first desktop entry matching type (or any if type is NULL). */
static int desktop_entry(const char *name, const char *type, char *label, size_t size)
{
    char paths[32][512];
    int n = desktop_files(name, paths, 32);
    for (int i = 0; i < n; i++) {
        struct base_desktop_entry e;
        if (base_desktop_load_at(AT_FDCWD, paths[i], &e) < 0) continue;
        int matches = !type || lists(e.mime_types, type);
        if (matches) snprintf(label, size, "%s", e.name && *e.name ? e.name : name);
        base_desktop_clear(&e);
        if (matches) return 1;
    }
    return 0;
}

static int cache_container(const char *name, const char *path, void *arg)
{
    (void)path;
    int *cap = arg, n = open_cache.ncontainers;
    if (n == *cap) {
        int next = *cap ? *cap * 2 : 16;
        char (*more)[OPEN_NAME] = realloc(open_cache.containers, (size_t)next * sizeof *more);
        if (!more) return -1;
        open_cache.containers = more;
        *cap = next;
    }
    snprintf(open_cache.containers[open_cache.ncontainers++], OPEN_NAME, "%s", name);
    return 0;
}

static void refresh_container_list(void)
{
    open_cache_check();
    if (open_cache.containers_valid) return;
    free(open_cache.containers);
    open_cache.containers = NULL;
    open_cache.ncontainers = 0;
    int cap = 0, rc = base_presets_each(CONTAINERS_CONF, cache_container, &cap);
    if (rc < 0) say("%s: cannot list presets: %s", CONTAINERS_CONF, strerror(errno));
    open_cache.containers_valid = rc == 0 && !stamp_racy(&open_cache.conf_dir_stamp);
}

/* The containers there are (CONTAINERS_CONF/NAME.conf), those that open
 * type if it is not NULL. */
static int each_container(const char *type, char names[][OPEN_NAME], int max)
{
    refresh_container_list();
    int n = 0;
    for (int i = 0; i < open_cache.ncontainers && n < max; i++) {
        char label[128];
        if (type == NULL || desktop_entry(open_cache.containers[i], type, label, sizeof label)) {
            memcpy(names[n++], open_cache.containers[i], OPEN_NAME);
        }
    }
    return n;
}

/* The framebuffer programs (rc.conf program_NAME) whose .desktop file lists
 * type, as "program:NAME". */
struct programs {
    const char *type;
    char (*names)[OPEN_NAME];
    int n, max;
};

static void on_program_setting(const char *key, const char *value, void *arg)
{
    struct programs *p = arg;
    char name[OPEN_NAME], label[128];
    (void)value;
    if (strncmp(key, "program_", 8) != 0 || p->n == p->max ||
        snprintf(name, sizeof name, OPEN_PROGRAM "%s", key + 8) >= (int)sizeof name ||
        !program_name(name) || !desktop_entry(name, p->type, label, sizeof label)) {
        return;
    }
    for (int i = 0; i < p->n; i++) {
        if (strcmp(p->names[i], name) == 0) {
            return; /* a setting given twice */
        }
    }
    memcpy(p->names[p->n++], name, OPEN_NAME);
}

int open_candidates(const char *type, char names[][OPEN_NAME], int max)
{
    struct programs p = { type, names, 0, max };
    rc_read(on_program_setting, &p);
    return p.n < max ? p.n + each_container(type, names + p.n, max - p.n) : p.n;
}

int open_containers(char names[][OPEN_NAME], int max)
{
    return each_container(NULL, names, max);
}

int open_window_ids(const char *name, char ids[][OPEN_WINDOW_ID], int max)
{
    char paths[32][512];
    if (!base_valid_app_name(name, 0)) {
        return 0;
    }
    int files = desktop_files(name, paths, 32), n = 0;
    for (int i = 0; i < files && n < max; i++) {
        struct base_desktop_entry e;
        if (base_desktop_load_at(AT_FDCWD, paths[i], &e) < 0) continue;
        const char *slash = strrchr(paths[i], '/'), *base = slash ? slash + 1 : paths[i];
        snprintf(ids[n++], OPEN_WINDOW_ID, "%.*s", (int)(strlen(base) - 8), base);
        if (n < max && e.startup_wm_class && *e.startup_wm_class)
            snprintf(ids[n++], OPEN_WINDOW_ID, "%.127s", e.startup_wm_class);
        base_desktop_clear(&e);
    }
    /* Its command's name: the app id GTK and Qt give a window when the
     * program sets none (g_get_prgname, QCoreApplication::applicationName:
     * argv[0]'s base name), as its dialogs have. */
    struct base_container_conf c;
    const char *slash;
    if (!program_name(name) && n < max) {
        program_conf(name, &c);
        slash = strrchr(c.command, '/');
        if (slash && slash[1]) {
            int seen = 0;
            for (int i = 0; i < n && !seen; i++) {
                seen = strcmp(ids[i], slash + 1) == 0;
            }
            if (!seen) {
                snprintf(ids[n++], OPEN_WINDOW_ID, "%.127s", slash + 1);
            }
        }
    }
    return n;
}

/* A QEMU window's app id starts with "qemu": GTK's is "qemu"; SDL's falls back
 * to the executable's name (qemu-system-x86_64) when no hint or variable sets
 * one, and QEMU's SDL code sets none (qemu/ui/sdl2.c). Only the prefix counts. */
int open_window_qemu(const char *app_id)
{
    return app_id && strncmp(app_id, "qemu", 4) == 0;
}

/* The prefixes of the -name each managed VM launcher gives QEMU, as they follow
 * "QEMU (" in the window title: locachy-app's custom VMs "locachy-vm[NAME]",
 * locachy-compute's "locachy-compute[VMNAME]", locachy-winmaint's "locachy-winmaint". */
static const char *const vm_tag_prefixes[] = { "locachy-vm[", "locachy-compute[", "locachy-winmaint" };

/* 1: a QEMU window of a managed VM, by its app id and title (a VM's tag). Such
 * a window is that VM's alone; no app id claims it. */
int open_window_vm_tagged(const char *app_id, const char *title)
{
    if (!open_window_qemu(app_id) || !title || strncmp(title, "QEMU (", 6) != 0) {
        return 0;
    }
    for (size_t i = 0; i < sizeof vm_tag_prefixes / sizeof *vm_tag_prefixes; i++) {
        if (strncmp(title + 6, vm_tag_prefixes[i], strlen(vm_tag_prefixes[i])) == 0) {
            return 1;
        }
    }
    return 0;
}

/* VM app name's tag (its launcher's -name), or 0 if it has none: a compute
 * VM's name (vm_name, else the app's) as locachy-compute accepts names. */
static int vm_tag(const char *name, const struct base_container_conf *c, char *tag, size_t size)
{
    if (strcmp(c->vm_kind, "winmaint") == 0) {
        return snprintf(tag, size, "locachy-winmaint") < (int)size;
    }
    if (strcmp(c->vm_kind, "compute") != 0) {
        return snprintf(tag, size, "locachy-vm[%s]", name) < (int)size;
    }
    const char *vname = c->vm_name[0] ? c->vm_name : name;
    for (const char *p = vname; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') {
            return 0;
        }
    }
    return snprintf(tag, size, "locachy-compute[%s]", vname) < (int)size;
}

/* Does QEMU's window title carry exactly tag: GTK's "QEMU (TAG)", maybe
 * followed by " [Paused]" or ": LABEL", or SDL's "QEMU (TAG-N)..." (N its
 * console, qemu/ui/sdl2.c)? The closing bracket ends a name, so one VM's tag
 * is never a prefix of another's (debian, debian-12). */
static int vm_title_has_tag(const char *title, const char *tag)
{
    size_t len = strlen(tag);
    if (strncmp(title, "QEMU (", 6) != 0 || strncmp(title + 6, tag, len) != 0) {
        return 0;
    }
    const char *rest = title + 6 + len;
    if (*rest == ')') {
        return 1;
    }
    if (*rest == '-' && isdigit((unsigned char)rest[1])) {
        const char *p = rest + 1;
        while (isdigit((unsigned char)*p)) {
            p++;
        }
        return *p == ')';
    }
    return 0;
}

int open_window_matches(const char *name, const char *app_id, const char *title)
{
    if (!base_valid_app_name(name, 0)) {
        return 0;
    }
    struct base_container_conf c;
    program_conf(name, &c);
    if (open_window_vm_tagged(app_id, title)) {
        /* A managed VM's window: that VM's alone, never an app id's. */
        char tag[OPEN_NAME + 32];
        return c.vm && vm_tag(name, &c, tag, sizeof tag) && vm_title_has_tag(title, tag);
    }
    /* A VM without a command has no app id of its own (QEMU's is every
     * VM's); a command= VM is matched by its command's, as containers are. */
    if ((c.vm && !c.command[0]) || !app_id || !app_id[0]) {
        return 0;
    }
    char ids[16][OPEN_WINDOW_ID];
    int n = open_window_ids(name, ids, 16);
    for (int i = 0; i < n; i++) {
        if (strcasecmp(app_id, ids[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

int base_window_owner(const struct base_window_ref *window, char *out, size_t size)
{
    if (!out || !size) { errno = EINVAL; return -1; }
    out[0] = '\0';
    refresh_container_list();
    for (int depth = 0; window && depth < 8; window = window->parent, depth++) {
        for (int i = 0; i < open_cache.ncontainers; i++) {
            const char *name = open_cache.containers[i];
            if (!open_window_matches(name, window->app_id, window->title)) continue;
            if (strlen(name) >= size) { errno = ENAMETOOLONG; return -1; }
            strcpy(out, name);
            return 1;
        }
    }
    return 0;
}

void open_label(const char *name, const char *type, char *label, size_t size)
{
    char entry[128];
    const char *program = program_name(name);
    if (desktop_entry(name, type, entry, sizeof entry) || desktop_entry(name, NULL, entry, sizeof entry)) {
        snprintf(label, size, "%s (%s)", program ? program : name, entry);
    } else {
        snprintf(label, size, "%s", program ? program : name);
    }
}

int open_rule(const char *type, char *name, size_t size)
{
    FILE *in = fopen(OPEN_RULES, "re");
    char line[256], major[128];
    int found = OPEN_NO_RULE;
    snprintf(major, sizeof major, "%.*s/*", (int)strcspn(type, "/"), type);
    while (in && fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) {
            continue;
        }
        *eq++ = '\0';
        /* A rule written for an alias (text/x-c) is the type's. */
        int exact = g_content_type_equals(line, type);
        if (exact || (found == OPEN_NO_RULE && strcmp(line, major) == 0)) {
            found = strcmp(eq, "ask") == 0 ? OPEN_RULE_ASK :
                    base_valid_app_name(eq, 0) || program_name(eq) ? OPEN_RULE_CONTAINER : OPEN_NO_RULE;
            if (found == OPEN_RULE_CONTAINER) {
                snprintf(name, size, "%s", eq);
            }
            if (exact) {
                break;
            }
        }
    }
    if (in) {
        fclose(in);
    }
    return found;
}

void base_open_choice_clear(struct base_open_choice *out)
{
    if (!out) return;
    for (size_t i = 0; i < out->count; i++) {
        free(out->items[i].name);
        free(out->items[i].label);
    }
    free(out->items);
    free(out->preferred);
    *out = (struct base_open_choice){ 0 };
}

int base_open_choose(const char *type, size_t max, int all, struct base_open_choice *out)
{
    if (!type || !*type || !out || !max || max > INT_MAX || max > SIZE_MAX / OPEN_NAME) {
        errno = EINVAL;
        return -1;
    }
    *out = (struct base_open_choice){ 0 };
    char (*names)[OPEN_NAME] = calloc(max < 2 ? 2 : max, sizeof *names);
    if (!names) return -1;
    char preferred[OPEN_NAME] = "";
    out->rule = open_rule(type, preferred, sizeof preferred);
    int n = open_candidates(type, names, max < 2 ? 2 : (int)max);
    if (out->rule == OPEN_NO_RULE && n == 1) strcpy(preferred, names[0]);
    if (preferred[0] && !(out->preferred = strdup(preferred))) goto fail;
    out->ask = !out->preferred;
    out->all = all || n == 0;
    if (out->all) n = open_containers(names, (int)max);
    if ((size_t)n > max) n = (int)max;
    if (n && !(out->items = calloc((size_t)n, sizeof *out->items))) goto fail;
    for (int i = 0; i < n; i++) {
        struct base_open_candidate *candidate = &out->items[out->count++];
        char label[256];
        open_label(names[i], type, label, sizeof label);
        candidate->name = strdup(names[i]);
        candidate->label = strdup(label);
        if (!candidate->name || !candidate->label) goto fail;
    }
    free(names);
    return 0;
fail: {
    int error = errno;
    free(names);
    base_open_choice_clear(out);
    errno = error;
    return -1;
}
}

struct rule_change { const char *type, *value; };

static int change_rule(const char *original, size_t length, int exists,
                       char **replacement, size_t *replacement_length, void *arg)
{
    (void)exists;
    const struct rule_change *change = arg;
    FILE *out = open_memstream(replacement, replacement_length);
    if (!out) return -1;
    size_t tlen = strlen(change->type), at = 0;
    int ok = 1, newline = 1;
    while (at < length) {
        size_t end = at;
        while (end < length && original[end] != '\n') end++;
        if (end < length) end++;
        if (end - at <= tlen || memcmp(original + at, change->type, tlen) || original[at + tlen] != '=') {
            if (fwrite(original + at, 1, end - at, out) != end - at) ok = 0;
            newline = original[end - 1] == '\n';
        }
        at = end;
    }
    if (change->value) {
        if ((!newline && fputc('\n', out) == EOF) ||
            fprintf(out, "%s=%s\n", change->type, change->value) < 0) ok = 0;
    }
    if (fclose(out) != 0) ok = 0;
    return ok ? 0 : -1;
}

int open_set_rule(const char *type, const char *value)
{
    if (!type || !type[0] || strpbrk(type, "=\r\n") || (value && strpbrk(value, "\r\n"))) {
        errno = EINVAL;
        return -1;
    }
    struct rule_change change = { type, value };
    return conf_transaction(OPEN_RULES, change_rule, &change);
}

static int request_spool(void)
{
    struct stat st;
    if (mkdir(OPEN_REQUEST, 0700) != 0 && errno != EEXIST) return -1;
    int fd = open(OPEN_REQUEST, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0 || st.st_uid != geteuid() || (st.st_mode & 077)) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    return fd;
}

int open_request_publish(const char *with, const char *target)
{
    char tmp[96], final[96], data[OPEN_REQUEST_BYTES];
    static unsigned serial;
    struct timespec now;
    if (!target || strchr(target, '\n') || (with && (strchr(with, '\n') || strlen(with) >= OPEN_NAME)) ||
        strlen(target) >= PATH_MAX) {
        errno = EINVAL;
        return -1;
    }
    int n = snprintf(data, sizeof data, "%s\n%s\n", with ? with : "", target);
    if (n < 0 || (size_t)n >= sizeof data) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int dir = request_spool();
    if (dir < 0) return -1;
    int queued = 0;
    DIR *d = fdopendir(dup(dir));
    struct dirent *e;
    while (d && (e = readdir(d))) queued += strncmp(e->d_name, "req-", 4) == 0;
    if (d) closedir(d);
    if (queued >= OPEN_REQUEST_MAX) {
        close(dir);
        errno = EAGAIN;
        return -1;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    unsigned long long mono = (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;
    unsigned salt = (unsigned)getpid() ^ (unsigned)now.tv_nsec ^ (++serial * 2654435761U);
    snprintf(tmp, sizeof tmp, ".tmp-%ld-%llu-%08x", (long)getpid(), mono, salt);
    int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        close(dir);
        return -1;
    }
    int ok = write(fd, data, (size_t)n) == n && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    for (int tries = 0; ok && tries < 16; tries++) {
        snprintf(final, sizeof final, "req-%020llu-%ld-%08x", mono, (long)getpid(), salt + (unsigned)tries);
        if (renameat2(dir, tmp, dir, final, RENAME_NOREPLACE) == 0) break;
        if (errno == EINVAL || errno == ENOSYS) {
            if (linkat(dir, tmp, dir, final, 0) == 0) {
                unlinkat(dir, tmp, 0);
                break;
            }
        }
        if (errno != EEXIST || tries == 15) ok = 0;
    }
    if (ok && fsync(dir) != 0) ok = 0;
    int saved = errno;
    if (!ok) unlinkat(dir, tmp, 0);
    close(dir);
    errno = saved;
    return ok ? 0 : -1;
}

int open_rules(char types[][OPEN_TYPE], char values[][OPEN_NAME], int max)
{
    base_window_owner_invalidate();
    FILE *in = fopen(OPEN_RULES, "re");
    char line[256];
    int n = 0;
    while (in && n < max && fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) {
            continue;
        }
        *eq++ = '\0';
        snprintf(types[n], OPEN_TYPE, "%.127s", line);
        snprintf(values[n], OPEN_NAME, "%.63s", eq);
        n++;
    }
    if (in) {
        fclose(in);
    }
    return n;
}
#endif /* CONFIG_GIO */
