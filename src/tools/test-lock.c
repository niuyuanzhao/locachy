/* progs/lock.c's own loop: the keys typed, what is shown, and when it exits
 * 0 (unlocks), against PAM services of its own (pam_start_confdir, as
 * test-auth): locachy-lock passes "secret" (unless the account is "locked",
 * as pam_faillock refuses one before asking), locachy-lock-fingerprint says
 * something and waits, passwd takes a new password. The system bus is a
 * socket of its own, listening or not. No screen, keyboard or process 1: the
 * screen is a grid of text, keys are typed once what they wait for is shown.
 * Nothing of the system's PAM configuration or passwords. Its settings are a
 * fixture rc.conf (base/rc.c built with -DRC_CONF ahead of the base library).
 * test-lock SCRATCH_DIR (a new directory; as root, for pam_exec).
 * Build with -DAUTH_TEST, -DRC_CONF, base/rc.c, progs/auth.c and -lpam.
 * The screen's and the keyboard's stand-ins take test_ names so the base
 * library's screen.o and keys.o linked beside them keep their own. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <shadow.h>
static struct spwd *fixture_getspnam(const char *name);
#define getspnam fixture_getspnam
#define screen_open test_screen_open
#define screen_set_locked test_screen_set_locked
#define screen_extended test_screen_extended
#define screen_is_extended test_screen_is_extended
#define screen_output_current test_screen_output_current
#define screen_output_select test_screen_output_select
#define screen_draw_outputs test_screen_draw_outputs
#define screen_cols test_screen_cols
#define screen_rows test_screen_rows
#define screen_pixels test_screen_pixels
#define screen_cells test_screen_cells
#define screen_fill test_screen_fill
#define screen_fill_px test_screen_fill_px
#define screen_text test_screen_text
#define screen_bar test_screen_bar
#define screen_flush test_screen_flush
#define screen_osk_height test_screen_osk_height
#define screen_osk_set test_screen_osk_set
#define screen_osk_toggle test_screen_osk_toggle
#define cc_rotation test_cc_rotation
#define open_uevent_socket test_open_uevent_socket
#define ui_hits_clear test_ui_hits_clear
#define ui_hit test_ui_hit
#define ui_hit_at test_ui_hit_at
#define pointer_open test_pointer_open
#define pointer_next test_pointer_next
#define pointer_last test_pointer_last
#define keys_open test_keys_open
#define key_poll_many test_key_poll_many
#define main lock_main
#include "../progs/lock.c"
#include "i18n-stub.h"
#undef main
#undef getspnam
static int fixture_getspnam_r(const char *, struct spwd *, char *, size_t, struct spwd **);
static int fixture_duress_login_check(const char *, const char *);
#define getspnam_r fixture_getspnam_r
#define duress_login_check fixture_duress_login_check
#include "../progs/duress-shadow.c"
#undef duress_login_check
#undef getspnam_r
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>

extern const char *auth_confdir;
static char dir[PATH_MAX], confdir[PATH_MAX + 8];

/* The account: a password ("x": shadow's hashes are not looked at), or none. */
static char shadow_pw[256] = "x";
static struct spwd *fixture_getspnam(const char *name)
{
    static struct spwd sp;
    sp.sp_namp = (char *)name;
    sp.sp_pwdp = shadow_pw;
    return &sp;
}

static int fixture_getspnam_r(const char *name, struct spwd *entry, char *buf, size_t size, struct spwd **found)
{
    *entry = *fixture_getspnam(name);
    base_copy_z(buf, size, entry->sp_pwdp);
    entry->sp_pwdp = buf;
    *found = entry;
    return 0;
}

/* The devices' switches in the fixture rc.conf, read by the lock at its start. */
static int fingerprint_on, face_on;
static void set_devices(void)
{
    assert(rc_set("unlock_fingerprint", fingerprint_on ? "1" : "0") == 0);
    assert(rc_set("unlock_face", face_on ? "1" : "0") == 0);
}

