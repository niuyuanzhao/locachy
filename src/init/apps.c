/* Container jobs never own DRM or borrow home's control socket. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* struct ucred, SCM_CREDENTIALS: the session owners' peers */
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif

#include "base.h"
#include "file-io.h"
#include "apps.h"

#define MAX_APPS 48
#ifndef APP_CONF
#define APP_CONF CONTAINERS_CONF
#endif
#ifndef APP_RUN
#define APP_RUN "/run/locachy/apps"
#endif
#ifndef APP_TOOL
#define APP_TOOL "/usr/local/bin/locachy-app"
#endif
#ifndef APP_CGROUP_ROOT
#define APP_CGROUP_ROOT "/sys/fs/cgroup"
#endif
#ifndef APP_DISPLAY
#define APP_DISPLAY "/run/user/0/locachy-0"
#endif
#ifndef APP_DISPLAY_READY
#define APP_DISPLAY_READY "/run/user/0/wayland-0"
#endif
/* Host programs shown as managed windows on the shared display
 * (apps_window_open): fixed executables, no recipe or configuration. */
#ifndef APP_NATIVE_DIR
#define APP_NATIVE_DIR "/usr/local/bin"
#endif
#ifndef APP_MIXER_COMMAND
#define APP_MIXER_COMMAND "/usr/bin/wiremix"
#endif
#ifndef APP_BLUETOOTH_COMMAND
#define APP_BLUETOOTH_COMMAND "/usr/bin/bluetui"
#endif
#ifndef APP_NETWORK_COMMAND
#define APP_NETWORK_COMMAND "/usr/bin/nmtui"
#endif
#ifndef APP_TERM_COMMAND
#define APP_TERM_COMMAND "/usr/local/lib/locachy/user-shell"
#endif
#ifndef APP_CLIPBOARD
#define APP_CLIPBOARD "/usr/local/lib/locachy/clipboard"
#endif
#ifndef APP_WAYLAND_RUNTIME
#define APP_WAYLAND_RUNTIME "/run/user/0"
#endif
#ifndef APP_WAYLAND_SOCKET
#define APP_WAYLAND_SOCKET "wayland-0"
#endif
#ifndef APP_WINDOW_CONTROL
#define APP_WINDOW_CONTROL "/run/user/0/locachy-control.sock"
#endif
#define MAX_NATIVE 16
/* The descriptors a native window inherits: it writes one byte to the first
 * once its first window is configured and drawn; it reads requests ("page
 * NAME") from the second until end of file. */
#define NATIVE_READY_FD 3
#define NATIVE_REQUEST_FD 4
#define FD_TEXT(n) FD_TEXT_(n)
#define FD_TEXT_(n) #n

/* What a native window may be given: nothing, a file (view: one it can read;
 * none: its chooser), a folder (files: none, the home) or a settings page. */
enum { TARGET_NONE, TARGET_FILE, TARGET_FOLDER, TARGET_PAGE };

struct native_program {
    const char *program, *title, *binary, *argument; /* argument: fixed (the mixer's command) */
    int single;   /* one window: another request raises it (and changes its page) */
    int target;
    int floating; /* centered always-on-top overlay (wlr-layer-shell on Wayland); second request toggles closed */
};

static const struct native_program natives[] = {
    { "view", "View", APP_NATIVE_DIR "/view", NULL, 0, TARGET_FILE, 0 },
    { "edit", "Edit", APP_NATIVE_DIR "/edit", NULL, 0, TARGET_FILE, 0 },
    { "archive", "Archive", APP_NATIVE_DIR "/archive", NULL, 0, TARGET_FILE, 0 },
    { "files", "Files", APP_NATIVE_DIR "/files", NULL, 0, TARGET_FOLDER, 0 },
    { "settings", "Settings", APP_NATIVE_DIR "/settings", NULL, 1, TARGET_PAGE, 0 },
    { "packages", "Packages", APP_NATIVE_DIR "/packages", NULL, 1, TARGET_NONE, 0 },
    { "firmware", "Firmware", APP_NATIVE_DIR "/firmware", NULL, 1, TARGET_NONE, 0 },
    { "mixer", "Mixer", APP_NATIVE_DIR "/term", APP_MIXER_COMMAND, 1, TARGET_NONE, 0 },
    { "bluetooth", "Bluetooth", APP_NATIVE_DIR "/term", APP_BLUETOOTH_COMMAND, 1, TARGET_NONE, 0 },
    { "network", "Network", APP_NATIVE_DIR "/term", APP_NETWORK_COMMAND, 1, TARGET_NONE, 0 },
    { "term", "Terminal", APP_NATIVE_DIR "/term", APP_TERM_COMMAND, 0, TARGET_NONE, 0 },
    { "search", "Search", APP_NATIVE_DIR "/search", NULL, 1, TARGET_NONE, 1 },
    { "extdisplay", "Extended display", APP_NATIVE_DIR "/extdisplay", NULL, 1, TARGET_NONE, 0 },
};

static const char *const settings_pages[] = { "network", "power", "devices", "date-time", "hardware" };

struct app {
    char name[64];
    pid_t launcher, job;
    unsigned long long generation, launcher_generation, job_generation;
    int want_start, own_tor, cancelling, conf_missing;
    char pending[16], error[240];
    char target[1024]; /* to open when it has started (apps_open) */
    double deadline;
    /* A native window (apps_window_open): its program, which is the launcher
     * itself, its readiness and request pipes (-1 when closed). It has no
     * configuration file; it is forgotten once nothing of it runs. */
    const struct native_program *native;
    int ready_fd, request_fd, seen_ready, session_owner;
};

static struct app apps[MAX_APPS];
static int count;
#define PENDING(app, what) (strcmp((app)->pending, what) == 0)

/* value into the file at path (relative to directory dir, or AT_FDCWD). */
static void write_value(int dir, const char *path, const char *value)
{
    int fd = openat(dir, path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, value, strlen(value)) < 0) {
        }
        close(fd);
    }
}

/* APP_CGROUP_ROOT/app_NAME, or file in it (NULL: the directory itself). */
#define CG_PATH_MAX (sizeof APP_CGROUP_ROOT + 96)
static char *cg_path(char *out, const char *name, const char *file)
{
    snprintf(out, CG_PATH_MAX, APP_CGROUP_ROOT "/app_%.63s%s%s", name, file ? "/" : "", file ? file : "");
    return out;
}

/* value into file of app_NAME: cgroup.freeze; cgroup.kill, which ends
 * everything left of it (also descendants in sessions of their own). */
static void cg_write(const struct app *app, const char *file, const char *value)
{
    char path[CG_PATH_MAX];
    write_value(AT_FDCWD, cg_path(path, app->name, file), value);
}

/* Its cgroup.events values (base's one reader): 0 when absent. */
static int populated(const struct app *app)
{
    char path[CG_PATH_MAX];
    return cgroup_populated(cg_path(path, app->name, "cgroup.events"));
}

static int frozen(const struct app *app)
{
    char path[CG_PATH_MAX];
    return cgroup_frozen(cg_path(path, app->name, "cgroup.events"));
}

/* The answer to a request: why says fmt's text; returns result. */
static __attribute__((format(printf, 4, 5))) int answer(char *why, size_t size, int result, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, size, fmt, ap);
    va_end(ap);
    return result;
}

/* Policy owners are independent of the window registry (direct frames use
 * them too). The socket is only a capability to ask; every message is also
 * authenticated against the bound live process and real cgroup inode. */
#define MAX_OWNERS 64
#ifndef APP_PROC
#define APP_PROC "/proc" /* the peers' cgroups (a test's fixture files) */
#endif
#ifndef APP_SESSION_UID
#define APP_SESSION_UID 0 /* the frontends': root, as the direct and window programs run */
#endif
struct session_owner {
    int used, fd, directory, pidfd, inhibited, allowed, cancelled, revoking, suspended;
    int holding; /* a live link (base_session_hold): process 1 does not freeze it */
    pid_t pid;
    unsigned long long epoch;
    char cgroup[192];
};
static struct session_owner owners[MAX_OWNERS];
/* The owner whose holding session owns authoritative Caps Lock ("caps" in
 * owner_read): released when it stops holding or closes. -1: nobody. */
static int caps_owner = -1;
static int sessions_locked;

