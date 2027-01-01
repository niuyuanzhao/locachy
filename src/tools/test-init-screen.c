/* Direct-screen hotplug handover, switching between home and tasks (a
 * swipe), several screens each showing its own program (MON-03), the
 * shared display held for another computer (display-hold), and this computer
 * shown there on a screen of its own (view-screen), without DRM,
 * physical inputs, or PID 1. Socketpairs carry the control
 * messages, the release acknowledgements answered at once; screen and input
 * operations are doubles recording their ordering and their leases. Frozen
 * frames write their cgroup files in a scratch directory only
 * (test-init-screen DIR). The screen, keyboard, pointer and control socket
 * stand-ins and process 1's log (say, read back) take test_ names, so the
 * base library linked beside them keeps its own; messages are received and
 * split by the library's control_recv and control_fields. */
/* start()'s cgroups (the lock started in the grace tests): in the scratch
 * directory the test runs in, never under /sys/fs/cgroup. */
#define CGROUP "."
#define DESKTOP_RUNTIME "init-fixtures/runtime"
#define X11_TMP "init-fixtures/x11-tmp"
#define KEEP_AWAKE_STATE_FILE "init-fixtures/keep-awake"
#define say test_say
#define screen_fill test_screen_fill
#define screen_text test_screen_text
#define screen_cols test_screen_cols
#define screen_rows test_screen_rows
#define screen_flush test_screen_flush
#define screen_show test_screen_show
#define screen_changed test_screen_changed
#define screen_refresh test_screen_refresh
#define screen_idle_power test_screen_idle_power
#define screen_places test_screen_places
#define screen_lend_outputs test_screen_lend_outputs
#define screen_take_back test_screen_take_back
#define screen_drop_master test_screen_drop_master
#define keys_lend test_keys_lend
#define keys_take_back test_keys_take_back
#define keys_leds test_keys_leds
#define keys_modifiers test_keys_modifiers
#define keys_locks test_keys_locks
#define keys_set_locks test_keys_set_locks
#define keys_caps_owner test_keys_caps_owner
#define keys_set_caps test_keys_set_caps
#define pointer_lend test_pointer_lend
#define pointer_take_back test_pointer_take_back
#define control_send test_control_send
#define control_send_fields test_control_send_fields
#define base_brightness_key test_base_brightness_key
#define base_audio_key test_base_audio_key
#define input_match_fd test_input_match_fd
#define base_native_find test_base_native_find
#define main init_main
#include "../init/init.c"
#undef main
#undef base_native_find
#include <assert.h>
#include <stdarg.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/stat.h>

static int refreshed, lends, returns, releases, available = 1, send_fail, kbd_count, ndev;
static int restore_result; /* screen_take_back: 0, or -1: master is not free */
static int show_result;    /* screen_show: 0, or -1: a screen took no mode */
static const char *news;   /* screen_changed: what differs, or NULL */
static int looks;
static char order[128], log_[8192], dir[200];
static int peer[256];
static struct screen_output outs[4];
static int nouts;
static uint32_t lessee_of[4], next_lessee = 40;

static void step(char c) { size_t n = strlen(order); if (n + 1 < sizeof order) { order[n] = c; order[n + 1] = 0; } }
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
/* The one program holding a live link (extdisplay's base_session_hold), by
 * its cgroup; none for NULL. */
static const char *holding;
int apps_session_holding(const char *cgroup) { return holding && cgroup && strcmp(cgroup, holding) == 0; }
void apps_sessions_revoke(const char *cgroup) { (void)cgroup; }
void apps_sessions_locked(int locked) { (void)locked; }
int apps_sleep_inhibited(void) { return 0; }
int apps_stop_program(const char *program) { (void)program; return 0; }
int apps_reap(pid_t pid, int status) { (void)pid; (void)status; return 0; }
static const char *app_rows = ""; /* what apps_list gives: home's rows */
void apps_list(char *buf, size_t size) { if (size) snprintf(buf, size, "%s", app_rows); }

static const char *who(int fd)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int at = 0, n = 0;
    for (struct frame *f; (f = frame_next(&at));) all[n++] = f;
    for (int k = 0; k < n; k++) {
        if (all[k]->ctl == fd) return all[k]->name;
    }
    return "?";
}

static void note(int fd, const char *text)
{
    size_t n = strlen(log_);
    snprintf(log_ + n, sizeof log_ - n, "%s:%s\n", who(fd), text);
}

static char drawn_text[1024];
void screen_fill(int col, int row, int ncols, int nrows, uint32_t rgb)
{ (void)col; (void)row; (void)ncols; (void)nrows; (void)rgb; }
void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    (void)col; (void)row; (void)fg; (void)bg;
    size_t n = strlen(drawn_text);
    if (s && n < sizeof drawn_text - 1) snprintf(drawn_text + n, sizeof drawn_text - n, "%s\n", s);
}
int screen_cols(void) { return 170; }
int screen_rows(void) { return 48; }
void screen_flush(void) {}
int screen_show(void) { step('S'); return show_result; }
const char *screen_changed(void) { looks++; return news; }
int screen_refresh(void) { refreshed++; step('R'); return available; }
static int power_offs, power_ons, power_fail;
int screen_idle_power(int on)
{
    if (on) power_ons++;
    else power_offs++;
    return !on && power_fail ? -1 : 0;
}
int screen_places(struct screen_output *out, int max)
{
    if (available <= 0) return 0;
    int n = nouts < max ? nouts : max;
    memcpy(out, outs, sizeof *out * (size_t)n);
    return n;
}
/* A lease of the outputs named (all of them for NULL) not lent already. */
static int lease(const char *const *names, int n, uint32_t *lessee)
{
    uint32_t id = next_lessee++;
    int count = 0;
    for (int i = 0; i < nouts; i++) {
        int wanted = names == NULL;
        for (int k = 0; k < n; k++) wanted |= strcmp(names[k], outs[i].name) == 0;
        if (!wanted || lessee_of[i]) continue;
        lessee_of[i] = id;
        count++;
    }
    if (count == 0 && !(names == NULL && nouts == 0)) return -1;
    lends++;
    step('L');
    *lessee = id;
    return open("/dev/null", O_RDONLY);
}
int screen_lend_outputs(const char *const *names, int n, uint32_t *lessee)
{
    *lessee = 0;
    return available <= 0 ? -1 : lease(names, n, lessee);
}
int screen_take_back(uint32_t lessee)
{
    returns++;
    step('B');
    for (int i = 0; i < 4; i++) {
        if (lessee_of[i] == lessee) lessee_of[i] = 0;
    }
    return restore_result;
}
int screen_drop_master(uint32_t lessee)
{
    for (int i = 0; i < 4; i++) {
        if (lessee_of[i] == lessee) lessee_of[i] = 0;
    }
    return 0;
}
/* kbd_count keyboards: files of their own, as the pointer devices below. */
int keys_lend(int *fds, int max)
{
    int n = 0;
    for (; n < kbd_count && n < max; n++) {
        char path[300];
        snprintf(path, sizeof path, "%s/kbd%d", dir, n);
        fds[n] = open(path, O_RDONLY | O_CREAT, 0600);
    }
    return n;
}
/* The keyboard and the pointer device that are the viewer's: "kbd1", "event2". */
static const char *viewer_files[2];
int input_match_fd(const struct input_match_list *list, int fd)
{
    static const struct input_id id = BASE_VIEW_INPUT_ID;
    if (list->count != 1 || list->rules[0].vendor != id.vendor || list->rules[0].product != id.product) return 0;
    for (int i = 0; i < 2; i++) {
        char path[300];
        struct stat a, b;
        snprintf(path, sizeof path, "%s/%s", dir, viewer_files[i] ? viewer_files[i] : "none");
        if (fstat(fd, &a) == 0 && stat(path, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino) return 1;
    }
    return 0;
}
/* The gaming session's program, whatever this build's catalog has. */
const struct base_native_program *base_native_find(const char *program); /* the library's */
const struct base_native_program *test_base_native_find(const char *program)
{
    static const struct base_native_program session = {
        .program = "gaming-session", .title = "Gaming", .binary = "/usr/local/lib/locachy/gaming-session",
        .argument = "--window", .single = 1, .flags = BASE_NATIVE_DIRECT_ONLY | BASE_NATIVE_SEAT,
    };
    return program && !strcmp(program, session.program) ? &session : base_native_find(program);
}
void keys_take_back(const int *fds, int n)
{
    for (int i = 0; i < n; i++) close(fds[i]);
    step('K');
}
void keys_leds(int on) { (void)on; }
static int test_mods, test_caps_owner, test_caps_val = -1, test_caps_calls;
int keys_modifiers(void) { return test_mods; }
int keys_locks(void) { return test_caps_val > 0 ? KEYS_LOCK_CAPS : 0; }
void keys_set_locks(int locks) { (void)locks; }
void keys_caps_owner(int on) { test_caps_owner = !!on; }
void keys_set_caps(int on) { test_caps_val = !!on; test_caps_calls++; }
static int test_bri_calls, test_bri_last, test_audio_calls, test_audio_last;
int test_base_brightness_key(int action_key, char *toast, size_t size)
{
    (void)toast; (void)size;
    test_bri_calls++;
    test_bri_last = action_key;
    return 0;
}
int test_base_audio_key(int action_key, char *toast, size_t size)
{
    (void)toast; (void)size;
    test_audio_calls++;
    test_audio_last = action_key;
    return 0;
}
/* ndev pointer devices: files of their own in the scratch directory, as
 * distinct inodes as event nodes are. */
int *pointer_lend(size_t *count, char paths[][POINTER_PATH], size_t max)
{
    int *fds = calloc((size_t)ndev + 1, sizeof *fds);
    *count = 0;
    for (int i = 0; i < ndev && (size_t)i < max; i++) {
        char path[300];
        snprintf(path, sizeof path, "%s/event%d", dir, i);
        fds[i] = open(path, O_RDONLY | O_CREAT, 0600);
        snprintf(paths[i], POINTER_PATH, "/dev/input/event%d", i);
        (*count)++;
    }
    return fds;
}
void pointer_take_back(int *fds, size_t n)
{
    for (size_t i = 0; i < n; i++) close(fds[i]);
    free(fds);
    step('P');
}
int control_send_fields(int fd, const char *const *fields)
{
    char text[512] = "";
    for (int i = 0; fields[i]; i++) {
        size_t n = strlen(text);
        snprintf(text + n, sizeof text - n, "%s%s", i ? " " : "", fields[i]);
    }
    note(fd, text);
    return 0;
}
static int silent_release, input_fail;
int control_send(int fd, const char *msg, size_t size, const int *fds, int n)
{
    if (strcmp(msg, "take-view") == 0) { /* its fields are noted */
        char text[128];
        size_t len = 0;
        assert(n >= 2 && size < sizeof text && fds[0] == view.memfd && fds[1] == view.event);
        for (; len < size; len++) text[len] = msg[len] ? msg[len] : ' ';
        snprintf(text + len, sizeof text - len, " fds %d", n);
        step('V');
        note(fd, text);
        return 0;
    }
    if (strcmp(msg, "release") == 0) {
        releases++;
        step('r');
        if (!silent_release) {
            if (peer[fd] > 0) assert(send(peer[fd], "released", 8, 0) == 8);
            else {
                assert(send(fd, "release", 7, 0) == 7);
                struct pollfd w = { .fd = fd, .events = POLLIN };
                assert(poll(&w, 1, 2000) == 1);
            }
        }
        return 0;
    }
    if (strcmp(msg, "take") == 0) {
        assert(n >= 1 && fds[0] >= 0);
        step('T');
        if (send_fail) return -1;
    }
    if (strcmp(msg, "input") == 0) {
        assert(n == 0);
        if (input_fail) { errno = EAGAIN; return -1; }
        step('I');
    }
    char text[64];
    snprintf(text, sizeof text, "%s %d", msg, n);
    note(fd, text);
    return 0;
}
/* Containers: none here (message's app requests are not sent). */
static int app_action_result = -1;
static char app_action_last[128];
int apps_request(const char *action, const char *name, const char *target, char *why, size_t size)
{
    if (target) { if (size) why[0] = 0; return -1; }
    snprintf(app_action_last, sizeof app_action_last, "%s %s", action, name);
    snprintf(why, size, "%s", app_action_result == 0 ? "accepted" : "none");
    return app_action_result;
}
static int app_display, app_watch_changes, app_watch_opens, app_watch_fail;
static int seat_window_runs, seat_window_opens, seat_window_refused, seat_window_status;
int apps_window_runs(unsigned flags) { assert(flags == BASE_NATIVE_SEAT); return seat_window_runs; }
int apps_seat_window_status(const char *program)
{
    assert(!strcmp(program, "gaming-session"));
    return seat_window_status;
}
int apps_window_open(const char *program, const char *target, char *why, size_t size)
{
    snprintf(why, size, "none");
    if (strcmp(program, "gaming-session") || seat_window_refused) return -1;
    assert(!*target);
    seat_window_opens++;
    seat_window_runs = 1;
    app_display = APPS_DISPLAY_ACTIVE;
    return 0;
}
void apps_display_ready(void) {}
void apps_tick(void) {}
int apps_display_watch_open(void)
{
    app_watch_opens++;
    if (app_watch_fail) { errno = EIO; return -1; }
    return eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}
int apps_display_watch_drain(int fd)
{
    assert(fd == desktop_watch && fd >= 0);
    eventfd_t value;
    int changes = app_watch_changes;
    app_watch_changes = 0;
    return eventfd_read(fd, &value) == 0 || changes;
}
int apps_display_state(void) { return app_display; }
static int seat_suspend_calls, seat_suspend_last = -99, seat_suspend_pending, seat_suspend_resumes;
int apps_seat_suspend(int suspend)
{
    seat_suspend_calls++;
    seat_suspend_last = suspend;
    if (suspend == 0 && seat_suspend_resumes) {
        app_display = APPS_DISPLAY_ACTIVE;
        seat_suspend_resumes = 0;
    }
    return suspend > 0 ? seat_suspend_pending : 0;
}

/* A frame with its own control socket and a scratch cgroup whose freezing
 * is done at once. */
static void frame(struct frame *f, const char *name)
{
    static int made;
    int pair[2];
    char path[256];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0 && pair[0] < 256);
    memset(f, 0, sizeof *f);
    f->ctl = pair[0];
    peer[pair[0]] = pair[1];
    f->pid = 1000;
    snprintf(f->name, sizeof f->name, "%s", name);
    assert(snprintf(f->cgroup, sizeof f->cgroup, "%s/c%d", dir, made++) < (int)sizeof f->cgroup);
    assert(mkdir(f->cgroup, 0700) == 0);
    snprintf(path, sizeof path, "%s/cgroup.kill", f->cgroup);
    FILE *kill_file = fopen(path, "w");
    assert(kill_file && fputc('0', kill_file) == '0' && fclose(kill_file) == 0);
    /* A cgroup v2 directory always has cgroup.freeze; freeze() reports a failed write. */
    snprintf(path, sizeof path, "%s/cgroup.freeze", f->cgroup);
    FILE *freeze_file = fopen(path, "w");
    assert(freeze_file && fputc('0', freeze_file) == '0' && fclose(freeze_file) == 0);
    snprintf(path, sizeof path, "%s/cgroup.events", f->cgroup);
    FILE *events = fopen(path, "w");
    assert(events && fputs("populated 1\nfrozen 1\n", events) >= 0 && fclose(events) == 0);
}

/* A running task in slot i, frozen as one waiting. */
static struct frame *task(int i, const char *key)
{
    frame(&tasks[i].f[0], key);
    tasks[i].depth = 1;
    tasks[i].f[0].frozen = 1;
    snprintf(tasks[i].key, sizeof tasks[i].key, "%s", key);
    return &tasks[i].f[0];
}

static void output(const char *name, int x, int y, int w, int h, int internal)
{
    struct screen_output *o = &outs[nouts++];
    memset(o, 0, sizeof *o);
    snprintf(o->name, sizeof o->name, "%s", name);
    o->x = x; o->y = y; o->width = w; o->height = h; o->internal = internal;
}

/* Nothing running but home, with the screens and devices given. */
static void reset(int screens, int keyboards, int devices)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int at = 0, n = 0;
    for (struct frame *f; (f = frame_next(&at));) all[n++] = f;
    for (int k = 0; k < n; k++) {
        if (all[k]->pid) close(all[k]->ctl);
    }
    if (desktop_watch >= 0) close(desktop_watch);
    for (int i = 0; i < POWER_CLIENTS; i++) {
        if (power_fds[i] >= 0) close(power_fds[i]);
        power_fds[i] = -1;
    }
    power_subscribed = display_holds = holds_ready = view_holds = holds_alone = view_active = 0;
    view_last.task = NULL;
    base_close(view.memfd);
    base_close(view.event);
    view = (struct view_screen){ .client = -1, .memfd = -1, .event = -1 };
    viewer_files[0] = viewer_files[1] = NULL;
    seat_window_runs = seat_window_opens = seat_window_refused = seat_window_status = 0;
    pending_seat_window = NULL;
    pending_seat_view = -1;
    memset(tasks, 0, sizeof tasks);
    memset(&home, 0, sizeof home);
    memset(&locker, 0, sizeof locker);
    memset(places, 0, sizeof places);
    memset(lessee_of, 0, sizeof lessee_of);
    nplaces = focus_place = hover_place = 0;
    display_front = NULL;
    desktop_watch = -1;
    display_sync_due = 0;
    app_display = APPS_DISPLAY_STOPPED;
    seat_suspend_calls = 0;
    seat_suspend_last = -99;
    seat_suspend_pending = 0;
    seat_suspend_resumes = 0;
    pending_seat_argc = 0;
    pending_seat_flags = 0;
    app_watch_changes = app_watch_opens = app_watch_fail = 0;
    locked = 0;
    blank_after = 0;
    blank_state = BLANK_LIT;
    power_offs = power_ons = power_fail = 0;
    home_waits[0] = 0;
    arrange_pending = HANDOFF_NONE;
    handoff_deadline = -1;
    nouts = 0;
    if (screens > 0) output("eDP-1", 0, 0, 1366, 768, 1);
    if (screens > 1) output("HDMI-A-1", 1366, 0, 1920, 1080, 0);
    if (screens > 2) output("DP-1", 3286, 0, 2560, 1440, 0);
    kbd_count = keyboards;
    ndev = devices;
    available = 1;
    send_fail = restore_result = show_result = 0;
    news = NULL;
    display_pending = display_event = 0;
    display_look_after = 0;
    display_refresh_at = display_retry_until = -1;
    frame(&home, "home");
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    order[0] = log_[0] = 0;
}

static struct frame *desktop_fixture(int slot);

static void hotplug(void)
{
    reset(1, 0, 0);
    assert(home.screens == 1);
    display_pending = 1; display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && home.screens == 1 && !home.frozen);
    assert(strcmp(order, "rKPBRLT") == 0);
    assert(!display_pending && display_refresh_at < 0);
    assert(strstr(log_, "home:screens eDP-1 0 0 1366 768\n"));
    puts("PASS direct hotplug returns inputs/lease, rescans, relends the same unfrozen program");

    frame(&tasks[3].f[0], "display");
    tasks[3].depth = 1;
    tasks[3].f[0].shared_display = 1;
    tasks[3].f[0].screens = 1;
    display_front = &tasks[3];
    int before = refreshed;
    display_pending = 1; display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 0 && refreshed == before);
    assert(display_pending && display_refresh_at < 0);
    tasks[3].f[0].screens = 0;
    display_front = NULL;
    tasks[3].depth = 0;
    puts("PASS compositor-owned DRM is left alone; topology remains pending");

    available = 0;
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && home.screens == 0 && !home.frozen && display_pending);
    available = 1;
    display_changed("test", 0); display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && home.screens == 1 && !display_pending);
    puts("PASS disconnect keeps the program, and reconnect retries even with the same topology IDs");

    release_screen(&home, 0, base_monotonic_ms());
    available = -1;
    display_changed("test", 0); display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && display_pending && display_refresh_at > base_monotonic_ms());
    available = 1; display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && home.screens == 1 && !display_pending);
    puts("PASS temporary master ownership failure schedules a bounded retry");

    release_screen(&home, 0, base_monotonic_ms());
    send_fail = 1; kbd_count = 1;
    before = returns;
    assert(lend(&home, 1) == -1 && home.screens == 0 && home.lessee == 0 && home.nkbd == 0);
    assert(returns == before + 1 && lessee_of[0] == 0);
    send_fail = 0;
    puts("PASS failed take packet revokes the lease and input copies");
}

