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
 * While a program holds it (display-hold on power.sock: this computer shown on
 * another one), the shared compositor runs behind whatever has the screens,
 * the lock included, and neither freezes nor stops.
 *
 * That program can give one more screen, a view's: memory whose picture it
 * sends to the other computer (struct view_screen). The session is there then,
 * home, a direct program or the shared display, and on this computer's own
 * screens the program that links the two, or an exclusive session. While
 * locked the view has its own password-only lock screen.
 *
 * The lock owns the displays until its program exits successfully after PAM
 * authentication. Services run independently of screen focus, each in a
 * cgroup of its own, and are reconciled on SIGHUP. Reboot (SIGTERM) and
 * power-off (SIGUSR2) wait for any system job unless forced. Process 1 logs
 * failures and keeps running.
 *
 * Updates take effect by themselves (update_tick): services whose files were
 * replaced restart, a replaced process 1 replaces itself in place handing
 * over everything that runs, and a replaced kernel restarts the machine once
 * nothing of the person's is open.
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
#include <linux/vt.h>
#include <linux/magic.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <signal.h>
#include <stddef.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"
#include "daemon-helpers.h"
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
#include "reexec.h"
#include "config.h"
#include "compute-activity.h"
#include "control-center.h" /* KEEP_AWAKE_STATE */
#include "stale.h"        /* LOCACHY_BOOT_TARGET */
#include "update-state.h" /* UPDATE_STATE_FILE, enum update_step */
#include "view-screen.h"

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
#ifndef INIT_PATH
#define INIT_PATH "/usr/local/lib/locachy/init" /* where make.sh installs process 1 */
#endif
#ifndef INIT_EXE
#define INIT_EXE "/proc/1/exe"                  /* the binary process 1 runs, read by a child */
#endif
#ifndef PROC_ROOT
#define PROC_ROOT "/proc"
#endif
#ifndef UPDATE_STATE
#define UPDATE_STATE UPDATE_STATE_FILE
#endif
#ifndef KERNEL_SWAP_MARK
#define KERNEL_SWAP_MARK "/var/lib/locachy/kernel-swap" /* the last release's process 1 reads it (update_start) */
#endif
#define IMAGE_NAME "locachy.image=" /* locachy-boot's, on each boot image's command line */
#ifndef KEXEC
#define KEXEC "/usr/bin/kexec"
#endif
#ifndef RB_KEXEC
#define RB_KEXEC 0x45584543 /* LINUX_REBOOT_CMD_KEXEC */
#endif
/* Cgroups other programs own, under CGROUP: SSH sessions (tailnet-ssh-client)
 * and compute environments (locachy-compute: env-NAME, vm-NAME). */
#define SSH_PARENT "/locachy-tailnet-ssh"
#define SSH_SESSIONS SSH_PARENT "/sessions"
#define COMPUTE_PARENT "/locachy-compute"
#ifndef COMPUTE_CGROUP_ROOT
#define COMPUTE_CGROUP_ROOT CGROUP COMPUTE_PARENT
#endif
#ifndef COMPUTE_PROC_ROOT
#define COMPUTE_PROC_ROOT PROC_ROOT
#endif
#ifndef COMPUTE_DEV_ROOT
#define COMPUTE_DEV_ROOT "/dev"
#endif
#ifndef COMPUTE_CDI_ETC
#define COMPUTE_CDI_ETC "/etc/cdi"
#endif
#ifndef COMPUTE_CDI_RUN
#define COMPUTE_CDI_RUN "/var/run/cdi"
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
    int holding;            /* enum base_hold: with any it is not frozen */
    int caps_owned;         /* negotiated Caps Lock owned by this live link */
    double stop_deadline;   /* ms: links_stop ending this frame; 0: not */
    int stop_killed;        /* escalated to cgroup.kill after stop_deadline */
    int seat;               /* locachy-seat exclusive DRM-master compositor */
    int shared_display;     /* release display without freezing shared infrastructure */
    int display_ready, display_retained, display_bar_lost, x11_display;
    int stay_on_display;    /* ordinary launch/switch: don't yield at the first ready */
    uint64_t desktop_wait;  /* visible empty-panel generation, or zero */
    uint64_t apps_hash;     /* the container states last pushed to its bar (apps_publish) */
    int apps_sent;          /* apps_hash holds what was sent */
    uint32_t lessee;        /* its DRM lease while it has the screen */
    uint32_t screens;       /* the screens it has (bits of places), while it has them */
    int pointer_kinds;      /* the pointer devices it has: POINTER_* */
    int kbd[MAX_KBD], nkbd; /* the keyboard fds lent to it */
    int *pointer;
    size_t npointer;        /* input devices for its libinput (pointer?) */
    int pointer_wanted;
    int view_own;            /* the shared display's input in a view: this computer's own devices too (own_in_view) */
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

enum service_state { SERVICE_SCHEDULED, SERVICE_RUNNING, SERVICE_RETIRING, SERVICE_RETIRING_WANTED };
enum { SERVICE_STOP_MS = 90000 }; /* SIGTERM to SIGKILL, as systemd's DefaultTimeoutStopSec */
struct service {
    char name[48];          /* NAME of its key service_NAME; it runs in the cgroup CGROUP/svc-NAME */
    char command[256];
    pid_t pid;              /* 0: not running */
    pid_t tree;             /* its session and group (its pid at its start): what it runs; 0: never ran */
    double restart_at;      /* when to start it again, monotonic ms */
    double kill_at;         /* its tree, sent SIGTERM, gets SIGKILL then; 0: no deadline; monotonic ms */
    enum service_state state;
    int live;               /* restarted at once when its files are replaced (live_restart_NAME not "0") */
};

static char *home_argv[] = { "/usr/local/bin/home", NULL };
static char *search_argv[] = { "/usr/local/bin/search", NULL };
static char *settings_argv[] = { "/usr/local/bin/settings", "settings", "--apply", NULL }; /* path, then argv */
static struct frame home;
static char *lock_argv[] = { "/usr/local/bin/lock", NULL };
static struct frame locker;        /* the lock screen, while locked */
static struct frame view_locker;   /* the view's, for the person at the other computer (view_lock_start) */
static double view_lock_at = -1;   /* start that one again then (ms) */
enum lock_phase { LOCK_UNLOCKED, LOCK_CLOSED, LOCK_STARTING, LOCK_RENDERED, LOCK_RETRY };
static enum lock_phase locked;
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
/* Shared power belongs to the compositor. A direct attempt is spent until
 * activity even if DPMS failed; the lock can carry darkness across a handoff. */
enum blank_state { BLANK_LIT = 0, BLANK_TRIED = 1, BLANK_DIRECT = 2, BLANK_SHARED = 4, BLANK_LOCK_DARK = 8 };
static enum blank_state blank_state;
enum idle_wake_reason { IDLE_WAKE, IDLE_RESET, IDLE_INPUT, IDLE_RECLAIM, IDLE_HANDOFF };
static int lock_due;               /* lock_after ran out while a live link held a screen:
                                    * locked once it no longer does (idle_lock_at) */
static int lock_grace;         /* rc.conf lock_grace (seconds): after an idle lock, input
                                    * this soon unlocks without the password (KDE's LockGrace) */
static double lock_grace_until = -1; /* ms: the present idle lock's grace ends; -1: none */
static int keep_awake;             /* the user's Keep awake: no automatic display-off or lock
                                    * until turned off or the next boot */
/* Files other programs look for (state_flag); a test has its own. */
#ifndef LOCK_STATE_FILE
#define LOCK_STATE_FILE "/run/locachy/locked"
#endif
#ifndef KEEP_AWAKE_STATE_FILE
#define KEEP_AWAKE_STATE_FILE KEEP_AWAKE_STATE
#endif
#define MAX_ACTIVITY 32
enum { AFD_OFF = 0, AFD_COOLDOWN = 1, AFD_ARMED = 2 };
static int *afd;                   /* the input devices, read only to see input */
static size_t nafd;
static double afd_rearm_at = -1;   /* ms: do not poll afd[] before this cooldown ends */
static int afd_state = AFD_ARMED;  /* AFD_OFF, AFD_COOLDOWN, AFD_ARMED */
static struct task tasks[MAX_TASKS];
/* The screens (outputs, by connector name; one without a name, all of them,
 * while process 1 cannot tell them apart) and the task each shows, or home
 * (NULL). The keyboard is on focus_place's, the pointer on hover_place's, or
 * on the view's with the keyboard. The lock has them all but the view's; so
 * has the seat's session in front (display_front), but for the shared display
 * while there is a view: it is on the view's alone (front_on). */
#define MAX_SCREENS 8
#define VIEW_PLACE MAX_SCREENS /* the view's slot: a hotplug moves only the others */
#define VIEW_BIT (1u << VIEW_PLACE)
#define VIEW_NAME "VIEW"
struct place {
    char name[32];
    int x, y, w, h;         /* on the desktop, logical pixels; the view's is not on it: no edge leads there */
    int internal;           /* the built-in panel: touch screens and pens are its */
    struct task *task;
};
static struct place places[MAX_SCREENS + 1];
static int nplaces, focus_place, hover_place; /* this computer's own: the first nplaces */
static struct task *display_front;
/* The view's screen, while there is one ("view-screen", power_command). A
 * direct program gets its memory (take-view), never with a lease; the shared
 * display, whose picture there is an output of its own, gets the input devices
 * alone, and only while the keyboard is there. */
static struct view_screen {
    int client;             /* the display hold it came by, a slot of power_fds; -1: there is none */
    int memfd, event;
    uint32_t w, h, scale;   /* pixels, and thousandths */
    int extend;             /* it is one more screen of the shared display, not the only one */
    int renewed;            /* other memory than the program there has */
    int front;              /* enum view_front: what the client was told last */
    unsigned session;       /* a session picture may still be in the view memory */
    uint64_t page;          /* process 1's page that is on it (own_page); 0: none */
} view = { .client = -1, .memfd = -1, .event = -1 };
static struct { struct task *task; pid_t pid; } view_last; /* in the last view when it ended, and waiting since */
static struct task *search_prev; /* task replaced by global search on focus_place */
static int desktop_watch = -1; /* app cgroup changes while the shared display lives */
static const struct base_native_program *pending_seat_window;
static int pending_seat_view = -1;
static int display_sync_due;    /* reap or lost retention can require a display handoff */
static int apps_publish_due;    /* the shared display was thawed: push what changed while it was frozen */
static uint64_t desktop_generation;
#define POINTER_MOVING 1    /* mice, touchpads, TrackPoints (and keyboards, for typing detection) */
#define POINTER_DIRECT 2    /* touch screens and pens on a screen (INPUT_PROP_DIRECT) */
#define POINTER_VIEWER 4    /* those of the person at the other computer (viewer_device) */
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
/* Process 1's own: power buttons, home keys, lid and tablet switches; how many there were at the start, and
 * whether one has gone since. */
static int pfd[8], npfd, npfd_boot, system_lost;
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
static char power_button[16] = "sleep";
static char power_profile_applied[16];  /* effective profile last written to sysfs */
static int power_ac_applied = -1;       /* last AC/battery state applied (0: battery, 1: AC) */
static int zram_enabled = 1;            /* rc.conf zram: "1" (default) on, "0" off */
static int zram_active;                 /* 1 if /dev/zram0 swap is currently active */
static int battery_critical = 5; /* percent: on battery at or below it, hibernate or power off (config) */
static double battery_act_at = -1;   /* ms: the critical battery's action, unless power comes back */
static int battery_notified;
static double battery_check_at = -1; /* ms: retry the warning or check batteries without a trip point */
static int shutdown_how = -1;        /* RB_POWER_OFF, RB_AUTOBOOT: asked for, waiting for a system job */
enum { PROMPT_NONE = 0, PROMPT_RESTART = 1, PROMPT_POWER = 2 };
static int restart_asked;            /* PROMPT_NONE, PROMPT_RESTART (Ctrl+Alt+Del), or PROMPT_POWER (power button) */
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
    int fd, grabbed, keys_down;
    char path[32];
};
static struct suppressed_dev suppressed[MAX_SUPPRESSED];
static int nsuppressed;
/* Non-blocking handoff / pre-sleep lock state (Rule 4.3: PID 1 never waits on a client). */
enum pending_sleep_kind { SLEEP_NONE, SLEEP_LID, SLEEP_BATTERY, SLEEP_REQUEST };
static int request_sleep(const char *who, char *err, size_t err_size);
#define POWER_CLIENTS 8
static int power_listen_fd = -1, power_fds[POWER_CLIENTS] = { -1, -1, -1, -1, -1, -1, -1, -1 };
/* What each client of power.sock is, a bit for its slot: told of sleep; a
 * hold of the shared display, and one told that it runs; the display's
 * controller while a person's input comes from another computer. */
static unsigned power_subscribed, display_holds, holds_ready, view_holds, holds_alone, view_active;
static void power_send(int i, const char *text);
static void power_broadcast(unsigned clients, const char *line, int end);
enum handoff_pending { HANDOFF_NONE, HANDOFF_ARRANGE, HANDOFF_REFRESH };
static unsigned arrange_pending; /* queued continuations, refresh first */
static double handoff_deadline = -1;
static int handoff_draining; /* only while draining an already-readable release reply */
static enum pending_sleep_kind pending_sleep;
static double pending_lock_deadline = -1; /* ms: LOCK_WAIT_MS deadline for pending_sleep */
static struct service *services;
static size_t nservices;
static sigset_t handled;    /* signals read by PID 1 and unblocked in its children */

/* Updates taking effect (update_tick): one state (update-state.h's steps,
 * UPDATE_IDLE to UPDATE_FAILED), at most one child of its own at a time (the
 * scan, the new binary's check, the kexec load), and the person's programs
 * still running replaced files (until they end). */
enum update_child { UPDATE_CHILD_NONE, UPDATE_CHILD_SCAN, UPDATE_CHILD_CHECK, UPDATE_CHILD_KEXEC };
#define UPDATE_PROGRAMS 32
static struct update {
    enum update_step state;
    int scan_due, dirty, jobs_running, watch;
    int carried;            /* restarted came across a re-exec */
    int checked;            /* a check has run or failed: the state file says checked facts only */
    char kexec_failed[256]; /* failure reason for the current UKI, cleared on a new scan/UKI */
    enum update_child child_kind;
    struct base_child child;
    char child_out[16384];
    struct { char name[48], cgroup[128]; } programs[UPDATE_PROGRAMS];
    int nprograms;
    char kernel[200], restart_why[64], restarted[256], method_reason[256], error[256];
    char uki[256], cmdline[1024]; /* the boot target's image and its kernel command line */
    char avoided[64];       /* the installed image, when this start was from another one (update_held) */
    double reexec_at;       /* when process 1 last replaced itself (ms) */
    char written[4096];     /* what UPDATE_STATE_FILE holds */
} upd = { .state = UPDATE_IDLE, .jobs_running = -1, .watch = -1 };
static char update_apply[16] = "all", kernel_swap[8] = "kexec"; /* rc.conf */