static int owner_frozen(const struct session_owner *o)
{
    char text[128]; /* unreadable: frozen (the bound directory, not a path) */
    int fd = openat(o->directory, "cgroup.events", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd >= 0 ? read(fd, text, sizeof text - 1) : -1;
    if (fd >= 0) close(fd);
    if (n <= 0) return 1;
    text[n] = 0;
    char *p = strstr(text, "frozen ");
    return p ? atoi(p + 7) : 0;
}

static void owner_policy(struct session_owner *o)
{
    char text[96];
    int n = snprintf(text, sizeof text, "policy %llu %d", o->epoch, o->allowed);
    (void)send(o->fd, text, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT);
}

void apps_session_close(int owner)
{
    if (owner < 0 || owner >= MAX_OWNERS || !owners[owner].used) return;
    if (caps_owner == owner) { caps_owner = -1; init_session_caps_release(); }
    struct session_owner *o = &owners[owner];
    close(o->fd);
    close(o->directory);
    if (o->pidfd >= 0) close(o->pidfd);
    memset(o, 0, sizeof *o);
}

int apps_session_create(const char *cgroup, int *child)
{
    int i, sv[2], yes = 1;
    for (i = 0; i < MAX_OWNERS && owners[i].used; i++) {}
    if (i == MAX_OWNERS || strlen(cgroup) >= sizeof owners[i].cgroup) return -1;
    int dir = open(cgroup, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return -1;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) { close(dir); return -1; }
    if (setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &yes, sizeof yes) < 0) {
        close(dir); close(sv[0]); close(sv[1]); return -1;
    }
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    owners[i] = (struct session_owner){ .used = 1, .fd = sv[0], .directory = dir,
        .pidfd = -1, .epoch = 1 };
    snprintf(owners[i].cgroup, sizeof owners[i].cgroup, "%s", cgroup);
    *child = sv[1];
    return i;
}

void apps_session_bind(int owner, pid_t pid)
{
    if (owner < 0 || owner >= MAX_OWNERS || !owners[owner].used) return;
    struct session_owner *o = &owners[owner];
    o->pid = pid;
    o->pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    o->allowed = !sessions_locked && !owner_frozen(o);
    owner_policy(o);
}

static int owner_peer(const struct session_owner *o, const struct ucred *cred)
{
    if (!cred || cred->pid != o->pid || cred->uid != APP_SESSION_UID) return 0;
    if (o->pidfd < 0 || syscall(SYS_pidfd_send_signal, o->pidfd, 0, NULL, 0) < 0) return 0;
    char path[256], text[512];
    snprintf(path, sizeof path, APP_PROC "/%d/cgroup", (int)o->pid);
    FILE *f = fopen(path, "re");
    int ok = f && fgets(text, sizeof text, f) && strncmp(text, "0::/", 4) == 0;
    if (f) fclose(f);
    if (!ok) return 0;
    text[strcspn(text, "\r\n")] = 0;
    snprintf(path, sizeof path, APP_CGROUP_ROOT "%.200s", text + 3);
    struct stat bound, current;
    return fstat(o->directory, &bound) == 0 && stat(path, &current) == 0 &&
        bound.st_dev == current.st_dev && bound.st_ino == current.st_ino;
}

#ifndef APP_HOLD_EXE
#define APP_HOLD_EXE "/usr/local/bin/extdisplay" /* the one program a live link keeps running */
#endif
/* Only the extended display's frontend may hold: any other program asking
 * not to be frozen would run on hidden. Its executable, as the kernel has it. */
static int owner_may_hold(const struct session_owner *o)
{
    char path[64], exe[256];
    snprintf(path, sizeof path, APP_PROC "/%d/exe", (int)o->pid);
    ssize_t n = readlink(path, exe, sizeof exe - 1);
    if (n <= 0) return 0;
    exe[n] = 0;
    return strcmp(exe, APP_HOLD_EXE) == 0;
}

static void owner_read(int i)
{
    struct session_owner *o = &owners[i];
    char text[160];
    struct iovec v = { .iov_base = text, .iov_len = sizeof text - 1 };
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int) * 8)]; } space;
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = space.bytes, .msg_controllen = sizeof space.bytes };
    ssize_t n = recvmsg(o->fd, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) { apps_session_close(i); return; }
    struct ucred cred = {0};
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET) continue;
        if (c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len == CMSG_LEN(sizeof cred)) memcpy(&cred, CMSG_DATA(c), sizeof cred);
        if (c->cmsg_type == SCM_RIGHTS) {
            int *fds = (int *)CMSG_DATA(c);
            for (size_t k = 0; k < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); k++) close(fds[k]);
        }
    }
    if ((m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || !owner_peer(o, &cred)) {
        apps_session_close(i); return;
    }
    text[n] = 0;
    int held, held_end = 0;
    if (sscanf(text, "hold %d%n", &held, &held_end) == 1 && !text[held_end] && (held == 0 || held == 1)) {
        o->holding = held && owner_may_hold(o); /* a report from the authenticated owner: no answer */
        if (!o->holding && caps_owner == i) { caps_owner = -1; init_session_caps_release(); }
        return;
    }
    unsigned long long id, epoch;
    char verb[24]; int value, end = 0, ok = 0;
    if (sscanf(text, "%23s %llu %llu %d%n", verb, &id, &epoch, &value, &end) != 4 || text[end]) return;
    int allowed = !sessions_locked && !owner_frozen(o) && !o->revoking;
    if (allowed != o->allowed) { o->allowed = allowed; o->inhibited = o->cancelled = 0; o->epoch++; owner_policy(o); }
    if (!strcmp(verb, "caps")) {
        if (value < -1 || value > 1) return;
        if (epoch == o->epoch && owner_may_hold(o) && (value < 0 || (o->allowed && o->cancelled))) {
            int st = init_session_caps(value);
            if (st == 0 || st == 1) {
                ok = st + 1;
                if (value >= 0) caps_owner = i;
            }
        }
    } else if (value != 0 && value != 1) {
        return;
    } else if (epoch == o->epoch) {
        if (!strcmp(verb, "cancelled")) { o->cancelled = 1; o->revoking = 0; ok = 1; }
        else if (!strcmp(verb, "inhibit") && (!value || (o->allowed && o->cancelled))) { o->inhibited = value; ok = 1; }
        else if (!strcmp(verb, "display") && (value || (o->allowed && o->cancelled))) ok = 1;
    }
    int len = snprintf(text, sizeof text, "result %llu %llu %d", id, o->epoch, ok);
    (void)send(o->fd, text, (size_t)len, MSG_NOSIGNAL | MSG_DONTWAIT);
}

void apps_sessions_revoke(const char *cgroup)
{
    int pending = 0;
    for (int i = 0; i < MAX_OWNERS; i++) {
        struct session_owner *o = &owners[i];
        if (!o->used || (cgroup && strcmp(cgroup, o->cgroup))) continue;
        o->inhibited = o->allowed = o->cancelled = 0;
        o->revoking = 1;
        o->epoch++;
        owner_policy(o);
        pending = 1;
    }
    if (!pending) return;
    double until = uptime() + .25;
    for (;;) {
        struct pollfd p[MAX_OWNERS];
        int idx[MAX_OWNERS];
        int n = 0;
        for (int i = 0; i < MAX_OWNERS; i++) {
            if (owners[i].used && owners[i].revoking) {
                p[n] = (struct pollfd){ .fd = owners[i].fd, .events = POLLIN };
                idx[n++] = i;
            }
        }
        if (n == 0) return;
        double left_s = until - uptime();
        if (left_s <= 0) break;
        int ms = (int)(left_s * 1000.0) + 1;
        if (ms > 250) ms = 250;
        int r = poll(p, (nfds_t)n, ms);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        for (int k = 0; k < n; k++) {
            if (p[k].revents) owner_read(idx[k]);
        }
    }
    for (int i = 0; i < MAX_OWNERS; i++) {
        struct session_owner *o = &owners[i];
        if (o->used && o->revoking) {
            write_value(o->directory, "cgroup.kill", "1");
            apps_session_close(i);
        }
    }
}

void apps_sessions_locked(int locked)
{
    sessions_locked = locked;
    if (locked) apps_sessions_revoke(NULL);
    else for (int i = 0; i < MAX_OWNERS; i++) if (owners[i].used) {
        owners[i].allowed = !owner_frozen(&owners[i]); owners[i].epoch++; owner_policy(&owners[i]);
    }
}

