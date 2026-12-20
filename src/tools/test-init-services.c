/* Process 1's rc.conf reload (SIGHUP): additions, removals and restarts, no
 * fixed service count, and a failed read or allocation leaves it unchanged.
 * Last, a service taken out and written back at once while its TERM cleanup
 * runs (test-init-services-svc.sh, ordered by its events on a pipe and a FIFO
 * gate): the new instance starts only once the old one's tree has ended, its
 * own cleanup and that of a child of its session alike. rc.conf is a
 * fixture file, read by the library's rc_read: the build compiles base/rc.c
 * with -DRC_CONF=NEW_DIRECTORY/rc.conf; a failed read is that file gone.
 * say and keys_reload are the library's.
 *   test-init-services NEW_DIRECTORY */
#include <stdlib.h>

static int allocations_left = -1;

static void *settings_realloc(void *p, size_t size)
{
    if (allocations_left == 0) {
        return NULL;
    }
    if (allocations_left > 0) {
        allocations_left--;
    }
    return realloc(p, size);
}

/* The sleep hooks' directory and their wait (init.c sleep_hooks): a scratch
 * directory and 400 ms, to see a hook that hangs ended in time. */
static char hook_dir[1024];
#define SLEEP_HOOK_DIR hook_dir
#define SLEEP_HOOK_MS 400
#define SHUTDOWN_HOOK_DIR hook_dir
#define SHUTDOWN_HOOK_MS 300

/* The services' cgroups (svc-NAME): plain directories beside the fixture
 * rc.conf, never the system's cgroup tree. */
#define CGROUP RC_CONF ".cgroup"

#define realloc settings_realloc
#define main init_main
#include "../init/init.c"
#undef main
#undef realloc
#include <assert.h>
#include <sys/prctl.h>

int apps_reap(pid_t pid, int status) { (void)pid; (void)status; return 0; } /* no application here */

/* rc.conf: settings, name and value pairs, written to RC_CONF in one rename
 * (a new file, which rc_read reads again). */
static void use_rc(const char *const *settings)
{
    char tmp[sizeof RC_CONF + 8];
    snprintf(tmp, sizeof tmp, "%s.new", RC_CONF);
    FILE *f = fopen(tmp, "w");
    assert(f);
    for (const char *const *p = settings; *p; p += 2) fprintf(f, "%s=\"%s\"\n", p[0], p[1]);
    assert(fclose(f) == 0 && rename(tmp, RC_CONF) == 0);
}

static struct service *find(const char *command)
{
    for (size_t i = 0; i < nservices; i++) {
        if (strcmp(services[i].command, command) == 0) {
            return &services[i];
        }
    }
    return NULL;
}

/* What the main loop does with services that are not running. */
static void start_waiting(void)
{
    reconcile_services(NULL, 0, 0, base_monotonic_ms(), 1);
}

static int alive(pid_t pid)
{
    return waitpid(pid, NULL, WNOHANG) == 0;
}

/* The services' events (test-init-services-svc.sh writes "EVENT TAG PID" to
 * $SVC_EVFD), in the order they came. */
static char events[8192];
static int event_fd = -1;

static const char *event_line(const char *head)
{
    for (const char *line = events; *line;) {
        if (!strncmp(line, head, strlen(head))) return line;
        const char *next = strchr(line, '\n');
        if (!next) break;
        line = next + 1;
    }
    return NULL;
}

static pid_t event_pid(const char *head)
{
    const char *line = event_line(head);
    return line ? (pid_t)atoi(line + strlen(head)) : 0;
}

/* What the services said within 20 ms, into events. */
static void collect(void)
{
    struct pollfd p = { .fd = event_fd, .events = POLLIN };
    if (poll(&p, 1, 20) == 1) {
        size_t n = strlen(events);
        ssize_t got = read(event_fd, events + n, sizeof events - n - 1);
        if (got > 0) events[n + (size_t)got] = '\0';
    }
}

/* Up to ms for an event line that starts with head. */
static pid_t wait_event(const char *head, int ms)
{
    for (int left = ms; !event_line(head) && left > 0; left -= 20) {
        collect();
    }
    return event_pid(head);
}

