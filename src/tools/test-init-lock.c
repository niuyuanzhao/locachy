/* The lock screen in process 1 (init.c's lock, unlock, and gone
 * and message while locked), without DRM, inputs, or PID 1. Home and the
 * tasks are frames on socketpairs as in test-init-screen, their release
 * acknowledgements answered at once; the one screen and the one keyboard are
 * doubles that refuse to be lent to two programs at once. The lock program is
 * this test itself, started by start() as process 1 starts it, which says
 * "locked" when given the screen and exits with the code it is sent.
 * start() makes its cgroups in /sys/fs/cgroup, so this runs only on a tmpfs
 * there, in user and mount namespaces of its own (no real root):
 *   unshare --user --map-root-user --mount --propagation private sh -c \
 *       'mount -t tmpfs tmpfs /sys/fs/cgroup && exec ./init-lock'
 * The screen, keyboard, pointer and control_send stand-ins and process 1's
 * log (say, read back) take test_ names, so the base library linked beside
 * them keeps its own; the rest of the control channel is the library's. */
#define LOCK_STATE_FILE CGROUP "/locked" /* state_flag's files (drives reads this one), on the tmpfs */
#define KEEP_AWAKE_STATE_FILE CGROUP "/keep-awake"
#define say test_say
#define screen_refresh test_screen_refresh
#define screen_places test_screen_places
#define screen_lend_outputs test_screen_lend_outputs
#define screen_take_back test_screen_take_back
#define screen_drop_master test_screen_drop_master
#define keys_lend test_keys_lend
#define keys_take_back test_keys_take_back
#define keys_leds test_keys_leds
#define keys_locks test_keys_locks
#define keys_set_locks test_keys_set_locks
#define keys_caps_owner test_keys_caps_owner
#define keys_set_caps test_keys_set_caps
#define pointer_lend test_pointer_lend
#define pointer_take_back test_pointer_take_back
#define control_send test_control_send
#define main init_main
#include "../init/init.c"
#undef main
#include <assert.h>
#include <linux/magic.h>
#include <stdarg.h>
#include <sys/vfs.h>

static char said[4096]; /* process 1's log lines since it was last emptied */
void say(const char *fmt, ...)
{
    size_t n = strlen(said);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
    n = strlen(said);
    if (n + 1 < sizeof said) {
        said[n] = '\n';
        said[n + 1] = 0;
    }
}

/* Containers: none here, and nothing reaches them while locked (abort). */
void apps_list(char *buf, size_t size) { if (size) buf[0] = 0; }
int apps_display_state(void) { return APPS_DISPLAY_ACTIVE; }
int apps_seat_suspend(int suspend) { (void)suspend; return 0; }
int apps_request(const char *action, const char *name, const char *target, char *why, size_t size)
{ (void)action; (void)name; (void)target; (void)why; (void)size; abort(); }
int apps_window_runs(unsigned flags) { (void)flags; return 0; }
int apps_window_open(const char *program, const char *target, char *why, size_t size)
{ (void)program; (void)target; (void)why; (void)size; abort(); }
int apps_display_watch_open(void) { abort(); }
int apps_display_watch_drain(int fd) { (void)fd; abort(); }
void apps_tick(void) {}
void apps_display_ready(void) {}
int apps_reap(pid_t pid, int status) { (void)pid; (void)status; return 0; }
int apps_session_holding(const char *cgroup) { (void)cgroup; return 0; }
void apps_sessions_revoke(const char *cgroup) { (void)cgroup; }
static int sessions_locked;
void apps_sessions_locked(int locked) { sessions_locked = locked; }
int apps_sleep_inhibited(void) { return 0; }
int apps_stop_program(const char *program) { (void)program; return 0; }

/* One screen, the built-in panel; its lease is lent to one program at a time
 * and what comes back is what was lent. */