/* cgroup.kill of f's cgroup: everything in it ends, frozen or not. */
static void frame_kill(const struct frame *f)
{
    char path[sizeof f->cgroup + sizeof "/cgroup.kill"];
    snprintf(path, sizeof path, "%s/cgroup.kill", f->cgroup);
    if (cgroup_write(AT_FDCWD, path, "1") < 0 && errno != ENOENT)
        say("init: cannot kill %s cgroup: %s", f->name, strerror(errno));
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

/* A swap's signature ends its first page, whose size is the kernel's (4, 16
 * or 64 KiB on arm64), not always 4 KiB. */
static int swap_matches(const char *dev, const char *sig)
{
    long page = sysconf(_SC_PAGESIZE);
    return block_matches(dev, (off_t)(page > 0 ? page : 4096) - 10, sig, 0);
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
static char policy_root_luks_uuid[48], policy_swap_luks_uuid[48];
static int policy_require_luks;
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
        sigprocmask(SIG_UNBLOCK, &handled, NULL); /* SIGTERM ends it between two modules (modload.c) */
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

/* Until the initramfs's drivers have seen every device there is, or the file
 * until (NULL: none) is there; at most 5 s. */
static void boot_drivers_wait(const char *until)
{
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    while (coldplug_settled >= 0 && (!until || access(until, F_OK) != 0)) {
        struct pollfd p = { .fd = coldplug_settled, .events = POLLIN };
        int left = base_deadline_left_ms(&deadline);
        if (poll(&p, 1, until && left > 50 ? 50 : left) > 0) { close(coldplug_settled); coldplug_settled = -1; }
        else if (left <= 0) { say("init: the initramfs's drivers were still loading after 5000 ms; going on"); return; }
    }
}

static const char *boot_failed(const char *why);
static int boot_dev_ready;

static int check_boot_dev(const char *dev)
{
    char label[49];
    if ((block_matches(dev, 1080, "\x53\xEF", 0) && block_matches(dev, 1144, "locachy-root", 1)) ||
        (luks2_identity(dev, label, NULL) == 0 && strcmp(label, "locachy-crypt") == 0)) {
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

/* Read a single KEY=VALUE entry from /etc/locachy/boot-policy, line-anchored.
 * Returns 1 if found and copied into out, 0 otherwise. */
static int boot_policy_get(const char *key, char *out, size_t size)
{
    char text[512];
    ssize_t n = base_read_text("/etc/locachy/boot-policy", text, sizeof text);
    if (n <= 0) return 0;
    size_t klen = strlen(key);
    int found = 0;
    for (char *p = text, *eol; *p; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (len <= klen || strncmp(p, key, klen) != 0 || p[klen] != '=') continue;
        size_t vlen = len - klen - 1;
        if (out && size > 0) {
            if (vlen >= size) vlen = size - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = '\0';
        }
        found = 1;
    }
    return found;
}

static int check_luks_dev(const char *dev)
{
    char label[49], uuid[41];
    if (luks2_identity(dev, label, uuid) != 0) return 0;
    int root = !strcmp(label, "locachy-crypt");
    char *path = root ? luks_root_dev : luks_swap_dev;
    if ((!root && strcmp(label, "locachy-swap-crypt")) || path[0]) return 0;
    const char *want = root ? policy_root_luks_uuid : policy_swap_luks_uuid;
    if (!want[0] || strcasecmp(uuid, want) == 0)
        snprintf(path, sizeof luks_root_dev, "%s", dev);
    else say("init: ignoring %s (%s): LUKS2 UUID does not match boot-policy", dev, label);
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

/* The device that the TPM token in dev's LUKS2 header (systemd-tpm2,
 * locachy-tpm12) needs, as cryptsetup prints it; NULL: no token. Only to wait
 * for it and to say why the passphrase is asked. */
static const char *tpm_token_device(const char *cryptsetup, const char *dev)
{
    static char json[65536];
    char *const argv[] = { "cryptsetup", "luksDump", "--dump-json-metadata", (char *)dev, NULL };
    const struct base_child_spec child = {
        .path = cryptsetup, .argv = argv, .flags = BASE_CHILD_DEFAULT_NULL,
        .out = { .buf = json, .cap = sizeof json },
    };
    if (!dev[0] || base_child_run(&child) != 0) return NULL;
    return strstr(json, "\"systemd-tpm2\"") ? "/dev/tpmrm0" : strstr(json, "\"locachy-tpm12\"") ? "/dev/tpm0" : NULL;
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
static void display_changed(const char *why, int event);

static void draw_page(const struct page *p, int flush)
{
    int extended = screen_is_extended();
    int count = extended ? screen_output_count() : 1, previous = extended ? screen_output_current() : 0;
    for (int i = 0; i < count; i++) {
        if (extended && screen_output_select(i) < 0) continue;
        screen_fill(0, 0, screen_cols(), screen_rows(), BG);
        for (int row = 0; row < 5; row++)
            if (p->line[row]) screen_text(2, 2 + 2 * row, p->line[row], row == p->red ? 0xCC4444 : FG, BG);
    }
    if (extended && previous >= 0 && previous < count) screen_output_select(previous);
    if (flush && screen_show() < 0) display_changed("a screen took no mode for process 1's page", 0);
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
        (ev->kind == OSK_EV_ACTION && ev->action == OSK_ACT_VIS_CHANGED && ev->arg != OSK_FULL)) osk_set_visibility(&luks_osk, OSK_VIS_HIDE);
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
    for (int i = 0; i < t->n; i++) if (input_same(t->device[i].fd, d.fd)) goto skip;
    unsigned long props = 0, keys[KEY_MAX / (sizeof(long) * CHAR_BIT) + 1] = { 0 };
    /* A touchpad advertises POINTER, not DIRECT. Positional
     * axes are queried with EVIOCGABS, which also gives their calibration. */
    ioctl(d.fd, EVIOCGPROP(sizeof props), &props);
    if (base_input_bit(&props, INPUT_PROP_POINTER) && !base_input_bit(&props, INPUT_PROP_DIRECT)) goto skip;
    d.mt = ioctl(d.fd, EVIOCGABS(ABS_MT_POSITION_X), &d.x) == 0 &&
           ioctl(d.fd, EVIOCGABS(ABS_MT_POSITION_Y), &d.y) == 0;
    if (d.mt) {
        struct input_absinfo slot;
        d.type_a = ioctl(d.fd, EVIOCGABS(ABS_MT_SLOT), &slot) < 0;
        if (!d.type_a) d.slot = slot.value;
    } else if (ioctl(d.fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 ||
               !base_input_bit(keys, BTN_TOUCH) ||
               ioctl(d.fd, EVIOCGABS(ABS_X), &d.x) < 0 || ioctl(d.fd, EVIOCGABS(ABS_Y), &d.y) < 0) goto skip;
    if (d.x.maximum > d.x.minimum && d.y.maximum > d.y.minimum) {
        t->device[t->n++] = d;
        return t->n == LUKS_TOUCH_MAX;
    }
  skip:
    close(d.fd);
    return 0;
}

static void ask_secret(const char *title, const char *label, const char *wrong, char *out, size_t size)
{
    char stars[68], line[160], partition[160];
    snprintf(partition, sizeof partition, "Partition: %s%s%s", luks_root_dev,
             luks_root_dev[0] && luks_swap_dev[0] ? ", " : "", luks_swap_dev);
    struct secret_input s = { out, size, 0, 0 };
    struct secret_touches touch = { 0 };
    struct pollfd fds[1 + LUKS_TOUCH_MAX] = { { .fd = open_uevent_socket(), .events = POLLIN } }, *const p = fds + 1;
    const struct base_deadline silent = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    const char *no_input = NULL; /* none came in that time: what became of the log */
    int scan = 1, input = 0;
    struct screen_output screen;
    uint32_t *pixels = NULL;
    int can_draw = screen_output_get(0, &screen) == 0 && screen.pixel_width > 0 && screen.pixel_height > 0;
    osk_init(&luks_osk, 1);
    explicit_bzero(out, size);
    while (!s.done) {
        if (scan) { /* at first, and when an input device came or went */
            scan = input = 0;
            keys_open();
            if (can_draw && touch.n < LUKS_TOUCH_MAX && base_input_event_each(secret_touch_open, &touch) < 0)
                say("init: cannot find touchscreens for the passphrase: %s", strerror(errno));
            for (int i = 0; i < touch.n; i++) p[i] = (struct pollfd){ .fd = touch.device[i].fd, .events = POLLIN };
        }
        struct keys_keyboard keyboard; /* not the volume and power keys, which keys_open takes too */
        if (!input) input = touch.n || keys_keyboards(&keyboard, 1) || gamepad_present();
        if (!input && !no_input && base_deadline_left_ms(&silent) == 0)
            no_input = boot_failed("no keyboard or touch screen for the passphrase");
        size_t nstars = 0;
        for (size_t i = 0; i < s.len && nstars < sizeof stars - 2; i++) nstars += ((unsigned char)out[i] & 0xC0) != 0x80;
        memset(stars, '*', nstars);
        stars[nstars] = '_';
        stars[nstars + 1] = '\0';
        snprintf(line, sizeof line, "%s: %s", label, stars);
        const char *hint = !input && no_input ? _("No keyboard or touch screen found. Connect one: it works at once.") :
            can_draw && luks_osk.vis == OSK_HIDDEN ? _("Touch or press Arrows / X for on-screen keyboard") : NULL;
        struct page page = { { title, !input && no_input ? no_input : partition, wrong, line, hint }, 2 };
        draw_page(&page, 0);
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
                osk_set_visibility(&luks_osk, OSK_VIS_HIDE);
                can_draw = 0;
            }
        }
        screen_flush();
        int k = key_poll_many(fds, (size_t)touch.n + 1, !input && !no_input ? base_deadline_left_ms(&silent) :
                              osk_next_deadline_ms(&luks_osk, base_monotonic_ms()));
        if (fds[0].revents) {
            int lost, seen = base_drain_uevents(fds[0].fd, "input", &lost);
            if (seen < 0) { close(fds[0].fd); fds[0].fd = -1; }
            scan = seen || lost;
        }
        if (k == K_DEL && (keys_modifiers() & (KEYS_CTRL | KEYS_ALT | KEYS_SHIFT | KEYS_META)) == (KEYS_CTRL | KEYS_ALT)) {
            osk_set_visibility(&luks_osk, OSK_VIS_HIDE);
            page.line[4] = "Restart the computer now? Y: yes, N or Esc: no";
            for (;;) {
                draw_page(&page, 1);
                int a = key_get();
                if (a == 'y' || a == 'Y') { say("init: Ctrl+Alt+Del at the passphrase: rebooting"); sync(); reboot(RB_AUTOBOOT); break; }
                if (a == 'n' || a == 'N' || a == 27) break;
            }
            continue;
        }
        int nav = k == K_UP || k == K_DOWN || k == K_LEFT || k == K_RIGHT || k == K_ACT_OSK;
        if (can_draw && nav && luks_osk.vis == OSK_HIDDEN) {
            osk_set_visibility(&luks_osk, OSK_VIS_EXPAND);
            osk_nav(&luks_osk, k == K_ACT_OSK ? K_RIGHT : k, secret_osk_emit, &s);
        } else if (!osk_nav(&luks_osk, k, secret_osk_emit, &s)) {
            if (luks_osk.vis == OSK_FULL && (k == 27 || k == K_ACT_OSK)) osk_set_visibility(&luks_osk, OSK_VIS_HIDE);
            else secret_edit(&s, k, keys_typed(k));
        }
        for (int i = 0; !s.done && i < touch.n; i++) {
            if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                osk_touch(&luks_osk, OSK_TOUCH_CANCEL, 0, 0, 0, 0, NULL, NULL);
                close(p[i].fd);
                p[i] = p[--touch.n];
                touch.device[i--] = touch.device[touch.n];
            } else if (can_draw && (p[i].revents & POLLIN)) {
                struct secret_touch *d = &touch.device[i];
                struct input_event events[64];
                ssize_t bytes = read(d->fd, events, sizeof events);
                for (ssize_t k = 0; !s.done && bytes > 0 && k < bytes / (ssize_t)sizeof *events; k++) {
                    const struct input_event *e = &events[k];
                    if (e->type == EV_SYN && e->code == SYN_DROPPED) {
                        osk_touch(&luks_osk, OSK_TOUCH_CANCEL, 0, 0, 0, 0, NULL, NULL);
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
                        if (d->tracking && !d->down && luks_osk.vis == OSK_HIDDEN) { d->sent = 0; osk_set_visibility(&luks_osk, OSK_VIS_EXPAND); }
                        else if (d->tracking && luks_osk.vis == OSK_FULL) {
                            double nx = ((double)d->x.value - d->x.minimum) / ((double)d->x.maximum - d->x.minimum);
                            double ny = ((double)d->y.value - d->y.minimum) / ((double)d->y.maximum - d->y.minimum);
                            monitor_transform_point(screen.transform, &nx, &ny);
                            int x = (int)(nx <= 0 ? 0 : nx >= 1 ? screen.pixel_width - 1 : nx * screen.pixel_width);
                            int y = (int)(ny <= 0 ? 0 : ny >= 1 ? screen.pixel_height - 1 : ny * screen.pixel_height) -
                                    (screen.pixel_height - luks_osk.height);
                            if (!d->down && y >= 0 && luks_osk.height > 0) {
                                osk_touch(&luks_osk, OSK_TOUCH_DOWN, i, x, y, base_monotonic_ms(), secret_osk_emit, &s);
                                d->sent = 1;
                            } else if (d->sent) {
                                osk_touch(&luks_osk, OSK_TOUCH_MOVE, i, x, y, base_monotonic_ms(), secret_osk_emit, &s);
                            }
                        } else if (!d->tracking && d->sent) {
                            osk_touch(&luks_osk, OSK_TOUCH_UP, i, 0, 0, base_monotonic_ms(), secret_osk_emit, &s);
                            d->sent = 0;
                        }
                        d->down = d->tracking;
                    }
                }
            }
        }
        if (!s.done) osk_tick(&luks_osk, base_monotonic_ms(), secret_osk_emit, &s);
    }
    for (int i = 0; i <= touch.n; i++) if (fds[i].fd >= 0) close(fds[i].fd);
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

/* The passphrase prompt, until both partitions are open. Text that opens any
 * partition is never a duress password, even if typed again. A partition
 * opened by a TPM token does not establish that the text is a passphrase.
 * The verifier is in the initramfs only when rc.conf has duress_enabled="1"
 * (locachy-boot); rc.conf is not readable before the root is open. */
static void unlock_with_passphrase(const char *why)
{
    char pass[256];
    const char *wrong = why;
    boot_duress_enabled = duress_configured();
    int shown = screen_open("/font.psf");
    if (shown) {
        console_graphics();
        screen_extended(1);
    }
    boot_drivers_wait(NULL); /* the passphrase's keyboard */
    if (!shown) boot_failed("no screen for the passphrase");
    keys_leds(1);
    for (int attempt = 0; attempt < 5 && !(root_open && swap_open); attempt++) {
        say("init: waiting for LUKS2 passphrase on %s (attempt %d)",
            luks_root_dev[0] ? luks_root_dev : luks_swap_dev, attempt + 1);
        ask_secret("LOCachy — Full Disk Encryption (LUKS2)", "Passphrase", wrong, pass, sizeof pass);
        int unlocked_now = 0;
        if (!swap_open && run_cryptsetup(cryptsetup_path, luks_swap_dev, "locachy-swap-crypt", pass) == 0)
            swap_open = unlocked_now = 1;
        if (!root_open && run_cryptsetup(cryptsetup_path, luks_root_dev, "locachy-crypt", pass) == 0) {
            root_open = unlocked_now = 1;
            if (access("/sbin/e2fsck", X_OK) == 0 && access("/sbin/resize2fs", X_OK) == 0 &&
                access("/sbin/sfdisk", X_OK) == 0) {
                snprintf(winmaint_luks_pass, sizeof winmaint_luks_pass, "%s", pass);
            }
        }
        if (boot_duress_enabled && !(root_open && swap_open) && duress_matches(pass)) {
            if (unlocked_now) boot_duress_enabled = 0; /* Repeating this real passphrase must not wipe either. */
            else {
                explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
                explicit_bzero(pass, sizeof pass);
                duress_wipe();
            }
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
    const char *tpm = !root_open ? tpm_token_device(cs, luks_root_dev) : NULL;
    if (!tpm && !swap_open) tpm = tpm_token_device(cs, luks_swap_dev);
    if (!tpm) return NULL;
    say("init: the TPM did not open LUKS2 %s%s", luks_root_dev[0] ? luks_root_dev : luks_swap_dev,
        access(tpm, F_OK) == 0 ? "" : ": there is no TPM device");
    return "The TPM did not open the disk (no TPM, or firmware or Secure Boot changed): the passphrase.";
}

/* With high lock policy only a passphrase unlocks at power-on. */
static int boot_policy_high(void)
{
    char mode[32] = "";
    return boot_policy_get("lock_mode", mode, sizeof mode) && strcmp(mode, "high") == 0;
}

static void unlock_luks(void)
{
    char req[16] = "";
    policy_root_luks_uuid[0] = policy_swap_luks_uuid[0] = '\0';
    policy_require_luks = 0;
    (void)boot_policy_get("root_luks_uuid", policy_root_luks_uuid, sizeof policy_root_luks_uuid);
    (void)boot_policy_get("swap_luks_uuid", policy_swap_luks_uuid, sizeof policy_swap_luks_uuid);
    if (boot_policy_get("require_luks", req, sizeof req) && strcmp(req, "1") == 0) policy_require_luks = 1;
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
    const int high = boot_policy_high();
    if (!high && access("/dev/tpm0", F_OK) != 0) { /* its driver may still be loading: only a token waits */
        const char *tpm = tpm_token_device(cryptsetup_path, luks_root_dev);
        if (tpm || (tpm = tpm_token_device(cryptsetup_path, luks_swap_dev))) boot_drivers_wait(tpm);
    }
    node_from_sysfs("/dev/tpm0", "/sys/class/tpm/tpm0/dev", S_IFCHR);
    node_from_sysfs("/dev/tpmrm0", "/sys/class/tpmrm/tpmrm0/dev", S_IFCHR);
    measure_phase("enter-initrd");

    root_open = !luks_root_dev[0];
    swap_open = !luks_swap_dev[0] ||
                (!high && run_cryptsetup(cryptsetup_path, luks_swap_dev, "locachy-swap-crypt", NULL) == 0);
    const char *why = high ? NULL : unlock_with_tpm();
    if (luks_root_dev[0] && root_open && luks_swap_dev[0] && swap_open &&
        swap_matches("/dev/mapper/locachy-swap-crypt", "S1SUSPEND")) {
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
    int image = swap_matches(dev, "S1SUSPEND");
    if ((image || swap_matches(dev, "SWAPSPACE2")) && block_matches(dev, 1052, "locachy-swap", 1) &&
        stat(dev, &st) == 0) {
        snprintf(resume_dev, sizeof resume_dev, "%u:%u", major(st.st_rdev), minor(st.st_rdev));
        say("init: %s: %s", dev, image ? "resuming from the hibernation image there" : "no hibernation image");
        if (image) {
            explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
            measure_phase("leave-initrd"); /* the system coming back is past the initramfs */
        }
        if (base_write_file(AT_FDCWD, "/sys/power/resume", resume_dev) < 0) {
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

static int winmaint_parse_shrink_plan(const char *text, struct winmaint_shrink_plan *plan)
{
    if (!text || !plan) return 0;
    memset(plan, 0, sizeof *plan);
    unsigned long long version = 0, root_luks = 0;
    const struct { const char *key; unsigned long long *value; } nums[] = {
        { "version", &version }, { "root_luks", &root_luks },
        { "fs_target_kib", &plan->fs_target_kib }, { "luks_target_sectors", &plan->luks_target_sectors },
        { "part_target_sectors", &plan->part_target_sectors }, { "win_esp_mib", &plan->win_esp_mib },
        { "win_msr_mib", &plan->win_msr_mib }, { "win_c_mib", &plan->win_c_mib },
    };
    int action_ok = 0;
    for (const char *p = text, *eol; *p; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (!len || len >= 160 || p[0] == '#') continue;
        char line[160], *eq;
        memcpy(line, p, len);
        line[len] = '\0';
        if (!(eq = strchr(line, '='))) continue;
        *eq = '\0';
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "action")) {
            if (!(action_ok = !strcmp(v, "shrink-create"))) return 0;
        } else if (!strcmp(k, "root_part_uuid")) { /* 8-4-4-4-12 hex digits */
            size_t i = 0;
            while (i < 36 && ((i == 8 || i == 13 || i == 18 || i == 23) ? v[i] == '-' : isxdigit((unsigned char)v[i]) != 0)) i++;
            if (i != 36 || v[36] != '\0') return 0;
            snprintf(plan->root_part_uuid, sizeof plan->root_part_uuid, "%s", v);
        } else for (size_t i = 0; i < sizeof nums / sizeof *nums; i++) {
            if (strcmp(k, nums[i].key) != 0) continue;
            char *end = NULL;
            errno = 0;
            unsigned long long num = isdigit((unsigned char)v[0]) ? strtoull(v, &end, 10) : 0;
            if (!isdigit((unsigned char)v[0]) || errno || end == v || *end) return 0;
            *nums[i].value = num;
        }
    }
    if (version != 1 || root_luks > 1 || !action_ok || !plan->root_part_uuid[0]) return 0;
    plan->version = 1;
    plan->root_luks = (int)root_luks;
    return plan->fs_target_kib >= 4ULL * 1024 * 1024 && plan->part_target_sectors >= plan->fs_target_kib * 2 &&
           (!plan->root_luks || (plan->luks_target_sectors >= plan->fs_target_kib * 2 &&
                                 plan->part_target_sectors >= plan->luks_target_sectors + 65536ULL)) &&
           plan->win_esp_mib >= 100 && plan->win_esp_mib <= 1024 &&
           plan->win_msr_mib >= 16 && plan->win_msr_mib <= 128 &&
           plan->win_c_mib >= 40ULL * 1024 && plan->win_c_mib <= 4096ULL * 1024;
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
static int root_probe_only; /* 1: only find the root, -1: only the ESPs */

static int check_disk_dev(const char *dev)
{
    /* swap header: label at 1052, signature at the end of the first page;
     * ext4: magic at 1080, label at 1144; FAT32: its type at 82, label at 71 (11 bytes) */
    if (root_probe_only <= 0 && block_matches(dev, 82, "FAT32   ", 0)) {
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
    if (root_probe_only < 0) return 0;
    if (!root_probe_only && !swap_dev[0] && swap_matches(dev, "SWAPSPACE2") &&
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
    /* /dev last: a root that lacks a directory leaves the screen, the keys and the ESP reachable. */
    static const char *const moved[] = { "/proc", "/sys", "/dev" };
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
    if (resume_image || access("/sbin/e2fsck", X_OK) || access("/sbin/resize2fs", X_OK) || access("/sbin/sfdisk", X_OK)) return;
    root_probe_only = 1;
    const char *root = disks();
    root_probe_only = 0;
    if (!root) return;
    if (mount(root, "/mnt", "ext4", MS_RDONLY, NULL) != 0) { say("init: winmaint: could not inspect root %s: %s", root, strerror(errno)); return; }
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
    char parent_disk[64] = "", parent_name[64] = "", actual_uuid[48] = "";
    int part_num = 0, part_ok = 0;
    long long logical_block_size = 0;
    unsigned long long cur_part_sectors = 0;
    if (strncmp(phys_part, "/dev/", 5) == 0) {
        const char *name = phys_part + 5;
        char sys[192], ubuf[1024], linkbuf[256];
        snprintf(sys, sizeof sys, "/sys/class/block/%s/uevent", name);
        if (base_read_text(sys, ubuf, sizeof ubuf) > 0) {
            for (char *line = ubuf, *nl; line && *line; line = nl ? nl + 1 : NULL) {
                if ((nl = strchr(line, '\n')) != NULL) *nl = '\0';
                if (!strncmp(line, "PARTUUID=", 9)) snprintf(actual_uuid, sizeof actual_uuid, "%s", line + 9);
                else if (!strncmp(line, "PARTN=", 6)) part_num = atoi(line + 6);
            }
        }
        snprintf(sys, sizeof sys, "/sys/class/block/%s/size", name);
        snprintf(ubuf, sizeof ubuf, "/sys/class/block/%s", name);
        long long sz = 0;
        ssize_t ln = (actual_uuid[0] && part_num > 0 && base_read_ll(sys, &sz) == 0 && sz > 0) ?
                     readlink(ubuf, linkbuf, sizeof linkbuf - 1) : -1;
        if (ln > 0) {
            linkbuf[ln] = '\0';
            char *slash = strrchr(linkbuf, '/'), *parent = slash ? (*slash = '\0', strrchr(linkbuf, '/')) : NULL;
            if (parent && parent[1]) {
                snprintf(parent_name, sizeof parent_name, "%s", parent + 1);
                snprintf(parent_disk, sizeof parent_disk, "/dev/%s", parent_name);
                snprintf(sys, sizeof sys, "/sys/block/%s/queue/logical_block_size", parent_name);
                if (base_read_ll(sys, &logical_block_size) < 0) logical_block_size = 0;
                cur_part_sectors = (unsigned long long)sz;
                part_ok = access(parent_disk, F_OK) == 0;
            }
        }
    }
    const char *err_reason = !winmaint_parse_shrink_plan(raw, &plan) ? "invalid_shrink_plan" :
        plan.root_luks != luks_only ? "luks_mode_mismatch" : !part_ok ? "root_partition_lookup_failed" :
        logical_block_size != 512 ? "unsupported_logical_block_size" :
        strcasecmp(actual_uuid, plan.root_part_uuid) != 0 ? "root_partuuid_mismatch" :
        plan.part_target_sectors >= cur_part_sectors ? "target_not_smaller_than_current" :
        cur_part_sectors - plan.part_target_sectors < (plan.win_esp_mib + plan.win_msr_mib + plan.win_c_mib) * 2048ULL ?
            "insufficient_freed_space" : NULL;
    if (err_reason) {
        snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=error\nreason=%s\n", err_reason);
        say("init: winmaint: %s; skipping offline shrink", err_reason);
        return;
    }

    say("init: winmaint: starting one-shot offline shrink on %s (%s part %d)", root, parent_disk, part_num);
    if (winmaint_step("e2fsck", (const char *[]){ "/sbin/e2fsck", "-f", "-p", root, NULL }, NULL, 1) < 0) return;
    char fs_arg[32], luks_sz[32], pnum_str[16], shrink_script[64], append_script[512];
    snprintf(fs_arg, sizeof fs_arg, "%lluK", plan.fs_target_kib);
    if (winmaint_step("resize2fs", (const char *[]){ "/sbin/resize2fs", root, fs_arg, NULL }, NULL, 0) < 0) return;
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
            has_pw ? "--key-file" : "locachy-crypt", has_pw ? "-" : NULL, has_pw ? "locachy-crypt" : NULL, NULL,
        };
        int rc = winmaint_step("cryptsetup_resize", cs_argv, has_pw ? winmaint_luks_pass : NULL, 0);
        explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
        if (rc < 0) return;
    }
    snprintf(pnum_str, sizeof pnum_str, "%d", part_num);
    snprintf(shrink_script, sizeof shrink_script, "size=%llu\n", plan.part_target_sectors);
    if (winmaint_step("sfdisk_shrink", (const char *[]){ "/sbin/sfdisk", "--no-reread", "-N", pnum_str, parent_disk, NULL }, shrink_script, 0) < 0) return;
    snprintf(append_script, sizeof append_script,
             "size=%lluM,type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B,name=LOCACHY_WIN_ESP\n"
             "size=%lluM,type=E3C9E316-0B5C-4DB8-817D-F92DF00215AE,name=LOCACHY_WIN_MSR\n"
             "size=%lluM,type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7,name=LOCACHY_WIN_C\n",
             plan.win_esp_mib, plan.win_msr_mib, plan.win_c_mib);
    if (winmaint_step("sfdisk_append", (const char *[]){ "/sbin/sfdisk", "--no-reread", "--append", parent_disk, NULL }, append_script, 0) < 0) return;
    const char *px_argv[] = { "/sbin/partx", "-u", parent_disk, NULL };
    int px = access("/sbin/partx", X_OK) == 0 ? run(px_argv[0], (char *const *)px_argv, 0, NULL, 0) : -1;
    if (px != 0) {
        snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=partx_pending\nreason=partx_failed_%d\ntriplet_created=1\ndisk=%s\nroot_part=%d\n",
                 px, parent_disk, part_num);
        say("init: winmaint: tail partitions written to %s, but partx failed (%d); finalization stays pending", parent_disk, px);
        return;
    }
    snprintf(winmaint_shrink_status, sizeof winmaint_shrink_status, "status=ok\ntriplet_created=1\ndisk=%s\nroot_part=%d\n", parent_disk, part_num);
    say("init: winmaint: offline shrink and tail triplet creation succeeded on %s", parent_disk);
}

/* The ESP at /efi, once the drivers (vfat) are there. When multiple FAT32
 * partitions exist (e.g. Maintenance Windows p4 alongside LOCachy p1), prefer
 * the candidate holding /efi/EFI/locachy/locachy.efi, then /efi/EFI/locachy,
 * and only fall back to any /efi/EFI when none carries LOCachy. What an
 * earlier start left there (boot_failed) goes: it is not about this one. */
#define BOOT_FAILED "/efi/EFI/locachy/boot-failed.txt"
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
            if (remove(BOOT_FAILED) == 0) say("init: removed an old " BOOT_FAILED);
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
 * /var/log/locachy/boot-NNN.txt, one file per boot, or its newest MiB as
 * BOOT_FAILED. Returns 0, or the errno. */
static int save_log(int failed)
{
    static char path[48];
    char lock[64];
    if (failed) base_copy_z(path, sizeof path, BOOT_FAILED);
    else if (!path[0]) {
        int n = 1;
        mkdir("/var/log/locachy", 0700);
        if (chmod("/var/log/locachy", 0700) < 0) say("init: chmod /var/log/locachy: %s", strerror(errno));
        do { snprintf(path, sizeof path, "/var/log/locachy/boot-%03d.txt", n); }
        while (access(path, F_OK) == 0 && ++n < 1000);
    }
    int size = klogctl(10, NULL, 0);
    if (failed && size > 1 << 20) size = 1 << 20;
    char *buf = size > 0 ? malloc((size_t)size) : NULL;
    int len = buf ? klogctl(3, buf, size) : -1;
    int err = len > 0 && conf_write_atomic(path, buf, (size_t)len, 0600) == 0 ? 0 : errno ? errno : EIO;
    snprintf(lock, sizeof lock, "%s.lock", path);
    unlink(lock); /* nobody else writes it */
    if (err) say("init: could not save the log to %s: %s", path, strerror(err));
    else say("init: saved the log to %s (%d bytes)", path, len);
    free(buf);
    return err;
}

/* This start cannot go on, for the reason why: the kernel's log goes to
 * LOCachy's own ESP, the one with EFI/locachy/locachy.efi (another system's
 * and an installation medium's have none). The ESP is never encrypted: the log
 * holds the hardware's names, addresses and serial numbers, partition names and
 * times, no passphrase or key, and at the high threat level it is not kept. A
 * child does it: a disk that hangs stops nothing. Returns the screen's line. */
static const char *boot_failed(const char *why)
{
    static char told[160];
    int high = boot_policy_high(), status = 0, err = 0;
    say("init: this start stops here: %s", why);
    pid_t pid = high ? -1 : fork();
    if (pid == 0) {
        root_probe_only = -1;
        nesp_cands = 0;
        each_block_dev(check_disk_dev);
        esp_mount();
        err = esp_dev[0] && access("/efi/EFI/locachy/locachy.efi", F_OK) == 0 ? save_log(1) : ENODEV;
        _exit(esp_dev[0] && umount("/efi") < 0 && !err ? errno : err);
    }
    if (!high) err = pid < 0 || base_child_wait(pid, 10000, 0, &status) < 0 ? errno : WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
    const char *how = high ? N_("not kept at the high threat level") : !err ? N_("written") :
                      err == ENODEV ? N_("LOCachy's partition was not found") : strerror(err);
    say("init: " BOOT_FAILED ": %s", how);
    snprintf(told, sizeof told, _("Log in EFI/locachy/boot-failed.txt on the EFI partition: %s"), _(how));
    return told;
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
            base_write_file(AT_FDCWD, "/sys/block/zram0/reset", "1");
            say("init: zram0 swap disabled (%s)", reason);
        } else say("init: zram0 swap still active (%s): swapoff failed or timed out; going on", reason);
        return;
    }
    if (!zram_enabled || zram_active) return;
    if (access("/sys/block/zram0", F_OK) != 0) {
        const char *modprobe = access("/usr/bin/modprobe", X_OK) == 0 ? "/usr/bin/modprobe" :
                               access("/sbin/modprobe", X_OK) == 0 ? "/sbin/modprobe" : NULL;
        if (modprobe) run(modprobe, (char *const[]){ "modprobe", "-q", "zram", NULL }, SPAWN_QUIET, NULL, 5000);
    }
    if (access("/sys/block/zram0/disksize", W_OK) != 0) { say("init: zram0 unavailable; skipping compressed swap"); return; }
    long page = sysconf(_SC_PAGESIZE);
    long long current_size = 0, mem_kib = -1, page_size = page > 0 ? page : 4096;
    char meminfo[512], size_str[32];
    if (base_read_ll("/sys/block/zram0/disksize", &current_size) == 0 && current_size > 0) {
        say("init: zram0 already sized (%lld bytes); leaving existing setup unchanged", current_size);
        return;
    }
    base_read_text("/proc/meminfo", meminfo, sizeof meminfo);
    sscanf(meminfo, "MemTotal: %lld", &mem_kib);
    if (mem_kib < 512LL * 1024) { say("init: zram0 skipped (system memory below 512 MiB)"); return; }
    long long half = (mem_kib / 2) * 1024LL, cap = 8LL * 1024 * 1024 * 1024;
    long long disk_bytes = ((half < cap ? half : cap) / page_size) * page_size;
    if (disk_bytes < 2 * page_size) return;
    const char *algo = base_write_file(AT_FDCWD, "/sys/block/zram0/comp_algorithm", "zstd") == 0 ? "zstd" :
                       base_write_file(AT_FDCWD, "/sys/block/zram0/comp_algorithm", "lz4") == 0 ? "lz4" : "default";
    snprintf(size_str, sizeof size_str, "%lld", disk_bytes);
    if (base_write_file(AT_FDCWD, "/sys/block/zram0/disksize", size_str) < 0) {
        say("init: zram0 disksize %s failed: %s", size_str, strerror(errno));
        return;
    }
    node_from_sysfs("/dev/zram0", "/sys/block/zram0/dev", S_IFBLK);
    const char *fail_msg = "open /dev/zram0";
    int zfd = open("/dev/zram0", O_RDWR | O_CLOEXEC), error;
    unsigned char *hdr = zfd >= 0 ? calloc(1, (size_t)page_size) : NULL;
    if (zfd < 0) goto reset;
    if (!hdr) { fail_msg = "allocate swap header"; goto reset; }
    const uint32_t meta[] = { 1, (uint32_t)(disk_bytes / page_size - 1), 0 };
    memcpy(hdr + 1024, meta, sizeof meta);
    memcpy(hdr + page_size - 10, "SWAPSPACE2", 10);
    fail_msg = "write swap header";
    ssize_t wr = pwrite(zfd, hdr, (size_t)page_size, 0);
    if (wr != (ssize_t)page_size) { if (wr >= 0) errno = EIO; goto reset; }
    close(zfd); zfd = -1;
    fail_msg = "swapon /dev/zram0";
    if (swapon("/dev/zram0", SWAP_FLAG_PREFER | ((100 << SWAP_FLAG_PRIO_SHIFT) & SWAP_FLAG_PRIO_MASK)) == 0) fail_msg = NULL;
reset:
    error = errno;
    free(hdr);
    if (zfd >= 0) close(zfd);
    if (fail_msg) { say("init: zram0 cannot %s: %s", fail_msg, strerror(error)); base_write_file(AT_FDCWD, "/sys/block/zram0/reset", "1"); return; }
    zram_active = 1;
    base_write_file(AT_FDCWD, "/proc/sys/vm/page-cluster", "0");
    say("init: zram0 swap active (%.0f MiB, %s, priority 100)", (double)disk_bytes / MIB, algo);
}

/* A program of process 1's (a frame's, a service's) in cgroup, made if it is
 * not there: the child joins it before it runs anything (a re-exec finds it
 * there), in a session of its own, process 1's signals unblocked, with the
 * descriptors of map and one environment variable. The pid, or -1. */
static pid_t run_in_cgroup(const char *cgroup, const char *path, char *const argv[],
                           const struct base_fd_map *map, size_t nmap, const char *env_name, const char *env_value)
{
    if (mkdir(cgroup, 0755) < 0 && errno != EEXIST) {
        say("init: cannot create cgroup %s for %s: %s", cgroup, path, strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid != 0) return pid;
    char procs[160];
    snprintf(procs, sizeof procs, "%s/cgroup.procs", cgroup);
    struct statfs cgfs;
    if (base_write_file(AT_FDCWD, procs, "0") < 0 &&
        (statfs(cgroup, &cgfs) < 0 || (unsigned long)cgfs.f_type == CGROUP2_SUPER_MAGIC)) {
        say("init: cannot join cgroup %s for %s: %s", cgroup, path, strerror(errno));
        _exit(125);
    }
    setsid();
    sigprocmask(SIG_UNBLOCK, &handled, NULL);
    if (base_child_prepare_fds(map, nmap, -1) < 0) {
        say("init: %s: cannot prepare its descriptors: %s", argv[0], strerror(errno));
        _exit(127);
    }
    if (env_name) setenv(env_name, env_value, 1);
    execv(path, argv);
    say("init: cannot run %s: %s", path, strerror(errno));
    _exit(127);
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
    const struct base_fd_map map[] = { { BASE_FD_NULL, STDIN_FILENO }, { sv[1], 3 } };
    pid_t pid = run_in_cgroup(f->cgroup, argv[0], argv, map, 2, "LOCACHY_CONTROL", "3");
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
static int display_event;     /* pending for an event only: the outputs are compared before anybody loses them */
static char display_why[256]; /* what asked, for the log */
static double display_look_after; /* ms: no look at the outputs for an event before */
static int display_dirty = 1; /* 1: outputs need screen_refresh() once no lease is active */
static double display_refresh_at = -1;
static double display_retry_until = -1;

static struct frame *frame_next(int *at)
{
    if (*at == 0) { ++*at; return &home; }
    if (*at == 1) { ++*at; return &locker; }
    if (*at == 2) { ++*at; return &view_locker; }
    while (*at < 3 + MAX_TASKS * MAX_DEPTH) {
        int i = (*at - 3) / MAX_DEPTH, d = (*at - 3) % MAX_DEPTH;
        if (d < tasks[i].depth) { ++*at; return &tasks[i].f[d]; }
        *at += MAX_DEPTH - d;
    }
    return NULL;
}

static int frames(struct frame **all)
{
    int at = 0, n = 0;
    for (struct frame *f; (f = frame_next(&at));) all[n++] = f;
    return n;
}

static struct frame *top(struct task *t)
{
    return t != NULL && t->depth > 0 ? &t->f[t->depth - 1] : NULL;
}

static int place_on(int i)
{
    return i == VIEW_PLACE ? view.client >= 0 : i >= 0 && i < nplaces;
}

static struct task *link_task(void);
static int lock_frame(const struct frame *f) { return f == &locker || f == &view_locker; }
static int frame_holding(const struct frame *f);

/* The seat's session that is in front on screen i. With a view the shared
 * display is there, and also on this computer's own screens when the view is
 * one more (extend), unless they show another computer's picture; an exclusive
 * session is on these alone. */
static struct task *front_on(int i)
{
    if (!display_front || (i == VIEW_PLACE && view.client < 0)) return NULL;
    if (view.client < 0) return display_front;
    const int shared = display_front->f[0].shared_display;
    const int there = shared && (i == VIEW_PLACE || (view.extend && !frame_holding(top(link_task()))));
    return there || (!shared && i != VIEW_PLACE) ? display_front : NULL;
}

/* The program screen i should show: the lock's (the view has one of its own),
 * the seat's session's while in front, its task's, or home's; NULL for none (it
 * is starting again, the machine goes down once a system job ends, or a restart
 * is asked: process 1 says so there). With a view home is there alone, and the
 * link program on the first of the others without a task, if it has none of them. */
static struct frame *showing(int i)
{
    if (shutdown_how >= 0 || restart_asked || (i == VIEW_PLACE && view.client < 0)) return NULL;
    struct frame *f = &home;
    struct task *t = front_on(i);
    if (!t && place_on(i)) t = places[i].task;
    if (locked) f = i == VIEW_PLACE ? (view_locker.stop_deadline > 0 ? NULL : &view_locker) : &locker;
    else if (t) f = top(t);
    else if (view.client >= 0 && i != VIEW_PLACE) {
        t = link_task();
        for (int k = 0; t && k < nplaces; k++) if (places[k].task == t || (k < i && !places[k].task)) t = NULL;
        f = top(t);
    }
    return f != NULL && f->pid > 0 ? f : NULL;
}

/* The program this computer's keyboard is for: the focused screen's. Its lock
 * is on its own screens; the view's is for the viewer's. */
static struct frame *focused(void)
{
    return showing(locked && focus_place == VIEW_PLACE ? hover_place : focus_place);
}

/* A screen shows a program holding a live link (extdisplay,
 * BASE_HOLD_LINK): what it shows is the other computer's session, so
 * the idle lock waits until no screen does (idle_lock_at), and local
 * keyboard actions and swipe switches are blocked while it is focused. */
static int frame_holding(const struct frame *f)
{
    return f != NULL && !lock_frame(f) && f->stop_deadline <= 0 &&
           (f->holding == BASE_HOLD_LINK || apps_session_holding(f->cgroup) == BASE_HOLD_LINK);
}

/* f runs the catalog's program for links to other computers, in any of its
 * modes: its name is the program's and the mode's (start). */
static int link_program(const struct frame *f)
{
    char name[sizeof f->name];
    snprintf(name, sizeof name, "%.*s", (int)strcspn(f->name, " "), f->name);
    const struct base_native_program *p = base_native_find(name);
    return p && (p->flags & BASE_NATIVE_HOLD_LINK);
}

/* Its task: one at most, as opening it ends the other (links_stop). */
static struct task *link_task(void)
{
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].depth > 0 && tasks[i].f[0].stop_deadline <= 0 && link_program(&tasks[i].f[0])) return &tasks[i];
    return NULL;
}

enum shared_display_phase { DISPLAY_LIVE, DISPLAY_STOPPING };
static struct task *shared_display_task(enum shared_display_phase phase);

static int exclusive_seat_front(void)
{
    return display_front != NULL && display_front->f[0].seat && !display_front->f[0].shared_display;
}

/* A keyboard or pointer that the holder of the display made for the person at
 * the other computer (base.h, BASE_VIEW_INPUT_ID): the view's, wherever this
 * computer's own are, which an exclusive session keeps. */
static int viewer_device(int fd)
{
    static const struct input_id id = BASE_VIEW_INPUT_ID;
    const struct input_match_list viewer = { .rules = { { id.bustype, id.vendor, id.product } }, .count = 1 };
    return display_holds && input_match_fd(&viewer, fd);
}

/* Whose the viewer's keyboard is: the program's in the view. A hold without a
 * screen here (view-screen) shows the shared display alone, whatever is in front. */
static struct frame *viewer_frame(void)
{
    if (view.client >= 0 || !display_holds || locked || shutdown_how >= 0 || restart_asked) return showing(VIEW_PLACE);
    return top(shared_display_task(DISPLAY_LIVE));
}

/* This computer's own keyboard and mouse are in the view, beside the viewer's. */
static int own_in_view(void) { return view.client >= 0 && focus_place == VIEW_PLACE; }

static int session_caps_owned;
static double lid_ext_deadline;

static void update_caps_owner(void)
{
    struct frame *f = focused();
    keys_caps_owner((frame_holding(f) && f->caps_owned) || (session_caps_owned && !locked));
}

/* A screen shows a live link (idle == 0: blocks shared-desktop takeover), or
 * any foreground hold-link program (idle != 0: e.g. extdisplay, even while
 * waiting to connect; defers idle display-off and idle lock until it leaves).
 * Its mode for sending has another name and defers neither: there the input at
 * the view counts (view_in_use). */
static int held_in_front(int idle)
{
    for (int i = 0; i < nplaces; i++) {
        struct frame *f = showing(i);
        if (!f || f == &locker || f->stop_deadline > 0) continue;
        if (frame_holding(f)) return 1;
        if (idle) {
            const struct base_native_program *p = base_native_find(f->name);
            if (p && (p->flags & BASE_NATIVE_HOLD_LINK)) return 1;
        }
    }
    return 0;
}

enum place_query { PLACE_TASK, PLACE_FRAME, PLACE_INTERNAL, PLACE_NAME };

/* The shared display is on the view's screen also while it has no input there. */
static int place_find(enum place_query q, const void *arg)
{
    for (int i = 0; i <= VIEW_PLACE; i++) {
        if (!place_on(i)) continue;
        if (q == PLACE_TASK ? places[i].task == arg :
            q == PLACE_FRAME ? (((const struct frame *)arg)->screens >> i & 1) || (i == VIEW_PLACE && showing(i) == arg) :
            q == PLACE_INTERNAL ? places[i].internal != 0 :
            places[i].name[0] && strcmp(places[i].name, (const char *)arg) == 0)
            return i;
    }
    return q == PLACE_INTERNAL ? 0 : -1;
}

/* t, whose screen has gone, goes to one that shows home, else to the focused
 * one, whose task waits, frozen, until home opens it again. The link program
 * keeps its screen: then t waits. The screen it is on now, or -1. */
static int place_left(struct task *t, const char *gone)
{
    int to = -1, focus = focus_place == VIEW_PLACE ? hover_place : focus_place;
    for (int i = 0; to < 0 && i < nplaces; i++) if (!places[i].task) to = i;
    if (to < 0 && focus < nplaces && places[focus].task != link_task()) to = focus;
    if (to >= 0) places[to].task = t;
    say("init: screen %s went; its task %s %s%s", gone[0] ? gone : "?", t->key, to >= 0 ? "is on " : "waits",
        to >= 0 ? places[to].name : "");
    return to;
}

/* This computer's screens as they are now (screen_places), each keeping the
 * task it showed. */
static void sync_places(void)
{
    struct screen_output out[MAX_SCREENS];
    struct place old[MAX_SCREENS];
    int n = screen_places(out, MAX_SCREENS), nold = nplaces, viewing = focus_place == VIEW_PLACE;
    char focus_name[32] = "", hover_name[32] = "";
    memcpy(old, places, sizeof old);
    if (focus_place < nold) snprintf(focus_name, sizeof focus_name, "%s", old[focus_place].name);
    if (hover_place < nold) snprintf(hover_name, sizeof hover_name, "%s", old[hover_place].name);
    memset(places, 0, sizeof old);
    if (n <= 0) {
        places[0].task = nold > 0 ? old[focus_place < nold ? focus_place : 0].task : NULL;
        nplaces = 1;
        focus_place = viewing ? VIEW_PLACE : 0;
        hover_place = 0;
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
    focus_place = hover_place = place_find(PLACE_INTERNAL, NULL);
    for (int i = 0; i < n; i++) {
        if (strcmp(places[i].name, focus_name) == 0) focus_place = i;
        if (strcmp(places[i].name, hover_name) == 0) hover_place = i;
    }
    if (viewing) focus_place = VIEW_PLACE;
    for (int k = 0; k < nold; k++)
        if (old[k].task && place_find(PLACE_TASK, old[k].task) < 0) (void)place_left(old[k].task, old[k].name);
}

/* Tell f where the screens are on the desktop, before its take: NAME X Y W H
 * for each; with several, the pointer goes from one program's to another's.
 * For the view's (mask) it is the only one, as it is in no other's list. */
static int tell_screens(struct frame *f, uint32_t mask)
{
    char text[MAX_SCREENS][4][32];
    const char *fields[2 + 5 * MAX_SCREENS] = { "screens" };
    const int alone = mask == VIEW_BIT;
    int n = 1;
    for (int i = 0; i < (alone ? 1 : nplaces); i++) {
        const struct place *p = &places[alone ? VIEW_PLACE : i];
        if (!p->name[0]) continue;
        const int geometry[] = { p->x, p->y, p->w, p->h };
        fields[n++] = p->name;
        for (size_t k = 0; k < sizeof geometry / sizeof *geometry; k++) {
            snprintf(text[i][k], sizeof text[i][k], "%d", geometry[k]);
            fields[n++] = text[i][k];
        }
    }
    fields[n] = NULL;
    return control_send_fields(f->ctl, fields);
}

/* "take", "take-view" or "keys" (its fields, up to a NULL) with fds, and the
 * locks (keys_locks) the keyboards come with: the one state the program starts
 * from. */
static int send_with_locks(struct frame *f, const char *const *verb, const int *fds, int nfds)
{
    char msg[128], locks[12];
    const char *fields[8];
    int n = 0;
    while (verb[n]) { fields[n] = verb[n]; n++; }
    snprintf(locks, sizeof locks, "%d", keys_locks());
    fields[n++] = locks;
    fields[n] = NULL;
    ssize_t len = base_packet_pack(msg, sizeof msg, fields);
    if (len >= 0 && control_send(f->ctl, msg, (size_t)len, fds, nfds) >= 0) return 0;
    keys_take_back(f->kbd, f->nkbd);
    f->nkbd = 0;
    return -1;
}

/* f's keyboards become those it is to have: this computer's on the focused
 * screen, the viewer's in the view. 1 when they changed. Those of a compositor
 * are for its bar: it opens the devices itself, by its seat. */
static int keys_fit(struct frame *f)
{
    int fresh[MAX_KBD], n = 0, changed = 0;
    int viewer = f == viewer_frame();
    int own = f == focused() && (locked || focus_place != VIEW_PLACE || !exclusive_seat_front());
    if (viewer || own) n = keys_lend(fresh, MAX_KBD);
    for (int k = 0; k < n;) {
        if (viewer_device(fresh[k]) ? viewer : own) { k++; continue; }
        keys_take_back(fresh + k, 1);
        fresh[k] = fresh[--n];
    }
    for (int i = 0; i < f->nkbd;) {
        int found = 0;
        for (int k = 0; k < n; k++) found |= input_same(f->kbd[i], fresh[k]);
        if (found) { i++; continue; }
        keys_take_back(f->kbd + i, 1);
        f->nkbd--;
        memmove(f->kbd + i, f->kbd + i + 1, (size_t)(f->nkbd - i) * sizeof *f->kbd);
        changed = 1;
    }
    for (int k = 0; k < n; k++) {
        int found = f->nkbd >= MAX_KBD;
        for (int i = 0; i < f->nkbd; i++) found |= input_same(f->kbd[i], fresh[k]);
        if (found) keys_take_back(fresh + k, 1);
        else { f->kbd[f->nkbd++] = fresh[k]; changed = 1; }
    }
    return changed;
}

/* The outputs are looked at soon. For a display event (event) nobody loses
 * the screen unless they did change; comparing probes the connectors, which
 * takes time and which some drivers answer with an event of their own: at
 * most once a second, and a twentieth of the time. */
static void display_changed(const char *why, int event)
{
    double now = base_monotonic_ms();
    display_event = event && (!display_pending || display_event);
    base_copy_z(display_why, sizeof display_why, why);
    display_dirty = display_pending = 1;
    display_refresh_at = event && display_look_after > now + 100 ? display_look_after : now + 100;
    if (event || display_retry_until < 0) display_retry_until = now + 2000;
}

/* What asked for a look at the outputs and what came of it. Ten lines a
 * minute show a loop without filling the log; the rest is counted. */
static void display_say(const char *outcome)
{
    static double since = -1;
    static int lines;
    double now = base_monotonic_ms();
    if (since < 0 || now >= since + 60000) {
        if (lines > 10) say("init: outputs: %d more looks in that minute", lines - 10);
        since = now;
        lines = 0;
    }
    if (++lines <= 10) say("init: outputs: %s: %s", display_why, outcome);
}

static void own_page(void);

/* f could not get its screens, or show anything on them: they are its again
 * at the next look at the outputs, every second at first, then every five. */
static void screen_failed(struct frame *f, const char *what)
{
    static double first = -1e9, last = -1e9;
    double now = base_monotonic_ms();
    char why[64];
    if (now > last + 10000) first = now;
    last = now;
    if (now > first + 3000) display_look_after = now + 5000;
    snprintf(why, sizeof why, "%s could not %s the screen", f->name, what);
    display_changed(why, 1);
}

_Static_assert(CONTROL_MAX_FDS >= 2 + MAX_KBD, "take-view carries the view's two descriptors and every keyboard");

/* Give f the view's screen: a direct program its memory; the shared display,
 * whose seat opens the devices, the input: all of it, or the viewer's alone
 * while this computer's own is elsewhere. The keyboards for its bar come with
 * keys_place. */
static int lend_view(struct frame *f)
{
    int rc;
    if (f->shared_display) {
        f->view_own = own_in_view();
        const char *what[] = { "background", f->view_own ? "input" : "input-viewer" };
        rc = 0; /* one that is only starting now: behind this computer's screens */
        for (size_t i = f->display_ready != 0; i < 2 && rc >= 0; i++) rc = control_send(f->ctl, what[i], strlen(what[i]), NULL, 0);
    } else if ((rc = tell_screens(f, VIEW_BIT)) >= 0) {
        const uint32_t numbers[] = { view.w, view.h, view.scale };
        char text[3][12];
        for (size_t i = 0; i < 3; i++) snprintf(text[i], sizeof text[i], "%" PRIu32, numbers[i]);
        int fds[2 + MAX_KBD] = { view.memfd, view.event };
        keys_fit(f);
        memcpy(fds + 2, f->kbd, sizeof *fds * (size_t)f->nkbd);
        rc = send_with_locks(f, (const char *const[]){ "take-view", text[0], text[1], text[2], VIEW_NAME, NULL },
                             fds, 2 + f->nkbd);
        view.session |= !lock_frame(f);
        view.page = 0;
    }
    if (rc < 0) {
        say("init: cannot give %s the view's screen: %s", f->name, strerror(errno));
        screen_failed(f, "get");
        return -1;
    }
    f->screens = VIEW_BIT;
    return 0;
}

/* Give f its screens (mask: bits of places), and the keyboard if it is the focused one. */
static int lend(struct frame *f, uint32_t mask)
{
    if (mask == VIEW_BIT) return lend_view(f);
    /* A compositor run for one program is DRM master: it could read what the last program left there. */
    if (f->seat && !f->shared_display) own_page();
    int fds[1 + MAX_KBD], n = 0;
    const char *names[MAX_SCREENS];
    for (int i = 0; i < nplaces; i++) if ((mask >> i & 1) && places[i].name[0]) names[n++] = places[i].name;
    fds[0] = screen_lend_outputs(n ? names : NULL, n, &f->lessee);
    if (fds[0] < 0) goto retry;
    const char *err = NULL;
    if (!(f->seat || f->shared_display) && tell_screens(f, mask) < 0) err = "screen layout";
    else {
        keys_fit(f);
        memcpy(fds + 1, f->kbd, sizeof(int) * (size_t)f->nkbd);
        if (send_with_locks(f, (const char *const[]){ "take", NULL }, fds, 1 + f->nkbd) < 0) err = "the screen";
    }
    if (err) {
        say("init: cannot send %s to %s", err, f->name);
        close(fds[0]);
        screen_take_back(f->lessee);
        goto retry;
    }
    close(fds[0]);
    f->screens = mask ? mask : 1;
    display_pending = 0;
    display_refresh_at = display_retry_until = -1;
    return 0;
retry:
    f->lessee = 0;
    screen_failed(f, "get");
    return -1;
}
/* What f has of the screens, the keyboard and the pointer comes back. */
static void idle_wake(enum idle_wake_reason reason)
{
    if ((blank_state & BLANK_DIRECT) && screen_idle_power(1) < 0) display_changed("a screen did not turn on again", 0);
    blank_state &= ~BLANK_DIRECT;
    if (reason == IDLE_HANDOFF) return;
    if (reason == IDLE_RECLAIM) { blank_state &= ~BLANK_TRIED; return; }
    if (blank_state & BLANK_SHARED) {
        struct frame *f = top(display_front);
        if (f && f->screens && f->shared_display) (void)send(f->ctl, "wake-screen", 11, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
    blank_state &= BLANK_TRIED;
    if (reason != IDLE_WAKE) {
        blank_state = BLANK_LIT;
        blank_active_at = base_monotonic_ms();
        if (reason == IDLE_INPUT) active_at = blank_active_at;
    }
}

static void reclaim(struct frame *f)
{
    const uint32_t screens = f->screens & ~VIEW_BIT;
    keys_take_back(f->kbd, f->nkbd);
    f->nkbd = 0;
    pointer_take_back(f->pointer, f->npointer);
    f->pointer = NULL;
    f->npointer = 0;
    f->pointer_wanted = 0;
    f->pointer_kinds = 0;
    if (screens && screen_take_back(f->lessee) < 0) {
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
    if (f->shared_display) blank_state &= ~BLANK_SHARED;
    /* The next picture's mode set can turn DPMS on.
     * An idle lock restores darkness after its first rendered frame. */
    if (screens && (blank_state & BLANK_DIRECT) && !(blank_state & BLANK_LOCK_DARK)) idle_wake(IDLE_RECLAIM);
    const int gone = f->screens != 0 && locked && !lock_frame(f);
    f->lessee = 0;
    f->screens = 0;
    f->release_deadline = 0;
    f->release_freeze = 0;
    /* Its picture stays until the next program has drawn, but not into the lock. */
    if (gone) own_page();
}

static void desktop_forget(struct frame *f, int lost)
{
    if (lost) {
        f->display_bar_lost = 1;
        if (f->display_retained) display_sync_due = 1;
    }
    f->desktop_wait = 0;
    f->display_retained = 0;
}

static void desktop_refresh(struct frame *f, int state, int apps_changed)
{
    uint64_t generation = 0;
    int current = f->shared_display && f->display_retained && f->display_ready && !f->reaped &&
                  f->pid > 0 && f->screens && !locked && display_front && f == &display_front->f[0] && f == focused();
    if (state == APPS_DISPLAY_STOPPED && current) {
        if (f->desktop_wait && !apps_changed) return;
        if (++desktop_generation == 0) ++desktop_generation;
        generation = desktop_generation;
    } else if (!f->desktop_wait) return;
    char number[21];
    snprintf(number, sizeof number, "%" PRIu64, generation);
    if (control_send_fields(f->ctl, (const char *[]){ "desktop-wait", number, NULL }) < 0) desktop_forget(f, 1);
    else f->desktop_wait = generation;
}

enum dispatch_phase { DISPATCH_NORMAL = 1, DISPATCH_RELEASE = 2 };
struct frame_packet { char text[CONTROL_MAX]; int len, nfds; };

static int desktop_watch_drain(void)
{
    int changed = apps_display_watch_drain(desktop_watch);
    if (changed < 0) {
        say("init: lost application cgroup watch: %s", strerror(errno));
        struct task *t = shared_display_task(DISPLAY_LIVE);
        struct frame *f = t ? &t->f[0] : NULL;
        if (f && f->display_retained) {
            desktop_refresh(f, APPS_DISPLAY_ACTIVE, 0);
            desktop_forget(f, 0);
        }
        close(desktop_watch);
        desktop_watch = -1;
        display_sync_due = 1;
    }
    return changed;
}

static int dispatch(struct frame *f, struct frame_packet *packet, enum dispatch_phase phase);
static int frame_set_frozen(struct frame *f, int frozen);
static void gone(struct frame *f);
static int handoff_step(double now, unsigned request);

#define RELEASE_TIMEOUT_MS 500

/* Complete a frame's release (acknowledged or revoked at deadline) and optionally
 * freeze it if it keeps no screens. */
static void release_complete(struct frame *f, int released)
{
    int do_freeze = f->release_freeze && !f->shared_display && f->pid > 0 && !f->frozen;
    int kept = !released && (f->screens & VIEW_BIT);
    if (!released) {
        say("init: %s did not release the screen in time; revoking", f->name);
        if (f->display_retained) desktop_forget(f, 1);
    }
    reclaim(f);
    if (do_freeze) (void)frame_set_frozen(f, 1);
    /* The input devices the shared display opened are closed only with it, and
     * what is typed next can be for the lock; the memory of the view's screen
     * cannot be revoked, and another program draws there next. */
    if (kept && (f->shared_display || (do_freeze && !f->frozen))) {
        say("init: ending %s to take the view's screen back", f->name);
        frame_kill(f);
    }
}

/* During an inline release drain, leave disconnect cleanup to the main loop
 * so the frame list being walked stays valid. */
static int message(struct frame *f)
{
    struct frame_packet p;
    int fds[CONTROL_MAX_FDS];
    p.len = control_recv(f->ctl, p.text, sizeof p.text, fds, &p.nfds);
    for (int i = 0; i < p.nfds; i++) close(fds[i]);
    if (p.len < 0 && (errno == EAGAIN || errno == EINTR)) return -1;
    int releasing = f->release_deadline > 0;
    if (p.len > 0 && !dispatch(f, &p, releasing ? DISPATCH_RELEASE : DISPATCH_NORMAL)) return 0;
    if (releasing && f->release_deadline > 0) release_complete(f, p.len > 0);
    if (p.len <= 0 && !handoff_draining) {
        if (f == &view_locker && f->stop_deadline > 0 && !f->reaped) {
            /* The stopped peer has closed its screen channel. Wait for SIGCHLD
             * in the event loop, not here. The stop deadline still applies. */
            base_close(f->ctl);
            f->ctl = -1;
        } else gone(f);
    }
    if (!handoff_draining) handoff_step(base_monotonic_ms(), HANDOFF_NONE);
    return 1;
}

static void release_screen(struct frame *f, int freeze_after, double now)
{
    f->release_freeze = freeze_after;
    if (f->release_deadline > 0) return;
    desktop_refresh(f, APPS_DISPLAY_ACTIVE, 0);
    if (control_send(f->ctl, "release", sizeof "release" - 1, NULL, 0) < 0) {
        release_complete(f, 0);
        return;
    }
    f->release_deadline = now + RELEASE_TIMEOUT_MS;
    handoff_draining = 1;
    for (int i = 0; i < 16; i++) {
        struct pollfd w = { .fd = f->ctl, .events = POLLIN };
        if (poll(&w, 1, 0) <= 0 || message(f) != 0) break;
    }
    handoff_draining = 0;
}

/* Control background memory.reclaim for a frozen frame: start=0 cancels any
 * pending or running reclaim; start=1 spawns a detached worker child. */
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
            base_write_file(AT_FDCWD, path, amount);
        }
        _exit(0);
    }
    if (pid > 0) f->reclaim_pid = pid;
}

static int frame_set_frozen(struct frame *f, int frozen)
{
    double started = base_monotonic_ms();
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
            f->frozen = 1;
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

static void pointer_refresh(struct frame *f, int kinds)
{
    char paths[64][POINTER_PATH];
    size_t n;
    int *fds = pointer_lend(&n, paths, 64);
    for (size_t k = 0; k < n; k++) {
        unsigned long props[INPUT_PROP_CNT / (8 * sizeof(long)) + 1] = { 0 };
        int direct = ioctl(fds[k], EVIOCGPROP(sizeof props), props) >= 0 && base_input_bit(props, INPUT_PROP_DIRECT);
        int kind = viewer_device(fds[k]) ? POINTER_VIEWER : direct ? POINTER_DIRECT : POINTER_MOVING;
        if (!(kind & kinds)) { close(fds[k]); fds[k] = -1; }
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
        memmove(f->pointer_paths + i, f->pointer_paths + i + 1, (f->npointer - i) * sizeof *f->pointer_paths);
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
    free(fds);
    f->pointer_kinds = kinds;
    if (kinds) control_send(f->ctl, "pointer-retry", 13, NULL, 0);
}

static void pointer_place(void)
{
    int in_view = focus_place == VIEW_PLACE && !locked;
    struct frame *viewer = showing(VIEW_PLACE), *direct = showing(place_find(PLACE_INTERNAL, NULL));
    struct frame *moving = !in_view ? showing(hover_place) : exclusive_seat_front() ? NULL : viewer;
    int at = 0;
    for (struct frame *f; (f = frame_next(&at));) {
        if (f->pid == 0) continue;
        int kinds = !f->pointer_wanted || !f->screens || f->seat || f->shared_display ? 0 :
                    (f == moving ? POINTER_MOVING : 0) | (f == direct ? POINTER_DIRECT : 0) | (f == viewer ? POINTER_VIEWER : 0);
        if (kinds == f->pointer_kinds && (kinds == 0 || f->npointer > 0)) continue;
        /* To the view and back it goes with the keyboard, over no edge: on each side it goes on from the same place. */
        if ((f->pointer_kinds & POINTER_MOVING) && !(kinds & POINTER_MOVING) && !in_view && !(f->screens & VIEW_BIT))
            control_send(f->ctl, "pointer-left", 12, NULL, 0);
        pointer_refresh(f, kinds);
    }
}

/* Each program on a screen has the keyboards it is to have (keys_fit), taken
 * from the others first. Only with a view can one that has some want others. */
static void keys_place(void)
{
    const struct frame *to = focused();
    keys_leds(1);
    for (int giving = 0; giving < 2; giving++) {
        int at = 0;
        for (struct frame *f; (f = frame_next(&at));) {
            if ((f == to) != giving || !(giving ? f->screens && (!f->nkbd || display_holds) : f->nkbd || (f->screens & VIEW_BIT))) continue;
            if (!keys_fit(f) || f->ctl < 0) continue;
            if (!f->nkbd) control_send(f->ctl, "keys", 4, NULL, 0);
            else if (send_with_locks(f, (const char *const[]){ "keys", NULL }, f->kbd, f->nkbd) < 0)
                say("init: cannot send keyboards to %s", f->name);
        }
    }
    update_caps_owner();
}

static char home_waits[128];

enum home_reply { HOME_WAIT_ONLY, HOME_ALWAYS, HOME_UNTRACKED };

static void answer_home(const char *key, const char *verb, const char *code, enum home_reply mode)
{
    int waiting = home_waits[0] && !strcmp(home_waits, key);
    if (waiting || mode != HOME_WAIT_ONLY)
        control_send_fields(home.ctl, (const char *[]){ verb, key, code, NULL });
    if (waiting && mode != HOME_UNTRACKED) home_waits[0] = '\0';
}

static const char *task_key(const struct task *t)
{
    return t->open_key[0] ? t->open_key : t->key;
}

static struct task *task_find(const char *key, const struct frame *frame, struct task **free_slot)
{
    struct task *found = NULL;
    for (struct task *t = tasks; t < tasks + MAX_TASKS; t++) {
        if (!t->depth) { if (free_slot && !*free_slot) *free_slot = t; continue; }
        int matches = key && !strcmp(task_key(t), key);
        for (int d = 0; frame && !matches && d < t->depth; d++) matches = frame == &t->f[d];
        if (matches) {
            if (!free_slot) return t;
            found = t;
        }
    }
    return found;
}

static struct task *shared_display_task(enum shared_display_phase phase)
{
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        double stop = t->f[0].stop_deadline;
        if (t->depth > 0 && t->f[0].shared_display && (phase == DISPLAY_STOPPING ? stop > 0 : stop <= 0)) return t;
    }
    return NULL;
}

static void shutdown_draw(void);

/* The view's screen is no different: p is there while no program is, as on this computer's own. */
static void view_page(const struct page *p)
{
    struct view_screen_header head;
    uint64_t page = 14695981039346656037ULL;
    int at = 0;
    if (view.client < 0) return;
    for (struct frame *f; (f = frame_next(&at));) if (!f->shared_display && (f->screens & VIEW_BIT)) return;
    for (int row = 0; row < 5; row++) if (p->line[row]) page = base_fnv1a(page, p->line[row], strlen(p->line[row]) + 1);
    if (page == view.page) return;
    const size_t size = view_screen_check(view.memfd, &head);
    void *map = size ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, view.memfd, 0) : MAP_FAILED;
    if (map == MAP_FAILED) { say("init: cannot write on the view's screen: %s", strerror(errno)); return; }
    uint32_t *px = (uint32_t *)((char *)map + VIEW_SCREEN_PIXELS);
    const int w = (int)head.width, h = (int)head.height, stride = (int)head.stride / 4;
    const struct panel_font *font = panel_font((int)(16 * view.scale / 1000), 0); /* as the text of ours */
    int cell = 0, line = 0;
    panel_font_size(font, &cell, &line);
    view_screen_begin(map);
    panel_fill(px, w, h, stride, 0, 0, w, h, BG);
    for (int row = 0; row < 5; row++)
        if (p->line[row]) panel_text(px, w, h, stride, 2 * cell, (2 + 2 * row) * line, p->line[row], FG, BG, font);
    view_screen_end(map);
    munmap(map, size);
    (void)eventfd_write(view.event, 1);
    view.page = page;
    view.session = 0;
}

/* Process 1's own page, on every screen no program has: what it asks, or what
 * comes next. */
static void own_page(void)
{
    if (restart_asked || shutdown_how >= 0) {
        if (restart_asked || (shutdown_shown && shown_job != -1)) shutdown_draw();
        return;
    }
    char text[96];
    struct frame *f = focused();
    int elsewhere = 0;
    for (int i = 0; view.client >= 0 && i < nplaces; i++) elsewhere |= !showing(i);
    if (locked) snprintf(text, sizeof text, locked == LOCK_CLOSED ? "LOCachy: locked. %s is missing: restart the computer." :
                         "LOCachy: locked", lock_argv[0]);
    else snprintf(text, sizeof text, "LOCachy: starting%s%s", f && !f->seat ? " " : "", f && !f->seat ? f->name : "");
    view_page(&(const struct page){ { text }, -1 });
    draw_page(&(const struct page){ { elsewhere && !locked ? "LOCachy: shown on another computer" : text }, -1 }, 1);
}

/* The screens f is to have. The shared display has the view's by its input
 * devices, which come with a screen here too. */
static uint32_t screens_for(const struct frame *f)
{
    uint32_t want = 0;
    for (int i = 0; i <= VIEW_PLACE; i++) if (place_on(i)) want |= (uint32_t)(showing(i) == f) << i;
    if (!f->shared_display) return want;
    return want & ~VIEW_BIT ? want & ~VIEW_BIT : f == viewer_frame() ? VIEW_BIT : 0;
}

/* What is in front in the view, for the program that sends it: how it is to
 * take the picture and give the input. Process 1's own pages are in the memory too. */
enum view_front { FRONT_UNSAID, FRONT_HOST, FRONT_DESKTOP, FRONT_GAMING, FRONT_LOCK };

static enum view_front view_front_now(void)
{
    const struct task *t = restart_asked || shutdown_how >= 0 ? NULL : front_on(VIEW_PLACE);
    return locked ? FRONT_LOCK : !t ? FRONT_HOST : apps_window_runs(BASE_NATIVE_SEAT) ? FRONT_GAMING : FRONT_DESKTOP;
}

static void view_say_front(int settled)
{
    static const char *const lines[] = {
        [FRONT_HOST] = "front host", [FRONT_DESKTOP] = "front desktop", [FRONT_GAMING] = "front gaming",
        [FRONT_LOCK] = "front lock",
    };
    /* Not while a program still gives the view's screen back: what comes is not on it yet. */
    if (view.client < 0 || arrange_pending || handoff_deadline >= 0) return;
    int front = view_front_now();
    if (front == view.front || (front == FRONT_LOCK && view.session) ||
        (!settled && front == FRONT_DESKTOP && view.front == FRONT_GAMING)) return;
    view.front = front;
    power_send(view.client, lines[front]);
}

static int handoff_step(double now, unsigned request)
{
    int changed = 0;
    if (!request && display_pending && display_refresh_at >= 0 && now >= display_refresh_at) {
        display_refresh_at = -1;
        struct frame *seat = top(display_front);
        if (!seat || !seat->screens) {
            const char *news = display_event ? screen_changed() : "";
            double at = base_monotonic_ms(), rest = 20 * (at - now);
            display_look_after = at + (rest > 1000 ? rest : 1000);
            if (news) request |= HANDOFF_REFRESH;
            else {
                display_pending = display_dirty = 0;
                display_retry_until = -1;
                display_say("the outputs are the same");
                int next = 0; /* screen_failed */
                for (struct frame *f; (f = frame_next(&next));)
                    if (f->pid > 0 && screens_for(f) & ~f->screens) request |= HANDOFF_ARRANGE;
            }
        }
    }
    if (!(request | arrange_pending) && (handoff_deadline < 0 || now < handoff_deadline)) return 0;
    arrange_pending |= request;
    int refresh = (arrange_pending & HANDOFF_REFRESH) != 0;
    if (request && (blank_state & BLANK_DIRECT) && ((!locked && front_on(0)) || shutdown_how >= 0 || restart_asked))
        idle_wake(IDLE_HANDOFF);
    struct frame *all[3 + MAX_TASKS * MAX_DEPTH];
    int n = frames(all), lent = 0, granted = 0, found = 1;
    uint32_t had = 0;
    handoff_deadline = -1;
    for (int granting = 0;; granting = 1) {
        for (int k = 0; k < n; k++) {
            struct frame *f = all[k];
            const uint32_t want = screens_for(f);
            if (granting) {
                if (want && !f->screens && f->pid > 0 && (!f->frozen || frame_set_frozen(f, 0) == 0))
                    granted |= lend(f, want) == 0;
                continue;
            }
            const int in_view = (f->screens & VIEW_BIT) != 0, freeze = !want && (!refresh || in_view);
            const int renewed = !in_view ? refresh : f->shared_display ? f->view_own != own_in_view() : view.renewed;
            if (f->release_deadline > 0) {
                f->release_freeze = freeze;
                if (now >= f->release_deadline) { release_complete(f, 0); changed = 1; }
            }
            if (f->screens && (f->screens != want || renewed)) release_screen(f, freeze, now);
            double deadline = f->release_deadline;
            if (deadline > 0 && (handoff_deadline < 0 || deadline < handoff_deadline)) handoff_deadline = deadline;
            lent |= (f->screens & ~VIEW_BIT) != 0;
        }
        if (granting) break;
        if (handoff_deadline >= 0) return changed || request != HANDOFF_NONE;
        if (!arrange_pending) return changed;
        arrange_pending = HANDOFF_NONE;
        view.renewed = 0;
        granted = lent;
        if (!lent && (refresh || display_dirty || display_pending || nplaces == 0)) {
            found = screen_refresh() > 0;
            sync_places();
            display_dirty = !found;
        }
    }
    keys_place();
    pointer_place();
    for (int k = 0; k < n; k++) had |= all[k]->screens;
    if ((had & ~VIEW_BIT) != (1u << nplaces) - 1 || (view.client >= 0 && !(had & VIEW_BIT))) own_page();
    if (home.screens) answer_home(home_waits, "shown", NULL, HOME_WAIT_ONLY);
    for (int k = 0; k < n; k++) {
        struct frame *f = all[k];
        if (refresh && granted && !f->screens && !f->shared_display && f->pid > 0 && !f->frozen)
            (void)frame_set_frozen(f, 1);
        if (f->reclaim_bytes > 0) reclaim_worker(f, 1);
    }
    if (desktop_watch >= 0 || shared_display_task(DISPLAY_LIVE)) display_sync_due = 1;
    view_say_front(0); /* publish a gaming-to-desktop change only after sync_display settles it */
    if (refresh) {
        char count[40];
        snprintf(count, sizeof count, "refreshed, %d screen%s", nplaces, nplaces == 1 ? "" : "s");
        display_say(found ? count : "unavailable; waiting for a display change");
        if (!found) {
            display_dirty = display_pending = 1;
            double at = base_monotonic_ms();
            display_refresh_at = at < display_retry_until ? at + 200 : -1;
        } else if (display_refresh_at < 0) { /* also when nobody is to have a screen */
            display_pending = 0;
            display_retry_until = -1;
        }
    }
    return 1;
}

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
            (int64_t)y < (int64_t)p->y + p->h) { to = i; break; }
    }
    struct frame *g = to >= 0 ? showing(to) : NULL;
    if (!g || g == f || !g->pointer_wanted || g->seat || g->shared_display) {
        control_send_fields(f->ctl, enter);
        return;
    }
    hover_place = to;
    pointer_place();
    control_send_fields(g->ctl, enter);
}

/* The keyboard goes to screen at; to the view and back this computer's pointer
 * goes with it, and the shared display there gets or gives back both. */
static void focus_on(int at)
{
    int view_too = (focus_place == VIEW_PLACE) != (at == VIEW_PLACE);
    focus_place = at;
    if (view_too) handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    else keys_place();
}

static void pressed(struct frame *f, int at)
{
    if (locked || f->screens == 0) return;
    if (at < 0 || !(f->screens >> at & 1)) {
        if (focused() == f) return;
        at = f->screens >> hover_place & 1 ? hover_place : place_find(PLACE_FRAME, f);
    }
    if (!front_on(at)) focus_on(at);
}

static void apps_publish(void)
{
    apps_publish_due = 0;
    struct task *t = shared_display_task(DISPLAY_LIVE);
    struct frame *f = t ? &t->f[0] : NULL;
    if (!f || f->pid <= 0 || f->reaped || f->frozen || !f->display_ready) return;
    char msg[CONTROL_MAX] = "apps";
    apps_list(msg + sizeof "apps", CONTROL_MAX - 8);
    size_t len = sizeof "apps" + strlen(msg + sizeof "apps");
    uint64_t hash = 14695981039346656037ULL;
    int field = 0;
    for (const char *p = msg + sizeof "apps"; *p; p++) {
        if (*p == '\n') field = 0;
        else if (*p == '\t') field++;
        if (field != 2 && field != 3) hash = base_fnv1a(hash, p, 1);
    }
    if (f->apps_sent && f->apps_hash == hash) return;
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
        struct task *sh = shared_display_task(DISPLAY_LIVE);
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

static void unplace(struct task *t)
{
    if (display_front == t) { t->f[0].stay_on_display = 0; display_front = NULL; }
    for (int i = 0; i <= VIEW_PLACE; i++) if (places[i].task == t) places[i].task = NULL;
}

enum { PENDING_SEAT_STAY = 1, PENDING_SEAT_RETAIN = 2, PENDING_SEAT_BOOT = 4 };
static char pending_seat_args[15][128], pending_seat_key[128];
static char *pending_seat_argv[16];
static int pending_seat_argc;
static unsigned pending_seat_flags;

static void pending_seat_cancel(int resume)
{
    pending_seat_view = -1;
    if (pending_seat_window) {
        (void)apps_stop_program(pending_seat_window->program);
        pending_seat_window = NULL;
        answer_home(pending_seat_key, "ended", "-1", HOME_WAIT_ONLY);
    }
    if (!pending_seat_argc) return;
    unsigned flags = pending_seat_flags;
    int exclusive = pending_seat_argc >= 2 && strcmp(pending_seat_argv[1], desktop_argv[1]) != 0;
    pending_seat_argc = 0;
    pending_seat_flags = 0;
    if (!(flags & PENDING_SEAT_BOOT) && ((flags & PENDING_SEAT_RETAIN) || !(flags & PENDING_SEAT_STAY)))
        answer_home(pending_seat_key, "ended", "-1", HOME_WAIT_ONLY);
    if (resume && exclusive) (void)apps_seat_suspend(APPS_SEAT_LEAVE);
}

/* argv in the free slot t (NULL: none is). */
static struct task *task_start(struct task *t, char *const argv[], const char *key)
{
    if (!t || start(&t->f[0], argv) < 0) return NULL;
    base_copy_z(t->key, sizeof t->key, key);
    t->open_key[0] = '\0';
    t->depth = 1;
    return t;
}

#define LINKS_STOP_MS 5000.0 /* a program's time to end its connections, and to put a leased network link back */

static void frame_stop(struct frame *f, const char *why)
{
    if (f->pid <= 0 || f->stop_deadline > 0) return;
    f->holding = BASE_HOLD_NONE;
    f->caps_owned = 0;
    if (f->frozen) frame_set_frozen(f, 0);
    f->stop_deadline = base_monotonic_ms() + LINKS_STOP_MS;
    f->stop_killed = 0;
    say("init: %s: stopping %s (pid %d)", why, f->name, (int)f->pid);
    kill(f->pid, SIGTERM);
}

/* End each link program and the programs it opened, except in keep.
 * Thawed so they can clean up. 1 while any is still there. */
static int links_stop(const struct task *keep, const char *why)
{
    int left = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].depth > 0 && tasks[i].f[0].shared_display) continue;
        int stopping = 0;
        for (int d = 0; &tasks[i] != keep && d < tasks[i].depth; d++) {
            struct frame *f = &tasks[i].f[d];
            if (f->pid <= 0) continue;
            stopping |= f->stop_deadline > 0 || link_program(f);
            if (!stopping) continue;
            left = 1;
            frame_stop(f, why);
        }
    }
    update_caps_owner();
    if (apps_stop_program("extdisplay")) left = 1;
    return left;
}

/* Kill those that did not end in time; when to look again (ms), or -1. */
static double links_stop_step(double now)
{
    double next = -1;
    int at = 0;
    for (struct frame *f; (f = frame_next(&at));) {
        if (f->pid <= 0 || f->stop_deadline <= 0) continue;
        if (f == &view_locker && f->reaped) { gone(f); continue; }
        if (f->reaped || f->stop_killed) continue;
        if (now < f->stop_deadline) {
            if (next < 0 || f->stop_deadline < next) next = f->stop_deadline;
            continue;
        }
        f->stop_killed = 1;
        say("init: %s (pid %d) did not exit in time; killing cgroup", f->name, (int)f->pid);
        frame_kill(f);
        kill(f->pid, SIGKILL);
    }
    return next;
}

enum lock_flags { LOCK_GRACE = 1, LOCK_FAIL_CLOSED = 2 };
static void lock_enter(unsigned flags);
static void latch_lock_due(void);

static int lock_when_unheld(void)
{
    if (!lock_due || held_in_front(1)) return 0;
    lock_enter(0);
    return 1;
}

/* The catalog's program for an exclusive session's command: as a window of its
 * own it runs on the shared display (BASE_NATIVE_SEAT). */
static const struct base_native_program *seat_window(char *const argv[])
{
    const char *base = argv[0] && argv[1] ? strrchr(argv[1], '/') : NULL;
    const struct base_native_program *p = base ? base_native_find(base + 1) : NULL;
    return p && (p->flags & BASE_NATIVE_SEAT) && !strcmp(p->binary, argv[1]) ? p : NULL;
}

static int do_open(int at, char *const argv[]);

/* In a view an exclusive seat's program runs as a window instead. Keep the
 * current screen until the compositor confirms a toplevel in its cgroup. */
static int open_seat_window(const struct base_native_program *p, const char *key)
{
    char why[192] = "it cannot run as a window";
    struct task *t = shared_display_task(DISPLAY_LIVE);
    if (t && t->f[0].frozen) frame_set_frozen(&t->f[0], 0);
    int rc = p ? apps_window_open(p->program, "", why, sizeof why) : -1;
    say("init: %s on the shared display: %s", key, why);
    if (rc == 0) {
        pending_seat_window = p;
        pending_seat_view = view.client;
        if (key != pending_seat_key) base_copy_z(pending_seat_key, sizeof pending_seat_key, key);
        display_sync_due = 1;
        return 0;
    }
    answer_home(key, "ended", "-1", HOME_ALWAYS);
    return -1;
}

static int do_open(int at, char *const argv[])
{
    char open_key[128];
    join(argv, open_key, sizeof open_key);
    if (pending_seat_argc > 0 || pending_seat_window) {
        if (!strcmp(pending_seat_key, open_key)) return 0;
        pending_seat_cancel(0);
    }
    struct task *free_slot = NULL, *t = task_find(open_key, NULL, &free_slot);
    if (t && (!t->f[0].pid || t->f[0].stop_deadline > 0)) {
        if (free_slot) t->key[0] = t->open_key[0] = 0; /* its end is not the next opening's */
        t = NULL;
    }
    int desktop_req = argv[0] && !strcmp(argv[0], desktop_argv[0]) && argv[1] && !strcmp(argv[1], desktop_argv[1]);
    int exclusive_req = argv[0] && !strcmp(argv[0], desktop_argv[0]) && argv[1] && strcmp(argv[1], desktop_argv[1]) != 0;
    if (!t && desktop_req) t = shared_display_task(DISPLAY_LIVE);
    if (!t && ((exclusive_req && apps_seat_suspend(APPS_SEAT_PRESTOP)) || (desktop_req && shared_display_task(DISPLAY_STOPPING)))) {
        int argc = 0;
        while (argc < (int)(sizeof pending_seat_args / sizeof *pending_seat_args) && argv[argc] &&
               strlen(argv[argc]) < sizeof pending_seat_args[0]) {
            base_copy_z(pending_seat_args[argc], sizeof pending_seat_args[0], argv[argc]);
            pending_seat_argv[argc] = pending_seat_args[argc];
            argc++;
        }
        if (!argv[argc]) {
            pending_seat_argv[argc] = NULL;
            base_copy_z(pending_seat_key, sizeof pending_seat_key, open_key);
            pending_seat_argc = argc;
            pending_seat_flags = 0;
            pending_seat_view = exclusive_req ? view.client : -1;
            display_sync_due = 1;
            say("init: waiting for %s to stop before opening %s",
                exclusive_req ? "conflicting apps" : "shared display", open_key);
            return 0;
        }
    }
    if (!t && exclusive_req && (view.client >= 0 || apps_window_runs(BASE_NATIVE_SEAT)))
        return open_seat_window(seat_window(argv), open_key);
    if (!t && !(t = task_start(free_slot, argv, open_key))) {
        answer_home(open_key, "ended", "-1", HOME_UNTRACKED);
        return -1;
    }
    latch_lock_due();
    const int link = link_program(&t->f[0]);
    if (link) links_stop(t, "another way to link is opened"); /* there is one broker */
    if (t->f[0].seat || t->f[0].shared_display) {
        if (display_front && display_front != t) display_front->f[0].stay_on_display = 0;
        display_front = t;
        if (front_on(VIEW_PLACE) == t) focus_place = VIEW_PLACE;
    } else if (view.client >= 0 && !link) {
        /* The session is in the view; the link program stays on this computer's own screens. */
        unplace(t);
        places[VIEW_PLACE].task = t;
        focus_place = VIEW_PLACE;
    } else {
        int dst = at >= 0 && at < nplaces ? at : link && view.client >= 0 ? place_find(PLACE_TASK, t) : -1;
        const int internal = place_find(PLACE_INTERNAL, NULL);
        unplace(t);
        if (dst < 0) {
            if (focus_place >= 0 && focus_place < nplaces && !places[focus_place].task) dst = focus_place;
            else if (internal >= 0 && internal < nplaces && !places[internal].task) dst = internal;
            else {
                for (int i = 0; i < nplaces && dst < 0; i++) if (!places[i].task) dst = i;
                if (dst < 0) dst = focus_place >= 0 && focus_place < MAX_SCREENS ? focus_place : hover_place;
            }
        }
        if (dst >= 0 && dst < MAX_SCREENS) {
            places[dst].task = t;
            if (focus_place < 0 || focus_place > VIEW_PLACE || places[focus_place].task != t) focus_place = dst;
        }
    }
    lock_when_unheld();
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    return 0;
}

static void home_wait(char *const argv[])
{
    join(argv, home_waits, sizeof home_waits);
    if ((pending_seat_window || (pending_seat_argc && pending_seat_view >= 0)) && !strcmp(home_waits, pending_seat_key))
        answer_home(home_waits, "back", NULL, HOME_WAIT_ONLY); /* Home stays usable; its app list reports failures. */
    else if (home.screens && !arrange_pending && !pending_seat_argc && home.release_deadline <= 0)
        answer_home(home_waits, "shown", NULL, HOME_WAIT_ONLY);
}

static int read_x11_display(void)
{
    char buf[32], *end = NULL;
    if (base_read_line(DESKTOP_RUNTIME "/locachy-x11-display", buf, sizeof buf) < 2 || buf[0] != ':') return -1;
    errno = 0;
    long n = strtol(buf + 1, &end, 10);
    return (errno || !isdigit((unsigned char)buf[1]) || *end || n < 0 || n > 99999) ? -1 : (int)n;
}

/* The shared display ended or cannot start: who holds it goes, but for a view,
 * which has home and the direct programs without it. */
static void holds_stopped(void)
{
    const unsigned keep = display_holds & (view_holds | (view.client >= 0 ? 1u << view.client : 0));
    power_broadcast(display_holds & ~keep, "stopped", 1);
    power_broadcast(keep, "stopped", 0);
    holds_ready &= ~keep;
    holds_alone |= keep;
}

enum frame_end { FRAME_EXIT, FRAME_KILL, FRAME_GRACE };

static int frame_finish(struct frame *f, enum frame_end cause, int status)
{
    int was_stopping = f->stop_deadline > 0, code = 255;
    desktop_forget(f, 0);
    reclaim_worker(f, 0);
    if (f->frozen && cause != FRAME_GRACE) frame_set_frozen(f, 0);
    if (cause == FRAME_EXIT && f->pid > 0) {
        pid_t result = f->reaped ? f->pid : 0;
        for (double limit = base_monotonic_ms() + 200; !result && base_monotonic_ms() < limit;) {
            if (!(result = waitpid(f->pid, &status, WNOHANG))) usleep(1000);
        }
        if (result == f->pid) code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        say("init: %s (pid %d) exited with status %d", f->name, (int)f->pid, code);
    }
    int forced = cause == FRAME_KILL || cause == FRAME_GRACE;
    /* A killed program's picture goes with it, and the screen off: ours is there before. */
    if (forced && f->screens && !f->seat) { reclaim(f); own_page(); }
    frame_kill(f);
    int reap_pending = forced && !f->reaped && f->pid > 0;
    if (reap_pending) {
        if (cause == FRAME_KILL) kill(-f->pid, SIGKILL);
        kill(f->pid, SIGKILL);
    }
    char events[96];
    snprintf(events, sizeof events, "%s/cgroup.events", f->cgroup);
    for (double limit = base_monotonic_ms() + 200; f != &view_locker || !f->reaped;) {
        if (reap_pending) {
            pid_t result = waitpid(f->pid, NULL, WNOHANG);
            if (result == f->pid || (result < 0 && errno != EINTR)) reap_pending = 0;
        }
        if (base_monotonic_ms() >= limit || (!reap_pending && !cgroup_populated(events))) break;
        usleep(1000);
    }
    if (reap_pending) say("init: %s (pid %d) still awaiting exit after SIGKILL", f->name, (int)f->pid);
    if (!forced && !f->reaped && f->pid > 0 && code == 255) waitpid(f->pid, NULL, WNOHANG);
    /* Holds present during our own stop arrived meanwhile and get the next display. */
    if (f->shared_display && !was_stopping) holds_stopped();
    if (f->shared_display) {
        base_close(desktop_watch);
        desktop_watch = -1;
        if (!was_stopping && pending_seat_window) {
            say("init: %s: the shared display ended before showing its window", pending_seat_key);
            pending_seat_cancel(1);
        }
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
    base_close(f->ctl);
    f->ctl = -1;
    rmdir(f->cgroup);
    f->holding = f->caps_owned = f->stop_killed = 0;
    f->stop_deadline = 0;
    f->pid = 0;
    update_caps_owner();
    if (was_stopping && !f->shared_display && lid_check_at >= 0) lid_check_at = base_monotonic_ms();
    return code;
}

/* Home on screen at (-1: where the seat's session in front is). With a view it
 * is there: from another screen the keyboard and the mouse go to it, and the
 * link program stays. */
static void go_home(int at)
{
    pending_seat_cancel(1);
    struct task *t = at < 0 ? display_front : front_on(at) ? front_on(at) : place_on(at) ? places[at].task : NULL;
    const int to_view = view.client >= 0 && at >= 0 && at != VIEW_PLACE && !exclusive_seat_front();
    if (to_view) {
        if (t == link_task()) t = NULL;
        focus_place = VIEW_PLACE;
    } else if (!t) return;
    latch_lock_due();
    if (t) {
        if (!strcmp(t->key, search_argv[0])) search_prev = NULL;
        unplace(t);
        answer_home(task_key(t), "back", NULL, HOME_WAIT_ONLY);
    }
    lock_when_unheld();
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    display_sync_due = 1;
}

/* The home key on screen at. At home in the view it is the way to the link
 * program's panel, which no edge leads to; from there it leads back. */
static void home_key(int at, int viewer)
{
    const struct frame *panel = top(link_task());
    int to = 0;
    while (panel && to < nplaces && showing(to) != panel) to++;
    if (at == VIEW_PLACE && !viewer && showing(at) == &home && panel && to < nplaces) focus_on(to);
    else go_home(at);
}

/* A link to another computer is on the screen the shared display would take. */
static int link_in_the_way(void)
{
    return view.client < 0 && held_in_front(0);
}

static void do_switch(int at, int dir)
{
    if (!place_on(at) || (view.client >= 0 && at != VIEW_PLACE)) return;
    struct task *ring[MAX_TASKS + 1], *now = front_on(at) ? front_on(at) : places[at].task;
    int n = 0, k = 0;
    ring[n++] = NULL;
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->depth == 0 || t->f[0].stop_deadline > 0 ||
            (t != now && t != places[at].task && place_find(PLACE_TASK, t) >= 0)) continue;
        if (at == VIEW_PLACE && (link_program(&t->f[0]) || (t->f[0].seat && !t->f[0].shared_display))) continue; /* never there */
        if (t == now) k = n;
        ring[n++] = t;
    }
    struct task *to = ring[(k + dir + n) % n];
    if (n < 2 || dir == 0 || to == now) return;
    if (to && to->f[0].shared_display && to->f[0].display_retained && link_in_the_way()) return;
    pending_seat_cancel(1);
    latch_lock_due();
    if (now && !strcmp(now->key, search_argv[0])) search_prev = NULL;
    if (to && (to->f[0].seat || to->f[0].shared_display)) {
        if (display_front) display_front->f[0].stay_on_display = 0;
        display_front = to;
        to->f[0].stay_on_display = to->f[0].shared_display;
    } else if (now && now == display_front) {
        now->f[0].stay_on_display = 0;
        display_front = NULL;
        places[at].task = to;
    } else if (at == VIEW_PLACE) places[at].task = to;
    else {
        for (int i = 0; i < nplaces; i++) if (now ? places[i].task == now : i == at) places[i].task = to;
    }
    lock_when_unheld();
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    display_sync_due = 1;
}

/* The lock on the view's screen: a program of its own, for no lease can have
 * the view's memory with it. It has the viewer's keyboard and pointer alone, as
 * this computer's lock has its own, and asks for the password alone; whichever
 * is opened first opens both (unlock). */
static void view_lock_start(void)
{
    view_lock_at = -1;
    if (!locked || locked == LOCK_CLOSED || view.client < 0 || view_locker.pid > 0) return;
    if (start(&view_locker, (char *[]){ lock_argv[0], "--view", NULL }) < 0) view_lock_at = base_monotonic_ms() + 1000;
    arrange_pending |= HANDOFF_ARRANGE;
}

static void lock_start(void)
{
    lock_start_at = -1;
    locked = LOCK_STARTING;
    view_lock_start();
    if (start(&locker, lock_argv) < 0) {
        locked = LOCK_RETRY;
        lock_start_at = base_monotonic_ms() + 1000;
    }
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
}

/* The file at path is there while on. The system's own are only process 1's. */
static void state_flag(const char *path, int on)
{
    if (!strncmp(path, "/run/locachy/", sizeof "/run/locachy/" - 1)) {
        if (getpid() != 1) return;
        mkdir("/run/locachy", 0755);
    }
    int fd = on ? open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644) : -1;
    if (fd >= 0) close(fd);
    if (on ? fd < 0 : (unlink(path) < 0 && errno != ENOENT)) say("init: cannot update %s: %s", path, strerror(errno));
}

