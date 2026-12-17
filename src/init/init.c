/*
 * LOCachy process 1. From the initramfs it activates labelled swap, unlocks
 * and mounts the root, and moves the system filesystems. On the root it loads
 * drivers, starts configured services, and keeps the kernel log.
 *
 * Each task is a stack of programs, with home under every unassigned screen.
 * A program with a screen owns its DRM lease; the last pressed screen gets
 * the keyboard, the hovered screen gets the pointer, and the built-in panel
 * gets direct touch and pen input. The shared compositor and the lock can
 * take every screen. Other programs freeze, with reclaim deferred until the
 * next program has its screens. The seat translates release/take to the seatd
 * protocol. Leases and input are reclaimed even if a peer does not reply.
 *
 * Home opens or kills tasks; a program can call another on its stack, then
 * receives its return status. Super+Esc goes home without ending the task,
 * and a switch request cycles tasks on that screen. A retained desktop can
 * close itself only when it is the current seat and its apps are stopped.
 *
 * The lock owns the displays until its program exits successfully after PAM
 * authentication. Services run independently of screen focus and are
 * reconciled on SIGHUP. Reboot (SIGTERM) and power-off (SIGUSR2) wait for any
 * system job unless forced. Process 1 logs failures and keeps running.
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
#include <strings.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <signal.h>
#include <stddef.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"
#include "duress.h"
#include "apps.h"
#include "exec.h"
#include "labwc-config.h"
#include "power-supply.h"
#include "file-io.h" /* base_read_line, base_read_text, base_read_ll */
#include "session.h"
#include "jobs.h" /* local cgroup scan and job kind; draining is nonblocking */
#include "monitor-layout.h"
#include "osk.h"

#define FG    0xD0D0D0
#define BG    0x000000
#define MAX_TASKS 8
#define MAX_DEPTH 6
#define MAX_KBD 12
#ifndef CGROUP
#define CGROUP "/sys/fs/cgroup"
#endif
#ifndef DESKTOP_RUNTIME
#define DESKTOP_RUNTIME "/run/user/0"
#endif
#ifndef X11_TMP
#define X11_TMP "/tmp"
#endif
#define MIB (1024.0 * 1024.0)

struct frame {
    char name[32];          /* the program and its first argument, for people */
    pid_t pid;              /* 0: empty */
    int ctl;                /* our end of its control socket */
    int reaped, status;     /* waited for already (by reap), and how it ended */
    int frozen;
    long long reclaim_bytes; /* pending memory.reclaim; zero after launch or cancellation */
    pid_t reclaim_pid;      /* background reclaim helper child, if any */
    int holding;            /* base_session_hold: live link, not frozen */
    int caps_owned;         /* negotiated Caps Lock owned by this live link */
    double stop_deadline;   /* ms: lid close stopping this frame; 0: not stopping */
    int stop_killed;        /* escalated to cgroup.kill after stop_deadline */
    int seat;               /* locachy-seat exclusive DRM-master compositor */
    int shared_display;     /* release display without freezing shared infrastructure */
    int display_ready, display_retained, display_bar_lost, x11_display;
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
    double release_deadline; /* ms: non-blocking release timeout; 0: not releasing */
    int release_freeze;      /* park the frame after release */
    char pointer_paths[64][POINTER_PATH];
    char cgroup[48];
};

struct task {
    char key[128];          /* task key, normally the joined argv */
    char open_key[128];     /* joined argv for tasks started with an explicit key */
    struct frame f[MAX_DEPTH];
    int depth;              /* 0: no task in this slot */
};

struct service {
    char command[256];
    pid_t pid;              /* 0: not running */
    pid_t tree;             /* its session and group (its pid at its start): what it runs; 0: never ran */
    double restart_at;      /* when to start it again, monotonic ms */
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
static char boot_session[16] = "home";
static int rooted, boot_session_done;
static void boot_session_start(void);
static int auto_lock = 1;          /* rc.conf auto_lock="0": no automatic lock (lid, sleep, idle) */
static int lock_after;       /* rc.conf lock_after (minutes), in s: locked after that
                                    * long without input; 0: never */
static double active_at;           /* the last input (ms) */
static int blank_after;             /* seconds; 0 if automatic display-off is disabled */
static double blank_active_at;      /* activity or display-off setting change (ms) */
static int blank_tried, direct_dark, shared_dark, lock_in_dark;
static int lock_due;               /* lock_after ran out while a live link held a screen:
                                    * locked once it no longer does (idle_lock_at) */
static int lock_grace;         /* rc.conf lock_grace (seconds): after an idle lock, input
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
static int tablet_sw_fds[4], ntablet_sw; /* system inputs with SW_TABLET_MODE */
static int lid_wakes_from_disk = 1; /* until the closed lid wakes it from hibernation */
static int hibernate_after = 30; /* seconds asleep with the lid closed (config) */
static int lid_holdoff = 30;     /* seconds after boot and each sleep the lid only locks (config) */
static double lid_holdoff_until; /* monotonic ms: until then the lid only locks */
static double lid_check_at = -1; /* ms: the lid's level is looked at once then (a holdoff's end) */
static double hibernate_at = -1; /* s (CLOCK_BOOTTIME): the lid-closed sleep hibernates then; -1: none */
static int suspend_failures;     /* sleeps in a row the kernel refused (write "mem" failed) */
static char mem_sleep[8];        /* rc.conf (a machine profile) mem_sleep; "": the kernel's mode */
static char power_profile[16] = "auto"; /* rc.conf power_profile: auto, power, balanced, performance */
static char power_button[16] = "poweroff";
static char power_profile_applied[16];  /* effective profile last written to sysfs */
static int power_ac_applied = -1;       /* last AC/battery state applied (0: battery, 1: AC) */
static int zram_enabled = 1;            /* rc.conf zram: "1" (default) on, "0" off */
static int zram_active;                 /* 1 if /dev/zram0 swap is currently active */
static int battery_critical = 5; /* percent: on battery at or below it, hibernate or power off (config) */
static double battery_act_at = -1;   /* ms: the critical battery's action, unless power comes back */
static int battery_notified;
static double battery_check_at = -1; /* ms: retry the warning or check batteries without a trip point */
static int shutdown_how = -1;        /* RB_POWER_OFF, RB_AUTOBOOT: asked for, waiting for a system job */
static int restart_asked;            /* Ctrl+Alt+Del: a question on process 1's screen, Y or N */
static int shutdown_shown;           /* the screens are process 1's */
static int shown_job = -1;           /* the job its screen names (0: none runs) */
static double shutdown_at = -1;      /* ms: shutdown_look is due then */
/* Tablet mode state machine (Rule 3.6): one authoritative tablet_active state,
 * one derived suppression state and one derived lid-ignore state. */
#ifndef TABLET_STATE_FILE
#define TABLET_STATE_FILE TABLET_STATE
#endif
#ifndef IIO_DEVICES_DIR
#define IIO_DEVICES_DIR "/sys/bus/iio/devices"
#endif
#ifndef MONITOR_RUNTIME_DIR
#define MONITOR_RUNTIME_DIR "/run/locachy"
#endif
enum tablet_input_policy { TABLET_INPUT_OFF = 0, TABLET_INPUT_TABLET = 1, TABLET_INPUT_ON = 2 };
enum tablet_event {
    TABLET_EV_SWITCH_OFF,
    TABLET_EV_SWITCH_ON,
    TABLET_EV_CMD_OFF,
    TABLET_EV_CMD_ON,
    TABLET_EV_CMD_TOGGLE,
    TABLET_EV_RECOMPUTE,
};
struct tablet_state {
    int active;       /* tablet="0"|"1" */
    int has_switch;   /* at least one SW_TABLET_MODE input device exists */
    int has_accel;    /* at least one IIO in_accel_x_raw exists */
    enum tablet_input_policy input_policy; /* rc.conf tablet_disable_input */
    int ignore_lid;   /* rc.conf tablet_ignore_lid */
};
struct tablet_derived {
    int capable;         /* has_switch || has_accel */
    int suppress_now;    /* input_policy == ON || (input_policy == TABLET && active) */
    int ignore_lid_now;  /* ignore_lid && active */
};
static struct tablet_state tablet = { .input_policy = TABLET_INPUT_TABLET };
static struct tablet_derived tablet_last;
static int tablet_state_written, tablet_written_active, tablet_written_capable;
static struct input_match_list internal_inputs;
#define MAX_SUPPRESSED 16
struct suppressed_dev {
    int fd;
    int grabbed;      /* 1: EVIOCGRAB held; 0: deferred until keys are up */
    char path[32];
};
static struct suppressed_dev suppressed[MAX_SUPPRESSED];
static int nsuppressed;
/* Non-blocking handoff / pre-sleep lock state (Rule 4.3: PID 1 never waits on a client). */
enum pending_sleep_kind { SLEEP_NONE, SLEEP_LID, SLEEP_BATTERY, SLEEP_REQUEST };
static int request_sleep(const char *who, char *err, size_t err_size);
#define POWER_CLIENTS 4
static int power_listen_fd = -1, power_fds[POWER_CLIENTS] = { -1, -1, -1, -1 };
static unsigned power_subscribed;
static int in_main_loop;             /* 1 while PID 1's event loop drives async transitions */
enum handoff_pending { HANDOFF_NONE, HANDOFF_ARRANGE, HANDOFF_REFRESH };
static enum handoff_pending arrange_pending; /* bit set: queued continuations, refresh first */
static enum pending_sleep_kind pending_sleep;
static double pending_lock_deadline = -1; /* ms: LOCK_WAIT_MS deadline for pending_sleep */
static struct service *services;
static size_t nservices;
static sigset_t handled;    /* signals read by PID 1 and unblocked in its children */

/* Power and frame teardown writes also run through the fixtures' open/write doubles. */
static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, text, strlen(text));
    close(fd);
    return n < 0 ? -1 : 0;
}

/* cgroup.kill of f's cgroup: everything in it ends, frozen or not. */
static void frame_kill(const struct frame *f)
{
    char path[96];

    snprintf(path, sizeof path, "%s/cgroup.kill", f->cgroup);
    write_file(path, "1");
}

#define SPAWN_SESSION BASE_CHILD_SESSION /* a session and process group of its own */
#define SPAWN_LOG 4u     /* stdout and stderr to the kernel's log (/dev/kmsg) */
#define SPAWN_QUIET 8u   /* stdout and stderr to /dev/null */

/* /dev/kmsg may not be available in the initramfs; keep inherited output
 * in that case, so the helper's diagnostics still reach the console. */
static int helper_output(unsigned how)
{
    int fd = how & SPAWN_LOG ? open("/dev/kmsg", O_WRONLY | O_CLOEXEC) : -1;
    return fd >= 0 ? fd : how & SPAWN_QUIET ? BASE_FD_NULL : BASE_FD_INHERIT;
}

/* Keep these children in process 1's asynchronous reaper, including services
 * and the parallel sleep/shutdown hooks. */
static pid_t spawn(const char *path, char *const argv[], unsigned how,
                   const char *env_name, const char *env_value)
{
    int out = helper_output(how);
    struct base_child_setup setup = {
        .fd = { BASE_FD_NULL, out, out }, .flags = how & SPAWN_SESSION,
        .unblock = &handled, .env_name = env_name, .env_value = env_value,
    };
    pid_t pid = base_child_spawn(path, argv, &setup);
    if (pid < 0) say("init: %s: fork: %s", argv[0], strerror(errno));
    if (out >= 0) close(out);
    return pid;
}

/* Raw input (no extra newline), never the console. No deadline for offline
 * tools that must finish (the offline shrink and storage mount). */
static int run(const char *path, char *const argv[], unsigned how, const char *in, int max_ms)
{
    int out = helper_output(how);
    const struct base_fd_map map[] = { { out, STDOUT_FILENO }, { out, STDERR_FILENO },
                                      { BASE_FD_NULL, STDIN_FILENO } };
    sigset_t mask;
    sigemptyset(&mask);
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + max_ms };
    struct base_child_spec child = {
        .path = path, .argv = argv, .flags = how & SPAWN_SESSION, .mask = &mask,
        .map = map, .nmaps = in ? 2 : 3, .input = in, .input_len = in ? strlen(in) : 0,
        .deadline = max_ms > 0 ? &deadline : NULL,
    };
    int rc = base_child_run(&child);
    if (rc < 0) {
        if (errno == ETIMEDOUT) say("init: %s timed out after %d ms; sent SIGKILL", argv[0], max_ms);
        else say("init: %s: %s", argv[0], strerror(errno));
    } else if (rc >= 128) {
        say("init: %s failed (status %d)", argv[0], rc);
    }
    if (out >= 0) close(out);
    return rc;
}

#define EFIVARS "/sys/firmware/efi/efivars"

static void mount_system_fs(int rooted)
{
    static const struct {
        const char *what, *where, *type, *options, *requires;
        unsigned long flags;
        int rooted;
    } fs[] = {
        { "devtmpfs", "/dev", "devtmpfs", NULL, NULL, MS_NOSUID, 0 },
        { "proc", "/proc", "proc", NULL, NULL, MS_NOSUID | MS_NODEV | MS_NOEXEC, 0 },
        { "sysfs", "/sys", "sysfs", NULL, NULL, MS_NOSUID | MS_NODEV | MS_NOEXEC, 0 },
        { "cgroup2", CGROUP, "cgroup2", NULL, NULL, MS_NOSUID | MS_NODEV | MS_NOEXEC, 0 },
        { "devpts", "/dev/pts", "devpts", "mode=0620,gid=5", NULL, MS_NOSUID | MS_NOEXEC, 1 },
        { "shm", "/dev/shm", "tmpfs", "mode=1777", NULL, MS_NOSUID | MS_NODEV, 1 },
        { "run", "/run", "tmpfs", "mode=0755", NULL, MS_NOSUID | MS_NODEV, 1 },
        { "tmp", "/tmp", "tmpfs", "mode=1777", NULL, MS_NOSUID | MS_NODEV, 1 },
        { "efivarfs", EFIVARS, "efivarfs", NULL, "/sys/firmware/efi", MS_NOSUID | MS_NODEV | MS_NOEXEC, 1 },
    };
    for (size_t i = 0; i < sizeof fs / sizeof fs[0]; i++) {
        if (fs[i].rooted != rooted || (fs[i].requires && access(fs[i].requires, F_OK) < 0)) continue;
        if (rooted) mkdir(fs[i].where, 0755);
        if (mount(fs[i].what, fs[i].where, fs[i].type, fs[i].flags, fs[i].options) < 0)
            say("init: mount %s: %s", fs[i].where, strerror(errno));
    }
    if (rooted && base_sticky_dir(X11_TMP "/.X11-unix") < 0)
        say("init: cannot prepare " X11_TMP "/.X11-unix: %s", strerror(errno));
    if (!rooted && base_write_file(AT_FDCWD, CGROUP "/cgroup.subtree_control", "+memory") < 0)
        say("init: cannot enable the memory controller: %s", strerror(errno));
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

static void console_graphics(void)
{
    if (console_vt >= 0 && ioctl(console_vt, KDSETMODE, KD_GRAPHICS) < 0)
        say("init: console KD_GRAPHICS: %s", strerror(errno));
}

static int ctrl_alt_del(int key)
{
    return key == K_DEL &&
           (keys_modifiers() & (KEYS_CTRL | KEYS_ALT | KEYS_SHIFT | KEYS_META)) == (KEYS_CTRL | KEYS_ALT);
}

/* A byte signature or the NUL-terminated text in a 16-byte label field. */
static int block_matches(const char *dev, off_t offset, const char *sig, int label)
{
    char buf[17] = { 0 };
    size_t len = label ? sizeof buf - 1 : strlen(sig);
    int fd = len < sizeof buf ? open(dev, O_RDONLY | O_CLOEXEC) : -1;
    ssize_t n = fd < 0 ? -1 : pread(fd, buf, len, offset);
    if (fd >= 0) close(fd);
    return n == (ssize_t)len && (label ? strcmp(buf, sig) == 0 : memcmp(buf, sig, len) == 0);
}

/* Call fn("/dev/NAME") for every block device in /sys/class/block (SATA,
 * NVMe, virtio, MMC, and unlocked dm-crypt mapper devices), falling back to
 * /dev/sd[a-h][1-15] when sysfs is empty. */
static void each_block_dev(int (*fn)(const char *dev))
{
    DIR *d = opendir("/sys/class/block");
    int seen = 0;
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.') continue;
        char dev[64];
        snprintf(dev, sizeof dev, "/dev/%.56s", e->d_name);
        if (access(dev, F_OK) == 0) {
            seen = 1;
            if (fn(dev)) { closedir(d); return; }
        }
    }
    if (d) closedir(d);
    if (seen) return;
    for (char c = 'a'; c <= 'h'; c++) {
        for (int part = 0; part <= 15; part++) {
            char dev[16];
            snprintf(dev, sizeof dev, part ? "/dev/sd%c%d" : "/dev/sd%c", c, part);
            if (access(dev, F_OK) != 0) { if (part == 0) break; continue; }
            if (fn(dev)) return;
        }
    }
}

static char luks_root_dev[64], luks_swap_dev[64];
static int luks_only;

/* Whether dev (/dev/NAME) is the device-mapper device named name. */
static int is_mapper(const char *dev, const char *name)
{
    char sys[128], buf[64];
    snprintf(sys, sizeof sys, "/sys/class/block/%.64s/dm/name", dev + 5);
    return base_read_line(sys, buf, sizeof buf) >= 0 && strcmp(buf, name) == 0;
}

static pid_t coldplug_pid = -1;
static int coldplug_settled = -1;

static void boot_coldplug_start(void)
{
    struct utsname u;
    char index[160];
    int settled[2];
    if (uname(&u) < 0) { say("init: uname: %s; no drivers loaded before the root", strerror(errno)); return; }
    snprintf(index, sizeof index, "/lib/modules/%.64s/modules.dep", u.release);
    if (access(index, R_OK) != 0) {
        say("init: no module index in the initramfs (%s): only built-in drivers find the root", index);
        return;
    }
    if (pipe2(settled, O_CLOEXEC) < 0) {
        say("init: cannot start loading the initramfs's drivers: pipe: %s", strerror(errno));
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(settled[0]);
        int started = modules_start("");
        if (write(settled[1], "1", 1) != 1) _exit(1);
        close(settled[1]);
        if (started != 0) _exit(1);
        struct pollfd p = { .fd = modules_fd(), .events = POLLIN };
        while (p.fd >= 0) {
            if (poll(&p, 1, -1) > 0) (void)modules_event();
            else if (errno != EINTR) break;
        }
        _exit(0);
    }
    close(settled[1]);
    if (pid < 0) {
        say("init: cannot start loading the initramfs's drivers: %s", strerror(errno));
        close(settled[0]);
        return;
    }
    coldplug_pid = pid;
    coldplug_settled = settled[0];
}

/* These probes identify a candidate; the caller decides whether its mapper
 * and boot authorization permit mounting it. */
enum volume_kind { VOLUME_UNKNOWN, VOLUME_ROOT, VOLUME_LUKS_ROOT, VOLUME_LUKS_SWAP };

static enum volume_kind probe_volume(const char *dev, enum volume_kind kind)
{
    if (kind == VOLUME_ROOT) {
        return block_matches(dev, 1080, "\x53\xEF", 0) && block_matches(dev, 1144, "locachy-root", 1) ? kind : VOLUME_UNKNOWN;
    }
    char label[49];
    if (luks2_label(dev, label, sizeof label) != 0) return VOLUME_UNKNOWN;
    if (strcmp(label, "locachy-crypt") == 0) return VOLUME_LUKS_ROOT;
    return strcmp(label, "locachy-swap-crypt") == 0 ? VOLUME_LUKS_SWAP : VOLUME_UNKNOWN;
}

static int boot_dev_ready;