static uint32_t leased, next_lessee = 40;
int screen_refresh(void) { return 1; }
int screen_places(struct screen_output *out, int max)
{
    if (max < 1) return 0;
    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "eDP-1");
    out->width = 1366;
    out->height = 768;
    out->internal = 1;
    return 1;
}
static int lease(uint32_t *lessee)
{
    assert(leased == 0); /* never two programs on the one screen */
    leased = *lessee = next_lessee++;
    return open("/dev/null", O_RDONLY | O_CLOEXEC);
}
int screen_lend_outputs(const char *const *names, int n, uint32_t *lessee)
{
    assert(names ? n == 1 && strcmp(names[0], "eDP-1") == 0 : n == 0);
    return lease(lessee);
}
int screen_take_back(uint32_t lessee)
{
    assert(lessee != 0 && lessee == leased);
    leased = 0;
    return 0;
}
int screen_drop_master(uint32_t lessee) { (void)lessee; return 0; }

/* One keyboard, its copies lent to one program at a time. */
static int kbd_lent;
int keys_lend(int *fds, int max)
{
    if (max < 1) return 0;
    assert(kbd_lent == 0);
    fds[0] = open("/dev/null", O_RDONLY | O_CLOEXEC);
    kbd_lent = 1;
    return 1;
}
void keys_take_back(const int *fds, int n)
{
    assert(n >= 0 && n <= kbd_lent); /* only what was lent comes back */
    for (int i = 0; i < n; i++) close(fds[i]);
    kbd_lent -= n;
}
void keys_leds(int on) { (void)on; }
int keys_locks(void) { return 0; }
void keys_set_locks(int locks) { (void)locks; }
void keys_caps_owner(int on) { (void)on; }
void keys_set_caps(int on) { (void)on; }
int *pointer_lend(size_t *n, char paths[][POINTER_PATH], size_t max) { (void)paths; (void)max; *n = 0; return NULL; }
void pointer_take_back(int *fds, size_t n) { assert(!fds && n == 0); }

/* control_send as the library's (descriptors as SCM_RIGHTS), except that a
 * test frame asked to release the screen answers at once ("released" from
 * its program's end, peer_of). */
static int peer_of[256];
static int test_peer(int sock)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int at = 0, n = 0;
    for (struct frame *f; (f = frame_next(&at));) all[n++] = f;
    for (int k = 0; k < n; k++) {
        if (all[k] != &locker && all[k]->pid > 0 && all[k]->ctl == sock) return peer_of[sock];
    }
    return -1;
}
int control_send(int sock, const char *msg, size_t len, const int *fds, int nfds)
{
    char space[CMSG_SPACE(sizeof(int) * CONTROL_MAX_FDS)] = { 0 };
    struct iovec iov = { .iov_base = (void *)msg, .iov_len = len };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (nfds > 0) {
        m.msg_control = space;
        m.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)nfds);
    }
    if (sendmsg(sock, &m, MSG_NOSIGNAL) < 0) return -1;
    int peer = len == 7 && memcmp(msg, "release", 7) == 0 ? test_peer(sock) : -1;
    if (peer >= 0) assert(send(peer, "released", 8, 0) == 8);
    return 0;
}

/* The lock program, as this test runs in start()'s child. */
static int fake_lock(void)
{
    char msg[CONTROL_MAX];
    int fds[CONTROL_MAX_FDS], n;
    for (;;) {
        int len = control_recv(3, msg, sizeof msg, fds, &n);
        for (int i = 0; i < n; i++) close(fds[i]);
        if (len <= 0) return 2;
        if (strcmp(msg, "take") == 0) control_send(3, "locked", 6, NULL, 0); /* "take" NUL locks */
        else if (strncmp(msg, "exit ", 5) == 0) return atoi(msg + 5);
    }
}

