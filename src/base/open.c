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
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <gio/gio.h>

#include "base.h"
#include "config.h"
#include "file-io.h"
#include "session.h"

#ifndef OPEN_CONTAINERS
#define OPEN_CONTAINERS "/var/lib/locachy/containers" /* their state: locachy-app's CONT_BASE */
#endif

/* The same plain, blank-separated top-level names that locachy-app mounts.
 * Validate the entire setting before using any part of it. */
static int shared_names(char *list)
{
    if (strstr(list, "..") || list[strspn(list, " \t")] == '\0') return 0;
    const char *initial = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_";
    int first = 1;
    for (char *p = list; *p; p++) {
        if (*p == ' ' || *p == '\t') { *p = ' '; first = 1; }
        else if (strchr(initial, *p) || (!first && strchr(".-", *p))) first = 0;
        else return 0;
    }
    return 1;
}

void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize)
{
    struct base_user u;
    char list[CONF_LINE_MAX] = "";
    struct conf_field f = { "user_dirs", list, sizeof list, 0 };
    base_copy_z(home, hsize, base_user(1000, &u) == 0 && strlen(u.home) < hsize ? u.home : "");
    rc_read_fields(&f, 1);
    snprintf(dirs, dsize, "%s Drives", shared_names(list) ? list : "Documents Downloads Music Pictures Videos");
}

int open_shared_resolve(const char *path, char *real, char *why, size_t size)
{
    char home[PATH_MAX], dirs[CONF_LINE_MAX + sizeof " Drives"], root[PATH_MAX];
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    if (path[0] != '/' || !realpath(path, real)) {
        real[0] = '\0';
        if (why && size) snprintf(why, size, "%s does not exist or is not accessible", path);
        return 0;
    }
    /* Do not publish a different pathname from the one bound in the guest.
     * A symlinked shared root resolves outside its lexical path and is not
     * matched. Per-app directories never participate in this list. */
    if (home[0] && strcmp(home, "/") && base_path_has_prefix(real, home)) {
        struct stat h, d;
        if (base_path_join(root, sizeof root, home, "Drives") == 0 && base_path_has_prefix(real, root) &&
            stat(home, &h) == 0 && lstat(root, &d) == 0 && S_ISDIR(d.st_mode) && d.st_dev != h.st_dev) return 1;
        const char *rest = real + strlen(home);
        if (*rest == '/') {
            size_t n = strcspn(rest + 1, "/");
            if (n != sizeof "Drives" - 1 || strncmp(rest + 1, "Drives", n)) {
                for (const char *p = dirs + strspn(dirs, " "); *p;) {
                    size_t len = strcspn(p, " ");
                    if (n == len && !strncmp(p, rest + 1, len)) return 1;
                    p += len;
                    p += strspn(p, " ");
                }
            }
        }
    }
    if (why && size) snprintf(why, size, "%s is not in a shared folder of %s (%s)", path, home[0] ? home : "the user", dirs);
    return 0;
}

int open_shared(const char *path, char *why, size_t size)
{
    char real[PATH_MAX];
    return open_shared_resolve(path, real, why, size);
}