int apps_session_holding(const char *cgroup)
{
    for (int i = 0; i < MAX_OWNERS; i++) {
        const struct session_owner *o = &owners[i];
        if (o->used && o->holding && cgroup && strcmp(cgroup, o->cgroup) == 0) return 1;
    }
    return 0;
}

int apps_sessions_poll(struct pollfd *p, int max)
{
    int n = 0;
    for (int i = 0; i < MAX_OWNERS && n < max; i++) if (owners[i].used) {
        p[n++] = (struct pollfd){ .fd = owners[i].fd, .events = POLLIN };
        if (owners[i].pidfd >= 0 && n < max) p[n++] = (struct pollfd){ .fd = owners[i].pidfd, .events = POLLIN };
    }
    return n;
}

void apps_sessions_dispatch(const struct pollfd *p, int n)
{
    for (int i = 0; i < MAX_OWNERS; i++) if (owners[i].used) for (int k = 0; k < n; k++) {
        if (!p[k].revents) continue;
        if (p[k].fd == owners[i].pidfd) { apps_session_close(i); break; }
        if (p[k].fd == owners[i].fd) { owner_read(i); break; }
    }
}

int apps_sleep_inhibited(void)
{
    for (int i = 0; i < MAX_OWNERS; i++) if (owners[i].used && owners[i].inhibited &&
        owners[i].allowed && !sessions_locked && !owner_frozen(&owners[i])) return 1;
    return 0;
}

static int valid_name(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n >= sizeof apps[0].name || !isalnum((unsigned char)name[0])) {
        return 0;
    }
    for (const char *p = name; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') {
            return 0;
        }
    }
    return strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

static struct app *lookup(const char *name)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(apps[i].name, name) == 0) {
            return &apps[i];
        }
    }
    return NULL; /* every registered name is valid: an invalid one finds none */
}

/* An operation of it runs or waits, or something of it runs. */
static int active(const struct app *app)
{
    return app->launcher || app->job || app->want_start || app->pending[0] || populated(app);
}

static int conf_watch_fd = -1;
static int run_watch_fd = -1;
static int conf_dirty = 1;
static int conf_stat_valid;
static ino_t conf_ino;
static struct timespec conf_mtime, conf_ctime;
static int cgroup2_real = -1;

static int is_real_cgroup2(void)
{
    if (cgroup2_real < 0) {
        struct statfs fs;
        cgroup2_real = statfs(APP_CGROUP_ROOT, &fs) == 0 &&
                       (unsigned long)fs.f_type == CGROUP2_SUPER_MAGIC;
    }
    return cgroup2_real;
}

/* *fd: a new inotify watch on directory dir's entries (APP_CONF, APP_RUN);
 * -1 when there is none. */
static void watch_arm(int *fd, const char *dir)
{
    if (*fd >= 0) close(*fd);
    *fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (*fd >= 0 && inotify_add_watch(*fd, dir, IN_ONLYDIR | IN_CREATE | IN_DELETE |
                                      IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB |
                                      IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
        close(*fd);
        *fd = -1;
    }
}

/* Read what the watch *fd on dir has queued: 1 when anything changed or the
 * watch failed (then closed), 0 otherwise. A directory that went is watched
 * anew. */
static int watch_drain(int *fd, const char *dir)
{
    if (*fd < 0) return 0;
    union { struct inotify_event align; char bytes[2048]; } buf;
    int rearm = 0, changed = 0;
    for (;;) {
        ssize_t n = read(*fd, buf.bytes, sizeof buf.bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) {
            close(*fd);
            *fd = -1;
            return 1;
        }
        changed = 1;
        for (size_t i = 0; i < (size_t)n;) {
            const struct inotify_event *e = (const void *)(buf.bytes + i);
            if (e->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED | IN_Q_OVERFLOW)) {
                rearm = 1;
            }
            i += sizeof *e + e->len;
        }
    }
    if (rearm) watch_arm(fd, dir);
    return changed;
}

static void native_forget(struct app *app)
{
    char cg[CG_PATH_MAX];
    if (app->ready_fd >= 0) close(app->ready_fd);
    if (app->request_fd >= 0) close(app->request_fd);
    if (app->session_owner >= 0) apps_session_close(app->session_owner);
    app->session_owner = -1;
    app->ready_fd = app->request_fd = -1;
    rmdir(cg_path(cg, app->name, NULL)); /* empty now; a cgroup still in use stays */
}

/* The containers there are: APP_CONF/NAME.conf. One whose configuration has
 * gone is forgotten once nothing of it runs. A native window has none: it is
 * forgotten once nothing of it runs, unless it failed (home shows why until
 * it is stopped). Container config scans are cached via inotify + stat(). */
static void discover(void)
{
    if (watch_drain(&conf_watch_fd, APP_CONF)) conf_dirty = 1;
    struct stat dir_st;
    int has_dir = stat(APP_CONF, &dir_st) == 0 && S_ISDIR(dir_st.st_mode);
    if (conf_watch_fd < 0) {
        if (has_dir) {
            watch_arm(&conf_watch_fd, APP_CONF);
        }
        /* Fallback when apps_init() was not called or inotify failed. */
        if (!has_dir || !conf_stat_valid || dir_st.st_ino != conf_ino ||
            dir_st.st_mtim.tv_sec != conf_mtime.tv_sec || dir_st.st_mtim.tv_nsec != conf_mtime.tv_nsec ||
            dir_st.st_ctim.tv_sec != conf_ctime.tv_sec || dir_st.st_ctim.tv_nsec != conf_ctime.tv_nsec) {
            conf_dirty = 1;
        }
    } else if (has_dir && (!conf_stat_valid || dir_st.st_ino != conf_ino)) {
        conf_dirty = 1;
        watch_arm(&conf_watch_fd, APP_CONF);
    } else if (!has_dir && conf_stat_valid) {
        conf_dirty = 1;
    }

    for (int i = 0; i < count;) {
        struct app *app = &apps[i];
        if (!app->native && (conf_dirty || app->conf_missing)) {
            char path[256];
            struct stat st;
            snprintf(path, sizeof path, "%s/%s.conf", APP_CONF, app->name);
            app->conf_missing = stat(path, &st) != 0;
        }
        if (app->native ? app->error[0] || active(app) : !app->conf_missing || active(app)) {
            i++;
            continue;
        }
        if (app->native) native_forget(app);
        *app = apps[--count];
    }
    if (!conf_dirty) {
        return;
    }
    if (has_dir) {
        conf_ino = dir_st.st_ino;
        conf_mtime = dir_st.st_mtim;
        conf_ctime = dir_st.st_ctim;
        conf_stat_valid = 1;
    } else {
        conf_stat_valid = 0;
    }
    conf_dirty = 0;
    DIR *dir = opendir(APP_CONF);
    struct dirent *entry;
    while (dir && (entry = readdir(dir)) != NULL) {
        char name[64], path[256];
        struct stat st;
        size_t len = strlen(entry->d_name);
        if (len <= 5 || len - 5 >= sizeof name || strcmp(entry->d_name + len - 5, ".conf") != 0) {
            continue;
        }
        snprintf(name, sizeof name, "%.*s", (int)(len - 5), entry->d_name);
        if (!valid_name(name) || lookup(name) || count == MAX_APPS) {
            continue;
        }
        snprintf(path, sizeof path, "%s/%s", APP_CONF, entry->d_name);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        /* A slot a forgotten entry left: all of it new. */
        apps[count] = (struct app){ .ready_fd = -1, .request_fd = -1, .session_owner = -1 };
        memcpy(apps[count++].name, name, sizeof name);
    }
    if (dir) {
        closedir(dir);
    }
}

/* The shared display said display-ready (seat: its sockets, and X11 once
 * labwc's xinitrc has published it, when Xwayland is installed) for the
 * display socket it has now, by its inode: a new session's socket waits for
 * its own message. Its sockets alone come first: a program started then
 * finds no X11. */
static ino_t announced;

void apps_display_ready(void)
{
    struct stat st;
    announced = stat(APP_DISPLAY_READY, &st) == 0 ? st.st_ino : 0;
}

static int display_ready(void)
{
    struct stat st;
    return announced && access(APP_DISPLAY, F_OK) == 0 && stat(APP_DISPLAY_READY, &st) == 0 &&
           st.st_ino == announced;
}