static void cgroup_file(const char *cgroup, const char *name, const char *text)
{
    char path[160];
    snprintf(path, sizeof path, "%s/%s", cgroup, name);
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

/* A frame with its own control socket (its program's end in *peer) and a
 * cgroup on the tmpfs whose freezing is done at once. */
static void frame(struct frame *f, const char *name, int *peer)
{
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0 && pair[0] < 256);
    memset(f, 0, sizeof *f);
    f->ctl = pair[0];
    peer_of[pair[0]] = *peer = pair[1];
    f->pid = 1000;
    snprintf(f->name, sizeof f->name, "%s", name);
    assert(snprintf(f->cgroup, sizeof f->cgroup, CGROUP "/%s", name) < (int)sizeof f->cgroup);
    assert(mkdir(f->cgroup, 0700) == 0);
    cgroup_file(f->cgroup, "cgroup.kill", "0");
    /* A cgroup v2 directory always has cgroup.freeze; freeze() reports a failed write. */
    cgroup_file(f->cgroup, "cgroup.freeze", "0");
    cgroup_file(f->cgroup, "cgroup.events", "populated 1\nfrozen 1\n");
}

/* The screen and the keyboard are f's alone; with NULL, nobody's (nothing
 * is shown). */
static int only(const struct frame *f)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int at = 0, n = 0;
    for (struct frame *f; (f = frame_next(&at));) all[n++] = f;
    for (int k = 0; k < n; k++) {
        if (all[k] != f && (all[k]->screens || all[k]->nkbd)) return 0;
    }
    if (f == NULL) return showing(0) == NULL && leased == 0 && kbd_lent == 0;
    return showing(0) == f && f->screens == 1 && f->lessee == leased && f->nkbd == 1;
}

/* What the frame's program was last told (its peer's next messages, read
 * until one starting with first); fields joined by spaces. */
static char told[256];
static const char *last_told(int peer, const char *first)
{
    char msg[CONTROL_MAX], *fields[16];
    int fds[CONTROL_MAX_FDS], nfds;
    told[0] = 0;
    for (;;) {
        struct pollfd w = { .fd = peer, .events = POLLIN };
        if (poll(&w, 1, 0) != 1) return told;
        int len = control_recv(peer, msg, sizeof msg, fds, &nfds);
        for (int i = 0; i < nfds; i++) close(fds[i]);
        if (len <= 0) return told;
        int n = control_fields(msg, len, fields, 15);
        if (first == NULL || strcmp(fields[0], first) != 0) continue;
        size_t at = 0;
        for (int i = 0; i < n; i++) at += (size_t)snprintf(told + at, sizeof told - at, i ? " %s" : "%s", fields[i]);
        return told;
    }
}

/* Forget what the frame's program was told so far. */
static void drain(int peer)
{
    last_told(peer, NULL);
}

/* A message from the frame's program, as process 1 receives it. */
static void from(struct frame *f, int peer, const char *const *fields)
{
    assert(control_send_fields(peer, fields) == 0);
    message(f);
}

/* The lock's socket closes (it has ended): process 1 sees it. */
static void lock_closes(void)
{
    while (locker.pid > 0) {
        struct pollfd w = { .fd = locker.ctl, .events = POLLIN };
        assert(poll(&w, 1, 5000) == 1);
        message(&locker);
    }
}

/* The lock program ends with code. */
static void lock_ends(int code)
{
    char text[16];
    int len = snprintf(text, sizeof text, "exit %d", code);
    cgroup_file(locker.cgroup, "cgroup.events", "populated 0\n");
    assert(control_send(locker.ctl, text, (size_t)len, NULL, 0) == 0);
    lock_closes();
}

