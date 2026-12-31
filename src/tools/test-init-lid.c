/* The lid in process 1 (init.c's lid_changed: level read back, holdoff,
 * docked, refused sleeps), the lock before a sleep (the 5 s lock deadline, and the
 * lid failing closed without the lock program), the critical battery
 * (battery_check, battery_act, the trip point and the fallback look) and the
 * settings that steer them. The clocks, the lid switch (EVIOCGSW), the sleep
 * state file, poll and power-off are doubled; batteries and connectors are
 * files in a scratch directory (test-init-lid DIR). No device, no sleep.
 * Which connector is the built-in panel is the library's monitor_internal;
 * its rc.conf is DIR's (none): the build compiles base/rc.c with
 * -DRC_CONF=DIR/rc.conf. The screen, keyboard, pointer and control socket
 * stand-ins and process 1's log (say, read back) take test_ names, so the
 * base library linked beside them keeps its own. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "file-io.h"
static int fixture_read_line(const char *, char *, size_t);
static int fixture_open(const char *, int, ...);
static int fixture_write_file(int, const char *, const char *);
static ssize_t fixture_write(int, const void *, size_t);
static int fixture_close(int);
static int fixture_ioctl(int, unsigned long, ...);
static int fixture_poll(struct pollfd *, nfds_t, int);
static DIR *fixture_opendir(const char *);
static int64_t fixture_monotonic_ms(void);
static int fixture_clock_getres(clockid_t, struct timespec *);
static int fixture_klogctl(int, char *, int);
static void fixture_sync(void);
static pid_t fixture_fork(void);
#include "exec.h"
static pid_t fixture_child_spawn(const char *, char *const [], const struct base_child_setup *);
static int fixture_mkdir(const char *, mode_t);
static int fixture_kill(pid_t, int);
static int fixture_reboot(int);
static int fixture_swapoff(const char *);
static int fixture_sethostname(const char *, size_t);
static int fixture_mount(const char *, const char *, const char *, unsigned long, const void *);
static char root[1024], supply_root[1200], compute_root[1200], compute_proc[1200], compute_dev[1200], compute_cdi[1200];
#define POWER_SUPPLY_CLASS supply_root
#define COMPUTE_CGROUP_ROOT compute_root
#define COMPUTE_PROC_ROOT compute_proc
#define COMPUTE_DEV_ROOT compute_dev
#define COMPUTE_CDI_ETC compute_cdi
#define COMPUTE_CDI_RUN compute_cdi
#define open fixture_open
#define base_write_file fixture_write_file
#define cgroup_write fixture_write_file
#define base_read_line fixture_read_line
#define write fixture_write
#define close fixture_close
#define ioctl fixture_ioctl
#define poll fixture_poll
#define opendir fixture_opendir
#define base_monotonic_ms fixture_monotonic_ms
#define uptime fixture_uptime
#define clock_getres fixture_clock_getres
#define klogctl fixture_klogctl
#define sync fixture_sync
#define fork fixture_fork
#define base_child_spawn fixture_child_spawn
#define mkdir fixture_mkdir
#define kill fixture_kill
#define reboot fixture_reboot
#define swapoff fixture_swapoff
#define mount fixture_mount
#define sethostname fixture_sethostname
#define say test_say
#define screen_flush test_screen_flush
#define screen_refresh test_screen_refresh
#define screen_places test_screen_places
#define screen_lend_outputs test_screen_lend_outputs
#define screen_take_back test_screen_take_back
#define screen_drop_master test_screen_drop_master
#define keys_leds test_keys_leds
#define keys_locks test_keys_locks
#define keys_set_locks test_keys_set_locks
#define keys_caps_owner test_keys_caps_owner
#define keys_set_caps test_keys_set_caps
#define keys_lend test_keys_lend
#define keys_take_back test_keys_take_back
#define pointer_lend test_pointer_lend
#define pointer_take_back test_pointer_take_back
#define control_send test_control_send
#define control_send_fields test_control_send_fields
#define main init_main
#include "../init/init.c"
#undef main
#undef base_monotonic_ms
#undef sethostname
#undef mount
#undef swapoff
#undef reboot
#undef kill
#undef mkdir
#undef base_child_spawn
#undef fork
#undef sync
#undef klogctl
#undef clock_getres
#undef uptime
#undef opendir
#undef poll
#undef ioctl
#undef close
#undef write
#undef base_read_line
#undef base_write_file
#undef cgroup_write
#undef open

#define STATE_FD 10001
#define LID_FD 10020

static double boot_s, mono_s;
double fixture_uptime(void) { return boot_s; }
static int lid_shut, sleeps, disk_writes, poweroffs, refuse_errno, open_on_sleep = 1, polls;
static int sigterm_count, sigkill_count, caps_owner_state, caps_set_state = -1;
static pid_t last_killed_pid;
static int last_killed_sig;
static char log_text[32768];

void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(log_text);
    vsnprintf(log_text + n, sizeof log_text - n, fmt, ap);
    va_end(ap);
    n = strlen(log_text);
    if (n + 1 < sizeof log_text) {
        log_text[n] = '\n';
        log_text[n + 1] = '\0';
    }
}
/* What the handoff reaches with no program on any screen. */
void screen_flush(void) {}
int screen_refresh(void) { return 1; }
int screen_places(struct screen_output *out, int max) { (void)out; (void)max; return 0; }
int screen_lend_outputs(const char *const *names, int n, uint32_t *lessee) { (void)names; (void)n; (void)lessee; abort(); }
int screen_take_back(uint32_t lessee) { (void)lessee; return 0; }
int screen_drop_master(uint32_t lessee) { (void)lessee; return 0; }
void keys_leds(int on) { (void)on; }
int keys_locks(void) { return 0; }
void keys_set_locks(int locks) { (void)locks; }
void keys_caps_owner(int on) { caps_owner_state = !!on; }
void keys_set_caps(int on) { caps_set_state = !!on; }
int keys_lend(int *fds, int max) { (void)fds; (void)max; return 0; }
void keys_take_back(const int *fds, int n) { (void)fds; (void)n; }
int *pointer_lend(size_t *n, char (*paths)[POINTER_PATH], size_t max) { (void)paths; (void)max; *n = 0; return NULL; }
void pointer_take_back(int *fds, size_t n) { (void)fds; (void)n; }
int control_send(int sock, const char *msg, size_t len, const int *fds, int nfds)
{ (void)sock; (void)msg; (void)len; (void)fds; (void)nfds; return 0; }
int control_send_fields(int sock, const char *const *fields) { (void)sock; (void)fields; return 0; }
int apps_session_holding(const char *cgroup) { (void)cgroup; return 0; }
void apps_sessions_revoke(const char *cgroup) { (void)cgroup; }
void apps_sessions_locked(int locked) { (void)locked; }
int apps_sleep_inhibited(void) { return 0; }
int apps_stop_program(const char *program) { (void)program; return 0; }
void apps_list(char *buf, size_t size) { if (size) buf[0] = '\0'; }
int apps_display_state(void) { return APPS_DISPLAY_STOPPED; }
int apps_seat_suspend(int suspend) { (void)suspend; return 0; }
int apps_display_watch_open(void) { abort(); }
int apps_display_watch_drain(int fd) { (void)fd; abort(); }
void apps_display_ready(void) {}
void apps_tick(void) {}
int apps_request(const char *action, const char *name, const char *target, char *why, size_t size)
{ (void)action; (void)name; (void)target; if (size) why[0] = '\0'; return -1; }
int apps_window_runs(unsigned flags) { (void)flags; return 0; }
int apps_window_open(const char *program, const char *target, char *why, size_t size)
{ (void)program; (void)target; (void)why; (void)size; return -1; }

