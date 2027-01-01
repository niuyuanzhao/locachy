/* Process 1's power controls, settings and first boot session. Link the base
 * library; pass an empty scratch directory. Use real configuration files, job
 * markers and seqpacket sockets, but no actual display, children or power I/O. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "exec.h"
#include "file-io.h"
#include "labwc-config.h"

static const char rc_path[] = "rc.conf", job_path[] = "job-cgroups", jobs_dir[] = "jobs",
                  hook_dir[] = "no-hooks", socket_path[] = "power.sock", supply_path[] = "no-power-supplies",
                  compute_cg[] = "compute-cgroups", compute_proc[] = "compute-proc",
                  compute_dev[] = "compute-dev", compute_cdi[] = "compute-cdi";
static double fixture_uptime(void);
static int64_t fixture_monotonic_ms(void);
static int fixture_open(const char *, int, ...);
static ssize_t fixture_write(int, const void *, size_t);
static int fixture_close(int);
static int fixture_read_line(const char *, char *, size_t);
static int fixture_rc_read(void (*)(const char *, const char *, void *), void *);
static int fixture_rc_get(const char *, char *, size_t);
static int fixture_idle_policy(struct rc_idle_policy *);
static int fixture_access(const char *, int);
static int fixture_mkdir(const char *, mode_t);
static int fixture_chmod(const char *, mode_t);
static int fixture_sethostname(const char *, size_t);
static int fixture_klogctl(int, char *, int);
static void fixture_sync(void);
static int fixture_kill(pid_t, int);
static pid_t fixture_fork(void);
static pid_t fixture_waitpid(pid_t, int *, int);
static pid_t fixture_child_spawn(const char *, char *const [], const struct base_child_setup *);
static int fixture_mount(const char *, const char *, const char *, unsigned long, const void *);
static int fixture_reboot(int);
static ssize_t fixture_send(int, const void *, size_t, int);

#define POWER_SUPPLY_CLASS supply_path
#define CPU_SYSFS "cpus"
#define JOBS_CGROUP job_path
#define JOBS_DIR jobs_dir
#define COMPUTE_CGROUP_ROOT compute_cg
#define COMPUTE_PROC_ROOT compute_proc
#define COMPUTE_DEV_ROOT compute_dev
#define COMPUTE_CDI_ETC compute_cdi
#define COMPUTE_CDI_RUN compute_cdi
#define SLEEP_HOOK_DIR hook_dir
#define SHUTDOWN_HOOK_DIR hook_dir
#define uptime fixture_uptime
#define base_monotonic_ms fixture_monotonic_ms
#define open fixture_open
#define write fixture_write
#define close fixture_close
static int fixture_write_file(int, const char *, const char *);
#define base_write_file fixture_write_file
#define base_read_line fixture_read_line
#define rc_read fixture_rc_read
#define rc_get fixture_rc_get
#define rc_idle_policy_read fixture_idle_policy
#define access fixture_access
#define mkdir fixture_mkdir
#define chmod fixture_chmod
#define sethostname fixture_sethostname
#define klogctl fixture_klogctl
#define sync fixture_sync
#define kill fixture_kill
#define fork fixture_fork
#define waitpid fixture_waitpid
#define base_child_spawn fixture_child_spawn
#define mount fixture_mount
#define reboot fixture_reboot
#define send fixture_send
#define say test_say
#define screen_flush test_screen_flush
#define screen_refresh test_screen_refresh
#define screen_places test_screen_places
#define screen_lend_outputs test_screen_lend_outputs
#define screen_take_back test_screen_take_back
#define keys_leds test_keys_leds
#define keys_locks test_keys_locks
#define keys_caps_owner test_keys_caps_owner
#define keys_lend test_keys_lend
#define keys_take_back test_keys_take_back
#define pointer_take_back test_pointer_take_back
#define control_send test_control_send
#define control_send_fields test_control_send_fields
#define main init_main
#include "../init/init.c"
#undef main
#undef send
#undef reboot
#undef mount
#undef base_child_spawn
#undef waitpid
#undef fork
#undef kill
#undef sync
#undef klogctl
#undef sethostname
#undef chmod
#undef mkdir
#undef access
#undef rc_idle_policy_read
#undef rc_get
#undef rc_read
#undef base_read_line
#undef base_write_file
#undef close
#undef write
#undef open
#undef base_monotonic_ms
#undef uptime

static int64_t mono_ms = 2000;
static double boot_s;
static int suspends, reboots, how_last, short_sleep_write, inhibits, starts;
static const char *states = "freeze mem disk";
static char log_text[8192];
#define STATE_FD 10001

static double fixture_uptime(void) { return boot_s; }
static int64_t fixture_monotonic_ms(void) { return mono_ms; }
static int fixture_open(const char *path, int flags, ...)
{
    if (!strcmp(path, "/sys/power/state") && (flags & O_ACCMODE) == O_WRONLY) {
        assert((flags & (O_NOFOLLOW | O_CLOEXEC)) == (O_NOFOLLOW | O_CLOEXEC));
        return STATE_FD;
    }
    return errno = ENOENT, -1;
}
static ssize_t fixture_write(int fd, const void *p, size_t n)
{
    assert(fd == STATE_FD && n == 3 && !memcmp(p, "mem", n));
    suspends++;
    mono_ms += 3 * AGAIN_MS; /* awake: the lock, the hooks, the drivers (this clock stands while asleep) */
    if (short_sleep_write) return (ssize_t)n - 1;
    boot_s += 10;
    return (ssize_t)n;
}
static int fixture_close(int fd) { return fd == STATE_FD ? 0 : close(fd); }
static int fixture_write_file(int dirfd, const char *path, const char *text)
{
    if (!strncmp(path, CPU_SYSFS "/", sizeof CPU_SYSFS)) return base_write_file(dirfd, path, text);
    int fd = fixture_open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    size_t len = strlen(text);
    ssize_t n = fixture_write(fd, text, len);
    int err = n < 0 ? errno : (size_t)n != len ? EIO : 0;
    fixture_close(fd);
    if (err) { errno = err; return -1; }
    return 0;
}
static int fixture_read_line(const char *path, char *out, size_t size)
{
    if (!strncmp(path, CPU_SYSFS "/", sizeof CPU_SYSFS)) return base_read_line(path, out, size);
    if (strcmp(path, "/sys/power/state")) { out[0] = '\0'; return errno = ENOENT, -1; }
    return snprintf(out, size, "%s", states);
}
static int fixture_rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    return conf_read(rc_path, fn, arg);
}
static int fixture_rc_get(const char *key, char *out, size_t size)
{
    struct conf_field field = { key, out, size, 0 };
    return conf_read_fields(rc_path, &field, 1) == 0 && field.found;
}
static int fixture_idle_policy(struct rc_idle_policy *idle)
{
    *idle = (struct rc_idle_policy){ 0 }; /* test immediate sleep without a real locker */
    return 0;
}
static int fixture_access(const char *path, int how)
{
    if (how == X_OK && (!strcmp(path, desktop_argv[0]) || !strcmp(path, "/test/exclusive-session") ||
                        !strcmp(path, lock_argv[0]))) return 0;
    return errno = ENOENT, -1;
}
static int fixture_mkdir(const char *p, mode_t m) { (void)p; (void)m; return 0; }
static int fixture_chmod(const char *p, mode_t m) { (void)p; (void)m; return 0; }
static int fixture_sethostname(const char *p, size_t n) { (void)p; (void)n; return 0; }
static int fixture_klogctl(int a, char *b, int c) { (void)a; (void)b; (void)c; return -1; }
static void fixture_sync(void) {}
static int fixture_kill(pid_t p, int sig) { (void)p; (void)sig; return 0; }
static pid_t fixture_fork(void) { return 100 + ++starts; }
static pid_t fixture_waitpid(pid_t p, int *status, int flags)
{ (void)p; (void)status; (void)flags; return errno = ECHILD, -1; }
static pid_t fixture_child_spawn(const char *path, char *const argv[], const struct base_child_setup *setup)
{ (void)path; (void)argv; (void)setup; return errno = ENOENT, -1; }
static int fixture_mount(const char *a, const char *b, const char *c, unsigned long d, const void *e)
{ (void)a; (void)b; (void)c; (void)d; (void)e; return 0; }
static int fixture_reboot(int how) { reboots++; how_last = how; return 0; }
static ssize_t fixture_send(int fd, const void *buf, size_t size, int flags)
{
    for (int i = 0; i < POWER_CLIENTS; i++) {
        if (fd == power_fds[i]) assert((flags & (MSG_DONTWAIT | MSG_NOSIGNAL)) == (MSG_DONTWAIT | MSG_NOSIGNAL));
    }
    return send(fd, buf, size, flags);
}

