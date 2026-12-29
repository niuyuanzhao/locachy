/* A start that stops before its root (init.c): why and the kernel's log go to
 * LOCachy's own ESP and to no other, within a time and a size, and the next
 * mount of that ESP clears an old one away; the ESP is not mounted inside a
 * hibernation image; the passphrase page says that there is no input device,
 * waits for one without waking up, and takes it when it comes; a root that
 * cannot be switched to leaves /dev where it was.
 * The block devices, the ESPs' trees, the kernel's log, the clock and the
 * input devices are files and stand-ins in a new directory; the child that
 * writes, conf_write_atomic and the uevent parser are the real ones. No
 * device, no real mount, no privileges:
 *   test-init-boot-failed NEW_DIRECTORY
 * With root and mkfs.fat it also writes to a real FAT32 in its own mount
 * namespace. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "internal.h"
#include "config.h"
#include "exec.h"
#include "file-io.h"

static int fx_access(const char *, int);
static int fx_mkdir(const char *, mode_t);
static int fx_chmod(const char *, mode_t);
static int fx_unlink(const char *);
static int fx_open(const char *, int, ...);
static int fx_ioctl(int, unsigned long, ...);
static DIR *fx_opendir(const char *);
static int fx_mount(const char *, const char *, const char *, unsigned long, const void *);
static int fx_umount(const char *);
static void fx_sync(void) {}
/* A disk that does not answer: not the 10 s here. */
static int fx_child_wait(pid_t pid, int ms, unsigned flags, int *status)
{ assert(ms == 10000); return base_child_wait(pid, 1000, flags, status); }
static int fx_klogctl(int, char *, int);
static int fx_conf_write_atomic(const char *, const void *, size_t, mode_t);
static int fx_write_file(int, const char *, const char *);
static ssize_t fx_read_text(const char *, char *, size_t);
static int64_t fx_monotonic_ms(void);
static int fx_deadline_left_ms(const struct base_deadline *);
static int fx_input_event_each(int (*)(const char *, void *), void *);
static int fx_uevent_socket(void);
static int fx_keys_open(void);
static int fx_keys_keyboards(struct keys_keyboard *, int);
static int fx_gamepad_present(void) { return 0; }
static int fx_key_poll_many(struct pollfd *, size_t, int);
static int fx_output_get(int, struct screen_output *);
static void fx_fill(int, int, int, int, uint32_t);
static void fx_text(int, int, const char *, uint32_t, uint32_t);
static void fx_flush(void) {}
static void test_say(const char *, ...) __attribute__((format(printf, 1, 2)));

#define SLEEP_HOOK_DIR "/nonexistent/locachy-system-sleep"
#define access fx_access
#define mkdir fx_mkdir
#define chmod fx_chmod
#define unlink fx_unlink
#define remove fx_unlink
#define open fx_open
#define ioctl fx_ioctl
#define opendir fx_opendir
#define mount fx_mount
#define umount fx_umount
#define sync fx_sync
#define klogctl fx_klogctl
#define conf_write_atomic fx_conf_write_atomic
#define base_write_file fx_write_file
#define base_read_text fx_read_text
#define base_child_wait fx_child_wait
#define base_monotonic_ms fx_monotonic_ms
#define base_deadline_left_ms fx_deadline_left_ms
#define base_input_event_each fx_input_event_each
#define open_uevent_socket fx_uevent_socket
#define keys_open fx_keys_open
#define keys_keyboards fx_keys_keyboards
#define gamepad_present fx_gamepad_present
#define key_poll_many fx_key_poll_many
#define screen_output_get fx_output_get
#define screen_fill fx_fill
#define screen_text fx_text
#define screen_flush fx_flush
#define say test_say
#define main init_main
#include "../init/init.c"
#undef main
#undef access
#undef mkdir
#undef chmod
#undef unlink
#undef remove
#undef open
#undef ioctl
#undef opendir
#undef mount
#undef umount
#undef sync
#undef klogctl
#undef conf_write_atomic
#undef base_write_file
#undef base_read_text
#undef base_child_wait
#undef base_monotonic_ms
#undef base_deadline_left_ms

int apps_seat_suspend(int suspend) { (void)suspend; return 0; }
int apps_stop_program(const char *program) { (void)program; return 0; }
int apps_session_holding(const char *cgroup) { (void)cgroup; return 0; }

static char dir[512];
static char mounted[32];     /* the ESP at /efi in this process: its tree is DIR/esp-NAME */
static int real_fat;         /* /efi and its device are real (the last test) */
static int hang, busy, high;
static char moves[512];      /* MS_MOVE, in order */