/* A display event while labwc is master: looked at when the screens come back. */
static void shared_hotplug(void)
{
    char path[256];
    reset(2, 1, 0);
    struct frame *display = task(2, "display");
    display->shared_display = 1;
    display_front = &tasks[2];
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(display->screens == 3 && home.screens == 0 && !display->frozen);
    int before = refreshed, looked = looks;
    nouts = 1; /* the external output disappears */
    display_changed("change@/devices/card0 HOTPLUG=1", 1);
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 0 && refreshed == before);
    assert(display_pending && looks == looked && display->screens == 3); /* another file is master: nothing to probe */
    go_home(-1);
    assert(refreshed == before + 1 && !display_pending);
    assert(display->pid == 1000 && tasks[2].depth == 1 && !display->frozen);
    snprintf(path, sizeof path, "%s/cgroup.kill", display->cgroup);
    FILE *f = fopen(path, "r");
    assert(f && fgetc(f) == '0');
    fclose(f);
    assert(home.screens == 1 && nplaces == 1 && home.nkbd == 1);
    assert(display_front == NULL && display->screens == 0);
    puts("PASS a hotplug under the compositor is looked at once it returns master, and keeps it and its clients alive");

    reset(2, 1, 0);
    display = task(2, "display");
    display->shared_display = 1;
    display_front = &tasks[2];
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    frame(&locker, "lock");
    locked = 1;
    nouts = 1;
    display_changed("change@/devices/card0 HOTPLUG=1", 1);
    order[0] = 0;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(!strcmp(order, "rKPBSRLT"));
    assert(locked && locker.screens == 1 && locker.nkbd == 1 && nplaces == 1);
    assert(display->screens == 0 && display->nkbd == 0 && display->pid == 1000);
    snprintf(path, sizeof path, "%s/cgroup.kill", display->cgroup);
    f = fopen(path, "r");
    assert(f && fgetc(f) == '0');
    fclose(f);
    puts("PASS a lock after hotplug gets the rescanned screen and keyboard without terminating the released compositor");

    reset(1, 1, 0);
    display = task(2, "display");
    display->shared_display = 1;
    display_front = &tasks[2];
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    nouts = 0;
    available = 0;
    display_changed("change@/devices/card0 HOTPLUG=1", 1);
    go_home(-1);
    assert(display->pid == 1000 && tasks[2].depth == 1 && display->screens == 0);
    assert(home.pid == 1000 && home.screens == 0 && display_pending);
    snprintf(path, sizeof path, "%s/cgroup.kill", display->cgroup);
    f = fopen(path, "r");
    assert(f && fgetc(f) == '0');
    fclose(f);
    available = 1;
    output("HDMI-A-1", 0, 0, 1920, 1080, 0);
    display_changed("test", 0);
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && home.screens == 1 && home.nkbd == 1);
    assert(display->pid == 1000 && tasks[2].depth == 1);
    puts("PASS losing every output preserves the shared display until reconnection restores home input and scanout");

    /* Ownership failure is different: background DRM must never remain
     * accessible when home or the lock is being given the screen. */
    reset(1, 0, 0);
    display = task(2, "display");
    display->shared_display = 1;
    display_front = &tasks[2];
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    restore_result = -1;
    go_home(-1);
    snprintf(path, sizeof path, "%s/cgroup.kill", display->cgroup);
    assert(access(path, F_OK) == 0);
    f = fopen(path, "r");
    assert(f && fgetc(f) == '1');
    fclose(f);
    restore_result = 0;
    puts("PASS failure to reclaim DRM ownership still ends the compositor before another program receives the screen");
}

/* Whose picture is on the screens: 'S' in order is process 1's own page. */
static void pictures(void)
{
    char *argv[] = { "term", NULL };
    reset(1, 1, 1);
    struct frame *term = task(0, "term");
    assert(do_open(-1, argv) == 0 && term->screens == 1 && home.frozen);
    go_home(0);
    assert(do_open(-1, argv) == 0 && term->screens == 1);
    assert(!strcmp(order, "rKPBLT" "rKPBLT" "rKPBLT"));
    order[0] = 0;
    gone(term);
    assert(home.screens == 1 && !strcmp(order, "KPBLT"));
    puts("PASS between two programs, and after one that ends, process 1 shows nothing of its own");

    order[0] = drawn_text[0] = 0;
    reclaim(&home);
    close(home.ctl);
    home.ctl = -1;
    home.pid = 0;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(!strcmp(order, "KPBS") && !strcmp(drawn_text, "LOCachy: starting\n"));
    puts("PASS a screen no program gets shows process 1's page, and what it waits for");

    /* Locking: before the lock gets it, and before a second program has given its screen back. */
    reset(2, 1, 0);
    term = task(0, "term");
    assert(do_open(1, argv) == 0 && home.screens == 1 && term->screens == 2);
    frame(&locker, "lock");
    locked = LOCK_STARTING;
    order[0] = drawn_text[0] = 0;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(!strcmp(order, "rKPBSrKPBSLT") && locker.screens == 3);
    assert(!strcmp(drawn_text, "LOCachy: locked\nLOCachy: locked\n"));
    order[0] = drawn_text[0] = 0;
    locker.reaped = 1;
    locker.status = 1 << 8;
    gone(&locker);
    assert(locked == LOCK_RETRY && !home.screens && !term->screens);
    assert(!strcmp(order, "KPBS") && !strcmp(drawn_text, "LOCachy: locked\n"));
    puts("PASS locking covers each screen with process 1's page as it comes back; so does a lock that ends without unlocking");

    silent_release = 1;
    locked = LOCK_UNLOCKED;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(home.screens == 1 && term->screens == 2);
    frame(&locker, "lock");
    locked = LOCK_STARTING;
    order[0] = 0;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(!strcmp(order, "rr") && handoff_deadline >= 0);
    handoff_step(handoff_deadline, HANDOFF_NONE);
    assert(!strcmp(order, "rrKPBSKPBSLT") && locker.screens == 3);
    silent_release = 0;
    order[0] = 0;
    reclaim(&locker);
    close(locker.ctl);
    locker.ctl = -1;
    locker.pid = 0;
    unlock();
    assert(!strchr(order, 'S') && home.screens == 1 && term->screens == 2);
    puts("PASS a program that does not answer is cut off at the deadline and covered before the lock starts; unlocking shows no page");

    /* locachy-seat for one program: its compositor is DRM master and could read the screen. */
    reset(1, 0, 0);
    struct frame *game = task(0, "locachy-seat game");
    game->seat = 1;
    display_front = &tasks[0];
    order[0] = drawn_text[0] = 0;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(!strcmp(order, "rKPBSLT") && !strcmp(drawn_text, "LOCachy: starting\n"));
    puts("PASS an exclusive compositor gets the screen with process 1's page on it, not the last program's picture");

    reset(1, 0, 0);
    show_result = -1;
    restart_asked = PROMPT_RESTART;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(display_pending && !display_event && display_refresh_at >= 0);
    restart_asked = PROMPT_NONE;
    puts("PASS a screen that takes no mode for the page is set up again");
}

/* Display events: only a change of the outputs takes the screen and the keyboard. */
static void events(void)
{
    static const char other[] = "add@/devices/gpu/drm/card1", own[] = "change@/devices/card0 HOTPLUG=1 CONNECTOR=95";
    reset(1, 1, 1);
    int before = refreshed, looked = looks, keys = home.nkbd;
    said[0] = 0;
    display_changed(other, 1);
    assert(display_pending && display_refresh_at > base_monotonic_ms());
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 0);
    assert(!order[0] && !log_[0] && home.screens == 1 && home.nkbd == keys && keys == 1);
    assert(looks == looked + 1 && refreshed == before && !display_pending && !display_dirty);
    assert(!strcmp(said, "init: outputs: add@/devices/gpu/drm/card1: the outputs are the same\n"));
    puts("PASS an event of a second card without a screen, or one that changes nothing, takes neither screen nor keyboard");

    display_changed(own, 1);
    assert(display_refresh_at == display_look_after && display_look_after > base_monotonic_ms() + 900);
    display_look_after = 0;
    display_changed(own, 1);
    assert(display_refresh_at < base_monotonic_ms() + 101);
    puts("PASS an event right after a look, perhaps caused by it, is looked at a second later");

    news = "DP-3 came";
    said[0] = 0;
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && home.screens == 1 && home.nkbd == 1);
    assert(!strcmp(order, "rKPBRLT") && refreshed == before + 1 && !display_pending);
    assert(!strcmp(said, "init: outputs: change@/devices/card0 HOTPLUG=1 CONNECTOR=95: refreshed, 1 screen\n"));
    puts("PASS an event that changes the outputs refreshes them, and the log names it");

    said[0] = 0;
    news = NULL;
    for (int i = 0; i < 40; i++) {
        display_changed(own, 1);
        display_refresh_at = 0;
        handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    }
    int lines = 0;
    for (const char *p = said; (p = strchr(p, '\n')); p++) lines++;
    assert(lines <= 10);
    puts("PASS a stream of events writes ten lines a minute at most");

    /* A lease that cannot be made, or that a program can show nothing on: process 1's page, and the screen
     * for it again, every second for three seconds, then every five; the other program keeps its screen. */
    reset(2, 1, 0);
    char *argv[] = { "term", NULL };
    struct frame *term = task(0, "term");
    assert(do_open(1, argv) == 0 && home.screens == 1 && term->screens == 2);
    for (int cause = 0; cause < 2; cause++) {
        for (int time = 0; time < 4; time++) {
            order[0] = drawn_text[0] = 0;
            if (cause) {
                assert(send(peer[term->ctl], "take-failed", 11, 0) == 11);
                message(term);
            } else {
                send_fail = 1;
                reclaim(term);
                handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
                send_fail = 0;
            }
            assert(!term->screens && home.screens == 1 && !strcmp(drawn_text, "LOCachy: starting term\n"));
            assert(!strcmp(order, cause ? "KPBS" : "KPBLTKBS") && display_pending);
            double wait = display_refresh_at - base_monotonic_ms();
            assert(cause || time == 3 ? wait > 4000 && wait <= 5000 : wait > 0 && wait <= 1000);
            order[0] = 0;
            assert(handoff_step(display_refresh_at, HANDOFF_NONE) == 1);
            assert(term->screens == 2 && !strcmp(order, "LT") && !display_pending);
            if (time == 2) usleep(3100 * 1000);
        }
    }
    puts("PASS a program that could not get or use its screen gets it again, with process 1's page on it until then");
    term->screens = 0;
    tasks[0].depth = 0;
    places[1].task = NULL;
    reset(1, 1, 0);

    restart_asked = PROMPT_RESTART;
    display_changed("test", 0);
    display_refresh_at = 0;
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(!home.screens && !display_pending && display_refresh_at < 0);
    restart_asked = PROMPT_NONE;
    puts("PASS a refresh while no program is to have the screen is not repeated");
}

/* Super+Esc with the shared display in front: its own key once it is ready;
 * process 1's until then, or a compositor that hangs leaves no way home. */
static void starting_display_home(void)
{
    reset(1, 0, 0);
    struct frame *display = task(2, "display");
    display->shared_display = display->display_ready = 1;
    display_front = &tasks[2];
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    key_action_from(K_HOME, 0);
    assert(display_front == &tasks[2] && display->screens == 1);
    display->display_ready = 0;
    key_action_from(K_HOME, 0);
    assert(!display_front && home.screens == 1);
    puts("PASS Super+Esc goes home while the shared display is still starting; once ready the key is its own");
}

/* Swipes on one screen: home, a task in slot 0, a shared display in slot 2. */
static void switching(void)
{
    reset(1, 0, 0);
    struct frame *term = task(0, "term"), *display = task(2, "display");
    display->shared_display = 1;
    do_switch(0, 1);
    assert(places[0].task == &tasks[0] && term->screens == 1 && home.frozen && !term->frozen);
    do_switch(0, 1);
    assert(display_front == &tasks[2] && display->screens == 1 && term->frozen && display->stay_on_display);
    assert(!strstr(log_, "display:screens"));
    display_front->f[0].stay_on_display = 0;
    do_switch(0, 1);
    assert(display_front == NULL && places[0].task == NULL && home.screens == 1 && !home.frozen);
    assert(display->screens == 0 && !display->frozen); /* the shared display is only released */
    do_switch(0, -1);
    assert(display_front == &tasks[2] && display->screens == 1);
    do_switch(0, 0);
    assert(display_front == &tasks[2]);
    go_home(0);
    assert(display_front == NULL && home.screens == 1);
    tasks[0].depth = tasks[2].depth = 0;
    order[0] = 0;
    do_switch(0, 1); /* nothing running: home stays */
    assert(places[0].task == NULL && home.screens == 1 && !order[0]);
    puts("PASS swipes go round home and the running tasks; the one left is frozen");
}

/* Two screens: the built-in panel at the origin, an external one right of
 * it; home on both, then a task opened from home on the external one. */
static void several(void)
{
    reset(2, 1, 2);
    assert(nplaces == 2 && home.screens == 3 && lessee_of[0] == lessee_of[1] && lessee_of[0]);
    assert(home.nkbd == 1 && focus_place == 0 && hover_place == 0);
    struct frame *term = task(0, "term");
    char *argv[] = { "term", NULL };
    assert(do_open(place_find(PLACE_NAME, "HDMI-A-1"), argv) == 0);
    home_wait(argv);
    assert(places[1].task == &tasks[0] && places[0].task == NULL);
    assert(home.screens == 1 && term->screens == 2 && !home.frozen && !term->frozen);
    assert(lessee_of[0] && lessee_of[1] && lessee_of[0] != lessee_of[1]);
    assert(strstr(log_, "home:shown term\n") && !home_waits[0]);
    assert(strstr(log_, "term:screens eDP-1 0 0 1366 768 HDMI-A-1 1366 0 1920 1080\n"));
    assert(focus_place == 1 && term->nkbd == 1 && home.nkbd == 0);
    puts("PASS a task opened on one screen runs there beside home, which keeps the other and is told shown");

    home.pointer_wanted = term->pointer_wanted = 1; /* both asked: pointer? */
    log_[0] = 0;
    pointer_place();
    assert(home.npointer == 2 && term->npointer == 0 && hover_place == 0);
    pointer_crossed(&home, 1500, 100);
    assert(hover_place == 1 && term->npointer == 2 && home.npointer == 0);
    assert(strstr(log_, "home:pointer-left 0\n") && strstr(log_, "term:pointer-enter 1500 100\n"));
    log_[0] = 0;
    pointer_crossed(&term[0], 5000, 100); /* off every screen: it stays */
    assert(hover_place == 1 && term->npointer == 2 && strstr(log_, "term:pointer-enter 5000 100\n"));
    pointer_crossed(term, 100, 100);
    assert(hover_place == 0 && home.npointer == 2 && term->npointer == 0);
    puts("PASS the pointer's devices go to the program whose screen it moves onto, which is told where");

    log_[0] = 0;
    pressed(term, -1); /* no pointer devices of its own now: still its screen's press */
    assert(focus_place == 1 && term->nkbd == 1);
    pressed(&home, -1);
    assert(focus_place == 0 && home.nkbd == 1 && term->nkbd == 0 && strstr(log_, "term:keys 0\n"));
    pressed(&home, -1);
    assert(focus_place == 0 && home.nkbd == 1);
    puts("PASS the keyboard follows the screen last pressed on");

    go_home(1);
    assert(places[1].task == NULL && home.screens == 3 && term->frozen && term->screens == 0);
    assert(lessee_of[0] == lessee_of[1] && !strstr(log_, "home:back"));
    puts("PASS that screen going home freezes its task; home has both screens again");

    assert(do_open(1, argv) == 0);
    home_wait(argv);
    frame(&locker, "lock");
    locked = 1;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    assert(locker.screens == 3 && home.frozen && term->frozen && home.screens == 0 && term->screens == 0);
    assert(focused() == &locker && locker.nkbd == 1);
    reclaim(&locker); /* it exited 0 */
    close(locker.ctl);
    locker.ctl = -1;
    locker.pid = 0;
    unlock();
    assert(home.screens == 1 && term->screens == 2 && !home.frozen && !term->frozen);
    puts("PASS the lock has every screen; unlocking gives each screen back what it showed");

    nouts = 1; /* the external screen goes, its task on it */
    display_changed("test", 0); display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && nplaces == 1 && places[0].task == &tasks[0]);
    assert(term->screens == 1 && home.frozen && home.screens == 0 && focus_place == 0);
    nouts = 2;
    display_changed("test", 0); display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && nplaces == 2 && places[0].task == &tasks[0] && places[1].task == NULL);
    assert(term->screens == 1 && home.screens == 2 && !home.frozen);
    puts("PASS a task on a screen that goes moves to one that showed home; home takes the screen that comes");
}

/* One screen: home opens a task over it and waits, told back or ended. */
static void waiting(void)
{
    reset(1, 0, 0);
    struct frame *term = task(0, "term");
    char *argv[] = { "term", NULL };
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    assert(places[0].task == &tasks[0] && home.frozen && home.screens == 0 && strcmp(home_waits, "term") == 0);
    assert(!strstr(log_, "home:shown"));
    go_home(0);
    assert(strstr(log_, "home:back term\n") && home.screens == 1 && term->frozen && !home_waits[0]);
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    log_[0] = 0;
    gone(term); /* not a child of this test: its status is unknown, 255 */
    assert(tasks[0].depth == 0 && places[0].task == NULL && home.screens == 1 && !home.frozen);
    assert(strstr(log_, "home:ended term 255\n") && !home_waits[0]);
    puts("PASS home, left without a screen, waits for the task it opened: back, ended");
}

static void three(void)
{
    reset(3, 1, 2);
    assert(nplaces == 3 && home.screens == 7);
    const char *names[] = { "eDP-1", "HDMI-A-1", "DP-1" };
    const char *programs[] = { "packages", "settings", "term" };
    struct frame *opened[3];
    for (int i = 0; i < 3; i++) {
        opened[i] = task(i, programs[i]);
        char *argv[] = { (char *)programs[i], NULL };
        assert(do_open(place_find(PLACE_NAME, names[i]), argv) == 0);
        home_wait(argv);
        assert(opened[i]->screens == (1u << i) && !opened[i]->frozen);
        assert(places[i].task == &tasks[i] && focus_place == i && opened[i]->nkbd == 1);
        for (int k = 0; k < i; k++) {
            assert(opened[k]->screens == (1u << k) && !opened[k]->frozen && opened[k]->nkbd == 0);
            assert(lessee_of[k] && lessee_of[k] != lessee_of[i]);
        }
    }
    assert(home.screens == 0 && home.frozen);
    for (int i = 0; i < 3; i++) {
        go_home(i);
        assert(home.screens == (1u << (i + 1)) - 1 && opened[i]->frozen);
    }
    assert(home.screens == 7 && !home.frozen);
    puts("PASS three connectors independently launch tasks with leases 1/2/4 and return each screen to home");

    /* A direct program is one task: opening it on another output moves its
     * existing top, whether it was frozen or still shown somewhere else. */
    char *packages[] = { "packages", NULL };
    assert(do_open(place_find(PLACE_NAME, "HDMI-A-1"), packages) == 0);
    assert(places[1].task == &tasks[0] && opened[0]->screens == 2 && !opened[0]->frozen);
    assert(tasks[0].depth == 1 && strcmp(tasks[0].key, "packages") == 0);
    assert(do_open(place_find(PLACE_NAME, "DP-1"), packages) == 0);
    assert(places[1].task == NULL && places[2].task == &tasks[0] && opened[0]->screens == 4);
    assert(home.screens == 3 && focus_place == 2 && opened[0]->nkbd == 1);
    go_home(2);
    assert(opened[0]->frozen && home.screens == 7);
    assert(do_open(place_find(PLACE_NAME, "eDP-1"), packages) == 0);
    assert(places[0].task == &tasks[0] && opened[0]->screens == 1 && !opened[0]->frozen);
    assert(home.screens == 6 && focus_place == 0 && tasks[0].depth == 1);
    go_home(0);
    puts("PASS one existing packages task moves across all three outputs, frozen or already shown, without a new instance");
}