/* Who is told of the lock: every holder that was told its state once. */
static unsigned holds_hearing(void) { return holds_ready | (view.client >= 0 ? 1u << view.client : 0); }

static void lock_end(struct frame *f)
{
    if (f == &view_locker) frame_stop(f, "view lock no longer needed");
    else if (f->pid > 0) frame_finish(f, FRAME_GRACE, 0);
}

static void lock_enter(unsigned flags)
{
    if ((flags & LOCK_FAIL_CLOSED) && !auto_lock) return;
    lock_grace_until = -1;
    if (!locked) {
        lock_due = 0;
        int installed = access(lock_argv[0], X_OK) == 0;
        if (!installed && !(flags & LOCK_FAIL_CLOSED)) { say("init: %s is not installed; not locking", lock_argv[0]); return; }
        pending_seat_cancel(1);
        if (installed) {
            restart_asked = 0;
            say("init: locking");
            blank_state &= ~BLANK_LOCK_DARK;
            if (blank_after > 0 && (blank_state & (BLANK_DIRECT | BLANK_SHARED))) blank_state |= BLANK_LOCK_DARK;
        } else say("init: SECURITY: %s is missing; locked without it: nothing gets the screens until a restart", lock_argv[0]);
        locked = installed ? LOCK_STARTING : LOCK_CLOSED;
        own_page(); /* and on each screen as its program gives it back (reclaim) */
        state_flag(LOCK_STATE_FILE, 1);
        if (view.client >= 0) power_send(view.client, "front none"); /* until its lock is on it (view_say_front) */
        view.front = FRONT_UNSAID;
        power_broadcast(holds_hearing(), "locked", 0);
        apps_sessions_locked(1);
        if (display_front) display_front->f[0].stay_on_display = 0;
        if (installed) lock_start();
        else { lock_start_at = -1; handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE); }
        if ((flags & LOCK_GRACE) && lock_grace > 0) lock_grace_until = base_monotonic_ms() + lock_grace * 1e3;
    }
}

static void idle_blank_enter(void)
{
    blank_state |= BLANK_TRIED | BLANK_DIRECT;
    if (screen_idle_power(0) < 0) idle_wake(IDLE_WAKE);
}

/* A person at another computer uses this one: that counts as somebody here,
 * unless this computer is locked. The compositor's report alone does not say
 * so: its sender may be frozen since. It knows of no controller: a session
 * played in the view counts by itself. */
static int view_in_use(void)
{
    return display_holds && !locked && (view_active || (view.client >= 0 && view_front_now() == FRONT_GAMING));
}

/* The first of this computer's own screens decides: with a view the keyboard can be there. */
static double idle_blank_at(void)
{
    struct frame *f = view.client >= 0 ? showing(0) : focused();
    if (blank_after <= 0 || keep_awake || (blank_state & (BLANK_TRIED | BLANK_DIRECT)) || restart_asked ||
        shutdown_how >= 0 || !f || f->seat || f->shared_display || !f->screens ||
        (locked && locked != LOCK_RENDERED) || held_in_front(1) || view_in_use())
        return -1;
    return blank_active_at + blank_after * 1e3;
}

static void unlock(void)
{
    if (!locked) return;
    lock_end(&locker);
    lock_end(&view_locker);
    view_lock_at = -1;
    locked = LOCK_UNLOCKED;
    state_flag(LOCK_STATE_FILE, 0);
    power_broadcast(holds_hearing(), "unlocked", 0);
    apps_sessions_locked(0);
    lock_start_at = -1;
    idle_wake(IDLE_INPUT);
    say("init: unlocked");
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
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
        } else for (size_t i = 0; i < nfresh; i++) close(fresh[i]);
    }
    free(fresh);
    if (!nafd) { free(afd); afd = NULL; }
    return seen;
}

static void tablet_suppress_reconcile(int on);
static int input_refresh(void);

static struct tablet_derived tablet_derive(const struct tablet_state *s)
{
    return (struct tablet_derived){
        .capable = s->has_switch || s->has_accel,
        .suppress_now = s->input_policy == TABLET_INPUT_ON || (s->input_policy == TABLET_INPUT_TABLET && s->active),
        .ignore_lid_now = s->ignore_lid && s->active,
    };
}

static struct tablet_derived tablet_step(struct tablet_state *s, enum tablet_event ev)
{
    if (ev == TABLET_EV_SWITCH_OFF || ev == TABLET_EV_CMD_OFF) s->active = 0;
    else if (ev == TABLET_EV_SWITCH_ON || ev == TABLET_EV_CMD_ON) s->active = 1;
    else if (ev == TABLET_EV_CMD_TOGGLE) s->active = !s->active;
    return tablet_derive(s);
}

