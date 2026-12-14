/* Container jobs never own DRM or borrow home's control socket. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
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
#include <sys/wait.h>
#include <unistd.h>

#include "base.h"
#include "config.h"
#include "file-io.h"
#include "internal.h"
#include "apps.h"
#include "session.h"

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

enum app_phase { APP_IDLE, APP_STARTING, APP_OPENING, APP_FREEZING, APP_STOPPING,
                 APP_WAIT_DISPLAY, APP_CANCEL_PENDING };

struct app {
    char name[64];
    pid_t launcher, job;
    unsigned long long generation, launcher_generation, job_generation;
    int own_tor, conf_missing, seat_suspend;
    enum app_phase phase;
    char error[240];
    char target[BASE_NATIVE_TARGET_MAX]; /* to open when it has started (apps_open_mode) */
    double deadline;
    /* Asynchronous window-control raise/show request to labwc-control (-1: none). */
    int show_fd;
    double show_deadline;
    /* A native window (apps_window_open): its program, which is the launcher
     * itself, its readiness and request pipes (-1 when closed). It has no
     * configuration file; it is forgotten once nothing of it runs. */
    const struct base_native_program *native;
    int ready_fd, request_fd, seen_ready, session_owner;
};

static struct app apps[MAX_APPS];
static int count;

/* APP_CGROUP_ROOT/app_NAME, or file in it (NULL: the directory itself). */
#define CG_PATH_MAX (sizeof APP_CGROUP_ROOT + 96)
static char *cg_path(char *out, const char *name, const char *file)
{
    snprintf(out, CG_PATH_MAX, APP_CGROUP_ROOT "/app_%.63s%s%s", name, file ? "/" : "", file ? file : "");
    return out;
}

/* End everything left of the app, including descendants in their own sessions. */
static void cg_kill(const struct app *app)
{
    char path[CG_PATH_MAX];
    if (cgroup_write(AT_FDCWD, cg_path(path, app->name, "cgroup.kill"), "1") < 0 && errno != ENOENT)
        say("apps: cannot kill %s: %s", app->name, strerror(errno));
}

/* State of app's cgroup.events: want_frozen=0 checks populated (missing=0),
 * want_frozen=1 checks frozen (unknown=-1). */
static int cg_state(const struct app *app, int want_frozen)
{
    char path[CG_PATH_MAX];
    cg_path(path, app->name, "cgroup.events");
    if (!want_frozen) return cgroup_populated(path);
    struct cgroup_events state;
    return cgroup_events_at(AT_FDCWD, path, &state) < 0 ? -1 : state.frozen;
}

/* True when a non-native app's configuration marks it as a VM (vm="1"). */
static int app_is_vm(const struct app *app)
{
    if (app->native) return 0;
    char path[sizeof APP_CONF + 80];
    int vm = 0;
    struct conf_field f = { "vm", &vm, CONF_FIELD_BOOL, 0 };
    snprintf(path, sizeof path, "%s/%s.conf", APP_CONF, app->name);
    return conf_read_fields(path, &f, 1) == 0 && vm;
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
    double revoke_deadline; /* uptime() s: non-blocking kill/close if owner did not reply */
    char cgroup[192];
};
static struct session_owner owners[MAX_OWNERS];
/* The owner whose holding session owns authoritative Caps Lock ("caps" in
 * owner_read): released when it stops holding or closes. -1: nobody. */
static int caps_owner = -1;
static int sessions_locked;

/* Returns 1 if confirmed frozen, 0 if confirmed unfrozen, -1 if unreadable
 * (fail-closed: !owner_frozen(o) requires 0; owner_frozen(o) > 0 requires 1). */
static int owner_frozen(const struct session_owner *o)
{
    struct cgroup_events state;
    return cgroup_events_at(o->directory, NULL, &state) < 0 ? -1 : state.frozen != 0;
}