/* f tells process 1 the fields (NULL ended), which it reads at once
 * (message): home's open (base_open, as its file manager opens a document
 * in view), a press (pointer.c), a program's request for home. */
static void tell(struct frame *f, const char *const *fields)
{
    char msg[512];
    size_t len = 0;
    for (; *fields; fields++) {
        size_t n = strlen(*fields) + 1;
        assert(len + n <= sizeof msg);
        memcpy(msg + len, *fields, n);
        len += n;
    }
    assert(len > 0 && send(peer[f->ctl], msg, len - 1, 0) == (ssize_t)(len - 1));
    message(f);
}

/* Three screens, home on all of them. What home opens naming no screen
 * ("open": what its file manager opens in view, also for a program that
 * asked home to open something) goes on one screen, as a desktop opens a
 * window on one monitor: the one pressed on or asked from, not every screen
 * home shows. */
static void one_screen(void)
{
    reset(3, 1, 2);
    struct frame *a = task(0, "/usr/local/bin/view /home/u/a.pdf");
    struct frame *b = task(1, "/usr/local/bin/view /home/u/b.pdf");
    tell(&home,(const char *const[]){ "pointer-press", "DP-1", NULL }); /* on home's third screen */
    assert(focus_place == 2 && home.nkbd == 1);
    tell(&home, (const char *const[]){ "open", "/usr/local/bin/view", "/home/u/a.pdf", NULL });
    assert(places[2].task == &tasks[0] && places[0].task == NULL && places[1].task == NULL);
    assert(a->screens == 4 && !a->frozen && home.screens == 3 && !home.frozen);
    assert(strstr(log_, "home:shown /usr/local/bin/view /home/u/a.pdf\n") && !home_waits[0]);
    assert(focus_place == 2 && a->nkbd == 1 && home.nkbd == 0);
    puts("PASS home's open naming no screen: view on the one of home's three screens pressed on; home keeps two");

    /* view follows a link to another document (open_in_home): its screen
     * goes home, and home opens the document there. */
    tell(a, (const char *const[]){ "home", NULL });
    assert(places[2].task == NULL && a->frozen && home.screens == 7 && focus_place == 2);
    tell(&home, (const char *const[]){ "open", "/usr/local/bin/view", "/home/u/b.pdf", NULL });
    assert(places[2].task == &tasks[1] && b->screens == 4 && home.screens == 3 && a->frozen);
    puts("PASS what a program asks home to open goes on that program's screen, not on every screen");

    /* The pointer goes from view onto home's HDMI-A-1 and presses there. */
    home.pointer_wanted = b->pointer_wanted = 1; /* both asked since their take: pointer? */
    pointer_crossed(b, 1500, 100);
    assert(hover_place == 1);
    tell(&home, (const char *const[]){ "pointer-press", "HDMI-A-1", NULL });
    assert(focus_place == 1 && home.nkbd == 1 && b->nkbd == 0);
    tell(&home, (const char *const[]){ "open", "/usr/local/bin/view", "/home/u/a.pdf", NULL });
    assert(places[1].task == &tasks[0] && places[2].task == &tasks[1] && a->screens == 2 && !a->frozen);
    assert(home.screens == 1 && !home.frozen && focus_place == 1 && a->nkbd == 1);
    puts("PASS presses on home's screens move where its next open goes; each view keeps its own screen");

    /* The focused screen shows a program (home asked after the shared
     * display, which every screen showed): the built-in panel if home
     * shows it, else the first screen home shows. */
    reset(3, 1, 2);
    task(0, "term");
    task(1, "settings");
    task(2, "packages");
    assert(do_open(place_find(PLACE_NAME, "DP-1"), (char *[]){ "term", NULL }) == 0 && focus_place == 2);
    tell(&home, (const char *const[]){ "open", "settings", NULL });
    assert(places[0].task == &tasks[1] && places[1].task == NULL && places[2].task == &tasks[0]);
    assert(home.screens == 2 && focus_place == 0);
    tell(&home, (const char *const[]){ "open", "packages", NULL });
    assert(places[1].task == &tasks[2] && places[0].task == &tasks[1] && places[2].task == &tasks[0]);
    assert(home.screens == 0 && home.frozen && strcmp(home_waits, "packages") == 0);
    puts("PASS a focused screen home does not show: the built-in panel, else the first home shows; never all");
}

/* extdisplay open on the screen (waiting/lobby or linked): the idle lock waits;
 * if lock_after ran out meanwhile, it locks immediately (no grace) once
 * extdisplay exits or leaves the screen, whatever input came since. lock_argv
 * names no program here, so the lock is seen asked for by its log line. */
static void idle_link(void)
{
    char *lock_program = lock_argv[0];
    lock_argv[0] = "/nonexistent/lock";
    reset(1, 1, 0);
    struct frame *ext = task(0, "extdisplay");
    char *argv[] = { "extdisplay", NULL };
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    assert(places[0].task == &tasks[0] && !ext->frozen);
    /* Waiting/lobby state (not yet linked): idle lock is already deferred,
     * while live-link-only guards (held_in_front(0)) stay off so Super+Esc works. */
    lock_after = 2;
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    assert(!held_in_front(0) && held_in_front(1));
    assert(idle_tick(base_monotonic_ms()) == 0 && lock_due && !strstr(said, "not locking"));
    assert(idle_lock_at() < 0); /* nothing to wake up for while extdisplay stays open */
    input_seen(); /* the input path: due stays due */
    assert(lock_due && idle_tick(base_monotonic_ms()) == 0 && idle_lock_at() < 0);
    /* Exiting extdisplay from waiting/lobby locks immediately with zero grace. */
    gone(ext);
    assert(places[0].task == NULL && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));
    puts("PASS opening extdisplay defers idle lock even while waiting; exiting locks immediately if idle ran out");

    /* Live link -> disconnect back to lobby keeps idle lock deferred until exit;
     * same-pass expiry without prior idle_tick still latches on gone() and end_task(). */
    ext = task(0, "extdisplay");
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    holding = ext->cgroup;
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    assert(held_in_front(0) && held_in_front(1) && idle_tick(base_monotonic_ms()) == 0 && lock_due && !strstr(said, "not locking"));
    holding = NULL; /* disconnected back to lobby: extdisplay is still open */
    assert(!held_in_front(0) && held_in_front(1) && idle_lock_at() < 0);
    assert(idle_tick(base_monotonic_ms()) == 0 && lock_due && !strstr(said, "not locking"));
    go_home(0);
    assert(places[0].task == NULL && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));
    puts("PASS disconnecting back to the extdisplay lobby keeps idle lock deferred until leaving extdisplay");

    /* Same-pass expiry on gone() without a prior idle_tick(). */
    ext = task(0, "extdisplay");
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    gone(ext);
    assert(places[0].task == NULL && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));

    /* Same-pass expiry on end_task() without a prior idle_tick(). */
    ext = task(0, "extdisplay");
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    end_task(&tasks[0]);
    assert(places[0].task == NULL && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));

    /* Exiting extdisplay before lock_after elapses does NOT lock. */
    ext = task(0, "extdisplay");
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    lock_due = 0;
    active_at = base_monotonic_ms();
    said[0] = 0;
    gone(ext);
    assert(places[0].task == NULL && !lock_due && !strstr(said, "not locking"));
    puts("PASS same-pass expiry latches on exit/kill without prior idle_tick; exiting before timeout does not lock");

    /* Linked extdisplay: home from a live link latches and keeps the link thawed. */
    ext = task(0, "extdisplay");
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    holding = ext->cgroup;
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 0 && lock_due);
    said[0] = 0;
    go_home(0);
    assert(places[0].task == NULL && !lock_due && strstr(said, "not locking"));
    assert(!ext->frozen); /* its link goes on behind home */
    puts("PASS home from a live link the idle time ran out on asks for the lock first");

    /* Input and the home key in one poll pass, the input first: the expiry
     * is latched before the input moves active_at, so home still locks. */
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    holding = ext->cgroup;
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    input_seen();
    assert(lock_due && idle_lock_at() < 0 && active_at > base_monotonic_ms() - 1000);
    go_home(0);
    assert(strstr(said, "not locking") && !lock_due);
    puts("PASS input in the same pass as home does not cancel a run-out idle lock");

    /* Home's screen, extdisplay behind it: the idle lock as ever. */
    assert(!held_in_front(0) && !held_in_front(1));
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    assert(idle_tick(base_monotonic_ms()) == 1 && strstr(said, "no input for 2 s: locking"));
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    holding = ext->cgroup;
    /* While focused on a live link, K_HOME does not exit to home. */
    assert(held_in_front(0) && frame_holding(focused()));
    go_home(0);
    assert(places[0].task == NULL); /* direct go_home helper works */
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    assert(places[0].task == &tasks[0]);
    /* While focused on a live link, process 1's keyboard observer suppresses
     * all local actions (Home, Search, Lock, Ctrl+Alt+Del); only releasing
     * the live link restores them. */
    assert(frame_holding(ext) && focused() == ext);
    said[0] = 0;
    test_mods = 0;
    key_action_from(K_HOME, 0);
    key_action_from(K_ACT_SEARCH, 0);
    key_action_from(K_ACT_LOCK, 0);
    test_mods = KEYS_CTRL | KEYS_ALT;
    key_action_from(K_DEL, 0);
    test_mods = 0;
    assert(places[0].task == &tasks[0] && !locked && !restart_asked && !strstr(said, "not installed") &&
           !strstr(said, "not locking"));
    assert(send(peer[ext->ctl], "home", 4, 0) == 4);
    message(ext);
    assert(places[0].task == &tasks[0]);
    static const char sw_next[] = "switch\0next";
    assert(send(peer[ext->ctl], sw_next, sizeof sw_next - 1, 0) == sizeof sw_next - 1);
    message(ext);
    assert(places[0].task == &tasks[0]);
    holding = NULL;
    key_action_from(K_ACT_LOCK, 0);
    assert(strstr(said, "not locking"));
    said[0] = 0;
    key_action_from(K_HOME, 0);
    assert(places[0].task == NULL);
    puts("PASS live link suppresses init Home/Search/Lock/Ctrl+Alt+Del while held and restores them after release");

    /* Multi-screen: going home on another screen does not lock while extdisplay stays open. */
    reset(2, 0, 0);
    ext = task(0, "extdisplay");
    struct frame *term = task(1, "term");
    char *term_argv[] = { "term", NULL };
    assert(do_open(0, argv) == 0 && do_open(1, term_argv) == 0);
    assert(places[0].task == &tasks[0] && places[1].task == &tasks[1] && term->screens);
    lock_after = 2;
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 0 && lock_due);
    said[0] = 0;
    go_home(1);
    assert(places[1].task == NULL && lock_due && !strstr(said, "not locking"));
    go_home(0);
    assert(places[0].task == NULL && !lock_due && strstr(said, "not locking"));
    puts("PASS multi-screen: going home on another screen does not lock while extdisplay stays open");

    assert(do_open(0, argv) == 0);
    home_wait(argv);
    active_at = base_monotonic_ms();
    said[0] = 0;
    go_home(0);
    assert(places[0].task == NULL && !strstr(said, "not locking"));

    /* Switching away from the extdisplay waiting screen (not linked) locks once
     * idle has run out, including when switching to another program, to home,
     * to the shared desktop, or covering it on the same screen via do_open(). */
    reset(1, 0, 0);
    lock_after = 2;
    lock_due = 0;
    ext = task(0, "extdisplay");
    term = task(1, "term");
    assert(do_open(0, argv) == 0 && places[0].task == &tasks[0]);
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    do_switch(0, 1); /* same-pass expiry: extdisplay -> term */
    assert(places[0].task == &tasks[1] && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));

    assert(do_open(0, argv) == 0 && places[0].task == &tasks[0]);
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    do_switch(0, -1); /* extdisplay -> home (ring[0] == NULL) */
    assert(places[0].task == NULL && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));

    assert(do_open(0, argv) == 0 && places[0].task == &tasks[0]);
    lock_due = 0;
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    assert(do_open(0, term_argv) == 0); /* covering the waiting screen with another program */
    assert(places[0].task == &tasks[1] && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));

    reset(1, 0, 0);
    lock_after = 2;
    lock_due = 0;
    ext = task(0, "extdisplay");
    struct frame *sh = desktop_fixture(1);
    assert(do_open(0, argv) == 0 && places[0].task == &tasks[0]);
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 0 && lock_due);
    said[0] = 0;
    do_switch(0, 1); /* ring is [NULL, ext, sh]: extdisplay -> shared desktop */
    assert(display_front == &tasks[1] && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));
    go_home(0);
    assert(sh->screens == 0);

    /* Multi-screen: switching on another screen keeps lock_due deferred until extdisplay leaves its screen. */
    reset(2, 0, 0);
    lock_after = 2;
    lock_due = 0;
    ext = task(0, "extdisplay");
    term = task(1, "term");
    assert(do_open(0, argv) == 0 && do_open(1, term_argv) == 0);
    active_at = base_monotonic_ms() - 2500;
    said[0] = 0;
    do_switch(1, 1); /* screen 1: term -> home; extdisplay stays on screen 0 */
    assert(places[1].task == NULL && lock_due && !strstr(said, "not locking"));
    do_switch(0, 1); /* screen 0: extdisplay -> term; now locks */
    assert(places[0].task == &tasks[1] && !lock_due && lock_grace_until < 0 && strstr(said, "not locking"));
    puts("PASS switching or opening over the extdisplay waiting screen locks when idle ran out");

    lock_due = 1;
    lock_after = 0;
    assert(idle_lock_at() < 0);
    puts("PASS the link behind home locks as ever; home before the idle time ran out does not lock; 0 never locks");
    holding = NULL;
    lock_due = 0;
    lock_after = 600;
    lock_argv[0] = lock_program;
}

/* Keep awake, asked for by the program on the screen or by the shared
 * display's bar through its seat: while on, nothing that idleness does. As in
 * idle_link, a lock is seen asked for by its log line. The lock and the sleep
 * a person asks for meanwhile are in test-init-lock and test-init-power. */
static void keep_awake_idle(void)
{
    char *lock_program = lock_argv[0];
    lock_argv[0] = "/nonexistent/lock";
    reset(1, 0, 0);
    auto_lock = 1;
    lock_after = 600;
    lock_due = 0;
    blank_after = 2;
    active_at = blank_active_at = base_monotonic_ms() - 2500;
    assert(!keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) != 0);
    assert(idle_tick(base_monotonic_ms()) == 0 && (blank_state & BLANK_DIRECT) && power_offs == 1);
    said[0] = 0;
    tell(&home, (const char *const[]){ "keep-awake", "on", NULL });
    assert(keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) == 0 && strstr(said, "home: keep awake on"));
    assert(!(blank_state & BLANK_DIRECT) && power_ons == 1); /* a dark screen is lit */
    lock_after = 2;
    blank_state = BLANK_LIT;
    active_at = blank_active_at = base_monotonic_ms() - 2500;
    assert(idle_lock_at() < 0 && idle_blank_at() < 0);
    assert(idle_tick(base_monotonic_ms()) == 0 && blank_state == BLANK_LIT && power_offs == 1 && !strstr(said, "locking"));
    tell(&home, (const char *const[]){ "keep-awake", "maybe", NULL });
    tell(&home, (const char *const[]){ "keep-awake", NULL });
    assert(keep_awake);
    tell(&home, (const char *const[]){ "keep-awake", "off", NULL });
    assert(!keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) != 0 && errno == ENOENT && strstr(said, "home: keep awake off"));
    assert(idle_lock_at() > base_monotonic_ms() && idle_blank_at() > base_monotonic_ms());
    assert(idle_tick(base_monotonic_ms()) == 0 && power_offs == 1 && !strstr(said, "locking"));
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 1 && strstr(said, "not locking"));
    puts("PASS Keep awake: no idle display-off or lock while on, its state file there; off, both idle times start anew");

    /* The idle time that ran out behind an extended display is forgotten. */
    struct frame *ext = task(0, "extdisplay");
    char *argv[] = { "extdisplay", NULL };
    assert(do_open(-1, argv) == 0);
    home_wait(argv);
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 0 && lock_due);
    said[0] = 0;
    tell(ext, (const char *const[]){ "keep-awake", "toggle", NULL });
    assert(keep_awake && !lock_due);
    input_seen();
    assert(!lock_due);
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 0 && !lock_due);
    go_home(0);
    assert(places[0].task == NULL && !strstr(said, "locking"));
    tell(&home, (const char *const[]){ "keep-awake", "toggle", NULL });
    assert(!keep_awake && idle_tick(base_monotonic_ms()) == 0 && !strstr(said, "locking"));
    puts("PASS Keep awake with an extended display in front: leaving it does not lock for idle time that ran out");

    reset(1, 0, 0);
    struct frame *seat = task(0, "locachy-seat");
    seat->shared_display = 1;
    seat->screens = 1;
    display_front = &tasks[0];
    blank_after = 5;
    tell(seat, (const char *const[]){ "keep-awake", "on", NULL });
    assert(keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) == 0);
    said[0] = 0;
    tell(seat, (const char *const[]){ "idle-lock", NULL });
    assert(!locked && !strstr(said, "locking"));
    char command[32] = "";
    tell(seat, (const char *const[]){ "idle-blanked", NULL });
    assert(!(blank_state & BLANK_SHARED));
    assert(recv(peer[seat->ctl], command, sizeof command, MSG_DONTWAIT) == 11 && !strcmp(command, "wake-screen"));
    tell(seat, (const char *const[]){ "keep-awake", "off", NULL });
    assert(!keep_awake && access(KEEP_AWAKE_STATE_FILE, F_OK) != 0);
    tell(seat, (const char *const[]){ "idle-blanked", NULL });
    assert(blank_state & BLANK_SHARED);
    tell(seat, (const char *const[]){ "idle-lock", NULL });
    assert(strstr(said, "not locking"));
    puts("PASS Keep awake on the shared display: a late idle-lock is refused and a late idle-blanked lit again; both work once off");
    lock_after = 600;
    lock_argv[0] = lock_program;
}