/* app's pending operation ("": none) and its deadline seconds from now (0: none). */
static void set_pending(struct app *app, const char *pending, int seconds)
{
    snprintf(app->pending, sizeof app->pending, "%s", pending);
    app->deadline = seconds ? uptime() + seconds : 0;
}

/* pid runs app's operation of this generation: the start's launcher (which
 * becomes the application) or a job; pending (NULL: as it is) until seconds
 * from now. */
static void begin(struct app *app, pid_t pid, int launcher, const char *pending, int seconds)
{
    *(launcher ? &app->launcher : &app->job) = pid;
    *(launcher ? &app->launcher_generation : &app->job_generation) = app->generation;
    if (pending) set_pending(app, pending, seconds);
}

/* No display yet: apps_tick starts app once the display is ready. */
static int start_later(struct app *app, char *why, size_t size)
{
    app->want_start = 1;
    app->error[0] = '\0';
    set_pending(app, "starting", 25);
    return answer(why, size, 0, "start accepted");
}

/* app's operation failed: the reason is its error, for home to show. */
static __attribute__((format(printf, 2, 3))) void failure(struct app *app, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(app->error, sizeof app->error, fmt, ap);
    va_end(ap);
    app->want_start = app->own_tor = 0;
    app->target[0] = '\0';
    set_pending(app, "", 0);
    say("apps: %s: %s", app->name, app->error);
}

static pid_t launch(struct app *app, const char *action);
static pid_t native_job(struct app *app, const char *action);
/* A launcher that lives outside app_NAME: one still waiting to enter it (for
 * the app's lock behind a build, also after its start timed out), or one
 * cleaning up after its application ended. It is an operation of the app
 * until it is reaped: nothing else starts meanwhile, and a stop ends it. */
static int launcher_outside(const struct app *app)
{
    return app->launcher > 0 && !populated(app);
}
/* A container stopped while another of its operations is pending: that
 * operation's helper (never inside app_NAME) ends now, and so does a launcher
 * that has put nothing in app_NAME yet (one waiting for the app's lock behind
 * a build), with its whole session. Their late exits belong to an old
 * generation. A launcher whose app already runs is stopped as usual (the stop
 * helper waits for its lock). 1: the stop helper starts once they are reaped
 * (apps_tick); 0: nothing to wait for, stop now. */
static int cancel_pending(struct app *app)
{
    int wait = 0;
    app->want_start = app->own_tor = 0;
    app->target[0] = app->error[0] = 0;
    set_pending(app, "", 0);
    if (app->job > 0) {
        kill(-app->job, SIGKILL);
        kill(app->job, SIGKILL);
        wait = 1;
    }
    if (launcher_outside(app)) {
        kill(-app->launcher, SIGKILL);
        kill(app->launcher, SIGKILL);
        wait = 1;
    }
    if (wait) {
        app->generation++; /* the ended ones are old: apps_reap ignores them */
        app->cancelling = 1;
        set_pending(app, "stopping", 12);
    }
    return wait;
}

void apps_init(void)
{
    mkdir("/run/locachy", 0755);
    mkdir(APP_RUN, 0700);
    watch_arm(&conf_watch_fd, APP_CONF);
    watch_arm(&run_watch_fd, APP_RUN);
    conf_dirty = 1;
    discover();
}

/* Thaw a frozen native window's cgroup (its freeze is native_job's, through
 * the clipboard service; a container's freeze and resume are locachy-app's
 * alone, which also continues a paused VM). On real cgroup2, wait on
 * inotify(cgroup.events) for the kernel's thaw event (usually <1 ms), bounded
 * at 200 ms; on non-cgroup2 test fixtures, check once and return at once. */
static void native_thaw(const struct app *app)
{
    char path[CG_PATH_MAX];
    int ev_watch = is_real_cgroup2() ? inotify_init1(IN_NONBLOCK | IN_CLOEXEC) : -1;
    if (ev_watch >= 0 && inotify_add_watch(ev_watch, cg_path(path, app->name, "cgroup.events"),
                                           IN_MODIFY | IN_DELETE_SELF) < 0) {
        close(ev_watch);
        ev_watch = -1;
    }
    cg_write(app, "cgroup.freeze", "0");
    double until = uptime() + 0.2;
    while (is_real_cgroup2() && frozen(app)) {
        double left_s = until - uptime();
        if (left_s <= 0) break;
        int ms = (int)(left_s * 1000.0) + 1;
        if (ev_watch >= 0) {
            struct pollfd p = { .fd = ev_watch, .events = POLLIN };
            int r = poll(&p, 1, ms > 50 ? 50 : ms);
            if (r > 0) {
                char buf[512];
                while (read(ev_watch, buf, sizeof buf) > 0) {}
            } else if (r < 0 && errno != EINTR) {
                break;
            }
        } else {
            usleep(1000);
        }
    }
    if (ev_watch >= 0) close(ev_watch);
}

/* The program of a native window, in a cgroup of its own, as root (as the
 * direct programs are), with only the shared display's own Wayland socket and
 * the backend chosen explicitly: never process 1's control socket, a lease of
 * screens or input devices. */
/* fork(); the child (0) is in a session of its own with no signal blocked,
 * reads /dev/null and writes APP_RUN/NAME.log (truncated first: fresh). */