/* ---- files ---- */

static char *in_dir(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char *in_dir(const char *fmt, ...)
{
    static char out[4][1024];
    static int turn;
    char *p = out[turn = (turn + 1) % 4];
    size_t n = (size_t)snprintf(p, sizeof out[0], "%s/", dir);
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(p + n, sizeof out[0] - n, fmt, ap);
    va_end(ap);
    assert(len >= 0 && (size_t)len < sizeof out[0] - n);
    return p;
}

/* Where the fixture keeps path; one it does not know is not there. */
static const char *mapped(const char *path)
{
    if (!strncmp(path, "/efi", 4)) return real_fat ? path : in_dir("%s%s", mounted[0] ? mounted : "nothing-mounted", path + 4);
    if (!strncmp(path, "/dev/", 5)) return in_dir("dev/%s", path + 5);
    if (!strcmp(path, "/sys/class/block")) return in_dir("block");
    return "/nonexistent/fixture";
}

static void put(const char *path, const void *data, size_t size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    assert(fd >= 0 && write(fd, data, size) == (ssize_t)size && close(fd) == 0);
}

static int fx_access(const char *path, int mode) { return access(mapped(path), mode); }
static int fx_unlink(const char *path) { return unlink(mapped(path)); }
static int fx_mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
static int fx_chmod(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
static DIR *fx_opendir(const char *path) { return opendir(mapped(path)); }
static ssize_t fx_read_text(const char *path, char *out, size_t size)
{
    assert(!strcmp(path, "/etc/locachy/boot-policy"));
    return snprintf(out, size, "lock_mode=%s\nduress=0\n", high ? "high" : "low");
}
static int fx_conf_write_atomic(const char *path, const void *data, size_t size, mode_t mode)
{ return conf_write_atomic(mapped(path), data, size, mode); }

static int fx_mount(const char *what, const char *where, const char *type, unsigned long flags, const void *data)
{
    if (flags & MS_MOVE) {
        size_t n = strlen(moves);
        snprintf(moves + n, sizeof moves - n, "%s>%s ", what, where);
        if (!strcmp(what, "/proc")) { errno = ENOENT; return -1; } /* a root without that directory */
        return 0;
    }
    assert(!strcmp(where, "/efi") && !strcmp(type, "vfat"));
    FILE *f = fopen(in_dir("mounts"), "a");
    assert(f && fprintf(f, "%s\n", what) > 0 && fclose(f) == 0);
    if (real_fat) return mount(mapped(what), where, type, flags, data);
    while (hang) pause(); /* a disk that does not answer */
    snprintf(mounted, sizeof mounted, "esp-%.20s", what + 5);
    put(in_dir("MOUNTED"), what, strlen(what));
    return 0;
}

static int fx_umount(const char *where)
{
    assert(!strcmp(where, "/efi"));
    if (real_fat) return umount(where);
    if (busy) { errno = EBUSY; return -1; }
    mounted[0] = '\0';
    return unlink(in_dir("MOUNTED"));
}

/* A partition NAME: FAT32, with that label, and an empty tree. */
static void partition(const char *name, const char *label)
{
    char head[512] = { 0 };
    memcpy(head + 82, "FAT32   ", 8);
    snprintf(head + 71, 12, "%-11s", label);
    memcpy(head + 82, "FAT32   ", 8); /* over the text's NUL */
    put(in_dir("dev/%s", name), head, sizeof head);
    put(in_dir("block/%s", name), "", 0);
    assert(mkdir(in_dir("esp-%s", name), 0700) == 0 && mkdir(in_dir("esp-%s/EFI", name), 0700) == 0);
}

static void no_partition(const char *name)
{
    assert(unlink(in_dir("dev/%s", name)) == 0 && unlink(in_dir("block/%s", name)) == 0);
}

/* The names in a directory of the fixture. */
static int entries(const char *path)
{
    DIR *d = opendir(path);
    assert(d);
    int n = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) if (e->d_name[0] != '.' || strlen(e->d_name) > 2) n++;
    closedir(d);
    return n;
}

static char *text_of(const char *path, size_t *size)
{
    static char text[4 << 20];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, text, sizeof text - 1);
    if (fd >= 0) close(fd);
    text[n < 0 ? 0 : n] = '\0';
    if (size) *size = n < 0 ? 0 : (size_t)n;
    return n < 0 ? NULL : text;
}

/* ---- the kernel's log ---- */