static long event_at(const char *head)
{
    const char *line = event_line(head);
    return line ? (long)(line - events) : -1;
}

static void release(const char *dir, const char *tag)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/gate-%s", dir, tag);
    int fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    unlink(path);
    assert(fd >= 0 && write(fd, "\n", 1) == 1);
    close(fd);
}

/* Reap until service command has ended (pid 0), up to 3 s. */
static int ended_service(const char *command)
{
    for (int i = 0; i < 300 && find(command) && find(command)->pid != 0; i++) {
        usleep(10000);
        reap();
    }
    return !find(command) || find(command)->pid == 0;
}

/* A service stopped (its line taken out) and wanted again at once: the new
 * instance starts only after the old one's cleanup has ended. tag one: the
 * cleanup is the service's own (TERM trapped); tag tree: its main process
 * ends at once, a child of its session still cleans up. */
static int restart_waits(const char *dir, const char *script, const char *tag)
{
    char command[256], gate[1024], head[64];
    snprintf(command, sizeof command, "exec sh %s %s %s", script, dir, tag);
    snprintf(gate, sizeof gate, "%s/gate-%s", dir, tag);
    assert(mkfifo(gate, 0600) == 0);
    const char *with[] = { "service_test", command, NULL }, *without[] = { NULL };
    use_rc(with);
    read_settings();
    start_waiting();
    snprintf(head, sizeof head, "start %s ", tag);
    pid_t old = wait_event(head, 3000);
    assert(old > 0 && old == find(command)->pid);
    snprintf(head, sizeof head, "child-ready %s ", tag);
    assert(strcmp(tag, "tree") || wait_event(head, 3000)); /* its child's TERM trap is set */
    use_rc(without);
    read_settings(); /* SIGTERM to its session */
    snprintf(head, sizeof head, "%s %s ", strcmp(tag, "tree") ? "term" : "child-term", tag);
    assert(wait_event(head, 3000));
    use_rc(with);
    for (int i = 0; i < 20; i++) { /* the main loop goes round while the cleanup runs */
        usleep(10000);
        reap();
        read_settings();
        start_waiting();
    }
    snprintf(head, sizeof head, "start %s ", tag);
    pid_t during = 0;
    for (int i = 0; i < 5; i++) {
        collect(); /* what came meanwhile */
    }
    for (const char *line = events; (line = strstr(line, head)) != NULL; line++) {
        if ((pid_t)atoi(line + strlen(head)) != old) during = (pid_t)atoi(line + strlen(head));
    }
    release(dir, tag);
    snprintf(head, sizeof head, "%s %s ", strcmp(tag, "tree") ? "end" : "child-end", tag);
    long cleaned = wait_event(head, 3000) ? event_at(head) : -1;
    pid_t now = 0;
    for (int i = 0; i < 300 && !now; i++) { /* the main loop: reap, then start what is due */
        usleep(10000);
        reap();
        struct service *s = find(command);
        if (s && s->pid == 0 && s->restart_at > base_monotonic_ms()) {
            s->restart_at = 0; /* its 5 s are not this test's */
        }
        start_waiting();
        if (s && s->pid != 0 && s->pid != old) {
            now = s->pid;
        }
    }
    char started[64];
    snprintf(started, sizeof started, "start %s %d", tag, (int)now);
    wait_event(started, 3000);
    int ok = !during && cleaned >= 0 && now > 0 && now != old && event_at(started) > cleaned;
    if (!ok) printf("  %s: a new instance during the cleanup: %d; cleanup ended: %s; then: %d\n%s", tag,
                    (int)during, cleaned >= 0 ? "yes" : "no", (int)now, events);
    use_rc(without);
    read_settings();
    ended_service(command);
    reap();
    return ok;
}

static void hook(const char *name, const char *body, mode_t mode)
{
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", hook_dir, name);
    FILE *f = fopen(path, "w");
    assert(f && fprintf(f, "#!/bin/sh\n%s\n", body) > 0 && fclose(f) == 0 && chmod(path, mode) == 0);
}

static const char *text_of(const char *dir, const char *name)
{
    static char text[256];
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    text[0] = '\0';
    FILE *f = fopen(path, "r");
    if (f) {
        size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        fclose(f);
    }
    return f ? text : NULL;
}

