/* Unit tests for process 1's tablet mode state machine (init/init.c):
 *   - Pure transition function tablet_step() / tablet_derive()
 *     (switch present/absent, accelerometer capability, manual on/off/toggle,
 *      tablet_disable_input off/tablet/on, tablet_ignore_lid 0/1)
 *   - Control channel "tablet" message (direct frame and seat) and K_ACT_TABLET
 *   - TABLET_STATE atomic writes on change
 *   - Built-in input suppression with deferred grab while a key is held
 *   - Lid suppression under tablet_ignore_lid and resume of lid handling when
 *     tablet mode or policy ends
 *   - MONITOR_RUNTIME_CONF change sending "rescale" to direct frames only
 *
 * Build with base/rc.c and -DRC_CONF='"DIR/rc.conf"' (linked with base library).
 * Usage: test-tablet-state DIR */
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
#include <sys/inotify.h>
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
#include "exec.h"

static int fixture_open(const char *, int, ...);
static ssize_t fixture_write(int, const void *, size_t);
static int fixture_close(int);
static int fixture_ioctl(int, unsigned long, ...);
static int fixture_poll(struct pollfd *, nfds_t, int);
static DIR *fixture_opendir(const char *);
static int64_t fixture_monotonic_ms(void);
static double fixture_uptime(void);
static int fixture_clock_getres(clockid_t, struct timespec *);
static int fixture_klogctl(int, char *, int);
static void fixture_sync(void);
static pid_t fixture_fork(void);
static pid_t fixture_child_spawn(const char *, char *const [], const struct base_child_setup *);
static int fixture_kill(pid_t, int);
static int fixture_reboot(int);
static int fixture_swapoff(const char *);
static int fixture_sethostname(const char *, size_t);
static int fixture_mount(const char *, const char *, const char *, unsigned long, const void *);
static int fixture_write_file(int, const char *, const char *);
static int fixture_event_each(int (*fn)(const char *, void *), void *arg);

static char root[1024], tablet_state_path[1200], iio_dir[1200], runtime_dir[1200];
#define TABLET_STATE_FILE tablet_state_path
#define TABLET_STATE_TEST_ALLOW 1
#define IIO_DEVICES_DIR iio_dir
#define MONITOR_RUNTIME_DIR runtime_dir
#define COMPUTE_CGROUP_ROOT "no-compute"
#define base_input_event_each fixture_event_each
#define base_write_file fixture_write_file
#define open fixture_open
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
#define keys_refresh test_keys_refresh
#define keys_lend test_keys_lend
#define keys_take_back test_keys_take_back
#define pointer_lend test_pointer_lend
#define pointer_take_back test_pointer_take_back
#define control_send test_control_send
#define control_send_fields test_control_send_fields
#define input_match_fd test_input_match_fd
#define input_suppressed_fd test_input_suppressed_fd
#define input_suppress_set test_input_suppress_set
#define main init_main
#include "../init/init.c"
#undef main
#undef input_suppress_set
#undef input_suppressed_fd
#undef input_match_fd
#undef base_monotonic_ms
#undef sethostname
#undef mount
#undef swapoff
#undef reboot
#undef kill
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
#undef base_write_file
#undef open
#undef base_input_event_each

#define STATE_FD 10001
#define LID_FD 10020

struct evdev_mock {
    int present;
    int read_fd, write_fd;
    struct input_id id;
    int is_lid;
    int is_tablet_sw;
    int sw_val;
    int key_down;
    int grabbed;
    int grab_count;
    int ungrab_count;
};
#define MOCK_NDEV 8
static struct evdev_mock devs[MOCK_NDEV];
static int fd_owner[2048]; /* fd -> dev index + 1 */

static double mono_s = 100.0;
static int lid_shut, sleeps, keys_refresh_calls, places_calls;
static char log_text[16384];
static char sent_log[4096];

static int64_t fixture_monotonic_ms(void) { return (int64_t)(mono_s * 1e3 + 0.5); }
static double fixture_uptime(void) { return mono_s; }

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