static pid_t fork_logged(const struct app *app, int fresh)
{
    char log_path[sizeof APP_RUN + 80];
    snprintf(log_path, sizeof log_path, APP_RUN "/%s.log", app->name);
    int fd = fresh ? open(log_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    if (fd >= 0) close(fd);
    pid_t pid = fork();
    if (pid != 0) return pid;
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    setsid();
    int in = open("/dev/null", O_RDONLY | O_CLOEXEC);
    int out = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (in >= 0) dup2(in, STDIN_FILENO);
    if (out >= 0) {
        dup2(out, STDOUT_FILENO);
        dup2(out, STDERR_FILENO);
    }
    return 0;
}

static pid_t launch_native(struct app *app)
{
    const struct native_program *p = app->native;
    char cg[CG_PATH_MAX];
    int pipes[4] = { -1, -1, -1, -1 }, *ready = pipes, *request = pipes + 2;
    if (mkdir(cg_path(cg, app->name, NULL), 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    int session_child = -1, owner = -1;
    if (pipe2(ready, O_CLOEXEC) < 0 || pipe2(request, O_CLOEXEC) < 0 ||
        (!strcmp(p->program, "extdisplay") && (owner = apps_session_create(cg, &session_child)) < 0)) {
        for (int k = 0; k < 4; k++) if (pipes[k] >= 0) close(pipes[k]);
        return -1;
    }
    pid_t pid = fork_logged(app, 1);
    if (pid == 0) {
        char path[CG_PATH_MAX];
        int procs = open(cg_path(path, app->name, "cgroup.procs"), O_WRONLY | O_CLOEXEC);
        if (procs < 0 || write(procs, "0", 1) != 1) {
            dprintf(2, "apps: cannot enter %s: %s\n", cg, strerror(errno));
            _exit(125);
        }
        close(procs);
        /* Out of the way of the fixed numbers first (dup2 onto another
         * number clears close-on-exec only on the copy). */
        int s = session_child >= 0 ? fcntl(session_child, F_DUPFD_CLOEXEC, 10) : -1;
        if (session_child >= 0 && (s < 0 || dup2(s, 5) < 0)) _exit(125);
        if (session_child >= 0) setenv("LOCACHY_SESSION_FD", "5", 1);
        else unsetenv("LOCACHY_SESSION_FD");
        int r = fcntl(ready[1], F_DUPFD_CLOEXEC, 10), q = fcntl(request[0], F_DUPFD_CLOEXEC, 10);
        if (r < 0 || q < 0 || dup2(r, NATIVE_READY_FD) < 0 || dup2(q, NATIVE_REQUEST_FD) < 0) {
            dprintf(2, "apps: cannot pass the window descriptors: %s\n", strerror(errno));
            _exit(125);
        }
        unsetenv("LOCACHY_CONTROL");
        unsetenv("LOCACHY_WAYLAND_DISPLAY");
        unsetenv("WAYLAND_SOCKET");
        unsetenv("DISPLAY");
        setenv("LOCACHY_BACKEND", "wayland", 1);
        setenv("XDG_RUNTIME_DIR", APP_WAYLAND_RUNTIME, 1);
        setenv("WAYLAND_DISPLAY", APP_WAYLAND_SOCKET, 1);
        setenv("LOCACHY_WINDOW_TITLE", p->title, 1);
        setenv("LOCACHY_WINDOW_APP_ID", app->name, 1);
        if (p->floating) setenv("LOCACHY_WINDOW_FLOATING", "1", 1);
        else unsetenv("LOCACHY_WINDOW_FLOATING");
        setenv("LOCACHY_WINDOW_READY_FD", FD_TEXT(NATIVE_READY_FD), 1);
        setenv("LOCACHY_REQUEST_FD", FD_TEXT(NATIVE_REQUEST_FD), 1);
        char page[64];
        char *argv[3] = { (char *)p->binary, NULL, NULL };
        if (p->argument) {
            argv[1] = (char *)p->argument;
        } else if (p->target == TARGET_PAGE && app->target[0]) {
            snprintf(page, sizeof page, "--page=%.40s", app->target); /* one of settings_pages */
            argv[1] = page;
        } else if ((p->target == TARGET_FILE || p->target == TARGET_FOLDER) && app->target[0]) {
            argv[1] = app->target;
        }
        execv(p->binary, argv);
        dprintf(2, "apps: exec %s: %s\n", p->binary, strerror(errno));
        _exit(127);
    }
    close(ready[1]);
    close(request[0]);
    if (session_child >= 0) close(session_child);
    if (pid < 0) {
        apps_session_close(owner);
        close(ready[0]);
        close(request[1]);
        return -1;
    }
    app->session_owner = owner;
    fcntl(ready[0], F_SETFL, O_NONBLOCK);
    fcntl(request[1], F_SETFL, O_NONBLOCK);
    if (app->ready_fd >= 0) close(app->ready_fd);
    if (app->request_fd >= 0) close(app->request_fd);
    app->ready_fd = ready[0];
    app->request_fd = request[1];
    app->seen_ready = 0;
    return pid;
}

void apps_tick(void)
{
    if (watch_drain(&conf_watch_fd, APP_CONF)) conf_dirty = 1;
    watch_drain(&run_watch_fd, APP_RUN);
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        if (app->cancelling) {
            /* What was killed has been reaped; a launcher whose application
             * runs in app_NAME is the stop helper's to end. */
            if (!app->job && !launcher_outside(app)) {
                app->cancelling = 0;
                pid_t pid = app->native ? native_job(app, "stop") : launch(app, "stop");
                if (pid < 0) failure(app, "cannot finish cancelling application start");
                else begin(app, pid, 0, NULL, 0);
            }
            continue;
        }
        if (app->want_start && display_ready()) {
            app->want_start = 0;
            pid_t pid = app->native ? launch_native(app) : launch(app, app->target[0] ? "open" : "start");
            if (pid < 0) {
                failure(app, app->native ? "cannot start the window's program" : "cannot start container operation");
                continue;
            }
            begin(app, pid, 1, NULL, 0);
        }
        if (app->native) {
            /* A native window started when its program says it has drawn its
             * window. A program that closes the descriptor without that while
             * it still runs has no window to show: it ends. */
            char byte;
            ssize_t n = app->ready_fd >= 0 ? read(app->ready_fd, &byte, 1) : -1;
            if (app->ready_fd >= 0 && (n >= 0 || (errno != EAGAIN && errno != EINTR))) {
                close(app->ready_fd); /* the byte, EOF, or fatal fd error */
                app->ready_fd = -1;
                if (n > 0) {
                    app->seen_ready = 1;
                    if (app->session_owner >= 0) apps_session_bind(app->session_owner, app->launcher);
                } else if (app->launcher && PENDING(app, "starting")) {
                    failure(app, "no window was shown; inspect " APP_RUN "/%.63s.log", app->name);
                    cg_write(app, "cgroup.kill", "1");
                }
            }
            if (PENDING(app, "starting") && app->seen_ready && app->launcher) set_pending(app, "", 0);
            if (PENDING(app, "starting") && !app->launcher && !app->want_start && !app->seen_ready) {
                failure(app, "the program ended before showing a window; inspect " APP_RUN "/%.63s.log", app->name);
                cg_write(app, "cgroup.kill", "1");
            }
        } else {
            char ready[sizeof APP_RUN + 80];
            snprintf(ready, sizeof ready, APP_RUN "/%s.ready", app->name);
            if (PENDING(app, "starting") && access(ready, F_OK) == 0 && populated(app)) set_pending(app, "", 0);
            if (!app->want_start && PENDING(app, "starting") && !app->launcher && !populated(app)) {
                failure(app, "application exited before becoming ready");
            }
        }
        if (PENDING(app, "stopping") && !app->job && !app->launcher && !populated(app)) set_pending(app, "", 0);
        if (app->deadline > 0 && uptime() >= app->deadline) {
            int window = app->native && PENDING(app, "starting"); /* no window: nothing of it stays */
            failure(app, "%s timed out; inspect " APP_RUN "/%.63s.log", app->pending, app->name);
            if (window) cg_write(app, "cgroup.kill", "1");
        }
    }
}

int apps_busy(void)
{
    for (int i = 0; i < count; i++) {
        if (apps[i].want_start || apps[i].pending[0] || apps[i].job) {
            return 1;
        }
    }
    return 0;
}

int apps_poll_fds(struct pollfd *p, int max)
{
    int n = 0;
    if (conf_watch_fd >= 0 && n < max) {
        p[n++] = (struct pollfd){ .fd = conf_watch_fd, .events = POLLIN };
    }
    if (run_watch_fd >= 0 && n < max) {
        p[n++] = (struct pollfd){ .fd = run_watch_fd, .events = POLLIN };
    }
    for (int i = 0; i < count && n < max; i++) {
        if (apps[i].native && apps[i].ready_fd >= 0) {
            p[n++] = (struct pollfd){ .fd = apps[i].ready_fd, .events = POLLIN };
        }
    }
    return n;
}

/* Milliseconds until the next app deadline, or -1 if purely event-driven.
 * When APP_RUN inotify is unavailable, falls back to 100 ms while a container
 * is starting so NAME.ready is still observed promptly. */
int apps_wait_ms(void)
{
    double soonest = -1;
    int poll_fallback = 0;
    for (int i = 0; i < count; i++) {
        const struct app *app = &apps[i];
        int busy = app->want_start || app->pending[0] || app->job > 0;
        if (!busy) {
            continue; /* a stale deadline of an idle app must never shorten the wait */
        }
        if (app->deadline > 0 && (soonest < 0 || app->deadline < soonest)) {
            soonest = app->deadline;
        }
        if (!app->native && run_watch_fd < 0 && strcmp(app->pending, "starting") == 0) {
            poll_fallback = 1;
        }
        if (strcmp(app->pending, "stopping") == 0 && app->job == 0 && app->launcher == 0) {
            poll_fallback = 1;
        }
    }
    int ms = -1;
    if (soonest > 0) {
        double left = (soonest - uptime()) * 1000.0;
        /* A passed deadline that apps_tick has not cleared yet (a cancelling
         * application waiting for its launcher, say) is looked at again in
         * 100 ms, as before: never a zero timeout, which would spin. */
        ms = left > 0 ? (int)left + 1 : 100;
    }
    if (poll_fallback && (ms < 0 || ms > 100)) {
        ms = 100;
    }
    return ms;
}

static int app_cgroup_name(const char *name)
{
    return strncmp(name, "app_", 4) == 0 && valid_name(name + 4);
}

#define DISPLAY_CGROUP_CHILDREN (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO)

/* Arm the parent first: an app created during the scan will either be found
 * here or queue another notification. cgroup2 makes cgroup.events visible
 * before it reports IN_CREATE for the cgroup. No state is sampled here. */
int apps_display_watch_open(void)
{
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC), error = 0;
    if (fd < 0) return -1;
    DIR *dir = NULL;
    if (inotify_add_watch(fd, APP_CGROUP_ROOT, IN_ONLYDIR | IN_DONT_FOLLOW |
                          IN_DELETE_SELF | IN_MOVE_SELF | DISPLAY_CGROUP_CHILDREN) < 0 ||
        !(dir = opendir(APP_CGROUP_ROOT))) {
        error = errno;
    }
    while (dir) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) { error = errno; break; }
        if (!app_cgroup_name(e->d_name)) continue;
        if (e->d_type != DT_DIR) {
            if (e->d_type != DT_UNKNOWN) continue;
            struct stat st;
            if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
                if (errno == ENOENT) continue; /* removed during the scan */
                error = errno;
                break;
            }
            if (!S_ISDIR(st.st_mode)) continue;
        }
        char path[CG_PATH_MAX];
        if (inotify_add_watch(fd, cg_path(path, e->d_name + 4, "cgroup.events"), IN_MODIFY |
                              IN_DELETE_SELF | IN_MOVE_SELF | IN_DONT_FOLLOW) < 0 && errno != ENOENT) {
            error = errno;
            break;
        }
    }
    if (dir) closedir(dir);
    if (!error) return fd;
    close(fd);
    errno = error;
    return -1;
}