#define COLS 100
#define ROWS 30
static char grid[ROWS][COLS + 1];
static int fake_ext, fake_out, fake_osk_state, fake_osk_out, fake_osk_toggles, fake_osk_sets, fake_locked;
static struct fake_hit { int col, row, ncols, nrows, id; } fake_hits[2][3]; /* by HIT_* */
static struct pointer_event fake_ptr[16], fake_ptr_cur;
static int fake_ptr_head, fake_ptr_tail;
int screen_open(const char *font) { (void)font; return 1; }
void screen_set_locked(int on) { fake_locked = !!on; }
int screen_extended(int on) { (void)on; return fake_ext; }
int screen_is_extended(void) { return fake_ext; }
int screen_output_current(void) { return fake_out; }
int screen_output_select(int i) { if (i < 0 || i > (fake_ext ? 1 : 0)) return -1; fake_out = i; return 0; }
void screen_draw_outputs(int output, void (*paint)(int, int, void *), void *arg)
{
    if (fake_ext) {
        for (int i = 0; i < 2; i++) {
            if (i == output) continue;
            fake_out = i;
            paint(i, 0, arg);
        }
    }
    fake_out = output;
    paint(output, 1, arg);
}
int keys_open(void) { return 1; }
int pointer_open(void) { return 1; }
int pointer_next(void)
{
    if (fake_ptr_head == fake_ptr_tail) return 0;
    fake_ptr_cur = fake_ptr[fake_ptr_head++];
    return 1;
}
const struct pointer_event *pointer_last(void) { return &fake_ptr_cur; }
static void push_click(int out, int col, int row)
{
    assert(fake_ptr_tail + 2 <= (int)(sizeof fake_ptr / sizeof *fake_ptr));
    fake_ptr[fake_ptr_tail++] = (struct pointer_event){ .output = out, .col = col, .row = row, .button = BTN_LEFT, .pressed = 1 };
    fake_ptr[fake_ptr_tail++] = (struct pointer_event){ .output = out, .col = col, .row = row, .button = BTN_LEFT, .pressed = 0 };
}
int screen_cols(void) { return COLS; }
int screen_rows(void) { return ROWS; }
void screen_pixels(int *w, int *h) { *w = COLS * 8; *h = ROWS * 16; }
void screen_cells(int *cw, int *ch, int *top) { *cw = 8; *ch = 16; *top = 24; }
void screen_fill(int col, int row, int ncols, int nrows, uint32_t rgb) { (void)col; (void)row; (void)ncols; (void)nrows; (void)rgb; }
void screen_fill_px(int x, int y, int w, int h, uint32_t rgb)
{
    (void)x; (void)y; (void)w; (void)h; (void)rgb;
    memset(grid, ' ', sizeof grid);
}
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
void screen_flush(void) {}
void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    (void)fg; (void)bg;
    for (int i = 0; s[i] && row >= 0 && row < ROWS && col + i < COLS; i++) grid[row][col + i] = s[i];
}
int screen_osk_height(void) { return fake_osk_state > OSK_HIDDEN ? 160 : 0; }
void screen_osk_set(int state) { fake_osk_state = state; fake_osk_out = fake_out; fake_osk_sets++; }
void screen_osk_toggle(void)
{
    fake_osk_state = fake_osk_state == OSK_HIDDEN ? OSK_FULL : OSK_HIDDEN;
    fake_osk_out = fake_out;
    fake_osk_toggles++;
}
void ui_hits_clear(void) { memset(fake_hits[fake_out], 0, sizeof fake_hits[fake_out]); }
void ui_hit(int col, int row, int ncols, int nrows, int id)
{
    fake_hits[fake_out][id] = (struct fake_hit){ col, row, ncols, nrows, id };
}
int ui_hit_at(int col, int row)
{
    for (const struct fake_hit *h = fake_hits[fake_out]; h < fake_hits[fake_out] + 3; h++)
        if (h->id && col >= h->col && col < h->col + h->ncols && row >= h->row && row < h->row + h->nrows) return h->id;
    return -1;
}

/* The accelerometer (cc_rotation) and the kernel's events of it. */
static int accelerometer, fake_rotate, rotate_fails, fake_rotations, kernel = -1;
int cc_rotation(int tablet_on, int *on, int toggle)
{
    (void)tablet_on;
    if (!accelerometer) return 0;
    if (toggle && rotate_fails) { errno = EROFS; return 0; }
    if (toggle) { fake_rotate = !fake_rotate; fake_rotations++; }
    *on = fake_rotate;
    return 1;
}
int open_uevent_socket(void)
{
    int fd[2];
    if (kernel >= 0) close(kernel);
    assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fd) == 0);
    kernel = fd[1];
    return fd[0];
}

