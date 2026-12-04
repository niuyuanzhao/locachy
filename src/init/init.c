/*
 * /init, process 1 of LOCachy: the switcher, on a distribution's root. The
 * kernel starts it from our initramfs. It turns on the swap labelled
 * locachy-swap, and makes the ext4 file system labelled locachy-root, an
 * Arch-family root, the root of everything: / for itself and all it starts.
 * It loads the drivers for the devices there are from /lib/modules (and keeps
 * doing so for devices that appear), mounts the ESP at /efi, and starts
 * /usr/local/bin/home, which stays at the bottom of everything. It keeps the
 * kernel's log in /var/log/locachy. The system's one startup file is
 * /etc/locachy/rc.conf (base.h).
 *
 * Services, the service_NAME lines of rc.conf (shell commands), run beside
 * all that: never frozen, without the screen or the keyboard, started again
 * 5 s after they exit. SIGHUP reads rc.conf again (settings sends it after
 * saving): a service whose line has gone is ended, a new one is started, the
 * others keep running. SIGTERM reboots, and Ctrl+Alt+Del once its question
 * is answered Y (restart_show); SIGUSR2 powers off (as busybox's init); both
 * end everything first and leave / read-only. A
 * system job that runs (tools/JOBS.md) is waited for first, its screen and
 * the log saying so; asked again (Ctrl+Alt+Del, poweroff --force or reboot
 * --force: systemd's SIGRTMIN+14, +15) it goes ahead at once (shutdown_request).
 *
 * Home opens tasks. A task is a stack of programs: the one on top runs, the
 * ones below wait in base_call for it to return. A program on the screen
 * runs and has it (a DRM lease); every other one, home included, is frozen
 * with its memory pushed out to swap. With several screens each shows home
 * or a task, opened there from home: home has every screen no task shows,
 * each program a lease of its own screens, and they run side by side. The
 * keyboard (evdev fds) is on the screen last pressed on (its program tells
 * process 1 of a press, and on which of its screens when it has several:
 * "pointer-press SCREEN"); the pointer's devices are the program's whose
 * screen the pointer is on (it tells process 1 when the pointer goes onto
 * another program's screen), touch screens and pens the built-in panel's
 * program's. The shared display, and the lock, have every screen.
 * The shared compositor of the containers' windows (labwc) runs under
 * /usr/local/bin/locachy-seat, which implements the seatd protocol on a
 * private socket and translates take/release to seat activation/deactivation.
 *   open ARG...   (from home) the task ARG... is thawed at its top, or
 *                 started, on one screen home shows: the focused one (the
 *                 request came from there), else the built-in panel, else
 *                 the first; home, if it keeps another, is told "shown
 *                 TASK", else, left without one, is frozen until it is told
 *                 "back" or "ended".
 *   open-on SCREEN ARG...  (from home) the same on that screen (a connector).
 *   desktop-open  (from home) open the shared display, retaining it even
 *                 with no applications; only its current seat can close it
 *                 while empty.
 *   kill ARG...   (from home) the task ARG... is killed and cleaned up.
 *   call ARG...   (from the top of a task) it is frozen; ARG... starts on top.
 *   a program exits: the one below is thawed and told "returned NAME
 *                 STATUS"; if there is none, the task ends and home is told
 *                 "ended TASK STATUS".
 *   ThinkVantage / Super+Esc, which process 1 always sees on its own fds: the
 *                 task on the screen with the keyboard is frozen as it is,
 *                 and home is told "back TASK".
 *   switch next|prev  (from the program on a screen: a touchpad swipe) the
 *                 next or previous of home and the running tasks not on
 *                 another screen, in turn, there.
 *   lock          (from the program on the screen; key_lock, which process 1
 *                 also sees on its own fds; the lid closing, at boot unless
 *                 rc.conf has login_skip="1", and rc.conf's lock_after minutes
 *                 without input unless auto_lock="0" turns automatic locking
 *                 off: process 1 reads every input device for that, but on the
 *                 shared display labwc knows, and labwc-control asks)
 *                 /usr/local/bin/lock on top of everything, what had the screen
 *                 waiting as for home; while
 *                 it is there nothing else gets the screen and the home and
 *                 switch requests do nothing. It exiting 0 (someone
 *                 authenticated, through PAM) unlocks; any other end starts it
 *                 again.
 * Taking the screen and keyboard from a program: it is asked to release
 * them, and both are revoked anyway.
 *
 * Process 1 must never exit, so every error is logged and it carries on.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <net/if.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <signal.h>
#include <stddef.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"
#include "duress.h"
#include "apps.h"
#include "power-supply.h" /* power_supply_scan_ac: the one system AC rule */
#include "file-io.h" /* base_read_line, base_read_text, base_read_ll */
#include "jobs.h" /* JOBS_CGROUP, JOBS_DIR: where system jobs run; process 1 speaks none of their protocol */

#define FG    0xD0D0D0
#define BG    0x000000
#define MAX_TASKS 8
#define MAX_DEPTH 6
#define MAX_KBD 8
#ifndef CGROUP
#define CGROUP "/sys/fs/cgroup"
#endif
#ifndef DESKTOP_RUNTIME
#define DESKTOP_RUNTIME "/run/user/0"
#endif
#define MIB (1024.0 * 1024.0)

struct frame {
    char name[32];          /* the program and its first argument, for people */
    pid_t pid;              /* 0: empty */
    int ctl;                /* our end of its control socket */
    int reaped, status;     /* waited for already (by reap), and how it ended */
    int frozen;
    int reclaim_pending;    /* memory.reclaim deferred until after destination frame is shown */
    long long reclaim_bytes;
    pid_t reclaim_pid;      /* background reclaim helper child, if any */
    int holding;            /* base_session_hold: live link, not frozen */
    int caps_owned;         /* negotiated Caps Lock owned by this live link */
    double stop_deadline;   /* ms: lid close stopping this frame; 0: not stopping */
    int stop_killed;        /* escalated to cgroup.kill after stop_deadline */
    int shared_display;     /* release display without freezing shared infrastructure */
    int display_ready, display_retained, display_bar_lost;
    uint64_t desktop_wait;  /* visible empty-panel generation, or zero */
    uint64_t apps_hash;     /* the container states last pushed to its bar (apps_publish) */
    int apps_sent;          /* apps_hash holds what was sent */
    uint32_t lessee;        /* its DRM lease while it has the screen */
    uint32_t screens;       /* the screens it has (bits of places), while it has them */
    int pointer_kinds;      /* the pointer devices it has: POINTER_MOVING, POINTER_DIRECT */
    int kbd[MAX_KBD], nkbd; /* the keyboard fds lent to it */
    int *pointer;
    size_t npointer;        /* input devices for its libinput (pointer?) */
    int pointer_wanted;
    char pointer_paths[64][POINTER_PATH];
    char cgroup[48];
};

struct task {
    char key[128];          /* the argv that opened it, joined with spaces */
    struct frame f[MAX_DEPTH];
    int depth;              /* 0: no task in this slot */
};

struct service {
    char command[256];
    pid_t pid;              /* 0: not running */
    pid_t tree;             /* its session and group (its pid at its start): what it runs; 0: never ran */
    double restart_at;      /* when to start it again, ms (now_ms) */
    int retiring;           /* taken out of rc.conf while its tree runs: never started again */
    int wanted;             /* retiring, and wanted again: started once its tree has ended */
};

static char *home_argv[] = { "/usr/local/bin/home", NULL };
static char *search_argv[] = { "/usr/local/bin/search", NULL };
static char *settings_argv[] = { "/usr/local/bin/settings", "settings", "--apply", NULL }; /* path, then argv */
static struct frame home;
static char *lock_argv[] = { "/usr/local/bin/lock", NULL };
static struct frame locker;        /* the lock screen, while locked */
static int locked;
static int lock_shown;             /* it has drawn its first picture ("locked") */
static double lock_start_at = -1;  /* start it again then (ms): it ended, not unlocking */
static int login_skip;             /* rc.conf login_skip="1": not locked at boot */
static int auto_lock = 1;          /* rc.conf auto_lock="0": no automatic lock (lid, sleep, idle) */
static int lock_after = 600;       /* rc.conf lock_after (minutes), in s: locked after that
                                    * long without input; 0: never */
static double active_at;           /* the last input (ms) */
static int blank_after;             /* seconds; 0 if automatic display-off is disabled */
static double blank_active_at;      /* activity or display-off setting change (ms) */
static int blank_tried, direct_dark, shared_dark, lock_in_dark;
static int lock_due;               /* lock_after ran out while a live link held a screen:
                                    * locked once it no longer does (idle_lock_at) */
static int lock_grace = 5;         /* rc.conf lock_grace (seconds): after an idle lock, input
                                    * this soon unlocks without the password (KDE's LockGrace) */
static double lock_grace_until = -1; /* ms: the present idle lock's grace ends; -1: none */
#define MAX_ACTIVITY 32
enum { AFD_OFF = 0, AFD_COOLDOWN = 1, AFD_ARMED = 2 };
static int *afd;                   /* the input devices, read only to see input */
static size_t nafd;
static double afd_rearm_at = -1;   /* ms: do not poll afd[] before this cooldown ends */
static int afd_state = AFD_ARMED;  /* AFD_OFF, AFD_COOLDOWN, AFD_ARMED */
static struct task tasks[MAX_TASKS];
/* The screens (outputs, by connector name; one without a name, all of them,
 * while process 1 cannot tell them apart) and the task each shows, or home
 * (NULL). The keyboard is on focus_place's, the pointer on hover_place's.
 * The lock, and the shared display while it is in front (display_front),
 * have them all. */
#define MAX_SCREENS 8
struct place {
    char name[32];
    int x, y, w, h;         /* on the desktop, logical pixels */
    int internal;           /* the built-in panel: touch screens and pens are its */
    struct task *task;
};
static struct place places[MAX_SCREENS];
static int nplaces, focus_place, hover_place;
static struct task *display_front;
static struct task *search_prev; /* task replaced by global search on focus_place */
static int desktop_watch = -1; /* app cgroup changes, only while explicitly retained */
static int stay_on_display;    /* ordinary launch/switch: don't yield at the first ready */
static int display_sync_due;    /* reap or lost retention can require a display handoff */
static int apps_publish_due;    /* the shared display was thawed: push what changed while it was frozen */
static uint64_t desktop_generation;
#define POINTER_MOVING 1    /* mice, touchpads, TrackPoints (and keyboards, for typing detection) */
#define POINTER_DIRECT 2    /* touch screens and pens on a screen (INPUT_PROP_DIRECT) */
static int next_cgroup;
static char *desktop_argv[] = {
    "/usr/local/bin/locachy-seat", "/usr/bin/labwc", NULL
};
static char swap_dev[64], esp_dev[64];
#define MAX_ESP_CANDS 8
static char esp_cands[MAX_ESP_CANDS][64];
static int nesp_cands;
static char winmaint_shrink_status[256];
static char resume_dev[16];       /* the swap as MAJOR:MINOR, where hibernation goes */
static int luks_passphrase_entered; /* 1 when passphrase was entered at boot (0 if TPM auto-unlocked) */
static int boot_duress_enabled;     /* the duress verifier is in the initramfs (duress.h) */
static int lid_fds[4], nlid;     /* the system inputs with a lid switch (SW_LID) */
static int lid_wakes_from_disk = 1; /* until the closed lid wakes it from hibernation */
static int hibernate_after = 30; /* seconds asleep with the lid closed (config) */
static int lid_holdoff = 30;     /* seconds after boot and each sleep the lid only locks (config) */
static double lid_holdoff_until; /* ms (now_ms): until then the lid only locks */
static double lid_check_at = -1; /* ms: the lid's level is looked at once then (a holdoff's end) */
static double hibernate_at = -1; /* s (CLOCK_BOOTTIME): the lid-closed sleep hibernates then; -1: none */
static int suspend_failures;     /* sleeps in a row the kernel refused (write "mem" failed) */
static char mem_sleep[8];        /* rc.conf (a machine profile) mem_sleep; "": the kernel's mode */
static char power_profile[16] = "auto"; /* rc.conf power_profile: auto, power, balanced, performance */
static char power_profile_applied[16];  /* effective profile last written to sysfs */
static int power_ac_applied = -1;       /* last AC/battery state applied (0: battery, 1: AC) */
static int zram_enabled = 1;            /* rc.conf zram: "1" (default) on, "0" off */
static int zram_active;                 /* 1 if /dev/zram0 swap is currently active */
static int battery_critical = 5; /* percent: on battery at or below it, hibernate or power off (config) */
static double battery_act_at = -1;   /* ms: the critical battery's action, unless power comes back */
static double battery_check_at = -1; /* ms: look at batteries without a trip point again (fallback) */
static int shutdown_how = -1;        /* RB_POWER_OFF, RB_AUTOBOOT: asked for, waiting for a system job */
static int restart_asked;            /* Ctrl+Alt+Del: a question on process 1's screen, Y or N */
static double shutdown_at = -1;      /* ms: shutdown_look is due then */
static struct service *services;
static size_t nservices;
static sigset_t handled;    /* blocked here, read from a signalfd */

static double now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : write(fd, text, strlen(text));

    if (fd >= 0) {
        close(fd);
    }
    return n < 0 ? -1 : 0;
}

/* A one-line sysfs file into buf (without its newline); -1 if unreadable.
 * Through this file's open and read, which the process 1 tests double for
 * the sysfs paths they fake (/sys/power, /sys/class/drm, cpufreq); reads no
 * test fakes use base_read_line, base_read_text and base_read_ll. */
static int read_line(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, size - 1);

    if (fd >= 0) {
        close(fd);
    }
    buf[n > 0 ? n : 0] = '\0';
    buf[strcspn(buf, "\n")] = '\0';
    return n < 0 ? -1 : (int)strlen(buf);
}

static double cg_mib(const struct frame *f, const char *file)
{
    char path[96];
    long long v;

    snprintf(path, sizeof path, "%s/%s", f->cgroup, file);
    return base_read_ll(path, &v) < 0 || v < 0 ? 0 : (double)v / MIB;
}

/* cgroup.kill of f's cgroup: everything in it ends, frozen or not. */
static void frame_kill(const struct frame *f)
{
    char path[96];

    snprintf(path, sizeof path, "%s/cgroup.kill", f->cgroup);
    write_file(path, "1");
}

/* A child's standard input: /dev/null, as apps.c gives containers, never
 * process 1's console. */
static void stdin_null(void)
{
    int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        if (null_fd > 2) close(null_fd);
    }
}

/* Wait for a helper child with a hard wall-clock bound, so process 1 never
 * waits unboundedly for a stuck helper. Returns the child's exit status, or -1
 * when it was killed for taking too long or could not be waited for. */
static int wait_child_bounded(pid_t pid, int max_ms, const char *what)
{
    double deadline = now_ms() + max_ms;
    for (;;) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (r < 0 && errno != EINTR) {
            return -1;
        }
        if (now_ms() >= deadline) {
            say("init: %s (pid %d) timed out after %d ms; killing", what, (int)pid, max_ms);
            kill(pid, SIGKILL);
            double kill_deadline = now_ms() + 500;
            while (waitpid(pid, NULL, WNOHANG) == 0 && now_ms() < kill_deadline) {
                usleep(10000);
            }
            return -1;
        }
        usleep(10000);
    }
}

#define SPAWN_SESSION 1u /* a session and process group of its own */
#define SPAWN_LOG 2u     /* stdout and stderr to the kernel's log (/dev/kmsg) */
#define SPAWN_QUIET 4u   /* stdout and stderr to /dev/null */

/* Start argv (argv[0] included) at path in a child, with process 1's signals
 * unblocked: standard input from /dev/null (as apps.c gives containers, never
 * process 1's console), or from the pipe in holds (written here, then closed);
 * output as how says (else process 1's); env_name=env_value when env_name is
 * not NULL. Returns the pid, or -1 (said). */