static int check_boot_dev(const char *dev)
{
    if (probe_volume(dev, VOLUME_ROOT) || probe_volume(dev, VOLUME_LUKS_ROOT) == VOLUME_LUKS_ROOT) {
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
    const double began = base_monotonic_ms(), deadline = began + 10000;
    int waiting = 0;
    for (;;) {
        boot_dev_ready = 0;
        each_block_dev(check_boot_dev);
        if (boot_dev_ready) {
            if (waiting) say("init: boot storage ready after %.3f s", (base_monotonic_ms() - began) / 1e3);
            break;
        }
        int left = (int)(deadline - base_monotonic_ms());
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
    enum volume_kind kind = probe_volume(dev, VOLUME_LUKS_ROOT);
    char *path = kind == VOLUME_LUKS_ROOT ? luks_root_dev : kind == VOLUME_LUKS_SWAP ? luks_swap_dev : NULL;
    if (path && !path[0]) snprintf(path, sizeof luks_root_dev, "%s", dev);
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
/* The extracted unlock test supplies this adapter to avoid making TPM nodes. */
static void ensure_char_node_from_sysfs(const char *path, const char *sys_dev)
{
    node_from_sysfs(path, sys_dev, S_IFCHR);
}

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
    if (run(cryptsetup, (char *const *)argv, 0, pass, 0) == 0) {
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
    char *const argv[] = { "cryptsetup", "luksDump", "--dump-json-metadata", (char *)dev, NULL };
    const struct base_child_spec child = {
        .path = cryptsetup, .argv = argv, .flags = BASE_CHILD_DEFAULT_NULL,
        .out = { .buf = json, .cap = sizeof json },
    };
    return base_child_run(&child) == 0 &&
           (strstr(json, "\"systemd-tpm2\"") != NULL || strstr(json, "\"locachy-tpm12\"") != NULL);
}

/* The boot phases a TPM 2.0 key may be sealed to, measured into PCR 11 by
 * systemd-pcrextend as systemd's systemd-pcrphase-initrd.service does. A key
 * bound to the boot image's signed enter-initrd value (locachy-boot,
 * locachy-tpm) opens between the two only: here, before the root is the root
 * or a hibernated system is back, never in the running system. Without a
 * TPM 2.0 or the tool nothing is measured. */
#define PCREXTEND "/usr/lib/systemd/systemd-pcrextend"
static int phase_entered, phase_left, efivars_here;

static void measure_phase(const char *word)
{
    int leaving = strcmp(word, "leave-initrd") == 0;
    if ((leaving ? phase_left || !phase_entered : phase_entered) || access(PCREXTEND, X_OK) != 0 ||
        access("/dev/tpmrm0", F_OK) != 0)
        return;
    *(leaving ? &phase_left : &phase_entered) = 1;
    if (!leaving && access("/sys/firmware/efi", F_OK) == 0 &&
        mount("efivarfs", EFIVARS, "efivarfs", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY, NULL) == 0)
        efivars_here = 1;
    char *const argv[] = { "systemd-pcrextend", "--graceful", (char *)word, NULL };
    say("init: boot phase %s: %s", word, run(PCREXTEND, argv, 0, NULL, 0) == 0 ? "measured" : "not measured");
    if (leaving && efivars_here && umount(EFIVARS) == 0) efivars_here = 0;
}

struct page { const char *line[5]; int red; };

static void draw_page(const struct page *p)
{
    int extended = screen_is_extended();
    int count = extended ? screen_output_count() : 1, previous = extended ? screen_output_current() : 0;
    for (int i = 0; i < count; i++) {
        if (extended && screen_output_select(i) < 0) continue;
        if (p->red == -2) {
            screen_text(1, 0, p->line[0], FG, BG);
            continue;
        }
        screen_fill(0, 0, screen_cols(), screen_rows(), BG);
        for (int row = 0; row < 5; row++)
            if (p->line[row]) screen_text(2, 2 + 2 * row, p->line[row], row == p->red ? 0xCC4444 : FG, BG);
    }
    if (extended && previous >= 0 && previous < count) screen_output_select(previous);
}

static void show_page(const struct page *p)
{
    draw_page(p);
    screen_flush();
}

/* The pre-root prompt uses the shared OSK layout and drawing, but only its
 * text and editing events; it cannot dispatch desktop actions or inject keys
 * into another program. */
static struct osk luks_osk;
struct secret_input { char *out; size_t size, len; int done; };

static void secret_edit(struct secret_input *s, int key, const char *text)
{
    if (s->done) return;
    if (key == '\n') s->done = 1;
    else if (key == 21) { explicit_bzero(s->out, s->size); s->len = 0; }
    else if (key == '\b' || key == K_DEL) {
        while (s->len > 1 && ((unsigned char)s->out[s->len - 1] & 0xC0) == 0x80) s->out[--s->len] = '\0';
        if (s->len) s->out[--s->len] = '\0';
    } else if (text) {
        size_t n = strlen(text);
        if (n < s->size - s->len) {
            memcpy(s->out + s->len, text, n + 1);
            s->len += n;
        }
    }
}

static void secret_osk_emit(const struct osk_event *ev, void *arg)
{
    if ((ev->kind == OSK_EV_KEY && ev->key == 27) ||
        (ev->kind == OSK_EV_ACTION && ev->action == OSK_ACT_VIS_CHANGED && ev->arg != OSK_FULL)) osk_hide(&luks_osk);
    else if (ev->kind == OSK_EV_TEXT) secret_edit(arg, 0, ev->text);
    else if (ev->kind == OSK_EV_KEY) secret_edit(arg, ev->key, keys_typed(ev->key));
}

#define LUKS_TOUCH_MAX 2
struct secret_touch {
    struct input_absinfo x, y;
    int fd, down, tracking, sent, dropped, slot, mt, type_a, contact, frame_end;
};
struct secret_touches { struct secret_touch device[LUKS_TOUCH_MAX]; int n; };

static int secret_touch_open(const char *path, void *arg)
{
    struct secret_touches *t = arg;
    struct secret_touch d = { 0 };
    d.fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (d.fd < 0) return 0;
    unsigned long props = 0, keys[KEY_MAX / (sizeof(long) * CHAR_BIT) + 1] = { 0 };
    const unsigned bits = sizeof(long) * CHAR_BIT;
    /* A touchpad advertises POINTER, not DIRECT. Positional
     * axes are queried with EVIOCGABS, which also gives their calibration. */
    ioctl(d.fd, EVIOCGPROP(sizeof props), &props);
    if ((props & (1UL << INPUT_PROP_POINTER)) && !(props & (1UL << INPUT_PROP_DIRECT))) goto skip;
    d.mt = ioctl(d.fd, EVIOCGABS(ABS_MT_POSITION_X), &d.x) == 0 &&
           ioctl(d.fd, EVIOCGABS(ABS_MT_POSITION_Y), &d.y) == 0;
    if (d.mt) {
        struct input_absinfo slot;
        d.type_a = ioctl(d.fd, EVIOCGABS(ABS_MT_SLOT), &slot) < 0;
        if (!d.type_a) d.slot = slot.value;
    } else if (ioctl(d.fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 ||
               !(keys[BTN_TOUCH / bits] & (1UL << (BTN_TOUCH % bits))) ||
               ioctl(d.fd, EVIOCGABS(ABS_X), &d.x) < 0 || ioctl(d.fd, EVIOCGABS(ABS_Y), &d.y) < 0) goto skip;
    if (d.x.maximum > d.x.minimum && d.y.maximum > d.y.minimum) {
        t->device[t->n++] = d;
        return t->n == LUKS_TOUCH_MAX;
    }
  skip:
    close(d.fd);
    return 0;
}

/* Follow one contact per device; evdev's SYN_REPORT commits a contact frame,
 * and SYN_DROPPED invalidates it without typing any key. Slot 0 is the first
 * contact for type B; for slotless type A, an empty frame releases it. */
static void secret_touch_read(struct secret_touch *d, int id, const struct screen_output *o, struct secret_input *s)
{
    struct input_event events[64];
    ssize_t bytes = read(d->fd, events, sizeof events);
    for (ssize_t i = 0; !s->done && bytes > 0 && i < bytes / (ssize_t)sizeof *events; i++) {
        const struct input_event *e = &events[i];
        if (e->type == EV_SYN && e->code == SYN_DROPPED) {
            osk_touch_cancel(&luks_osk);
            d->down = d->tracking = d->sent = d->contact = d->frame_end = 0;
            d->dropped = 1;
        } else if (d->dropped) {
            if (e->type == EV_SYN && e->code == SYN_REPORT) {
                struct input_absinfo slot;
                if (d->mt && !d->type_a && ioctl(d->fd, EVIOCGABS(ABS_MT_SLOT), &slot) == 0) d->slot = slot.value;
                d->dropped = 0;
            }
        } else if (e->type == EV_ABS) {
            if (d->mt && e->code == ABS_MT_SLOT) d->slot = e->value;
            if (d->slot != 0 || d->frame_end) continue;
            if (d->mt && !d->type_a && e->code == ABS_MT_TRACKING_ID) d->tracking = e->value >= 0;
            if (e->code == (d->mt ? ABS_MT_POSITION_X : ABS_X)) { d->x.value = e->value; d->contact = 1; }
            if (e->code == (d->mt ? ABS_MT_POSITION_Y : ABS_Y)) { d->y.value = e->value; d->contact = 1; }
        } else if (!d->mt && e->type == EV_KEY && e->code == BTN_TOUCH) {
            d->tracking = e->value != 0;
        } else if (d->type_a && e->type == EV_SYN && e->code == SYN_MT_REPORT) {
            d->frame_end = 1;
        } else if (e->type == EV_SYN && e->code == SYN_REPORT) {
            if (d->type_a) { d->tracking = d->contact; d->contact = d->frame_end = 0; }
            if (d->tracking && !d->down && luks_osk.vis == OSK_HIDDEN) {
                d->sent = 0;
                osk_expand(&luks_osk); /* The opening tap does not type. */
            } else if (d->tracking && luks_osk.vis == OSK_FULL) {
                double nx = ((double)d->x.value - d->x.minimum) / ((double)d->x.maximum - d->x.minimum);
                double ny = ((double)d->y.value - d->y.minimum) / ((double)d->y.maximum - d->y.minimum);
                monitor_transform_point(o->transform, &nx, &ny);
                int x = (int)(nx <= 0 ? 0 : nx >= 1 ? o->pixel_width - 1 : nx * o->pixel_width);
                int y = (int)(ny <= 0 ? 0 : ny >= 1 ? o->pixel_height - 1 : ny * o->pixel_height) -
                        (o->pixel_height - luks_osk.height);
                if (!d->down && y >= 0 && luks_osk.height > 0) {
                    osk_touch_down(&luks_osk, id, x, y, base_monotonic_ms(), secret_osk_emit, s);
                    d->sent = 1;
                } else if (d->sent) {
                    osk_touch_move(&luks_osk, id, x, y, base_monotonic_ms(), secret_osk_emit, s);
                }
            } else if (!d->tracking && d->sent) {
                osk_touch_up(&luks_osk, id, base_monotonic_ms(), secret_osk_emit, s);
                d->sent = 0;
            }
            d->down = d->tracking;
        }
    }
}

static void ask_secret(const char *title, const char *label, const char *wrong, char *out, size_t size)
{
    char stars[68], line[160], partition[160];
    snprintf(partition, sizeof partition, "Partition: %s%s%s", luks_root_dev,
             luks_root_dev[0] && luks_swap_dev[0] ? ", " : "", luks_swap_dev);
    struct secret_input s = { out, size, 0, 0 };
    struct secret_touches touch = { 0 };
    struct pollfd p[LUKS_TOUCH_MAX];
    struct screen_output screen;
    uint32_t *pixels = NULL;
    int can_draw = screen_output_get(0, &screen) == 0 && screen.pixel_width > 0 && screen.pixel_height > 0;
    if (can_draw && base_input_event_each(secret_touch_open, &touch) < 0)
        say("init: cannot find touchscreens for the passphrase: %s", strerror(errno));
    for (int i = 0; i < touch.n; i++) p[i] = (struct pollfd){ .fd = touch.device[i].fd, .events = POLLIN };
    osk_init(&luks_osk, 1);
    explicit_bzero(out, size);
    while (!s.done) {
        size_t nstars = 0;
        for (size_t i = 0; i < s.len && nstars < sizeof stars - 2; i++) nstars += ((unsigned char)out[i] & 0xC0) != 0x80;
        memset(stars, '*', nstars);
        stars[nstars] = '_';
        stars[nstars + 1] = '\0';
        snprintf(line, sizeof line, "%s: %s", label, stars);
        const char *hint = can_draw && luks_osk.vis == OSK_HIDDEN ? _("Touch or press Arrows / X for on-screen keyboard") : NULL;
        struct page page = { { title, partition, wrong, line, hint }, 2 };
        draw_page(&page);
        if (can_draw && luks_osk.vis == OSK_FULL) {
            int w = screen.pixel_width, scale120 = (int)(screen.scale * 120 + 0.5);
            int h = base_clamp(osk_height(&luks_osk, w, screen.pixel_height, scale120), 1, screen.pixel_height);
            if (!pixels) pixels = calloc((size_t)w * (size_t)h, sizeof *pixels);
            if (pixels) {
                osk_set_size(&luks_osk, w, h, scale120);
                int previous = screen_output_select(0);
                osk_draw(&luks_osk, pixels, w, h, w, 0);
                screen_blit(0, screen.pixel_height - h, w, h, pixels, w);
                if (previous > 0) screen_output_select(previous);
            } else {
                say("init: cannot draw passphrase keyboard: %s", strerror(errno));
                osk_hide(&luks_osk);
                can_draw = 0;
            }
        }
        screen_flush();
        int k = key_poll_many(p, (size_t)touch.n, osk_next_deadline_ms(&luks_osk, base_monotonic_ms()));
        if (ctrl_alt_del(k)) {
            osk_hide(&luks_osk);
            page.line[4] = "Restart the computer now? Y: yes, N or Esc: no";
            for (;;) {
                show_page(&page);
                int a = key_get();
                if (a == 'y' || a == 'Y') { say("init: Ctrl+Alt+Del at the passphrase: rebooting"); sync(); reboot(RB_AUTOBOOT); break; }
                if (a == 'n' || a == 'N' || a == 27) break;
            }
            continue;
        }
        int nav = k == K_UP || k == K_DOWN || k == K_LEFT || k == K_RIGHT || k == K_ACT_OSK;
        if (can_draw && nav && luks_osk.vis == OSK_HIDDEN) {
            osk_expand(&luks_osk);
            osk_nav(&luks_osk, k == K_ACT_OSK ? K_RIGHT : k, secret_osk_emit, &s);
        } else if (!osk_nav(&luks_osk, k, secret_osk_emit, &s)) {
            if (luks_osk.vis == OSK_FULL && (k == 27 || k == K_ACT_OSK)) osk_hide(&luks_osk);
            else secret_edit(&s, k, keys_typed(k));
        }
        for (int i = 0; !s.done && i < touch.n; i++) {
            if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                osk_touch_cancel(&luks_osk);
                close(p[i].fd);
                p[i].fd = -1;
            } else if (can_draw && (p[i].revents & POLLIN)) {
                secret_touch_read(&touch.device[i], i, &screen, &s);
            }
        }
        if (!s.done) osk_tick(&luks_osk, base_monotonic_ms(), secret_osk_emit, &s);
    }
    for (int i = 0; i < touch.n; i++) if (p[i].fd >= 0) close(p[i].fd);
    osk_init(&luks_osk, 1);
    free(pixels);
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
static char winmaint_luks_pass[256];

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
        screen_extended(1);
    }
    /* Give the initramfs's drivers time to find the passphrase keyboard. */
    if (coldplug_settled >= 0) {
        struct pollfd p = { .fd = coldplug_settled, .events = POLLIN };
        const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
        int ready;
        do { ready = poll(&p, 1, base_deadline_left_ms(&deadline)); } while (ready < 0 && errno == EINTR);
        if (ready == 0) say("init: the initramfs's drivers were still loading after 5000 ms; going on");
        else { close(coldplug_settled); coldplug_settled = -1; }
    }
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
            if (access("/sbin/e2fsck", X_OK) == 0 && access("/sbin/resize2fs", X_OK) == 0 &&
                access("/sbin/sfdisk", X_OK) == 0) {
                snprintf(winmaint_luks_pass, sizeof winmaint_luks_pass, "%s", pass);
            }
        }
        if (!(root_open && swap_open) && boot_duress_enabled && duress_matches(pass)) {
            explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
            explicit_bzero(pass, sizeof pass);
            duress_wipe();
        }
        explicit_bzero(pass, sizeof pass);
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

    /* With high lock policy only a passphrase unlocks at power-on. */
    char policy[96];
    const int high = base_read_text("/etc/locachy/boot-policy", policy, sizeof policy) > 0 &&
                     strstr(policy, "lock_mode=high");
    root_open = !luks_root_dev[0];
    swap_open = !luks_swap_dev[0] ||
                (!high && run_cryptsetup(cryptsetup_path, luks_swap_dev, "locachy-swap-crypt", NULL) == 0);
    const char *why = high ? NULL : unlock_with_tpm();
    if (luks_root_dev[0] && root_open && luks_swap_dev[0] && swap_open &&
        block_matches("/dev/mapper/locachy-swap-crypt", 4096 - 10, "S1SUSPEND", 0)) {
        resume_image = 1;
        say("init: the TPM opened root and swap; the swap holds a hibernation image");
        return;
    }
    if (!(root_open && swap_open)) {
        unlock_with_passphrase(why);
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
    int image = block_matches(dev, 4096 - 10, "S1SUSPEND", 0);
    if ((image || block_matches(dev, 4096 - 10, "SWAPSPACE2", 0)) && block_matches(dev, 1052, "locachy-swap", 1) &&
        stat(dev, &st) == 0) {
        snprintf(resume_dev, sizeof resume_dev, "%u:%u", major(st.st_rdev), minor(st.st_rdev));
        say("init: %s: %s", dev, image ? "resuming from the hibernation image there" : "no hibernation image");
        if (image) {
            explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
            measure_phase("leave-initrd"); /* the system coming back is past the initramfs */
        }
        if (write_file("/sys/power/resume", resume_dev) < 0) {
            say("init: /sys/power/resume %s: %s", resume_dev, strerror(errno));
        }
        return 1;
    }
    return 0;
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

static int winmaint_step(const char *tag, const char *const argv[], const char *in, int max_ok)
{
    int rc = run(argv[0], (char *const *)argv, 0, in, 0); /* let fsck/resize finish */
    if (rc < 0 || rc > max_ok) {
        snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=error\nreason=%s_failed_%d\n", tag, rc);
        say("init: winmaint: %s failed (exit %d); aborting", tag, rc);
        return -1;
    }
    return 0;
}

/* Our partitions are found by their labels, so nothing else on the machine
 * is touched: the swap labelled locachy-swap (mkswap -L, swaplabel), turned on,
 * and the ext4 file system labelled locachy-root, mounted read-write at /mnt.
 * FAT32 partitions are collected as ESP candidates and disambiguated once vfat
 * is mounted (preferring LOCACHY_EFI and /efi/EFI/locachy/locachy.efi over any
 * secondary ESP such as Maintenance Windows' p4). */
static char root_data_dev[64];
static int root_probe_only;

static int check_disk_dev(const char *dev)
{
    /* swap header: label at 1052, signature at the end of the first page;
     * ext4: magic at 1080, label at 1144; FAT32: its type at 82, label at 71 (11 bytes) */
    if (!root_probe_only && block_matches(dev, 82, "FAT32   ", 0)) {
        int is_locachy_label = block_matches(dev, 71, "LOCACHY_EFI", 0);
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
    if (!root_probe_only && !swap_dev[0] && block_matches(dev, 4096 - 10, "SWAPSPACE2", 0) &&
        block_matches(dev, 1052, "locachy-swap", 1) && (!luks_only || is_mapper(dev, "locachy-swap-crypt"))) {
        /* With discards (a disk that has them): what the swap held before
         * this start is dropped from the disk now, and pages freed later
         * as they are freed. */
        if (swapon(dev, SWAP_FLAG_DISCARD) == 0 || swapon(dev, 0) == 0) {
            snprintf(swap_dev, sizeof swap_dev, "%s", dev);
        } else {
            say("init: swapon %s: %s", dev, strerror(errno));
        }
    } else if (!root_data_dev[0] && block_matches(dev, 1080, "\x53\xEF", 0) &&
               block_matches(dev, 1144, "locachy-root", 1) && (!luks_only || is_mapper(dev, "locachy-crypt"))) {
        if (root_probe_only || mount(dev, "/mnt", "ext4", MS_NOATIME, NULL) == 0 ||
            mount(dev, "/mnt", "ext4", 0, NULL) == 0) {
            snprintf(root_data_dev, sizeof root_data_dev, "%s", dev);
            return root_probe_only;
        } else {
            say("init: mount %s: %s", dev, strerror(errno));
        }
    }
    return 0;
}

static const char *disks(void)
{
    root_data_dev[0] = '\0';
    if (!root_probe_only) { esp_dev[0] = '\0'; nesp_cands = 0; }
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
    static const char *const links[][2] = {
        { "/proc/self/fd", "/dev/fd" }, { "/proc/self/fd/0", "/dev/stdin" },
        { "/proc/self/fd/1", "/dev/stdout" }, { "/proc/self/fd/2", "/dev/stderr" },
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
    mount_system_fs(1);
    for (size_t i = 0; i < sizeof links / sizeof links[0]; i++) symlink(links[i][0], links[i][1]);
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq ifr = { .ifr_name = "lo", .ifr_flags = IFF_UP };
    if (s >= 0) { ioctl(s, SIOCSIFFLAGS, &ifr); close(s); }
    return 0;
}

static void winmaint_try_shrink(void)
{
    if (resume_image) return;
    if (access("/sbin/e2fsck", X_OK) != 0 || access("/sbin/resize2fs", X_OK) != 0 ||
        access("/sbin/sfdisk", X_OK) != 0)
        return;
    root_probe_only = 1;
    const char *root = disks();
    root_probe_only = 0;
    if (!root) return;
    if (mount(root, "/mnt", "ext4", MS_RDONLY, NULL) != 0) {
        say("init: winmaint: could not inspect root %s: %s", root, strerror(errno));
        return;
    }
    char raw[1024];
    ssize_t n = base_read_text("/mnt/var/lib/locachy/winmaint/shrink-plan.conf", raw, sizeof raw);
    if (umount("/mnt") < 0) {
        if (n > 0) snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=error\nreason=umount_failed\n");
        say("init: winmaint: cannot release the probe mount at /mnt: %s; no shrink", strerror(errno));
        return;
    }
    if (n <= 0) return;

    struct winmaint_shrink_plan plan;
    const char *phys_part = luks_only ? luks_root_dev : root;
    char parent_disk[64] = "", actual_uuid[48] = "";
    int part_num = 0, part_ok = 0;
    unsigned long long cur_part_sectors = 0;
    if (strncmp(phys_part, "/dev/", 5) == 0) {
        const char *name = phys_part + 5;
        char sys[192], ubuf[1024], linkbuf[256];
        snprintf(sys, sizeof sys, "/sys/class/block/%s/uevent", name);
        if (base_read_text(sys, ubuf, sizeof ubuf) > 0) {
            for (char *line = ubuf; line && *line;) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = '\0';
                if (strncmp(line, "PARTUUID=", 9) == 0) snprintf(actual_uuid, sizeof actual_uuid, "%s", line + 9);
                else if (strncmp(line, "PARTN=", 6) == 0) part_num = atoi(line + 6);
                line = nl ? nl + 1 : NULL;
            }
        }
        snprintf(sys, sizeof sys, "/sys/class/block/%s/size", name);
        long long sz = 0;
        snprintf(ubuf, sizeof ubuf, "/sys/class/block/%s", name);
        ssize_t ln = (actual_uuid[0] && part_num > 0 && base_read_ll(sys, &sz) == 0 && sz > 0) ?
                     readlink(ubuf, linkbuf, sizeof linkbuf - 1) : -1;
        if (ln > 0) {
            linkbuf[ln] = '\0';
            char *slash = strrchr(linkbuf, '/');
            if (slash) {
                *slash = '\0';
                char *parent = strrchr(linkbuf, '/');
                if (parent && parent[1]) {
                    snprintf(parent_disk, sizeof parent_disk, "/dev/%s", parent + 1);
                    cur_part_sectors = (unsigned long long)sz;
                    part_ok = access(parent_disk, F_OK) == 0;
                }
            }
        }
    }
    const char *err_reason = NULL;
    if (!winmaint_parse_shrink_plan(raw, &plan)) err_reason = "invalid_shrink_plan";
    else if (plan.root_luks != luks_only) err_reason = "luks_mode_mismatch";
    else if (!part_ok) err_reason = "root_partition_lookup_failed";
    else if (strcasecmp(actual_uuid, plan.root_part_uuid) != 0) err_reason = "root_partuuid_mismatch";
    else if (plan.part_target_sectors >= cur_part_sectors) err_reason = "target_not_smaller_than_current";
    else if (cur_part_sectors - plan.part_target_sectors <
             (plan.win_esp_mib + plan.win_msr_mib + plan.win_c_mib) * 2048ULL)
        err_reason = "insufficient_freed_space";
    if (err_reason) {
        snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=error\nreason=%s\n", err_reason);
        say("init: winmaint: %s; skipping offline shrink", err_reason);
        return;
    }

    say("init: winmaint: starting one-shot offline shrink on %s (%s part %d)",
        root, parent_disk, part_num);
    const char *fsck_argv[] = { "/sbin/e2fsck", "-f", "-p", root, NULL };
    if (winmaint_step("e2fsck", fsck_argv, NULL, 1) < 0) return; /* 0 clean, 1 corrected */

    char fs_arg[32], luks_sz[32], pnum_str[16], shrink_script[64], append_script[512];
    snprintf(fs_arg, sizeof fs_arg, "%lluK", plan.fs_target_kib);
    const char *r2fs_argv[] = { "/sbin/resize2fs", root, fs_arg, NULL };
    if (winmaint_step("resize2fs", r2fs_argv, NULL, 0) < 0) return;

    if (luks_only) {
        if (!cryptsetup_path) {
            snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=error\nreason=no_cryptsetup\n");
            say("init: winmaint: cryptsetup unavailable for resize; GPT left untouched");
            return;
        }
        snprintf(luks_sz, sizeof luks_sz, "%llu", plan.luks_target_sectors);
        int has_pw = winmaint_luks_pass[0] != '\0';
        const char *cs_argv[] = {
            cryptsetup_path, "resize", "--size", luks_sz,
            has_pw ? "--disable-external-tokens" : "--token-only",
            has_pw ? "--key-file" : "locachy-crypt",
            has_pw ? "-" : NULL,
            has_pw ? "locachy-crypt" : NULL, NULL,
        };
        int rc = winmaint_step("cryptsetup_resize", cs_argv, has_pw ? winmaint_luks_pass : NULL, 0);
        explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
        if (rc < 0) return;
    }

    snprintf(pnum_str, sizeof pnum_str, "%d", part_num);
    snprintf(shrink_script, sizeof shrink_script, "size=%llu\n", plan.part_target_sectors);
    const char *sf_shrink[] = { "/sbin/sfdisk", "--no-reread", "-N", pnum_str, parent_disk, NULL };
    if (winmaint_step("sfdisk_shrink", sf_shrink, shrink_script, 0) < 0) return;

    snprintf(append_script, sizeof append_script,
             "size=%lluM,type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B,name=LOCACHY_WIN_ESP\n"
             "size=%lluM,type=E3C9E316-0B5C-4DB8-817D-F92DF00215AE,name=LOCACHY_WIN_MSR\n"
             "size=%lluM,type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7,name=LOCACHY_WIN_C\n",
             plan.win_esp_mib, plan.win_msr_mib, plan.win_c_mib);
    const char *sf_append[] = { "/sbin/sfdisk", "--no-reread", "--append", parent_disk, NULL };
    if (winmaint_step("sfdisk_append", sf_append, append_script, 0) < 0) return;

    /* The kernel must re-read the table before anything formats the tail
     * partitions (finalize-create), so partx's result is part of the outcome.
     * The tail triplet is already written to GPT either way, so mark
     * triplet_created=1 for persistent post-boot/next-boot finalization. */
    const char *px_argv[] = { "/sbin/partx", "-u", parent_disk, NULL };
    int px = access("/sbin/partx", X_OK) == 0 ? run(px_argv[0], (char *const *)px_argv, 0, NULL, 0) : -1;
    if (px != 0) {
        snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=partx_pending\nreason=partx_failed_%d\ntriplet_created=1\ndisk=%s\nroot_part=%d\n",
                        px, parent_disk, part_num);
        say("init: winmaint: tail partitions written to %s, but partx failed (%d); finalization stays pending",
            parent_disk, px);
        return;
    }

    snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=ok\ntriplet_created=1\ndisk=%s\nroot_part=%d\n", parent_disk, part_num);
    say("init: winmaint: offline shrink and tail triplet creation succeeded on %s", parent_disk);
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
    for (int i = 0; i <= nesp_cands; i++) {
        int fallback = i == nesp_cands, candidate = fallback ? fallback_idx : i;
        if (candidate < 0 || mount(esp_cands[candidate], "/efi", "vfat", MS_NOSUID | MS_NODEV, "umask=0077") < 0)
            continue;
        if (fallback || access("/efi/EFI/locachy/locachy.efi", F_OK) == 0 || access("/efi/EFI/locachy", F_OK) == 0) {
            memcpy(esp_dev, esp_cands[candidate], sizeof esp_dev);
            esp_dev[sizeof esp_dev - 1] = '\0';
            return;
        }
        if (fallback_idx < 0 && access("/efi/EFI", F_OK) == 0) fallback_idx = i;
        if (umount("/efi") < 0) {
            /* Still mounted: the next candidate would stack on it, so none is chosen. */
            say("init: umount /efi: %s; no ESP chosen", strerror(errno));
            return;
        }
    }
    say("init: none of %d FAT32 candidate(s) is an ESP", nesp_cands);
}

/* Keep the kernel's log (ours included: say writes there) as
 * /var/log/locachy/boot-NNN.txt, one file per boot. */
static void save_log(void)
{
    static char path[48];
    if (!path[0]) {
        int n = 1;
        mkdir("/var/log/locachy", 0700);
        if (chmod("/var/log/locachy", 0700) < 0) say("init: chmod /var/log/locachy: %s", strerror(errno));
        do { snprintf(path, sizeof path, "/var/log/locachy/boot-%03d.txt", n); }
        while (access(path, F_OK) == 0 && ++n < 1000);
    }
    int size = klogctl(10, NULL, 0);
    char *buf = size > 0 ? malloc((size_t)size) : NULL;
    int len = buf ? klogctl(3, buf, size) : -1;
    int fd = len > 0 ? open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    if (fd < 0 || write(fd, buf, (size_t)len) != len || fsync(fd) < 0)
        say("init: could not save the log to %s", path);
    else say("init: saved the log to %s (%d bytes)", path, len);
    if (fd >= 0) close(fd);
    free(buf);
}

static void join(char *const argv[], char *out, size_t size)
{
    size_t len = 0;
    out[0] = '\0';
    for (int i = 0; argv[i] && len < size; i++)
        len += (size_t)snprintf(out + len, size - len, i ? " %s" : "%s", argv[i]);
}

/* Manage high-priority zram0 compressed swap: on=1 enables it above disk swap,
 * on=0 tears it down with a bounded wait (for rc.conf zram="0" or before hibernation). */
static void zram_swap_set(int on, const char *reason)
{
    if (!on) {
        if (!zram_active) return;
        pid_t pid = fork();
        if (pid == 0) _exit(swapoff("/dev/zram0") == 0 ? 0 : 1);
        int status, waited = pid > 0 ? base_child_wait(pid, 20000, 0, &status) : -1;
        if (waited < 0 && errno == ETIMEDOUT)
            say("init: swapoff /dev/zram0 (pid %d) timed out after 20000 ms; sent SIGKILL", (int)pid);
        if (waited == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            zram_active = 0;
            write_file("/sys/block/zram0/reset", "1");
            say("init: zram0 swap disabled (%s)", reason);
        } else {
            say("init: zram0 swap still active (%s): swapoff failed or timed out; going on", reason);
        }
        return;
    }
    if (!zram_enabled || zram_active) return;
    if (access("/sys/block/zram0", F_OK) != 0) {
        const char *modprobe = access("/usr/bin/modprobe", X_OK) == 0 ? "/usr/bin/modprobe" :
                               access("/sbin/modprobe", X_OK) == 0 ? "/sbin/modprobe" : NULL;
        char *const argv[] = { "modprobe", "-q", "zram", NULL };
        if (modprobe) run(modprobe, argv, SPAWN_QUIET, NULL, 5000);
    }
    if (access("/sys/block/zram0/disksize", W_OK) != 0) {
        say("init: zram0 unavailable; skipping compressed swap");
        return;
    }
    long long current_size = 0, mem_kib = -1;
    char meminfo[512], size_str[32];
    if (base_read_ll("/sys/block/zram0/disksize", &current_size) == 0 && current_size > 0) {
        say("init: zram0 already sized (%lld bytes); leaving existing setup unchanged", current_size);
        return;
    }
    base_read_text("/proc/meminfo", meminfo, sizeof meminfo);
    sscanf(meminfo, "MemTotal: %lld", &mem_kib);
    if (mem_kib < 512LL * 1024LL) { say("init: zram0 skipped (system memory below 512 MiB)"); return; }
    long long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) page_size = 4096;
    long long half = (mem_kib / 2) * 1024LL, cap = 8LL * 1024 * 1024 * 1024;
    long long disk_bytes = ((half < cap ? half : cap) / page_size) * page_size;
    if (disk_bytes < 2 * page_size) return;
    const char *algo = write_file("/sys/block/zram0/comp_algorithm", "zstd") == 0 ? "zstd" :
                       write_file("/sys/block/zram0/comp_algorithm", "lz4") == 0 ? "lz4" : "default";
    snprintf(size_str, sizeof size_str, "%lld", disk_bytes);
    if (write_file("/sys/block/zram0/disksize", size_str) < 0) {
        say("init: zram0 disksize %s failed: %s", size_str, strerror(errno));
        return;
    }
    node_from_sysfs("/dev/zram0", "/sys/block/zram0/dev", S_IFBLK);
    const char *fail_msg = "open /dev/zram0";
    int error;
    int zfd = open("/dev/zram0", O_RDWR | O_CLOEXEC);
    unsigned char *hdr = NULL;
    if (zfd < 0) goto reset;
    fail_msg = "allocate swap header";
    hdr = calloc(1, (size_t)page_size);
    if (!hdr) goto reset;
    const uint32_t meta[] = { 1, (uint32_t)(disk_bytes / page_size - 1), 0 };
    memcpy(hdr + 1024, meta, sizeof meta);
    memcpy(hdr + page_size - 10, "SWAPSPACE2", 10);
    fail_msg = "write swap header";
    ssize_t wr = pwrite(zfd, hdr, (size_t)page_size, 0);
    if (wr != (ssize_t)page_size) {
        if (wr >= 0) errno = EIO;
        goto reset;
    }
    close(zfd);
    zfd = -1;
    fail_msg = "swapon /dev/zram0";
    if (swapon("/dev/zram0", SWAP_FLAG_PREFER | ((100 << SWAP_FLAG_PRIO_SHIFT) & SWAP_FLAG_PRIO_MASK)) < 0)
        goto reset;
    fail_msg = NULL;
reset:
    error = errno;
    free(hdr);
    if (zfd >= 0) close(zfd);
    if (fail_msg) {
        say("init: zram0 cannot %s: %s", fail_msg, strerror(error));
        write_file("/sys/block/zram0/reset", "1");
        return;
    }
    zram_active = 1;
    write_file("/proc/sys/vm/page-cluster", "0");
    say("init: zram0 swap active (%.0f MiB, %s, priority 100)", (double)disk_bytes / MIB, algo);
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
    if (fcntl(sv[0], F_SETFL, O_NONBLOCK) < 0) {
        say("init: cannot make the control socket nonblocking: %s", strerror(errno));
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    memset(f, 0, sizeof *f);
    f->seat = strcmp(argv[0], desktop_argv[0]) == 0;
    f->shared_display = f->seat && argv[1] != NULL && strcmp(argv[1], desktop_argv[1]) == 0;
    snprintf(f->name, sizeof f->name, "%.20s%s%.10s", base ? base + 1 : argv[0],
             argv[1] ? " " : "", argv[1] ? argv[1] : "");
    snprintf(f->cgroup, sizeof f->cgroup, CGROUP "/p%d", next_cgroup++);
    mkdir(f->cgroup, 0755);
    pid_t pid = fork();
    if (pid == 0) {
        char procs[64];
        snprintf(procs, sizeof procs, "%s/cgroup.procs", f->cgroup);
        base_write_file(AT_FDCWD, procs, "0");
        setsid();
        sigprocmask(SIG_UNBLOCK, &handled, NULL);
        const struct base_fd_map map[] = { { BASE_FD_NULL, STDIN_FILENO }, { sv[1], 3 } };
        if (base_child_prepare_fds(map, 2, -1) < 0) {
            say("init: %s: cannot prepare control descriptors: %s", f->name, strerror(errno));
            _exit(127);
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
static int tell_screens(struct frame *f)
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
    return control_send_fields(f->ctl, fields);
}

/* "take" or "keys" with fds, and the locks (keys_locks) the keyboards come
 * with: the one state the program starts from. */
static int send_with_locks(struct frame *f, const char *verb, const int *fds, int nfds)
{
    char msg[16];
    int len = snprintf(msg, sizeof msg, "%s%c%d", verb, 0, keys_locks());
    if (control_send(f->ctl, msg, (size_t)len, fds, nfds) >= 0) return 0;
    keys_take_back(f->kbd, f->nkbd);
    f->nkbd = 0;
    return -1;
}
static void display_retry(int delay_ms)
{
    display_dirty = display_pending = 1;
    display_refresh_at = base_monotonic_ms() + delay_ms;
    display_retry_until = base_monotonic_ms() + 2000;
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
    if (fds[0] < 0) goto retry;
    if (!(f->seat || f->shared_display) && tell_screens(f) < 0) {
        say("init: cannot send screen layout to %s", f->name);
        close(fds[0]);
        screen_take_back(f->lessee);
        goto retry;
    }
    f->nkbd = f == focused() ? keys_lend(f->kbd, MAX_KBD) : 0;
    memcpy(fds + 1, f->kbd, sizeof(int) * (size_t)f->nkbd);
    if (send_with_locks(f, "take", fds, 1 + f->nkbd) < 0) {
        say("init: cannot send the screen to %s", f->name);
        close(fds[0]);
        screen_take_back(f->lessee);
        goto retry;
    }
    close(fds[0]); /* the program holds the lease now */
    f->screens = mask ? mask : 1;
    display_pending = 0;
    display_refresh_at = -1;
    display_retry_until = -1;
    return 0;
retry:
    f->lessee = 0;
    display_retry(200);
    return -1;
}

static void display_changed(void) { display_retry(100); }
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
        /* A seat compositor is master on a file of its own, which no other
         * file can make drop it (drm_auth.c: SET_MASTER is EBUSY while another
         * master exists): it has not let go, so it ends; its files closed,
         * master is free. Never left holding the screens and the input under
         * the lock. */
        if ((f->seat || f->shared_display) && f->pid > 0) {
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
    f->release_deadline = 0;
    f->release_freeze = 0;
}

static void desktop_forget(struct frame *f, int lost)
{
    if (lost) {
        f->display_bar_lost = 1;
        if (f->display_retained) display_sync_due = 1;
    }
    f->desktop_wait = 0;
    if (!f->display_retained) return;
    f->display_retained = 0;
    if (desktop_watch >= 0) close(desktop_watch);
    desktop_watch = -1;
}

static void desktop_number(char number[21], uint64_t generation)
{
    snprintf(number, 21, "%" PRIu64, generation);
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
    uint64_t generation = 0;
    if (state == APPS_DISPLAY_STOPPED && desktop_current(f)) {
        if (f->desktop_wait && !apps_changed) return;
        /* Never reuse a queued Close after a coalesced registry notification. */
        if (++desktop_generation == 0) ++desktop_generation;
        generation = desktop_generation;
    } else if (!f->desktop_wait) return;
    char number[21];
    desktop_number(number, generation);
    if (control_send_fields(f->ctl, (const char *[]){ "desktop-wait", number, NULL }) < 0) desktop_forget(f, 1);
    else f->desktop_wait = generation;
}

enum dispatch_phase { DISPATCH_NORMAL = 1, DISPATCH_RELEASE = 2 };
struct frame_packet { char text[CONTROL_MAX]; int len, nfds; };

static int dispatch(struct frame *f, struct frame_packet *packet, enum dispatch_phase phase);
static void freeze(struct frame *f);
static void gone(struct frame *f);
static int handoff_advance(void);

#define RELEASE_TIMEOUT_MS 500

/* Complete a frame's release (acknowledged or revoked at deadline) and optionally
 * freeze it if it keeps no screens. */
static void release_complete(struct frame *f, int released)
{
    int do_freeze = f->release_freeze && !f->shared_display && f->pid > 0 && !f->frozen;
    if (!released) {
        say("init: %s did not release the screen in time; revoking", f->name);
        if (f->display_retained) desktop_forget(f, 1);
    }
    reclaim(f);
    if (do_freeze) freeze(f);
}

/* During a handoff only, a disconnect revokes without destroying the frame;
 * the main loop will handle its exit once it rebuilds the poll set. */
static int frame_step(struct frame *f, int draining)
{
    struct frame_packet p;
    int fds[CONTROL_MAX_FDS];
    p.len = control_recv(f->ctl, p.text, sizeof p.text, fds, &p.nfds);
    for (int i = 0; i < p.nfds; i++) close(fds[i]);
    if (p.len < 0 && (errno == EAGAIN || errno == EINTR)) return -1;
    int releasing = f->release_deadline > 0;
    if (p.len <= 0) {
        if (releasing) release_complete(f, 0);
        if (!draining) gone(f);
    } else if (releasing) {
        if (!dispatch(f, &p, DISPATCH_RELEASE)) return 0;
        release_complete(f, 1);
    } else {
        dispatch(f, &p, DISPATCH_NORMAL);
        return 0;
    }
    if (!draining) handoff_advance();
    return 1;
}

/* Request f to release its screens/inputs without ever blocking PID 1:
 * send "release" non-blocking, drain any immediately-queued reply (covering
 * fast peers and unit-test socketpairs), and otherwise arm release_deadline so
 * the main event loop completes the handoff on reply or at 500 ms.
 * Returns 1 if release finished immediately, 0 if pending on the main loop. */
static int take_back_begin(struct frame *f, uint32_t want, int freeze_after)
{
    int already = f->release_deadline > 0;
    f->release_freeze = freeze_after && want == 0;
    if (!already) {
        desktop_refresh(f, APPS_DISPLAY_ACTIVE, 0);
        if (control_send(f->ctl, "release", sizeof "release" - 1, NULL, 0) < 0) {
            release_complete(f, 0);
            return 1;
        }
        f->release_deadline = base_monotonic_ms() + RELEASE_TIMEOUT_MS;
    }
    for (int i = 0; i < 16; i++) {
        struct pollfd w = { .fd = f->ctl, .events = POLLIN };
        if (poll(&w, 1, 0) <= 0) break;
        int step = frame_step(f, 1);
        if (step > 0) return 1;
        if (step < 0) break;
    }
    if (!already && !in_main_loop) {
        release_complete(f, 0);
        return 1;
    }
    return 0;
}

/* Take its screens, the keyboard and the pointer back from f without blocking
 * PID 1's main loop (also called directly by test-init-screen.c). */
static __attribute__((unused)) void take_back(struct frame *f)
{
    (void)take_back_begin(f, 0, 0);
}

static double release_next_deadline(void)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    double next = -1;
    for (int k = 0, n = frames(all); k < n; k++) {
        double d = all[k]->release_deadline;
        if (d > 0 && (next < 0 || d < next)) next = d;
    }
    return next;
}

/* Control background memory.reclaim for a frozen frame: start=0 cancels any
 * pending or running reclaim; start=1 spawns a detached worker child so swap
 * I/O never stalls process 1 or the foreground task switch critical path. */
static void reclaim_worker(struct frame *f, int start)
{
    long long bytes = f->reclaim_bytes;
    f->reclaim_bytes = 0;
    char path[96], ev_path[96];
    if (start) {
        if (!f->frozen || bytes <= 0) return;
        snprintf(path, sizeof path, "%s/memory.reclaim", f->cgroup);
        if (access(path, W_OK) != 0) return;
    }
    if (f->reclaim_pid > 0) { kill(f->reclaim_pid, SIGTERM); f->reclaim_pid = 0; }
    if (!start) return;
    snprintf(ev_path, sizeof ev_path, "%s/cgroup.events", f->cgroup);
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
        if (cgroup_frozen(ev_path) == 1) {
            char amount[32];
            snprintf(amount, sizeof amount, "%lld", bytes);
            base_write_file(AT_FDCWD, path, amount); /* EAGAIN: kernel reclaimed less than asked */
        }
        _exit(0);
    }
    if (pid > 0) f->reclaim_pid = pid;
}

static int frame_set_frozen(struct frame *f, int frozen)
{
    double started = base_monotonic_ms();
    /* Live links and processes releasing a lease on lid close must keep running. */
    if (frozen) {
        if (f->holding || f->stop_deadline > 0 || apps_session_holding(f->cgroup)) return 0;
        apps_sessions_revoke(f->cgroup);
    }
    reclaim_worker(f, 0);
    int dir = open(f->cgroup, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    int rc = dir < 0 ? -1 : cgroup_set_frozen(dir, frozen, frozen ? 2000 : 200);
    if (rc < 0) {
        if (frozen && dir < 0) say("init: cannot open %s to freeze it: %s", f->name, strerror(errno));
        else say("init: cannot confirm %s %s: %s", f->name, frozen ? "froze" : "thawed", strerror(errno));
        if (frozen && dir >= 0 && cgroup_set_frozen(dir, 0, 200) < 0) {
            f->frozen = 1; /* Keep it gated if rollback was not confirmed. */
            say("init: cannot confirm freeze rollback for %s: %s", f->name, strerror(errno));
        }
    }
    if (dir >= 0) close(dir);
    if (rc < 0) return -1;
    f->frozen = frozen;
    double elapsed = base_monotonic_ms() - started;
    if (frozen) {
        long long bytes;
        if (base_read_attr_ll(f->cgroup, NULL, "memory.current", &bytes) < 0 || bytes < 0) bytes = 0;
        f->reclaim_bytes = bytes;
        say("init: froze %s in %.1f ms (%.1f MiB; reclaim deferred)", f->name, elapsed, bytes / MIB);
    } else {
        if (f->shared_display) apps_publish_due = 1;
        say("init: thawed %s in %.1f ms", f->name, elapsed);
    }
    return 0;
}

static void freeze(struct frame *f) { (void)frame_set_frozen(f, 1); }
static int thaw(struct frame *f) { return frame_set_frozen(f, 0); }

/* Lend f the pointer devices of the kinds wanted (and those only), without
 * reopening devices it is already reading. A removed/reused event path first
 * loses its old revoked lease. */
static void pointer_refresh(struct frame *f, int kinds)
{
    char paths[64][POINTER_PATH];
    size_t n;
    int *fds = pointer_lend(&n, paths, 64);
    for (size_t k = 0; k < n; k++) {
        unsigned long props[INPUT_PROP_CNT / (8 * sizeof(long)) + 1] = { 0 };
        int kind = (ioctl(fds[k], EVIOCGPROP(sizeof props), props) >= 0 &&
                    ((props[INPUT_PROP_DIRECT / (8 * sizeof(long))] >> (INPUT_PROP_DIRECT % (8 * sizeof(long)))) & 1))
                   ? POINTER_DIRECT : POINTER_MOVING;
        if (!(kind & kinds)) {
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
        int kinds = !f->pointer_wanted || !f->screens || f->seat || f->shared_display ? 0 :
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
        if (to->nkbd > 0 && to->ctl >= 0 && send_with_locks(to, "keys", to->kbd, to->nkbd) < 0)
            say("init: cannot send keyboards to %s", to->name);
    }
    update_caps_owner();
}

/* The task home waits for in base_open, left without a screen; "" if none. */
static char home_waits[128];

/* Home is told verb ("back", "ended") about t if it waits for it. */
static void answer_home(const char *key, const char *verb, const char *code)
{
    if (!home_waits[0] || (key != home_waits && strcmp(home_waits, key) != 0)) return;
    control_send_fields(home.ctl, (const char *[]){ verb, key, code, NULL });
    home_waits[0] = '\0';
}

static struct task *shared_display_task(void)
{
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].depth > 0 && tasks[i].f[0].shared_display)
            return &tasks[i];
    }
    return NULL;
}

static void shutdown_show(int id);
static void restart_show(void);

/* Finish a queued handoff only after the final release or revocation. */
static void arrange_phase(int finish);
static void arrange(void) { arrange_phase(0); }
static int handoff_advance(void)
{
    if (arrange_pending == HANDOFF_NONE || release_next_deadline() >= 0) return 0;
    if (!(arrange_pending & HANDOFF_REFRESH)) {
        arrange_phase(1);
        return 1;
    }
    arrange_pending &= ~HANDOFF_REFRESH;
    display_dirty = 1;
    arrange();
    if (arrange_pending & HANDOFF_ARRANGE) return 1;
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int n = frames(all), lent = 0;
    for (int k = 0; k < n; k++) lent |= all[k]->screens != 0;
    if (lent) {
        for (int k = 0; k < n; k++) {
            struct frame *f = all[k];
            if (!f->screens && !f->shared_display && f->pid > 0 && !f->frozen) {
                freeze(f);
                reclaim_worker(f, 1);
            }
        }
        say("init: refreshed outputs: %d screen%s", nplaces, nplaces == 1 ? "" : "s");
    } else {
        display_dirty = display_pending = 1;
        display_refresh_at = base_monotonic_ms() < display_retry_until ? base_monotonic_ms() + 200 : -1;
        say("init: outputs unavailable; waiting for a display change");
    }
    return 1;
}

/* Advance any pending asynchronous release deadlines; returns 1 if any handoff
 * completed so the main loop should rebuild its poll set. */
static int release_tick(double now)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int changed = 0;
    for (int k = 0, n = frames(all); k < n; k++) {
        struct frame *f = all[k];
        if (f->release_deadline <= 0) continue;
        if (now >= f->release_deadline) {
            release_complete(f, 0);
            changed = 1;
        }
    }
    return handoff_advance() || changed;
}

/* Both arrange phases compute ownership afresh, since output assignment
 * can change while a peer is releasing or a topology rescan is pending. */
static void arrange_phase(int finish)
{
    if (!finish && direct_dark && ((!locked && display_front != NULL) || shutdown_how >= 0 || restart_asked)) {
        if (screen_idle_power(1) < 0) display_changed();
        direct_dark = 0;
    }
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int n = frames(all), lent = 0;
    for (;;) {
        if (finish) {
            arrange_pending &= ~HANDOFF_ARRANGE;
            for (int k = 0; k < n; k++) lent |= all[k]->screens != 0;
            if (!lent && (display_dirty || display_pending || nplaces == 0)) {
                int r = screen_refresh();
                sync_places();
                display_dirty = r <= 0;
            }
        }
        for (int k = 0; k < n; k++) {
            struct frame *f = all[k];
            uint32_t want = 0;
            for (int i = 0; i < nplaces; i++) want |= (uint32_t)(showing(i) == f) << i;
            if (!finish) {
                if (f->screens && f->screens != want) take_back_begin(f, want, 1);
            } else if (want && !f->screens && f->pid > 0 && (!f->frozen || thaw(f) == 0)) {
                lend(f, want);
            }
        }
        if (finish) break;
        if (release_next_deadline() >= 0) { arrange_pending |= HANDOFF_ARRANGE; return; }
        finish = 1;
    }
    keys_place();
    pointer_place();
    if (!lent) {
        if (shutdown_how >= 0 && shutdown_shown && shown_job != -1) shutdown_show(shown_job);
        else if (restart_asked) restart_show();
    }
    if (home.screens) answer_home(home_waits, "shown", NULL);
    /* Start deferred memory.reclaim in background only after the destination
     * frame already owns the screen and inputs. */
    for (int k = 0; k < n; k++) {
        if (all[k]->reclaim_bytes > 0) reclaim_worker(all[k], 1);
    }
    if (desktop_watch >= 0 || shared_display_task() != NULL) display_sync_due = 1;
}

/* Topology changes never freeze/restart a direct task. The shared display
 * owns the raw DRM master while active, so leave its hotplug to labwc and
 * rescan only once control returns to direct programs. */
static int refresh_display(void)
{
    if (!display_pending || display_refresh_at < 0 || base_monotonic_ms() < display_refresh_at) return 0;
    if (display_front != NULL && top(display_front) && top(display_front)->screens) {
        display_refresh_at = -1;
        return 0;
    }
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    for (int k = 0, n = frames(all); k < n; k++) {
        if (all[k]->screens) take_back_begin(all[k], 0, 0);
    }
    arrange_pending |= HANDOFF_REFRESH;
    handoff_advance();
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
    int to = -1;
    for (int i = 0; i < nplaces; i++) {
        const struct place *p = &places[i];
        if (p->name[0] && x >= p->x && y >= p->y && (int64_t)x < (int64_t)p->x + p->w &&
            (int64_t)y < (int64_t)p->y + p->h) {
            to = i;
            break;
        }
    }
    struct frame *g = to >= 0 ? showing(to) : NULL;
    if (g == NULL || g == f || !g->pointer_wanted || g->seat || g->shared_display) {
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
 * that one. What home then opens goes there. */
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

static void apps_send(struct frame *f, int requested)
{
    char msg[CONTROL_MAX] = "apps";
    apps_list(msg + sizeof "apps", CONTROL_MAX - 8);
    size_t len = sizeof "apps" + strlen(msg + sizeof "apps");
    if (requested) {
        control_send(f->ctl, msg, len, NULL, 0);
        return;
    }
    uint64_t hash = 14695981039346656037ULL;
    int field = 0;
    for (const char *p = msg + sizeof "apps"; *p; p++) {
        if (*p == '\n') field = 0;
        else if (*p == '\t') field++;
        if (field == 2 || field == 3) continue; /* RAM and swap */
        hash = base_fnv1a(hash, p, 1);
    }
    if (f->apps_sent && f->apps_hash == hash) return;
    if (send(f->ctl, msg, len, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)len) return;
    f->apps_hash = hash;
    f->apps_sent = 1;
}

static void apps_publish(void)
{
    apps_publish_due = 0;
    struct task *t = shared_display_task();
    struct frame *f = t ? &t->f[0] : NULL;
    if (f && f->pid > 0 && !f->reaped && !f->frozen && f->display_ready) apps_send(f, 0);
}

int init_session_caps(int desired)
{
    if (desired < -1 || desired > 1) return -1;
    if (desired >= 0) {
        session_caps_owned = 1;
        keys_set_caps(desired);
        update_caps_owner();
        struct task *sh = shared_display_task();
        if (sh && sh->f[0].pid > 0 && sh->f[0].nkbd > 0)
            (void)control_send_fields(sh->f[0].ctl, (const char *[]){ "caps", desired ? "1" : "0", NULL });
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

/* t leaves every screen; it has ended or waits, frozen. */
static void unplace(struct task *t)
{
    if (display_front == t) display_front = NULL;
    for (int i = 0; i < nplaces; i++) {
        if (places[i].task == t) places[i].task = NULL;
    }
}

static const char *task_open_key(const struct task *t) { return t->open_key[0] ? t->open_key : t->key; }

/* The task argv on screen at (-1: best free home screen), thawed at its top or
 * started; a seat owns every screen. An optional key names a boot task, while
 * Home still identifies the task by argv when opening, listing or killing it.
 * Returns 0, or -1 after telling home "ended TASK -1". */
static int open_task(int at, char *const argv[], const char *key)
{
    char open_key[128];
    struct task *t = NULL, *free_slot = NULL;

    join(argv, open_key, sizeof open_key);
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].depth > 0 && strcmp(task_open_key(&tasks[i]), open_key) == 0) {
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
            control_send_fields(home.ctl, (const char *[]){ "ended", open_key, "-1", NULL });
            return -1;
        }
        base_copy_z(free_slot->key, sizeof free_slot->key, key ? key : open_key);
        base_copy_z(free_slot->open_key, sizeof free_slot->open_key, key ? open_key : "");
        free_slot->depth = 1;
        t = free_slot;
    }
    if (t->f[0].seat || t->f[0].shared_display) {
        display_front = t;
    } else {
        unplace(t);
        int dst = at >= 0 && at < nplaces ? at : -1;
        if (dst < 0) {
            int internal = internal_place();
            if (focus_place >= 0 && focus_place < nplaces && places[focus_place].task == NULL) dst = focus_place;
            else if (internal >= 0 && internal < nplaces && places[internal].task == NULL) dst = internal;
            else {
                for (int i = 0; i < nplaces && dst < 0; i++) if (places[i].task == NULL) dst = i;
                if (dst < 0) dst = focus_place >= 0 && focus_place < MAX_SCREENS ? focus_place : 0;
            }
        }
        if (dst >= 0 && dst < MAX_SCREENS) {
            places[dst].task = t;
            if (focus_place < 0 || focus_place >= MAX_SCREENS || places[focus_place].task != t) focus_place = dst;
        }
    }
    arrange();
    return 0;
}

static int do_open(int at, char *const argv[]) { return open_task(at, argv, NULL); }

/* Home opened the task argv: it waits for it unless it kept a screen. */
static void home_wait(char *const argv[])
{
    join(argv, home_waits, sizeof home_waits);
    if (home.screens && !(arrange_pending & HANDOFF_ARRANGE) && home.release_deadline <= 0)
        answer_home(home_waits, "shown", NULL);
}

static int read_x11_display(void)
{
    char buf[32];
    if (base_read_line(DESKTOP_RUNTIME "/locachy-x11-display", buf, sizeof buf) < 2 || buf[0] != ':')
        return -1;
    char *end = NULL;
    errno = 0;
    long n = strtol(buf + 1, &end, 10);
    if (errno || !isdigit((unsigned char)buf[1]) || *end != '\0' || n < 0 || n > 99999)
        return -1;
    return (int)n;
}

enum frame_end { FRAME_EXIT, FRAME_KILL, FRAME_GRACE, FRAME_SEAT };

/* End only this frame. Forced exits cannot provide authentication; a closed
 * socket alone cannot either. Give the exiting child a bounded chance to
 * publish its status before killing the rest of the cgroup. */
static int frame_finish(struct frame *f, enum frame_end cause, int status)
{
    int lid_stopping = f->stop_deadline > 0;
    desktop_forget(f, 0);
    reclaim_worker(f, 0);
    if (f->frozen && cause != FRAME_GRACE) thaw(f);
    int code = 255;
    if (cause == FRAME_EXIT && f->pid > 0) {
        pid_t result = f->reaped ? f->pid : 0;
        for (double limit = base_monotonic_ms() + 200; !result && base_monotonic_ms() < limit;) {
            result = waitpid(f->pid, &status, WNOHANG);
            if (!result) usleep(1000);
        }
        if (result == f->pid) code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        say("init: %s (pid %d) exited with status %d", f->name, (int)f->pid, code);
    }
    frame_kill(f);
    int forced = cause == FRAME_KILL || cause == FRAME_GRACE;
    int reap_pending = forced && !f->reaped && f->pid > 0;
    if (reap_pending) {
        if (cause == FRAME_KILL) kill(-f->pid, SIGKILL);
        kill(f->pid, SIGKILL);
    }
    char events[96];
    snprintf(events, sizeof events, "%s/cgroup.events", f->cgroup);
    /* An empty cgroup does not mean its leader is ready to reap. */
    for (double limit = base_monotonic_ms() + (cause == FRAME_SEAT ? 300 : 200);;) {
        if (reap_pending) {
            pid_t result = waitpid(f->pid, NULL, WNOHANG);
            if (result == f->pid || (result < 0 && errno != EINTR)) reap_pending = 0;
        }
        if (base_monotonic_ms() >= limit || (!reap_pending && !cgroup_populated(events))) break;
        usleep(1000);
    }
    if (reap_pending) say("init: %s (pid %d) still awaiting exit after SIGKILL", f->name, (int)f->pid);
    if (!forced && !f->reaped && f->pid > 0 && code == 255) waitpid(f->pid, NULL, WNOHANG);
    if (f->shared_display || cause == FRAME_SEAT) {
        static const char *const socks[] = {
            DESKTOP_RUNTIME "/seatd.sock", DESKTOP_RUNTIME "/locachy-0", DESKTOP_RUNTIME "/locachy-control.sock",
            DESKTOP_RUNTIME "/locachy-bar.sock", DESKTOP_RUNTIME "/locachy-x11-display",
            DESKTOP_RUNTIME "/wayland-0", DESKTOP_RUNTIME "/wayland-0.lock",
        };
        if (!cgroup_populated(events)) {
            int num = read_x11_display();
            if (num < 0 && f->x11_display > 0) num = f->x11_display - 1;
            if (num >= 0) {
                char xlock[128], xsock[128];
                snprintf(xlock, sizeof xlock, X11_TMP "/.X%d-lock", num);
                snprintf(xsock, sizeof xsock, X11_TMP "/.X11-unix/X%d", num);
                unlink(xlock);
                unlink(xsock);
            }
        }
        for (size_t i = 0; i < sizeof socks / sizeof *socks; i++) unlink(socks[i]);
        f->x11_display = 0;
    }
    reclaim(f);
    close(f->ctl);
    f->ctl = -1;
    rmdir(f->cgroup);
    f->holding = f->caps_owned = f->stop_killed = 0;
    f->stop_deadline = 0;
    f->pid = 0;
    update_caps_owner();
    if (lid_stopping && lid_check_at >= 0) lid_check_at = base_monotonic_ms();
    return code;
}

enum lock_flags { LOCK_GRACE = 1, LOCK_FAIL_CLOSED = 2 };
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
    answer_home(task_open_key(t), "back", NULL);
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
    if (to != NULL && (to->f[0].seat || to->f[0].shared_display)) {
        if (to->f[0].shared_display && to->f[0].display_retained && held_in_front()) return;
        display_front = to;
        stay_on_display = to->f[0].shared_display; /* as when home opens its view */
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

static void lock_start(void)
{
    lock_start_at = -1;
    lock_shown = 0;
    if (start(&locker, lock_argv) < 0) lock_start_at = base_monotonic_ms() + 1000;
    arrange();
}

static void write_locked_state(void)
{
#ifdef LOCK_STATE_FILE
    const char *path = LOCK_STATE_FILE;
#else
    if (getpid() != 1) return;
    const char *path = "/run/locachy/locked";
    mkdir("/run/locachy", 0755);
#endif
    if (locked) {
        int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) close(fd);
    } else unlink(path);
}

/* Only an ordinary idle timeout grants grace. Automatic pre-sleep locks
 * still take the displays away when the lock program is missing. */
static void lock_enter(unsigned flags)
{
    if ((flags & LOCK_FAIL_CLOSED) && !auto_lock) return;
    lock_grace_until = -1;
    if (!locked) {
        lock_due = 0;
        int installed = access(lock_argv[0], X_OK) == 0;
        if (!installed && !(flags & LOCK_FAIL_CLOSED)) {
            say("init: %s is not installed; not locking", lock_argv[0]);
            return;
        }
        if (installed) {
            restart_asked = 0;
            say("init: locking");
            lock_in_dark = blank_after > 0 && (direct_dark || shared_dark);
        } else {
            say("init: SECURITY: %s is missing; locked without it: nothing gets the screens until a restart",
                lock_argv[0]);
        }
        locked = 1;
        write_locked_state();
        if (installed) apps_sessions_locked(1);
        stay_on_display = 0;
        if (installed) lock_start();
        else {
            lock_shown = 0;
            lock_start_at = -1;
            arrange();
        }
    }
    if ((flags & LOCK_GRACE) && lock_grace > 0)
        lock_grace_until = base_monotonic_ms() + lock_grace * 1e3;
}

static void lock(void) { lock_enter(0); }

static void idle_power_wake(void)
{
    lock_in_dark = 0;
    if (direct_dark) {
        if (screen_idle_power(1) < 0) display_changed();
        direct_dark = 0;
    }
    if (shared_dark) {
        struct frame *f = display_front ? top(display_front) : NULL;
        if (f && f->screens && f->shared_display) (void)send(f->ctl, "wake-screen", 11, MSG_DONTWAIT | MSG_NOSIGNAL);
        shared_dark = 0;
    }
}

static double idle_blank_at(void)
{
    struct frame *f = focused();
    if (blank_after <= 0 || blank_tried || direct_dark || restart_asked || shutdown_how >= 0 ||
        !f || f->seat || f->shared_display || !f->screens || (locked && !lock_shown) || held_in_front())
        return -1;
    for (int i = 0; i < nplaces; i++) {
        struct frame *shown = showing(i);
        if (shown && strcmp(shown->name, "extdisplay") == 0) return -1;
    }
    return blank_active_at + blank_after * 1e3;
}

static void idle_blank_check(void)
{
    double at = idle_blank_at();
    if (at >= 0 && at <= base_monotonic_ms()) {
        blank_tried = direct_dark = 1;
        if (screen_idle_power(0) < 0) idle_power_wake();
    }
}

static void unlock(void)
{
    if (!locked) return;
    locked = 0;
    write_locked_state();
    apps_sessions_locked(0);
    lock_start_at = -1;
    idle_power_wake();
    blank_tried = 0;
    active_at = blank_active_at = base_monotonic_ms();
    say("init: unlocked");
    arrange();
    boot_session_start();
    display_sync_due = 1;
}

enum activity_read_result { ACTIVITY_EMPTY = 0, ACTIVITY_SEEN = 1, ACTIVITY_LIMIT = 2 };

static int activity_read(int fd, int stop_on_short)
{
    struct input_event events[64];
    for (int i = 0; i < 16; i++) {
        ssize_t n = read(fd, events, sizeof events);
        if (n <= 0) return i ? ACTIVITY_SEEN : ACTIVITY_EMPTY;
        if (stop_on_short && (size_t)n < sizeof events) return ACTIVITY_SEEN;
    }
    return ACTIVITY_LIMIT;
}

static int activity_open(void)
{
    char paths[MAX_ACTIVITY][POINTER_PATH];
    int seen = 0;
    size_t keep = 0, nfresh = 0;
    for (size_t i = 0; afd && i < nafd; i++) {
        int version;
        if (ioctl(afd[i], EVIOCGVERSION, &version) >= 0 && !input_suppressed_fd(afd[i])) { afd[keep++] = afd[i]; continue; }
        struct pollfd p = { .fd = afd[i], .events = POLLIN };
        if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) seen |= activity_read(afd[i], 0) != ACTIVITY_EMPTY;
        close(afd[i]);
    }
    nafd = keep;
    int *fresh = pointer_lend(&nfresh, paths, MAX_ACTIVITY);
    if (nfresh > 0 && fresh) {
        int *merged = realloc(afd, (nafd + nfresh) * sizeof *merged);
        if (merged) {
            afd = merged;
            for (size_t i = 0; i < nfresh; i++) {
                int have = 0;
                for (size_t k = 0; k < nafd && !have; k++) have = input_same(afd[k], fresh[i]);
                if (have || nafd >= MAX_ACTIVITY) close(fresh[i]);
                else afd[nafd++] = fresh[i];
            }
        } else {
            for (size_t i = 0; i < nfresh; i++) close(fresh[i]);
        }
    }
    free(fresh);
    if (!nafd) { free(afd); afd = NULL; }
    return seen;
}

static void tablet_suppress_reconcile(int on);
static int input_refresh(void);

/* Pure transition function of process 1's tablet state machine. */
static struct tablet_derived tablet_derive(const struct tablet_state *s)
{
    return (struct tablet_derived){
        .capable = s->has_switch || s->has_accel,
        .suppress_now = s->input_policy == TABLET_INPUT_ON ||
                        (s->input_policy == TABLET_INPUT_TABLET && s->active),
        .ignore_lid_now = s->ignore_lid && s->active,
    };
}

static struct tablet_derived tablet_step(struct tablet_state *s, enum tablet_event ev)
{
    switch (ev) {
    case TABLET_EV_SWITCH_OFF:
    case TABLET_EV_CMD_OFF: s->active = 0; break;
    case TABLET_EV_SWITCH_ON:
    case TABLET_EV_CMD_ON: s->active = 1; break;
    case TABLET_EV_CMD_TOGGLE: s->active = !s->active; break;
    case TABLET_EV_RECOMPUTE: break;
    }
    return tablet_derive(s);
}

static int suppressed_keys_down(int fd)
{
    unsigned long down[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
    if (ioctl(fd, EVIOCGKEY(sizeof down), down) < 0) return 0;
    for (size_t i = 0; i < sizeof down / sizeof down[0]; i++) {
        if (down[i]) return 1;
    }
    return 0;
}

static void suppressed_try_grab(struct suppressed_dev *d)
{
    if (d->grabbed || suppressed_keys_down(d->fd)) return;
    if (ioctl(d->fd, EVIOCGRAB, (void *)1) == 0) {
        d->grabbed = 1;
    } else if (errno != ENODEV) {
        say("init: tablet input grab failed on %s: %s", d->path, strerror(errno));
    }
}

static void suppressed_drop_at(int idx)
{
    if (suppressed[idx].grabbed) ioctl(suppressed[idx].fd, EVIOCGRAB, NULL);
    close(suppressed[idx].fd);
    nsuppressed--;
    memmove(suppressed + idx, suppressed + idx + 1, (size_t)(nsuppressed - idx) * sizeof *suppressed);
}

static void suppressed_release_all(void)
{
    while (nsuppressed) suppressed_drop_at(nsuppressed - 1);
}

static int suppressed_visit(const char *path, void *arg)
{
    (void)arg;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    if (!input_match_fd(&internal_inputs, fd)) { close(fd); return 0; }
    for (int i = 0; i < nsuppressed; i++) {
        if (input_same(suppressed[i].fd, fd)) { close(fd); return 0; }
    }
    struct suppressed_dev *d = &suppressed[nsuppressed++];
    *d = (struct suppressed_dev){ .fd = fd };
    base_copy_z(d->path, sizeof d->path, path);
    suppressed_try_grab(d);
    return nsuppressed == MAX_SUPPRESSED;
}

/* While suppressed, hold EVIOCGRAB on every /dev/input/event* matching
 * internal_inputs (deferring until keys are up so no key release is lost). */
static void tablet_suppress_reconcile(int on)
{
    if (!on || internal_inputs.count == 0) {
        input_suppress_set(NULL);
        suppressed_release_all();
        return;
    }
    for (int i = 0; i < nsuppressed;) {
        int version;
        if (ioctl(suppressed[i].fd, EVIOCGVERSION, &version) < 0 || !input_match_fd(&internal_inputs, suppressed[i].fd)) {
            suppressed_drop_at(i);
            continue;
        }
        suppressed_try_grab(&suppressed[i]);
        i++;
    }
    if (nsuppressed < MAX_SUPPRESSED && base_input_event_each(suppressed_visit, NULL) < 0)
        say("init: scan suppressed inputs: %s", strerror(errno));
    /* Only wait on lending exclusion while a key is still held down on a
     * matching device (so no release is lost). If no keys are down but
     * EVIOCGRAB returned EBUSY (e.g. locachy-bar holds a grab on a lent fd),
     * exclude the device now so keys_sync revokes the lent fd and drops that
     * grab, then input_refresh() retries suppressed_try_grab(). */
    int any_keys_down = 0;
    for (int i = 0; i < nsuppressed; i++) {
        if (!suppressed[i].grabbed && suppressed_keys_down(suppressed[i].fd)) any_keys_down = 1;
    }
    input_suppress_set(any_keys_down ? NULL : &internal_inputs);
}

static void suppressed_event(int idx)
{
    activity_read(suppressed[idx].fd, 1);
    if (!suppressed[idx].grabbed) {
        suppressed_try_grab(&suppressed[idx]);
        if (suppressed[idx].grabbed) {
            int any_pending = 0;
            for (int i = 0; i < nsuppressed; i++) any_pending |= !suppressed[i].grabbed;
            input_suppress_set(any_pending ? NULL : &internal_inputs);
            input_refresh();
        }
    }
}

static int switch_active(const int *fds, int n, unsigned code);
static void lid_changed(int edge);

static void tablet_apply(enum tablet_event ev, const char *reason, int refresh_inputs)
{
    struct tablet_derived prev = tablet_last;
    int prev_active = tablet.active;
    struct tablet_derived next = tablet_step(&tablet, ev);
    tablet_last = next;
    if (tablet.active != prev_active && reason) {
        say("init: tablet mode %s (%s)", tablet.active ? "on" : "off", reason);
    }
    if (!tablet_state_written || tablet_written_active != tablet.active || tablet_written_capable != next.capable) {
#ifndef TABLET_STATE_TEST_ALLOW
        if (getpid() == 1)
#endif
        {
            char parent[256];
            if (base_path_parent(TABLET_STATE_FILE, parent, sizeof parent) == 0) mkdir(parent, 0755);
            struct conf_change changes[] = {
                { "tablet", tablet.active ? "1" : "0" },
                { "capable", next.capable ? "1" : "0" },
            };
            if (conf_update(TABLET_STATE_FILE, changes, 2) < 0) {
                say("init: cannot write %s: %s", TABLET_STATE_FILE, strerror(errno));
            } else {
                tablet_state_written = 1;
                tablet_written_active = tablet.active;
                tablet_written_capable = next.capable;
            }
        }
    }
    if (next.suppress_now != prev.suppress_now || (next.suppress_now && refresh_inputs)) {
        if (!next.suppress_now || !refresh_inputs) tablet_suppress_reconcile(next.suppress_now);
        if (refresh_inputs) input_refresh();
    }
    if (prev.ignore_lid_now && !next.ignore_lid_now && switch_active(lid_fds, nlid, SW_LID)) {
        lid_changed(1);
    }
}

static void runtime_monitors_changed(void)
{
    sync_places();
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
    int n = frames(all);
    for (int k = 0; k < n; k++) {
        struct frame *f = all[k];
        if (!f->screens || f->seat || f->shared_display || f->ctl < 0) continue;
        if (tell_screens(f) < 0) say("init: cannot send screen layout to %s", f->name);
        if (control_send(f->ctl, "rescale", 7, NULL, 0) < 0 && errno != EAGAIN) {
            say("init: cannot send rescale to %s: %s", f->name, strerror(errno));
        }
    }
}

/* Called after existing module events and dead input descriptors. Only the
 * programs on screens receive updates (the lock included): the keyboard's
 * program its keyboards, each with pointer devices those of its kinds; labwc
 * discovers its own devices. No screen handover, input grab or synthetic key.
 * 1 if input was waiting on the old activity descriptors (activity_open). */
static int input_refresh(void)
{
    struct frame *all[2 + MAX_TASKS * MAX_DEPTH], *to = focused();
    if (tablet_last.suppress_now) tablet_suppress_reconcile(1);
    keys_refresh();
    int seen = activity_open();
    /* The shared display's go to its bar (locachy-bar reads the keyboards
     * seat passes on, no others). */
    if (to != NULL && to->screens && keys_sync(to->kbd, &to->nkbd, MAX_KBD) &&
        to->ctl >= 0 && send_with_locks(to, "keys", to->kbd, to->nkbd) < 0)
        say("init: cannot update keyboards for %s", to->name);
    int n = frames(all);
    for (int k = 0; k < n; k++) {
        if (all[k]->pointer_kinds) pointer_refresh(all[k], all[k]->pointer_kinds);
    }
    pointer_place();
    if (tablet_last.suppress_now) {
        for (int i = 0; i < nsuppressed; i++) suppressed_try_grab(&suppressed[i]);
    }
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
        active_at + lock_after * 1e3 <= base_monotonic_ms()) {
        lock_due = 1;
    }
}

enum activity_event { ACTIVITY_PREPARE, ACTIVITY_TIMEOUT, ACTIVITY_INPUT, ACTIVITY_DISCARD, ACTIVITY_ARM };
static void input_seen(void);

static int activity_step(enum activity_event event, double now)
{
    int urgent = direct_dark || shared_dark ||
                 (locked && lock_grace_until >= 0 && (event != ACTIVITY_PREPARE || now < lock_grace_until));
    int direct = locked || display_front == NULL;
    if (event == ACTIVITY_INPUT) {
        afd_rearm_at = -1;
        if (!urgent && direct) {
            double next = idle_lock_at(), blank = idle_blank_at();
            if (next < 0 || (blank >= 0 && blank < next)) next = blank;
            if (next > now + 2500) {
                afd_rearm_at = next - 2000 < now + 5000 ? next - 2000 : now + 5000;
                afd_state = AFD_COOLDOWN;
            }
        }
        return 0;
    }
    if (event == ACTIVITY_PREPARE && !urgent &&
        !(!locked && direct && ((auto_lock && lock_after > 0) || blank_after > 0))) {
        afd_state = AFD_OFF;
        afd_rearm_at = -1;
        return 0;
    }
    int discard = afd_state == AFD_OFF && (event == ACTIVITY_PREPARE || event == ACTIVITY_DISCARD);
    int expired = afd_state == AFD_COOLDOWN &&
        (event == ACTIVITY_PREPARE ? !urgent && (afd_rearm_at < 0 || now >= afd_rearm_at) :
         event == ACTIVITY_TIMEOUT && afd_rearm_at >= 0 && now >= afd_rearm_at);
    if (discard || expired) {
        int seen = 0;
        for (size_t i = 0; i < nafd; i++) seen |= activity_read(afd[i], 0);
        if (event == ACTIVITY_DISCARD) return seen & ACTIVITY_LIMIT;
        afd_state = AFD_ARMED;
        afd_rearm_at = -1;
        if (expired && seen) input_seen();
    }
    if (event == ACTIVITY_DISCARD) return 0;
    if (event == ACTIVITY_ARM || (event == ACTIVITY_PREPARE && urgent)) {
        afd_state = AFD_ARMED;
        afd_rearm_at = -1;
    }
    return afd_state == AFD_ARMED;
}

/* An input came: the idle time starts again, after a due lock is latched;
 * within an idle lock's grace, it unlocks. */
static void input_seen(void)
{
    latch_lock_due();
    if (locked && lock_grace_until >= 0 && base_monotonic_ms() < lock_grace_until) {
        say("init: input within the lock's %d s grace: unlocked without the password", lock_grace);
        lock_grace_until = -1;
        if (locker.pid > 0) frame_finish(&locker, FRAME_GRACE, 0);
        unlock();
    } else {
        lock_grace_until = -1;
    }
    idle_power_wake();
    blank_tried = 0;
    active_at = blank_active_at = base_monotonic_ms();
    activity_step(ACTIVITY_INPUT, active_at);
}

/* The main loop once idle_lock_at has come: the lock, or with a live link
 * on a screen, lock_due. 1 if the lock was asked for. */
static int idle_lock_check(void)
{
    latch_lock_due();
    double at = idle_lock_at();
    if (at < 0 || at > base_monotonic_ms()) {
        return 0;
    }
    if (held_in_front()) {
        say("init: no input for %d s: locking once the live link no longer holds the screen", lock_after);
        lock_due = 1;
        return 0;
    }
    if (lock_due) say("init: the live link no longer holds the screen: locking");
    else say("init: no input for %d s: locking", lock_after);
    active_at = base_monotonic_ms(); /* without the lock program: not again at once */
    lock_enter(lock_due ? 0 : LOCK_GRACE);
    return 1;
}

/* End only the shared compositor's infrastructure, never an app cgroup or
 * a direct task underneath it. Give back its screens before ending it. */
static void stop_display(struct task *t)
{
    if (display_front == t) go_home(-1);
    frame_finish(&t->f[0], FRAME_SEAT, 0);
    t->depth = 0;
}

static int exclusive_seat_front(void)
{
    return display_front != NULL && display_front->f[0].seat && !display_front->f[0].shared_display;
}

/* Explicit retention changes only the seat lifetime, not its place in the
 * task ring. In particular, never move a pinned background desktop forward. */
static int sync_display(int apps_changed)
{
    struct task *t = shared_display_task();
    if (exclusive_seat_front()) {
        if (!t) return 0;
        struct frame *f = &t->f[0];
        if (f->screens || f->release_deadline > 0 || (arrange_pending & HANDOFF_ARRANGE) || f->frozen) return 0;
        if (apps_seat_suspend(1)) return 0;
        int state = apps_display_state();
        if (state == APPS_DISPLAY_ACTIVE) return 0;
        if (state == APPS_DISPLAY_STOPPED && !f->display_retained) {
            say("init: stopping shared display (all containers closed)");
            stop_display(t);
            return 1;
        }
        desktop_refresh(f, APPS_DISPLAY_ACTIVE, 0);
        freeze(f);
        reclaim_worker(f, 1);
        return f->frozen;
    }
    int resuming = t != NULL && display_front == t && !(arrange_pending & HANDOFF_ARRANGE) && !locked && !t->f[0].frozen;
    (void)apps_seat_suspend(resuming ? 0 : -1);
    int state = apps_display_state();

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
        struct frame *f = &t->f[0];
        int did = display_front == t && !(arrange_pending & HANDOFF_ARRANGE) && !locked && !f->frozen;
        if (did) go_home(-1);
        if (!f->frozen && !f->screens) {
            freeze(f);
            reclaim_worker(f, 1);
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
        desktop_refresh(f, APPS_DISPLAY_ACTIVE, 0);
        desktop_forget(f, 0);
        display_sync_due = 1;
    }
    return changed;
}

/* f has exited (its control socket closed). */
static void gone(struct frame *f)
{
    int status = frame_finish(f, FRAME_EXIT, f->status);
    const char *name = f->name;

    if (f == &locker) {
        if (status == 0) unlock();
        else if (locked) {
            say("init: the lock ended (status %d); starting it again", status);
            lock_start_at = base_monotonic_ms() + 500;
        }
        return;
    }
    if (f == &home) {
        say("init: starting home again");
        home_waits[0] = '\0';
        if (start(&home, home_argv) == 0) arrange();
        return;
    }
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->depth == 0 || f < t->f || f >= t->f + MAX_DEPTH) continue;
        if (f != &t->f[t->depth - 1]) { say("init: %s left the middle of task %s", name, t->key); return; }
        t->depth--;
        char code[12];
        snprintf(code, sizeof code, "%d", status);
        if (t->depth > 0) {
            arrange(); /* the one below has its screens again, if the task is on any */
            control_send_fields(top(t)->ctl, (const char *[]){ "returned", name, code, NULL });
            return;
        }
        int was_search = strcmp(t->key, search_argv[0]) == 0;
        int restore_at = was_search ? place_of(t) : -1;
        if (search_prev == t) search_prev = NULL;
        unplace(t);
        /* Restore the displaced task only when search was cancelled (status 0). */
        if (was_search && status == 0 && restore_at >= 0 && restore_at < nplaces &&
            search_prev && search_prev->depth > 0 && !(search_prev->f[0].seat || search_prev->f[0].shared_display) &&
            place_of(search_prev) < 0) {
            places[restore_at].task = search_prev;
            focus_place = restore_at;
        }
        if (was_search) search_prev = NULL;
        answer_home(task_open_key(t), "ended", code);
        arrange();
        display_sync_due = 1;
        return;
    }
}

