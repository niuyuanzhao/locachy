/* Process 1's application operations (init/apps.c) with real processes:
 * apps.c forks and runs test-apps-lifecycle-tool.sh as locachy-app, and this
 * program reaps them as process 1 does (a subreaper, apps_reap). The cgroups
 * are fixture files under FX (a compile-time path): cgroup.events is derived
 * from whether the processes cgroup.procs lists still live, as the kernel
 * would. Steps are ordered by the tool's events on a pipe and its FIFO gates;
 * every wait is bounded. Only the display (fixture files, no window control)
 * and the clock (uptime, to pass a deadline) are doubles.
 * Built and run by test-apps-lifecycle.sh. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#if !defined FX || !defined TOOL
#error "FX: the fixture directory; TOOL: test-apps-lifecycle-tool.sh installed (strings)"
#endif
#define APP_CONF FX "/conf"
#define APP_RUN FX "/run"
#define APP_TOOL TOOL
#define APP_CGROUP_ROOT FX "/cgroup"
#define APP_DISPLAY FX "/display"
#define APP_DISPLAY_READY FX "/display-ready"
#define APP_CLIPBOARD FX "/no-clipboard"
#define APP_PROC FX "/proc"
#define APP_SESSION_UID getuid()
#define APP_WAYLAND_RUNTIME FX
#define APP_WINDOW_CONTROL FX "/wc.sock"
#define uptime fixture_uptime
#include "../init/apps.c"
#undef uptime

int init_session_caps(int desired) { (void)desired; return -1; }
void init_session_caps_release(void) {}

#include <assert.h>
#include <stdarg.h>
#include <sys/un.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <time.h>

static double clock_offset;
static char said[65536];
static char evlog[262144];
static int evfd = -1, sigfd = -1, passed, failed;
static const char *names[16];
static int nnames;

double fixture_uptime(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9 + clock_offset;
}

void say(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(said);
    va_start(ap, fmt);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
    n = strlen(said);
    if (n + 1 < sizeof said) { said[n] = '\n'; said[n + 1] = '\0'; }
}

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    ok ? passed++ : failed++;
}

static void put_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(2);
    }
}

static int alive(pid_t pid)
{
    char path[64], text[512];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    char *got = fgets(text, sizeof text, f);
    fclose(f);
    char *end = got ? strrchr(text, ')') : NULL;
    return end && end[1] == ' ' && end[2] != 'Z';
}

/* cgroup.events of app_NAME, as the kernel keeps it: populated while one of
 * the processes it lists lives; frozen when populated and cgroup.freeze 1. */
static void sync_cgroup(const char *name)
{
    char path[512], text[64] = "0";
    int populated = 0;
    long pid;
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s/cgroup.procs", name);
    FILE *f = fopen(path, "re");
    while (f && fscanf(f, "%ld", &pid) == 1) populated |= alive((pid_t)pid);
    if (f) fclose(f);
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s/cgroup.freeze", name);
    f = fopen(path, "re");
    if (f && !fgets(text, sizeof text, f)) text[0] = '0';
    if (f) fclose(f);
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s/cgroup.events", name);
    char events[64];
    snprintf(events, sizeof events, "populated %d\nfrozen %d\n", populated, populated && text[0] == '1');
    put_file(path, events);
}

static void sync_all(void)
{
    for (int i = 0; i < nnames; i++) sync_cgroup(names[i]);
}

/* What process 1's reap does: every child that ended to apps_reap. Each is
 * noted in the event log ("reaped - PID STATUS"), in order with the tool's. */
static void reap_all(void)
{
    int status;
    pid_t pid;
    sync_all();
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        size_t n = strlen(evlog);
        snprintf(evlog + n, sizeof evlog - n, "reaped - %d %d\n", (int)pid,
                 WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
        sync_all();
        apps_reap(pid, status);
        sync_all();
    }
}

/* Up to ms for an event line, a child's end or the next 20 ms tick. */
static void pump(int ms)
{
    struct pollfd p[2] = { { .fd = evfd, .events = POLLIN }, { .fd = sigfd, .events = POLLIN } };
    if (poll(p, 2, ms) > 0) {
        if (p[0].revents & POLLIN) {
            size_t n = strlen(evlog);
            ssize_t got = read(evfd, evlog + n, sizeof evlog - n - 1);
            if (got > 0) evlog[n + (size_t)got] = '\0';
        }
        if (p[1].revents & POLLIN) {
            struct signalfd_siginfo si;
            while (read(sigfd, &si, sizeof si) == (ssize_t)sizeof si) {}
        }
    }
    reap_all();
}