static char klog[4 << 20], said[8192];
static int klog_len, klog_refused;

static void test_say(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    n = n < (int)sizeof line - 2 ? n : (int)sizeof line - 2;
    line[n++] = '\n';
    line[n] = '\0';
    assert(klog_len + n < (int)sizeof klog && strlen(said) + (size_t)n < sizeof said);
    memcpy(klog + klog_len, line, (size_t)n);
    klog_len += n;
    strcat(said, line);
}

static int fx_klogctl(int action, char *buf, int size)
{
    if (klog_refused) { errno = EPERM; return -1; }
    if (action == 10) return klog_len;
    assert(action == 3);
    int n = klog_len < size ? klog_len : size; /* the newest, as syslog(2) says */
    memcpy(buf, klog + klog_len - n, (size_t)n);
    return n;
}

static void fill_log(int size)
{
    said[0] = '\0';
    memset(klog, 'x', (size_t)size);
    memcpy(klog, "OLDEST", 6);
    klog[size - 1] = '\n';
    klog_len = size;
}

/* ---- the clock and the input devices ---- */

enum event { END, KEYBOARD, TOUCH, TOUCH_GONE };
struct step { int64_t at; enum event what; };
static const struct step *script;
static const char *typed_next;
static int64_t clock_ms, told_at;
static int polls, scans, keyboard_there, keyboard_found, touch_there, touch_pipe[2], most_fds, uevents[2] = { -1, -1 };
static char page[4096];

static int64_t fx_monotonic_ms(void) { return clock_ms; }
static int fx_deadline_left_ms(const struct base_deadline *d) { return d->at_ms > clock_ms ? (int)(d->at_ms - clock_ms) : 0; }
static int fx_uevent_socket(void)
{
    assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, uevents) == 0);
    return uevents[0];
}
static void uevent(const char *subsystem)
{
    char text[256];
    int n = snprintf(text, sizeof text, "add@/devices/fixture%cACTION=add%cSUBSYSTEM=%s%c", 0, 0, subsystem, 0);
    assert(send(uevents[1], text, (size_t)n, 0) == n);
}
static int fx_keys_open(void) { scans++; keyboard_found = keyboard_there; return 1; } /* 1: a volume key */
static int fx_keys_keyboards(struct keys_keyboard *out, int max) { (void)out; assert(max > 0); return keyboard_found; }
static int fx_input_event_each(int (*fn)(const char *, void *), void *arg)
{ return touch_there ? fn("/dev/input/event0", arg) : 0; }
static int fx_open(const char *path, int flags, ...)
{
    if (!strcmp(path, "/dev/input/event0")) return fcntl(touch_pipe[0], F_DUPFD_CLOEXEC, 0);
    return open(mapped(path), flags);
}
static int fx_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    (void)fd;
    if (request == EVIOCGABS(ABS_MT_POSITION_X) || request == EVIOCGABS(ABS_MT_POSITION_Y) || request == EVIOCGABS(ABS_MT_SLOT)) {
        *(struct input_absinfo *)arg = (struct input_absinfo){ .maximum = 100 };
        return 0;
    }
    if (request == EVIOCGPROP(sizeof(unsigned long))) { memset(arg, 0, sizeof(unsigned long)); return 0; }
    errno = EINVAL;
    return -1;
}

static int fx_output_get(int index, struct screen_output *out)
{
    (void)index;
    memset(out, 0, sizeof *out);
    out->pixel_width = 1920; out->pixel_height = 1200; out->scale = 1;
    return 0;
}
static void fx_fill(int a, int b, int c, int d, uint32_t e) { (void)a; (void)b; (void)c; (void)d; (void)e; page[0] = '\0'; }
static void fx_text(int col, int row, const char *text, uint32_t fg, uint32_t bg)
{
    (void)col; (void)row; (void)fg; (void)bg;
    size_t n = strlen(page);
    snprintf(page + n, sizeof page - n, "%s\n", text);
}