static void suppressed_try_grab(struct suppressed_dev *d)
{
    if (d->grabbed) return;
    unsigned long down[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
    d->keys_down = 0;
    if (ioctl(d->fd, EVIOCGKEY(sizeof down), down) >= 0)
        for (size_t i = 0; i < sizeof down / sizeof down[0]; i++) if (down[i]) { d->keys_down = 1; return; }
    if (ioctl(d->fd, EVIOCGRAB, (void *)1) == 0) d->grabbed = 1;
    else if (errno != ENODEV) say("init: tablet input grab failed on %s: %s", d->path, strerror(errno));
}

static void suppressed_drop_at(int idx)
{
    if (suppressed[idx].grabbed) ioctl(suppressed[idx].fd, EVIOCGRAB, NULL);
    close(suppressed[idx].fd);
    nsuppressed--;
    memmove(suppressed + idx, suppressed + idx + 1, (size_t)(nsuppressed - idx) * sizeof *suppressed);
}

static int suppressed_visit(const char *path, void *arg)
{
    (void)arg;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    if (!input_match_fd(&internal_inputs, fd)) { close(fd); return 0; }
    for (int i = 0; i < nsuppressed; i++) if (input_same(suppressed[i].fd, fd)) { close(fd); return 0; }
    struct suppressed_dev *d = &suppressed[nsuppressed++];
    *d = (struct suppressed_dev){ .fd = fd };
    base_copy_z(d->path, sizeof d->path, path);
    suppressed_try_grab(d);
    return nsuppressed == MAX_SUPPRESSED;
}

static void tablet_suppress_reconcile(int on)
{
    if (!on || internal_inputs.count == 0) {
        input_suppress_set(NULL);
        while (nsuppressed) suppressed_drop_at(nsuppressed - 1);
        return;
    }
    for (int i = 0; i < nsuppressed;) {
        int version;
        if (ioctl(suppressed[i].fd, EVIOCGVERSION, &version) < 0 || !input_match_fd(&internal_inputs, suppressed[i].fd)) {
            suppressed_drop_at(i);
            continue;
        }
        suppressed_try_grab(&suppressed[i++]);
    }
    if (nsuppressed < MAX_SUPPRESSED && base_input_event_each(suppressed_visit, NULL) < 0)
        say("init: scan suppressed inputs: %s", strerror(errno));
    int any_keys_down = 0;
    for (int i = 0; i < nsuppressed; i++) any_keys_down |= !suppressed[i].grabbed && suppressed[i].keys_down;
    input_suppress_set(any_keys_down ? NULL : &internal_inputs);
}

static void suppressed_event(int idx)
{
    struct suppressed_dev *d = &suppressed[idx];
    activity_read(d->fd, 1);
    if (!d->grabbed) {
        suppressed_try_grab(d);
        if (d->grabbed) input_refresh();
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
    if (tablet.active != prev_active && reason) say("init: tablet mode %s (%s)", tablet.active ? "on" : "off", reason);
    if (!tablet_state_written || tablet_written_active != tablet.active || tablet_written_capable != next.capable) {
#ifndef TABLET_STATE_TEST_ALLOW
        if (getpid() == 1)
#endif
        {
            char parent[256];
            if (base_path_parent(TABLET_STATE_FILE, parent, sizeof parent) == 0) mkdir(parent, 0755);
            struct conf_change changes[] = { { "tablet", tablet.active ? "1" : "0" }, { "capable", next.capable ? "1" : "0" } };
            if (conf_update(TABLET_STATE_FILE, changes, 2) < 0)
                say("init: cannot write %s: %s", TABLET_STATE_FILE, strerror(errno));
            else { tablet_state_written = 1; tablet_written_active = tablet.active; tablet_written_capable = next.capable; }
        }
    }
    if (next.suppress_now != prev.suppress_now || (next.suppress_now && refresh_inputs)) {
        if (!next.suppress_now || !refresh_inputs) tablet_suppress_reconcile(next.suppress_now);
        if (refresh_inputs) input_refresh();
    }
    if (prev.ignore_lid_now && !next.ignore_lid_now && switch_active(pfd, npfd, SW_LID)) lid_changed(1);
}

static void runtime_monitors_changed(void)
{
    sync_places();
    int at = 0;
    for (struct frame *f; (f = frame_next(&at));) {
        if (!(f->screens & ~VIEW_BIT) || f->seat || f->shared_display || f->ctl < 0) continue;
        if (tell_screens(f, f->screens) < 0) say("init: cannot send screen layout to %s", f->name);
        if (control_send(f->ctl, "rescale", 7, NULL, 0) < 0 && errno != EAGAIN)
            say("init: cannot send rescale to %s: %s", f->name, strerror(errno));
    }
}

static int input_refresh(void)
{
    if (tablet_last.suppress_now) tablet_suppress_reconcile(1);
    keys_refresh();
    int seen = activity_open(), at = 0;
    for (struct frame *f; (f = frame_next(&at));) {
        if (f->screens && keys_fit(f) && f->ctl >= 0 && send_with_locks(f, (const char *const[]){ "keys", NULL }, f->kbd, f->nkbd) < 0)
            say("init: cannot update keyboards for %s", f->name);
        if (f->pointer_kinds) pointer_refresh(f, f->pointer_kinds);
    }
    pointer_place();
    if (tablet_last.suppress_now) for (int i = 0; i < nsuppressed; i++) suppressed_try_grab(&suppressed[i]);
    return seen;
}

/* Keep awake on or off for who: like caffeinate, only what idleness does. A
 * lock or sleep asked for, the lid and the critical battery act as always. Off
 * counts as input (its time was not watched while on), so the idle lock and
 * display-off count anew. */
static void keep_awake_set(int on, const char *who)
{
    if (keep_awake == on) return;
    keep_awake = on;
    state_flag(KEEP_AWAKE_STATE_FILE, on);
    say("init: %s: keep awake %s", who, on ? "on" : "off");
    if (on) lock_due = 0;
    idle_wake(on ? IDLE_WAKE : IDLE_INPUT);
}

static double idle_lock_at(void)
{
    if (!auto_lock || lock_after <= 0 || keep_awake || locked || front_on(0) != NULL) return -1;
    if (lock_due) return held_in_front(1) ? -1 : 0;
    return view_in_use() ? -1 : active_at + lock_after * 1e3;
}

static void latch_lock_due(void)
{
    if (lock_due || !held_in_front(1)) return;
    double at = idle_lock_at();
    if (at >= 0 && at <= base_monotonic_ms()) lock_due = 1;
}

enum activity_event { ACTIVITY_PREPARE, ACTIVITY_TIMEOUT, ACTIVITY_INPUT, ACTIVITY_DISCARD, ACTIVITY_ARM };
static void input_seen(void);

static int activity_step(enum activity_event event, double now)
{
    int urgent = (blank_state & (BLANK_DIRECT | BLANK_SHARED)) ||
                 (locked && lock_grace_until >= 0 && (event != ACTIVITY_PREPARE || now < lock_grace_until));
    int direct = locked || front_on(0) == NULL;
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
        !(!locked && !keep_awake && direct && ((auto_lock && lock_after > 0 && !(lock_due && held_in_front(1))) ||
                                               (blank_after > 0 && !held_in_front(1))))) {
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
    if (event == ACTIVITY_ARM || (event == ACTIVITY_PREPARE && urgent)) { afd_state = AFD_ARMED; afd_rearm_at = -1; }
    return afd_state == AFD_ARMED;
}

static void input_seen(void)
{
    latch_lock_due();
    if (locked && lock_grace_until >= 0 && base_monotonic_ms() < lock_grace_until) {
        say("init: input within the lock's %d s grace: unlocked without the password", lock_grace);
        lock_grace_until = -1;
        unlock();
    } else lock_grace_until = -1;
    idle_wake(IDLE_INPUT);
    activity_step(ACTIVITY_INPUT, active_at);
}

/* Lock first: a rendered lock screen can go dark after its first frame. */
static int idle_tick(double now)
{
    int had_due = lock_due;
    latch_lock_due();
    if (!had_due && lock_due)
        say("init: no input for %d s: locking once the extended display leaves the screen", lock_after);
    double at = idle_lock_at();
    if (at < 0 || at > now) {
        at = idle_blank_at();
        if (at >= 0 && at <= now) idle_blank_enter();
        return 0;
    }
    if (lock_due) say("init: the extended display left the screen: locking");
    else say("init: no input for %d s: locking", lock_after);
    active_at = base_monotonic_ms();
    lock_enter(lock_due ? 0 : LOCK_GRACE);
    return 1;
}

static void desktop_open(int releasing, int from_boot);

static int sync_display(int apps_changed)
{
    if (pending_seat_argc > 0) {
        int exclusive_pending = pending_seat_argc >= 2 && strcmp(pending_seat_argv[1], desktop_argv[1]) != 0;
        if (locked || shutdown_how >= 0 || restart_asked || exclusive_seat_front()) {
            pending_seat_cancel(1);
        } else if (exclusive_pending ? !apps_seat_suspend(APPS_SEAT_PRESTOP) : !shared_display_task(DISPLAY_STOPPING)) {
            unsigned flags = pending_seat_flags;
            pending_seat_argc = 0;
            pending_seat_flags = 0;
            pending_seat_view = -1;
            if (flags & PENDING_SEAT_RETAIN) {
                if (!strcmp(home_waits, pending_seat_key)) home_waits[0] = '\0';
                desktop_open(0, (flags & PENDING_SEAT_BOOT) != 0);
            }
            else if (do_open(-1, pending_seat_argv) == 0) {
                if (flags & PENDING_SEAT_STAY) {
                    if (display_front) display_front->f[0].stay_on_display = 1;
                } else home_wait(pending_seat_argv);
            }
            return 1;
        } else return 0;
    }
    struct task *t = shared_display_task(DISPLAY_LIVE);
    struct frame *f = t ? &t->f[0] : NULL;
    int exclusive = exclusive_seat_front();
    if (pending_seat_window && (locked || shutdown_how >= 0 || restart_asked || exclusive))
        pending_seat_cancel(1);
    if (f && desktop_watch < 0 && (desktop_watch = apps_display_watch_open()) < 0)
        say("init: cannot watch application cgroups: %m");
    if (pending_seat_window && (!f || !f->reaped)) {
        int status = apps_seat_window_status(pending_seat_window->program);
        if (status < 0 || (status > 0 && f && f->display_ready)) {
            pending_seat_window = NULL;
            pending_seat_view = -1;
            if (status < 0) say("init: %s ended before entering the shared display", pending_seat_key);
            else {
                /* An explicit desktop already in front stays pinned. Opening
                 * the seat window from Home must not inherit a hidden pin. */
                if (display_front != t) desktop_forget(f, 0);
                return do_open(-1, desktop_argv) == 0;
            }
        }
    }
    if (((display_holds & ~holds_alone) || pending_seat_window) && !f && !shared_display_task(DISPLAY_STOPPING)) {
        /* A hold or a pending seat window starts the display without screens. */
        char key[128];
        struct task *slot = NULL;
        join(desktop_argv, key, sizeof key);
        (void)task_find(key, NULL, &slot);
        if (shutdown_how < 0 && access(desktop_argv[1], X_OK) == 0 && (slot = task_start(slot, desktop_argv, key)) &&
            control_send(slot->f[0].ctl, "background", sizeof "background" - 1, NULL, 0) >= 0) {
            display_sync_due = 1;
            return 1;
        }
        say("init: cannot start the shared display in the background");
        if (pending_seat_window) pending_seat_cancel(1);
        holds_stopped();
    } else if (display_holds && f) {
        if (f->frozen && frame_set_frozen(f, 0) < 0) holds_stopped();
        else if (f->display_ready && !f->reaped) {
            unsigned told = display_holds & ~holds_ready;
            for (int i = 0; i < POWER_CLIENTS; i++) if (told & 1u << i) {
                power_send(i, "ready");
                if (!(display_holds & 1u << i)) continue;
                holds_ready |= 1u << i;
                power_send(i, locked ? "locked" : "unlocked");
            }
            holds_alone = 0;
            if (screens_for(f) & ~f->screens) arrange_pending |= HANDOFF_ARRANGE; /* the viewer's input */
        }
    }
    int held = display_holds != 0;
    int front = t && display_front == t && !arrange_pending && !locked && !f->frozen;
    if (exclusive) {
        if (!f || f->screens || f->release_deadline > 0 || arrange_pending || f->frozen || apps_seat_suspend(APPS_SEAT_SUSPEND)) return 0;
    } else (void)apps_seat_suspend(front || held ? APPS_SEAT_RESUME : APPS_SEAT_LEAVE);
    int state = apps_display_state();
    if (!exclusive && f && f->display_retained) {
        desktop_refresh(f, state, apps_changed);
        if (f->display_retained) { view_say_front(1); return 0; }
    }
    /* Reaped native launchers may leave dying descendants. Do not advertise
     * a desktop while waiting for their cgroup to empty. */
    if (state == APPS_DISPLAY_DRAINING) return 0;
    if (held) {
        /* A hold keeps the compositor, not an empty desktop in the View. */
        if (view.client >= 0 && front && state != APPS_DISPLAY_ACTIVE) { go_home(-1); return 1; }
        view_say_front(1);
        return 0;
    }
    if (state == APPS_DISPLAY_ACTIVE) {
        if (exclusive) return 0;
        view_say_front(1);
        if (!f) {
            int all_home = !display_front && !locked;
            for (int i = 0; i < nplaces; i++) all_home &= places[i].task == NULL;
            if (!shared_display_task(DISPLAY_STOPPING) && access(desktop_argv[1], X_OK) == 0 && all_home) {
                do_open(-1, desktop_argv);
                return 1;
            }
        } else if (f->frozen) { frame_set_frozen(f, 0); return 1; }
        return 0;
    }
    if (!f) { view_say_front(1); return 0; }
    if (state == APPS_DISPLAY_STOPPED && !f->display_retained) {
        /* Release screens/input first: an ending seat discards release requests. */
        int acted = 0;
        if (display_front == t) { go_home(-1); acted = 1; }
        else if (f->screens && f->release_deadline <= 0) acted = handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
        if (f->screens || f->release_deadline > 0) {
            display_sync_due = 0;
            return acted;
        }
        t->key[0] = t->open_key[0] = 0;
        unlink(DESKTOP_RUNTIME "/wayland-0");
        frame_stop(f, "all applications closed");
        base_close(desktop_watch);
        desktop_watch = -1;
        return 1;
    }
    if (exclusive) desktop_refresh(f, APPS_DISPLAY_ACTIVE, 0);
    else if (front) go_home(-1);
    if (f->frozen || f->screens) return front;
    (void)frame_set_frozen(f, 1);
    reclaim_worker(f, 1);
    return !exclusive || f->frozen;
}

static void task_trim(struct task *t)
{
    while (t->depth > 0 && t->f[t->depth - 1].pid <= 0) t->depth--;
}

static void lock_retry(void)
{
    locked = LOCK_RETRY;
    lock_start_at = base_monotonic_ms() + 500;
    lock_grace_until = -1;
    own_page();
}

static void gone(struct frame *f)
{
    latch_lock_due();
    const int ending_view = f == &view_locker && f->stop_deadline > 0;
    int status = frame_finish(f, FRAME_EXIT, f->status);
    const char *name = f->name;
    if (ending_view) { view_lock_start(); return; } /* may have reconnected while it was stopping */
    if (lock_frame(f)) {
        if (status == 0) unlock();
        else if (locked && f == &view_locker) {
            say("init: the view's lock ended (status %d); starting it again", status);
            view_lock_at = base_monotonic_ms() + 500;
            handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
        } else if (locked) {
            say("init: the lock ended (status %d); starting it again", status);
            lock_retry();
        }
        return;
    }
    if (f == &home) {
        say("init: starting home again");
        home_waits[0] = '\0';
        start(&home, home_argv);
        handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE); /* or our page */
        return;
    }
    struct task *t = task_find(NULL, f, NULL);
    if (!t) return;
    if (f != top(t)) { say("init: %s left the middle of task %s", name, t->key); return; }
    task_trim(t);
    char code[12];
    snprintf(code, sizeof code, "%d", status);
    int returned = t->depth > 0;
    if (!returned) {
        int was_search = !strcmp(t->key, search_argv[0]), restore_at = was_search ? place_find(PLACE_TASK, t) : -1;
        if (search_prev == t) search_prev = NULL;
        unplace(t);
        if (was_search && status == 0 && place_on(restore_at) && search_prev &&
            search_prev->depth > 0 && !(search_prev->f[0].seat || search_prev->f[0].shared_display) &&
            place_find(PLACE_TASK, search_prev) < 0) {
            places[restore_at].task = search_prev;
            focus_place = restore_at;
        }
        if (was_search) search_prev = NULL;
        if (*task_key(t)) answer_home(task_key(t), "ended", code, HOME_WAIT_ONLY);
    }
    lock_when_unheld();
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    if (returned) control_send_fields(top(t)->ctl, (const char *[]){ "returned", name, code, NULL });
    else display_sync_due = 1;
}

#ifndef SWAP_FLAG_DISCARD_ONCE
#define SWAP_FLAG_DISCARD_ONCE 0x20000
#endif

#define STORAGE_TOOL "/usr/local/bin/locachy-storage"

static void run_hooks(const char *dir, const char *label, int max_ms, int trusted,
                      const char *when, const char *asked, const char *operation);

#define JOBS_QUIET_MS 1000
#define AGAIN_MS 1000
#define BATTERY_JOB_WAIT_MS 60000
static double shutdown_by = -1, jobs_quiet_at = -1, asked_at = -1, woke_at = -1;
/* The system jobs' cgroups: open while rooted, a shutdown waits on it and an
 * update scans when a job has ended. */
static int jobs_watch = -1;
#define JOBS_WATCH_MASK (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR)

static struct jobs_snapshot { int count, id, error; char kind[32]; } power_jobs;

static void snapshot_jobs(void)
{
    power_jobs.count = jobs_running_cgroups_at(JOBS_CGROUP, jobs_watch, &power_jobs.id);
    power_jobs.error = errno;
    power_jobs.kind[0] = 0;
    if (power_jobs.id > 0) jobs_read_kind_at(JOBS_DIR, power_jobs.id, power_jobs.kind, sizeof power_jobs.kind);
}

static int jobs_parent_wd = -1;

static int jobs_watch_sync(void)
{
    if (jobs_watch < 0) {
        char parent[sizeof JOBS_CGROUP];
        const struct base_watch_spec spec = { parent, IN_CREATE | IN_MOVED_TO | IN_ONLYDIR };
        if (base_path_parent(JOBS_CGROUP, parent, sizeof parent) < 0 ||
            (jobs_watch = base_inotify_open(&spec, 1, &jobs_parent_wd)) < 0) return -1;
    }
    if (inotify_add_watch(jobs_watch, JOBS_CGROUP, JOBS_WATCH_MASK) >= 0 || errno == ENOENT) return 0;
    int error = errno;
    close(jobs_watch);
    jobs_watch = jobs_parent_wd = -1;
    errno = error;
    return -1;
}

static void jobs_event(const struct inotify_event *e, void *arg)
{
    if (e->wd != jobs_parent_wd) *(int *)arg = 1;
}

static void shutdown_draw(void)
{
    int id = power_jobs.id;
    const char *kind = power_jobs.kind, *hint, *force = NULL;
    char head[160], job[128];
    if (restart_asked) {
        int power = restart_asked == PROMPT_POWER, exclusive = exclusive_seat_front();
        snprintf(head, sizeof head, "%s", power ? "LOCachy: power button pressed." : "LOCachy: restart the computer now?");
        if (id > 0) snprintf(job, sizeof job, power ?
            "System job %d runs%s%s: power off or restart waits for it to end." :
            "System job %d runs%s%s: the restart waits for it to end.", id, *kind ? ": " : "", kind);
        else snprintf(job, sizeof job, "%s", power_jobs.count >= 0 ? "No system job runs." : power ?
            N_("Cannot confirm system jobs have ended; power off or restart waits.") :
            N_("Cannot confirm system jobs have ended; restart waits."));
        hint = power ? (exclusive ? "S: sleep  P: power off  R: restart  H: end session  N or Esc: stay" :
                                    "S: sleep  P: power off  R: restart  N or Esc: stay") :
                       (exclusive ? "Y: restart        H: end session and go home        N or Esc: stay" :
                                    "Y: restart        N or Esc: stay");
    } else {
        const char *going = shutdown_how == RB_POWER_OFF ? "powering off" : "rebooting";
        double left = (shutdown_by - base_monotonic_ms()) / 1e3;
        if (shutdown_by >= 0) snprintf(head, sizeof head, "LOCachy: battery critical: %s once the system job ends, in %.0f s at most.", going, left);
        else snprintf(head, sizeof head, "LOCachy: %s once the system job ends.", going);
        if (id > 0) snprintf(job, sizeof job, "System job %d runs%s%s.", id, *kind ? ": " : "", kind);
        else if (power_jobs.count == 0) snprintf(job, sizeof job, "No system job runs now: %s.", going);
        else snprintf(job, sizeof job, "%s", N_("Cannot confirm system jobs have ended; checking again."));
        hint = "Ending it midway can leave packages, the boot image or firmware half written.";
        force = "To go ahead now anyway: Ctrl+Alt+Del reboots; as root, poweroff --force or reboot --force.";
    }
    const struct page page = { { head, job, hint, force }, -1 };
    view_page(&page);
    draw_page(&page, 1);
}

static int drain_fd = -1, drained;
static unsigned long long drain_epoch;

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
    say(how == RB_POWER_OFF ? "init: power off" : how == RB_KEXEC ? "init: reboot by kexec" : "init: reboot");
    run_hooks(SHUTDOWN_HOOK_DIR, "shutdown", SHUTDOWN_HOOK_MS, 1, NULL, NULL, NULL);
    const int signals[] = { SIGTERM, SIGKILL };
    for (size_t sig = 0; sig < 2; sig++) {
        kill(-1, signals[sig]);
        for (int i = 0; i < 40; i++) {
            pid_t pid;
            while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {}
            if (pid < 0) break;
            usleep(50000);
        }
    }
    if (access("/etc/locachy/volumes.json", R_OK) == 0 && access(STORAGE_TOOL, X_OK) == 0) {
        int st = run(STORAGE_TOOL, (char *const[]){ "locachy-storage", "umount-all", NULL }, 0, NULL, 5000);
        if (st != 0) say("init: locachy-storage umount-all exited with status %d", st);
    }
    if (swap_dev[0]) {
        if (swapoff(swap_dev) < 0) say("init: swapoff %s: %s", swap_dev, strerror(errno));
        else if (swapon(swap_dev, SWAP_FLAG_DISCARD | SWAP_FLAG_DISCARD_ONCE) < 0)
            say("init: swapon %s to discard it: %s", swap_dev, strerror(errno));
        else { swapoff(swap_dev); say("init: %s: its content discarded", swap_dev); }
    }
    if (esp_dev[0] && umount("/efi") < 0) say("init: umount /efi: %s", strerror(errno));
    save_log(0);
    sync();
    if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL) < 0) say("init: cannot make / read-only: %s", strerror(errno));
    reboot(how);
    if (how == RB_KEXEC) {
        say("init: kexec did not start the loaded kernel: %s; restarting through the firmware", strerror(errno));
        reboot(RB_AUTOBOOT);
    }
}

static void shutdown_request(int how, int force, int bound_ms)
{
    const char *what = how == RB_POWER_OFF ? "power off" : "reboot";
    pending_seat_cancel(1);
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
        } else { if (fd >= 0) close(fd); drained = 1; }
    }
    snapshot_jobs();
    if (force || (shutdown_how < 0 && power_jobs.count == 0 && drained)) {
        if (power_jobs.id > 0)
            say("init: %s now, without waiting: system job %d (%s) is cut", what, power_jobs.id,
                power_jobs.kind[0] ? power_jobs.kind : "kind unknown");
        else if (power_jobs.count < 0) say("init: %s forced while system job state is unknown", what);
        shutdown_go(how);
        return;
    }
    if (shutdown_how < 0) {
        if (jobs_watch < 0 && jobs_watch_sync() < 0)
            say("init: cannot watch %s: %s; looking at it once a second", JOBS_CGROUP, strerror(errno));
        shutdown_shown = 0;
        jobs_quiet_at = shutdown_by = -1;
    } else say("init: %s asked for, once no system job runs", what);
    double now = base_monotonic_ms();
    int tighter = bound_ms >= 0 && (shutdown_by < 0 || now + bound_ms < shutdown_by);
    if (how != shutdown_how || tighter) shown_job = -1;
    shutdown_how = how;
    if (tighter) shutdown_by = now + bound_ms;
    shutdown_at = now;
}

static void shutdown_look(void)
{
    int changed = 0;
    if (jobs_watch >= 0 && base_inotify_drain(jobs_watch, 8, jobs_event, &changed) < 0) {
        say(shutdown_how < 0 ? "init: job watch failed: %s" : "init: job watch failed: %s; looking once a second", strerror(errno));
        close(jobs_watch);
        jobs_watch = -1;
    }
    if (shutdown_how < 0) {
        if (jobs_watch_sync() < 0)
            say("init: cannot watch %s: %s; updates are checked on update-scan only", JOBS_CGROUP, strerror(errno));
        snapshot_jobs();
        if (power_jobs.count == 0 && (changed || upd.jobs_running > 0)) upd.scan_due = 1;
        upd.jobs_running = power_jobs.count;
        upd.dirty = 1;
        return;
    }
    if (drain_fd >= 0) {
        char text[64];
        ssize_t dn = recv(drain_fd, text, sizeof text - 1, MSG_DONTWAIT);
        if (dn >= 0 || (errno != EAGAIN && errno != EINTR)) {
            close(drain_fd);
            drain_fd = -1;
            if (dn > 8 && (text[dn] = '\0', strncmp(text, "drained", 7) == 0) && strtoull(text + 8, NULL, 10) == drain_epoch)
                say("init: the system jobs have drained");
            drained = 1;
        }
    }
    snapshot_jobs();
    int n = power_jobs.count, id = power_jobs.id;
    if (!shutdown_shown) { shutdown_shown = 1; handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE); }
    if (n < 0 && jobs_watch >= 0) {
        say("init: cannot watch or check system jobs: %s; looking once a second", strerror(power_jobs.error));
        close(jobs_watch);
        jobs_watch = -1;
    } else if (n < 0 && (shown_job == -1 || jobs_quiet_at >= 0 || (id == 0 && shown_job > 0)))
        say("init: cannot confirm system job state: %s", strerror(power_jobs.error));
    double now = base_monotonic_ms();
    if (n != 0) jobs_quiet_at = -1;
    else if (jobs_quiet_at < 0) jobs_quiet_at = now + JOBS_QUIET_MS;
    int bound_passed = shutdown_by >= 0 && now >= shutdown_by;
    if (n != 0 && bound_passed) {
        if (id > 0)
            say("init: POWER: the critical battery's power off waited %d s; system job %d (%s) still runs and is cut: "
                "it can be left half done", BATTERY_JOB_WAIT_MS / 1000, id,
                power_jobs.kind[0] ? power_jobs.kind : "kind unknown");
        else say("init: POWER: critical battery deadline reached; powering off with unknown job state");
    }
    if (bound_passed || (n == 0 && drained && now >= jobs_quiet_at)) { shutdown_go(shutdown_how); return; }
    int shown = id > 0 ? id : n < 0 ? -2 : 0;
    if (shown != shown_job) {
        shown_job = shown;
        const char *going = shutdown_how == RB_POWER_OFF ? "powering off" : "rebooting";
        if (id > 0) {
            char bound[48] = "";
            if (shutdown_by >= 0) snprintf(bound, sizeof bound, " (critical battery: %.0f s at most)", (shutdown_by - now) / 1e3);
            say("init: %s: waiting for system job %d (%s) to end%s; to go ahead now, cutting it: Ctrl+Alt+Del "
                "(reboot), poweroff --force, reboot --force", going, id,
                power_jobs.kind[0] ? power_jobs.kind : "kind unknown", bound);
        } else if (n == 0)
            say("init: %s: no system job runs; going on in %d ms unless the next one starts", going, JOBS_QUIET_MS);
        if (!arrange_pending) shutdown_draw();
    }
    shutdown_at = n == 0 && (drained || jobs_quiet_at > now) ? jobs_quiet_at : (n < 0 || jobs_watch < 0) ? now + 1000 : -1;
    if (shutdown_by >= 0 && (shutdown_at < 0 || shutdown_by < shutdown_at)) shutdown_at = shutdown_by;
}

static void end_task(struct task *t)
{
    char key[sizeof t->key];
    base_copy_z(key, sizeof key, task_key(t));
    latch_lock_due();
    for (int d = t->depth - 1; d >= 0; d--) if (t->f[d].pid > 0) frame_finish(&t->f[d], FRAME_KILL, 0);
    if (search_prev == t) search_prev = NULL;
    unplace(t);
    t->depth = 0;
    answer_home(key, "ended", "137", HOME_ALWAYS);
    lock_when_unheld();
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
    display_sync_due = 1;
}

enum { PERSON_SLEEP = -1, PERSON_LOCK = -2, PERSON_ASK = -3 };

static void person_asked(int how)
{
    double now = base_monotonic_ms(), last = asked_at;
    asked_at = now;
    if (last >= 0 && now - last < AGAIN_MS) return;
    if (how == PERSON_SLEEP) {
        char why[64];
        if (request_sleep("power button", why, sizeof why) < 0) say("init: power button: cannot sleep: %s", why);
        return;
    }
    if (how == PERSON_LOCK) {
        if (!locked && !frame_holding(focused())) {
            say("init: power button: locking");
            lock_enter(0);
        }
        return;
    }
    if ((how == RB_AUTOBOOT || how == PERSON_ASK) && shutdown_how < 0) {
        if (locked || restart_asked) return;
        int power_prompt = how == PERSON_ASK;
        say(power_prompt ? "init: power button: asking" : "init: Ctrl+Alt+Del: asking whether to restart");
        restart_asked = power_prompt ? PROMPT_POWER : PROMPT_RESTART;
        snapshot_jobs();
        handoff_step(now, HANDOFF_ARRANGE);
        return;
    }
    if (how == PERSON_ASK) return;
    say(how == RB_AUTOBOOT ? "init: Ctrl+Alt+Del" : "init: power button");
    shutdown_request(how, shutdown_how >= 0, -1);
}

static struct base_child audio_key_child;

static int audio_key_entry(void *arg)
{
    if (setenv("XDG_RUNTIME_DIR", "/run/user/0", 1) < 0) return 1;
    (void)base_audio_key(*(const int *)arg, NULL, 0);
    return 0;
}

enum { KEYBOARD_PHYSICAL_POWER = -1 };

/* One of process 1's keys, pressed on a keyboard here or on the viewer's: that
 * one's screen is the view's, an exclusive session has the others. What process 1
 * asks is on both (own_page), and either answers. */
static void key_action_from(int key, int viewer)
{
    if (key == KEYBOARD_PHYSICAL_POWER) {
        /* The press that woke the machine asks for nothing more: the ACPI button
         * driver drops it, others report it once awake (cros_ec_keyb). */
        if (woke_at >= 0 && base_monotonic_ms() - woke_at < AGAIN_MS) return;
        enum { IGNORE = INT_MIN };
        static const struct { const char *name; int action; } actions[] = {
            { "ignore", IGNORE }, { "sleep", PERSON_SLEEP }, { "lock", PERSON_LOCK }, { "ask", PERSON_ASK },
        };
        int action = RB_POWER_OFF;
        for (size_t i = 0; i < sizeof actions / sizeof *actions; i++)
            if (!strcmp(power_button, actions[i].name)) { action = actions[i].action; break; }
        if (action == IGNORE || ((action == PERSON_SLEEP || action == PERSON_LOCK) && (shutdown_how >= 0 || restart_asked))) return;
        person_asked(action);
        return;
    }
    if (viewer && (locked || view.client < 0)) return; /* the view's lock's, or the shared display's (viewer_frame) */
    int exclusive_seat = !viewer && exclusive_seat_front();
    int at = viewer ? VIEW_PLACE : exclusive_seat ? 0 : focus_place;
    const struct task *front = front_on(at);
    int shared = front != NULL && front->f[0].shared_display, held = frame_holding(viewer ? showing(at) : focused());
    int answering = shared && front->f[0].display_ready; /* until then the way home and the lock are ours */
    if (restart_asked) {
        int power = restart_asked == PROMPT_POWER;
        int k = key >= 0 && key <= UCHAR_MAX ? tolower((unsigned char)key) : key;
        if (k == 'h' && exclusive_seat) {
            restart_asked = PROMPT_NONE;
            say(power ? "init: power button: ending exclusive session %s" :
                        "init: Ctrl+Alt+Del: ending exclusive session %s", display_front->key);
            end_task(display_front);
        } else if (k == 'n' || k == 27) {
            restart_asked = PROMPT_NONE;
            say(power ? "init: power button: stay" : "init: restart: no, staying");
            handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
        } else if (k == 'p' && power) {
            say("init: power button: power off");
            shutdown_request(RB_POWER_OFF, 0, -1);
        } else if (k == (power ? 'r' : 'y')) {
            say(power ? "init: power button: restart" : "init: restart: yes");
            shutdown_request(RB_AUTOBOOT, 0, -1);
        } else if (k == 's' && power) {
            restart_asked = PROMPT_NONE;
            say("init: power button: sleep");
            char why[64];
            if (request_sleep("power button", why, sizeof why) < 0) say("init: power button: cannot sleep: %s", why);
            handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
        }
        if (key != 0 && !restart_asked) input_seen();
        return;
    }
    if (!held) {
        if (key == K_HOME && !locked && !answering && !exclusive_seat) home_key(at, viewer);
        else if (key == K_ACT_SEARCH && !locked && !front) {
            struct frame *cur = showing(at);
            if (nplaces > 0 && (!cur || strcmp(cur->name, "search") != 0)) {
                struct task *search = task_find(search_argv[0], NULL, NULL);
                int place = search ? place_find(PLACE_TASK, search) : -1;
                if (place >= 0) focus_on(place);
                else {
                    if (access(search_argv[0], X_OK) != 0) say("init: %s is not installed", search_argv[0]);
                    else {
                        if (view.client >= 0) at = VIEW_PLACE;
                        else if (!place_on(at)) at = 0;
                        struct task *prev = place_on(at) ? places[at].task : NULL;
                        if (do_open(at, search_argv) == 0) {
                            search_prev = (prev && strcmp(prev->key, search_argv[0]) != 0) ? prev : NULL;
                            display_sync_due = 1;
                        }
                    }
                }
            }
        } else if (key == K_ACT_LOCK && !answering) lock_enter(0);
        else if (key == K_ACT_TABLET && !locked && !shared) tablet_apply(TABLET_EV_CMD_TOGGLE, "key_tablet", 1);
        else if (exclusive_seat && !locked && (key == K_BRI_UP || key == K_BRI_DOWN)) (void)base_brightness_key(key, NULL, 0);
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
        } else if (!locked && key == K_DEL && (keys_modifiers() & (KEYS_CTRL | KEYS_ALT | KEYS_SHIFT | KEYS_META)) == (KEYS_CTRL | KEYS_ALT))
            person_asked(RB_AUTOBOOT);
    }
    if (key != 0 && (key != K_ACT_LOCK || held) && !restart_asked) input_seen();
}

static void keyboard_action(int key) { key_action_from(key, 0); }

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
    char update_apply[16], kernel_swap[8];
    char fixed[512];        /* the services with live_restart_NAME="0", comma separated */
};

static const struct setting_key {
    const char *name;
    size_t offset;
    const char *word, *choices, *dflt;
    size_t size;
    int digits, min, max;
    void *live;
} setting_keys[] = {
    { "hibernate_after", offsetof(struct settings_read, hibernate_after), .min = 1, .max = INT_MAX, .live = &hibernate_after },
    { "lid_holdoff", offsetof(struct settings_read, lid_holdoff), .digits = 1, .max = INT_MAX, .live = &lid_holdoff },
    { "battery_critical", offsetof(struct settings_read, battery_critical), .digits = 1, .max = 50, .live = &battery_critical },
    { "login_skip", offsetof(struct settings_read, login_skip), .word = "1", .live = &login_skip },
    { "mem_sleep", offsetof(struct settings_read, mem_sleep), .choices = "deep, s2idle, shallow", .dflt = "", .size = sizeof mem_sleep, .live = mem_sleep },
    { "power_profile", offsetof(struct settings_read, power_profile), .choices = "auto, power, balanced, performance", .dflt = "auto", .size = sizeof power_profile, .live = power_profile },
    { "power_button", offsetof(struct settings_read, power_button), .choices = "sleep, lock, ask, poweroff, ignore", .dflt = "sleep", .size = sizeof power_button, .live = power_button },
    { "boot_session", offsetof(struct settings_read, boot_session), .choices = "home, desktop, gaming", .dflt = "home", .size = sizeof boot_session, .live = boot_session },
    { "zram", offsetof(struct settings_read, zram), .choices = "0, 1", .dflt = "1", .live = &zram_enabled },
    { "tablet_disable_input", offsetof(struct settings_read, tablet_disable_input), .choices = "off, tablet, on", .dflt = "off", .size = sizeof ((struct settings_read *)0)->tablet_disable_input },
    { "tablet_ignore_lid", offsetof(struct settings_read, tablet_ignore_lid), .choices = "0, 1", .dflt = "0", .live = &tablet.ignore_lid },
    { "update_apply", offsetof(struct settings_read, update_apply), .choices = "all, services, off", .dflt = "all", .size = sizeof update_apply, .live = update_apply },
    { "kernel_swap", offsetof(struct settings_read, kernel_swap), .choices = "kexec, reboot", .dflt = "kexec", .size = sizeof kernel_swap, .live = kernel_swap },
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
        if (k->word) *(int *)field = strcmp(value, k->word) == 0;
        else if (!k->choices) { if ((!k->digits || number) && v >= k->min && v <= k->max) *(int *)field = v; }
        else {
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
    } else if (!strcmp(name, "internal_input")) {
        base_copy_z(next->internal_input, sizeof next->internal_input, value);
    } else if (!strncmp(name, "live_restart_", 13)) {
        size_t used = strlen(next->fixed);
        if (strcmp(value, "0") == 0 && used + strlen(name + 13) + 2 < sizeof next->fixed)
            snprintf(next->fixed + used, sizeof next->fixed - used, "%s,", name + 13);
    } else if (!strncmp(name, "service_", 8) && !next->failed) {
        if (strlen(value) >= sizeof services[0].command || strlen(name + 8) >= sizeof services[0].name) {
            say("init: rc.conf: %s is too long; left out", name);
            return;
        }
        for (size_t i = 0; i < next->count; i++) if (!strcmp(next->services[i].name, name + 8)) return;
        struct service *p = next->count >= SIZE_MAX / sizeof *p ? NULL : realloc(next->services, (next->count + 1) * sizeof *p);
        if (!p) { next->failed = 1; return; }
        next->services = p;
        struct service *s = &p[next->count++];
        memset(s, 0, sizeof *s);
        snprintf(s->name, sizeof s->name, "%s", name + 8);
        snprintf(s->command, sizeof s->command, "%s", value);
    }
}

/* SIGTERM to what a service runs; SIGKILL to what is left of it once
 * SERVICE_STOP_MS have passed (reconcile_services). */
static void service_stop(struct service *s, double now)
{
    if (s->tree > 0) kill(-s->tree, SIGTERM);
    if (s->pid > 0) kill(s->pid, SIGTERM);
    s->kill_at = now + SERVICE_STOP_MS;
}