static void file_text(const char *suffix, const char *text)
{
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", root, suffix);
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}
static long long file_number(const char *suffix)
{
    char path[1400], text[64] = "";
    snprintf(path, sizeof path, "%s/%s", root, suffix);
    FILE *f = fopen(path, "r");
    assert(f && fgets(text, sizeof text, f) && fclose(f) == 0);
    return atoll(text);
}
static void directory(const char *suffix)
{
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", root, suffix);
    assert(mkdir(path, 0700) == 0);
}
static void external(int connected)
{
    file_text("drm/card0-HDMI-A-1/status", connected ? "connected\n" : "disconnected\n");
}
static void battery(const char *status, int percent)
{
    char text[32];
    file_text("power/BAT0/status", status);
    snprintf(text, sizeof text, "%d\n", percent * 500000);
    file_text("power/BAT0/energy_now", text);
    snprintf(text, sizeof text, "%d\n", percent);
    file_text("power/BAT0/capacity", text);
    file_text("power/AC/online", strcmp(status, "Discharging") == 0 ? "0\n" : "1\n");
}

static int fixture_open(const char *path, int flags, ...)
{
    char mapped[1400];
    if (!strcmp(path, "/sys/power/state")) return STATE_FD;
    if (!strncmp(path, "/sys/fs/cgroup/", 15)) {
        snprintf(mapped, sizeof mapped, "%s/%s", root, path + 15);
        return open(mapped, flags & ~O_CREAT);
    }
    if (!strncmp(path, root, strlen(root))) return open(path, flags & ~O_CREAT);
    errno = ENOENT;
    return -1;
}
static int fixture_write_file(int dirfd, const char *path, const char *text)
{
    static const char cg[] = "/sys/fs/cgroup/";
    char mapped[1400];
    if (!strcmp(path, "/sys/power/state") || !strcmp(path, "/sys/power/mem_sleep")) {
        int fd = fixture_open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return -1;
        size_t len = strlen(text);
        ssize_t n = fixture_write(fd, text, len);
        int err = n < 0 ? errno : (size_t)n != len ? EIO : 0;
        fixture_close(fd);
        if (err) { errno = err; return -1; }
        return 0;
    }
    if (!strncmp(path, cg, sizeof cg - 1)) {
        snprintf(mapped, sizeof mapped, "%s/%s", root, path + sizeof cg - 1);
        return base_write_file(dirfd, mapped, text);
    }
    return base_write_file(dirfd, path, text);
}