static void idle_power(void)
{
    reset(2, 0, 0);
    auto_lock = 0;
    lock_after = 10;
    active_at = blank_active_at = base_monotonic_ms() - 20000;
    assert(idle_blank_at() < 0 && idle_lock_at() < 0);
    blank_after = 5;
    assert(idle_tick(base_monotonic_ms()) == 0);
    assert((blank_state & BLANK_DIRECT) && power_offs == 1 && !locked);
    assert(idle_tick(base_monotonic_ms()) == 0);
    assert(power_offs == 1 && idle_blank_at() < 0);
    input_seen();
    assert(!(blank_state & BLANK_DIRECT) && power_ons == 1 && idle_blank_at() > base_monotonic_ms() && !locked);
    auto_lock = 1;
    active_at = blank_active_at = base_monotonic_ms() - 6000;
    assert(idle_tick(base_monotonic_ms()) == 0);
    assert((blank_state & BLANK_DIRECT) && power_offs == 2 && idle_lock_at() > base_monotonic_ms());
    active_at -= 5000;
    assert(idle_lock_at() >= 0 && idle_lock_at() < base_monotonic_ms());
    input_seen();
    power_fail = 1;
    blank_active_at -= 6000;
    assert(idle_tick(base_monotonic_ms()) == 0);
    assert(blank_state == BLANK_TRIED && power_offs == 3 && idle_blank_at() < 0);
    puts("PASS autonomous display-off and idle lock use independent deadlines; input wakes and an off failure does not spin");

    reset(2, 0, 0);
    blank_after = 5;
    blank_active_at = base_monotonic_ms() - 6000;
    struct frame *ext = task(0, "extdisplay");
    char *argv[] = { "extdisplay", NULL };
    assert(do_open(-1, argv) == 0);
    assert(ext->screens && !held_in_front(0) && held_in_front(1) && idle_blank_at() < 0);
    holding = ext->cgroup;
    assert(idle_tick(base_monotonic_ms()) == 0);
    assert(held_in_front(0) && power_offs == 0 && !(blank_state & BLANK_DIRECT));
    go_home(0);
    assert(!ext->frozen);
    holding = NULL;
    assert(!ext->screens && idle_blank_at() > 0);
    puts("PASS automatic display-off never touches a foreground extended display, during pairing or a live link");

    reset(1, 0, 0);
    struct frame *seat = task(0, "locachy-seat");
    seat->shared_display = 1;
    seat->screens = 1;
    display_front = &tasks[0];
    blank_after = 5;
    assert(idle_blank_at() < 0); /* the compositor owns power while it is in front */
    tell(seat, (const char *const[]){ "idle-blanked", NULL });
    assert((blank_state & BLANK_SHARED));
    input_seen();
    char command[32] = "";
    assert(recv(peer[seat->ctl], command, sizeof command, MSG_DONTWAIT) == 11 && !strcmp(command, "wake-screen"));
    assert(!(blank_state & BLANK_SHARED) && !power_ons);
    auto_lock = 0;
    said[0] = 0;
    tell(seat, (const char *const[]){ "idle-lock", NULL });
    assert(!locked && !strstr(said, "locking"));
    puts("PASS compositor-owned display wakes through its seat, and a late idle lock cannot override Auto-lock off");

    /* KDE's LockGrace: after an idle lock (direct or compositor), input within
     * lock_grace s unlocks without the password and wakes a blanked panel. */
    char *lock_program = lock_argv[0];
    lock_argv[0] = "/proc/self/exe";
    reset(1, 0, 0);
    auto_lock = 1;
    lock_after = 2;
    lock_grace = 5;
    blank_after = 5;
    blank_state = BLANK_TRIED | BLANK_DIRECT;
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 1 && locked && locker.pid > 0 && lock_grace_until > base_monotonic_ms());
    pid_t graced = locker.pid;
    assert(poll(&(struct pollfd){ .fd = locker.ctl, .events = POLLIN }, 1, 2000) == 1);
    message(&locker);
    assert(locked == LOCK_RENDERED && power_offs == 1);
    input_seen();
    assert(!locked && locker.pid == 0 && home.screens == 1 && !home.frozen && lock_grace_until < 0);
    assert(power_ons == 1 && !(blank_state & BLANK_DIRECT) && kill(graced, 0) != 0);
    puts("PASS input within an idle lock's grace unlocks without the password and lights a blanked screen");

    /* Early input while lock is still starting (before "locked") also cancels it;
     * late input past lock_grace keeps the lock. */
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 1 && locked == LOCK_STARTING && locker.pid > 0);
    graced = locker.pid;
    input_seen();
    assert(!locked && locker.pid == 0 && kill(graced, 0) != 0 && home.screens == 1);
    active_at = base_monotonic_ms() - 2500;
    assert(idle_tick(base_monotonic_ms()) == 1 && locked && locker.pid > 0);
    lock_grace_until = base_monotonic_ms() - 1;
    input_seen();
    assert(locked && locker.pid > 0);
    kill(locker.pid, SIGKILL);
    waitpid(locker.pid, NULL, 0);
    reclaim(&locker);
    close(locker.ctl);
    rmdir(locker.cgroup);
    locker.pid = 0;
    unlock();
    puts("PASS early input during lock startup cancels idle lock; input after lock_grace keeps it");

    /* Shared desktop idle-lock gets grace; manual lock_enter(0) and lock_grace 0 do not,
     * and manual/lid lock_enter(0) cancels an active grace. */
    reset(1, 0, 0);
    seat = task(0, "locachy-seat");
    seat->shared_display = 1;
    seat->screens = 1;
    display_front = &tasks[0];
    auto_lock = 1;
    lock_after = 2;
    lock_grace = 5;
    tell(seat, (const char *const[]){ "idle-lock", NULL });
    assert(locked && lock_grace_until > base_monotonic_ms() && locker.pid > 0);
    lock_enter(0); /* lid/key_lock while already locked in grace ends the grace */
    assert(locked && lock_grace_until < 0);
    input_seen();
    assert(locked && locker.pid > 0);
    kill(locker.pid, SIGKILL);
    waitpid(locker.pid, NULL, 0);
    reclaim(&locker);
    close(locker.ctl);
    rmdir(locker.cgroup);
    locker.pid = 0;
    unlock();
    tell(seat, (const char *const[]){ "idle-lock", NULL });
    assert(locked && lock_grace_until > base_monotonic_ms() && locker.pid > 0);
    input_seen();
    assert(!locked && locker.pid == 0 && display_front == &tasks[0] && seat->screens == 1);
    lock_grace = 0;
    tell(seat, (const char *const[]){ "idle-lock", NULL });
    assert(locked && lock_grace_until < 0 && locker.pid > 0);
    input_seen();
    assert(locked);
    kill(locker.pid, SIGKILL);
    waitpid(locker.pid, NULL, 0);
    reclaim(&locker);
    close(locker.ctl);
    rmdir(locker.cgroup);
    locker.pid = 0;
    unlock();
    lock_grace = 5;
    lock_argv[0] = lock_program;
    puts("PASS shared idle-lock unlocks within grace; manual/lid lock and lock_grace 0 have none");

    /* Unrelated uevent (e.g. AC unplug) refreshing input devices drains pending
     * activity events before closing the old read-only fds. */
    reset(1, 0, 0);
    int ap[2];
    assert(pipe2(ap, O_NONBLOCK | O_CLOEXEC) == 0);
    afd = calloc(1, sizeof *afd);
    assert(afd);
    afd[0] = ap[0];
    nafd = 1;
    struct input_event ev = { .type = EV_KEY, .code = KEY_A, .value = 1 };
    assert(write(ap[1], &ev, sizeof ev) == sizeof ev);
    assert(activity_open() == 1); /* a descriptor that is not a live evdev: its queued event read, then closed */
    assert(activity_open() == 0); /* nothing new: nothing counted */
    close(ap[1]);
    pointer_take_back(afd, nafd);
    afd = NULL;
    nafd = 0;
    puts("PASS uevent input refresh drains pending activity before reopening fds");
}

static pid_t spawn_sleeper(void)
{
    int sync[2];
    assert(pipe2(sync, O_CLOEXEC) == 0);
    pid_t parent = getpid();
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(0);
        if ((sync[1] > 0 && close_range(0, (unsigned)sync[1] - 1, 0) < 0) ||
            close_range((unsigned)sync[1] + 1, ~0U, 0) < 0) {
            for (int fd = 0; fd < 1024; fd++) if (fd != sync[1]) close(fd);
        }
        close(sync[1]);
        for (;;) pause();
    }
    close(sync[1]);
    char b;
    while (read(sync[0], &b, 1) < 0 && errno == EINTR) {}
    close(sync[0]);
    return child;
}