/* The pid of the nth (from 1) "EVENT NAME PID" line, else 0; extra: its
 * fourth field. */
static pid_t event_pid(const char *event, const char *name, int nth, long *extra)
{
    char head[96];
    int len = snprintf(head, sizeof head, "%s %s ", event, name);
    for (const char *line = evlog; *line;) {
        const char *next = strchr(line, '\n');
        if (!next) break;
        if (!strncmp(line, head, (size_t)len) && --nth == 0) {
            long pid = 0, more = 0;
            int fields = sscanf(line + len, "%ld %ld", &pid, &more);
            if (extra) *extra = fields == 2 ? more : 0;
            return (pid_t)pid;
        }
        line = next + 1;
    }
    return 0;
}

static int event_count(const char *event, const char *name)
{
    int n = 0;
    while (event_pid(event, name, n + 1, NULL)) n++;
    return n;
}

/* Where an event line is in the log (its order), -1 if not there. */
static long event_at(const char *text)
{
    const char *at = strstr(evlog, text);
    return at ? (long)(at - evlog) : -1;
}

static pid_t wait_event(const char *event, const char *name, int nth, int ms)
{
    double until = fixture_uptime() + ms / 1e3;
    pid_t pid;
    while (!(pid = event_pid(event, name, nth, NULL)) && fixture_uptime() < until) pump(20);
    return pid;
}

static int reaped_status(pid_t pid)
{
    char text[48];
    snprintf(text, sizeof text, "reaped - %d ", (int)pid);
    const char *at = strstr(evlog, text);
    return at ? atoi(at + strlen(text)) : -1;
}

static int wait_reaped(pid_t pid, int ms)
{
    double until = fixture_uptime() + ms / 1e3;
    while (reaped_status(pid) < 0 && fixture_uptime() < until) pump(20);
    return reaped_status(pid);
}

/* NAME's row in apps_list: its state, and its error into error. */
static void state_of(const char *name, char *state, size_t size, char *error, size_t esize)
{
    static char list[16384];
    apps_list(list, sizeof list);
    snprintf(state, size, "absent");
    if (error) error[0] = '\0';
    size_t len = strlen(name);
    for (char *line = list; *line;) {
        char *next = strchr(line, '\n');
        if (next) *next = '\0';
        if (!strncmp(line, name, len) && line[len] == '\t') {
            char *st = line + len + 1, *tab = strchr(st, '\t');
            if (tab) *tab = '\0';
            snprintf(state, size, "%s", st);
            char *err = tab ? strrchr(tab + 1, '\t') : NULL;
            if (error && err) snprintf(error, esize, "%s", err + 1);
        }
        if (!next) break;
        line = next + 1;
    }
}

static int wait_state(const char *name, const char *want, int ms)
{
    char st[32];
    double until = fixture_uptime() + ms / 1e3;
    for (;;) {
        reap_all();
        state_of(name, st, sizeof st, NULL, 0);
        if (!strcmp(st, want)) return 1;
        if (fixture_uptime() >= until) return 0;
        pump(20);
    }
}

static int is_state(const char *name, const char *want)
{
    char st[32];
    reap_all();
    state_of(name, st, sizeof st, NULL, 0);
    return !strcmp(st, want);
}

static void gate(const char *name, const char *step)
{
    char path[512];
    snprintf(path, sizeof path, FX "/gate-%s-%s", name, step);
    unlink(path);
    if (mkfifo(path, 0600) != 0) { perror(path); exit(2); }
}