static void reconcile_services(struct settings_read *next, pid_t ended, int status, double now, int start_due)
{
    size_t wanted = next ? next->count : 0, kept = 0;
    for (size_t i = 0; i < nservices; i++) {
        struct service svc = services[i];
        size_t k = 0;
        if (next) {
            while (k < wanted && strcmp(next->services[k].name, svc.name)) k++;
            if (k == wanted && svc.state < SERVICE_RETIRING) {
                say("init: service %s no longer in %s: %s", svc.name, RC_CONF, svc.command);
                service_stop(&svc, now);
            }
            if (k == wanted) svc.state = SERVICE_RETIRING;
            else {
                /* Another command under the same name: the old one ends
                 * first, as when its files are replaced (update_scan_done). */
                if (strcmp(next->services[k].command, svc.command) != 0) {
                    if ((svc.pid > 0 || svc.tree > 0) && svc.state < SERVICE_RETIRING) {
                        say("init: service %s changed in %s: restarting it", svc.name, RC_CONF);
                        service_stop(&svc, now);
                    }
                    snprintf(svc.command, sizeof svc.command, "%s", next->services[k].command);
                    svc.state = SERVICE_RETIRING_WANTED;
                } else if (svc.state == SERVICE_RETIRING) svc.state = SERVICE_RETIRING_WANTED;
                svc.live = next->services[k].live;
            }
        }
        if (ended > 0 && svc.pid == ended) {
            say("init: service %s ended (pid %d, status %d): %s", svc.name, (int)ended,
                WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), svc.command);
            svc.pid = 0;
            if (svc.state != SERVICE_RETIRING) {
                /* What it left behind ends before it starts again, so no
                 * second copy runs beside the old one. */
                if (svc.tree > 0) kill(-svc.tree, SIGTERM);
                svc.restart_at = now + 5000;
                if (!svc.kill_at) svc.kill_at = now + SERVICE_STOP_MS;
            }
            if (svc.state == SERVICE_RUNNING) svc.state = SERVICE_SCHEDULED;
        }
        if (!svc.pid && svc.tree > 0 && kill(-svc.tree, 0) < 0 && errno == ESRCH) svc.tree = 0;
        if (!svc.tree) svc.kill_at = 0;
        /* Its tree's processes are reaped here as they end (they are process
         * 1's children by then): no polling. Only one that outlives SIGTERM
         * by the stop deadline is killed, once. */
        if (start_due && !svc.pid && svc.tree > 0 && svc.kill_at && now >= svc.kill_at) {
            say("init: service processes outlived SIGTERM by %d s; killing them: %s", SERVICE_STOP_MS / 1000, svc.command);
            kill(-svc.tree, SIGKILL);
            svc.kill_at = 0;
        }
        if (!svc.pid && !svc.tree) {
            char cgroup[96];
            snprintf(cgroup, sizeof cgroup, CGROUP "/svc-%s", svc.name);
            if (svc.state == SERVICE_RETIRING) { rmdir(cgroup); continue; }
            if (svc.state == SERVICE_RETIRING_WANTED) svc.state = SERVICE_SCHEDULED;
            if (start_due && svc.state == SERVICE_SCHEDULED && now >= svc.restart_at) {
                char *const argv[] = { "sh", "-c", svc.command, NULL };
                const struct base_fd_map map[] = { { BASE_FD_NULL, STDIN_FILENO } };
                pid_t pid = run_in_cgroup(cgroup, "/bin/sh", argv, map, 1, NULL, NULL);
                if (pid > 0) {
                    svc.pid = svc.tree = pid;
                    svc.state = SERVICE_RUNNING;
                    say("init: service %s started (pid %d): %s", svc.name, (int)pid, svc.command);
                } else {
                    say("init: service %s: fork: %s", svc.name, strerror(errno));
                    svc.restart_at = now + 5000;
                }
            }
        }
        if (next) next->services[k < wanted ? k : next->count++] = svc;
        else services[kept++] = svc;
    }
    if (next) { free(services); services = next->services; kept = next->count; }
    nservices = kept;
    if (!kept) { free(services); services = NULL; }
}

static void lock_grace_clamp(void)
{
    if (lock_grace_until < 0) return;
    if (lock_grace <= 0) lock_grace_until = -1;
    else {
        double cap = base_monotonic_ms() + lock_grace * 1e3;
        if (lock_grace_until > cap) lock_grace_until = cap;
    }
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
    if (idle_read < 0) say("init: cannot read idle policy: %s; using default timers without password-free grace", strerror(errno));
    auto_lock = idle.auto_lock;
    lock_after = idle.lock_minutes * 60;
    lock_grace = idle_read < 0 ? 0 : idle.grace_seconds;
    lock_grace_clamp();
    int seconds = idle.auto_blank ? idle.blank_minutes * 60 : 0;
    if (blank_after != seconds) { blank_after = seconds; idle_wake(IDLE_RESET); }
    if (!auto_lock || lock_after <= 0) lock_due = 0;
    struct settings_read next = { .hibernate_after = hibernate_after, .lid_holdoff = 30, .battery_critical = 5,
                                  .zram = 1, .power_profile = "auto", .power_button = "sleep",
                                  .boot_session = "home", .tablet_disable_input = "off",
                                  .update_apply = "all", .kernel_swap = "kexec" };
    int read = rc_read(setting, &next);
    if (read < 0 || next.failed) {
        say("init: cannot %s %s; services unchanged", read < 0 ? "read" : "allocate services for", RC_CONF);
        free(next.services);
        return;
    }
    /* A command runs once: keep its existing service, else the first key. */
    size_t unique = 0;
    for (size_t i = 0; i < next.count; i++) {
        const struct service *s = &next.services[i];
        size_t k = 0;
        while (k < unique && strcmp(next.services[k].command, s->command) != 0) k++;
        int known = 0;
        for (size_t j = 0; k < unique && j < nservices && !known; j++) known = !strcmp(services[j].name, s->name);
        if (k == unique) next.services[unique++] = *s;
        else if (known) next.services[k] = *s;
    }
    next.count = unique;
    for (size_t i = 0; i < next.count; i++) next.services[i].live = !token_in_list(next.fixed, next.services[i].name);
    if (nservices) {
        struct service *p = nservices > SIZE_MAX / sizeof *p - next.count ? NULL :
                            realloc(next.services, (next.count + nservices) * sizeof *p);
        if (!p) { say("init: cannot reserve retirement records; services unchanged"); free(next.services); return; }
        next.services = p;
    }
    reconcile_services(&next, 0, 0, base_monotonic_ms(), 0);
    for (const struct setting_key *k = setting_keys; k < setting_keys + sizeof setting_keys / sizeof *k; k++)
        if (k->live) memcpy(k->live, (const char *)&next + k->offset, k->size ? k->size : sizeof(int));
    tablet.input_policy = !strcmp(next.tablet_disable_input, "tablet") ? TABLET_INPUT_TABLET :
                          !strcmp(next.tablet_disable_input, "on") ? TABLET_INPUT_ON : TABLET_INPUT_OFF;
    input_match_parse(next.internal_input, &internal_inputs);
    keys_reload();
    say("init: settings: hibernate_after %d s, lid_holdoff %d s, battery_critical %d %%, mem_sleep %s, "
        "power_profile %s, power_button %s, boot_session %s, zram %d, login_skip %d, auto_lock %d, lock_after %d s, "
        "lock_grace %d s, display-off after %d s, tablet_disable_input %s, tablet_ignore_lid %d, internal_input %d, "
        "update_apply %s, kernel_swap %s, %zu services",
        hibernate_after, lid_holdoff, battery_critical, mem_sleep[0] ? mem_sleep : "(the kernel's)",
        power_profile, power_button, boot_session, zram_enabled, login_skip, auto_lock, lock_after, lock_grace, blank_after,
        next.tablet_disable_input, tablet.ignore_lid, internal_inputs.count, update_apply, kernel_swap, nservices);
}

static void reap(void)
{
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (upd.child_kind != UPDATE_CHILD_NONE && pid == upd.child.pid) {
            upd.child.reaped = 1;
            upd.child.status = status;
            continue;
        }
        if (pid == audio_key_child.pid) {
            audio_key_child.reaped = 1;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                say("init: audio key helper failed (status %d)", WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
            base_child_close(&audio_key_child);
            audio_key_child.pid = 0;
            continue;
        }
        if (apps_reap(pid, status)) { display_sync_due = 1; continue; }
        int at = 0;
        for (struct frame *f; (f = frame_next(&at));) {
            if (f->reclaim_pid == pid) f->reclaim_pid = 0;
            if (f->pid == pid) {
                f->reaped = 1;
                f->status = status;
                if (f != &home && f != &locker) frame_kill(f);
            }
        }
        reconcile_services(NULL, pid, status, base_monotonic_ms(), 0);
    }
}

static void desktop_open(int releasing, int from_boot)
{
    struct task *t = shared_display_task(DISPLAY_LIVE);
    const struct frame *df = t ? &t->f[0] : NULL;
    int home_available = home.screens || (from_boot && arrange_pending);
    int denied = releasing || locked || shutdown_how >= 0 || restart_asked || !home_available ||
                 link_in_the_way() || (df && (t->depth != 1 || df->reaped || df->display_bar_lost));
    if (!denied && !t && shared_display_task(DISPLAY_STOPPING)) {
        if (do_open(-1, desktop_argv) == 0 && pending_seat_argc > 0) {
            pending_seat_flags |= PENDING_SEAT_RETAIN | (from_boot ? PENDING_SEAT_BOOT : 0);
            if (!from_boot) home_wait(desktop_argv);
            return;
        }
        denied = 1;
    }
    if (!denied && desktop_watch < 0 && (desktop_watch = apps_display_watch_open()) < 0) {
        say("init: cannot watch application cgroups for the shared desktop: %s", strerror(errno));
        denied = 1;
    }
    if (denied) {
        if (from_boot) say("init: boot_session=desktop skipped: the shared desktop cannot take the screen");
        else {
            char key[128];
            join(desktop_argv, key, sizeof key);
            answer_home(key, "ended", "-1", HOME_UNTRACKED);
        }
    } else if (do_open(-1, desktop_argv) < 0) {
        if (!t) { close(desktop_watch); desktop_watch = -1; }
    } else if (display_front) {
        struct frame *f = &display_front->f[0];
        f->stay_on_display = 0;
        f->display_retained = 1;
        if (!from_boot) home_wait(desktop_argv);
        desktop_refresh(f, apps_display_state(), 1);
    }
}

static void boot_session_start(void)
{
    if (!rooted || boot_session_done || locked || home.pid <= 0) return;
    boot_session_done = 1;
    if (!strcmp(boot_session, "desktop")) { desktop_open(0, 1); return; }
    if (strcmp(boot_session, "gaming") != 0) return;
    char command[CONF_LINE_MAX], *argv[15], *save = NULL;
    size_t argc = 0;
    if (rc_get("program_gaming", command, sizeof command)) {
        for (char *w = strtok_r(command, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
            if (argc == sizeof argv / sizeof *argv - 1) { argc = 0; break; }
            argv[argc++] = w;
        }
    }
    argv[argc] = NULL;
    if (argc < 2 || access(argv[0], X_OK) != 0 || access(argv[1], X_OK) != 0)
        say("init: boot_session=gaming skipped: program_gaming is not installed");
    else if (strcmp(argv[0], desktop_argv[0]) != 0 || strcmp(argv[1], desktop_argv[1]) == 0)
        say("init: boot_session=gaming skipped: program_gaming must run an exclusive seat");
    else if (do_open(-1, argv) == 0 && exclusive_seat_front()) {
        base_copy_z(display_front->open_key, sizeof display_front->open_key, display_front->key);
        base_copy_z(display_front->key, sizeof display_front->key, "gaming");
    }
}

static int call_target_allowed(const char *path)
{
    if (!path || path[0] != '/' || strstr(path, "..")) return 0;
    if (!strncmp(path, "/usr/local/bin/", 15) && strchr(path + 15, '/') == NULL) return 1;
    if (!strncmp(path, "/usr/local/lib/locachy/", 23) && strchr(path + 23, '/') == NULL) return 1;
    const char *base = strrchr(path, '/');
    const struct base_native_program *p = base ? base_native_find(base + 1) : NULL;
    return p && p->binary && strcmp(p->binary, path) == 0;
}

static int dispatch(struct frame *f, struct frame_packet *packet, enum dispatch_phase phase)
{
    enum { HOME = 1, SEAT = 2, SCREENS = 4, FRONT = 8, LOCKER = 16, SEARCH = 32, LINK = 64, SHARED = 128, SETTINGS = 256 };
    enum { BOTH = DISPATCH_NORMAL | DISPATCH_RELEASE, ANY = 15 };
    enum { NO_FDS = 1, EXACT = 2, NO_TRAILING_NUL = 4, RELEASE_HOME = 8 };
    enum { RELEASED, DESKTOP_OPEN, DESKTOP_CLOSE, CALL, OPEN, OPEN_ON, KILL, TASKS, APPS, APP, WINDOW,
           POINTER, LEAVE, PRESS, TAKE_FAILED, MASTER, READY, WAIT_LOST, LOCKS, GO_HOME, LOCK, IDLE_LOCK, BLANK, INPUT_ACTIVITY,
           UNBLANK, POWER_LOST, LOCKED, SWITCH, HOLD, RELOAD, RELOADED, CAPS, TABLET, AWAKE, SLEEP, REBOOT, POWEROFF };
    static const struct { const char *verb; unsigned char min, max; unsigned short role; unsigned char phase, flags; } route[] = {
        [RELEASED] = { "released", 1, 1, 0, DISPATCH_RELEASE, NO_FDS | EXACT },         [DESKTOP_OPEN] = { "desktop-open", 1, 1, HOME, BOTH, NO_FDS | EXACT | RELEASE_HOME },
        [DESKTOP_CLOSE] = { "desktop-close", 2, 2, SHARED, DISPATCH_NORMAL, NO_FDS | NO_TRAILING_NUL }, [CALL] = { "call", 2, ANY, 0, DISPATCH_NORMAL, 0 },
        [OPEN] = { "open", 2, ANY, HOME, DISPATCH_NORMAL, 0 },             [OPEN_ON] = { "open-on", 3, ANY, HOME, DISPATCH_NORMAL, 0 },
        [KILL] = { "kill", 2, ANY, HOME, DISPATCH_NORMAL, 0 },             [TASKS] = { "tasks?", 1, ANY, HOME, BOTH, RELEASE_HOME },
        [APPS] = { "apps?", 1, ANY, HOME, BOTH, RELEASE_HOME },                       [APP] = { "app", 3, 4, HOME | SHARED | SEARCH | SETTINGS, DISPATCH_NORMAL, 0 },
        [WINDOW] = { "window", 2, 3, HOME | SHARED, DISPATCH_NORMAL, 0 },  [POINTER] = { "pointer?", 1, ANY, SCREENS, DISPATCH_NORMAL, 0 },
        [LEAVE] = { "pointer-leave", 3, 3, 0, DISPATCH_NORMAL, 0 },        [PRESS] = { "pointer-press", 1, ANY, 0, DISPATCH_NORMAL, 0 },
        [TAKE_FAILED] = { "take-failed", 1, 1, SCREENS, DISPATCH_NORMAL, NO_FDS | EXACT },
        [MASTER] = { "master", 1, ANY, SEAT, DISPATCH_NORMAL, 0 },         [READY] = { "display-ready", 1, 1, SHARED, BOTH, NO_FDS | EXACT },
        [WAIT_LOST] = { "desktop-wait-lost", 1, 1, SHARED, BOTH, NO_FDS | EXACT },      [LOCKS] = { "locks", 2, 2, SHARED, BOTH, 0 },
        [GO_HOME] = { "home", 1, ANY, SCREENS, DISPATCH_NORMAL, 0 },       [LOCK] = { "lock", 1, ANY, SCREENS | SHARED, DISPATCH_NORMAL, 0 },
        [IDLE_LOCK] = { "idle-lock", 1, 1, FRONT, DISPATCH_NORMAL, 0 },    [BLANK] = { "idle-blanked", 1, 1, FRONT, DISPATCH_NORMAL, 0 },
        [INPUT_ACTIVITY] = { "input-activity", 1, 1, SHARED, DISPATCH_NORMAL, NO_FDS | EXACT },
        [UNBLANK] = { "idle-unblanked", 1, 1, SHARED, DISPATCH_NORMAL, 0 }, [POWER_LOST] = { "idle-power-lost", 1, 1, FRONT, DISPATCH_NORMAL, 0 },
        [LOCKED] = { "locked", 1, ANY, LOCKER, DISPATCH_NORMAL, 0 },       [SWITCH] = { "switch", 2, 2, SCREENS, DISPATCH_NORMAL, 0 },
        [HOLD] = { "hold", 2, 2, LINK, DISPATCH_NORMAL, 0 },               [CAPS] = { "caps", 2, 2, LINK, DISPATCH_NORMAL, 0 },
        [RELOAD] = { "reload", 1, 1, LINK, BOTH, NO_FDS | EXACT },         [RELOADED] = { "reloaded", 1, 1, LINK, BOTH, NO_FDS | EXACT },
        [TABLET] = { "tablet", 2, 2, SCREENS | SHARED, DISPATCH_NORMAL, NO_FDS | NO_TRAILING_NUL },
        [AWAKE] = { "keep-awake", 2, 2, SCREENS | SHARED, DISPATCH_NORMAL, NO_FDS | NO_TRAILING_NUL },
        [SLEEP] = { "sleep", 1, 1, HOME | SEAT, DISPATCH_NORMAL, NO_FDS | EXACT },
        [REBOOT] = { "reboot", 1, ANY, 0, DISPATCH_NORMAL, 0 },            [POWEROFF] = { "poweroff", 1, ANY, 0, DISPATCH_NORMAL, 0 },
    };
    char *fields[16];
    int len = packet->len, nfds = packet->nfds, n = control_fields(packet->text, len, fields, ANY);
    if (!n) return 0;
    fields[n] = NULL;
    size_t verb = 0;
    while (verb < sizeof route / sizeof *route && strcmp(fields[0], route[verb].verb) != 0) verb++;
    if (verb == sizeof route / sizeof *route || !(route[verb].phase & phase)) return 0;
    int lock_denied = locked && phase == DISPATCH_NORMAL && f != &locker &&
        (verb == CALL || verb == APP || verb == WINDOW || verb == OPEN || (verb == OPEN_ON && n >= 3) ||
         verb == REBOOT || verb == POWEROFF);
    if (!lock_denied && (n < route[verb].min || n > route[verb].max)) return 0;
    int roles = (f == &home ? HOME : 0) | (lock_frame(f) ? LOCKER : 0) |
                ((f->seat || f->shared_display) && f->stop_deadline <= 0 ? SEAT : 0) |
                (f->shared_display && f->stop_deadline <= 0 ? SHARED : 0) | (f->screens || f == showing(VIEW_PLACE) ? SCREENS : 0) |
                (f->shared_display && f->screens && f == top(display_front) ? FRONT : 0) |
                (!strcmp(f->name, "search") ? SEARCH : 0) |
                (!strcmp(f->name, "settings") || !strncmp(f->name, "settings ", 9) ? SETTINGS : 0) |
                (link_program(f) && f->stop_deadline <= 0 ? LINK : 0);
    if (!lock_denied && route[verb].role && !(roles & route[verb].role)) return 0;
    unsigned flags = route[verb].flags;
    if (((flags & NO_FDS) && nfds) || ((flags & EXACT) && (size_t)len != strlen(route[verb].verb)) ||
        ((flags & NO_TRAILING_NUL) && packet->text[len - 1] == '\0')) return 0;
    if (phase == DISPATCH_RELEASE && ((nfds && (roles & SEAT)) ||
        ((flags & RELEASE_HOME) && ((roles & SEAT) || n != 1)))) return 0;

    switch (verb) {
    case RELEASED: return 1;
    case DESKTOP_OPEN: desktop_open(phase == DISPATCH_RELEASE, 0); break;
    case OPEN:
    case OPEN_ON: {
        int on = verb == OPEN_ON;
        char *const *argv = fields + 1 + on;
        if (lock_denied) {
            char key[128];
            join(argv, key, sizeof key);
            answer_home(key, "ended", "-1", HOME_UNTRACKED);
        } else if (do_open(on ? place_find(PLACE_NAME, fields[1]) : -1, argv) == 0) home_wait(argv);
        break;
    }
    case DESKTOP_CLOSE: {
        if (!f->desktop_wait || !f->display_retained || !f->display_ready ||
            f->reaped || f->pid <= 0 || !f->screens || locked || !display_front || f != &display_front->f[0] || f != focused())
            break;
        char expected[21];
        snprintf(expected, sizeof expected, "%" PRIu64, f->desktop_wait);
        if (strcmp(fields[1], expected) != 0) break;
        int changed = desktop_watch_drain();
        if (changed < 0) break;
        apps_tick();
        int state = apps_display_state();
        if (changed || state != APPS_DISPLAY_STOPPED) desktop_refresh(f, state, changed);
        else {
            if (!display_holds) say("init: closing empty shared desktop");
            desktop_forget(f, 0);
            go_home(-1);
        }
        break;
    }
    case CALL: {
        struct task *t = lock_denied ? NULL : task_find(NULL, f, NULL);
        if (!t || f->stop_deadline > 0 || f != top(t) || t->depth == MAX_DEPTH ||
            !call_target_allowed(fields[1]) || start(&t->f[t->depth], fields + 1) < 0)
            control_send_fields(f->ctl, (const char *[]){ "returned", n > 1 ? fields[1] : "", "-1", NULL });
        else { t->depth++; handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE); }
        break;
    }
    case KILL: {
        char key[128];
        join(fields + 1, key, sizeof key);
        struct task *t = task_find(key, NULL, NULL);
        if (t) { say("init: killing task %s", t->key); end_task(t); }
        else answer_home(key, "ended", "0", HOME_UNTRACKED);
        break;
    }
    case TASKS: {
        char lines[MAX_TASKS][256];
        const char *tfields[MAX_TASKS + 2] = { "tasks" };
        int tn = 1;
        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *t = &tasks[i];
            if (t->depth == 0 || t->f[0].stop_deadline > 0) continue;
            size_t tlen = (size_t)snprintf(lines[i], sizeof lines[i], "%s:", task_key(t));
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
    case APPS: {
        char msg[CONTROL_MAX] = "apps";
        apps_list(msg + sizeof "apps", CONTROL_MAX - 8);
        control_send(f->ctl, msg, sizeof "apps" + strlen(msg + sizeof "apps"), NULL, 0);
        break;
    }
    case APP:
    case WINDOW: {
        int window = verb == WINDOW, name_field = window ? 1 : 2;
        const char *action = n > 1 ? fields[1] : "", *name = n > name_field ? fields[name_field] : "";
        int tor = !window && !strcmp(action, "open-own-tor");
        int is_open = !window && (tor || !strcmp(action, "open"));
        int is_stop = !window && !strcmp(action, "stop"), is_start = !window && !strcmp(action, "start");
        int allowed = (roles & HOME) ? (n == 3 || is_open) :
                      n == 3 && (is_open || ((roles & (SHARED | SETTINGS)) && is_stop) ||
                                 ((roles & SETTINGS) && !(roles & SHARED) && is_start));
        const char *reply[] = { window ? "window-result" : "app-result", "error", name, NULL, NULL };
        const struct base_native_program *direct = window ? base_native_find(name) : NULL;
        if (lock_denied) reply[3] = "the screen is locked";
        else if (!window && !allowed) reply[3] = "action not permitted";
        else if (direct && (direct->flags & BASE_NATIVE_DIRECT_ONLY) && (!(roles & HOME) || (direct->flags & BASE_NATIVE_SEAT)))
            reply[3] = "no such window program";
        if (reply[3]) { control_send_fields(f->ctl, reply); break; }
        int front = window || is_open || !strcmp(action, "show");
        if (front || is_stop || is_start || !strcmp(action, "start-own-tor") || !strcmp(action, "resume")) {
            struct task *t = shared_display_task(DISPLAY_LIVE);
            if (t && t->f[0].frozen) frame_set_frozen(&t->f[0], 0);
        }
        char why[192];
        int result = window ? apps_window_open(name, n == 3 ? fields[2] : "", why, sizeof why) :
                     apps_request(n == 4 && tor ? "open-own-tor" : action, name, n == 4 ? fields[3] : NULL, why, sizeof why);
        if (window) say("init: window %s: %s", name, why);
        else if (f->shared_display) say("init: app %s %s: %s", action, name, why);
        reply[1] = result == 0 ? "ok" : "error";
        reply[3] = why;
        int raise = result == 0 && front && ((roles & (HOME | SETTINGS)) || (!window && (roles & SEARCH)));
        if (raise && !window) {
            if (roles & SEARCH) {
                search_prev = NULL;
                struct task *search = task_find(search_argv[0], NULL, NULL);
                if (search) unplace(search);
            }
            control_send_fields(f->ctl, reply);
        }
        if (raise && do_open(-1, desktop_argv) == 0) {
            if (display_front && display_front->f[0].shared_display) display_front->f[0].stay_on_display = 1;
            else if (pending_seat_argc > 0) pending_seat_flags |= PENDING_SEAT_STAY;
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
        if (!(f->seat || f->shared_display)) { f->pointer_wanted = 1; pointer_place(); }
        break;
    case LEAVE: if (f->pointer_kinds & POINTER_MOVING) pointer_crossed(f, atoi(fields[1]), atoi(fields[2])); break;
    case PRESS: pressed(f, n > 1 ? place_find(PLACE_NAME, fields[1]) : -1); break;
    case TAKE_FAILED: reclaim(f); own_page(); screen_failed(f, "use"); break;
    case MASTER:
        if (f->screens & ~VIEW_BIT) {
            const char *reply = screen_drop_master(f->lessee) == 0 ? "mastered" : "master-error";
            f->lessee = 0;
            control_send(f->ctl, reply, strlen(reply), NULL, 0);
        }
        break;
    case READY:
        if (f->display_ready && phase == DISPATCH_NORMAL) break;
        f->display_ready = 1;
        if (f->shared_display) { int num = read_x11_display(); if (num >= 0) f->x11_display = num + 1; }
        apps_display_ready();
        if (phase == DISPATCH_RELEASE) break;
        display_sync_due = 1;
        if (!f->screens || f->display_retained || f->stay_on_display) {
            if (f->screens) f->stay_on_display = 0;
            apps_tick();
            if (f->display_retained) desktop_refresh(f, apps_display_state(), 0);
        } else go_home(-1);
        break;
    case WAIT_LOST: desktop_forget(f, 1); break;
    case LOCKS: if (f->nkbd > 0) keys_set_locks(atoi(fields[1])); break;
    case GO_HOME:
        if (locked || frame_holding(f) || (f->shared_display && f != top(display_front))) break;
        go_home(place_find(PLACE_FRAME, f));
        break;
    case LOCK: lock_enter(0); break;
    case INPUT_ACTIVITY: if (f->screens == VIEW_BIT && !locked) input_seen(); break;
    case IDLE_LOCK:
        /* A session played there with a controller is no input to the compositor. */
        if (!locked && auto_lock && lock_after > 0 && !keep_awake && !held_in_front(1) && !apps_window_runs(BASE_NATIVE_SEAT)) {
            lock_enter(activity_step(ACTIVITY_DISCARD, 0) ? 0 : LOCK_GRACE);
            if (locked && lock_grace_until >= 0) activity_step(ACTIVITY_ARM, 0);
        }
        break;
    case BLANK:
        activity_step(ACTIVITY_DISCARD, 0);
        blank_state |= BLANK_SHARED;
        if (blank_after <= 0 || keep_awake) idle_wake(IDLE_WAKE);
        break;
    case UNBLANK: blank_state &= ~BLANK_SHARED; break;
    case POWER_LOST:
        if (!locked) { blank_state &= ~BLANK_SHARED; blank_active_at = base_monotonic_ms(); go_home(focus_place); }
        break;
    case LOCKED:
        if (f == &view_locker) { view.session = 0; view_say_front(1); break; }
        if (locked != LOCK_STARTING) break;
        locked = LOCK_RENDERED;
        if ((blank_state & BLANK_LOCK_DARK) && blank_after > 0) idle_blank_enter();
        break;
    case SWITCH:
        if (!locked && !frame_holding(f) && (view.client >= 0 || !frame_holding(focused())))
            do_switch(display_front && view.client < 0 ? focus_place : place_find(PLACE_FRAME, f),
                      !strcmp(fields[1], "next") ? 1 : !strcmp(fields[1], "prev") ? -1 : 0);
        break;
    case HOLD: {
        int hold = atoi(fields[1]), link = hold == BASE_HOLD_LINK;
        if (hold < BASE_HOLD_NONE || hold > BASE_HOLD_BACKGROUND) break;
        if (!link) latch_lock_due();
        f->holding = hold;
        if (!link) f->caps_owned = 0;
        if (f->screens && link) idle_wake(IDLE_WAKE);
        update_caps_owner();
        if (view.extend) arrange_pending |= HANDOFF_ARRANGE; /* front_on */
        if (!link) lock_when_unheld();
        break;
    }
    case RELOAD:
        /* Reload also acknowledges a racing release without replacing the frame or disturbing the lock. */
        reclaim(f);
        f->holding = BASE_HOLD_BACKGROUND;
        f->caps_owned = 0;
        update_caps_owner();
        if (!locked || phase == DISPATCH_RELEASE) arrange_pending |= HANDOFF_ARRANGE;
        return 1;
    case RELOADED:
        upd.scan_due = upd.dirty = 1;
        break;
    case CAPS:
        if (!strcmp(fields[1], "off")) f->caps_owned = 0;
        else if (!strcmp(fields[1], "0") || !strcmp(fields[1], "1")) { f->caps_owned = 1; keys_set_caps(fields[1][0] == '1'); }
        else break;
        update_caps_owner();
        break;
    case TABLET:
    case AWAKE:
        if (!locked) {
            int event = !strcmp(fields[1], "on") ? TABLET_EV_CMD_ON : !strcmp(fields[1], "off") ? TABLET_EV_CMD_OFF :
                        !strcmp(fields[1], "toggle") ? TABLET_EV_CMD_TOGGLE : -1;
            if (event < 0) break;
            if (verb == TABLET) tablet_apply(event, f->name, 1);
            else keep_awake_set(event == TABLET_EV_CMD_TOGGLE ? !keep_awake : event == TABLET_EV_CMD_ON, f->name);
        }
        break;
    case SLEEP:
        if (!locked) {
            char why[64];
            if (request_sleep(f->name, why, sizeof why) < 0) say("init: %s: cannot sleep: %s", f->name, why);
        }
        break;
    case REBOOT: case POWEROFF:
        if (!lock_denied) shutdown_request(verb == REBOOT ? RB_AUTOBOOT : RB_POWER_OFF, 0, -1);
        break;
    }
    return 0;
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
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
    ioctl(fd, EVIOCGBIT(EV_SW, sizeof sw), sw);
    int power = base_input_bit(keys, KEY_POWER) && !base_input_bit(keys, KEY_A);
    int home_key = 0;
    for (int code = KEY_MUTE; code <= KEY_MAX && !home_key; code++)
        home_key = base_input_bit(keys, code) && keys_action_for(-1, code, 0) == K_HOME;
    int lid = base_input_bit(sw, SW_LID);
    int tablet_sw = base_input_bit(sw, SW_TABLET_MODE);
    if (!(power || home_key || lid || tablet_sw)) { close(fd); return 0; }
    s->fds[s->n++] = fd;
    if (tablet_sw && ntablet_sw < (int)(sizeof tablet_sw_fds / sizeof *tablet_sw_fds))
        tablet_sw_fds[ntablet_sw++] = fd;
    return s->n == s->max;
}

static int system_inputs(int *fds, int max)
{
    struct system_input_scan s = { .fds = fds, .max = max };
    ntablet_sw = 0;
    if (max > 0 && base_input_event_each(system_input_visit, &s) < 0)
        say("init: scan system inputs: %s", strerror(errno));
    return s.n;
}

static int switch_active(const int *fds, int n, unsigned code)
{
    for (int i = 0; i < n; i++) {
        unsigned long sw[SW_MAX / (8 * sizeof(long)) + 1] = { 0 };
        if (ioctl(fds[i], EVIOCGSW(sizeof sw), sw) >= 0 && base_input_bit(sw, code)) return 1;
    }
    return 0;
}

enum tablet_probe { TABLET_PROBE_BOOT, TABLET_PROBE_RELOAD, TABLET_PROBE_HOTPLUG };

static void tablet_probe_hardware(enum tablet_probe probe)
{
    int had_switch = tablet.has_switch;
    tablet.has_switch = ntablet_sw > 0;
    tablet.has_accel = base_dir_any_attr(IIO_DEVICES_DIR, "in_accel_x_raw");
    int hotplug = probe == TABLET_PROBE_HOTPLUG && !had_switch && tablet.has_switch;
    int sample_switch = hotplug || (probe == TABLET_PROBE_BOOT && tablet.has_switch);
    enum tablet_event event = !sample_switch ? TABLET_EV_RECOMPUTE :
        switch_active(tablet_sw_fds, ntablet_sw, SW_TABLET_MODE) ? TABLET_EV_SWITCH_ON : TABLET_EV_SWITCH_OFF;
    tablet_apply(event, hotplug ? "SW_TABLET_MODE hotplug" : sample_switch ? "SW_TABLET_MODE" :
                 probe == TABLET_PROBE_RELOAD ? "SIGHUP" : NULL, hotplug);
}

/* What the kernel and udev say of devices, lost events included: the outputs to compare, the keyboards and
 * pointers that came or went, our own switches. Returns modules_event's. */
static int device_events(void)
{
    int events = modules_event(), input_ev = modules_input_changed(), lid_again = 0;
    if (events & MODULES_DISPLAY) display_changed(modules_display_event(), 1);
    if ((input_ev || (events & MODULES_DISPLAY)) && input_refresh() && !locked) input_seen();
    if (input_ev || (system_lost && (events & MODULES_DISPLAY))) {
        for (int i = 0; i < npfd; i++) close(pfd[i]);
        npfd = system_inputs(pfd, 8);
        system_lost = npfd < npfd_boot;
        lid_again = 1;
        tablet_probe_hardware(TABLET_PROBE_HOTPLUG);
    }
    if ((lid_again || (events & MODULES_DISPLAY)) && switch_active(pfd, npfd, SW_LID)) lid_changed(0);
    return events;
}

static void lid_wake(int on)
{
    DIR *d = opendir("/sys/bus/acpi/devices");
    char path[320];
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (strncmp(e->d_name, "PNP0C0D:", 8) == 0) {
            snprintf(path, sizeof path, "/sys/bus/acpi/devices/%s/physical_node/power/wakeup", e->d_name);
            base_write_file(AT_FDCWD, path, on ? "enabled" : "disabled");
        }
    }
    if (d) closedir(d);
}

/* Another screen is connected; a view is one. */
static int docked(void)
{
    DIR *d = view.client >= 0 ? NULL : opendir("/sys/class/drm");
    int found = view.client >= 0;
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
            if (base_write_file(AT_FDCWD, path, value) == 0) {
                say("init: %s: trip point %lld -> %lld (battery_critical %d %%)", name, alarm, want,
                    battery_critical);
            } else {
                say("init: %s: cannot set the trip point: %s", name, strerror(errno));
                s->b->no_trip = 1;
            }
        }
    }
}