int apps_display_watch_drain(int fd)
{
    union { struct inotify_event align; char bytes[4096]; } buf;
    int changed = 0, refresh = 0;
    for (;;) {
        ssize_t n = read(fd, buf.bytes, sizeof buf.bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) { if (n == 0) errno = EIO; return -1; }
        for (size_t i = 0; i < (size_t)n;) {
            const struct inotify_event *e = (const void *)(buf.bytes + i);
            if ((e->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) ||
                ((e->mask & IN_ISDIR) && (e->mask & DISPLAY_CGROUP_CHILDREN) &&
                 e->len && app_cgroup_name(e->name))) {
                refresh = 1;
            }
            if (e->mask & IN_MODIFY) changed = 1;
            i += sizeof *e + e->len;
        }
    }
    if (!refresh) return changed;

    /* Build the new watch set before the caller re-reads app state. Swap the
     * poll fd in place: now there are no stale watches on moved-out cgroups,
     * and any events that raced with the scan are queued on the new instance. */
    int next = apps_display_watch_open();
    if (next < 0) return -1;
    int replaced = dup3(next, fd, O_CLOEXEC), error = errno;
    close(next);
    if (replaced < 0) { errno = error; return -1; }
    return 1;
}

int apps_display_state(void)
{
    discover();
    int any_frozen = 0;
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        if (app->want_start || app->job > 0 || app->pending[0]) {
            return APPS_DISPLAY_ACTIVE;
        }
        if (populated(app)) {
            if (!frozen(app)) {
                return APPS_DISPLAY_ACTIVE;
            }
            any_frozen = 1;
        }
    }
    return any_frozen ? APPS_DISPLAY_FROZEN : APPS_DISPLAY_STOPPED;
}

void apps_list(char *buf, size_t size)
{
    if (!size) {
        return;
    }
    discover();
    apps_tick();
    buf[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        int pop = populated(app), frz = frozen(app);
        long long mem = 0, swap = 0; /* 0 when closed or unreadable */
        char path[CG_PATH_MAX], row[480];
        if (pop) {
            base_read_ll(cg_path(path, app->name, "memory.current"), &mem);
            base_read_ll(cg_path(path, app->name, "memory.swap.current"), &swap);
        }
        int n = snprintf(row, sizeof row, "%s\t%s\t%lld\t%lld\t%s\n", app->name,
                         app->pending[0] ? app->pending : app->error[0] ? "failed" :
                         pop ? (frz ? "frozen" : "running") : "closed", mem, swap, app->error);
        if (n < 0 || (size_t)n >= sizeof row || (size_t)n >= size - used) {
            break;
        }
        memcpy(buf + used, row, (size_t)n + 1);
        used += (size_t)n;
    }
}

/* locachy-app ACTION [--own-tor] NAME [TARGET] (target: open; --own-tor: open
 * and start) outside app_NAME. Its target and own Tor are passed on: process 1
 * forgets them. */
static pid_t launch(struct app *app, const char *action)
{
    pid_t pid = fork_logged(app, 0);
    if (pid != 0) {
        app->target[0] = '\0';
        app->own_tor = 0;
        return pid;
    }
    unsetenv("LOCACHY_CONTROL");
    setenv("LOCACHY_WAYLAND_DISPLAY", "locachy-0", 1);
    int opening = strcmp(action, "open") == 0, n = 2;
    char *argv[6] = { "locachy-app", (char *)action };
    if (app->own_tor && (opening || strcmp(action, "start") == 0)) argv[n++] = "--own-tor";
    argv[n++] = app->name;
    if (opening) argv[n++] = app->target;
    execv(APP_TOOL, argv);
    dprintf(2, "apps: exec %s: %s\n", APP_TOOL, strerror(errno));
    _exit(127);
}

/* app's window to the front, through the window control (why: its answer).
 * running: app runs either way, and why says the window was not raised (0). */
static int show_window(const struct app *app, int running, char *why, size_t size)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX, .sun_path = APP_WINDOW_CONTROL };
    char message[128];
    int r = -1, fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    /* A native window's app id is its name; it has no tray to ask instead. */
    int n = snprintf(message, sizeof message, "%s %s", app->native ? "raise" : "show", app->name);
    struct pollfd wait = { .fd = fd, .events = POLLIN };
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof address) < 0) {
        answer(why, size, -1, "the shared display's window control (labwc-control) is not running");
    } else if (send(fd, message, (size_t)n, MSG_NOSIGNAL) != n) {
        answer(why, size, -1, "cannot send window request");
    } else if (poll(&wait, 1, 150) <= 0 || (n = (int)recv(fd, message, sizeof message - 1, MSG_DONTWAIT)) <= 0) {
        answer(why, size, -1, "window control timed out");
    } else {
        message[n] = '\0';
        r = answer(why, size, strncmp(message, "ok ", 3) == 0 ? 0 : -1, "%s", message);
    }
    if (fd >= 0) close(fd);
    if (r == 0 || !running) return r;
    char reason[160];
    snprintf(reason, sizeof reason, "%s", strncmp(why, "error ", 6) == 0 ? why + 6 : why);
    return answer(why, size, 0, "running; its window was not raised: %s", reason);
}

/* A job of a native window, outside its cgroup and outside process 1: its
 * freeze through the clipboard service (as locachy-app freezes a container:
 * the compositor keeps the cgroup gated until it thaws), or its stop: thawed,
 * the clipboard saved, asked to end, then everything of it ended. */