#ifndef SWAP_FLAG_DISCARD_ONCE
#define SWAP_FLAG_DISCARD_ONCE 0x20000 /* as util-linux has it: the whole area, at swapon */
#endif

#define STORAGE_TOOL "/usr/local/bin/locachy-storage"
static void storage_all(int mount)
{
    char *const argv[] = { "locachy-storage", mount ? "mount-all" : "umount-all", NULL };
    if (access("/etc/locachy/volumes.json", R_OK) != 0 || access(STORAGE_TOOL, X_OK) != 0) return;
    double t0 = uptime();
    if (mount) say("init: mounting storage volumes at %.3f s", t0);
    int st = run(STORAGE_TOOL, argv, mount ? SPAWN_LOG : 0, NULL, mount ? 0 : 5000);
    if (st != 0)
        say("init: locachy-storage %s exited with status %d%s", argv[1], st, mount ? " (continuing boot)" : "");
    if (mount) say("init: storage volumes checked at %.3f s (%.0f ms)", uptime(), (uptime() - t0) * 1000);
}

static void run_hooks(const char *dir, const char *label, int max_ms, int trusted,
                      const char *when, const char *asked, const char *operation);

#define JOBS_QUIET_MS 1000
#define AGAIN_MS 1000            /* asking again: a new press, not the last one held or seen twice */
#define BATTERY_JOB_WAIT_MS 60000
static double shutdown_by = -1;  /* ms: it goes ahead then, a job or not; -1: never */
static double jobs_quiet_at = -1; /* ms: no job has run since before then; -1: one runs */
static int jobs_watch = -1;      /* inotify, while it waits; -1: none (then looked at once a second) */
static double asked_at = -1;     /* ms: the last Ctrl+Alt+Del or power button */