void say(const char *fmt, ...)
{
    size_t n = strlen(log_text);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log_text + n, sizeof log_text - n, fmt, ap);
    va_end(ap);
    n = strlen(log_text);
    if (n + 1 < sizeof log_text) { log_text[n] = '\n'; log_text[n + 1] = '\0'; }
}
void screen_flush(void) {}
int screen_refresh(void) { return 1; }
int screen_places(struct screen_output *out, int max) { (void)out; (void)max; return 0; }
int screen_lend_outputs(const char *const *names, int n, uint32_t *id)
{ (void)names; (void)n; *id = 1; return open("/dev/null", O_RDONLY | O_CLOEXEC); }
int screen_take_back(uint32_t id) { (void)id; return 0; }
void keys_leds(int on) { (void)on; }
int keys_locks(void) { return 0; }
void keys_caps_owner(int on) { (void)on; }
int keys_lend(int *fds, int max) { (void)fds; (void)max; return 0; }
void keys_take_back(const int *fds, int n) { (void)fds; (void)n; }
void pointer_take_back(int *fds, size_t n) { (void)fds; (void)n; }
int control_send(int fd, const char *text, size_t n, const int *fds, int nfds)
{ (void)fd; (void)text; (void)n; (void)fds; (void)nfds; return 0; }
int control_send_fields(int fd, const char *const *f) { (void)fd; (void)f; return 0; }
int apps_session_holding(const char *cgroup) { (void)cgroup; return 0; }
void apps_sessions_revoke(const char *cgroup) { (void)cgroup; }
void apps_sessions_locked(int on) { (void)on; }
int apps_sleep_inhibited(void) { return inhibits; }
int apps_stop_program(const char *program) { (void)program; return 0; }
void apps_list(char *buf, size_t size) { if (size) buf[0] = '\0'; }
int apps_display_state(void) { return APPS_DISPLAY_STOPPED; }
int apps_seat_suspend(int on) { (void)on; return 0; }
int apps_display_watch_open(void) { return open("/dev/null", O_RDONLY | O_CLOEXEC); }
int apps_display_watch_drain(int fd) { (void)fd; return 0; }
void apps_display_ready(void) {}
void apps_tick(void) {}
int apps_request(const char *action, const char *name, const char *target, char *why, size_t size)
{ (void)action; (void)name; (void)target; if (size) why[0] = '\0'; return -1; }
int apps_window_runs(unsigned flags) { (void)flags; return 0; }
int apps_window_open(const char *program, const char *target, char *why, size_t size)
{ (void)program; (void)target; if (size) why[0] = '\0'; return -1; }