/* The page waits: until its own deadline, or until the script's next event. */
static int fx_key_poll_many(struct pollfd *fds, size_t n, int timeout)
{
    assert(++polls < 40);
    if (told_at < 0 && strstr(page, "No keyboard or touch screen found")) { told_at = clock_ms; assert(strstr(page, "boot-failed.txt on the EFI partition: written")); }
    if ((int)n > most_fds) most_fds = (int)n;
    for (size_t i = 0; i < n; i++) fds[i].revents = 0;
    if (keyboard_found && *typed_next) return *typed_next++;
    if (script->what == END || (timeout >= 0 && clock_ms + timeout < script->at)) {
        if (timeout < 0) { puts("FAIL the passphrase page waits for an input device that it would never see"); exit(1); }
        clock_ms += timeout;
        return 0;
    }
    if (script->at > clock_ms) clock_ms = script->at;
    switch (script++->what) {
    case KEYBOARD: keyboard_there = 1; break;
    case TOUCH: assert(pipe2(touch_pipe, O_CLOEXEC | O_NONBLOCK) == 0); touch_there = 1; break;
    case TOUCH_GONE: close(touch_pipe[0]); close(touch_pipe[1]); touch_there = 0; break;
    case END: break;
    }
    uevent("usb"); /* not an input device: no scan of its own */
    uevent("input");
    int listening = n > 0 && fds[0].fd == uevents[0];
    if (!listening) { puts("FAIL the passphrase page does not listen for devices that come late"); exit(1); }
    assert(poll(fds, (nfds_t)n, 0) >= 0);
    return 0;
}

static void ask(const struct step *steps, const char *keys, char *out, size_t size)
{
    script = steps;
    typed_next = keys;
    clock_ms = 100000;
    told_at = -1;
    polls = scans = keyboard_found = touch_there = most_fds = 0;
    page[0] = '\0';
    ask_secret("fixture", "Passphrase", NULL, out, size);
    close(uevents[1]);
}

/* ---- the tests ---- */

static const char report[] = "esp-sdb1/EFI/locachy/boot-failed.txt";

static void test_where(void)
{
    partition("sda1", "");            /* another system's, on another disk */
    assert(mkdir(in_dir("esp-sda1/EFI/Microsoft"), 0700) == 0);
    partition("sdc1", "ARCHISO_EFI"); /* an installation medium's: only a boot loader */
    assert(mkdir(in_dir("esp-sdc1/EFI/BOOT"), 0700) == 0);
    partition("sdb1", "LOCACHY_EFI");
    assert(mkdir(in_dir("esp-sdb1/EFI/locachy"), 0700) == 0);
    put(in_dir("esp-sdb1/EFI/locachy/locachy.efi"), "MZ", 2);

    fill_log(3 << 20);
    const char *told = boot_failed("fixture reason");
    size_t size;
    char *text = text_of(in_dir("%s", report), &size);
    assert(!strcmp(told, "Log in EFI/locachy/boot-failed.txt on the EFI partition: written"));
    assert(text && size == 1u << 20 && !strstr(text, "OLDEST"));
    assert(strstr(text, "init: this start stops here: fixture reason\n"));
    assert(entries(in_dir("esp-sdb1/EFI/locachy")) == 2); /* no lock, no temporary file */
    assert(entries(in_dir("esp-sda1/EFI")) == 1 && entries(in_dir("esp-sdc1/EFI")) == 1);
    assert(access(in_dir("MOUNTED"), F_OK) != 0 && !mounted[0]);
    puts("PASS the reason and the newest 1 MiB of the log go to LOCachy's own ESP, no other is touched, none stays mounted");

    fill_log(5000);
    assert(strstr(boot_failed("another reason"), ": written"));
    text = text_of(in_dir("%s", report), &size);
    assert(text && !strncmp(text, "OLDEST", 6) && size < 6000 && strstr(text, "stops here: another reason\n"));
    assert(strstr(text, "init: removed an old /efi/EFI/locachy/boot-failed.txt\n") && !strstr(text, "fixture reason"));
    puts("PASS a later failure replaces the file, and a short log is whole");
}

