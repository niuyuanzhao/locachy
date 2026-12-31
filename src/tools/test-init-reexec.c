/* Process 1 replacing itself and updates taking effect (init.c update_*,
 * reexec_*): the state record written and read back (frames with their
 * control sockets, lent keyboards and pointers, places, globals), also while
 * this computer is shown on another one, whole or not, and from a release
 * before that, a record of
 * a version this image does not read refused, descriptors made close-on-exec
 * again, a failed execve leaving everything as it was, the state file (read
 * back by the UI's reader), the blockers of both kinds of step from a fake
 * cgroup tree, what a scan's report is sorted into (services restarted,
 * programs listed, a process outside the known cgroups mapped to its service
 * through its parents), the full restart's method and its loop guard.
 * Link the base library and init/apps.c; pass a new scratch directory.
 *   test-init-reexec DIRECTORY */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

/* Everything in the scratch directory (the test changes into it). The state
 * file's path is absolute, as conf_write_atomic takes only those. */
static char state_path[4096], mark_path[4096];
#define CGROUP "cg"
#define PROC_ROOT "proc"
#define COMPUTE_DEV_ROOT "dev"
#define COMPUTE_CDI_ETC "cdi-etc"
#define COMPUTE_CDI_RUN "cdi-run"
#define UPDATE_STATE state_path
#define KERNEL_SWAP_MARK mark_path
#define LOCACHY_BOOT_TARGET "boot-target"
#define JOBS_CGROUP "jobs-cg"
#define JOBS_DIR "jobs"
#define INIT_PATH "missing-init" /* an execve that fails */
#define KEXEC "/bin/sh"          /* only looked at: executable */
static int replacement_exec(const char *path, char *const argv[]);
#define execv replacement_exec
#define main init_main
#include "../init/init.c"
#undef main
#undef execv

static int failed;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) { failed = 1; printf("  failed (line %d): %s\n", __LINE__, #cond); } \
    } while (0)

/* Observe the exact two descriptors at the production exec call, then
 * fail it without replacing this harness. */
static int old_at_exec = -1;

static int replacement_exec(const char *path, char *const argv[])
{
    int stfd = reexec_env_fd(getenv(REEXEC_ENV));
    old_at_exec = reexec_env_fd(getenv(REEXEC_EXE_ENV));
    struct stat old, running;
    CHECK(!strcmp(path, INIT_PATH) && !strcmp(argv[0], INIT_PATH));
    CHECK(stfd >= 0 && fcntl(stfd, F_GETFD) == 0 && (fcntl(stfd, F_GET_SEALS) & F_SEAL_WRITE));
    CHECK(old_at_exec >= 0 && fcntl(old_at_exec, F_GETFD) == 0 && fstat(old_at_exec, &old) == 0 &&
          stat("/proc/self/exe", &running) == 0 && old.st_dev == running.st_dev && old.st_ino == running.st_ino);
    errno = ENOENT;
    return -1;
}

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0) { printf("FAIL init-reexec: cannot write %s\n", path); exit(1); }
}

static int cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    return flags >= 0 && (flags & FD_CLOEXEC);
}

static void verdict(int before, const char *what)
{
    printf("%s %s\n", failed == before ? "PASS" : "FAIL", what);
}

static int sv[2], kb[2], pt, pw[2]; /* a frame's control socket, keyboards, pointer; a power.sock client */

static void frames_setup(void)
{
    memset(&home, 0, sizeof home);
    memset(tasks, 0, sizeof tasks);
    snprintf(home.name, sizeof home.name, "home");
    home.pid = 4242;
    home.ctl = sv[0];
    snprintf(home.cgroup, sizeof home.cgroup, CGROUP "/p0");
    tasks[2].depth = 1;
    snprintf(tasks[2].key, sizeof tasks[2].key, "/usr/local/bin/term");
    struct frame *f = &tasks[2].f[0];
    snprintf(f->name, sizeof f->name, "term");
    f->pid = 4343;
    f->ctl = sv[1];
    f->screens = 3;
    f->lessee = 77;
    f->desktop_wait = UINT64_MAX - 1;
    f->kbd[0] = kb[0];
    f->kbd[1] = kb[1];
    f->nkbd = 2;
    f->pointer = malloc(sizeof *f->pointer);
    f->pointer[0] = pt;
    f->npointer = 1;
    snprintf(f->pointer_paths[0], POINTER_PATH, "/dev/input/event7");
    f->pointer_kinds = POINTER_MOVING;
    snprintf(f->cgroup, sizeof f->cgroup, CGROUP "/p1");
}

/* Written, every descriptor kept, then read back into an image that has
 * nothing (the descriptors no longer close-on-exec, as after execve). */