static void finish_stopping(struct frame *f)
{
    int status = 0;
    assert(f->pid > 0 && f->stop_deadline > 0);
    assert(waitpid(f->pid, &status, 0) == f->pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    f->reaped = 1;
    f->status = status;
    gone(f);
}

static struct frame *desktop_fixture(int slot)
{
    struct frame *seat = task(slot, "locachy-seat");
    join(desktop_argv, tasks[slot].key, sizeof tasks[slot].key);
    seat->shared_display = 1;
    return seat;
}

static void tell_close(struct frame *f, uint64_t generation)
{
    char number[21];
    snprintf(number, sizeof number, "%" PRIu64, generation);
    tell(f, (const char *const[]){ "desktop-close", number, NULL });
}

static void desktop_session(void)
{
    const char *const open_desktop[] = { "desktop-open", NULL };
    const char *const ready[] = { "display-ready", NULL };
    reset(2, 0, 0);
    struct frame *other = task(0, "extdisplay");
    assert(do_open(1, (char *[]){ "extdisplay", NULL }) == 0);
    struct frame *seat = desktop_fixture(1);
    tell(seat, (const char *const[]){ "window", "extdisplay", NULL });
    assert(strstr(log_, "locachy-seat:window-result error extdisplay no such window program"));
    puts("PASS the desktop seat cannot bypass process 1's display-link launch restriction");
    tell(other, open_desktop);
    assert(!app_watch_opens && !display_front);
    holding = other->cgroup;
    tell(&home, open_desktop);
    assert(!app_watch_opens && !display_front && other->screens == 2);
    holding = NULL;
    tell(&home, open_desktop);
    assert(display_front == &tasks[1] && home_waits[0]);
    assert(app_watch_opens == 1 && seat->display_retained && !seat->desktop_wait);
    tell(seat, ready);
    assert(display_front == &tasks[1] && seat->screens == 3 && seat->desktop_wait);
    uint64_t before = seat->desktop_wait;
    tell_close(other, before);
    assert(seat->desktop_wait == before);
    idle_wake(IDLE_WAKE);
    frame(&locker, "lock");
    locked = 1;
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    tell_close(seat, before);
    assert(seat->display_retained && !seat->desktop_wait && !seat->screens);
    unlock();
    assert(sync_display(0) == 0 && seat->desktop_wait > before);
    before = seat->desktop_wait;
    tell(seat, (const char *const[]){ "home", NULL });
    assert(!display_front && home.screens == 1 && other->screens == 2);
    assert(seat->display_retained && !seat->desktop_wait && strstr(log_, "home:back "));
    assert(sync_display(0) == 0 && !display_front);
    tell(&home, open_desktop);
    assert(display_front == &tasks[1] && seat->desktop_wait > before && app_watch_opens == 1);
    do_switch(0, 1);
    assert(!display_front && seat->display_retained && !seat->desktop_wait);
    holding = other->cgroup;
    do_switch(0, -1);
    assert(!display_front && seat->display_retained);
    holding = NULL;
    do_switch(0, -1);
    assert(display_front == &tasks[1] && sync_display(0) == 0 && seat->desktop_wait > before);
    puts("PASS only Home pins the current seat; extended-display hold, Home, task switch and lock preserve ownership");

    before = seat->desktop_wait;
    app_display = APPS_DISPLAY_ACTIVE; /* two apps, then one */
    assert(sync_display(1) == 0 && seat->display_retained && !seat->desktop_wait);
    assert(sync_display(1) == 0 && !seat->desktop_wait);
    app_display = APPS_DISPLAY_FROZEN;
    assert(sync_display(1) == 0 && !seat->desktop_wait && !seat->frozen && seat->screens);
    app_display = APPS_DISPLAY_STOPPED;
    assert(sync_display(1) == 0 && seat->desktop_wait > before);
    tell_close(seat, before); /* even an empty session rejects a stale click */
    assert(seat->display_retained);
    before = seat->desktop_wait;
    app_display = APPS_DISPLAY_ACTIVE; /* managed native window racing Close */
    tell_close(seat, before);
    assert(seat->display_retained && !seat->desktop_wait);
    app_display = APPS_DISPLAY_STOPPED;
    assert(sync_display(1) == 0 && seat->desktop_wait > before);
    before = seat->desktop_wait;
    app_watch_changes = 1;
    tell_close(seat, before);
    assert(seat->desktop_wait > before); /* coalesced activity also invalidates Close */
    char events[96];
    snprintf(events, sizeof events, "%s/cgroup.events", seat->cgroup);
    assert(base_write_file(AT_FDCWD, events, "populated 0\nfrozen 0\n") == 0);
    seat->pid = spawn_sleeper();
    tell_close(seat, seat->desktop_wait);
    assert(!display_front && !seat->display_retained && desktop_watch >= 0);
    assert(home.screens == 1 && other->screens == 2 && places[1].task == &tasks[0]);
    assert(sync_display(0) == 1 && !shared_display_task(DISPLAY_LIVE) && shared_display_task(DISPLAY_STOPPING));
    finish_stopping(seat);
    assert(!seat->pid && tasks[1].depth == 0 && !shared_display_task(DISPLAY_STOPPING));
    puts("PASS busy, frozen, stale and raced Close rejected; only empty Close ends the seat and restores other outputs");

    reset(1, 0, 0);
    seat = desktop_fixture(0);
    assert(do_open(-1, desktop_argv) == 0);
    app_display = APPS_DISPLAY_ACTIVE;
    tell(seat, ready);
    assert(!display_front && !seat->display_retained && !app_watch_opens);
    tell(&home, open_desktop);
    assert(seat->display_retained && !seat->desktop_wait);
    tell(seat, (const char *const[]){ "desktop-wait-lost", NULL });
    assert(seat->display_bar_lost && !seat->display_retained && desktop_watch >= 0);
    assert(sync_display(0) == 0 && seat->screens); /* don't disrupt a live app */
    app_display = APPS_DISPLAY_STOPPED;
    snprintf(events, sizeof events, "%s/cgroup.events", seat->cgroup);
    assert(base_write_file(AT_FDCWD, events, "populated 0\nfrozen 0\n") == 0);
    seat->pid = spawn_sleeper();
    assert(sync_display(0) == 1 && !display_front && home.screens && !seat->screens &&
           !shared_display_task(DISPLAY_LIVE) && shared_display_task(DISPLAY_STOPPING));
    finish_stopping(seat);
    assert(!seat->pid && !shared_display_task(DISPLAY_STOPPING));
    puts("PASS ordinary readiness returns Home and bar loss clears the pin without killing live apps");

    reset(1, 0, 0);
    app_watch_fail = 1;
    tell(&home, open_desktop);
    assert(!display_front && desktop_watch == -1 && strstr(log_, "home:ended "));
    app_watch_fail = 0;
    char *old = desktop_argv[0];
    desktop_argv[0] = "/does-not-exist/locachy-seat";
    tell(&home, open_desktop);
    assert(display_front && desktop_watch >= 0);
    seat = &display_front->f[0];
    assert(seat->display_retained && !seat->display_ready && !seat->desktop_wait);
    struct pollfd child = { .fd = seat->ctl, .events = POLLIN };
    assert(poll(&child, 1, 2000) == 1);
    message(seat);
    assert(!display_front && !shared_display_task(DISPLAY_LIVE) && home.screens && desktop_watch == -1);
    assert(strstr(log_, "home:ended "));
    desktop_argv[0] = old;
    puts("PASS cold desktop start waits for readiness, and exec/watch failure returns Home without a pin");
}

/* What the seat was sent of the containers' states (apps_publish), or
 * nothing. */
static void bar_states_sent(struct frame *seat, const char *rows)
{
    char got[512], want[512];
    ssize_t n = recv(peer[seat->ctl], got, sizeof got, MSG_DONTWAIT);
    if (!rows) {
        assert(n < 0 && errno == EAGAIN);
        return;
    }
    int len = snprintf(want, sizeof want, "apps%c%s", 0, rows);
    assert(n == len && memcmp(got, want, (size_t)len) == 0);
}

/* The shared display's bar has no control socket: process 1 pushes the
 * containers' states to its seat when a name, state or error changed (also
 * the states only process 1 knows), never for memory figures alone, and
 * only while the seat reads its socket (display-ready, not frozen). */
static void bar_states(void)
{
    reset(1, 0, 0);
    struct frame *seat = desktop_fixture(0);
    seat->frozen = 0;
    app_rows = "edge\topening\t0\t0\t\n";
    apps_publish();
    bar_states_sent(seat, NULL); /* not started yet */
    seat->display_ready = 1;
    apps_publish();
    bar_states_sent(seat, "edge\topening\t0\t0\t\n");
    apps_publish();
    bar_states_sent(seat, NULL);
    app_rows = "edge\topening\t52428800\t4096\t\n";
    apps_publish();
    bar_states_sent(seat, NULL); /* memory only */
    app_rows = "edge\trunning\t52428800\t4096\t\n";
    apps_publish();
    bar_states_sent(seat, "edge\trunning\t52428800\t4096\t\n");
    puts("PASS container states go to the started seat when a state changes, not for memory figures");

    seat->frozen = 1;
    app_rows = "edge\tstopping\t0\t0\t\n";
    apps_publish();
    bar_states_sent(seat, NULL);
    frame_set_frozen(seat, 0);
    assert(apps_publish_due);
    apps_publish();
    assert(!apps_publish_due);
    bar_states_sent(seat, "edge\tstopping\t0\t0\t\n");
    app_rows = "edge\tfailed\t0\t0\tapplication exited\n";
    apps_publish();
    bar_states_sent(seat, "edge\tfailed\t0\t0\tapplication exited\n");
    app_rows = "edge\tfailed\t0\t0\ttimed out\n";
    apps_publish();
    bar_states_sent(seat, "edge\tfailed\t0\t0\ttimed out\n");
    app_rows = "";
    apps_publish();
    bar_states_sent(seat, "");
    seat->reaped = 1;
    app_rows = "edge\tfreezing\t0\t0\t\n";
    apps_publish();
    bar_states_sent(seat, NULL);
    app_rows = "";
    puts("PASS a frozen seat gets what changed once it is thawed; errors and an empty list are sent; none to an ended seat");
}

static void extdisplay_caps_owner_test(void)
{
    reset(2, 0, 0);
    test_caps_owner = 0;
    test_caps_val = -1;
    test_caps_calls = 0;
    struct frame *ext = task(0, "extdisplay");
    char *argv[] = { "extdisplay", NULL };
    assert(do_open(0, argv) == 0);
    assert(ext->screens && focused() == ext && !test_caps_owner);

    /* A live link taking Caps Lock ownership updates PID 1's Caps state and
     * suppresses local Caps toggles while focused. */
    tell(ext, (const char *const[]){ "hold", "1", NULL });
    tell(ext, (const char *const[]){ "caps", "1", NULL });
    assert(ext->holding && ext->caps_owned && test_caps_val == 1 && test_caps_calls == 1 && test_caps_owner == 1);
    tell(ext, (const char *const[]){ "caps", "0", NULL });
    assert(ext->caps_owned && test_caps_val == 0 && test_caps_calls == 2 && test_caps_owner == 1);

    /* Moving focus to the other screen restores local Caps Lock there; moving
     * focus back re-engages link Caps ownership. */
    pressed(&home, 1);
    assert(focused() == &home && test_caps_owner == 0);
    pressed(ext, 0);
    assert(focused() == ext && test_caps_owner == 1);

    /* Dropping the live link clears Caps ownership immediately, also for a
     * background hold: not frozen, but the local keys are this computer's. */
    assert(frame_holding(ext));
    tell(ext, (const char *const[]){ "hold", "2", NULL });
    assert(ext->holding == BASE_HOLD_BACKGROUND && !frame_holding(ext) && !ext->caps_owned && test_caps_owner == 0);
    assert(frame_set_frozen(ext, 1) == 0 && !ext->frozen);
    tell(ext, (const char *const[]){ "hold", "4", NULL });
    assert(ext->holding == BASE_HOLD_BACKGROUND); /* no such hold */
    tell(ext, (const char *const[]){ "hold", "0", NULL });
    assert(ext->holding == BASE_HOLD_NONE && !ext->caps_owned && test_caps_owner == 0);

    /* Non-extdisplay frames cannot claim authoritative Caps Lock. */
    struct frame *other = task(1, "term");
    tell(other, (const char *const[]){ "caps", "1", NULL });
    assert(!other->caps_owned && test_caps_calls == 2 && test_caps_owner == 0);

    /* Managed Wayland extdisplay path (init_session_caps): updates PID 1 Caps
     * Lock and forwards "caps" to the shared display seat when it holds keys. */
    reset(1, 0, 0);
    test_caps_val = 0;
    test_caps_calls = 0;
    struct frame *seat = desktop_fixture(0);
    seat->screens = 1;
    seat->nkbd = 1;
    display_front = &tasks[0];
    log_[0] = '\0';
    assert(init_session_caps(-1) == 0 && test_caps_calls == 0);
    assert(init_session_caps(1) == 1 && test_caps_val == 1 && test_caps_calls == 1);
    assert(strstr(log_, "locachy-seat:caps 1") != NULL);
    log_[0] = '\0';
    assert(init_session_caps(0) == 0 && test_caps_val == 0 && test_caps_calls == 2);
    assert(strstr(log_, "locachy-seat:caps 0") != NULL);
    assert(test_caps_owner == 1);
    init_session_caps_release();
    assert(test_caps_owner == 0);
    assert(init_session_caps(2) == -1);
    puts("PASS PID 1 tracks authoritative extdisplay Caps Lock ownership and syncs shared seat");
}

static void nonblocking_release_test(void)
{
    reset(1, 0, 0);
    struct frame *t = task(0, "term");
    silent_release = 1;

    /* 1. Hung peer never replies "released": the handoff returns immediately,
     *    home_wait() does NOT send premature "shown" while release is pending,
     *    and the timer step revokes and finishes the handoff at RELEASE_TIMEOUT_MS. */
    int before_returns = returns;
    char *argv[] = { "term", NULL };
    log_[0] = '\0';
    assert(do_open(0, argv) == 0);
    home_wait(argv);
    assert(arrange_pending && home.release_deadline > 0 && returns == before_returns);
    assert(strcmp(home_waits, "term") == 0 && !strstr(log_, "home:shown"));
    assert(home.screens == 1 && t->screens == 0 && handoff_deadline == home.release_deadline);
    assert(handoff_step(home.release_deadline - 1.0, HANDOFF_NONE) == 0 && arrange_pending && t->screens == 0);
    assert(handoff_step(home.release_deadline + 1.0, HANDOFF_NONE) == 1);
    assert(!arrange_pending && home.release_deadline == 0 && home.screens == 0 && home.frozen);
    assert(strcmp(home_waits, "term") == 0 && !strstr(log_, "home:shown"));
    assert(t->screens == 1 && !t->frozen && returns == before_returns + 1);

    /* 2. Slow peer replies "released" later: the release reply finishes the handoff
     *    immediately without waiting for the 500 ms deadline. */
    go_home(0);
    assert(arrange_pending && t->release_deadline > 0 && t->screens == 1 && home.screens == 0);
    assert(send(peer[t->ctl], "released", 8, 0) == 8);
    message(t);
    assert(!arrange_pending && t->release_deadline == 0 && t->screens == 0 && t->frozen);
    assert(home.screens == 1 && !home.frozen);

    /* 3. Ctrl+Alt+Del during async release defers the prompt until PID 1
     *    owns the screen (not lost while DRM is still lent to home). */
    drawn_text[0] = '\0';
    asked_at = -1;
    person_asked(RB_AUTOBOOT);
    assert(restart_asked && arrange_pending && home.release_deadline > 0 && !drawn_text[0]);
    assert(send(peer[home.ctl], "released", 8, 0) == 8);
    message(&home);
    assert(!arrange_pending && home.screens == 0 && strstr(drawn_text, "restart the computer now?") != NULL);
    key_action_from('n', 0);
    assert(!restart_asked && home.screens == 1);

    silent_release = 0;
    puts("PASS PID 1 screen release never blocks: slow reply finishes early, hung peer revokes, home_wait/restart_show defer cleanly");
}

static void exclusive_seat_test(void)
{
    reset(2, 0, 0);
    struct frame *game = task(0, "locachy-seat");
    snprintf(tasks[0].key, sizeof tasks[0].key, "/usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session");
    game->seat = 1;
    game->shared_display = 0;

    /* Opening a non-labwc locachy-seat takes all screens exclusively as display_front. */
    char *gargv[] = { "/usr/local/bin/locachy-seat", "/usr/local/lib/locachy/gaming-session", NULL };
    assert(do_open(0, gargv) == 0);
    assert(display_front == &tasks[0] && game->screens == 3 && !home.screens && !shared_display_task(DISPLAY_LIVE));

    /* SEAT role authorizes MASTER, while SHARED-only IPC verbs are rejected. */
    log_[0] = '\0';
    tell(game, (const char *const[]){ "master", NULL });
    assert(strstr(log_, "locachy-seat:mastered") != NULL);
    log_[0] = '\0';
    tell(game, (const char *const[]){ "display-ready", NULL });
    assert(!game->display_ready);
    tell(game, (const char *const[]){ "window", "files", NULL });
    assert(!strstr(log_, "window-result"));
    tell(game, (const char *const[]){ "pointer?", NULL });
    assert(!game->pointer_wanted);

    /* Direct KMS idle blanking must never fire while a seat owns DRM master. */
    blank_after = 60;
    blank_active_at = 0;
    assert(idle_blank_at() < 0);

    /* Super+Esc (K_HOME) is ignored while an exclusive gaming seat is in front;
     * exit happens cleanly inside Steam or via explicit switching/locking.
     * Hardware brightness and volume keys are handled by PID 1 since locachy-bar is not running. */
    key_action_from(K_HOME, 0);
    assert(display_front == &tasks[0] && game->screens == 3 && !game->frozen && !home.screens);
    test_bri_calls = test_bri_last = 0;
    key_action_from(K_BRI_UP, 0);
    assert(test_bri_calls == 1 && test_bri_last == K_BRI_UP);
    key_action_from(K_BRI_DOWN, 0);
    assert(test_bri_calls == 2 && test_bri_last == K_BRI_DOWN);
    key_action_from(K_VOL_UP, 0); /* non-blocking: no hang even if pipewire socket absent */

    /* Explicit go_home still freezes the non-labwc seat and returns home. */
    go_home(0);
    assert(display_front == NULL && !game->screens && game->frozen && home.screens == 3);
    /* Direct-program mode (not exclusive_seat) does not double-fire PID 1 brightness handler. */
    key_action_from(K_BRI_UP, 0);
    assert(test_bri_calls == 2);

    /* Switching back thaws and restores exclusive display_front without stay_on_display. */
    do_switch(0, 1);
    assert(display_front == &tasks[0] && game->screens == 3 && !game->frozen && !game->stay_on_display);

    /* Handoff to shared display (labwc) releases and freezes the gaming seat cleanly. */
    struct frame *sh = desktop_fixture(1);
    assert(do_open(-1, desktop_argv) == 0);
    assert(display_front == &tasks[1] && sh->screens == 3 && !game->screens && game->frozen);

    /* Super+L (K_ACT_LOCK) works while gaming seat is in front. */
    assert(do_open(-1, gargv) == 0);
    assert(display_front == &tasks[0] && game->screens == 3 && !sh->screens);
    char *saved_lock = lock_argv[0];
    lock_argv[0] = "/proc/self/exe";
    key_action_from(K_ACT_LOCK, 0);
    assert(locked && locker.pid > 0 && !game->screens && game->frozen);
    kill(locker.pid, SIGKILL);
    waitpid(locker.pid, NULL, 0);
    reclaim(&locker);
    close(locker.ctl);
    rmdir(locker.cgroup);
    locker.pid = 0;
    unlock();
    lock_argv[0] = saved_lock;

    /* Ctrl+Alt+Del -> N returns to the live exclusive seat; H ends it and returns to Home. */
    assert(display_front == &tasks[0] && game->screens == 3);
    asked_at = -1;
    person_asked(RB_AUTOBOOT);
    assert(restart_asked == 1 && !game->screens);
    key_action_from('n', 0);
    assert(restart_asked == 0 && display_front == &tasks[0] && game->screens == 3);

    /* Reclaim force-kills a non-labwc seat whose DRM master cannot be reclaimed. */
    restore_result = -1;
    said[0] = '\0';
    reclaim(game);
    restore_result = 0;
    assert(strstr(said, "ending locachy-seat to take the screens back") != NULL);

    /* Ctrl+Alt+Del -> H ends the exclusive seat task cleanly and returns to Home. */
    asked_at = -1;
    person_asked(RB_AUTOBOOT);
    assert(restart_asked == 1);
    key_action_from('h', 0);
    assert(restart_asked == 0 && display_front == NULL && tasks[0].depth == 0 && home.screens == 3);
    puts("PASS non-labwc locachy-seat takes exclusive display_front, gets MASTER only, blocks Super+Esc, freezes on lock, force-kills on stuck DRM, and exits home via Ctrl+Alt+Del -> H");
}

static void app_dispatch_roles_test(void)
{
    reset(1, 0, 0);
    app_action_result = 0;

    struct frame *st = task(0, "settings");
    struct frame *seat = desktop_fixture(1);
    struct frame *srch = task(2, "search");
    char *sargv[] = { "settings", NULL };
    assert(do_open(0, sargv) == 0);
    assert(places[0].task == &tasks[0] && display_front == NULL);

    /* settings: app open raises the shared desktop and replies ok. */
    log_[0] = '\0';
    app_action_last[0] = '\0';
    tell(st, (const char *const[]){ "app", "open", "winmaint", NULL });
    assert(strcmp(app_action_last, "open winmaint") == 0);
    assert(strstr(log_, "settings:app-result ok winmaint accepted") != NULL);
    assert(display_front == &tasks[1] && seat->stay_on_display == 1 && seat->screens == 1);

    /* settings: app stop is accepted without raising the desktop. */
    go_home(0);
    assert(do_open(0, sargv) == 0);
    assert(display_front == NULL);
    seat->stay_on_display = 0;
    log_[0] = '\0';
    app_action_last[0] = '\0';
    tell(st, (const char *const[]){ "app", "stop", "winmaint", NULL });
    assert(strcmp(app_action_last, "stop winmaint") == 0);
    assert(strstr(log_, "settings:app-result ok winmaint accepted") != NULL);
    assert(display_front == NULL && seat->stay_on_display == 0);

    /* settings: app start is accepted without raising the desktop. */
    log_[0] = '\0';
    app_action_last[0] = '\0';
    tell(st, (const char *const[]){ "app", "start", "winmaint", NULL });
    assert(strcmp(app_action_last, "start winmaint") == 0);
    assert(strstr(log_, "settings:app-result ok winmaint accepted") != NULL);
    assert(display_front == NULL);

    /* settings: disallowed verb returns an explicit error reply (never silently dropped). */
    log_[0] = '\0';
    app_action_last[0] = '\0';
    tell(st, (const char *const[]){ "app", "freeze", "winmaint", NULL });
    assert(app_action_last[0] == '\0');
    assert(strstr(log_, "settings:app-result error winmaint action not permitted") != NULL);

    /* SHARED seat: app stop is accepted; disallowed verb returns an explicit error reply. */
    log_[0] = '\0';
    app_action_last[0] = '\0';
    tell(seat, (const char *const[]){ "app", "stop", "winmaint", NULL });
    assert(strcmp(app_action_last, "stop winmaint") == 0);
    assert(strstr(log_, "locachy-seat:app-result ok winmaint accepted") != NULL);
    log_[0] = '\0';
    app_action_last[0] = '\0';
    tell(seat, (const char *const[]){ "app", "freeze", "winmaint", NULL });
    assert(app_action_last[0] == '\0');
    assert(strstr(log_, "locachy-seat:app-result error winmaint action not permitted") != NULL);

    /* search: disallowed verb returns an explicit error reply (never silently dropped). */
    log_[0] = '\0';
    app_action_last[0] = '\0';
    tell(srch, (const char *const[]){ "app", "stop", "winmaint", NULL });
    assert(app_action_last[0] == '\0');
    assert(strstr(log_, "search:app-result error winmaint action not permitted") != NULL);

    app_action_result = -1;
    puts("PASS settings and shared seat app roles: open raises desktop, stop/start allowed, disallowed verbs reply error");
}

static void exclusive_seat_freeze_and_x11_cleanup_test(void)
{
    reset(2, 0, 0);
    struct frame *game = task(0, "locachy-seat");
    snprintf(tasks[0].key, sizeof tasks[0].key, "/usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session");
    game->seat = 1;
    game->shared_display = 0;
    struct frame *sh = desktop_fixture(1);
    char *gargv[] = { "/usr/local/bin/locachy-seat", "/usr/local/lib/locachy/gaming-session", NULL };

    /* (a) Exclusive seat suspends apps first, freezes shared display, keeps it frozen across Home,
     * and resumes seat-suspended apps BEFORE apps_display_state() upon returning to shared display. */
    app_display = APPS_DISPLAY_ACTIVE;
    assert(do_open(-1, desktop_argv) == 0);
    assert(display_front == &tasks[1] && sh->screens == 3 && !sh->frozen);
    display_sync_due = 0;
    assert(do_open(-1, gargv) == 0);
    assert(display_front == &tasks[0] && game->screens == 3 && !sh->screens && display_sync_due == 1);

    seat_suspend_pending = 1;
    assert(sync_display(0) == 0 && seat_suspend_last == 1 && !sh->frozen);
    seat_suspend_pending = 0;
    app_display = APPS_DISPLAY_FROZEN;
    seat_suspend_resumes = 1;
    assert(sync_display(0) == 1 && seat_suspend_last == 1 && sh->frozen);

    go_home(0);
    assert(display_front == NULL && game->frozen && sh->frozen);
    assert(sync_display(0) == 0 && seat_suspend_last == -1 && sh->frozen);

    display_sync_due = 0;
    assert(do_open(-1, desktop_argv) == 0);
    assert(display_front == &tasks[1] && sh->screens == 3 && !sh->frozen && display_sync_due == 1);
    assert(sync_display(0) == 0 && seat_suspend_last == 0 && display_front == &tasks[1] &&
           app_display == APPS_DISPLAY_ACTIVE && !sh->frozen);

    /* (b) Unfreezable/held app keeps shared display thawed under an exclusive seat. */
    assert(do_open(-1, gargv) == 0);
    assert(display_front == &tasks[0] && !sh->screens && !sh->frozen);
    seat_suspend_pending = 0;
    app_display = APPS_DISPLAY_ACTIVE;
    assert(sync_display(0) == 0 && seat_suspend_last == 1 && !sh->frozen);

    /* (c) Empty retained desktop hides wait panel, freezes under exclusive seat, stays frozen across Home,
     * and restores wait panel on return. */
    assert(do_open(-1, desktop_argv) == 0);
    sh->display_retained = 1;
    sh->display_ready = 1;
    sh->desktop_wait = 7;
    app_display = APPS_DISPLAY_STOPPED;
    assert(do_open(-1, gargv) == 0);
    assert(sync_display(0) == 1 && sh->frozen && sh->desktop_wait == 0 && tasks[1].depth == 1);
    go_home(0);
    log_[0] = '\0';
    assert(sync_display(0) == 0 && sh->frozen && sh->desktop_wait == 0 && !strstr(log_, "desktop-wait"));
    assert(do_open(-1, desktop_argv) == 0);
    assert(!sh->frozen && sh->screens == 3);
    assert(sync_display(0) == 0 && sh->desktop_wait > 0 && strstr(log_, "desktop-wait") != NULL);

    /* (d) app stop from Home thaws a frozen shared display so labwc-control can handle stop. */
    assert(do_open(-1, gargv) == 0);
    assert(sync_display(0) == 1 && sh->frozen);
    go_home(0);
    assert(sh->frozen);
    app_action_result = 0;
    tell(&home, (const char *const[]){ "app", "stop", "edge", NULL });
    assert(!sh->frozen);
    app_action_result = -1;

    /* (e) display-ready caches X11 display; exclusive seat exit leaves runtime alone;
     * stop_display cleans stale X11 lock/socket even if locachy-x11-display is already gone. */
    assert(mkdir("init-fixtures", 0700) == 0 || errno == EEXIST);
    assert(mkdir(DESKTOP_RUNTIME, 0700) == 0 || errno == EEXIST);
    assert(mkdir(X11_TMP, 0700) == 0 || errno == EEXIST);
    assert(mkdir(X11_TMP "/.X11-unix", 0700) == 0 || errno == EEXIST);
    FILE *fp = fopen(DESKTOP_RUNTIME "/locachy-x11-display", "w");
    assert(fp != NULL);
    fputs(":0\n", fp);
    fclose(fp);
    fp = fopen(X11_TMP "/.X0-lock", "w");
    assert(fp != NULL);
    fputs("     12345\n", fp);
    fclose(fp);
    fp = fopen(X11_TMP "/.X11-unix/X0", "w");
    assert(fp != NULL);
    fclose(fp);
    fp = fopen(DESKTOP_RUNTIME "/wayland-0", "w");
    assert(fp != NULL);
    fclose(fp);

    sh->display_ready = 0;
    tell(sh, (const char *const[]){ "display-ready", NULL });
    assert(sh->x11_display == 1);

    end_task(&tasks[0]);
    assert(tasks[0].depth == 0);
    assert(access(X11_TMP "/.X0-lock", F_OK) == 0);
    assert(access(X11_TMP "/.X11-unix/X0", F_OK) == 0);
    assert(access(DESKTOP_RUNTIME "/wayland-0", F_OK) == 0);

    assert(unlink(DESKTOP_RUNTIME "/locachy-x11-display") == 0);
    char ev[256];
    snprintf(ev, sizeof ev, "%s/cgroup.events", sh->cgroup);
    fp = fopen(ev, "w");
    assert(fp != NULL && fputs("populated 0\nfrozen 0\n", fp) >= 0 && fclose(fp) == 0);
    desktop_forget(sh, 0);
    sh->pid = spawn_sleeper();
    assert(sync_display(0) == 1 && sh->stop_deadline > 0);
    assert(access(DESKTOP_RUNTIME "/wayland-0", F_OK) < 0 && errno == ENOENT);
    finish_stopping(sh);
    assert(tasks[1].depth == 0 && sh->x11_display == 0);
    assert(access(X11_TMP "/.X0-lock", F_OK) < 0 && errno == ENOENT);
    assert(access(X11_TMP "/.X11-unix/X0", F_OK) < 0 && errno == ENOENT);
    assert(access(DESKTOP_RUNTIME "/wayland-0", F_OK) < 0 && errno == ENOENT);

    rmdir(X11_TMP "/.X11-unix");
    rmdir(X11_TMP);
    rmdir(DESKTOP_RUNTIME);
    rmdir("init-fixtures");
    puts("PASS exclusive seat suspends/freezes shared display, resumes on return, and async stop cleans stale X11 locks");
}

static void exclusive_seat_defer_test(void)
{
    reset(1, 1, 1);
    char *const seat_argv[] = { "/usr/local/bin/locachy-seat", "/usr/local/lib/locachy/gaming-session", NULL };

    /* Conflicting seat_stop="1" app still stopping: defer launch without forking or prematurely returning Home. */
    seat_suspend_pending = 1;
    assert(do_open(-1, seat_argv) == 0);
    home_wait(seat_argv);
    assert(pending_seat_argc == 2 && seat_suspend_last == 2 && display_front == NULL && tasks[0].depth == 0);
    assert(strstr(log_, "shown") == NULL);

    /* Duplicate open while waiting is idempotent. */
    assert(do_open(-1, seat_argv) == 0 && pending_seat_argc == 2 && display_front == NULL);

    /* Still stopping: sync_display waits without starting the seat. */
    assert(sync_display(1) == 0 && pending_seat_argc == 2 && display_front == NULL);

    /* Conflicting app finished stopping: sync_display completes the deferred open cleanly. */
    seat_suspend_pending = 0;
    assert(sync_display(1) == 1 && pending_seat_argc == 0 && display_front != NULL && exclusive_seat_front());

    /* Cancellation while deferred (e.g. go_home / lock): clears pending open and notifies Home. */
    reset(1, 1, 1);
    seat_suspend_pending = 1;
    assert(do_open(-1, seat_argv) == 0 && pending_seat_argc == 2);
    home_wait(seat_argv);
    go_home(-1);
    assert(pending_seat_argc == 0 && display_front == NULL && seat_suspend_last == -1);
    assert(strstr(log_, "ended /usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session -1") != NULL);
    puts("PASS exclusive seat defers launch until seat_stop apps exit, completes via sync_display, and cancels cleanly");
}

/* The next line a client of power.sock has: NULL for none, "" for the end. */
static void hears(int client, const char *want)
{
    char got[128] = "";
    ssize_t n = recv(client, got, sizeof got - 1, MSG_DONTWAIT);
    if (!want) assert(n < 0 && errno == EAGAIN);
    else assert(n == (ssize_t)strlen(want) && !strcmp(got, want));
}

static void says(int client, int slot, const char *command)
{
    assert(send(client, command, strlen(command), 0) == (ssize_t)strlen(command));
    power_command(slot);
}

static int power_client(int slot, const char *command)
{
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair) == 0);
    power_fds[slot] = pair[0];
    says(pair[1], slot, command);
    if (!strcmp(command, "display-hold") || !strcmp(command, "view-hold"))
        hears(pair[1], "ok");
    return pair[1];
}