static int batteries_read(struct batteries *out, int set_trip)
{
    struct batteries local, *b = out ? out : &local;
    *b = (struct batteries){ .seconds = -1, .energy_uwh = -1 };
    if (!out && battery_critical <= 0) return 0;
    struct battery_scan s = { .b = b, .set_trip = set_trip, .complete = 1 };
    struct power_supply_snapshot snap;
    if (power_supply_snapshot(POWER_SUPPLY_CLASS, POWER_SCAN_PACKS | POWER_SCAN_RAW | POWER_SCAN_ALARM,
                              &snap, battery_observe_pack, &s) < 0)
        return 0;
    b->count = snap.batteries;
    b->ac = snap.ac.system;
    b->discharging = s.discharging && !snap.charging && !snap.full;
    if (b->count > 0) b->percent = s.complete ? 100 * s.now / s.full : s.percents / b->count;
    if (s.complete && s.unit == 1) b->energy_uwh = s.now;
    if (s.complete && s.full > 0 && s.rate > 0)
        b->seconds = 3600 * (s.now - s.full * battery_critical / 100) / s.rate;
    return battery_critical > 0 && b->count > 0 && b->discharging && b->percent <= battery_critical;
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
 * A CPU has one knob of ours: its driver's energy preference or, without one,
 * the governor (a kernel's default may be "performance", full clock always).
 * "powersave" only where no governor that follows the load is offered: with
 * intel_pstate or amd_pstate, whose own powersave does; the generic one is the
 * lowest clock always.
 * Every write is best-effort: missing or read-only sysfs knobs are ignored. */
#ifndef CPU_SYSFS
#define CPU_SYSFS "/sys/devices/system/cpu"
#endif
static void apply_power_profile(int force)
{
    static const struct { const char *available, *set; } knob[] = {
        { "energy_performance_available_preferences", "energy_performance_preference" },
        { "scaling_available_governors", "scaling_governor" },
    };
    static const struct { const char *profile, *value[2][3], *acpi; } map[] = {
        { "power", { { "balance_power", "power" }, { "schedutil", "ondemand", "powersave" } }, "low-power" },
        { "balanced", { { "balance_performance" }, { "schedutil", "ondemand", "powersave" } }, "balanced" },
        { "performance", { { "performance" }, { "performance" } }, "performance" },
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
    DIR *d = opendir(CPU_SYSFS);
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (strncmp(e->d_name, "cpu", 3) != 0 || !isdigit((unsigned char)e->d_name[3])) continue;
        char path[384], avail[256] = "";
        size_t k = 0;
        for (; k < sizeof knob / sizeof *knob; k++) {
            snprintf(path, sizeof path, CPU_SYSFS "/%s/cpufreq/%s", e->d_name, knob[k].available);
            if (base_read_line(path, avail, sizeof avail) > 0) break;
        }
        if (k == sizeof knob / sizeof *knob) continue;
        const char *want = NULL;
        for (size_t v = 0; v < 3 && !want; v++)
            if (map[m].value[k][v] && token_in_list(avail, map[m].value[k][v])) want = map[m].value[k][v];
        if (!want) continue;
        snprintf(path, sizeof path, CPU_SYSFS "/%s/cpufreq/%s", e->d_name, knob[k].set);
        if (base_write_file(AT_FDCWD, path, want) == 0) applied = 1;
    }
    if (d) closedir(d);

    char choices[160];
    if (base_read_line("/sys/firmware/acpi/platform_profile_choices", choices, sizeof choices) > 0 &&
        token_in_list(choices, map[m].acpi) && base_write_file(AT_FDCWD, "/sys/firmware/acpi/platform_profile", map[m].acpi) == 0)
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

/* A person's input at another computer that shows this one's desktop counts
 * as input here, for the idle lock and the display-off. */
static void view_input(void)
{
    if (locked) return;
    latch_lock_due();
    idle_wake(IDLE_INPUT);
}

/* What a stream can carry, as extdisplay-protocol.h has it (EXTDISPLAY_DIM_MIN
 * and _MAX, EXTDISPLAY_PIXELS_MAX, hello's scale in thousandths). */
enum { VIEW_SIDE_MIN = 64, VIEW_SIDE_MAX = 8192, VIEW_PIXELS_MAX = 8192 * 4608, VIEW_SCALE_MIN = 500, VIEW_SCALE_MAX = 4000 };

/* The view's screen goes, as an unplugged one does. The shared display, if it
 * was there alone, is on this computer's again unless the link program has one
 * of them, then behind it. What waits then is there again in the next view: a
 * connection is lost more easily than a screen. */
static void view_end(void)
{
    if (pending_seat_view >= 0 && pending_seat_view == view.client && (pending_seat_window || pending_seat_argc))
        pending_seat_cancel(1);
    struct task *t = places[VIEW_PLACE].task, *link = link_task();
    struct task *front = front_on(0) ? NULL : front_on(VIEW_PLACE);
    base_close(view.memfd);
    base_close(view.event);
    view = (struct view_screen){ .client = -1, .memfd = -1, .event = -1 };
    places[VIEW_PLACE].task = NULL;
    if (front && link && place_find(PLACE_TASK, link) >= 0) unplace(front);
    else front = NULL;
    lock_end(&view_locker);
    view_lock_at = -1;
    int to = t ? place_left(t, VIEW_NAME) : -1;
    view_last.task = front ? front : to < 0 ? t : NULL;
    view_last.pid = view_last.task ? view_last.task->f[0].pid : 0;
    if (focus_place == VIEW_PLACE) focus_place = to >= 0 ? to : hover_place;
    arrange_pending |= HANDOFF_ARRANGE;
    display_sync_due = 1;
    /* The last screen with the lid closed, perhaps: it can come back at once, as one does after a start. */
    if (switch_active(pfd, npfd, SW_LID)) {
        double until = base_monotonic_ms() + lid_holdoff * 1e3;
        if (lid_holdoff_until < until) lid_holdoff_until = until;
        lid_check_at = lid_holdoff_until;
    }
}

static void view_place(struct task *t)
{
    const uint32_t scale = view.scale ? view.scale : 1000;
    places[VIEW_PLACE] = (struct place){ .name = VIEW_NAME, .task = t, .w = (int)((view.w * 1000 + scale / 2) / scale),
                                         .h = (int)((view.h * 1000 + scale / 2) / scale) };
}

/* A screen for client i, of the memory in fds (view-screen.h), which are its:
 * the first time what this computer was used for goes there, with the keyboard
 * and the mouse; later another size of the same screen. */
static void view_begin(int i, const uint32_t numbers[3], int extend, const int fds[2])
{
    struct task *t = places[VIEW_PLACE].task;
    const int first = view.client < 0;
    if (first) {
        struct task *link = link_task(), *here = place_on(focus_place) ? places[focus_place].task : NULL, *was = view_last.task;
        if (display_front) t = NULL;
        else if (here != link) { if ((t = here)) places[focus_place].task = NULL; }
        else if (link && was && was->depth > 0 && was->f[0].pid == view_last.pid && place_find(PLACE_TASK, was) < 0) {
            if (was->f[0].shared_display) display_front = was;
            else t = was;
        }
        focus_place = VIEW_PLACE;
    }
    base_close(view.memfd);
    base_close(view.event);
    view = (struct view_screen){ .client = i, .memfd = fds[0], .event = fds[1], .w = numbers[0], .h = numbers[1],
                                 .scale = numbers[2], .extend = extend, .renewed = 1 };
    if (first && locked) power_send(i, "front none"); /* as lock_enter */
    if (first && view.client == i && !(holds_ready & 1u << i)) power_send(i, locked ? "locked" : "unlocked");
    if (view.client < 0) return; /* it has gone */
    view_place(t);
    if (first) view_lock_start();
    say("init: a view's screen: %" PRIu32 "x%" PRIu32 " pixels, scale %.2f", view.w, view.h, view.scale / 1000.0);
    handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
}

/* An eventfd: only the kernel says what an anonymous inode is (Documentation/filesystems/proc.rst, fdinfo). */
static int view_event_valid(int fd)
{
    char path[48], text[256];
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || !(flags & O_NONBLOCK)) return 0;
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
    return base_read_text(path, text, sizeof text) > 0 && strstr(text, "eventfd-count:") != NULL;
}

/* "view-screen W H SCALE_MILLI [extend]" with the memory and its eventfd, or
 * "view-screen off", from client i: args, and what came with it, which is closed or kept.
 * The answer to the first is "front ..." once it is taken, else an error. */
static void view_command(int i, const char *args, const int fds[2], size_t nfds)
{
    uint32_t n[3] = { 0 };
    struct view_screen_header head;
    const char *why = NULL, *p = args;
    if (!strcmp(args, "off") && !nfds) {
        if (view.client == i) view_end();
        return;
    }
    for (int k = 0; k < 3 && p; k++) {
        size_t digits = strspn(p, "0123456789");
        n[k] = digits > 0 && digits < 8 ? (uint32_t)strtoul(p, NULL, 10) : 0;
        p = k == 2 ? p + digits : p[digits] == ' ' ? p + digits + 1 : NULL;
    }
    const int extend = p && !strcmp(p, " extend");
    if (!(display_holds & 1u << i)) why = "without a display hold";
    else if (!p || (*p && !extend) || nfds != 2) why = "not W H SCALE_MILLI [extend] with two descriptors";
    else if (n[0] < VIEW_SIDE_MIN || n[0] > VIEW_SIDE_MAX || n[1] < VIEW_SIDE_MIN || n[1] > VIEW_SIDE_MAX ||
             (uint64_t)n[0] * n[1] > VIEW_PIXELS_MAX || n[2] < VIEW_SCALE_MIN || n[2] > VIEW_SCALE_MAX) why = "a size or scale out of range";
    else if (!view_screen_check(fds[0], &head) || head.width != n[0] || head.height != n[1]) why = "its header, size or seals are wrong";
    else if (!view_event_valid(fds[1])) why = "the second descriptor is not a nonblocking eventfd";
    if (!why) { view_begin(i, n, extend, fds); return; }
    while (nfds) close(fds[--nfds]);
    char reply[96];
    say("init: a view's screen refused: %s", why);
    snprintf(reply, sizeof reply, "error view-screen: %s", why);
    power_send(i, reply);
}

static void power_drop(int i)
{
    const unsigned bit = 1u << i;
    if (power_fds[i] >= 0) close(power_fds[i]);
    power_fds[i] = -1;
    if (view_active & bit) view_input();
    if (display_holds & bit) { /* perhaps the last: the display goes as it would have */
        display_sync_due = 1;
        arrange_pending |= HANDOFF_ARRANGE;
    }
    power_subscribed &= ~bit;
    display_holds &= ~bit;
    view_holds &= ~bit;
    holds_alone &= ~bit;
    view_active &= ~bit;
    holds_ready &= ~bit;
    if (view.client == i) view_end();
}

static void power_send(int i, const char *text)
{
    size_t len = strlen(text);
    if (send(power_fds[i], text, len, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)len) power_drop(i);
}

/* All broadcasts use the nonblocking send and drop a failed peer. */
static void power_broadcast(unsigned clients, const char *line, int end)
{
    for (int i = 0; i < POWER_CLIENTS; i++) if (clients & 1u << i) {
        power_send(i, line);
        if (end && (display_holds & 1u << i)) power_drop(i);
    }
}

static void power_accept(void)
{
    int fd = accept4(power_listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    static const uid_t root_uid = 0;
    const struct base_unix_policy pol = {
        .uids = &root_uid, .nuids = 1, .flags = BASE_UNIX_ALLOW_NO_PIDFD,
    };
    struct base_unix_peer peer;
    int ok = base_unix_peer(fd, &pol, &peer) == 0;
    enum base_cgroup_peer_kind kind = ok ? base_cgroup_peer_kind(peer.cgroup) : BASE_PEER_UNKNOWN;
    if (ok) base_unix_peer_close(&peer);
    if (ok && kind != BASE_PEER_CONTAINER && kind != BASE_PEER_UNKNOWN) {
        for (int i = 0; i < POWER_CLIENTS; i++) {
            if (power_fds[i] >= 0) continue;
            power_fds[i] = fd;
            return;
        }
    }
    close(fd);
}

static struct compute_probe_paths compute_paths(void)
{
    return (struct compute_probe_paths){
        .cgroup_root = COMPUTE_CGROUP_ROOT,
        .proc_root = COMPUTE_PROC_ROOT,
        .dev_root = COMPUTE_DEV_ROOT,
        .cdi_dirs = { COMPUTE_CDI_ETC, COMPUTE_CDI_RUN },
    };
}

static int compute_sleep_inhibited(char *who, size_t size)
{
    const struct compute_probe_paths p = compute_paths();
    DIR *d = opendir(p.cgroup_root);
    if (!d) return 0;
    int busy = 0;
    for (struct dirent *e; !busy && (e = readdir(d)) != NULL;) {
        struct compute_activity act;
        if (!compute_env_entry(e->d_name) || compute_activity_probe(&p, e->d_name, &act) < 0 || !act.busy_sleep)
            continue;
        busy = 1;
        if (who && size) {
            char detail[96];
            compute_activity_summary(&act, 1, detail, sizeof detail);
            if (act.structured && detail[0]) snprintf(who, size, "%s (%s)", e->d_name, detail);
            else base_copy_z(who, size, e->d_name);
        }
    }
    closedir(d);
    return busy;
}

static const char *sleep_inhibited_why(char *who, size_t size)
{
    if (who && size) who[0] = '\0';
    if (apps_sleep_inhibited()) return "inhibited by active session";
    if (compute_sleep_inhibited(who, size)) return "inhibited by active compute environment";
    return NULL;
}

static void power_command(int i)
{
    enum { SUBSCRIBE, SCAN, HOLD, VIEW_HOLD, ACTIVE, IDLE, STATUS, SUSPEND, RESTART, OFF };
    static const char *const commands[] = {
        [SUBSCRIBE] = "subscribe", [SCAN] = "update-scan", [HOLD] = "display-hold", [VIEW_HOLD] = "view-hold",
        [ACTIVE] = "view-active", [IDLE] = "view-idle", [STATUS] = "status",
        [SUSPEND] = "sleep", [RESTART] = "reboot", [OFF] = "poweroff",
    };
    char cmd[64], reply[128] = "ok";
    static const char view_screen[] = "view-screen ";
    int fds[2];
    size_t nfds;
    ssize_t n = base_packet_recv(power_fds[i], cmd, sizeof cmd - 1, fds, 2, &nfds, MSG_DONTWAIT);
    if (n < 0 && errno == EMSGSIZE) { power_send(i, "error unknown command"); return; }
    if (n <= 0) {
        while (nfds) close(fds[--nfds]);
        if (n == 0 || errno != EAGAIN) power_drop(i);
        return;
    }
    cmd[n] = '\0';
    if (!strncmp(cmd, view_screen, sizeof view_screen - 1) && strlen(cmd) == (size_t)n) {
        view_command(i, cmd + sizeof view_screen - 1, fds, nfds);
        return;
    }
    while (nfds) close(fds[--nfds]);
    size_t action = 0;
    while (action < sizeof commands / sizeof *commands &&
           ((size_t)n != strlen(commands[action]) || memcmp(cmd, commands[action], (size_t)n))) action++;
    if (action > OFF) { power_send(i, "error unknown command"); return; }
    if (action >= SUSPEND && locked) { power_send(i, "error screen is locked"); return; }
    if (action == ACTIVE || action == IDLE) { /* a report: no answer */
        view_input();
        view_active = action == ACTIVE ? view_active | 1u << i : view_active & ~(1u << i);
        return;
    }
    if (action == SUBSCRIBE) power_subscribed |= 1u << i;
    else if (action == HOLD || action == VIEW_HOLD) {
        display_holds |= 1u << i;
        if (action == VIEW_HOLD) view_holds |= 1u << i;
        display_sync_due = 1;
    }
    else if (action == SCAN) upd.scan_due = upd.dirty = 1; /* the result goes to UPDATE_STATE */
    else if (action == STATUS) {
        char states[64];
        int can_sleep = base_read_line("/sys/power/state", states, sizeof states) >= 0 && token_in_list(states, "mem");
        snprintf(reply, sizeof reply, "ok locked=%d jobs=%d sleep_inhibited=%d can_sleep=%d", !!locked,
                 jobs_running_cgroups_at(JOBS_CGROUP, -1, NULL) != 0, !!sleep_inhibited_why(NULL, 0), can_sleep);
    } else if (action == SUSPEND) {
        char why[64];
        if (request_sleep("power.sock", why, sizeof why) < 0) snprintf(reply, sizeof reply, "error %s", why);
    } else {
        int jobs = jobs_running_cgroups_at(JOBS_CGROUP, -1, NULL);
        power_send(i, jobs > 0 ? "error system job running" : jobs < 0 ? "error cannot confirm system job state" : reply);
        if (!jobs) shutdown_request(action == RESTART ? RB_AUTOBOOT : RB_POWER_OFF, 0, -1);
        return;
    }
    power_send(i, reply);
}

/* One prepare/resume pair even when a closed lid goes from mem to disk. */
static void power_notify_sleep(int preparing)
{
    static int announced;
    if (preparing == announced) return;
    announced = preparing;
    power_broadcast(power_subscribed, preparing ? "prepare-sleep 1" : "prepare-sleep 0", 0);
}

static void sleep_finished(int slept, double seconds)
{
    power_notify_sleep(0);
    if (!slept) return;
    say("init: woke up after %.1f s asleep", seconds);
    idle_wake(IDLE_RESET);
    apply_power_profile(1);
    spawn(settings_argv[0], settings_argv + 1, 0, NULL, NULL);
    screen_flush();
    woke_at = base_monotonic_ms();
}

enum hibernate_wake { HIBERNATE_IN_SUSPEND, HIBERNATE_STANDALONE };

static int hibernate_attempt(const char *asked, enum hibernate_wake wake)
{
    double started = 0;
    if (wake == HIBERNATE_STANDALONE) { started = uptime(); lid_holdoff_until = base_monotonic_ms() + lid_holdoff * 1e3; }
    int closed = switch_active(pfd, npfd, SW_LID), failed;
    if (closed) lid_wake(lid_wakes_from_disk);
    for (;;) {
        say("init: hibernating to %s", swap_dev);
        power_notify_sleep(1);
        run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, "pre", asked, "hibernate");
        zram_swap_set(0, "before hibernation");
        save_log(0);
        /* Not mounted in the image: a start before the resume may write there (boot_failed). */
        int esp_away = esp_dev[0] && umount("/efi") == 0;
        if (esp_dev[0] && !esp_away) say("init: umount /efi before hibernation: %s", strerror(errno));
        sync();
        failed = base_write_file(AT_FDCWD, "/sys/power/state", "disk") < 0;
        int err = errno;
        if (esp_away) esp_mount();
        run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, "post", asked, "hibernate");
        if (failed) say("init: cannot hibernate: %s", strerror(err));
        else say("init: back from hibernation");
        if (zram_enabled) zram_swap_set(1, NULL);
        if (failed || !closed || !lid_wakes_from_disk || !switch_active(pfd, npfd, SW_LID)) break;
        say("init: the closed lid woke the machine from disk; again without lid wakeup");
        lid_wakes_from_disk = 0;
        lid_wake(0);
    }
    if (closed) lid_wake(1);
    if (wake == HIBERNATE_STANDALONE) sleep_finished(!failed, failed ? 0 : uptime() - started);
    return failed ? -1 : 0;
}

static double suspend(int lid)
{
    double a = uptime();
    int slept = 0, refused = 0;
    const char *asked = lid && resume_dev[0] ? "suspend-then-hibernate" : "suspend";
    save_log(0);
    sync();
    if (mem_sleep[0] && base_write_file(AT_FDCWD, "/sys/power/mem_sleep", mem_sleep) < 0)
        say("init: mem_sleep %s: %s; the kernel's mode instead", mem_sleep, strerror(errno));
    if (lid && resume_dev[0] && hibernate_at < 0) hibernate_at = a + hibernate_after;
    if (lid && !resume_dev[0]) say("init: timed hibernation unavailable: no resume device");
    for (;;) {
        lid_holdoff_until = base_monotonic_ms() + lid_holdoff * 1e3;
        if (lid && !switch_active(pfd, npfd, SW_LID)) {
            say("init: the lid is open again: not sleeping");
            hibernate_at = -1;
            break;
        }
        int low = lid && batteries_read(NULL, 0), fired = 0;
        int due = low || (lid && hibernate_at >= 0 && hibernate_at - uptime() < ALARM_MIN_S);
        if (!due) {
            power_notify_sleep(1);
            run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, "pre", asked, "suspend");
            int alarm = lid && hibernate_at >= 0 ? wake_alarm(hibernate_at - uptime()) : -1;
            if (lid && hibernate_at >= 0 && alarm < 0) {
                say("init: timed hibernation unavailable; sleeping until woken");
                hibernate_at = -1;
            }
            say("init: going to sleep");
            int failed = base_write_file(AT_FDCWD, "/sys/power/state", "mem") < 0, err = errno;
            fired = wake_alarm_fired(alarm);
            if (alarm >= 0) close(alarm);
            run_hooks(SLEEP_HOOK_DIR, "sleep", SLEEP_HOOK_MS, 0, "post", asked, "suspend");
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
                if (!lid || !switch_active(pfd, npfd, SW_LID)) { hibernate_at = -1; break; }
                low = batteries_read(NULL, 0);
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
            shutdown_request(RB_POWER_OFF, 0, BATTERY_JOB_WAIT_MS);
            break;
        }
        say("init: %s with the lid closed: hibernating", low ? "battery critical" : fired ? "the wake alarm" :
            "the hibernation deadline");
        if (hibernate_attempt(asked, HIBERNATE_IN_SUSPEND) == 0) { slept = 1; break; }
        if (low) {
            say("init: battery critical and the image could not be written: powering off");
            shutdown_request(RB_POWER_OFF, 0, BATTERY_JOB_WAIT_MS);
            break;
        }
        if (!switch_active(pfd, npfd, SW_LID)) break;
    }
    double b = uptime();
    sleep_finished(slept, b - a);
    return refused ? -1 : b - a;
}

#define LOCK_WAIT_MS 5000

/* Queue every source behind the same bounded, nonblocking lock barrier. */
static int pending_sleep_step(double now, enum pending_sleep_kind request)
{
    if (request != SLEEP_NONE) {
        lock_enter(LOCK_FAIL_CLOSED);
        if (pending_sleep == SLEEP_NONE)
            pending_lock_deadline = now + (locked == LOCK_STARTING ? LOCK_WAIT_MS : 0);
        pending_sleep = request;
        /* Acknowledge explicit requests before suspending. */
        if (request == SLEEP_REQUEST) return 0;
    }
    enum pending_sleep_kind kind = pending_sleep;
    if (kind == SLEEP_NONE || (locked && handoff_deadline >= 0)) return 0;
    if (locked == LOCK_STARTING && now < pending_lock_deadline) return 0;
    if (locked == LOCK_STARTING)
        say("init: the lock is not on the screen after %.1f s; going on (the screens are only the lock's)",
            (now - pending_lock_deadline + LOCK_WAIT_MS) / 1e3);
    pending_sleep = SLEEP_NONE;
    pending_lock_deadline = -1;
    if (shutdown_how >= 0) { say("init: sleep cancelled: shutdown in progress"); return 1; }
    if (kind == SLEEP_REQUEST) {
        char who[160];
        const char *inhibit = sleep_inhibited_why(who, sizeof who);
        if (inhibit) say("init: sleep cancelled: %s%s%s", inhibit, who[0] ? ": " : "", who);
        else suspend(0);
        return 1;
    }
    if (kind == SLEEP_BATTERY) {
        if (!batteries_read(NULL, 0) || !resume_dev[0] || hibernate_attempt("hibernate", HIBERNATE_STANDALONE) == 0)
            battery_check();
        else {
            say("init: battery critical: powering off");
            shutdown_request(RB_POWER_OFF, 0, BATTERY_JOB_WAIT_MS);
        }
        return 1;
    }
    if (!switch_active(pfd, npfd, SW_LID) || tablet_derive(&tablet).ignore_lid_now || docked()) return 1;
    /* A session or active compute workload holds a closed lid's sleep, not its
     * lock: looked at again, as the session or workload may end. */
    char who[160];
    const char *inhibit = sleep_inhibited_why(who, sizeof who);
    if (inhibit) {
        say("init: the lid is closed; %s%s%s keeps the machine awake%s", inhibit,
            who[0] ? ": " : "", who, locked ? " (it is locked)" : "");
        lid_check_at = base_monotonic_ms() + 5000;
        return 1;
    }
    double slept = suspend(1);
    if (slept >= 0) {
        suspend_failures = 0;
    } else if (++suspend_failures >= 2 && resume_dev[0] && switch_active(pfd, npfd, SW_LID)) {
        say("init: the kernel refused to suspend %d times with the lid closed: hibernating", suspend_failures);
        hibernate_at = -1;
        if (hibernate_attempt("hibernate", HIBERNATE_STANDALONE) == 0) suspend_failures = 0;
        else say("init: POWER: cannot suspend or hibernate; the machine is up with the lid closed");
    }
    if (switch_active(pfd, npfd, SW_LID)) {
        /* Refused again and again (no resume device): 2, 4, 8, 16, then 32 s apart at least. */
        int n = suspend_failures < 5 ? suspend_failures : 5;
        double retry = n > 0 ? base_monotonic_ms() + ALARM_MIN_S * 1e3 * (double)(1 << (n - 1)) : 0;
        lid_check_at = retry > lid_holdoff_until ? retry : lid_holdoff_until;
    }
    return 1;
}

static int request_sleep(const char *who, char *err, size_t err_size)
{
    char detail[160];
    const char *inhibit = sleep_inhibited_why(detail, sizeof detail);
    const char *why = shutdown_how >= 0 ? "shutdown in progress" :
                      pending_sleep != SLEEP_NONE ? "sleep already in progress" :
                      inhibit ? inhibit : NULL;
    if (why) {
        snprintf(err, err_size, "%s", why);
        return -1;
    }
    say("init: sleep requested (%s)", who);
    pending_sleep_step(base_monotonic_ms(), SLEEP_REQUEST);
    return 0;
}

static void lid_changed(int edge)
{
    if (shutdown_how >= 0) return;
    int closed = switch_active(pfd, npfd, SW_LID);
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
    double now = base_monotonic_ms();
    int is_docked = docked();
    int stopping = edge || (!is_docked && now >= lid_holdoff_until && !sleep_inhibited_why(NULL, 0));
    if (stopping) latch_lock_due();
    /* The program that sends the view goes on; another computer's picture that it shows here ends all the same. */
    const int keep_view = stopping && view.client >= 0;
    struct frame *link = keep_view ? top(link_task()) : NULL;
    /* SIGURG's default action is ignore: a link started before the update may
     * have no handler for this notification and must not end with the view. */
    if (link && frame_holding(link)) kill(link->pid, SIGURG);
    int ext_stopping = stopping && !keep_view && links_stop(NULL, "lid closed");
    (void)links_stop_step(now);
    if (!ext_stopping) lid_ext_deadline = 0;
    else if (lid_ext_deadline <= 0) lid_ext_deadline = now + LINKS_STOP_MS + 1000.0;
    else if (now >= lid_ext_deadline) {
        say("init: lid closed: extdisplay still present after deadline; continuing");
        ext_stopping = 0;
    }
    if (edge) say("init: lid closed");
    if (edge || (lock_due && !locked)) lock_enter(LOCK_FAIL_CLOSED);
    now = base_monotonic_ms();
    lid_check_at = ext_stopping ? now + 100 : -1;
    if (now < lid_holdoff_until) {
        if (!ext_stopping || lid_check_at > lid_holdoff_until) lid_check_at = lid_holdoff_until;
        if (edge) say("init: the lid is closed within the holdoff; looking again in %.0f s", (lid_holdoff_until - now) / 1e3);
        return;
    }
    if (is_docked) {
        if (edge) say("init: lid closed, another screen connected: not sleeping");
        hibernate_at = -1; /* in use: an old deadline must not hibernate it once undocked */
        return;
    }
    if (ext_stopping) { lock_enter(LOCK_FAIL_CLOSED); return; }
    if (!edge) say("init: the lid is closed, no other screen");
    /* A requested sleep still waiting for the lock becomes the lid's: it
     * sleeps again if woken with the lid closed and arms the hibernate timer. */
    if (pending_sleep == SLEEP_NONE || pending_sleep == SLEEP_REQUEST) pending_sleep_step(now, SLEEP_LID);
}

/* The critical-battery action, due BATTERY_ACTION_MS into the critical state:
 * still on battery at or below battery_critical, hibernate (locked first: it
 * comes back as it went; a system job that runs goes on after the resume),
 * else, or if the image cannot be written, power off cleanly (shut_down;
 * a system job gets a short time first), upower's
 * CriticalPowerAction order without hybrid sleep (up_backend_take_action:
 * Hibernate, then PowerOff). */
static void battery_act(void)
{
    battery_act_at = -1;
    if (!batteries_read(NULL, 0)) { battery_check(); return; }
    if (resume_dev[0]) {
        say("init: battery critical: hibernating");
        pending_sleep_step(base_monotonic_ms(), SLEEP_BATTERY);
        return;
    }
    say("init: battery critical: powering off");
    shutdown_request(RB_POWER_OFF, 0, BATTERY_JOB_WAIT_MS);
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

/*
 * Process 1's state record across its own execve (reexec.h). What the system
 * holds again by itself is read back (rc.conf, the services' cgroups, /proc,
 * the inputs); what only process 1 knows (its frames and their control
 * sockets, lent keyboards and pointers, the DRM card and its leases, the lock,
 * power.sock, the applications) is written here as lines and descriptors.
 */
static int *handed;             /* the descriptors the record names, kept open across execve */
static size_t nhanded, handed_cap;
static int handed_short;        /* one could not be remembered: no execve */

static const size_t reexec_type_size[UCHAR_MAX + 1] = {
    ['i'] = sizeof(int), ['f'] = sizeof(int), ['u'] = sizeof(uint32_t),
    ['q'] = sizeof(uint64_t), ['d'] = sizeof(double),
};

/* This build can carry the field: its variable is as wide as the record's type. */
static int reexec_field_valid(const struct reexec_field *f)
{
    size_t exact = reexec_type_size[(unsigned char)f->type];
    return (!exact || f->size == exact) && (f->type != 'x' || f->size <= sizeof ((struct screen_handover *)0)->mode) &&
           (f->size || f->type == 'k' || f->type == 'p');
}

void reexec_put(FILE *out, const char *object, const struct reexec_field *fields, size_t n, const void *base)
{
    for (size_t i = 0; i < n; i++) {
        const struct reexec_field *f = &fields[i];
        const char *p = base ? (const char *)base + f->offset : (const char *)f->ptr;
        if (!reexec_field_valid(f)) continue;
        int fd;
        const int *fds = &fd;
        size_t count = 0;
        fprintf(out, "%s.%s=", object, f->key);
        if (f->type == 'i' || f->type == 'f') {
            int v;
            memcpy(&v, p, sizeof v);
            fprintf(out, "%d", v);
            if (f->type == 'f') { fd = v; count = 1; }
        } else if (f->type == 'u' || f->type == 'q') {
            uint64_t v = 0;
            memcpy(&v, p, f->size); /* little-endian */
            fprintf(out, "%" PRIu64, v);
        } else if (f->type == 'd') {
            double v;
            memcpy(&v, p, sizeof v);
            fprintf(out, "%.17g", v);
        } else if (f->type == 'k' || f->type == 'p') {
            const struct frame *frame = base;
            int pointer = f->type == 'p';
            fds = pointer ? frame->pointer : frame->kbd;
            count = pointer ? frame->npointer : (size_t)frame->nkbd;
            for (size_t k = 0; k < count; k++) {
                fprintf(out, "%s%d", k ? "," : "", fds[k]);
                if (pointer) fprintf(out, ":%s", frame->pointer_paths[k]);
            }
        } else if (f->type == 'x') {
            char encoded[2 * sizeof ((struct screen_handover *)0)->mode + 1];
            base_hex_encode((const uint8_t *)p, f->size, encoded);
            fputs(encoded, out);
        } else {
            for (size_t k = 0; k < f->size && p[k]; k++) {
                if (p[k] == '\n' || p[k] == '\\') fputc('\\', out);
                fputc(p[k] == '\n' ? 'n' : p[k], out);
            }
        }
        fputc('\n', out);
        for (size_t k = 0; k < count; k++) {
            if (fds[k] < 0) continue;
            if (nhanded == handed_cap) {
                size_t cap = handed_cap ? handed_cap * 2 : 64;
                int *p = realloc(handed, cap * sizeof *p);
                if (!p) { handed_short = 1; break; }
                handed = p;
                handed_cap = cap;
            }
            handed[nhanded++] = fds[k];
        }
    }
}

static int reexec_fd(int fd)
{
    return fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 ? fd : -1;
}

int reexec_get(const char *key, const char *value, const struct reexec_field *fields, size_t n, void *base)
{
    const struct reexec_field *f = fields;
    while (f < fields + n && strcmp(f->key, key) != 0) f++;
    if (f == fields + n || !reexec_field_valid(f)) return 0;
    char *p = base ? (char *)base + f->offset : (char *)f->ptr;
    if (f->type == 'i' || f->type == 'f' || f->type == 'u' || f->type == 'q') {
        uint64_t v = strtoull(value, NULL, 10); /* a minus sign wraps: the low bytes are the number */
        if (f->type == 'f') v = (uint64_t)reexec_fd((int)v);
        memcpy(p, &v, f->size);
    } else if (f->type == 'd') {
        double v = strtod(value, NULL);
        memcpy(p, &v, sizeof v);
    } else if (f->type == 'k' || f->type == 'p') {
        struct frame *frame = base;
        int ptr = f->type == 'p';
        for (const char *v = value; *v;) {
            char *end;
            long n = strtol(v, &end, 10);
            if (end == v) break;
            const char *path = ptr && *end == ':' ? end + 1 : end;
            size_t plen = ptr ? strcspn(path, ",") : 0;
            int fd = n >= 0 && n <= INT_MAX ? reexec_fd((int)n) : -1;
            int *grown = fd >= 0 && ptr && frame->npointer < 64 ? realloc(frame->pointer, (frame->npointer + 1) * sizeof *grown) : NULL;
            if (fd >= 0 && !ptr && frame->nkbd < MAX_KBD) frame->kbd[frame->nkbd++] = fd;
            else if (grown) {
                frame->pointer = grown;
                snprintf(frame->pointer_paths[frame->npointer], POINTER_PATH, "%.*s", (int)plen, path);
                grown[frame->npointer++] = fd;
            } else if (fd >= 0) close(fd);
            v = path + plen;
            if (*v != ',') break;
            v++;
        }
    } else if (f->type == 'x') {
        (void)base_hex_decode(value, (uint8_t *)p, f->size);
    } else {
        size_t k = 0;
        for (const char *c = value; *c && k + 1 < f->size; c++) {
            if (*c == '\\' && c[1]) { c++; p[k++] = *c == 'n' ? '\n' : *c; }
            else p[k++] = *c;
        }
        p[k] = '\0';
    }
    return 1;
}

/* What crosses the execve beside the frames: computed values and those read
 * back once the record is in (places by name, the screen's outputs, services). */
enum { REEXEC_MAX_BYTES = 16 << 20 };
struct rx_place { char name[32]; int task; };
struct rx_service { char name[48]; pid_t pid, tree; };

static int adopt_service_member(pid_t pid, void *arg)
{
    struct rx_service *r = arg;
    struct base_proc_stat stat;
    char path[64];
    snprintf(path, sizeof path, PROC_ROOT "/%ld/stat", (long)pid);
    if (base_proc_stat(AT_FDCWD, path, &stat) < 0) return 0;
    if (stat.parent == getpid() && stat.session == pid) r->pid = r->tree = pid;
    else if (!r->tree) r->tree = stat.session;
    return 0;
}
static struct {
    int front, search, card, locks, noutputs, nplaces, view_task;
    double reexec_at;
    char focus[32], hover[32];
    struct rx_place places[MAX_SCREENS];
    struct screen_handover outputs[SCREEN_HANDOVER_MAX];
    struct rx_service *services;
    size_t nservices, service_capacity;
} rx = { .front = -1, .search = -1, .card = -1, .view_task = -1 };

static struct rx_service *rx_service_at(size_t i)
{
    if (i >= rx.service_capacity) {
        size_t cap = rx.service_capacity ? rx.service_capacity * 2 : 16;
        struct rx_service *p = cap > SIZE_MAX / sizeof *p ? NULL : realloc(rx.services, cap * sizeof *p);
        if (!p) { say("init: cannot reserve service handover records"); return NULL; }
        rx.services = p;
        rx.service_capacity = cap;
    }
    while (rx.nservices <= i) rx.services[rx.nservices++] = (struct rx_service){ 0 };
    return &rx.services[i];
}

_Static_assert(sizeof (enum lock_phase) == sizeof (int), "the lock phase is recorded as an int");
/* Keep the v1 booleans on the wire in both directions. */
static const struct { const char *key; enum blank_state bit; } reexec_blank[] = {
    { "blank_tried", BLANK_TRIED }, { "direct_dark", BLANK_DIRECT },
    { "shared_dark", BLANK_SHARED }, { "lock_in_dark", BLANK_LOCK_DARK },
};
static const struct reexec_field reexec_globals[] = {
    REEXEC_VAR(locked, "locked", 'i'),
    REEXEC_VAR(boot_session_done, "boot_session_done", 'i'),
    REEXEC_VAR(active_at, "active_at", 'd'),
    REEXEC_VAR(blank_active_at, "blank_active_at", 'd'),
    REEXEC_VAR(lock_due, "lock_due", 'i'),
    REEXEC_VAR(lock_grace_until, "lock_grace_until", 'd'),
    REEXEC_VAR(rx.focus, "focus", 's'),
    REEXEC_VAR(rx.hover, "hover", 's'),
    REEXEC_VAR(rx.front, "display_front", 'i'),
    REEXEC_VAR(rx.search, "search_prev", 'i'),
    REEXEC_VAR(desktop_generation, "desktop_generation", 'q'),
    REEXEC_VAR(next_cgroup, "next_cgroup", 'i'),
    REEXEC_VAR(swap_dev, "swap_dev", 's'),
    REEXEC_VAR(esp_dev, "esp_dev", 's'),
    REEXEC_VAR(resume_dev, "resume_dev", 's'),
    REEXEC_VAR(lid_wakes_from_disk, "lid_wakes_from_disk", 'i'),
    REEXEC_VAR(lid_holdoff_until, "lid_holdoff_until", 'd'),
    REEXEC_VAR(lid_check_at, "lid_check_at", 'd'),
    REEXEC_VAR(hibernate_at, "hibernate_at", 'd'),
    REEXEC_VAR(suspend_failures, "suspend_failures", 'i'),
    REEXEC_VAR(battery_act_at, "battery_act_at", 'd'),
    REEXEC_VAR(battery_notified, "battery_notified", 'i'),
    REEXEC_VAR(power_listen_fd, "power_listen", 'f'),
    REEXEC_VAR(power_fds[0], "power0", 'f'),
    REEXEC_VAR(power_fds[1], "power1", 'f'),
    REEXEC_VAR(power_fds[2], "power2", 'f'),
    REEXEC_VAR(power_fds[3], "power3", 'f'),
    REEXEC_VAR(power_fds[4], "power4", 'f'),
    REEXEC_VAR(power_fds[5], "power5", 'f'),
    REEXEC_VAR(power_fds[6], "power6", 'f'),
    REEXEC_VAR(power_fds[7], "power7", 'f'),
    REEXEC_VAR(power_subscribed, "power_subscribed", 'u'),
    REEXEC_VAR(display_holds, "display_holds", 'u'),
    REEXEC_VAR(holds_ready, "holds_ready", 'u'),
    REEXEC_VAR(view_holds, "view_holds", 'u'),
    REEXEC_VAR(holds_alone, "holds_alone", 'u'),
    REEXEC_VAR(view_active, "view_active", 'u'),
    REEXEC_VAR(view.client, "view_client", 'i'),
    REEXEC_VAR(view.memfd, "view_memory", 'f'),
    REEXEC_VAR(view.event, "view_event", 'f'),
    REEXEC_VAR(view.w, "view_w", 'u'),
    REEXEC_VAR(view.h, "view_h", 'u'),
    REEXEC_VAR(view.scale, "view_scale", 'u'),
    REEXEC_VAR(view.extend, "view_extend", 'i'),
    REEXEC_VAR(view.front, "view_front", 'i'),
    REEXEC_VAR(rx.view_task, "view_task", 'i'),
    REEXEC_VAR(display_dirty, "display_dirty", 'i'),
    REEXEC_VAR(session_caps_owned, "session_caps_owned", 'i'),
    REEXEC_VAR(home_waits, "home_waits", 's'),
    REEXEC_VAR(tablet.active, "tablet", 'i'),
    REEXEC_VAR(keep_awake, "keep_awake", 'i'),
    REEXEC_VAR(rx.card, "card", 'f'),
    REEXEC_VAR(rx.locks, "key_locks", 'i'),
    REEXEC_VAR(rx.reexec_at, "reexec_at", 'd'),
    REEXEC_VAR(upd.restarted, "restarted", 's'),
};
static const struct reexec_field task_fields[] = {
    REEXEC_MEMBER(struct task, key, "key", 's'),
    REEXEC_MEMBER(struct task, open_key, "open_key", 's'),
    REEXEC_MEMBER(struct task, depth, "depth", 'i'),
};
/* A frame's own fields; its lent keyboards ("kbd") and pointers ("ptr") are
 * lists of their own. Freezing is read back from its cgroup; a pending
 * memory reclaim, the last apps list sent and a stop or release in flight
 * (which hold the re-exec back) do not cross. */
static const struct reexec_field frame_fields[] = {
    REEXEC_MEMBER(struct frame, name, "name", 's'),
    REEXEC_MEMBER(struct frame, pid, "pid", 'i'),
    REEXEC_MEMBER(struct frame, ctl, "ctl", 'f'),
    REEXEC_MEMBER(struct frame, reaped, "reaped", 'i'),
    REEXEC_MEMBER(struct frame, status, "status", 'i'),
    REEXEC_MEMBER(struct frame, holding, "holding", 'i'),
    REEXEC_MEMBER(struct frame, caps_owned, "caps_owned", 'i'),
    REEXEC_MEMBER(struct frame, seat, "seat", 'i'),
    REEXEC_MEMBER(struct frame, shared_display, "shared_display", 'i'),
    REEXEC_MEMBER(struct frame, display_ready, "display_ready", 'i'),
    REEXEC_MEMBER(struct frame, display_retained, "display_retained", 'i'),
    REEXEC_MEMBER(struct frame, display_bar_lost, "display_bar_lost", 'i'),
    REEXEC_MEMBER(struct frame, x11_display, "x11_display", 'i'),
    REEXEC_MEMBER(struct frame, stay_on_display, "stay_on_display", 'i'),
    REEXEC_MEMBER(struct frame, desktop_wait, "desktop_wait", 'q'),
    REEXEC_MEMBER(struct frame, lessee, "lessee", 'u'),
    REEXEC_MEMBER(struct frame, screens, "screens", 'u'),
    REEXEC_MEMBER(struct frame, view_own, "view_own", 'i'),
    REEXEC_MEMBER(struct frame, pointer_kinds, "pointer_kinds", 'i'),
    REEXEC_MEMBER(struct frame, pointer_wanted, "pointer_wanted", 'i'),
    REEXEC_MEMBER(struct frame, cgroup, "cgroup", 's'),
    /* The v1 input lists have identical framing; ptr items also carry a path. */
    { "kbd", 'k', 0, 0, NULL }, { "ptr", 'p', 0, 0, NULL },
};
static const struct reexec_field place_fields[] = {
    REEXEC_MEMBER(struct rx_place, name, "name", 's'),
    REEXEC_MEMBER(struct rx_place, task, "task", 'i'),
};
static const struct reexec_field service_fields[] = {
    REEXEC_MEMBER(struct rx_service, name, "name", 's'),
    REEXEC_MEMBER(struct rx_service, pid, "pid", 'i'),
    REEXEC_MEMBER(struct rx_service, tree, "tree", 'i'),
};
static const struct reexec_field output_fields[] = {
    REEXEC_MEMBER(struct screen_handover, name, "name", 's'),
    REEXEC_MEMBER(struct screen_handover, conn_id, "conn", 'u'),
    REEXEC_MEMBER(struct screen_handover, crtc_id, "crtc", 'u'),
    REEXEC_MEMBER(struct screen_handover, lessee, "lessee", 'u'),
    REEXEC_MEMBER(struct screen_handover, idle_off, "idle_off", 'i'),
    REEXEC_MEMBER(struct screen_handover, mode, "mode", 'x'),
    REEXEC_MEMBER(struct screen_handover, handle[0], "handle0", 'u'),
    REEXEC_MEMBER(struct screen_handover, fb_id[0], "fb0", 'u'),
    REEXEC_MEMBER(struct screen_handover, pitch[0], "pitch0", 'u'),
    REEXEC_MEMBER(struct screen_handover, size[0], "size0", 'q'),
    REEXEC_MEMBER(struct screen_handover, handle[1], "handle1", 'u'),
    REEXEC_MEMBER(struct screen_handover, fb_id[1], "fb1", 'u'),
    REEXEC_MEMBER(struct screen_handover, pitch[1], "pitch1", 'u'),
    REEXEC_MEMBER(struct screen_handover, size[1], "size1", 'q'),
};

static const struct {
    const char *prefix;
    int slots;
    size_t stride;
    void *base;
    const struct reexec_field *fields;
    size_t count;
    int *used;
} reexec_objects[] = {
    { "t.", MAX_TASKS, sizeof *tasks, tasks, task_fields, REEXEC_COUNT(task_fields), NULL },
    { "pl.", MAX_SCREENS, sizeof *rx.places, rx.places, place_fields, REEXEC_COUNT(place_fields), &rx.nplaces },
    { "o.", SCREEN_HANDOVER_MAX, sizeof *rx.outputs, rx.outputs, output_fields, REEXEC_COUNT(output_fields), &rx.noutputs },
};

/* Version 2 readers retain at most 64 service records. The wire format is
 * otherwise unchanged, so keep writing v2 when it can represent the state. */
enum { REEXEC_SERVICE_LIMIT_V2 = 64, REEXEC_VERSION_WIDE = REEXEC_VERSION + 1 };

static int reexec_version(void)
{
    size_t count = 0;
    for (size_t i = 0; i < nservices; i++)
        if ((services[i].pid > 0 || services[i].tree > 0) && ++count > REEXEC_SERVICE_LIMIT_V2)
            return REEXEC_VERSION_WIDE;
    return REEXEC_VERSION;
}

static void reexec_save(FILE *out)
{
    char object[24];
    fprintf(out, REEXEC_MAGIC " %d\n", reexec_version());
    rx.front = display_front ? (int)(display_front - tasks) : -1;
    rx.search = search_prev ? (int)(search_prev - tasks) : -1;
    rx.locks = keys_locks();
    rx.reexec_at = base_monotonic_ms();
    rx.card = screen_handover_export(rx.outputs, SCREEN_HANDOVER_MAX, &rx.noutputs);
    rx.view_task = view.client >= 0 && places[VIEW_PLACE].task ? (int)(places[VIEW_PLACE].task - tasks) : -1;
    snprintf(rx.focus, sizeof rx.focus, "%s", place_on(focus_place) ? places[focus_place].name : "");
    snprintf(rx.hover, sizeof rx.hover, "%s", hover_place >= 0 && hover_place < nplaces ? places[hover_place].name : "");
    reexec_put(out, "g", reexec_globals, REEXEC_COUNT(reexec_globals), NULL);
    for (size_t i = 0; i < REEXEC_COUNT(reexec_blank); i++)
        fprintf(out, "g.%s=%d\n", reexec_blank[i].key, !!(blank_state & reexec_blank[i].bit));
    rx.nplaces = nplaces < MAX_SCREENS ? nplaces : MAX_SCREENS;
    for (int i = 0; i < rx.nplaces; i++) {
        rx.places[i].task = places[i].task ? (int)(places[i].task - tasks) : -1;
        base_copy_z(rx.places[i].name, sizeof rx.places[i].name, places[i].name);
    }
    for (size_t i = 0, sv = 0; i < nservices; i++) {
        const struct service *s = &services[i];
        if (s->pid <= 0 && s->tree <= 0) continue;
        struct rx_service r = { .pid = s->pid, .tree = s->tree };
        base_copy_z(r.name, sizeof r.name, s->name);
        snprintf(object, sizeof object, "sv.%zu", sv++);
        reexec_put(out, object, service_fields, REEXEC_COUNT(service_fields), &r);
    }
    for (size_t k = 0; k < REEXEC_COUNT(reexec_objects); k++) {
        int n = reexec_objects[k].used ? *reexec_objects[k].used : reexec_objects[k].slots;
        for (int i = 0; i < n; i++) {
            const void *slot = (const char *)reexec_objects[k].base + i * reexec_objects[k].stride;
            const struct task *t = reexec_objects[k].base == tasks ? slot : NULL;
            if (t && !t->depth) continue;
            snprintf(object, sizeof object, "%s%d", reexec_objects[k].prefix, i);
            reexec_put(out, object, reexec_objects[k].fields, reexec_objects[k].count, slot);
            for (int d = 0; t && d < t->depth; d++) if (t->f[d].pid > 0) {
                snprintf(object, sizeof object, "f.%d.%d", i, d);
                reexec_put(out, object, frame_fields, REEXEC_COUNT(frame_fields), &t->f[d]);
            }
        }
        if (reexec_objects[k].base == tasks) {
            if (home.pid > 0) reexec_put(out, "f.home", frame_fields, REEXEC_COUNT(frame_fields), &home);
            if (locker.pid > 0) reexec_put(out, "f.locker", frame_fields, REEXEC_COUNT(frame_fields), &locker);
            if (view_locker.pid > 0) reexec_put(out, "f.view_locker", frame_fields, REEXEC_COUNT(frame_fields), &view_locker);
        }
    }
    apps_reexec_save(out);
}

static int reexec_env_fd(const char *env)
{
    if (!env || !isdigit((unsigned char)*env)) return -1;
    char *end;
    long fd = strtol(env, &end, 10);
    return fd <= INT_MAX && !*end ? (int)fd : -1;
}

/* The record named by LOCACHY_REEXEC_FD: its lines after the version line,
 * NUL-terminated and the memfd closed; or NULL with why, the memfd left open
 * for the binary this one replaced. Nothing else is touched first. */
static char *reexec_open(const char *env, char *why, size_t size)
{
    int fd = reexec_env_fd(env);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0 || st.st_size <= 0 ||
        st.st_size > REEXEC_MAX_BYTES) {
        snprintf(why, size, "%s=%s names no state record", REEXEC_ENV, env);
        return NULL;
    }
    char *map = base_memfd_map_sealed(fd, (size_t)st.st_size, F_SEAL_WRITE, 0);
    char *text = map ? malloc((size_t)st.st_size + 1) : NULL;
    if (!text) {
        snprintf(why, size, "cannot read the state record: %s", strerror(errno));
        if (map) munmap(map, (size_t)st.st_size);
        return NULL;
    }
    memcpy(text, map, (size_t)st.st_size);
    text[st.st_size] = '\0';
    munmap(map, (size_t)st.st_size);
    int version = 0;
    if (sscanf(text, REEXEC_MAGIC " %d", &version) != 1 || version < REEXEC_VERSION_MIN || version > REEXEC_VERSION_WIDE) {
        snprintf(why, size, "state record version %d; this process 1 reads %d to %d", version, REEXEC_VERSION_MIN,
                 REEXEC_VERSION_WIDE);
        free(text);
        return NULL;
    }
    close(fd);
    return text;
}