static void record_test(void)
{
    int before = failed;
    frames_setup();
    snprintf(tasks[2].f[0].name, sizeof tasks[2].f[0].name, "term with\nnewline\\");
    nplaces = 2;
    memset(places, 0, sizeof places);
    snprintf(places[0].name, sizeof places[0].name, "eDP-1");
    snprintf(places[1].name, sizeof places[1].name, "DP-3");
    places[1].task = &tasks[2];
    focus_place = 1;
    hover_place = 0;
    display_front = NULL;
    search_prev = &tasks[2];
    locked = LOCK_RENDERED;
    blank_state = BLANK_TRIED | BLANK_DIRECT | BLANK_LOCK_DARK;
    boot_session_done = 1;
    active_at = 12345.5;
    lock_grace_until = -1;
    next_cgroup = 9;
    snprintf(swap_dev, sizeof swap_dev, "/dev/dm-1");
    desktop_generation = 1ULL << 40;
    keep_awake = 1;
    snprintf(upd.restarted, sizeof upd.restarted, "network,drives");
    power_fds[0] = pw[0];
    power_subscribed = display_holds = holds_ready = 1;
    view_active = 2;
    power_listen_fd = -1;
    free(services);
    nservices = 65;
    services = calloc(nservices, sizeof *services);
    CHECK(services);
    if (!services) return;
    services[0] = (struct service){ .name = "jobs", .pid = 5151, .tree = 5151, .state = SERVICE_RUNNING, .live = 1 };
    for (size_t i = 1; i < nservices; i++) {
        snprintf(services[i].name, sizeof services[i].name, "service-%zu", i);
        services[i].pid = services[i].tree = (pid_t)(5151 + i);
        services[i].state = SERVICE_RUNNING;
    }

    char *text = NULL;
    size_t len = 0;
    FILE *out = open_memstream(&text, &len);
    nhanded = 0;
    CHECK(reexec_version() == REEXEC_VERSION_WIDE);
    services[64].pid = services[64].tree = 0;
    CHECK(reexec_version() == REEXEC_VERSION);
    services[64].tree = 5215;
    CHECK(reexec_version() == REEXEC_VERSION_WIDE); /* a surviving tree still crosses */
    services[64].pid = 5215;
    reexec_save(out);
    CHECK(fclose(out) == 0 && text && len > 0 && !strncmp(text, REEXEC_MAGIC " 3\n", sizeof REEXEC_MAGIC + 2));
    CHECK(text && strstr(text, "g.blank_tried=1\n") && strstr(text, "g.direct_dark=1\n") &&
          strstr(text, "g.shared_dark=0\n") && strstr(text, "g.lock_in_dark=1\n") &&
          strstr(text, "g.keep_awake=1\n") &&
          strstr(text, "sv.0.name=jobs\n") && strstr(text, "sv.0.pid=5151\n") && strstr(text, "sv.0.tree=5151\n"));
    const int want[] = { sv[0], sv[1], kb[0], kb[1], pt, pw[0] };
    for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
        int found = 0;
        for (size_t k = 0; k < nhanded; k++) found |= handed[k] == want[i];
        CHECK(found);
        fcntl(want[i], F_SETFD, 0);
    }

    memset(&home, 0, sizeof home);
    memset(tasks, 0, sizeof tasks);
    memset(&rx, 0, sizeof rx);
    rx.front = rx.search = rx.card = rx.view_task = -1;
    locked = LOCK_UNLOCKED;
    blank_state = BLANK_SHARED; /* all four v1 fields are applied, including zero */
    boot_session_done = next_cgroup = keep_awake = 0;
    active_at = 0;
    swap_dev[0] = upd.restarted[0] = '\0';
    desktop_generation = 0;
    power_fds[0] = -1;
    power_subscribed = display_holds = holds_ready = view_active = 0;
    int record = base_memfd_sealed("wide-record", len, text);
    char descriptor[24], why[192];
    snprintf(descriptor, sizeof descriptor, "%d", record);
    free(text);
    text = reexec_open(descriptor, why, sizeof why);
    CHECK(text != NULL);
    if (!text) return;
    reexec_apply(text);
    free(text);

    struct frame *f = &tasks[2].f[0];
    CHECK(home.pid == 4242 && home.ctl == sv[0] && cloexec(sv[0]) && !strcmp(home.cgroup, CGROUP "/p0"));
    CHECK(tasks[2].depth == 1 && !strcmp(tasks[2].key, "/usr/local/bin/term"));
    CHECK(f->pid == 4343 && f->ctl == sv[1] && cloexec(sv[1]) && !strcmp(f->name, "term with\nnewline\\"));
    CHECK(f->screens == 3 && f->lessee == 77 && f->desktop_wait == UINT64_MAX - 1);
    CHECK(f->nkbd == 2 && f->kbd[0] == kb[0] && f->kbd[1] == kb[1] && cloexec(kb[0]) && cloexec(kb[1]));
    CHECK(f->npointer == 1 && f->pointer && f->pointer[0] == pt && cloexec(pt) &&
          !strcmp(f->pointer_paths[0], "/dev/input/event7") && f->pointer_kinds == POINTER_MOVING);
    CHECK(rx.nplaces == 2 && !strcmp(rx.places[1].name, "DP-3") && rx.places[1].task == 2 && rx.places[0].task == -1);
    CHECK(!strcmp(rx.focus, "DP-3") && !strcmp(rx.hover, "eDP-1") && rx.search == 2 && rx.front == -1);
    CHECK(blank_state == (BLANK_TRIED | BLANK_DIRECT | BLANK_LOCK_DARK));
    CHECK(locked == LOCK_RENDERED && boot_session_done == 1 && active_at == 12345.5 && lock_grace_until == -1);
    CHECK(keep_awake == 1);
    CHECK(next_cgroup == 9 && !strcmp(swap_dev, "/dev/dm-1") && desktop_generation == 1ULL << 40);
    CHECK(!strcmp(upd.restarted, "network,drives"));
    CHECK(power_fds[0] == pw[0] && cloexec(pw[0]) && power_subscribed == 1 && power_listen_fd == -1);
    CHECK(display_holds == 1 && holds_ready == 1 && view_active == 2);
    power_fds[0] = -1; /* one lost on the way asks for nothing more */
    power_drop(0);
    CHECK(!power_subscribed && !display_holds && !holds_ready && view_active == 2);
    power_fds[0] = pw[0];
    view_active = 0;
    CHECK(!handed_short && rx.nservices == 65 && !strcmp(rx.services[0].name, "jobs") && rx.services[0].pid == 5151 &&
          rx.services[0].tree == 5151 && !strcmp(rx.services[64].name, "service-64") && rx.services[64].pid == 5215);
    free(rx.services);
    rx.services = NULL;
    rx.nservices = rx.service_capacity = 0;
    CHECK(locker.pid == 0); /* not running: not in the record */
    free(services);
    services = NULL;
    nservices = 0;
    /* A descriptor the record names that is not open here. */
    int gone = dup(kb[1]);
    close(gone);
    CHECK(reexec_fd(gone) == -1 && reexec_fd(-1) == -1);
    /* A record written before Keep awake existed leaves it off. */
    char old[] = REEXEC_MAGIC " 1\ng.next_cgroup=11\n";
    keep_awake = 0;
    reexec_apply(old);
    CHECK(keep_awake == 0 && next_cgroup == 11);
    verdict(before, "record: frames, sockets, lent inputs, places, globals and 65 running services read back; descriptors close-on-exec again");
}

/* What reexec_restore makes of the record's places and frames. */
static void places_back(char *record)
{
    memset(tasks, 0, sizeof tasks);
    memset(&home, 0, sizeof home);
    memset(&rx, 0, sizeof rx);
    memset(places, 0, sizeof places);
    rx.front = rx.search = rx.card = rx.view_task = -1;
    view = (struct view_screen){ .client = -1, .memfd = -1, .event = -1 };
    display_holds = holds_ready = 0;
    power_fds[0] = -1;
    locked = LOCK_UNLOCKED;
    display_front = NULL;
    focus_place = hover_place = 0;
    reexec_apply(record);
    nplaces = rx.nplaces;
    for (int i = 0; i < rx.nplaces; i++) {
        memcpy(places[i].name, rx.places[i].name, sizeof places[i].name);
        if (rx.places[i].task >= 0) places[i].task = &tasks[rx.places[i].task];
    }
    view_restore();
    int at = place_find(PLACE_NAME, rx.focus);
    if (at >= 0) focus_place = at;
}

/* Replaced while this computer is shown on another one: a program in the view
 * keeps its screen there, by the same descriptors, and the sender its
 * connection. When one of them is lost, the view ends with that connection. */