void screen_flush(void) {}
int screen_refresh(void) { return 1; }
int screen_places(struct screen_output *out, int max)
{
    places_calls++;
    if (max < 1) return 0;
    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "DSI-1");
    out->width = 1200;
    out->height = 1920;
    out->internal = 1;
    return 1;
}
int screen_lend_outputs(const char *const *names, int n, uint32_t *lessee)
{ (void)names; (void)n; (void)lessee; abort(); }
int screen_take_back(uint32_t lessee) { (void)lessee; return 0; }
int screen_drop_master(uint32_t lessee) { (void)lessee; return 0; }
void keys_leds(int on) { (void)on; }
int keys_locks(void) { return 0; }
void keys_set_locks(int locks) { (void)locks; }
void keys_caps_owner(int on) { (void)on; }
void keys_set_caps(int on) { (void)on; }
void keys_refresh(void) { keys_refresh_calls++; }
int keys_lend(int *fds, int max) { (void)fds; (void)max; return 0; }
void keys_take_back(const int *fds, int n) { (void)fds; (void)n; }
int *pointer_lend(size_t *n, char (*paths)[POINTER_PATH], size_t max) { (void)paths; (void)max; *n = 0; return NULL; }
void pointer_take_back(int *fds, size_t n) { (void)fds; (void)n; }

static void record_sent(int sock, const char *verb)
{
    size_t n = strlen(sent_log);
    snprintf(sent_log + n, sizeof sent_log - n, "%d:%s\n", sock, verb);
}

int control_send(int sock, const char *msg, size_t len, const int *fds, int nfds)
{
    (void)len; (void)fds; (void)nfds;
    record_sent(sock, msg);
    return 0;
}
int control_send_fields(int sock, const char *const *fields)
{
    record_sent(sock, fields[0]);
    return 0;
}

int apps_session_holding(const char *cgroup) { (void)cgroup; return 0; }
void apps_sessions_revoke(const char *cgroup) { (void)cgroup; }
void apps_sessions_locked(int l) { (void)l; }
int apps_sleep_inhibited(void) { return 0; }
int apps_stop_program(const char *program) { (void)program; return 0; }
void apps_list(char *buf, size_t size) { if (size) buf[0] = '\0'; }
int apps_display_state(void) { return APPS_DISPLAY_STOPPED; }
int apps_seat_suspend(int suspend) { (void)suspend; return 0; }
int apps_display_watch_open(void) { return -1; }
int apps_display_watch_drain(int fd) { (void)fd; return 0; }
void apps_display_ready(void) {}
void apps_tick(void) {}
int apps_request(const char *action, const char *name, const char *target, char *why, size_t size)
{ (void)action; (void)name; (void)target; if (size) why[0] = '\0'; return -1; }
int apps_window_runs(unsigned flags) { (void)flags; return 0; }
int apps_window_open(const char *program, const char *target, char *why, size_t size)
{ (void)program; (void)target; (void)why; (void)size; return -1; }

static struct input_match_list test_suppressed;

void test_input_suppress_set(const struct input_match_list *list)
{
    if (list) test_suppressed = *list;
    else memset(&test_suppressed, 0, sizeof test_suppressed);
}

#define base_input_bit test_input_bit_impl
#define base_evdev_sync_released test_evdev_sync_released_impl
#define input_match_parse test_input_match_parse
#define input_match_fd test_input_match_fd_impl
#define input_suppress_set test_input_suppress_set_impl
#define input_suppressed_fd test_input_suppressed_fd_impl
#define base_input_event_each test_input_event_each_impl
#define ioctl fixture_ioctl
#include "../base/input-match.c"
#undef ioctl
#undef base_input_event_each
#undef input_suppressed_fd
#undef input_suppress_set
#undef input_match_fd
#undef input_match_parse
#undef base_evdev_sync_released
#undef base_input_bit

int test_input_match_fd(const struct input_match_list *list, int fd)
{
    return test_input_match_fd_impl(list, fd);
}

int test_input_suppressed_fd(int fd)
{
    return test_input_match_fd(&test_suppressed, fd);
}

static int fixture_event_each(int (*fn)(const char *, void *), void *arg)
{
    for (int i = 0; i < MOCK_NDEV; i++) {
        if (!devs[i].present) continue;
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int rc = fn(path, arg);
        if (rc) return rc;
    }
    return 0;
}

static int fixture_open(const char *path, int flags, ...)
{
    int idx, end = 0;
    if (!strcmp(path, "/sys/power/state")) return STATE_FD;
    if (sscanf(path, "/dev/input/event%d%n", &idx, &end) == 1 && !path[end]) {
        if (idx < 0 || idx >= MOCK_NDEV || !devs[idx].present) { errno = ENOENT; return -1; }
        int fd = fcntl(devs[idx].read_fd, F_DUPFD_CLOEXEC, 0);
        assert(fd >= 0 && fd < (int)(sizeof fd_owner / sizeof *fd_owner));
        fd_owner[fd] = idx + 1;
        return fd;
    }
    return open(path, flags, 0644);
}