static int fixture_read_line(const char *path, char *out, size_t size)
{
    char mapped[1400];
    if (!strncmp(path, "/sys/class/drm/", 15)) {
        snprintf(mapped, sizeof mapped, "%s/drm/%s", root, path + 15);
    } else if (!strncmp(path, "/sys/power/", 11)) {
        snprintf(mapped, sizeof mapped, "%s/power/%s", root, path + 11);
    } else if (!strncmp(path, root, strlen(root))) {
        return base_read_line(path, out, size);
    } else {
        out[0] = '\0';
        errno = ENOENT;
        return -1;
    }
    return base_read_line(mapped, out, size);
}

static ssize_t fixture_write(int fd, const void *bytes, size_t size)
{
    if (fd != STATE_FD) return write(fd, bytes, size);
    if (size == 3 && !memcmp(bytes, "mem", 3)) {
        sleeps++;
        assert(sleeps < 20);
        if (refuse_errno) { errno = refuse_errno; return -1; }
        boot_s += 60;
        if (open_on_sleep) lid_shut = 0;
        return (ssize_t)size;
    }
    assert(size == 4 && !memcmp(bytes, "disk", 4));
    disk_writes++;
    boot_s += 600;
    lid_shut = 0;
    return (ssize_t)size;
}
static int fixture_close(int fd) { return fd >= STATE_FD ? 0 : close(fd); }
static int fixture_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    unsigned long *bits = va_arg(ap, unsigned long *);
    va_end(ap);
    assert(fd == LID_FD && _IOC_TYPE(request) == 'E' && _IOC_NR(request) == 0x1b); /* EVIOCGSW only */
    memset(bits, 0, _IOC_SIZE(request));
    if (lid_shut) bits[SW_LID / (8 * sizeof *bits)] |= 1ul << (SW_LID % (8 * sizeof *bits));
    return (int)_IOC_SIZE(request);
}
/* The lock's socket never answers: the wait runs out (the clock moves on). */
static int fixture_poll(struct pollfd *p, nfds_t n, int timeout)
{
    assert(n == 1 && timeout >= 0 && timeout <= LOCK_WAIT_MS);
    (void)p;
    polls++;
    mono_s += timeout / 1e3;
    return 0;
}
static DIR *fixture_opendir(const char *path)
{
    char mapped[1400];
    if (!strcmp(path, "/sys/class/drm")) snprintf(mapped, sizeof mapped, "%s/drm", root);
    else if (!strncmp(path, root, strlen(root))) return opendir(path);
    else { errno = ENOENT; return NULL; }
    return opendir(mapped);
}
static int64_t fixture_monotonic_ms(void) { return (int64_t)(mono_s * 1e3 + 0.5); }
static int fixture_clock_getres(clockid_t id, struct timespec *out) { (void)id; (void)out; errno = EINVAL; return -1; }
static int fixture_klogctl(int action, char *buf, int size) { (void)action; (void)buf; (void)size; return -1; }
static void fixture_sync(void) {}
static pid_t fixture_fork(void) { errno = EAGAIN; return -1; }
static pid_t fixture_child_spawn(const char *path, char *const argv[], const struct base_child_setup *setup)
{
    (void)path; (void)argv; (void)setup;
    return fixture_fork();
}
static int fixture_mkdir(const char *path, mode_t mode) { (void)path; (void)mode; errno = EACCES; return -1; }
static int fixture_kill(pid_t pid, int sig)
{
    last_killed_pid = pid;
    last_killed_sig = sig;
    if (sig == SIGTERM) sigterm_count++;
    else if (sig == SIGKILL) sigkill_count++;
    return 0;
}
static int fixture_reboot(int how) { assert(how == RB_POWER_OFF); poweroffs++; return 0; }
static int fixture_swapoff(const char *path) { (void)path; errno = EINVAL; return -1; }
static int fixture_sethostname(const char *name, size_t size) { (void)name; (void)size; return 0; }
static int fixture_mount(const char *a, const char *b, const char *c, unsigned long d, const void *e)
{ (void)a; (void)b; (void)c; (void)d; (void)e; return 0; }