static void view_record_test(void)
{
    int before = failed, memory[2];
    memset(&home, 0, sizeof home);
    memset(tasks, 0, sizeof tasks);
    memset(places, 0, sizeof places);
    CHECK(pipe2(memory, O_CLOEXEC) == 0); /* the two descriptors: which kind they are was checked when they came */
    struct frame *panel = &tasks[2].f[0], *term = &tasks[3].f[0];
    tasks[2].depth = tasks[3].depth = 1;
    snprintf(tasks[3].key, sizeof tasks[3].key, "term");
    snprintf(panel->name, sizeof panel->name, "extdisplay --send");
    panel->pid = 4343;
    panel->ctl = sv[0];
    panel->screens = 1;
    panel->holding = BASE_HOLD_BACKGROUND;
    snprintf(term->name, sizeof term->name, "term");
    term->pid = 4444;
    term->ctl = sv[1];
    term->screens = VIEW_BIT;
    term->kbd[0] = kb[0];
    term->nkbd = 1;
    nplaces = 1;
    snprintf(places[0].name, sizeof places[0].name, "eDP-1");
    places[0].task = &tasks[2];
    view = (struct view_screen){ .client = 0, .memfd = memory[0], .event = memory[1], .w = 3024, .h = 1964, .scale = 2000,
                                 .front = FRONT_HOST };
    places[VIEW_PLACE] = (struct place){ .name = VIEW_NAME, .task = &tasks[3] };
    focus_place = VIEW_PLACE;
    hover_place = 0;
    display_front = NULL;
    search_prev = NULL;
    locked = LOCK_UNLOCKED;
    power_fds[0] = pw[0];
    power_listen_fd = -1;
    display_holds = holds_ready = 1;
    arrange_pending = HANDOFF_NONE;

    char *text = NULL, *lost = NULL;
    size_t len = 0;
    FILE *out = open_memstream(&text, &len);
    nhanded = 0;
    reexec_save(out);
    CHECK(fclose(out) == 0 && text && (lost = strdup(text)));
    int found = 0;
    for (size_t k = 0; k < nhanded; k++) found += handed[k] == memory[0] || handed[k] == memory[1];
    CHECK(found == 2 && text && strstr(text, "g.focus=VIEW\n") && strstr(text, "f.3.0.screens=256\n"));
    if (text) places_back(text);
    CHECK(view.client == 0 && view.memfd == memory[0] && view.event == memory[1] && cloexec(memory[0]) && cloexec(memory[1]));
    CHECK(view.w == 3024 && view.h == 1964 && view.scale == 2000 && view.front == FRONT_HOST && !view.renewed);
    CHECK(places[VIEW_PLACE].task == &tasks[3] && places[VIEW_PLACE].w == 1512 && focus_place == VIEW_PLACE);
    CHECK(focused() == &tasks[3].f[0] && screens_for(focused()) == focused()->screens && focused()->nkbd == 1);
    CHECK(showing(0) == &tasks[2].f[0] && tasks[2].f[0].screens == 1 && !arrange_pending);

    int kept = fcntl(pw[0], F_DUPFD_CLOEXEC, 0); /* power_drop closes the record's */
    close(memory[1]);
    if (lost) places_back(lost);
    CHECK(view.client < 0 && view.memfd < 0 && power_fds[0] < 0 && !display_holds && arrange_pending && focus_place == 0);
    CHECK(tasks[3].f[0].screens == VIEW_BIT && screens_for(&tasks[3].f[0]) == 0); /* given back at the next handover */
    pw[0] = kept;
    arrange_pending = HANDOFF_NONE;

    /* The last release: the desktop had the input alone, by a bit and a hold of
     * their own (reexec_restore), and no view's screen. */
    char older[] = REEXEC_MAGIC " 1\ng.focus=eDP-1\ng.display_holds=1\ng.holds_ready=1\npl.0.name=eDP-1\npl.0.task=2\n"
        "t.2.depth=1\nf.2.0.name=extdisplay\nf.2.0.pid=4343\nf.2.0.holding=3\nf.2.0.screens=1\n"
        "t.3.depth=1\nf.3.0.name=locachy-seat labwc\nf.3.0.pid=4444\nf.3.0.shared_display=1\nf.3.0.display_ready=1\n"
        "f.3.0.screens=2147483648\n";
    places_back(older);
    CHECK(view.client < 0 && focused() == &tasks[2].f[0] && holds_ready == 1);
    frame_restore(&tasks[2].f[0]);
    frame_restore(&tasks[3].f[0]);
    CHECK(tasks[2].f[0].holding == BASE_HOLD_BACKGROUND && tasks[3].f[0].screens == VIEW_BIT &&
          screens_for(&tasks[3].f[0]) == VIEW_BIT);

    /* view_locker crosses reexec_save / reexec_restore when locked with a view. */
    locked = LOCK_RENDERED;
    view_locker.pid = 4555;
    view_locker.screens = VIEW_BIT;
    snprintf(view_locker.name, sizeof view_locker.name, "lock");
    char *vlock = NULL;
    size_t vlen = 0;
    FILE *vout = open_memstream(&vlock, &vlen);
    reexec_save(vout);
    CHECK(fclose(vout) == 0 && vlock && strstr(vlock, "f.view_locker.pid=4555\n") && strstr(vlock, "f.view_locker.screens=256\n"));
    memset(&view_locker, 0, sizeof view_locker);
    view_locker.ctl = -1;
    places_back(vlock);
    CHECK(view_locker.pid == 4555 && view_locker.screens == VIEW_BIT);
    free(vlock);
    memset(&view_locker, 0, sizeof view_locker);
    view_locker.ctl = -1;
    locked = LOCK_UNLOCKED;
    arrange_pending = HANDOFF_NONE;

    free(text);
    free(lost);
    memset(tasks, 0, sizeof tasks);
    memset(places, 0, sizeof places);
    display_holds = holds_ready = 0;
    power_fds[0] = pw[0];
    verdict(before, "record: a view's screen crosses with who is on it; without its descriptors it ends, and an older record has none");
}

/* A record is read only from a sealed memfd, of a version this image reads;
 * one refused stays open for the binary it replaced. */
static void refusal_test(void)
{
    int before = failed;
    char why[192], number[16];
    static const char good[] = REEXEC_MAGIC " 1\ng.next_cgroup=5\n", newer[] = REEXEC_MAGIC " 99\ng.next_cgroup=5\n";
    int fd = base_memfd_sealed("test-record", sizeof good - 1, good);
    snprintf(number, sizeof number, "%d", fd);
    char *text = reexec_open(number, why, sizeof why);
    CHECK(text && !strncmp(text, good, sizeof good - 1) && fcntl(fd, F_GETFD) < 0);
    free(text);
    fd = base_memfd_sealed("test-record", sizeof newer - 1, newer);
    snprintf(number, sizeof number, "%d", fd);
    CHECK(reexec_open(number, why, sizeof why) == NULL && strstr(why, "version 99") && fcntl(fd, F_GETFD) >= 0);
    close(fd);
    fd = memfd_create("unsealed", MFD_CLOEXEC);
    CHECK(fd >= 0 && write(fd, good, sizeof good - 1) == (ssize_t)(sizeof good - 1));
    snprintf(number, sizeof number, "%d", fd);
    CHECK(reexec_open(number, why, sizeof why) == NULL && fcntl(fd, F_GETFD) >= 0);
    close(fd);
    CHECK(reexec_open("7x", why, sizeof why) == NULL && reexec_open("", why, sizeof why) == NULL);
    verdict(before, "refusal: unknown record version, unsealed memfd and malformed descriptor refused, kept for the fallback");
}