static pid_t spawn(const char *path, char *const argv[], unsigned how, const char *in,
                   const char *env_name, const char *env_value)
{
    int p[2] = { -1, -1 };
    if (in != NULL && pipe2(p, O_CLOEXEC) < 0) {
        say("init: %s: pipe: %s", argv[0], strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (how & SPAWN_SESSION) setsid();
        sigprocmask(SIG_UNBLOCK, &handled, NULL);
        if (in != NULL) {
            dup2(p[0], STDIN_FILENO);
        } else {
            stdin_null();
        }
        int out = how & SPAWN_LOG ? open("/dev/kmsg", O_WRONLY | O_CLOEXEC) :
                  how & SPAWN_QUIET ? open("/dev/null", O_WRONLY | O_CLOEXEC) : -1;
        if (out >= 0) {
            dup2(out, STDOUT_FILENO);
            dup2(out, STDERR_FILENO);
        }
        if (env_name != NULL) setenv(env_name, env_value, 1);
        execv(path, argv);
        _exit(127);
    }
    if (in != NULL) {
        /* A child that exits before reading gets EPIPE here, not SIGPIPE: the
         * write is not process 1's to die of. */
        struct sigaction ignore = { .sa_handler = SIG_IGN }, saved;
        size_t len = strlen(in), off = 0;
        sigaction(SIGPIPE, &ignore, &saved);
        close(p[0]);
        while (pid > 0 && off < len) {
            ssize_t w = write(p[1], in + off, len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
        close(p[1]);
        sigaction(SIGPIPE, &saved, NULL);
    }
    if (pid < 0) say("init: %s: fork: %s", argv[0], strerror(errno));
    return pid;
}

/* spawn, then the child's exit status: -1 when it did not start or did not
 * exit normally. max_ms > 0: waited for at most that long (wait_child_bounded,
 * which kills it then); 0: waited for without a bound, for a tool that must be
 * left to finish (the offline shrink's, a storage mount). */
static int run(const char *path, char *const argv[], unsigned how, const char *in, int max_ms)
{
    int status = -1;
    pid_t pid = spawn(path, argv, how, in, NULL, NULL);
    if (pid < 0) return -1;
    if (max_ms > 0) return wait_child_bounded(pid, max_ms, argv[0]);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void mount_kernel_fs(void)
{
    static const struct { const char *what, *where, *type; unsigned long flags; } fs[] = {
        { "devtmpfs", "/dev", "devtmpfs", MS_NOSUID },
        { "proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC },
        { "sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC },
        { "cgroup2", CGROUP, "cgroup2", MS_NOSUID | MS_NODEV | MS_NOEXEC },
    };
    for (size_t i = 0; i < sizeof fs / sizeof fs[0]; i++) {
        if (mount(fs[i].what, fs[i].where, fs[i].type, fs[i].flags, NULL) < 0) {
            say("init: mount %s: %s", fs[i].where, strerror(errno));
        }
    }
    if (write_file(CGROUP "/cgroup.subtree_control", "+memory") < 0) {
        say("init: cannot enable the memory controller: %s", strerror(errno));
    }
}

/* The console (the foreground virtual terminal) as logind's
 * session_prepare_vt and seatd's terminal.c leave it for a graphical
 * session. Its keyboard off (K_OFF): the kernel's keyboard handler queues no
 * characters for it and acts on no special key, Ctrl+Alt+Del and console
 * switching included; process 1 reads the keyboards from evdev and lends
 * them, and what was typed before is flushed. Then, once the screen is ours,
 * KD_GRAPHICS: the console draws nothing on it. Nothing to restore: no
 * getty ever runs on it. */
static int console_vt = -1;

static void console_keyboard_off(void)
{
    console_vt = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (console_vt < 0) {
        say("init: /dev/tty0: %s", strerror(errno));
        return;
    }
    if (ioctl(console_vt, KDSKBMODE, K_OFF) < 0) {
        say("init: console keyboard off (K_OFF): %s", strerror(errno));
    }
    tcflush(console_vt, TCIFLUSH);
}

static void console_graphics(void)
{
    if (console_vt >= 0 && ioctl(console_vt, KDSETMODE, KD_GRAPHICS) < 0) {
        say("init: console KD_GRAPHICS: %s", strerror(errno));
    }
}

/* Ctrl+Alt+Del, the Boot key of the kernel's keymap (on Delete and the
 * keypad's Delete), which the console no longer acts on: a reboot, as the
 * kernel's SIGINT always made it, wherever it is pressed. */
static int ctrl_alt_del(int key)
{
    return key == K_DEL &&
           (keys_modifiers() & (KEYS_CTRL | KEYS_ALT | KEYS_SHIFT | KEYS_META)) == (KEYS_CTRL | KEYS_ALT);
}

static int read_dev_at(const char *dev, off_t offset, void *buf, size_t len)
{
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = pread(fd, buf, len, offset);
    close(fd);
    return n >= 0 && (size_t)n == len;
}

static int has_signature(const char *dev, off_t offset, const char *sig)
{
    char buf[16] = { 0 };
    size_t len = strlen(sig);
    return len <= sizeof buf && read_dev_at(dev, offset, buf, len) && memcmp(buf, sig, len) == 0;
}

/* Whether the 16-byte label field at offset holds label. */
static int has_label(const char *dev, off_t offset, const char *label)
{
    char buf[17] = { 0 };
    return read_dev_at(dev, offset, buf, sizeof buf - 1) && strcmp(buf, label) == 0;
}

/* Call fn("/dev/NAME") for every block device in /sys/class/block (SATA,
 * NVMe, virtio, MMC, and unlocked dm-crypt mapper devices), falling back to
 * /dev/sd[a-h][1-15] when sysfs is empty. */
static void each_block_dev(int (*fn)(const char *dev))
{
    DIR *d = opendir("/sys/class/block");
    struct dirent *e;
    int seen = 0;
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char dev[64];
        snprintf(dev, sizeof dev, "/dev/%.56s", e->d_name);
        if (access(dev, F_OK) == 0) {
            seen = 1;
            if (fn(dev)) {
                closedir(d);
                return;
            }
        }
    }
    if (d) closedir(d);
    if (seen) return;
    for (char c = 'a'; c <= 'h'; c++) {
        for (int part = 0; part <= 15; part++) {
            char dev[16];
            snprintf(dev, sizeof dev, part ? "/dev/sd%c%d" : "/dev/sd%c", c, part);
            if (access(dev, F_OK) != 0) {
                if (part == 0) break;
                continue;
            }
            if (fn(dev)) return;
        }
    }
}

static char luks_root_dev[64], luks_swap_dev[64];
/* With an encrypted root, root, swap and hibernation image are only what it
 * unlocked (its mapper devices), never a file system or swap of that label on
 * another disk: an SD card's would be mounted, or resumed, with the real disk
 * already open. */
static int luks_only;

/* Whether dev (/dev/NAME) is the device-mapper device named name. */
static int is_mapper(const char *dev, const char *name)
{
    char sys[128], buf[64];
    snprintf(sys, sizeof sys, "/sys/class/block/%.64s/dm/name", dev + 5);
    return base_read_line(sys, buf, sizeof buf) >= 0 && strcmp(buf, name) == 0;
}

/* The initramfs's drivers for the devices there are. locachy-boot packs the
 * kernel's storage modules (and, for LUKS2, its device-mapper, crypto and
 * keyboard ones), the modprobe.d files, and an index of those modules alone
 * (depmod); nothing else is in the image, so nothing else can be loaded here.
 * They are loaded as after switch_root: modload's coldplug (base/modload.c,
 * modalias by modalias, modprobe.d's blacklist and options), in a child of its
 * own, so its tables and uevent socket end with it and the root's coldplug
 * starts afresh. Like udev in an initramfs it stays until the root is
 * switched to, loading the drivers of devices that appear meanwhile (a USB
 * keyboard plugged in at the passphrase prompt); it writes one byte on
 * coldplug_settled once its first pass has gone quiet (modules_start). */
static pid_t coldplug_pid = -1;
static int coldplug_settled = -1;

static pid_t boot_coldplug_start(void)
{
    struct utsname u;
    char index[160];
    int settled[2];
    if (uname(&u) < 0) {
        say("init: uname: %s; no drivers loaded before the root", strerror(errno));
        return -1;
    }
    snprintf(index, sizeof index, "/lib/modules/%.64s/modules.dep", u.release);
    if (access(index, R_OK) != 0) {
        say("init: no module index in the initramfs (%s): only built-in drivers find the root", index);
        return -1;
    }
    if (pipe2(settled, O_CLOEXEC) < 0) {
        say("init: cannot start loading the initramfs's drivers: pipe: %s", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(settled[0]);
        int started = modules_start("");
        if (write(settled[1], "1", 1) != 1) {
            _exit(1);
        }
        close(settled[1]);
        if (started != 0) {
            _exit(1);
        }
        struct pollfd p = { .fd = modules_fd(), .events = POLLIN };
        while (p.fd >= 0) {
            if (poll(&p, 1, -1) > 0) {
                (void)modules_event();
            } else if (errno != EINTR) {
                break;
            }
        }
        _exit(0);
    }
    close(settled[1]);
    if (pid < 0) {
        say("init: cannot start loading the initramfs's drivers: %s", strerror(errno));
        close(settled[0]);
        return -1;
    }
    coldplug_pid = pid;
    coldplug_settled = settled[0];
    return pid;
}

/* Before something that needs what the first pass loads (a keyboard for the
 * passphrase): until it has gone quiet, at most ms. */
static void boot_coldplug_settle(int ms)
{
    if (coldplug_settled < 0) {
        return;
    }
    struct pollfd p = { .fd = coldplug_settled, .events = POLLIN };
    int ready;
    do {
        ready = poll(&p, 1, ms);
    } while (ready < 0 && errno == EINTR);
    if (ready == 0) {
        say("init: the initramfs's drivers were still loading after %d ms; going on", ms);
        return;
    }
    close(coldplug_settled);
    coldplug_settled = -1;
}

/* Its end, before switch_root: what it has not loaded yet is the root's
 * coldplug's, from the root's own modules. */
static void boot_coldplug_end(void)
{
    int status = 0;
    if (coldplug_settled >= 0) {
        close(coldplug_settled);
        coldplug_settled = -1;
    }
    if (coldplug_pid <= 0) {
        return;
    }
    pid_t pid = coldplug_pid;
    coldplug_pid = -1;
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == 0) {
        /* A module being loaded finishes in the kernel first: bounded, and a
         * child still there then is reaped later with the other orphans. */
        kill(pid, SIGKILL);
        for (int i = 0; i < 100 && waitpid(pid, NULL, WNOHANG) == 0; i++) {
            usleep(10000);
        }
        return;
    }
    if (r == pid && !(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        say("init: the initramfs's coldplug failed (status %d); see the modules: lines above",
            WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
}

static int boot_dev_ready;

static int check_boot_dev(const char *dev)
{
    char luks[49];
    if ((has_signature(dev, 1080, "\x53\xEF") && has_label(dev, 1144, "locachy-root")) ||
        (luks2_label(dev, luks, sizeof luks) == 0 && strcmp(luks, "locachy-crypt") == 0)) {
        boot_dev_ready = 1;
        return 1;
    }
    return 0;
}

static void prepare_boot_storage(void)
{
    /* Subscribe before loading drivers: enumeration can continue after
     * a driver is loaded. Recheck actual block devices after every event,
     * with a bounded deadline even when no disk ever appears. */
    int fd = open_uevent_socket();
    boot_coldplug_start();
    const double began = now_ms(), deadline = began + 10000;
    int waiting = 0;
    for (;;) {
        boot_dev_ready = 0;
        each_block_dev(check_boot_dev);
        if (boot_dev_ready) {
            if (waiting) say("init: boot storage ready after %.3f s", (now_ms() - began) / 1e3);
            break;
        }
        int left = (int)(deadline - now_ms());
        if (left <= 0) {
            say("init: no boot storage found within 10 s");
            break;
        }
        if (!waiting++) say("init: waiting up to 10 s for boot storage (%s)", fd >= 0 ? "uevents" : "polling");
        if (fd < 0) {
            usleep((useconds_t)(left < 50 ? left : 50) * 1000);
            continue;
        }
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int ready = poll(&p, 1, left);
        if (ready > 0 && (p.revents & POLLIN)) {
            char event[4096];
            /* Bound draining so a stream of unrelated events cannot starve
             * the rescan or its deadline. ENOBUFS also leads to a rescan. */
            for (int i = 0; i < 64 && recv(fd, event, sizeof event, MSG_DONTWAIT) > 0; i++) {}
        } else if ((ready < 0 && errno != EINTR) ||
                   (ready > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL)))) {
            close(fd);
            fd = -1;
        }
    }
    if (fd >= 0) close(fd);
}

static int check_luks_dev(const char *dev)
{
    char label[49];
    if (luks2_label(dev, label, sizeof label) == 0) {
        if (!luks_root_dev[0] && strcmp(label, "locachy-crypt") == 0) {
            snprintf(luks_root_dev, sizeof luks_root_dev, "%s", dev);
        } else if (!luks_swap_dev[0] && strcmp(label, "locachy-swap-crypt") == 0) {
            snprintf(luks_swap_dev, sizeof luks_swap_dev, "%s", dev);
        }
    }
    return 0;
}

/* The nodes of the device-mapper device named mapper, /dev/dm-N and
 * /dev/mapper/NAME, from whichever dm-* block device sysfs lists with that
 * name (no udev in the initramfs to make them). */
/* The device node path (type S_IFBLK or S_IFCHR) from its sysfs dev file
 * (MAJOR:MINOR) where it is not there yet. */
static void node_from_sysfs(const char *path, const char *sys_dev, mode_t type)
{
    char devno[32];
    unsigned maj, min;
    struct stat st;

    if (stat(path, &st) != 0 && base_read_line(sys_dev, devno, sizeof devno) > 0 &&
        sscanf(devno, "%u:%u", &maj, &min) == 2 && mknod(path, type | 0600, makedev(maj, min)) < 0) {
        say("init: mknod %s: %s", path, strerror(errno));
    }
}
#define ensure_char_node_from_sysfs(path, sys_dev) node_from_sysfs(path, sys_dev, S_IFCHR)

static void ensure_mapper_nodes(const char *mapper)
{
    char mpath[128];
    snprintf(mpath, sizeof mpath, "/dev/mapper/%s", mapper);
    DIR *d = opendir("/sys/class/block");
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        char dev[208], sys[256];
        snprintf(dev, sizeof dev, "/dev/%.200s", e->d_name);
        if (strncmp(e->d_name, "dm-", 3) != 0 || !is_mapper(dev, mapper)) continue;
        snprintf(sys, sizeof sys, "/sys/class/block/%.200s/dev", e->d_name);
        node_from_sysfs(dev, sys, S_IFBLK);
        node_from_sysfs(mpath, sys, S_IFBLK);
        break;
    }
    if (d) closedir(d);
}

/* The device-mapper control node (/dev/mapper/control, the kernel's dm
 * interface), made as kmod static-nodes makes it from modules.devname when
 * its driver is a module not loaded yet, and opened once: the kernel loads
 * that driver at the first open (request_module "char-major-M-m"). dm-crypt
 * and the ciphers come the same way as cryptsetup asks for them
 * (request_module "dm-crypt", "crypto-aes", "algif-skcipher"), through the
 * initramfs's /sbin/modprobe and its index of the packed modules. */
static void dm_control_open(void)
{
    static const char node[] = "/dev/mapper/control";
    struct stat st;
    if (stat(node, &st) != 0) {
        struct utsname u;
        char path[160], line[256], module[64], devname[64];
        unsigned maj = 0, min = 0;
        int found = 0;
        if (uname(&u) == 0) {
            snprintf(path, sizeof path, "/lib/modules/%.64s/modules.devname", u.release);
            FILE *f = fopen(path, "re");
            while (f && !found && fgets(line, sizeof line, f)) {
                char type;
                found = line[0] != '#' &&
                        sscanf(line, "%63s %63s %c%u:%u", module, devname, &type, &maj, &min) == 5 &&
                        type == 'c' && strcmp(devname, node + 5) == 0;
            }
            if (f) fclose(f);
        }
        if (!found) {
            say("init: %s: no such device, and no module index names its driver", node);
            return;
        }
        if (mknod(node, S_IFCHR | 0600, makedev(maj, min)) < 0 && errno != EEXIST) {
            say("init: mknod %s: %s", node, strerror(errno));
            return;
        }
    }
    int fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        say("init: %s: %s; the LUKS2 partitions cannot be opened", node, strerror(errno));
        return;
    }
    close(fd);
}

/* cryptsetup open of dev as mapper, with its tokens (--token-only: a TPM
 * that opens it, standard input /dev/null) or the passphrase pass (--key-file
 * -, every byte of it). The swap lets discards through (swapon below drops
 * what it held from the disk). */
static int run_cryptsetup(const char *cryptsetup, const char *dev, const char *mapper, const char *pass)
{
    int p[2] = { -1, -1 }, status = -1;
    if (pass && pipe(p) < 0) return -1;
    const char *argv[12];
    int n = 0;
    argv[n++] = "cryptsetup";
    argv[n++] = "open";
    argv[n++] = "--type";
    argv[n++] = "luks";
    if (!pass) {
        argv[n++] = "--token-only";
    } else {
        argv[n++] = "--disable-external-tokens";
        argv[n++] = "--key-file";
        argv[n++] = "-";
    }
    if (strcmp(mapper, "locachy-swap-crypt") == 0) argv[n++] = "--allow-discards";
    argv[n++] = dev;
    argv[n++] = mapper;
    argv[n] = NULL;
    pid_t pid = fork();
    if (pid == 0) {
        if (pass) {
            close(p[1]);
            dup2(p[0], STDIN_FILENO);
            close(p[0]);
        } else {
            int null_fd = open("/dev/null", O_RDWR);
            if (null_fd >= 0) {
                dup2(null_fd, STDIN_FILENO);
                if (null_fd > 2) close(null_fd);
            }
        }
        execv(cryptsetup, (char *const *)argv);
        _exit(127);
    }
    if (pass) {
        close(p[0]);
        if (pid > 0) {
            ssize_t w = write(p[1], pass, strlen(pass));
            (void)w;
        }
        close(p[1]);
    }
    if (pid > 0) {
        waitpid(pid, &status, 0);
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        ensure_mapper_nodes(mapper);
        return 0;
    }
    return -1;
}

/* Whether dev's LUKS2 header has a TPM token (systemd-tpm2, locachy-tpm12),
 * as cryptsetup prints it: only to say why the passphrase is asked. */
static int has_tpm_token(const char *cryptsetup, const char *dev)
{
    static char json[65536];
    int p[2];
    if (pipe(p) < 0) return 0;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], STDOUT_FILENO);
        close(p[1]);
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            dup2(null_fd, STDIN_FILENO);
            dup2(null_fd, STDERR_FILENO);
            if (null_fd > 2) close(null_fd);
        }
        execl(cryptsetup, "cryptsetup", "luksDump", "--dump-json-metadata", dev, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    size_t len = 0;
    ssize_t n;
    while (pid > 0 && len < sizeof json - 1 && (n = read(p[0], json + len, sizeof json - 1 - len)) > 0) {
        len += (size_t)n;
    }
    close(p[0]);
    if (pid > 0) {
        waitpid(pid, NULL, 0);
    }
    json[len] = '\0';
    return strstr(json, "\"systemd-tpm2\"") != NULL || strstr(json, "\"locachy-tpm12\"") != NULL;
}

/* The boot phases a TPM 2.0 key may be sealed to, measured into PCR 11 by
 * systemd-pcrextend as systemd's systemd-pcrphase-initrd.service does. A key
 * bound to the boot image's signed enter-initrd value (locachy-boot,
 * locachy-tpm) opens between the two only: here, before the root is the root
 * or a hibernated system is back, never in the running system. Without a
 * TPM 2.0 or the tool nothing is measured. */
#define PCREXTEND "/usr/lib/systemd/systemd-pcrextend"
#define EFIVARS "/sys/firmware/efi/efivars"
static int phase_entered, phase_left, efivars_here;

static void measure_phase(const char *word)
{
    int leaving = strcmp(word, "leave-initrd") == 0;
    if ((leaving ? phase_left || !phase_entered : phase_entered) || access(PCREXTEND, X_OK) != 0 ||
        access("/dev/tpmrm0", F_OK) != 0) {
        return;
    }
    *(leaving ? &phase_left : &phase_entered) = 1;
    /* It measures only when the stub measured the image (its EFI variable
     * says so): the variables, here until the initramfs is left. */
    if (!leaving && access("/sys/firmware/efi", F_OK) == 0 &&
        mount("efivarfs", EFIVARS, "efivarfs", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY, NULL) == 0) {
        efivars_here = 1;
    }
    char *const argv[] = { "systemd-pcrextend", "--graceful", (char *)word, NULL };
    say("init: boot phase %s: %s", word, run(PCREXTEND, argv, 0, NULL, 0) == 0 ? "measured" : "not measured");
    if (leaving && efivars_here && umount(EFIVARS) == 0) {
        efivars_here = 0;
    }
}

/* Process 1's own pages on every screen, each canvas at that screen's own
 * size and scale (screen_extended, as the lock draws): with one mirrored
 * canvas the first screen's picture was scaled onto the others, and that
 * picture is what every screen shows between two programs (take_back).
 * draw is called once per screen. */
static void each_screen(void (*draw)(const void *), const void *arg)
{
    int extended = screen_is_extended();
    int count = extended ? screen_output_count() : 1, previous = extended ? screen_output_current() : 0;
    for (int i = 0; i < count; i++) {
        if (extended && screen_output_select(i) < 0) {
            continue;
        }
        draw(arg);
    }
    if (extended && previous >= 0 && previous < count) {
        screen_output_select(previous);
    }
    screen_flush();
}

/* Per-screen canvases once the screen is open; a failure keeps the mirrored
 * one, which still works. */
static void screen_per_output(void)
{
    screen_extended(1);
}

/* A page of process 1's own on a clean screen: line[i] at row 2 + 2i, a
 * blank row between (a NULL one left empty), line[red] in red (-1: none). */
struct page {
    const char *line[5];
    int red;
};

static void page_draw(const void *arg)
{
    const struct page *p = arg;
    screen_fill(0, 0, screen_cols(), screen_rows(), BG);
    for (int i = 0; i < 5; i++) {
        if (p->line[i]) {
            screen_text(2, 2 + 2 * i, p->line[i], i == p->red ? 0xCC4444 : FG, BG);
        }
    }
}

/* The first line, at the top: what process 1 is doing as it starts. */
static void boot_draw(const void *arg)
{
    screen_text(1, 0, arg, FG, BG);
}

/* A line typed at the boot prompt, shown as stars: title, the partitions,
 * wrong in red when there is something to say (the last one did not open
 * them, or why it is asked), then label and the stars. The keyboard types
 * as the system does (the key table rc.conf's keymap made, base keys.c). */
static void ask_secret(const char *title, const char *label, const char *wrong, char *out, size_t size)
{
    char stars[68], line[160], partition[160];
    size_t len = 0;
    memset(out, 0, size);
    for (;;) {
        snprintf(partition, sizeof partition, "Partition: %s%s%s", luks_root_dev[0] ? luks_root_dev : "",
                 luks_root_dev[0] && luks_swap_dev[0] ? ", " : "", luks_swap_dev[0] ? luks_swap_dev : "");
        size_t nstars = 0; /* a star for each character */
        for (size_t i = 0; i < len && nstars < sizeof stars - 2; i++) {
            nstars += ((unsigned char)out[i] & 0xC0) != 0x80;
        }
        memset(stars, '*', nstars);
        stars[nstars] = '_';
        stars[nstars + 1] = '\0';
        snprintf(line, sizeof line, "%s: %s", label, stars);
        struct page page = { { title, partition, wrong, line, NULL }, 2 };
        each_screen(page_draw, &page);
        int k = key_get();
        if (k == '\n') return;
        if (ctrl_alt_del(k)) { /* before the root: nothing to stop or write back; asked first */
            int yes = 0;
            for (;;) {
                page.line[4] = "Restart the computer now? Y: yes, N or Esc: no";
                each_screen(page_draw, &page);
                int a = key_get();
                if (a == 'y' || a == 'Y') {
                    yes = 1;
                    break;
                }
                if (a == 'n' || a == 'N' || a == 27) break;
            }
            if (yes) {
                say("init: Ctrl+Alt+Del at the passphrase: rebooting");
                sync();
                reboot(RB_AUTOBOOT);
            }
            continue; /* the prompt again, as it was */
        }
        if (k == 21) { /* Ctrl+U */
            memset(out, 0, size);
            len = 0;
        } else if ((k == '\b' || k == K_DEL) && len > 0) {
            while (len > 1 && ((unsigned char)out[len - 1] & 0xC0) == 0x80) out[--len] = '\0';
            out[--len] = '\0'; /* a whole character */
        } else if (keys_typed(k) && len + strlen(keys_typed(k)) < size) {
            memcpy(out + len, keys_typed(k), strlen(keys_typed(k)));
            len += strlen(keys_typed(k));
            out[len] = '\0';
        }
    }
}

/* Unlock the LUKS2 partitions labelled locachy-crypt (the root) and
 * locachy-swap-crypt (the swap, where hibernation writes) before resume and
 * root mounting. Their TPM tokens first, as they always were tried (no PIN:
 * cryptsetup --token-only, whatever the header says): the swap first, then
 * the root. A hibernation image holds the root's key, so resuming it needs
 * a successful root unlock too, never just a token's unauthenticated JSON.
 * Nothing is typed when both tokens work; otherwise the passphrase when there is no
 * token or the TPM does not open it (the firmware, Secure Boot or its keys
 * changed; a TPM 2.0 binding with this machine's Secure Boot keys is bound
 * again by locachy-tpm enroll --pending at such a start). A TPM unlock
 * leaves the boot lock screen on (fingerprint, face, password); the
 * passphrase is the boot's unlock. */
static const char *cryptsetup_path;
static int root_open, swap_open, resume_image;

static int swap_holds_image(void)
{
    return luks_swap_dev[0] && swap_open && has_signature("/dev/mapper/locachy-swap-crypt", 4096 - 10, "S1SUSPEND");
}

/* The passphrase prompt, until both partitions are open. A duress password
 * (duress.h) is checked only after the passphrase opened neither partition:
 * the real one always wins. Its verifier is in the initramfs only when
 * rc.conf has duress_enabled="1" (locachy-boot), so its presence here is the
 * switch: the root's rc.conf is not readable before the root is open. */
static void unlock_with_passphrase(const char *why)
{
    char pass[256];
    const char *wrong = why;
    boot_duress_enabled = duress_configured();
    if (screen_open("/font.psf")) {
        console_graphics();
        screen_per_output();
    }
    boot_coldplug_settle(5000); /* the keyboards' drivers (USB, HID) first */
    keys_leds(1);
    keys_open();
    for (int attempt = 0; attempt < 5 && !(root_open && swap_open); attempt++) {
        say("init: waiting for LUKS2 passphrase on %s (attempt %d)",
            luks_root_dev[0] ? luks_root_dev : luks_swap_dev, attempt + 1);
        ask_secret("LOCachy — Full Disk Encryption (LUKS2)", "Passphrase", wrong, pass, sizeof pass);
        if (!swap_open && run_cryptsetup(cryptsetup_path, luks_swap_dev, "locachy-swap-crypt", pass) == 0) {
            swap_open = 1;
        }
        if (!root_open && run_cryptsetup(cryptsetup_path, luks_root_dev, "locachy-crypt", pass) == 0) {
            root_open = 1;
        }
        if (!(root_open && swap_open) && boot_duress_enabled && duress_matches(pass)) {
            memset(pass, 0, sizeof pass);
            duress_wipe();
        }
        memset(pass, 0, sizeof pass);
        wrong = "Wrong passphrase; try again.";
        if (root_open && swap_open) {
            luks_passphrase_entered = 1;
            say("init: unlocked LUKS2 %s", luks_root_dev[0] ? luks_root_dev : luks_swap_dev);
        }
    }
    if (!(root_open && swap_open)) {
        say("init: failed to unlock LUKS2 after 5 attempts");
    }
    keys_release();
    screen_release();
}

/* The TPM's tokens of the partitions not open yet; then, when one stays
 * closed, why the passphrase is asked (NULL: no TPM token, nothing to say). */
static const char *unlock_with_tpm(void)
{
    const char *cs = cryptsetup_path;
    if (!root_open && run_cryptsetup(cs, luks_root_dev, "locachy-crypt", NULL) == 0) {
        root_open = 1;
    }
    if (root_open && swap_open) {
        say("init: auto-unlocked LUKS2 via TPM (%s); boot lock stays active",
            luks_root_dev[0] ? luks_root_dev : luks_swap_dev);
        return NULL;
    }
    if ((!root_open && has_tpm_token(cs, luks_root_dev)) || (!swap_open && has_tpm_token(cs, luks_swap_dev))) {
        say("init: the TPM did not open LUKS2 %s", luks_root_dev[0] ? luks_root_dev : luks_swap_dev);
        return "The TPM did not open the disk (firmware or Secure Boot changed): the passphrase.";
    }
    return NULL;
}

/* The boot policy (locachy-boot writes it into the initramfs): lock_mode
 * "high" means the passphrase at power-on and nothing else (no TPM token,
 * no biometric anywhere). Absent: normal. */
static int high_mode(void)
{
    char buf[96];
    return base_read_text("/etc/locachy/boot-policy", buf, sizeof buf) > 0 && strstr(buf, "lock_mode=high") != NULL;
}

static void unlock_luks(void)
{
    luks_root_dev[0] = luks_swap_dev[0] = '\0';
    each_block_dev(check_luks_dev);
    if (!luks_root_dev[0] && !luks_swap_dev[0]) return;
    cryptsetup_path = access("/sbin/cryptsetup", X_OK) == 0 ? "/sbin/cryptsetup" :
                      access("/usr/bin/cryptsetup", X_OK) == 0 ? "/usr/bin/cryptsetup" : NULL;
    if (!cryptsetup_path) {
        say("init: LUKS2 partition %s found, but cryptsetup is not in the initramfs",
            luks_root_dev[0] ? luks_root_dev : luks_swap_dev);
        return;
    }
    mkdir("/dev/mapper", 0755);
    mkdir("/run", 0755);
    mkdir("/run/cryptsetup", 0700);
    dm_control_open();
    ensure_char_node_from_sysfs("/dev/tpm0", "/sys/class/tpm/tpm0/dev");
    ensure_char_node_from_sysfs("/dev/tpmrm0", "/sys/class/tpmrm/tpmrm0/dev");
    measure_phase("enter-initrd");

    const int high = high_mode();
    root_open = !luks_root_dev[0];
    swap_open = !luks_swap_dev[0] ||
                (!high && run_cryptsetup(cryptsetup_path, luks_swap_dev, "locachy-swap-crypt", NULL) == 0);
    const char *why = high ? NULL : unlock_with_tpm();
    if (swap_holds_image() && luks_root_dev[0] && root_open) {
        resume_image = 1;
        say("init: the TPM opened root and swap; the swap holds a hibernation image");
        return;
    }
    if (!(root_open && swap_open)) {
        unlock_with_passphrase(why);
    }
}

/* The hibernation image did not come back (the write below returned): the
 * root is opened now, with its TPM token while that still opens it (one
 * bound to PCRs 0+7; one with the signed PCR 11 policy no longer does: the
 * boot phase has left the initramfs), else the passphrase. */
static void unlock_after_failed_resume(void)
{
    if (!luks_root_dev[0] || root_open || !cryptsetup_path) return;
    say("init: the hibernation image did not come back; opening the root");
    const char *why = high_mode() ? NULL : unlock_with_tpm();
    if (!root_open) {
        unlock_with_passphrase(why ? "The hibernated system could not come back, and the TPM does not open the "
                                     "disk now: the passphrase." : NULL);
    }
}

/*
 * Coming back from hibernation. The kernel wrote the image to the swap
 * labelled locachy-swap; writing that device to /sys/power/resume makes the
 * kernel load it and continue the hibernated system where it stopped, this
 * process included: the write does not return. Done first, before anything
 * is mounted or any other module loaded (only the disks' drivers are), so coming
 * back costs only reading the image. With no image the write returns, and
 * the device stays the one hibernation writes to. The swap's signature, at
 * the end of its first page, is S1SUSPEND while it holds an image (the
 * kernel puts SWAPSPACE2 back when it reads it), SWAPSPACE2 otherwise.
 */
static int check_resume_dev(const char *dev)
{
    struct stat st;
    /* Neither forged token metadata nor exhausted passphrase attempts may
     * release a root key held inside the image. An encrypted swap without
     * an identified, unlocked encrypted root is not authorization either. */
    if ((luks_root_dev[0] || luks_swap_dev[0]) && (!luks_root_dev[0] || !root_open)) {
        return 0;
    }
    if (luks_only && !is_mapper(dev, "locachy-swap-crypt")) {
        return 0;
    }
    int image = has_signature(dev, 4096 - 10, "S1SUSPEND");
    if ((image || has_signature(dev, 4096 - 10, "SWAPSPACE2")) && has_label(dev, 1052, "locachy-swap") &&
        stat(dev, &st) == 0) {
        snprintf(resume_dev, sizeof resume_dev, "%u:%u", major(st.st_rdev), minor(st.st_rdev));
        say("init: %s: %s", dev, image ? "resuming from the hibernation image there" : "no hibernation image");
        if (image) {
            measure_phase("leave-initrd"); /* the system coming back is past the initramfs */
        }
        if (write_file("/sys/power/resume", resume_dev) < 0) {
            say("init: /sys/power/resume %s: %s", resume_dev, strerror(errno));
        }
        return 1;
    }
    return 0;
}

static void resume(void)
{
    each_block_dev(check_resume_dev);
}

/* One-shot offline root shrink for the Maintenance Windows tail partition
 * triplet (LOCACHY_WIN_ESP, LOCACHY_WIN_MSR, LOCACHY_WIN_C).
 * The plan file lives inside locachy-root (encrypted under LUKS2 when enabled),
 * never on unencrypted /efi, and this hook activates only when locachy-boot
 * packed e2fsck/resize2fs/sfdisk into this boot's initramfs. */
struct winmaint_shrink_plan {
    int version;
    int root_luks;
    char root_part_uuid[48];
    unsigned long long fs_target_kib;
    unsigned long long luks_target_sectors;
    unsigned long long part_target_sectors;
    unsigned long long win_esp_mib;
    unsigned long long win_msr_mib;
    unsigned long long win_c_mib;
};

static int winmaint_parse_u64(const char *val, unsigned long long *out)
{
    if (!val || !isdigit((unsigned char)val[0])) {
        return 0;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(val, &end, 10);
    if (errno != 0 || end == val || *end != '\0') {
        return 0;
    }
    *out = v;
    return 1;
}

static int winmaint_uuid_equal(const char *a, const char *b)
{
    if (!a || !b) return 0;
    for (size_t i = 0; ; i++) {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb) return 0;
        if (ca == '\0') return 1;
    }
}

static int winmaint_parse_shrink_plan(const char *text, struct winmaint_shrink_plan *plan)
{
    if (!text || !plan) return 0;
    memset(plan, 0, sizeof *plan);
    const struct { const char *key; unsigned long long *value; } sizes[] = {
        { "fs_target_kib", &plan->fs_target_kib }, { "luks_target_sectors", &plan->luks_target_sectors },
        { "part_target_sectors", &plan->part_target_sectors }, { "win_esp_mib", &plan->win_esp_mib },
        { "win_msr_mib", &plan->win_msr_mib }, { "win_c_mib", &plan->win_c_mib },
    };
    int action_ok = 0;
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (len > 0 && len < 160 && p[0] != '#') {
            char line[160];
            memcpy(line, p, len);
            line[len] = '\0';
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = '\0';
                const char *k = line;
                const char *v = eq + 1;
                unsigned long long num = 0;
                if (strcmp(k, "version") == 0) {
                    if (!winmaint_parse_u64(v, &num) || num != 1) return 0;
                    plan->version = 1;
                } else if (strcmp(k, "action") == 0) {
                    action_ok = strcmp(v, "shrink-create") == 0;
                    if (!action_ok) return 0;
                } else if (strcmp(k, "root_part_uuid") == 0) { /* 8-4-4-4-12 hex digits */
                    size_t i = 0;
                    while (i < 36 && ((i == 8 || i == 13 || i == 18 || i == 23) ? v[i] == '-' :
                                      isxdigit((unsigned char)v[i]) != 0)) i++;
                    if (i != 36 || v[36] != '\0') return 0;
                    snprintf(plan->root_part_uuid, sizeof plan->root_part_uuid, "%s", v);
                } else if (strcmp(k, "root_luks") == 0) {
                    if (!winmaint_parse_u64(v, &num) || num > 1) return 0;
                    plan->root_luks = (int)num;
                } else {
                    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
                        if (strcmp(k, sizes[i].key) == 0 && !winmaint_parse_u64(v, sizes[i].value)) return 0;
                    }
                }
            }
        }
        p = eol ? eol + 1 : p + len;
    }
    if (plan->version != 1 || !action_ok || !plan->root_part_uuid[0]) return 0;
    if (plan->fs_target_kib < 4ULL * 1024ULL * 1024ULL) return 0; /* >= 4 GiB root */
    if (plan->part_target_sectors < plan->fs_target_kib * 2ULL) return 0;
    if (plan->root_luks) {
        if (plan->luks_target_sectors < plan->fs_target_kib * 2ULL) return 0;
        /* Leave at least 32 MiB LUKS2 header/keyslot area between payload and partition end. */
        if (plan->part_target_sectors < plan->luks_target_sectors + 65536ULL) return 0;
    }
    if (plan->win_esp_mib < 100ULL || plan->win_esp_mib > 1024ULL) return 0;
    if (plan->win_msr_mib < 16ULL || plan->win_msr_mib > 128ULL) return 0;
    if (plan->win_c_mib < 40ULL * 1024ULL || plan->win_c_mib > 4096ULL * 1024ULL) return 0;
    return 1;
}

static int winmaint_run_cmd(const char *const argv[], const char *stdin_data)
{
    return run(argv[0], (char *const *)argv, 0, stdin_data, 0); /* e2fsck and resize2fs are left to finish */
}

static int winmaint_read_sysfs_key(const char *path, const char *key, char *out, size_t size)
{
    char buf[1024];
    if (base_read_text(path, buf, sizeof buf) <= 0) return 0;
    size_t klen = strlen(key);
    for (char *line = buf; line && *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            snprintf(out, size, "%s", line + klen + 1);
            return 1;
        }
        line = nl ? nl + 1 : NULL;
    }
    return 0;
}

static int winmaint_find_part_info(const char *part_dev, char *parent_disk, size_t pd_sz,
                                   int *part_num, char *part_uuid, size_t pu_sz,
                                   unsigned long long *part_sectors)
{
    if (strncmp(part_dev, "/dev/", 5) != 0) return 0;
    const char *name = part_dev + 5;
    char sys[192], buf[64];
    snprintf(sys, sizeof sys, "/sys/class/block/%s/uevent", name);
    if (!winmaint_read_sysfs_key(sys, "PARTUUID", part_uuid, pu_sz)) return 0;
    if (!winmaint_read_sysfs_key(sys, "PARTN", buf, sizeof buf)) return 0;
    int pn = atoi(buf);
    if (pn <= 0) return 0;
    *part_num = pn;
    snprintf(sys, sizeof sys, "/sys/class/block/%s/size", name);
    long long sz;
    if (base_read_ll(sys, &sz) < 0 || sz <= 0) return 0;
    *part_sectors = (unsigned long long)sz;
    snprintf(sys, sizeof sys, "/sys/class/block/%s", name);
    char linkbuf[256];
    ssize_t ln = readlink(sys, linkbuf, sizeof linkbuf - 1);
    if (ln <= 0) return 0;
    linkbuf[ln] = '\0';
    char *slash = strrchr(linkbuf, '/');
    if (!slash) return 0;
    *slash = '\0';
    char *parent = strrchr(linkbuf, '/');
    if (!parent || !parent[1]) return 0;
    snprintf(parent_disk, pd_sz, "/dev/%s", parent + 1);
    return access(parent_disk, F_OK) == 0;
}

static char winmaint_probe_root[64];

static int winmaint_check_root_dev(const char *dev)
{
    if (!winmaint_probe_root[0] && has_signature(dev, 1080, "\x53\xEF") &&
        has_label(dev, 1144, "locachy-root") && (!luks_only || is_mapper(dev, "locachy-crypt"))) {
        snprintf(winmaint_probe_root, sizeof winmaint_probe_root, "%s", dev);
        return 1;
    }
    return 0;
}

/* What winmaint_record_post_boot records of the shrink (status=, reason=, ...). */
#define WINMAINT_STATUS(...) snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, __VA_ARGS__)

static void winmaint_try_shrink(void)
{
    if (resume_image) return;
    if (access("/sbin/e2fsck", X_OK) != 0 || access("/sbin/resize2fs", X_OK) != 0 ||
        access("/sbin/sfdisk", X_OK) != 0) {
        return;
    }
    winmaint_probe_root[0] = '\0';
    each_block_dev(winmaint_check_root_dev);
    if (!winmaint_probe_root[0]) return;

    if (mount(winmaint_probe_root, "/mnt", "ext4", MS_RDONLY, NULL) != 0) {
        say("init: winmaint: could not inspect root %s: %s", winmaint_probe_root, strerror(errno));
        return;
    }
    char raw[1024];
    ssize_t n = base_read_text("/mnt/var/lib/locachy/winmaint/shrink-plan.conf", raw, sizeof raw);
    if (umount("/mnt") < 0) {
        /* Still mounted at /mnt: the root mounted there later would stack on it. */
        if (n > 0) {
            WINMAINT_STATUS("status=error\nreason=umount_failed\n");
        }
        say("init: winmaint: cannot release the probe mount at /mnt: %s; no shrink", strerror(errno));
        return;
    }
    if (n <= 0) return;

    struct winmaint_shrink_plan plan;
    if (!winmaint_parse_shrink_plan(raw, &plan)) {
        WINMAINT_STATUS("status=error\nreason=invalid_shrink_plan\n");
        say("init: winmaint: invalid shrink-plan.conf; skipping offline shrink");
        return;
    }
    if (plan.root_luks != luks_only) {
        WINMAINT_STATUS("status=error\nreason=luks_mode_mismatch\n");
        say("init: winmaint: shrink plan LUKS mode (%d) != runtime (%d); skipping", plan.root_luks, luks_only);
        return;
    }
    const char *phys_part = luks_only ? luks_root_dev : winmaint_probe_root;
    char parent_disk[64] = "", actual_uuid[48] = "";
    int part_num = 0;
    unsigned long long cur_part_sectors = 0;
    if (!winmaint_find_part_info(phys_part, parent_disk, sizeof parent_disk,
                                 &part_num, actual_uuid, sizeof actual_uuid, &cur_part_sectors)) {
        WINMAINT_STATUS("status=error\nreason=root_partition_lookup_failed\n");
        say("init: winmaint: cannot resolve parent disk for %s", phys_part);
        return;
    }
    if (!winmaint_uuid_equal(actual_uuid, plan.root_part_uuid)) {
        WINMAINT_STATUS("status=error\nreason=root_partuuid_mismatch\n");
        say("init: winmaint: root PARTUUID %s != plan %s; skipping", actual_uuid, plan.root_part_uuid);
        return;
    }
    if (plan.part_target_sectors >= cur_part_sectors) {
        WINMAINT_STATUS("status=error\nreason=target_not_smaller_than_current\n");
        say("init: winmaint: target sectors %llu >= current %llu; skipping",
            plan.part_target_sectors, cur_part_sectors);
        return;
    }
    unsigned long long freed_sectors = cur_part_sectors - plan.part_target_sectors;
    unsigned long long need_sectors = (plan.win_esp_mib + plan.win_msr_mib + plan.win_c_mib) * 2048ULL;
    if (freed_sectors < need_sectors) {
        WINMAINT_STATUS("status=error\nreason=insufficient_freed_space\n");
        say("init: winmaint: freed %llu sectors < needed %llu; skipping", freed_sectors, need_sectors);
        return;
    }

    say("init: winmaint: starting one-shot offline shrink on %s (%s part %d)",
        winmaint_probe_root, parent_disk, part_num);

    const char *fsck_argv[] = { "/sbin/e2fsck", "-f", "-p", winmaint_probe_root, NULL };
    int rc = winmaint_run_cmd(fsck_argv, NULL);
    /* e2fsck returns 0 (clean) or 1 (errors corrected); >= 2 requires abort. */
    if (rc < 0 || rc > 1) {
        WINMAINT_STATUS("status=error\nreason=e2fsck_failed_%d\n", rc);
        say("init: winmaint: e2fsck failed (exit %d); aborting without modifying disk", rc);
        return;
    }

    char fs_arg[32];
    snprintf(fs_arg, sizeof fs_arg, "%lluK", plan.fs_target_kib);
    const char *r2fs_argv[] = { "/sbin/resize2fs", winmaint_probe_root, fs_arg, NULL };
    rc = winmaint_run_cmd(r2fs_argv, NULL);
    if (rc != 0) {
        WINMAINT_STATUS("status=error\nreason=resize2fs_failed_%d\n", rc);
        say("init: winmaint: resize2fs %s failed (exit %d); GPT left untouched", fs_arg, rc);
        return;
    }

    if (luks_only) {
        if (!cryptsetup_path) {
            WINMAINT_STATUS("status=error\nreason=no_cryptsetup\n");
            say("init: winmaint: cryptsetup unavailable for resize; GPT left untouched");
            return;
        }
        char luks_sz[32];
        snprintf(luks_sz, sizeof luks_sz, "%llu", plan.luks_target_sectors);
        const char *cs_argv[] = { cryptsetup_path, "resize", "--size", luks_sz, "locachy-crypt", NULL };
        rc = winmaint_run_cmd(cs_argv, NULL);
        if (rc != 0) {
            WINMAINT_STATUS("status=error\nreason=cryptsetup_resize_failed_%d\n", rc);
            say("init: winmaint: cryptsetup resize %s failed (exit %d); GPT left untouched", luks_sz, rc);
            return;
        }
    }

    char pnum_str[16], shrink_script[64];
    snprintf(pnum_str, sizeof pnum_str, "%d", part_num);
    snprintf(shrink_script, sizeof shrink_script, "size=%llu\n", plan.part_target_sectors);
    const char *sf_shrink[] = { "/sbin/sfdisk", "--no-reread", "-N", pnum_str, parent_disk, NULL };
    rc = winmaint_run_cmd(sf_shrink, shrink_script);
    if (rc != 0) {
        WINMAINT_STATUS("status=error\nreason=sfdisk_shrink_failed_%d\n", rc);
        say("init: winmaint: sfdisk shrink part %d failed (exit %d)", part_num, rc);
        return;
    }

    char append_script[512];
    snprintf(append_script, sizeof append_script,
             "size=%lluM,type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B,name=LOCACHY_WIN_ESP\n"
             "size=%lluM,type=E3C9E316-0B5C-4DB8-817D-F92DF00215AE,name=LOCACHY_WIN_MSR\n"
             "size=%lluM,type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7,name=LOCACHY_WIN_C\n",
             plan.win_esp_mib, plan.win_msr_mib, plan.win_c_mib);
    const char *sf_append[] = { "/sbin/sfdisk", "--no-reread", "--append", parent_disk, NULL };
    rc = winmaint_run_cmd(sf_append, append_script);
    if (rc != 0) {
        WINMAINT_STATUS("status=error\nreason=sfdisk_append_failed_%d\n", rc);
        say("init: winmaint: sfdisk append tail partitions failed (exit %d)", rc);
        return;
    }

    /* The kernel must re-read the table before anything formats the tail
     * partitions (finalize-create), so partx's result is part of the outcome. */
    int px = -1;
    if (access("/sbin/partx", X_OK) == 0) {
        const char *px_argv[] = { "/sbin/partx", "-u", parent_disk, NULL };
        px = winmaint_run_cmd(px_argv, NULL);
    }
    if (px != 0) {
        WINMAINT_STATUS("status=error\nreason=partx_failed_%d\ndisk=%s\nroot_part=%d\n", px, parent_disk, part_num);
        say("init: winmaint: tail partitions written to %s, but the kernel did not re-read the table (partx %d)",
            parent_disk, px);
        return;
    }

    WINMAINT_STATUS("status=ok\ndisk=%s\nroot_part=%d\n", parent_disk, part_num);
    say("init: winmaint: offline shrink and tail triplet creation succeeded on %s", parent_disk);
}

/* Writes text to path whole and durable: 0 only when every byte was written
 * and synced, and the file closed without error. */
static int write_durable_text(const char *path, const char *text, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    size_t len = strlen(text), done = 0;
    int ok = 1;
    while (ok && done < len) {
        ssize_t w = write(fd, text + done, len - done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) ok = 0;
        else done += (size_t)w;
    }
    if (ok && fsync(fd) != 0) ok = 0;
    if (close(fd) != 0) ok = 0;
    return ok ? 0 : -1;
}