static ssize_t fixture_write(int fd, const void *buf, size_t size)
{
    if (fd == STATE_FD) {
        sleeps++;
        lid_shut = 0;
        return (ssize_t)size;
    }
    return write(fd, buf, size);
}

static int fixture_write_file(int dirfd, const char *path, const char *text)
{
    if (!strcmp(path, "/sys/power/state")) {
        int fd = fixture_open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return -1;
        size_t len = strlen(text);
        ssize_t n = fixture_write(fd, text, len);
        int err = n < 0 ? errno : (size_t)n != len ? EIO : 0;
        fixture_close(fd);
        if (err) { errno = err; return -1; }
        return 0;
    }
    return base_write_file(dirfd, path, text);
}
static int fixture_close(int fd)
{
    if (fd >= STATE_FD) return 0;
    if (fd >= 0 && fd < (int)(sizeof fd_owner / sizeof *fd_owner)) fd_owner[fd] = 0;
    return close(fd);
}

static void setbit(unsigned long *bits, int code)
{
    bits[code / (8 * sizeof *bits)] |= 1ul << (code % (8 * sizeof *bits));
}

static int fixture_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (fd == LID_FD) {
        if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) == _IOC_NR(EVIOCGSW(0))) {
            memset(arg, 0, _IOC_SIZE(request));
            if (lid_shut) setbit(arg, SW_LID);
            return (int)_IOC_SIZE(request);
        }
        errno = EINVAL;
        return -1;
    }
    if (fd < 0 || fd >= (int)(sizeof fd_owner / sizeof *fd_owner) || !fd_owner[fd]) {
        errno = ENOTTY;
        return -1;
    }
    struct evdev_mock *d = &devs[fd_owner[fd] - 1];
    if (!d->present) { errno = ENODEV; return -1; }
    if (request == EVIOCGVERSION) { *(int *)arg = EV_VERSION; return 0; }
    if (request == EVIOCGID) { *(struct input_id *)arg = d->id; return 0; }
    if (request == EVIOCGRAB) {
        if (arg) { d->grabbed = 1; d->grab_count++; }
        else { d->grabbed = 0; d->ungrab_count++; }
        return 0;
    }
    if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) == 0x18) { /* EVIOCGKEY */
        memset(arg, 0, _IOC_SIZE(request));
        if (d->key_down) setbit(arg, KEY_A);
        return (int)_IOC_SIZE(request);
    }
    if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) == _IOC_NR(EVIOCGSW(0))) {
        memset(arg, 0, _IOC_SIZE(request));
        if (d->is_lid && lid_shut) setbit(arg, SW_LID);
        if (d->is_tablet_sw && d->sw_val) setbit(arg, SW_TABLET_MODE);
        return (int)_IOC_SIZE(request);
    }
    if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) >= 0x20 && _IOC_NR(request) <= 0x20 + EV_MAX) {
        memset(arg, 0, _IOC_SIZE(request));
        int type = (int)_IOC_NR(request) - 0x20;
        if (type == EV_SW) {
            if (d->is_lid) setbit(arg, SW_LID);
            if (d->is_tablet_sw) setbit(arg, SW_TABLET_MODE);
        }
        return (int)_IOC_SIZE(request);
    }
    errno = EINVAL;
    return -1;
}

static int fixture_poll(struct pollfd *p, nfds_t n, int timeout)
{ (void)p; (void)n; (void)timeout; return 0; }
static DIR *fixture_opendir(const char *path)
{
    if (!strcmp(path, "/sys/class/drm")) { errno = ENOENT; return NULL; }
    return opendir(path);
}
static int fixture_clock_getres(clockid_t id, struct timespec *out) { (void)id; (void)out; errno = EINVAL; return -1; }
static int fixture_klogctl(int a, char *b, int c) { (void)a; (void)b; (void)c; return -1; }
static void fixture_sync(void) {}
static pid_t fixture_fork(void) { errno = EAGAIN; return -1; }
static pid_t fixture_child_spawn(const char *p, char *const a[], const struct base_child_setup *s)
{ (void)p; (void)a; (void)s; errno = EAGAIN; return -1; }
static int fixture_kill(pid_t pid, int sig) { (void)pid; (void)sig; return 0; }
static int fixture_reboot(int how) { (void)how; return 0; }
static int fixture_swapoff(const char *path) { (void)path; return -1; }
static int fixture_sethostname(const char *n, size_t s) { (void)n; (void)s; return 0; }
static int fixture_mount(const char *a, const char *b, const char *c, unsigned long d, const void *e)
{ (void)a; (void)b; (void)c; (void)d; (void)e; return 0; }

