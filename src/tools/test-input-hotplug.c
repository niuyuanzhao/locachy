/* Input hotplug without physical inputs, uinput, DRM, PID 1, or privileges.
 * Pipes stand in for evdev queues; only discovery/capability/liveness ioctls
 * and libinput's opening of a device are doubled. Init and the frontend use
 * the real lease control channel.
 * Build with -ffunction-sections -fdata-sections -Wl,--gc-sections -lm. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* the doubles below stand in for the base library's own (it is linked too) */
#define base_audio_key test_base_audio_key
#define base_brightness_key test_base_brightness_key
#define rc_read test_rc_read
#define say test_say
#define screen_cell_at test_screen_cell_at
#define screen_cursor_move test_screen_cursor_move
#define screen_cursor_visible test_screen_cursor_visible
#define screen_pixels test_screen_pixels
#define screen_release test_screen_release
#define screen_take test_screen_take
#define screen_changed test_screen_changed
#define screen_take_back test_screen_take_back
#define screen_refresh test_screen_refresh
#define modules_event test_modules_event
#define modules_input_changed test_modules_input_changed
#define modules_display_event test_modules_display_event
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int input_open(const char *, int, ...);
static int input_ioctl(int, unsigned long, ...);
static int input_event_each(int (*fn)(const char *, void *), void *arg);
#define base_input_event_each input_event_each
#define open input_open
#define ioctl input_ioctl
#define main init_main
#include "../init/init.c"
#undef main
#include "../base/keys.c"
#include "../base/pointer.c"
#include "../base/control.c"
#include "../base/control-io.c" /* its descriptor (ctl), which this test sets */
#undef open
#undef ioctl
#undef base_input_event_each

#ifdef CONFIG_LIBINPUT
/* The pipes are no devices to libinput, and it must not look for them: it
 * would stat this machine's own /dev/input/eventN and wait 2 s for one that
 * udev has not initialised (a container with the host's /dev, no /run/udev). */
struct libinput_device *libinput_path_add_device(struct libinput *context, const char *path)
{ (void)context; (void)path; return NULL; }
#endif

#define NINPUT 4
/* button: a device with only that key (a vendor's launch key) */
static struct fixture { int read, write, present, mouse, button; } input[NINPUT];
static int owner[1024]; /* fd -> fixture index + 1 */

static int input_event_each(int (*fn)(const char *, void *), void *arg)
{
    for (int i = 0; i < NINPUT; i++) {
        if (!input[i].present) continue;
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int rc = fn(path, arg);
        if (rc) return rc;
    }
    return 0;
}

static int input_open(const char *path, int flags, ...)
{
    int i, end = 0;
    if (sscanf(path, "/dev/input/event%d%n", &i, &end) == 1 && !path[end]) {
        if (i < 0 || i >= NINPUT || !input[i].present) { errno = ENOENT; return -1; }
        int fd = fcntl(input[i].read, F_DUPFD_CLOEXEC, 0);
        assert(fd >= 0 && fd < (int)(sizeof owner / sizeof *owner));
        owner[fd] = i + 1;
        return fd;
    }
    return open(path, flags);
}

static void setbit(unsigned long *bits, int code)
{ bits[code / (8 * sizeof *bits)] |= 1ul << (code % (8 * sizeof *bits)); }