static pid_t native_job(struct app *app, const char *action)
{
    char path[CG_PATH_MAX];
    pid_t pid = fork_logged(app, 0);
    if (pid != 0) {
        return pid;
    }
    setenv("XDG_RUNTIME_DIR", APP_WAYLAND_RUNTIME, 1); /* the clipboard's guard socket */
    if (strcmp(action, "freeze") == 0) {
        if (access(APP_CLIPBOARD, X_OK) != 0) {
            dprintf(2, "apps: %s: the clipboard service is not installed; not frozen\n", app->name);
            _exit(1);
        }
        execl(APP_CLIPBOARD, "clipboard", "freeze", cg_path(path, app->name, NULL), (char *)NULL);
        _exit(127);
    }
    cg_write(app, "cgroup.freeze", "0");
    if (access(APP_CLIPBOARD, X_OK) == 0) {
        pid_t sync = fork();
        if (sync == 0) {
            execl(APP_CLIPBOARD, "clipboard", "sync", (char *)NULL);
            _exit(127);
        }
        int status = 0;
        if (sync < 0 || waitpid(sync, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            dprintf(2, "apps: %s: the clipboard was not saved before stopping\n", app->name);
        }
    }
    /* Its own processes only: those the kernel lists in its cgroup. */
    FILE *procs = fopen(cg_path(path, app->name, "cgroup.procs"), "re");
    long member;
    while (procs && fscanf(procs, "%ld", &member) == 1) {
        if (member > 1) kill((pid_t)member, SIGTERM);
    }
    if (procs) fclose(procs);
    for (int i = 0; i < 300 && populated(app); i++) {
        usleep(10000);
    }
    cg_write(app, "cgroup.kill", "1");
    for (int i = 0; i < 100 && populated(app); i++) {
        usleep(10000);
    }
    _exit(populated(app) ? 1 : 0);
}

static int native_action(struct app *app, const char *action, char *why, size_t size)
{
    char path[CG_PATH_MAX];
    int frz = frozen(app), exists = populated(app) || app->launcher;
    if (strcmp(action, "open") == 0 || strcmp(action, "show") == 0 || strcmp(action, "resume") == 0) {
        if (app->pending[0] || app->cancelling) return answer(why, size, -1, "window operation still in progress");
        if (exists) {
            if (frz) native_thaw(app);
            if (strcmp(action, "resume") != 0) return show_window(app, 1, why, size);
            int thawing = is_real_cgroup2() && frozen(app);
            if (is_real_cgroup2() && (thawing || !populated(app))) {
                return answer(why, size, -1, thawing ? "window failed to thaw" : "window exited while resuming");
            }
            return answer(why, size, 0, "resume accepted");
        }
        if (strcmp(action, "open") != 0) return answer(why, size, -1, "window is closed");
        action = "start";
    }
    if (strcmp(action, "start") == 0) {
        if (app->want_start || app->job || app->pending[0] || exists) {
            return answer(why, size, exists ? 0 : -1, exists ? "already running" : "window operation still in progress");
        }
        app->generation++;
        app->error[0] = '\0';
        if (!display_ready()) return start_later(app, why, size);
        pid_t pid = launch_native(app);
        if (pid < 0) return answer(why, size, -1, "cannot start the window's program: %s", strerror(errno));
        begin(app, pid, 1, "starting", 20);
        return answer(why, size, 0, "start accepted");
    }
    if (strcmp(action, "freeze") != 0 && strcmp(action, "stop") != 0) {
        return answer(why, size, -1, "unknown window action");
    }
    int stopping = strcmp(action, "stop") == 0;
    /* A window's program enters its cgroup before it runs: a stop while it
     * starts stops it as one that runs (native_job). */
    if (stopping && (app->want_start || PENDING(app, "starting"))) {
        app->want_start = 0;
        set_pending(app, "", 0);
    } else if (app->job || app->pending[0]) {
        int again = stopping && PENDING(app, "stopping");
        return answer(why, size, again ? 0 : -1, again ? "stop already in progress" : "window operation still in progress");
    }
    if (!exists) {
        app->error[0] = '\0'; /* stopping a failed one: home forgets it */
        return answer(why, size, 0, "already closed");
    }
    if (!stopping && frozen(app)) return answer(why, size, 0, "already frozen");
    apps_sessions_revoke(cg_path(path, app->name, NULL));
    pid_t pid = native_job(app, action);
    if (pid < 0) return answer(why, size, -1, "cannot start window operation: %s", strerror(errno));
    begin(app, pid, 0, stopping ? "stopping" : "freezing", 12);
    return answer(why, size, 0, "%s accepted", action);
}

static int native_valid_target(const struct native_program *p, const char *target, char *why, size_t size)
{
    size_t len = strlen(target);
    struct stat st;
    for (const char *c = target; *c; c++) {
        if ((unsigned char)*c < 32 || *c == 127) return answer(why, size, 0, "invalid target");
    }
    if (len >= sizeof apps[0].target) return answer(why, size, 0, "target too long");
    if (!len) return 1;
    if (p->target == TARGET_PAGE) {
        for (size_t i = 0; i < sizeof settings_pages / sizeof *settings_pages; i++) {
            if (strcmp(target, settings_pages[i]) == 0) return 1;
        }
        return answer(why, size, 0, "unknown settings page");
    }
    if (p->target == TARGET_NONE) return answer(why, size, 0, "%s takes no target", p->program);
    /* A file (view: also a folder) or a folder that is there; edit: also a
     * new file in a folder that is. */
    int ok = 0;
    if (target[0] == '/' && stat(target, &st) == 0) {
        ok = S_ISDIR(st.st_mode) ? p->target == TARGET_FOLDER || strcmp(p->program, "view") == 0
                                 : S_ISREG(st.st_mode) && p->target == TARGET_FILE;
    } else if (target[0] == '/' && errno == ENOENT && strcmp(p->program, "edit") == 0 && target[len - 1] != '/') {
        char parent[1024];
        snprintf(parent, sizeof parent, "%s", target);
        char *slash = strrchr(parent, '/');
        *(slash == parent ? slash + 1 : slash) = '\0';
        ok = stat(parent, &st) == 0 && S_ISDIR(st.st_mode);
    }
    return ok ? 1 : answer(why, size, 0, "%s cannot open %.200s", p->program, target);
}

/* A host program as a window of its own on the shared display (the top
 * bar's status areas, a file opened on the shared display). Only the fixed
 * programs of natives, with a target checked here; a single-window program
 * already open is raised (settings: told its new page). */
int apps_window_open(const char *program, const char *target, char *why, size_t size)
{
    const struct native_program *p = NULL;
    for (size_t i = 0; i < sizeof natives / sizeof *natives; i++) {
        if (strcmp(program, natives[i].program) == 0) p = &natives[i];
    }
    if (!p) return answer(why, size, -1, "no such window program");
    if (!native_valid_target(p, target, why, size)) return -1;
    discover();
    int windows = 0;
    struct app *app = NULL;
    for (int i = 0; i < count; i++) {
        if (apps[i].native == p && (populated(&apps[i]) || apps[i].launcher || apps[i].want_start ||
                                    strcmp(apps[i].pending, "starting") == 0)) {
            app = &apps[i];
        }
        windows += apps[i].native != NULL;
    }
    if (app && p->single) {
        if (p->floating) {
            /* A centered overlay is already on top: a second shortcut toggles it closed. */
            if (app->launcher != 0 && app->request_fd >= 0 && write(app->request_fd, "close\n", 6) == 6) {
                return answer(why, size, 0, "%s closed", p->program);
            }
            return native_action(app, "stop", why, size);
        }
        if (target[0] && p->target == TARGET_PAGE) {
            if (app->launcher == 0 || app->request_fd < 0) return answer(why, size, -1, "%s is still starting", p->program);
            char line[64];
            int n = snprintf(line, sizeof line, "page %s\n", target);
            if (write(app->request_fd, line, (size_t)n) != n) {
                return answer(why, size, -1, "%s does not take requests now: %s", p->program, strerror(errno));
            }
        }
        return apps_action("open", app->name, why, size);
    }
    if (windows >= MAX_NATIVE || count == MAX_APPS) return answer(why, size, -1, "too many windows are open");
    /* A name no container and no window has: its log, cgroup and app id. */
    char name[64], path[256], events[CG_PATH_MAX];
    struct stat st;
    for (int n = 1;; n++) {
        if (n > 999) return answer(why, size, -1, "no free window name");
        snprintf(name, sizeof name, "window-%s-%d", p->program, n);
        snprintf(path, sizeof path, "%s/%s.conf", APP_CONF, name);
        if (lookup(name) || stat(path, &st) == 0) continue;
        if (!cgroup_populated(cg_path(events, name, "cgroup.events"))) break;
    }
    app = &apps[count++];
    *app = (struct app){ .native = p, .ready_fd = -1, .request_fd = -1, .session_owner = -1 };
    snprintf(app->name, sizeof app->name, "%s", name);
    snprintf(app->target, sizeof app->target, "%s", target);
    /* Not through apps_action: its look would forget an entry not started. */
    if (native_action(app, "start", why, size) != 0) {
        return -1; /* forgotten at the next look: nothing of it runs */
    }
    return answer(why, size, 0, "%s window %s accepted", p->program, app->name);
}

int apps_stop_program(const char *program)
{
    if (!program || !program[0]) return 0;
    discover();
    int left = 0;
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        if (!app->native || strcmp(app->native->program, program) != 0) continue;
        char why[160];
        if (native_action(app, "stop", why, sizeof why) < 0) {
            say("apps: stop %s (%s) deferred: %s", program, app->name, why);
        } else if (strcmp(why, "already closed") != 0 && strcmp(why, "stop already in progress") != 0) {
            say("apps: stop %s (%s): %s", program, app->name, why);
        }
        left |= active(app);
    }
    return left;
}

int apps_program_active(const char *program)
{
    if (!program || !program[0]) return 0;
    discover();
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        if (app->native && strcmp(app->native->program, program) == 0 && active(app)) return 1;
    }
    return 0;
}

/* A frozen container goes on through locachy-app resume, the one resume there
 * is: it stops the memory going out to swap, thaws the cgroup, and continues
 * a VM it paused over QMP (vm-paused). An asynchronous job, as every container
 * operation: its failure is the container's error for home to show. */
