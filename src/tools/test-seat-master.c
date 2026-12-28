/* Seat DRM and input handover, and the window-control child's lifecycle.
 * No DRM/input hardware or Wayland server is needed. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "base.h"
#include "exec.h"
#include "internal.h"
#include "session.h"
static int fake_ioctl(int fd, unsigned long request, ...);
static int test_access(const char *path, int mode);
static pid_t test_child_spawn(const char *path, char *const argv[], const struct base_child_setup *setup);
static double fixture_uptime(void);
static void test_say(const char *fmt, ...);
static int test_control_fd(void);
static int test_control_send(int fd, const char *msg, size_t len, const int *fds, int n);
static int test_control_send_fields(int fd, const char *const *fields);
static int test_control_fields(char *msg, int len, char **fields, int max);
static int test_control_recv(int fd, char *msg, size_t size, int *fds, int *n);
static int test_listen(const char *path, int type, mode_t mode);
static int test_unlink(const char *path);
static int test_mkdir(const char *path, mode_t mode);
static int test_sticky_dir(const char *path);
static int test_child_run(const struct base_child_spec *spec);
#define base_unix_listen test_listen
#define unlink test_unlink
#define mkdir test_mkdir
#define base_sticky_dir test_sticky_dir
#define base_child_run test_child_run
static int test_udev_trigger(const struct base_child_spec *trigger, int timeout_ms, int settle_ms);
#define base_udev_wait_and_trigger test_udev_trigger
#define access test_access
#define base_child_spawn test_child_spawn
#define ioctl fake_ioctl
#define uptime fixture_uptime
#define say test_say
#define control_fd test_control_fd
#define control_send test_control_send
#define control_send_fields test_control_send_fields
#define control_fields test_control_fields
#define control_recv test_control_recv
#define main seat_main
#include "../progs/seat.c"
#undef main
#undef control_recv
#undef control_fields
#undef control_send_fields
#undef control_send
#undef control_fd
#undef say
#undef uptime
#undef ioctl
#undef base_child_spawn
#undef access
#undef base_udev_wait_and_trigger
#undef base_child_run
#undef base_sticky_dir
#undef mkdir
#undef unlink
#undef base_unix_listen
#include <assert.h>

static int acquire_fail, drop_fail, revoke_fail, drops, acquires, revokes, releases, activities, reply_ok;
static int mock_ctl = -1, take_pending, take_fds[3], take_nfds;
static double ticks;
static int control_spawns, idle_losses;
static char control_log[256], fixture_socket[108];
static int fixture_start_fd = -1;

static int test_listen(const char *path, int type, mode_t mode)
{ return base_unix_listen(fixture_socket[0] ? fixture_socket : path, type, mode); }
static int test_unlink(const char *path)
{ return unlink(fixture_socket[0] ? fixture_socket : path); }
static int test_mkdir(const char *path, mode_t mode)
{ return fixture_socket[0] ? 0 : mkdir(path, mode); }
static int test_sticky_dir(const char *path)
{ return fixture_socket[0] ? 0 : base_sticky_dir(path); }
static int test_child_run(const struct base_child_spec *spec)
{
    if (fixture_start_fd >= 0) {
        assert(!strcmp(spec->argv[0], "/usr/bin/udevadm") && sigismember(spec->mask, SIGTERM) == 0);
        assert(write(fixture_start_fd, "S", 1) == 1);
        for (;;) pause();
    }
    return fixture_socket[0] ? 0 : base_child_run(spec);
}
static void test_say(const char *fmt, ...)
{
    if (strncmp(fmt, "seat: labwc-control (pid", sizeof "seat: labwc-control (pid" - 1)) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(control_log, sizeof control_log, fmt, ap);
    va_end(ap);
}
static int test_udev_trigger(const struct base_child_spec *trigger, int timeout_ms, int settle_ms)
{
    assert(timeout_ms == 30000 && settle_ms == 5000);
    return test_child_run(trigger);
}
static double fixture_uptime(void) { ticks += 0.02; return ticks; }
static struct input_id device_id; /* the opened input device's, and whether it is a touch screen */
static int device_direct, device_keyboard;
static int test_access(const char *path, int mode)
{
    return mode == X_OK && !strcmp(path, CONTROL_PROGRAM) ? 0 : access(path, mode);
}
static pid_t test_child_spawn(const char *path, char *const argv[], const struct base_child_setup *setup)
{
    assert(!strcmp(path, CONTROL_PROGRAM) && !strcmp(argv[0], path) && !argv[1]);
    assert(setup->unblock == &child_unblock && !strcmp(setup->env_name, "LOCACHY_SEAT_REQUESTS"));
    int link = atoi(setup->env_value);
    assert(link >= 3 && fcntl(link, F_GETFD) == 0);
    control_spawns++;
    pid_t parent = getpid(), pid = fork();
    if (pid == 0) {
        if (prctl(PR_SET_PDEATHSIG, (unsigned long)SIGKILL, 0UL, 0UL, 0UL) < 0 || getppid() != parent) _exit(3);
        if (control_spawns == 1) for (;;) pause();
            /* The replacement checks the queued release, then fails before opening its socket. */
        char msg[16];
        struct pollfd p = { .fd = link, .events = POLLIN };
        int ok = poll(&p, 1, -1) == 1 && recv(link, msg, sizeof msg, 0) == 12 && !memcmp(msg, "seat-release", 12);
        _exit(ok ? 1 : 2);
    }
    return pid;
}
static int test_control_fd(void) { return mock_ctl; }
static int test_control_send(int fd, const char *msg, size_t len, const int *fds, int n)
{
    if (fixture_socket[0] || fd == bar_keys) return control_send(fd, msg, len, fds, n);
    (void)fds;
    assert(n == 0);
    if (len == 8 && !memcmp(msg, "released", 8)) releases++;
    else if (len == 14 && !memcmp(msg, "input-activity", 14)) activities++;
    else assert(len == 6 && strcmp(msg, "master") == 0);
    return 0;
}
static int test_control_send_fields(int fd, const char *const *fields)
{
    if (fixture_socket[0]) return control_send_fields(fd, fields);
    (void)fd;
    assert(!strcmp(fields[0], "idle-power-lost") && !fields[1]);
    idle_losses++;
    return 0;
}
static int test_control_fields(char *msg, int len, char **fields, int max)
{ return control_fields(msg, len, fields, max); }
static int test_control_recv(int fd, char *msg, size_t size, int *fds, int *n)
{
    if (fixture_socket[0]) return control_recv(fd, msg, size, fds, n);
    if (take_pending) {
        take_pending = 0;
        memcpy(fds, take_fds, (size_t)take_nfds * sizeof *fds);
        *n = take_nfds;
        return snprintf(msg, size, "take%c3", 0);
    }
    if (fd == bar_keys) return control_recv(fd, msg, size, fds, n);
    *n = 0;
    snprintf(msg, size, "%s", reply_ok ? "mastered" : "master-error");
    return (int)strlen(msg);
}
static int fake_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    if (request == EVIOCGID || _IOC_NR(request) == _IOC_NR(EVIOCGPROP(0)) ||
        _IOC_NR(request) == _IOC_NR(EVIOCGBIT(0, 0))) {
        va_list ap;
        va_start(ap, request);
        void *out = va_arg(ap, void *);
        va_end(ap);
        if (request == EVIOCGID) memcpy(out, &device_id, sizeof device_id);
        else if (_IOC_NR(request) == _IOC_NR(EVIOCGBIT(0, 0))) {
            if (device_keyboard) *(unsigned long *)out |= 1ul << EV_REP;
        } else if (device_direct) *(unsigned long *)out |= 1ul << INPUT_PROP_DIRECT;
        return 0;
    }
    if (request == DRM_IOCTL_SET_MASTER) {
        acquires++;
        if (acquire_fail) { errno = EBUSY; return -1; }
        return 0;
    }
    if (request == EVIOCREVOKE) {
        revokes++;
        if (revoke_fail) { errno = EIO; return -1; }
        return 0;
    }
    assert(request == DRM_IOCTL_DROP_MASTER);
    drops++;
    if (drop_fail) { errno = EBUSY; return -1; }
    return 0;
}