static void winmaint_record_post_boot(void)
{
    if (!winmaint_shrink_status[0]) return;
    mkdir("/run/locachy", 0755);
    int run_ok = write_durable_text("/run/winmaint-shrink.status", winmaint_shrink_status, 0600) == 0;
    mkdir("/var/lib/locachy", 0755);
    mkdir("/var/lib/locachy/winmaint", 0700);
    int last_ok = write_durable_text("/var/lib/locachy/winmaint/shrink-last.status", winmaint_shrink_status, 0600) == 0;
    if (!run_ok || !last_ok) {
        /* The plan stays: the next start finds the shrink done (no room left
         * to shrink) and records that instead of shrinking again. */
        say("init: winmaint: the shrink status could not be written; shrink-plan.conf is kept");
        return;
    }
    /* Strictly one-shot: consume shrink-plan.conf once its outcome is recorded. */
    if (unlink("/var/lib/locachy/winmaint/shrink-plan.conf") < 0 && errno != ENOENT) {
        say("init: winmaint: cannot remove shrink-plan.conf: %s", strerror(errno));
    }
}

/* Our partitions are found by their labels, so nothing else on the machine
 * is touched: the swap labelled locachy-swap (mkswap -L, swaplabel), turned on,
 * and the ext4 file system labelled locachy-root, mounted read-write at /mnt.
 * FAT32 partitions are collected as ESP candidates and disambiguated once vfat
 * is mounted (preferring LOCACHY_EFI and /efi/EFI/locachy/locachy.efi over any
 * secondary ESP such as Maintenance Windows' p4). */
static char root_data_dev[64];

static int check_disk_dev(const char *dev)
{
    /* swap header: label at 1052, signature at the end of the first page;
     * ext4: magic at 1080, label at 1144; FAT32: its type at 82, label at 71 (11 bytes) */
    if (has_signature(dev, 82, "FAT32   ")) {
        int is_locachy_label = has_signature(dev, 71, "LOCACHY_EFI");
        if (nesp_cands < MAX_ESP_CANDS) {
            if (is_locachy_label && nesp_cands > 0) {
                memmove(esp_cands[1], esp_cands[0], (size_t)nesp_cands * sizeof esp_cands[0]);
                snprintf(esp_cands[0], sizeof esp_cands[0], "%s", dev);
            } else {
                snprintf(esp_cands[nesp_cands], sizeof esp_cands[0], "%s", dev);
            }
            nesp_cands++;
        } else if (is_locachy_label) {
            snprintf(esp_cands[0], sizeof esp_cands[0], "%s", dev);
        }
        if (!esp_dev[0] || is_locachy_label) {
            snprintf(esp_dev, sizeof esp_dev, "%s", dev);
        }
        return 0;
    }
    if (!swap_dev[0] && has_signature(dev, 4096 - 10, "SWAPSPACE2") &&
        has_label(dev, 1052, "locachy-swap") && (!luks_only || is_mapper(dev, "locachy-swap-crypt"))) {
        /* With discards (a disk that has them): what the swap held before
         * this start is dropped from the disk now, and pages freed later
         * as they are freed. */
        if (swapon(dev, SWAP_FLAG_DISCARD) == 0 || swapon(dev, 0) == 0) {
            snprintf(swap_dev, sizeof swap_dev, "%s", dev);
        } else {
            say("init: swapon %s: %s", dev, strerror(errno));
        }
    } else if (!root_data_dev[0] && has_signature(dev, 1080, "\x53\xEF") &&
               has_label(dev, 1144, "locachy-root") && (!luks_only || is_mapper(dev, "locachy-crypt"))) {
        if (mount(dev, "/mnt", "ext4", MS_NOATIME, NULL) == 0 ||
            mount(dev, "/mnt", "ext4", 0, NULL) == 0) {
            snprintf(root_data_dev, sizeof root_data_dev, "%s", dev);
        } else {
            say("init: mount %s: %s", dev, strerror(errno));
        }
    }
    return 0;
}

static const char *disks(void)
{
    root_data_dev[0] = '\0';
    esp_dev[0] = '\0';
    nesp_cands = 0;
    each_block_dev(check_disk_dev);
    return root_data_dev[0] ? root_data_dev : NULL;
}

/* Make the root mounted at /mnt the root of everything, as switch_root
 * does: /dev, /proc and /sys (the cgroup file system with it) move there,
 * and it becomes / for us and all we start; the initramfs stays underneath,
 * unused. Then what the distribution's programs expect: the file systems
 * systemd would mount, and /dev/fd and friends (devtmpfs has none). */
static int switch_root(void)
{
    static const char *const moved[] = { "/dev", "/proc", "/sys" };
    static const struct {
        const char *what, *where, *type, *options;
        unsigned long flags;
    } fs[] = {
        { "devpts", "/dev/pts", "devpts", "mode=0620,gid=5", MS_NOSUID | MS_NOEXEC },
        { "shm", "/dev/shm", "tmpfs", "mode=1777", MS_NOSUID | MS_NODEV },
        { "run", "/run", "tmpfs", "mode=0755", MS_NOSUID | MS_NODEV },
        { "tmp", "/tmp", "tmpfs", "mode=1777", MS_NOSUID | MS_NODEV },
        { "efivarfs", "/sys/firmware/efi/efivars", "efivarfs", NULL, MS_NOSUID | MS_NODEV | MS_NOEXEC },
    };
    static const char *const links[][2] = {
        { "/proc/self/fd", "/dev/fd" },
        { "/proc/self/fd/0", "/dev/stdin" },
        { "/proc/self/fd/1", "/dev/stdout" },
        { "/proc/self/fd/2", "/dev/stderr" },
    };
    char to[16];

    for (size_t i = 0; i < sizeof moved / sizeof moved[0]; i++) {
        snprintf(to, sizeof to, "/mnt%s", moved[i]);
        if (mount(moved[i], to, NULL, MS_MOVE, NULL) < 0) {
            say("init: move %s to the root: %s", moved[i], strerror(errno));
            return -1;
        }
    }
    if (chdir("/mnt") < 0 || mount(".", "/", NULL, MS_MOVE, NULL) < 0 || chroot(".") < 0 || chdir("/") < 0) {
        say("init: cannot switch to the root: %s", strerror(errno));
        return -1;
    }
    for (size_t i = 0; i < sizeof fs / sizeof fs[0]; i++) {
        if (strcmp(fs[i].type, "efivarfs") == 0 && access("/sys/firmware/efi", F_OK) < 0) {
            continue; /* not started by UEFI */
        }
        mkdir(fs[i].where, 0755);
        if (mount(fs[i].what, fs[i].where, fs[i].type, fs[i].flags, fs[i].options) < 0) {
            say("init: mount %s: %s", fs[i].where, strerror(errno));
        }
    }
    for (size_t i = 0; i < sizeof links / sizeof links[0]; i++) {
        symlink(links[i][0], links[i][1]);
    }
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq ifr = { .ifr_name = "lo", .ifr_flags = IFF_UP };
    if (s >= 0) {
        ioctl(s, SIOCSIFFLAGS, &ifr);
        close(s);
    }
    return 0;
}

/* The ESP at /efi, once the drivers (vfat) are there. When multiple FAT32
 * partitions exist (e.g. Maintenance Windows p4 alongside LOCachy p1), prefer
 * the candidate holding /efi/EFI/locachy/locachy.efi, then /efi/EFI/locachy,
 * and only fall back to any /efi/EFI when none carries LOCachy. */
static void esp_mount(void)
{
    if (nesp_cands == 0 && esp_dev[0]) {
        memcpy(esp_cands[0], esp_dev, sizeof esp_cands[0]);
        esp_cands[0][sizeof esp_cands[0] - 1] = '\0';
        nesp_cands = 1;
    }
    esp_dev[0] = '\0';
    if (nesp_cands == 0) return;

    mkdir("/efi", 0755);
    int fallback_idx = -1;
    for (int i = 0; i < nesp_cands; i++) {
        if (mount(esp_cands[i], "/efi", "vfat", MS_NOSUID | MS_NODEV, "umask=0077") < 0) {
            continue;
        }
        if (access("/efi/EFI/locachy/locachy.efi", F_OK) == 0 ||
            access("/efi/EFI/locachy", F_OK) == 0) {
            memcpy(esp_dev, esp_cands[i], sizeof esp_dev);
            esp_dev[sizeof esp_dev - 1] = '\0';
            return;
        }
        if (fallback_idx < 0 && access("/efi/EFI", F_OK) == 0) {
            fallback_idx = i;
        }
        if (umount("/efi") < 0) {
            /* Still mounted: the next candidate would stack on it, so none is chosen. */
            say("init: umount /efi: %s; no ESP chosen", strerror(errno));
            return;
        }
    }
    if (fallback_idx >= 0 &&
        mount(esp_cands[fallback_idx], "/efi", "vfat", MS_NOSUID | MS_NODEV, "umask=0077") == 0) {
        memcpy(esp_dev, esp_cands[fallback_idx], sizeof esp_dev);
        esp_dev[sizeof esp_dev - 1] = '\0';
        return;
    }
    say("init: none of %d FAT32 candidate(s) is an ESP", nesp_cands);
}

/* Keep the kernel's log (ours included: say writes there) as
 * /var/log/locachy/boot-NNN.txt, one file per boot: there is no serial port to
 * watch it. Saved as soon as the root is there (so a boot that hangs later
 * still leaves everything up to /init behind), whenever something goes
 * wrong, and at power off; each save replaces the last. */
static void save_log(void)
{
    static char path[48];

    if (path[0] == '\0') {
        int n = 1;
        mkdir("/var/log/locachy", 0700);
        if (chmod("/var/log/locachy", 0700) < 0) {
            say("init: chmod /var/log/locachy: %s", strerror(errno));
        }
        do {
            snprintf(path, sizeof path, "/var/log/locachy/boot-%03d.txt", n);
        } while (access(path, F_OK) == 0 && ++n < 1000);
    }
    int size = klogctl(10, NULL, 0); /* SYSLOG_ACTION_SIZE_BUFFER */
    char *buf = size > 0 ? malloc((size_t)size) : NULL;
    int len = buf ? klogctl(3, buf, size) : -1; /* SYSLOG_ACTION_READ_ALL */
    int fd = len > 0 ? open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    if (fd < 0 || write(fd, buf, (size_t)len) != len || fsync(fd) < 0) {
        say("init: could not save the log to %s", path);
    } else {
        say("init: saved the log to %s (%d bytes)", path, len);
    }
    if (fd >= 0) {
        close(fd);
    }
    free(buf);
}

static void join(char *const argv[], char *out, size_t size)
{
    size_t len = 0;

    out[0] = '\0';
    for (int i = 0; argv[i] != NULL && len < size; i++) {
        len += (size_t)snprintf(out + len, size - len, i ? " %s" : "%s", argv[i]);
    }
}

/* Optional high-priority zram0 swap above disk swap: keeps frozen containers
 * and direct tasks in compressed RAM instead of writing through dm-crypt to
 * the SSD, while leaving disk swap (resume_dev) intact for hibernation and
 * overflow. Controlled by rc.conf zram ("1" default on, "0" off). */
static void setup_zram_swap(void)
{
    if (!zram_enabled || zram_active) {
        return;
    }
    if (access("/sys/block/zram0", F_OK) != 0) {
        const char *modprobe = access("/usr/bin/modprobe", X_OK) == 0 ? "/usr/bin/modprobe" :
                               access("/sbin/modprobe", X_OK) == 0 ? "/sbin/modprobe" : NULL;
        char *const argv[] = { "modprobe", "-q", "zram", NULL };
        if (modprobe != NULL) {
            run(modprobe, argv, SPAWN_QUIET, NULL, 5000);
        }
    }
    if (access("/sys/block/zram0/disksize", W_OK) != 0) {
        say("init: zram0 unavailable; skipping compressed swap");
        return;
    }
    long long current_size = 0, mem_kib = -1;
    char meminfo[512];
    if (base_read_ll("/sys/block/zram0/disksize", &current_size) == 0 && current_size > 0) {
        say("init: zram0 already sized (%lld bytes); leaving existing setup unchanged", current_size);
        return;
    }
    base_read_text("/proc/meminfo", meminfo, sizeof meminfo); /* MemTotal is its first line */
    sscanf(meminfo, "MemTotal: %lld", &mem_kib);
    if (mem_kib < 512LL * 1024LL) {
        say("init: zram0 skipped (system memory below 512 MiB)");
        return;
    }
    long long half_bytes = (mem_kib / 2) * 1024LL;
    long long max_bytes = 8LL * 1024LL * 1024LL * 1024LL;
    long long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        page_size = 4096;
    }
    long long disk_bytes = half_bytes < max_bytes ? half_bytes : max_bytes;
    disk_bytes = (disk_bytes / page_size) * page_size;
    if (disk_bytes < 2 * page_size) {
        return;
    }
    const char *algo = "zstd";
    if (write_file("/sys/block/zram0/comp_algorithm", "zstd") < 0) {
        if (write_file("/sys/block/zram0/comp_algorithm", "lz4") == 0) {
            algo = "lz4";
        } else {
            algo = "default";
        }
    }
    char size_str[32];
    snprintf(size_str, sizeof size_str, "%lld", disk_bytes);
    if (write_file("/sys/block/zram0/disksize", size_str) < 0) {
        say("init: zram0 disksize %s failed: %s", size_str, strerror(errno));
        return;
    }
    node_from_sysfs("/dev/zram0", "/sys/block/zram0/dev", S_IFBLK);
    int zfd = open("/dev/zram0", O_RDWR | O_CLOEXEC);
    if (zfd < 0) {
        say("init: open /dev/zram0 failed: %s", strerror(errno));
        write_file("/sys/block/zram0/reset", "1");
        return;
    }
    /* Write a minimal Linux swap v1 header directly (zero external binary needed). */
    unsigned char *hdr = calloc(1, (size_t)page_size);
    if (hdr == NULL) {
        close(zfd);
        write_file("/sys/block/zram0/reset", "1");
        say("init: zram0 out of memory preparing swap header");
        return;
    }
    uint32_t version = 1;
    uint32_t last_page = (uint32_t)((disk_bytes / page_size) - 1);
    uint32_t nr_badpages = 0;
    memcpy(hdr + 1024, &version, sizeof version);
    memcpy(hdr + 1028, &last_page, sizeof last_page);
    memcpy(hdr + 1032, &nr_badpages, sizeof nr_badpages);
    memcpy(hdr + page_size - 10, "SWAPSPACE2", 10);
    ssize_t wr = pwrite(zfd, hdr, (size_t)page_size, 0);
    int werr = errno;
    free(hdr);
    close(zfd);
    if (wr != (ssize_t)page_size) {
        say("init: zram0 swap header write failed: %s", strerror(werr));
        write_file("/sys/block/zram0/reset", "1");
        return;
    }
    int flags = SWAP_FLAG_PREFER | ((100 << SWAP_FLAG_PRIO_SHIFT) & SWAP_FLAG_PRIO_MASK);
    if (swapon("/dev/zram0", flags) == 0) {
        zram_active = 1;
        write_file("/proc/sys/vm/page-cluster", "0");
        say("init: zram0 swap active (%.0f MiB, %s, priority 100)", (double)disk_bytes / MIB, algo);
    } else {
        say("init: swapon /dev/zram0 failed: %s", strerror(errno));
        write_file("/sys/block/zram0/reset", "1");
    }
}

/* Disable zram0 swap (on rc.conf zram="0", and before hibernation so frozen
 * pages go to disk swap rather than inflating the hibernation image). swapoff
 * can take a long time, as it moves every page out, so it runs in a child with
 * a bound: best-effort, and logged either way. */
static void teardown_zram_swap(const char *reason)
{
    if (!zram_active) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        stdin_null();
        _exit(swapoff("/dev/zram0") == 0 ? 0 : 1);
    }
    int status = pid > 0 ? wait_child_bounded(pid, 20000, "swapoff /dev/zram0") : -1;
    if (status == 0) {
        zram_active = 0;
        write_file("/sys/block/zram0/reset", "1");
        say("init: zram0 swap disabled (%s)", reason);
    } else {
        say("init: zram0 swap still active (%s): swapoff failed or timed out; going on", reason);
    }
}

/* Start argv (argv[0] a full path) in frame f, in a cgroup of its own, with
 * a control socket at fd 3. */
static int start(struct frame *f, char *const argv[])
{
    int sv[2];
    const char *base = strrchr(argv[0], '/');

    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) {
        say("init: socketpair: %s", strerror(errno));
        return -1;
    }
    memset(f, 0, sizeof *f);
    f->shared_display = strcmp(argv[0], desktop_argv[0]) == 0 &&
                        argv[1] != NULL && strcmp(argv[1], desktop_argv[1]) == 0;
    snprintf(f->name, sizeof f->name, "%.20s%s%.10s", base ? base + 1 : argv[0],
             argv[1] ? " " : "", argv[1] ? argv[1] : "");
    snprintf(f->cgroup, sizeof f->cgroup, CGROUP "/p%d", next_cgroup++);
    mkdir(f->cgroup, 0755);
    pid_t pid = fork();
    if (pid == 0) {
        char procs[64];
        snprintf(procs, sizeof procs, "%s/cgroup.procs", f->cgroup);
        write_file(procs, "0");
        setsid();
        sigprocmask(SIG_UNBLOCK, &handled, NULL);
        stdin_null();
        if (sv[1] == 3) {
            fcntl(3, F_SETFD, 0); /* keep it across exec */
        } else {
            dup2(sv[1], 3); /* the copy is not close-on-exec */
        }
        setenv("LOCACHY_CONTROL", "3", 1);
        execv(argv[0], argv);
        say("init: cannot run %s: %s", argv[0], strerror(errno));
        _exit(127);
    }
    close(sv[1]);
    if (pid < 0) {
        close(sv[0]);
        rmdir(f->cgroup);
        say("init: fork: %s", strerror(errno));
        return -1;
    }
    f->pid = pid;
    f->ctl = sv[0];
    say("init: started %s (pid %d)", f->name, (int)pid);
    return 0;
}

/* The screens: what each shows, and handing them, the keyboard and the
 * pointer to the programs that should have them. */
static int display_pending;
static int display_dirty = 1; /* 1: outputs need screen_refresh() once no lease is active */
static double display_refresh_at = -1;
static double display_retry_until = -1;

static void send3(struct frame *f, const char *a, const char *b, const char *c)
{
    const char *fields[] = { a, b, c, NULL };

    control_send_fields(f->ctl, fields);
}

static int frames(struct frame **all)
{
    int n = 0;
    all[n++] = &home;
    all[n++] = &locker;
    for (int i = 0; i < MAX_TASKS; i++) {
        for (int d = 0; d < tasks[i].depth; d++) all[n++] = &tasks[i].f[d];
    }
    return n;
}

static struct frame *top(struct task *t)
{
    return t != NULL && t->depth > 0 ? &t->f[t->depth - 1] : NULL;
}

/* The program screen i should show: the lock's, the shared display's while
 * in front, its task's, or home's; NULL for none (it is starting again, the
 * machine goes down once a system job ends, or a restart is asked: process 1
 * says so there). */
static struct frame *showing(int i)
{
    struct frame *f;
    if (shutdown_how >= 0 || restart_asked) {
        return NULL;
    }
    if (locked) {
        f = &locker;
    } else if (display_front != NULL) {
        f = top(display_front);
    } else if (i >= 0 && i < nplaces && places[i].task != NULL) {
        f = top(places[i].task);
    } else {
        f = &home;
    }
    return f != NULL && f->pid > 0 ? f : NULL;
}

/* The program the keyboard is for: the focused screen's. */
static struct frame *focused(void)
{
    return showing(focus_place);
}

/* A screen shows a program holding a live link (extdisplay,
 * base_session_hold): what it shows is the other computer's session, so
 * the idle lock waits until no screen does (idle_lock_at), and local
 * keyboard actions and swipe switches are blocked while it is focused. */
static int frame_holding(const struct frame *f)
{
    return f != NULL && f != &locker && f->stop_deadline <= 0 &&
           (f->holding || apps_session_holding(f->cgroup));
}

static int session_caps_owned;
static double lid_ext_deadline;

static void update_caps_owner(void)
{
    struct frame *f = focused();
    keys_caps_owner((frame_holding(f) && f->caps_owned) || (session_caps_owned && !locked));
}

static int held_in_front(void)
{
    for (int i = 0; i < nplaces; i++) {
        if (frame_holding(showing(i))) {
            return 1;
        }
    }
    return 0;
}

/* The screen a task is on; -1 if none. */
static int place_of(const struct task *t)
{
    for (int i = 0; i < nplaces; i++) {
        if (places[i].task == t) return i;
    }
    return -1;
}

/* The first screen frame f has; -1 if none. */
static int place_of_frame(const struct frame *f)
{
    for (int i = 0; i < nplaces; i++) {
        if (f->screens >> i & 1) return i;
    }
    return -1;
}

static int internal_place(void)
{
    for (int i = 0; i < nplaces; i++) {
        if (places[i].internal) return i;
    }
    return 0;
}

/* The screen at (x, y) on the desktop; -1 if none. */
static int place_at(int x, int y)
{
    for (int i = 0; i < nplaces; i++) {
        const struct place *p = &places[i];
        if (p->name[0] && x >= p->x && y >= p->y && (int64_t)x < (int64_t)p->x + p->w &&
            (int64_t)y < (int64_t)p->y + p->h) {
            return i;
        }
    }
    return -1;
}

/* The screens there are now (screen_places), each keeping the task it
 * showed. A task whose screen has gone goes to one that shows home, else to
 * the focused one (whose task waits, frozen, until home opens it again). */
static void sync_places(void)
{
    struct screen_output out[MAX_SCREENS];
    struct place old[MAX_SCREENS];
    int n = screen_places(out, MAX_SCREENS), nold = nplaces;
    char focus_name[32] = "", hover_name[32] = "";
    memcpy(old, places, sizeof old);
    if (focus_place < nold) snprintf(focus_name, sizeof focus_name, "%s", old[focus_place].name);
    if (hover_place < nold) snprintf(hover_name, sizeof hover_name, "%s", old[hover_place].name);
    memset(places, 0, sizeof places);
    if (n <= 0) {
        places[0].task = nold > 0 ? old[focus_place < nold ? focus_place : 0].task : NULL;
        nplaces = 1;
        focus_place = hover_place = 0;
        return;
    }
    for (int i = 0; i < n; i++) {
        snprintf(places[i].name, sizeof places[i].name, "%.31s", out[i].name);
        places[i].x = out[i].x;
        places[i].y = out[i].y;
        places[i].w = out[i].width;
        places[i].h = out[i].height;
        places[i].internal = out[i].internal;
        for (int k = 0; k < nold; k++) {
            if (strcmp(old[k].name, out[i].name) == 0) places[i].task = old[k].task;
        }
    }
    nplaces = n;
    focus_place = hover_place = internal_place();
    for (int i = 0; i < n; i++) {
        if (strcmp(places[i].name, focus_name) == 0) focus_place = i;
        if (strcmp(places[i].name, hover_name) == 0) hover_place = i;
    }
    for (int k = 0; k < nold; k++) {
        struct task *t = old[k].task;
        if (t == NULL || place_of(t) >= 0) continue;
        int to = -1;
        for (int i = 0; to < 0 && i < n; i++) {
            if (places[i].task == NULL) to = i;
        }
        places[to >= 0 ? to : focus_place].task = t;
        say("init: screen %s went; its task %s is on %s now", old[k].name[0] ? old[k].name : "?", t->key,
            places[to >= 0 ? to : focus_place].name);
    }
}

/* Tell f where the screens are on the desktop, before its take: NAME X Y W H
 * for each; with several, the pointer goes from one program's to another's. */
static void tell_screens(struct frame *f)
{
    char text[MAX_SCREENS][5][32];
    const char *fields[2 + 5 * MAX_SCREENS] = { "screens" };
    int n = 1;
    for (int i = 0; i < nplaces; i++) {
        if (!places[i].name[0]) continue;
        snprintf(text[i][0], sizeof text[i][0], "%.31s", places[i].name);
        snprintf(text[i][1], sizeof text[i][1], "%d", places[i].x);
        snprintf(text[i][2], sizeof text[i][2], "%d", places[i].y);
        snprintf(text[i][3], sizeof text[i][3], "%d", places[i].w);
        snprintf(text[i][4], sizeof text[i][4], "%d", places[i].h);
        for (int k = 0; k < 5; k++) fields[n++] = text[i][k];
    }
    fields[n] = NULL;
    control_send_fields(f->ctl, fields);
}

/* "take" or "keys" with fds, and the locks (keys_locks) the keyboards come
 * with: the one state the program starts from. */
static int send_with_locks(struct frame *f, const char *verb, const int *fds, int nfds)
{
    char msg[16];
    int len = snprintf(msg, sizeof msg, "%s%c%d", verb, 0, keys_locks());
    return control_send(f->ctl, msg, (size_t)len, fds, nfds);
}

/* Give f its screens (mask: bits of places), and the keyboard if it is the
 * focused one. */
static int lend(struct frame *f, uint32_t mask)
{
    int fds[1 + MAX_KBD];
    const char *names[MAX_SCREENS];
    int n = 0;

    for (int i = 0; i < nplaces; i++) {
        if ((mask >> i & 1) && places[i].name[0]) names[n++] = places[i].name;
    }
    fds[0] = n ? screen_lend_outputs(names, n, &f->lessee) : screen_lend(&f->lessee);
    if (fds[0] < 0) {
        f->lessee = 0;
        display_dirty = 1;
        display_pending = 1;
        display_refresh_at = now_ms() + 200;
        display_retry_until = now_ms() + 2000;
        return -1;
    }
    if (!f->shared_display) tell_screens(f);
    f->nkbd = f == focused() ? keys_lend(f->kbd, MAX_KBD) : 0;
    memcpy(fds + 1, f->kbd, sizeof(int) * (size_t)f->nkbd);
    if (send_with_locks(f, "take", fds, 1 + f->nkbd) < 0) {
        say("init: cannot send the screen to %s", f->name);
        close(fds[0]);
        keys_take_back(f->kbd, f->nkbd);
        f->nkbd = 0;
        screen_take_back(f->lessee);
        f->lessee = 0;
        return -1;
    }
    close(fds[0]); /* the program holds the lease now */
    f->screens = mask ? mask : 1;
    display_pending = 0;
    display_refresh_at = -1;
    display_retry_until = -1;
    return 0;
}

static void tell_tasks(void);
static void display_changed(void)
{
    display_dirty = 1;
    display_pending = 1;
    display_refresh_at = now_ms() + 100;
    display_retry_until = now_ms() + 2000;
}

/* What f has of the screens, the keyboard and the pointer comes back. */
static void reclaim(struct frame *f)
{
    keys_take_back(f->kbd, f->nkbd);
    f->nkbd = 0;
    pointer_take_back(f->pointer, f->npointer);
    f->pointer = NULL;
    f->npointer = 0;
    f->pointer_wanted = 0;
    f->pointer_kinds = 0;
    int restored = f->screens ? screen_take_back(f->lessee) : 0;
    if (restored > 0) {
        /* Master is ours; only the old scanout no longer fits the outputs
         * labwc changed while it owned DRM. Rescan instead of killing its
         * clients for a disconnected connector or an obsolete mode. */
        say("init: %s returned DRM master; output topology needs a rescan", f->name);
        display_changed();
    } else if (restored < 0) {
        say("init: cannot reclaim DRM master from %s", f->name);
        display_dirty = 1;
        /* The shared display's compositor is master on a file of its own,
         * which no other file can make drop it (drm_auth.c: SET_MASTER is
         * EBUSY while another master exists): it has not let go, so it
         * ends; its files closed, master is free. Never left holding the
         * screens and the input under the lock. */
        if (f->shared_display && f->pid > 0) {
            say("init: ending %s to take the screens back", f->name);
            frame_kill(f);
            if (screen_take_back(0) < 0) say("init: DRM master still not free after ending %s", f->name);
        }
    }
    if (f->shared_display) shared_dark = 0;
    /* A modeset in screen_take_back or the next lease can turn DPMS on.
     * An idle lock restores darkness after its first rendered frame. */
    if (f->screens && direct_dark && !lock_in_dark) {
        if (screen_idle_power(1) < 0) display_changed();
        direct_dark = 0;
        blank_tried = 0;
    }
    f->lessee = 0;
    f->screens = 0;
}

/* Up to ms for f's killed cgroup (frame_kill) to empty: cgroup.events through
 * base cgroup_populated (an absent file is an empty cgroup). */
static void frame_wait(const struct frame *f, int ms)
{
    char ev[96];

    snprintf(ev, sizeof ev, "%s/cgroup.events", f->cgroup);
    for (double t0 = now_ms(); now_ms() - t0 < ms && cgroup_populated(ev);) {
        usleep(1000);
    }
}

/* What f had back (its screens, keyboard and pointer), its control socket and
 * its cgroup gone. */
static void frame_drop(struct frame *f)
{
    reclaim(f);
    close(f->ctl);
    rmdir(f->cgroup);
}

static void desktop_forget(struct frame *f)
{
    f->desktop_wait = 0;
    if (!f->display_retained) return;
    f->display_retained = 0;
    if (desktop_watch >= 0) close(desktop_watch);
    desktop_watch = -1;
}

static void desktop_wait_lost(struct frame *f)
{
    f->display_bar_lost = 1;
    if (f->display_retained) display_sync_due = 1;
    desktop_forget(f);
}

static void desktop_number(char number[21], uint64_t generation)
{
    snprintf(number, 21, "%" PRIu64, generation);
}

static void desktop_wait_send(struct frame *f, uint64_t generation)
{
    char number[21];
    desktop_number(number, generation);
    const char *const fields[] = { "desktop-wait", number, NULL };
    if (control_send_fields(f->ctl, fields) < 0) desktop_wait_lost(f);
    else f->desktop_wait = generation;
}

static void desktop_wait_hide(struct frame *f)
{
    if (f->desktop_wait) desktop_wait_send(f, 0);
}

/* The wait panel is only for the live seat holding the displays, not the
 * retained desktop that waits in the background (or underneath the lock). */
static int desktop_current(const struct frame *f)
{
    return f->shared_display && f->display_retained && f->display_ready && !f->reaped &&
           f->pid > 0 && f->screens && !locked && display_front && f == &display_front->f[0] &&
           f == focused();
}

static void desktop_refresh(struct frame *f, int state, int apps_changed)
{
    if (!desktop_current(f) || state != APPS_DISPLAY_STOPPED) {
        desktop_wait_hide(f);
    } else if (!f->desktop_wait || apps_changed) {
        /* Registry notifications can coalesce a short empty/busy cycle. A
         * queued Close from before such a notification must not be reused. */
        if (++desktop_generation == 0) ++desktop_generation;
        desktop_wait_send(f, desktop_generation);
    }
}

static void desktop_app_changed(void)
{
    if (desktop_watch < 0) return;
    struct frame *f = top(display_front);
    if (f && f->display_retained) desktop_refresh(f, apps_display_state(), 0);
}

static void desktop_open_denied(void)
{
    char key[128];
    join(desktop_argv, key, sizeof key);
    send3(&home, "ended", key, "-1");
}

/* Take its screens, the keyboard and the pointer back from f: ask, then
 * revoke anyway. Invalidate the panel before taking the seat. */
static void take_back(struct frame *f)
{
    char msg[CONTROL_MAX];
    int fds[CONTROL_MAX_FDS], n = 0, len = 0;
    double t0 = now_ms();

    desktop_wait_hide(f);
    control_send(f->ctl, "release", sizeof "release" - 1, NULL, 0);
    for (;;) {
        struct pollfd w = { .fd = f->ctl, .events = POLLIN };
        int left = 500 - (int)(now_ms() - t0);
        if (left <= 0 || poll(&w, 1, left) <= 0 || (len = control_recv(f->ctl, msg, sizeof msg, fds, &n)) <= 0) {
            say("init: %s did not release the screen in time; revoking", f->name);
            if (f->display_retained) desktop_wait_lost(f);
            break;
        }
        for (int i = 0; i < n; i++) {
            close(fds[i]);
        }
        if (n == 0 && len == sizeof "released" - 1 && strcmp(msg, "released") == 0) {
            break;
        }
        if (f->shared_display && n == 0) {
            char *fields[3];
            int count = control_fields(msg, len, fields, 3);
            if (count == 2 && f->nkbd > 0 && strcmp(fields[0], "locks") == 0) {
                keys_set_locks(atoi(fields[1])); /* the bar's last, sent on before "released" */
            } else if (len == sizeof "display-ready" - 1 && strcmp(msg, "display-ready") == 0) {
                f->display_ready = 1;
                apps_display_ready();
            } else if (len == sizeof "desktop-wait-lost" - 1 && strcmp(msg, "desktop-wait-lost") == 0) {
                desktop_wait_lost(f);
            }
        } else if (f == &home && strcmp(msg, "apps?") == 0) {
            char rows[CONTROL_MAX - 8];
            apps_list(rows, sizeof rows);
            const char *reply[] = { "apps", rows, NULL };
            control_send_fields(home.ctl, reply);
        } else if (f == &home && strcmp(msg, "tasks?") == 0) {
            tell_tasks();
        } else if (f == &home && n == 0 && len == sizeof "desktop-open" - 1 && strcmp(msg, "desktop-open") == 0) {
            desktop_open_denied(); /* a concurrent lock or screen handoff won */
        }
    }
    reclaim(f);
}