static void leaves(int client, int slot)
{
    close(client);
    power_command(slot); /* the end of file, as the main loop finds it */
    assert(power_fds[slot] < 0);
}

/* A program that shows this desktop on another computer holds the shared
 * display: it neither freezes nor stops behind home, a direct program or the
 * lock, and goes as it would have without a hold once the last one ends. */
static void display_hold_test(void)
{
    char *lock_program = lock_argv[0];
    reset(2, 0, 0);
    struct frame *sh = desktop_fixture(1);
    app_display = APPS_DISPLAY_FROZEN;
    assert(sync_display(0) == 0 && sh->frozen && seat_suspend_last == -1);
    display_sync_due = 0;
    int a = power_client(0, "display-hold");
    assert(display_sync_due && sync_display(0) == 0 && !sh->frozen && seat_suspend_last == 0);
    hears(a, NULL); /* the compositor is still starting */
    tell(sh, (const char *const[]){ "display-ready", NULL });
    assert(sync_display(0) == 0 && !display_front && home.screens == 3);
    hears(a, "ready");
    hears(a, "unlocked");
    int b = power_client(1, "display-hold");
    app_display = APPS_DISPLAY_STOPPED;
    assert(sync_display(0) == 0 && !sh->frozen && tasks[1].depth == 1);
    hears(b, "ready");
    hears(b, "unlocked");
    hears(a, NULL);
    puts("PASS a held display is thawed and stays, also with nothing open; ready is said once it takes programs");

    char *term_argv[] = { "term", NULL };
    task(0, "term");
    assert(do_open(0, term_argv) == 0 && sync_display(0) == 0 && !sh->frozen && sh->screens == VIEW_BIT);
    lock_argv[0] = "/proc/self/exe";
    lock_enter(0);
    hears(a, "locked");
    hears(b, "locked");
    assert(locker.pid > 0 && locker.screens == 3 && sync_display(0) == 0 && !sh->frozen && tasks[1].depth == 1);
    int late = power_client(2, "display-hold");
    assert(sync_display(0) == 0);
    hears(late, "ready");
    hears(late, "locked");
    leaves(late, 2);
    kill(locker.pid, SIGKILL);
    waitpid(locker.pid, NULL, 0);
    reclaim(&locker);
    close(locker.ctl);
    rmdir(locker.cgroup);
    locker.pid = 0;
    unlock();
    hears(a, "unlocked");
    hears(b, "unlocked");
    lock_argv[0] = lock_program;
    puts("PASS a held display runs behind a direct program and the lock, whose changes each holder hears");

    /* In front with nothing open it stays; closed by the person it goes on behind home. */
    assert(do_open(-1, desktop_argv) == 0 && sync_display(0) == 0 && display_front == &tasks[1] && sh->screens == 3);
    sh->display_retained = 1;
    assert(sync_display(1) == 0 && sh->desktop_wait);
    tell_close(sh, sh->desktop_wait);
    assert(tasks[1].depth == 1 && !display_front && sh->screens == VIEW_BIT && !sh->display_retained && desktop_watch >= 0);
    char events[256];
    snprintf(events, sizeof events, "%s/cgroup.events", sh->cgroup);
    assert(base_write_file(AT_FDCWD, events, "populated 0\nfrozen 0\n") == 0);
    leaves(a, 0);
    assert(display_holds == 2 && sync_display(0) == 0 && tasks[1].depth == 1);
    display_sync_due = 0;
    sh->pid = spawn_sleeper();
    leaves(b, 1);
    assert(!display_holds && display_sync_due && sync_display(0) == 1 &&
           !shared_display_task(DISPLAY_LIVE) && shared_display_task(DISPLAY_STOPPING));
    finish_stopping(sh);
    assert(!shared_display_task(DISPLAY_STOPPING) && tasks[1].depth == 0);
    puts("PASS the display's close button leaves it to its holders, and it stops with the last of them");

    /* None yet: started behind home, never put in front. */
    char *seat = desktop_argv[0], *compositor = desktop_argv[1];
    reset(1, 0, 0);
    desktop_argv[0] = "/does-not-exist/locachy-seat";
    desktop_argv[1] = "/proc/self/exe";
    a = power_client(0, "display-hold");
    assert(sync_display(0) == 1 && shared_display_task(DISPLAY_LIVE) && !display_front && home.screens == 1);
    assert(strstr(log_, "background 0\n"));
    sh = &shared_display_task(DISPLAY_LIVE)->f[0];
    assert(sync_display(0) == 0 && !sh->screens);
    struct pollfd child = { .fd = sh->ctl, .events = POLLIN };
    assert(poll(&child, 1, 2000) == 1);
    message(sh); /* it ended: its holders are told, and no other is started for them */
    hears(a, "stopped");
    hears(a, "");
    assert(!shared_display_task(DISPLAY_LIVE) && !display_holds && home.screens == 1);
    close(a);
    desktop_argv[1] = "/does-not-exist/labwc";
    a = power_client(0, "display-hold");
    assert(sync_display(0) == 0 && !shared_display_task(DISPLAY_LIVE));
    hears(a, "stopped");
    hears(a, "");
    close(a);
    desktop_argv[0] = seat;
    desktop_argv[1] = compositor;
    puts("PASS a hold starts the display behind home; one that ends or cannot start ends its holds with the reason");

    /* Behind an exclusive session it is held as behind home. */
    reset(1, 0, 0);
    struct frame *game = task(0, "/usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session");
    game->seat = 1;
    sh = desktop_fixture(1);
    sh->display_ready = 1;
    app_display = APPS_DISPLAY_FROZEN;
    assert(do_open(-1, (char *[]){ "/usr/local/bin/locachy-seat", "/usr/local/lib/locachy/gaming-session", NULL }) == 0);
    assert(exclusive_seat_front() && sync_display(0) == 0 && sh->frozen);
    a = power_client(0, "display-hold");
    assert(sync_display(0) == 0 && !sh->frozen && exclusive_seat_front() && game->screens == 1);
    hears(a, "ready");
    hears(a, "unlocked");
    leaves(a, 0);
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(sync_display(0) == 1 && sh->frozen);
    puts("PASS a hold begins behind an exclusive session, which stays; without it the display is suspended as ever");
}

/* Input at another computer that shows this desktop (labwc-control's reports)
 * is a person's here; the hold alone is not. */
static void view_input_test(void)
{
    char *lock_program = lock_argv[0];
    lock_argv[0] = "/nonexistent/lock";
    reset(1, 0, 0);
    auto_lock = 1;
    keep_awake = lock_due = 0;
    lock_after = blank_after = 2;
    int hold = power_client(0, "display-hold"), view = power_client(1, "view-active");
    hears(view, NULL); /* a report has no answer */
    active_at = blank_active_at = base_monotonic_ms() - 2500;
    assert(idle_lock_at() < 0 && idle_blank_at() < 0 && idle_tick(base_monotonic_ms()) == 0 && blank_state == BLANK_LIT);
    says(view, 1, "view-idle");
    assert(idle_lock_at() > base_monotonic_ms() && idle_blank_at() > base_monotonic_ms());
    says(view, 1, "view-active");
    active_at = blank_active_at = base_monotonic_ms() - 2500;
    leaves(view, 1);
    assert(!view_active && idle_lock_at() > base_monotonic_ms());
    puts("PASS input at a view holds the idle lock and the display-off back, until it ends or the view does");

    said[0] = 0;
    active_at = base_monotonic_ms() - 2500;
    assert(display_holds && idle_tick(base_monotonic_ms()) == 1 && strstr(said, "no input for 2 s: locking"));
    puts("PASS an open view without input does not keep the machine unlocked");

    locked = LOCK_RENDERED;
    lock_grace_until = base_monotonic_ms() + 5000;
    view = power_client(1, "view-active");
    assert(locked && lock_grace_until > 0);
    assert(!view_in_use()); /* a playing video behind the lock keeps no lock screen lit */
    locked = LOCK_UNLOCKED;
    assert(idle_lock_at() < 0);
    leaves(hold, 0);
    assert(view_active && idle_lock_at() >= 0); /* its sender may be frozen with the display */
    leaves(view, 1);
    lock_grace_until = -1;
    lock_after = 600;
    lock_argv[0] = lock_program;
    puts("PASS a late report of a view's input does not undo a lock within its grace, and counts neither behind the lock "
         "nor without a hold");

    /* The desktop's own Lock, from the view: the display is behind home then. */
    lock_argv[0] = "/nonexistent/lock";
    reset(1, 0, 0);
    struct frame *sh = desktop_fixture(1);
    assert(!sh->screens && !locked);
    said[0] = 0;
    tell(sh, (const char *const[]){ "lock", NULL });
    assert(strstr(said, "/nonexistent/lock is not installed; not locking")); /* asked, for want of one here */
    lock_argv[0] = lock_program;
    puts("PASS the desktop's lock works from a view while the display is in the background");
}

/* The locker's end, as its exit with status 0 is; the screens are given again. */
static void unlocked(void)
{
    kill(locker.pid, SIGKILL);
    waitpid(locker.pid, NULL, 0);
    reclaim(&locker);
    close(locker.ctl);
    rmdir(locker.cgroup);
    locker.pid = 0;
    unlock();
}

/* Whether everything of f was ended (its cgroup.kill). */
static int killed(const struct frame *f)
{
    char path[256];
    snprintf(path, sizeof path, "%s/cgroup.kill", f->cgroup);
    FILE *file = fopen(path, "r");
    assert(file);
    int c = fgetc(file);
    fclose(file);
    return c == '1';
}

static char *panel_argv[] = { "extdisplay", "--send", NULL };
static char *term_argv[] = { "term", NULL };
static char *gaming_argv[] = { "/usr/local/bin/locachy-seat", "/usr/local/lib/locachy/gaming-session", NULL };

/* On each screen home, but on the first the program that links the computers
 * (slot 0), its pointer asked for; the shared display behind it (slot 1); a
 * task that waits (slot 2); and a hold of the display (power.sock, slot 0),
 * ready. Returns the holder. */
static int sending(int screens, struct frame **panel, struct frame **sh, struct frame **term)
{
    reset(screens, 1, 2);
    *panel = task(0, "extdisplay --send");
    *sh = desktop_fixture(1);
    *term = task(2, "term");
    (*sh)->frozen = 0;
    (*sh)->display_ready = 1;
    assert(do_open(0, panel_argv) == 0 && places[0].task == &tasks[0]);
    tell(*panel, (const char *const[]){ "hold", "2", NULL });
    tell(*panel, (const char *const[]){ "pointer?", NULL });
    int holder = power_client(0, "display-hold");
    assert(sync_display(0) == 0 && arrange_pending);
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    hears(holder, "ready");
    hears(holder, "unlocked");
    order[0] = log_[0] = said[0] = 0;
    return holder;
}

/* A screen's memory of w by h, sealed as it must be; and how it can be wrong. */
enum wrong { RIGHT, UNSEALED, SHORT, OTHER_SIZE, NO_EVENT, BLOCKING_EVENT, ONE_FD };
static void view_screen(int client, int slot, const char *numbers, unsigned w, unsigned h, enum wrong wrong)
{
    struct view_screen_header head = { .magic = VIEW_SCREEN_MAGIC, .width = w + (wrong == OTHER_SIZE), .height = h, .stride = w * 4 + 16 };
    size_t size = VIEW_SCREEN_PIXELS + (size_t)head.stride * h - (wrong == SHORT);
    char line[80];
    int fds[2] = { wrong == UNSEALED ? memfd_create("view", MFD_CLOEXEC | MFD_ALLOW_SEALING) : base_memfd_sealed("view", size, NULL),
                   wrong == NO_EVENT ? open("/dev/null", O_RDWR | O_CLOEXEC) :
                   eventfd(0, EFD_CLOEXEC | (wrong == BLOCKING_EVENT ? 0 : EFD_NONBLOCK)) };
    assert(fds[0] >= 0 && fds[1] >= 0 && (wrong != UNSEALED || ftruncate(fds[0], (off_t)size) == 0));
    assert(pwrite(fds[0], &head, sizeof head, 0) == sizeof head);
    int len = snprintf(line, sizeof line, "view-screen %s", numbers);
    assert(base_packet_send(client, line, (size_t)len, fds, wrong == ONE_FD ? 1 : 2, 0) == 0);
    power_command(slot);
    close(fds[0]);
    close(fds[1]);
}

/* The view's screen is f's, with the keyboard and the mouse, and this
 * computer's own screen the panel's still, by the lease it had. */
static int in_view(const struct frame *f, const struct frame *panel, uint32_t lessee)
{
    return f->screens == VIEW_BIT && f->nkbd == 1 && !f->frozen && focused() == f && (f->shared_display || showing(VIEW_PLACE) == f) &&
           panel->screens == 1 && panel->lessee == lessee && lessee_of[0] == lessee && !panel->nkbd && !panel->npointer;
}

/* This computer shown on another one: a screen more, where the session is. */
static void view_screen_test(void)
{
    struct frame *panel, *sh, *term;
    int holder = sending(1, &panel, &sh, &term);
    const uint32_t lessee = panel->lessee;

    /* What is no screen changes nothing. */
    static const struct { const char *numbers; enum wrong wrong; const char *answer; } bad[] = {
        { "3024 1964", RIGHT, "not W H SCALE_MILLI [extend] with two descriptors" },
        { "3024 1964 2000 1", RIGHT, "not W H SCALE_MILLI [extend] with two descriptors" },
        { "3024 1964 2000 extended", RIGHT, "not W H SCALE_MILLI [extend] with two descriptors" },
        { "-3024 1964 2000", RIGHT, "not W H SCALE_MILLI [extend] with two descriptors" },
        { "3024 1964 2000", ONE_FD, "not W H SCALE_MILLI [extend] with two descriptors" },
        { "63 1964 2000", RIGHT, "a size or scale out of range" },
        { "8192 8192 2000", RIGHT, "a size or scale out of range" },
        { "3024 1964 9000", RIGHT, "a size or scale out of range" },
        { "3024 1965 2000", RIGHT, "its header, size or seals are wrong" },
        { "3024 1964 2000", UNSEALED, "its header, size or seals are wrong" },
        { "3024 1964 2000", SHORT, "its header, size or seals are wrong" },
        { "3024 1964 2000", OTHER_SIZE, "its header, size or seals are wrong" },
        { "3024 1964 2000", NO_EVENT, "the second descriptor is not a nonblocking eventfd" },
        { "3024 1964 2000", BLOCKING_EVENT, "the second descriptor is not a nonblocking eventfd" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        char answer[128];
        snprintf(answer, sizeof answer, "error view-screen: %s", bad[i].answer);
        view_screen(holder, 0, bad[i].numbers, 3024, 1964, bad[i].wrong);
        hears(holder, answer);
    }
    int nohold = power_client(1, "view-active");
    hears(nohold, NULL);
    view_screen(nohold, 1, "3024 1964 2000", 3024, 1964, RIGHT);
    hears(nohold, "error view-screen: without a display hold");
    leaves(nohold, 1);
    says(holder, 0, "view-screen off");
    hears(holder, NULL);
    assert(view.client < 0 && !order[0] && panel->screens == 1 && panel->nkbd == 1 && focus_place == 0);
    puts("PASS a view's screen is taken from a hold only, with a size in range, sealed memory of that size and an eventfd");

    /* It appears: home there, with the keyboard and the mouse; the panel keeps its lease. */
    view_screen(holder, 0, "3024 1964 2000", 3024, 1964, RIGHT);
    hears(holder, "front host");
    hears(holder, NULL);
    assert(strstr(log_, "home:screens VIEW 0 0 1512 982\n") && strstr(log_, "home:take-view 3024 1964 2000 VIEW 0 fds 3\n"));
    tell(&home, (const char *const[]){ "pointer?", NULL });
    assert(in_view(&home, panel, lessee) && home.npointer == 2 && !strpbrk(order, "LTBSR"));
    assert(!strstr(log_, "pointer-left")); /* it goes on from there when it comes back */
    puts("PASS a view's screen shows home, focused; the program that links the computers keeps this one's");

    /* A direct program there, and another size: the same program goes on, on other memory. */
    order[0] = log_[0] = 0;
    tell(&home, (const char *const[]){ "open", "term", NULL });
    assert(places[VIEW_PLACE].task == &tasks[2] && in_view(term, panel, lessee) && !home.screens && home.frozen);
    hears(holder, NULL);
    order[0] = log_[0] = 0;
    view_screen(holder, 0, "2560 1440 1000", 2560, 1440, RIGHT);
    hears(holder, "front host");
    assert(in_view(term, panel, lessee) && !strcmp(home_waits, "term"));
    assert(strchr(order, 'r') < strchr(order, 'V') && strstr(log_, "term:take-view 2560 1440 1000 VIEW 0 fds 3\n"));
    /* The outputs here change meanwhile: nothing of that is seen there. */
    order[0] = log_[0] = 0;
    display_changed("test", 0);
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && strchr(order, 'R') && !strchr(order, 'V'));
    assert(term->screens == VIEW_BIT && panel->screens == 1 && focused() == term);
    puts("PASS a direct program runs in the view, takes another size of it, and does not hear of this computer's outputs");

    /* Home, as anywhere; at home there on to the panel, and back. A keyboard's
     * key comes once (typed, in the main loop). */
    key_action_from(K_HOME, 0);
    assert(home.screens == VIEW_BIT && home.nkbd == 1 && term->frozen && strstr(log_, "home:back term\n"));
    key_action_from(K_HOME, 0);
    assert(focus_place == 0 && panel->nkbd == 1 && !home.nkbd && home.screens == VIEW_BIT && places[0].task == &tasks[0]);
    key_action_from(K_HOME, 0);
    assert(focus_place == VIEW_PLACE && home.nkbd == 1 && !panel->nkbd && panel->screens == 1);
    tell(panel, (const char *const[]){ "home", NULL }); /* touched on its bar, or Enter there */
    assert(focus_place == VIEW_PLACE && places[0].task == &tasks[0]);
    do_switch(VIEW_PLACE, 1);
    assert(display_front == &tasks[1]); /* the ring there: home, the desktop, term; never the panel */
    do_switch(VIEW_PLACE, 1);
    assert(!display_front && places[VIEW_PLACE].task == &tasks[2] && term->screens == VIEW_BIT);
    do_switch(VIEW_PLACE, 1);
    assert(home.screens == VIEW_BIT && places[0].task == &tasks[0]);
    while (recv(holder, said, sizeof said, MSG_DONTWAIT) > 0) {}
    puts("PASS home and switching work in the view; the home key leads from home there to the panel and back");

    /* The panel is opened from home there: it is where it was. */
    tell(&home, (const char *const[]){ "open", "extdisplay", "--send", NULL });
    assert(places[0].task == &tasks[0] && focus_place == 0 && panel->nkbd == 1 && home.screens == VIEW_BIT);
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(view.client < 0 && view.memfd < 0 && !home.screens && home.frozen && panel->screens == 1 && panel->nkbd == 1);
    hears(holder, NULL);
    leaves(holder, 0);
    puts("PASS the view ends: this computer is the panel's, with the keyboard");
}