static int input_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    /* No names or ids: each keyboard types with the system's key table. No
     * LEDs: the locks stay as each side has them (test-keyboard-devices). */
    if (request == EVIOCGID || (_IOC_TYPE(request) == 'E' && (_IOC_NR(request) == _IOC_NR(EVIOCGNAME(0)) ||
                                                             _IOC_NR(request) == 0x20 + EV_LED ||
                                                             _IOC_NR(request) == _IOC_NR(EVIOCGLED(0))))) {
        errno = EINVAL;
        return -1;
    }
    assert(fd >= 0 && fd < (int)(sizeof owner / sizeof *owner) && owner[fd]);
    struct fixture *f = &input[owner[fd] - 1];
    if (request == EVIOCREVOKE) return 0;
    if (!f->present || !input_same(fd, f->read)) { errno = ENODEV; return -1; }
    if (request == EVIOCGVERSION) { *(int *)arg = EV_VERSION; return 0; }
    if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) >= 0x20 && _IOC_NR(request) <= 0x20 + EV_MAX) {
        memset(arg, 0, _IOC_SIZE(request));
        int type = (int)_IOC_NR(request) - 0x20;
        if (type == EV_KEY) {
            if (f->button) setbit(arg, f->button);
            else if (f->mouse) setbit(arg, BTN_LEFT);
            else { setbit(arg, KEY_A); setbit(arg, KEY_ENTER); }
        } else if (type == EV_REL && f->mouse) { setbit(arg, REL_X); setbit(arg, REL_Y); }
        return (int)_IOC_SIZE(request);
    }
    if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) == 0x18) {
        memset(arg, 0, _IOC_SIZE(request));
        return (int)_IOC_SIZE(request);
    }
    errno = EINVAL;
    return -1;
}

void say(const char *fmt, ...) { (void)fmt; }
static const char *rc[3]; /* rc.conf's NAME, VALUE; none: the defaults */
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{ for (int i = 0; rc[i]; i += 2) fn(rc[i], rc[i + 1], arg); return 0; }
void screen_pixels(int *w, int *h) { *w = 1000; *h = 800; }
void screen_cell_at(int x, int y, int *col, int *row) { *col = x / 10; *row = y / 20; }
void screen_cursor_move(int x, int y) { (void)x; (void)y; }
void screen_cursor_visible(int on) { (void)on; }
int screen_take(int fd) { close(fd); return 1; }
void screen_release(void) {}
/* Process 1's event socket overflowed (test-modules-event: what modules_event
 * makes of it); the outputs are as before, and nobody may take them back. */
static int looks;
const char *screen_changed(void) { looks++; return NULL; }
int screen_take_back(uint32_t lessee) { (void)lessee; abort(); }
int screen_refresh(void) { abort(); }
int modules_event(void) { return MODULES_DISPLAY | MODULES_POWER; }
int modules_input_changed(void) { return 1; }
const char *modules_display_event(void) { return "lost events"; }
int base_audio_key(int action, char *toast, size_t size)
{ (void)action; (void)toast; (void)size; return 0; }
int base_brightness_key(int action, char *toast, size_t size)
{ (void)action; (void)toast; (void)size; return 0; }

/* No containers. */
void apps_list(char *buf, size_t size) { if (size) buf[0] = 0; }
int apps_display_state(void) { return APPS_DISPLAY_STOPPED; }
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
int apps_session_holding(const char *cgroup) { (void)cgroup; return 0; }
void apps_sessions_revoke(const char *cgroup) { (void)cgroup; }
void apps_sessions_locked(int on) { (void)on; }
int apps_sleep_inhibited(void) { return 0; }
int apps_stop_program(const char *program) { (void)program; return 0; }

static void add(int i, int mouse)
{
    int pair[2];
    assert(pipe2(pair, O_NONBLOCK | O_CLOEXEC) == 0);
    input[i] = (struct fixture){ pair[0], pair[1], 1, mouse, 0 };
}

static void emit(int i, int code, int value)
{
    struct input_event ev = { .type = EV_KEY, .code = (unsigned short)code, .value = value };
    assert(write(input[i].write, &ev, sizeof ev) == sizeof ev);
}

static int open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    assert(d);
    int n = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) if (e->d_name[0] != '.') n++;
    closedir(d);
    return n;
}