static int shown(const char *text)
{
    for (int r = 0; r < ROWS; r++) {
        grid[r][COLS] = '\0';
        if (strstr(grid[r], text)) return 1;
    }
    return 0;
}

/* What is typed: each group once its text is shown ("" at once) and, with
 * after_ms, that long after the step before; then (if set) is done first. */
static struct { const char *when, *keys; void (*then)(void); int after_ms; } script[8];
static int step_at, key_at;
static double t0, step_since;

int key_poll_many(struct pollfd *extra, size_t count, int timeout_ms)
{
    (void)timeout_ms;
    if (base_monotonic_ms() - t0 > 10000) {
        fprintf(stderr, "stuck at step %d; the screen:\n", step_at);
        for (int r = 0; r < ROWS; r++) fprintf(stderr, "%s\n", grid[r]);
        abort();
    }
    if (pointer_next()) return K_POINTER;
    if (count > 0 && poll(extra, count, 20) > 0) return 0;
    if (count == 0) usleep(20000);
    for (size_t i = 0; i < count; i++) extra[i].revents = 0;
    if (script[step_at].keys == NULL || (key_at == 0 && (!shown(script[step_at].when) ||
        base_monotonic_ms() - step_since < script[step_at].after_ms))) return 0;
    if (key_at == 0 && script[step_at].then) script[step_at].then();
    if (script[step_at].keys[0] == '\0') {
        step_at++;
        step_since = base_monotonic_ms();
        return pointer_next() ? K_POINTER : 0;
    }
    int key = (unsigned char)script[step_at].keys[key_at++];
    if (script[step_at].keys[key_at] == '\0') {
        step_at++;
        step_since = base_monotonic_ms();
        key_at = 0;
    }
    return key;
}

static void put(const char *name, const char *text, int mode, int in_confdir)
{
    char path[2 * PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", in_confdir ? confdir : dir, name);
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
    assert(chmod(path, (mode_t)mode) == 0);
}

/* The system bus: a socket listening at bus_path (it starts with the lock
 * screen at boot). */
static char bus_path[sizeof ((struct sockaddr_un *)0)->sun_path], finger_pid[PATH_MAX + 16];
static int bus_fd = -1;
static void start_bus(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    assert(access(finger_pid, F_OK) != 0); /* its module has not run yet */
    memcpy(a.sun_path, bus_path, sizeof a.sun_path);
    bus_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(bus_fd >= 0 && bind(bus_fd, (struct sockaddr *)&a, sizeof a) == 0 && listen(bus_fd, 8) == 0);
}

static double unlocked_at;
static void unlock_account(void)
{
    char path[2 * PATH_MAX];
    snprintf(path, sizeof path, "%s/locked", dir);
    assert(unlink(path) == 0);
    unlocked_at = base_monotonic_ms();
}

static int lines_in(const char *name)
{
    char path[2 * PATH_MAX], line[64];
    int n = 0;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) n++;
    if (f) fclose(f);
    return n;
}

/* The device of a case (ways[1], the fingerprint; ways[2], the face), its
 * script's files (NAME.pid, NAME.runs) and its runs before the case. */
static int dev;
static const char *dev_name;
static int dev_runs;

static int runs_of_dev(void)
{
    char name[32];
    snprintf(name, sizeof name, "%s.runs", dev_name);
    return lines_in(name);
}

/* The device's last run: its module's PAM process must have ended; its
 * command (a session of its own, pam_exec) is ended here. */
static void end_dev(void)
{
    char path[2 * PATH_MAX];
    int pid = 0, pam = 0;
    snprintf(path, sizeof path, "%s/%s.pid", dir, dev_name);
    FILE *f = fopen(path, "r");
    assert(f && fscanf(f, "%d %d", &pid, &pam) == 2 && pid > 0 && pam > 0);
    fclose(f);
    assert(kill(pam, 0) < 0 && errno == ESRCH);
    kill(-pid, SIGKILL);
}