static void put_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static void expect_packet(int fd, const char *expected)
{
    char got[128];
    ssize_t n = recv(fd, got, sizeof got, MSG_DONTWAIT);
    assert(n == (ssize_t)strlen(expected) && !memcmp(got, expected, (size_t)n));
}

static void exchange(int client, int slot, const char *cmd, const char *expected)
{
    size_t n = strlen(cmd);
    assert(send(client, cmd, n, MSG_NOSIGNAL) == (ssize_t)n);
    power_command(slot);
    expect_packet(client, expected);
}

static void settings_test(void)
{
    put_file(rc_path, "power_button=\"sleep\"\nboot_session=\"desktop\"\n");
    read_settings();
    assert(!strcmp(power_button, "sleep") && !strcmp(boot_session, "desktop"));
    put_file(rc_path, "power_button=\"lock\"\nboot_session=\"gaming\"\n");
    read_settings();
    assert(!strcmp(power_button, "lock") && !strcmp(boot_session, "gaming"));
    put_file(rc_path, "power_button=\"ask\"\nboot_session=\"home\"\n");
    read_settings();
    assert(!strcmp(power_button, "ask") && !strcmp(boot_session, "home"));
    put_file(rc_path, "power_button=\"poweroff\"\nboot_session=\"gaming\"\n");
    read_settings();
    assert(!strcmp(power_button, "poweroff") && !strcmp(boot_session, "gaming"));
    put_file(rc_path, "power_button=\"ignore\"\nboot_session=\"home\"\n");
    read_settings();
    assert(!strcmp(power_button, "ignore") && !strcmp(boot_session, "home"));
    put_file(rc_path, "power_button=\"bogus\"\nboot_session=\"bogus\"\n");
    read_settings();
    assert(!strcmp(power_button, "sleep") && !strcmp(boot_session, "home"));
    assert(strstr(log_text, "power_button \"bogus\"") && strstr(log_text, "boot_session \"bogus\""));
    puts("PASS settings: valid power button and boot session choices; defaults on invalid values");
}