static void child_done(enum update_child kind, int status, int killed, const char *out)
{
    upd.child_kind = kind;
    upd.child = (struct base_child){ .phase = BC_DONE, .fd = { -1, -1, -1, -1 },
        .reaped = 1, .status = status, .error = killed ? ETIMEDOUT : 0 };
    snprintf(upd.child_out, sizeof upd.child_out, "%s", out);
    upd.child.out_len = strlen(upd.child_out);
    update_child_step(base_monotonic_ms(), NULL, 0);
}

/* The main loop can reap SIGCHLD before looking at the readable pipe. */
static void reaped_output_test(void)
{
    int before = failed, fd[2];
    if (pipe2(fd, O_CLOEXEC | O_NONBLOCK) < 0) {
        CHECK(0);
    } else {
        static const char output[] = "helper failed\n";
        struct stat pipe_st, after_st;
        CHECK(fstat(fd[0], &pipe_st) == 0);
        CHECK(write(fd[1], output, sizeof output - 1) == (ssize_t)sizeof output - 1);
        close(fd[1]);
        upd.child_kind = UPDATE_CHILD_CHECK;
        upd.child = (struct base_child){ .pid = 1 << 30, .phase = BC_RUNNING, .fd = { -1, fd[0], -1, -1 },
            .reaped = 1, .status = 127 << 8, .spec.out = { .buf = upd.child_out, .cap = sizeof upd.child_out } };
        upd.state = UPDATE_WAITING_INIT;
        CHECK(update_child_step(base_monotonic_ms(), NULL, 0) == 1);
        CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "status 127: helper failed"));
        int closed = fstat(fd[0], &after_st) < 0 ? errno == EBADF :
                     (after_st.st_dev != pipe_st.st_dev || after_st.st_ino != pipe_st.st_ino);
        CHECK(upd.child_kind == UPDATE_CHILD_NONE && upd.child.fd[1] == -1 && closed);
    }
    verdict(before, "reaped update child: its status and buffered output survive SIGCHLD before pipe readiness");
}

/* The new binary's check, and a failed execve: process 1 stays as it was. */
static void check_test(void)
{
    int before = failed;
    rooted = 1;
    upd.state = UPDATE_WAITING_INIT;
    child_done(UPDATE_CHILD_CHECK, 0, 0, REEXEC_MAGIC " 3 4\n");
    CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "reads state records 3 to 4"));
    CHECK(!nservices && (services = calloc(65, sizeof *services)));
    if (services) {
        nservices = 65;
        for (size_t i = 0; i < nservices; i++) services[i].tree = (pid_t)(100 + i);
        upd.state = UPDATE_WAITING_INIT;
        child_done(UPDATE_CHILD_CHECK, 0, 0, REEXEC_MAGIC " 1 2\n");
        CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "reads state records 1 to 2, this one writes 3"));
        free(services);
        services = NULL;
        nservices = 0;
    }
    upd.state = UPDATE_WAITING_INIT;
    child_done(UPDATE_CHILD_CHECK, 0, 0, REEXEC_MAGIC " 1 1\n");
    CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "reads state records 1 to 1"));
    upd.state = UPDATE_WAITING_INIT;
    child_done(UPDATE_CHILD_CHECK, 1 << 8, 0, "Illegal instruction\n");
    CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "did not run: status 1: Illegal instruction"));
    upd.state = UPDATE_IDLE;
    child_done(UPDATE_CHILD_SCAN, 0, 1, "kernel 0 0 6.1 6.1\n");
    CHECK(upd.state == UPDATE_FAILED && !strcmp(upd.error, "the update check did not finish (a file system did not answer)"));

    frames_setup();
    tasks[2].f[0].nkbd = 1;
    /* A service running in a cgroup of its own (e.g. locachy-jobs in
     * /locachy-jobs/service) must cross via sv.* rather than blocking re-exec. */
    mkdir(PROC_ROOT, 0755);
    mkdir(PROC_ROOT "/5151", 0755);
    put(PROC_ROOT "/5151/cgroup", "0::/locachy-jobs/service\n");
    free(services);
    services = calloc(1, sizeof *services);
    nservices = 1;
    services[0] = (struct service){ .name = "jobs", .pid = 5151, .tree = 5151, .state = SERVICE_RUNNING, .live = 1 };
    upd.state = UPDATE_WAITING_INIT;
    child_done(UPDATE_CHILD_CHECK, 0, 0, REEXEC_MAGIC " 1 2\n");
    CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "cannot run " INIT_PATH));
    CHECK(getenv(REEXEC_ENV) == NULL && getenv(REEXEC_EXE_ENV) == NULL && nhanded >= 4);
    CHECK(old_at_exec >= 0 && fcntl(old_at_exec, F_GETFD) < 0 && errno == EBADF);
    CHECK(cloexec(sv[0]) && cloexec(sv[1]) && cloexec(kb[0]) && cloexec(pt) && cloexec(pw[0]));
    free(services);
    services = NULL;
    nservices = 0;
    verdict(before, "check: record versions compared, self-relocated services do not block re-exec, and a failed execve leaves process 1 as it was");
}