/* systemd-sleep's hooks, as process 1 runs them around a sleep: every
 * executable (no dot files, nothing not executable), with pre|post, the
 * sleep asked for and SYSTEMD_SLEEP_ACTION; a failing one does not stop the
 * others; one that hangs is ended, with its session, once the wait is over. */
static int sleep_hooks_run(const char *dir)
{
    char cmd[1400];
    snprintf(hook_dir, sizeof hook_dir, "%s/no-such-hooks", dir);
    double t0 = base_monotonic_ms();
    run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, "pre", "suspend", "suspend"); /* none there: at once */
    int ok = base_monotonic_ms() - t0 < 100;
    snprintf(hook_dir, sizeof hook_dir, "%s/system-sleep", dir);
    assert(mkdir(hook_dir, 0700) == 0);
    snprintf(cmd, sizeof cmd, "printf '%%s %%s %%s\\n' \"$1\" \"$2\" \"$SYSTEMD_SLEEP_ACTION\" >%s/record-10", dir);
    hook("10-record", cmd, 0755);
    hook("20-fail", "exit 3", 0755);
    snprintf(cmd, sizeof cmd, "sleep 100 & echo $! >%s/hang-child; wait", dir);
    hook("30-hang", cmd, 0755);
    snprintf(cmd, sizeof cmd, "touch %s/record-hidden", dir);
    hook(".hidden", cmd, 0755);
    snprintf(cmd, sizeof cmd, "touch %s/record-plain", dir);
    hook("40-plain", cmd, 0644);
    t0 = base_monotonic_ms();
    run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, "pre", "suspend-then-hibernate", "suspend");
    double took = base_monotonic_ms() - t0;
    char pre[256] = "";
    const char *record = text_of(dir, "record-10"), *child;
    if (record) snprintf(pre, sizeof pre, "%s", record);
    record = record ? pre : NULL;
    child = text_of(dir, "hang-child");
    pid_t hung = child ? (pid_t)atoi(child) : 0;
    for (int i = 0; i < 100 && hung > 0 && kill(hung, 0) == 0; i++) {
        usleep(10000);
        reap(); /* this test is a subreaper: the killed sleep is its orphan to reap */
    }
    ok = ok && record && strcmp(record, "pre suspend-then-hibernate suspend\n") == 0 && took >= 380 && took < 2000 &&
         hung > 0 && kill(hung, 0) != 0 && !text_of(dir, "record-hidden") && !text_of(dir, "record-plain");
    if (!ok) printf("  record \"%s\", %.0f ms, hung child %d\n", record ? record : "(none)", took, (int)hung);
    run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, "post", "suspend-then-hibernate", "suspend");
    record = text_of(dir, "record-10");
    return ok && record && strcmp(record, "post suspend-then-hibernate suspend\n") == 0;
}

/* 1: passed, 0: failed, -1: this system has no root-controlled /run to hold
 * the trusted fixture (said, not counted as a pass). */