static void button_test(void)
{
    strcpy(power_button, "sleep");
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(sleep_wait.kind == SLEEP_REQUEST && reboots == 0);
    assert(pending_sleep_step(mono_ms, SLEEP_NONE) && suspends == 1);
    /* The press that woke it, reported once awake (cros_ec_keyb), whatever the
     * button does; another within the second does not put the second off. */
    strcpy(power_button, "poweroff");
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    strcpy(power_button, "sleep");
    mono_ms += AGAIN_MS * 3 / 5;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(sleep_wait.kind == SLEEP_NONE && suspends == 1 && reboots == 0);
    mono_ms += AGAIN_MS * 2 / 5;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(sleep_wait.kind == SLEEP_REQUEST);
    /* A sleep the kernel refused woke nothing: the next press counts at once. */
    short_sleep_write = 1;
    assert(pending_sleep_step(mono_ms, SLEEP_NONE) && suspends == 2);
    short_sleep_write = 0;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(sleep_wait.kind == SLEEP_REQUEST);
    sleep_wait = (struct sleep_wait){0};
    suspends = 1;
    puts("PASS power button: the press that woke the machine is no new request; one second later a press counts");

    mono_ms += AGAIN_MS;
    strcpy(power_button, "ignore");
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(sleep_wait.kind == SLEEP_NONE && suspends == 1 && reboots == 0 && !locked && !restart_asked);

    mono_ms += AGAIN_MS;
    strcpy(power_button, "lock");
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(locked == LOCK_STARTING && reboots == 0 && suspends == 1);
    if (locker.ctl >= 0) close(locker.ctl);
    locker = (struct frame){ .ctl = -1 };
    locked = 0;
    starts = 0;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0); /* the same press again (bounce) */
    assert(!locked && !starts);

    mono_ms += AGAIN_MS;
    strcpy(power_button, "ask");
    locked = 1;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(!restart_asked && reboots == 0);
    locked = 0;
    mono_ms += AGAIN_MS;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(restart_asked == PROMPT_POWER && reboots == 0);
    key_action_from('n', 0);
    assert(restart_asked == PROMPT_NONE && reboots == 0);
    mono_ms += AGAIN_MS;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(restart_asked == PROMPT_POWER);
    key_action_from('s', 0);
    assert(restart_asked == PROMPT_NONE && sleep_wait.kind == SLEEP_REQUEST);
    assert(pending_sleep_step(mono_ms, SLEEP_NONE) && suspends == 2);
    mono_ms += AGAIN_MS;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(restart_asked == PROMPT_POWER);
    key_action_from('r', 0);
    assert(restart_asked == PROMPT_NONE && reboots == 1 && how_last == RB_AUTOBOOT);
    mono_ms += AGAIN_MS;
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(restart_asked == PROMPT_POWER);
    key_action_from('p', 0);
    assert(restart_asked == PROMPT_NONE && reboots == 2 && how_last == RB_POWER_OFF);

    mono_ms += AGAIN_MS;
    strcpy(power_button, "poweroff");
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(reboots == 3 && how_last == RB_POWER_OFF && suspends == 2);
    suspends = 1;
    reboots = 1;
    puts("PASS power button: sleep, ignore, lock, ask (stay/sleep/restart/poweroff), debounce, and poweroff paths");
}

/* Keep awake holds off only what idleness does: the power button's sleep and
 * Home's go on as always, and it is still on after them. */