static void reclaim_cancel(struct frame *f)
{
    f->reclaim_pending = 0;
    f->reclaim_bytes = 0;
    if (f->reclaim_pid > 0) {
        kill(f->reclaim_pid, SIGTERM);
        f->reclaim_pid = 0;
    }
}

/* Reclaim a frozen frame's memory in a detached worker child so swap I/O never
 * stalls process 1 or the foreground task switch critical path. */
static void reclaim_start(struct frame *f)
{
    if (!f->reclaim_pending || !f->frozen || f->reclaim_bytes <= 0) {
        f->reclaim_pending = 0;
        return;
    }
    long long bytes = f->reclaim_bytes;
    f->reclaim_pending = 0;
    char path[96], ev_path[96];
    snprintf(path, sizeof path, "%s/memory.reclaim", f->cgroup);
    if (access(path, W_OK) != 0) {
        return;
    }
    if (f->reclaim_pid > 0) {
        kill(f->reclaim_pid, SIGTERM);
        f->reclaim_pid = 0;
    }
    snprintf(ev_path, sizeof ev_path, "%s/cgroup.events", f->cgroup);
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
        if (cgroup_frozen(ev_path) == 1) {
            char amount[32];
            snprintf(amount, sizeof amount, "%lld", bytes);
            write_file(path, amount); /* EAGAIN: kernel reclaimed less than asked */
        }
        _exit(0);
    }
    if (pid > 0) {
        f->reclaim_pid = pid;
    }
}

static void freeze(struct frame *f)
{
    char path[96];
    double t0 = now_ms();

    /* A program holding a live link (extdisplay) keeps running without the
     * screen: frozen, the link would end. Its remote input stops all the same
     * (the lock revokes it; without the screen it has no keys). A frame being
     * stopped on lid close also stays thawed so it can release its lease. */
    if (f->holding || f->stop_deadline > 0 || apps_session_holding(f->cgroup)) return;
    apps_sessions_revoke(f->cgroup); /* its sessions ask again after a thaw */
    reclaim_cancel(f);
    snprintf(path, sizeof path, "%s/cgroup.freeze", f->cgroup);
    if (write_file(path, "1") < 0) {
        say("init: cannot freeze %s: %s", f->name, strerror(errno));
        return;
    }
    snprintf(path, sizeof path, "%s/cgroup.events", f->cgroup);
    if (cgroup_frozen(path) != 1) {
        int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (watch >= 0 && inotify_add_watch(watch, path, IN_MODIFY | IN_DELETE_SELF) < 0) {
            close(watch);
            watch = -1;
        }
        while (cgroup_frozen(path) != 1 && now_ms() - t0 < 2000) {
            if (watch >= 0) {
                int left = 2000 - (int)(now_ms() - t0);
                if (left <= 0) break;
                struct pollfd w = { .fd = watch, .events = POLLIN };
                int r = poll(&w, 1, left > 50 ? 50 : left);
                if (r > 0) {
                    char buf[512];
                    while (read(watch, buf, sizeof buf) > 0) {}
                } else if (r < 0 && errno != EINTR) {
                    close(watch);
                    watch = -1;
                }
            } else {
                usleep(1000);
            }
        }
        if (watch >= 0) {
            close(watch);
        }
    }
    if (cgroup_frozen(path) != 1) {
        /* Not confirmed frozen: put the group back to running, and do not mark the frame frozen. */
        snprintf(path, sizeof path, "%s/cgroup.freeze", f->cgroup);
        (void)write_file(path, "0");
        say("init: %s did not freeze within 2 s; left running", f->name);
        return;
    }
    double frozen_ms = now_ms() - t0, before = cg_mib(f, "memory.current");
    f->frozen = 1;
    f->reclaim_bytes = (long long)(before * MIB);
    f->reclaim_pending = f->reclaim_bytes > 0;
    say("init: froze %s in %.1f ms (%.1f MiB; reclaim deferred)", f->name, frozen_ms, before);
}

static int thaw(struct frame *f)
{
    char path[96];
    double t0 = now_ms();

    reclaim_cancel(f);
    snprintf(path, sizeof path, "%s/cgroup.freeze", f->cgroup);
    if (write_file(path, "0") < 0) {
        /* Still frozen as far as anyone can tell: said, and kept so. */
        say("init: cannot thaw %s (%s): %s; it stays frozen", f->name, path, strerror(errno));
        return -1;
    }
    f->frozen = 0;
    if (f->shared_display) apps_publish_due = 1;
    say("init: thawed %s in %.1f ms", f->name, now_ms() - t0);
    return 0;
}

/* The kind of a pointer device: on a screen (touch screens, pens) or moving
 * a cursor (the rest, keyboards included: libinput pairs them with touchpads). */
static int pointer_kind(int fd)
{
    unsigned long props[INPUT_PROP_CNT / (8 * sizeof(long)) + 1] = { 0 };
    if (ioctl(fd, EVIOCGPROP(sizeof props), props) >= 0 &&
        (props[INPUT_PROP_DIRECT / (8 * sizeof(long))] >> (INPUT_PROP_DIRECT % (8 * sizeof(long))) & 1)) {
        return POINTER_DIRECT;
    }
    return POINTER_MOVING;
}

/* Lend f the pointer devices of the kinds wanted (and those only), without
 * reopening devices it is already reading. A removed/reused event path first
 * loses its old revoked lease. */
static void pointer_refresh(struct frame *f, int kinds)
{
    char paths[64][POINTER_PATH];
    size_t n;
    int *fds = pointer_lend(&n, paths, 64);
    for (size_t k = 0; k < n; k++) {
        if (!(pointer_kind(fds[k]) & kinds)) {
            close(fds[k]);
            fds[k] = -1;
        }
    }
    for (size_t i = 0; i < f->npointer;) {
        int found = 0;
        for (size_t k = 0; k < n; k++) found |= fds[k] >= 0 && input_same(f->pointer[i], fds[k]);
        if (found) { i++; continue; }
        char msg[15 + POINTER_PATH];
        int len = snprintf(msg, sizeof msg, "pointer-remove%c%s", 0, f->pointer_paths[i]);
        control_send(f->ctl, msg, (size_t)len, NULL, 0);
        ioctl(f->pointer[i], EVIOCREVOKE, NULL);
        close(f->pointer[i]);
        f->npointer--;
        memmove(f->pointer + i, f->pointer + i + 1, (f->npointer - i) * sizeof *f->pointer);
        memmove(f->pointer_paths + i, f->pointer_paths + i + 1,
                (f->npointer - i) * sizeof *f->pointer_paths);
    }
    for (size_t k = 0; k < n; k++) {
        if (fds[k] < 0) continue;
        int found = 0;
        for (size_t i = 0; i < f->npointer; i++) found |= input_same(f->pointer[i], fds[k]);
        if (found) { close(fds[k]); continue; }
        int *p = realloc(f->pointer, (f->npointer + 1) * sizeof *p);
        if (!p) { close(fds[k]); continue; }
        f->pointer = p;
        char msg[8 + POINTER_PATH];
        int len = snprintf(msg, sizeof msg, "pointer%c%s", 0, paths[k]);
        if (control_send(f->ctl, msg, (size_t)len, &fds[k], 1) < 0) { close(fds[k]); continue; }
        memcpy(f->pointer_paths[f->npointer], paths[k], POINTER_PATH);
        f->pointer[f->npointer++] = fds[k];
    }
    free(fds); /* surviving descriptors belong to f, not a temporary lease */
    f->pointer_kinds = kinds;
    if (kinds) control_send(f->ctl, "pointer-retry", 13, NULL, 0);
}

/* Every program the pointer devices it should have: the hovered screen's the
 * moving ones, the built-in panel's those on its screen; one that loses the
 * moving ones is told (its cursor and frame go). */
static void pointer_place(void)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    struct frame *moving = showing(hover_place), *direct = showing(internal_place());
    int n = frames(all);
    for (int k = 0; k < n; k++) {
        struct frame *f = all[k];
        if (f->pid == 0) continue;
        int kinds = !f->pointer_wanted || !f->screens || f->shared_display ? 0 :
                    (f == moving ? POINTER_MOVING : 0) | (f == direct ? POINTER_DIRECT : 0);
        if (kinds == f->pointer_kinds && (kinds == 0 || f->npointer > 0)) continue;
        if ((f->pointer_kinds & POINTER_MOVING) && !(kinds & POINTER_MOVING)) {
            control_send(f->ctl, "pointer-left", 12, NULL, 0);
        }
        pointer_refresh(f, kinds);
    }
}

/* The keyboard to the focused screen's program, from any other. The locks
 * (Caps and Num Lock) are process 1's wherever the keyboard goes: it sees
 * every lock key the programs see (their lent keyboards are copies), shows
 * the locks on every keyboard's LEDs, and gives them with each lend. Only
 * the shared display's bar can hold the keyboards out of its sight; its
 * seat reports the locks then ("locks"), and labwc takes them from the bar. */
static void keys_place(void)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    struct frame *to = focused();
    int n = frames(all);
    keys_leds(1); /* shown again: labwc writes the LEDs too while it has the keyboards */
    for (int k = 0; k < n; k++) {
        struct frame *f = all[k];
        if (f == to || f->nkbd == 0) continue;
        control_send(f->ctl, "keys", 4, NULL, 0);
        keys_take_back(f->kbd, f->nkbd);
        f->nkbd = 0;
    }
    if (to != NULL && to->screens && to->nkbd == 0) {
        to->nkbd = keys_lend(to->kbd, MAX_KBD);
        if (to->nkbd > 0) send_with_locks(to, "keys", to->kbd, to->nkbd);
    }
    update_caps_owner();
}

/* The task home waits for in base_open, left without a screen; "" if none. */
static char home_waits[128];

/* Home is told verb ("back", "ended") about t if it waits for it. */
static void answer_home(struct task *t, const char *verb, const char *code)
{
    if (!home_waits[0] || strcmp(home_waits, t->key) != 0) return;
    home_waits[0] = '\0';
    send3(&home, verb, t->key, code);
}

/* Every program gets the screens it should have now (shown). One with other
 * screens than these gives them back first, and is frozen if left with none
 * (the shared display is only released); when no screen is lent then, the
 * outputs are scanned again. Then each that should have screens and has
 * none gets them, thawed; the keyboard and the pointer follow. Home, waiting
 * and given a screen again, is told the task it opened is "shown". */
static void arrange(void)
{
    /* A new owner will modeset the outputs. Do not leave stale DPMS ownership
     * across the raw-master handoff or a screen rescan. */
    if (direct_dark && ((!locked && display_front != NULL) || shutdown_how >= 0 || restart_asked)) {
        if (screen_idle_power(1) < 0) display_changed();
        direct_dark = 0;
    }
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int n = frames(all);
    for (int k = 0; k < n; k++) {
        struct frame *f = all[k];
        uint32_t want = 0;
        for (int i = 0; i < nplaces; i++) want |= (uint32_t)(showing(i) == f) << i;
        if (f->screens == 0 || f->screens == want) continue;
        take_back(f);
        if (want == 0 && !f->shared_display && f->pid > 0 && !f->frozen) freeze(f);
    }
    int lent = 0;
    for (int k = 0; k < n; k++) lent |= all[k]->screens != 0;
    if (!lent && (display_dirty || display_pending || nplaces == 0)) {
        int r = screen_refresh();
        sync_places();
        display_dirty = r > 0 ? 0 : 1;
    }
    for (int k = 0; k < n; k++) {
        struct frame *f = all[k];
        uint32_t want = 0;
        for (int i = 0; i < nplaces; i++) want |= (uint32_t)(showing(i) == f) << i;
        if (want == 0 || f->screens != 0 || f->pid == 0) continue;
        if (f->frozen) thaw(f);
        lend(f, want);
    }
    keys_place();
    pointer_place();
    if (home_waits[0] && home.screens) {
        send3(&home, "shown", home_waits, NULL);
        home_waits[0] = '\0';
    }
    /* Start deferred memory.reclaim in background only after the destination
     * frame already owns the screen and inputs. */
    for (int k = 0; k < n; k++) {
        if (all[k]->reclaim_pending) {
            reclaim_start(all[k]);
        }
    }
    if (desktop_watch >= 0) {
        display_sync_due = 1; /* a retained frame may have returned */
    }
}

/* Topology changes never freeze/restart a direct task. The shared display
 * owns the raw DRM master while active, so leave its hotplug to labwc and
 * rescan only once control returns to direct programs. */
static int refresh_display(void)
{
    if (!display_pending || display_refresh_at < 0 || now_ms() < display_refresh_at) return 0;
    if (display_front != NULL && top(display_front) && top(display_front)->screens) {
        display_refresh_at = -1;
        return 0;
    }
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH], *had[2 + MAX_TASKS * MAX_DEPTH];
    int n = frames(all), nhad = 0;
    for (int k = 0; k < n; k++) {
        if (all[k]->screens) {
            had[nhad++] = all[k];
            take_back(all[k]);
        }
    }
    display_dirty = 1;
    arrange();
    int lent = 0;
    for (int k = 0; k < n; k++) lent |= all[k]->screens != 0;
    if (lent) {
        /* One whose screen went to another program waits, frozen. */
        for (int k = 0; k < nhad; k++) {
            if (!had[k]->screens && !had[k]->shared_display && had[k]->pid > 0 && !had[k]->frozen) {
                freeze(had[k]);
                reclaim_start(had[k]);
            }
        }
        say("init: refreshed outputs: %d screen%s", nplaces, nplaces == 1 ? "" : "s");
    } else {
        /* Keep the tasks and their shadows. A subsequent DRM event retries
         * even when the same connector and mode return after a disconnect. */
        display_dirty = 1;
        display_pending = 1;
        display_refresh_at = now_ms() < display_retry_until ? now_ms() + 200 : -1;
        say("init: outputs unavailable; waiting for a display change");
    }
    return 1;
}

/* The pointer went from f's screen onto another program's at (x, y) on the
 * desktop: the devices go to that one, which has it from there. One that
 * has not asked for the pointer (yet) leaves it where it was. */
static void pointer_crossed(struct frame *f, int x, int y)
{
    char sx[16], sy[16];
    snprintf(sx, sizeof sx, "%d", x);
    snprintf(sy, sizeof sy, "%d", y);
    const char *enter[] = { "pointer-enter", sx, sy, NULL };
    int to = place_at(x, y);
    struct frame *g = to >= 0 ? showing(to) : NULL;
    if (g == NULL || g == f || !g->pointer_wanted || g->shared_display) {
        control_send_fields(f->ctl, enter); /* nowhere else: it stays */
        return;
    }
    hover_place = to;
    pointer_place();
    control_send_fields(g->ctl, enter);
}

/* A press of a button, a touch or a pen on f's screen at (-1: f did not say
 * which; home, with several of its own, does): the keyboard goes to f, and
 * that screen is the focused one, else the screen the pointer is on if f has
 * that one. What home then opens goes there (home_place). */
static void pressed(struct frame *f, int at)
{
    if (locked || display_front != NULL || f->screens == 0) return;
    if (at < 0 || !(f->screens >> at & 1)) {
        if (focused() == f) return;
        at = f->screens >> hover_place & 1 ? hover_place : place_of_frame(f);
    }
    focus_place = at;
    keys_place();
}

static struct task *shared_display_task(void)
{
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].depth > 0 && tasks[i].f[0].shared_display) {
            return &tasks[i];
        }
    }
    return NULL;
}

/* The containers' states for the shared display's top bar, which has no
 * control socket of its own: the rows home reads with "apps?" (apps_list),
 * pushed to the seat as "apps ROWS" whenever a name, state or error changed
 * (never for memory figures alone). seat.c keeps the last one for its bar.
 * This carries the states only process 1 knows (opening, starting,
 * stopping, freezing, failed). Only to a seat that reads its socket (it
 * said display-ready and is not frozen), and never waiting on it: what it
 * could not take is sent with the next change, or when it is thawed. */
static uint64_t apps_rows_hash(const char *rows)
{
    uint64_t h = 14695981039346656037ULL;
    int field = 0;
    for (const char *p = rows; *p; p++) {
        if (*p == '\n') field = 0;
        else if (*p == '\t') field++;
        if (field == 2 || field == 3) continue; /* RAM and swap */
        h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    }
    return h;
}

static void apps_publish(void)
{
    apps_publish_due = 0;
    struct task *t = shared_display_task();
    struct frame *f = t ? &t->f[0] : NULL;
    if (!f || f->pid <= 0 || f->reaped || f->frozen || !f->display_ready) return;
    char msg[CONTROL_MAX];
    memcpy(msg, "apps", sizeof "apps"); /* the field and its NUL, as control_send_fields frames it */
    apps_list(msg + sizeof "apps", CONTROL_MAX - 8); /* as large as home's answer */
    uint64_t hash = apps_rows_hash(msg + sizeof "apps");
    if (f->apps_sent && f->apps_hash == hash) return;
    size_t len = sizeof "apps" + strlen(msg + sizeof "apps");
    if (send(f->ctl, msg, len, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)len) return;
    f->apps_hash = hash;
    f->apps_sent = 1;
}

int init_session_caps(int desired)
{
    if (desired < -1 || desired > 1) return -1;
    if (desired >= 0) {
        session_caps_owned = 1;
        keys_set_caps(desired);
        update_caps_owner();
        struct task *sh = shared_display_task();
        if (sh && sh->f[0].pid > 0 && sh->f[0].nkbd > 0) {
            const char *fields[] = { "caps", desired ? "1" : "0", NULL };
            (void)control_send_fields(sh->f[0].ctl, fields);
        }
    }
    return !!(keys_locks() & KEYS_LOCK_CAPS);
}

void init_session_caps_release(void)
{
    session_caps_owned = 0;
    update_caps_owner();
}

/* The screen named (a connector); -1 if there is none. */
static int place_named(const char *name)
{
    for (int i = 0; i < nplaces; i++) {
        if (places[i].name[0] && strcmp(places[i].name, name) == 0) return i;
    }
    return -1;
}

/* The screen a task home opens naming none goes on: one, as a desktop opens
 * a window on one monitor. The focused one if home shows it (the request
 * came from there: home pressed on, or the program that asked home), else
 * the built-in panel, else the first, of those home shows; the focused one
 * if home shows none. */
static int home_place(void)
{
    int internal = internal_place();
    if (focus_place >= 0 && focus_place < nplaces && places[focus_place].task == NULL) return focus_place;
    if (internal >= 0 && internal < nplaces && places[internal].task == NULL) return internal;
    for (int i = 0; i < nplaces; i++) {
        if (places[i].task == NULL) return i;
    }
    return focus_place >= 0 && focus_place < MAX_SCREENS ? focus_place : 0;
}

/* The task argv on screen at (-1: home_place's), thawed at its top or
 * started; the shared display on every screen. The keyboard goes with it.
 * Returns 0, or -1 after telling home "ended TASK -1". */
static int do_open(int at, char *const argv[])
{
    char key[128];
    struct task *t = NULL, *free_slot = NULL;

    join(argv, key, sizeof key);
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].depth > 0 && strcmp(tasks[i].key, key) == 0) {
            t = &tasks[i];
        } else if (tasks[i].depth == 0 && free_slot == NULL) {
            free_slot = &tasks[i];
        }
    }
    if (t == NULL && strcmp(argv[0], desktop_argv[0]) == 0 && argv[1] != NULL &&
        strcmp(argv[1], desktop_argv[1]) == 0) {
        t = shared_display_task();
    }
    if (t == NULL) {
        if (free_slot == NULL || start(&free_slot->f[0], argv) < 0) {
            send3(&home, "ended", key, "-1");
            return -1;
        }
        snprintf(free_slot->key, sizeof free_slot->key, "%s", key);
        free_slot->depth = 1;
        t = free_slot;
    }
    if (t->f[0].shared_display) {
        display_front = t;
    } else {
        for (int i = 0; i < nplaces; i++) {
            if (places[i].task == t) places[i].task = NULL;
        }
        int dst = at >= 0 && at < nplaces ? at : home_place();
        if (dst >= 0 && dst < MAX_SCREENS) {
            places[dst].task = t;
            if (focus_place < 0 || focus_place >= MAX_SCREENS || places[focus_place].task != t) focus_place = dst;
        }
    }
    arrange();
    return 0;
}

/* Home opened the task argv: it waits for it unless it kept a screen. */
static void home_wait(char *const argv[])
{
    join(argv, home_waits, sizeof home_waits);
    if (home.screens) {
        send3(&home, "shown", home_waits, NULL);
        home_waits[0] = '\0';
    }
}

static void desktop_open(void)
{
    struct task *t = shared_display_task();
    struct frame *f = t ? &t->f[0] : NULL;
    if (locked || shutdown_how >= 0 || restart_asked || !home.screens || held_in_front() ||
        (f && (t->depth != 1 || f->reaped || f->display_bar_lost))) {
        desktop_open_denied();
        return;
    }
    /* Watch before sampling the app state, on the first pin only. An open
     * without notifications could strand the empty panel behind a direct start. */
    if (desktop_watch < 0) {
        desktop_watch = apps_display_watch_open();
        if (desktop_watch < 0) {
            say("init: cannot watch application cgroups for the shared desktop: %s", strerror(errno));
            desktop_open_denied();
            return;
        }
    }
    if (do_open(-1, desktop_argv) < 0) {
        close(desktop_watch);
        desktop_watch = -1;
        return;
    }
    t = display_front;
    f = &t->f[0];
    stay_on_display = 0;
    f->display_retained = 1;
    home_wait(desktop_argv);
    desktop_refresh(f, apps_display_state(), 1);
}

static struct task *task_of(const struct frame *f)
{
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].depth > 0 && f >= tasks[i].f && f < tasks[i].f + tasks[i].depth) return &tasks[i];
    }
    return NULL;
}

static void do_call(struct frame *caller, char *const argv[])
{
    struct task *t = task_of(caller);

    if (t == NULL || caller != top(t) || t->depth == MAX_DEPTH || start(&t->f[t->depth], argv) < 0) {
        send3(caller, "returned", argv[0], "-1");
        return;
    }
    t->depth++;
    arrange(); /* the caller is frozen, the new top has its screens */
}

/* t leaves every screen; it has ended or waits, frozen. */
static void unplace(struct task *t)
{
    if (display_front == t) display_front = NULL;
    for (int i = 0; i < nplaces; i++) {
        if (places[i].task == t) places[i].task = NULL;
    }
}

/* The seat normally removes these itself. A cgroup kill cannot run its
 * cleanup, so do it once this session is dead, before another can start. */
static void desktop_unlink_sockets(void)
{
    unlink(DESKTOP_RUNTIME "/seatd.sock");
    unlink(DESKTOP_RUNTIME "/locachy-0");
    unlink(DESKTOP_RUNTIME "/locachy-control.sock");
    unlink(DESKTOP_RUNTIME "/locachy-bar.sock");
    unlink(DESKTOP_RUNTIME "/locachy-x11-display");
    unlink(DESKTOP_RUNTIME "/wayland-0");
    unlink(DESKTOP_RUNTIME "/wayland-0.lock");
}

static void do_kill(char *const argv[])
{
    char key[128];

    join(argv, key, sizeof key);
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->depth == 0 || strcmp(t->key, key) != 0) {
            continue;
        }
        say("init: killing task %s", t->key);
        for (int d = t->depth - 1; d >= 0; d--) {
            struct frame *f = &t->f[d];
            desktop_forget(f);
            reclaim_cancel(f);
            if (f->frozen) {
                thaw(f);
            }
            frame_kill(f);
            if (f->pid > 0) {
                kill(-f->pid, SIGKILL);
                kill(f->pid, SIGKILL);
                if (!f->reaped) {
                    waitpid(f->pid, NULL, 0);
                }
            }
            frame_drop(f); /* it may have been on another screen */
            f->pid = 0;
        }
        if (search_prev == t) {
            search_prev = NULL;
        }
        unplace(t);
        if (strcmp(home_waits, key) == 0) home_waits[0] = '\0';
        t->depth = 0;
        send3(&home, "ended", key, "137");
        arrange();
        display_sync_due = 1;
        return;
    }
    send3(&home, "ended", key, "0");
}

static void lock(void);
static void latch_lock_due(void);

/* What screen at shows goes home, frozen as it is: the shared display from
 * every screen (they show what they did before it), or the task there from
 * every screen it is on. */
static void go_home(int at)
{
    stay_on_display = 0;
    struct task *t = display_front != NULL ? display_front : at >= 0 && at < nplaces ? places[at].task : NULL;
    if (t == NULL) {
        return;
    }
    if (strcmp(t->key, search_argv[0]) == 0) {
        search_prev = NULL;
    }
    latch_lock_due(); /* the idle time may have run out on this live link, with no input since */
    unplace(t);
    answer_home(t, "back", NULL);
    if (lock_due) {
        lock(); /* due: home only past the lock (lock() clears lock_due) */
    }
    arrange(); /* locked: nothing changes until it unlocks */
    display_sync_due = 1;
}

/* The next (dir 1) or previous (-1) of home and the running tasks not on
 * another screen, in the order of their slots, round, on screen at (where
 * the shared display was, the task under it); the one left is frozen as it
 * is. */
static void do_switch(int at, int dir)
{
    if (at < 0 || at >= nplaces) return;
    struct task *ring[MAX_TASKS + 1], *now = display_front != NULL ? display_front : places[at].task;
    int n = 0, k = 0;
    ring[n++] = NULL; /* home */
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->depth == 0 || (t != now && t != places[at].task && place_of(t) >= 0)) continue;
        if (t == now) k = n;
        ring[n++] = t;
    }
    struct task *to = ring[(k + dir + n) % n];
    if (n < 2 || dir == 0 || to == now) return;
    if (now != NULL && strcmp(now->key, search_argv[0]) == 0) {
        search_prev = NULL;
    }
    if (to != NULL && to->f[0].shared_display) {
        if (to->f[0].display_retained && held_in_front()) return;
        display_front = to;
        stay_on_display = 1; /* as when home opens its view */
    } else if (now != NULL && now == display_front) {
        display_front = NULL;
        places[at].task = to;
    } else {
        for (int i = 0; i < nplaces; i++) {
            if (now != NULL ? places[i].task == now : i == at) places[i].task = to;
        }
    }
    arrange();
    display_sync_due = 1;
}

/* Open global search (/usr/local/bin/search) on the focused framebuffer screen.
 * Opens search as a direct task on focus_place and remembers the replaced task
 * so exiting search returns cleanly to that task (or to home). Ignored if
 * search is already focused. */
static void open_search(void)
{
    if (nplaces <= 0) {
        return;
    }
    struct frame *cur = focused();
    if (cur != NULL && strcmp(cur->name, "search") == 0) {
        return;
    }
    /* If search is already open on another screen, focus that screen instead
     * of migrating it and stranding its previous screen at home. */
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].depth > 0 && strcmp(tasks[i].key, search_argv[0]) == 0) {
            int p = place_of(&tasks[i]);
            if (p >= 0 && p < nplaces) {
                focus_place = p;
                keys_place();
                return;
            }
        }
    }
    if (access(search_argv[0], X_OK) != 0) {
        say("init: %s is not installed", search_argv[0]);
        return;
    }
    int at = focus_place >= 0 && focus_place < nplaces ? focus_place : 0;
    struct task *prev = at < nplaces ? places[at].task : NULL;
    if (do_open(at, search_argv) == 0) {
        if (prev != NULL && strcmp(prev->key, search_argv[0]) != 0) {
            search_prev = prev;
        } else {
            search_prev = NULL;
        }
        display_sync_due = 1;
    }
}

/* The lock screen on top of everything (lock_argv), on every screen: what
 * they showed waits as it would for home, frozen (the shared display only
 * released). Without the lock program there is no locking. */
static void lock_start(void)
{
    lock_start_at = -1;
    lock_shown = 0;
    if (start(&locker, lock_argv) < 0) {
        lock_start_at = now_ms() + 1000;
    }
    arrange();
}

static void write_locked_state(void)
{
#ifdef LOCK_STATE_FILE
    const char *path = LOCK_STATE_FILE;
#else
    if (getpid() != 1) {
        return;
    }
    const char *path = "/run/locachy/locked";
    mkdir("/run/locachy", 0755);
#endif
    if (locked) {
        int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) {
            close(fd);
        }
    } else {
        unlink(path);
    }
}

/* Any lock asked for while locked (the lock key, the lid, sleep, the critical
 * battery) ends an idle lock's grace, as KSldApp::lock does. */
static void lock(void)
{
    if (locked) {
        lock_grace_until = -1;
        return;
    }
    lock_due = 0; /* due or not, the lock is asked for now */
    lock_grace_until = -1;
    if (access(lock_argv[0], X_OK) != 0) {
        say("init: %s is not installed; not locking", lock_argv[0]);
        return;
    }
    restart_asked = 0; /* a restart question goes: the lock's screen shows */
    say("init: locking");
    lock_in_dark = blank_after > 0 && (direct_dark || shared_dark);
    locked = 1;
    write_locked_state();
    apps_sessions_locked(1); /* their input stops, their inhibitors go */
    stay_on_display = 0;
    lock_start();
}

static void idle_power_wake(void)
{
    lock_in_dark = 0;
    if (direct_dark) {
        if (screen_idle_power(1) < 0) display_changed();
        direct_dark = 0;
    }
    if (shared_dark) {
        struct frame *f = display_front ? top(display_front) : NULL;
        if (f && f->screens && f->shared_display) {
            (void)send(f->ctl, "wake-screen", 11, MSG_DONTWAIT | MSG_NOSIGNAL);
        }
        shared_dark = 0;
    }
}

/* One deadline per period of activity, even if an output refuses DPMS. A
 * foreground extended-display session is not idle: leave its output and
 * lease alone, and try only after its existing hold has been released. */
static double idle_blank_at(void)
{
    struct frame *f = focused();
    if (blank_after <= 0 || blank_tried || direct_dark || restart_asked || shutdown_how >= 0 ||
        !f || f->shared_display || !f->screens || (locked && !lock_shown) || held_in_front()) return -1;
    for (int i = 0; i < nplaces; i++) {
        struct frame *shown = showing(i);
        /* Pairing and the decoder's scanout handoff also need a lit output,
         * including the interval before extdisplay reports its live hold. */
        if (shown && strcmp(shown->name, "extdisplay") == 0) return -1;
    }
    return blank_active_at + blank_after * 1e3;
}

static void idle_blank_check(void)
{
    double at = idle_blank_at();
    if (at >= 0 && at <= now_ms()) {
        blank_tried = 1;
        /* Retain ownership of anything not rolled back after a failed off. */
        direct_dark = 1;
        if (screen_idle_power(0) < 0) idle_power_wake();
    }
}

/* The lock exited 0: the screens show what they did before. */
static void unlock(void)
{
    if (!locked) {
        return;
    }
    locked = 0;
    write_locked_state();
    apps_sessions_locked(0); /* sessions ask again: nothing resumes by itself */
    lock_start_at = -1;
    idle_power_wake();
    blank_tried = 0;
    active_at = blank_active_at = now_ms();
    say("init: unlocked");
    arrange();
    display_sync_due = 1;
}

/* Every keyboard, mouse, touchpad, touch screen and pen (pointer_lend's
 * devices), read only to see that there was input: the program on the screen
 * reads copies of its own, and nothing is grabbed. Keep still-live descriptors
 * across unrelated uevents (e.g. a charger change) so unread events stay in
 * their queues; drain and close any descriptor that went away or is not evdev.
 * Returns 1 if a closed descriptor still held unread input. */