static void mock_add(int idx, uint16_t bus, uint16_t vendor, uint16_t product)
{
    int p[2];
    assert(pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0);
    memset(&devs[idx], 0, sizeof devs[idx]);
    devs[idx].present = 1;
    devs[idx].read_fd = p[0];
    devs[idx].write_fd = p[1];
    devs[idx].id = (struct input_id){ .bustype = bus, .vendor = vendor, .product = product };
}

static void mock_clear_all(void)
{
    while (nsuppressed) suppressed_drop_at(nsuppressed - 1);
    test_input_suppress_set(NULL);
    for (int i = 0; i < MOCK_NDEV; i++) {
        if (devs[i].present) {
            close(devs[i].read_fd);
            close(devs[i].write_fd);
        }
        memset(&devs[i], 0, sizeof devs[i]);
    }
}

static void read_tablet_file(int *active, int *capable)
{
    *active = -1;
    *capable = -1;
    struct conf_field f[] = {
        { "tablet", active, CONF_FIELD_BOOL, 0 },
        { "capable", capable, CONF_FIELD_BOOL, 0 },
    };
    assert(conf_read_fields(tablet_state_path, f, 2) == 0);
    assert(f[0].found && f[1].found);
}

static void test_pure_state_machine(void)
{
    struct tablet_state s = { .input_policy = TABLET_INPUT_TABLET };
    struct tablet_derived d = tablet_derive(&s);
    assert(!d.capable && !d.suppress_now && !d.ignore_lid_now);

    /* Accelerometer only (no hardware switch): capable=1, manual toggles work. */
    s.has_accel = 1;
    d = tablet_step(&s, TABLET_EV_RECOMPUTE);
    assert(d.capable && !s.active && !d.suppress_now && !d.ignore_lid_now);
    d = tablet_step(&s, TABLET_EV_CMD_TOGGLE);
    assert(s.active == 1 && d.suppress_now == 1 && d.ignore_lid_now == 0);
    d = tablet_step(&s, TABLET_EV_CMD_OFF);
    assert(s.active == 0 && d.suppress_now == 0);
    d = tablet_step(&s, TABLET_EV_CMD_ON);
    assert(s.active == 1 && d.suppress_now == 1);

    /* Hardware switch overrides active to the switch value. */
    s.has_switch = 1;
    d = tablet_step(&s, TABLET_EV_SWITCH_OFF);
    assert(s.active == 0 && d.capable == 1 && d.suppress_now == 0);
    d = tablet_step(&s, TABLET_EV_SWITCH_ON);
    assert(s.active == 1 && d.suppress_now == 1);

    /* Policy matrix for tablet_disable_input. */
    s.input_policy = TABLET_INPUT_OFF;
    d = tablet_step(&s, TABLET_EV_RECOMPUTE);
    assert(s.active == 1 && d.suppress_now == 0);
    s.input_policy = TABLET_INPUT_ON;
    d = tablet_step(&s, TABLET_EV_SWITCH_OFF);
    assert(s.active == 0 && d.suppress_now == 1);

    /* tablet_ignore_lid only active in tablet mode. */
    s.ignore_lid = 1;
    d = tablet_derive(&s);
    assert(s.active == 0 && d.ignore_lid_now == 0);
    d = tablet_step(&s, TABLET_EV_CMD_ON);
    assert(s.active == 1 && d.ignore_lid_now == 1);
    s.ignore_lid = 0;
    d = tablet_derive(&s);
    assert(d.ignore_lid_now == 0);

    puts("PASS tablet state machine: pure transitions, policies, capability, and lid derivation");
}