static void state_file_test(void)
{
    int before = failed;
    char text[1024] = "";
    struct stat a, b;
    memset(&upd, 0, sizeof upd);
    upd.state = UPDATE_WAITING_RESTART;
    upd.jobs_running = upd.watch = -1;
    snprintf(upd.restarted, sizeof upd.restarted, "network");
    upd.nprograms = 1;
    snprintf(upd.programs[0].name, sizeof upd.programs[0].name, "firefox");
    snprintf(upd.programs[0].cgroup, sizeof upd.programs[0].cgroup, CGROUP "/app_firefox");
    snprintf(upd.kernel, sizeof upd.kernel, "6.1 6.2");
    snprintf(upd.restart_why, sizeof upd.restart_why, "kernel");
    struct blockers bl = { .len = 0 };
    blocker(&bl, "program", "term");
    blocker(&bl, "ssh", "sessions");
    update_publish(&bl);
    base_read_text(UPDATE_STATE, text, sizeof text);
    CHECK(!strcmp(text, "state=waiting_restart\nrestarted=network\nstale_programs=firefox\nkernel=6.1 6.2\n"
                        "restart_why=kernel\nmethod=kexec\nmethod_reason=\nblockers=program:term,ssh:sessions\nerror=\n"));
    struct update_state read;
    CHECK(base_update_state(UPDATE_STATE, &read) == 1 && read.step == UPDATE_WAITING_RESTART && read.nblockers == 2 &&
          read.nstale == 1 && !strcmp(read.method, "kexec"));
    CHECK(stat(UPDATE_STATE, &a) == 0);
    update_publish(&bl);
    CHECK(stat(UPDATE_STATE, &b) == 0 && a.st_ino == b.st_ino); /* the same text is not written again */
    upd.state = UPDATE_IDLE;
    upd.nprograms = 0;
    upd.kernel[0] = upd.restarted[0] = '\0';
    update_publish(NULL);
    base_read_text(UPDATE_STATE, text, sizeof text);
    CHECK(!strcmp(text, "state=idle\nrestarted=\nstale_programs=\nblockers=\nerror=\n"));
    CHECK(stat(UPDATE_STATE, &a) == 0);
    /* A new completed scan with identical idle output still refreshes UPDATE_STATE. */
    snprintf(upd.child_out, sizeof upd.child_out, "kernel 0 0 6.1 6.1\ninit 0 0\nend 0 0\n");
    update_scan_done(1, "status 0", base_monotonic_ms());
    update_publish(NULL);
    CHECK(stat(UPDATE_STATE, &b) == 0 && a.st_ino != b.st_ino);
    verdict(before, "state file: plain KEY=VALUE lines the UI reads back, written atomically, refreshed after each scan and otherwise only on change");
}

static void blockers_test(void)
{
    int before = failed;
    struct blockers b;
    frames_setup();
    tasks[3].depth = 1;
    tasks[3].f[0].pid = 4444;
    tasks[3].f[0].shared_display = 1;
    snprintf(tasks[3].f[0].name, sizeof tasks[3].f[0].name, "locachy-seat labwc");
    tasks[4].depth = 1;
    snprintf(tasks[4].f[0].name, sizeof tasks[4].f[0].name, "extdisplay --send");
    display_holds = 1;
    static const char *const dirs[] = {
        CGROUP, CGROUP SSH_PARENT, CGROUP SSH_SESSIONS, CGROUP COMPUTE_PARENT, CGROUP COMPUTE_PARENT "/env-a",
        CGROUP COMPUTE_PARENT "/env-b", CGROUP COMPUTE_PARENT "/vm-c", CGROUP COMPUTE_PARENT "/other",
        CGROUP COMPUTE_PARENT "/env-idle", CGROUP COMPUTE_PARENT "/env-idle/podman",
        CGROUP COMPUTE_PARENT "/env-idle/podman/launcher",
        CGROUP COMPUTE_PARENT "/env-idle/podman/libpod-1",
        CGROUP COMPUTE_PARENT "/env-idle/podman/libpod-1/init.scope",
        CGROUP COMPUTE_PARENT "/env-idle/podman/libpod-1/system.slice",
        CGROUP COMPUTE_PARENT "/env-idle/podman/libpod-1/user.slice",
        CGROUP COMPUTE_PARENT "/env-active", CGROUP COMPUTE_PARENT "/env-active/podman",
        CGROUP COMPUTE_PARENT "/env-active/podman/launcher",
        CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2",
        CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/init.scope",
        CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/system.slice",
        CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/user.slice",
        CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/user.slice/user-1000.slice",
        CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/user.slice/user-1000.slice/session-c1.scope",
        PROC_ROOT, PROC_ROOT "/9101", PROC_ROOT "/9102", PROC_ROOT "/9102/fd",
        JOBS_CGROUP, JOBS_CGROUP "/job-7", JOBS_DIR,
    };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) mkdir(dirs[i], 0755);
    put(CGROUP SSH_SESSIONS "/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-a/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-b/cgroup.events", "populated 0\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/vm-c/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/other/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-idle/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-idle/podman/libpod-1/user.slice/cgroup.events", "populated 0\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-active/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/user.slice/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/user.slice/user-1000.slice/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/user.slice/user-1000.slice/session-c1.scope/cgroup.events", "populated 1\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-active/podman/libpod-2/user.slice/user-1000.slice/session-c1.scope/cgroup.procs", "9101\n9102\n");
    put(PROC_ROOT "/9101/comm", "sshd-session\n");
    put(PROC_ROOT "/9102/comm", "python3\n");
    (void)symlink("/dev/dri/renderD128", PROC_ROOT "/9102/fd/3");
    put(JOBS_CGROUP "/job-7/cgroup.events", "populated 1\nfrozen 0\n");
    update_blockers(&b, 1);
    CHECK(strstr(b.text, "job:") && strstr(b.text, "program:term") && strstr(b.text, "ssh:sessions") &&
          strstr(b.text, "compute:env-a") && strstr(b.text, "compute:vm-c") &&
          strstr(b.text, "compute:env-active (1 SSH; GPU active)"));
    CHECK(!strstr(b.text, "env-b") && !strstr(b.text, "env-idle") && !strstr(b.text, "other") &&
          !strstr(b.text, "labwc") && !strstr(b.text, "home") && !strstr(b.text, "extdisplay"));
    /* Active compute blocker formats cleanly into human words without splitting on ';'. */
    upd.state = UPDATE_WAITING_RESTART;
    snprintf(upd.restart_why, sizeof upd.restart_why, "kernel");
    update_publish(&b);
    struct update_state parsed;
    char rendered[1200];
    CHECK(base_update_state(UPDATE_STATE, &parsed) == 1 && parsed.nblockers == b.n);
    base_update_line(&parsed, rendered, sizeof rendered);
    CHECK(strstr(rendered, "compute environment env-active (1 SSH; GPU active)") != NULL);
    upd.state = UPDATE_IDLE;
    upd.restart_why[0] = '\0';
    unlink(PROC_ROOT "/9102/fd/3");
    put(CGROUP COMPUTE_PARENT "/env-active/cgroup.events", "populated 0\nfrozen 0\n");
    put(CGROUP COMPUTE_PARENT "/env-idle/cgroup.events", "populated 0\nfrozen 0\n");
    display_holds = 0;
    tasks[4].depth = 0;
    put(JOBS_CGROUP "/job-7/cgroup.events", "populated 0\nfrozen 0\n");
    unlink(CGROUP SSH_SESSIONS "/cgroup.events"); /* no sessions/: none */
    rmdir(CGROUP SSH_SESSIONS);
    update_blockers(&b, 1);
    CHECK(!strstr(b.text, "job:") && !strstr(b.text, "ssh:"));
    update_blockers(&b, 0);
    CHECK(b.n == 0); /* open programs do not hold process 1's replacement back */
    arrange_pending = HANDOFF_ARRANGE;
    update_blockers(&b, 0);
    CHECK(b.n == 1 && !strcmp(b.text, "handover:display"));
    arrange_pending = HANDOFF_NONE;
    locked = LOCK_STARTING;
    tasks[2].f[0].release_deadline = 1;
    update_blockers(&b, 0);
    CHECK(strstr(b.text, "lock:starting") && strstr(b.text, "handover:term"));
    locked = LOCK_RENDERED;
    tasks[2].f[0].release_deadline = 0;
    verdict(before, "blockers: jobs, the person's programs, SSH sessions and compute environments for a restart; only steps in flight for a re-exec");
}