/* What the seat's client (libseat) was sent next: its opcode, 0 for nothing. */
static int client_heard(int fd)
{
    struct proto_header hdr;
    ssize_t n = recv(fd, &hdr, sizeof hdr, MSG_DONTWAIT);
    if (n <= 0) return 0;
    assert(n == sizeof hdr);
    char body[64];
    assert(hdr.size <= sizeof body && (!hdr.size || recv(fd, body, hdr.size, MSG_DONTWAIT) == hdr.size));
    return hdr.opcode;
}

static void client_says(int fd, int seat, uint16_t opcode)
{
    struct proto_header hdr = { .opcode = opcode };
    assert(send(fd, &hdr, sizeof hdr, 0) == sizeof hdr);
    handle_client_msg(seat);
}

/* "input": the seat enabled without a DRM master, and never while the
 * compositor still has to answer that it was disabled. */
static void input_test(void)
{
    int pair[2], ctl[2], notes[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && pipe(ctl) == 0 && write(ctl[1], "x", 1) == 1 &&
           socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, notes) == 0);
    is_labwc = 1;
    window_requests = notes[0];
    acquires = 0;
    reply_ok = 1;
    ndevs = 1;
    devs[0].is_drm = 1;

    /* Started behind other screens, told to disable its seat, not answered yet. */
    seat_phase = SEAT_STARTING;
    disabling = 1;
    take_waiting = CTL_INPUT;
    assert(take_step(ctl[0], pair[0], -1, 1) == 0 && client_heard(pair[1]) == 0);
    assert(take_waiting == CTL_INPUT && seat_phase == SEAT_STARTING);
    client_says(pair[1], pair[0], CLIENT_DISABLE_SEAT);
    assert(client_heard(pair[1]) == SERVER_SEAT_DISABLED && seat_phase == SEAT_RELEASED);
    assert(take_step(ctl[0], pair[0], -1, 1) == 0 && client_heard(pair[1]) == SERVER_ENABLE_SEAT);
    assert(client_heard(pair[1]) == 0 && take_waiting == CTL_OTHER && seat_phase == SEAT_INPUT);
    assert(take_step(ctl[0], pair[0], -1, 1) == 0 && client_heard(pair[1]) == 0);
    char note[16];
    assert(acquires == 0 && recv(notes[1], note, sizeof note, 0) < 0 && errno == EAGAIN);
    puts("PASS input waits for the compositor's answer to a disable, then enables the seat once, with no DRM master");

    int bar[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, bar) == 0);
    bar_keys = bar[0];
    assert(send(bar[1], "activity", 8, 0) == 8);
    bar_reports(ctl[0]);
    assert(activities == 1);
    puts("PASS the bar's input activity goes to process 1 while the seat has input alone");

    /* In a view the compositor is in front: its empty desktop says so and can be closed. */
    desktop_wait_generation = 7;
    assert(send(bar[1], "desktop-wait?", 13, 0) == 13);
    bar_reports(ctl[0]);
    char wait[32];
    assert(recv(bar[1], wait, sizeof wait, 0) == 14 && !memcmp(wait, "desktop-wait\0007", 14));
    desktop_wait_generation = 0;
    close(bar[0]); close(bar[1]); bar_keys = -1;
    puts("PASS a bar that starts anew in a view gets the empty desktop's panel again");

    /* The viewer's keyboard is open to labwc (also in SEAT_VIEWER, where own
     * devices are refused); the viewer's pointer is never opened, and a direct
     * touch screen is refused when another program has the built-in panel. */
    static const struct input_id viewer = BASE_VIEW_INPUT_ID, own = { .bustype = BUS_USB, .vendor = 1, .product = 1 };
    device_id = viewer;
    device_keyboard = 0;
    assert(device_refused(0) == EACCES);
    device_keyboard = 1;
    assert(device_refused(0) == 0);
    is_labwc = 0;
    assert(device_refused(0) == EACCES);
    is_labwc = 1;
    device_id = own;
    assert(device_refused(0) == 0);
    seat_phase = SEAT_VIEWER;
    assert(device_refused(0) == EACCES);
    device_id = viewer;
    assert(device_refused(0) == 0);
    device_keyboard = 0;
    assert(device_refused(0) == EACCES);
    seat_phase = SEAT_INPUT;
    device_id = own;
    device_direct = 1;
    assert(device_refused(0) == EACCES);
    seat_phase = SEAT_ACTIVE;
    assert(device_refused(0) == 0);
    device_id = viewer;
    assert(device_refused(0) == EACCES);
    device_keyboard = 1;
    assert(device_refused(0) == 0);
    seat_phase = SEAT_INPUT;
    device_direct = 0;
    device_keyboard = 0;
    puts("PASS labwc opens the viewer's keyboard alone in SEAT_VIEWER, refuses own devices there, and never opens the viewer's pointer");

    seat_set_phase(ctl[0], SEAT_RELEASED);
    devs[ndevs++].is_drm = 0;
    assert(release_devices(ctl[0], pair[0], SEAT_INPUT) == 0 && revokes == 1 && releases == 1 && disabling);
    assert(client_heard(pair[1]) == SERVER_DISABLE_SEAT);
    take_waiting = CTL_INPUT;
    assert(take_step(ctl[0], pair[0], -1, 1) == 0 && seat_phase == SEAT_RELEASED && client_heard(pair[1]) == 0);
    client_says(pair[1], pair[0], CLIENT_DISABLE_SEAT);
    assert(client_heard(pair[1]) == SERVER_SEAT_DISABLED);
    /* libseat ran an old enable after that disable. No new file is lent. */
    struct { struct proto_header h; uint16_t len; char path[16]; } req = {
        { CLIENT_OPEN_DEVICE, 16 }, 14, "/dev/input/e1",
    };
    assert(send(pair[1], &req, sizeof req.h + req.h.size, 0) == (ssize_t)(sizeof req.h + req.h.size));
    handle_client_msg(pair[0]);
    assert(client_heard(pair[1]) == SERVER_DISABLE_SEAT && client_heard(pair[1]) == SERVER_ERROR);
    assert(take_step(ctl[0], pair[0], -1, 1) == 0 && disabling && client_heard(pair[1]) == 0);
    client_says(pair[1], pair[0], CLIENT_DISABLE_SEAT);
    assert(client_heard(pair[1]) == SERVER_SEAT_DISABLED);
    assert(take_step(ctl[0], pair[0], -1, 1) == 0 && client_heard(pair[1]) == SERVER_ENABLE_SEAT);
    revoke_fail = 1;
    assert(release_devices(ctl[0], pair[0], SEAT_INPUT) == -1 && revokes == 2 && releases == 1);
    revoke_fail = 0;
    ndevs--;
    puts("PASS input can be revoked without waiting for labwc, while retake waits for the last disable, including after a stale enable");

    /* A compositor that opens its seat then has it enabled; released, not. */
    client_says(pair[1], pair[0], CLIENT_OPEN_SEAT);
    assert(client_heard(pair[1]) == SERVER_SEAT_OPENED && client_heard(pair[1]) == SERVER_ENABLE_SEAT);
    seat_set_phase(ctl[0], SEAT_RELEASED);
    client_says(pair[1], pair[0], CLIENT_OPEN_SEAT);
    assert(client_heard(pair[1]) == SERVER_SEAT_OPENED && client_heard(pair[1]) == 0);
    puts("PASS the seat is enabled while it has the input alone");

    /* A stalled partial header/payload never hangs seat or blocks release. */
    client_rx_reset();
    struct proto_header partial = { .opcode = CLIENT_OPEN_DEVICE, .size = 16 };
    assert(send(pair[1], &partial, sizeof partial, 0) == sizeof partial);
    assert(handle_client_msg(pair[0]) == 0 && client_rx.have == sizeof partial && client_rx.partial_since > 0);
    struct { uint16_t len; char path[14]; } tail = { 12, "/dev/input/e" };
    assert(send(pair[1], &tail, sizeof tail, 0) == sizeof tail);
    assert(handle_client_msg(pair[0]) == 0 && client_rx.have == 0);
    assert(client_heard(pair[1]) == SERVER_DISABLE_SEAT && client_heard(pair[1]) == SERVER_ERROR);
    disabling = 0;
    /* Oversized frame disconnects cleanly with SERVER_ERROR instead of blocking. */
    struct proto_header huge = { .opcode = CLIENT_OPEN_DEVICE, .size = SEAT_MAX_PAYLOAD + 1 };
    assert(send(pair[1], &huge, sizeof huge, 0) == sizeof huge);
    assert(handle_client_msg(pair[0]) == -1 && client_heard(pair[1]) == SERVER_ERROR);
    client_rx_reset();
    /* Complete zero-payload frames must not stay buffered at the batch limit:
     * no bytes would remain to make the next poll readable. */
    struct proto_header ping = { .opcode = CLIENT_PING };
    for (int i = 0; i < 16; i++) assert(send(pair[1], &ping, sizeof ping, 0) == sizeof ping);
    assert(handle_client_msg(pair[0]) == 0 && client_rx.have == 0);
    for (int i = 0; i < 16; i++) assert(client_heard(pair[1]) == SERVER_PONG);
    puts("PASS partial seat frames resume non-blocking and oversized frames disconnect cleanly");

    /* The screens afterwards, as ever. */
    is_labwc = 0;
    take_waiting = CTL_TAKE;
    assert(take_step(ctl[0], pair[0], -1, 1) == 0 && acquires == 1 && seat_phase == SEAT_ACTIVE);
    assert(client_heard(pair[1]) == SERVER_ENABLE_SEAT);
    acquire_fail = 1;
    take_waiting = CTL_TAKE;
    assert(take_step(ctl[0], pair[0], -1, 1) == -1 && client_heard(pair[1]) == 0);
    acquire_fail = 0;
    seat_phase = SEAT_RELEASED;
    disabling = 0;
    window_requests = -1;
    ndevs = 0;
    for (int i = 0; i < 2; i++) { close(pair[i]); close(ctl[i]); close(notes[i]); }
    puts("PASS a take after it asks for DRM master, and is refused without");
}