static int logged(const char *text) { return strstr(log_text, text) != NULL; }
static void reset_case(void)
{
    sleeps = disk_writes = poweroffs = refuse_errno = polls = suspend_failures = 0;
    sigterm_count = sigkill_count = 0;
    last_killed_pid = 0;
    caps_owner_state = 0;
    caps_set_state = -1;
    memset(tasks, 0, sizeof tasks);
    memset(places, 0, sizeof places);
    nplaces = 0;
    focus_place = 0;
    lock_due = 0;
    pending_sleep = SLEEP_NONE;
    pending_lock_deadline = handoff_deadline = -1;
    arrange_pending = HANDOFF_NONE;
    open_on_sleep = 1;
    boot_s = 1000;
    mono_s = 100; /* past the boot holdoff */
    lid_holdoff = 30;
    lid_holdoff_until = 30 * 1e3;
    lid_check_at = hibernate_at = battery_act_at = battery_check_at = -1;
    lid_ext_deadline = 0;
    hibernate_after = 1800;
    battery_critical = 5;
    snprintf(resume_dev, sizeof resume_dev, "8:3");
    locked = 0;
    lock_argv[0] = "/nonexistent/lock";
    log_text[0] = '\0';
    lid_shut = 0;
    external(0);
    battery("Discharging", 60);
    file_text("power/BAT0/alarm", "2500000\n");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    size_t dir_len = strlen(argv[1]);
    if (strncmp(RC_CONF, argv[1], dir_len) != 0 || strcmp(RC_CONF + dir_len, "/rc.conf") != 0) {
        printf("FAIL init-lid: build it with base/rc.c and -DRC_CONF='\"%s/rc.conf\"' (it has %s)\n", argv[1],
               RC_CONF);
        return 1;
    }
    snprintf(root, sizeof root, "%s", argv[1]);
    assert(mkdir(root, 0700) == 0);
    directory("drm"); directory("drm/card0-HDMI-A-1");
    directory("power"); directory("power/BAT0"); directory("power/AC");
    directory("power/suspend_stats");
    file_text("power/suspend_stats/last_failed_dev", "\n");
    file_text("power/suspend_stats/last_failed_step", "suspend\n");
    snprintf(supply_root, sizeof supply_root, "%s/power", root);
    snprintf(compute_root, sizeof compute_root, "%s/compute-cg", root);
    snprintf(compute_proc, sizeof compute_proc, "%s/compute-proc", root);
    snprintf(compute_dev, sizeof compute_dev, "%s/compute-dev", root);
    snprintf(compute_cdi, sizeof compute_cdi, "%s/compute-cdi", root);
    file_text("power/BAT0/type", "Battery\n");
    file_text("power/BAT0/energy_full", "50000000\n");
    file_text("power/BAT0/power_now", "10000000\n");
    file_text("power/AC/type", "Mains\n");
    npfd = 1;
    pfd[0] = LID_FD;

    reset_case();
    lid_changed(1); /* the events were 1 then 0: the level is open */
    assert(!locked && sleeps == 0 && lid_check_at < 0);
    puts("PASS a bounce (closed, open again in the queue): the level is open, nothing happens");

    reset_case(); mono_s = 10; lid_shut = 1;
    lid_changed(1);
    assert(locked && sleeps == 0 && lid_check_at == 30 * 1e3);
    assert(logged("SECURITY: /nonexistent/lock is missing") && logged("within the holdoff"));
    puts("PASS closed within the boot holdoff: locked (without the lock program too: it fails closed), "
         "no sleep, looked at again at its end");
    mono_s = 30;
    lid_check_at = -1; /* the main loop, at lid_check_at */
    lid_changed(0);
    assert(sleeps == 1 && lid_check_at < 0 && hibernate_at < 0 && !lid_shut);
    puts("PASS the holdoff over, the lid still closed: it sleeps; woken by opening it, nothing more is due");

    reset_case(); lid_shut = 1; external(1); hibernate_at = boot_s - 100; /* from a sleep before it was docked */
    lid_changed(1);
    assert(locked && sleeps == 0 && logged("another screen connected: not sleeping") && hibernate_at < 0);
    locked = 0; /* unlocked on the other screen */
    lid_changed(0); /* a display change, the screen still there */
    assert(!locked && sleeps == 0);
    external(0);
    lid_changed(0); /* the screen gone */
    assert(locked && sleeps == 1 && logged("the lid is closed, no other screen"));
    assert(disk_writes == 0); /* the old deadline dropped while docked: asleep, not hibernated */
    puts("PASS docked: locked at the closing, up, an old deadline dropped; a display change with it still there "
         "changes nothing; with it gone, locked and asleep");

    /* A view counts as another screen: lid close locks without sleeping, notifies a holding link with SIGURG,
     * and ending the view with the lid still closed waits lid_holdoff before sleeping. */
    {
        int pair[2];
        assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0);
        reset_case(); lid_shut = 1; lid_holdoff = 20;
        power_fds[0] = pair[0];
        view.client = 0;
        assert(docked() == 1);
        tasks[0].depth = 1;
        snprintf(tasks[0].f[0].name, sizeof tasks[0].f[0].name, "extdisplay");
        tasks[0].f[0].pid = 4321;
        tasks[0].f[0].holding = BASE_HOLD_LINK;
        lid_changed(1);
        assert(locked && sleeps == 0 && logged("another screen connected: not sleeping"));
        assert(last_killed_pid == 4321 && last_killed_sig == SIGURG);
        tasks[0].depth = 0;
        view_end();
        assert(lid_check_at == mono_s * 1e3 + 20e3);
        mono_s += 3;
        lid_changed(0); /* an unrelated graphics/udev event cannot shorten the holdoff */
        assert(sleeps == 0 && lid_check_at == lid_holdoff_until && lid_check_at == (mono_s + 17) * 1e3);
        mono_s += 17;
        lid_check_at = -1;
        lid_changed(0);
        assert(sleeps == 1);
        close(pair[0]);
        close(pair[1]);
        power_fds[0] = -1;
    }
    puts("PASS a view counts as docked on lid close, signals a holding link, and waits lid_holdoff when the view ends");

    reset_case(); lid_shut = 1; refuse_errno = EBUSY;
    lid_changed(1);
    assert(sleeps == 1 && suspend_failures == 1 && disk_writes == 0 && lid_check_at == mono_s * 1e3 + 30e3);
    assert(logged("cannot sleep: Device or resource busy"));
    assert(logged("device \"\", errno -1, step \"suspend\""));
    lid_check_at = -1;
    mono_s += 30;
    lid_changed(0);
    assert(sleeps == 2 && disk_writes == 1 && suspend_failures == 0 && lid_check_at < 0);
    assert(logged("refused to suspend 2 times with the lid closed: hibernating"));
    puts("PASS a refused sleep is looked at again once, at the holdoff's end; refused again: hibernated");

    reset_case(); lid_shut = 1; refuse_errno = EIO; resume_dev[0] = '\0'; lid_holdoff = 0;
    double expect[] = { 2, 4, 8, 16, 32, 32 };
    for (int i = 0; i < 6; i++) {
        lid_check_at = -1;
        lid_changed(i == 0);
        assert(sleeps == i + 1 && disk_writes == 0 && lid_check_at == mono_s * 1e3 + expect[i] * 1e3);
        mono_s += expect[i];
    }
    puts("PASS refused again and again without a resume device: looked at 2, 4, 8, 16, then 32 s apart");
    lid_shut = 0;
    lid_changed(1);
    assert(suspend_failures == 0 && lid_check_at < 0 && logged("the lid is open"));
    puts("PASS the lid opened: nothing due, the count of refusals cleared");

    /* Under PID 1's main loop, queuing sleep never blocks on locker.ctl:
     * late "locked" triggers pending_sleep_step immediately; a hung locker
     * proceeds at pending_lock_deadline with zero blocking poll() calls. */
    {
        int pair[2];
        assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
        reset_case(); lid_holdoff = 0; lid_holdoff_until = 0; lid_shut = 1;
        locked = LOCK_STARTING;
        locker.pid = 4243;
        locker.ctl = pair[0];
        polls = 0;
        lid_changed(1);
        assert(polls == 0 && sleeps == 0 && pending_sleep == SLEEP_LID && pending_lock_deadline > fixture_monotonic_ms());
        assert(pending_sleep_step(fixture_monotonic_ms() + 100.0, SLEEP_NONE) == 0 && sleeps == 0);
        assert(send(pair[1], "locked", 6, 0) == 6);
        message(&locker);
        assert(locked == LOCK_RENDERED && pending_sleep_step(fixture_monotonic_ms() + 100.0, SLEEP_NONE) == 1);
        assert(sleeps == 1 && pending_sleep == SLEEP_NONE && polls == 0);

        reset_case(); lid_holdoff = 0; lid_holdoff_until = 0; lid_shut = 1;
        locked = LOCK_STARTING;
        locker.pid = 4244;
        locker.ctl = pair[0];
        polls = 0;
        lid_changed(1);
        assert(polls == 0 && sleeps == 0 && pending_sleep == SLEEP_LID);
        double dl = pending_lock_deadline;
        assert(pending_sleep_step(dl - 1.0, SLEEP_NONE) == 0 && sleeps == 0);
        assert(pending_sleep_step(dl + 1.0, SLEEP_NONE) == 1 && sleeps == 1 && pending_sleep == SLEEP_NONE && polls == 0);
        assert(logged("not on the screen after 5.0 s"));

        /* A requested sleep (home, power button, login1) waiting for the lock
         * when the lid closes becomes the lid's, so the lid rules apply. */
        reset_case(); lid_holdoff = 0; lid_holdoff_until = 0; lid_shut = 0;
        locked = LOCK_STARTING;
        locker.pid = 4245;
        locker.ctl = pair[0];
        assert(pending_sleep_step(fixture_monotonic_ms(), SLEEP_REQUEST) == 0 && pending_sleep == SLEEP_REQUEST);
        lid_shut = 1;
        lid_changed(1);
        assert(pending_sleep == SLEEP_LID && sleeps == 0);
        locker.pid = 0;
        locker.ctl = -1;
        close(pair[0]);
        close(pair[1]);
    }
    puts("PASS main-loop lid sleep never blocks on locker: late locked acts immediately and hung locker proceeds at 5 s; "
         "a lid closed while a requested sleep waits makes it the lid's");

    reset_case(); battery("Discharging", 4);
    battery_check();
    assert(battery_act_at == mono_s * 1e3 + BATTERY_ACTION_MS && logged("battery critical: 4 % left"));
    battery("Charging", 4);
    battery_check();
    assert(battery_act_at < 0 && logged("power is back"));
    battery("Discharging", 4);
    battery_check();
    mono_s += BATTERY_ACTION_MS / 1e3;
    battery_act();
    assert(locked && disk_writes == 1 && poweroffs == 0 && logged("battery critical: hibernating"));
    assert(battery_act_at >= 0); /* back from the image, still critical on battery: due again */
    reset_case(); battery("Discharging", 4); resume_dev[0] = '\0';
    battery_check();
    battery_act();
    assert(disk_writes == 0 && poweroffs == 1 && logged("powers off in 20 s") && logged("powering off"));
    reset_case(); battery("Discharging", 4); file_text("power/AC/online", "1\n");
    battery_check(); /* mains online, every battery discharging (a charger too weak): on battery */
    assert(battery_act_at >= 0);
    reset_case(); battery("Discharging", 4); battery_critical = 0;
    battery_check();
    assert(battery_act_at < 0 && battery_check_at < 0);
    puts("PASS critical battery: warned, 20 s, then hibernated (locked) or powered off; called off when power "
         "comes back; on mains with every battery discharging it counts; battery_critical 0: never");

    reset_case();
    battery_check();
    assert(file_number("power/BAT0/alarm") == 2500000 && battery_check_at < 0);
    battery_critical = 10;
    battery_check();
    assert(file_number("power/BAT0/alarm") == 5000000 && logged("trip point 2500000 -> 5000000"));
    puts("PASS the trip point (_BTP alarm) set to battery_critical of the full charge, only where it differs; "
         "with one, no timer");

    reset_case();
    file_text("power/BAT0/energy_now", "unavailable\n");
    file_text("power/BAT0/charge_now", "2000000\n");
    file_text("power/BAT0/charge_full", "4000000\n");
    file_text("power/BAT0/current_now", "-1000000\n");
    file_text("power/BAT0/alarm", "200000\n");
    struct batteries charge;
    batteries_read(&charge, 0);
    assert(charge.percent == 50 && charge.energy_uwh < 0 && charge.seconds == 6480);
    battery_critical = 10;
    batteries_read(&charge, 1);
    assert(file_number("power/BAT0/alarm") == 400000);
    puts("PASS charge-only pack uses native units for remaining time and the alarm");
    reset_case(); file_text("power/BAT0/alarm", "0\n"); battery("Discharging", 50);
    battery_check(); /* 25 Wh, 2.5 Wh at 5 %, 10 W: 8100 s to go, a look at half of it */
    assert(battery_check_at == mono_s * 1e3 + 4050e3);
    file_text("power/BAT0/power_now", "0\n");
    battery_check();
    assert(battery_check_at == mono_s * 1e3 + 45 * 30e3);
    battery("Discharging", 6);
    battery_check();
    assert(battery_check_at == mono_s * 1e3 + BATTERY_RECHECK_MIN_S * 1e3);
    battery("Charging", 50);
    battery_check();
    assert(battery_check_at < 0);
    file_text("power/BAT0/power_now", "10000000\n");
    puts("PASS no trip point: one look at half the time left (at least 30 s), only while discharging");

    reset_case(); auto_lock = 0; lid_shut = 1; lid_holdoff = 0; lid_holdoff_until = 0;
    lid_changed(1);
    assert(!locked && sleeps == 1 && !lid_shut);
    lock_after = 2;
    active_at = fixture_monotonic_ms() - 5000;
    assert(idle_lock_at() < 0);
    latch_lock_due();
    assert(!lock_due);
    battery("Discharging", 4);
    battery_check();
    mono_s += BATTERY_ACTION_MS / 1e3;
    battery_act();
    assert(!locked && disk_writes == 1 && poweroffs == 0);
    auto_lock = 1;
    puts("PASS auto_lock 0: lid close, sleep, idle and critical-battery hibernate leave the screen unlocked");

    struct settings_read next = { .lid_holdoff = 30, .battery_critical = 5 };
    setting("lid_holdoff", "0", &next);
    setting("battery_critical", "7", &next);
    setting("mem_sleep", "deep", &next);
    assert(next.lid_holdoff == 0 && next.battery_critical == 7 && !strcmp(next.mem_sleep, "deep"));
    file_text("rc.conf", "auto_lock=\"0\"\n");
    struct rc_idle_policy policy;
    assert(rc_idle_policy_read(&policy) == 0 && !policy.auto_lock);
    file_text("rc.conf", "auto_lock=\"0\"\nlock_mode=\"high\"\nlock_grace=\"10\"\n");
    assert(rc_idle_policy_read(&policy) == 0 && policy.lock_high && policy.auto_lock && !policy.grace_seconds);
    file_text("rc.conf", "lock_grace=\"2\"\n");
    lock_grace_until = mono_s * 1e3 + 10000;
    read_settings();
    double cap = lock_grace_until;
    assert(lock_grace == 2 && cap == mono_s * 1e3 + 2000);
    lock_grace_until -= 1000;
    read_settings();
    assert(lock_grace_until == cap - 1000); /* reloading cannot extend the deadline */
    puts("PASS shorter grace settings cap an open password-free window without extending it");
    assert(unlink(RC_CONF) == 0);
    lock_grace_until = mono_s * 1e3 + 10000;
    read_settings();
    assert(auto_lock && !lock_grace && lock_grace_until < 0);
    puts("PASS an unreadable idle policy cancels password-free grace; high threat forces locking");
    setting("lid_holdoff", "-3", &next);
    setting("lid_holdoff", "soon", &next);
    setting("battery_critical", "60", &next);
    setting("mem_sleep", "standby", &next);
    assert(next.lid_holdoff == 0 && next.battery_critical == 7 && !strcmp(next.mem_sleep, "deep"));
    assert(logged("mem_sleep \"standby\" is none of deep, s2idle, shallow"));
    setting("mem_sleep", "", &next); /* rc.conf after the profile */
    assert(!next.mem_sleep[0]);
    puts("PASS settings: lid_holdoff, battery_critical (at most 50), mem_sleep (deep, s2idle, shallow, or the "
         "kernel's); bad values left out");

    /* Lid close force-exits extdisplay (SIGTERM, never frozen mid-exit, waits
     * for exit before suspend, bounded cgroup.kill if hung) and locks by the
     * union of lid-close and unplug/live-link-exit lock rules. */
    {
        char cg[1400], cg_kill[1450], cg_freeze[1450];
        const char *cg_virtual = "/sys/fs/cgroup/extcg";
        snprintf(cg, sizeof cg, "%s/extcg", root);
        assert(mkdir(cg, 0700) == 0);
        snprintf(cg_kill, sizeof cg_kill, "%s/cgroup.kill", cg);
        snprintf(cg_freeze, sizeof cg_freeze, "%s/cgroup.freeze", cg);
        file_text("extcg/cgroup.kill", "0\n");
        file_text("extcg/cgroup.freeze", "0\n");

        /* 1. Normal lid close with live extdisplay: SIGTERM, unlocked -> locked,
         *    does not freeze extdisplay, waits for exit, then suspends. */
        reset_case();
        lid_shut = 1;
        nplaces = 1;
        places[0].task = &tasks[0];
        tasks[0].depth = 1;
        struct frame *ext = &tasks[0].f[0];
        snprintf(ext->name, sizeof ext->name, "extdisplay");
        snprintf(ext->cgroup, sizeof ext->cgroup, "%s", cg_virtual);
        ext->pid = 7777;
        ext->holding = 1;
        ext->caps_owned = 1;
        ext->screens = 1;
        caps_owner_state = 1;
        lid_changed(1);
        assert(sigterm_count == 1 && last_killed_pid == 7777 && sigkill_count == 0);
        assert(!ext->holding && !ext->caps_owned && !caps_owner_state && ext->stop_deadline > fixture_monotonic_ms());
        assert(locked && sleeps == 0 && lid_check_at > fixture_monotonic_ms());
        frame_set_frozen(ext, 1); /* must not freeze while stopping on lid close */
        assert(!ext->frozen && file_number("extcg/cgroup.freeze") == 0);
        /* Once extdisplay exits, the next lid check suspends cleanly. */
        ext->pid = 0;
        tasks[0].depth = 0;
        places[0].task = NULL;
        handoff_step(fixture_monotonic_ms(), HANDOFF_ARRANGE);
        lid_changed(0);
        assert(sleeps == 1 && !lid_shut);

        /* 2. Hung extdisplay ignoring SIGTERM escalates once to cgroup.kill + SIGKILL. */
        reset_case();
        file_text("extcg/cgroup.kill", "0\n");
        lid_shut = 1;
        tasks[0].depth = 1;
        ext = &tasks[0].f[0];
        snprintf(ext->name, sizeof ext->name, "extdisplay");
        snprintf(ext->cgroup, sizeof ext->cgroup, "%s", cg_virtual);
        ext->pid = 7778;
        ext->holding = 1;
        lid_changed(1);
        assert(sigterm_count == 1 && sigkill_count == 0 && file_number("extcg/cgroup.kill") == 0);
        mono_s += (LINKS_STOP_MS / 1e3) + 0.1;
        lid_changed(0);
        assert(sigkill_count == 1 && last_killed_pid == 7778 && file_number("extcg/cgroup.kill") == 1);
        lid_changed(0);
        assert(sigkill_count == 1); /* escalated once, no spam */

        /* 3. Docked and within holdoff: lid close still force-stops extdisplay without sleeping. */
        reset_case();
        file_text("drm/card0-HDMI-A-1/status", "connected\n");
        lid_shut = 1;
        tasks[0].depth = 1;
        ext = &tasks[0].f[0];
        snprintf(ext->name, sizeof ext->name, "extdisplay");
        snprintf(ext->cgroup, sizeof ext->cgroup, "%s", cg_virtual);
        ext->pid = 7779;
        ext->holding = 1;
        lid_changed(1);
        assert(sigterm_count == 1 && locked && sleeps == 0 && lid_check_at > fixture_monotonic_ms());
        file_text("drm/card0-HDMI-A-1/status", "disconnected\n");

        reset_case();
        lid_holdoff_until = fixture_monotonic_ms() + 10000;
        lid_shut = 1;
        tasks[0].depth = 1;
        ext = &tasks[0].f[0];
        snprintf(ext->name, sizeof ext->name, "extdisplay");
        snprintf(ext->cgroup, sizeof ext->cgroup, "%s", cg_virtual);
        ext->pid = 7780;
        ext->holding = 1;
        lid_changed(1);
        assert(sigterm_count == 1 && locked && sleeps == 0 && lid_check_at <= fixture_monotonic_ms() + 100);

        /* 4. Union of lock rules:
         *    - auto_lock=0: extdisplay still stops, screen stays unlocked;
         *    - edge=0 with live-link idle lock due: latches lock_due before stopping and locks. */
        reset_case();
        auto_lock = 0;
        lid_shut = 1;
        tasks[0].depth = 1;
        ext = &tasks[0].f[0];
        snprintf(ext->name, sizeof ext->name, "extdisplay");
        snprintf(ext->cgroup, sizeof ext->cgroup, "%s", cg_virtual);
        ext->pid = 7781;
        ext->holding = 1;
        lid_changed(1);
        assert(sigterm_count == 1 && !locked && sleeps == 0);
        ext->pid = 0;
        tasks[0].depth = 0;
        lid_changed(0);
        assert(!locked && sleeps == 1);

        reset_case();
        auto_lock = 1;
        lock_after = 5;
        active_at = fixture_monotonic_ms() - 10000;
        file_text("drm/card0-HDMI-A-1/status", "connected\n");
        lid_shut = 1;
        nplaces = 1;
        places[0].task = &tasks[0];
        tasks[0].depth = 1;
        ext = &tasks[0].f[0];
        snprintf(ext->name, sizeof ext->name, "extdisplay");
        snprintf(ext->cgroup, sizeof ext->cgroup, "%s", cg_virtual);
        ext->pid = 7782;
        ext->holding = 1;
        ext->screens = 1;
        lid_changed(0); /* docked, already closed: a device change leaves the live link alone */
        assert(sigterm_count == 0 && !locked && sleeps == 0);
        file_text("drm/card0-HDMI-A-1/status", "disconnected\n");
        lid_changed(0); /* undocked now: latch the idle lock before stopping the link */
        assert(sigterm_count == 1 && locked && sleeps == 0);

        assert(unlink(cg_kill) == 0 && unlink(cg_freeze) == 0 && rmdir(cg) == 0);
        puts("PASS lid close force-stops extdisplay (graceful SIGTERM, bounded cgroup.kill, never frozen) and locks by union");
    }

    /* Lid close with a compute container: active session locks and holds sleep until idle;
     * an idle systemd compute container suspends immediately. */
    {
        const char *cdirs[] = {
            "compute-cg", "compute-cg/env-train", "compute-cg/env-train/podman",
            "compute-cg/env-train/podman/libpod-1", "compute-cg/env-train/podman/libpod-1/init.scope",
            "compute-cg/env-train/podman/libpod-1/system.slice",
            "compute-cg/env-train/podman/libpod-1/user.slice",
            "compute-cg/env-train/podman/libpod-1/user.slice/user-1000.slice",
            "compute-cg/env-train/podman/libpod-1/user.slice/user-1000.slice/session-c1.scope",
        };
        char p[1400];
        for (size_t i = 0; i < sizeof cdirs / sizeof *cdirs; i++) {
            snprintf(p, sizeof p, "%s/%s", root, cdirs[i]);
            assert(mkdir(p, 0700) == 0);
        }
        file_text("compute-cg/env-train/cgroup.events", "populated 1\nfrozen 0\n");
        file_text("compute-cg/env-train/podman/libpod-1/user.slice/cgroup.events", "populated 1\nfrozen 0\n");
        file_text("compute-cg/env-train/podman/libpod-1/user.slice/user-1000.slice/cgroup.events", "populated 1\nfrozen 0\n");
        file_text("compute-cg/env-train/podman/libpod-1/user.slice/user-1000.slice/session-c1.scope/cgroup.events",
                  "populated 1\nfrozen 0\n");
        reset_case();
        lid_shut = 1;
        lid_changed(1);
        assert(locked && sleeps == 0 && lid_check_at > 0 && logged("inhibited by active compute environment"));
        file_text("compute-cg/env-train/podman/libpod-1/user.slice/cgroup.events", "populated 0\nfrozen 0\n");
        mono_s += 5;
        lid_check_at = -1;
        lid_changed(0);
        assert(sleeps == 1);
        const char *cfiles[] = {
            "compute-cg/env-train/podman/libpod-1/user.slice/user-1000.slice/session-c1.scope/cgroup.events",
            "compute-cg/env-train/podman/libpod-1/user.slice/user-1000.slice/cgroup.events",
            "compute-cg/env-train/podman/libpod-1/user.slice/cgroup.events",
            "compute-cg/env-train/cgroup.events",
        };
        for (size_t i = 0; i < sizeof cfiles / sizeof *cfiles; i++) {
            snprintf(p, sizeof p, "%s/%s", root, cfiles[i]);
            assert(unlink(p) == 0);
        }
        for (size_t i = sizeof cdirs / sizeof *cdirs; i-- > 0;) {
            snprintf(p, sizeof p, "%s/%s", root, cdirs[i]);
            assert(rmdir(p) == 0);
        }
        puts("PASS lid close: active compute container locks and inhibits sleep; idle systemd compute allows sleep");
    }

    char path[1400];
    const char *files[] = { "drm/card0-HDMI-A-1/status", "power/BAT0/type", "power/BAT0/charge_now",
                            "power/BAT0/charge_full", "power/BAT0/current_now", "power/BAT0/energy_full",
                            "power/BAT0/power_now", "power/BAT0/alarm", "power/BAT0/status",
                            "power/BAT0/energy_now", "power/BAT0/capacity", "power/AC/online", "power/AC/type",
                            "power/suspend_stats/last_failed_dev", "power/suspend_stats/last_failed_step" };
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        snprintf(path, sizeof path, "%s/%s", root, files[i]);
        assert(unlink(path) == 0);
    }
    const char *dirs[] = { "drm/card0-HDMI-A-1", "drm", "power/BAT0", "power/AC", "power/suspend_stats", "power" };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(path, sizeof path, "%s/%s", root, dirs[i]);
        assert(rmdir(path) == 0);
    }
    assert(rmdir(root) == 0);
    puts("PASS the lid, the lock before a sleep and the critical battery in process 1");
    return 0;
}