/* Home on replaced files: nobody closes it, so process 1 starts it again, but not under a person's eyes here. */
static void home_test(void)
{
    int before = failed;
    frames_setup();
    const struct frame was = home;
    memset(&upd, 0, sizeof upd);
    upd.jobs_running = upd.watch = -1;
    rooted = 1;
    mkdir(CGROUP, 0755);
    mkdir(CGROUP "/p0", 0755);
    put(CGROUP "/p0/cgroup.events", "populated 1\nfrozen 0\n");
    const struct { uint32_t screens; double release; const char *apply; int stopped; } cases[] = {
        { 1, 0, "all", 0 },            /* on this computer's screen */
        { 0, 1, "all", 0 },            /* it is letting go of one */
        { 0, 0, "off", 0 },            /* updates do not take effect by themselves */
        { 0, 0, "all", 1 },            /* behind another program */
        { VIEW_BIT, 0, "services", 1 }, /* on a view's screen alone */
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        int status = 0;
        home = was;
        if ((home.pid = fork()) == 0) for (;;) pause();
        home.screens = cases[i].screens;
        home.release_deadline = cases[i].release;
        snprintf(update_apply, sizeof update_apply, "%s", cases[i].apply);
        upd.state = UPDATE_SERVICES;
        upd.nprograms = 1;
        snprintf(upd.programs[0].name, sizeof upd.programs[0].name, "home");
        snprintf(upd.programs[0].cgroup, sizeof upd.programs[0].cgroup, "%s", home.cgroup);
        upd.dirty = 1;
        update_tick(base_monotonic_ms());
        CHECK((home.stop_deadline > 0) == cases[i].stopped);
        CHECK(upd.nprograms == 1);
        if (home.stop_deadline <= 0) kill(home.pid, SIGKILL);
        CHECK(waitpid(home.pid, &status, 0) == home.pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == (cases[i].stopped ? SIGTERM : SIGKILL));
    }
    put(CGROUP "/p0/cgroup.events", "populated 0\nfrozen 0\n"); /* the old one has gone */
    upd.dirty = 1;
    update_tick(base_monotonic_ms());
    CHECK(!upd.nprograms && upd.state == UPDATE_IDLE);
    snprintf(update_apply, sizeof update_apply, "all");
    verdict(before, "a home on replaced files starts again by itself once no screen here shows it");
}

static void scan_test(void)
{
    int before = failed;
    char key[96];
    mkdir(PROC_ROOT, 0755);
    static const char *const stats[][2] = {
        { PROC_ROOT "/500", "500 (sshd: a (listener)) S 400 500 500 0 -1 4194560\n" },
        { PROC_ROOT "/400", "400 (supervisor) S 1 400 400 0 -1 4194560\n" },
        { PROC_ROOT "/700", "700 (helper) S 1 700 700 0 -1 4194560\n" },
    };
    for (size_t i = 0; i < sizeof stats / sizeof *stats; i++) {
        char path[64];
        mkdir(stats[i][0], 0755);
        snprintf(path, sizeof path, "%s/stat", stats[i][0]);
        put(path, stats[i][1]);
    }
    pid_t child = fork();
    if (child == 0) { setsid(); pause(); _exit(0); }
    services = calloc(2, sizeof *services);
    nservices = 2;
    services[0] = (struct service){ .name = "net", .pid = 400, .tree = 400, .state = SERVICE_RUNNING, .live = 1 };
    services[1] = (struct service){ .name = "bus", .state = SERVICE_RUNNING, .live = 0 };

    update_key(500, SSH_PARENT "/daemon", key, sizeof key);
    CHECK(!strcmp(key, "/svc-net")); /* the listener: its parent is the service */
    update_key(501, SSH_SESSIONS "/s1", key, sizeof key);
    CHECK(!strcmp(key, SSH_SESSIONS));
    update_key(1, "/", key, sizeof key);
    CHECK(!key[0]);
    update_key(700, "/", key, sizeof key);
    CHECK(!key[0]);
    update_key(702, "/p3/x", key, sizeof key);
    CHECK(!strcmp(key, "/p3"));
    update_key(703, "/app_foo", key, sizeof key);
    CHECK(!strcmp(key, "/app_foo"));
    update_key(704, COMPUTE_PARENT "/env-a/inner", key, sizeof key);
    CHECK(!strcmp(key, COMPUTE_PARENT "/env-a"));
    update_key(500, COMPUTE_PARENT "/podman", key, sizeof key); /* not walked to a service either */
    CHECK(!strcmp(key, COMPUTE_PARENT "/podman"));
    update_key(705, "/svc-bus", key, sizeof key);
    CHECK(!strcmp(key, "/svc-bus"));
    update_key(706, "/elsewhere/x", key, sizeof key);
    CHECK(!strcmp(key, "/elsewhere"));

    frames_setup();
    services[0].pid = services[0].tree = child;
    snprintf(update_apply, sizeof update_apply, "all");
    memset(&upd, 0, sizeof upd);
    upd.state = UPDATE_IDLE;
    upd.jobs_running = upd.watch = -1;
    snprintf(upd.child_out, sizeof upd.child_out,
             "kernel 0 0 6.1 6.1\ninit 0 0\nstale /svc-net /usr/lib/libssl.so.3\nstale /p1 /usr/bin/term\n"
             "stale /app_firefox /usr/lib/x\nstale " SSH_SESSIONS " /usr/bin/sshd-session\n"
             "stale " COMPUTE_PARENT "/env-a /usr/bin/x\nstale " COMPUTE_PARENT "/podman /usr/bin/catatonit\n"
             "stale " COMPUTE_PARENT "/service /usr/local/bin/locachy-compute\n"
             "stale /elsewhere /x\nend 7 0\n");
    update_scan_done(1, "status 0", base_monotonic_ms());
    CHECK(upd.state == UPDATE_SERVICES && !strcmp(upd.restarted, "net"));
    CHECK(services[0].state == SERVICE_RETIRING_WANTED && services[0].kill_at > 0);
    CHECK(upd.nprograms == 5 && !strcmp(upd.programs[4].name, "compute") && !strcmp(upd.programs[0].name, "term") && !strcmp(upd.programs[1].name, "firefox") &&
          !strcmp(upd.programs[2].name, "ssh") && !strcmp(upd.programs[3].name, "env-a"));
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);

    services[0].state = SERVICE_RUNNING;
    snprintf(upd.child_out, sizeof upd.child_out, "kernel 1 0 6.1 6.2\ninit 1 0\nstale /svc-bus /usr/bin/dbus-daemon\nend 1 0\n");
    update_scan_done(1, "status 0", base_monotonic_ms());
    CHECK(upd.state == UPDATE_WAITING_RESTART && !strcmp(upd.restart_why, "kernel") && !strcmp(upd.kernel, "6.1 6.2") &&
          !upd.restarted[0]);
    snprintf(upd.child_out, sizeof upd.child_out, "kernel 0 0 6.1 6.1\ninit 0 0\nstale /svc-bus /usr/bin/dbus-daemon\nend 1 0\n");
    update_scan_done(1, "status 0", base_monotonic_ms());
    CHECK(upd.state == UPDATE_WAITING_RESTART && !strcmp(upd.restart_why, "service:bus") && !upd.kernel[0]);
    snprintf(upd.child_out, sizeof upd.child_out, "kernel 0 0 6.1 6.1\ninit 1 0\nend 0 0\n");
    update_scan_done(1, "status 0", base_monotonic_ms());
    CHECK(upd.state == UPDATE_WAITING_INIT && !upd.error[0]);
    snprintf(upd.child_out, sizeof upd.child_out, "kernel -1 %d 6.1 -\ninit 0 0\nend -1 %d\n", ENOENT, EPERM);
    update_scan_done(1, "status 0", base_monotonic_ms());
    CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "the update check failed") && !strstr(upd.error, "kernel"));
    snprintf(upd.child_out, sizeof upd.child_out, "kernel 0 0 6.1 6.1\n");
    update_scan_done(0, "signal 9", base_monotonic_ms());
    CHECK(upd.state == UPDATE_FAILED && strstr(upd.error, "did not finish (signal 9)"));
    snprintf(update_apply, sizeof update_apply, "off");
    snprintf(upd.child_out, sizeof upd.child_out, "kernel 0 0 6.1 6.1\ninit 0 0\nstale /svc-net /x\nend 1 0\n");
    update_scan_done(1, "status 0", base_monotonic_ms());
    CHECK(upd.state == UPDATE_SERVICES && !upd.restarted[0] && services[0].state == SERVICE_RUNNING &&
          upd.nprograms == 1 && !strcmp(upd.programs[0].name, "net"));
    snprintf(update_apply, sizeof update_apply, "all");
    verdict(before, "scan: services restarted, programs and the compute service listed (Podman's helpers not), a helper mapped to its service by its parents, kernel and fixed services wait for a restart");
}