struct expected { int keys, pointers, key, mods, shown; };
static void frontend(int control, int sync)
{
    keys_release(); /* inherited process-1 fds are not frontend leases */
    for (size_t i = 0; i < nafd; i++) close(afd[i]);
    for (int i = 0; i < NINPUT; i++) {
        if (input[i].present) { close(input[i].read); close(input[i].write); }
    }
    ctl = control;
    int empty_fds = -1;
    for (;;) {
        struct expected e;
        assert(recv(sync, &e, sizeof e, 0) == sizeof e);
        if (e.keys < 0) break;
        struct pollfd p = { .fd = control, .events = POLLIN };
        while (poll(&p, 1, 0) == 1) assert(control_service(NULL, 0, NULL) == 1);
        assert(count == e.keys && (int)ndevices == e.pointers);
        assert(control_shown() == e.shown);
        assert(key_poll_timeout(-1, 0) == e.key);
        assert(keys_modifiers() == e.mods);
        for (int i = 0; i < count; i++) assert(fcntl(keyboards[i], F_GETFD) >= 0);
        for (size_t i = 0; i < ndevices; i++) assert(fcntl(devices[i].fd, F_GETFD) >= 0);
        if (!count && !ndevices) {
            if (empty_fds < 0) empty_fds = open_fds();
            assert(open_fds() == empty_fds);
        }
        assert(send(sync, "ok", 2, 0) == 2);
    }
    keys_release();
    pointer_release();
    _exit(0);
}

static void check(int sync, int keys, int pointers, int key, int mods, int shown)
{
    struct expected e = { keys, pointers, key, mods, shown };
    assert(send(sync, &e, sizeof e, 0) == sizeof e);
    struct pollfd p = { .fd = sync, .events = POLLIN };
    char reply[8];
    assert(poll(&p, 1, 2000) == 1 && recv(sync, reply, sizeof reply, 0) == 2);
}