int main(int argc, char **argv)
{
    if (strcmp(argv[0], "/proc/self/exe") == 0) return fake_lock();
    assert(argc == 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct statfs fs;
    assert(statfs(CGROUP, &fs) == 0 && fs.f_type == TMPFS_MAGIC); /* never the real cgroups */
    int hp, tp, dp;

    frame(&home, "home", &hp);
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(nplaces == 1 && only(&home) && !home.frozen);

    lock_argv[0] = "/nonexistent/lock";
    said[0] = 0;
    lock_enter(0);
    assert(!locked && locker.pid == 0 && only(&home) && !home.frozen && strstr(said, "not installed; not locking"));
    assert(access(LOCK_STATE_FILE, F_OK) != 0);
    puts("PASS without the lock program a manual lock is refused (the lid fails closed: the last check)");

    lock_argv[0] = "/proc/self/exe";
    lock_enter(LOCK_FAIL_CLOSED);
    assert(poll(&(struct pollfd){ .fd = locker.ctl, .events = POLLIN }, 1, 2000) == 1);
    message(&locker);
    assert(locked == LOCK_RENDERED && locker.pid > 0 && only(&locker) && home.frozen);
    assert(access(LOCK_STATE_FILE, F_OK) == 0);
    puts("PASS from home: home released and frozen, the lock alone on the screen with the keyboard after the locker reports ready");
    drain(hp);
    from(&home, hp, (const char *[]){ "open", "/usr/bin/x", NULL });
    assert(strcmp(last_told(hp, "ended"), "ended /usr/bin/x -1") == 0);
    from(&home, hp, (const char *[]){ "open-on", "eDP-1", "/usr/bin/x", NULL });
    assert(strcmp(last_told(hp, "ended"), "ended /usr/bin/x -1") == 0);
    from(&home, hp, (const char *[]){ "app", "start", "qq", NULL });
    assert(strcmp(last_told(hp, "app-result"), "app-result error qq the screen is locked") == 0);
    from(&home, hp, (const char *[]){ "window", "files", NULL });
    assert(strcmp(last_told(hp, "window-result"), "window-result error files the screen is locked") == 0);
    assert(tasks[0].depth == 0 && display_front == NULL && only(&locker));
    puts("PASS while locked, open, open-on, app and window (sent before home was frozen) are refused");
    drain(hp);
    lock_ends(0);
    assert(!locked && only(&home) && !home.frozen && places[0].task == NULL && display_front == NULL);
    assert(strcmp(last_told(hp, "take"), "take 0") == 0);
    assert(access(LOCK_STATE_FILE, F_OK) != 0 && errno == ENOENT);
    puts("PASS the lock exiting 0 unlocks: home thawed and given the screen and the keyboard");

    /* The lock killed (SIGTERM here; a crash or the OOM killer alike) and
     * reaped by process 1 (SIGCHLD) before it sees the socket close, as its
     * main loop may: reap() keeps the lock's status and gone() reads that,
     * not 0. Then a lock that exited 0 but whose status was taken where it
     * was not kept: gone() reads 255, never 0. Both times still locked,
     * nothing on the screen until the lock is started again. */
    lock_grace = 60;
    lock_enter(LOCK_GRACE);
    assert(poll(&(struct pollfd){ .fd = locker.ctl, .events = POLLIN }, 1, 2000) == 1);
    message(&locker);
    assert(locked && only(&locker) && lock_grace_until > base_monotonic_ms());
    pid_t killed = locker.pid;
    cgroup_file(locker.cgroup, "cgroup.events", "populated 0\n");
    assert(kill(killed, SIGTERM) == 0);
    for (double t0 = base_monotonic_ms(); kill(killed, 0) == 0; usleep(1000)) { /* until no longer a zombie */
        assert(base_monotonic_ms() - t0 < 5000);
        reap();
    }
    assert(locker.reaped && WIFSIGNALED(locker.status) && WTERMSIG(locker.status) == SIGTERM);
    lock_closes();
    assert(locked == LOCK_RETRY && locker.pid == 0 && only(NULL) && home.frozen &&
           lock_start_at > base_monotonic_ms() && lock_grace_until < 0);
    lock_grace = 0;
    lock_start(); /* the main loop, at lock_start_at */
    assert(locked && locker.pid > 0 && locker.pid != killed && only(&locker));
    pid_t lost = locker.pid;
    cgroup_file(locker.cgroup, "cgroup.events", "populated 0\n");
    assert(control_send(locker.ctl, "exit 0", 6, NULL, 0) == 0);
    int status;
    assert(waitpid(lost, &status, 0) == lost && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    lock_closes();
    assert(locked && locker.pid == 0 && only(NULL) && home.frozen && lock_start_at > base_monotonic_ms());
    lock_start();
    assert(locked && locker.pid > 0 && locker.pid != lost && only(&locker));
    lock_ends(0);
    assert(!locked && only(&home) && !home.frozen);
    puts("PASS a failed lock clears grace and restarts; a lost exit status is not an unlock");

    frame(&tasks[0].f[0], "term", &tp);
    tasks[0].depth = 1;
    tasks[0].f[0].frozen = 1; /* waiting, as one home opened before */
    snprintf(tasks[0].key, sizeof tasks[0].key, "term");
    char *term_argv[] = { "term", NULL };
    assert(do_open(-1, term_argv) == 0);
    home_wait(term_argv);
    assert(places[0].task == &tasks[0] && only(&tasks[0].f[0]) && !tasks[0].f[0].frozen && home.frozen);
    assert(strcmp(home_waits, "term") == 0);
    from(&tasks[0].f[0], tp, (const char *[]){ "lock", NULL }); /* key_lock in the task */
    assert(locked && only(&locker) && tasks[0].f[0].frozen && home.frozen);
    drain(tp);
    from(&tasks[0].f[0], tp, (const char *[]){ "call", "/usr/bin/y", NULL });
    assert(strcmp(last_told(tp, "returned"), "returned /usr/bin/y -1") == 0 && tasks[0].depth == 1);
    assert(!call_target_allowed("/usr/bin/y") && !call_target_allowed("/usr/local/bin/../bin/sh") &&
           call_target_allowed("/usr/local/bin/settings") && call_target_allowed("/usr/local/lib/locachy/user-shell"));
    pid_t first = locker.pid;
    lock_ends(1);
    assert(locked && locker.pid == 0 && only(NULL) && lock_start_at > base_monotonic_ms());
    lock_start(); /* the main loop, at lock_start_at */
    assert(locked && locker.pid > 0 && locker.pid != first && only(&locker));
    lock_ends(0);
    assert(!locked && places[0].task == &tasks[0] && only(&tasks[0].f[0]) && !tasks[0].f[0].frozen && home.frozen);
    puts("PASS a task asks (key_lock); the lock ending otherwise starts it again; unlocked, back to the task");

    lock_enter(0);
    assert(locked && only(&locker) && tasks[0].f[0].frozen);
    cgroup_file(tasks[0].f[0].cgroup, "cgroup.events", "populated 0\n");
    tasks[0].f[0].reaped = 1;
    tasks[0].f[0].status = 0;
    drain(hp);
    gone(&tasks[0].f[0]); /* it ended while locked */
    assert(tasks[0].depth == 0 && places[0].task == NULL && only(&locker) && home.frozen && !home_waits[0]);
    assert(strcmp(last_told(hp, "ended"), "ended term 0") == 0); /* home waited for it */
    lock_ends(0);
    assert(!locked && only(&home) && !home.frozen);
    close(tp);
    puts("PASS a task ending while locked leaves the lock alone on the screen; home, waiting for it, is told; "
         "unlocked, home");

    frame(&tasks[2].f[0], "display", &dp);
    tasks[2].depth = 1;
    tasks[2].f[0].shared_display = 1;
    snprintf(tasks[2].key, sizeof tasks[2].key, "display");
    do_switch(0, 1); /* a swipe from home */
    assert(display_front == &tasks[2] && only(&tasks[2].f[0]) && home.frozen);
    from(&tasks[2].f[0], dp, (const char *[]){ "lock", NULL }); /* seat, on key_lock in the shared display */
    assert(locked && only(&locker) && !tasks[2].f[0].frozen && home.frozen && lock_grace_until < 0);
    /* A late idle-lock or second lock_enter(LOCK_GRACE) while already locked must
     * NEVER attach a passwordless grace window, and REBOOT/POWEROFF are denied. */
    lock_grace = 30;
    lock_after = 2;
    auto_lock = 1;
    lock_enter(LOCK_GRACE);
    assert(locked && lock_grace_until < 0);
    from(&tasks[2].f[0], dp, (const char *[]){ "idle-lock", NULL });
    assert(locked && lock_grace_until < 0);
    input_seen();
    assert(locked && only(&locker));
    from(&tasks[2].f[0], dp, (const char *[]){ "reboot", NULL });
    from(&tasks[2].f[0], dp, (const char *[]){ "poweroff", NULL });
    assert(shutdown_how < 0 && locked && only(&locker));
    from(&tasks[2].f[0], dp, (const char *[]){ "switch", "next", NULL });
    assert(locked && only(&locker) && display_front == &tasks[2]);
    lock_ends(0);
    assert(!locked && only(&tasks[2].f[0]) && display_front == &tasks[2] && !tasks[2].f[0].frozen);
    puts("PASS the shared display asks (seat): released, not frozen; no switch/reboot/poweroff/grace-downgrade while locked; back to it after");

    assert(base_monotonic_ms() - active_at < 1000); /* unlocking was input */
    lock_after = 2;
    assert(idle_lock_at() < 0); /* the shared display has the screen: labwc knows */
    go_home(0);
    assert(display_front == NULL && only(&home));
    active_at = base_monotonic_ms() - 2500;
    assert(idle_lock_at() >= 0 && idle_lock_at() <= base_monotonic_ms());
    lock_after = 0;
    assert(idle_lock_at() < 0);
    lock_after = 2;
    auto_lock = 0;
    assert(idle_lock_at() < 0);
    auto_lock = 1;
    locked = 1;
    assert(idle_lock_at() < 0);
    locked = 0;
    puts("PASS idleness: lock_after s after the last input with a direct program on the screen; "
         "not on the shared display, nor while locked, nor with 0 or Auto-lock off; unlocking counts as input");

    /* Keep awake holds off only the idle lock: the key's and the lid's lock
     * as always. While locked it cannot be changed, not even by the shared
     * display, which may ask without a screen of its own. */
    from(&home, hp, (const char *[]){ "keep-awake", "on", NULL });
    assert(keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) == 0);
    active_at = base_monotonic_ms() - 2500;
    assert(idle_lock_at() < 0 && idle_tick(base_monotonic_ms()) == 0 && !locked);
    from(&home, hp, (const char *[]){ "lock", NULL });
    assert(locked && only(&locker) && home.frozen && access(LOCK_STATE_FILE, F_OK) == 0);
    from(&tasks[2].f[0], dp, (const char *[]){ "keep-awake", "off", NULL });
    from(&tasks[2].f[0], dp, (const char *[]){ "keep-awake", "toggle", NULL });
    assert(keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) == 0);
    lock_ends(0);
    assert(!locked && keep_awake && only(&home) && access(LOCK_STATE_FILE, F_OK) != 0);
    lock_enter(LOCK_FAIL_CLOSED);
    assert(locked && only(&locker) && home.frozen);
    lock_ends(0);
    active_at = base_monotonic_ms() - 2500;
    assert(!locked && keep_awake && idle_lock_at() < 0 && idle_tick(base_monotonic_ms()) == 0 && !locked);
    from(&tasks[2].f[0], dp, (const char *[]){ "keep-awake", "toggle", NULL });
    assert(!keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) != 0 && errno == ENOENT);
    assert(idle_lock_at() > base_monotonic_ms() && idle_tick(base_monotonic_ms()) == 0 && !locked && only(&home));
    puts("PASS Keep awake: no idle lock while on, the key's and the lid's lock as always; unchanged while locked and "
         "still on after; off, no lock at once");

    /* The lid without the lock program (lid_lock): locked all the same,
     * nothing gets the screen or the keyboard, and nothing starts the lock
     * again (no lock_start_at), whatever input comes: until a restart. */
    lock_argv[0] = "/nonexistent/lock";
    said[0] = 0;
    lock_enter(LOCK_FAIL_CLOSED);
    assert(locked == LOCK_CLOSED && sessions_locked && locker.pid == 0 && lock_start_at < 0 && only(NULL) && home.frozen);
    assert(strstr(said, "SECURITY") && access(LOCK_STATE_FILE, F_OK) == 0);
    input_seen();
    assert(locked && only(NULL));
    puts("PASS the lid without the lock program fails closed and revokes display sessions");
    close(hp);
    close(dp);
    puts("ALL PASSED");
    return 0;
}