static void method_test(void)
{
    int before = failed;
    snprintf(kernel_swap, sizeof kernel_swap, "kexec");
    put(LOCACHY_BOOT_TARGET, "release=9.9.9-test\nuki=" LOCACHY_BOOT_TARGET "\ncmdline=root=LABEL=x quiet\nkexec=1\nkexec_reason=\n");
    update_method();
    CHECK(!upd.method_reason[0] && !strcmp(upd.uki, LOCACHY_BOOT_TARGET) && !strcmp(upd.cmdline, "root=LABEL=x quiet"));
    put(LOCACHY_BOOT_TARGET, "release=9.9.9-test\nuki=" LOCACHY_BOOT_TARGET "\nkexec=1\nkexec_reason=\n");
    update_method();
    CHECK(!strcmp(upd.method_reason, "the boot target has no kernel command line yet"));
    put(LOCACHY_BOOT_TARGET, "release=9.9.9-test\nuki=" LOCACHY_BOOT_TARGET "\ncmdline=quiet\nkexec=0\n"
                             "kexec_reason=the TPM unlock needs a firmware restart\n");
    update_method();
    CHECK(!strcmp(upd.method_reason, "the TPM unlock needs a firmware restart"));
    snprintf(kernel_swap, sizeof kernel_swap, "reboot");
    update_method();
    CHECK(!strcmp(upd.method_reason, "kernel_swap is reboot"));
    snprintf(kernel_swap, sizeof kernel_swap, "kexec");
    verdict(before, "method: kexec with the boot target's command line, else the firmware with the reason");
}

/* A system started from the previous image stays on it: neither the kernel nor process 1 goes over to the
 * installed one by itself, before another update. */