static void keep_awake_test(void)
{
    static struct frame_packet ask = { .text = "sleep", .len = sizeof "sleep" - 1 };
    keep_awake_set(1, "test");
    mono_ms += AGAIN_MS;
    strcpy(power_button, "sleep");
    key_action_from(KEYBOARD_PHYSICAL_POWER, 0);
    assert(sleep_wait.kind == SLEEP_REQUEST);
    assert(pending_sleep_step(mono_ms, SLEEP_NONE) && suspends == 2);
    dispatch(&home, &ask, DISPATCH_NORMAL);
    assert(sleep_wait.kind == SLEEP_REQUEST);
    assert(pending_sleep_step(mono_ms, SLEEP_NONE) && suspends == 3 && reboots == 1);
    assert(keep_awake);
    keep_awake_set(0, "test");
    suspends = 1;
    puts("PASS Keep awake: the power button and Home still put the machine to sleep, and it stays on after");
}

static void power_profile_test(void)
{
    /* A driver with energy preferences, one with every governor, one whose two governors are its own,
     * one with the generic governors but schedutil: never held at its lowest clock. */
    static const struct { const char *preferences, *governors; } cpu[] = {
        { "default performance balance_performance balance_power power", "performance powersave" },
        { NULL, "conservative ondemand powersave performance schedutil" }, { NULL, "performance powersave" },
        { NULL, "powersave performance ondemand" },
    };
    static const struct { const char *profile, *want[4]; } cases[] = {
        { "power", { "balance_power", "schedutil", "powersave", "ondemand" } },
        { "performance", { "performance", "performance", "performance", "performance" } },
        { "auto", { "balance_performance", "schedutil", "powersave", "ondemand" } }, /* no battery: as on AC */
    };
    char path[96], got[64];
    assert(mkdir(CPU_SYSFS, 0700) == 0 && mkdir(CPU_SYSFS "/cpu9", 0700) == 0 && mkdir(CPU_SYSFS "/cpufreq", 0700) == 0);
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, CPU_SYSFS "/cpu%d", i);
        assert(mkdir(path, 0700) == 0);
        snprintf(path, sizeof path, CPU_SYSFS "/cpu%d/cpufreq", i);
        assert(mkdir(path, 0700) == 0);
        const char *const files[][2] = {
            { "energy_performance_available_preferences", cpu[i].preferences },
            { "energy_performance_preference", cpu[i].preferences ? "default" : NULL },
            { "scaling_available_governors", cpu[i].governors }, { "scaling_governor", "untouched" },
        };
        for (size_t f = 0; f < sizeof files / sizeof *files; f++) {
            snprintf(path, sizeof path, CPU_SYSFS "/cpu%d/cpufreq/%s", i, files[f][0]);
            if (files[f][1]) put_file(path, files[f][1]);
        }
    }
    for (size_t c = 0; c < sizeof cases / sizeof *cases; c++) {
        strcpy(power_profile, cases[c].profile);
        apply_power_profile(0);
        for (int i = 0; i < 4; i++) {
            snprintf(path, sizeof path, CPU_SYSFS "/cpu%d/cpufreq/%s", i,
                     cpu[i].preferences ? "energy_performance_preference" : "scaling_governor");
            assert(base_read_line(path, got, sizeof got) > 0 && !strncmp(got, cases[c].want[i], strlen(cases[c].want[i])));
        }
        assert(base_read_line(CPU_SYSFS "/cpu0/cpufreq/scaling_governor", got, sizeof got) > 0 && !strcmp(got, "untouched"));
    }
    puts("PASS power profile: the energy preference where the driver has one, else a governor that follows the load (performance: full clock)");
}