static void stopped(void)
{
    assert(ways[dev].idle && ways[dev].a.pid == 0 && runs_of_dev() == dev_runs + 1);
    end_dev();
}
static void not_again(void) { assert(ways[dev].idle && runs_of_dev() == dev_runs + 1); }
static void again(void) { assert(!ways[dev].idle && runs_of_dev() == dev_runs + 2); }

static void click_blank(void) { push_click(0, 0, 0); }
static void click_osk_top_edge(void)
{
    const struct fake_hit *h = &fake_hits[0][HIT_OSK];
    assert(fake_osk_state == OSK_HIDDEN && h->id && h->nrows == 3 && h->ncols >= 24);
    push_click(0, h->col + h->ncols - 1, h->row);
}
static void click_osk_other_output(void)
{
    const struct fake_hit *h = &fake_hits[1][HIT_OSK];
    assert(fake_osk_state == OSK_FULL && fake_osk_out == 0 && h->id);
    push_click(1, h->col, h->row + h->nrows - 1);
}
static void click_osk_same_output(void)
{
    const struct fake_hit *h = &fake_hits[1][HIT_OSK];
    assert(fake_osk_state == OSK_FULL && fake_osk_out == 1 && fake_out == 1 && h->id);
    push_click(1, h->col + h->ncols / 2, h->row + 1);
}
static void assert_osk_hidden(void) { assert(fake_osk_state == OSK_HIDDEN && fake_out == 1); }
static void assert_osk_off_hidden(void) { assert(!shown("On-screen keyboard") && fake_hits[0][HIT_OSK].id == 0); }

static void sensor_comes(void)
{
    static const char event[] = "add@/devices/platform/accel/iio:device0\0ACTION=add\0SUBSYSTEM=iio";
    assert(!shown("Rotate") && fake_hits[0][HIT_ROTATE].id == 0);
    accelerometer = 1;
    assert(send(kernel, event, sizeof event, 0) == sizeof event);
}
static void click_rotate(void)
{
    const struct fake_hit *h = &fake_hits[fake_ext][HIT_ROTATE];
    assert(h->id && fake_out == 0);
    push_click(fake_ext, h->col + h->ncols / 2, h->row + h->nrows / 2);
}
static void click_rotate_refused(void) { rotate_fails = 1; click_rotate(); }
static void click_rotate_again(void) { rotate_fails = 0; click_rotate(); }
static void sensor_goes(void)
{
    assert(shown("Rotate on") && !shown("Cannot write"));
    click_rotate();
    accelerometer = 0;
}
static void assert_no_rotate(void) { assert(!shown("Rotate") && !shown("Cannot write")); }

/* Run the lock with this script and check that completion wipes input. */
static void run_as(int viewing, int status)
{
    memset(grid, ' ', sizeof grid);
    memset(fake_hits, 0, sizeof fake_hits);
    fake_out = fake_osk_state = fake_osk_out = fake_osk_toggles = fake_osk_sets = 0;
    fake_ptr_head = fake_ptr_tail = 0;
    snprintf(osk_setting, sizeof osk_setting, "tablet");
    for (int i = 0; i < NWAYS; i++) {
        memset(&ways[i].a, 0, sizeof ways[i].a);
        ways[i].on = ways[i].rc == NULL;
        ways[i].again_at = 0;
        ways[i].idle = 0;
    }
    setting = 0;
    submitted = 0;
    status_line[0] = '\0';
    ui_edit_wipe(&password);
    set_devices();
    step_at = key_at = 0;
    t0 = step_since = base_monotonic_ms();
    assert(lock_main(viewing ? 2 : 1, (char *[]){ "lock", viewing ? "--view" : NULL, NULL }) == status);
    for (int i = 0; i < NWAYS; i++) assert(ways[i].a.pid == 0);
    assert(password.caret == 0 && !memcmp(typed, (char[sizeof typed]){0}, sizeof typed));
    assert(!memcmp(pending_pw, (char[sizeof pending_pw]){0}, sizeof pending_pw));
}

static void run(void) { run_as(0, 0); }