static int run_hooks_regression(const char *dir)
{
    char cmd[1400];

    /* The absent directory is not trusted: it is a clean no-op, not a pass. */
    snprintf(hook_dir, sizeof hook_dir, "%s/absent-hooks-dir", dir);
    double t0 = base_monotonic_ms();
    int absent_trusted = shutdown_hook_dir_trusted(hook_dir);
    run_hooks(hook_dir, "trusted", 500, 1, NULL, NULL, NULL);
    int ok = !absent_trusted && base_monotonic_ms() - t0 < 100;

    /* Trusted hooks: executable regular file no args (assert $# == 0), group-writable/symlink rejected, slow hook bounded with deadline.
     * Trust is checked on every directory from /, so the hooks cannot live
     * under the test's TMPDIR (usually a world-writable /tmp): they go in a
     * root-only directory under /run, as the installed hooks are under /usr. */
    char base[] = "/run/locachy-test-hooks.XXXXXX";
    if (!mkdtemp(base)) {
        printf("  run_hooks regression: cannot make a directory under /run: %s\n", strerror(errno));
        return 0;
    }
    if (!shutdown_hook_dir_trusted(base)) {
        printf("SKIP run_hooks trusted hooks: /run is not a root-controlled directory here\n");
        rmdir(base);
        return -1;
    }
    snprintf(hook_dir, sizeof hook_dir, "%s/trusted-hooks", base);
    assert(mkdir(hook_dir, 0700) == 0);

    snprintf(cmd, sizeof cmd, "test \"$#\" -eq 0 && touch %s/trusted-ran", dir);
    hook("10-trusted", cmd, 0755);

    snprintf(cmd, sizeof cmd, "touch %s/groupw-ran", dir);
    hook("20-groupw", cmd, 0775);

    /* Symlink to hidden target with distinct observable side effect */
    snprintf(cmd, sizeof cmd, "touch %s/sym-ran", dir);
    hook(".target-script", cmd, 0755);
    char target_path[1200], link_path[1200];
    snprintf(target_path, sizeof target_path, "%s/.target-script", hook_dir);
    snprintf(link_path, sizeof link_path, "%s/30-sym", hook_dir);
    assert(symlink(target_path, link_path) == 0);

    snprintf(cmd, sizeof cmd, "sleep 10 & echo $! >%s/trusted-hang; wait", dir);
    hook("40-slow", cmd, 0755);

    t0 = base_monotonic_ms();
    run_hooks(hook_dir, "trusted", 300, 1, NULL, NULL, NULL);
    double took = base_monotonic_ms() - t0;

    const char *child = text_of(dir, "trusted-hang");
    pid_t hung = child ? (pid_t)atoi(child) : 0;
    for (int i = 0; i < 100 && hung > 0 && kill(hung, 0) == 0; i++) {
        usleep(10000);
        reap();
    }

    int trusted_ran = text_of(dir, "trusted-ran") != NULL;
    ok = ok && trusted_ran && !text_of(dir, "groupw-ran") && !text_of(dir, "sym-ran") &&
         took >= 280 && took < 2000 && hung > 0 && kill(hung, 0) != 0;
    if (!ok) {
        printf("  run_hooks regression failed: took %.0f ms, trusted-ran: %s, groupw-ran: %s, sym-ran: %s, hung: %d\n",
               took, trusted_ran ? "yes" : "no",
               text_of(dir, "groupw-ran") ? "yes" : "no",
               text_of(dir, "sym-ran") ? "yes" : "no", (int)hung);
    }
    static const char *const made[] = { "10-trusted", "20-groupw", ".target-script", "30-sym", "40-slow" };
    for (size_t i = 0; i < sizeof made / sizeof *made; i++) {
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", hook_dir, made[i]);
        unlink(path);
    }
    rmdir(hook_dir);
    rmdir(base);
    return ok;
}