static void socket_test(const char *job_events)
{
    struct stat st;
    power_listen_fd = base_unix_listen(socket_path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    assert(power_listen_fd >= 0 && stat(socket_path, &st) == 0);
    assert(S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    assert(fcntl(power_listen_fd, F_GETFL) & O_NONBLOCK);
    int connected = base_unix_connect(socket_path, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL);
    assert(connected >= 0);
    power_accept();
    assert((power_fds[0] >= 0) == (geteuid() == 0));
    if (power_fds[0] >= 0) power_drop(0);
    close(connected);
    close(power_listen_fd);
    power_listen_fd = -1;
    assert(unlink(socket_path) == 0);
    int request[2], subscriber[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, request) == 0);
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, subscriber) == 0);
    power_fds[0] = request[0];
    power_fds[1] = subscriber[0];
    locked = inhibits = 1;
    put_file(job_events, "populated 1\nfrozen 0\n");
    exchange(request[1], 0, "status", "ok locked=1 jobs=1 sleep_inhibited=1 can_sleep=1");
    exchange(request[1], 0, "sleep", "error screen is locked");
    exchange(request[1], 0, "reboot", "error screen is locked");
    exchange(request[1], 0, "poweroff", "error screen is locked");
    locked = 0;
    exchange(request[1], 0, "sleep", "error inhibited by active session");
    exchange(request[1], 0, "reboot", "error system job running");
    exchange(request[1], 0, "poweroff", "error system job running");
    exchange(request[1], 0, "invalid", "error unknown command");
    char oversized[70];
    memset(oversized, 'x', sizeof oversized);
    assert(send(request[1], oversized, sizeof oversized, 0) == (ssize_t)sizeof oversized);
    power_command(0);
    expect_packet(request[1], "error unknown command");
    assert(send(request[1], "sleep\0ignored", sizeof "sleep\0ignored" - 1, 0) == (ssize_t)sizeof "sleep\0ignored" - 1);
    power_command(0);
    expect_packet(request[1], "error unknown command");
    put_file(job_events, "populated 0\nfrozen 0\n");
    inhibits = 0;
    states = "freeze disk";
    exchange(request[1], 0, "status", "ok locked=0 jobs=0 sleep_inhibited=0 can_sleep=0");
    states = "freeze mem disk";
    /* Compute sleep inhibition: idle systemd env allows sleep; active SSH/sleep-inhibit blocks it;
     * shutdown-only inhibit does not inhibit sleep. */
    assert(mkdir(compute_cg, 0700) == 0 &&
           mkdir("compute-cgroups/env-idle", 0700) == 0 &&
           mkdir("compute-cgroups/env-idle/podman", 0700) == 0 &&
           mkdir("compute-cgroups/env-idle/podman/libpod-1", 0700) == 0 &&
           mkdir("compute-cgroups/env-idle/podman/libpod-1/init.scope", 0700) == 0 &&
           mkdir("compute-cgroups/env-idle/podman/libpod-1/system.slice", 0700) == 0 &&
           mkdir("compute-cgroups/env-idle/podman/libpod-1/user.slice", 0700) == 0 &&
           mkdir("compute-proc", 0700) == 0 && mkdir("compute-proc/501", 0700) == 0 &&
           mkdir("compute-proc/501/root", 0700) == 0 && mkdir("compute-proc/501/root/run", 0700) == 0 &&
           mkdir("compute-proc/501/root/run/systemd", 0700) == 0 &&
           mkdir("compute-proc/501/root/run/systemd/inhibit", 0700) == 0);
    put_file("compute-cgroups/env-idle/cgroup.events", "populated 1\nfrozen 0\n");
    put_file("compute-cgroups/env-idle/podman/libpod-1/init.scope/cgroup.procs", "501\n");
    put_file("compute-cgroups/env-idle/podman/libpod-1/user.slice/cgroup.events", "populated 0\nfrozen 0\n");
    exchange(request[1], 0, "status", "ok locked=0 jobs=0 sleep_inhibited=0 can_sleep=1");
    put_file("compute-proc/501/root/run/systemd/inhibit/1", "WHAT=shutdown\nMODE=block\n");
    exchange(request[1], 0, "status", "ok locked=0 jobs=0 sleep_inhibited=0 can_sleep=1");
    put_file("compute-proc/501/root/run/systemd/inhibit/1", "WHAT=sleep\nMODE=block\n");
    exchange(request[1], 0, "status", "ok locked=0 jobs=0 sleep_inhibited=1 can_sleep=1");
    exchange(request[1], 0, "sleep", "error inhibited by active compute environment");
    assert(unlink("compute-proc/501/root/run/systemd/inhibit/1") == 0);
    exchange(request[1], 0, "status", "ok locked=0 jobs=0 sleep_inhibited=0 can_sleep=1");
    exchange(subscriber[1], 1, "subscribe", "ok");
    exchange(request[1], 0, "sleep", "ok");
    exchange(request[1], 0, "sleep", "error sleep already in progress");
    assert(suspends == 1 && pending_sleep_step(mono_ms, SLEEP_NONE) && suspends == 2);
    expect_packet(subscriber[1], "prepare-sleep 1");
    expect_packet(subscriber[1], "prepare-sleep 0");
    short_sleep_write = 1;
    log_text[0] = '\0';
    exchange(request[1], 0, "sleep", "ok");
    assert(pending_sleep_step(mono_ms, SLEEP_NONE) && suspends == 3);
    assert(strstr(log_text, "cannot sleep:") && !strstr(log_text, "woke up after"));
    expect_packet(subscriber[1], "prepare-sleep 1");
    expect_packet(subscriber[1], "prepare-sleep 0");
    assert(reboots == 1);
    shutdown_how = RB_AUTOBOOT;
    exchange(request[1], 0, "sleep", "error shutdown in progress");
    shutdown_how = -1;
    put_file(job_events, "unreadable job state\n");
    exchange(request[1], 0, "status", "ok locked=0 jobs=1 sleep_inhibited=0 can_sleep=1");
    exchange(request[1], 0, "reboot", "error cannot confirm system job state");
    put_file(job_events, "populated 0\nfrozen 0\n");
    exchange(request[1], 0, "reboot", "ok");
    assert(reboots == 2 && how_last == RB_AUTOBOOT);
    exchange(request[1], 0, "poweroff", "ok");
    assert(reboots == 3 && how_last == RB_POWER_OFF);
    int queued = 0;
    while (send(subscriber[0], "test", 4, MSG_DONTWAIT | MSG_NOSIGNAL) == 4) assert(++queued < 10000);
    assert(queued > 0 && errno == EAGAIN);
    power_notify_sleep(1);
    assert(power_fds[1] < 0 && !power_subscribed);
    power_notify_sleep(0);
    close(subscriber[1]);
    power_drop(0);
    close(request[1]);
    puts("PASS power.sock: root-only, status, requests, refusals, and nonblocking prepare/resume on success and failure");
}