int open_normalize(const char *target, char *out, size_t size)
{
    int r = -1;
    if (!strncmp(target, "file://", 7)) {
        const char *s = target + 7;
        if (!strncmp(s, "localhost/", 10)) s += 9;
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
    struct timespec mtime, ctime;
};

static struct dir_stamp make_stamp(const struct stat *st)
{
    return (struct dir_stamp){ 1, st->st_dev, st->st_ino, st->st_mtim, st->st_ctim };
}

static int stamp_same(const struct dir_stamp *a, const struct dir_stamp *b)
{
    return a->exists == b->exists && (!a->exists ||
           (a->dev == b->dev && a->ino == b->ino &&
            a->mtime.tv_sec == b->mtime.tv_sec && a->mtime.tv_nsec == b->mtime.tv_nsec &&
            a->ctime.tv_sec == b->ctime.tv_sec && a->ctime.tv_nsec == b->ctime.tv_nsec));
}

/* A stamp taken within the last two seconds cannot show a later change made in
 * the same clock tick (file times move in jiffies), so it keeps no answer. */
static int stamp_racy(const struct dir_stamp *s)
{
    time_t now = time(NULL);
    return s->exists && (s->mtime.tv_sec >= now - 2 || s->ctime.tv_sec >= now - 2);
}

/* Cached mount table for slow-mount detection, refreshed at most every 5 s or
 * when /proc/self/mounts signals a mount-table change via POLLERR/POLLPRI. */
static struct {
    struct base_mounts *mounts;
    double loaded_at;
    int loaded, watch_fd;
} mount_cache = { .watch_fd = -1 };

static int mount_entry_slow(const char *path)
{
    struct base_mount_entry e;
    if (base_mount_query(mount_cache.mounts, path, &e) != 1) return -1;
    enum base_mount_kind k = base_mount_kind(&e);
    return k == BASE_MOUNT_FUSE || k == BASE_MOUNT_NETWORK || k == BASE_MOUNT_AUTOMOUNT;
}

/* The type GIO gives a local file (g_file_query_info's content type): its
 * name's, by the globs, unless that is none or more than one; then its first
 * bytes', by the magic (shared-mime-info's "Recommended checking order"). */
int open_type(const char *target, char *type, size_t size)
{
    if (url_has_scheme(target)) {
        snprintf(type, size, "x-scheme-handler/%.*s", (int)strcspn(target, ":"), target);
        for (char *p = type; *p; p++) *p = (char)tolower((unsigned char)*p);
        return 0;
    }
    struct stat st;
    if (target[0] != '/' || stat(target, &st) != 0) return -1;
    const char *kind = S_ISDIR(st.st_mode) ? "inode/directory" : S_ISFIFO(st.st_mode) ? "inode/fifo" :
                       S_ISCHR(st.st_mode) ? "inode/chardevice" : S_ISBLK(st.st_mode) ? "inode/blockdevice" :
                       S_ISSOCK(st.st_mode) ? "inode/socket" : NULL;
    if (kind) { snprintf(type, size, "%s", kind); return 0; }
    /* Fast path: check filename globs first. When GIO is certain (the vast
     * majority of files with extensions), skip mount checks and content reads. */
    gboolean uncertain = TRUE;
    gchar *guess = g_content_type_guess(target, NULL, 0, &uncertain);
    if (uncertain || !guess || !strchr(guess, '/')) {
        g_free(guess);
        /* As KIO's slow mounts: drawing a type must not download every cloud
         * file. Match the actual enclosing mount, not a folder named Drives. */
        double now = base_monotonic();
        struct pollfd p = { .fd = mount_cache.watch_fd, .events = POLLPRI | POLLERR };
        int changed = mount_cache.watch_fd >= 0 && poll(&p, 1, 0) > 0 && (p.revents & (POLLPRI | POLLERR));
        if (!mount_cache.loaded || now - mount_cache.loaded_at >= 5.0 || changed) {
            /* Linux /proc/self/mounts POLLPRI|POLLERR stays latched until rewound/reopened. */
            if (mount_cache.watch_fd >= 0) close(mount_cache.watch_fd);
            mount_cache.watch_fd = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
            base_mount_free(mount_cache.mounts);
            mount_cache.mounts = base_mount_load(NULL);
            if (!mount_cache.mounts) say("open: cannot read mount table; not sniffing files: %s", strerror(errno));
            mount_cache.loaded = 1;
            mount_cache.loaded_at = now;
        }
        char resolved[PATH_MAX];
        /* Avoid resolving a path already known to be on a slow mount. */
        int slow = !mount_cache.mounts || mount_entry_slow(target) == 1 ||
                   mount_entry_slow(realpath(target, resolved) ? resolved : target) != 0;
        guchar data[4096]; /* GIO's sniffing length for local files */
        int fd = slow ? -1 : open(target, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
        ssize_t n = fd >= 0 ? read(fd, data, sizeof data) : -1;
        if (fd >= 0) close(fd);
        guess = g_content_type_guess(target, data, n > 0 ? (gsize)n : 0, NULL);
    }
    int ok = guess && strchr(guess, '/') && snprintf(type, size, "%s", guess) < (int)size;
    g_free(guess);
    return ok ? 0 : -1;
}

/* Does the MimeType line (a;b;c;) list type, a type it is a kind of (GIO's
 * g_content_type_is_a: aliases, subclasses, a major type with a star), or a
 * URL's scheme? */
static int lists(char *const *entries, const char *type)
{
    int scheme = !strncmp(type, "x-scheme-handler/", 17);
    for (; entries && *entries; entries++)
        if (**entries && (scheme ? !strcmp(*entries, type) : g_content_type_is_a(type, *entries))) return 1;
    return 0;
}

static int program_conf(const char *name, struct base_container_conf *c)
{
    char path[256];
    memset(c, 0, sizeof *c);
    if (!base_valid_app_name(name, 0)) return 0;
    snprintf(path, sizeof path, CONTAINERS_CONF "/%s.conf", name);
    base_container_conf_read(path, c);
    return 1;
}

int open_host(const char *name)
{
    struct base_container_conf c;
    return program_conf(name, &c) && c.host;
}

int open_vm(const char *name)
{
    struct base_container_conf c;
    return program_conf(name, &c) && c.vm;
}

/* A framebuffer program's name without "program:", or NULL if name is not
 * one's (program_desktop and program_files are not home's programs). */
static const char *program_name(const char *name)
{
    size_t len = sizeof OPEN_PROGRAM - 1;
    if (!name || strncmp(name, OPEN_PROGRAM, len)) return NULL;
    const char *p = name + len;
    return base_valid_app_name(p, 0) &&
           strcmp(p, "desktop") && strcmp(p, "files") ? p : NULL;
}

int open_program(const char *name, const char *target, char *spec, size_t size, char *argv[], int max)
{
    const char *prog = program_name(name);
    char key[OPEN_NAME + 8];
    int argc = 0;
    struct conf_field f = { key, spec, size, 0 };
    if (!prog || max < 3 || snprintf(key, sizeof key, "program_%s", prog) >= (int)sizeof key ||
        rc_read_fields(&f, 1) < 0 || !f.found || !spec[0])
        return 0;
    for (char *w = strtok(spec, " \t"); w && argc < max - 2; w = strtok(NULL, " \t")) argv[argc++] = w;
    if (!argc) return 0;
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
    if (program) {
        snprintf(paths[0], 512, OPEN_PROGRAM_DESKTOP "/%s.desktop", program);
        return 1;
    }
    program_conf(name, &c);
    if (c.host) {
        char *save = NULL;
        for (char *f = strtok_r(c.desktop, " ", &save); f && n < max; f = strtok_r(NULL, " ", &save)) {
            size_t len = strlen(f);
            if (len > 8 && !strchr(f, '/') && !strcmp(f + len - 8, ".desktop"))
                snprintf(paths[n++], 512, "/usr/share/applications/%s", f);
        }
        return n;
    }
    char dir_path[256];
    snprintf(dir_path, sizeof dir_path, OPEN_CONTAINERS "/%s/upper/usr/share/applications", name);
    DIR *dir = opendir(dir_path);
    struct dirent *e;
    while (dir && (e = readdir(dir)) && n < max) {
        size_t len = strlen(e->d_name);
        if (len > 8 && !strcmp(e->d_name + len - 8, ".desktop"))
            snprintf(paths[n++], 512, "%s/%s", dir_path, e->d_name);
    }
    if (dir) closedir(dir);
    return n;
}

struct base_desktop_entry { char *name, *startup_wm_class; char **mime_types; };

/* A bounded cache keyed by the opened file, shared by MIME and window lookups.
 * Read from that same descriptor: a concurrent rename cannot associate metadata
 * from one file with the stamp of another. */
static struct desktop_slot { struct dir_stamp stamp; struct base_desktop_entry entry; } desktops[64];
static size_t desktop_next;

static void base_desktop_clear(struct base_desktop_entry *e)
{
    g_free(e->name);
    g_free(e->startup_wm_class);
    g_strfreev(e->mime_types);
    *e = (struct base_desktop_entry){ 0 };
}

/* Result owns its strings even when the desktop entry does not have Exec. */
static int base_desktop_load(const char *path, struct base_desktop_entry *out)
{
    *out = (struct base_desktop_entry){ 0 };
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st, after;
    int error = fstat(fd, &st) < 0 ? errno : !S_ISREG(st.st_mode) ? EINVAL :
                (st.st_size < 0 || st.st_size > 1024 * 1024) ? EFBIG : 0;
    if (error) goto fail;
    struct dir_stamp stamp = make_stamp(&st);
    int cacheable = !stamp_racy(&stamp);
    for (size_t i = 0; cacheable && i < sizeof desktops / sizeof desktops[0]; i++) {
        if (!stamp_same(&stamp, &desktops[i].stamp)) continue;
        *out = (struct base_desktop_entry){
            g_strdup(desktops[i].entry.name), g_strdup(desktops[i].entry.startup_wm_class),
            g_strdupv(desktops[i].entry.mime_types)
        };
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
        g_key_file_load_from_data(key, text, (size_t)len, G_KEY_FILE_NONE, NULL) &&
        g_key_file_has_group(key, group)) {
        out->name = g_key_file_get_string(key, group, G_KEY_FILE_DESKTOP_KEY_NAME, NULL);
        out->mime_types = g_key_file_get_string_list(key, group, G_KEY_FILE_DESKTOP_KEY_MIME_TYPE, NULL, NULL);
        out->startup_wm_class = g_key_file_get_string(key, group, G_KEY_FILE_DESKTOP_KEY_STARTUP_WM_CLASS, NULL);
    } else error = EINVAL;
    g_key_file_unref(key);
    free(text);
    if (!error && cacheable && fstat(fd, &after) == 0) {
        struct dir_stamp end = make_stamp(&after);
        if (stamp_same(&end, &stamp)) {
            struct desktop_slot *slot = &desktops[desktop_next++ % (sizeof desktops / sizeof desktops[0])];
            base_desktop_clear(&slot->entry);
            slot->stamp = stamp;
            slot->entry = (struct base_desktop_entry){
                g_strdup(out->name), g_strdup(out->startup_wm_class), g_strdupv(out->mime_types)
            };
        }
    }
fail:
    close(fd);
    if (error) { errno = error; return -1; }
    return 0;
}

static struct {
    double valid_since;
    int valid, ncontainers, containers_valid;
    struct dir_stamp stamps[3];
    char (*containers)[OPEN_NAME];
} open_cache;

void base_window_owner_invalidate(void)
{
    for (size_t i = 0; i < sizeof desktops / sizeof desktops[0]; i++) {
        base_desktop_clear(&desktops[i].entry);
        desktops[i].stamp.exists = 0;
    }
    desktop_next = 0;
    open_cache.valid = open_cache.containers_valid = 0;
}

static int cache_container(const char *name, const char *path, void *arg)
{
    (void)path;
    if (!base_grow(&open_cache.containers, arg, (size_t)open_cache.ncontainers + 1, sizeof *open_cache.containers)) return -1;
    snprintf(open_cache.containers[open_cache.ncontainers++], OPEN_NAME, "%s", name);
    return 0;
}

static void refresh_container_list(void)
{
    static const char *const watched[3] = { CONTAINERS_CONF, "/usr/share/applications", OPEN_PROGRAM_DESKTOP };
    double now = base_monotonic();
    struct dir_stamp cur[3];
    int changed = !open_cache.valid || now - open_cache.valid_since >= 5.0, racy = 0;
    for (int i = 0; i < 3; i++) {
        struct stat st;
        cur[i] = stat(watched[i], &st) == 0 ? make_stamp(&st) : (struct dir_stamp){ 0 };
        changed |= !stamp_same(&cur[i], &open_cache.stamps[i]);
        racy |= stamp_racy(&cur[i]);
    }
    if (changed) {
        open_cache.containers_valid = 0;
        memcpy(open_cache.stamps, cur, sizeof cur);
        open_cache.valid_since = now;
        open_cache.valid = !racy;
    }
    if (open_cache.containers_valid) return;
    free(open_cache.containers);
    open_cache.containers = NULL;
    open_cache.ncontainers = 0;
    int cap = 0, rc = base_presets_each(CONTAINERS_CONF, cache_container, &cap);
    if (rc < 0) say("%s: cannot list presets: %s", CONTAINERS_CONF, strerror(errno));
    open_cache.containers_valid = rc == 0 && !stamp_racy(&open_cache.stamps[0]);
}

/* Name of the first desktop entry matching type (or any if type is NULL). */
static int desktop_entry(const char *name, const char *type, char *label, size_t size)
{
    char paths[32][512];
    int n = desktop_files(name, paths, 32);
    for (int i = 0; i < n; i++) {
        struct base_desktop_entry e;
        if (base_desktop_load(paths[i], &e) < 0) continue;
        int matches = !type || lists(e.mime_types, type);
        if (matches) snprintf(label, size, "%s", e.name && *e.name ? e.name : name);
        base_desktop_clear(&e);
        if (matches) return 1;
    }
    return 0;
}

/* The containers there are (CONTAINERS_CONF/NAME.conf), those that open
 * type if it is not NULL. */
static int each_container(const char *type, char names[][OPEN_NAME], int max)
{
    refresh_container_list();
    int n = 0;
    for (int i = 0; i < open_cache.ncontainers && n < max; i++) {
        char label[128];
        if (!type || desktop_entry(open_cache.containers[i], type, label, sizeof label))
            memcpy(names[n++], open_cache.containers[i], OPEN_NAME);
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

static void on_program_setting(const char *id, const char *value, void *arg)
{
    (void)value;
    struct programs *p = arg;
    char name[OPEN_NAME], label[128];
    if (p->n == p->max || snprintf(name, sizeof name, OPEN_PROGRAM "%s", id) >= (int)sizeof name ||
        !desktop_entry(name, p->type, label, sizeof label)) return;
    for (int i = 0; i < p->n; i++) if (!strcmp(p->names[i], name)) return;
    base_copy_z(p->names[p->n++], OPEN_NAME, name);
}

int open_candidates(const char *type, char names[][OPEN_NAME], int max)
{
    struct programs p = { type, names, 0, max };
    base_programs_each(on_program_setting, &p);
    return p.n < max ? p.n + each_container(type, names + p.n, max - p.n) : p.n;
}

int open_containers(char names[][OPEN_NAME], int max)
{
    return each_container(NULL, names, max);
}

int open_window_ids(const char *name, char ids[][OPEN_WINDOW_ID], int max)
{
    char paths[32][512];
    if (!base_valid_app_name(name, 0)) return 0;
    int files = desktop_files(name, paths, 32), n = 0;
    for (int i = 0; i < files && n < max; i++) {
        struct base_desktop_entry e;
        if (base_desktop_load(paths[i], &e) < 0) continue;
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
    if (!program_name(name) && n < max) {
        program_conf(name, &c);
        const char *slash = strrchr(c.command, '/');
        if (slash && slash[1]) {
            int seen = 0;
            for (int i = 0; i < n && !seen; i++) seen = !strcmp(ids[i], slash + 1);
            if (!seen) snprintf(ids[n++], OPEN_WINDOW_ID, "%.127s", slash + 1);
        }
    }
    return n;
}

/* A QEMU window's app id starts with "qemu": GTK's is "qemu"; SDL's falls back
 * to the executable's name (qemu-system-x86_64) when no hint or variable sets
 * one, and QEMU's SDL code sets none (qemu/ui/sdl2.c). Only the prefix counts. */
int open_window_qemu(const char *app_id)
{
    return app_id && !strncmp(app_id, "qemu", 4);
}

/* The prefixes of the -name each managed VM launcher gives QEMU, as they follow
 * "QEMU (" in the window title: locachy-app's custom VMs "locachy-vm[NAME]",
 * locachy-compute's "locachy-compute[VMNAME]", locachy-winmaint's "locachy-winmaint". */
static const char *const vm_tag_prefixes[] = { "locachy-vm[", "locachy-compute[", "locachy-winmaint" };

int open_window_matches(const char *name, const char *app_id, const char *title)
{
    struct base_container_conf c;
    if (!program_conf(name, &c)) return 0;
    int vm_tagged = 0;
    if (open_window_qemu(app_id) && title && !strncmp(title, "QEMU (", 6)) {
        for (size_t i = 0; !vm_tagged && i < sizeof vm_tag_prefixes / sizeof *vm_tag_prefixes; i++)
            vm_tagged = !strncmp(title + 6, vm_tag_prefixes[i], strlen(vm_tag_prefixes[i]));
    }
    if (vm_tagged) {
        /* A managed VM's window: that VM's alone, never an app id's.
         * Match GTK's "QEMU (TAG)" or SDL's "QEMU (TAG-N)" (closing bracket
         * ends a name, so debian never matches debian-12). */
        if (!c.vm) return 0;
        char tag[OPEN_NAME + 32];
        int ok;
        if (!strcmp(c.vm_kind, "winmaint")) ok = snprintf(tag, sizeof tag, "locachy-winmaint") < (int)sizeof tag;
        else if (strcmp(c.vm_kind, "compute")) ok = snprintf(tag, sizeof tag, "locachy-vm[%s]", name) < (int)sizeof tag;
        else {
            const char *vname = c.vm_name[0] ? c.vm_name : name;
            ok = 1;
            for (const char *p = vname; *p && ok; p++)
                if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') ok = 0;
            ok = ok && snprintf(tag, sizeof tag, "locachy-compute[%s]", vname) < (int)sizeof tag;
        }
        size_t tlen = ok ? strlen(tag) : 0;
        if (!ok || strncmp(title, "QEMU (", 6) || strncmp(title + 6, tag, tlen)) return 0;
        const char *rest = title + 6 + tlen;
        if (*rest == '-') {
            if (!isdigit((unsigned char)*++rest)) return 0;
            while (isdigit((unsigned char)*rest)) rest++;
        }
        return *rest == ')';
    }
    /* A VM without a command has no app id of its own (QEMU's is every
     * VM's); a command= VM is matched by its command's, as containers are. */
    if ((c.vm && !c.command[0]) || !app_id || !app_id[0]) return 0;
    char ids[16][OPEN_WINDOW_ID];
    int n = open_window_ids(name, ids, 16);
    for (int i = 0; i < n; i++)
        if (!strcasecmp(app_id, ids[i])) return 1;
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
    const char *program = program_name(name), *shown = program ? program : name;
    if (desktop_entry(name, type, entry, sizeof entry) || desktop_entry(name, NULL, entry, sizeof entry))
        snprintf(label, size, "%s (%s)", shown, entry);
    else
        snprintf(label, size, "%s", shown);
}

struct rule_lookup { const char *type; char *name; size_t size; char major[128]; int rule, exact; };

static void match_rule(const char *key, const char *value, void *arg)
{
    struct rule_lookup *r = arg;
    if (r->exact) return;
    r->exact = g_content_type_equals(key, r->type); /* Includes MIME aliases. */
    if (!r->exact && (r->rule != OPEN_NO_RULE || strcmp(key, r->major))) return;
    r->rule = !strcmp(value, "ask") ? OPEN_RULE_ASK :
              base_valid_app_name(value, 0) || program_name(value) ? OPEN_RULE_CONTAINER : OPEN_NO_RULE;
    if (r->rule == OPEN_RULE_CONTAINER) base_copy_z(r->name, r->size, value);
}

int open_rule(const char *type, char *name, size_t size)
{
    struct rule_lookup r = { .type = type, .name = name, .size = size, .rule = OPEN_NO_RULE };
    snprintf(r.major, sizeof r.major, "%.*s/*", (int)strcspn(type, "/"), type);
    conf_kv_read(OPEN_RULES, match_rule, &r);
    return r.rule;
}

void base_open_choice_clear(struct base_open_choice *out)
{
    if (!out) return;
    free(out->items);
    memset(out, 0, sizeof *out);
}

int base_open_choose(const char *type, size_t max, int all, struct base_open_choice *out)
{
    if (!type || !*type || !out || !max || max > INT_MAX || max > SIZE_MAX / sizeof *out->items - 1) {
        errno = EINVAL;
        return -1;
    }
    *out = (struct base_open_choice){ 0 };
    char (*names)[OPEN_NAME] = calloc(max < 2 ? 2 : max, sizeof *names);
    if (!names) return -1;
    char preferred[OPEN_NAME] = "";
    int rule = open_rule(type, preferred, sizeof preferred);
    int n = open_candidates(type, names, max < 2 ? 2 : (int)max);
    if (rule == OPEN_NO_RULE && n == 1) strcpy(preferred, names[0]);
    else if (rule != OPEN_RULE_CONTAINER) preferred[0] = '\0';
    all = all || n == 0;
    if (all) n = open_containers(names, (int)max);
    if ((size_t)n > max) n = (int)max;
    size_t bytes = (size_t)n * sizeof *out->items + (preferred[0] ? sizeof preferred : 0);
    struct base_open_candidate *items = bytes ? malloc(bytes) : NULL;
    if (bytes && !items) { free(names); return -1; }
    /* The optional preferred handler shares the candidate allocation. */
    char *handler = preferred[0] ? strcpy((char *)items + (size_t)n * sizeof *items, preferred) : NULL;
    for (int i = 0; i < n; i++) {
        base_copy_z(items[i].name, sizeof items[i].name, names[i]);
        open_label(names[i], type, items[i].label, sizeof items[i].label);
    }
    free(names);
    *out = (struct base_open_choice){ items, (size_t)n, handler, rule, !handler, all };
    return 0;
}

int open_set_rule(const char *type, const char *value)
{
    return conf_kv_set(OPEN_RULES, type, value);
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
    if (n < 0 || (size_t)n >= sizeof data) { errno = ENAMETOOLONG; return -1; }
    if (mkdir(OPEN_REQUEST, 0700) != 0 && errno != EEXIST) return -1;
    int dir = open(OPEN_REQUEST, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return -1;
    struct stat st;
    if (fstat(dir, &st) != 0 || st.st_uid != geteuid() || (st.st_mode & 077)) {
        close(dir); errno = EPERM; return -1;
    }
    int queued = 0;
    DIR *d = fdopendir(dup(dir));
    struct dirent *e;
    while (d && (e = readdir(d))) queued += !strncmp(e->d_name, "req-", 4);
    if (d) closedir(d);
    if (queued >= OPEN_REQUEST_MAX) { close(dir); errno = EAGAIN; return -1; }
    clock_gettime(CLOCK_MONOTONIC, &now);
    unsigned long long mono = (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;
    unsigned salt = (unsigned)getpid() ^ (unsigned)now.tv_nsec ^ (++serial * 2654435761U);
    snprintf(tmp, sizeof tmp, ".tmp-%ld-%llu-%08x", (long)getpid(), mono, salt);
    int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { close(dir); return -1; }
    int ok = write(fd, data, (size_t)n) == n && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    for (int tries = 0; ok && tries < 16; tries++) {
        snprintf(final, sizeof final, "req-%020llu-%ld-%08x", mono, (long)getpid(), salt + (unsigned)tries);
        if (renameat2(dir, tmp, dir, final, RENAME_NOREPLACE) == 0) break;
        if ((errno == EINVAL || errno == ENOSYS) && linkat(dir, tmp, dir, final, 0) == 0) {
            unlinkat(dir, tmp, 0);
            break;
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

struct rule_list { char (*types)[OPEN_TYPE], (*values)[OPEN_NAME]; int count, max; };

static void collect_rule(const char *key, const char *value, void *arg)
{
    struct rule_list *r = arg;
    if (r->count >= r->max) return;
    base_copy_z(r->types[r->count], OPEN_TYPE, key);
    base_copy_z(r->values[r->count++], OPEN_NAME, value);
}

int open_rules(char types[][OPEN_TYPE], char values[][OPEN_NAME], int max)
{
    base_window_owner_invalidate();
    struct rule_list r = { types, values, 0, max };
    conf_kv_read(OPEN_RULES, collect_rule, &r);
    return r.count;
}
#endif /* CONFIG_GIO */