static int activity_open(void)
{
    char paths[MAX_ACTIVITY][POINTER_PATH];
    int seen = 0;
    size_t keep = 0;
    if (afd != NULL) {
        for (size_t i = 0; i < nafd; i++) {
            int version;
            if (ioctl(afd[i], EVIOCGVERSION, &version) >= 0) {
                afd[keep++] = afd[i];
                continue;
            }
            char events[64 * sizeof(struct input_event)];
            struct pollfd p = { .fd = afd[i], .events = POLLIN };
            while (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) {
                ssize_t r = read(afd[i], events, sizeof events);
                if (r <= 0) break;
                seen = 1;
            }
            close(afd[i]);
        }
        nafd = keep;
    }
    size_t nfresh = 0;
    int *fresh = pointer_lend(&nfresh, paths, MAX_ACTIVITY);
    if (nfresh > 0 && fresh != NULL) {
        int *merged = realloc(afd, (nafd + nfresh) * sizeof *merged);
        if (merged != NULL) {
            afd = merged;
            for (size_t i = 0; i < nfresh; i++) {
                int have = 0;
                for (size_t k = 0; k < nafd && !have; k++) {
                    have = input_same(afd[k], fresh[i]);
                }
                if (have || nafd >= MAX_ACTIVITY) {
                    close(fresh[i]);
                } else {
                    afd[nafd++] = fresh[i];
                }
            }
        } else {
            for (size_t i = 0; i < nfresh; i++) close(fresh[i]);
        }
    }
    free(fresh);
    if (nafd == 0) {
        free(afd);
        afd = NULL;
    }
    return seen;
}

/* Called after existing module events and dead input descriptors. Only the
 * programs on screens receive updates (the lock included): the keyboard's
 * program its keyboards, each with pointer devices those of its kinds; labwc
 * discovers its own devices. No screen handover, input grab or synthetic key.
 * 1 if input was waiting on the old activity descriptors (activity_open). */
static int input_refresh(void)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH], *to = focused();
    keys_refresh();
    int seen = activity_open();
    /* The shared display's go to its bar (locachy-bar reads the keyboards
     * seat passes on, no others). */
    if (to != NULL && to->screens && keys_sync(to->kbd, &to->nkbd, MAX_KBD)) {
        send_with_locks(to, "keys", to->kbd, to->nkbd);
    }
    int n = frames(all);
    for (int k = 0; k < n; k++) {
        if (all[k]->pointer_kinds) pointer_refresh(all[k], all[k]->pointer_kinds);
    }
    pointer_place();
    return seen;
}

/* When the screen locks for want of input (ms), or -1: never with Auto-lock
 * off or lock_after 0, nor while locked, nor while the shared display has
 * the screens: labwc knows its idleness, and what holds it off (a video
 * playing), and labwc-control asks for the lock. A live link on a screen
 * (held_in_front) holds it off too: run out meanwhile, the lock is due
 * (lock_due) and comes at once when no screen shows the link any more (the
 * cable out, the program gone, home), whatever input came since. */
static double idle_lock_at(void)
{
    if (!auto_lock || lock_after <= 0 || locked || display_front != NULL) {
        return -1;
    }
    if (lock_due) {
        return held_in_front() ? -1 : 0;
    }
    return active_at + lock_after * 1e3;
}

/* The idle time ran out while a live link held a screen: from now on the
 * lock is due, whatever input comes (lock_due). Called before input may move
 * active_at, and before home leaves the session's screen: input and the home
 * key can come in one poll pass, in either order. */
static void latch_lock_due(void)
{
    if (auto_lock && !lock_due && lock_after > 0 && !locked && display_front == NULL && held_in_front() &&
        active_at + lock_after * 1e3 <= now_ms()) {
        lock_due = 1;
    }
}

/* An idle lock, with its grace (KDE's LockGrace: KSldApp's idle timeout
 * locks with EstablishLock::Delayed and starts m_graceTimer). Only the idle
 * timeout has one: the lock key, the lid, sleep and the critical battery
 * lock at once (EstablishLock::Immediate). */
static void idle_lock(void)
{
    lock();
    if (locked && lock_grace > 0) {
        lock_grace_until = now_ms() + lock_grace * 1e3;
    }
}

/* Input within an idle lock's grace (KSldApp::userActivity, then unlock()
 * while isGraceTime()): unlocked without the password, the lock program
 * ended. 1 if it unlocked. */
static int grace_unlock(void)
{
    if (!locked || lock_grace_until < 0 || now_ms() >= lock_grace_until) {
        lock_grace_until = -1;
        return 0;
    }
    say("init: input within the lock's %d s grace: unlocked without the password", lock_grace);
    lock_grace_until = -1;
    if (locker.pid > 0) {
        frame_kill(&locker);
        kill(locker.pid, SIGKILL);
        if (!locker.reaped) {
            waitpid(locker.pid, NULL, 0);
        }
        frame_wait(&locker, 200);
        frame_drop(&locker);
        locker.pid = 0;
    }
    unlock();
    return 1;
}

/* Drain queued evdev packets from activity descriptors without blocking.
 * Returns 1 if any event was read. */
static int activity_drain(void)
{
    int saw = 0;
    char events[64 * sizeof(struct input_event)];
    for (size_t i = 0; i < nafd; i++) {
        for (;;) {
            ssize_t r = read(afd[i], events, sizeof events);
            if (r > 0) {
                saw = 1;
            } else {
                break;
            }
        }
    }
    return saw;
}

/* Arm a short cooldown on afd[] after direct-screen activity so high-rate mice
 * and touchpads do not wake process 1 at 125-1000 Hz while still resetting the
 * idle timer promptly. Never disarms while blanked or in lock grace. */
static void activity_cooldown(void)
{
    if (direct_dark || shared_dark || (locked && lock_grace_until >= 0) || (!locked && display_front != NULL)) {
        afd_rearm_at = -1;
        return;
    }
    double now = now_ms();
    double next_idle = -1;
    double il = idle_lock_at(), ib = idle_blank_at();
    if (il >= 0 && (next_idle < 0 || il < next_idle)) next_idle = il;
    if (ib >= 0 && (next_idle < 0 || ib < next_idle)) next_idle = ib;
    if (next_idle > now + 2500) {
        double target = next_idle - 2000;
        if (target > now + 5000) target = now + 5000;
        afd_rearm_at = target;
        afd_state = AFD_COOLDOWN;
    } else {
        afd_rearm_at = -1;
    }
}

/* An input came: the idle time starts again, after a due lock is latched;
 * within an idle lock's grace, it unlocks. */
static void input_seen(void)
{
    latch_lock_due();
    grace_unlock();
    idle_power_wake();
    blank_tried = 0;
    active_at = blank_active_at = now_ms();
    activity_cooldown();
}

/* The main loop once idle_lock_at has come: the lock, or with a live link
 * on a screen, lock_due. 1 if the lock was asked for. */
static int idle_lock_check(void)
{
    latch_lock_due();
    double at = idle_lock_at();
    if (at < 0 || at > now_ms()) {
        return 0;
    }
    if (held_in_front()) {
        say("init: no input for %d s: locking once the live link no longer holds the screen", lock_after);
        lock_due = 1;
        return 0;
    }
    if (lock_due) {
        /* Run out long ago, on the link: no grace, as the input since did not count either. */
        say("init: the live link no longer holds the screen: locking");
        active_at = now_ms();
        lock();
        return 1;
    }
    say("init: no input for %d s: locking", lock_after);
    active_at = now_ms(); /* without the lock program: not again at once */
    idle_lock();
    return 1;
}

/* End only the shared compositor's infrastructure, never an app cgroup or
 * a direct task underneath it. Give back its screens before ending it. */
static void stop_display(struct task *t)
{
    struct frame *f = &t->f[0];
    if (display_front == t) go_home(-1);
    desktop_forget(f);
    reclaim_cancel(f);
    if (f->frozen) {
        thaw(f);
    }
    frame_kill(f);
    frame_wait(f, 300);
    if (!f->reaped && f->pid > 0) {
        waitpid(f->pid, NULL, WNOHANG);
    }
    frame_drop(f);
    f->pid = 0;
    t->depth = 0;
    desktop_unlink_sockets();
}

/* Explicit retention changes only the seat lifetime, not its place in the
 * task ring. In particular, never move a pinned background desktop forward. */
static int sync_display(int apps_changed)
{
    int state = apps_display_state();
    struct task *t = shared_display_task();

    if (t && t->f[0].display_retained) {
        struct frame *f = &t->f[0];
        desktop_refresh(f, state, apps_changed);
        if (f->display_retained) return 0;
    }
    if (state == APPS_DISPLAY_ACTIVE) {
        if (t == NULL) {
            int all_home = display_front == NULL && !locked;
            for (int i = 0; i < nplaces; i++) all_home &= places[i].task == NULL;
            if (access(desktop_argv[1], X_OK) == 0 && all_home) {
                do_open(-1, desktop_argv);
                return 1;
            }
        } else if (t->f[0].frozen) {
            thaw(&t->f[0]);
            return 1;
        }
        return 0;
    }
    if (t == NULL) return 0;
    if (state == APPS_DISPLAY_FROZEN) {
        int did = display_front == t;
        if (did) go_home(-1);
        struct frame *f = &t->f[0];
        if (!f->frozen && !f->screens) {
            freeze(f);
            reclaim_start(f);
            did = 1;
        }
        return did;
    }
    say("init: stopping shared display (all containers closed)");
    stop_display(t);
    return 1;
}

static int desktop_watch_refresh(struct frame *f)
{
    int changed = apps_display_watch_drain(desktop_watch);
    if (changed < 0) {
        say("init: lost application cgroup watch: %s", strerror(errno));
        desktop_wait_hide(f);
        desktop_forget(f);
        display_sync_due = 1;
    }
    return changed;
}

static void desktop_close(struct frame *f, const char *generation)
{
    if (!desktop_current(f) || !f->desktop_wait) return;
    char expected[21];
    desktop_number(expected, f->desktop_wait);
    if (strcmp(generation, expected) != 0) return;

    /* Re-read the registry, including a direct launch that raced the click.
     * A cgroup notification can also mean the old panel saw an empty state
     * which has since been busy and then empty again. */
    int changed = desktop_watch_refresh(f);
    if (changed < 0) return;
    apps_tick();
    int state = apps_display_state();
    if (changed || state != APPS_DISPLAY_STOPPED) {
        desktop_refresh(f, state, changed);
        return;
    }
    say("init: closing empty shared desktop");
    stop_display(display_front);
}

static void tell_tasks(void)
{
    char lines[MAX_TASKS][256];
    const char *fields[MAX_TASKS + 2] = { "tasks" };
    int n = 1;

    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->depth == 0) {
            continue;
        }
        size_t len = (size_t)snprintf(lines[i], sizeof lines[i], "%s:", t->key);
        for (int d = 0; d < t->depth && len < sizeof lines[i]; d++) {
            len += (size_t)snprintf(lines[i] + len, sizeof lines[i] - len, "%s%s", d ? " > " : " ",
                                    t->f[d].name);
        }
        if (len < sizeof lines[i]) {
            snprintf(lines[i] + len, sizeof lines[i] - len, "; %.1f MiB in swap",
                     cg_mib(&t->f[t->depth - 1], "memory.swap.current"));
        }
        fields[n++] = lines[i];
    }
    fields[n] = NULL;
    control_send_fields(home.ctl, fields);
}

/* f has exited (its control socket closed). */
static void gone(struct frame *f)
{
    int status = 0;
    int retained = f->display_retained;

    desktop_forget(f);
    reclaim_cancel(f);
    if (f->frozen) {
        thaw(f); /* a frozen process cannot finish exiting */
    }
    int known = 1;
    if (f->reaped) {
        status = f->status;
    } else if (waitpid(f->pid, &status, 0) != f->pid) {
        known = 0; /* reaped where its status was not kept: never read as 0 (for the lock, unlocked) */
    }
    status = !known ? 255 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    say("init: %s (pid %d) exited with status %d", f->name, (int)f->pid, status);
    frame_kill(f);
    frame_wait(f, 200);
    if (retained) desktop_unlink_sockets();
    frame_drop(f);
    char name[32];
    snprintf(name, sizeof name, "%s", f->name);
    int was_lid_stopping = f->stop_deadline > 0;
    f->holding = 0;
    f->caps_owned = 0;
    f->stop_deadline = 0;
    f->stop_killed = 0;
    f->pid = 0;
    update_caps_owner();
    if (was_lid_stopping && lid_check_at >= 0) {
        lid_check_at = now_ms();
    }

    if (f == &locker) {
        if (status == 0) {
            unlock();
        } else if (locked) {
            say("init: the lock ended (status %d); starting it again", status);
            lock_start_at = now_ms() + 500;
        }
        return;
    }
    if (f == &home) {
        say("init: starting home again");
        home_waits[0] = '\0';
        if (start(&home, home_argv) == 0) {
            arrange();
        }
        return;
    }
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->depth == 0 || f < t->f || f >= t->f + MAX_DEPTH) {
            continue;
        }
        if (f != &t->f[t->depth - 1]) {
            say("init: %s left the middle of task %s", name, t->key);
            return;
        }
        t->depth--;
        char code[12];
        snprintf(code, sizeof code, "%d", status);
        if (t->depth > 0) {
            arrange(); /* the one below has its screens again, if the task is on any */
            send3(top(t), "returned", name, code);
        } else {
            int was_search = strcmp(t->key, search_argv[0]) == 0;
            int restore_at = was_search ? place_of(t) : -1;
            if (search_prev == t) {
                search_prev = NULL;
            }
            unplace(t);
            /* Restore the displaced task only when search was cancelled (status 0).
             * A non-zero exit (status 2 = launched a result) leaves home / the
             * opened target in front instead of burying home behind search_prev. */
            if (was_search && status == 0 && restore_at >= 0 && restore_at < nplaces &&
                search_prev != NULL && search_prev->depth > 0 &&
                !search_prev->f[0].shared_display && place_of(search_prev) < 0) {
                places[restore_at].task = search_prev;
                focus_place = restore_at;
            }
            if (was_search) {
                search_prev = NULL;
            }
            answer_home(t, "ended", code);
            arrange();
            display_sync_due = 1;
        }
        return;
    }
}

/* Wait up to ms for every child to end, taking whatever ends. */
static void reap_all(int ms)
{
    for (int i = 0; i < ms / 50; i++) {
        pid_t pid;
        while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {
        }
        if (pid < 0) {
            return; /* none left */
        }
        usleep(50000);
    }
}

/* Power off or reboot (how: RB_POWER_OFF, RB_AUTOBOOT) cleanly: everything
 * else is asked to end (SIGTERM), and killed 2 s later (SIGKILL reaches
 * frozen programs too); the ESP is unmounted, the log saved and the root made
 * read-only, so neither needs repairing at the next boot. */
#ifndef SWAP_FLAG_DISCARD_ONCE
#define SWAP_FLAG_DISCARD_ONCE 0x20000 /* as util-linux has it: the whole area, at swapon */
#endif
/* What the swap held dropped from the disk, a hibernation image the machine
 * came back from included (the kernel only puts the swap's signature back):
 * swapon's discard of everything but the header, as at boot. The swap opens
 * with the TPM and nothing typed, so nothing of a past session stays in it.
 * Nothing on a disk without discards. */
static void wipe_swap(void)
{
    if (!swap_dev[0]) return;
    if (swapoff(swap_dev) < 0) {
        say("init: swapoff %s: %s", swap_dev, strerror(errno));
        return;
    }
    if (swapon(swap_dev, SWAP_FLAG_DISCARD | SWAP_FLAG_DISCARD_ONCE) < 0) {
        say("init: swapon %s to discard it: %s", swap_dev, strerror(errno));
        return;
    }
    swapoff(swap_dev);
    say("init: %s: its content discarded", swap_dev);
}

/* Mount secondary storage volumes from /etc/locachy/volumes.json after drivers
 * load (non-fatal: a missing secondary disk must never block boot), and unmount
 * / close their LUKS mappers cleanly with a bounded wait at shutdown. The
 * mount's wait is not bounded (as before): a mount halfway is left to finish. */
#define STORAGE_TOOL "/usr/local/bin/locachy-storage"
static void storage_all(int mount)
{
    char *const argv[] = { "locachy-storage", mount ? "mount-all" : "umount-all", NULL };
    if (access("/etc/locachy/volumes.json", R_OK) != 0 || access(STORAGE_TOOL, X_OK) != 0) {
        return;
    }
    double t0 = uptime();
    if (mount) {
        say("init: mounting storage volumes at %.3f s", t0);
    }
    /* umount-all: its output where process 1's goes, at most 5 s */
    int st = run(STORAGE_TOOL, argv, mount ? SPAWN_LOG : 0, NULL, mount ? 0 : 5000);
    if (st != 0) {
        say("init: locachy-storage %s exited with status %d%s", argv[1], st, mount ? " (continuing boot)" : "");
    }
    if (mount) {
        say("init: storage volumes checked at %.3f s (%.0f ms)", uptime(), (uptime() - t0) * 1000);
    }
}

static void shutdown_hooks(void);

static void shut_down(int how)
{
    say(how == RB_POWER_OFF ? "init: power off" : "init: reboot");
    shutdown_hooks();
    kill(-1, SIGTERM);
    reap_all(2000);
    kill(-1, SIGKILL);
    reap_all(2000);
    storage_all(0);
    wipe_swap();
    if (esp_dev[0] && umount("/efi") < 0) {
        say("init: umount /efi: %s", strerror(errno));
    }
    save_log();
    sync();
    if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL) < 0) {
        say("init: cannot make / read-only: %s", strerror(errno));
    }
    reboot(how);
}

/*
 * A system job (locachy-jobs, tools/JOBS.md) runs in a cgroup of its own,
 * JOBS_CGROUP/job-ID, one at a time; the service starts the next queued one
 * as soon as one ends. Ended midway, pacman or a firmware write leaves the
 * system half changed, so a power off or reboot asked for while one runs
 * waits for it: nothing gets the screens (showing), process 1's own and the
 * log say which job and how to go ahead, and each job's cgroup.events is
 * watched (inotify: the kernel marks it modified when "populated" changes),
 * the folder too, for the next one. Once none has run for JOBS_QUIET_MS (the
 * next queued one would have started), the shutdown goes on. Process 1 looks
 * at nothing else of the jobs: the queue is the service's, which runs on
 * meanwhile, as everything else does; the state file only names the kind.
 *
 * It goes ahead at once (force) on poweroff --force and reboot --force
 * (link/poweroff, link/reboot: systemd's signals for an immediate power off
 * and reboot, SIGRTMIN+14 and +15, by number: glibc's SIGRTMIN, which kill(1)
 * counts from, is 34, process 1's musl's 35), and when a person asks again
 * while it waits (person_asked). What programs ask for (home, poweroff and
 * reboot without --force, the critical battery) waits; asked again, the last
 * request says which of the two it is. Only the critical battery's waits for
 * a time (battery_power_off).
 */
#define SIG_POWEROFF_NOW 48
#define SIG_REBOOT_NOW 49
#define JOBS_QUIET_MS 1000
#define AGAIN_MS 1000            /* asking again: a new press, not the last one held or seen twice */
#define BATTERY_JOB_WAIT_MS 60000
static double shutdown_by = -1;  /* ms: it goes ahead then, a job or not; -1: never */
static double jobs_quiet_at = -1; /* ms: no job has run since before then; -1: one runs */
static int jobs_watch = -1;      /* inotify, while it waits; -1: none (then looked at once a second) */
static int shutdown_shown;       /* the screens are process 1's */
static int shown_job = -1;       /* the job its screen names (0: none runs) */
static double asked_at = -1;     /* ms: the last Ctrl+Alt+Del or power button */

/* The system jobs that run: the job-ID cgroups with processes ("populated
 * 1"); how many, the lowest ID into *id. While a shutdown waits, each one's
 * cgroup.events is watched first. */
static int jobs_running(int *id)
{
    DIR *d = opendir(JOBS_CGROUP);
    struct dirent *e;
    int n = 0, k, len;

    *id = 0;
    while (d != NULL && (e = readdir(d)) != NULL) {
        char path[sizeof JOBS_CGROUP + 288]; /* a name (NAME_MAX), /cgroup.events */
        if (sscanf(e->d_name, "job-%d%n", &k, &len) != 1 || k <= 0 || e->d_name[len] != '\0') {
            continue;
        }
        snprintf(path, sizeof path, "%s/%s/cgroup.events", JOBS_CGROUP, e->d_name);
        if (jobs_watch >= 0) {
            inotify_add_watch(jobs_watch, path, IN_MODIFY);
        }
        if (cgroup_populated(path) > 0) {
            n++;
            if (*id == 0 || k < *id) *id = k;
        }
    }
    if (d != NULL) {
        closedir(d);
    }
    return n;
}

/* The kind of job id, for people: the first line of its state file
 * (kind=, as locachy-jobs writes it); "" if unreadable. */
static void job_kind(int id, char *out, size_t size)
{
    char path[sizeof JOBS_DIR + 24], line[64];

    out[0] = '\0';
    snprintf(path, sizeof path, "%s/%d.state", JOBS_DIR, id);
    FILE *f = fopen(path, "re");
    if (f != NULL && fgets(line, sizeof line, f) != NULL && strncmp(line, "kind=", 5) == 0) {
        snprintf(out, size, "%.*s", (int)strspn(line + 5, "abcdefghijklmnopqrstuvwxyz0123456789-"), line + 5);
    }
    if (f != NULL) {
        fclose(f);
    }
}

/* What it waits for (id; 0: none runs now), on process 1's own screen and in
 * the log. In English: process 1 draws with Terminus alone, which has no CJK
 * (its boot passphrase prompt too). */
static void shutdown_show(int id)
{
    char kind[32] = "", head[160], job[96];
    const char *going = shutdown_how == RB_POWER_OFF ? "powering off" : "rebooting";

    shown_job = id;
    if (id > 0) {
        job_kind(id, kind, sizeof kind);
    }
    if (shutdown_by >= 0) {
        snprintf(head, sizeof head, "LOCachy: battery critical: %s once the system job ends, in %.0f s at most.",
                 going, (shutdown_by - now_ms()) / 1e3);
    } else {
        snprintf(head, sizeof head, "LOCachy: %s once the system job ends.", going);
    }
    if (id > 0) {
        char bound[48] = "";
        if (shutdown_by >= 0) {
            snprintf(bound, sizeof bound, " (critical battery: %.0f s at most)", (shutdown_by - now_ms()) / 1e3);
        }
        snprintf(job, sizeof job, "System job %d runs%s%s.", id, kind[0] ? ": " : "", kind);
        say("init: %s: waiting for system job %d (%s) to end%s; to go ahead now, cutting it: Ctrl+Alt+Del "
            "(reboot), poweroff --force, reboot --force", going, id, kind[0] ? kind : "kind unknown", bound);
    } else {
        snprintf(job, sizeof job, "No system job runs now: %s.", going);
        say("init: %s: no system job runs; going on in %d ms unless the next one starts", going, JOBS_QUIET_MS);
    }
    const struct page page = { { head, job, "Ending it midway can leave packages, the boot image or firmware half written.",
                                 "To go ahead now anyway: Ctrl+Alt+Del reboots; as root, poweroff --force or reboot --force." },
                               -1 };
    each_screen(page_draw, &page);
}

/* The system jobs' drain (locachy-jobs, JOBS_CONTROL): asked when a power off
 * or reboot starts to wait, so that nothing new is accepted, and answered
 * "drained EPOCH" once no job is accepted, queued or running. Without the
 * service (or a connection it does not take) nothing can start: drained at
 * once, and the cgroups of jobs that run are still watched (jobs_running). */
static int drain_fd = -1;
static unsigned long long drain_epoch;
static int drained;

static void drain_begin(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    char text[64];
    int fd, n, path;

    if (drain_fd >= 0 || drained) {
        return;
    }
    drain_epoch = (unsigned long long)now_ms() + 1;
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    /* A socket path that does not fit is a service that cannot be reached. */
    path = snprintf(a.sun_path, sizeof a.sun_path, "%s/control", JOBS_DIR);
    n = snprintf(text, sizeof text, "drain%c%llu", 0, drain_epoch); /* fields NUL separated */
    if (fd >= 0 && path > 0 && path < (int)sizeof a.sun_path && n > 0 && n < (int)sizeof text &&
        connect(fd, (struct sockaddr *)&a, sizeof a) == 0 && send(fd, text, (size_t)n, MSG_NOSIGNAL) == n) {
        drain_fd = fd;
        say("init: the system jobs are asked to drain (epoch %llu)", drain_epoch);
        return;
    }
    if (fd >= 0) {
        close(fd);
    }
    drained = 1;
}

/* The service's answer, read without waiting. Its end counts as drained too:
 * it has gone, and what it accepted cannot start without it. */
static void drain_look(void)
{
    char text[64];
    ssize_t n;

    if (drain_fd < 0) {
        return;
    }
    n = recv(drain_fd, text, sizeof text - 1, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
        return;
    }
    close(drain_fd);
    drain_fd = -1;
    if (n > 8) {
        text[n] = '\0';
        if (strncmp(text, "drained", 7) == 0 && strtoull(text + 8, NULL, 10) == drain_epoch) {
            say("init: the system jobs have drained");
        }
    }
    drained = 1;
}

static void shutdown_go(int how)
{
    if (jobs_watch >= 0) {
        close(jobs_watch);
        jobs_watch = -1;
    }
    if (drain_fd >= 0) {
        close(drain_fd);
        drain_fd = -1;
    }
    drained = 0;
    shutdown_how = -1;
    shutdown_at = shutdown_by = jobs_quiet_at = -1;
    shutdown_shown = 0;
    shut_down(how);
}

/* Power off or reboot (how) once no system job runs; force: at once.
 * bound_ms >= 0: a job gets that long at most (the critical battery). */
static void shutdown_request(int how, int force, int bound_ms)
{
    const char *what = how == RB_POWER_OFF ? "power off" : "reboot";
    char kind[32];
    int id, n = jobs_running(&id);

    restart_asked = 0; /* a restart question goes: this answers for the machine (the battery, poweroff) */
    if (!force && shutdown_how < 0) {
        drain_begin(); /* from here nothing new is taken; drained says when none is left */
    }
    if (force || (shutdown_how < 0 && n == 0 && drained)) {
        if (n > 0) {
            job_kind(id, kind, sizeof kind);
            say("init: %s now, without waiting: system job %d (%s) is cut", what, id, kind[0] ? kind : "kind unknown");
        }
        shutdown_go(how);
        return;
    }
    if (shutdown_how < 0) {
        jobs_watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (jobs_watch < 0 || inotify_add_watch(jobs_watch, JOBS_CGROUP, IN_CREATE | IN_DELETE | IN_ONLYDIR) < 0) {
            say("init: cannot watch %s: %s; looking at it once a second", JOBS_CGROUP, strerror(errno));
            if (jobs_watch >= 0) {
                close(jobs_watch);
                jobs_watch = -1;
            }
        }
        shutdown_shown = 0;
        jobs_quiet_at = -1;
        shutdown_by = -1;
    } else {
        say("init: %s asked for, once no system job runs", what);
    }
    if (how != shutdown_how || (bound_ms >= 0 && (shutdown_by < 0 || now_ms() + bound_ms < shutdown_by))) {
        shown_job = -1; /* said again */
    }
    shutdown_how = how;
    if (bound_ms >= 0 && (shutdown_by < 0 || now_ms() + bound_ms < shutdown_by)) {
        shutdown_by = now_ms() + bound_ms;
    }
    shutdown_at = now_ms(); /* shutdown_look at once */
}

/* While a shutdown waits: at once (the screens become process 1's), when a
 * job's cgroup or their folder changed (jobs_watch), at shutdown_at (the
 * quiet time's end, the bound; without the watch, once a second). */
static void shutdown_look(void)
{
    char events[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    int id;

    while (jobs_watch >= 0 && read(jobs_watch, events, sizeof events) > 0) {
    }
    drain_look();
    if (!shutdown_shown) {
        shutdown_shown = 1;
        arrange(); /* nothing gets the screens: they show process 1's */
    }
    int n = jobs_running(&id);
    double now = now_ms();
    if (n > 0) {
        jobs_quiet_at = -1;
    } else if (jobs_quiet_at < 0) {
        jobs_quiet_at = now + JOBS_QUIET_MS;
    }
    if (n > 0 && shutdown_by >= 0 && now >= shutdown_by) {
        char kind[32];
        job_kind(id, kind, sizeof kind);
        say("init: POWER: the critical battery's power off waited %d s; system job %d (%s) still runs and is cut: "
            "it can be left half done", BATTERY_JOB_WAIT_MS / 1000, id, kind[0] ? kind : "kind unknown");
        shutdown_go(shutdown_how);
        return;
    }
    int bound_passed = shutdown_by >= 0 && now >= shutdown_by;
    if (n == 0 && (drained || bound_passed) && (now >= jobs_quiet_at || bound_passed)) {
        shutdown_go(shutdown_how);
        return;
    }
    if ((n > 0 ? id : 0) != shown_job) {
        shutdown_show(n > 0 ? id : 0);
    }
    shutdown_at = n == 0 ? jobs_quiet_at : jobs_watch < 0 ? now + 1000 : -1;
    if (shutdown_by >= 0 && (shutdown_at < 0 || shutdown_by < shutdown_at)) {
        shutdown_at = shutdown_by;
    }
}

/* Ctrl+Alt+Del with nothing going down asks first (KEYBOARDS.md): a question
 * on process 1's own screen, the programs' screens taken as while a shutdown
 * waits (showing). What it would wait for is said. */
static void restart_show(void)
{
    char job[128] = "No system job runs.", kind[32] = "";
    int id;

    if (jobs_running(&id) > 0) {
        job_kind(id, kind, sizeof kind);
        snprintf(job, sizeof job, "System job %d runs%s%s: the restart waits for it to end.", id,
                 kind[0] ? ": " : "", kind);
    }
    const struct page page = { { "LOCachy: restart the computer now?", job, "Y: restart        N or Esc: stay" }, -1 };
    each_screen(page_draw, &page);
}

/* A key while it asks: y restarts (the usual wait for system jobs), n or
 * Esc gives the screens back as they were; any other key waits. */
static void restart_key(int key)
{
    if (!restart_asked) {
        return;
    }
    if (key == 'y' || key == 'Y') {
        say("init: restart: yes");
        shutdown_request(RB_AUTOBOOT, 0, -1);
    } else if (key == 'n' || key == 'N' || key == 27) {
        restart_asked = 0;
        say("init: restart: no, staying");
        arrange();
    }
}

/* Ctrl+Alt+Del (how: RB_AUTOBOOT) or the power button (RB_POWER_OFF): a
 * person asks. Ctrl+Alt+Del with nothing going down asks first (not while
 * locked, as its key is not acted on there; asked already, nothing more).
 * While a shutdown waits that is asking again: it goes ahead at once, as its
 * screen says. Within AGAIN_MS of the last one it is that press still
 * (Delete repeats while held) or seen on another device: nothing. */
static void person_asked(int how)
{
    double last = asked_at;

    asked_at = now_ms();
    if (last >= 0 && asked_at - last < AGAIN_MS) {
        return;
    }
    if (how == RB_AUTOBOOT && shutdown_how < 0) {
        if (locked || restart_asked) {
            return;
        }
        say("init: Ctrl+Alt+Del: asking whether to restart");
        restart_asked = 1;
        arrange(); /* nothing gets the screens: they show the question */
        restart_show();
        return;
    }
    say(how == RB_AUTOBOOT ? "init: Ctrl+Alt+Del" : "init: power button");
    shutdown_request(how, shutdown_how >= 0, -1);
}

/* Process 1 also reads the lent keyboards. While a foreground session
 * holds them for remote input, observe activity but do not dispatch local
 * actions. The separate power/lid devices still follow their own path. */
static void keyboard_action(int key)
{
    /* The compositor consumes its own global keybinds before notifying
     * us; acting on this observer would race delivery. */
    int shared = display_front != NULL;
    int held = frame_holding(focused());
    if (restart_asked) {
        restart_key(key);
    } else if (!held) {
        if (key == K_HOME && !locked && !shared) {
            go_home(focus_place);
        } else if (key == K_ACT_SEARCH && !locked && !shared) {
            open_search();
        } else if (key == K_ACT_LOCK && !shared) {
            lock();
        } else if (!locked && ctrl_alt_del(key)) {
            person_asked(RB_AUTOBOOT);
        }
    }
    if (key != 0 && (key != K_ACT_LOCK || held) && !restart_asked) {
        input_seen();
    }
}

static void power_off(void)
{
    shutdown_request(RB_POWER_OFF, 0, -1);
}

static void restart(void)
{
    shutdown_request(RB_AUTOBOOT, 0, -1);
}

/* The critical battery's power off where it cannot hibernate: a system job
 * that runs gets BATTERY_JOB_WAIT_MS to end, then the machine powers off all
 * the same, saying so. Cut at once, pacman or a firmware write is left half
 * done for certain; waited for without end, the battery would end it too,
 * with the root still writable. */
static void battery_power_off(void)
{
    shutdown_request(RB_POWER_OFF, 0, BATTERY_JOB_WAIT_MS);
}

/* Whether token is one of list's words (separated by blanks or commas; a
 * word in [brackets], as sysfs marks the one in use, counts as the word). */
static int token_in_list(const char *list, const char *token)
{
    size_t tlen = strlen(token);
    if (tlen == 0) {
        return 0;
    }
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r') {
            p++;
        }
        const char *start = p;
        while (*p && *p != ' ' && *p != ',' && *p != '\t' && *p != '\n' && *p != '\r') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len >= 2 && start[0] == '[' && start[len - 1] == ']') {
            start++;
            len -= 2;
        }
        if (len == tlen && memcmp(start, token, tlen) == 0) {
            return 1;
        }
    }
    return 0;
}