/* What was open here before is there while the view is, and here again after it. */
static void view_moves_test(void)
{
    struct frame *panel, *sh, *term;
    int holder = sending(1, &panel, &sh, &term);
    go_home(0);
    assert(do_open(0, term_argv) == 0 && term->screens == 1 && !panel->screens && !panel->frozen);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(term->screens == VIEW_BIT && places[0].task == NULL && showing(0) == panel && panel->screens == 1 && focused() == term);
    leaves(holder, 0); /* the engine has died */
    assert(arrange_pending && handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1);
    assert(places[0].task == &tasks[2] && term->screens == 1 && term->nkbd == 1 && !panel->screens && !panel->frozen && focus_place == 0);
    puts("PASS the task in use moves to the view and the panel behind it comes here; both go back when the sender dies");

    /* The panel in front when it ends stays there; what was opened in the view waits. */
    holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(do_open(-1, term_argv) == 0 && term->screens == VIEW_BIT);
    said[0] = 0;
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(places[0].task == &tasks[0] && panel->nkbd == 1 && term->frozen && place_find(PLACE_TASK, &tasks[2]) < 0 && strstr(said, "term waits"));
    puts("PASS the panel keeps its screen when the view ends; what was open there waits, as home shows it");

    /* The other computer is back: so is what was open there, the desktop as well; not what has ended or is open here. */
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(term->screens == VIEW_BIT && !term->frozen && focused() == term && places[0].task == &tasks[0] && panel->screens == 1);
    app_display = APPS_DISPLAY_ACTIVE;
    assert(do_open(-1, desktop_argv) == 0 && display_front == &tasks[1]);
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(!display_front && panel->nkbd == 1);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(display_front == &tasks[1] && sh->screens == VIEW_BIT && panel->screens == 1);
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    view_last.pid++; /* another program has its place */
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(!display_front && home.screens == VIEW_BIT);
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    app_display = APPS_DISPLAY_STOPPED;
    leaves(holder, 0);
    puts("PASS the next view begins with what the last one had in front");

    /* Two screens here: a program that was not in use stays on its own, and home is in the view alone. */
    holder = sending(2, &panel, &sh, &term);
    assert(do_open(1, term_argv) == 0 && term->screens == 2 && focus_place == 1);
    drawn_text[0] = 0;
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(term->screens == VIEW_BIT && panel->screens == 1 && !lessee_of[1] && strstr(drawn_text, "LOCachy: shown on another computer\n"));
    key_action_from(K_HOME, 0);
    assert(home.screens == VIEW_BIT && !lessee_of[1]);
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(home.screens == 2 && panel->screens == 1);
    assert(do_open(1, term_argv) == 0);
    pressed(panel, 0);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(home.screens == VIEW_BIT && term->screens == 2 && panel->screens == 1 && focused() == &home);
    nouts = 1; /* the screen term is on is unplugged: it waits, as the other is the panel's */
    display_changed("test", 0);
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && nplaces == 1 && focus_place == VIEW_PLACE);
    assert(home.screens == VIEW_BIT && panel->screens == 1 && !term->screens && places[0].task == &tasks[0]);
    leaves(holder, 0);
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    puts("PASS with several screens each keeps its program beside the view, home is in the view, and a hotplug leaves that alone");
}

/* The shared display in front in the view: the input devices, no screen here. */
static void view_desktop_test(void)
{
    struct frame *panel, *sh, *term;
    int holder = sending(1, &panel, &sh, &term);
    const uint32_t lessee = panel->lessee;
    holding = panel->cgroup; /* it shows the other computer's picture: in the way of a desktop here, not there */
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    hears(holder, "front host");
    order[0] = log_[0] = 0;
    tell(&home, (const char *const[]){ "desktop-open", NULL });
    assert(display_front == &tasks[1] && in_view(sh, panel, lessee) && !sh->lessee && !home.screens && home.frozen);
    assert(strstr(log_, "locachy-seat:input 0\n") && strstr(log_, "locachy-seat:keys 1\n") && strchr(order, 'I') && !strpbrk(order, "LTB"));
    hears(holder, "front desktop");
    assert(sync_display(0) == 0 && sh->desktop_wait); /* empty: its bar says so, and can close it */
    tell_close(sh, sh->desktop_wait);
    assert(!display_front && home.screens == VIEW_BIT && tasks[1].depth == 1);
    hears(holder, "front host");
    holding = NULL;
    puts("PASS the desktop is in front in the view by its input devices alone, beside another computer's picture here");

    /* Opened for a program, it goes home with the last one, and when they wait frozen; its session goes on for the view. */
    for (int i = 0; i < 2; i++) {
        assert(do_open(-1, desktop_argv) == 0);
        hears(holder, "front desktop");
        app_display = APPS_DISPLAY_ACTIVE;
        assert(sync_display(1) == 0 && display_front == &tasks[1] && sh->screens == VIEW_BIT);
        app_display = i ? APPS_DISPLAY_FROZEN : APPS_DISPLAY_STOPPED;
        assert(sync_display(1) == 1 && !display_front && in_view(&home, panel, lessee));
        assert(sync_display(0) == 0 && tasks[1].depth == 1 && !sh->frozen && sh->stop_deadline <= 0);
        hears(holder, "front host");
    }
    app_display = APPS_DISPLAY_STOPPED;
    puts("PASS with nothing open any more the view goes home, as a screen here does");

    assert(do_open(-1, desktop_argv) == 0);
    hears(holder, "front desktop");
    log_[0] = 0;
    tell(sh, (const char *const[]){ "master", NULL });
    assert(!strstr(log_, "master")); /* it has no screen to be one for */
    active_at = 0;
    tell(sh, (const char *const[]){ "input-activity", NULL });
    assert(active_at > 0);
    lock_after = 2;
    active_at = base_monotonic_ms() - 2500;
    assert(idle_lock_at() >= 0 && idle_lock_at() < base_monotonic_ms()); /* the compositor times nothing without the screens */
    lock_after = 600;
    /* Its keys are its own, home among them; its bindings come by its seat. */
    said[0] = 0;
    key_action_from(K_HOME, 0);
    key_action_from(K_ACT_SEARCH, 0);
    assert(display_front == &tasks[1] && !strstr(said, "search"));
    /* A touch here goes to the panel: the desktop gives back this computer's own input, keeping input-viewer for the viewer's keyboard. */
    order[0] = 0;
    pressed(panel, 0);
    assert(focus_place == 0 && sh->screens == VIEW_BIT && !sh->view_own && !sh->nkbd && panel->nkbd == 1 &&
           display_front == &tasks[1] && strchr(order, 'r') && strstr(log_, "input-viewer"));
    hears(holder, NULL);
    tell(sh, (const char *const[]){ "home", NULL });
    assert(!display_front && home.screens == VIEW_BIT && panel->nkbd == 1 && focus_place == 0);
    hears(holder, "front host");
    key_action_from(K_HOME, 0);
    assert(focus_place == VIEW_PLACE && home.nkbd == 1);
    puts("PASS the desktop in the view keeps input-viewer when the panel takes own input, and goes home from the viewer too");

    /* The seat does not take the message: again at the next look. */
    input_fail = 1;
    assert(do_open(-1, desktop_argv) == 0 && !sh->screens && display_pending);
    input_fail = 0;
    news = NULL;
    assert(handoff_step(display_refresh_at, HANDOFF_NONE) == 1 && sh->screens == VIEW_BIT && sh->nkbd == 1);
    /* The view ends with the desktop in front: it goes on behind the panel; without one it has this screen. */
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(!display_front && sh->screens == VIEW_BIT && !sh->view_own && panel->nkbd == 1);
    go_home(0);
    assert(do_open(-1, desktop_argv) == 0 && sh->screens == 1);
    order[0] = 0;
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(display_front == &tasks[1] && sh->screens == VIEW_BIT && panel->screens == 1 && strchr(order, 'r') < strchr(order, 'T'));
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(display_front == &tasks[1] && sh->screens == 1 && !panel->screens);
    leaves(holder, 0);
    puts("PASS a desktop in front moves to the view and back; opened there it stays behind the panel");

    /* The display ends: the view stays alive on home, and direct programs still work without a compositor. */
    holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    hears(holder, "front host");
    assert(do_open(-1, desktop_argv) == 0);
    hears(holder, "front desktop");
    gone(sh);
    hears(holder, "stopped");
    hears(holder, "front host");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(view.client == 0 && home.screens == VIEW_BIT && panel->screens == 1);
    assert(do_open(-1, term_argv) == 0 && term->screens == VIEW_BIT);
    /* Process 1's own page (Ctrl+Alt+Del) draws into the view's memory and Esc cancels it. */
    uint64_t before_page = view.page;
    asked_at = -1;
    person_asked(RB_AUTOBOOT);
    assert(restart_asked && view.page != before_page && !term->screens);
    key_action_from(27, 1);
    assert(!restart_asked && term->screens == VIEW_BIT);
    leaves(holder, 0);
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    puts("PASS the view outlives the shared display, runs direct programs, and shows process 1's pages");

    /* A view-hold survives the shared display failing before view-screen even arrives. */
    char *saved_comp = desktop_argv[1];
    reset(1, 0, 0);
    desktop_argv[1] = "/does-not-exist/labwc";
    holder = power_client(0, "view-hold");
    assert(sync_display(0) == 0 && !shared_display_task(DISPLAY_LIVE) && display_holds == 1 && holds_alone == 1);
    hears(holder, "stopped");
    hears(holder, NULL); /* kept open, not EOF */
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    hears(holder, "unlocked");
    hears(holder, "front host");
    assert(view.client == 0 && home.screens == VIEW_BIT && sync_display(0) == 0);
    leaves(holder, 0);
    desktop_argv[1] = saved_comp;
    puts("PASS a view-hold survives immediate compositor failure before view-screen arrives");
}

/* extdisplay_send_screens="extend": the view is one more screen of the desktop. */
static void view_extend_test(void)
{
    struct frame *panel, *sh, *term;
    int holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "1920 1080 1000 extend", 1920, 1080, RIGHT);
    hears(holder, "front host");
    assert(view.extend && home.screens == VIEW_BIT && panel->screens == 1); /* the desktop alone is on several */
    order[0] = 0;
    assert(do_open(-1, desktop_argv) == 0 && sh->screens == 1 && sh->nkbd == 1 && focused() == sh && !panel->screens && !panel->frozen);
    assert(strchr(order, 'r') < strchr(order, 'T') && !strchr(order, 'I')); /* its input comes with this screen */
    hears(holder, "front desktop");
    order[0] = 0;
    view_screen(holder, 0, "2560 1440 1000 extend", 2560, 1440, RIGHT);
    hears(holder, "front desktop");
    assert(sh->screens == 1 && !strpbrk(order, "rTI"));
    pressed(sh, 0);
    tell(sh, (const char *const[]){ "home", NULL });
    hears(holder, "front host");
    assert(!display_front && home.screens == VIEW_BIT && home.nkbd == 1 && focus_place == VIEW_PLACE && panel->screens == 1 && !panel->nkbd);

    holding = panel->cgroup; /* another computer's picture is here: the desktop is not put over it */
    assert(do_open(-1, desktop_argv) == 0 && sh->screens == VIEW_BIT && panel->screens == 1);
    hears(holder, "front desktop");
    holding = NULL;
    tell(panel, (const char *const[]){ "hold", "2", NULL });
    assert(arrange_pending && handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 1 && sh->screens == 1 && !panel->screens);
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(view.client < 0 && display_front == &tasks[1] && sh->screens == 1 && sh->nkbd == 1 && !panel->screens);
    leaves(holder, 0);
    puts("PASS with the view as one more screen the desktop is here too, not over another computer's picture, and stays when the view ends");
}

/* Locked, nothing is on it; the lock is here, and what was there is again after it. */
static void view_lock_test(void)
{
    char *lock_program = lock_argv[0];
    struct frame *panel, *sh, *term;
    lock_argv[0] = "/proc/self/exe";
    int holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    hears(holder, "front host");
    assert(do_open(-1, term_argv) == 0 && term->screens == VIEW_BIT);
    order[0] = log_[0] = 0;
    key_action_from(K_ACT_LOCK, 0);
    hears(holder, "front none");
    hears(holder, "locked");
    hears(holder, "front lock"); /* reclaim() overwrote view.memfd with own_page() before view_say_front() */
    assert(locked && locker.screens == 1 && locker.nkbd == 1 && view_locker.pid > 0 && view_locker.screens == VIEW_BIT &&
           !term->screens && term->frozen && !panel->screens && showing(VIEW_PLACE) == &view_locker && !view.session);
    assert(strchr(order, 'V'));
    struct pollfd vl = { .fd = view_locker.ctl, .events = POLLIN };
    assert(poll(&vl, 1, 2000) == 1 && message(&view_locker) == 0);
    hears(holder, NULL);
    order[0] = log_[0] = 0;
    view_screen(holder, 0, "2560 1440 1000", 2560, 1440, RIGHT); /* the window there is resized meanwhile */
    hears(holder, "front lock");
    assert(strchr(order, 'V') && locker.nkbd == 1 && strstr(log_, ":take-view 2560 1440 1000 VIEW"));
    key_action_from(K_HOME, 1);
    assert(locked && places[VIEW_PLACE].task == &tasks[2]);
    /* view_locker crash while locked arms a retry. */
    kill(view_locker.pid, SIGKILL);
    waitpid(view_locker.pid, NULL, 0);
    gone(&view_locker);
    assert(view_locker.pid == 0 && view_lock_at > 0);
    unlocked();
    hears(holder, "unlocked");
    hears(holder, "front host");
    assert(term->screens == VIEW_BIT && term->nkbd == 1 && panel->screens == 1 && focused() == term);
    assert(strstr(log_, "term:take-view 2560 1440 1000 VIEW"));
    puts("PASS locked, the view runs lock --view after front none, resizes and retries it; unlocked, all is as it was in the new size");

    /* What does not give it back does not see what is typed, nor draws there next. */
    assert(do_open(-1, desktop_argv) == 0);
    hears(holder, "front desktop");
    silent_release = 1;
    auto_lock = 1;
    assert(pending_sleep_step(base_monotonic_ms(), SLEEP_REQUEST) == 0 && locked && sleep_wait.kind == SLEEP_REQUEST);
    assert(sh->screens == VIEW_BIT && !locker.screens && handoff_deadline >= 0);
    assert(pending_sleep_step(base_monotonic_ms(), SLEEP_NONE) == 0 && sleep_wait.kind == SLEEP_REQUEST);
    sleep_wait = (struct sleep_wait){0};
    said[0] = 0;
    handoff_step(handoff_deadline + 1, HANDOFF_NONE);
    assert(killed(sh) && !killed(panel) && !killed(term) && strstr(said, "to take the view's screen back"));
    assert(!sh->screens && locker.screens == 1 && locker.nkbd == 1);
    silent_release = 0;
    unlocked();
    leaves(holder, 0);
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    puts("PASS sleep waits until the input is back, and a compositor that keeps it ends before the lock gets the keyboard");

    holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    assert(do_open(-1, term_argv) == 0 && term->screens == VIEW_BIT);
    silent_release = 1;
    order[0] = 0;
    key_action_from(K_HOME, 0);
    assert(term->release_deadline > 0 && !home.screens && !strchr(order, 'V'));
    handoff_step(handoff_deadline, HANDOFF_NONE);
    assert(term->frozen && !killed(term) && home.screens == VIEW_BIT && strchr(order, 'V'));
    silent_release = 0;
    leaves(holder, 0);
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    lock_argv[0] = lock_program;
    puts("PASS the view's memory goes on only once the last program has given it back or is frozen");

    /* A stopped view lock stays tracked until SIGCHLD, rather than waiting
     * for it while handling the screen's unplug event. */
    lock_argv[0] = "/proc/self/exe";
    holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    key_action_from(K_ACT_LOCK, 0);
    const pid_t view_pid = view_locker.pid;
    assert(view_pid > 0 && locked);
    leaves(holder, 0);
    assert(locked && view_locker.pid == view_pid && view_locker.stop_deadline > 0);
    siginfo_t ended;
    assert(waitid(P_PID, (id_t)view_pid, &ended, WEXITED | WNOWAIT) == 0 && ended.si_pid == view_pid);
    reap();
    links_stop_step(base_monotonic_ms());
    assert(locked && !view_locker.pid && !view_locker.stop_deadline);
    unlocked();
    lock_argv[0] = lock_program;
    puts("PASS ending a view stops its lock asynchronously and cannot unlock the local screen");
}