static void owner_policy(struct session_owner *o)
{
    char text[96];
    int n = snprintf(text, sizeof text, "policy %llu %d", o->epoch, o->allowed);
    (void)send(o->fd, text, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void apps_session_close(int owner)
{
    if (owner < 0 || owner >= MAX_OWNERS || !owners[owner].used) return;
    if (caps_owner == owner) { caps_owner = -1; init_session_caps_release(); }
    struct session_owner *o = &owners[owner];
    close(o->fd);
    close(o->directory);
    if (o->pidfd >= 0) close(o->pidfd);
    memset(o, 0, sizeof *o);
}

static int apps_session_create(const char *cgroup, int *child)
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

static void apps_session_bind(int owner, pid_t pid)
{
    if (owner < 0 || owner >= MAX_OWNERS || !owners[owner].used) return;
    struct session_owner *o = &owners[owner];
    o->pid = pid;
    o->pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    o->allowed = !sessions_locked && !owner_frozen(o);
    owner_policy(o);
}

static void owner_read(int i)
{
    struct session_owner *o = &owners[i];
    char text[160];
    const struct iovec v = { .iov_base = text, .iov_len = sizeof text - 1 };
    int fds[8];
    const struct base_packet_spec spec = { .max_bytes = sizeof text - 1, .max_fds = 8,
                                          .flags = BP_NONBLOCK | BP_CREDENTIALS };
    struct base_packet_result packet;
    ssize_t n = base_packet_recvv(o->fd, &v, 1, fds, &spec, &packet);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n >= 0) while (packet.nfds) close(fds[--packet.nfds]);
    int peer_ok = n > 0 && packet.cred.pid == o->pid && packet.cred.uid == APP_SESSION_UID &&
                  o->pidfd >= 0 && syscall(SYS_pidfd_send_signal, o->pidfd, 0, NULL, 0) == 0;
    if (peer_ok) {
        char path[256], cbuf[512];
        snprintf(path, sizeof path, APP_PROC "/%d/cgroup", (int)o->pid);
        FILE *f = fopen(path, "re");
        int ok = f && fgets(cbuf, sizeof cbuf, f) && strncmp(cbuf, "0::/", 4) == 0;
        if (f) fclose(f);
        if (ok) {
            struct stat bound, current;
            cbuf[strcspn(cbuf, "\r\n")] = 0;
            snprintf(path, sizeof path, APP_CGROUP_ROOT "%.200s", cbuf + 3);
            ok = fstat(o->directory, &bound) == 0 && stat(path, &current) == 0 &&
                 bound.st_dev == current.st_dev && bound.st_ino == current.st_ino;
        }
        peer_ok = ok;
    }
    if (!peer_ok) {
        apps_session_close(i); return;
    }
    text[n] = 0;
    int held, held_end = 0;
    if (sscanf(text, "hold %d%n", &held, &held_end) == 1 && !text[held_end] && (held == 0 || held == 1)) {
        char path[64], exe[256];
        snprintf(path, sizeof path, APP_PROC "/%d/exe", (int)o->pid);
        ssize_t en = held ? readlink(path, exe, sizeof exe - 1) : 0;
        if (en > 0) exe[en] = 0;
        o->holding = held && en > 0 && base_native_binary_has_flags(exe, BASE_NATIVE_HOLD_LINK);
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
        char path[64], exe[256];
        snprintf(path, sizeof path, APP_PROC "/%d/exe", (int)o->pid);
        ssize_t en = (epoch == o->epoch && (value < 0 || (o->allowed && o->cancelled))) ?
                     readlink(path, exe, sizeof exe - 1) : 0;
        if (en > 0) {
            exe[en] = 0;
            if (base_native_binary_has_flags(exe, BASE_NATIVE_HOLD_LINK)) {
                int st = init_session_caps(value);
                if (st == 0 || st == 1) {
                    ok = st + 1;
                    if (value >= 0) caps_owner = i;
                }
            }
        }
    } else if (value != 0 && value != 1) {
        return;
    } else if (epoch == o->epoch) {
        if (!strcmp(verb, "cancelled")) { o->cancelled = 1; o->revoking = 0; o->revoke_deadline = 0; ok = 1; }
        else if (!strcmp(verb, "inhibit") && (!value || (o->allowed && o->cancelled))) { o->inhibited = value; ok = 1; }
        else if (!strcmp(verb, "display") && (value || (o->allowed && o->cancelled))) ok = 1;
    }
    int len = snprintf(text, sizeof text, "result %llu %llu %d", id, o->epoch, ok);
    (void)send(o->fd, text, (size_t)len, MSG_NOSIGNAL | MSG_DONTWAIT);
}

/* Session owner maintenance runs in apps_tick() (Rule 4.3: non-blocking). */

void apps_sessions_revoke(const char *cgroup)
{
    double until = uptime() + .25;
    for (int i = 0; i < MAX_OWNERS; i++) {
        struct session_owner *o = &owners[i];
        if (!o->used || (cgroup && strcmp(cgroup, o->cgroup))) continue;
        o->inhibited = o->allowed = o->cancelled = 0;
        o->epoch++;
        owner_policy(o);
        if (owner_frozen(o) > 0) {
            o->revoking = 0;
            o->revoke_deadline = 0;
            continue;
        }
        o->revoking = 1;
        o->revoke_deadline = until;
        owner_read(i);
    }
}

void apps_sessions_locked(int locked)
{
    sessions_locked = locked;
    if (locked) apps_sessions_revoke(NULL);
    else for (int i = 0; i < MAX_OWNERS; i++) if (owners[i].used) {
        owners[i].allowed = !owner_frozen(&owners[i]);
        owners[i].revoking = 0;
        owners[i].revoke_deadline = 0;
        owners[i].epoch++;
        owner_policy(&owners[i]);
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

int apps_sleep_inhibited(void)
{
    for (int i = 0; i < MAX_OWNERS; i++) if (owners[i].used && owners[i].inhibited &&
        owners[i].allowed && !sessions_locked && !owner_frozen(&owners[i])) return 1;
    return 0;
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

static int conf_watch_fd = -1;
static int run_watch_fd = -1;
static int conf_dirty = 1;
static int conf_stat_valid;
static ino_t conf_ino;
static struct timespec conf_mtime, conf_ctime;

static void preset_watch_event(const struct inotify_event *e, void *arg)
{
    if (e->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED | IN_Q_OVERFLOW)) *(int *)arg = 1;
}

/* Arm (arm=1) or drain (arm=0) a directory inotify watch on dir. */
static int watch_step(int *fd, const char *dir, int arm)
{
    int changed = 0, rearm = arm;
    if (!arm) {
        if (*fd < 0) return 0;
        changed = base_inotify_drain(*fd, 8, preset_watch_event, &rearm);
        if (changed < 0) {
            close(*fd);
            *fd = -1;
            return 1;
        }
    }
    if (rearm) {
        if (*fd >= 0) close(*fd);
        *fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (*fd >= 0 && inotify_add_watch(*fd, dir, IN_ONLYDIR | IN_CREATE | IN_DELETE |
                                          IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB |
                                          IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
            close(*fd);
            *fd = -1;
        }
    }
    return changed != 0;
}

static void app_show_close(struct app *app)
{
    if (app->show_fd >= 0) close(app->show_fd);
    app->show_fd = -1;
    app->show_deadline = 0;
}

static struct app *app_slot_init(const char *name, const struct base_native_program *native)
{
    struct app *app = &apps[count++];
    *app = (struct app){ .native = native, .show_fd = -1, .ready_fd = -1, .request_fd = -1, .session_owner = -1 };
    snprintf(app->name, sizeof app->name, "%s", name);
    return app;
}

static int discover_preset(const char *name, const char *path, void *arg)
{
    (void)path; (void)arg;
    if (!lookup(name)) app_slot_init(name, NULL);
    return count == MAX_APPS;
}

/* The containers there are: APP_CONF/NAME.conf. One whose configuration has
 * gone is forgotten once nothing of it runs. A native window has none: it is
 * forgotten once nothing of it runs, unless it failed (home shows why until
 * it is stopped). Container config scans are cached via inotify + stat(). */
static void discover(void)
{
    if (watch_step(&conf_watch_fd, APP_CONF, 0)) conf_dirty = 1;
    struct stat st;
    int has_dir = stat(APP_CONF, &st) == 0 && S_ISDIR(st.st_mode);
    if (conf_watch_fd < 0) {
        if (has_dir) watch_step(&conf_watch_fd, APP_CONF, 1);
        if (!has_dir || !conf_stat_valid || st.st_ino != conf_ino ||
            st.st_mtim.tv_sec != conf_mtime.tv_sec || st.st_mtim.tv_nsec != conf_mtime.tv_nsec ||
            st.st_ctim.tv_sec != conf_ctime.tv_sec || st.st_ctim.tv_nsec != conf_ctime.tv_nsec)
            conf_dirty = 1;
    } else if (has_dir && (!conf_stat_valid || st.st_ino != conf_ino)) {
        conf_dirty = 1;
        watch_step(&conf_watch_fd, APP_CONF, 1);
    } else if (!has_dir && conf_stat_valid) conf_dirty = 1;

    for (int i = 0; i < count;) {
        struct app *app = &apps[i];
        if (!app->native && (conf_dirty || app->conf_missing)) {
            char path[256];
            struct stat pst;
            snprintf(path, sizeof path, "%s/%s.conf", APP_CONF, app->name);
            app->conf_missing = stat(path, &pst) != 0 || !S_ISREG(pst.st_mode);
        }
        int busy = app->launcher || app->job || app->phase || cg_state(app, 0);
        if (app->native ? app->error[0] || busy : !app->conf_missing || busy) { i++; continue; }
        app_show_close(app);
        if (app->native) {
            char cg[CG_PATH_MAX];
            if (app->ready_fd >= 0) close(app->ready_fd);
            if (app->request_fd >= 0) close(app->request_fd);
            if (app->session_owner >= 0) apps_session_close(app->session_owner);
            app->session_owner = app->ready_fd = app->request_fd = -1;
            rmdir(cg_path(cg, app->name, NULL)); /* empty now; a cgroup still in use stays */
        }
        *app = apps[--count];
    }
    if (!conf_dirty) return;
    if ((conf_stat_valid = has_dir) != 0) {
        conf_ino = st.st_ino;
        conf_mtime = st.st_mtim;
        conf_ctime = st.st_ctim;
    }
    conf_dirty = count < MAX_APPS && base_presets_each(APP_CONF, discover_preset, NULL) < 0;
    if (conf_dirty) say("init: cannot scan %s: %s", APP_CONF, strerror(errno));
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

/* Private phases that share a public app-state wire name. */
static enum app_phase visible_phase(const struct app *app)
{
    return app->phase == APP_WAIT_DISPLAY ? APP_STARTING :
           app->phase == APP_CANCEL_PENDING ? APP_STOPPING : app->phase;
}

/* Untranslated wire names from base/app-state.c (the label API translates). */
static const char *const states[] = {
    [APP_STARTING] = "starting", [APP_OPENING] = "opening", [APP_FREEZING] = "freezing", [APP_STOPPING] = "stopping"
};

static void set_phase(struct app *app, enum app_phase phase, int seconds)
{
    app->phase = phase;
    app->deadline = seconds ? uptime() + seconds : 0;
}

/* app's operation failed: the reason is its error, for home to show. */
static __attribute__((format(printf, 2, 3))) void failure(struct app *app, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(app->error, sizeof app->error, fmt, ap);
    va_end(ap);
    app->own_tor = 0;
    app->target[0] = '\0';
    set_phase(app, APP_IDLE, 0);
    say("apps: %s: %s", app->name, app->error);
}

void apps_init(void)
{
    mkdir("/run/locachy", 0755);
    mkdir(APP_RUN, 0700);
    watch_step(&conf_watch_fd, APP_CONF, 1);
    watch_step(&run_watch_fd, APP_RUN, 1);
    conf_dirty = 1;
    discover();
}

/* Only native windows thaw directly. Containers resume through locachy-app,
 * which also continues a paused VM. Do not accept unknown as thawed. */
static int native_thaw(int dir)
{
    struct cgroup_events state;
    if (cgroup_events_at(dir, NULL, &state) < 0 || state.frozen != 0)
        return cgroup_set_frozen(dir, 0, 200);
    return 0;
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
    const struct base_native_program *p = app->native;
    char cg[CG_PATH_MAX];
    int pipes[4] = { -1, -1, -1, -1 }, *ready = pipes, *request = pipes + 2;
    if (mkdir(cg_path(cg, app->name, NULL), 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    int session_child = -1, owner = -1;
    if (pipe2(ready, O_CLOEXEC) < 0 || pipe2(request, O_CLOEXEC) < 0 ||
        ((p->flags & BASE_NATIVE_HOLD_LINK) && (owner = apps_session_create(cg, &session_child)) < 0)) {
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
        } else if (p->target == BASE_NATIVE_PAGE && app->target[0]) {
            snprintf(page, sizeof page, "--page=%.40s", app->target);
            argv[1] = page;
        } else if ((p->target == BASE_NATIVE_FILE || p->target == BASE_NATIVE_FOLDER) && app->target[0]) {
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

enum app_event { APP_REQUEST, APP_TICK, APP_REAP };
struct app_request {
    const char *action, *target;
    int own_tor;
    char *why;
    size_t size;
    pid_t pid;
    int status;
};

static int app_step(struct app *app, enum app_event event, const struct app_request *req);

static void show_window_tick(struct app *app, double now)
{
    if (app->show_fd < 0) return;
    char reply[128];
    ssize_t n = recv(app->show_fd, reply, sizeof reply - 1, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
        if (now < app->show_deadline) return;
        say("apps: %s: window control timed out", app->name);
    } else if (n > 0) {
        reply[n] = '\0';
        if (strncmp(reply, "ok ", 3) != 0) say("apps: %s: window control: %s", app->name, reply);
    }
    app_show_close(app);
}

void apps_tick(void)
{
    if (watch_step(&conf_watch_fd, APP_CONF, 0)) conf_dirty = 1;
    watch_step(&run_watch_fd, APP_RUN, 0);
    double now = uptime();
    for (int i = 0; i < MAX_OWNERS; i++) {
        struct session_owner *o = &owners[i];
        if (!o->used) continue;
        if (o->pidfd >= 0) {
            struct pollfd pf = { .fd = o->pidfd, .events = POLLIN };
            if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR))) {
                apps_session_close(i);
                continue;
            }
        }
        owner_read(i);
        if (!o->used || !o->revoking) continue;
        if (owner_frozen(o) > 0) {
            o->revoking = 0;
            o->revoke_deadline = 0;
            continue;
        }
        if (o->revoke_deadline <= 0 || now < o->revoke_deadline) continue;
        if (cgroup_write(o->directory, "cgroup.kill", "1") < 0 && errno != ENOENT)
            say("apps: cannot kill revoked session in %s: %s", o->cgroup, strerror(errno));
        apps_session_close(i);
    }
    for (int i = 0; i < count; i++) {
        show_window_tick(&apps[i], now);
        app_step(&apps[i], APP_TICK, NULL);
    }
}

int apps_busy(void)
{
    for (int i = 0; i < count; i++) if (apps[i].phase || apps[i].job || apps[i].show_fd >= 0) return 1;
    for (int i = 0; i < MAX_OWNERS; i++) if (owners[i].used && owners[i].revoking) return 1;
    return 0;
}

int apps_poll_fds(struct pollfd *p, int max)
{
    int n = 0;
    if (conf_watch_fd >= 0 && n < max) p[n++] = (struct pollfd){ .fd = conf_watch_fd, .events = POLLIN };
    if (run_watch_fd >= 0 && n < max) p[n++] = (struct pollfd){ .fd = run_watch_fd, .events = POLLIN };
    for (int i = 0; i < count && n < max; i++) {
        if (apps[i].native && apps[i].ready_fd >= 0) p[n++] = (struct pollfd){ .fd = apps[i].ready_fd, .events = POLLIN };
        if (apps[i].show_fd >= 0 && n < max) p[n++] = (struct pollfd){ .fd = apps[i].show_fd, .events = POLLIN };
    }
    if (n < max) n += apps_sessions_poll(p + n, max - n);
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
        if (app->show_fd >= 0 && app->show_deadline > 0 && (soonest < 0 || app->show_deadline < soonest))
            soonest = app->show_deadline;
        if (!app->phase && app->job <= 0) continue; /* stale idle deadline never shortens wait */
        if (app->deadline > 0 && (soonest < 0 || app->deadline < soonest)) soonest = app->deadline;
        if ((!app->native && run_watch_fd < 0 && visible_phase(app) == APP_STARTING) ||
            (visible_phase(app) == APP_STOPPING && app->job == 0 && app->launcher == 0))
            poll_fallback = 1;
    }
    for (int i = 0; i < MAX_OWNERS; i++) {
        if (owners[i].used && owners[i].revoking && owners[i].revoke_deadline > 0 &&
            (soonest < 0 || owners[i].revoke_deadline < soonest))
            soonest = owners[i].revoke_deadline;
    }
    int ms = -1;
    if (soonest > 0) {
        double left = (soonest - uptime()) * 1000.0;
        /* Passed deadline not yet cleared is revisited in 100 ms: never spin. */
        ms = left > 0 ? (int)left + 1 : 100;
    }
    if (poll_fallback && (ms < 0 || ms > 100)) ms = 100;
    return ms;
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
        if (strncmp(e->d_name, "app_", 4) != 0 || !base_valid_app_name(e->d_name + 4, 1)) continue;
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

enum { DISPLAY_WATCH_CHANGED = 1, DISPLAY_WATCH_REFRESH = 2 };

static void display_watch_event(const struct inotify_event *e, void *arg)
{
    int *flags = arg;
    if ((e->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) ||
        ((e->mask & IN_ISDIR) && (e->mask & DISPLAY_CGROUP_CHILDREN) &&
         e->len && strncmp(e->name, "app_", 4) == 0 && base_valid_app_name(e->name + 4, 1)))
        *flags |= DISPLAY_WATCH_REFRESH;
    if (e->mask & IN_MODIFY) *flags |= DISPLAY_WATCH_CHANGED;
}

int apps_display_watch_drain(int fd)
{
    int flags = 0;
    if (base_inotify_drain(fd, 8, display_watch_event, &flags) < 0) return -1;
    if (!(flags & DISPLAY_WATCH_REFRESH)) return (flags & DISPLAY_WATCH_CHANGED) != 0;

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
        if (app->phase || app->job > 0) return APPS_DISPLAY_ACTIVE;
        if (!cg_state(app, 0)) continue;
        if (cg_state(app, 1) != 1) return APPS_DISPLAY_ACTIVE;
        any_frozen = 1;
    }
    return any_frozen ? APPS_DISPLAY_FROZEN : APPS_DISPLAY_STOPPED;
}

/* Suspend (suspend > 0) or resume (suspend == 0) running desktop apps for an
 * exclusive seat, leaving manually frozen apps untouched. suspend < 0 drops
 * retry-suppression off the exclusive seat while keeping seat_suspend == 1
 * across Home until the shared display returns.
 * seat_suspend: 0 = normal/manual, 1 = seat-suspended, 2 = skipped/unfreezable.
 * Returns 1 while a suspend or resume step is still in progress. */
int apps_seat_suspend(int suspend)
{
    discover();
    int pending = 0;
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        int pop = cg_state(app, 0), frz = pop ? cg_state(app, 1) : 0;
        int busy = app->phase || app->job > 0 || (!app->native && app->launcher > 0 && !pop);
        if (suspend < 0) {
            if (app->seat_suspend == 2) app->seat_suspend = 0;
            else if (app->seat_suspend == 1 && !busy && (!pop || frz != 1)) app->seat_suspend = 0;
            continue;
        }
        if (suspend == 0) {
            if (app->seat_suspend == 2) app->seat_suspend = 0;
            if (app->seat_suspend != 1) continue;
            if (busy) { pending = 1; continue; }
            app->seat_suspend = 0;
            if (!pop || frz != 1) continue;
            char why[160];
            int rc = app_step(app, APP_REQUEST, &(struct app_request){ .action = "resume", .why = why, .size = sizeof why });
            if (rc < 0) say("apps: seat resume %s failed: %s", app->name, why);
            else if (app->phase || app->job > 0) pending = 1;
            continue;
        }
        if (app->seat_suspend == 2) continue;
        if (busy) { pending = 1; continue; }
        if (!pop) { app->seat_suspend = 0; continue; }
        if (frz == 1) continue;
        if (app->seat_suspend == 1) { app->seat_suspend = 2; continue; }
        char cg[CG_PATH_MAX];
        if (apps_session_holding(cg_path(cg, app->name, NULL))) { app->seat_suspend = 2; continue; }
        char why[160];
        if (app_step(app, APP_REQUEST, &(struct app_request){ .action = "freeze", .why = why, .size = sizeof why }) == 0) {
            app->seat_suspend = 1;
            pending = 1;
        } else {
            say("apps: seat freeze %s failed: %s", app->name, why);
            app->seat_suspend = 2;
        }
    }
    return pending;
}

void apps_list(char *buf, size_t size)
{
    if (!size) return;
    discover();
    apps_tick();
    buf[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < count; i++) {
        struct app *app = &apps[i];
        int pop = cg_state(app, 0), frz = cg_state(app, 1);
        long long mem = 0, swap = 0; /* 0 when closed or unreadable */
        char path[CG_PATH_MAX], row[480];
        if (pop) {
            base_read_ll(cg_path(path, app->name, "memory.current"), &mem);
            base_read_ll(cg_path(path, app->name, "memory.swap.current"), &swap);
        }
        int n = snprintf(row, sizeof row, "%s\t%s\t%lld\t%lld\t%s\n", app->name,
                         app->phase ? states[visible_phase(app)] : app->error[0] ? "failed" :
                         pop ? (frz == 1 ? "frozen" : "running") : "closed", mem, swap, app->error);
        if (n < 0 || (size_t)n >= sizeof row || (size_t)n >= size - used) break;
        memcpy(buf + used, row, (size_t)n + 1);
        used += (size_t)n;
    }
}

/* Launch a container helper (locachy-app) or a native window freeze/stop job. */
static pid_t launch(struct app *app, const char *action)
{
    pid_t pid = fork_logged(app, 0);
    if (pid != 0) {
        if (!app->native) {
            app->target[0] = '\0';
            app->own_tor = 0;
        }
        return pid;
    }
    if (!app->native) {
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
    char path[CG_PATH_MAX];
    setenv("XDG_RUNTIME_DIR", APP_WAYLAND_RUNTIME, 1); /* the clipboard's guard socket */
    if (strcmp(action, "freeze") == 0) {
        if (access(APP_CLIPBOARD, X_OK) != 0) {
            dprintf(2, "apps: %s: the clipboard service is not installed; not frozen\n", app->name);
            _exit(1);
        }
        execl(APP_CLIPBOARD, "clipboard", "freeze", cg_path(path, app->name, NULL), (char *)NULL);
        _exit(127);
    }
    int dir = open(cg_path(path, app->name, NULL), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0 || native_thaw(dir) < 0) {
        dprintf(2, "apps: %s: cannot confirm thaw before stopping: %s\n", app->name, strerror(errno));
        _exit(1);
    }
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
    int members = openat(dir, "cgroup.procs", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    FILE *procs = members < 0 ? NULL : fdopen(members, "r");
    if (!procs && members >= 0) close(members);
    long member;
    while (procs && fscanf(procs, "%ld", &member) == 1) {
        if (member > 1) kill((pid_t)member, SIGTERM);
    }
    if (procs) fclose(procs);
    if (cgroup_wait_event(dir, "populated", 0, 3000) < 0 && errno != ETIMEDOUT)
        dprintf(2, "apps: %s: could not check exit before killing: %s\n", app->name, strerror(errno));
    if (cgroup_kill_wait(dir, 1000) < 0) {
        dprintf(2, "apps: %s: cannot confirm stop: %s\n", app->name, strerror(errno));
        _exit(1);
    }
    _exit(0);
}

/* Ask labwc-control to raise/show app's window without ever blocking process 1.
 * The socket stays non-blocking (SOCK_NONBLOCK + MSG_DONTWAIT); if labwc-control
 * has not replied immediately, the descriptor is polled by PID 1's main loop
 * until reply or its 150 ms deadline (show_window_tick). */
static int show_window(struct app *app, int running, char *why, size_t size)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX, .sun_path = APP_WINDOW_CONTROL };
    char message[128];
    app_show_close(app);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    /* A native window's app id is its name; it has no tray to ask instead. */
    int n = snprintf(message, sizeof message, "%s %s", app->native ? "raise" : "show", app->name);
    const char *err = NULL;
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof address) < 0)
        err = "the shared display's window control (labwc-control) is not running";
    else if (send(fd, message, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT) != n)
        err = "cannot send window request";
    else {
        ssize_t got = recv(fd, message, sizeof message - 1, MSG_DONTWAIT);
        if (got > 0) {
            close(fd);
            message[got] = '\0';
            int ok = strncmp(message, "ok ", 3) == 0;
            if (ok || !running) return answer(why, size, ok ? 0 : -1, "%s", message);
            return answer(why, size, 0, "running; its window was not raised: %s",
                          strncmp(message, "error ", 6) == 0 ? message + 6 : message);
        }
        if (got < 0 && (errno == EAGAIN || errno == EINTR)) {
            app->show_fd = fd;
            app->show_deadline = uptime() + 0.15;
            return answer(why, size, 0, "%s %s", app->native ? "raise" : "show", app->name);
        }
        err = "window control closed";
    }
    if (fd >= 0) close(fd);
    return answer(why, size, running ? 0 : -1, "%s%s", running ? "running; its window was not raised: " : "", err);
}

/* A host program as a window of its own on the shared display (the top
 * bar's status areas, a file opened on the shared display). Only the fixed
 * programs in the native catalog, with a target checked here; a single-window program
 * already open is raised (settings: told its new page). */
int apps_window_open(const char *program, const char *target, char *why, size_t size)
{
    const struct base_native_program *p = base_native_find(program);
    if (!p) return answer(why, size, -1, "no such window program");
    if (!base_native_validate(p, target, 1)) {
        if (errno == ENAMETOOLONG) return answer(why, size, -1, "target too long");
        if (p->target == BASE_NATIVE_PAGE && errno == ENOENT)
            return answer(why, size, -1, "unknown settings page");
        if (p->target == BASE_NATIVE_NONE) return answer(why, size, -1, "%s takes no target", p->program);
        if (errno == EINVAL) return answer(why, size, -1, "invalid target");
        return answer(why, size, -1, "%s cannot open %.200s", p->program, target);
    }
    discover();
    int windows = 0;
    struct app *app = NULL;
    for (int i = 0; i < count; i++) {
        if (apps[i].native == p && (cg_state(&apps[i], 0) || apps[i].launcher || visible_phase(&apps[i]) == APP_STARTING)) {
            app = &apps[i];
        }
        windows += apps[i].native != NULL;
    }
    if (app && p->single) {
        if (p->floating) {
            /* A centered overlay is already on top: a second shortcut toggles it closed. */
            if (app->launcher != 0 && app->request_fd >= 0 && write(app->request_fd, "close\n", 6) == 6) {
                app->seat_suspend = 0;
                return answer(why, size, 0, "%s closed", p->program);
            }
            int rc = app_step(app, APP_REQUEST, &(struct app_request){ .action = "stop", .why = why, .size = size });
            if (rc == 0) app->seat_suspend = 0;
            return rc;
        }
        if (target[0] && p->target == BASE_NATIVE_PAGE) {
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
    app = app_slot_init(name, p);
    snprintf(app->target, sizeof app->target, "%s", target);
    /* Not through apps_action: its look would forget an entry not started. */
    if (app_step(app, APP_REQUEST, &(struct app_request){ .action = "start", .why = why, .size = size }) != 0)
        return -1; /* forgotten at the next look: nothing of it runs */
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
        int rc = app_step(app, APP_REQUEST, &(struct app_request){ .action = "stop", .why = why, .size = sizeof why });
        if (rc < 0) {
            say("apps: stop %s (%s) deferred: %s", program, app->name, why);
        } else {
            app->seat_suspend = 0;
            if (strcmp(why, "already closed") != 0 && strcmp(why, "stop already in progress") != 0) {
                say("apps: stop %s (%s): %s", program, app->name, why);
            }
        }
        left |= app->launcher || app->job || app->phase || cg_state(app, 0);
    }
    return left;
}

int apps_action(const char *action, const char *name, char *why, size_t size)
{
    int own_tor = strcmp(action, "open-own-tor") == 0 || strcmp(action, "start-own-tor") == 0;
    if (own_tor) action = action[0] == 'o' ? "open" : "start";
    discover();
    struct app *app = lookup(name);
    if (!app) return answer(why, size, -1, "unknown container");
    int rc = app_step(app, APP_REQUEST, &(struct app_request){ action, NULL, own_tor, why, size, 0, 0 });
    if (rc == 0) app->seat_suspend = 0;
    return rc;
}

int apps_open_mode(const char *name, const char *target, int own_tor, char *why, size_t size)
{
    discover();
    struct app *app = lookup(name);
    if (!app || app->native) return answer(why, size, -1, "unknown container");
    int rc = app_step(app, APP_REQUEST, &(struct app_request){ "open", target, own_tor, why, size, 0, 0 });
    if (rc == 0) app->seat_suspend = 0;
    return rc;
}

/* A container resumes through locachy-app (including QMP and reclaim
 * cancellation); only native windows thaw directly here. */
static int app_step(struct app *app, enum app_event event, const struct app_request *req)
{
    if (event == APP_REAP) {
        int launcher = req->pid == app->launcher, status = req->status;
        if (!launcher && req->pid != app->job) return 0;
        *(launcher ? &app->launcher : &app->job) = 0;
        if (app->phase == APP_CANCEL_PENDING ||
            (launcher ? app->launcher_generation : app->job_generation) != app->generation) return 1;
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (app->native && launcher) {
            apps_session_close(app->session_owner);
            app->session_owner = -1;
            cg_kill(app);
            if (app->request_fd >= 0) close(app->request_fd);
            app->request_fd = -1;
            if (app->phase != APP_STOPPING) {
                if (code && !(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM)) {
                    failure(app, "%s exited with status %d; inspect " APP_RUN "/%.63s.log",
                            app->native->program, code, app->name);
                } else set_phase(app, APP_IDLE, 0);
            }
        } else if (!(launcher && app->phase == APP_STOPPING)) {
            if (code) {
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
                    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = '\0';
                    line = strrchr(text, '\n');
                    line = line ? line + 1 : (from == 0 ? text : NULL);
                }
                if (!line || strncmp(line, prefix, sizeof prefix - 1) != 0 || !line[sizeof prefix - 1]) {
                    failure(app, "%s exited with status %d; inspect " APP_RUN "/%.63s.log",
                            launcher ? "application" : "container operation", code, app->name);
                } else {
                    for (char *p = line; *p; p++)
                        if ((unsigned char)*p < 32 || (unsigned char)*p == 127) *p = ' ';
                    failure(app, "%s", line + sizeof prefix - 1);
                }
            } else if (app->phase != (launcher ? APP_STARTING : APP_STOPPING)) set_phase(app, APP_IDLE, 0);
        }
        return 1;
    }
    if (event == APP_TICK) {
        if (app->phase == APP_CANCEL_PENDING) {
            if (!app->job && !(app->launcher > 0 && !cg_state(app, 0))) {
                app->phase = APP_STOPPING; /* keep the stop deadline after reaping */
                pid_t pid = launch(app, "stop");
                if (pid < 0) failure(app, "cannot finish cancelling application start");
                else { app->job = pid; app->job_generation = app->generation; }
            }
            return 0;
        }
        if (app->phase == APP_WAIT_DISPLAY && display_ready()) {
            app->phase = APP_STARTING; /* use the original deadline */
            pid_t pid = app->native ? launch_native(app) : launch(app, app->target[0] ? "open" : "start");
            if (pid < 0) {
                failure(app, app->native ? "cannot start the window's program" : "cannot start container operation");
                return 0;
            }
            app->launcher = pid;
            app->launcher_generation = app->generation;
        }
        if (app->native && app->ready_fd >= 0) {
            char byte;
            ssize_t n = read(app->ready_fd, &byte, 1);
            if (n >= 0 || (errno != EAGAIN && errno != EINTR)) {
                close(app->ready_fd);
                app->ready_fd = -1;
                if (n > 0) {
                    app->seen_ready = 1;
                    if (app->session_owner >= 0) apps_session_bind(app->session_owner, app->launcher);
                } else if (app->launcher && visible_phase(app) == APP_STARTING) {
                    failure(app, "no window was shown; inspect " APP_RUN "/%.63s.log", app->name);
                    cg_kill(app);
                }
            }
        }
        if (visible_phase(app) == APP_STARTING) {
            if (app->native) {
                if (app->seen_ready && app->launcher) set_phase(app, APP_IDLE, 0);
                else if (!app->seen_ready && !app->launcher && app->phase != APP_WAIT_DISPLAY) {
                    failure(app, "the program ended before showing a window; inspect " APP_RUN "/%.63s.log", app->name);
                    cg_kill(app);
                }
            } else if (app->phase == APP_STARTING) {
                char ready[sizeof APP_RUN + 80];
                snprintf(ready, sizeof ready, APP_RUN "/%s.ready", app->name);
                if (access(ready, F_OK) == 0 && cg_state(app, 0)) set_phase(app, APP_IDLE, 0);
                else if (!app->launcher && !cg_state(app, 0)) failure(app, "application exited before becoming ready");
            }
        }
        if (app->phase == APP_STOPPING && !app->job && !app->launcher && !cg_state(app, 0)) set_phase(app, APP_IDLE, 0);
        if (app->deadline > 0 && uptime() >= app->deadline) {
            int window = app->native && visible_phase(app) == APP_STARTING;
            failure(app, "%s timed out; inspect " APP_RUN "/%.63s.log", states[visible_phase(app)], app->name);
            if (window) cg_kill(app);
        }
        return 0;
    }

    const char *action = req->action, *target = req->target;
    char *why = req->why;
    size_t size = req->size;
    int native = app->native != NULL, pop = cg_state(app, 0), exists = pop || (native && app->launcher);
    int opening = strcmp(action, "open") == 0, showing = strcmp(action, "show") == 0;
    int resuming = strcmp(action, "resume") == 0, starting = strcmp(action, "start") == 0;
    int stopping = strcmp(action, "stop") == 0, freezing = strcmp(action, "freeze") == 0;
    enum app_phase phase = visible_phase(app);
    const char *busy = native ? "window operation still in progress" : "container operation still in progress";
    const char *launch_error = native ? "cannot start window operation" : "cannot start container operation";
    if (native && req->own_tor) return answer(why, size, -1, "unknown window action");
    int show_resumed = 0;
    if (target) {
        if (!target[0] || strlen(target) >= sizeof app->target || strchr(target, '\n'))
            return answer(why, size, -1, "cannot open that");
    } else if (opening || showing || (native && resuming)) {
        if (native ? phase != APP_IDLE : app->job || (phase && phase != APP_STARTING))
            return answer(why, size, -1, "%s", busy);
        if (!native && opening && phase == APP_STARTING) return answer(why, size, 0, "open accepted");
        if (exists) {
            if (native) {
                char path[CG_PATH_MAX];
                int dir = open(cg_path(path, app->name, NULL), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                int rc = dir < 0 ? -1 : native_thaw(dir), err = errno;
                struct cgroup_events state;
                if (rc == 0 && resuming) {
                    rc = cgroup_events_at(dir, NULL, &state);
                    err = errno;
                }
                if (dir >= 0) close(dir);
                if (rc < 0) return answer(why, size, -1, N_("cannot confirm window thaw: %s"), strerror(err));
                if (!resuming) return show_window(app, 1, why, size);
                if (state.populated < 0) return answer(why, size, -1, N_("window occupancy is unknown after thaw"));
                if (!state.populated) return answer(why, size, -1, "window exited while resuming");
                return answer(why, size, 0, "resume accepted");
            }
            if (cg_state(app, 1) == 0) return show_window(app, opening, why, size);
            show_resumed = resuming = 1;
            action = "resume";
        } else {
            if (!opening) return answer(why, size, -1, native ? "window is closed" : "container is closed");
            action = "start";
            starting = 1;
        }
    }
    if (!opening && !starting && !resuming && !freezing && !stopping)
        return answer(why, size, -1, native ? "unknown window action" : "unknown container action");
    if (native && starting && exists) return answer(why, size, 0, "already running");
    if (stopping && native && phase == APP_STARTING) {
        set_phase(app, APP_IDLE, 0);
    } else if (!show_resumed && (phase || app->job || (!native && app->launcher > 0 && !pop))) {
        if (!stopping) return answer(why, size, -1, "%s", busy);
        if (phase == APP_STOPPING) return answer(why, size, 0, "stop already in progress");
        if (native) return answer(why, size, -1, "%s", busy);
        int wait = 0;
        app->own_tor = 0;
        app->target[0] = app->error[0] = 0;
        set_phase(app, APP_IDLE, 0);
        if (app->job > 0) { kill(-app->job, SIGKILL); kill(app->job, SIGKILL); wait = 1; }
        if (app->launcher > 0 && !cg_state(app, 0)) { kill(-app->launcher, SIGKILL); kill(app->launcher, SIGKILL); wait = 1; }
        if (wait) {
            app->generation++;
            set_phase(app, APP_CANCEL_PENDING, app_is_vm(app) ? 60 : 12);
            return answer(why, size, 0, "stop accepted");
        }
    }
    if (!native && starting && exists) resuming = 1, starting = 0, action = "resume";
    if (resuming && !exists) return answer(why, size, -1, "container is not running");
    if ((stopping || freezing) && !exists) {
        if (stopping || native) app->error[0] = '\0';
        return answer(why, size, 0, "already closed");
    }
    if (native && freezing && cg_state(app, 1) == 1) return answer(why, size, 0, "already frozen");
    if (target) {
        snprintf(app->target, sizeof app->target, "%s", target);
        app->error[0] = '\0';
        starting = !exists;
        app->own_tor = exists ? 0 : req->own_tor;
    }
    char path[sizeof APP_RUN + CG_PATH_MAX];
    if (starting) {
        app->generation++;
        if (native) app->error[0] = '\0';
        else {
            app->own_tor = req->own_tor;
            snprintf(path, sizeof path, APP_RUN "/%s.ready", app->name);
            unlink(path);
            if (!target) {
                snprintf(path, sizeof path, APP_RUN "/%s.log", app->name);
                int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (fd >= 0) close(fd);
            }
        }
        if (!display_ready()) {
            app->error[0] = '\0';
            set_phase(app, APP_WAIT_DISPLAY, 25);
            return answer(why, size, 0, "start accepted");
        }
    }
    if (stopping || freezing) apps_sessions_revoke(cg_path(path, app->name, NULL));
    pid_t pid = native && starting ? launch_native(app) : launch(app, action);
    if (pid < 0) return answer(why, size, -1, "%s: %s",
                               native && starting ? "cannot start the window's program" : launch_error, strerror(errno));
    /* Clipboard sync/check, freezer transition and cancellation have their
     * own bounded time before the asynchronous helper is judged. */
    phase = starting || resuming ? APP_STARTING : target ? APP_OPENING : stopping ? APP_STOPPING : APP_FREEZING;
    *(starting ? &app->launcher : &app->job) = pid;
    *(starting ? &app->launcher_generation : &app->job_generation) = app->generation;
    set_phase(app, phase, starting ? 20 : resuming || target ? 8 : (stopping && app_is_vm(app)) ? 60 : 12);
    app->error[0] = '\0';
    if (show_resumed) return show_window(app, opening, why, size);
    if (target && !starting) {
        if (show_window(app, 0, why, size) != 0) answer(why, size, 0, "opening in %s", app->name);
        return 0;
    }
    return answer(why, size, 0, "%s accepted", starting ? "start" : action);
}

int apps_reap(pid_t pid, int status)
{
    for (int i = 0; i < count; i++) {
        if (app_step(&apps[i], APP_REAP, &(struct app_request){ .pid = pid, .status = status })) {
            apps_tick();
            return 1;
        }
    }
    return 0;
}