static int container_resume(struct app *app, char *why, size_t size)
{
    pid_t pid = launch(app, "resume");
    if (pid < 0) return answer(why, size, -1, "cannot start container operation: %s", strerror(errno));
    begin(app, pid, 0, "starting", 8);
    app->error[0] = '\0';
    return answer(why, size, 0, "resume accepted");
}

int apps_action(const char *action, const char *name, char *why, size_t size)
{
    int own_tor = 0;
    if (strcmp(action, "open-own-tor") == 0) {
        action = "open";
        own_tor = 1;
    } else if (strcmp(action, "start-own-tor") == 0) {
        action = "start";
        own_tor = 1;
    }
    discover();
    struct app *app = lookup(name);
    if (!app) return answer(why, size, -1, "unknown container");
    if (app->native) return own_tor ? answer(why, size, -1, "unknown window action") : native_action(app, action, why, size);
    int opening = strcmp(action, "open") == 0, showing = strcmp(action, "show") == 0;
    if ((opening || showing) && (app->job || app->cancelling || (app->pending[0] && !PENDING(app, "starting")))) {
        return answer(why, size, -1, "container operation still in progress");
    }
    if (opening && PENDING(app, "starting")) return answer(why, size, 0, "open accepted");
    int exists = populated(app);
    if (opening || showing) {
        if (exists) {
            /* The display comes to the front either way (open: say what happened). */
            if (frozen(app) && container_resume(app, why, size) != 0) return -1;
            return show_window(app, opening, why, size);
        }
        if (showing) return answer(why, size, -1, "container is closed");
        action = "start";
    }
    int stopping = strcmp(action, "stop") == 0, freezing = strcmp(action, "freeze") == 0;
    int starting = strcmp(action, "start") == 0, resuming = strcmp(action, "resume") == 0;
    if (!starting && !resuming && !freezing && !stopping) return answer(why, size, -1, "unknown container action");
    int busy = app->want_start || app->job || app->pending[0] || (app->launcher > 0 && !exists);
    if (stopping && busy) {
        if (PENDING(app, "stopping")) return answer(why, size, 0, "stop already in progress");
        if (cancel_pending(app)) return answer(why, size, 0, "stop accepted");
    } else if (busy) {
        return answer(why, size, -1, "container operation still in progress");
    }
    if (starting && exists) {
        starting = 0;
        resuming = 1;
    }
    if (resuming) {
        return exists ? container_resume(app, why, size) : answer(why, size, -1, "container is not running");
    }
    if ((stopping || freezing) && !exists) {
        if (stopping) app->error[0] = '\0';
        return answer(why, size, 0, "already closed");
    }
    char path[sizeof APP_RUN + CG_PATH_MAX];
    if (starting) {
        app->generation++;
        app->own_tor = own_tor;
        snprintf(path, sizeof path, APP_RUN "/%s.ready", app->name);
        unlink(path);
        snprintf(path, sizeof path, APP_RUN "/%s.log", app->name);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) close(fd);
        if (!display_ready()) return start_later(app, why, size);
    }
    /* The script holds its start lock before entering the application cgroup. */
    if (stopping || freezing) apps_sessions_revoke(cg_path(path, app->name, NULL));
    pid_t pid = launch(app, action);
    if (pid < 0) return answer(why, size, -1, "cannot start container operation: %s", strerror(errno));
    /* Clipboard sync/check (2.5 s each), freezer transition and cancellation
     * need their own bounded time before the asynchronous helper is judged. */
    begin(app, pid, starting, starting ? "starting" : stopping ? "stopping" : "freezing", starting ? 20 : 12);
    app->error[0] = '\0';
    return answer(why, size, 0, "%s accepted", action);
}

/* Open target (a path or URL) in container name (locachy-app open): in it
 * if it runs, else by starting it with target once the display is up. */
int apps_open_mode(const char *name, const char *target, int own_tor, char *why, size_t size)
{
    discover();
    struct app *app = lookup(name);
    if (!app || app->native) { /* a window opens files through window PROGRAM TARGET */
        return answer(why, size, -1, "unknown container");
    }
    if (!target[0] || strlen(target) >= sizeof app->target || strchr(target, '\n')) {
        return answer(why, size, -1, "cannot open that");
    }
    if (app->want_start || app->job || app->pending[0] || launcher_outside(app)) {
        return answer(why, size, -1, "container operation still in progress");
    }
    snprintf(app->target, sizeof app->target, "%s", target);
    app->error[0] = '\0';
    int running = populated(app);
    app->own_tor = running ? 0 : own_tor;
    if (!running) {
        char marker[sizeof APP_RUN + 80];
        app->generation++;
        snprintf(marker, sizeof marker, APP_RUN "/%s.ready", app->name);
        unlink(marker);
        if (!display_ready()) return start_later(app, why, size); /* apps_tick launches it, with target */
    }
    pid_t pid = launch(app, "open"); /* running: quick, it hands target on and ends */
    if (pid < 0) return answer(why, size, -1, "cannot start container operation: %s", strerror(errno));
    begin(app, pid, !running, running ? "opening" : "starting", running ? 8 : 20);
    if (!running) return answer(why, size, 0, "start accepted");
    if (show_window(app, 0, why, size) != 0) answer(why, size, 0, "opening in %s", app->name);
    return 0;
}

int apps_open(const char *name, const char *target, char *why, size_t size)
{
    return apps_open_mode(name, target, 0, why, size);
}

/* A container's helper (launcher: its start) ended with code: its error is
 * why locachy-app ended, the last line of its log when that is one of its own
 * ("locachy-app: REASON", as die writes it before exiting; a line the program
 * wrote after it says nothing about the start; only the end of the log is
 * read), else the status. */
static void container_failure(struct app *app, int launcher, int code)
{
    static const char prefix[] = "locachy-app: ";
    char path[sizeof APP_RUN + 80], text[2048], *line = NULL;
    snprintf(path, sizeof path, APP_RUN "/%s.log", app->name);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    off_t from = fd >= 0 && fstat(fd, &st) == 0 && st.st_size > (off_t)sizeof text - 1 ?
                 st.st_size - (off_t)(sizeof text - 1) : 0;
    ssize_t n = fd >= 0 ? pread(fd, text, sizeof text - 1, from) : -1;
    if (fd >= 0) close(fd);
    if (n > 0) {
        text[n] = '\0';
        while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) {
            text[--n] = '\0';
        }
        line = strrchr(text, '\n');
        line = line ? line + 1 : (from == 0 ? text : NULL); /* a cut first line is no line */
    }
    if (!line || strncmp(line, prefix, sizeof prefix - 1) != 0 || !line[sizeof prefix - 1]) {
        failure(app, "%s exited with status %d; inspect " APP_RUN "/%.63s.log",
                launcher ? "application" : "container operation", code, app->name);
        return;
    }
    for (char *p = line; *p; p++) { /* apps_list rows are tab separated lines */
        if ((unsigned char)*p < 32 || (unsigned char)*p == 127) *p = ' ';
    }
    failure(app, "%s", line + sizeof prefix - 1);
}

int apps_reap(pid_t pid, int status)
{
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        int launcher = pid == app->launcher;
        if (!launcher && pid != app->job) {
            continue;
        }
        *(launcher ? &app->launcher : &app->job) = 0;
        /* One cancelled or of an old generation tells nothing. */
        int current = !app->cancelling && (launcher ? app->launcher_generation : app->job_generation) == app->generation;
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (current && app->native && launcher) {
            apps_session_close(app->session_owner);
            app->session_owner = -1;
            /* Its window closed, it ended, or it was stopped: what it left
             * ends with it, and it takes no more requests. */
            cg_write(app, "cgroup.kill", "1");
            if (app->request_fd >= 0) close(app->request_fd);
            app->request_fd = -1;
            if (!PENDING(app, "stopping")) {
                if (code != 0 && !(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM)) {
                    failure(app, "%s exited with status %d; inspect " APP_RUN "/%.63s.log",
                            app->native->program, code, app->name);
                } else {
                    set_pending(app, "", 0); /* closed, also one that showed nothing */
                }
            }
        } else if (current && !(launcher && PENDING(app, "stopping"))) {
            if (code != 0) container_failure(app, launcher, code);
            else if (!PENDING(app, launcher ? "starting" : "stopping")) set_pending(app, "", 0);
        }
        apps_tick();
        return 1;
    }
    return 0;
}