static void shutdown_show(int id)
{
    char kind[32] = "", head[160], job[96];
    const char *going = shutdown_how == RB_POWER_OFF ? "powering off" : "rebooting";

    shown_job = id;
    if (id > 0) jobs_read_kind_at(JOBS_DIR, id, kind, sizeof kind);
    if (shutdown_by >= 0)
        snprintf(head, sizeof head, "LOCachy: battery critical: %s once the system job ends, in %.0f s at most.",
                 going, (shutdown_by - base_monotonic_ms()) / 1e3);
    else
        snprintf(head, sizeof head, "LOCachy: %s once the system job ends.", going);
    if (id > 0) {
        char bound[48] = "";
        if (shutdown_by >= 0)
            snprintf(bound, sizeof bound, " (critical battery: %.0f s at most)", (shutdown_by - base_monotonic_ms()) / 1e3);
        snprintf(job, sizeof job, "System job %d runs%s%s.", id, kind[0] ? ": " : "", kind);
        say("init: %s: waiting for system job %d (%s) to end%s; to go ahead now, cutting it: Ctrl+Alt+Del "
            "(reboot), poweroff --force, reboot --force", going, id, kind[0] ? kind : "kind unknown", bound);
    } else if (id == 0) {
        snprintf(job, sizeof job, "No system job runs now: %s.", going);
        say("init: %s: no system job runs; going on in %d ms unless the next one starts", going, JOBS_QUIET_MS);
    } else {
        snprintf(job, sizeof job, "%s", N_("Cannot confirm system jobs have ended; checking again."));
    }
    const struct page page = { { head, job, "Ending it midway can leave packages, the boot image or firmware half written.",
                                 "To go ahead now anyway: Ctrl+Alt+Del reboots; as root, poweroff --force or reboot --force." },
                               -1 };
    show_page(&page);
}

static int drain_fd = -1;
static unsigned long long drain_epoch;
static int drained;

#ifndef SHUTDOWN_HOOK_DIR
#define SHUTDOWN_HOOK_DIR "/usr/local/lib/locachy/shutdown.d"
#endif
#ifndef SHUTDOWN_HOOK_MS
#define SHUTDOWN_HOOK_MS 35000
#endif