static void test_refused(void)
{
    char *mounts = in_dir("mounts");
    assert(unlink(mounts) == 0);
    fill_log(5000);
    high = 1;
    assert(strstr(boot_failed("high reason"), ": not kept at the high threat level") && access(in_dir("mounts"), F_OK) != 0);
    high = 0;
    assert(!strstr(text_of(in_dir("%s", report), NULL), "high reason"));
    puts("PASS at the high threat level nothing is mounted or written, and the screen says so");

    klog_refused = 1;
    assert(strstr(boot_failed("no log"), strerror(EPERM)) && strstr(said, "boot-failed.txt: ") && access(in_dir("%s", report), F_OK) != 0);
    klog_refused = 0;
    assert(mkdir(in_dir("%s", report), 0700) == 0 && mkdir(in_dir("%s/full", report), 0700) == 0);
    assert(strstr(boot_failed("no file"), strerror(EINVAL)));
    assert(rmdir(in_dir("%s/full", report)) == 0 && rmdir(in_dir("%s", report)) == 0);
    assert(access(in_dir("MOUNTED"), F_OK) != 0);
    puts("PASS a log or a file that cannot be had is said, and stops nothing");

    hang = 1;
    double began = base_monotonic();
    assert(strstr(boot_failed("no disk"), strerror(ETIMEDOUT)));
    assert(base_monotonic() - began < 5 && waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD);
    hang = 0;
    puts("PASS a disk that does not answer holds process 1 for its time only");

    no_partition("sdb1");
    assert(strstr(boot_failed("not ours"), "LOCachy's partition was not found"));
    assert(mkdir(in_dir("esp-sda1/EFI/locachy"), 0700) == 0); /* a directory alone is not ours */
    assert(strstr(boot_failed("not ours"), "LOCachy's partition was not found"));
    assert(entries(in_dir("esp-sda1/EFI/locachy")) == 0 && rmdir(in_dir("esp-sda1/EFI/locachy")) == 0);
    assert(entries(in_dir("esp-sda1/EFI")) == 1 && access(in_dir("MOUNTED"), F_OK) != 0);
    puts("PASS without an ESP of LOCachy's nothing is written to another system's");
}

static void test_cleared(void)
{
    char head[512] = { 0 };
    memcpy(head + 71, "LOCACHY_EFIFAT32   ", 19);
    put(in_dir("dev/sdb1"), head, sizeof head);
    put(in_dir("block/sdb1"), "", 0);
    fill_log(5000);
    assert(strstr(boot_failed("an old reason"), ": written"));
    said[0] = '\0';
    nesp_cands = 0;
    esp_dev[0] = '\0';
    root_probe_only = -1;
    each_block_dev(check_disk_dev);
    root_probe_only = 0;
    esp_mount();
    assert(!strcmp(esp_dev, "/dev/sdb1") && !strcmp(mounted, "esp-sdb1"));
    assert(access(in_dir("%s", report), F_OK) != 0 && strstr(said, "init: removed an old /efi/EFI/locachy/boot-failed.txt\n"));
    puts("PASS a start that has its root clears the file of an earlier one away, and says so");
}

/* /sys/power/state: what the image would hold. */
static int in_image = -1;
static int fx_write_file(int at, const char *path, const char *text)
{
    (void)at;
    if (!strcmp(path, "/sys/power/state") && !strcmp(text, "disk")) in_image = access(in_dir("MOUNTED"), F_OK) == 0;
    return 0;
}

static void test_hibernation(void)
{
    zram_enabled = 0;
    klog_refused = 1; /* its own log is not looked at here */
    snprintf(swap_dev, sizeof swap_dev, "/dev/fixture-swap");
    assert(hibernate_attempt("hibernate", HIBERNATE_IN_SUSPEND) == 0);
    if (in_image) { puts("FAIL the ESP is mounted inside the hibernation image: writing to it before the resume damages it"); exit(1); }
    assert(!strcmp(mounted, "esp-sdb1") && !strcmp(esp_dev, "/dev/sdb1"));
    puts("PASS the ESP is not mounted inside the hibernation image, and is back after it");

    busy = 1;
    said[0] = '\0';
    assert(hibernate_attempt("hibernate", HIBERNATE_IN_SUSPEND) == 0);
    busy = 0;
    assert(in_image == 1 && strstr(said, "umount /efi before hibernation") && !strcmp(mounted, "esp-sdb1") && !strcmp(esp_dev, "/dev/sdb1"));
    assert(fx_umount("/efi") == 0);
    klog_refused = 0;
    puts("PASS an ESP in use is said, and hibernation goes on");
}

static void test_page(void)
{
    char secret[256];
    static const struct step none[] = { { 0, END } };
    fill_log(5000);
    keyboard_there = 1;
    ask(none, "ab\n", secret, sizeof secret);
    assert(!strcmp(secret, "ab") && told_at < 0 && access(in_dir("%s", report), F_OK) != 0);
    puts("PASS with a keyboard the page says nothing more and writes nothing");

    static const struct step late[] = { { 109000, KEYBOARD }, { 0, END } };
    keyboard_there = 0;
    ask(late, "ok\n", secret, sizeof secret);
    assert(!strcmp(secret, "ok") && clock_ms == 109000);
    assert(told_at == 105000 && !strstr(page, "No keyboard or touch screen found") && !strstr(page, "boot-failed.txt"));
    assert(polls <= 7 && scans == 2); /* the deadline, the device, the keys: no wakeup between them */
    const char *text = text_of(in_dir("%s", report), NULL);
    assert(text && strstr(text, "init: this start stops here: no keyboard or touch screen for the passphrase\n"));
    puts("PASS without an input device the page says so after 5 s, keeps why, sleeps, and takes the keyboard that comes");

    static const struct step touch[] = { { 102000, TOUCH }, { 103000, TOUCH_GONE }, { 111000, TOUCH }, { 112000, KEYBOARD }, { 0, END } };
    keyboard_there = 0;
    ask(touch, "t\n", secret, sizeof secret);
    assert(!strcmp(secret, "t") && told_at == 105000 && most_fds == 2 && scans == 5);
    close(touch_pipe[0]);
    close(touch_pipe[1]);
    puts("PASS a touch screen that comes late is used, and one that goes makes room for the next");
}