static void window_control_test(void)
{
    char dir[] = "/tmp/locachy-seat-XXXXXX", path[108];
    assert(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/control.sock", dir);
    const struct base_watch_spec spec = { dir, IN_CREATE };
    int ready_fd = base_inotify_open(&spec, 1, NULL);
    assert(ready_fd >= 0);
    struct window_control control = { .socket = path, .pid = -1, .pidfd = -1 };
    sigemptyset(&child_unblock);
    seat_phase = SEAT_ACTIVE;
    start_window_control(&control, &ready_fd);
    pid_t first = control.pid;
    assert(first > 0 && control.pidfd >= 0 && window_requests >= 0 && control_spawns == 1);
    int first_link = window_requests;
    struct stat old_link, new_link;
    assert(fstat(first_link, &old_link) == 0);
    int listener = base_unix_listen(path, SOCK_SEQPACKET, 0600);
    assert(listener >= 0);
    close(listener); /* SIGKILL leaves the socket path even after the listener closes. */
    idle_blanked = 1;
    seat_phase = SEAT_RELEASED;
    assert(kill(first, SIGKILL) == 0);
    struct pollfd p = { .fd = control.pidfd, .events = POLLIN };
    assert(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN));
    window_control_step(0, &control, &ready_fd, p.revents, 1);
    assert(waitpid(first, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(idle_losses == 1 && idle_blanked == 0);
    assert(strstr(control_log, "status 137; restarting"));
    pid_t second = control.pid;
    int replacement_link = window_requests, replacement_pidfd = control.pidfd;
    assert(second > 0 && replacement_link >= 0 && replacement_pidfd >= 0 && control_spawns == 2);
    assert(fstat(replacement_link, &new_link) == 0 && old_link.st_ino != new_link.st_ino);
    assert(first_link == replacement_link || first_link == replacement_pidfd ||
           (fcntl(first_link, F_GETFD) == -1 && errno == EBADF));
    assert(!control.ready && access(path, F_OK) == -1 && errno == ENOENT);
    puts("PASS the killed window-control helper is reaped and a fresh link replaces the blanked link");

    p = (struct pollfd){ .fd = replacement_pidfd, .events = POLLIN };
    assert(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN));
    window_control_step(0, &control, &ready_fd, p.revents, 1);
    assert(waitpid(second, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(control.pid == -1 && control.pidfd == -1 && window_requests == -1 && control_spawns == 2);
    assert(fcntl(replacement_link, F_GETFD) == -1 && errno == EBADF);
    assert(fcntl(replacement_pidfd, F_GETFD) == -1 && errno == EBADF);
    assert(idle_losses == 1 && strstr(control_log, "status 1 without observed socket readiness; not restarting"));
    close(ready_fd);
    assert(rmdir(dir) == 0);
    puts("PASS the replacement receives seat-release and is not restarted if it exits before opening its socket");
}

/* The real fork/exec child holds its seat connection open after SIGTERM;
 * these two descriptors attest to its progress and let the test order exit. */
static void fixture_marker(int fd, char expected)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    char marker;
    assert(poll(&p, 1, 3000) == 1 && read(fd, &marker, 1) == 1 && marker == expected);
}

static void fixture_request(int fd, uint16_t req, uint16_t reply)
{
    struct proto_header hdr = { .opcode = req };
    assert(send(fd, &hdr, sizeof hdr, MSG_NOSIGNAL) == sizeof hdr);
    struct pollfd p = { .fd = fd, .events = POLLIN };
    assert(poll(&p, 1, 3000) == 1 && client_heard(fd) == reply);
}

static int fixture_compositor(int report, int command)
{
    sigset_t mask;
    assert(sigprocmask(SIG_SETMASK, NULL, &mask) == 0 && sigismember(&mask, SIGTERM) == 0);
    assert(sigismember(&mask, SIGUSR1) == 1 && sigismember(&mask, SIGUSR2) == 0);
    for (int sig = SIGRTMIN; sig <= SIGRTMIN + 2; sig++) assert(sigismember(&mask, sig) == 0);
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    assert(sigprocmask(SIG_BLOCK, &mask, NULL) == 0);
    int fd = base_unix_connect(getenv("SEAT_FIXTURE_SOCKET"), SOCK_STREAM, NULL);
    assert(fd >= 0);
    fixture_request(fd, CLIENT_PING, SERVER_PONG);
    assert(write(report, "R", 1) == 1);
    const struct timespec guard = { .tv_sec = 3 };
    assert(sigtimedwait(&mask, NULL, &guard) == SIGTERM);
    fixture_request(fd, CLIENT_PING, SERVER_PONG);
    fixture_request(fd, CLIENT_DISABLE_SEAT, SERVER_SEAT_DISABLED);
    assert(write(report, "T", 1) == 1);
    fixture_marker(command, 'X');
    fixture_request(fd, CLIENT_CLOSE_SEAT, SERVER_SEAT_CLOSED);
    struct timespec zero = {0};
    assert(sigtimedwait(&mask, NULL, &zero) < 0 && errno == EAGAIN);
    close(fd);
    return 0;
}

static void ending_test(int close_ctl, int before_compositor)
{
    char dir[] = "/tmp/locachy-seat-XXXXXX";
    assert(mkdtemp(dir));
    snprintf(fixture_socket, sizeof fixture_socket, "%s/seatd.sock", dir);
    int peer[2], mark[2], command[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, peer) == 0);
    assert(pipe(mark) == 0 && pipe(command) == 0);
    char report_arg[16], command_arg[16];
    snprintf(report_arg, sizeof report_arg, "%d", mark[1]);
    snprintf(command_arg, sizeof command_arg, "%d", command[0]);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(mark[0]); close(command[1]); close(peer[0]);
        mock_ctl = peer[1];
        if (before_compositor) fixture_start_fd = mark[1];
        sigset_t inherited;
        sigemptyset(&inherited);
        sigaddset(&inherited, SIGTERM);
        sigaddset(&inherited, SIGUSR1);
        assert(sigprocmask(SIG_SETMASK, &inherited, NULL) == 0);
        assert(setenv("SEAT_FIXTURE_SOCKET", fixture_socket, 1) == 0);
        assert(setenv("WLR_BACKENDS", "headless", 1) == 0);
        _exit(seat_main(5, (char *[]){ "locachy-seat", "/proc/self/exe", "--fixture-compositor", report_arg, command_arg, NULL }));
    }
    close(mark[1]); close(command[0]); close(peer[1]);
    assert(control_send(peer[0], "background", 10, NULL, 0) == 0);
    fixture_marker(mark[0], before_compositor ? 'S' : 'R');
    if (close_ctl) { close(peer[0]); peer[0] = -1; }
    else assert(kill(pid, SIGTERM) == 0);
    int pidfd = pidfd_open(pid, 0), status;
    assert(pidfd >= 0);
    struct pollfd done = { .fd = pidfd, .events = POLLIN };
    if (!before_compositor) {
        fixture_marker(mark[0], 'T');
        assert(poll(&done, 1, 0) == 0 && access(fixture_socket, F_OK) == 0);
        if (peer[0] >= 0) {
            struct pollfd still_open = { .fd = peer[0], .events = POLLIN };
            assert(poll(&still_open, 1, 0) == 0);
            assert(control_send(peer[0], "release", 7, NULL, 0) == 0);
            assert(kill(pid, SIGTERM) == 0);
        }
        assert(write(command[1], "X", 1) == 1);
    }
    assert(poll(&done, 1, 3000) == 1 && waitpid(pid, &status, 0) == pid);
    if (before_compositor) assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    else assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(access(fixture_socket, F_OK) < 0 && errno == ENOENT);
    if (peer[0] >= 0) {
        char msg[16];
        assert(recv(peer[0], msg, sizeof msg, MSG_DONTWAIT) == 0);
    }
    base_close(peer[0]); close(mark[0]); close(command[1]); close(pidfd);
    assert(rmdir(dir) == 0);
    fixture_socket[0] = 0;
    puts(before_compositor ? "PASS SIGTERM ends the seat while it waits for startup work, before it starts the compositor" :
         close_ctl ? "PASS after control EOF the seat services the compositor until it exits" :
         "PASS after SIGTERM the seat keeps control and the compositor's seat socket open until exit");
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--fixture-compositor")) return fixture_compositor(atoi(argv[2]), atoi(argv[3]));
    int p[2];
    assert(pipe(p) == 0 && write(p[1], "x", 1) == 1);
    reply_ok = 0;
    assert(request_master(p[0]) == -1);
    reply_ok = 1;
    assert(request_master(p[0]) == 0);
    assert(request_master(-1) == 0);
    close(p[0]); close(p[1]);
    puts("PASS only an explicit mastered reply enables compositor takeover");
    ndevs = 2;
    devs[0].is_drm = devs[1].is_drm = 1;
    snprintf(devs[0].path, sizeof devs[0].path, "fake-card0");
    snprintf(devs[1].path, sizeof devs[1].path, "fake-card1");
    assert(drm_masters(1) == 0 && acquires == 2);
    acquire_fail = 1;
    assert(drm_masters(1) == -1 && drops == 2);
    acquire_fail = 0;
    drop_fail = 1;
    ticks = 0;
    assert(drm_masters(0) == -1 && ticks < 0.2);
    drop_fail = 0;
    assert(drm_masters(0) == 0);
    puts("PASS acquire failure returns partial ownership; release has one bounded deadline");
    input_test();
    char sock[64];
    seat_socket_path(1, 4242, sock, sizeof sock);
    assert(strcmp(sock, "/run/user/0/seatd.sock") == 0);
    seat_socket_path(0, 4242, sock, sizeof sock);
    assert(strcmp(sock, "/run/locachy/seat-4242.sock") == 0);
    puts("PASS non-labwc seats bind per-pid sockets under /run/locachy without colliding with labwc");

    /* Initial "take" carries the lent keyboards before labwc/bar start;
     * is_labwc must already be set so labwc keeps them for locachy-bar while
     * exclusive seats close them. */
    int ctl_pipe[2], lease_p[2], kbd_a[2], kbd_b[2];
    assert(pipe(ctl_pipe) == 0 && write(ctl_pipe[1], "x", 1) == 1);
    assert(pipe(lease_p) == 0 && pipe(kbd_a) == 0 && pipe(kbd_b) == 0);
    sigset_t inherited, original;
    sigemptyset(&inherited);
    sigaddset(&inherited, SIGUSR1); /* already blocked before signalfd */
    assert(sigprocmask(SIG_SETMASK, &inherited, &original) == 0);
    mock_ctl = ctl_pipe[0];
    reply_ok = 0;
    take_pending = 1;
    take_fds[0] = lease_p[0]; take_fds[1] = kbd_a[0]; take_fds[2] = kbd_b[0];
    take_nfds = 3;
    char *labwc_argv[] = { "locachy-seat", "/usr/bin/labwc", NULL };
    assert(seat_main(2, labwc_argv) == 1);
    assert(is_labwc == 1 && nkeyboards == 2 && lent_locks == 3);
    assert(keyboards[0] == kbd_a[0] && keyboards[1] == kbd_b[0]);
    assert(fcntl(lease_p[0], F_GETFD) < 0 && errno == EBADF);
    assert(fcntl(kbd_a[0], F_GETFD) >= 0 && fcntl(kbd_b[0], F_GETFD) >= 0);
    close(lease_p[1]); close(kbd_a[1]); close(kbd_b[1]);
    assert(sigprocmask(SIG_SETMASK, &inherited, NULL) == 0);

    assert(pipe(lease_p) == 0 && pipe(kbd_a) == 0 && pipe(kbd_b) == 0);
    take_pending = 1;
    take_fds[0] = lease_p[0]; take_fds[1] = kbd_a[0]; take_fds[2] = kbd_b[0];
    take_nfds = 3;
    char *game_argv[] = { "locachy-seat", "/usr/local/lib/locachy/gaming-session", NULL };
    assert(seat_main(2, game_argv) == 1);
    assert(is_labwc == 0 && nkeyboards == 0);
    assert(fcntl(lease_p[0], F_GETFD) < 0 && errno == EBADF);
    assert(fcntl(kbd_a[0], F_GETFD) < 0 && errno == EBADF);
    assert(fcntl(kbd_b[0], F_GETFD) < 0 && errno == EBADF);
    close(lease_p[1]); close(kbd_a[1]); close(kbd_b[1]);
    assert(sigprocmask(SIG_SETMASK, &original, NULL) == 0);
    close(ctl_pipe[0]); close(ctl_pipe[1]);
    puts("PASS initial take keeps lent keyboards for labwc/locachy-bar and closes them for exclusive seats");
    window_control_test();
    ending_test(0, 1);
    ending_test(0, 0);
    ending_test(1, 0);
    puts("ALL PASSED");
    return 0;
}