/* A line to the FIFO's reader, which opens it only after it has said that it waits: ENXIO until then. */
static int tell(const char *path)
{
    double until = fixture_uptime() + 2.0;
    int fd;
    while ((fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0 && errno == ENXIO && fixture_uptime() < until)
        usleep(5000);
    if (fd < 0) return 0;
    int ok = write(fd, "\n", 1) == 1;
    close(fd);
    return ok;
}

/* Lets the one waiting at gate STEP of NAME go on; the gate goes. */
static int release(const char *name, const char *step)
{
    char path[512];
    snprintf(path, sizeof path, FX "/gate-%s-%s", name, step);
    int ok = tell(path);
    unlink(path);
    return ok;
}

static void app_exit(const char *name)
{
    char path[512];
    snprintf(path, sizeof path, FX "/app-exit-%s", name);
    tell(path);
}

static void app_setup_conf(const char *name, const char *conf_text)
{
    char path[512];
    names[nnames++] = name;
    snprintf(path, sizeof path, APP_CONF "/%s.conf", name);
    put_file(path, conf_text);
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s", name);
    mkdir(path, 0755);
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s/cgroup.procs", name);
    put_file(path, "");
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s/cgroup.freeze", name);
    put_file(path, "0\n");
    snprintf(path, sizeof path, FX "/app-exit-%s", name);
    mkfifo(path, 0600);
    sync_cgroup(name);
}

static void app_setup(const char *name)
{
    app_setup_conf(name, "package=\"fixture\"\n");
}

static int act(const char *action, const char *name, char *why, size_t size)
{
    reap_all();
    int r = apps_request(action, name, NULL, why, size);
    sync_all();
    return r;
}

static int refused(const char *action, const char *name, const char *message)
{
    char why[256] = "";
    int r = act(action, name, why, sizeof why);
    if (r == -1 && !strcmp(why, message)) return 1;
    printf("  %s %s: %d \"%s\"\n", action, name, r, why);
    return 0;
}

static int answered(const char *action, const char *name, const char *message)
{
    char why[256] = "";
    int r = act(action, name, why, sizeof why);
    if (r == 0 && !strcmp(why, message)) return 1;
    printf("  %s %s: %d \"%s\"\n", action, name, r, why);
    return 0;
}

static const char busy[] = "container operation still in progress";

/* An application started and running (its launcher in app_NAME, ready). */
static pid_t running_app(const char *name)
{
    char why[256];
    if (act("start", name, why, sizeof why) != 0) return 0;
    pid_t launcher = wait_event("start", name, 1, 5000);
    return launcher && wait_event("ready", name, 1, 5000) && wait_state(name, "running", 5000) ? launcher : 0;
}

static int open_refused(const char *name)
{
    char why[256] = "";
    reap_all();
    int r = apps_request("open", name, "/target", why, sizeof why);
    sync_all();
    if (r == -1 && !strcmp(why, busy)) return 1;
    printf("  open %s /target: %d \"%s\"\n", name, r, why);
    return 0;
}

static int closed_clean(const char *name)
{
    char st[32], error[256];
    int ok = wait_state(name, "closed", 5000);
    state_of(name, st, sizeof st, error, sizeof error);
    if (error[0]) printf("  %s: error \"%s\"\n", name, error);
    return ok && !error[0];
}

/* (a) Stopped while it starts, its launcher not yet in app_NAME (waiting at
 * gate enter, as for the app's lock behind a build); (b) what the other
 * actions get meanwhile. */
static void stop_while_starting(void)
{
    const char *n = "a1";
    char why[256], text[64];
    app_setup(n);
    gate(n, "enter");
    int ok = act("start", n, why, sizeof why) == 0 && !strcmp(why, "start accepted");
    pid_t launcher = wait_event("start", n, 1, 5000);
    ok = ok && launcher && wait_event("gate-enter", n, 1, 5000) && is_state(n, "starting");
    long helper = 0;
    event_pid("helper", n, 1, &helper);
    check(ok && helper > 0, "a start: its launcher waits outside app_NAME, with a helper in its process group (starting)");
    check(answered("open", n, "open accepted") && refused("show", n, "container is closed") &&
          refused("resume", n, busy) && refused("start", n, busy) && open_refused(n) &&
          event_count("start", n) == 1,
          "while it starts: open is the start under way, show says closed, resume, start and open with a target "
          "are refused; one launcher");
    /* Gate the stop helper so reap_all() inside is_state("stopping") cannot race
     * an ungated stop helper all the way to "closed" before the checks run. */
    gate(n, "stop");
    check(answered("stop", n, "stop accepted") && is_state(n, "stopping"), "a stop while it starts: accepted, stopping");
    check(refused("open", n, busy) && refused("show", n, busy) && refused("start", n, busy) &&
          answered("stop", n, "stop already in progress"),
          "while the start is cancelled: open, show and start are refused; another stop is the one under way");
    int status = wait_reaped(launcher, 5000);
    for (int i = 0; i < 100 && alive((pid_t)helper); i++) pump(20);
    check(status == 128 + SIGKILL && !alive((pid_t)helper),
          "the launcher outside app_NAME is killed (SIGKILL) with its process group, and reaped");
    pid_t stop = wait_event("stop", n, 1, 5000);
    snprintf(text, sizeof text, "reaped - %d ", (int)launcher);
    check(stop && wait_event("gate-stop", n, 1, 5000) != 0 &&
          event_at(text) >= 0 && event_at(text) < event_at("stop a1 "),
          "the stop helper starts only once the killed launcher has been reaped");
    release(n, "stop");
    check(closed_clean(n) && event_count("app", n) == 0 && event_count("start", n) == 1,
          "it ends closed without an error: the old launcher's status changed nothing, nothing entered app_NAME, "
          "nothing started again");
}

/* (b) A running app stopped; (d) a start right after it does not overlap the
 * old launcher's cleanup. */
static void stop_then_start(void)
{
    const char *n = "a2";
    char text[64], why[256];
    app_setup(n);
    gate(n, "cleanup");
    pid_t first = running_app(n);
    check(first != 0, "an app runs: its launcher in app_NAME, ready");
    gate(n, "stop");
    check(answered("stop", n, "stop accepted") && wait_event("gate-stop", n, 1, 5000) && is_state(n, "stopping"),
          "a stop of a running app: its helper runs, stopping");
    check(refused("open", n, busy) && refused("show", n, busy) && refused("resume", n, busy) &&
          refused("start", n, busy) && open_refused(n) && answered("stop", n, "stop already in progress"),
          "while it stops: open, show, resume, start and open with a target are refused; another stop is the one "
          "under way");
    release(n, "stop");
    pid_t cleaning = wait_event("gate-cleanup", n, 1, 5000);
    wait_event("stop-end", n, 1, 5000);
    check(cleaning == first && is_state(n, "stopping") && refused("start", n, busy) && refused("open", n, busy),
          "the application has ended, its launcher still cleans up: stopping; start and open are refused");
    release(n, "cleanup");
    check(closed_clean(n) && reaped_status(first) >= 0, "once the launcher has ended: closed, no error");
    int ok = act("start", n, why, sizeof why) == 0;
    pid_t second = wait_event("start", n, 2, 5000);
    char started[64];
    snprintf(text, sizeof text, "cleanup-end %s %d ", n, (int)first);
    snprintf(started, sizeof started, "start %s %d ", n, (int)second);
    check(ok && second && second != first && event_at(text) >= 0 && event_at(text) < event_at(started),
          "a start right after: a new launcher, only after the old one's cleanup ended");
    if (wait_event("ready", n, 2, 5000)) app_exit(n);
    wait_state(n, "closed", 5000);
}

/* (d) The application ended by itself; its launcher still cleans up. */
static void start_during_cleanup(void)
{
    const char *n = "a3";
    char why[256] = "";
    app_setup(n);
    gate(n, "cleanup");
    pid_t first = running_app(n);
    app_exit(n);
    int ok = first && wait_event("gate-cleanup", n, 1, 5000);
    int r = act("start", n, why, sizeof why);
    if (r != -1 || strcmp(why, busy)) printf("  start %s: %d \"%s\"\n", n, r, why);
    check(ok && r == -1 && !strcmp(why, busy) && event_count("start", n) == 1,
          "the application ended by itself, its launcher still cleans up: a start is refused, no second launcher "
          "overlaps that cleanup");
    release(n, "cleanup");
    wait_reaped(first, 5000);
    ok = closed_clean(n) && answered("start", n, "start accepted") && wait_event("ready", n, 2, 5000);
    check(ok, "once that launcher has ended: closed, and a start runs a new one");
    app_exit(n);
    wait_state(n, "closed", 5000);
}

/* (c) A running app whose freeze (or open) helper is under way, stopped: the
 * helper ends, the stop runs, the stale helper's end and the launcher's end
 * after the stop overwrite nothing. */
static void stop_while_helper(const char *n, const char *how)
{
    char why[256] = "", what[128];
    int freezing = !strcmp(how, "freeze");
    app_setup(n);
    pid_t launcher = running_app(n);
    gate(n, how);
    int ok = launcher && (freezing ? act("freeze", n, why, sizeof why) :
                          apps_request("open", n, "/target", why, sizeof why)) == 0;
    pid_t job = wait_event(freezing ? "freeze" : "open-running", n, 1, 5000);
    ok = ok && job && wait_event(freezing ? "gate-freeze" : "gate-open", n, 1, 5000) &&
         is_state(n, freezing ? "freezing" : "opening");
    snprintf(what, sizeof what, "a running app: its %s helper is under way (%s)", how, freezing ? "freezing" : "opening");
    check(ok, what);
    snprintf(what, sizeof what, "while it is %s: open and show are refused", freezing ? "freezing" : "opening");
    check(refused("open", n, busy) && refused("show", n, busy), what);
    /* Gate the stop helper so reap_all() inside is_state("stopping") cannot race
     * an ungated stop helper all the way to "closed" before the state check runs. */
    gate(n, "stop");
    check(answered("stop", n, "stop accepted") && is_state(n, "stopping"), freezing ?
          "a stop while it freezes: accepted, stopping" : "a stop while it opens: accepted, stopping");
    snprintf(what, sizeof what, "the %s helper is killed (SIGKILL) and reaped", how);
    check(wait_reaped(job, 5000) == 128 + SIGKILL, what);
    check(wait_event("stop", n, 1, 5000) != 0 && wait_event("gate-stop", n, 1, 5000) != 0,
          "then the stop helper runs, though the app's launcher still runs in app_NAME");
    release(n, "stop");
    snprintf(what, sizeof what, "it ends closed without an error: neither the killed %s helper nor the launcher's end "
             "after the stop is a failure", how);
    check(closed_clean(n) && (!freezing || event_count("freeze-end", n) == 0), what);
}

/* (a, c) Stopped while it starts, its launcher already in app_NAME. */
static void stop_while_entered(void)
{
    const char *n = "a6";
    char why[256];
    app_setup(n);
    gate(n, "ready");
    int ok = act("start", n, why, sizeof why) == 0;
    pid_t launcher = wait_event("start", n, 1, 5000);
    ok = ok && launcher && wait_event("gate-ready", n, 1, 5000) && is_state(n, "starting");
    gate(n, "stop");
    ok = ok && answered("stop", n, "stop accepted") && is_state(n, "stopping");
    check(ok && wait_event("stop", n, 1, 5000) && wait_event("gate-stop", n, 1, 5000),
          "a stop while it starts, its launcher already in app_NAME: stopped as a running app (the stop helper at once)");
    release(n, "stop");
    wait_reaped(launcher, 5000);
    check(closed_clean(n), "it ends closed: the launcher's end in the middle of its start is no failure");
}

/* (a) A start that timed out while its launcher still waits outside
 * app_NAME: that launcher is still an operation of the app. */
static void timed_out_start(void)
{
    const char *n = "a7";
    char why[256] = "";
    app_setup(n);
    gate(n, "enter");
    int ok = act("start", n, why, sizeof why) == 0;
    pid_t launcher = wait_event("start", n, 1, 5000);
    ok = ok && launcher && wait_event("gate-enter", n, 1, 5000);
    clock_offset += 21; /* past its 20 s */
    check(ok && wait_state(n, "failed", 2000), "a start whose launcher still waits outside app_NAME times out: failed");
    int r = act("start", n, why, sizeof why);
    if (r != -1 || strcmp(why, busy)) printf("  start %s: %d \"%s\"\n", n, r, why);
    check(r == -1 && !strcmp(why, busy) && event_count("start", n) == 1,
          "a start then is refused while that launcher lives: no second launcher");
    r = act("stop", n, why, sizeof why);
    printf("  stop %s: %d \"%s\"\n", n, r, why);
    check(r == 0 && wait_reaped(launcher, 5000) == 128 + SIGKILL,
          "a stop then kills that launcher and confirms it ended");
    release(n, "enter"); /* what it would do if it still lived */
    check(closed_clean(n) && !wait_event("app", n, 1, 300),
          "it ends closed: nothing enters app_NAME after the stop");
}

/* VM apps (vm="1") get a 60 s stop deadline (enough for QMP shutdown + quit);
 * ordinary containers keep their 12 s stop deadline. */
static void stop_deadline_vm_vs_container(void)
{
    const char *vm = "a8vm", *ct = "a9ct";
    app_setup_conf(vm, "vm=\"1\"\nvm_kind=\"custom\"\n");
    app_setup(ct);
    pid_t vm_l = running_app(vm), ct_l = running_app(ct);
    check(vm_l != 0 && ct_l != 0, "vm and ordinary container both start and become ready");

    gate(vm, "stop");
    gate(ct, "stop");
    check(answered("stop", vm, "stop accepted") && wait_event("gate-stop", vm, 1, 5000) && is_state(vm, "stopping") &&
          answered("stop", ct, "stop accepted") && wait_event("gate-stop", ct, 1, 5000) && is_state(ct, "stopping"),
          "both vm and ordinary container enter stopping while their stop helpers run");

    /* Past 12 s: ordinary container times out; VM stays stopping (deadline is 60 s). */
    clock_offset += 15;
    apps_tick();
    check(is_state(ct, "failed") && is_state(vm, "stopping"),
          "after 15 s: ordinary container stop times out (12 s deadline) while vm=\"1\" stays stopping");

    /* Still stopping at 50 s; release and confirm clean close. */
    clock_offset += 35;
    apps_tick();
    check(is_state(vm, "stopping"), "after 50 s: vm=\"1\" stop is still within its 60 s deadline");

    release(vm, "stop");
    release(ct, "stop");
    wait_reaped(vm_l, 5000);
    wait_reaped(ct_l, 5000);
    check(closed_clean(vm), "vm=\"1\" finishes stopping cleanly without timing out");

    /* Also verify APP_CANCEL_PENDING (stop while starting) gives vm="1" the 60 s deadline. */
    const char *vm2 = "a10vm";
    app_setup_conf(vm2, "vm=\"1\"\nvm_kind=\"custom\"\n");
    gate(vm2, "enter");
    char why[256] = "";
    int ok = act("start", vm2, why, sizeof why) == 0;
    pid_t vm2_l = wait_event("start", vm2, 1, 5000);
    ok = ok && vm2_l && wait_event("gate-enter", vm2, 1, 5000) && is_state(vm2, "starting");
    gate(vm2, "stop");
    ok = ok && answered("stop", vm2, "stop accepted") && wait_event("gate-stop", vm2, 1, 5000) && is_state(vm2, "stopping");
    clock_offset += 15;
    apps_tick();
    check(ok && is_state(vm2, "stopping"),
          "stop cancelling a vm=\"1\" start keeps the 60 s deadline across APP_CANCEL_PENDING -> APP_STOPPING");
    release(vm2, "stop");
    wait_reaped(vm2_l, 5000);
    check(closed_clean(vm2), "cancelled vm=\"1\" start finishes stopping cleanly");
}

/* Opened with no desktop running: it waits as long as the compositor may take
 * (COMPOSITOR_WAIT), and has its whole start time once the desktop is there. */
static void start_after_slow_desktop(void)
{
    const char *n = "a11";
    char why[256] = "";
    app_setup(n);
    gate(n, "enter");
    unlink(APP_DISPLAY_READY);
    apps_display_ready();
    int ok = act("start", n, why, sizeof why) == 0;
    clock_offset += COMPOSITOR_WAIT;
    apps_tick();
    check(ok && !is_state(n, "failed") && event_count("start", n) == 0, "an app waits as long as the compositor may take to start");
    put_file(APP_DISPLAY_READY, "");
    apps_display_ready();
    apps_tick();
    pid_t launcher = wait_event("start", n, 1, 5000);
    ok = launcher && wait_event("gate-enter", n, 1, 5000);
    clock_offset += 15;
    apps_tick();
    check(ok && is_state(n, "starting"), "then it has its whole start time");
    ok = act("stop", n, why, sizeof why) == 0;
    wait_reaped(launcher, 5000);
    check(ok && closed_clean(n), "and stops cleanly");
}

static void owner_credentials(void)
{
    char proc[sizeof APP_PROC + 32], resource[sizeof APP_PROC + 48];
    snprintf(proc, sizeof proc, APP_PROC "/%ld", (long)getpid());
    assert(mkdir(APP_PROC, 0700) == 0 && mkdir(proc, 0700) == 0);
    snprintf(resource, sizeof resource, "%s/cgroup", proc);
    assert(mkdir(APP_CGROUP_ROOT "/owner", 0700) == 0);
    put_file(resource, "0::/owner\n");
    put_file(APP_CGROUP_ROOT "/owner/cgroup.events", "populated 1\nfrozen 0\n");
    int child;
    int owner = apps_session_create(APP_CGROUP_ROOT "/owner", &child);
    assert(owner >= 0);
    apps_session_bind(owner, getpid());
    owner_read(owner); /* nothing queued: must neither wait nor close */
    assert(owners[owner].used);
    static const char cancel[] = "cancelled 1 1 1";
    assert(send(child, cancel, sizeof cancel - 1, 0) == sizeof cancel - 1);
    owner_read(owner);
    check(owners[owner].cancelled, "same process and cgroup: authenticated cancellation via SCM_CREDENTIALS");
    pid_t other = fork();
    assert(other >= 0);
    if (!other) _exit(send(child, cancel, sizeof cancel - 1, 0) == sizeof cancel - 1 ? 0 : 1);
    int status;
    assert(waitpid(other, &status, 0) == other && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    owner_read(owner);
    check(!owners[owner].used, "inherited socket from a different process: closes without accepting its packet");
    close(child);
}

static void nonblocking_peer_ipc(void)
{
    /* 1. apps_sessions_revoke never blocks on a silent owner: arms a 250 ms
     *    deadline and kills its cgroup from apps_tick() once expired. */
    put_file(APP_CGROUP_ROOT "/owner/cgroup.kill", "0\n");
    int child;
    int owner = apps_session_create(APP_CGROUP_ROOT "/owner", &child);
    assert(owner >= 0);
    apps_session_bind(owner, getpid());
    double t0 = fixture_uptime();
    apps_sessions_revoke(APP_CGROUP_ROOT "/owner");
    double dt = fixture_uptime() - t0;
    check(dt < 0.1 && owners[owner].used && owners[owner].revoking && apps_busy() && apps_wait_ms() >= 0,
          "apps_sessions_revoke returns immediately and tracks deadline via apps_busy/apps_wait_ms");
    clock_offset += 0.30;
    apps_tick();
    char killed[16] = "";
    FILE *kf = fopen(APP_CGROUP_ROOT "/owner/cgroup.kill", "r");
    if (kf) { (void)!fgets(killed, sizeof killed, kf); fclose(kf); }
    check(!owners[owner].used && killed[0] == '1',
          "silent revoked session owner is killed via cgroup.kill once deadline expires in apps_tick");
    close(child);

    /* 1b. A session owner whose cgroup is already frozen (or freezes right after
     *     apps_sessions_revoke, as in freeze() / lock()) must NOT be killed by
     *     cgroup.kill when the 250 ms deadline passes; policy 0 is queued for thaw. */
    put_file(APP_CGROUP_ROOT "/owner/cgroup.events", "populated 1\nfrozen 0\n");
    put_file(APP_CGROUP_ROOT "/owner/cgroup.kill", "0\n");
    owner = apps_session_create(APP_CGROUP_ROOT "/owner", &child);
    assert(owner >= 0);
    apps_session_bind(owner, getpid());
    apps_sessions_revoke(APP_CGROUP_ROOT "/owner");
    assert(owners[owner].used && owners[owner].revoking);
    put_file(APP_CGROUP_ROOT "/owner/cgroup.events", "populated 1\nfrozen 1\n");
    clock_offset += 0.30;
    apps_tick();
    killed[0] = '\0';
    kf = fopen(APP_CGROUP_ROOT "/owner/cgroup.kill", "r");
    if (kf) { (void)!fgets(killed, sizeof killed, kf); fclose(kf); }
    check(owners[owner].used && !owners[owner].revoking && !owners[owner].allowed && killed[0] == '0',
          "revoked session owner frozen before deadline clears revoking without cgroup.kill");
    apps_sessions_revoke(APP_CGROUP_ROOT "/owner");
    check(owners[owner].used && !owners[owner].revoking && !apps_busy(),
          "apps_sessions_revoke on already-frozen owner queues policy 0 without arming kill deadline");
    apps_session_close(owner);
    close(child);
    put_file(APP_CGROUP_ROOT "/owner/cgroup.events", "populated 1\nfrozen 0\n");

    /* 2. request_window never blocks on a silent labwc-control socket: raise/show
     *    completes asynchronously on late reply or times out after 150 ms; watch
     *    stays open past that deadline until "ok mapped" arrives. */
    int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    assert(srv >= 0);
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    assert(strlen(APP_WINDOW_CONTROL) < sizeof addr.sun_path);
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", APP_WINDOW_CONTROL);
    unlink(addr.sun_path);
    assert(bind(srv, (struct sockaddr *)&addr, sizeof addr) == 0 && listen(srv, 4) == 0);

    struct app stub = { 0 };
    snprintf(stub.name, sizeof stub.name, "a1");
    stub.show_fd = -1;
    char why[128] = "";
    t0 = fixture_uptime();
    int rc = request_window(&stub, 0, 1, why, sizeof why);
    dt = fixture_uptime() - t0;
    int peer = accept4(srv, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    check(rc == 0 && dt < 0.1 && stub.show_fd >= 0 && peer >= 0,
          "request_window returns immediately when labwc-control has not replied yet");
    assert(send(peer, "ok raised", 9, 0) == 9);
    show_window_reply(&stub, fixture_uptime(), 1, NULL, 0);
    check(stub.show_fd < 0, "show_window_reply consumes late ok reply and closes show_fd");
    close(peer);

    said[0] = '\0';
    assert(request_window(&stub, 0, 1, why, sizeof why) == 0 && stub.show_fd >= 0);
    peer = accept4(srv, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    assert(peer >= 0);
    show_window_reply(&stub, fixture_uptime(), 1, NULL, 0);
    check(stub.show_fd >= 0, "show_window_reply keeps waiting before the 150 ms deadline");
    clock_offset += 0.20;
    show_window_reply(&stub, fixture_uptime(), 1, NULL, 0);
    check(stub.show_fd < 0 && strstr(said, "window control timed out") != NULL,
          "show_window_reply times out a silent labwc-control after 150 ms without blocking");
    close(peer);

    stub.launcher.pid = getpid();
    stub.seen_ready = 0;
    assert(request_window(&stub, 1, 0, NULL, 0) == 0 && stub.show_fd >= 0 && stub.show_deadline == 0);
    peer = accept4(srv, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    assert(peer >= 0);
    char req[32] = "";
    assert(recv(peer, req, sizeof req - 1, 0) == 8 && strcmp(req, "watch a1") == 0);
    clock_offset += 0.50;
    show_window_reply(&stub, fixture_uptime(), 0, NULL, 0);
    check(stub.show_fd >= 0 && !stub.seen_ready,
          "window map watch stays open past the 150 ms raise deadline");
    assert(send(peer, "ok mapped", 9, 0) == 9);
    show_window_reply(&stub, fixture_uptime(), 0, NULL, 0);
    check(stub.show_fd < 0 && stub.seen_ready == 1,
          "window map watch marks seen_ready and closes show_fd on ok mapped");
    close(peer);
    close(srv);
    unlink(addr.sun_path);
}

static void run_cases(void)
{
    stop_while_starting();
    stop_then_start();
    start_during_cleanup();
    stop_while_helper("a4", "freeze");
    stop_while_helper("a5", "open");
    stop_while_entered();
    timed_out_start(); /* last: it moves the clock on */
    stop_deadline_vm_vs_container();
    start_after_slow_desktop();
}

int main(void)
{
    if (mkdir(FX, 0700) != 0) { perror(FX); return 2; }
    mkdir(APP_CONF, 0755);
    mkdir(APP_RUN, 0700);
    mkdir(APP_CGROUP_ROOT, 0755);
    put_file(APP_DISPLAY, "");
    put_file(APP_DISPLAY_READY, "");
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) { perror("subreaper"); return 2; }
    int ev[2];
    if (pipe2(ev, O_CLOEXEC) != 0) return 2;
    evfd = ev[0];
    fcntl(evfd, F_SETFL, O_NONBLOCK);
    fcntl(ev[1], F_SETFD, 0); /* every helper apps.c starts inherits it */
    char number[16];
    snprintf(number, sizeof number, "%d", ev[1]);
    setenv("TEST_APPS_EVFD", number, 1);
    setenv("TEST_APPS", FX, 1);
    setenv("TEST_APPS_RUN", APP_RUN, 1);
    sigset_t chld;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    sigprocmask(SIG_BLOCK, &chld, NULL);
    sigfd = signalfd(-1, &chld, SFD_NONBLOCK | SFD_CLOEXEC);
    apps_display_ready();
    apps_init();
    owner_credentials();
    nonblocking_peer_ipc();
    run_cases();
    /* Nothing of the fixtures is left: what still runs ends. */
    for (const char *line = evlog; *line;) {
        long a = 0, b = 0;
        char word[32], name[64];
        if (sscanf(line, "%31s %63s %ld %ld", word, name, &a, &b) >= 3 && strcmp(word, "reaped")) {
            if (a > 1) kill((pid_t)a, SIGKILL);
            if (b > 1 && (!strcmp(word, "app") || !strcmp(word, "helper"))) kill((pid_t)b, SIGKILL);
        }
        const char *next = strchr(line, '\n');
        if (!next) break;
        line = next + 1;
    }
    for (int i = 0; i < 50 && waitpid(-1, NULL, WNOHANG) >= 0; i++) pump(20);
    if (failed) {
        printf("events:\n%slog:\n%s", evlog, said);
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