/* A gaming session: in a view one window of the shared display. */
static void view_gaming_test(void)
{
    struct frame *panel, *sh, *term;
    int holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "3840 2160 1000", 3840, 2160, RIGHT);
    hears(holder, "front host");
    seat_suspend_pending = 1; /* an application that cannot run beside it is still ending */
    tell(&home, (const char *const[]){ "open", gaming_argv[0], gaming_argv[1], NULL });
    assert(pending_seat_argc == 2 && !seat_window_opens && !home_waits[0] && strstr(log_, "home:back "));
    assert(sync_display(0) == 0 && !seat_window_opens);
    seat_suspend_pending = 0;
    assert(sync_display(0) == 1 && seat_window_opens == 1 && pending_seat_window);
    assert(sync_display(0) == 0 && !display_front && home.screens == VIEW_BIT && !sh->screens && desktop_watch >= 0);
    hears(holder, NULL);
    seat_window_status = 1;
    assert(sync_display(0) == 1 && !pending_seat_window && display_front == &tasks[1] && sh->screens == VIEW_BIT);
    assert(!exclusive_seat_front() && panel->screens == 1 && display_holds == 1);
    hears(holder, "front gaming");
    /* A controller is no input the compositor knows of. */
    auto_lock = 1;
    lock_after = blank_after = 2;
    active_at = blank_active_at = base_monotonic_ms() - 2500;
    assert(view_in_use() && idle_lock_at() < 0 && idle_blank_at() < 0);
    assert(sync_display(1) == 0 && display_front == &tasks[1]);
    tell(sh, (const char *const[]){ "home", NULL });
    hears(holder, "front host");
    assert(do_open(-1, gaming_argv) == 0 && seat_window_opens == 2 && sync_display(0) == 1); /* raised */
    hears(holder, "front gaming");
    seat_window_runs = 0;
    app_display = APPS_DISPLAY_DRAINING; /* SIGCHLD came first, cgroup.kill is still taking effect. */
    assert(!view_in_use() && idle_lock_at() >= 0 && sync_display(0) == 0 && display_front == &tasks[1]);
    hears(holder, NULL);
    app_display = APPS_DISPLAY_STOPPED;
    struct pollfd watched = { .fd = desktop_watch, .events = POLLIN };
    assert(eventfd_write(desktop_watch, 1) == 0 && poll(&watched, 1, 0) == 1);
    assert(sync_display(desktop_watch_drain()) == 1 && !display_front && home.screens == VIEW_BIT);
    assert(desktop_watch >= 0 && !sh->display_retained && !sh->stop_deadline);
    lock_after = 600;
    blank_after = 0;
    hears(holder, "front host");
    hears(holder, NULL);
    puts("PASS a gaming session opened in a view is a window of the shared display, once what it excludes has ended; home follows it");

    seat_window_runs = 1;
    app_display = APPS_DISPLAY_ACTIVE;
    says(holder, 0, "view-screen off");
    if (arrange_pending) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    leaves(holder, 0);
    go_home(0);
    log_[0] = 0;
    assert(do_open(-1, gaming_argv) == 0 && seat_window_opens == 3 && sync_display(0) == 1 &&
           display_front == &tasks[1] && sh->screens == 1);
    puts("PASS its window outlives the view: opened again it is raised, on this computer's screens");
    char events[256];
    snprintf(events, sizeof events, "%s/cgroup.events", sh->cgroup);
    assert(base_write_file(AT_FDCWD, events, "populated 0\nfrozen 0\n") == 0);
    sh->pid = spawn_sleeper();
    seat_window_runs = 0;
    app_display = APPS_DISPLAY_DRAINING;
    assert(sync_display(0) == 0 && desktop_watch >= 0 && !sh->stop_deadline);
    app_display = APPS_DISPLAY_STOPPED;
    watched = (struct pollfd){ .fd = desktop_watch, .events = POLLIN };
    assert(eventfd_write(desktop_watch, 1) == 0 && poll(&watched, 1, 0) == 1);
    assert(sync_display(desktop_watch_drain()) == 1 && !display_front && home.screens == 1 &&
           shared_display_task(DISPLAY_STOPPING) && desktop_watch < 0);
    finish_stopping(sh);
    puts("PASS an unheld compositor stops only after its last app cgroup empties");

    holder = sending(1, &panel, &sh, &term);
    view_screen(holder, 0, "3840 2160 1000", 3840, 2160, RIGHT);
    hears(holder, "front host");
    sh->display_retained = 1; /* previously opened explicitly, then left for Home */
    seat_window_status = 0;
    tell(&home, (const char *const[]){ "open", gaming_argv[0], gaming_argv[1], NULL });
    assert(pending_seat_window && !display_front && home.screens == VIEW_BIT && sh->display_retained);
    assert(strstr(log_, "home:back ") && !home_waits[0]);
    seat_window_status = -1;
    seat_window_runs = 0;
    app_display = APPS_DISPLAY_STOPPED;
    assert(sync_display(0) == 0 && !pending_seat_window && !display_front && home.screens == VIEW_BIT);
    hears(holder, NULL);
    seat_window_status = 0;
    assert(do_open(-1, gaming_argv) == 0 && pending_seat_window);
    seat_window_status = 1;
    assert(sync_display(0) == 1 && !sh->display_retained);
    hears(holder, "front gaming");
    go_home(-1);
    hears(holder, "front host");
    assert(do_open(-1, desktop_argv) == 0);
    sh->display_retained = 1;
    hears(holder, "front gaming");
    assert(do_open(-1, gaming_argv) == 0 && sync_display(0) == 1 && sh->display_retained);
    go_home(-1);
    hears(holder, "front host");
    seat_window_refused = 1;
    log_[0] = 0;
    assert(do_open(-1, gaming_argv) < 0 && !display_front && home.screens == VIEW_BIT);
    assert(strstr(log_, "home:ended /usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session -1\n"));
    assert(do_open(-1, (char *[]){ "/usr/local/bin/locachy-seat", "/usr/bin/cage", NULL }) < 0 && !exclusive_seat_front());
    hears(holder, NULL);
    seat_window_refused = 0;
    seat_window_status = 0;
    assert(do_open(-1, gaming_argv) == 0 && pending_seat_window);
    leaves(holder, 0);
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    seat_window_status = 1; /* late map is not a request for the local screen */
    assert(!pending_seat_window && sync_display(0) == 0 && !display_front);
    puts("PASS a failed or disconnected View launch never takes the screen from Home");

    /* An exclusive session that was here first: it stays, with this computer's
     * keyboard and mouse; home is in the view, with the viewer's. */
    holder = sending(1, &panel, &sh, &term);
    kbd_count = 2;
    ndev = 3;
    viewer_files[0] = "kbd1";
    viewer_files[1] = "event2";
    struct frame *game = task(3, "/usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session");
    game->seat = 1;
    assert(do_open(-1, gaming_argv) == 0 && exclusive_seat_front() && game->screens == 1 && !panel->screens);
    order[0] = log_[0] = 0;
    view_screen(holder, 0, "3840 2160 1000", 3840, 2160, RIGHT);
    hears(holder, "front host");
    tell(&home, (const char *const[]){ "pointer?", NULL });
    assert(game->screens == 1 && !game->frozen && exclusive_seat_front() && home.screens == VIEW_BIT && home.nkbd == 1 && home.npointer == 1);
    assert(input_match_fd(&(struct input_match_list){ .rules = { { 6, 0x4C43, 0x5649 } }, .count = 1 }, home.kbd[0]) &&
           !strcmp(home.pointer_paths[0], "/dev/input/event2") && !strpbrk(order, "TB"));
    assert(do_open(VIEW_PLACE, term_argv) == 0 && term->screens == VIEW_BIT && game->screens == 1);
    key_action_from(K_HOME, 0); /* here: the game's */
    assert(term->screens == VIEW_BIT);
    key_action_from(K_HOME, 1);
    assert(home.screens == VIEW_BIT && game->screens == 1);
    assert(sync_display(0) == 0 && !sh->frozen);
    leaves(holder, 0);
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    assert(game->screens == 1 && !home.screens && focus_place == 0);
    puts("PASS an exclusive session stays on this computer's screens with its devices; the view has home and the viewer's");
}

/* The viewer's own keyboard and pointer are the view's, wherever this computer's are. */
static void viewer_devices_test(void)
{
    struct frame *panel, *sh, *term;
    int holder = sending(1, &panel, &sh, &term);
    kbd_count = 2;
    ndev = 3;
    viewer_files[0] = "kbd1";
    viewer_files[1] = "event2";
    view_screen(holder, 0, "1920 1080 1000", 1920, 1080, RIGHT);
    tell(&home, (const char *const[]){ "pointer?", NULL });
    assert(home.nkbd == 2 && home.npointer == 3 && !panel->nkbd && !panel->npointer);
    log_[0] = 0;
    pressed(panel, 0);
    assert(panel->nkbd == 1 && panel->npointer == 2 && home.nkbd == 1 && home.npointer == 1);
    assert(strstr(log_, "home:keys 1\n") && strstr(log_, "extdisplay --send:keys 1\n") && !strstr(log_, "pointer-left"));
    key_action_from(K_DEL, 1);
    assert(!restart_asked && focus_place == 0);
    assert(do_open(-1, term_argv) == 0 && term->screens == VIEW_BIT);
    pressed(panel, 0);
    key_action_from(K_HOME, 1);
    assert(home.screens == VIEW_BIT && home.nkbd == 1 && focus_place == 0 && panel->nkbd == 1);
    key_action_from(K_HOME, 1); /* at home there: nobody here is taken along */
    assert(focus_place == 0 && home.screens == VIEW_BIT);
    focus_on(VIEW_PLACE);
    assert(do_open(-1, desktop_argv) == 0 && sh->screens == VIEW_BIT && sh->nkbd == 2); /* its bar reads both keyboards */
    pressed(panel, 0);
    assert(sh->screens == VIEW_BIT && !sh->view_own && sh->nkbd == 1 && panel->nkbd == 1); /* viewer keyboard alone */
    leaves(holder, 0);
    handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    puts("PASS the viewer's devices work in the view alone, also while this computer's are at the panel, and move none of these");
}

/* The two modes of the program that links to other computers share one broker:
 * opening one ends the other, which may be frozen behind home. */
static void one_link_test(void)
{
    reset(1, 1, 2);
    struct frame *other = task(0, "extdisplay"), *panel = task(1, "extdisplay --send");
    int status = 0;
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) for (;;) pause();
    other->pid = child;
    other->frozen = 1;
    other->holding = BASE_HOLD_BACKGROUND;
    said[0] = 0;
    assert(do_open(0, panel_argv) == 0 && places[0].task == &tasks[1]);
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    assert(!other->frozen && !other->holding && other->stop_deadline > base_monotonic_ms() && strstr(said, "stopping extdisplay"));
    assert(panel->stop_deadline <= 0 && links_stop_step(base_monotonic_ms()) == other->stop_deadline && !killed(other));
    /* One that does not end: once, with all it started. */
    child = fork();
    assert(child >= 0);
    if (child == 0) for (;;) pause();
    other->pid = child;
    assert(links_stop_step(other->stop_deadline) == -1 && killed(other) && other->stop_killed);
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(links_stop_step(other->stop_deadline + 1) == -1);
    other->pid = 0;
    tasks[0].depth = 0;
    puts("PASS opening one mode of the link program ends the other, thawed; one that does not end is killed");

    reset(1, 1, 2);
    assert(symlink("/proc/self/exe", "./extdisplay") == 0);
    char *a[] = { "./extdisplay", NULL };
    struct frame *base = task(0, "./extdisplay");
    struct task *old = &tasks[0];
    base_copy_z(base->name, sizeof base->name, "extdisplay");
    pid_t first = fork();
    assert(first >= 0);
    if (first == 0) for (;;) pause();
    base->pid = first;
    assert(do_open(0, a) == 0 && old == places[0].task);
    struct frame *upper = &old->f[1];
    frame(upper, "settings");
    child = fork();
    assert(child >= 0);
    if (child == 0) for (;;) pause();
    upper->pid = child;
    old->depth = 2;
    panel = task(1, "extdisplay --send");
    child = fork();
    assert(child >= 0);
    if (child == 0) for (;;) pause();
    panel->pid = child;
    assert(do_open(0, panel_argv) == 0 && base->stop_deadline > 0 && upper->stop_deadline > 0);
    assert(do_open(0, a) == 0);
    struct task *next = task_find("./extdisplay", NULL, NULL);
    assert(next && next != old && next == places[0].task && !old->key[0] && !old->open_key[0]);
    home_wait(a);
    assert(waitpid(first, &base->status, 0) == first);
    base->reaped = 1;
    gone(base);
    assert(old->depth == 2 && !base->pid);
    assert(waitpid(upper->pid, &upper->status, 0) == upper->pid);
    upper->reaped = 1;
    gone(upper);
    assert(old->depth == 0 && next == places[0].task && home_waits[0]);
    assert(waitpid(child, &panel->status, 0) == child);
    panel->reaped = 1;
    gone(panel);
    assert(unlink("./extdisplay") == 0);
    end_task(next);
    puts("PASS opening A, B, A quickly starts a new A; the old frames stop top or bottom first without answering for it");
}

/* Asynchronous stop of the shared display: screens are released before SIGTERM,
 * a stuck seat is killed at its deadline, and any new open/hold/raise arriving
 * during the stop waits until the old seat has exited cleanly. */
static void shared_display_stop_test(void)
{
    char *old_seat = desktop_argv[0], *old_comp = desktop_argv[1];
    int status = 0;

    /* 1. Release screens before SIGTERM; no SIGTERM while release is in flight. */
    reset(1, 0, 0);
    struct frame *sh = desktop_fixture(0);
    assert(do_open(-1, desktop_argv) == 0 && display_front == &tasks[0] && sh->screens == 1);
    silent_release = 1;
    sh->pid = spawn_sleeper();
    assert(sync_display(0) == 1 && !display_front && sh->screens == 1 && sh->release_deadline > 0 && sh->stop_deadline <= 0);
    assert(waitpid(sh->pid, &status, WNOHANG) == 0);
    assert(sync_display(0) == 0 && sh->stop_deadline <= 0 && waitpid(sh->pid, &status, WNOHANG) == 0);
    display_sync_due = 0;
    tell(sh, (const char *const[]){ "released", NULL });
    silent_release = 0;
    assert(display_sync_due && !sh->screens && sh->release_deadline <= 0 && home.screens == 1);
    assert(sync_display(0) == 1 && sh->stop_deadline > 0 && !shared_display_task(DISPLAY_LIVE) && shared_display_task(DISPLAY_STOPPING));
    assert(!links_stop(NULL, "lid closed")); /* lid close does not wait on a stopping shared display */
    assert(waitpid(sh->pid, &status, 0) == sh->pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    /* A stopping desktop is skipped by task switching and killed at its deadline if stuck. */
    do_switch(0, 1);
    assert(!display_front);
    sh->pid = spawn_sleeper();
    assert(links_stop_step(sh->stop_deadline - 1) == sh->stop_deadline && !killed(sh));
    assert(links_stop_step(sh->stop_deadline) == -1 && killed(sh) && sh->stop_killed);
    assert(waitpid(sh->pid, &status, 0) == sh->pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    sh->reaped = 1;
    sh->status = status;
    gone(sh);
    assert(tasks[0].depth == 0 && !shared_display_task(DISPLAY_STOPPING));
    puts("PASS shared display releases screens before SIGTERM, skips switching, and escalates to cgroup.kill at deadline");

    /* 2. A display-hold arriving during stop is preserved across gone() and starts the next display. */
    reset(1, 0, 0);
    desktop_argv[0] = "/does-not-exist/locachy-seat";
    desktop_argv[1] = "/proc/self/exe";
    sh = desktop_fixture(0);
    sh->pid = spawn_sleeper();
    assert(sync_display(0) == 1 && shared_display_task(DISPLAY_STOPPING));
    int hold = power_client(0, "display-hold");
    assert(sync_display(0) == 0 && !shared_display_task(DISPLAY_LIVE) && shared_display_task(DISPLAY_STOPPING));
    hears(hold, NULL);
    finish_stopping(sh);
    assert(!shared_display_task(DISPLAY_STOPPING) && display_holds == 1);
    hears(hold, NULL); /* our own stop must not drop a hold that arrived meanwhile */
    assert(sync_display(0) == 1 && shared_display_task(DISPLAY_LIVE) && !display_front && strstr(log_, "background 0\n"));
    struct frame *next = &shared_display_task(DISPLAY_LIVE)->f[0];
    struct pollfd child = { .fd = next->ctl, .events = POLLIN };
    assert(poll(&child, 1, 2000) == 1);
    message(next);
    hears(hold, "stopped");
    close(hold);
    puts("PASS a display-hold arriving while the shared display stops survives gone() and starts the next display");

    /* 3. desktop-open during stop defers without opening desktop_watch until the old seat exits. */
    reset(1, 0, 0);
    desktop_argv[0] = "/does-not-exist/locachy-seat";
    desktop_argv[1] = "/proc/self/exe";
    sh = desktop_fixture(0);
    sh->pid = spawn_sleeper();
    assert(sync_display(0) == 1 && shared_display_task(DISPLAY_STOPPING));
    log_[0] = 0;
    tell(&home, (const char *const[]){ "desktop-open", NULL });
    assert(pending_seat_argc == 2 && (pending_seat_flags & PENDING_SEAT_RETAIN) && desktop_watch == -1 && app_watch_opens == 1);
    assert(!strstr(log_, "home:ended "));
    assert(sync_display(0) == 0 && pending_seat_argc == 2 && !display_front);
    finish_stopping(sh);
    assert(sync_display(0) == 1 && pending_seat_argc == 0 && display_front != NULL &&
           display_front->f[0].display_retained && desktop_watch >= 0 && app_watch_opens == 2);
    next = &display_front->f[0];
    child = (struct pollfd){ .fd = next->ctl, .events = POLLIN };
    assert(poll(&child, 1, 2000) == 1);
    message(next);
    assert(!display_front && desktop_watch == -1);
    puts("PASS desktop-open during shared-display stop defers cleanly and retains the next display");

    /* 4. App raise during stop defers with stay_on_display and cancels without apps_seat_suspend(-1). */
    reset(1, 0, 0);
    desktop_argv[0] = "/does-not-exist/locachy-seat";
    desktop_argv[1] = "/proc/self/exe";
    sh = desktop_fixture(0);
    sh->pid = spawn_sleeper();
    assert(sync_display(0) == 1 && shared_display_task(DISPLAY_STOPPING));
    app_action_result = 0;
    app_display = APPS_DISPLAY_ACTIVE;
    seat_suspend_calls = 0;
    tell(&home, (const char *const[]){ "app", "open", "alpha", NULL });
    assert(pending_seat_argc == 2 && (pending_seat_flags & PENDING_SEAT_STAY) && !display_front);
    /* Active apps alone do not start a second display while stopping. */
    assert(sync_display(0) == 0 && !shared_display_task(DISPLAY_LIVE));
    finish_stopping(sh);
    assert(sync_display(0) == 1 && pending_seat_argc == 0 && display_front != NULL && display_front->f[0].stay_on_display);
    next = &display_front->f[0];
    child = (struct pollfd){ .fd = next->ctl, .events = POLLIN };
    assert(poll(&child, 1, 2000) == 1);
    message(next);

    /* Cancellation of a deferred desktop open does not touch apps_seat_suspend. */
    reset(1, 0, 0);
    sh = desktop_fixture(0);
    sh->pid = spawn_sleeper();
    assert(sync_display(0) == 1 && shared_display_task(DISPLAY_STOPPING));
    tell(&home, (const char *const[]){ "desktop-open", NULL });
    assert(pending_seat_argc == 2);
    seat_suspend_calls = 0;
    go_home(-1);
    assert(pending_seat_argc == 0 && seat_suspend_calls == 0);
    finish_stopping(sh);
    app_action_result = -1;
    desktop_argv[0] = old_seat;
    desktop_argv[1] = old_comp;
    puts("PASS app raise during stop keeps stay_on_display and cancellation does not touch exclusive-seat suspend");
}

int main(int argc, char **argv)
{
    if (strcmp(argv[0], "/proc/self/exe") == 0) {
        if (send(3, "locked", 6, 0) < 0) {}
        char buf[64];
        while (recv(3, buf, sizeof buf, 0) > 0) if (send(3, "released", 8, 0) < 0) break;
        for (;;) pause();
    }
    if (strcmp(argv[0], "./extdisplay") == 0) for (;;) pause(); /* one_link_test's started link program */
    assert(argc == 2 && mkdir(argv[1], 0700) == 0);
    snprintf(dir, sizeof dir, "%s", argv[1]); /* short and relative, as the cgroup paths are */
    hotplug();
    shared_hotplug();
    pictures();
    events();
    starting_display_home();
    switching();
    several();
    three();
    one_screen();
    waiting();
    idle_link();
    keep_awake_idle();
    idle_power();
    desktop_session();
    bar_states();
    extdisplay_caps_owner_test();
    nonblocking_release_test();
    exclusive_seat_test();
    exclusive_seat_freeze_and_x11_cleanup_test();
    exclusive_seat_defer_test();
    display_hold_test();
    view_input_test();
    view_screen_test();
    view_moves_test();
    view_desktop_test();
    view_extend_test();
    view_lock_test();
    view_gaming_test();
    viewer_devices_test();
    one_link_test();
    shared_display_stop_test();
    app_dispatch_roles_test();
    puts("ALL PASSED");
    return 0;
}