static void reexec_apply(char *text)
{
    char *save;
    if (!strtok_r(text, "\n", &save)) return;
    for (char *object; (object = strtok_r(NULL, "\n", &save));) {
        char *value = strchr(object, '=');
        if (!value) continue;
        *value++ = '\0';
        char *key = strrchr(object, '.');
        if (!key) continue;
        *key++ = '\0';
        int a, b;
        char extra;
        if (!strcmp(object, "g")) {
            if (!reexec_get(key, value, reexec_globals, REEXEC_COUNT(reexec_globals), NULL))
                for (size_t i = 0; i < REEXEC_COUNT(reexec_blank); i++) {
                    if (strcmp(key, reexec_blank[i].key)) continue;
                    blank_state &= ~reexec_blank[i].bit;
                    if (strtol(value, NULL, 10)) blank_state |= reexec_blank[i].bit;
                    break;
                }
            continue;
        }
        if (apps_reexec_line(object, key, value)) continue;
        size_t sv;
        if (sscanf(object, "sv.%zu%c", &sv, &extra) == 1) {
            /* Writers number their live services consecutively. Do not allocate for sparse indices. */
            struct rx_service *r = sv <= rx.nservices ? rx_service_at(sv) : NULL;
            if (r) reexec_get(key, value, service_fields, REEXEC_COUNT(service_fields), r);
            continue;
        }
        struct frame *f = !strcmp(object, "f.home") ? &home : !strcmp(object, "f.locker") ? &locker :
                          !strcmp(object, "f.view_locker") ? &view_locker :
                          sscanf(object, "f.%d.%d%c", &a, &b, &extra) == 2 && a >= 0 && a < MAX_TASKS && b >= 0 &&
                          b < MAX_DEPTH ? &tasks[a].f[b] : NULL;
        if (f) reexec_get(key, value, frame_fields, REEXEC_COUNT(frame_fields), f);
        else for (size_t i = 0; i < REEXEC_COUNT(reexec_objects); i++) {
            size_t prefix = strlen(reexec_objects[i].prefix);
            if (strncmp(object, reexec_objects[i].prefix, prefix) ||
                sscanf(object + prefix, "%d%c", &a, &extra) != 1 || a < 0 || a >= reexec_objects[i].slots) continue;
            void *slot = (char *)reexec_objects[i].base + a * reexec_objects[i].stride;
            if (reexec_get(key, value, reexec_objects[i].fields, reexec_objects[i].count, slot) && reexec_objects[i].used && a >= *reexec_objects[i].used)
                *reexec_objects[i].used = a + 1;
            break;
        }
    }
}

/* Read the running swap state; the first non-zram device is used only
 * when a handover fails and the normal boot state is unavailable. */
static void swaps_read(char *disk, size_t size)
{
    char swaps[2048], *save;
    if (base_read_text("/proc/swaps", swaps, sizeof swaps) <= 0) return;
    zram_active = strstr(swaps, "/dev/zram0") != NULL;
    if (!disk || !strtok_r(swaps, "\n", &save)) return;
    for (char *line = strtok_r(NULL, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char dev[64];
        if (sscanf(line, "%63s", dev) == 1 && strncmp(dev, "/dev/zram", 9)) {
            base_copy_z(disk, size, dev);
            break;
        }
    }
}

/*
 * Updates take effect by themselves. When a system job has ended, and on
 * power.sock's "update-scan", a child of process 1 looks at /proc for
 * processes running replaced files (stale_scan), at the kernel the boot target
 * names (stale_kernel), and at whether the installed process 1 differs from
 * this one, and writes what it found on a pipe. Process 1 sorts the processes
 * by the cgroups it names: a service whose files changed restarts at once
 * (the retire and start path: SIGTERM to its session, as when rc.conf changes
 * it), home once no screen here shows it; the person's programs are only
 * listed; a changed process 1 replaces itself in place (execve) once no
 * transient step is in flight; a changed kernel, or a changed service declared
 * live_restart_NAME="0", waits until nothing of the person's is open, then the
 * machine restarts by kexec or the firmware. Nothing is killed for it. The state, what it waits for and why
 * are in UPDATE_STATE_FILE. Blockers are looked at again after the events of
 * process 1's loop (a child, a control message, a job's or a cgroup's
 * change), never by asking a client.
 */
#define UPDATE_REEXEC_GAP_MS 10000 /* between two replacements of process 1 */
#define UPDATE_SCAN_MS 30000       /* a file system that does not answer stalls the scan */

/* What a process running replaced files is, by its cgroup: KEY is the first
 * component ("/svc-NAME", "/pN", "/app_NAME"), the second too under the SSH
 * and compute parents. Anything else (process 1's own cgroup included) is
 * the service whose main process is the process or one of its parents (a
 * service's helper in a cgroup of its own, such as an SSH listener), else its
 * own first component, or "" in process 1's own: its helpers, left alone. */
static void update_key(pid_t pid, const char *cgroup, char *out, size_t size)
{
    static const char *const parents[] = { SSH_PARENT, COMPUTE_PARENT };
    size_t len = cgroup[0] == '/' ? 1 + strcspn(cgroup + 1, "/") : 0;
    for (size_t i = 0; i < sizeof parents / sizeof *parents; i++)
        if (len == strlen(parents[i]) && !strncmp(cgroup, parents[i], len) && cgroup[len] == '/')
            len += 1 + strcspn(cgroup + len + 1, "/");
    snprintf(out, size, "%.*s", (int)len, cgroup);
    if (pid == 1) { out[0] = '\0'; return; }
    if (!strncmp(out, "/svc-", 5) || !strncmp(out, "/app_", 5) || !strcmp(out, SSH_SESSIONS) ||
        !strncmp(out, COMPUTE_PARENT "/", sizeof COMPUTE_PARENT) ||
        (out[0] == '/' && out[1] == 'p' && out[2] && strspn(out + 2, "0123456789") == strlen(out + 2)))
        return;
    struct base_proc_stat stat;
    for (int hops = 0; pid > 1 && hops < 64; hops++, pid = stat.parent) {
        for (size_t i = 0; i < nservices; i++)
            if (services[i].pid == pid) { snprintf(out, size, "/svc-%s", services[i].name); return; }
        char path[64];
        snprintf(path, sizeof path, PROC_ROOT "/%d/stat", (int)pid);
        if (base_proc_stat(AT_FDCWD, path, &stat) < 0 || stat.parent == pid) break;
    }
    if (len <= 1) out[0] = '\0';
}

struct scan_report { int fd, n; char seen[64][96]; };

static int scan_each(void *arg, pid_t pid, const char *cgroup, const char *path)
{
    struct scan_report *r = arg;
    char key[96];
    update_key(pid, cgroup, key, sizeof key);
    if (!key[0]) return 0;
    for (int i = 0; i < r->n; i++) if (!strcmp(r->seen[i], key)) return 0;
    if (r->n < 64) base_copy_z(r->seen[r->n++], sizeof r->seen[0], key);
    dprintf(r->fd, "stale %s %.*s\n", key, (int)strcspn(path, "\n"), path);
    return 0;
}

/* The scan child: "kernel RC ERRNO RUNNING INSTALLED", "init RC ERRNO",
 * "stale KEY PATH" once per KEY, "end COUNT ERRNO". */
static int update_scan(void *arg)
{
    (void)arg;
    const int fd = STDOUT_FILENO;
    char installed[96] = "";
    struct utsname u;
    errno = 0;
    int kernel = stale_kernel(LOCACHY_BOOT_TARGET, installed, sizeof installed), error = errno;
    dprintf(fd, "kernel %d %d %s %s\n", kernel, kernel < 0 ? error : 0, uname(&u) == 0 ? u.release : "-",
            installed[0] ? installed : "-");
    errno = 0;
    int same = base_files_equal(INIT_EXE, INIT_PATH);
    dprintf(fd, "init %d %d\n", same < 0 ? -1 : !same, same < 0 ? errno : 0);
    static struct scan_report report; /* the child's own copy */
    report = (struct scan_report){ .fd = fd };
    errno = 0;
    int n = stale_scan(PROC_ROOT, scan_each, &report);
    dprintf(fd, "end %d %d\n", n, n < 0 ? errno : 0);
    return 0;
}

struct update_exec_args { enum update_child kind; char *const *argv; };

static int update_exec(void *arg)
{
    const struct update_exec_args *cmd = arg;
    char *const *argv = cmd->argv;
    /* Keep kexec's temporary kernel and initramfs off the host's /tmp. */
    if (cmd->kind == UPDATE_CHILD_KEXEC &&
        (unshare(CLONE_NEWNS) < 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0 ||
         mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") < 0))
        dprintf(STDERR_FILENO, "no /tmp of its own: %s\n", strerror(errno));
    execv(argv[0], argv);
    dprintf(STDERR_FILENO, "cannot run %s: %s\n", argv[0], strerror(errno));
    return 127;
}

static int update_child_start(enum update_child kind, char *const argv[], int max_ms)
{
    sigset_t none;
    sigemptyset(&none);
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + max_ms };
    struct update_exec_args cmd = { kind, argv };
    const struct base_child_spec spec = {
        .entry = argv ? update_exec : update_scan, .entry_arg = &cmd, .mask = &none,
        .flags = BASE_CHILD_MERGE_ERR | BASE_CHILD_DEFAULT_NULL | BASE_CHILD_CLOSE_FDS,
        .deadline = &deadline, .out = { .buf = upd.child_out, .cap = sizeof upd.child_out },
    };
    if (base_child_start(&upd.child, &spec) < 0) return -1;
    upd.child.spec.entry_arg = NULL;
    upd.child.spec.mask = NULL;
    upd.child_kind = kind;
    return 0;
}

static void __attribute__((format(printf, 1, 2))) update_fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(upd.error, sizeof upd.error, fmt, ap);
    va_end(ap);
    upd.state = UPDATE_FAILED;
    upd.dirty = 1;
    say("init: update: %s", upd.error);
}

/* The boot target's lines (conf_kv_read; locachy-boot writes them). */
struct boot_target { char uki[256], cmdline[1024], kexec[4], reason[192]; };

static void boot_target_line(const char *key, const char *value, void *arg)
{
    struct boot_target *t = arg;
    char *field = !strcmp(key, "uki") ? t->uki :
                  !strcmp(key, "cmdline") ? t->cmdline : !strcmp(key, "kexec") ? t->kexec :
                  !strcmp(key, "kexec_reason") ? t->reason : NULL;
    size_t size = field == t->uki ? sizeof t->uki :
                  field == t->cmdline ? sizeof t->cmdline : field == t->kexec ? sizeof t->kexec : sizeof t->reason;
    if (field) base_copy_z(field, size, value);
}

/* The names locachy-boot gave the installed image (the boot target's) and the one this system was started from
 * (locachy.image= on their command lines); "" for an image of the release before names, or none. */
static void image_names(char installed[64], char running[64])
{
    struct boot_target t = { 0 };
    char cmdline[4096] = "";
    conf_kv_read(LOCACHY_BOOT_TARGET, boot_target_line, &t);
    if (running && base_read_text(PROC_ROOT "/cmdline", cmdline, sizeof cmdline) < 0) cmdline[0] = '\0';
    const char *lines[] = { t.cmdline, cmdline };
    char *dest[] = { installed, running };
    for (size_t i = 0; i < sizeof dest / sizeof *dest && dest[i]; i++) {
        const char *at = strstr(lines[i], IMAGE_NAME);
        snprintf(dest[i], 64, "%.*s", at ? (int)strcspn(at, " \n") : 0, at ? at : "");
    }
}

/* A person went back to the previous image, or the firmware could not start the installed one: this system then
 * neither goes over to that one nor to its process 1 by itself, until an update has made another (upd.avoided:
 * the installed image's name at this start, when it was not the one started). 1 when held back (error set). */
static int update_held(void)
{
    char installed[64];
    if (!upd.avoided[0]) return 0;
    image_names(installed, NULL);
    if (strcmp(installed, upd.avoided)) { upd.avoided[0] = '\0'; return 0; }
    snprintf(upd.error, sizeof upd.error, "this system was started from another boot image than the installed one, "
             "and stays on it until you restart or update");
    return 1;
}

static void update_start(void)
{
    char running[64], release[96], mark[128];
    image_names(upd.avoided, running);
    if (!strcmp(upd.avoided, running)) upd.avoided[0] = '\0';
    if (update_held()) { upd.state = UPDATE_FAILED; upd.checked = 1; say("init: update: %s", upd.error); return; }
    /* For the last release's process 1, in the previous image: it does not go over to the release named here. */
    if (!running[0] || base_target_release(LOCACHY_BOOT_TARGET, release, sizeof release) < 0) return;
    int len = snprintf(mark, sizeof mark, "release=%s\n", release);
    if (conf_write_atomic(KERNEL_SWAP_MARK, mark, (size_t)len, 0644) < 0)
        say("init: cannot write %s: %s", KERNEL_SWAP_MARK, strerror(errno));
}

/* The last release's process 1, in the previous image, asks whether it may be replaced: not in a system that was
 * started when the installed image was there already. */
static int check_reexec(void)
{
    char installed[64], running[64];
    struct stat st;
    image_names(installed, running);
    if (installed[0] && !running[0] && stat(LOCACHY_BOOT_TARGET, &st) == 0 && st.st_mtime < time(NULL) - (time_t)uptime()) {
        puts("this system was started from the boot image before; it takes effect at the next restart");
        return 1;
    }
    printf(REEXEC_MAGIC " %d %d\n", REEXEC_VERSION_MIN, REEXEC_VERSION_WIDE);
    return 0;
}

/* How the machine restarts: kexec into the boot target's image with its
 * command line, unless kernel_swap is reboot, the boot target says kexec
 * cannot keep the disk's automatic unlock, names no image or no command line,
 * or kexec is not installed: then the firmware (method_reason says why). */
static void update_method(void)
{
    struct boot_target t = { 0 };
    int read = strcmp(kernel_swap, "reboot") ? conf_kv_read(LOCACHY_BOOT_TARGET, boot_target_line, &t) : 0;
    char *why = upd.method_reason;
    size_t size = sizeof upd.method_reason;
    if (strcmp(upd.uki, t.uki)) upd.kexec_failed[0] = '\0';
    base_copy_z(upd.uki, sizeof upd.uki, t.uki);
    base_copy_z(upd.cmdline, sizeof upd.cmdline, t.cmdline);
    if (!strcmp(kernel_swap, "reboot")) snprintf(why, size, "kernel_swap is reboot");
    else if (read < 0) snprintf(why, size, "cannot read " LOCACHY_BOOT_TARGET ": %s", strerror(errno));
    else if (strcmp(t.kexec, "1") != 0) snprintf(why, size, "%s", t.reason[0] ? t.reason : "the boot target does not allow kexec");
    else if (!t.uki[0] || access(t.uki, R_OK) != 0) {
        if (!t.uki[0] || errno == ENOENT) snprintf(why, size, "the boot target's image %s is not there", t.uki);
        else snprintf(why, size, "cannot read the boot target's image %s: %s", t.uki, strerror(errno));
    } else if (!t.cmdline[0]) snprintf(why, size, "the boot target has no kernel command line yet");
    else if (access(KEXEC, X_OK) != 0) {
        if (errno == ENOENT) snprintf(why, size, KEXEC " is not installed");
        else snprintf(why, size, "cannot run " KEXEC ": %s", strerror(errno));
    } else base_copy_z(why, size, upd.kexec_failed);
}

static void update_scan_done(int ok, const char *status, double now)
{
    int kernel = 0, init_stale = 0, ended = 0;
    upd.nprograms = 0;
    upd.written[0] = '\0'; /* always refresh UPDATE_STATE mtime after a completed scan */
    upd.kernel[0] = upd.restart_why[0] = upd.error[0] = upd.method_reason[0] = upd.kexec_failed[0] = '\0';
    if (!upd.carried) upd.restarted[0] = '\0';
    upd.carried = 0;
    for (char *line = upd.child_out, *next; line && *line; line = next) {
        if ((next = strchr(line, '\n')) != NULL) *next++ = '\0';
        int rc, err, n;
        char running[96], installed[96];
        if (sscanf(line, "kernel %d %d %95s %95s", &rc, &err, running, installed) == 4) {
            if (rc == 1) {
                kernel = 1;
                snprintf(upd.kernel, sizeof upd.kernel, "%s %s", running, installed);
            } else if (rc < 0 && err != ENOENT) /* none yet: the kernel's state is unknown, no failure */
                snprintf(upd.error, sizeof upd.error, "cannot tell which kernel the next start boots: %s", strerror(err));
        } else if (sscanf(line, "init %d %d", &rc, &err) == 2) {
            init_stale = rc == 1;
            if (rc < 0) snprintf(upd.error, sizeof upd.error, "cannot compare process 1 with " INIT_PATH ": %s", strerror(err));
        } else if (!strncmp(line, "stale ", 6)) {
            char *key = line + 6, *path = strchr(key, ' ');
            if (!path) continue;
            *path++ = '\0';
            char cgroup[sizeof upd.programs[0].cgroup];
            const char *name = NULL;
            snprintf(cgroup, sizeof cgroup, CGROUP "%s", key);
            if (!strncmp(key, "/svc-", 5)) {
                struct service *s = NULL;
                for (size_t i = 0; i < nservices && !s; i++) if (!strcmp(services[i].name, key + 5)) s = &services[i];
                if (!s || s->state != SERVICE_RUNNING) continue;
                if (!s->live) {
                    if (!upd.restart_why[0]) snprintf(upd.restart_why, sizeof upd.restart_why, "service:%s", s->name);
                    continue;
                }
                if (strcmp(update_apply, "off")) {
                    say("init: update: service %s runs replaced files (%s): restarting it", s->name, path);
                    service_stop(s, now);
                    s->state = SERVICE_RETIRING_WANTED;
                    size_t used = strlen(upd.restarted);
                    if (!token_in_list(upd.restarted, s->name))
                        snprintf(upd.restarted + used, sizeof upd.restarted - used, "%s%s", used ? "," : "", s->name);
                    continue;
                }
                name = s->name;
            } else if (!strncmp(key, "/app_", 5)) name = key + 5;
            else if (!strcmp(key, SSH_SESSIONS)) name = "ssh";
            else if (!strncmp(key, COMPUTE_PARENT "/", sizeof COMPUTE_PARENT)) {
                /* The service itself is only named: started again, it would
                 * start the autostart environments a person has stopped. */
                name = key + sizeof COMPUTE_PARENT;
                if (!strcmp(name, "service")) name = "compute";
                else if (!compute_env_entry(name)) continue;
            } else {
                int at = 0;
                for (struct frame *f; !name && (f = frame_next(&at));)
                    if (f->pid > 0 && !strcmp(f->cgroup, cgroup)) name = f->name;
            }
            if (!name) { say("init: update: %s (cgroup %s) runs replaced files; nothing restarts it", path, key); continue; }
            if (upd.nprograms == UPDATE_PROGRAMS) continue;
            int i = 0;
            while (i < upd.nprograms && strcmp(upd.programs[i].cgroup, cgroup)) i++;
            if (i != upd.nprograms) continue;
            base_copy_z(upd.programs[upd.nprograms].name, sizeof upd.programs[0].name, name);
            base_copy_z(upd.programs[upd.nprograms++].cgroup, sizeof upd.programs[0].cgroup, cgroup);
        } else if (sscanf(line, "end %d %d", &n, &err) == 2) {
            ended = 1;
            if (n < 0) snprintf(upd.error, sizeof upd.error, "the update check failed: %s", strerror(err));
        }
    }
    if (!ok && !ended)
        snprintf(upd.error, sizeof upd.error, "the update check did not finish (%s)", status);
    if (kernel) snprintf(upd.restart_why, sizeof upd.restart_why, "kernel");
    upd.state = upd.restart_why[0] ? UPDATE_WAITING_RESTART : init_stale ? UPDATE_WAITING_INIT :
                upd.error[0] ? UPDATE_FAILED : upd.nprograms ? UPDATE_SERVICES : UPDATE_IDLE;
    if (upd.state == UPDATE_WAITING_RESTART) update_method();
    if ((upd.state == UPDATE_WAITING_RESTART || upd.state == UPDATE_WAITING_INIT) && update_held()) upd.state = UPDATE_FAILED;
    say("init: update check: %s%s%s%s%s%s", upd.restart_why[0] ? "restart for " : init_stale ? "process 1 replaced" : "done",
        upd.restart_why, upd.restarted[0] ? "; restarted " : "", upd.restarted, upd.error[0] ? "; " : "", upd.error);
}

struct blockers { char text[1024]; size_t len; int n; };

static void blocker(void *ctx, const char *kind, const char *name)
{
    struct blockers *b = ctx;
    int w = snprintf(b->text + b->len, sizeof b->text - b->len, "%s%s:%s", b->n ? "," : "", kind, name);
    if (w > 0 && (size_t)w < sizeof b->text - b->len) b->len += (size_t)w;
    b->n++;
}

/* Visit compute's user environments for blocker sampling or event watches. */
static void compute_cgroups(struct blockers *blockers, int watch)
{
    const struct compute_probe_paths p = compute_paths();
    DIR *d = opendir(p.cgroup_root);
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (!compute_env_entry(e->d_name)) continue;
        struct compute_activity act;
        if (compute_activity_probe(&p, e->d_name, &act) < 0) continue;
        if (watch >= 0) compute_activity_watch(&p, e->d_name, &act, watch);
        if (blockers && act.busy_restart) {
            char name[192], detail[96];
            compute_activity_summary(&act, 0, detail, sizeof detail);
            if (act.structured && detail[0]) snprintf(name, sizeof name, "%s (%s)", e->d_name, detail);
            else base_copy_z(name, sizeof name, e->d_name);
            blocker(blockers, "compute", name);
        }
    }
    if (d) closedir(d);
}

/* What holds a step back. A running system job holds both. Replacing
 * process 1 waits only for its own steps in flight (a handover of screens or
 * input, a service restarting, the lock starting, a sleep or restart asked
 * for); a full restart waits for the person's open things. */
static void update_blockers(struct blockers *b, int restart)
{
    *b = (struct blockers){ .len = 0 };
    snapshot_jobs();
    if (power_jobs.count != 0) {
        char id[16];
        snprintf(id, sizeof id, "%d", power_jobs.id);
        blocker(b, "job", power_jobs.count < 0 ? "unknown" : power_jobs.kind[0] ? power_jobs.kind : id);
    }
    if (restart) {
        for (int i = 0; i < MAX_TASKS; i++)
            if (tasks[i].depth > 0 && !tasks[i].f[0].shared_display && !link_program(&tasks[i].f[0]))
                blocker(b, "program", tasks[i].f[0].name);
        apps_open_each(blocker, b);
        if (cgroup_populated(CGROUP SSH_SESSIONS "/cgroup.events")) blocker(b, "ssh", "sessions");
        compute_cgroups(b, -1);
        return;
    }
    if (arrange_pending || handoff_deadline >= 0 || (display_pending && display_refresh_at >= 0) || apps_busy() ||
        pending_seat_window || lid_ext_deadline > 0)
        blocker(b, "handover", "display");
    if (shutdown_how >= 0 || restart_asked) blocker(b, "handover", "restart");
    int at = 0;
    for (struct frame *f; (f = frame_next(&at));)
        if (f->pid > 0 && (f->release_deadline > 0 || f->stop_deadline > 0 || f->reaped)) blocker(b, "handover", f->name);
    for (size_t i = 0; i < nservices; i++)
        if (services[i].state == SERVICE_RETIRING_WANTED && (services[i].pid > 0 || services[i].tree > 0))
            blocker(b, "handover", services[i].name);
    if (locked == LOCK_STARTING || locked == LOCK_RETRY) blocker(b, "lock", "starting");
    if (pending_sleep != SLEEP_NONE) blocker(b, "lock", "sleep");
}

static void update_publish(const struct blockers *b)
{
    char programs[UPDATE_PROGRAMS * 50] = "", text[sizeof upd.written];
    size_t used = 0;
    for (int i = 0; i < upd.nprograms && used < sizeof programs; i++)
        used += (size_t)snprintf(programs + used, sizeof programs - used, "%s%s", i ? "," : "", upd.programs[i].name);
    int restart = upd.state == UPDATE_WAITING_RESTART || upd.state == UPDATE_SWAPPING;
    const char *state = upd.state >= UPDATE_IDLE && upd.state <= UPDATE_FAILED ? base_update_step_names[upd.state] : base_update_step_names[UPDATE_FAILED];
    int len = snprintf(text, sizeof text,
                       "state=%s\nrestarted=%s\nstale_programs=%s\n%s%s%s%s%s%s%s%s%sblockers=%s\nerror=%s\n",
                       state, upd.restarted, programs,
                       upd.kernel[0] ? "kernel=" : "", upd.kernel, upd.kernel[0] ? "\n" : "",
                       restart ? "restart_why=" : "", restart ? upd.restart_why : "", restart ? "\n" : "",
                       !restart ? "" : upd.method_reason[0] ? "method=reboot\nmethod_reason=" : "method=kexec\nmethod_reason=",
                       restart ? upd.method_reason : "", restart ? "\n" : "", b ? b->text : "", upd.error);
    if (len < 0 || (size_t)len >= sizeof text || !strcmp(text, upd.written)) return;
    if (conf_write_atomic(UPDATE_STATE, text, (size_t)len, 0644) < 0) {
        say("init: cannot write %s: %s", UPDATE_STATE, strerror(errno));
        return;
    }
    memcpy(upd.written, text, (size_t)len + 1);
}

/* While programs on replaced files are listed or a full restart waits: one
 * inotify on the cgroups whose end it waits for (applications, SSH sessions,
 * compute environments), built again after each event of it. */
static void update_watch_sync(void)
{
    const struct base_watch_spec more[] = {
        { CGROUP SSH_PARENT, IN_CREATE | IN_DELETE | IN_ONLYDIR },
        { CGROUP SSH_SESSIONS "/cgroup.events", IN_MODIFY | IN_DELETE_SELF },
        { COMPUTE_CGROUP_ROOT, IN_CREATE | IN_DELETE | IN_ONLYDIR },
    };
    if (upd.watch >= 0) close(upd.watch);
    upd.watch = -1;
    if (upd.state != UPDATE_WAITING_RESTART && !upd.nprograms) return;
    if ((upd.watch = apps_display_watch_open()) < 0) {
        say("init: update: cannot watch the cgroups: %s; looking again at the next event", strerror(errno));
        return;
    }
    for (size_t i = 0; i < sizeof more / sizeof *more; i++)
        if (inotify_add_watch(upd.watch, more[i].path, more[i].mask) < 0 && errno != ENOENT)
            say("init: update: cannot watch %s: %s", more[i].path, strerror(errno));
    compute_cgroups(NULL, upd.watch);
}

/* Replace process 1 in place; running services (including those that moved
 * into cgroups of their own) cross in the state record (sv.*). */
static void update_reexec(void)
{
    char *text = NULL;
    size_t len = 0;
    FILE *out = open_memstream(&text, &len);
    nhanded = 0;
    handed_short = 0;
    if (!out) { update_fail("cannot write the state record: %s", strerror(errno)); return; }
    reexec_save(out);
    int bad = ferror(out);
    bad |= fclose(out) != 0;
    int memfd = bad || handed_short || len > REEXEC_MAX_BYTES ? -1 : base_memfd_sealed("locachy-reexec", len, text);
    int error = bad || handed_short ? ENOMEM : len > REEXEC_MAX_BYTES ? EFBIG : errno;
    free(text);
    if (memfd < 0) { update_fail("cannot hand the state over: %s", strerror(error)); return; }
    int old = open("/proc/self/exe", O_RDONLY);
    if (old < 0) {
        update_fail("cannot keep the running process 1 for fallback: %s", strerror(errno));
        close(memfd);
        return;
    }
    char record_fd[16], old_fd[16];
    snprintf(record_fd, sizeof record_fd, "%d", memfd);
    snprintf(old_fd, sizeof old_fd, "%d", old);
    if (setenv(REEXEC_ENV, record_fd, 1) < 0 || setenv(REEXEC_EXE_ENV, old_fd, 1) < 0 ||
        fcntl(memfd, F_SETFD, 0) < 0) {
        update_fail("cannot hand the state over: %s", strerror(errno));
    } else {
        size_t i = 0;
        for (; i < nhanded && fcntl(handed[i], F_SETFD, 0) == 0; i++) { }
        if (i == nhanded) {
            say("init: update: process 1 replaces itself with " INIT_PATH " (%zu bytes of state, %zu descriptors)", len, nhanded + 1);
            execv(INIT_PATH, (char *[]){ INIT_PATH, NULL });
            update_fail("cannot run " INIT_PATH ": %s", strerror(errno));
        } else update_fail("cannot pass descriptor %d to process 1: %s", handed[i], strerror(errno));
        while (i) fcntl(handed[--i], F_SETFD, FD_CLOEXEC);
    }
    unsetenv(REEXEC_ENV);
    unsetenv(REEXEC_EXE_ENV);
    close(old);
    close(memfd);
}