static void shutdown_go(int how)
{
    if (jobs_watch >= 0) { close(jobs_watch); jobs_watch = -1; }
    if (drain_fd >= 0) { close(drain_fd); drain_fd = -1; }
    drained = shutdown_shown = 0;
    shutdown_how = -1;
    shutdown_at = shutdown_by = jobs_quiet_at = -1;
    say(how == RB_POWER_OFF ? "init: power off" : "init: reboot");
    run_hooks(SHUTDOWN_HOOK_DIR, "shutdown", SHUTDOWN_HOOK_MS, 1, NULL, NULL, NULL);
    const int signals[] = { SIGTERM, SIGKILL };
    for (size_t sig = 0; sig < sizeof signals / sizeof *signals; sig++) {
        kill(-1, signals[sig]);
        for (int i = 0; i < 40; i++) {
            pid_t pid;
            while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {}
            if (pid < 0) break;
            usleep(50000);
        }
    }
    storage_all(0);
    if (swap_dev[0]) {
        if (swapoff(swap_dev) < 0) say("init: swapoff %s: %s", swap_dev, strerror(errno));
        else if (swapon(swap_dev, SWAP_FLAG_DISCARD | SWAP_FLAG_DISCARD_ONCE) < 0)
            say("init: swapon %s to discard it: %s", swap_dev, strerror(errno));
        else { swapoff(swap_dev); say("init: %s: its content discarded", swap_dev); }
    }
    if (esp_dev[0] && umount("/efi") < 0) say("init: umount /efi: %s", strerror(errno));
    save_log();
    sync();
    if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL) < 0)
        say("init: cannot make / read-only: %s", strerror(errno));
    reboot(how);
}

static void shutdown_request(int how, int force, int bound_ms)
{
    const char *what = how == RB_POWER_OFF ? "power off" : "reboot";
    char kind[32];
    int id;

    restart_asked = 0;
    if (!force && shutdown_how < 0 && drain_fd < 0 && !drained) {
        char path[sizeof JOBS_DIR + sizeof "/control"], epoch[21], text[sizeof "drain" + sizeof epoch];
        snprintf(path, sizeof path, "%s/control", JOBS_DIR);
        drain_epoch = (unsigned long long)base_monotonic_ms() + 1;
        snprintf(epoch, sizeof epoch, "%llu", drain_epoch);
        ssize_t len = base_packet_pack(text, sizeof text, (const char *[]){ "drain", epoch, NULL });
        int fd = base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL);
        if (fd >= 0 && len >= 0 && base_packet_send(fd, text, (size_t)len, NULL, 0, MSG_DONTWAIT) == 0) {
            drain_fd = fd;
            say("init: the system jobs are asked to drain (epoch %llu)", drain_epoch);
        } else {
            if (fd >= 0) close(fd);
            drained = 1;
        }
    }
    int n = jobs_running_cgroups_at(JOBS_CGROUP, jobs_watch, &id);
    if (force || (shutdown_how < 0 && n == 0 && drained)) {
        if (id > 0) {
            jobs_read_kind_at(JOBS_DIR, id, kind, sizeof kind);
            say("init: %s now, without waiting: system job %d (%s) is cut", what, id, kind[0] ? kind : "kind unknown");
        } else if (n < 0) {
            say("init: %s forced while system job state is unknown", what);
        }
        shutdown_go(how);
        return;
    }
    if (shutdown_how < 0) {
        const struct base_watch_spec spec = { JOBS_CGROUP, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                                           IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR };
        if ((jobs_watch = base_inotify_open(&spec, 1, NULL)) < 0)
            say("init: cannot watch %s: %s; looking at it once a second", JOBS_CGROUP, strerror(errno));
        shutdown_shown = 0;
        jobs_quiet_at = shutdown_by = -1;
    } else {
        say("init: %s asked for, once no system job runs", what);
    }
    double now = base_monotonic_ms();
    int tighter = bound_ms >= 0 && (shutdown_by < 0 || now + bound_ms < shutdown_by);
    if (how != shutdown_how || tighter) shown_job = -1;
    shutdown_how = how;
    if (tighter) shutdown_by = now + bound_ms;
    shutdown_at = now;
}

static void shutdown_look(void)
{
    int id;
    if (jobs_watch >= 0 && base_inotify_drain(jobs_watch, 8, NULL, NULL) < 0) {
        say("init: job watch failed: %s; looking once a second", strerror(errno));
        close(jobs_watch);
        jobs_watch = -1;
    }
    if (drain_fd >= 0) {
        char text[64];
        ssize_t dn = recv(drain_fd, text, sizeof text - 1, MSG_DONTWAIT);
        if (dn >= 0 || (errno != EAGAIN && errno != EINTR)) {
            close(drain_fd);
            drain_fd = -1;
            if (dn > 8) {
                text[dn] = '\0';
                if (strncmp(text, "drained", 7) == 0 && strtoull(text + 8, NULL, 10) == drain_epoch)
                    say("init: the system jobs have drained");
            }
            drained = 1;
        }
    }
    if (!shutdown_shown) { shutdown_shown = 1; arrange(); }
    int n = jobs_running_cgroups_at(JOBS_CGROUP, jobs_watch, &id);
    if (n < 0 && jobs_watch >= 0) {
        say("init: cannot watch or check system jobs: %s; looking once a second", strerror(errno));
        close(jobs_watch);
        jobs_watch = -1;
    } else if (n < 0 && (shown_job == -1 || jobs_quiet_at >= 0 || (id == 0 && shown_job > 0))) {
        say("init: cannot confirm system job state: %s", strerror(errno));
    }
    double now = base_monotonic_ms();
    if (n != 0) jobs_quiet_at = -1;
    else if (jobs_quiet_at < 0) jobs_quiet_at = now + JOBS_QUIET_MS;
    int bound_passed = shutdown_by >= 0 && now >= shutdown_by;
    if (n != 0 && bound_passed) {
        if (id > 0) {
            char kind[32];
            jobs_read_kind_at(JOBS_DIR, id, kind, sizeof kind);
            say("init: POWER: the critical battery's power off waited %d s; system job %d (%s) still runs and is cut: "
                "it can be left half done", BATTERY_JOB_WAIT_MS / 1000, id, kind[0] ? kind : "kind unknown");
        } else {
            say("init: POWER: critical battery deadline reached; powering off with unknown job state");
        }
    }
    if (bound_passed || (n == 0 && drained && now >= jobs_quiet_at)) {
        shutdown_go(shutdown_how);
        return;
    }
    int shown = id > 0 ? id : n < 0 ? -2 : 0;
    if (shown != shown_job) {
        if (arrange_pending & HANDOFF_ARRANGE) shown_job = shown;
        else shutdown_show(shown);
    }
    shutdown_at = n == 0 && (drained || jobs_quiet_at > now) ? jobs_quiet_at :
                  (n < 0 || jobs_watch < 0) ? now + 1000 : -1;
    if (shutdown_by >= 0 && (shutdown_at < 0 || shutdown_by < shutdown_at)) shutdown_at = shutdown_by;
}

static void end_task(struct task *t)
{
    char key[sizeof t->key];
    snprintf(key, sizeof key, "%s", task_open_key(t));
    for (int d = t->depth - 1; d >= 0; d--) frame_finish(&t->f[d], FRAME_KILL, 0);
    if (search_prev == t) search_prev = NULL;
    unplace(t);
    if (strcmp(home_waits, key) == 0) home_waits[0] = '\0';
    t->depth = 0;
    control_send_fields(home.ctl, (const char *[]){ "ended", key, "137", NULL });
    arrange();
    display_sync_due = 1;
}

static void restart_show(void)
{
    char job[128] = "No system job runs.", kind[32] = "";
    int id, n = jobs_running_cgroups_at(JOBS_CGROUP, jobs_watch, &id);
    if (id > 0) {
        jobs_read_kind_at(JOBS_DIR, id, kind, sizeof kind);
        snprintf(job, sizeof job, "System job %d runs%s%s: the restart waits for it to end.", id,
                 kind[0] ? ": " : "", kind);
    } else if (n < 0) {
        snprintf(job, sizeof job, "%s", N_("Cannot confirm system jobs have ended; restart waits."));
    }
    const char *keys = exclusive_seat_front()
                           ? "Y: restart        H: end session and go home        N or Esc: stay"
                           : "Y: restart        N or Esc: stay";
    const struct page page = { { "LOCachy: restart the computer now?", job, keys }, -1 };
    show_page(&page);
}

static void restart_key(int key)
{
    if (!restart_asked) return;
    if (key == 'y' || key == 'Y') { say("init: restart: yes"); shutdown_request(RB_AUTOBOOT, 0, -1); }
    else if ((key == 'h' || key == 'H') && exclusive_seat_front()) {
        restart_asked = 0;
        say("init: Ctrl+Alt+Del: ending exclusive session %s", display_front->key);
        end_task(display_front);
    } else if (key == 'n' || key == 'N' || key == 27) {
        restart_asked = 0;
        say("init: restart: no, staying");
        arrange();
    }
}

static int fresh_power_press(void)
{
    double last = asked_at;
    asked_at = base_monotonic_ms();
    return last < 0 || asked_at - last >= AGAIN_MS;
}

static void person_asked(int how)
{
    if (!fresh_power_press()) return;
    if (how == RB_AUTOBOOT && shutdown_how < 0) {
        if (locked || restart_asked) return;
        say("init: Ctrl+Alt+Del: asking whether to restart");
        restart_asked = 1;
        arrange();
        return;
    }
    say(how == RB_AUTOBOOT ? "init: Ctrl+Alt+Del" : "init: power button");
    shutdown_request(how, shutdown_how >= 0, -1);
}

static void power_button_pressed(void)
{
    if (strcmp(power_button, "sleep") != 0 || shutdown_how >= 0 || restart_asked) {
        person_asked(RB_POWER_OFF);
    } else if (fresh_power_press()) {
        char why[64];
        if (request_sleep("power button", why, sizeof why) < 0)
            say("init: power button: cannot sleep: %s", why);
    }
}

static struct base_child audio_key_child;

static int audio_key_entry(void *arg)
{
    if (setenv("XDG_RUNTIME_DIR", "/run/user/0", 1) < 0) return 1;
    (void)base_audio_key(*(const int *)arg, NULL, 0);
    return 0;
}

static void keyboard_action(int key)
{
    int shared = display_front != NULL && display_front->f[0].shared_display, held = frame_holding(focused());
    int exclusive_seat = exclusive_seat_front();
    if (restart_asked) restart_key(key);
    else if (!held) {
        if (key == K_HOME && !locked && !shared && !exclusive_seat) go_home(focus_place);
        else if (key == K_ACT_SEARCH && !locked && display_front == NULL) {
            struct frame *cur = focused();
            if (nplaces > 0 && (!cur || strcmp(cur->name, "search") != 0)) {
                int focused_existing = 0;
                for (int i = 0; i < MAX_TASKS; i++) {
                    if (tasks[i].depth > 0 && strcmp(tasks[i].key, search_argv[0]) == 0) {
                        int p = place_of(&tasks[i]);
                        if (p >= 0 && p < nplaces) { focus_place = p; keys_place(); focused_existing = 1; break; }
                    }
                }
                if (!focused_existing) {
                    if (access(search_argv[0], X_OK) != 0) say("init: %s is not installed", search_argv[0]);
                    else {
                        int at = focus_place >= 0 && focus_place < nplaces ? focus_place : 0;
                        struct task *prev = at < nplaces ? places[at].task : NULL;
                        if (do_open(at, search_argv) == 0) {
                            search_prev = (prev && strcmp(prev->key, search_argv[0]) != 0) ? prev : NULL;
                            display_sync_due = 1;
                        }
                    }
                }
            }
        } else if (key == K_ACT_LOCK && !shared) lock();
        else if (key == K_ACT_TABLET && !locked && !shared) tablet_apply(TABLET_EV_CMD_TOGGLE, "key_tablet", 1);
        else if (exclusive_seat && !locked && (key == K_BRI_UP || key == K_BRI_DOWN))
            (void)base_brightness_key(key, NULL, 0);
        else if (exclusive_seat && !locked &&
                 (key == K_VOL_UP || key == K_VOL_DOWN || key == K_VOL_MUTE || key == K_MIC_MUTE) &&
                 audio_key_child.pid <= 0 && access("/run/user/0/pipewire-0", F_OK) == 0) {
            static int action;
            action = key;
            sigset_t mask;
            sigemptyset(&mask);
            const struct base_child_spec spec = {
                .flags = BASE_CHILD_DEFAULT_NULL | BASE_CHILD_CLOSE_FDS, .mask = &mask,
                .entry = audio_key_entry, .entry_arg = &action,
            };
            if (base_child_start(&audio_key_child, &spec) < 0)
                say("init: cannot start audio key helper: %s", strerror(errno));
        }
        else if (!locked && ctrl_alt_del(key)) person_asked(RB_AUTOBOOT);
    }
    if (key != 0 && (key != K_ACT_LOCK || held) && !restart_asked) input_seen();
}

static void power_off(void) { shutdown_request(RB_POWER_OFF, 0, -1); }
static void restart(void) { shutdown_request(RB_AUTOBOOT, 0, -1); }
static void battery_power_off(void) { shutdown_request(RB_POWER_OFF, 0, BATTERY_JOB_WAIT_MS); }

static int token_in_list(const char *list, const char *token)
{
    size_t tlen = strlen(token);
    if (!tlen) return 0;
    const char *sep = " ,\t\n\r", *p = list;
    while (*p) {
        const char *start = p + strspn(p, sep);
        size_t len = strcspn(start, sep);
        p = start + len;
        if (len >= 2 && start[0] == '[' && start[len - 1] == ']') { start++; len -= 2; }
        if (len == tlen && memcmp(start, token, tlen) == 0) return 1;
    }
    return 0;
}

struct settings_read {
    struct service *services;
    size_t count;
    int hibernate_after, login_skip, failed, lid_holdoff, battery_critical, zram, tablet_ignore_lid;
    char mem_sleep[8], power_profile[16], power_button[16], boot_session[16], tablet_disable_input[16], internal_input[256];
};

static const struct setting_key {
    const char *name;
    size_t offset;
    const char *word, *choices, *dflt;
    size_t size;
    int digits, min, max;
} setting_keys[] = {
    { "hibernate_after", offsetof(struct settings_read, hibernate_after), .min = 1, .max = INT_MAX },
    { "lid_holdoff", offsetof(struct settings_read, lid_holdoff), .digits = 1, .max = INT_MAX },
    { "battery_critical", offsetof(struct settings_read, battery_critical), .digits = 1, .max = 50 },
    { "login_skip", offsetof(struct settings_read, login_skip), .word = "1" },
    { "mem_sleep", offsetof(struct settings_read, mem_sleep), .choices = "deep, s2idle, shallow", .dflt = "",
      .size = sizeof ((struct settings_read *)0)->mem_sleep },
    { "power_profile", offsetof(struct settings_read, power_profile), .choices = "auto, power, balanced, performance", .dflt = "auto",
      .size = sizeof ((struct settings_read *)0)->power_profile },
    { "power_button", offsetof(struct settings_read, power_button), .choices = "poweroff, sleep", .dflt = "poweroff",
      .size = sizeof ((struct settings_read *)0)->power_button },
    { "boot_session", offsetof(struct settings_read, boot_session), .choices = "home, desktop, gaming", .dflt = "home",
      .size = sizeof ((struct settings_read *)0)->boot_session },
    { "zram", offsetof(struct settings_read, zram), .choices = "0, 1", .dflt = "1" },
    { "tablet_disable_input", offsetof(struct settings_read, tablet_disable_input), .choices = "off, tablet, on", .dflt = "off",
      .size = sizeof ((struct settings_read *)0)->tablet_disable_input },
    { "tablet_ignore_lid", offsetof(struct settings_read, tablet_ignore_lid), .choices = "0, 1", .dflt = "0" },
};

static void setting(const char *name, const char *value, void *arg)
{
    struct settings_read *next = arg;
    int number = value[0] && strspn(value, "0123456789") == strlen(value) && strlen(value) < 6;
    const struct setting_key *k = setting_keys, *end = setting_keys + sizeof setting_keys / sizeof *setting_keys;
    while (k < end && strcmp(name, k->name) != 0) k++;
    if (k < end) {
        char *field = (char *)next + k->offset;
        int v = atoi(value);
        if (k->word) {
            *(int *)field = strcmp(value, k->word) == 0;
        } else if (!k->choices) {
            if ((!k->digits || number) && v >= k->min && v <= k->max) *(int *)field = v;
        } else {
            const char *choice = value[0] ? value : k->dflt;
            if (value[0] && !token_in_list(k->choices, value)) {
                say("init: rc.conf: %s \"%s\" is none of %s; %s%s", name, value, k->choices,
                    k->size ? "left out" : "defaulting to ", k->size ? "" : k->dflt);
                if (k->size) return;
                choice = k->dflt;
            }
            if (k->size) snprintf(field, k->size, "%s", choice);
            else *(int *)field = atoi(choice);
        }
    } else if (strcmp(name, "internal_input") == 0) {
        base_copy_z(next->internal_input, sizeof next->internal_input, value);
    } else if (strncmp(name, "service_", 8) == 0 && !next->failed) {
        if (strlen(value) >= sizeof services[0].command) {
            say("init: rc.conf: %s is too long; left out", name);
            return;
        }
        for (size_t i = 0; i < next->count; i++) if (strcmp(next->services[i].command, value) == 0) return;
        struct service *p = next->count >= SIZE_MAX / sizeof *p ? NULL :
                            realloc(next->services, (next->count + 1) * sizeof *p);
        if (!p) { next->failed = 1; return; }
        next->services = p;
        struct service *s = &p[next->count++];
        memset(s, 0, sizeof *s);
        snprintf(s->command, sizeof s->command, "%s", value);
    }
}

static int service_due(const struct service *s, double now) { return s->pid == 0 && !s->retiring && s->restart_at <= now; }

enum service_event { SERVICE_WANTED, SERVICE_RETIRED, SERVICE_REAPED, SERVICE_CHECK };

static int service_step(struct service *s, enum service_event event, double now)
{
    int alive = s->tree > 0 && kill(-s->tree, 0) == 0;
    switch (event) {
    case SERVICE_WANTED:
        if (s->retiring && s->pid == 0 && alive) s->wanted = 1;
        else s->retiring = 0;
        break;
    case SERVICE_RETIRED:
        if (s->pid == 0 && !alive) return 0;
        kill(-(s->pid > 0 ? s->pid : s->tree), SIGTERM);
        if (s->pid > 0) kill(s->pid, SIGTERM);
        s->retiring = 1;
        s->wanted = 0;
        break;
    case SERVICE_REAPED:
        s->pid = 0;
        s->restart_at = s->retiring ? 0 : now + 5000;
        break;
    case SERVICE_CHECK:
        if (!s->pid && !alive) s->tree = 0;
        if (s->retiring && !s->pid && !s->tree) {
            if (!s->wanted) return 0;
            s->retiring = s->wanted = 0;
            s->restart_at = 0;
        }
        break;
    }
    return 1;
}

static void read_settings(void)
{
    char hname[65] = "locachy", hraw[128];
    FILE *hf = fopen("/etc/hostname", "re");
    while (hf && fgets(hraw, sizeof hraw, hf)) {
        char *hash = strchr(hraw, '#');
        if (hash) *hash = '\0';
        char *s = hraw + strspn(hraw, " \t\r\n");
        size_t len = strcspn(s, " \t\r\n");
        if (len > 0 && len < sizeof hname) {
            int ok = isalnum((unsigned char)s[0]) && isalnum((unsigned char)s[len - 1]);
            for (size_t i = 0; i < len && ok; i++) ok = isalnum((unsigned char)s[i]) || s[i] == '-' || s[i] == '.';
            if (ok) { memcpy(hname, s, len); hname[len] = '\0'; }
            break;
        }
    }
    if (hf) fclose(hf);
    if (sethostname(hname, strlen(hname)) < 0) say("init: sethostname %s: %s", hname, strerror(errno));
    struct rc_idle_policy idle;
    int idle_read = rc_idle_policy_read(&idle);
    if (idle_read < 0)
        say("init: cannot read idle policy: %s; using default timers without password-free grace", strerror(errno));
    auto_lock = idle.auto_lock;
    lock_after = idle.lock_minutes * 60;
    lock_grace = idle_read < 0 ? 0 : idle.grace_seconds;
    if (lock_grace <= 0) lock_grace_until = -1;
    int seconds = idle.auto_blank ? idle.blank_minutes * 60 : 0;
    if (blank_after != seconds) {
        blank_after = seconds;
        idle_power_wake();
        blank_tried = 0;
        blank_active_at = base_monotonic_ms();
    }
    if (!auto_lock || lock_after <= 0) lock_due = 0;
    struct settings_read next = { .hibernate_after = hibernate_after, .lid_holdoff = 30,
                                  .battery_critical = 5, .zram = 1, .power_profile = "auto",
                                  .power_button = "poweroff", .boot_session = "home", .tablet_disable_input = "off" };
    int read = rc_read(setting, &next);
    if (read < 0 || next.failed) {
        say("init: cannot %s %s; services unchanged", read < 0 ? "read" : "allocate services for", RC_CONF);
        free(next.services);
        return;
    }
    size_t wanted = next.count;
    if (nservices) {
        struct service *p = nservices > SIZE_MAX / sizeof *p - wanted ? NULL :
                            realloc(next.services, (wanted + nservices) * sizeof *p);
        if (!p) { say("init: cannot reserve retirement records; services unchanged"); free(next.services); return; }
        next.services = p;
    }
    for (size_t i = 0; i < nservices; i++) {
        struct service old = services[i];
        size_t k = 0;
        while (k < wanted && strcmp(next.services[k].command, old.command) != 0) k++;
        if (k < wanted) { service_step(&old, SERVICE_WANTED, 0); next.services[k] = old; }
        else {
            if (!old.retiring) say("init: service no longer in %s: %s", RC_CONF, old.command);
            if (service_step(&old, SERVICE_RETIRED, 0)) next.services[next.count++] = old;
        }
    }
    free(services);
    if (!next.count) { free(next.services); next.services = NULL; }
    services = next.services;
    nservices = next.count;
    hibernate_after = next.hibernate_after;
    lid_holdoff = next.lid_holdoff;
    battery_critical = next.battery_critical;
    zram_enabled = next.zram;
    snprintf(mem_sleep, sizeof mem_sleep, "%s", next.mem_sleep);
    snprintf(power_profile, sizeof power_profile, "%s", next.power_profile[0] ? next.power_profile : "auto");
    snprintf(power_button, sizeof power_button, "%s", next.power_button);
    snprintf(boot_session, sizeof boot_session, "%s", next.boot_session);
    login_skip = next.login_skip;
    tablet.input_policy = strcmp(next.tablet_disable_input, "tablet") == 0 ? TABLET_INPUT_TABLET :
                          strcmp(next.tablet_disable_input, "on") == 0 ? TABLET_INPUT_ON : TABLET_INPUT_OFF;
    tablet.ignore_lid = next.tablet_ignore_lid;
    input_match_parse(next.internal_input, &internal_inputs);
    keys_reload(); /* includes gamepad_reload(); keys_open()/keys_refresh() discover controllers. */
    say("init: settings: hibernate_after %d s, lid_holdoff %d s, battery_critical %d %%, mem_sleep %s, "
        "power_profile %s, power_button %s, boot_session %s, zram %d, login_skip %d, auto_lock %d, lock_after %d s, "
        "lock_grace %d s, display-off after %d s, tablet_disable_input %s, tablet_ignore_lid %d, internal_input %d, %zu services",
        hibernate_after, lid_holdoff, battery_critical, mem_sleep[0] ? mem_sleep : "(the kernel's)",
        power_profile, power_button, boot_session, zram_enabled, login_skip, auto_lock, lock_after, lock_grace, blank_after,
        next.tablet_disable_input, tablet.ignore_lid, internal_inputs.count, nservices);
}

static void service_start(struct service *s)
{
    char *const argv[] = { "sh", "-c", s->command, NULL };
    pid_t pid = spawn("/bin/sh", argv, SPAWN_SESSION, NULL, NULL);
    s->pid = pid < 0 ? 0 : pid;
    if (pid > 0) s->tree = pid;
    s->restart_at = pid < 0 ? base_monotonic_ms() + 5000 : 0;
    say("init: service started (pid %d): %s", (int)pid, s->command);
}

static void reap(void)
{
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == audio_key_child.pid) {
            audio_key_child.reaped = 1; /* already reaped here, so close cannot wait */
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                say("init: audio key helper failed (status %d)", WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
            base_child_close(&audio_key_child);
            audio_key_child.pid = 0;
            continue;
        }
        if (apps_reap(pid, status)) { display_sync_due = 1; continue; }
        struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
        for (int k = 0, n = frames(all); k < n; k++) {
            if (all[k]->reclaim_pid == pid) all[k]->reclaim_pid = 0;
            if (all[k]->pid == pid) {
                all[k]->reaped = 1;
                all[k]->status = status;
                if (all[k] != &home && all[k] != &locker) frame_kill(all[k]);
            }
        }
        for (size_t i = 0; i < nservices; i++) {
            if (services[i].pid == pid) {
                say("init: service ended (pid %d, status %d): %s", (int)pid,
                    WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), services[i].command);
                service_step(&services[i], SERVICE_REAPED, base_monotonic_ms());
            }
        }
        size_t kept = 0;
        for (size_t i = 0; i < nservices; i++)
            if (service_step(&services[i], SERVICE_CHECK, 0)) services[kept++] = services[i];
        nservices = kept;
    }
}

static void desktop_open(int releasing, int from_boot)
{
    struct task *t = shared_display_task();
    const struct frame *df = t ? &t->f[0] : NULL;
    int home_available = home.screens || (from_boot && (arrange_pending & HANDOFF_ARRANGE));
    int denied = releasing || locked || shutdown_how >= 0 || restart_asked || !home_available ||
                 held_in_front() || (df && (t->depth != 1 || df->reaped || df->display_bar_lost));
    if (!denied && desktop_watch < 0 && (desktop_watch = apps_display_watch_open()) < 0) {
        say("init: cannot watch application cgroups for the shared desktop: %s", strerror(errno));
        denied = 1;
    }
    if (denied) {
        if (from_boot) say("init: boot_session=desktop skipped: the shared desktop cannot take the screen");
        else {
            char key[128];
            join(desktop_argv, key, sizeof key);
            control_send_fields(home.ctl, (const char *[]){ "ended", key, "-1", NULL });
        }
    } else if (do_open(-1, desktop_argv) < 0) {
        close(desktop_watch);
        desktop_watch = -1;
    } else {
        struct frame *f = &display_front->f[0];
        stay_on_display = 0;
        f->display_retained = 1;
        if (!from_boot) home_wait(desktop_argv);
        desktop_refresh(f, apps_display_state(), 1);
    }
}