struct settings_read {
    struct service *services;
    size_t count;
    int hibernate_after, login_skip, auto_lock, lock_high, lock_after, lock_grace, failed;
    int auto_blank, blank_minutes, lid_holdoff, battery_critical, zram;
    char mem_sleep[8];
    char power_profile[16];
};

/* One setting of rc.conf (base.h) for process 1; the other settings belong
 * to the programs that read them (as in BSD's rc.conf):
 *   hibernate_after="SECONDS"   asleep with the lid closed, then hibernate
 *                               (default 30), on mains power as on battery
 *   lid_holdoff="SECONDS"       for that long after boot and after each
 *                               sleep the lid only locks; then whether it is
 *                               closed counts, once (default 30, logind's
 *                               HoldoffTimeoutSec: screens and docks that
 *                               appear late are seen; 0: at once)
 *   battery_critical="PERCENT"  on battery at or below it: hibernate, or
 *                               power off without a resume device, 20 s
 *                               after the warning (default 5; 0: never); a
 *                               system job that runs gets 60 s more to end
 *   mem_sleep="deep"            how the machine suspends: "deep" (S3),
 *                               "s2idle" or "shallow"; unset, the kernel's
 *                               choice (a machine profile sets it)
 *   login_skip="1"              not locked at boot (key_lock and auto-lock)
 *   auto_lock="0"               no automatic lock (lid, sleep, hibernate, idle)
 *   lock_after="MINUTES"        locked after that long without input
 *                               (default 10; 0: never)
 *   lock_grace="SECONDS"        after an idle lock, input this soon unlocks
 *                               without the password (0..900, default 5;
 *                               0: at once; always 0 with lock_mode="high")
 *   auto_blank="1"              turn off idle displays (default: off)
 *   blank_after="MINUTES"       display-off delay (1..60, default 5)
 *   service_NAME="COMMAND"      a service (shell command line) */
#define SR(field) offsetof(struct settings_read, field)
static const struct setting_key {
    const char *name;
    size_t offset;          /* the int (or, with size, the string) in struct settings_read */
    const char *word;       /* a switch: 1 when the value is word (with negate: when it is not) */
    int negate;
    const char *choices;    /* one of these; empty: dflt; another: said, then left out (a
                             * string of size bytes) or dflt (a number, size 0) */
    const char *dflt;
    size_t size;
    int digits, min, max, scale, fallback; /* a number: digits only (5 at most) if digits,
                                            * min..max, times scale; else fallback, or left as
                                            * it was when fallback < 0 */
} setting_keys[] = {
    { "hibernate_after", SR(hibernate_after), .min = 1, .max = INT_MAX, .fallback = -1 },
    { "lid_holdoff", SR(lid_holdoff), .digits = 1, .max = INT_MAX, .fallback = -1 },
    { "battery_critical", SR(battery_critical), .digits = 1, .max = 50, .fallback = -1 },
    { "lock_after", SR(lock_after), .min = 1, .max = INT_MAX, .scale = 60, .fallback = 0 },
    { "lock_grace", SR(lock_grace), .digits = 1, .max = 900, .fallback = 5 },
    { "blank_after", SR(blank_minutes), .digits = 1, .min = 1, .max = 60, .fallback = 5 },
    { "login_skip", SR(login_skip), .word = "1" },
    { "auto_lock", SR(auto_lock), .word = "0", .negate = 1 },
    { "lock_mode", SR(lock_high), .word = "high" },
    { "auto_blank", SR(auto_blank), .word = "1" },
    /* mem_sleep "": rc.conf takes a profile's back */
    { "mem_sleep", SR(mem_sleep), .choices = "deep, s2idle, shallow", .dflt = "",
      .size = sizeof ((struct settings_read *)0)->mem_sleep },
    { "power_profile", SR(power_profile), .choices = "auto, power, balanced, performance", .dflt = "auto",
      .size = sizeof ((struct settings_read *)0)->power_profile },
    { "zram", SR(zram), .choices = "0, 1", .dflt = "1" },
};

static void setting(const char *name, const char *value, void *arg)
{
    struct settings_read *next = arg;
    int number = value[0] && strspn(value, "0123456789") == strlen(value) && strlen(value) < 6;
    const struct setting_key *k = setting_keys;
    while (k < setting_keys + sizeof setting_keys / sizeof *setting_keys && strcmp(name, k->name) != 0) {
        k++;
    }
    if (k < setting_keys + sizeof setting_keys / sizeof *setting_keys) {
        char *field = (char *)next + k->offset;
        int v = atoi(value);
        if (k->word) {
            *(int *)field = (strcmp(value, k->word) == 0) != k->negate;
        } else if (!k->choices) {
            if ((!k->digits || number) && v >= k->min && v <= k->max) {
                *(int *)field = k->scale ? v * k->scale : v;
            } else if (k->fallback >= 0) {
                *(int *)field = k->fallback;
            }
        } else {
            const char *choice = value[0] ? value : k->dflt;
            if (value[0] && !token_in_list(k->choices, value)) {
                say("init: rc.conf: %s \"%s\" is none of %s; %s%s", name, value, k->choices,
                    k->size ? "left out" : "defaulting to ", k->size ? "" : k->dflt);
                if (k->size) return;
                choice = k->dflt;
            }
            if (k->size) {
                snprintf(field, k->size, "%s", choice);
            } else {
                *(int *)field = atoi(choice);
            }
        }
    } else if (strncmp(name, "service_", 8) == 0 && !next->failed) {
        if (strlen(value) >= sizeof services[0].command) {
            say("init: rc.conf: %s is too long; left out", name);
            return;
        }
        for (size_t i = 0; i < next->count; i++) {
            if (strcmp(next->services[i].command, value) == 0) {
                return;
            }
        }
        struct service *p = next->count >= SIZE_MAX / sizeof *p ? NULL :
                            realloc(next->services, (next->count + 1) * sizeof *p);
        if (p == NULL) {
            next->failed = 1;
            return;
        }
        next->services = p;
        struct service *s = &p[next->count++];
        memset(s, 0, sizeof *s);
        snprintf(s->command, sizeof s->command, "%s", value);
    }
}

static void apply_hostname(void)
{
    char name[65] = "locachy", raw[128];
    FILE *f = fopen("/etc/hostname", "re");
    if (f) {
        while (fgets(raw, sizeof raw, f)) {
            char *hash = strchr(raw, '#');
            if (hash) *hash = '\0';
            char *s = raw + strspn(raw, " \t\r\n");
            size_t len = strcspn(s, " \t\r\n");
            if (len > 0 && len < sizeof name) {
                int ok = isalnum((unsigned char)s[0]) && isalnum((unsigned char)s[len - 1]);
                for (size_t i = 0; i < len && ok; i++) {
                    unsigned char c = (unsigned char)s[i];
                    ok = isalnum(c) || c == '-' || c == '.';
                }
                if (ok) {
                    memcpy(name, s, len);
                    name[len] = '\0';
                }
                break;
            }
        }
        fclose(f);
    }
    if (sethostname(name, strlen(name)) < 0) {
        say("init: sethostname %s: %s", name, strerror(errno));
    }
}

/* Whether a service's process tree still has a process (a zombie included):
 * the group its session is, which kill(-tree) reaches. */
static int tree_alive(const struct service *s)
{
    return s->tree > 0 && kill(-s->tree, 0) == 0;
}

/* Whether a service is to be started now: not running, not taken out of
 * rc.conf (retiring), and its restart time has come. */
static int service_due(const struct service *s, double now)
{
    return s->pid == 0 && !s->retiring && s->restart_at <= now;
}

/* Read a new list before changing anything: a failed allocation must not
 * stop the services already running. Unchanged commands keep their pid and
 * restart time; removed ones are ended, new ones start in the main loop. */
static void read_settings(void)
{
    apply_hostname();
    struct settings_read next = { .hibernate_after = hibernate_after, .auto_lock = 1, .lock_after = 600,
                                  .lock_grace = 5, .blank_minutes = 5, .lid_holdoff = 30, .battery_critical = 5,
                                  .zram = 1, .power_profile = "auto" };
    int read = rc_read(setting, &next);
    if (read < 0 || next.failed) {
        say("init: cannot %s %s; services unchanged", read < 0 ? "read" : "allocate services for", RC_CONF);
        free(next.services);
        return;
    }
    for (size_t i = 0; i < nservices; i++) {
        size_t k;
        for (k = 0; k < next.count; k++) {
            if (strcmp(next.services[k].command, services[i].command) == 0) {
                next.services[k] = services[i];
                /* Wanted again: it is this service, once it has ended. While
                 * its tree still runs after its main process ended (retiring,
                 * pid 0), it starts once that tree has ended (drop_retired). */
                if (services[i].retiring && services[i].pid == 0 && tree_alive(&services[i])) {
                    next.services[k].wanted = 1;
                } else {
                    next.services[k].retiring = 0;
                }
                break;
            }
        }
        if (k < next.count) {
            continue;
        }
        say("init: service no longer in %s: %s", RC_CONF, services[i].command);
        if (services[i].pid > 0 || tree_alive(&services[i])) {
            /* Its session, and itself: just started, it may not have one yet.
             * Kept until its tree has ended (drop_retired): a line written
             * again meanwhile takes it over, and starts once it has ended. */
            if (services[i].pid > 0) {
                kill(-services[i].pid, SIGTERM);
                kill(services[i].pid, SIGTERM);
            } else {
                kill(-services[i].tree, SIGTERM); /* its main process ended; what it started did not */
            }
            struct service *p = next.count >= SIZE_MAX / sizeof *p ? NULL :
                                realloc(next.services, (next.count + 1) * sizeof *p);
            if (p != NULL) {
                next.services = p;
                next.services[next.count] = services[i];
                next.services[next.count].retiring = 1;
                next.services[next.count].wanted = 0;
                next.count++;
            } else {
                say("init: cannot keep %s until it ends", services[i].command);
            }
        }
    }
    free(services);
    services = next.services;
    nservices = next.count;
    hibernate_after = next.hibernate_after;
    lid_holdoff = next.lid_holdoff;
    battery_critical = next.battery_critical;
    zram_enabled = next.zram;
    snprintf(mem_sleep, sizeof mem_sleep, "%s", next.mem_sleep);
    snprintf(power_profile, sizeof power_profile, "%s", next.power_profile[0] ? next.power_profile : "auto");
    login_skip = next.login_skip;
    auto_lock = next.lock_high ? 1 : next.auto_lock;
    lock_after = next.lock_after;
    lock_grace = next.lock_high ? 0 : next.lock_grace;
    if (lock_grace <= 0) lock_grace_until = -1; /* a grace running now ends with it */
    int seconds = next.auto_blank ? next.blank_minutes * 60 : 0;
    if (blank_after != seconds) {
        blank_after = seconds;
        idle_power_wake();
        blank_tried = 0;
        blank_active_at = now_ms();
    }
    if (!auto_lock || lock_after <= 0) {
        lock_due = 0; /* never locked for want of input now */
    }
    keys_reload(); /* key_home, key_lock, key_search */
    say("init: settings: hibernate_after %d s, lid_holdoff %d s, battery_critical %d %%, mem_sleep %s, "
        "power_profile %s, zram %d, login_skip %d, auto_lock %d, lock_after %d s, lock_grace %d s, "
        "display-off after %d s, %zu services",
        hibernate_after, lid_holdoff, battery_critical, mem_sleep[0] ? mem_sleep : "(the kernel's)",
        power_profile, zram_enabled, login_skip, auto_lock, lock_after, lock_grace, blank_after, nservices);
}

static void service_start(struct service *s)
{
    char *const argv[] = { "sh", "-c", s->command, NULL };
    pid_t pid = spawn("/bin/sh", argv, SPAWN_SESSION, NULL, NULL, NULL);

    s->pid = pid < 0 ? 0 : pid;
    if (pid > 0) {
        s->tree = pid; /* setsid above: its session and group */
    }
    s->restart_at = pid < 0 ? now_ms() + 5000 : 0;
    say("init: service started (pid %d): %s", (int)pid, s->command);
}

/* Services taken out of rc.conf while they ran are forgotten once their tree
 * has ended: the main process and what its session still ran (tree_alive).
 * A line written again meanwhile (wanted) starts the service then instead. A
 * tree that has ended loses its record: its pid may be another's by then. */
static void drop_retired(void)
{
    size_t n = 0;
    for (size_t i = 0; i < nservices; i++) {
        struct service *s = &services[i];
        if (s->pid == 0 && s->tree > 0 && !tree_alive(s)) {
            s->tree = 0;
        }
        if (s->retiring && s->pid == 0 && s->tree == 0) {
            if (!s->wanted) {
                continue;
            }
            s->retiring = 0;
            s->wanted = 0;
            s->restart_at = 0;
        }
        services[n++] = *s;
    }
    nservices = n;
}

/* Wait for every child that has ended: a program's status is kept for gone()
 * (which runs when its control socket closes); a service is started again 5 s
 * later; anything else (orphans, which become ours) is just let go. An
 * application's launcher or job that ended schedules display sync now,
 * not at the next event (there might not be one). */
static void reap(void)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (apps_reap(pid, status)) {
            display_sync_due = 1;
            continue;
        }
        struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
        for (int k = 0, n = frames(all); k < n; k++) {
            if (all[k]->reclaim_pid == pid) {
                all[k]->reclaim_pid = 0;
            }
            if (all[k]->pid == pid) {
                all[k]->reaped = 1;
                all[k]->status = status;
                if (all[k] != &home && all[k] != &locker) {
                    frame_kill(all[k]); /* a task's: what it left behind */
                }
            }
        }
        for (size_t i = 0; i < nservices; i++) {
            if (services[i].pid == pid) {
                say("init: service ended (pid %d, status %d): %s", (int)pid,
                    WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), services[i].command);
                services[i].pid = 0;
                if (services[i].retiring) {
                    services[i].restart_at = 0;
                } else {
                    services[i].restart_at = now_ms() + 5000;
                }
            }
        }
        drop_retired();
    }
}

/* A message from f (its control socket is readable). */
static void message(struct frame *f)
{
    char msg[CONTROL_MAX], *fields[16];
    int fds[CONTROL_MAX_FDS], nfds = 0;
    int len = control_recv(f->ctl, msg, sizeof msg, fds, &nfds);

    for (int i = 0; i < nfds; i++) {
        close(fds[i]);
    }
    if (len <= 0) {
        gone(f);
        return;
    }
    int n = control_fields(msg, len, fields, 15);
    if (n < 1) return;
    fields[n] = NULL;
    int open_on = strcmp(fields[0], "open-on") == 0 && n > 2;
    int front_seat = n == 1 && f->shared_display && f->screens && display_front && f == top(display_front);
    if (locked && f != &locker && (strcmp(fields[0], "call") == 0 || strcmp(fields[0], "open") == 0 ||
                                   open_on || strcmp(fields[0], "app") == 0 || strcmp(fields[0], "window") == 0)) {
        /* Sent just before it was frozen: not now. */
        char key[128];
        join(fields + 1 + open_on, key, sizeof key);
        if (strcmp(fields[0], "call") == 0) {
            send3(f, "returned", n > 1 ? fields[1] : "", "-1");
        } else if (strcmp(fields[0], "window") == 0 || strcmp(fields[0], "app") == 0) {
            int win = strcmp(fields[0], "window") == 0;
            const char *reply[] = { win ? "window-result" : "app-result", "error",
                                    win ? (n > 1 ? fields[1] : "") : (n > 2 ? fields[2] : ""),
                                    "the screen is locked", NULL };
            control_send_fields(f->ctl, reply);
        } else {
            send3(&home, "ended", key, "-1");
        }
    } else if (strcmp(fields[0], "desktop-open") == 0 && n == 1 && f == &home && nfds == 0 &&
               len == sizeof "desktop-open" - 1) {
        desktop_open();
    } else if (strcmp(fields[0], "desktop-close") == 0 && n == 2 && f->shared_display && f->screens &&
               nfds == 0 && msg[len - 1] != '\0') {
        desktop_close(f, fields[1]);
    } else if (strcmp(fields[0], "call") == 0 && n > 1) {
        do_call(f, fields + 1);
    } else if (((strcmp(fields[0], "open") == 0 && n > 1) || open_on) && f == &home) {
        if (do_open(open_on ? place_named(fields[1]) : -1, fields + 1 + open_on) == 0) {
            home_wait(fields + 1 + open_on);
        }
    } else if (strcmp(fields[0], "kill") == 0 && n > 1 && f == &home) {
        do_kill(fields + 1);
    } else if (strcmp(fields[0], "tasks?") == 0 && f == &home) {
        tell_tasks();
    } else if (strcmp(fields[0], "apps?") == 0 && f == &home) {
        char rows[CONTROL_MAX - 8];
        apps_list(rows, sizeof rows);
        const char *reply[] = { "apps", rows, NULL };
        control_send_fields(home.ctl, reply);
    } else if (strcmp(fields[0], "app") == 0 &&
               ((f == &home &&
                 (n == 3 || (n == 4 && (strcmp(fields[1], "open") == 0 || strcmp(fields[1], "open-own-tor") == 0)))) ||
                ((f->shared_display || strcmp(f->name, "search") == 0) && n == 3 &&
                 (strcmp(fields[1], "open") == 0 || strcmp(fields[1], "open-own-tor") == 0)))) {
        /* app ACTION NAME (from the shared display's launcher: open[-own-tor]
         * only), or app open[-own-tor] NAME TARGET (from home) */
        int open_view = strcmp(fields[1], "open") == 0 || strcmp(fields[1], "open-own-tor") == 0 ||
                        strcmp(fields[1], "show") == 0;
        if (open_view || strcmp(fields[1], "start") == 0 || strcmp(fields[1], "start-own-tor") == 0 ||
            strcmp(fields[1], "resume") == 0) {
            struct task *dt = shared_display_task();
            if (dt != NULL && dt->f[0].frozen) {
                thaw(&dt->f[0]);
            }
        }
        char why[192];
        int result = n == 4 ? apps_open_mode(fields[2], fields[3], strcmp(fields[1], "open-own-tor") == 0,
                                             why, sizeof why)
                            : apps_action(fields[1], fields[2], why, sizeof why);
        if (f->shared_display) {
            say("init: app %s %s: %s", fields[1], fields[2], why);
        }
        if (result == 0 && open_view && (f == &home || strcmp(f->name, "search") == 0)) {
            int from_search = strcmp(f->name, "search") == 0;
            if (from_search) {
                search_prev = NULL;
                for (int i = 0; i < MAX_TASKS; i++) {
                    if (tasks[i].depth > 0 && strcmp(tasks[i].key, search_argv[0]) == 0) {
                        unplace(&tasks[i]);
                    }
                }
            }
            const char *reply[] = { "app-result", "ok", fields[2], why, NULL };
            control_send_fields(f->ctl, reply);
            stay_on_display = 1;
            do_open(-1, desktop_argv);
            display_sync_due = 1;
            desktop_app_changed();
        } else {
            display_sync_due = 1;
            desktop_app_changed();
            const char *reply[] = { "app-result", result == 0 ? "ok" : "error", fields[2], why, NULL };
            control_send_fields(f->ctl, reply);
        }
    } else if (strcmp(fields[0], "window") == 0 && (n == 2 || n == 3) && (f->shared_display || f == &home)) {
        /* window PROGRAM [TARGET]: a host program as a managed window of its
         * own on the shared display (the top bar's status areas, a file
         * opened there), from the display's seat; the display stays on the
         * screen. From home, the display comes to the front for it. */
        struct task *dt = shared_display_task();
        if (dt != NULL && dt->f[0].frozen) {
            thaw(&dt->f[0]);
        }
        char why[192];
        int result = apps_window_open(fields[1], n == 3 ? fields[2] : "", why, sizeof why);
        say("init: window %s: %s", fields[1], why);
        if (result == 0 && f == &home) {
            stay_on_display = 1;
            do_open(-1, desktop_argv);
        }
        display_sync_due = 1;
        desktop_app_changed();
        const char *reply[] = { "window-result", result == 0 ? "ok" : "error", fields[1], why, NULL };
        control_send_fields(f->ctl, reply);
    } else if (strcmp(fields[0], "pointer?") == 0 && f->screens && !f->shared_display) {
        f->pointer_wanted = 1;
        pointer_place();
    } else if (strcmp(fields[0], "pointer-leave") == 0 && n == 3 && (f->pointer_kinds & POINTER_MOVING)) {
        pointer_crossed(f, atoi(fields[1]), atoi(fields[2]));
    } else if (strcmp(fields[0], "pointer-press") == 0) {
        pressed(f, n > 1 ? place_named(fields[1]) : -1);
    } else if (strcmp(fields[0], "master") == 0 && f->screens && f->shared_display) {
        int result = screen_drop_master(f->lessee);
        f->lessee = 0;
        control_send(f->ctl, result == 0 ? "mastered" : "master-error", result == 0 ? 8 : 12, NULL, 0);
    } else if (strcmp(fields[0], "display-ready") == 0 && f->shared_display && nfds == 0 &&
               len == sizeof "display-ready" - 1) {
        if (f->display_ready) return;
        f->display_ready = 1;
        apps_display_ready(); /* with or without the screens (the lock may have them) */
        display_sync_due = 1;
        if (!f->screens || f->display_retained || stay_on_display) {
            if (f->screens) stay_on_display = 0;
            apps_tick();
            if (f->display_retained) desktop_refresh(f, apps_display_state(), 0);
        } else {
            go_home(-1);
        }
    } else if (strcmp(fields[0], "desktop-wait-lost") == 0 && n == 1 && f->shared_display && nfds == 0 &&
               len == sizeof "desktop-wait-lost" - 1) {
        desktop_wait_lost(f);
    } else if (strcmp(fields[0], "locks") == 0 && n == 2 && f->shared_display && f->nkbd > 0) {
        /* The shared display's locks while it has the keyboards: its bar may
         * hold them (EVIOCGRAB), so process 1 does not see those keys. */
        keys_set_locks(atoi(fields[1]));
    } else if (strcmp(fields[0], "home") == 0 && f->screens && !locked && !frame_holding(f)) {
        go_home(place_of_frame(f));
    } else if (strcmp(fields[0], "lock") == 0 && f->screens) {
        lock();
    } else if (front_seat && strcmp(fields[0], "idle-lock") == 0) {
        if (auto_lock && lock_after > 0 && !held_in_front()) {
            if (afd_state == AFD_OFF) activity_drain();
            idle_lock();
            if (locked && lock_grace_until >= 0) {
                afd_rearm_at = -1;
                afd_state = AFD_ARMED;
            }
        }
    } else if (front_seat && strcmp(fields[0], "idle-blanked") == 0) {
        if (afd_state == AFD_OFF) activity_drain();
        shared_dark = 1;
        if (blank_after <= 0) idle_power_wake();
    } else if (n == 1 && f->shared_display && strcmp(fields[0], "idle-unblanked") == 0) {
        shared_dark = 0;
    } else if (front_seat && !locked && strcmp(fields[0], "idle-power-lost") == 0) {
        /* The output owner could not wake it. Regain DRM through the normal
         * seat handoff so the user can see home rather than a stuck screen. */
        shared_dark = 0;
        blank_active_at = now_ms();
        go_home(focus_place);
    } else if (strcmp(fields[0], "locked") == 0 && f == &locker) {
        lock_shown = 1;
        if (lock_in_dark && blank_after > 0) {
            blank_tried = direct_dark = 1;
            if (screen_idle_power(0) < 0) idle_power_wake();
        }
    } else if (strcmp(fields[0], "switch") == 0 && n == 2 && f->screens && !locked &&
               !frame_holding(focused()) && !frame_holding(f)) {
        do_switch(display_front != NULL ? focus_place : place_of_frame(f),
                  strcmp(fields[1], "next") == 0 ? 1 : strcmp(fields[1], "prev") == 0 ? -1 : 0);
    } else if (n == 2 && strcmp(f->name, "extdisplay") == 0 && f->stop_deadline <= 0 &&
               (strcmp(fields[0], "hold") == 0 || strcmp(fields[0], "caps") == 0)) {
        if (fields[0][0] == 'h') {
            f->holding = atoi(fields[1]) != 0;
            if (!f->holding) f->caps_owned = 0;
            if (f->screens && f->holding) idle_power_wake();
            update_caps_owner();
        } else if (strcmp(fields[1], "off") == 0) {
            f->caps_owned = 0;
            update_caps_owner();
        } else if (strcmp(fields[1], "0") == 0 || strcmp(fields[1], "1") == 0) {
            f->caps_owned = 1;
            keys_set_caps(fields[1][0] == '1');
            update_caps_owner();
        }
    } else if (strcmp(fields[0], "reboot") == 0) {
        restart();
    } else if (strcmp(fields[0], "poweroff") == 0) {
        power_off();
    } /* "released" after the deadline: nothing to do */
}

/* Lock, and wait for the lock to be on the screen: before the machine
 * sleeps, so that it wakes up locked. At most 5 s, as logind holds a sleep
 * for a delay inhibitor (InhibitDelayMaxSec, logind-core.c) and then goes
 * ahead, saying so (manager_dispatch_delayed, logind-dbus.c). Locked, the
 * screens and keyboards are the lock's alone (showing) whether it has drawn
 * yet or not. Without the lock program the lid fails closed: process 1 is
 * locked all the same, and nothing gets the screens or the keyboards again;
 * an unlocked sleep would give the session to whoever opens the lid. The
 * power button (or SIGUSR2) powers off cleanly from there. */
#define LOCK_WAIT_MS 5000
static void lid_lock(void)
{
    if (!auto_lock) {
        return;
    }
    lock();
    if (!locked) {
        say("init: SECURITY: %s is missing; locked without it: nothing gets the screens until a restart",
            lock_argv[0]);
        locked = 1;
        write_locked_state();
        lock_shown = 0;
        lock_start_at = -1;
        stay_on_display = 0;
        arrange();
    }
}

static void lock_wait(void)
{
    lid_lock();
    double t0 = now_ms();
    while (locked && !lock_shown && locker.pid > 0 && now_ms() - t0 < LOCK_WAIT_MS) {
        struct pollfd w = { .fd = locker.ctl, .events = POLLIN };
        if (poll(&w, 1, LOCK_WAIT_MS - (int)(now_ms() - t0)) <= 0) {
            break;
        }
        message(&locker);
    }
    if (locked && !lock_shown && locker.pid > 0) {
        say("init: the lock is not on the screen after %.1f s; going on (the screens are only the lock's)",
            (now_ms() - t0) / 1e3);
    }
}

/* The ACPI button driver's input devices, and those with a key of key_home's
 * that types nothing, alone (keys_alone_action: ThinkVantage unless rc.conf
 * says otherwise), which process 1 always watches, whatever is on the screen
 * or stuck: the power button (KEY_POWER, no letters) saves the log and powers
 * off; such a key goes home; the lid (SW_LID) puts the machine
 * to sleep when it closes, on mains power as on battery, as logind does
 * (HandleLidSwitchExternalPower); docked, another screen connected, it stays
 * up, locked, and sleeps when that screen goes with the lid closed
 * (HandleLidSwitchDocked); within lid_holdoff of the boot or a sleep it only
 * locks (lid_changed). */
static int system_inputs(int *fds, int max)
{
    int n = 0;

    nlid = 0;
    for (int i = 0; i < 32 && n < max; i++) {
        unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
        unsigned long sw[SW_MAX / (8 * sizeof(long)) + 1] = { 0 };
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        size_t w = 8 * sizeof(long);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
        ioctl(fd, EVIOCGBIT(EV_SW, sizeof sw), sw);
        int power = ((keys[KEY_POWER / w] >> (KEY_POWER % w)) & 1) && !((keys[KEY_A / w] >> (KEY_A % w)) & 1);
        int home_key = 0;
        for (int code = 0; code <= KEY_MAX && !home_key; code++) {
            home_key = ((keys[code / w] >> (code % w)) & 1) && keys_alone_action(code) == K_HOME;
        }
        int lid = (sw[SW_LID / w] >> (SW_LID % w)) & 1;
        if (power || home_key || lid) {
            fds[n++] = fd;
            if (lid && nlid < (int)(sizeof lid_fds / sizeof *lid_fds)) {
                lid_fds[nlid++] = fd;
            }
        } else {
            close(fd);
        }
    }
    return n;
}

/* Whether the lid is closed: the switch's level as the input core keeps it
 * (EVIOCGSW), closed if any lid device says so, as logind has it
 * (button_check_switches in logind-button.c, manager_is_lid_closed in
 * logind-core.c). Never _LID itself (/proc/acpi/button/lid): the ACPI button
 * driver reports the lid again on every resume and restore from hibernation
 * (acpi_button_resume, its SIMPLE_DEV_PM_OPS in drivers/acpi/button.c), and
 * on machines whose _LID is wrong after a resume its lid_init_state quirk
 * reports the lid open instead, which reading _LID would bypass. */
static int lid_closed(void)
{
    for (int i = 0; i < nlid; i++) {
        unsigned long sw[SW_MAX / (8 * sizeof(long)) + 1] = { 0 };
        size_t w = 8 * sizeof(long);
        if (ioctl(lid_fds[i], EVIOCGSW(sizeof sw), sw) >= 0 && ((sw[SW_LID / w] >> (SW_LID % w)) & 1)) {
            return 1;
        }
    }
    return 0;
}

/* Let the lid wake the machine, or not: the ACPI lid devices (PNP0C0D) as
 * wakeup sources. Opening the lid wakes it from S3, and from hibernation
 * where the firmware allows. */
static void lid_wake(int on)
{
    DIR *d = opendir("/sys/bus/acpi/devices");
    struct dirent *e;
    char path[320];

    while (d != NULL && (e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "PNP0C0D:", 8) == 0) {
            snprintf(path, sizeof path, "/sys/bus/acpi/devices/%s/physical_node/power/wakeup", e->d_name);
            write_file(path, on ? "enabled" : "disabled");
        }
    }
    if (d != NULL) {
        closedir(d);
    }
}

/* Docked: a screen other than the laptop's own (monitor_internal) is
 * connected, so with the lid closed the machine is still in use. */
static int docked(void)
{
    DIR *d = opendir("/sys/class/drm");
    struct dirent *e;
    int found = 0;

    while (d != NULL && !found && (e = readdir(d)) != NULL) {
        const char *dash = strchr(e->d_name, '-');
        char path[300], status[16] = "";
        if (strncmp(e->d_name, "card", 4) != 0 || dash == NULL || monitor_internal(dash + 1)) {
            continue;
        }
        snprintf(path, sizeof path, "/sys/class/drm/%s/status", e->d_name);
        read_line(path, status, sizeof status);
        found = strncmp(status, "connected", 9) == 0;
    }
    if (d != NULL) {
        closedir(d);
    }
    return found;
}

/*
 * The batteries, summed as upower sums them for its display device
 * (up_daemon_update_display_battery in src/up-daemon.c): only supplies of
 * the system (scope Device is a mouse's or a pen's: up_device_supply_coldplug,
 * and the kernel's own power_supply_is_system_supplied), a battery without
 * "present" counting as present (the ABI, sysfs-class-power); the percentage
 * weighted by energy, else the mean of capacity; discharging when one is
 * and none is charging or full (state_all_discharging: an idle second pack
 * shows "Not charging"). On mains with every battery discharging (a charger
 * too weak) the level counts as on battery, as upower's
 * up_daemon_get_warning_level_local has it.
 */
#ifndef POWER_SUPPLY_CLASS
#define POWER_SUPPLY_CLASS "/sys/class/power_supply"
#endif
#define BATTERY_ACTION_MS 20000 /* upower's UP_DAEMON_ACTION_DELAY (up-daemon.c): power can come back */
#define BATTERY_RECHECK_MIN_S 30 /* upower's UP_DAEMON_SHORT_TIMEOUT (up-constants.h) */