int main(int argc, char **argv)
{
    size_t dir_len = argc == 2 ? strlen(argv[1]) : 0;
    if (argc != 2 || strncmp(RC_CONF, argv[1], dir_len) != 0 || strcmp(RC_CONF + dir_len, "/rc.conf") != 0) {
        printf("FAIL init-services: build it with base/rc.c and -DRC_CONF='\"%s/rc.conf\"' (it has %s)\n",
               argc == 2 ? argv[1] : "DIR", RC_CONF);
        return 1;
    }
    assert(mkdir(argv[1], 0700) == 0);
    assert(mkdir(CGROUP, 0700) == 0);
    /* As process 1: these blocked, read from a signalfd; services unblock them. */
    sigemptyset(&handled);
    sigaddset(&handled, SIGCHLD);
    sigaddset(&handled, SIGHUP);
    sigaddset(&handled, SIGTERM);
    sigprocmask(SIG_BLOCK, &handled, NULL);
    static const char *const a[] = {
        "hibernate_after", "30",
        "service_one", "sleep 101",
        "service_two", "sleep 102; true", /* sh stays: the session holds two processes */
        "key_home", "Super+Esc",          /* someone else's: no complaint, no effect */
        NULL,
    };
    use_rc(a);
    read_settings();
    start_waiting();
    assert(nservices == 2 && hibernate_after == 30);
    pid_t one = find("sleep 101")->pid, two = find("sleep 102; true")->pid;
    assert(one > 0 && two > 0 && alive(one) && alive(two));
    /* Each in a cgroup named by its key, made before it starts. */
    assert(!strcmp(find("sleep 101")->name, "one") && access(CGROUP "/svc-one", F_OK) == 0 &&
           access(CGROUP "/svc-two", F_OK) == 0);

    static const char *const b[] = {
        "hibernate_after", "45",
        "service_two", "sleep 102; true",
        "service_three", "sleep 103",
        NULL,
    };
    use_rc(b);
    read_settings();
    usleep(200000);
    reap(); /* the one taken out has ended: forgotten here, never started again */
    assert(hibernate_after == 45);
    assert(find("sleep 101") == NULL && !alive(one));         /* ended and forgotten */
    assert(access(CGROUP "/svc-one", F_OK) != 0);              /* its cgroup with it */
    assert(find("sleep 102; true")->pid == two && alive(two)); /* untouched */
    assert(find("sleep 103") && find("sleep 103")->pid == 0);  /* waiting to start */
    start_waiting();
    pid_t three = find("sleep 103")->pid;
    assert(three > 0 && alive(three));

    static const char *const c[] = { NULL };
    use_rc(c);
    read_settings();
    usleep(200000);
    reap(); /* both taken out have ended */
    assert(nservices == 0 && !alive(two) && !alive(three));
    /* sleep 102 ran under sh -c in its own session: it ended with it. */
    assert(system("pgrep -x -f 'sleep 102' >/dev/null") != 0);
    /* Cross the old 8-service limit and the proposed 32-service patch. The
     * list grows with the configuration, not with another constant. */
    enum { MANY = 65 };
    char keys[MANY][32], commands[MANY][64];
    const char *many[MANY * 2 + 1];
    for (int i = 0; i < MANY; i++) {
        snprintf(keys[i], sizeof keys[i], "service_test_%d", i);
        snprintf(commands[i], sizeof commands[i], "/bin/true %d", i);
        many[i * 2] = keys[i];
        many[i * 2 + 1] = commands[i];
    }
    many[MANY * 2] = NULL;
    use_rc(many);
    read_settings();
    assert(nservices == MANY);
    for (int i = 0; i < MANY; i++) {
        assert(find(commands[i]) && find(commands[i])->pid == 0);
    }
    /* Reap and restart just the service at the end of the grown list. */
    for (size_t i = 0; i + 1 < nservices; i++) services[i].restart_at = base_monotonic_ms() + 60000;
    struct service *last = find(commands[MANY - 1]);
    start_waiting();
    pid_t first_pid = last->pid;
    for (int i = 0; last->pid != 0 && i < 100; i++) {
        usleep(10000);
        reap();
    }
    assert(first_pid > 0 && last->pid == 0 && last->restart_at > base_monotonic_ms());
    last->restart_at = 0;
    start_waiting();
    for (int i = 0; last->pid != 0 && i < 100; i++) {
        usleep(10000);
        reap();
    }
    assert(last->pid == 0 && last->restart_at > base_monotonic_ms());
    struct service *old = services;
    assert(unlink(RC_CONF) == 0); /* rc.conf gone: it cannot be read */
    read_settings();
    assert(services == old && nservices == MANY && hibernate_after == 45);
    use_rc(a);
    allocations_left = 1; /* fail after part of the new list was read */
    read_settings();
    assert(services == old && nservices == MANY && hibernate_after == 45);
    allocations_left = -1;
    /* Shrink, preserve state on a reload, and ignore duplicate commands. */
    use_rc(b);
    read_settings();
    assert(nservices == 2);
    find("sleep 102; true")->restart_at = 12345;
    read_settings();
    assert(nservices == 2 && find("sleep 102; true")->restart_at == 12345);
    static const char *const duplicate[] = {
        "service_one", "sleep 102; true", "service_two", "sleep 102; true", NULL,
    };
    use_rc(duplicate);
    read_settings();
    assert(nservices == 1 && find("sleep 102; true")->restart_at == 12345);
    /* Taken out while it runs, then wanted again before it has ended: the same
     * service (its pid), started again only once it has ended. */
    static const char *const d[] = { "service_keep", "sleep 104", NULL };
    static const char *const e[] = { NULL };
    use_rc(d);
    read_settings();
    start_waiting();
    pid_t keep = find("sleep 104")->pid;
    assert(keep > 0 && alive(keep));
    use_rc(e);
    read_settings();
    assert(find("sleep 104") && find("sleep 104")->state == SERVICE_RETIRING && find("sleep 104")->pid == keep);
    use_rc(d);
    read_settings();
    assert(find("sleep 104") && find("sleep 104")->state == SERVICE_RETIRING_WANTED && find("sleep 104")->pid == keep);
    kill(-keep, SIGTERM);
    kill(keep, SIGTERM);
    for (int i = 0; find("sleep 104")->pid != 0 && i < 100; i++) {
        usleep(10000);
        reap();
    }
    assert(find("sleep 104")->pid == 0 && find("sleep 104")->restart_at > base_monotonic_ms());
    use_rc(c);
    read_settings();
    assert(nservices == 0 && services == NULL);
    /* A child that ends after its parent (as the pacman guard does) is reparented
     * to the nearest subreaper; here, this process: reap() must end it. */
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t parent = fork();
    if (parent == 0) {
        close(pfd[0]);
        pid_t grandchild = fork();
        if (grandchild == 0) {
            close(pfd[1]);
            usleep(100000);
            _exit(0);
        }
        assert(write(pfd[1], &grandchild, sizeof grandchild) == (ssize_t)sizeof grandchild);
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    pid_t orphan = 0;
    assert(read(pfd[0], &orphan, sizeof orphan) == (ssize_t)sizeof orphan);
    close(pfd[0]);
    for (int i = 0; i < 300 && kill(orphan, 0) == 0; i++) {
        usleep(10000);
        reap();
    }
    assert(kill(orphan, 0) != 0 && errno == ESRCH); /* ended and reaped: no zombie left */
    puts("PASS a reparented child that ends is reaped by process 1 (no zombie)");

    /* Stopped and wanted again at once, with real cleanups: the new instance
     * never overlaps the old one's. */
    char script[1024];
    snprintf(script, sizeof script, "%s", __FILE__);
    char *slash = strrchr(script, '/');
    assert(slash);
    snprintf(slash + 1, sizeof script - (size_t)(slash + 1 - script), "test-init-services-svc.sh");
    int ev[2];
    assert(pipe2(ev, O_CLOEXEC) == 0 && fcntl(ev[1], F_SETFD, 0) == 0);
    event_fd = ev[0];
    char number[16];
    snprintf(number, sizeof number, "%d", ev[1]);
    setenv("SVC_EVFD", number, 1);
    int failed = 0, ok = restart_waits(argv[1], script, "one");
    printf("%s a service taken out while its TERM cleanup runs, written back at once: no second instance until "
           "that cleanup has ended, then a new one\n", ok ? "PASS" : "FAIL");
    failed |= !ok;
    ok = restart_waits(argv[1], script, "tree");
    printf("%s a service whose main process ends at once while a child of its session still cleans up, written "
           "back at once: the new instance waits for that cleanup too\n", ok ? "PASS" : "FAIL");
    failed |= !ok;
    ok = sleep_hooks_run(argv[1]);
    printf("%s sleep hooks: every executable in the directory with pre|post, the sleep asked for and "
           "SYSTEMD_SLEEP_ACTION; dot files and plain files left out; a failing one does not stop the rest; "
           "one that hangs is ended with its session when the bounded wait is over\n", ok ? "PASS" : "FAIL");
    failed |= !ok;
    if (geteuid() == 0) {
        int r = run_hooks_regression(argv[1]);
        if (r >= 0) {
            printf("%s run_hooks regression (root): trusted executable regular file no args, group-writable/symlink "
                   "rejected, slow hook bounded with one deadline, and absent folder is not trusted\n",
                   r ? "PASS" : "FAIL");
            failed |= !r;
        }
    } else {
        printf("SKIP run_hooks regression (nonroot): root required; absent directory is not trusted\n");
    }
    if (failed) return 1;
    puts("init: service reload, growth, restart and failed reload passed.");
    return 0;
}