static void test_switch_root(void)
{
    moves[0] = '\0';
    assert(switch_root() == -1);
    if (strstr(moves, "/dev>")) { puts("FAIL a root that cannot be switched to keeps /dev: no screen, no keys, no ESP"); exit(1); }
    assert(!strcmp(moves, "/proc>/mnt/proc "));
    puts("PASS a root without a directory for /proc leaves /dev where the page and the ESP need it");
}

/* The same on the kernel's own FAT32: its modes, renames and lock file. */
static void test_real_fat(void)
{
    char image[1024], command[4400];
    snprintf(image, sizeof image, "%s", in_dir("esp.img"));
    if (geteuid() != 0 || access("/usr/bin/mkfs.fat", X_OK) != 0 || access("/dev/loop-control", R_OK | W_OK) != 0 ||
        unshare(CLONE_NEWNS) < 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0) {
        puts("SKIP a real FAT32: needs root, loop devices and mkfs.fat");
        return;
    }
    mkdir("/efi", 0755);
    snprintf(command, sizeof command, "truncate -s 64M '%s' && mkfs.fat -F 32 -n LOCACHY_EFI '%s' >/dev/null && losetup -f --show '%s' >'%s'",
             image, image, image, in_dir("loop"));
    if (system(command) != 0) { puts("SKIP a real FAT32: no loop device can be made here"); return; }
    char *loop = text_of(in_dir("loop"), NULL), device[64];
    assert(loop);
    snprintf(device, sizeof device, "%.60s", loop);
    device[strcspn(device, "\n")] = '\0';
    assert(mount(device, "/efi", "vfat", 0, NULL) == 0);
    assert(mkdir("/efi/EFI", 0700) == 0 && mkdir("/efi/EFI/locachy", 0700) == 0);
    put("/efi/EFI/locachy/locachy.efi", "MZ", 2);
    assert(umount("/efi") == 0);
    no_partition("sdb1");
    assert(symlink(device, in_dir("dev/loop")) == 0);
    put(in_dir("block/loop"), "", 0);
    real_fat = 1;
    int written = 1, there = 0, left = 0;
    for (int i = 0; i < 2; i++) { /* a new file, then one to replace */
        fill_log(300000);
        written &= strstr(boot_failed(i ? "second" : "first"), ": written") != NULL;
    }
    if (mount(device, "/efi", "vfat", MS_RDONLY, NULL) == 0) {
        size_t size;
        const char *text = text_of(BOOT_FAILED, &size);
        there = text && size > 300000 && !strncmp(text, "OLDEST", 6) && strstr(text, "stops here: second\n") != NULL;
        left = entries("/efi/EFI/locachy");
        umount("/efi");
    }
    real_fat = 0;
    snprintf(command, sizeof command, "losetup -d '%s'", device);
    assert(system(command) == 0);
    assert(written && there && left == 2);
    puts("PASS on a real FAT32 the file is written, replaced and there after a new mount");
}

int main(int argc, char **argv)
{
    assert(argc == 2 && strlen(argv[1]) < sizeof dir);
    setvbuf(stdout, NULL, _IOLBF, 0);
    snprintf(dir, sizeof dir, "%s", argv[1]);
    assert(mkdir(dir, 0700) == 0 && mkdir(in_dir("dev"), 0700) == 0 && mkdir(in_dir("block"), 0700) == 0);
    char full[PATH_MAX];
    assert(realpath(dir, full) && strlen(full) < sizeof dir); /* conf_write_atomic takes absolute paths */
    snprintf(dir, sizeof dir, "%.500s", full);
    test_where();
    test_refused();
    test_cleared();
    test_hibernation();
    test_page();
    test_switch_root();
    test_real_fat();
    return 0;
}