static void stop_view(void)
{
    assert(!shown("New password:") && !ways[0].on && !ways[0].a.pid && !ways[1].on && !ways[2].on);
    assert(!typed[0] && !pending_pw[0] && !submitted);
    assert(raise(SIGTERM) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    assert(unsetenv("LOCACHY_CONTROL") == 0); /* no process 1: the lock tells nobody it is shown */
    assert(unlink(RC_CONF) == 0 || errno == ENOENT);
    assert(mkdir(argv[1], 0700) == 0 && realpath(argv[1], dir));
    snprintf(confdir, sizeof confdir, "%s/pam.d", dir);
    assert(mkdir(confdir, 0700) == 0);
    auth_confdir = confdir;
    assert(snprintf(bus_path, sizeof bus_path, "%s/bus", dir) < (int)sizeof bus_path);
    snprintf(finger_pid, sizeof finger_pid, "%s/finger.pid", dir);
    system_bus = bus_path;
    char text[2 * PATH_MAX + 300];

    put("password.sh", "#!/bin/bash\nIFS= read -r -d '' pw\n[ \"$pw\" = secret ]\n", 0755, 0);
    snprintf(text, sizeof text, "#!/bin/bash\necho run >> %s/runs\n[ -e %s/locked ] || exit 0\n"
             "echo 'The account is locked due to 3 failed logins.'\necho '(10 minutes left to unlock)'\nexit 1\n", dir, dir);
    put("locked.sh", text, 0755, 0);
    snprintf(text, sizeof text, "#!/bin/bash\necho $$ $PPID > %s/finger.pid\necho $$ >> %s/finger.runs\n"
             "echo 'Place your finger on the reader'\nsleep 30\nexit 1\n", dir, dir);
    put("finger.sh", text, 0755, 0);
    snprintf(text, sizeof text, "#!/bin/bash\necho $$ $PPID > %s/face.pid\necho $$ >> %s/face.runs\n"
             "echo 'Look at the camera'\nsleep 30\nexit 1\n", dir, dir);
    put("face.sh", text, 0755, 0);
    snprintf(text, sizeof text, "#!/bin/bash\nIFS= read -r -d '' pw\nprintf '%%s' \"$pw\" > %s/changed.to\n", dir);
    put("change.sh", text, 0755, 0);
    /* As Arch's system-auth: a wrong password is "Authentication failure". */
    snprintf(text, sizeof text, "auth requisite pam_exec.so stdout quiet %s/locked.sh\n"
             "auth [success=1 default=ignore] pam_exec.so expose_authtok quiet %s/password.sh\n"
             "auth requisite pam_deny.so\nauth required pam_permit.so\naccount required pam_permit.so\n", dir, dir);
    put("locachy-lock", text, 0644, 1);
    snprintf(text, sizeof text, "auth required pam_exec.so stdout quiet %s/finger.sh\naccount required pam_permit.so\n", dir);
    put("locachy-lock-fingerprint", text, 0644, 1);
    snprintf(text, sizeof text, "auth required pam_exec.so stdout quiet %s/face.sh\naccount required pam_permit.so\n", dir);
    put("locachy-lock-face", text, 0644, 1);
    snprintf(text, sizeof text, "password required pam_exec.so expose_authtok quiet %s/change.sh\n", dir);
    put("passwd", text, 0644, 1);

    /* Typed before PAM asks, then a wrong one, then the right one. */
    script[0].when = "";
    script[0].keys = "wrong\n";
    script[1].when = "Wrong password.";
    script[1].keys = "secre\bet\n";
    script[2].keys = NULL;
    run();
    assert(shown("Password:") && shown("Checking..."));
    puts("PASS typed before PAM asks, a wrong password refused and shown, Backspace, the right one unlocks");

    /* The fingerprint at boot: the system bus is not up yet, so it waits
     * (its module would fail at once and be tried only 30 s later), and
     * starts as soon as the bus listens. Its words shown; the password
     * unlocks and the waiting fingerprint's PAM process is ended. (pam_exec
     * runs its command in a session of its own, which process 1 ends with
     * the lock's cgroup.) */
    fingerprint_on = 1;
    char path[2 * PATH_MAX];
    snprintf(path, sizeof path, "%s", finger_pid);
    script[0].when = "Fingerprint: waiting for the system bus";
    script[0].keys = "";
    script[0].then = start_bus;
    script[1].when = "Fingerprint: Place your finger on the reader";
    script[1].keys = "secret\n";
    script[2].keys = NULL;
    run();
    script[0].then = NULL;
    FILE *f = fopen(path, "r");
    int pid = 0, pam = 0;
    assert(f && fscanf(f, "%d %d", &pid, &pam) == 2 && pid > 0 && pam > 0);
    fclose(f);
    assert(kill(pam, 0) < 0 && errno == ESRCH);
    kill(-pid, SIGKILL);
    puts("PASS the fingerprint waits for the system bus at boot and starts as soon as it listens");
    puts("PASS with the fingerprint on, its module's words are shown; the password unlocks and ends it");

    /* With the bus up from the start (a lock after boot), it starts at once. */
    unlink(path);
    script[0].when = "Fingerprint: Place your finger on the reader";
    script[0].keys = "secret\n";
    script[1].keys = NULL;
    run();
    assert(!shown("waiting for the system bus"));
    f = fopen(path, "r");
    assert(f && fscanf(f, "%d %d", &pid, &pam) == 2);
    fclose(f);
    kill(-pid, SIGKILL);
    puts("PASS with the system bus up, the fingerprint starts at once");

    /* Nobody at the lock: some time after its start or the last key (here
     * one second; two minutes on the machine, GNOME's) a device (the
     * fingerprint, then the face) stops, its PAM process ended, and it is
     * not tried again while nobody is there. A key starts it again. */
    idle_ms = 1000;
    for (dev = 1; dev <= 2; dev++) {
        char idle_text[64], start_text[64];
        dev_name = dev == 1 ? "finger" : "face";
        fingerprint_on = dev == 1;
        face_on = dev == 2;
        snprintf(idle_text, sizeof idle_text, "%s: Click or press a key", ways[dev].label);
        snprintf(start_text, sizeof start_text, "%s: %s", ways[dev].label,
                 dev == 1 ? "Place your finger on the reader" : "Look at the camera");
        dev_runs = runs_of_dev();
        script[0].when = idle_text;
        script[0].keys = "";
        script[0].then = stopped;
        script[1].when = idle_text;
        script[1].after_ms = 2500; /* longer than the 2 s before a way is tried again */
        script[1].keys = "\033";
        script[1].then = not_again;
        script[2].when = start_text;
        script[2].keys = "secret\n";
        script[2].then = again;
        script[3].keys = NULL;
        run();
        end_dev();
        for (int i = 0; i < 3; i++) {
            script[i].then = NULL;
            script[i].after_ms = 0;
        }
        printf("PASS nobody at the lock: the %s stops after the idle time and is not tried again; "
               "a key starts it again\n", dev == 1 ? "fingerprint" : "face");
    }
    idle_ms = 2 * 60 * 1000;
    fingerprint_on = face_on = 0;

    /* Esc clears what is typed. */
    script[0].when = "Password:";
    script[0].keys = "nope\033secret\n";
    script[1].keys = NULL;
    run();
    puts("PASS Esc clears what is typed");

    /* A locked account (pam_faillock): refused before asking, its words
     * shown, tried again after 2 s, not at once over and over. */
    put("locked", "", 0644, 0);
    int runs = lines_in("runs");
    script[0].when = "(10 minutes left to unlock)";
    script[0].keys = "";
    script[0].then = unlock_account;
    script[1].when = "";
    script[1].keys = "secret\n";
    script[2].keys = NULL;
    run();
    script[0].then = NULL;
    assert(lines_in("runs") == runs + 2 && base_monotonic_ms() - unlocked_at > 1000);
    puts("PASS a locked account: its module's words shown, tried again after 2 s; then the password unlocks");

    /* The login screen's own large On-screen keyboard button opens, moves
     * across outputs, and closes the keyboard even when tablet mode is off. */
    fake_ext = 1;
    assert(rc_set("osk", "tablet") == 0);
    script[0] = (typeof(script[0])){ "On-screen keyboard", "", click_blank, 0 };
    script[1] = (typeof(script[0])){ "On-screen keyboard", "", click_osk_top_edge, 0 };
    script[2] = (typeof(script[0])){ "On-screen keyboard", "", click_osk_other_output, 0 };
    script[3] = (typeof(script[0])){ "On-screen keyboard", "", click_osk_same_output, 0 };
    script[4] = (typeof(script[0])){ "On-screen keyboard", "secret\n", assert_osk_hidden, 0 };
    script[5].keys = NULL;
    run();
    assert(fake_osk_toggles == 2 && fake_osk_sets == 1);
    fake_ext = 0;
    assert(rc_set("osk", "off") == 0);
    script[0] = (typeof(script[0])){ "Password:", "secret\n", assert_osk_off_hidden, 0 };
    script[1].keys = NULL;
    run();
    assert(rc_set("osk", "tablet") == 0);
    memset(script, 0, sizeof script);
    puts("PASS login screen's own large On-screen keyboard button toggles, moves across outputs, and hides when osk=off");

    /* The rotation button: there once the accelerometer is (at boot it can come
     * after the lock), it turns automatic rotation on and off from any screen,
     * leaves the keyboard on its own, and says when that cannot be saved. */
    fake_ext = 1;
    script[0] = (typeof(script[0])){ "Password:", "", sensor_comes, 0 };
    script[1] = (typeof(script[0])){ "Rotate lock", "", click_rotate, 0 };
    script[2] = (typeof(script[0])){ "Rotate on", "", click_rotate, 0 };
    script[3] = (typeof(script[0])){ "Rotate lock", "", click_rotate_refused, 0 };
    script[4] = (typeof(script[0])){ "Read-only file system", "", click_rotate_again, 0 };
    script[5] = (typeof(script[0])){ "Rotate on", "", sensor_goes, 0 };
    script[6] = (typeof(script[0])){ "On-screen keyboard", "secret\n", assert_no_rotate, 100 };
    script[7].keys = NULL;
    run();
    assert(fake_rotations == 3 && !fake_osk_toggles && !fake_osk_sets && fake_out == 0);
    fake_ext = 0;
    memset(script, 0, sizeof script);
    puts("PASS the lock's rotation button comes with the accelerometer, toggles from any screen, says why a write failed, and goes with it");

    /* Locked ("!" or "*") or missing shadow entry must NOT enter unauthenticated
     * password setup; only a genuinely empty shadow field ("") does. */
    strcpy(shadow_pw, "!");
    script[0].when = "Password:";
    script[0].keys = "secret\n";
    script[1].keys = NULL;
    run();
    assert(!setting && fake_locked);
    strcpy(shadow_pw, "*");
    script[0].when = "Password:";
    script[0].keys = "secret\n";
    script[1].keys = NULL;
    run();
    assert(!setting && fake_locked);
    puts("PASS locked shadow entries (! / *) stay in normal authentication mode");

    /* The login check a wipe depends on: 0 only when the password is certainly
     * another one. libxcrypt refuses an unknown hash: that is -1, not 0. */
    assert(fixture_duress_login_check(user, "secret") == 0); /* "*": no password to type */
    const char *hash = crypt("secret", "$6$fixture$");
    assert(hash && hash[0] != '*' && strlen(hash) < sizeof shadow_pw);
    strcpy(shadow_pw, hash);
    assert(fixture_duress_login_check(user, "secret") == 1 && fixture_duress_login_check(user, "other") == 0);
    strcpy(shadow_pw, "$9$x");
    assert(fixture_duress_login_check(user, "secret") == -1);
    puts("PASS the login check: match 1, mismatch or no password 0, a hash crypt refuses -1 (never wipes)");

    /* No password at all (empty shadow field): one is set first (passwd), then it unlocks. */
    strcpy(shadow_pw, "");
    fingerprint_on = 1; /* not while setting one */
    script[0].when = "Set the first password on this computer, not in the view.";
    script[0].keys = "n3w pass\n";
    script[1] = (typeof(script[1])){ .when = script[0].when, .keys = "", .then = stop_view };
    run_as(1, 128 + SIGTERM);
    snprintf(path, sizeof path, "%s/changed.to", dir);
    assert(access(path, F_OK) < 0 && errno == ENOENT);
    puts("PASS lock --view refuses first password setup and directs the user to the local screen");
    script[0].when = "There is no password yet";
    script[0].keys = "n3w pass\n";
    script[1].keys = NULL;
    run();
    assert(!ways[1].on);
    snprintf(path, sizeof path, "%s/changed.to", dir);
    f = fopen(path, "r");
    assert(f && fgets(text, sizeof text, f) && strcmp(text, "n3w pass") == 0);
    fclose(f);
    puts("PASS an account with an empty shadow password sets one first (PAM passwd), then it unlocks");
    puts("ALL PASSED");
    return 0;
}