/* Pump the pipes and deadline without waiting on any child. */
static int update_child_step(double now, const struct pollfd *fds, size_t n)
{
    struct base_child *c = &upd.child;
    int status = c->status;
    if (c->reaped && c->phase != BC_DONE) {
        /* SIGCHLD can win the race with the output fds. Pump the pipes once
         * but suppress the driver's waitpid/kill: that PID is no longer ours. */
        struct pollfd tail[BASE_CHILD_POLL_MAX];
        size_t count = base_child_pollfds(c, tail, NULL);
        for (size_t i = 0; i < count; i++) tail[i].revents = POLLIN;
        c->phase = BC_TERM_SENT;
        c->phase_until = INT64_MAX;
        (void)base_child_step(c, tail, count);
        base_child_close(c); /* already reaped */
    } else {
        if (base_child_step(c, fds, n) == 0) return 0;
        status = c->status;
    }
    int killed = c->error == ETIMEDOUT;
    int ok = !c->error && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (killed && !c->reaped)
        say("init: update: child %d does not end after SIGKILL; left behind", (int)c->pid);
    else if (c->error && !killed)
        say("init: update: cannot read child output: %s", strerror(c->error));
    char why[64];
    if (killed) snprintf(why, sizeof why, "it did not finish in time");
    else if (WIFSIGNALED(status)) snprintf(why, sizeof why, "signal %d", WTERMSIG(status));
    else snprintf(why, sizeof why, "status %d", WEXITSTATUS(status));
    if (c->error && !killed && !c->out_len)
        snprintf(upd.child_out, sizeof upd.child_out, "cannot prepare its descriptors: %s", strerror(c->error));
    enum update_child kind = upd.child_kind;
    upd.child_kind = UPDATE_CHILD_NONE;
    upd.dirty = 1;
    struct blockers b;
    char *said = upd.child_out;
    if (kind != UPDATE_CHILD_SCAN) {
        size_t len = strlen(said);
        while (len && (said[len - 1] == '\n' || said[len - 1] == '\r')) said[--len] = '\0';
        char *last = strrchr(said, '\n');
        if (last) said = last + 1;
    }
    if (kind == UPDATE_CHILD_SCAN) {
        upd.checked = 1;
        if (killed) update_fail("the update check did not finish (a file system did not answer)");
        else update_scan_done(ok, why, now);
        update_watch_sync();
    } else if (kind == UPDATE_CHILD_CHECK) {
        int min = 0, max = 0, version = reexec_version();
        const char *at = strstr(upd.child_out, REEXEC_MAGIC " ");
        if (!ok || !at || sscanf(at + sizeof REEXEC_MAGIC, "%d %d", &min, &max) != 2)
            update_fail("the new process 1 (" INIT_PATH ") did not run: %s%s%s", why,
                        *said ? ": " : "", said);
        else if (version < min || version > max)
            update_fail("the new process 1 reads state records %d to %d, this one writes %d: it takes effect at the next restart",
                        min, max, version);
        else if (update_blockers(&b, 0), !b.n) update_reexec();
    } else if (kind == UPDATE_CHILD_KEXEC) {
        if (!ok) {
            snprintf(upd.kexec_failed, sizeof upd.kexec_failed, "kexec could not load %.110s: %.110s", upd.uki,
                     *said ? said : why);
            base_copy_z(upd.method_reason, sizeof upd.method_reason, upd.kexec_failed);
            say("init: update: %s", upd.method_reason);
        }
        update_blockers(&b, 1);
        if (b.n) {
            say("init: update: %s opened meanwhile; the restart waits", b.text);
            upd.state = UPDATE_WAITING_RESTART;
            update_watch_sync();
            update_publish(&b);
        } else {
            say("init: update: restarting %s", ok ? "by kexec" : "through the firmware");
            update_publish(NULL);
            shutdown_request(ok ? RB_KEXEC : RB_AUTOBOOT, 0, -1);
        }
    }
    return 1;
}

/* Once per pass of process 1's loop: the update's child, a scan asked for,
 * and, after events that can change them, the blockers of the step waited
 * for, the state file, and the step itself. 1 when its child ended. */
static int update_tick(double now)
{
    if (upd.child_kind != UPDATE_CHILD_NONE) return update_child_step(now, NULL, 0);
    if (!rooted || shutdown_how >= 0 || !upd.dirty) return 0;
    upd.dirty = 0;
    if (upd.scan_due) {
        upd.scan_due = 0;
        if (update_child_start(UPDATE_CHILD_SCAN, NULL, UPDATE_SCAN_MS) < 0)
            update_fail("cannot start the update check: %s", strerror(errno));
        return 0;
    }
    int listed = upd.nprograms > 0;
    for (int i = 0; i < upd.nprograms;) {
        char events[sizeof upd.programs[0].cgroup + 16];
        snprintf(events, sizeof events, "%s/cgroup.events", upd.programs[i].cgroup);
        if (!cgroup_populated(events)) { upd.programs[i] = upd.programs[--upd.nprograms]; continue; }
        /* Nobody closes home, so it would stay the old one for good: it starts again once no screen here shows it. */
        if (!strcmp(upd.programs[i++].cgroup, home.cgroup) && !(home.screens & ~VIEW_BIT) && home.release_deadline <= 0 &&
            strcmp(update_apply, "off")) frame_stop(&home, "update");
    }
    if (upd.state == UPDATE_SERVICES && !upd.nprograms) upd.state = UPDATE_IDLE;
    if (listed && !upd.nprograms && upd.state != UPDATE_WAITING_RESTART) update_watch_sync();
    int waiting = upd.state == UPDATE_WAITING_INIT || upd.state == UPDATE_WAITING_RESTART;
    struct blockers b = { .len = 0 };
    if (waiting) update_blockers(&b, upd.state == UPDATE_WAITING_RESTART);
    if (upd.checked || upd.state != UPDATE_IDLE) update_publish(waiting ? &b : NULL);
    if (!waiting || b.n || strcmp(update_apply, "all") != 0) return 0;
    /* Nothing of the person's is open: the full restart. kexec loads the image while
     * everything still runs, so a failure leaves the system as it is. */
    if (upd.state == UPDATE_WAITING_RESTART) {
        upd.state = UPDATE_SWAPPING;
        upd.dirty = 1;
        update_method();
        if (!upd.method_reason[0]) {
            char option[sizeof upd.cmdline + 16];
            snprintf(option, sizeof option, "--command-line=%s", upd.cmdline);
            char *const argv[] = { KEXEC, "-s", "-l", upd.uki, option, NULL };
            say("init: update: nothing is open; loading %s for kexec", upd.uki);
            if (update_child_start(UPDATE_CHILD_KEXEC, argv, 60000) == 0) return 0;
            snprintf(upd.method_reason, sizeof upd.method_reason, "cannot start " KEXEC ": %s", strerror(errno));
        }
        say("init: update: nothing is open; restarting through the firmware (%s)", upd.method_reason);
        shutdown_request(RB_AUTOBOOT, 0, -1);
    } else if (now >= upd.reexec_at + UPDATE_REEXEC_GAP_MS || upd.reexec_at <= 0) {
        char *const argv[] = { INIT_PATH, "--check-reexec", NULL };
        if (update_child_start(UPDATE_CHILD_CHECK, argv, 2000) < 0)
            update_fail("cannot check the new process 1: %s", strerror(errno));
    }
    return 0;
}

/* The view's screen as the record has it: whoever is there keeps it. One that
 * did not come across whole is asked for again: its connection ends, and its
 * program begins anew. */
static void view_restore(void)
{
    const int i = view.client;
    if (i < 0) return;
    view_place(rx.view_task >= 0 && rx.view_task < MAX_TASKS && tasks[rx.view_task].depth > 0 ? &tasks[rx.view_task] : NULL);
    if (i < POWER_CLIENTS && power_fds[i] >= 0 && view.memfd >= 0 && view.event >= 0) return;
    say("init: the view's screen did not come across; ending its connection");
    if (i < POWER_CLIENTS) power_drop(i);
    else view_end();
}

/* The last release had the input alone as a bit of its own, for a hold it called 3. */
static void frame_restore(struct frame *f)
{
    if (f->screens & 1u << 31) f->screens = VIEW_BIT;
    if (f->holding > BASE_HOLD_BACKGROUND) f->holding = BASE_HOLD_BACKGROUND;
}

/* The new image takes over from the record (reexec_open): settings and
 * drivers first, then the record's lines, the screens as they were, the
 * places, and the services from their cgroups. */
static void reexec_restore(char *record)
{
    rooted = 1;
    read_settings();
    modules_start("");
    say("init: drivers ready at %.3f s", uptime());
    apps_init();
    reexec_apply(record);
    lock_grace_clamp();
    int adopted = screen_handover_adopt(rx.card, rx.outputs, rx.noutputs, BASE_FONT);
    if (adopted < 0) {
        say("init: the DRM card did not come across; opening the screens again");
        if (screen_open(BASE_FONT)) console_graphics();
    }
    screen_extended(1);
    screen_describe();
    sync_places();
    for (int i = 0; i < rx.nplaces; i++) {
        int t = rx.places[i].task;
        int at = rx.places[i].name[0] ? place_find(PLACE_NAME, rx.places[i].name) :
                 i < nplaces && !places[i].name[0] ? i : -1;
        if (at >= 0 && t >= 0 && t < MAX_TASKS && tasks[t].depth > 0) places[at].task = &tasks[t];
    }
    display_front = rx.front >= 0 && rx.front < MAX_TASKS && tasks[rx.front].depth > 0 ? &tasks[rx.front] : NULL;
    search_prev = rx.search >= 0 && rx.search < MAX_TASKS && tasks[rx.search].depth > 0 ? &tasks[rx.search] : NULL;
    view_restore();
    int at = place_find(PLACE_NAME, rx.focus);
    if (at >= 0) focus_place = at;
    if ((at = place_find(PLACE_NAME, rx.hover)) >= 0 && at != VIEW_PLACE) hover_place = at;
    at = 0;
    for (struct frame *f; (f = frame_next(&at));) {
        if (f->pid <= 0) continue;
        frame_restore(f);
        if (f->ctl < 0) {
            say("init: %s (pid %d) lost its control socket in the re-exec; ending it", f->name, (int)f->pid);
            frame_finish(f, FRAME_KILL, 0);
            if (f == &locker && locked) lock_retry();
            continue;
        }
        char events[96];
        snprintf(events, sizeof events, "%s/cgroup.events", f->cgroup);
        f->frozen = cgroup_frozen(events);
    }
    view_lock_start(); /* the image before may have had none */
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        task_trim(t);
        if (t->depth == 0) unplace(t);
    }
    /* After a re-exec: fold any v1 /svc-* cgroups not already named in sv.*
     * into rx.services, then adopt every verified live service (including
     * services that moved into cgroups of their own, such as jobs or docs). */
    {
        double now = base_monotonic_ms();
        DIR *d = opendir(CGROUP);
        for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
            if (strncmp(e->d_name, "svc-", 4) != 0 || strlen(e->d_name + 4) >= sizeof rx.services[0].name) continue;
            int seen = 0;
            for (size_t i = 0; i < rx.nservices && !seen; i++) seen = !strcmp(rx.services[i].name, e->d_name + 4);
            if (seen) continue;
            char path[sizeof CGROUP + NAME_MAX + 16];
            snprintf(path, sizeof path, CGROUP "/%s/cgroup.procs", e->d_name);
            struct rx_service r = { 0 };
            base_copy_z(r.name, sizeof r.name, e->d_name + 4);
            if (cgroup_procs_each(AT_FDCWD, path, adopt_service_member, &r) < 0 && errno != ENOENT)
                say("init: cannot inspect %s: %s", path, strerror(errno));
            if (r.pid || r.tree) {
                struct rx_service *slot = rx_service_at(rx.nservices);
                if (!slot) break;
                *slot = r;
            }
        }
        if (d) closedir(d);
        for (size_t i = 0; i < rx.nservices; i++) {
            const struct rx_service *r = &rx.services[i];
            if (!r->name[0] || (r->pid <= 0 && r->tree <= 0)) continue;
            struct base_proc_stat stat;
            char member_stat[64];
            int alive_pid = 0, alive_tree = 0;
            if (r->pid > 0) {
                snprintf(member_stat, sizeof member_stat, PROC_ROOT "/%d/stat", (int)r->pid);
                alive_pid = base_proc_stat(AT_FDCWD, member_stat, &stat) == 0 &&
                            stat.parent == getpid() && stat.session == r->pid;
            }
            if (!alive_pid && r->tree > 0) alive_tree = kill(-r->tree, 0) == 0 || errno != ESRCH;
            if (!alive_pid && !alive_tree) continue;
            struct service *s = NULL;
            for (size_t k = 0; k < nservices && !s; k++) if (!strcmp(services[k].name, r->name)) s = &services[k];
            if (!s) {
                struct service *p = nservices >= SIZE_MAX / sizeof *p - 1 ? NULL : realloc(services, (nservices + 1) * sizeof *p);
                if (!p) { say("init: cannot take over service %s: out of memory", r->name); continue; }
                services = p;
                s = &services[nservices++];
                *s = (struct service){ .state = SERVICE_RETIRING };
                base_copy_z(s->name, sizeof s->name, r->name);
            }
            s->tree = r->tree > 0 ? r->tree : r->pid;
            if (alive_pid) {
                s->pid = r->pid;
                if (s->state != SERVICE_RETIRING) s->state = SERVICE_RUNNING;
            } else s->kill_at = now + SERVICE_STOP_MS;
            say("init: service %s taken over (pid %d, session %d)", s->name, (int)s->pid, (int)s->tree);
        }
        free(rx.services);
        rx.services = NULL;
        rx.nservices = rx.service_capacity = 0;
    }
    swaps_read(NULL, 0);
    struct task *sh = shared_display_task(DISPLAY_LIVE);
    if (sh) {
        if (sh->f[0].display_ready) apps_display_ready();
        if ((desktop_watch = apps_display_watch_open()) < 0) desktop_forget(&sh->f[0], 0);
    }
    for (int i = 0; i < POWER_CLIENTS; i++) if (power_fds[i] < 0) power_drop(i); /* one that did not come across */
    if (adopted <= 0) display_changed("process 1 replaced itself", 0);
    display_sync_due = apps_publish_due = 1;
    upd.reexec_at = rx.reexec_at;
    upd.carried = upd.restarted[0] != '\0';
    upd.scan_due = upd.dirty = 1;
    state_flag(LOCK_STATE_FILE, locked != LOCK_UNLOCKED);
    state_flag(KEEP_AWAKE_STATE_FILE, keep_awake);
    say("init: took over: %d outputs (%s), %zu services, lock phase %d", rx.noutputs,
        adopted > 0 ? "unchanged" : "rescanning", nservices, (int)locked);
}

/* The record cannot be read: the binary this one replaced with the same
 * record, else a clean restart. Process 1 never exits. */
static void signal_event(int sig, void *arg)
{
    (void)arg;
    switch (sig) {
    case SIGCHLD: reap(); break;
    case SIGHUP:
        if (!rooted) break;
        char apply[sizeof update_apply], swap[sizeof kernel_swap];
        memcpy(apply, update_apply, sizeof apply);
        memcpy(swap, kernel_swap, sizeof swap);
        read_settings();
        /* Settings changed how updates take effect: check again, then act as they say. */
        if (strcmp(apply, update_apply) != 0 || strcmp(swap, kernel_swap) != 0) upd.scan_due = 1;
        upd.dirty = 1;
        tablet_probe_hardware(TABLET_PROBE_RELOAD);
        if (input_refresh() && !locked) input_seen();
        if (zram_enabled && !zram_active) zram_swap_set(1, NULL);
        else if (!zram_enabled && zram_active) zram_swap_set(0, "rc.conf zram=0");
        battery_check();
        apply_power_profile(1);
        break;
    case SIGINT: person_asked(RB_AUTOBOOT); break;
    case SIGTERM: case SIGUSR2: case SIG_POWEROFF_NOW: case SIG_REBOOT_NOW:
        shutdown_request(sig == SIGUSR2 || sig == SIG_POWEROFF_NOW ? RB_POWER_OFF : RB_AUTOBOOT,
                         sig == SIG_POWEROFF_NOW || sig == SIG_REBOOT_NOW, -1);
        break;
    }
}

int main(int argc, char **argv)
{
    /* A new binary proving it runs here, before it replaces process 1: the
     * record versions it reads, and nothing touched. */
    if (argc > 1 && strcmp(argv[1], "--check-reexec") == 0 && getpid() != 1) return check_reexec();
    double started = uptime();
    int kfd[MAX_KBD], reboot_s = 0, sleeptest_s = 0;
    struct sample measured = { 0 };
    static const int signals[] = { SIGCHLD, SIGHUP, SIGTERM, SIGINT, SIGUSR2, SIG_POWEROFF_NOW, SIG_REBOOT_NOW };
    sigemptyset(&handled);
    for (size_t i = 0; i < sizeof signals / sizeof *signals; i++) sigaddset(&handled, signals[i]);
    int sfd = base_signalfd_open(signals, sizeof signals / sizeof *signals, 1, NULL);
    if (sfd < 0) {
        int error = errno;
        sigprocmask(SIG_BLOCK, &handled, NULL);
        say("init: cannot open signal descriptor: %s", strerror(error));
    }
    reboot(RB_DISABLE_CAD);
    static const char *const env[][2] = {
        { "PATH", "/usr/local/sbin:/usr/local/bin:/usr/bin" }, { "HOME", "/root" },
        { "XDG_RUNTIME_DIR", "/run/user/0" }, { "LANG", "C.UTF-8" },
    };
    for (size_t i = 0; i < sizeof env / sizeof *env; i++) setenv(env[i][0], env[i][1], 1);

    /* Replaced in place (update_reexec): the record first, before anything
     * is touched; one that cannot be read goes to the binary this one
     * replaced, else to a clean restart. */
    const char *reexec_env = getpid() == 1 ? getenv(REEXEC_ENV) : NULL;
    char *record = NULL;
    if (reexec_env) {
        char why[192];
        int old = reexec_env_fd(getenv(REEXEC_EXE_ENV));
        record = reexec_open(reexec_env, why, sizeof why);
        unsetenv(REEXEC_EXE_ENV); /* pass the fallback only once */
        if (!record) {
            say("init: cannot take over from the previous process 1: %s", why);
            if (old >= 0) {
                int error;
                if (reexec_fd(old) < 0) error = errno;
                else {
                    extern char **environ;
                    say("init: running the previous process 1 from its descriptor");
                    syscall(SYS_execveat, old, "", (char *[]){ INIT_PATH, NULL }, environ, AT_EMPTY_PATH);
                    error = errno;
                }
                close(old);
                say("init: cannot run the previous process 1 from its descriptor: %s", strerror(error));
            } else say("init: no descriptor for the previous process 1 was handed over");
            say("init: restarting the computer cleanly");
            rooted = 1;
            base_copy_z(esp_dev, sizeof esp_dev, "/efi");
            swaps_read(swap_dev, sizeof swap_dev);
            shutdown_go(RB_AUTOBOOT);
            for (;;) pause();
        }
        if (old >= 0) close(old);
        unsetenv(REEXEC_ENV);
    }
    int takeover = record != NULL;
    if (!takeover) {
        mount_system_fs(0);
        if (base_write_file(AT_FDCWD, "/proc/sys/kernel/sysrq", "0") < 0)
            say("init: cannot disable kernel sysrq: %s", strerror(errno));
    }
    if ((console_vt = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0)
        say("init: /dev/tty0: %s", strerror(errno));
    else {
        if (ioctl(console_vt, KDSKBMODE, K_OFF) < 0) say("init: console keyboard off (K_OFF): %s", strerror(errno));
        if (ioctl(console_vt, VT_LOCKSWITCH, 1) < 0 && errno != ENOTTY && errno != EINVAL)
            say("init: console VT_LOCKSWITCH: %s", strerror(errno));
        tcflush(console_vt, TCIFLUSH);
    }
    const char *data = "(taken over)";
    if (record) {
        say("init: replaced in place at %.3f s", started);
        reexec_restore(record);
        free(record);
        goto running; /* past the initramfs, the root and the first screen */
    }
    say("init: started at %.3f s", started);
    prepare_boot_storage();
    unlock_luks();
    luks_only = policy_require_luks || luks_root_dev[0] != '\0';
    each_block_dev(check_resume_dev); /* does not return when a hibernated system resumes */
    winmaint_try_shrink();
    explicit_bzero(winmaint_luks_pass, sizeof winmaint_luks_pass);
    measure_phase("leave-initrd");
    if (coldplug_settled >= 0) { close(coldplug_settled); coldplug_settled = -1; }
    if (coldplug_pid > 0) {
        pid_t pid = coldplug_pid, r;
        int status = 0;
        coldplug_pid = -1;
        if ((r = waitpid(pid, &status, WNOHANG)) == 0) {
            kill(pid, SIGTERM);
            for (int i = 0; i < 100 && waitpid(pid, NULL, WNOHANG) == 0; i++) usleep(10000);
        } else if (r == pid && !(WIFEXITED(status) && WEXITSTATUS(status) == 0))
            say("init: the initramfs's coldplug failed (status %d); see the modules: lines above",
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
    data = disks();
    rooted = data != NULL && switch_root() == 0;
    if (rooted) {
        if (winmaint_shrink_status[0]) {
            static const char *const markers[] = { "/run/winmaint-shrink.status", "/var/lib/locachy/winmaint/shrink-last.status" };
            mkdir("/var/lib/locachy", 0755);
            mkdir("/var/lib/locachy/winmaint", 0700);
            int failed = 0;
            size_t len = strlen(winmaint_shrink_status);
            for (size_t i = 0; i < 2; i++) if (conf_write_atomic(markers[i], winmaint_shrink_status, len, 0600) < 0) {
                say("init: winmaint: cannot publish %s: %s; shrink-plan.conf is kept", markers[i], strerror(errno));
                failed = 1;
            }
            if (strstr(winmaint_shrink_status, "triplet_created=1") &&
                conf_write_atomic("/var/lib/locachy/winmaint/finalize.pending", "pending\n", 8, 0600) < 0) {
                say("init: winmaint: cannot publish finalize.pending: %s", strerror(errno));
                failed = 1;
            }
            if (!failed && unlink("/var/lib/locachy/winmaint/shrink-plan.conf") < 0 && errno != ENOENT)
                say("init: winmaint: cannot remove shrink-plan.conf: %s", strerror(errno));
        }
        mkdir("/run/user", 0755);
        mkdir("/run/user/0", 0711);
        if (chmod("/run/user/0", 0711) < 0) say("init: chmod /run/user/0: %s", strerror(errno));
        /* LOCachy's own kernel settings only; no package-driven boot engines (Rule 4.5). */
        char *const sysctl[] = { "systemd-sysctl", "/usr/local/lib/sysctl.d/50-locachy.conf", NULL };
        int kstatus = access("/usr/lib/systemd/systemd-sysctl", X_OK) == 0 ?
                      run("/usr/lib/systemd/systemd-sysctl", sysctl, 0, NULL, 0) : 0;
        if (kstatus != 0) say("init: systemd-sysctl did not apply 50-locachy.conf (status %d)", kstatus);
        save_log(0);
        read_settings();
        modules_start("");
        say("init: drivers loaded at %.3f s", uptime());
        if (zram_enabled) zram_swap_set(1, NULL);
        apply_power_profile(1);
        char *const storage[] = { STORAGE_TOOL, "locachy-storage", "mount-all", NULL };
        const struct { const char *name, *needs; void (*step)(void); char *const *command; unsigned flags; } steps[] = {
            { "settings", NULL, NULL, settings_argv, 0 },
            { "ESP check", NULL, esp_mount, NULL, 0 },
            { "storage mounts", "/etc/locachy/volumes.json", NULL, storage, SPAWN_LOG },
            { "application discovery", NULL, apps_init, NULL, 0 },
        };
        for (size_t i = 0; i < sizeof steps / sizeof *steps; i++) {
            char *const *command = steps[i].command;
            if (steps[i].needs && access(steps[i].needs, R_OK) < 0) continue;
            if (command && access(command[0], X_OK) < 0) continue;
            if (steps[i].step == apps_init) mkdir(MONITOR_RUNTIME_DIR, 0755);
            double t0 = uptime();
            if (command) {
                say("init: %s %s started at %.3f s", command[1], command[2], t0);
                int st = run(command[0], command + 1, steps[i].flags, NULL, 0);
                if (st != 0) say("init: %s %s exited with status %d (continuing boot)", command[1], command[2], st);
            } else steps[i].step();
            double end = uptime();
            say("init: %s finished at %.3f s (%.0f ms)", steps[i].name, end, (end - t0) * 1000);
        }
    }
    say("init: opening screen at %.3f s", uptime());
    int shown = screen_open(rooted ? BASE_FONT : "/font.psf");
    struct page none = { .red = -1 };
    if (!rooted) {
        const char *why = data ? "The root could not be switched to." : luks_only && !root_open ? "The encrypted root was not opened." :
            boot_dev_ready ? "The root could not be mounted." : "No partition is labelled locachy-root or locachy-crypt.";
        none = (struct page){ { "LOCachy: no root (locachy-root)", why, boot_failed(why) }, -1 };
    }
    if (shown) {
        console_graphics();
        screen_extended(1);
        screen_describe();
        if (rooted) own_page();
        else draw_page(&none, 1);
    }
running:
    if (rooted && power_listen_fd < 0 &&
        (power_listen_fd = base_unix_listen(LOCACHY_POWER_SOCK, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600)) < 0)
        say("init: cannot open %s: %s", LOCACHY_POWER_SOCK, strerror(errno));
    mkdir("/run/lock", 0755); /* where /var/lock points: without it no program that locks there runs (alsactl) */
    keys_leds(1);
    int nk = keys_open();
    npfd = npfd_boot = system_inputs(pfd, 8);
    if (takeover) keys_set_locks(rx.locks);
    tablet_probe_hardware(TABLET_PROBE_BOOT);
    if (tablet_last.suppress_now) tablet_suppress_reconcile(1);
    const struct base_watch_spec runtime_spec = { MONITOR_RUNTIME_DIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE };
    int runtime_watch = rooted ? base_inotify_open(&runtime_spec, 1, NULL) : -1;
    activity_open();
    if (!takeover) {
        lid_holdoff_until = lid_holdoff * 1e3;
        if (switch_active(pfd, npfd, SW_LID) && !tablet_last.ignore_lid_now) lid_check_at = lid_holdoff_until;
        active_at = blank_active_at = base_monotonic_ms();
    }
    battery_check();
    say("init: keyboards: %d, power button and lid: %d, tablet: %d (capable %d), swap: %s, root: %s, esp: %s",
        nk, npfd, tablet.active, tablet_last.capable,
        swap_dev[0] ? swap_dev : "none", rooted ? data : "none", esp_dev[0] ? esp_dev : "none");
    char cmdline[1024];
    struct { const char *prefix; int *out; } boot_ints[] = {
        { "locachy.reboot=", &reboot_s }, { "locachy.sleeptest=", &sleeptest_s },
    };
    if (base_read_text("/proc/cmdline", cmdline, sizeof cmdline) > 0) {
        for (char *w = strtok(cmdline, " \n"); w; w = strtok(NULL, " \n"))
            for (size_t i = 0; i < 2; i++) {
                size_t len = strlen(boot_ints[i].prefix);
                if (boot_ints[i].out && !strncmp(w, boot_ints[i].prefix, len)) {
                    *boot_ints[i].out = atoi(w + len);
                    boot_ints[i].out = NULL;
                }
            }
    }
    if (reboot_s > 0) say("init: locachy.reboot: rebooting %d s after boot", reboot_s);
    if (takeover) {
        if (home.pid <= 0) start(&home, home_argv);
        handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE);
        reap(); /* children that ended during the execve: SIGCHLD stayed pending */
    } else if (rooted && start(&home, home_argv) == 0) {
        if (!login_skip && !luks_passphrase_entered) lock_enter(0);
        if (!locked) { handoff_step(base_monotonic_ms(), HANDOFF_ARRANGE); boot_session_start(); }
    }
    if (rooted) {
        if (!takeover) update_start();
        shutdown_look(); /* arm the jobs watch and take the initial snapshot */
        reconcile_services(NULL, 0, 0, base_monotonic_ms(), 1);
    }
    if (rooted && !takeover) {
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
        if (handoff_step(top_now, HANDOFF_NONE) || pending_sleep_step(top_now, SLEEP_NONE)) { upd.dirty = 1; continue; }
        if (update_tick(top_now)) continue;
        struct pollfd p[1 + 8 + MAX_KBD + MAX_SUPPRESSED + MAX_ACTIVITY + 4 + MAX_TASKS * MAX_DEPTH +
                        6 + BASE_CHILD_POLL_MAX + APPS_POLL_MAX + POWER_CLIENTS];
        struct frame *who[sizeof p / sizeof p[0]] = { 0 };
        int n = 0, nkfd = keys_fds(kfd, MAX_KBD);
        const struct { const int *fds; int count; } input_sets[] = { { &sfd, 1 }, { pfd, npfd }, { kfd, nkfd } };
        for (size_t k = 0; k < sizeof input_sets / sizeof *input_sets; k++)
            for (int i = 0; i < input_sets[k].count; i++)
                p[n++] = (struct pollfd){ .fd = input_sets[k].fds[i], .events = POLLIN };
        int suppressed_j = n;
        for (int i = 0; i < nsuppressed; i++) p[n++] = (struct pollfd){ .fd = suppressed[i].fd, .events = POLLIN };
        int suppressed_end = n;
        if (activity_step(ACTIVITY_PREPARE, top_now))
            for (size_t i = 0; i < nafd; i++) p[n++] = (struct pollfd){ .fd = afd[i], .events = POLLIN };
        int activity_end = n;
        int frame_at = 0;
        for (struct frame *f; (f = frame_next(&frame_at));) {
            if ((f == &home || lock_frame(f)) && f->pid == 0) continue;
            who[n] = f;
            p[n++] = (struct pollfd){ .fd = f->ctl, .events = POLLIN };
        }
        int desktop_j = n, uevent_j = n + 1, jobs_j = n + 2, drain_j = n + 3, runtime_j = n + 4;
        int update_watch_j = n + 5;
        const int sources[] = { desktop_watch, modules_fd(), jobs_watch, drain_fd, runtime_watch, upd.watch };
        for (size_t i = 0; i < sizeof sources / sizeof *sources; i++) p[n++] = (struct pollfd){ .fd = sources[i], .events = POLLIN };
        int update_j = n;
        if (upd.child_kind != UPDATE_CHILD_NONE) n += (int)base_child_pollfds(&upd.child, p + n, NULL);
        int update_n = n - update_j;
        int apps_j = n, apps_n = apps_poll_fds(p + n, APPS_POLL_MAX);
        n += apps_n;
        int power_j = n, power_listen_j = n + POWER_CLIENTS;
        for (int i = 0; i < POWER_CLIENTS; i++) p[n++] = (struct pollfd){ .fd = power_fds[i], .events = POLLIN };
        p[n++] = (struct pollfd){ .fd = power_listen_fd, .events = POLLIN };

        static const struct { const double *at; void (*work)(void); } due[] = {
            { &battery_act_at, battery_act }, { &battery_check_at, battery_check }, { &shutdown_at, shutdown_look },
            { &view_lock_at, view_lock_start },
        };
        double next = -1, timers[] = {
            display_pending ? display_refresh_at : -1, handoff_deadline,
            pending_sleep != SLEEP_NONE && handoff_deadline < 0 ? pending_lock_deadline : -1, lock_start_at, lid_check_at,
            links_stop_step(top_now),
            afd_state == AFD_COOLDOWN ? afd_rearm_at : -1, idle_lock_at(), idle_blank_at(),
            upd.child_kind == UPDATE_CHILD_NONE ? -1 : upd.child.phase == BC_KILL_SENT || upd.child.phase == BC_TERM_SENT ?
                upd.child.phase_until : upd.child.deadline.at_ms,
            upd.state == UPDATE_WAITING_INIT && upd.reexec_at > 0 && upd.reexec_at + UPDATE_REEXEC_GAP_MS > top_now ?
                upd.reexec_at + UPDATE_REEXEC_GAP_MS : -1,
        };
        for (size_t i = 0; i < nservices + sizeof timers / sizeof *timers; i++) {
            double at = i >= nservices ? timers[i - nservices] :
                        services[i].pid > 0 ? -1 : services[i].tree > 0 ? (services[i].kill_at ? services[i].kill_at : -1) :
                        services[i].state == SERVICE_SCHEDULED ? services[i].restart_at : -1;
            if (at >= 0 && (next < 0 || at < next)) next = at;
        }
        for (size_t i = 0; i < sizeof due / sizeof *due; i++) {
            double at = *due[i].at;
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
        if (ready == 0) upd.dirty = 1; /* a deadline: what holds an update back may have ended */
        if (handoff_step(now, HANDOFF_NONE) || pending_sleep_step(now, SLEEP_NONE)) { upd.dirty = 1; continue; }

        int apps_changed = 0, apps_fd_ready = 0;
        if (ready > 0 && p[desktop_j].revents) {
            apps_changed = desktop_watch_drain() > 0;
            display_sync_due |= apps_changed;
        }
        for (int i = 0; ready > 0 && i < apps_n; i++) if (p[apps_j + i].revents) { apps_fd_ready = upd.dirty = 1; break; }
        if (apps_fd_ready || apps_busy() || display_sync_due || apps_publish_due) {
            if (apps_fd_ready) latch_lock_due();
            int busy_before = apps_busy();
            apps_tick();
            if (apps_fd_ready || busy_before != apps_busy()) display_sync_due = 1;
            apps_publish();
            if (apps_fd_ready && lock_when_unheld()) continue;
        }
        if (display_sync_due) {
            display_sync_due = 0;
            if (sync_display(apps_changed)) continue;
        }
        reconcile_services(NULL, 0, 0, now, 1);
        if (locked == LOCK_RETRY && lock_start_at <= now) { lock_start(); continue; }
        if (lid_check_at >= 0 && lid_check_at <= now) { lid_check_at = -1; lid_changed(0); continue; }
        size_t timer = 0;
        while (timer < sizeof due / sizeof *due && !(*due[timer].at >= 0 && *due[timer].at <= now)) timer++;
        if (timer < sizeof due / sizeof *due) { due[timer].work(); continue; }
        if (ready == 0) { activity_step(ACTIVITY_TIMEOUT, now); if (idle_tick(base_monotonic_ms())) continue; }
        if (reboot_s > 0 && uptime() >= (measured.t == 0 ? MEASURE_FROM : reboot_s)) {
            if (measured.t == 0) {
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
                        if (slept > 0 && before.battery_uwh > 0 && measured.battery_uwh > 0)
                            say("init: sleep test: %.0f s asleep, battery %.0f -> %.0f mWh, %.2f W (whole machine)", slept,
                                before.battery_uwh / 1e3, measured.battery_uwh / 1e3,
                                (double)(before.battery_uwh - measured.battery_uwh) * 3600 / 1e6 / slept);
                    }
                } else sample(&measured);
                continue;
            }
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
            shutdown_request(RB_AUTOBOOT, 0, -1);
        }
        if (ready <= 0) continue;
        /* Handle one ready fd, then poll again: handling it can change which fds exist. */
        for (int j = 0; j < n; j++) {
            short ev = p[j].revents, err = ev & (POLLERR | POLLHUP | POLLNVAL);
            if (!ev || j == desktop_j || (j >= apps_j && j < apps_j + apps_n)) continue;
            if (j <= npfd || j >= activity_end) upd.dirty = 1; /* anything but keyboards and pointers */
            if (j >= update_j && j < update_j + update_n) { update_child_step(now, p + update_j, (size_t)update_n); break; }
            if (j == update_watch_j) {
                if (base_inotify_drain(upd.watch, 8, NULL, NULL) < 0) say("init: update watch: %s", strerror(errno));
                update_watch_sync();
                break;
            }
            if (j == 0) {
                if (!(ev & POLLIN)) continue;
                int ds = base_signalfd_drain(sfd, signal_event, NULL);
                if (ds < 0) say("init: cannot read signals: %s", strerror(errno));
                if (ds != 0) break;
                continue;
            }
            if (j >= power_j) {
                if (j == power_listen_j) {
                    if (ev & POLLIN) power_accept();
                    else { say("init: %s listener stopped (poll events %#x)", LOCACHY_POWER_SOCK, (unsigned)ev); close(power_listen_fd); power_listen_fd = -1; }
                } else if (ev & POLLIN) power_command(j - power_j);
                else power_drop(j - power_j);
                break;
            }
            if (j == jobs_j || j == drain_j) {
                if (!(ev & (j == drain_j ? POLLIN | POLLHUP | POLLERR : POLLIN))) continue;
                shutdown_look();
                break;
            }
            if (j == runtime_j) {
                const char *base = strrchr(MONITOR_RUNTIME_CONF, '/');
                if (base_inotify_name_changed(runtime_watch, base ? base + 1 : MONITOR_RUNTIME_CONF)) runtime_monitors_changed();
                if (err) { close(runtime_watch); mkdir(MONITOR_RUNTIME_DIR, 0755); runtime_watch = base_inotify_open(&runtime_spec, 1, NULL); }
                break;
            }
            if (j == uevent_j) {
                if (!(ev & POLLIN)) continue;
                if (device_events() & MODULES_POWER) { battery_check(); apply_power_profile(0); }
                break;
            }
            if (who[j]) { if (ev & (POLLIN | POLLHUP | POLLERR)) { message(who[j]); break; } continue; }
            if (j >= 1 && j <= npfd) {
                if (err) {
                    int k = j - 1;
                    say("init: a power button, home key, lid or tablet switch device has gone");
                    for (int i = 0; i < ntablet_sw; i++) if (tablet_sw_fds[i] == pfd[k]) tablet_sw_fds[i--] = tablet_sw_fds[--ntablet_sw];
                    close(pfd[k]);
                    memmove(pfd + k, pfd + k + 1, (size_t)(npfd - k - 1) * sizeof *pfd);
                    npfd--; system_lost = 1;
                    tablet.has_switch = ntablet_sw > 0;
                    tablet_apply(TABLET_EV_RECOMPUTE, NULL, 0);
                    break;
                }
                if (!(ev & POLLIN)) continue;
                struct input_event iev[64];
                ssize_t got = read(p[j].fd, iev, sizeof iev);
                int lid = 0, closing = 0, saw_key = 0, sw_tablet = -1, typed = 0;
                /* A keyboard's home key comes there too (keyboard_action): in a view twice is there and back. */
                for (int i = 0; view.client >= 0 && i < nkfd; i++) typed |= input_same(kfd[i], p[j].fd);
                for (ssize_t k = 0; got > 0 && k < got / (ssize_t)sizeof *iev; k++) {
                    if (iev[k].type == EV_KEY && iev[k].value == 1) {
                        if (iev[k].code == KEY_POWER) keyboard_action(KEYBOARD_PHYSICAL_POWER);
                        else {
                            saw_key = 1;
                            if (!typed && iev[k].code >= KEY_MUTE && keys_action_for(-1, iev[k].code, 0) == K_HOME &&
                                !locked && !frame_holding(focused()) && !exclusive_seat_front()) {
                                say("init: key_home key %d -> home", iev[k].code);
                                home_key(focus_place, 0);
                            }
                        }
                    } else if (iev[k].type == EV_SW && iev[k].code == SW_LID) { lid = 1; closing |= iev[k].value == 1; }
                    else if (iev[k].type == EV_SW && iev[k].code == SW_TABLET_MODE) sw_tablet = iev[k].value ? 1 : 0;
                }
                if (saw_key) input_seen();
                if (sw_tablet >= 0) tablet_apply(sw_tablet ? TABLET_EV_SWITCH_ON : TABLET_EV_SWITCH_OFF, "SW_TABLET_MODE", 1);
                if (lid) lid_changed(closing);
                break;
            }
            if (j >= activity_end || (j < suppressed_j && !err && !(ev & POLLIN))) continue;
            if (err) {
                if (j >= suppressed_j && j < suppressed_end) suppressed_drop_at(j - suppressed_j);
                if (input_refresh() && !locked) input_seen();
            } else if (j < suppressed_j) key_action_from(keys_event(p[j].fd), viewer_device(p[j].fd));
            else if (j < suppressed_end) { if (ev & POLLIN) suppressed_event(j - suppressed_j); }
            else { activity_read(p[j].fd, 0); if (!locked || !viewer_device(p[j].fd)) input_seen(); }
            break;
        }
    }
}