static void test_system_inputs_and_accel(void)
{
    mock_clear_all();
    mock_add(0, BUS_HOST, 0, 1);
    devs[0].is_tablet_sw = 1;
    devs[0].sw_val = 1;
    /* Place a second device past event31? Mock has 8 slots; verify SW_TABLET_MODE detection. */
    int fds[8];
    int n = system_inputs(fds, 8);
    assert(n == 1 && ntablet_sw == 1 && switch_active(tablet_sw_fds, ntablet_sw, SW_TABLET_MODE) == 1);
    devs[0].sw_val = 0;
    assert(switch_active(tablet_sw_fds, ntablet_sw, SW_TABLET_MODE) == 0);
    close(fds[0]);

    /* Accelerometer sysfs check */
    assert(base_dir_any_attr(IIO_DEVICES_DIR, "in_accel_x_raw") == 0);
    char devdir[1280], accel[1300];
    snprintf(devdir, sizeof devdir, "%s/iio:device0", iio_dir);
    assert(mkdir(devdir, 0700) == 0);
    snprintf(accel, sizeof accel, "%s/in_accel_x_raw", devdir);
    FILE *f = fopen(accel, "w");
    assert(f && fputs("12\n", f) >= 0 && fclose(f) == 0);
    assert(base_dir_any_attr(IIO_DEVICES_DIR, "in_accel_x_raw") == 1);
    assert(unlink(accel) == 0 && rmdir(devdir) == 0);
    assert(base_dir_any_attr(IIO_DEVICES_DIR, "in_accel_x_raw") == 0);
    mock_clear_all();
    puts("PASS system_inputs detects SW_TABLET_MODE and reads EVIOCGSW; IIO accel detection works");
}

static void test_suppression_deferred_grab_and_hotplug(void)
{
    mock_clear_all();
    tablet = (struct tablet_state){ .input_policy = TABLET_INPUT_TABLET, .has_accel = 1 };
    tablet_last = (struct tablet_derived){ 0 };
    tablet_state_written = 0;
    input_match_parse("usb:258a:000c", &internal_inputs);

    /* Device 0: internal keyboard (key currently down); Device 1: touch screen (not matched). */
    mock_add(0, BUS_USB, 0x258a, 0x000c);
    devs[0].key_down = 1;
    mock_add(1, BUS_I2C, 0x27c6, 0x0113);

    tablet_apply(TABLET_EV_CMD_ON, "test", 1);
    assert(nsuppressed == 1 && suppressed[0].grabbed == 0 && devs[0].grabbed == 0);
    assert(devs[1].grabbed == 0);

    /* Key released: write an event so suppressed_event drains and takes the grab. */
    devs[0].key_down = 0;
    struct input_event ev = { .type = EV_KEY, .code = KEY_A, .value = 0 };
    assert(write(devs[0].write_fd, &ev, sizeof ev) == (ssize_t)sizeof ev);
    suppressed_event(0);
    assert(suppressed[0].grabbed == 1 && devs[0].grabbed == 1 && devs[0].grab_count == 1);

    /* Hotplug a second matching interface (e.g. touchpad on same composite USB device): grabbed at once. */
    mock_add(2, BUS_USB, 0x258a, 0x000c);
    input_refresh();
    assert(nsuppressed == 2 && devs[2].grabbed == 1 && devs[1].grabbed == 0);

    /* Leave tablet mode: grabs released and devices re-lent. */
    int before_refresh = keys_refresh_calls;
    tablet_apply(TABLET_EV_CMD_OFF, "test", 1);
    assert(nsuppressed == 0 && devs[0].grabbed == 0 && devs[2].grabbed == 0);
    assert(devs[0].ungrab_count == 1 && devs[2].ungrab_count == 1);
    assert(keys_refresh_calls > before_refresh);

    int active = -1, capable = -1;
    read_tablet_file(&active, &capable);
    assert(active == 0 && capable == 1);

    mock_clear_all();
    puts("PASS built-in input suppression: deferred grab on held key, hotplug immediate grab, clean release");
}