static void boot_session_start(void)
{
    if (!rooted || boot_session_done || locked || home.pid <= 0) return;
    boot_session_done = 1;
    if (strcmp(boot_session, "desktop") == 0) {
        desktop_open(0, 1);
    } else if (strcmp(boot_session, "gaming") == 0) {
        char command[CONF_LINE_MAX], *argv[15], *save = NULL;
        size_t argc = 0;
        if (rc_get("program_gaming", command, sizeof command)) {
            /* Same whitespace-delimited program value as Home, never a shell. */
            for (char *w = strtok_r(command, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
                if (argc == sizeof argv / sizeof *argv - 1) { argc = 0; break; }
                argv[argc++] = w;
            }
        }
        argv[argc] = NULL;
        if (argc < 2 || access(argv[0], X_OK) != 0 || access(argv[1], X_OK) != 0) {
            say("init: boot_session=gaming skipped: program_gaming is not installed");
        } else if (strcmp(argv[0], desktop_argv[0]) != 0 || strcmp(argv[1], desktop_argv[1]) == 0) {
            say("init: boot_session=gaming skipped: program_gaming must run an exclusive seat");
        } else {
            open_task(-1, argv, "gaming");
        }
    }
}

static int dispatch(struct frame *f, struct frame_packet *packet, enum dispatch_phase phase)
{
    enum { HOME = 1, SEAT = 2, SCREENS = 4, FRONT = 8, LOCKER = 16, SEARCH = 32, LINK = 64, SHARED = 128, SETTINGS = 256 };
    enum { BOTH = DISPATCH_NORMAL | DISPATCH_RELEASE, ANY = 15 };
    enum { RELEASED, DESKTOP_OPEN, DESKTOP_CLOSE, CALL, OPEN, OPEN_ON, KILL, TASKS, APPS, APP, WINDOW,
           POINTER, LEAVE, PRESS, MASTER, READY, WAIT_LOST, LOCKS, GO_HOME, LOCK, IDLE_LOCK, BLANK,
           UNBLANK, POWER_LOST, LOCKED, SWITCH, HOLD, CAPS, TABLET, SLEEP, REBOOT, POWEROFF };
    static const struct { const char *verb; unsigned char min, max; unsigned short role; unsigned char phase; } route[] = {
        [RELEASED] = { "released", 1, 1, 0, DISPATCH_RELEASE },
        [DESKTOP_OPEN] = { "desktop-open", 1, 1, HOME, BOTH },
        [DESKTOP_CLOSE] = { "desktop-close", 2, 2, SHARED, DISPATCH_NORMAL },
        [CALL] = { "call", 2, ANY, 0, DISPATCH_NORMAL },
        [OPEN] = { "open", 2, ANY, HOME, DISPATCH_NORMAL },
        [OPEN_ON] = { "open-on", 3, ANY, HOME, DISPATCH_NORMAL },
        [KILL] = { "kill", 2, ANY, HOME, DISPATCH_NORMAL },
        [TASKS] = { "tasks?", 1, ANY, HOME, BOTH },
        [APPS] = { "apps?", 1, ANY, HOME, BOTH },
        [APP] = { "app", 3, 4, HOME | SHARED | SEARCH | SETTINGS, DISPATCH_NORMAL },
        [WINDOW] = { "window", 2, 3, HOME | SHARED, DISPATCH_NORMAL },
        [POINTER] = { "pointer?", 1, ANY, SCREENS, DISPATCH_NORMAL },
        [LEAVE] = { "pointer-leave", 3, 3, 0, DISPATCH_NORMAL },
        [PRESS] = { "pointer-press", 1, ANY, 0, DISPATCH_NORMAL },
        [MASTER] = { "master", 1, ANY, SEAT, DISPATCH_NORMAL },
        [READY] = { "display-ready", 1, 1, SHARED, BOTH },
        [WAIT_LOST] = { "desktop-wait-lost", 1, 1, SHARED, BOTH },
        [LOCKS] = { "locks", 2, 2, SHARED, BOTH },
        [GO_HOME] = { "home", 1, ANY, SCREENS, DISPATCH_NORMAL },
        [LOCK] = { "lock", 1, ANY, SCREENS, DISPATCH_NORMAL },
        [IDLE_LOCK] = { "idle-lock", 1, 1, FRONT, DISPATCH_NORMAL },
        [BLANK] = { "idle-blanked", 1, 1, FRONT, DISPATCH_NORMAL },
        [UNBLANK] = { "idle-unblanked", 1, 1, SHARED, DISPATCH_NORMAL },
        [POWER_LOST] = { "idle-power-lost", 1, 1, FRONT, DISPATCH_NORMAL },
        [LOCKED] = { "locked", 1, ANY, LOCKER, DISPATCH_NORMAL },
        [SWITCH] = { "switch", 2, 2, SCREENS, DISPATCH_NORMAL },
        [HOLD] = { "hold", 2, 2, LINK, DISPATCH_NORMAL },
        [CAPS] = { "caps", 2, 2, LINK, DISPATCH_NORMAL },
        [TABLET] = { "tablet", 2, 2, SCREENS | SHARED, DISPATCH_NORMAL },
        [SLEEP] = { "sleep", 1, 1, HOME | SEAT, DISPATCH_NORMAL },
        [REBOOT] = { "reboot", 1, ANY, 0, DISPATCH_NORMAL },
        [POWEROFF] = { "poweroff", 1, ANY, 0, DISPATCH_NORMAL },
    };
    char *fields[16];
    int len = packet->len, nfds = packet->nfds;
    int n = control_fields(packet->text, len, fields, ANY);
    if (!n) return 0;
    fields[n] = NULL;
    size_t verb = 0;
    while (verb < sizeof route / sizeof *route && strcmp(fields[0], route[verb].verb) != 0) verb++;
    if (verb == sizeof route / sizeof *route || !(route[verb].phase & phase)) return 0;
    /* Deny queued opens even for frames that could not make them while unlocked. */
    int lock_denied = locked && phase == DISPATCH_NORMAL && f != &locker &&
        (verb == CALL || verb == APP || verb == WINDOW || verb == OPEN || (verb == OPEN_ON && n >= 3));
    if (!lock_denied && (n < route[verb].min || n > route[verb].max)) return 0;
    int roles = (f == &home ? HOME : 0) | (f == &locker ? LOCKER : 0) |
                (f->seat || f->shared_display ? SEAT : 0) | (f->shared_display ? SHARED : 0) | (f->screens ? SCREENS : 0) |
                (f->shared_display && f->screens && f == top(display_front) ? FRONT : 0) |
                (strcmp(f->name, "search") == 0 ? SEARCH : 0) |
                (!strcmp(f->name, "settings") || !strncmp(f->name, "settings ", 9) ? SETTINGS : 0) |
                (strcmp(f->name, "extdisplay") == 0 && f->stop_deadline <= 0 ? LINK : 0);
    if (!lock_denied && route[verb].role && !(roles & route[verb].role)) return 0;
    if (phase == DISPATCH_RELEASE) {
        if (nfds && (f->seat || f->shared_display || verb == DESKTOP_OPEN || verb == RELEASED)) return 0;
        if ((f->seat || f->shared_display) && (verb == DESKTOP_OPEN || verb == APPS || verb == TASKS)) return 0;
        if ((verb == APPS || verb == TASKS) && n != 1) return 0;
    }
    switch (verb) {
    case RELEASED: return len == sizeof "released" - 1;
    case DESKTOP_OPEN:
        if (!nfds && len == sizeof "desktop-open" - 1) desktop_open(phase == DISPATCH_RELEASE, 0);
        break;
    case OPEN:
    case OPEN_ON: {
        int on = verb == OPEN_ON;
        char *const *argv = fields + 1 + on;
        if (lock_denied) {
            char key[128];
            join(argv, key, sizeof key);
            control_send_fields(home.ctl, (const char *[]){ "ended", key, "-1", NULL });
        } else if (do_open(on ? place_named(fields[1]) : -1, argv) == 0) {
            home_wait(argv);
        }
        break;
    }
    case DESKTOP_CLOSE: {
        if (nfds || packet->text[len - 1] == '\0' || !f->desktop_wait || !desktop_current(f)) break;
        char expected[21];
        desktop_number(expected, f->desktop_wait);
        if (strcmp(fields[1], expected) != 0) break;
        int changed = desktop_watch_refresh(f);
        if (changed < 0) break;
        apps_tick();
        int state = apps_display_state();
        if (changed || state != APPS_DISPLAY_STOPPED) desktop_refresh(f, state, changed);
        else { say("init: closing empty shared desktop"); stop_display(display_front); }
        break;
    }
    case CALL: {
        struct task *t = NULL;
        for (int i = 0; !lock_denied && i < MAX_TASKS; i++) {
            if (tasks[i].depth > 0 && f >= tasks[i].f && f < tasks[i].f + tasks[i].depth) { t = &tasks[i]; break; }
        }
        if (!t || f != top(t) || t->depth == MAX_DEPTH || start(&t->f[t->depth], fields + 1) < 0) {
            control_send_fields(f->ctl, (const char *[]){ "returned", n > 1 ? fields[1] : "", "-1", NULL });
        } else {
            t->depth++;
            arrange();
        }
        break;
    }
    case KILL: {
        char key[128];
        join(fields + 1, key, sizeof key);
        int killed = 0;
        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *t = &tasks[i];
            if (t->depth == 0 || strcmp(task_open_key(t), key) != 0) continue;
            say("init: killing task %s", t->key);
            end_task(t);
            killed = 1;
            break;
        }
        if (!killed) control_send_fields(home.ctl, (const char *[]){ "ended", key, "0", NULL });
        break;
    }
    case TASKS: {
        char lines[MAX_TASKS][256];
        const char *tfields[MAX_TASKS + 2] = { "tasks" };
        int tn = 1;
        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *t = &tasks[i];
            if (t->depth == 0) continue;
            size_t tlen = (size_t)snprintf(lines[i], sizeof lines[i], "%s:", task_open_key(t));
            for (int d = 0; d < t->depth && tlen < sizeof lines[i]; d++)
                tlen += (size_t)snprintf(lines[i] + tlen, sizeof lines[i] - tlen, "%s%s", d ? " > " : " ", t->f[d].name);
            if (tlen < sizeof lines[i]) {
                long long bytes;
                if (base_read_attr_ll(top(t)->cgroup, NULL, "memory.swap.current", &bytes) < 0 || bytes < 0) bytes = 0;
                snprintf(lines[i] + tlen, sizeof lines[i] - tlen, "; %.1f MiB in swap", bytes / MIB);
            }
            tfields[tn++] = lines[i];
        }
        tfields[tn] = NULL;
        control_send_fields(home.ctl, tfields);
        break;
    }
    case APPS: apps_send(f, 1); break;
    case APP:
    case WINDOW: {
        int window = verb == WINDOW, name_field = window ? 1 : 2;
        const char *action = n > 1 ? fields[1] : "", *name = n > name_field ? fields[name_field] : "";
        int tor = !window && strcmp(action, "open-own-tor") == 0;
        int is_open = !window && (tor || strcmp(action, "open") == 0);
        int is_stop = !window && strcmp(action, "stop") == 0;
        int is_start = !window && strcmp(action, "start") == 0;
        int allowed = roles & HOME ? (n == 3 || is_open) :
                      n == 3 && (is_open || ((roles & (SHARED | SETTINGS)) && is_stop) ||
                                 ((roles & SETTINGS) && !(roles & SHARED) && is_start));
        const char *reply[] = { window ? "window-result" : "app-result", "error", name, NULL, NULL };
        if (lock_denied) reply[3] = "the screen is locked";
        else if (!window && !allowed) reply[3] = "action not permitted";
        else if (window && !(roles & HOME) && !strcmp(name, "extdisplay")) reply[3] = "no such window program";
        if (reply[3]) { control_send_fields(f->ctl, reply); break; }
        int front = window || is_open || strcmp(action, "show") == 0;
        if (front || is_stop || is_start || strcmp(action, "start-own-tor") == 0 || strcmp(action, "resume") == 0) {
            struct task *t = shared_display_task();
            if (t && t->f[0].frozen) thaw(&t->f[0]);
        }
        char why[192];
        int result = window ? apps_window_open(name, n == 3 ? fields[2] : "", why, sizeof why) :
                     n == 4 ? apps_open_mode(name, fields[3], tor, why, sizeof why) :
                              apps_action(action, name, why, sizeof why);
        if (window) say("init: window %s: %s", name, why);
        else if (f->shared_display) say("init: app %s %s: %s", action, name, why);
        reply[1] = result == 0 ? "ok" : "error";
        reply[3] = why;
        int raise = result == 0 && front && ((roles & (HOME | SETTINGS)) || (!window && (roles & SEARCH)));
        if (raise && !window) {
            if (roles & SEARCH) {
                search_prev = NULL;
                for (int i = 0; i < MAX_TASKS; i++) {
                    if (tasks[i].depth > 0 && strcmp(tasks[i].key, search_argv[0]) == 0) unplace(&tasks[i]);
                }
            }
            control_send_fields(f->ctl, reply);
        }
        if (raise) {
            stay_on_display = 1;
            do_open(-1, desktop_argv);
        }
        display_sync_due = 1;
        if (desktop_watch >= 0) {
            struct frame *df = top(display_front);
            if (df && df->display_retained) desktop_refresh(df, apps_display_state(), 0);
        }
        if (!raise || window) control_send_fields(f->ctl, reply);
        break;
    }
    case POINTER:
        if (!(f->seat || f->shared_display)) {
            f->pointer_wanted = 1;
            pointer_place();
        }
        break;
    case LEAVE: if (f->pointer_kinds & POINTER_MOVING) pointer_crossed(f, atoi(fields[1]), atoi(fields[2])); break;
    case PRESS: pressed(f, n > 1 ? place_named(fields[1]) : -1); break;
    case MASTER:
        if (f->screens) {
            const char *reply = screen_drop_master(f->lessee) == 0 ? "mastered" : "master-error";
            f->lessee = 0;
            control_send(f->ctl, reply, strlen(reply), NULL, 0);
        }
        break;
    case READY:
        if (nfds || len != sizeof "display-ready" - 1 || (f->display_ready && phase == DISPATCH_NORMAL)) break;
        f->display_ready = 1;
        if (f->shared_display) {
            int num = read_x11_display();
            if (num >= 0) f->x11_display = num + 1;
        }
        apps_display_ready(); /* may not hold the screens (the lock has them) */
        if (phase == DISPATCH_RELEASE) break;
        display_sync_due = 1;
        if (!f->screens || f->display_retained || stay_on_display) {
            if (f->screens) stay_on_display = 0;
            apps_tick();
            if (f->display_retained) desktop_refresh(f, apps_display_state(), 0);
        } else go_home(-1);
        break;
    case WAIT_LOST: if (!nfds && len == sizeof "desktop-wait-lost" - 1) desktop_forget(f, 1); break;
    case LOCKS: if (f->nkbd > 0) keys_set_locks(atoi(fields[1])); break;
    case GO_HOME: if (!locked && !frame_holding(f)) go_home(place_of_frame(f)); break;
    case LOCK: lock(); break;
    case IDLE_LOCK:
        if (auto_lock && lock_after > 0 && !held_in_front()) {
            /* A saturated old queue cannot count as fresh input in grace. */
            lock_enter(activity_step(ACTIVITY_DISCARD, 0) ? 0 : LOCK_GRACE);
            if (locked && lock_grace_until >= 0) activity_step(ACTIVITY_ARM, 0);
        }
        break;
    case BLANK:
        activity_step(ACTIVITY_DISCARD, 0);
        shared_dark = 1;
        if (blank_after <= 0) idle_power_wake();
        break;
    case UNBLANK: shared_dark = 0; break;
    case POWER_LOST:
        if (!locked) {
            /* Regain DRM through the normal handoff when the output owner cannot wake it. */
            shared_dark = 0;
            blank_active_at = base_monotonic_ms();
            go_home(focus_place);
        }
        break;
    case LOCKED:
        lock_shown = 1;
        if (lock_in_dark && blank_after > 0) {
            blank_tried = direct_dark = 1;
            if (screen_idle_power(0) < 0) idle_power_wake();
        }
        break;
    case SWITCH:
        if (!locked && !frame_holding(focused()) && !frame_holding(f)) {
            do_switch(display_front ? focus_place : place_of_frame(f),
                      strcmp(fields[1], "next") == 0 ? 1 : strcmp(fields[1], "prev") == 0 ? -1 : 0);
        }
        break;
    case HOLD:
        f->holding = atoi(fields[1]) != 0;
        if (!f->holding) f->caps_owned = 0;
        if (f->screens && f->holding) idle_power_wake();
        update_caps_owner();
        break;
    case CAPS:
        if (strcmp(fields[1], "off") == 0) f->caps_owned = 0;
        else if (strcmp(fields[1], "0") == 0 || strcmp(fields[1], "1") == 0) {
            f->caps_owned = 1;
            keys_set_caps(fields[1][0] == '1');
        } else break;
        update_caps_owner();
        break;
    case TABLET:
        if (!locked && !nfds && packet->text[len - 1] != '\0') {
            int event = !strcmp(fields[1], "on") ? TABLET_EV_CMD_ON : !strcmp(fields[1], "off") ? TABLET_EV_CMD_OFF :
                        !strcmp(fields[1], "toggle") ? TABLET_EV_CMD_TOGGLE : -1;
            if (event >= 0) tablet_apply(event, f->name, 1);
        }
        break;
    case SLEEP:
        if (!locked && !nfds && len == sizeof "sleep" - 1) {
            char why[64];
            if (request_sleep(f->name, why, sizeof why) < 0) say("init: %s: cannot sleep: %s", f->name, why);
        }
        break;
    case REBOOT: restart(); break;
    case POWEROFF: power_off(); break;
    }
    return 0;
}

static void message(struct frame *f) { (void)frame_step(f, 0); }

/* Lock, and wait for the lock to be on the screen: before the machine
 * sleeps, so that it wakes up locked. At most 5 s, as logind holds a sleep
 * for a delay inhibitor (InhibitDelayMaxSec, logind-core.c) and then goes
 * ahead, saying so (manager_dispatch_delayed, logind-dbus.c). Locked, the
 * screens and keyboards are the lock's alone (showing) whether it has drawn
 * yet or not. Without the lock program the lid fails closed: process 1 is
 * locked all the same, and nothing gets the screens or the keyboards again;
 * an unlocked sleep would give the session to whoever opens the lid. The
 * power button (when configured for power-off) or SIGUSR2 still works. */
#define LOCK_WAIT_MS 5000
/* Start locking for a sleep/hibernate transition. Under PID 1's main event loop,
 * never block waiting on locker.ctl: arm pending_lock_deadline and let the main
 * loop run pending_sleep_step() once locker replies "locked" or 5 s expire.
 * Outside main() (direct unit tests calling lock_wait/lid_changed/battery_act),
 * preserve the bounded wait seam. */
static int lock_wait_begin(enum pending_sleep_kind kind)
{
    lock_enter(LOCK_FAIL_CLOSED);
    int wait = locked && !lock_shown && locker.pid > 0;
    /* Explicit requests finish from the event loop even if the lock is ready,
     * so the acknowledgement is sent before the kernel goes to sleep. */
    if (in_main_loop && (wait || kind == SLEEP_REQUEST)) {
        if (pending_sleep == SLEEP_NONE || pending_lock_deadline < 0)
            pending_lock_deadline = base_monotonic_ms() + (wait ? LOCK_WAIT_MS : 0);
        pending_sleep = kind;
        return 0;
    }
    if (!wait) return 1;
    double t0 = base_monotonic_ms();
    while (locked && !lock_shown && locker.pid > 0 && base_monotonic_ms() - t0 < LOCK_WAIT_MS) {
        struct pollfd w = { .fd = locker.ctl, .events = POLLIN };
        if (poll(&w, 1, LOCK_WAIT_MS - (int)(base_monotonic_ms() - t0)) <= 0) break;
        message(&locker);
    }
    if (locked && !lock_shown && locker.pid > 0) {
        say("init: the lock is not on the screen after %.1f s; going on (the screens are only the lock's)",
            (base_monotonic_ms() - t0) / 1e3);
    }
    return 1;
}

/* Direct seam for test-init-lock.c and test-init-lid.c; production paths use
 * non-blocking lock_wait_begin() driven by pending_sleep_step(). */
static __attribute__((unused)) void lock_wait(void)
{
    (void)lock_wait_begin(SLEEP_NONE);
}

/* The ACPI button driver's input devices, and those with a key of key_home's
 * that types nothing, alone, which process 1 always watches, whatever is on
 * the screen or stuck: the power button (KEY_POWER, no letters) sleeps or
 * powers off as configured; the home key goes home; the lid (SW_LID) puts the machine
 * to sleep when it closes, on mains power as on battery, as logind does
 * (HandleLidSwitchExternalPower); docked, another screen connected, it stays
 * up, locked, and sleeps when that screen goes with the lid closed
 * (HandleLidSwitchDocked); within lid_holdoff of the boot or a sleep it only
 * locks (lid_changed). */
struct system_input_scan { int *fds, n, max; };

static int system_input_visit(const char *path, void *arg)
{
    struct system_input_scan *s = arg;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return 0;
    unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
    unsigned long sw[SW_MAX / (8 * sizeof(long)) + 1] = { 0 };
    size_t w = 8 * sizeof(long);
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
    ioctl(fd, EVIOCGBIT(EV_SW, sizeof sw), sw);
    int power = ((keys[KEY_POWER / w] >> (KEY_POWER % w)) & 1) && !((keys[KEY_A / w] >> (KEY_A % w)) & 1);
    int home_key = 0;
    for (int code = 0; code <= KEY_MAX && !home_key; code++)
        home_key = ((keys[code / w] >> (code % w)) & 1) && keys_alone_action(code) == K_HOME;
    int lid = (sw[SW_LID / w] >> (SW_LID % w)) & 1;
    int tablet_sw = (sw[SW_TABLET_MODE / w] >> (SW_TABLET_MODE % w)) & 1;
    if (!(power || home_key || lid || tablet_sw)) { close(fd); return 0; }
    s->fds[s->n++] = fd;
    if (lid && nlid < (int)(sizeof lid_fds / sizeof *lid_fds)) lid_fds[nlid++] = fd;
    if (tablet_sw && ntablet_sw < (int)(sizeof tablet_sw_fds / sizeof *tablet_sw_fds))
        tablet_sw_fds[ntablet_sw++] = fd;
    return s->n == s->max;
}

static int system_inputs(int *fds, int max)
{
    struct system_input_scan s = { .fds = fds, .max = max };
    nlid = ntablet_sw = 0;
    if (max > 0 && base_input_event_each(system_input_visit, &s) < 0)
        say("init: scan system inputs: %s", strerror(errno));
    return s.n;
}

static int switch_active(const int *fds, int n, unsigned code)
{
    size_t w = 8 * sizeof(long);
    for (int i = 0; i < n; i++) {
        unsigned long sw[SW_MAX / (8 * sizeof(long)) + 1] = { 0 };
        if (ioctl(fds[i], EVIOCGSW(sizeof sw), sw) >= 0 && ((sw[code / w] >> (code % w)) & 1)) return 1;
    }
    return 0;
}

static int tablet_switch_state(void) { return switch_active(tablet_sw_fds, ntablet_sw, SW_TABLET_MODE); }

static void lid_wake(int on)
{
    DIR *d = opendir("/sys/bus/acpi/devices");
    char path[320];
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (strncmp(e->d_name, "PNP0C0D:", 8) == 0) {
            snprintf(path, sizeof path, "/sys/bus/acpi/devices/%s/physical_node/power/wakeup", e->d_name);
            write_file(path, on ? "enabled" : "disabled");
        }
    }
    if (d) closedir(d);
}