struct batteries {
    int count;      /* system batteries present */
    int discharging;
    int ac;         /* a system power input online (base/power-supply.c's rule) */
    int no_trip;    /* one without a trip point (_BTP): nothing tells when it gets low */
    double percent;
    double seconds; /* until battery_critical at the present draw; -1 unknown */
    double energy_uwh; /* all of them, when every one reports energy; -1 unknown */
};

/* Room for the class directory, a supply's name (NAME_MAX) and an attribute. */
#define SUPPLY_PATH (sizeof POWER_SUPPLY_CLASS + 288)

static long long supply_value(const char *name, const char *attr)
{
    char path[SUPPLY_PATH];
    long long v;

    snprintf(path, sizeof path, "%s/%s/%s", POWER_SUPPLY_CLASS, name, attr);
    return base_read_ll(path, &v) == 0 ? v : -1;
}

/* The batteries now; set_trip: each ACPI battery's trip point (its writable
 * alarm, in the battery's own units: drivers/acpi/battery.c,
 * acpi_battery_alarm_store, which calls _BTP) at battery_critical of its
 * full charge, where it differs. The firmware then notifies the kernel when
 * the charge falls to it, which sends the uevent this looks again at
 * (acpi_battery_notify, power_supply_changed), and the kernel wakes the
 * machine from a sleep for it (acpi_battery_update: capacity_now at or
 * below the alarm, acpi_pm_wakeup_event). A battery whose alarm reads 0 has
 * no _BTP (acpi_battery_init_alarm); systemd's battery_trip_point_alarm_exists
 * (src/sleep/battery-capacity.c) reads it so too. */
static void batteries_read(struct batteries *b, int set_trip)
{
    DIR *d = opendir(POWER_SUPPLY_CLASS);
    struct dirent *e;
    double now = 0, full = 0, rate = 0, percents = 0;
    int energy = 1, unit = 0, any_discharging = 0, none_charging = 1;

    memset(b, 0, sizeof *b);
    b->seconds = -1;
    b->energy_uwh = -1;
    struct power_supply_ac ac;
    b->ac = power_supply_scan_ac(POWER_SUPPLY_CLASS, &ac, 0) == 0 && ac.online;
    while (d != NULL && (e = readdir(d)) != NULL) {
        char path[SUPPLY_PATH], text[32];
        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof path, "%s/%s/scope", POWER_SUPPLY_CLASS, e->d_name);
        if (read_line(path, text, sizeof text) > 0 && strcmp(text, "Device") == 0) {
            continue;
        }
        snprintf(path, sizeof path, "%s/%s/type", POWER_SUPPLY_CLASS, e->d_name);
        if (read_line(path, text, sizeof text) <= 0 || strcmp(text, "Battery") != 0) {
            continue;
        }
        if (supply_value(e->d_name, "present") == 0) {
            continue;
        }
        b->count++;
        snprintf(path, sizeof path, "%s/%s/status", POWER_SUPPLY_CLASS, e->d_name);
        read_line(path, text, sizeof text);
        if (strcmp(text, "Charging") == 0 || strcmp(text, "Full") == 0) {
            none_charging = 0;
        } else if (strcmp(text, "Discharging") == 0) {
            any_discharging = 1;
        }
        int u = 1; /* energy (uWh, uW), else charge (uAh, uA), as upower reads them */
        long long n = supply_value(e->d_name, "energy_now"), f = supply_value(e->d_name, "energy_full");
        long long r = supply_value(e->d_name, "power_now");
        if (n < 0 || f <= 0) {
            u = 2;
            n = supply_value(e->d_name, "charge_now");
            f = supply_value(e->d_name, "charge_full");
            r = supply_value(e->d_name, "current_now");
        }
        if (n >= 0 && f > 0 && (unit == 0 || unit == u)) {
            unit = u;
            now += (double)n;
            full += (double)f;
            rate += r < 0 ? -(double)r : (double)r; /* the ABI's sign is the direction */
        } else {
            energy = 0;
        }
        long long c = supply_value(e->d_name, "capacity");
        percents += c < 0 ? 0 : c > 100 ? 100 : (double)c;
        long long alarm = supply_value(e->d_name, "alarm");
        if (alarm <= 0) {
            b->no_trip = 1;
        } else if (set_trip && battery_critical > 0 && f > 0) {
            long long want = f / 100 * battery_critical / 1000 * 1000; /* the kernel keeps it /1000 */
            if (want > 0 && (alarm - want > 1000 || want - alarm > 1000)) {
                char value[24];
                snprintf(value, sizeof value, "%lld", want);
                snprintf(path, sizeof path, "%s/%s/alarm", POWER_SUPPLY_CLASS, e->d_name);
                if (write_file(path, value) == 0) {
                    say("init: %s: trip point %lld -> %lld (battery_critical %d %%)", e->d_name, alarm, want,
                        battery_critical);
                } else {
                    say("init: %s: cannot set the trip point: %s", e->d_name, strerror(errno));
                    b->no_trip = 1;
                }
            }
        }
    }
    if (d != NULL) {
        closedir(d);
    }
    b->discharging = any_discharging && none_charging;
    if (b->count > 0) {
        b->percent = energy && full > 0 ? 100 * now / full : percents / b->count;
    }
    if (b->count > 0 && energy && unit == 1) {
        b->energy_uwh = now;
    }
    if (energy && full > 0 && rate > 0) {
        b->seconds = 3600 * (now - full * battery_critical / 100) / rate;
    }
}

/* On battery at or below battery_critical (systemd's
 * battery_is_discharging_and_low, src/shared/battery-util.c, at its 5 %). */
static int battery_low(void)
{
    struct batteries b;

    if (battery_critical <= 0) {
        return 0;
    }
    batteries_read(&b, 0);
    return b.count > 0 && b.discharging && b.percent <= battery_critical;
}

/* The warning, where something can show it at no cost: the shared
 * display's bar serves notifications on root's session bus (bar.c), as
 * rclone-client sends them; gdbus gives up after 2 s. Otherwise only the
 * log. */
static void battery_warn(const char *text)
{
    if (access("/usr/bin/gdbus", X_OK) != 0 || access("/run/user/0/bus", F_OK) != 0) {
        return;
    }
    char *const argv[] = { "gdbus", "call", "--address", "unix:path=/run/user/0/bus", "--timeout", "2",
                           "--dest", "org.freedesktop.Notifications", "--object-path", "/org/freedesktop/Notifications",
                           "--method", "org.freedesktop.Notifications.Notify", "Battery", "0", "", "Battery critically low",
                           (char *)text, "[]", "{'urgency': <byte 2>}", "0", NULL };
    spawn("/usr/bin/gdbus", argv, SPAWN_SESSION, NULL, NULL, NULL);
}

/* Look at the batteries: at boot, on a power_supply uevent, when the
 * fallback below is due. On battery at or below battery_critical, the action
 * is due BATTERY_ACTION_MS later, after the warning, as upower takes its
 * CriticalPowerAction (up_daemon_set_warning_level, take_action_timeout_cb);
 * power coming back, or the charge rising above it again, calls it off.
 * Batteries without a trip point send no uevent as they empty (the ACPI
 * battery driver calls power_supply_changed only when the firmware notifies,
 * acpi_battery_notify; test_power only when its parameters are set), so for
 * them, and only while discharging, one look is due at half the time the
 * present draw leaves until battery_critical (never sooner than
 * BATTERY_RECHECK_MIN_S; without a draw, as if 2 % went per minute): a few
 * wakeups per discharge, none on mains. */
static void battery_check(void)
{
    struct batteries b;

    battery_check_at = -1;
    if (battery_critical <= 0) {
        battery_act_at = -1;
        return;
    }
    batteries_read(&b, 1);
    if (b.count == 0 || !b.discharging || b.percent > battery_critical) {
        if (battery_act_at >= 0) {
            say("init: battery: %.0f %%, %s: no critical-battery action", b.percent,
                b.discharging ? "above battery_critical again" : "power is back");
        }
        battery_act_at = -1;
        if (b.count > 0 && b.discharging && b.no_trip) {
            double s = b.seconds > 0 ? b.seconds / 2 : (b.percent - battery_critical) * 30;
            battery_check_at = now_ms() + (s > BATTERY_RECHECK_MIN_S ? s : BATTERY_RECHECK_MIN_S) * 1e3;
        }
        return;
    }
    if (battery_act_at < 0) {
        char text[160];
        battery_act_at = now_ms() + BATTERY_ACTION_MS;
        snprintf(text, sizeof text, "%.0f %% left. Connect the charger, or the computer %s in %d s.", b.percent,
                 resume_dev[0] ? "hibernates" : "powers off", BATTERY_ACTION_MS / 1000);
        say("init: battery critical: %s", text);
        battery_warn(text);
    }
}

/* Native AC/battery laptop power-profile policy. Caches last applied AC state
 * and effective profile so routine 1% battery uevents do not rewrite sysfs.
 * Every write is best-effort: missing or read-only sysfs knobs are ignored. */
static void apply_power_profile(int force)
{
    struct batteries b;
    batteries_read(&b, 0);
    int on_ac = b.count == 0 || (b.ac && !b.discharging);
    const char *effective = strcmp(power_profile, "auto") == 0 ? (on_ac ? "balanced" : "power") : power_profile;

    if (!force && power_ac_applied == on_ac && strcmp(power_profile_applied, effective) == 0) {
        return;
    }
    power_ac_applied = on_ac;
    snprintf(power_profile_applied, sizeof power_profile_applied, "%s", effective);

    int applied = 0;

    /* 1. CPU energy_performance_preference (intel_pstate / amd_pstate). */
    DIR *d = opendir("/sys/devices/system/cpu");
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, "cpu", 3) != 0 || !isdigit((unsigned char)e->d_name[3])) {
                continue;
            }
            char path[384], avail[256];
            snprintf(path, sizeof path, "/sys/devices/system/cpu/%s/cpufreq/energy_performance_available_preferences",
                     e->d_name);
            if (read_line(path, avail, sizeof avail) <= 0) {
                continue;
            }
            const char *want = NULL;
            if (strcmp(effective, "power") == 0) {
                if (token_in_list(avail, "balance_power")) want = "balance_power";
                else if (token_in_list(avail, "power")) want = "power";
            } else if (strcmp(effective, "balanced") == 0) {
                if (token_in_list(avail, "balance_performance")) want = "balance_performance";
            } else if (strcmp(effective, "performance") == 0) {
                if (token_in_list(avail, "performance")) want = "performance";
            }
            if (want != NULL) {
                snprintf(path, sizeof path, "/sys/devices/system/cpu/%s/cpufreq/energy_performance_preference",
                         e->d_name);
                if (write_file(path, want) == 0) {
                    applied = 1;
                }
            }
        }
        closedir(d);
    }

    /* 2. ACPI platform_profile (e.g. thinkpad_acpi). */
    char choices[160];
    if (read_line("/sys/firmware/acpi/platform_profile_choices", choices, sizeof choices) > 0) {
        const char *want = strcmp(effective, "power") == 0 ? "low-power" :
                           strcmp(effective, "performance") == 0 ? "performance" : "balanced";
        if (token_in_list(choices, want) && write_file("/sys/firmware/acpi/platform_profile", want) == 0) {
            applied = 1;
        }
    }

    if (applied) {
        say("init: power profile: %s (%s)", effective, on_ac ? "AC" : "battery");
    }
}

/*
 * The hooks around each sleep, as systemd-sleep runs them (systemd-suspend.
 * service(8), execute in src/sleep/sleep.c): every executable in
 * SLEEP_HOOK_DIR (no dot files), all at once, with "pre" just before the write
 * to /sys/power/state and "post" just after it, whether or not the kernel
 * slept, and as second argument the sleep asked for ("suspend", "hibernate",
 * "suspend-then-hibernate"), SYSTEMD_SLEEP_ACTION the one this write is. A
 * hook's exit is its acknowledgement (a service flushing what it holds says
 * so by then: its hook waits for the service's own answer). Process 1
 * waits for them all, but at most SLEEP_HOOK_MS, not systemd-sleep's 90 s: it
 * is the one process that also keeps the lock and the screens; a hook still
 * running then is ended with its session and named, as is one that failed.
 * LOCachy's own directory, not /usr/lib/systemd/system-sleep: the hooks
 * packages leave there pair with systemd units that never run here (the
 * NVIDIA one's post resumes what nvidia-suspend.service suspended).
 */
#ifndef SLEEP_HOOK_DIR
#define SLEEP_HOOK_DIR "/usr/local/lib/locachy/system-sleep"
#endif
#ifndef SLEEP_HOOK_MS
#define SLEEP_HOOK_MS 10000
#endif
static int hook_name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

#ifndef SHUTDOWN_HOOK_DIR
#define SHUTDOWN_HOOK_DIR "/usr/local/lib/locachy/shutdown.d"
#endif
#ifndef SHUTDOWN_HOOK_MS
#define SHUTDOWN_HOOK_MS 35000
#endif

/* Check the absolute path from / through the hook directory. This is a
 * pathname check, not pinning: root must not replace the checked directories
 * or hooks between validation and exec. */
static int shutdown_hook_dir_trusted(const char *dir)
{
    char path[PATH_MAX];
    size_t len = strlen(dir);
    if (*dir != '/' || len >= sizeof path) {
        say("init: invalid shutdown hook directory path; shutdown hooks skipped");
        return 0;
    }
    memcpy(path, dir, len + 1);
    char *end = path + 1;
    for (;;) {
        char saved = *end;
        *end = '\0';
        struct stat st;
        if (lstat(path, &st) != 0) {
            if (errno != ENOENT) say("init: %s: %s; shutdown hooks skipped", path, strerror(errno));
            return 0;
        }
        if (!S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022) != 0) {
            say("init: %s: not a root-controlled directory; shutdown hooks skipped", path);
            return 0;
        }
        if (!saved) return 1;
        *end = saved;
        if (*end == '/') end++;
        end += strcspn(end, "/");
    }
}

/* The sleep and shutdown phases share discovery, execution and one deadline
 * for the whole batch. Only installed shutdown hooks need the stricter path. */
static void run_hooks(const char *dir, const char *label, int max_ms, int trusted,
                      const char *when, const char *asked, const char *operation)
{
    if (trusted && !shutdown_hook_dir_trusted(dir)) return;
    DIR *d = opendir(dir);
    if (d == NULL) {
        if (errno != ENOENT) say("init: %s: %s; no %s hooks run", dir, strerror(errno), label);
        return;
    }
    char **names = NULL;
    size_t n = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        struct stat st;
        if (e->d_name[0] == '.') continue;
        if (fstatat(dirfd(d), e->d_name, &st, trusted ? AT_SYMLINK_NOFOLLOW : 0) != 0) {
            say("init: %s hook %s: %s; skipped", label, e->d_name, strerror(errno));
            continue;
        }
        if (trusted && (!S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022) != 0)) {
            say("init: shutdown hook %s is not a root-controlled regular file; skipped", e->d_name);
            continue;
        }
        if (!S_ISREG(st.st_mode) || faccessat(dirfd(d), e->d_name, X_OK, 0) != 0) continue;
        char **more = n >= SIZE_MAX / sizeof *more - 1 ? NULL : realloc(names, (n + 1) * sizeof *more);
        char *name = more ? strdup(e->d_name) : NULL;
        if (more) names = more;
        if (name == NULL) {
            say("init: %s hook %s left out: out of memory", label, e->d_name);
            continue;
        }
        names[n++] = name;
    }
    closedir(d);
    if (n == 0) {
        free(names);
        return;
    }
    qsort(names, n, sizeof *names, hook_name_cmp);
    pid_t *pids = calloc(n, sizeof *pids);
    if (pids == NULL) say("init: no %s hooks run: out of memory", label);
    double deadline = now_ms() + max_ms;
    for (size_t i = 0; pids && i < n; i++) {
        if (now_ms() >= deadline) {
            say("init: %s hook deadline reached before starting %s", label, names[i]);
            break;
        }
        char path[PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", dir, names[i]) >= (int)sizeof path) continue;
        char *const argv[] = { names[i], (char *)when, (char *)asked, NULL };
        pids[i] = spawn(path, argv, SPAWN_SESSION | SPAWN_LOG, NULL,
                        operation ? "SYSTEMD_SLEEP_ACTION" : NULL, operation);
    }
    for (size_t left = n; pids && left > 0;) {
        left = 0;
        for (size_t i = 0; i < n; i++) {
            int status = 0;
            if (pids[i] <= 0) continue;
            pid_t r = waitpid(pids[i], &status, WNOHANG);
            if (r == 0 || (r < 0 && errno == EINTR)) {
                left++;
                continue;
            }
            if (r < 0) say("init: %s hook %s: wait: %s", label, names[i], strerror(errno));
            else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                say("init: %s hook %s failed: status %d", label, names[i],
                    WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
            }
            pids[i] = 0;
        }
        if (left > 0 && now_ms() >= deadline) {
            for (size_t i = 0; i < n; i++) {
                if (pids[i] <= 0) continue;
                say("init: %s hook %s did not finish within %d ms; sending SIGKILL", label, names[i], max_ms);
                kill(-pids[i], SIGKILL);
                kill(pids[i], SIGKILL);
            }
            double cleanup_until = now_ms() + 500;
            for (unsigned attempt = 0; left > 0 && attempt < 50 && now_ms() < cleanup_until; attempt++) {
                left = 0;
                for (size_t i = 0; i < n; i++) {
                    if (pids[i] <= 0) continue;
                    pid_t r = waitpid(pids[i], NULL, WNOHANG);
                    if (r == 0 || (r < 0 && errno == EINTR)) left++;
                    else pids[i] = 0;
                }
                if (left > 0) usleep(10000);
            }
            break;
        }
        if (left > 0) {
            usleep(10000);
        }
    }
    for (size_t i = 0; i < n; i++) {
        free(names[i]);
    }
    free(names);
    free(pids);
}

static void sleep_hooks(const char *when, const char *asked, const char *operation)
{
    run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, when, asked, operation);
}

static void shutdown_hooks(void)
{
    run_hooks(SHUTDOWN_HOOK_DIR, "shutdown", SHUTDOWN_HOOK_MS, 1, NULL, NULL, NULL);
}

/* Hibernate: the kernel writes everything in memory to the swap (resume_dev)
 * and powers the machine off. At the next start resume() brings it all back
 * and this returns 0, as if the machine had only slept; -1 if the image
 * could not be written. asked: the sleep asked for, the hooks' second
 * argument ("hibernate", or "suspend-then-hibernate" from a sleep). */
static int hibernate(const char *asked)
{
    say("init: hibernating to %s", swap_dev);
    sleep_hooks("pre", asked, "hibernate");
    teardown_zram_swap("before hibernation");
    save_log();
    sync();
    int failed = write_file("/sys/power/state", "disk") < 0, err = errno;
    sleep_hooks("post", asked, "hibernate");
    if (failed) {
        say("init: cannot hibernate: %s", strerror(err));
        if (zram_enabled) {
            setup_zram_swap();
        }
        return -1;
    }
    say("init: back from hibernation");
    if (zram_enabled) {
        setup_zram_swap();
    }
    return 0;
}

/* Hibernate with the lid as it is: closed, it may wake the machine from
 * disk only until the firmware has once woken it for being closed (the
 * X230's does, some 10 s after powering off); then again without the lid as
 * a wakeup source, and so from then on: the power button brings it back. */
static int hibernate_now(const char *asked)
{
    int closed = lid_closed();

    if (closed) {
        lid_wake(lid_wakes_from_disk);
    }
    int result = hibernate(asked);
    if (result == 0 && closed && lid_wakes_from_disk && lid_closed()) {
        say("init: the closed lid woke the machine from disk; again without lid wakeup");
        lid_wakes_from_disk = 0;
        lid_wake(0);
        result = hibernate(asked);
    }
    if (closed) {
        lid_wake(1); /* opening the lid wakes it from S3 */
    }
    return result;
}

/* The boot-time clock, which counts the time asleep (tk_update_sleep_time
 * in kernel/time/timekeeping.c), as systemd-sleep keeps its deadline on it;
 * in seconds. */