static void boot_test(void)
{
    rooted = 1;
    home = (struct frame){ .pid = 99, .ctl = -1, .screens = 1 };
    nplaces = 1;
    display_dirty = 0;
    strcpy(boot_session, "desktop");
    boot_session_start();
    assert(starts == 1 && display_front && display_front->f[0].display_retained);
    boot_session_start();
    assert(starts == 1);
    close(display_front->f[0].ctl);
    close(desktop_watch);
    desktop_watch = -1;
    memset(tasks, 0, sizeof tasks);
    display_front = NULL;
    home.screens = 0;
    arrange_pending = HANDOFF_NONE;
    display_dirty = 0;
    nplaces = 1;

    boot_session_done = 0;
    locked = 1;
    strcpy(boot_session, "gaming");
    char config[256];
    snprintf(config, sizeof config, "program_gaming=\"%s /test/exclusive-session\"\n", desktop_argv[0]);
    put_file(rc_path, config);
    boot_session_start();
    assert(!boot_session_done && starts == 1);
    unlock();
    assert(boot_session_done && starts == 2 && exclusive_seat_front());
    assert(!strcmp(display_front->key, "gaming"));
    locked = 1;
    unlock();
    assert(starts == 2);
    close(display_front->f[0].ctl);
    display_front = NULL;
    boot_session_done = 0;
    put_file(rc_path, "\n");
    boot_session_start();
    assert(boot_session_done && !display_front && starts == 2);
    assert(strstr(log_text, "init: boot_session=gaming skipped: program_gaming is not installed"));
    puts("PASS boot session: shared desktop at boot, exclusive gaming at first unlock only, missing command stays Home");
}

int main(int argc, char **argv)
{
    assert(argc == 2 && chdir(argv[1]) == 0);
    char job[sizeof job_path + sizeof "/job-1"], job_events[sizeof job + sizeof "/cgroup.events"];
    snprintf(job, sizeof job, "%s/job-1", job_path);
    snprintf(job_events, sizeof job_events, "%s/cgroup.events", job);
    assert(mkdir(job_path, 0700) == 0 && mkdir(job, 0700) == 0);
    put_file(job_events, "populated 0\nfrozen 0\n");
    settings_test();
    button_test();
    keep_awake_test();
    power_profile_test();
    socket_test(job_events);
    boot_test();
    return 0;
}