static int docked(void)
{
    DIR *d = opendir("/sys/class/drm");
    int found = 0;
    for (struct dirent *e; d && !found && (e = readdir(d)) != NULL;) {
        const char *dash = strchr(e->d_name, '-');
        char path[300], status[16] = "";
        if (strncmp(e->d_name, "card", 4) != 0 || !dash || monitor_internal(dash + 1)) continue;
        snprintf(path, sizeof path, "/sys/class/drm/%s/status", e->d_name);
        base_read_line(path, status, sizeof status);
        found = strncmp(status, "connected", 9) == 0;
    }
    if (d) closedir(d);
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
#define POWER_SUPPLY_CLASS POWER_SUPPLY_ROOT
#endif
#define BATTERY_ACTION_MS 20000 /* upower's UP_DAEMON_ACTION_DELAY (up-daemon.c): power can come back */
#define BATTERY_RECHECK_MIN_S 30 /* upower's UP_DAEMON_SHORT_TIMEOUT (up-constants.h) */

struct batteries {
    int count;      /* system batteries present */
    int discharging;
    enum power_supply_ac_state ac; /* observed only, never inferred */
    int no_trip;    /* one without a trip point (_BTP): nothing tells when it gets low */
    double percent;
    double seconds; /* until battery_critical at the present draw; -1 unknown */
    double energy_uwh; /* all of them, when every one reports energy; -1 unknown */
};

struct battery_scan {
    struct batteries *b;
    int set_trip, complete, unit, discharging;
    double now, full, rate, percents;
};

/* ACPI's writable alarm calls _BTP in the pack's own units (drivers/acpi/
 * battery.c). It wakes a sleeping machine and sends a power_supply uevent
 * at the threshold. An alarm of zero means no _BTP, as also checked by
 * systemd's battery_trip_point_alarm_exists (src/sleep/battery-capacity.c). */
static void battery_observe_pack(const char *name, const struct power_supply_pack *p, void *arg)
{
    struct battery_scan *s = arg;
    int unit = p->unit_is_charge ? 2 : 1;
    if (p->raw_now >= 0 && p->raw_full > 0 && (!s->unit || s->unit == unit)) {
        s->unit = unit;
        s->now += (double)p->raw_now;
        s->full += (double)p->raw_full;
        enum power_supply_sample key = p->unit_is_charge ? POWER_PACK_CURRENT_NOW : POWER_PACK_POWER_NOW;
        if (p->valid & (1u << key))
            s->rate += p->raw_rate < 0 ? -(double)p->raw_rate : (double)p->raw_rate;
    } else {
        s->complete = 0;
    }
    s->discharging |= p->state == PS_DISCHARGING;
    long long cap = p->raw[POWER_PACK_CAPACITY];
    s->percents += cap < 0 ? 0 : cap > 100 ? 100 : (double)cap;
    long long alarm = p->raw_alarm;
    if (alarm <= 0) {
        s->b->no_trip = 1;
    } else if (s->set_trip && battery_critical > 0) {
        /* A temporarily unreadable charge_now does not invalidate charge_full. */
        long long full = p->raw_now >= 0 && p->raw_full > 0 ? p->raw_full : p->raw[POWER_PACK_CHARGE_FULL];
        long long want = full / 100 * battery_critical / 1000 * 1000; /* kernel keeps it /1000 */
        if (want > 0 && (alarm - want > 1000 || want - alarm > 1000)) {
            char path[sizeof POWER_SUPPLY_CLASS + NAME_MAX + sizeof "/alarm/"], value[24];
            snprintf(path, sizeof path, "%s/%s/alarm", POWER_SUPPLY_CLASS, name);
            snprintf(value, sizeof value, "%lld", want);
            if (write_file(path, value) == 0) {
                say("init: %s: trip point %lld -> %lld (battery_critical %d %%)", name, alarm, want,
                    battery_critical);
            } else {
                say("init: %s: cannot set the trip point: %s", name, strerror(errno));
                s->b->no_trip = 1;
            }
        }
    }
}

static void batteries_read(struct batteries *b, int set_trip)
{
    *b = (struct batteries){ .seconds = -1, .energy_uwh = -1 };
    struct battery_scan s = { .b = b, .set_trip = set_trip, .complete = 1 };
    struct power_supply_snapshot snap;
    if (power_supply_snapshot(POWER_SUPPLY_CLASS, POWER_SCAN_PACKS | POWER_SCAN_RAW | POWER_SCAN_ALARM,
                              &snap, battery_observe_pack, &s) < 0)
        return;
    b->count = snap.batteries;
    b->ac = snap.ac.system;
    /* Even confirmed AC can be too weak to keep the batteries charged. */
    b->discharging = s.discharging && !snap.charging && !snap.full;
    if (b->count > 0)
        b->percent = s.complete ? 100 * s.now / s.full : s.percents / b->count;
    if (s.complete && s.unit == 1)
        b->energy_uwh = s.now;
    if (s.complete && s.full > 0 && s.rate > 0)
        b->seconds = 3600 * (s.now - s.full * battery_critical / 100) / s.rate;
}

/* On battery at or below battery_critical (systemd's
 * battery_is_discharging_and_low, src/shared/battery-util.c, at its 5 %). */
static int battery_low(void)
{
    struct batteries b;

    if (battery_critical <= 0) return 0;
    batteries_read(&b, 0);
    return b.count > 0 && b.discharging && b.percent <= battery_critical;
}

/* Look at the batteries: at boot, on a power_supply uevent, when the
 * fallback below is due. On battery at or below battery_critical, the action
 * is due BATTERY_ACTION_MS after entering the critical state, as upower takes
 * its CriticalPowerAction (up_daemon_set_warning_level, take_action_timeout_cb);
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
    if (battery_critical <= 0) { battery_act_at = -1; battery_notified = 0; return; }
    batteries_read(&b, 1);
    if (b.count == 0 || !b.discharging || b.percent > battery_critical) {
        if (battery_act_at >= 0) {
            say("init: battery: %.0f %%, %s: no critical-battery action", b.percent,
                b.discharging ? "above battery_critical again" : "power is back");
        }
        battery_act_at = -1;
        battery_notified = 0;
        if (b.count > 0 && b.discharging && b.no_trip) {
            double s = b.seconds > 0 ? b.seconds / 2 : (b.percent - battery_critical) * 30;
            battery_check_at = base_monotonic_ms() + (s > BATTERY_RECHECK_MIN_S ? s : BATTERY_RECHECK_MIN_S) * 1e3;
        }
        return;
    }
    int arm = battery_act_at < 0;
    if (!arm && battery_notified) return;
    char text[160];
    double now = base_monotonic_ms();
    if (arm) battery_act_at = now + BATTERY_ACTION_MS;
    double left = battery_act_at - now;
    snprintf(text, sizeof text, "%.0f %% left. Connect the charger, or the computer %s in %d s.", b.percent,
             resume_dev[0] ? "hibernates" : "powers off", left > 0 ? (int)((left + 999) / 1000) : 0);
    if (arm) say("init: battery critical: %s", text);
    if (battery_notified) return;
    if (base_notify(&(struct base_notification){ .bus = "/run/user/0/bus", .app = "Battery",
            .summary = "Battery critically low", .body = text, .critical = 1,
            .spawn = base_child_spawn, .unblock = &handled }, NULL) >= 0) {
        battery_notified = 1;
    } else if (errno == ENOENT) {
        double retry = base_monotonic_ms() + 1000;
        if (retry < battery_act_at) battery_check_at = retry;
    } else {
        say("init: battery notification: %s", strerror(errno));
        battery_notified = 1;
    }
}

/* Native AC/battery laptop power-profile policy. Caches last applied AC state
 * and effective profile so routine 1% battery uevents do not rewrite sysfs.
 * Every write is best-effort: missing or read-only sysfs knobs are ignored. */
static void apply_power_profile(int force)
{
    static const struct { const char *profile, *epp1, *epp2, *acpi; } map[] = {
        { "power", "balance_power", "power", "low-power" },
        { "balanced", "balance_performance", NULL, "balanced" },
        { "performance", "performance", NULL, "performance" },
    };
    struct batteries b;
    batteries_read(&b, 0);
    int on_ac = b.count == 0 || (b.ac == POWER_AC_ONLINE && !b.discharging);
    const char *effective = strcmp(power_profile, "auto") == 0 ? (on_ac ? "balanced" : "power") : power_profile;
    if (!force && power_ac_applied == on_ac && strcmp(power_profile_applied, effective) == 0) return;
    power_ac_applied = on_ac;
    snprintf(power_profile_applied, sizeof power_profile_applied, "%s", effective);

    size_t m = 1; /* balanced */
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) {
        if (strcmp(effective, map[i].profile) == 0) { m = i; break; }
    }
    int applied = 0;
    DIR *d = opendir("/sys/devices/system/cpu");
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (strncmp(e->d_name, "cpu", 3) != 0 || !isdigit((unsigned char)e->d_name[3])) continue;
        char path[384], avail[256];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/%s/cpufreq/energy_performance_available_preferences", e->d_name);
        if (base_read_line(path, avail, sizeof avail) <= 0) continue;
        const char *want = token_in_list(avail, map[m].epp1) ? map[m].epp1 :
                           (map[m].epp2 && token_in_list(avail, map[m].epp2)) ? map[m].epp2 : NULL;
        if (!want) continue;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/%s/cpufreq/energy_performance_preference", e->d_name);
        if (write_file(path, want) == 0) applied = 1;
    }
    if (d) closedir(d);

    char choices[160];
    if (base_read_line("/sys/firmware/acpi/platform_profile_choices", choices, sizeof choices) > 0 &&
        token_in_list(choices, map[m].acpi) && write_file("/sys/firmware/acpi/platform_profile", map[m].acpi) == 0)
        applied = 1;
    if (applied) say("init: power profile: %s (%s)", effective, on_ac ? "AC" : "battery");
}

/* Follow systemd-sleep(8)'s pre/post argv and SYSTEMD_SLEEP_ACTION, but only
 * for LOCachy's own hooks. Run them in parallel; failed or timed-out hooks are
 * named, and the latter are killed with their sessions. */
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
    if (!d) {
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
        if (!name) { say("init: %s hook %s left out: out of memory", label, e->d_name); continue; }
        names[n++] = name;
    }
    closedir(d);
    if (!n) { free(names); return; }
    qsort(names, n, sizeof *names, hook_name_cmp);
    pid_t *pids = calloc(n, sizeof *pids);
    if (!pids) say("init: no %s hooks run: out of memory", label);
    double deadline = base_monotonic_ms() + max_ms;
    for (size_t i = 0; pids && i < n; i++) {
        if (base_monotonic_ms() >= deadline) {
            say("init: %s hook deadline reached before starting %s", label, names[i]);
            break;
        }
        char path[PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", dir, names[i]) >= (int)sizeof path) continue;
        char *const argv[] = { names[i], (char *)when, (char *)asked, NULL };
        pids[i] = spawn(path, argv, SPAWN_SESSION | SPAWN_LOG,
                        operation ? "SYSTEMD_SLEEP_ACTION" : NULL, operation);
    }
    double cleanup_until = 0;
    unsigned cleanup_tries = 0;
    while (pids) {
        size_t left = 0;
        for (size_t i = 0; i < n; i++) {
            if (pids[i] <= 0) continue;
            int status;
            pid_t r = waitpid(pids[i], cleanup_until ? NULL : &status, WNOHANG);
            if (r == 0 || (r < 0 && errno == EINTR)) { left++; continue; }
            if (!cleanup_until) {
                if (r < 0) say("init: %s hook %s: wait: %s", label, names[i], strerror(errno));
                else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                    say("init: %s hook %s failed: status %d", label, names[i],
                        WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
            }
            pids[i] = 0;
        }
        if (!left) break;
        double now = base_monotonic_ms();
        if (cleanup_until) {
            if (++cleanup_tries >= 50 || now >= cleanup_until) break;
        } else if (now >= deadline) {
            for (size_t i = 0; i < n; i++) if (pids[i] > 0) {
                say("init: %s hook %s did not finish within %d ms; sending SIGKILL", label, names[i], max_ms);
                kill(-pids[i], SIGKILL);
                kill(pids[i], SIGKILL);
            }
            cleanup_until = base_monotonic_ms() + 500;
            continue;
        }
        usleep(10000);
    }
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
    free(pids);
}

static void sleep_hooks(const char *when, const char *asked, const char *operation)
{
    run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, when, asked, operation);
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
        if (fd >= 0) close(fd);
        say("init: no wake alarm: %s", strerror(err));
        return -1;
    }
    return fd;
}

static int wake_alarm_fired(int fd)
{
    uint64_t ticks;
    return fd >= 0 && read(fd, &ticks, sizeof ticks) == (ssize_t)sizeof ticks;
}

static void power_drop(int i)
{
    close(power_fds[i]);
    power_fds[i] = -1;
    power_subscribed &= ~(1u << i);
}

static void power_send(int i, const char *text)
{
    size_t len = strlen(text);
    if (send(power_fds[i], text, len, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)len) power_drop(i);
}

static void power_accept(void)
{
    int fd = accept4(power_listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    struct ucred peer;
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && len == sizeof peer && peer.uid == 0) {
        for (int i = 0; i < POWER_CLIENTS; i++) {
            if (power_fds[i] >= 0) continue;
            power_fds[i] = fd;
            return;
        }
    }
    close(fd);
}

static void power_command(int i)
{
    char cmd[65], reply[128];
    ssize_t n = recv(power_fds[i], cmd, sizeof cmd - 1, MSG_DONTWAIT | MSG_TRUNC);
    if (n <= 0) {
        if (n == 0 || (errno != EAGAIN && errno != EINTR)) power_drop(i);
        return;
    }
    if (n >= (ssize_t)sizeof cmd || memchr(cmd, '\0', (size_t)n)) {
        power_send(i, "error unknown command");
        return;
    }
    cmd[n] = '\0';
    if (strcmp(cmd, "subscribe") == 0) {
        power_subscribed |= 1u << i;
        power_send(i, "ok");
    } else if (strcmp(cmd, "status") == 0) {
        char states[64];
        int can_sleep = base_read_line("/sys/power/state", states, sizeof states) >= 0 && token_in_list(states, "mem");
        snprintf(reply, sizeof reply, "ok locked=%d jobs=%d sleep_inhibited=%d can_sleep=%d", locked,
                 jobs_running_cgroups_at(JOBS_CGROUP, -1, NULL) != 0, !!apps_sleep_inhibited(), can_sleep);
        power_send(i, reply);
    } else if (strcmp(cmd, "sleep") == 0 || strcmp(cmd, "reboot") == 0 || strcmp(cmd, "poweroff") == 0) {
        if (locked) { power_send(i, "error screen is locked"); return; }
        if (strcmp(cmd, "sleep") == 0) {
            char why[64];
            if (request_sleep("power.sock", why, sizeof why) == 0) power_send(i, "ok");
            else {
                snprintf(reply, sizeof reply, "error %s", why);
                power_send(i, reply);
            }
        } else {
            int jobs = jobs_running_cgroups_at(JOBS_CGROUP, -1, NULL);
            if (jobs != 0) {
                power_send(i, jobs > 0 ? "error system job running" : "error cannot confirm system job state");
                return;
            }
            power_send(i, "ok");
            if (strcmp(cmd, "reboot") == 0) restart();
            else power_off();
        }
    } else {
        power_send(i, "error unknown command");
    }
}

/* One prepare/resume pair even when a closed lid goes from mem to disk. */
static void power_notify_sleep(int preparing)
{
    static int announced;
    if (preparing == announced) return;
    announced = preparing;
    for (int i = 0; i < POWER_CLIENTS; i++) {
        if (power_subscribed & (1u << i)) power_send(i, preparing ? "prepare-sleep 1" : "prepare-sleep 0");
    }
}

static void woke_up(double slept)
{
    power_notify_sleep(0);
    say("init: woke up after %.1f s asleep", slept);
    idle_power_wake();
    blank_tried = 0;
    blank_active_at = base_monotonic_ms();
    apply_power_profile(1);
    spawn(settings_argv[0], settings_argv + 1, 0, NULL, NULL);
    screen_flush();
}

enum hibernate_wake { HIBERNATE_IN_SUSPEND, HIBERNATE_STANDALONE };

static int hibernate_attempt(const char *asked, enum hibernate_wake wake)
{
    double started = 0;
    if (wake == HIBERNATE_STANDALONE) { started = uptime(); lid_holdoff_until = base_monotonic_ms() + lid_holdoff * 1e3; }
    int closed = switch_active(lid_fds, nlid, SW_LID), failed;
    if (closed) lid_wake(lid_wakes_from_disk);
    for (;;) {
        say("init: hibernating to %s", swap_dev);
        power_notify_sleep(1);
        sleep_hooks("pre", asked, "hibernate");
        zram_swap_set(0, "before hibernation");
        save_log();
        sync();
        failed = write_file("/sys/power/state", "disk") < 0;
        int err = errno;
        sleep_hooks("post", asked, "hibernate");
        if (failed) say("init: cannot hibernate: %s", strerror(err));
        else say("init: back from hibernation");
        if (zram_enabled) zram_swap_set(1, NULL);
        if (failed || !closed || !lid_wakes_from_disk || !switch_active(lid_fds, nlid, SW_LID)) break;
        say("init: the closed lid woke the machine from disk; again without lid wakeup");
        lid_wakes_from_disk = 0;
        lid_wake(0);
    }
    if (closed) lid_wake(1);
    if (wake == HIBERNATE_STANDALONE) {
        if (failed) power_notify_sleep(0);
        else woke_up(uptime() - started);
    }
    return failed ? -1 : 0;
}

static double suspend(int lid)
{
    double a = uptime();
    int slept = 0, refused = 0;
    const char *asked = lid && resume_dev[0] ? "suspend-then-hibernate" : "suspend";
    save_log();
    sync();
    if (mem_sleep[0] && write_file("/sys/power/mem_sleep", mem_sleep) < 0)
        say("init: mem_sleep %s: %s; the kernel's mode instead", mem_sleep, strerror(errno));
    if (lid && resume_dev[0] && hibernate_at < 0) hibernate_at = a + hibernate_after;
    if (lid && !resume_dev[0]) say("init: timed hibernation unavailable: no resume device");
    for (;;) {
        lid_holdoff_until = base_monotonic_ms() + lid_holdoff * 1e3;
        if (lid && !switch_active(lid_fds, nlid, SW_LID)) {
            say("init: the lid is open again: not sleeping");
            hibernate_at = -1;
            break;
        }
        int low = lid && battery_low(), fired = 0;
        int due = low || (lid && hibernate_at >= 0 && hibernate_at - uptime() < ALARM_MIN_S);
        if (!due) {
            power_notify_sleep(1);
            sleep_hooks("pre", asked, "suspend");
            int alarm = lid && hibernate_at >= 0 ? wake_alarm(hibernate_at - uptime()) : -1;
            if (lid && hibernate_at >= 0 && alarm < 0) {
                say("init: timed hibernation unavailable; sleeping until woken");
                hibernate_at = -1;
            }
            say("init: going to sleep");
            int failed = write_file("/sys/power/state", "mem") < 0, err = errno;
            fired = wake_alarm_fired(alarm);
            if (alarm >= 0) close(alarm);
            sleep_hooks("post", asked, "suspend");
            double left = hibernate_at >= 0 ? hibernate_at - uptime() : -1;
            if (failed && err == EBUSY && hibernate_at >= 0 && left < ALARM_MIN_S) {
                say("init: the kernel will not suspend %.1f s before the wake alarm: hibernating now", left);
                due = 1;
            } else if (failed) {
                char dev[64], step[32], no[24];
                base_read_line("/sys/power/suspend_stats/last_failed_dev", dev, sizeof dev);
                base_read_line("/sys/power/suspend_stats/last_failed_step", step, sizeof step);
                say("init: cannot sleep: %s; the kernel's last failure: device \"%s\", errno %lld, step \"%s\"", strerror(err),
                    dev, base_read_line("/sys/power/suspend_stats/last_failed_errno", no, sizeof no) >= 0 ? atoll(no) : -1, step);
                refused = 1;
                break;
            } else {
                slept = 1;
                if (!lid || !switch_active(lid_fds, nlid, SW_LID)) { hibernate_at = -1; break; }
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
                if (!due) { say("init: woke up with the lid still closed; back to sleep"); continue; }
            }
        }
        hibernate_at = -1;
        if (low && !resume_dev[0]) {
            say("init: battery critical with the lid closed, no resume device: powering off");
            battery_power_off();
            break;
        }
        say("init: %s with the lid closed: hibernating", low ? "battery critical" : fired ? "the wake alarm" :
            "the hibernation deadline");
        if (hibernate_attempt(asked, HIBERNATE_IN_SUSPEND) == 0) { slept = 1; break; }
        if (low) {
            say("init: battery critical and the image could not be written: powering off");
            battery_power_off();
            break;
        }
        if (!switch_active(lid_fds, nlid, SW_LID)) break;
    }
    double b = uptime();
    if (slept) woke_up(b - a);
    else power_notify_sleep(0);
    return refused ? -1 : b - a;
}

/* Recheck the switch level after debounce, holdoff, and output changes, as
 * logind does. Open clears timers; closed locks, then sleeps only when
 * undocked. Persistent suspend refusal falls back to hibernation. */
#define EXTDISPLAY_LID_STOP_MS 5000.0
static void sleep_finish(enum pending_sleep_kind kind)
{
    if (kind == SLEEP_REQUEST) {
        if (shutdown_how >= 0) say("init: sleep cancelled: shutdown in progress");
        else if (apps_sleep_inhibited()) say("init: sleep cancelled: inhibited by active session");
        else suspend(0);
        return;
    }
    if (kind == SLEEP_BATTERY) {
        if (hibernate_attempt("hibernate", HIBERNATE_STANDALONE) == 0) {
            battery_check();
            return;
        }
        say("init: battery critical: powering off");
        battery_power_off();
        return;
    }
    /* A session that keeps the machine awake (apps.c) holds a closed lid's
     * sleep, not its lock: looked at again, as the session may end. */
    if (apps_sleep_inhibited()) {
        say("init: the lid is closed; a session keeps the machine awake%s", locked ? " (it is locked)" : "");
        lid_check_at = base_monotonic_ms() + 5000;
        return;
    }
    double slept = suspend(1);
    if (slept >= 0) {
        suspend_failures = 0;
    } else if (++suspend_failures >= 2 && resume_dev[0] && switch_active(lid_fds, nlid, SW_LID)) {
        say("init: the kernel refused to suspend %d times with the lid closed: hibernating", suspend_failures);
        hibernate_at = -1;
        if (hibernate_attempt("hibernate", HIBERNATE_STANDALONE) == 0) suspend_failures = 0;
        else say("init: POWER: cannot suspend or hibernate; the machine is up with the lid closed");
    }
    if (switch_active(lid_fds, nlid, SW_LID)) {
        /* Refused again and again (no resume device): 2, 4, 8, 16, then 32 s apart at least. */
        int n = suspend_failures < 5 ? suspend_failures : 5;
        double retry = n > 0 ? base_monotonic_ms() + ALARM_MIN_S * 1e3 * (double)(1 << (n - 1)) : 0;
        lid_check_at = retry > lid_holdoff_until ? retry : lid_holdoff_until;
    }
}

static int request_sleep(const char *who, char *err, size_t err_size)
{
    const char *why = shutdown_how >= 0 ? "shutdown in progress" :
                      pending_sleep != SLEEP_NONE ? "sleep already in progress" :
                      apps_sleep_inhibited() ? "inhibited by active session" : NULL;
    if (why) {
        snprintf(err, err_size, "%s", why);
        return -1;
    }
    say("init: sleep requested (%s)", who);
    if (lock_wait_begin(SLEEP_REQUEST)) sleep_finish(SLEEP_REQUEST);
    return 0;
}

static void lid_changed(int edge)
{
    if (shutdown_how >= 0) return;
    int closed = switch_active(lid_fds, nlid, SW_LID);
    if (!closed || tablet_derive(&tablet).ignore_lid_now) {
        if (!closed) {
            if (lid_check_at >= 0 || hibernate_at >= 0 || suspend_failures) say("init: the lid is open");
            suspend_failures = 0;
        } else if (edge) say("init: lid closed in tablet mode (tablet_ignore_lid=1): ignoring");
        if (pending_sleep == SLEEP_LID) { pending_sleep = SLEEP_NONE; pending_lock_deadline = -1; }
        lid_check_at = -1;
        lid_ext_deadline = 0;
        hibernate_at = -1;
        return;
    }
    /* Union of the unplug/live-link exit lock rule and the lid-close lock rule:
     * latch any idle lock due on the live link before tearing extdisplay down. */
    latch_lock_due();
    int ext_stopping = 0;
    double now = base_monotonic_ms();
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
            ext_stopping = 1;
        }
    }
    update_caps_owner();
    if (apps_stop_program("extdisplay")) ext_stopping = 1;
    if (!ext_stopping) lid_ext_deadline = 0;
    else if (lid_ext_deadline <= 0) lid_ext_deadline = base_monotonic_ms() + EXTDISPLAY_LID_STOP_MS + 1000.0;
    else if (base_monotonic_ms() >= lid_ext_deadline) {
        say("init: lid closed: extdisplay still present after deadline; continuing");
        ext_stopping = 0;
    }
    if (edge) say("init: lid closed");
    if (edge || (lock_due && !locked)) lock_enter(LOCK_FAIL_CLOSED);
    if (base_monotonic_ms() < lid_holdoff_until) {
        double at = lid_holdoff_until;
        if (ext_stopping) {
            double poll_at = base_monotonic_ms() + 100;
            if (poll_at < at) at = poll_at;
        }
        lid_check_at = at;
        if (edge) {
            say("init: the lid is closed within the holdoff; looking again in %.0f s",
                (lid_holdoff_until - base_monotonic_ms()) / 1e3);
        }
        return;
    }
    lid_check_at = -1;
    if (docked()) {
        if (edge) say("init: lid closed, another screen connected: not sleeping");
        hibernate_at = -1; /* in use: an old deadline must not hibernate it once undocked */
        if (ext_stopping) lid_check_at = base_monotonic_ms() + 100;
        return;
    }
    if (!edge && !ext_stopping) say("init: the lid is closed, no other screen");
    if (ext_stopping) {
        lock_enter(LOCK_FAIL_CLOSED);
        lid_check_at = base_monotonic_ms() + 100;
        return;
    }
    if (pending_sleep != SLEEP_NONE || !lock_wait_begin(SLEEP_LID)) return;
    sleep_finish(SLEEP_LID);
}

/* The critical-battery action, due BATTERY_ACTION_MS into the critical state:
 * still on battery at or below battery_critical, hibernate (locked first: it
 * comes back as it went; a system job that runs goes on after the resume),
 * else, or if the image cannot be written, power off cleanly (shut_down;
 * battery_power_off: a system job gets a short time first), upower's
 * CriticalPowerAction order without hybrid sleep (up_backend_take_action:
 * Hibernate, then PowerOff). */
static void battery_act(void)
{
    battery_act_at = -1;
    if (!battery_low()) { battery_check(); return; }
    if (resume_dev[0]) {
        say("init: battery critical: hibernating");
        if (!lock_wait_begin(SLEEP_BATTERY)) return;
        sleep_finish(SLEEP_BATTERY);
        return;
    }
    say("init: battery critical: powering off");
    battery_power_off();
}

/* Advance a sleep/hibernate waiting for the lock screen to draw (or 5 s max)
 * without ever blocking PID 1's main event loop. Returns 1 if it acted. */
static int pending_sleep_step(double now)
{
    if (pending_sleep == SLEEP_NONE) return 0;
    if (locked && !lock_shown && locker.pid > 0) {
        if (pending_lock_deadline < 0 || now < pending_lock_deadline) return 0;
        say("init: the lock is not on the screen after %.1f s; going on (the screens are only the lock's)",
            (now - pending_lock_deadline + LOCK_WAIT_MS) / 1e3);
    }
    enum pending_sleep_kind kind = pending_sleep;
    pending_sleep = SLEEP_NONE;
    pending_lock_deadline = -1;
    if (kind == SLEEP_BATTERY) {
        if (battery_low() && resume_dev[0]) sleep_finish(kind);
        else battery_check();
    } else if (kind == SLEEP_REQUEST || (shutdown_how < 0 && switch_active(lid_fds, nlid, SW_LID) && !docked())) {
        sleep_finish(kind);
    }
    return 1;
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
    int counters_ok, discharging;
    uint64_t tsc, energy, energy_units, pkg[4], core[3];
    long long interrupts, battery_uwh;
    char battery[96];
};

static void sample(struct sample *s)
{
    const struct { uint32_t reg; uint64_t *out; } msrs[] = {
        { 0x10, &s->tsc }, { 0x611, &s->energy }, { 0x606, &s->energy_units },
        { 0x60D, &s->pkg[0] }, { 0x3F8, &s->pkg[1] }, { 0x3F9, &s->pkg[2] }, { 0x3FA, &s->pkg[3] },
        { 0x3FC, &s->core[0] }, { 0x3FD, &s->core[1] }, { 0x3FE, &s->core[2] },
    };
    int fd = open("/dev/cpu/0/msr", O_RDONLY | O_CLOEXEC);
    s->t = uptime();
    s->counters_ok = fd >= 0;
    for (size_t i = 0; i < sizeof msrs / sizeof *msrs; i++)
        if (fd < 0 || pread(fd, msrs[i].out, sizeof *msrs[i].out, msrs[i].reg) != sizeof *msrs[i].out)
            *msrs[i].out = 0;
    if (fd >= 0) close(fd);
    FILE *f = fopen("/proc/interrupts", "re");
    char line[1024];
    long long sum = 0;
    while (f && fgets(line, sizeof line, f)) {
        char *p = strchr(line, ':');
        if (!p || strstr(line, "CPU0")) continue;
        for (char *end;; p = end) {
            long long v = strtoll(p + 1, &end, 10);
            if (end == p + 1) break;
            sum += v;
        }
    }
    if (f) fclose(f);
    s->interrupts = sum;
    struct batteries b;
    batteries_read(&b, 0);
    s->battery_uwh = b.energy_uwh < 0 ? -1 : (long long)b.energy_uwh;
    s->discharging = b.discharging;
    snprintf(s->battery, sizeof s->battery, "%s, AC %s",
             b.count == 0 ? "no battery driver" : b.discharging ? "Discharging" : "not discharging",
             b.ac == POWER_AC_UNKNOWN ? "unknown" : b.ac == POWER_AC_ONLINE ? "online" : "offline");
}