static double boottime(void)
{
    struct timespec t;

    clock_gettime(CLOCK_BOOTTIME, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* The kernel refuses to suspend when an alarm timer is due sooner than this
 * (alarmtimer_suspend in kernel/time/alarmtimer.c: -EBUSY, and a 2 s wakeup
 * event): the deadline is then as good as reached. */
#define ALARM_MIN_S 2

/* A wake alarm seconds from now: a timerfd on the kernel's alarm timer
 * (CLOCK_BOOTTIME_ALARM; process 1 has CAP_WAKE_ALARM), as systemd-sleep
 * arms one before each suspend (custom_timer_suspend and execute_s2h in
 * src/sleep/sleep.c). The kernel sets the RTC itself, in its suspend
 * callback, from the alarm timer due first, on an RTC whose parent may wake
 * the machine (alarmtimer_suspend, alarmtimer_rtc_add_device); without one
 * that clock has no resolution (alarm_clock_getres: -EINVAL) and nothing
 * would wake it. The timer goes when its fd is closed (timerfd_release). -1
 * if there is none. */
static int wake_alarm(double seconds)
{
    struct timespec res;
    struct itimerspec at = { .it_value = { .tv_sec = (time_t)seconds,
                                           .tv_nsec = (long)((seconds - (double)(time_t)seconds) * 1e9) } };

    if (clock_getres(CLOCK_BOOTTIME_ALARM, &res) < 0) {
        say("init: no RTC can wake the machine (CLOCK_BOOTTIME_ALARM: %s)", strerror(errno));
        return -1;
    }
    int fd = timerfd_create(CLOCK_BOOTTIME_ALARM, TFD_NONBLOCK | TFD_CLOEXEC);
    if (fd < 0 || timerfd_settime(fd, 0, &at, NULL) < 0) {
        int err = errno;
        if (fd >= 0) {
            close(fd);
        }
        say("init: no wake alarm: %s", strerror(err));
        return -1;
    }
    return fd;
}

/* Whether that alarm went off: its timerfd is readable, as systemd-sleep
 * tells a wake by its timer from any other (fd_wait_for_event after
 * execute). */
static int wake_alarm_fired(int fd)
{
    uint64_t ticks;

    return fd >= 0 && read(fd, &ticks, sizeof ticks) == (ssize_t)sizeof ticks;
}

/* The start of a sleep: the lid's holdoff runs from here, as logind arms it
 * when it starts one (execute_shutdown_or_sleep in logind-dbus.c), on the
 * monotonic clock, which stops while the machine sleeps: the rest of it runs
 * after the wake. */
static void sleep_began(void)
{
    lid_holdoff_until = now_ms() + lid_holdoff * 1e3;
}

/* The kernel refused to sleep (write "mem" failed): why, and what it last
 * recorded (/sys/power/suspend_stats, Documentation/ABI/testing/sysfs-power;
 * earlier failures may be what it shows). */
static void suspend_failed(int err)
{
    char dev[64], step[32], no[24];

    read_line("/sys/power/suspend_stats/last_failed_dev", dev, sizeof dev);
    read_line("/sys/power/suspend_stats/last_failed_step", step, sizeof step);
    say("init: cannot sleep: %s; the kernel's last failure: device \"%s\", errno %lld, step \"%s\"", strerror(err),
        dev, read_line("/sys/power/suspend_stats/last_failed_errno", no, sizeof no) >= 0 ? atoll(no) : -1, step);
}

/* Awake again: the power profile, and settings --apply (TrackPoint speed:
 * psmouse resets on resume). What a service redoes after a sleep is its own
 * post hook's (sleep_hooks), not process 1's. */
static void woke_up(double slept)
{
    say("init: woke up after %.1f s asleep", slept);
    idle_power_wake();
    blank_tried = 0;
    blank_active_at = now_ms();
    apply_power_profile(1);
    spawn(settings_argv[0], settings_argv + 1, 0, NULL, NULL, NULL);
    screen_flush();
}

/* Suspend to RAM until something wakes the machine: opening the lid, the
 * power button, the wake alarm. Everything stays in memory as it was, frozen
 * programs and the screen included; the kernel suspends and resumes the
 * devices, in the mode rc.conf's mem_sleep (a machine profile) names, else
 * in the kernel's own (systemd-sleep writes /sys/power/mem_sleep only when
 * MemorySleepMode= is set: execute in src/sleep/sleep.c; the kernel picks
 * s2idle itself where the firmware asks for it, drivers/acpi/x86/s2idle.c).
 * When the lid closed it (lid), each sleep reads the lid's level again just
 * before it (open by then: none; neither logind nor systemd-sleep looks
 * again between the decision and the write), and the machine hibernates
 * hibernate_after seconds into it if the lid is still closed (hibernate_at,
 * on the boot-time clock, kept over the wakes and a refused sleep until the
 * lid opens), on
 * mains power as on battery: only memory written to the encrypted swap is as
 * safe as the disk. It hibernates at once on battery at or below
 * battery_critical (systemd-sleep's custom_timer_suspend does not suspend
 * then), or powers off without a resume device. Woken with the lid closed
 * by something else, it stays up, locked, and lid_changed looks at the lid
 * again when the holdoff is over (logind's HoldoffTimeoutSec: a dock's
 * screens re-link meanwhile); with lid_holdoff 0, at once: docked it stays
 * up, otherwise back to sleep. A hibernation that fails is a sleep until
 * woken, as systemd-sleep's execute_s2h has it. Returns how long the
 * machine slept, in seconds; -1 if the kernel refused to sleep. */
static double suspend(int lid)
{
    double a = boottime();
    int slept = 0, refused = 0;
    /* What the hooks are told was asked for (systemd's names). */
    const char *asked = lid && resume_dev[0] ? "suspend-then-hibernate" : "suspend";

    save_log();
    sync();
    if (mem_sleep[0] && write_file("/sys/power/mem_sleep", mem_sleep) < 0) {
        say("init: mem_sleep %s: %s; the kernel's mode instead", mem_sleep, strerror(errno));
    }
    if (lid && resume_dev[0] && hibernate_at < 0) {
        hibernate_at = a + hibernate_after;
    }
    if (lid && !resume_dev[0]) {
        say("init: timed hibernation unavailable: no resume device");
    }
    for (;;) {
        sleep_began();
        if (lid && !lid_closed()) {
            /* Opened again while it locked and synced (a bounce shorter
             * than that): its level last, as it was read at the closing. */
            say("init: the lid is open again: not sleeping");
            hibernate_at = -1;
            break;
        }
        int low = lid && battery_low(), fired = 0;
        int due = low || (lid && hibernate_at >= 0 && hibernate_at - boottime() < ALARM_MIN_S);
        if (!due) {
            sleep_hooks("pre", asked, "suspend");
            int alarm = lid && hibernate_at >= 0 ? wake_alarm(hibernate_at - boottime()) : -1;
            if (lid && hibernate_at >= 0 && alarm < 0) {
                say("init: timed hibernation unavailable; sleeping until woken");
                hibernate_at = -1;
            }
            say("init: going to sleep");
            int failed = write_file("/sys/power/state", "mem") < 0, err = errno;
            fired = wake_alarm_fired(alarm);
            if (alarm >= 0) {
                close(alarm);
            }
            sleep_hooks("post", asked, "suspend");
            double left = hibernate_at >= 0 ? hibernate_at - boottime() : -1;
            if (failed && err == EBUSY && hibernate_at >= 0 && left < ALARM_MIN_S) {
                say("init: the kernel will not suspend %.1f s before the wake alarm: hibernating now", left);
                due = 1;
            } else if (failed) {
                suspend_failed(err);
                refused = 1;
                break;
            } else {
                slept = 1;
                if (!lid || !lid_closed()) {
                    hibernate_at = -1;
                    break;
                }
                low = battery_low();
                due = fired || low || (hibernate_at >= 0 && left < ALARM_MIN_S);
                if (!due && lid_holdoff > 0) {
                    say("init: woke up with the lid still closed; looking again in %d s", lid_holdoff);
                    break;
                }
                if (!due && docked()) {
                    say("init: woke up with the lid closed, another screen connected: staying up");
                    hibernate_at = -1;
                    break;
                }
                if (!due) {
                    say("init: woke up with the lid still closed; back to sleep");
                    continue;
                }
            }
        }
        hibernate_at = -1;
        if (low && !resume_dev[0]) {
            say("init: battery critical with the lid closed, no resume device: powering off");
            battery_power_off();
            break; /* a system job runs (it waits for it, awake), or reboot() failed */
        }
        say("init: %s with the lid closed: hibernating", low ? "battery critical" : fired ? "the wake alarm" :
            "the hibernation deadline");
        if (hibernate_now(asked) == 0) {
            slept = 1;
            break;
        }
        if (low) {
            say("init: battery critical and the image could not be written: powering off");
            battery_power_off();
            break;
        }
        if (!lid_closed()) {
            break;
        }
    }
    double b = boottime();
    if (slept) {
        woke_up(b - a);
    }
    return refused ? -1 : b - a;
}

/* The lid, from its level: after a lid event (edge: it closed in it), when
 * a holdoff ends, after a display change, and for a lid device that
 * appeared. logind's lid handling (button_dispatch, button_recheck and
 * button_lid_switch_handle_action in logind-button.c; manager_handle_action
 * in logind-action.c, which ignores the lid while its holdoff lasts), with
 * the level read back before anything is done, so that a bounce, or an old
 * closing still queued, does nothing. Open: nothing is due. Closed: it locks
 * when it closes; within a holdoff that is all, and the level is looked at
 * once more when it ends; after it, docked (another screen connected) the
 * machine stays up, locked, otherwise it sleeps. A sleep the kernel refused
 * is looked at once more, at the holdoff's end and at least ALARM_MIN_S
 * later (a wakeup event's hold), longer each time; refused twice in a row
 * with the lid closed, it hibernates: the machine must not stay up with the
 * lid closed (systemd-sleep would suspend instead; init's policy is the
 * disk). While a power off or reboot waits for a system job, the lid does
 * nothing (logind's manager_handle_action: an action under way, another is
 * ignored; a job's sleep inhibitor, as PackageKit takes one, holds the lid). */
/* Closing the lid always tears down extended-display sessions (never relying on
 * auto-reconnect across sleep): SIGTERM lets extdisplay stop its worker and
 * return the Thunderbolt lease; a bounded deadline escalates to cgroup.kill so
 * a stuck session cannot block sleep. Returns 1 while any session still runs. */
#define EXTDISPLAY_LID_STOP_MS 5000.0
static int lid_stop_extdisplay(void)
{
    int active = 0;
    double now = now_ms();
    for (int i = 0; i < MAX_TASKS; i++) {
        for (int d = 0; d < tasks[i].depth; d++) {
            struct frame *f = &tasks[i].f[d];
            if (f->pid <= 0 || strcmp(f->name, "extdisplay") != 0) continue;
            f->holding = 0;
            f->caps_owned = 0;
            if (f->frozen) thaw(f);
            if (f->stop_deadline <= 0) {
                f->stop_deadline = now + EXTDISPLAY_LID_STOP_MS;
                f->stop_killed = 0;
                say("init: lid closed: stopping %s (pid %d)", f->name, (int)f->pid);
                kill(f->pid, SIGTERM);
            } else if (!f->reaped && !f->stop_killed && now >= f->stop_deadline) {
                f->stop_killed = 1;
                say("init: lid closed: %s (pid %d) did not exit in time; killing cgroup", f->name, (int)f->pid);
                frame_kill(f);
                kill(f->pid, SIGKILL);
            }
            active = 1;
        }
    }
    update_caps_owner();
    if (apps_stop_program("extdisplay")) {
        active = 1;
    }
    return active;
}

static void lid_changed(int edge)
{
    if (shutdown_how >= 0) {
        return;
    }
    if (!lid_closed()) {
        if (lid_check_at >= 0 || hibernate_at >= 0 || suspend_failures) {
            say("init: the lid is open");
        }
        lid_check_at = -1;
        lid_ext_deadline = 0;
        hibernate_at = -1;
        suspend_failures = 0;
        return;
    }
    /* Union of the unplug/live-link exit lock rule and the lid-close lock rule:
     * latch any idle lock due on the live link before tearing extdisplay down. */
    latch_lock_due();
    int ext_stopping = lid_stop_extdisplay();
    if (!ext_stopping) {
        lid_ext_deadline = 0;
    } else if (lid_ext_deadline <= 0) {
        lid_ext_deadline = now_ms() + EXTDISPLAY_LID_STOP_MS + 1000.0;
    } else if (now_ms() >= lid_ext_deadline) {
        say("init: lid closed: extdisplay still present after deadline; continuing");
        ext_stopping = 0;
    }
    if (edge) {
        say("init: lid closed");
        lid_lock(); /* closed: locked, whether it sleeps or not */
    }
    if (lock_due && !locked) {
        lid_lock();
    }
    if (now_ms() < lid_holdoff_until) {
        double at = lid_holdoff_until;
        if (ext_stopping) {
            double poll_at = now_ms() + 100;
            if (poll_at < at) at = poll_at;
        }
        lid_check_at = at;
        if (edge) {
            say("init: the lid is closed within the holdoff; looking again in %.0f s",
                (lid_holdoff_until - now_ms()) / 1e3);
        }
        return;
    }
    lid_check_at = -1;
    if (docked()) {
        if (edge) {
            say("init: lid closed, another screen connected: not sleeping");
        }
        hibernate_at = -1; /* in use: an old deadline must not hibernate it once undocked */
        if (ext_stopping) {
            lid_check_at = now_ms() + 100;
        }
        return;
    }
    if (!edge && !ext_stopping) {
        say("init: the lid is closed, no other screen");
    }
    lock_wait();
    if (ext_stopping) {
        lid_check_at = now_ms() + 100;
        return;
    }
    /* A session that keeps the machine awake (apps.c) holds a closed lid's
     * sleep, not its lock: looked at again, as the session may end. */
    if (apps_sleep_inhibited()) {
        say("init: the lid is closed; a session keeps the machine awake%s", locked ? " (it is locked)" : "");
        lid_check_at = now_ms() + 5000;
        return;
    }
    double slept = suspend(1);
    if (slept >= 0) {
        suspend_failures = 0;
    } else if (++suspend_failures >= 2 && resume_dev[0] && lid_closed()) {
        say("init: the kernel refused to suspend %d times with the lid closed: hibernating", suspend_failures);
        double a = boottime();
        sleep_began();
        hibernate_at = -1;
        if (hibernate_now("hibernate") == 0) {
            suspend_failures = 0;
            woke_up(boottime() - a);
        } else {
            say("init: POWER: cannot suspend or hibernate; the machine is up with the lid closed");
        }
    }
    if (lid_closed()) {
        /* Refused again and again (no resume device): 2, 4, 8, 16, then 32 s apart at least. */
        int n = suspend_failures < 5 ? suspend_failures : 5;
        double retry = n > 0 ? now_ms() + ALARM_MIN_S * 1e3 * (double)(1 << (n - 1)) : 0;
        lid_check_at = retry > lid_holdoff_until ? retry : lid_holdoff_until;
    }
}

/* The critical-battery action, due BATTERY_ACTION_MS after the warning:
 * still on battery at or below battery_critical, hibernate (locked first: it
 * comes back as it went; a system job that runs goes on after the resume),
 * else, or if the image cannot be written, power off cleanly (shut_down;
 * battery_power_off: a system job gets a short time first), upower's
 * CriticalPowerAction order without hybrid sleep (up_backend_take_action:
 * Hibernate, then PowerOff). */
static void battery_act(void)
{
    battery_act_at = -1;
    if (!battery_low()) {
        battery_check();
        return;
    }
    if (resume_dev[0]) {
        say("init: battery critical: hibernating");
        lock_wait();
        double a = boottime();
        sleep_began();
        if (hibernate_now("hibernate") == 0) {
            woke_up(boottime() - a);
            battery_check();
            return;
        }
    }
    say("init: battery critical: powering off");
    battery_power_off();
}

/*
 * Idle power, measured in debug boots (locachy.reboot): from MEASURE_FROM
 * seconds after boot, when everything has settled at home, until the
 * reboot. The CPU's own counters (model-specific registers, /dev/cpu/0/msr)
 * give the package's energy (RAPL: cores, graphics and memory controller,
 * not the screen or the chipset) and how long the package and core 0 spent
 * in each C-state; the battery, when it is discharging, gives the whole
 * machine; /proc/interrupts gives how often something woke the CPUs.
 */
#define MEASURE_FROM 20

struct sample {
    double t;
    uint64_t tsc, energy, pkg[4], core[3]; /* package C2 C3 C6 C7, core C3 C6 C7 */
    long long interrupts, battery_uwh;
};

static uint64_t msr(int fd, uint32_t reg)
{
    uint64_t v = 0;

    return fd >= 0 && pread(fd, &v, sizeof v, reg) == sizeof v ? v : 0;
}

static long long interrupt_count(void)
{
    FILE *f = fopen("/proc/interrupts", "re");
    char line[1024];
    long long sum = 0;

    while (f != NULL && fgets(line, sizeof line, f) != NULL) {
        char *p = strchr(line, ':');
        if (p == NULL || strstr(line, "CPU0") != NULL) {
            continue;
        }
        for (char *end;; p = end) {
            long long v = strtoll(p + 1, &end, 10);
            if (end == p + 1) {
                break;
            }
            sum += v;
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    return sum;
}

static void sample(struct sample *s)
{
    static const uint32_t pkg[4] = { 0x60D, 0x3F8, 0x3F9, 0x3FA }, core[3] = { 0x3FC, 0x3FD, 0x3FE };
    int fd = open("/dev/cpu/0/msr", O_RDONLY | O_CLOEXEC);

    s->t = uptime();
    s->tsc = msr(fd, 0x10);
    s->energy = msr(fd, 0x611) & 0xFFFFFFFF; /* MSR_PKG_ENERGY_STATUS */
    for (int i = 0; i < 4; i++) {
        s->pkg[i] = msr(fd, pkg[i]);
    }
    for (int i = 0; i < 3; i++) {
        s->core[i] = msr(fd, core[i]);
    }
    if (fd >= 0) {
        close(fd);
    }
    s->interrupts = interrupt_count();
    struct batteries b;
    batteries_read(&b, 0);
    s->battery_uwh = b.energy_uwh < 0 ? -1 : (long long)b.energy_uwh;
}

/* The system batteries and power input as process 1 reads them for its own
 * actions (batteries_read; AC by base/power-supply.c's rule): "Discharging",
 * "not discharging", or "no battery driver", then the input's state. */
static const char *battery_status(void)
{
    static char status[96];
    struct batteries b;
    struct power_supply_ac ac;
    batteries_read(&b, 0);
    int scanned = power_supply_scan_ac(POWER_SUPPLY_CLASS, &ac, 0) == 0;
    snprintf(status, sizeof status, "%s, AC %s",
             b.count == 0 ? "no battery driver" : b.discharging ? "Discharging" : "not discharging",
             !scanned || ac.system == POWER_AC_UNKNOWN ? "unknown" : ac.system == POWER_AC_ONLINE ? "online" : "offline");
    return status;
}

static void report(const struct sample *a, const struct sample *b)
{
    int fd = open("/dev/cpu/0/msr", O_RDONLY | O_CLOEXEC);
    uint64_t units = msr(fd, 0x606); /* MSR_RAPL_POWER_UNIT */
    double dt = b->t - a->t, ticks = (double)(b->tsc - a->tsc);
    const char *status = battery_status();

    if (fd < 0) {
        say("init: power: no /dev/cpu/0/msr");
        return;
    }
    close(fd);
    double joule = (double)((b->energy - a->energy) & 0xFFFFFFFF) / (double)(1u << ((units >> 8) & 0x1F));
    say("init: power: idle %.0f s: package %.2f W; package C2 %.1f%% C3 %.1f%% C6 %.1f%% C7 %.1f%%; "
        "core0 C3 %.1f%% C6 %.1f%% C7 %.1f%%; %.0f interrupts/s",
        dt, joule / dt, 100 * (double)(b->pkg[0] - a->pkg[0]) / ticks,
        100 * (double)(b->pkg[1] - a->pkg[1]) / ticks, 100 * (double)(b->pkg[2] - a->pkg[2]) / ticks,
        100 * (double)(b->pkg[3] - a->pkg[3]) / ticks, 100 * (double)(b->core[0] - a->core[0]) / ticks,
        100 * (double)(b->core[1] - a->core[1]) / ticks, 100 * (double)(b->core[2] - a->core[2]) / ticks,
        (double)(b->interrupts - a->interrupts) / dt);
    if (strncmp(status, "Discharging", 11) == 0 && a->battery_uwh > 0 && b->battery_uwh > 0) {
        say("init: power: battery %.2f W (whole machine)",
            (double)(a->battery_uwh - b->battery_uwh) * 3600 / 1e6 / dt);
    } else {
        say("init: power: battery: %s", status);
    }
}

/* The number in NAME=NUMBER on the kernel command line, or 0. Debug boots
 * (unattended) use these:
 *   locachy.reboot=SECONDS     after that long since boot, save the log and
 *                           reboot (the idle power is measured until then)
 *   locachy.sleeptest=SECONDS  20 s after boot, sleep (S3) that long, woken by
 *                           the wake alarm, and measure the battery meanwhile;
 *                           the time asleep counts towards locachy.reboot
 * The kernel leaves parameters with a dot to modules, so they reach us only
 * through /proc/cmdline. */
static int cmdline_int(const char *name)
{
    char buf[1024];
    size_t len = strlen(name);

    if (base_read_text("/proc/cmdline", buf, sizeof buf) <= 0) {
        return 0;
    }
    for (char *w = strtok(buf, " \n"); w != NULL; w = strtok(NULL, " \n")) {
        if (strncmp(w, name, len) == 0 && w[len] == '=') {
            return atoi(w + len + 1);
        }
    }
    return 0;
}

/* locachy.sleeptest: sleep for seconds, woken by the wake alarm (the kernel's
 * alarm timer); then measure the idle power from now on (in *after). */
static void sleep_test(int seconds, struct sample *after)
{
    struct sample before;

    sample(&before);
    say("init: sleep test: before: battery %s", battery_status());
    int alarm = wake_alarm(seconds);
    if (alarm < 0) {
        say("init: sleep test: no wake alarm");
        sample(after);
        return;
    }
    double slept = suspend(0);
    close(alarm);
    sample(after);
    say("init: sleep test: after: battery %s", battery_status());
    if (slept > 0 && before.battery_uwh > 0 && after->battery_uwh > 0) {
        say("init: sleep test: %.0f s asleep, battery %.0f -> %.0f mWh, %.2f W (whole machine)", slept,
            before.battery_uwh / 1e3, after->battery_uwh / 1e3,
            (double)(before.battery_uwh - after->battery_uwh) * 3600 / 1e6 / slept);
    }
}

int main(void)
{
    double started = uptime();
    int kfd[MAX_KBD], pfd[8];
    int reboot_s = 0, sleeptest_s = 0;
    struct sample measured = { 0 }; /* the start of the idle measurement */

    /* Signals, read from sfd: children ending, rc.conf changed (SIGHUP), and
     * the requests to reboot (SIGTERM; SIGINT is the kernel's Ctrl+Alt+Del,
     * which it would otherwise act on at once, without syncing: only while
     * the console's keyboard is on, before console_keyboard_off or where it
     * failed; after it, process 1 sees the keys itself) and power off
     * (SIGUSR2); both without waiting for a system job (SIG_POWEROFF_NOW,
     * SIG_REBOOT_NOW). */
    sigemptyset(&handled);
    sigaddset(&handled, SIGCHLD);
    sigaddset(&handled, SIGHUP);
    sigaddset(&handled, SIGTERM);
    sigaddset(&handled, SIGINT);
    sigaddset(&handled, SIGUSR2);
    sigaddset(&handled, SIG_POWEROFF_NOW);
    sigaddset(&handled, SIG_REBOOT_NOW);
    sigprocmask(SIG_BLOCK, &handled, NULL);
    int sfd = signalfd(-1, &handled, SFD_CLOEXEC);
    reboot(RB_DISABLE_CAD);
    /* The host's environment, which everything started here inherits
     * (programs, services, containers' locachy-app): they run as root, so
     * root's home; root's runtime directory (made below, once the root is
     * mounted); the one UTF-8 locale there is. */
    setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/bin", 1);
    setenv("HOME", "/root", 1);
    setenv("XDG_RUNTIME_DIR", "/run/user/0", 1);
    setenv("LANG", "C.UTF-8", 1);

    mount_kernel_fs();
    console_keyboard_off();
    say("init: started at %.3f s", started);
    prepare_boot_storage();
    unlock_luks();
    luks_only = luks_root_dev[0] != '\0';
    resume(); /* does not return when there is a hibernated system to go back to */
    if (resume_image) {
        unlock_after_failed_resume();
    }
    measure_phase("leave-initrd");
    winmaint_try_shrink();
    boot_coldplug_end();
    /* The disks first (their drivers built in, or loaded from the initramfs
     * by prepare_boot_storage): the other drivers are modules in the root. */
    const char *data = disks();
    int rooted = data != NULL && switch_root() == 0;
    if (rooted) {
        winmaint_record_post_boot();
        /* XDG_RUNTIME_DIR, made here only: 0711, so that a container reaches
         * the sockets it is given (its display, sound) and nothing else. */
        mkdir("/run/user", 0755);
        mkdir("/run/user/0", 0711);
        if (chmod("/run/user/0", 0711) < 0) {
            say("init: chmod /run/user/0: %s", strerror(errno));
        }
        char *const sysctl[] = { "systemd-sysctl", NULL };
        int kstatus = access("/usr/lib/systemd/systemd-sysctl", X_OK) == 0 ?
                      run("/usr/lib/systemd/systemd-sysctl", sysctl, 0, NULL, 0) : 0;
        if (kstatus != 0) {
            say("init: systemd-sysctl did not apply its settings (status %d)", kstatus);
        }
        save_log();
        read_settings();
        modules_start("");
        say("init: drivers loaded at %.3f s", uptime());
        if (zram_enabled) {
            setup_zram_swap();
        }
        apply_power_profile(1);
        if (access("/usr/local/bin/settings", X_OK) == 0) {
            double t0 = uptime();
            say("init: applying settings at %.3f s", t0);
            int sstatus = run(settings_argv[0], settings_argv + 1, 0, NULL, 0);
            if (sstatus == 0) {
                say("init: settings applied at %.3f s (%.0f ms)", uptime(), (uptime() - t0) * 1000);
            } else {
                say("init: settings --apply did not finish cleanly (status %d) at %.3f s; going on", sstatus, uptime());
            }
        }
        double t0 = uptime();
        esp_mount();
        say("init: ESP checked at %.3f s (%.0f ms)", uptime(), (uptime() - t0) * 1000);
        storage_all(1);
        t0 = uptime();
        apps_init();
        say("init: applications discovered at %.3f s (%.0f ms)", uptime(), (uptime() - t0) * 1000);
    }
    say("init: opening screen at %.3f s", uptime());
    if (screen_open(rooted ? BASE_FONT : "/font.psf")) {
        console_graphics();
        screen_per_output();
        screen_describe();
        each_screen(boot_draw, rooted ? "LOCachy: starting home" : "LOCachy: no root (locachy-root)");
    }
    keys_leds(1);
    int nk = keys_open(), npfd = system_inputs(pfd, 8), npfd_boot = npfd, system_lost = 0;
    activity_open();
    /* The lid's holdoff from the start, lid_holdoff seconds on the monotonic
     * clock from boot, as logind sets it at its start (manager_startup in
     * logind.c: 0 + HoldoffTimeoutSec); closed meanwhile, it is looked at
     * when that is over. */
    lid_holdoff_until = lid_holdoff * 1e3;
    if (lid_closed()) {
        lid_check_at = lid_holdoff_until;
    }
    battery_check();
    active_at = blank_active_at = now_ms();
    say("init: keyboards: %d, power button and lid: %d, swap: %s, root: %s, esp: %s", nk, npfd,
        swap_dev[0] ? swap_dev : "none", rooted ? data : "none", esp_dev[0] ? esp_dev : "none");
    reboot_s = cmdline_int("locachy.reboot");
    sleeptest_s = cmdline_int("locachy.sleeptest");
    if (reboot_s > 0) {
        say("init: locachy.reboot: rebooting %d s after boot", reboot_s);
    }
    if (rooted && start(&home, home_argv) == 0) {
        if (!login_skip && !luks_passphrase_entered) {
            lock(); /* home waits under it (including when TPM auto-unlocked the disk) */
        }
        if (!locked) {
            arrange();
        }
    }
    if (rooted) {
        for (size_t i = 0; i < nservices; i++) {
            service_start(&services[i]);
        }
        /* A TPM 2.0 binding left for a start with Secure Boot on this
         * machine's keys (the installer's, or one Secure Boot's new keys
         * made necessary): locachy-tpm enroll --pending, submitted after the services start; its writes and
         * rebuild belong to the single system job queue; it waits again when
         * those keys are not on. */
        if (access("/var/lib/locachy/tpm-pending", F_OK) == 0 && access("/usr/local/bin/locachy-tpm", X_OK) == 0) {
            char *const tpm[] = { "locachy-tpm", "enroll", "--pending", "--submit-only", NULL };
            pid_t tpid = spawn("/usr/local/bin/locachy-tpm", tpm, SPAWN_SESSION | SPAWN_LOG, NULL, "PYTHONUNBUFFERED", "1");
            say("init: a TPM binding waits: locachy-tpm enroll --pending (pid %d)", (int)tpid);
        }
        /* Post-boot Maintenance Windows hooks: finalize an offline shrink
         * (format p4, record state.json, rebuild lean initramfs) and enforce
         * Layer-1/Layer-4 boot protection (strip p4 BOOTX64.EFI and keep
         * LOCachy first in BootOrder) when a maintenance partition is present. */
        if (access("/usr/local/bin/locachy-winmaint", X_OK) == 0 &&
            (access("/run/winmaint-shrink.status", F_OK) == 0 ||
             access("/var/lib/locachy/winmaint/state.json", F_OK) == 0)) {
            char *const winmaint[] = { "locachy-winmaint",
                                       access("/run/winmaint-shrink.status", F_OK) == 0 ? "finalize-create" : "boot-guard",
                                       NULL };
            pid_t wpid = spawn("/usr/local/bin/locachy-winmaint", winmaint, SPAWN_SESSION | SPAWN_LOG, NULL,
                               "PYTHONUNBUFFERED", "1");
            if (wpid > 0) {
                say("init: winmaint post-boot check started (pid %d)", (int)wpid);
            }
        }
    }

    for (;;) {
        /* signals, system inputs, keyboards, activity, home, lock, tasks,
         * desktop watch, uevents, jobs, drain, app watches/ready_fd */
        struct pollfd p[1 + 8 + MAX_KBD + MAX_ACTIVITY + 3 + MAX_TASKS * MAX_DEPTH + 4 + APPS_POLL_MAX];
        struct frame *who[sizeof p / sizeof p[0]];
        int n = 0;
        /* POLL_ADD: one more descriptor, for frame f_ (NULL: process 1's own); its index */
#define POLL_ADD(fd_, f_) (who[n] = (f_), p[n] = (struct pollfd){ .fd = (fd_), .events = POLLIN }, n++)
        int signal_j = POLL_ADD(sfd, NULL); /* SIGCHLD, SIGHUP, SIGTERM, SIGINT, SIGUSR2, SIG_POWEROFF_NOW, SIG_REBOOT_NOW */
        for (int i = 0; i < npfd; i++) {
            POLL_ADD(pfd[i], NULL);
        }
        int nkfd = keys_fds(kfd, MAX_KBD);
        for (int i = 0; i < nkfd; i++) {
            POLL_ADD(kfd[i], NULL);
        }
        /* Poll afd[] only when idle-lock, idle-blank, or grace/wake requires it:
         * never while the shared display owns the screen (unless blanked/grace),
         * and never during the brief post-activity cooldown window. */
        double loop_now = now_ms();
        int grace_active = locked && lock_grace_until >= 0 && loop_now < lock_grace_until;
        int afd_urgent = direct_dark || shared_dark || grace_active;
        int afd_wanted = afd_urgent ||
                         (!locked && display_front == NULL &&
                          ((auto_lock && lock_after > 0) || blank_after > 0));
        int afd_poll = 0;
        if (!afd_wanted) {
            afd_state = AFD_OFF;
            afd_rearm_at = -1;
        } else if (afd_urgent) {
            if (afd_state == AFD_OFF) activity_drain();
            afd_rearm_at = -1;
            afd_state = AFD_ARMED;
            afd_poll = 1;
        } else if (afd_state == AFD_OFF) {
            activity_drain();
            afd_rearm_at = -1;
            afd_state = AFD_ARMED;
            afd_poll = 1;
        } else if (afd_state == AFD_COOLDOWN) {
            if (afd_rearm_at < 0 || loop_now >= afd_rearm_at) {
                afd_rearm_at = -1;
                afd_state = AFD_ARMED;
                if (activity_drain()) {
                    input_seen();
                }
                if (afd_state == AFD_ARMED) afd_poll = 1;
            }
        } else {
            afd_poll = 1;
        }
        int activity_j = n; /* [activity_j, activity_end): input, to see that there is some */
        if (afd_poll) {
            for (size_t i = 0; i < nafd; i++) {
                POLL_ADD(afd[i], NULL);
            }
        }
        int activity_end = n;
        if (home.pid != 0) {
            POLL_ADD(home.ctl, &home);
        }
        if (locker.pid != 0) {
            POLL_ADD(locker.ctl, &locker);
        }
        for (int i = 0; i < MAX_TASKS; i++) {
            for (int d = 0; d < tasks[i].depth; d++) {
                POLL_ADD(tasks[i].f[d].ctl, &tasks[i].f[d]);
            }
        }
        int desktop_j = desktop_watch >= 0 ? POLL_ADD(desktop_watch, NULL) : -1;
        int uevent_j = modules_fd() >= 0 ? POLL_ADD(modules_fd(), NULL) : -1; /* devices that appear: their drivers */
        int jobs_j = jobs_watch >= 0 ? POLL_ADD(jobs_watch, NULL) : -1; /* a waiting shutdown: job cgroups changed */
        int drain_j = drain_fd >= 0 ? POLL_ADD(drain_fd, NULL) : -1;    /* a waiting shutdown: the drain answer */
        int apps_j = n, apps_n = 0;
        apps_n = apps_poll_fds(p + n, APPS_POLL_MAX);
        for (int i = 0; i < apps_n; i++) who[n + i] = NULL;
        n += apps_n;
        /* Wake up for the next timed thing: a service to start again, the
         * idle measurement, the debug reboot, the lid's second look, the
         * critical battery's action and its fallback look, a waiting
         * shutdown's look, activity cooldown expiry, or an app deadline. */
        double next = -1;
        double timers[] = { display_pending ? display_refresh_at : -1, lock_start_at, lid_check_at, battery_act_at,
                            battery_check_at, shutdown_at, afd_state == AFD_COOLDOWN ? afd_rearm_at : -1,
                            idle_lock_at(), idle_blank_at() };
        for (size_t i = 0; i < nservices + sizeof timers / sizeof *timers; i++) {
            double at = i >= nservices ? timers[i - nservices] :
                        services[i].pid == 0 && !services[i].retiring ? services[i].restart_at : -1;
            if (at >= 0 && (next < 0 || at < next)) next = at;
        }
        if (reboot_s > 0) {
            double at = now_ms() + ((measured.t == 0 ? MEASURE_FROM : reboot_s) - uptime()) * 1e3;
            if (next < 0 || at < next) {
                next = at;
            }
        }
        int timeout = next < 0 ? -1 : next > now_ms() ? (int)(next - now_ms()) + 1 : 0;
        int aw = apps_wait_ms();
        if (aw >= 0 && (timeout < 0 || aw < timeout)) {
            timeout = aw;
        }
        if (display_sync_due || apps_publish_due) timeout = 0;
        int ready = poll(p, (nfds_t)n, timeout);
        if (refresh_display()) {
            continue; /* take_back consumed control messages: rebuild poll */
        }
        int apps_changed = 0;
        if (ready > 0 && desktop_j >= 0 && p[desktop_j].revents) {
            struct task *t = shared_display_task();
            if (t && t->f[0].display_retained) apps_changed = desktop_watch_refresh(&t->f[0]) > 0;
            display_sync_due = 1;
        }
        int apps_fd_ready = 0;
        if (ready > 0 && apps_n > 0) {
            for (int i = 0; i < apps_n; i++) {
                if (p[apps_j + i].revents) {
                    apps_fd_ready = 1;
                    break;
                }
            }
        }
        if (apps_fd_ready || apps_busy() || display_sync_due || apps_publish_due) {
            int busy_before = apps_busy();
            apps_tick();
            if (apps_fd_ready || busy_before != apps_busy()) {
                display_sync_due = 1;
            }
            apps_publish(); /* the bar's container states, as this tick left them */
        }
        /* Event-driven display sync: run when app/desktop/task state changed,
         * and always clear display_sync_due so poll(timeout=0) can never spin
         * while an app operation is still pending (apps_wait_ms() / ready_fd
         * / SIGCHLD will wake us when it finishes). */
        if (display_sync_due || apps_changed) {
            display_sync_due = 0;
            if (desktop_watch >= 0 || ready == 0 || !apps_busy() || shared_display_task() == NULL) {
                if (sync_display(apps_changed)) continue;
            }
        }
        for (size_t i = 0; i < nservices; i++) {
            if (service_due(&services[i], now_ms())) {
                service_start(&services[i]);
            }
        }
        if (locked && locker.pid == 0 && lock_start_at >= 0 && lock_start_at <= now_ms()) {
            lock_start();
            continue;
        }
        if (lid_check_at >= 0 && lid_check_at <= now_ms()) {
            lid_check_at = -1;
            lid_changed(0);
            continue;
        }
        if (battery_act_at >= 0 && battery_act_at <= now_ms()) {
            battery_act();
            continue;
        }
        if (battery_check_at >= 0 && battery_check_at <= now_ms()) {
            battery_check();
            continue;
        }
        if (shutdown_at >= 0 && shutdown_at <= now_ms()) {
            shutdown_look();
            continue;
        }
        /* Drain ready input/control messages before acting on idle timeouts.
         * This includes compositor activity and an extended-display hold. */
        if (ready == 0) {
            if (afd_state == AFD_COOLDOWN && afd_rearm_at >= 0 && now_ms() >= afd_rearm_at) {
                afd_rearm_at = -1;
                afd_state = AFD_ARMED;
                if (activity_drain()) {
                    input_seen();
                }
            }
            if (idle_lock_check()) continue;
            idle_blank_check();
        }
        if (reboot_s > 0 && measured.t == 0 && uptime() >= MEASURE_FROM) {
            if (sleeptest_s > 0) {
                sleep_test(sleeptest_s, &measured);
            } else {
                sample(&measured);
            }
            continue;
        }
        if (reboot_s > 0 && measured.t != 0 && uptime() >= reboot_s) {
            struct sample end;
            sample(&end);
            report(&measured, &end);
            say("init: locachy.reboot: rebooting now");
            reboot_s = 0; /* asked once: a system job that runs is waited for */
            restart();
        }
        if (ready <= 0) {
            continue;
        }
        /* Handle one ready fd, then poll again: handling it can change
         * which fds there are. */
        for (int j = 0; j < n; j++) {
            if (j == signal_j) {
                struct signalfd_siginfo si;
                if ((p[j].revents & POLLIN) && read(sfd, &si, sizeof si) == sizeof si) {
                    if (si.ssi_signo == SIGCHLD) {
                        reap();
                    } else if (si.ssi_signo == SIGHUP) {
                        if (rooted) {
                            read_settings();
                            if (zram_enabled && !zram_active) {
                                setup_zram_swap();
                            } else if (!zram_enabled && zram_active) {
                                teardown_zram_swap("rc.conf zram=0");
                            }
                            battery_check(); /* battery_critical: its trip points */
                            apply_power_profile(1);
                        }
                    } else if (si.ssi_signo == SIGTERM) {
                        restart();
                    } else if (si.ssi_signo == SIGINT) {
                        person_asked(RB_AUTOBOOT); /* the kernel's Ctrl+Alt+Del */
                    } else if (si.ssi_signo == SIGUSR2) {
                        power_off();
                    } else if (si.ssi_signo == SIG_POWEROFF_NOW || si.ssi_signo == SIG_REBOOT_NOW) {
                        shutdown_request(si.ssi_signo == SIG_POWEROFF_NOW ? RB_POWER_OFF : RB_AUTOBOOT, 1, -1);
                    }
                    break;
                }
                continue;
            }
            if (j == desktop_j) continue; /* already handled before control messages */
            if (j >= apps_j && j < apps_j + apps_n) continue; /* already handled via apps_tick() */
            if (j == jobs_j) {
                if (p[j].revents & POLLIN) {
                    shutdown_look();
                    break;
                }
                continue;
            }
            if (j == drain_j) {
                if (p[j].revents & (POLLIN | POLLHUP | POLLERR)) {
                    shutdown_look();
                    break;
                }
                continue;
            }
            if (j == uevent_j) {
                if (p[j].revents & POLLIN) {
                    int events = modules_event();
                    int input_ev = modules_input_changed();
                    if (events & MODULES_DISPLAY) display_changed();
                    /* Refresh input descriptors only on input or display uevents,
                     * not on routine battery/network/block uevents. */
                    if ((input_ev || (events & MODULES_DISPLAY)) && input_refresh()) {
                        input_seen();
                    }
                    int lid_again = 0;
                    if (system_lost && (input_ev || (events & MODULES_DISPLAY))) {
                        for (int i = 0; i < npfd; i++) close(pfd[i]);
                        npfd = system_inputs(pfd, 8);
                        system_lost = npfd < npfd_boot;
                        lid_again = nlid > 0; /* logind checks a new one's switches */
                    }
                    /* With the lid closed, a screen gone (or come) decides
                     * again whether the machine is docked. */
                    if ((lid_again || (events & MODULES_DISPLAY)) && lid_closed()) {
                        lid_changed(0);
                    }
                    if (events & MODULES_POWER) {
                        battery_check();
                        apply_power_profile(0);
                    }
                    break;
                }
                continue;
            }
            if (who[j] != NULL && (p[j].revents & (POLLIN | POLLHUP | POLLERR))) {
                message(who[j]);
                break;
            }
            if (who[j] == NULL && j >= 1 && j <= npfd && (p[j].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                /* A system input gone (unplugged, its driver unbound): a
                 * dead evdev file polls POLLHUP|POLLERR for ever
                 * (evdev_poll), so it is closed; uevents look for such
                 * devices again until as many are back. */
                int k = j - 1;
                say("init: a power button, home key or lid device has gone");
                for (int i = 0; i < nlid; i++) { /* no longer a lid either */
                    if (lid_fds[i] == pfd[k]) lid_fds[i--] = lid_fds[--nlid];
                }
                close(pfd[k]);
                memmove(pfd + k, pfd + k + 1, (size_t)(npfd - k - 1) * sizeof *pfd);
                npfd--;
                system_lost = 1;
                break;
            }
            if (who[j] == NULL && j <= npfd && (p[j].revents & POLLIN)) { /* 1..npfd: system inputs */
                /* All that is queued (evdev_read gives as much as fits):
                 * the lid by its level after them, never by an old edge. */
                struct input_event ev[64];
                ssize_t got = read(p[j].fd, ev, sizeof ev);
                int lid = 0, closing = 0, saw_key = 0;
                for (ssize_t k = 0; got > 0 && k < got / (ssize_t)sizeof *ev; k++) {
                    if (ev[k].type == EV_KEY && ev[k].code == KEY_POWER && ev[k].value == 1) {
                        person_asked(RB_POWER_OFF); /* "init: power button" */
                    } else if (ev[k].type == EV_KEY && ev[k].value == 1 && keys_alone_action(ev[k].code) == K_HOME) {
                        saw_key = 1;
                        if (!locked && !frame_holding(focused())) {
                            say("init: key_home key %d -> home", ev[k].code);
                            go_home(focus_place);
                        }
                    } else if (ev[k].type == EV_KEY && ev[k].code != KEY_POWER && ev[k].value == 1) {
                        saw_key = 1;
                    } else if (ev[k].type == EV_SW && ev[k].code == SW_LID) {
                        lid = 1;
                        closing |= ev[k].value == 1;
                    }
                }
                if (saw_key) {
                    input_seen();
                }
                if (lid) {
                    lid_changed(closing);
                }
                break;
            }
            if (j > npfd && j < activity_j && (p[j].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                if (input_refresh()) input_seen();
                break;
            }
            if (j >= activity_j && j < activity_end && p[j].revents) {
                if (p[j].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    if (input_refresh()) input_seen(); /* the device has gone */
                } else {
                    char events[64 * sizeof(struct input_event)];
                    while (read(p[j].fd, events, sizeof events) > 0) {
                    }
                    input_seen();
                }
                break;
            }
            if (who[j] == NULL && (p[j].revents & POLLIN)) {
                keyboard_action(keys_event(p[j].fd));
                break;
            }
        }
    }
}