static void previous_test(void)
{
#define TARGET(name) "release=9.9.9-test\nuki=" LOCACHY_BOOT_TARGET "\ncmdline=quiet " name "\nkexec=1\nkexec_reason=\n"
    int before = failed;
    static const char *const scans[] = { "kernel 1 0 6.1 9.9.9-test\ninit 0 0\nend 0 0\n", "kernel 0 0 6.1 6.1\ninit 1 0\nend 0 0\n" };
    static const enum update_step steps[] = { UPDATE_WAITING_RESTART, UPDATE_WAITING_INIT };
    static const struct { const char *running, *target, *newer; int held, mark; } cases[] = {
        { "quiet locachy.image=a-1\n", TARGET("locachy.image=b-2"), TARGET("locachy.image=c-3"), 1, 0 }, /* went back */
        { "quiet locachy.image=b-2\n", TARGET("locachy.image=b-2"), TARGET("locachy.image=c-3"), 0, 1 }, /* the installed one */
        { "quiet\n", TARGET("locachy.image=b-2"), TARGET("locachy.image=c-3"), 1, 0 }, /* the last release's: no name */
        { "quiet\n", TARGET(""), TARGET("locachy.image=c-3"), 0, 0 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        unlink(KERNEL_SWAP_MARK);
        put(PROC_ROOT "/cmdline", cases[i].running);
        put(LOCACHY_BOOT_TARGET, cases[i].target);
        upd.state = UPDATE_IDLE;
        upd.error[0] = '\0';
        update_start();
        CHECK((upd.state == UPDATE_FAILED) == cases[i].held && (upd.error[0] != '\0') == cases[i].held);
        CHECK((access(KERNEL_SWAP_MARK, F_OK) == 0) == cases[i].mark);
        for (int newer = 0; newer < 2; newer++) {
            if (newer) put(LOCACHY_BOOT_TARGET, cases[i].newer);
            for (size_t k = 0; k < 2; k++) {
                snprintf(upd.child_out, sizeof upd.child_out, "%s", scans[k]);
                update_scan_done(1, "status 0", base_monotonic_ms());
                CHECK(upd.state == (cases[i].held && !newer ? UPDATE_FAILED : steps[k]));
            }
        }
    }
    /* What the last release's process 1 asks the new one: no when the installed image is older than this start. */
    put(PROC_ROOT "/cmdline", "quiet\n");
    put(LOCACHY_BOOT_TARGET, TARGET("locachy.image=b-2"));
    CHECK(check_reexec() == 0);
    struct timespec old[2] = { { .tv_sec = 1000 }, { .tv_sec = 1000 } };
    CHECK(utimensat(AT_FDCWD, LOCACHY_BOOT_TARGET, old, 0) == 0 && check_reexec() == 1);
    put(PROC_ROOT "/cmdline", "quiet locachy.image=a-1\n");
    CHECK(check_reexec() == 0); /* this release's decides for itself */
    unlink(PROC_ROOT "/cmdline");
    unlink(KERNEL_SWAP_MARK);
    upd.avoided[0] = upd.error[0] = '\0';
    upd.state = UPDATE_IDLE;
    verdict(before, "previous: a system started from another image than the installed one stays on it until the next update");
}

static void reload_test(void)
{
    int before = failed;
    memset(tasks, 0, sizeof tasks);
    struct frame *f = &tasks[2].f[0];
    tasks[2].depth = 1;
    *f = (struct frame){ .name = "extdisplay", .pid = 4242, .ctl = sv[0], .cgroup = CGROUP "/p2",
                         .holding = BASE_HOLD_LINK, .caps_owned = 1, .release_deadline = 1, .release_freeze = 1 };
    places[0].task = &tasks[2];
    locked = LOCK_RENDERED;
    const struct frame was_lock = locker, was_view = view_locker;
    struct frame_packet p = { .text = "reload", .len = sizeof "reload" - 1 };
    handoff_draining = 1;
    CHECK(control_send(sv[1], p.text, (size_t)p.len, NULL, 0) == 0);
    CHECK(message(f) == 1 && !f->release_deadline && !f->release_freeze && arrange_pending);
    handoff_draining = 0;
    CHECK(!f->caps_owned && f->holding == BASE_HOLD_BACKGROUND && !f->frozen && f->ctl == sv[0] && f->pid == 4242 &&
          !strcmp(f->cgroup, CGROUP "/p2") && places[0].task == &tasks[2] && locked == LOCK_RENDERED);
    CHECK(!memcmp(&locker, &was_lock, sizeof locker) && !memcmp(&view_locker, &was_view, sizeof view_locker));
    p = (struct frame_packet){ .text = "reloaded", .len = sizeof "reloaded" - 1 };
    upd.scan_due = upd.dirty = 0;
    dispatch(&home, &p, DISPATCH_NORMAL);
    CHECK(!upd.scan_due && !upd.dirty);
    dispatch(f, &p, DISPATCH_NORMAL);
    CHECK(upd.scan_due && upd.dirty);
    verdict(before, "reload: releases an in-flight handoff without replacing the frame or disturbing either lock; only a link frame can report reload");
}

/* Run before any other call to control_fd(), which caches its inherited fd. */
static void deferred_screen_test(void)
{
    int before = failed;
    const unsigned char font[4 + 256] = { 0x36, 0x04, 0, 1 }; /* bare PSF1 */
    int fontfd = open("font.psf", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(fontfd >= 0 && write(fontfd, font, sizeof font) == (ssize_t)sizeof font);
    base_close(fontfd);
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel) < 0) { CHECK(0); return; }
    char ctl[16];
    snprintf(ctl, sizeof ctl, "%d", channel[0]);
    CHECK(setenv("LOCACHY_CONTROL", ctl, 1) == 0 && setenv("LOCACHY_BACKEND", "direct", 1) == 0);
    screen_direct_only();
    CHECK(screen_open_deferred("font.psf") && control_fd() == channel[0] && screen_output_count() == 0);
    enum { W = 320, H = 120, SIZE = VIEW_SCREEN_PIXELS + W * H * 4 };
    const struct view_screen_header head = { .magic = VIEW_SCREEN_MAGIC, .width = W, .height = H, .stride = W * 4 };
    int fds[] = { base_memfd_sealed("deferred-view", SIZE, NULL), eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC) };
    char packet[64];
    ssize_t len = base_packet_pack(packet, sizeof packet, (const char *const[]){ "take-view", "320", "120", "1000", "VIEW", NULL });
    if (fds[0] >= 0 && fds[1] >= 0 && len > 0 && pwrite(fds[0], &head, sizeof head, 0) == (ssize_t)sizeof head &&
        control_send(channel[1], packet, (size_t)len, fds, 2) == 0) {
        CHECK(key_poll_timeout(-1, 0) == K_SHOWN && screen_output_count() == 1);
        screen_fill_px(W / 2, H / 2, 1, 1, 0x135792);
        screen_flush();
        uint32_t pixel = 0;
        eventfd_t event;
        CHECK(eventfd_read(fds[1], &event) == 0 && pread(fds[0], &pixel, sizeof pixel,
              VIEW_SCREEN_PIXELS + (H / 2 * W + W / 2) * 4) == (ssize_t)sizeof pixel && (pixel & 0xffffff) == 0x135792);
    } else CHECK(0);
    screen_release();
    base_close(fds[0]);
    base_close(fds[1]);
    close(channel[0]);
    close(channel[1]);
    unsetenv("LOCACHY_BACKEND");
    verdict(before, "screen: deferred open returns without an output; take through the key loop yields K_SHOWN and a working framebuffer");
}

static void same_file_test(void)
{
    int before = failed;
    put("same-a", "abc");
    put("same-b", "abc");
    put("same-c", "abd");
    put("same-d", "abcd");
    CHECK(base_files_equal("same-a", "same-b") == 1 && base_files_equal("same-a", "same-a") == 1);
    CHECK(base_files_equal("same-a", "same-c") == 0 && base_files_equal("same-a", "same-d") == 0);
    CHECK(base_files_equal("same-a", "same-missing") == -1 && errno == ENOENT);
    verdict(before, "same file: process 1's program compared with the installed one by content");
}

int main(int argc, char **argv)
{
    char cwd[sizeof state_path - 16];
    if (argc != 2 || mkdir(argv[1], 0700) != 0 || chdir(argv[1]) != 0 || !getcwd(cwd, sizeof cwd)) {
        printf("FAIL init-reexec: give a new scratch directory (%s)\n", argc == 2 ? strerror(errno) : "none given");
        return 1;
    }
    snprintf(state_path, sizeof state_path, "%s/update-state", cwd);
    snprintf(mark_path, sizeof mark_path, "%s/kernel-swap", cwd);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0 || pipe2(kb, O_CLOEXEC) < 0 ||
        (pt = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 0 || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pw) < 0) {
        printf("FAIL init-reexec: descriptors: %s\n", strerror(errno));
        return 1;
    }
    sigemptyset(&handled);
    deferred_screen_test();
    record_test();
    view_record_test();
    refusal_test();
    reaped_output_test();
    check_test();
    state_file_test();
    blockers_test();
    home_test();
    scan_test();
    method_test();
    previous_test();
    reload_test();
    same_file_test();
    return failed;
}