int main(void)
{
    ctl = -1; /* process 1 owns discovery, not the frontend control endpoint */
    add(0, 0);
    assert(keys_open() == 1);
    add(1, 0); /* a Bluetooth keyboard connects after home/lock started */
    input_refresh(); /* the module event path, originally activity_open only */
    int fds[MAX_KBD];
    int n = keys_fds(fds, MAX_KBD);
    printf("keyboards after module event: %d (expected 2); activity devices: %zu\n", n, nafd);
    assert(n == 2 && nafd == 2);
    puts("PASS the baseline regression: module events refresh process-1 keyboard discovery");

    int pair[2], sync[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sync) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) { close(pair[0]); close(sync[0]); frontend(pair[1], sync[1]); }
    close(pair[1]); close(sync[1]);
    home.ctl = pair[0]; home.pid = 123; home.lessee = 42;
    home.screens = 1; /* home on the screen, the keyboard and the pointer its */
    int take[1 + MAX_KBD];
    take[0] = open("/dev/null", O_RDONLY);
    home.nkbd = keys_lend(home.kbd, MAX_KBD);
    memcpy(take + 1, home.kbd, (size_t)home.nkbd * sizeof *take);
    assert(control_send(home.ctl, "take", 4, take, home.nkbd + 1) == 0);
    close(take[0]);
    home.pointer_wanted = 1;
    pointer_refresh(&home, POINTER_MOVING | POINTER_DIRECT);
    check(sync[0], 2, 2, 0, 0, 1);

    int original_key = fds[0], original_lease = home.kbd[0], original_pointer = home.pointer[0];
    emit(0, KEY_A, 1); /* queued before the uevent: must not be reopened/drained */
    input_refresh();
    assert(keys_fds(fds, MAX_KBD) == 2);
    assert(fds[0] == original_key && home.kbd[0] == original_lease && home.pointer[0] == original_pointer);
    check(sync[0], 2, 2, 'a', 0, 0);

    /* A storm of lost events while the program is on the screen and keys wait in its queue. */
    nplaces = 1;
    for (int i = 0; i < 50; i++) {
        if (i == 25) emit(0, KEY_A, 1);
        assert(device_events() == (MODULES_DISPLAY | MODULES_POWER));
        assert(display_refresh_at > base_monotonic_ms()); /* not in the middle of it */
        assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 0);
    }
    assert(!looks && display_pending);
    display_refresh_at = 0;
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 0 && looks == 1 && !display_pending);
    assert(device_events() && display_refresh_at > base_monotonic_ms() + 900); /* the next look a second later */
    assert(handoff_step(base_monotonic_ms(), HANDOFF_NONE) == 0 && looks == 1);
    display_pending = 0;
    assert(home.screens == 1 && home.lessee == 42 && home.nkbd == 2);
    assert(keys_fds(fds, MAX_KBD) == 2 && fds[0] == original_key && home.kbd[0] == original_lease && home.pointer[0] == original_pointer);
    check(sync[0], 2, 2, 'a', 0, 0);
    puts("PASS lost uevents with the outputs and keyboards unchanged: no screen, lease or key taken from the program, one look a second");
    add(2, 1);
    emit(0, KEY_LEFTSHIFT, 1);
    input_refresh();
    check(sync[0], 2, 3, 0, KEYS_SHIFT, 0);
    emit(0, KEY_A, 1);
    check(sync[0], 2, 3, 'A', KEYS_SHIFT, 0);
    puts("PASS unrelated events and pointer additions retain live queues/modifiers without K_SHOWN");

    emit(1, KEY_LEFTCTRL, 1);
    check(sync[0], 2, 3, 0, KEYS_SHIFT | KEYS_CTRL, 0);
    input[1].present = 0;
    input_refresh();
    assert(count == 1 && home.nkbd == 1 && home.npointer == 2);
    check(sync[0], 1, 2, 0, KEYS_SHIFT, 0);
    emit(0, KEY_LEFTSHIFT, 0);
    check(sync[0], 1, 2, 0, 0, 0);
    puts("PASS disconnect closes/revokes only removed leases and clears that device's modifiers");

    close(input[1].read); close(input[1].write);
    add(1, 0); /* same event path, new inode/queue */
    input_refresh();
    emit(1, KEY_A, 1);
    check(sync[0], 2, 3, 'a', 0, 0);
    puts("PASS reconnect at the same event path replaces stale descriptors in the running frontend");
    close(input[1].read); close(input[1].write);
    add(1, 0); /* remove and re-add can be drained together in one uevent batch */
    input_refresh();
    emit(1, KEY_A, 1);
    check(sync[0], 2, 3, 'a', 0, 0);
    emit(0, KEY_LEFTSHIFT, 1);
    emit(0, KEY_RIGHTSHIFT, 1);
    check(sync[0], 2, 3, 0, KEYS_SHIFT, 0);
    emit(0, KEY_LEFTSHIFT, 0);
    check(sync[0], 2, 3, 0, KEYS_SHIFT, 0);
    emit(1, KEY_LEFTSHIFT, 1);
    check(sync[0], 2, 3, 0, KEYS_SHIFT, 0);
    emit(0, KEY_RIGHTSHIFT, 0);
    emit(1, KEY_A, 1);
    check(sync[0], 2, 3, 'A', KEYS_SHIFT, 0);
    emit(1, KEY_LEFTSHIFT, 0);
    check(sync[0], 2, 3, 0, 0, 0);
    puts("PASS batched same-path reconnect and independently held left/right/device modifiers");

    /* Ownership only: no lock/auth code is replaced or exercised here. */
    locker = home;
    memset(&home, 0, sizeof home);
    locked = 1;
    input[2].present = 0;
    input_refresh();
    check(sync[0], 2, 2, 0, 0, 0);
    emit(1, KEY_A, 1);
    check(sync[0], 2, 2, 'a', 0, 0);
    assert(focused() == &locker && locked && !home.pointer && home.nkbd == 0);
    puts("PASS an already-running lock receives input-only hotplug, not a background frame");

    /* The shared display in front: the lock, no longer the focused program,
     * loses the keyboards and the pointer; the compositor gets no framebuffer
     * pointer leases, but the keyboards, its bar's, follow hotplug like a
     * direct program's. */
    struct frame *display = &tasks[0].f[0];
    *display = (struct frame){ .shared_display = 1, .pid = 1, .ctl = -1, .screens = 1 };
    tasks[0].depth = 1;
    display_front = &tasks[0];
    locked = 0;
    add(3, 0);
    input_refresh();
    assert(count == 3 && display->nkbd == 3 && !display->pointer && focused() == display && !locker.nkbd);
    check(sync[0], 0, 0, 0, 0, 0);
    keys_take_back(display->kbd, display->nkbd); /* as reclaim does */
    display->nkbd = 0;
    display_front = NULL;
    tasks[0].depth = 0;
    locked = 1;
    input_refresh();
    check(sync[0], 3, 3, 0, 0, 0);
    puts("PASS the shared compositor gets keyboard leases for its bar, never framebuffer pointer leases");

    for (int i = 0; i < NINPUT; i++) input[i].present = 0;
    input_refresh();
    assert(!count && !locker.nkbd && !locker.npointer && !nafd);
    check(sync[0], 0, 0, 0, 0, 0);
    int empty_fds = open_fds();
    for (int i = 0; i < 12; i++) {
        close(input[1].read); close(input[1].write);
        add(1, 0);
        input_refresh();
        emit(1, KEY_A, 1);
        check(sync[0], 1, 1, 'a', 0, 0);
        input[1].present = 0;
        input_refresh();
        check(sync[0], 0, 0, 0, 0, 0);
        assert(open_fds() == empty_fds);
    }
    puts("PASS zero-keyboard updates and repeated reconnects leave no stale devices or fd growth");
    struct expected end = { .keys = -1 };
    assert(send(sync[0], &end, sizeof end, 0) == sizeof end);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    free(locker.pointer);
    close(pair[0]); close(sync[0]);
    for (int i = 0; i < NINPUT; i++) { close(input[i].read); close(input[i].write); }

    /* The keys that type nothing which process 1 watches on its own fds
     * (system_inputs) and goes home on, whatever has the keyboard: key_home's
     * alone. Its default has none (no vendor key in the global defaults);
     * a machine profile's or rc.conf's keysym name adds one (XF86Launch1:
     * KEY_PROG1), then another replaces it (MicMute, key_mic_mute's alone
     * otherwise). */
    add(0, 0); input[0].button = KEY_PROG1;
    add(1, 0); input[1].button = KEY_MICMUTE;
    int sys[8], nsys = system_inputs(sys, 8);
    assert(nsys == 0 && keys_action_for(-1, KEY_PROG1, 0) == 0 && keys_action_for(-1, KEY_VENDOR, 0) == 0);
    rc[0] = "key_home", rc[1] = "Super+Esc XF86Launch1";
    keys_reload(); /* as at SIGHUP */
    nsys = system_inputs(sys, 8);
    assert(nsys == 1 && input_same(sys[0], input[0].read));
    struct input_event ev;
    emit(0, KEY_PROG1, 1);
    assert(read(sys[0], &ev, sizeof ev) == sizeof ev && keys_action_for(-1, ev.code, 0) == K_HOME);
    assert(keys_action_for(-1, KEY_MICMUTE, 0) != K_HOME);
    close(sys[0]);
    rc[1] = "Super+Esc MicMute";
    keys_reload();
    nsys = system_inputs(sys, 8);
    assert(nsys == 1 && input_same(sys[0], input[1].read));
    emit(1, KEY_MICMUTE, 1);
    assert(read(sys[0], &ev, sizeof ev) == sizeof ev && keys_action_for(-1, ev.code, 0) == K_HOME);
    assert(keys_action_for(-1, KEY_PROG1, 0) == 0 && keys_action_for(-1, KEY_VENDOR, 0) == 0);
    close(sys[0]);
    for (int i = 0; i < 2; i++) { close(input[i].read); close(input[i].write); }
    puts("PASS process 1 watches and goes home on key_home's keys alone: none by default, XF86Launch1 "
         "when the profile or rc.conf names it, MicMute instead when rc.conf names that");
    puts("ALL PASSED");
    return 0;
}