static void test_control_dispatch_and_lid_ignore(void)
{
    mock_clear_all();
    tablet = (struct tablet_state){ .input_policy = TABLET_INPUT_OFF, .ignore_lid = 1, .has_accel = 1 };
    tablet_last = tablet_derive(&tablet);
    tablet_state_written = 0;
    npfd = 1;
    pfd[0] = LID_FD;
    lid_shut = 0;
    sleeps = 0;
    locked = 0;
    auto_lock = 1;
    lock_argv[0] = "/nonexistent/lock";
    lid_holdoff = 0;
    lid_holdoff_until = 0;
    log_text[0] = '\0';

    /* Direct frame holding a screen sends "tablet\0on". */
    struct frame direct = { .pid = 10, .ctl = 50, .screens = 1 };
    snprintf(direct.name, sizeof direct.name, "home");
    struct frame_packet pkt = { 0 };
    memcpy(pkt.text, "tablet\0on", 9);
    pkt.len = 9;
    dispatch(&direct, &pkt, DISPATCH_NORMAL);
    assert(tablet.active == 1);
    int active = -1, capable = -1;
    read_tablet_file(&active, &capable);
    assert(active == 1 && capable == 1);

    /* Lid closes while in tablet mode with tablet_ignore_lid=1: neither lock nor sleep, logged once per edge. */
    lid_shut = 1;
    lid_changed(1);
    assert(!locked && sleeps == 0 && strstr(log_text, "tablet_ignore_lid=1") != NULL);

    /* Seat frame sends "tablet\0off" -> ignore_lid_now stops being true while lid is still closed -> normal lid path runs. */
    struct frame seat = { .pid = 20, .ctl = 60, .screens = 1, .shared_display = 1 };
    snprintf(seat.name, sizeof seat.name, "locachy-seat");
    memcpy(pkt.text, "tablet\0off", 10);
    pkt.len = 10;
    dispatch(&seat, &pkt, DISPATCH_NORMAL);
    assert(tablet.active == 0 && locked == 1 && sleeps == 1);

    /* Seat frame toggles tablet mode back on even when unlocked. */
    locked = 0;
    memcpy(pkt.text, "tablet\0toggle", 13);
    pkt.len = 13;
    dispatch(&seat, &pkt, DISPATCH_NORMAL);
    assert(tablet.active == 1);

    /* K_ACT_TABLET toggles it back off on direct display. */
    display_front = NULL;
    key_action_from(K_ACT_TABLET, 0);
    assert(tablet.active == 0);

    puts("PASS control dispatch (direct + seat), K_ACT_TABLET, TABLET_STATE writes, and lid ignore/resume");
}

static void test_runtime_monitors_rescale(void)
{
    memset(tasks, 0, sizeof tasks);
    memset(&home, 0, sizeof home);
    memset(&locker, 0, sizeof locker);
    home.pid = 101; home.ctl = 71; home.screens = 1;
    snprintf(home.name, sizeof home.name, "home");
    tasks[0].depth = 1;
    tasks[0].f[0].pid = 102; tasks[0].f[0].ctl = 72; tasks[0].f[0].screens = 2; tasks[0].f[0].shared_display = 1;
    snprintf(tasks[0].f[0].name, sizeof tasks[0].f[0].name, "locachy-seat");
    tasks[1].depth = 1;
    tasks[1].f[0].pid = 103; tasks[1].f[0].ctl = 73; tasks[1].f[0].screens = 0; /* background frame */
    snprintf(tasks[1].f[0].name, sizeof tasks[1].f[0].name, "view");
    sent_log[0] = '\0';
    places_calls = 0;

    runtime_monitors_changed();
    assert(places_calls == 1);
    assert(strstr(sent_log, "71:screens\n") != NULL);
    assert(strstr(sent_log, "71:rescale\n") != NULL);
    assert(strstr(sent_log, "72:") == NULL); /* shared display not sent rescale */
    assert(strstr(sent_log, "73:") == NULL); /* background frame without screens not sent rescale */
    puts("PASS MONITOR_RUNTIME_CONF change re-syncs places and sends rescale only to direct frames holding screens");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    snprintf(root, sizeof root, "%s", argv[1]);
    assert(mkdir(root, 0700) == 0);
    snprintf(tablet_state_path, sizeof tablet_state_path, "%s/tablet", root);
    snprintf(iio_dir, sizeof iio_dir, "%s/iio", root);
    snprintf(runtime_dir, sizeof runtime_dir, "%s/run", root);
    assert(mkdir(iio_dir, 0700) == 0);
    assert(mkdir(runtime_dir, 0700) == 0);

    test_pure_state_machine();
    test_system_inputs_and_accel();
    test_suppression_deferred_grab_and_hotplug();
    test_control_dispatch_and_lid_ignore();
    test_runtime_monitors_rescale();
    puts("PASS tablet state");
    return 0;
}