static void signal_event(int sig, void *arg)
{
    switch (sig) {
    case SIGCHLD: reap(); break;
    case SIGHUP:
        if (!*(const int *)arg) break;
        read_settings();
        tablet.has_accel = base_dir_any_attr(IIO_DEVICES_DIR, "in_accel_x_raw");
        tablet_apply(TABLET_EV_RECOMPUTE, "SIGHUP", 0);
        if (input_refresh()) input_seen();
        if (zram_enabled && !zram_active) zram_swap_set(1, NULL);
        else if (!zram_enabled && zram_active) zram_swap_set(0, "rc.conf zram=0");
        battery_check();
        apply_power_profile(1);
        break;
    case SIGTERM: restart(); break;
    case SIGINT: person_asked(RB_AUTOBOOT); break;
    case SIGUSR2: power_off(); break;
    case SIG_POWEROFF_NOW:
    case SIG_REBOOT_NOW:
        shutdown_request(sig == SIG_POWEROFF_NOW ? RB_POWER_OFF : RB_AUTOBOOT, 1, -1);
        break;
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
     * the console's keyboard is on, before K_OFF or where it failed; after it,
     * process 1 sees the keys itself) and power off (SIGUSR2); both without
     * waiting for a system job (SIG_POWEROFF_NOW, SIG_REBOOT_NOW). */
    static const int signals[] = { SIGCHLD, SIGHUP, SIGTERM, SIGINT, SIGUSR2, SIG_POWEROFF_NOW, SIG_REBOOT_NOW };
    sigemptyset(&handled);
    for (size_t i = 0; i < sizeof signals / sizeof *signals; i++) sigaddset(&handled, signals[i]);
    /* The helper's output mask is the inherited mask, not our handled set. */
    int sfd = base_signalfd_open(signals, sizeof signals / sizeof *signals, 1, NULL);
    if (sfd < 0) {
        int error = errno;
        sigprocmask(SIG_BLOCK, &handled, NULL); /* retain the boot/child masks on failure */
        say("init: cannot open signal descriptor: %s", strerror(error));
    }
    reboot(RB_DISABLE_CAD);
    /* The host's environment, which everything started here inherits
     * (programs, services, containers' locachy-app): they run as root, so
     * root's home; root's runtime directory (made below, once the root is
     * mounted); the one UTF-8 locale there is. */
    setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/bin", 1);
    setenv("HOME", "/root", 1);
    setenv("XDG_RUNTIME_DIR", "/run/user/0", 1);
    setenv("LANG", "C.UTF-8", 1);

    mount_system_fs(0);
    console_vt = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (console_vt < 0) say("init: /dev/tty0: %s", strerror(errno));
    else {
        if (ioctl(console_vt, KDSKBMODE, K_OFF) < 0) say("init: console keyboard off (K_OFF): %s", strerror(errno));
        tcflush(console_vt, TCIFLUSH);
    }
    say("init: started at %.3f s", started);
    prepare_boot_storage();
    unlock_luks();
    luks_only = luks_root_dev[0] != '\0';
    each_block_dev(check_resume_dev); /* does not return when a hibernated system resumes */
    winmaint_try_shrink();
    explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
    measure_phase("leave-initrd");
    if (coldplug_settled >= 0) { close(coldplug_settled); coldplug_settled = -1; }
    if (coldplug_pid > 0) {
        pid_t pid = coldplug_pid;
        int status = 0;
        coldplug_pid = -1;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == 0) {
            kill(pid, SIGKILL);
            for (int i = 0; i < 100 && waitpid(pid, NULL, WNOHANG) == 0; i++) usleep(10000);
        } else if (r == pid && !(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
            say("init: the initramfs's coldplug failed (status %d); see the modules: lines above",
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        }
    }
    /* The disks first (their drivers built in, or loaded from the initramfs
     * by prepare_boot_storage): the other drivers are modules in the root. */
    const char *data = disks();
    rooted = data != NULL && switch_root() == 0;
    if (rooted) {
        if (winmaint_shrink_status[0]) {
            static const char *const markers[] = { "/run/winmaint-shrink.status",
                                                   "/var/lib/locachy/winmaint/shrink-last.status" };
            mkdir("/var/lib/locachy", 0755);
            mkdir("/var/lib/locachy/winmaint", 0700);
            int failed = 0;
            size_t len = strlen(winmaint_shrink_status);
            for (size_t i = 0; i < sizeof markers / sizeof *markers; i++) {
                if (conf_write_atomic(markers[i], winmaint_shrink_status, len, 0600) < 0) {
                    say("init: winmaint: cannot publish %s: %s; shrink-plan.conf is kept", markers[i], strerror(errno));
                    failed = 1;
                }
            }
            if (strstr(winmaint_shrink_status, "triplet_created=1") != NULL &&
                conf_write_atomic("/var/lib/locachy/winmaint/finalize.pending", "pending\n", 8, 0600) < 0) {
                say("init: winmaint: cannot publish finalize.pending: %s", strerror(errno));
                failed = 1;
            }
            if (!failed && unlink("/var/lib/locachy/winmaint/shrink-plan.conf") < 0 && errno != ENOENT)
                say("init: winmaint: cannot remove shrink-plan.conf: %s", strerror(errno));
        }
        /* XDG_RUNTIME_DIR, made here only: 0711, so that a container reaches
         * the sockets it is given (its display, sound) and nothing else. */
        mkdir("/run/user", 0755);
        mkdir("/run/user/0", 0711);
        if (chmod("/run/user/0", 0711) < 0) {
            say("init: chmod /run/user/0: %s", strerror(errno));
        }
        /* LOCachy's own kernel settings, and nothing else: given a file,
         * systemd-sysctl applies that file only, not what packages put in
         * sysctl.d. No package-driven boot engine (tmpfiles, binfmt) runs
         * here: process 1 owns what changes at boot. */
        char *const sysctl[] = { "systemd-sysctl", "/usr/local/lib/sysctl.d/50-locachy.conf", NULL };
        int kstatus = access("/usr/lib/systemd/systemd-sysctl", X_OK) == 0 ?
                      run("/usr/lib/systemd/systemd-sysctl", sysctl, 0, NULL, 0) : 0;
        if (kstatus != 0) {
            say("init: systemd-sysctl did not apply 50-locachy.conf (status %d)", kstatus);
        }
        save_log();
        read_settings();
        modules_start("");
        say("init: drivers loaded at %.3f s", uptime());
        if (zram_enabled) zram_swap_set(1, NULL);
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
        mkdir(MONITOR_RUNTIME_DIR, 0755);
        power_listen_fd = base_unix_listen(LOCACHY_POWER_SOCK, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
        if (power_listen_fd < 0) say("init: cannot open %s: %s", LOCACHY_POWER_SOCK, strerror(errno));
        t0 = uptime();
        apps_init();
        say("init: applications discovered at %.3f s (%.0f ms)", uptime(), (uptime() - t0) * 1000);
    }
    say("init: opening screen at %.3f s", uptime());
    if (screen_open(rooted ? BASE_FONT : "/font.psf")) {
        console_graphics();
        screen_extended(1);
        screen_describe();
        const struct page boot_page = { { rooted ? "LOCachy: starting home" : "LOCachy: no root (locachy-root)" }, -2 };
        show_page(&boot_page);
    }
    keys_leds(1);
    int nk = keys_open(), npfd = system_inputs(pfd, 8), npfd_boot = npfd, system_lost = 0;
    tablet.has_switch = ntablet_sw > 0;
    tablet.has_accel = base_dir_any_attr(IIO_DEVICES_DIR, "in_accel_x_raw");
    tablet_apply(tablet.has_switch ? (tablet_switch_state() ? TABLET_EV_SWITCH_ON : TABLET_EV_SWITCH_OFF)
                                   : TABLET_EV_RECOMPUTE,
                 tablet.has_switch ? "SW_TABLET_MODE" : NULL, 0);
    if (tablet_last.suppress_now) tablet_suppress_reconcile(1);
    int runtime_watch = -1;
    const struct base_watch_spec runtime_spec = { MONITOR_RUNTIME_DIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE };
    if (rooted) runtime_watch = base_inotify_open(&runtime_spec, 1, NULL);
    activity_open();
    lid_holdoff_until = lid_holdoff * 1e3;
    if (switch_active(lid_fds, nlid, SW_LID) && !tablet_last.ignore_lid_now) lid_check_at = lid_holdoff_until;
    battery_check();
    active_at = blank_active_at = base_monotonic_ms();
    say("init: keyboards: %d, power button and lid: %d, tablet: %d (capable %d), swap: %s, root: %s, esp: %s",
        nk, npfd, tablet.active, tablet_last.capable,
        swap_dev[0] ? swap_dev : "none", rooted ? data : "none", esp_dev[0] ? esp_dev : "none");
    char cmdline[1024];
    struct { const char *prefix; int *out; } boot_ints[] = {
        { "locachy.reboot=", &reboot_s }, { "locachy.sleeptest=", &sleeptest_s },
    };
    if (base_read_text("/proc/cmdline", cmdline, sizeof cmdline) > 0) {
        for (char *w = strtok(cmdline, " \n"); w; w = strtok(NULL, " \n")) {
            for (size_t i = 0; i < sizeof boot_ints / sizeof *boot_ints; i++) {
                size_t len = strlen(boot_ints[i].prefix);
                if (boot_ints[i].out && strncmp(w, boot_ints[i].prefix, len) == 0) {
                    *boot_ints[i].out = atoi(w + len);
                    boot_ints[i].out = NULL; /* first occurrence wins */
                }
            }
        }
    }
    if (reboot_s > 0) say("init: locachy.reboot: rebooting %d s after boot", reboot_s);
    in_main_loop = 1;
    if (rooted && start(&home, home_argv) == 0) {
        if (!login_skip && !luks_passphrase_entered) lock();
        if (!locked) {
            arrange();
            boot_session_start();
        }
    }
    if (rooted) {
        for (size_t i = 0; i < nservices; i++) service_start(&services[i]);
        if (access("/var/lib/locachy/tpm-pending", F_OK) == 0 && access("/usr/local/bin/locachy-tpm", X_OK) == 0) {
            char *const tpm[] = { "locachy-tpm", "enroll", "--pending", "--submit-only", NULL };
            pid_t tpid = spawn("/usr/local/bin/locachy-tpm", tpm, SPAWN_SESSION | SPAWN_LOG, "PYTHONUNBUFFERED", "1");
            say("init: a TPM binding waits: locachy-tpm enroll --pending (pid %d)", (int)tpid);
        }
        int wm_fin = access("/run/winmaint-shrink.status", F_OK) == 0 ||
                     access("/var/lib/locachy/winmaint/finalize.pending", F_OK) == 0 ||
                     access("/var/lib/locachy/winmaint/grow-root.pending", F_OK) == 0;
        if (access("/usr/local/bin/locachy-winmaint", X_OK) == 0 &&
            (wm_fin || access("/var/lib/locachy/winmaint/state.json", F_OK) == 0)) {
            char *const wm[] = { "locachy-winmaint", wm_fin ? "finalize-create" : "boot-guard", NULL };
            pid_t wpid = spawn("/usr/local/bin/locachy-winmaint", wm, SPAWN_SESSION | SPAWN_LOG, "PYTHONUNBUFFERED", "1");
            if (wpid > 0) say("init: winmaint post-boot check started (pid %d)", (int)wpid);
        }
    }

    for (;;) {
        double top_now = base_monotonic_ms();
        if (release_tick(top_now) || pending_sleep_step(top_now)) continue;
        struct pollfd p[1 + 8 + MAX_KBD + MAX_SUPPRESSED + MAX_ACTIVITY + 3 + MAX_TASKS * MAX_DEPTH +
                        5 + APPS_POLL_MAX + 1 + POWER_CLIENTS];
        struct frame *who[sizeof p / sizeof p[0]] = { 0 };
        int signal_j = 0, n = 0;
        p[n++] = (struct pollfd){ .fd = sfd, .events = POLLIN };
        for (int i = 0; i < npfd; i++) p[n++] = (struct pollfd){ .fd = pfd[i], .events = POLLIN };
        int nkfd = keys_fds(kfd, MAX_KBD);
        for (int i = 0; i < nkfd; i++) p[n++] = (struct pollfd){ .fd = kfd[i], .events = POLLIN };
        int suppressed_j = n;
        for (int i = 0; i < nsuppressed; i++) p[n++] = (struct pollfd){ .fd = suppressed[i].fd, .events = POLLIN };
        int suppressed_end = n;
        if (activity_step(ACTIVITY_PREPARE, base_monotonic_ms()))
            for (size_t i = 0; i < nafd; i++) p[n++] = (struct pollfd){ .fd = afd[i], .events = POLLIN };
        int activity_end = n;
        struct frame *all[2 + MAX_TASKS * MAX_DEPTH];
        for (int i = 0, count = frames(all); i < count; i++) {
            if ((all[i] == &home || all[i] == &locker) && all[i]->pid == 0) continue;
            who[n] = all[i];
            p[n++] = (struct pollfd){ .fd = all[i]->ctl, .events = POLLIN };
        }
        int desktop_j = n, uevent_j = n + 1, jobs_j = n + 2, drain_j = n + 3, runtime_j = n + 4;
        int sources[] = { desktop_watch, modules_fd(), jobs_watch, drain_fd, runtime_watch };
        for (size_t i = 0; i < sizeof sources / sizeof *sources; i++)
            p[n++] = (struct pollfd){ .fd = sources[i], .events = POLLIN };
        int apps_j = n, apps_n = apps_poll_fds(p + n, APPS_POLL_MAX);
        n += apps_n;
        int power_j = n;
        for (int i = 0; i < POWER_CLIENTS; i++) p[n++] = (struct pollfd){ .fd = power_fds[i], .events = POLLIN };
        int power_listen_j = n;
        p[n++] = (struct pollfd){ .fd = power_listen_fd, .events = POLLIN };
        double next = -1, timers[] = {
            display_pending ? display_refresh_at : -1, release_next_deadline(),
            pending_sleep != SLEEP_NONE ? pending_lock_deadline : -1, lock_start_at, lid_check_at,
            battery_act_at, battery_check_at, shutdown_at,
            afd_state == AFD_COOLDOWN ? afd_rearm_at : -1, idle_lock_at(), idle_blank_at()
        };
        for (size_t i = 0; i < nservices + sizeof timers / sizeof *timers; i++) {
            double at = i >= nservices ? timers[i - nservices] :
                        services[i].pid == 0 && !services[i].retiring ? services[i].restart_at : -1;
            if (at >= 0 && (next < 0 || at < next)) next = at;
        }
        if (reboot_s > 0) {
            double at = base_monotonic_ms() + ((measured.t == 0 ? MEASURE_FROM : reboot_s) - uptime()) * 1e3;
            if (next < 0 || at < next) next = at;
        }
        int timeout = next < 0 ? -1 : next > base_monotonic_ms() ? (int)(next - base_monotonic_ms()) + 1 : 0;
        int aw = apps_wait_ms();
        if (aw >= 0 && (timeout < 0 || aw < timeout)) timeout = aw;
        if (display_sync_due || apps_publish_due) timeout = 0;
        int ready = poll(p, (nfds_t)n, timeout);
        double now = base_monotonic_ms();
        if (release_tick(now) || pending_sleep_step(now) || refresh_display()) continue;
        int apps_changed = 0, apps_fd_ready = 0;
        if (ready > 0 && p[desktop_j].revents) {
            struct task *t = shared_display_task();
            if (t && t->f[0].display_retained) apps_changed = desktop_watch_refresh(&t->f[0]) > 0;
            display_sync_due = 1;
        }
        for (int i = 0; ready > 0 && i < apps_n; i++) {
            if (p[apps_j + i].revents) { apps_fd_ready = 1; break; }
        }
        if (apps_fd_ready || apps_busy() || display_sync_due || apps_publish_due) {
            int busy_before = apps_busy();
            apps_tick();
            if (apps_fd_ready || busy_before != apps_busy()) display_sync_due = 1;
            apps_publish();
        }
        if (display_sync_due || apps_changed) {
            display_sync_due = 0;
            if ((desktop_watch >= 0 || ready == 0 || !apps_busy() || shared_display_task() == NULL ||
                 exclusive_seat_front() || display_front == shared_display_task()) &&
                sync_display(apps_changed))
                continue;
        }
        for (size_t i = 0; i < nservices; i++) if (service_due(&services[i], now)) service_start(&services[i]);
        if (locked && locker.pid == 0 && lock_start_at >= 0 && lock_start_at <= now) { lock_start(); continue; }
        if (lid_check_at >= 0 && lid_check_at <= now) { lid_check_at = -1; lid_changed(0); continue; }
        if (battery_act_at >= 0 && battery_act_at <= now) { battery_act(); continue; }
        if (battery_check_at >= 0 && battery_check_at <= now) { battery_check(); continue; }
        if (shutdown_at >= 0 && shutdown_at <= now) { shutdown_look(); continue; }
        if (ready == 0) {
            activity_step(ACTIVITY_TIMEOUT, now);
            if (idle_lock_check()) continue;
            idle_blank_check();
        }
        if (reboot_s > 0 && measured.t == 0 && uptime() >= MEASURE_FROM) {
            if (sleeptest_s > 0) {
                struct sample before;
                sample(&before);
                say("init: sleep test: before: battery %s", before.battery);
                int alarm = wake_alarm(sleeptest_s);
                if (alarm < 0) { say("init: sleep test: no wake alarm"); sample(&measured); }
                else {
                    double slept = suspend(0);
                    close(alarm);
                    sample(&measured);
                    say("init: sleep test: after: battery %s", measured.battery);
                    if (slept > 0 && before.battery_uwh > 0 && measured.battery_uwh > 0) {
                        say("init: sleep test: %.0f s asleep, battery %.0f -> %.0f mWh, %.2f W (whole machine)", slept,
                            before.battery_uwh / 1e3, measured.battery_uwh / 1e3,
                            (double)(before.battery_uwh - measured.battery_uwh) * 3600 / 1e6 / slept);
                    }
                }
            } else sample(&measured);
            continue;
        }
        if (reboot_s > 0 && measured.t != 0 && uptime() >= reboot_s) {
            struct sample end;
            sample(&end);
            if (!end.counters_ok) say("init: power: no /dev/cpu/0/msr");
            else {
                double dt = end.t - measured.t, ticks = (double)(end.tsc - measured.tsc);
                double joule = (double)((end.energy - measured.energy) & 0xFFFFFFFF) / (double)(1u << ((end.energy_units >> 8) & 0x1F));
                say("init: power: idle %.0f s: package %.2f W; package C2 %.1f%% C3 %.1f%% C6 %.1f%% C7 %.1f%%; "
                    "core0 C3 %.1f%% C6 %.1f%% C7 %.1f%%; %.0f interrupts/s",
                    dt, joule / dt, 100 * (double)(end.pkg[0] - measured.pkg[0]) / ticks,
                    100 * (double)(end.pkg[1] - measured.pkg[1]) / ticks, 100 * (double)(end.pkg[2] - measured.pkg[2]) / ticks,
                    100 * (double)(end.pkg[3] - measured.pkg[3]) / ticks, 100 * (double)(end.core[0] - measured.core[0]) / ticks,
                    100 * (double)(end.core[1] - measured.core[1]) / ticks, 100 * (double)(end.core[2] - measured.core[2]) / ticks,
                    (double)(end.interrupts - measured.interrupts) / dt);
                if (end.discharging && measured.battery_uwh > 0 && end.battery_uwh > 0)
                    say("init: power: battery %.2f W (whole machine)", (double)(measured.battery_uwh - end.battery_uwh) * 3600 / 1e6 / dt);
                else say("init: power: battery: %s", end.battery);
            }
            say("init: locachy.reboot: rebooting now");
            reboot_s = 0;
            restart();
        }
        if (ready <= 0) continue;
        /* Handle one ready fd, then poll again: handling it can change which fds exist. */
        for (int j = 0; j < n; j++) {
            short ev = p[j].revents;
            if (!ev || j == desktop_j || (j >= apps_j && j < apps_j + apps_n)) continue;
            if (j == signal_j) {
                if (!(ev & POLLIN)) continue;
                int drained_signals = base_signalfd_drain(sfd, signal_event, &rooted);
                if (drained_signals < 0) say("init: cannot read signals: %s", strerror(errno));
                if (drained_signals != 0) break;
                continue;
            }
            if (j >= power_j) {
                if (j == power_listen_j) {
                    if (ev & POLLIN) power_accept();
                    else {
                        say("init: %s listener stopped (poll events %#x)", LOCACHY_POWER_SOCK, (unsigned)ev);
                        close(power_listen_fd);
                        power_listen_fd = -1;
                    }
                } else {
                    int i = j - power_j;
                    if (ev & POLLIN) power_command(i);
                    else power_drop(i);
                }
                break;
            }
            if (j == jobs_j || j == drain_j) {
                if (ev & (j == drain_j ? POLLIN | POLLHUP | POLLERR : POLLIN)) { shutdown_look(); break; }
                continue;
            }
            if (j == runtime_j) {
                const char *base = strrchr(MONITOR_RUNTIME_CONF, '/');
                if (base_inotify_name_changed(runtime_watch, base ? base + 1 : MONITOR_RUNTIME_CONF))
                    runtime_monitors_changed();
                if (ev & (POLLERR | POLLHUP | POLLNVAL)) {
                    close(runtime_watch);
                    mkdir(MONITOR_RUNTIME_DIR, 0755);
                    runtime_watch = base_inotify_open(&runtime_spec, 1, NULL);
                }
                break;
            }
            if (j == uevent_j) {
                if (!(ev & POLLIN)) continue;
                int events = modules_event(), input_ev = modules_input_changed(), lid_again = 0;
                if (events & MODULES_DISPLAY) display_changed();
                if ((input_ev || (events & MODULES_DISPLAY)) && input_refresh()) input_seen();
                if (input_ev || (system_lost && (events & MODULES_DISPLAY))) {
                    int had_sw = tablet.has_switch;
                    for (int i = 0; i < npfd; i++) close(pfd[i]);
                    npfd = system_inputs(pfd, 8);
                    system_lost = npfd < npfd_boot;
                    lid_again = nlid > 0;
                    tablet.has_switch = ntablet_sw > 0;
                    tablet.has_accel = base_dir_any_attr(IIO_DEVICES_DIR, "in_accel_x_raw");
                    if (tablet.has_switch && !had_sw) {
                        tablet_apply(tablet_switch_state() ? TABLET_EV_SWITCH_ON : TABLET_EV_SWITCH_OFF,
                                     "SW_TABLET_MODE hotplug", 1);
                    } else {
                        tablet_apply(TABLET_EV_RECOMPUTE, NULL, 0);
                    }
                }
                if ((lid_again || (events & MODULES_DISPLAY)) && switch_active(lid_fds, nlid, SW_LID)) lid_changed(0);
                if (events & MODULES_POWER) { battery_check(); apply_power_profile(0); }
                break;
            }
            if (who[j]) {
                if (ev & (POLLIN | POLLHUP | POLLERR)) { message(who[j]); break; }
                continue;
            }
            if (j >= 1 && j <= npfd) {
                if (ev & (POLLERR | POLLHUP | POLLNVAL)) {
                    int k = j - 1;
                    say("init: a power button, home key, lid or tablet switch device has gone");
                    for (int i = 0; i < nlid; i++) if (lid_fds[i] == pfd[k]) lid_fds[i--] = lid_fds[--nlid];
                    for (int i = 0; i < ntablet_sw; i++)
                        if (tablet_sw_fds[i] == pfd[k]) tablet_sw_fds[i--] = tablet_sw_fds[--ntablet_sw];
                    close(pfd[k]);
                    memmove(pfd + k, pfd + k + 1, (size_t)(npfd - k - 1) * sizeof *pfd);
                    npfd--;
                    system_lost = 1;
                    tablet.has_switch = ntablet_sw > 0;
                    tablet_apply(TABLET_EV_RECOMPUTE, NULL, 0);
                    break;
                }
                if (!(ev & POLLIN)) continue;
                struct input_event iev[64];
                ssize_t got = read(p[j].fd, iev, sizeof iev);
                int lid = 0, closing = 0, saw_key = 0, sw_tablet = -1;
                for (ssize_t k = 0; got > 0 && k < got / (ssize_t)sizeof *iev; k++) {
                    if (iev[k].type == EV_KEY && iev[k].value == 1) {
                        if (iev[k].code == KEY_POWER) power_button_pressed();
                        else {
                            saw_key = 1;
                            if (keys_alone_action(iev[k].code) == K_HOME && !locked &&
                                !frame_holding(focused()) && !exclusive_seat_front()) {
                                say("init: key_home key %d -> home", iev[k].code);
                                go_home(focus_place);
                            }
                        }
                    } else if (iev[k].type == EV_SW && iev[k].code == SW_LID) {
                        lid = 1;
                        closing |= iev[k].value == 1;
                    } else if (iev[k].type == EV_SW && iev[k].code == SW_TABLET_MODE) {
                        sw_tablet = iev[k].value ? 1 : 0;
                    }
                }
                if (saw_key) input_seen();
                if (sw_tablet >= 0) {
                    tablet_apply(sw_tablet ? TABLET_EV_SWITCH_ON : TABLET_EV_SWITCH_OFF, "SW_TABLET_MODE", 1);
                }
                if (lid) lid_changed(closing);
                break;
            }
            if (j < suppressed_j) {
                if (ev & (POLLERR | POLLHUP | POLLNVAL)) { if (input_refresh()) input_seen(); break; }
                if (ev & POLLIN) { keyboard_action(keys_event(p[j].fd)); break; }
                continue;
            }
            if (j < suppressed_end) {
                int idx = j - suppressed_j;
                if (ev & (POLLERR | POLLHUP | POLLNVAL)) {
                    suppressed_drop_at(idx);
                    if (input_refresh()) input_seen();
                } else if (ev & POLLIN) {
                    suppressed_event(idx);
                }
                break;
            }
            if (j < activity_end) {
                if (ev & (POLLERR | POLLHUP | POLLNVAL)) { if (input_refresh()) input_seen(); }
                else { activity_read(p[j].fd, 0); input_seen(); }
                break;
            }
        }
    }
}
