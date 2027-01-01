/* Declarations shared inside the base library and with process 1 (the
 * switcher, init/init.c), which is part of the base; programs see only
 * base.h. The one copy: the base, process 1 and seat must agree on it. */
#ifndef BASE_INTERNAL_H
#define BASE_INTERNAL_H

#include "base.h"
#include <sys/stat.h>

/* One write, preserving errno and without changing the process SIGPIPE handler. */
ssize_t base_write_no_sigpipe(int fd, const void *buf, size_t size);
/* ASCII digit to nibble, or -1. */
int base_hex_nibble(unsigned char c);
int base_utf8_measure(const char *text, enum base_utf8_policy policy, int (*width)(uint32_t));

/* The head of every key a transport keeps queued (keys.c's evdev keys,
 * wayland-backend.c's window keys): the key, the modifiers held at it, its
 * evdev code and whether it is a repeat. keys_purge_repeats (keys.c): the
 * repeats of code dropped from a ring of cap items of size bytes, each
 * starting with this, len of them from head, the others' order kept; the
 * new length (a key's release ends its queued repeats). */
struct key_queued {
    int key, mods;
    uint32_t code;
    uint8_t repeat;
};
int keys_purge_repeats(void *ring, size_t size, int cap, int head, int len, uint32_t code);

/* Like base_inotify_name_changed, for count names. */
int base_inotify_names_changed(int fd, const char *const *names, size_t count);

/* Test a bit in an evdev capability or state bitmap (caller checks bounds). */
int base_input_bit(const unsigned long *bits, unsigned code);

/* Device nodes can reuse a path (and device number) after disconnecting.
 * A still-open inode identifies the old device, including across SCM_RIGHTS. */
static inline int input_same(int a, int b)
{
    struct stat x, y;
    return fstat(a, &x) == 0 && fstat(b, &y) == 0 &&
           x.st_dev == y.st_dev && x.st_ino == y.st_ino && x.st_rdev == y.st_rdev;
}

/*
 * The control channel between process 1 and a program it started: a Unix
 * SOCK_SEQPACKET socket, at the fd number in $LOCACHY_CONTROL in the program.
 * A message is fields separated by NUL bytes, the first naming it.
 *   process 1 -> program
 *     take [LOCKS]         with fds: a DRM lease, then keyboards; the
 *                          program owns them until "release"; LOCKS
 *                          (KEYS_LOCK_* in decimal) the locks it starts with
 *     take-view W H SCALE NAME [LOCKS]
 *                          with fds: a view's screen (its memfd and eventfd,
 *                          view-screen.h), then keyboards; as "take", for the
 *                          screen NAME of W by H pixels at SCALE thousandths
 *     keys [LOCKS]         with fds: current keyboard leases, including zero;
 *                          keep unchanged queues, no new screen activation;
 *                          LOCKS taken only by a program that held none
 *     pointer-remove PATH  remove a disconnected libinput device
 *     pointer-retry        retry leases not yet tagged by udev
 *     pointer PATH         with an fd: an input device for libinput (a
 *                          pointer, or a keyboard to pair with a touchpad),
 *                          after "pointer?" and on hotplug; one per device
 *     rescale              MONITOR_RUNTIME_CONF changed: re-read transform and redraw
 *     release              give them up now
 *     returned NAME STATUS the program it called has exited
 *     back NAME            (home) the user came back from task NAME
 *     ended NAME STATUS    (home) the last program of task NAME exited
 *     tasks LINE...        (home) the answer to "tasks?"
 *   program -> process 1
 *     released             done: the fds are closed
 *     take-failed          nothing can be shown on the lease or the view's
 *                          screen: process 1 takes it back, shows its page and
 *                          gives one again later
 *     locks LOCKS          (the shared display, through its seat) the locks
 *                          as its keyboards have them now: its bar can hold
 *                          the keyboards (EVIOCGRAB), out of process 1's sight
 *     tablet MODE          "on", "off" or "toggle": change tablet mode (direct
 *                          program or seat forwarding the top bar's request)
 *     keep-awake MODE      "on", "off" or "toggle": Keep awake (control-center.h),
 *                          from the same programs; ignored while locked
 *     pointer?             (the program on the screen) its input devices
 *     call ARG...          run ARG... and come back here when it exits
 *     open ARG...          (home) show the task ARG..., starting it if need be
 *     tasks?               (home) which tasks there are
 *     home                 (the program on the screen) show home, as Super+Esc
 *     poweroff             power off
 * Process 1 revokes the screen and keyboards after "release" whether or not
 * the answer comes, so a program that hangs cannot keep them.
 */
#define CONTROL_MAX_FDS 14 /* a view's screen is two, and process 1 lends at most 12 keyboards */
#define CONTROL_MAX 16384
int control_fd(void); /* -1 if this program was not started by process 1 */
int control_send(int sock, const char *msg, size_t len, const int *fds, int nfds);
/* Send fields (up to a NULL) as one message. */
int control_send_fields(int sock, const char *const *fields);
/* Receive one message into msg (NUL-terminated as well); its fds into fds.
 * Returns the message length, 0 when the other side has gone, -1 on error. */
int control_recv(int sock, char *msg, size_t size, int *fds, int *nfds);
/* Split a message into its fields; returns how many (at most max). */
int control_fields(char *msg, int len, char **fields, int max);
/* Program side: handle one message from process 1. "take" and "release"
 * are dealt with here; any other message is copied to other (if given),
 * with its length in *len. Returns 0 if process 1 has gone, 1 if the
 * message was dealt with here, 2 if it was copied. */
int control_service(char *other, size_t size, int *len);
/* Program side: wait until the screen and keyboards have been given; and
 * whether they were given since the last call (key_get turns that into
 * K_SHOWN). */
void control_wait_take(void);
int control_shown(void);

struct audio_state;
struct audio_node;
struct audio_device;
struct audio_route *audio_find_route(struct audio_state *st, const struct audio_node *n, struct audio_device **dev_out);

/* The screen, program side: show the shadow buffer on this lease, or stop
 * showing it. On a view's screen: screen_take_view (view-screen.h). */
int screen_take(int lease);
void screen_release(void);
/* The desktop's screens as process 1 gives them (fields NAME X Y W H, for
 * each screen), before a take; their number. A point of the picture (the
 * pointer's pixels) on the desktop and back: 0, or -1 without a place.
 * Whether a desktop point is on a screen another program has (never when none
 * of this program's is on that desktop). The output the pointer is on (-1:
 * none), framed green when there are several screens. */
void screen_desk(char *const *fields, int n);
int screen_desk_count(void);
int screen_desk_project(int to_desk, int x, int y, int *ox, int *oy);
int screen_desk_foreign(int gx, int gy);
void screen_hover(int output);
/* output -1 uses the current drawing surface. */
int screen_output_cell_at(int output, int lx, int ly, int *col, int *row);

/* The screen, process 1 side: lend outputs to a program as a DRM lease
 * (returns the lease fd, -1 on error): those named, or names NULL to lend all
 * unleased outputs, rescanning first if none is lent. Outputs have connector
 * names and desktop positions (monitors.conf, as the shared display lays them
 * out). */
int screen_lend_outputs(const char *const *names, int n, uint32_t *lessee);
int screen_places(struct screen_output *out, int max);
int screen_drop_master(uint32_t lessee);
/* Connector DPMS of the outputs this process drives as DRM master: process 1
 * as lessor for idle power (also during direct leases), and a direct program
 * on its own lease (extdisplay following its sender's screen); -1 on a view's
 * screen, which has none. Never use this while the compositor owns master. */
int screen_idle_power(int on);
/* The outputs of a lease (0: DRM master) back: 0, or -1 when master is not
 * free. What the program showed stays until the next one, or screen_show,
 * sets a picture: no CRTC is turned off and no mode set in between. */
int screen_take_back(uint32_t lessee);
/* What was drawn, now on every output that is not lent. -1: one took no mode
 * and is off (not left with a program's picture); screen_refresh is due. */
int screen_show(void);
/* What differs between the connectors and modes there are now and those in
 * use, for the log; NULL: nothing. Probes the connectors, lent or not (not
 * while another file is master), which takes nothing from anybody. */
const char *screen_changed(void);
/* Rescan only while master and no active lease: 1 usable, 0 no output,
 * -1 error. Outputs that have not changed are not touched. */
int screen_refresh(void);

/* The keyboards. Program side: use these fds, or close them all. Process 1
 * side: open a second set of fds for a program; revoke and close that set
 * (EVIOCREVOKE also cuts off the program's copies, which share the open
 * file). */
void keys_take(const int *fds, int n);
void keys_update(const int *fds, int n);
/* The locks: Caps Lock and Num Lock, one state for every keyboard. Process 1
 * holds it (keys_leds), toggles it at each lock key it sees, takes the shared
 * display's ("locks"), and gives it with the keyboards ("take", "keys"); a
 * program starts from it. keys_set_locks shows it where this process owns
 * the LEDs and tells the input method of Caps Lock. */
#define KEYS_LOCK_CAPS 1
#define KEYS_LOCK_NUM  2
int keys_locks(void);
void keys_set_locks(int locks);
/* Caps Lock owned by a negotiated link: while owned, a Caps key changes
 * nothing here and keys_set_caps (Caps only, never Num Lock) sets it. */
void keys_caps_owner(int on);
void keys_set_caps(int on);
void keys_release(void);
void keys_refresh(void); /* process 1: rescan, preserving live queues */
int keys_lend(int *fds, int max);
void keys_take_back(const int *fds, int n);

/* Missing/unrecognised keys have value -1, not confirmed zero. A missing or
 * unreadable file returns -1 with errno. NULL path means "cgroup.events".
 * Keep the opened cgroup directory for the whole operation. */
struct cgroup_events { int populated, frozen; };
int cgroup_events_at(int dirfd, const char *path, struct cgroup_events *out);
int cgroup_write(int dirfd, const char *path, const char *value);
/* Wait for a confirmed 0/1 for "populated" or "frozen"; ETIMEDOUT on expiry.
 * Kill writes cgroup.kill and waits for confirmed empty. */
int cgroup_wait_event(int dirfd, const char *key, int want, int timeout_ms);
/* Write and confirm frozen=want on cgroup2; ordinary fixtures only write. */
int cgroup_set_frozen(int dirfd, int want, int timeout_ms);
int cgroup_kill_wait(int dirfd, int timeout_ms);

/* Drain bounded uevent messages until the queue is empty. The callback gets
 * each complete property, then field == NULL once at the end of each packet.
 * A kernel header is supplied if present, otherwise NULL.
 * Lost/truncated messages set *overflow; nonrecoverable receive errors return -1. */
typedef void (*base_uevent_visit)(const char *header, int udev, const char *field, void *arg);
int base_uevent_drain(int fd, base_uevent_visit visit, void *arg, int *overflow);

/* Process 1: load the drivers for the devices there are, from the modules
 * under root/lib/modules/VERSION (modload.c); then keep doing so for devices
 * that appear: poll modules_fd() and call modules_event() when it is
 * readable. Processed udev events also wake this fd for input rescans. */
int modules_start(const char *root);
int modules_fd(void);
int modules_event(void); /* MODULES_DISPLAY | MODULES_POWER: what the events drained were */
const char *modules_display_event(void); /* the last display event, as the kernel sent it, for the log */
int modules_input_changed(void); /* the events modules_event drained touched an input device */
#define MODULES_DISPLAY 1  /* a DRM topology change (not a lease, not a replay) */
#define MODULES_POWER 2    /* a power_supply add, change or remove */

/* Process 1: the keyboards' own fds, to poll them with other things, and the
 * key for one evdev event (0 if none). Super+Esc gives K_HOME. */
#define K_HOME 0x1FE
int keys_fds(int *fds, int max);
int keys_event(int fd);

/* The pointer. Process 1: open every pointer and keyboard device again for
 * the program on the screen, with their paths (at most max), and revoke and
 * close them. Program side: take one device by the path libinput opens it
 * by, give them all up, ask for them again after a take; poll pointer_fd()
 * and call pointer_dispatch() when it is readable, then pointer_next() moves
 * each event into pointer_last(). */
#define POINTER_PATH 32
int *pointer_lend(size_t *count, char paths[][POINTER_PATH], size_t max);
void pointer_take_back(int *fds, size_t count);
int pointer_take(int fd, const char *path);
void pointer_remove(const char *path);
void pointer_retry(void); /* retry leases not yet tagged by udev */
void pointer_release(void);
void pointer_resume(void);
/* From process 1, with several screens: the pointer is this program's again
 * at (gx, gy) on the desktop; it went to another program. */
void pointer_came(int gx, int gy);
void pointer_went(void);
int pointer_fd(void);
void pointer_dispatch(void);
int pointer_next(void);

int pointer_open(void); /* keys_open: ask process 1 for the devices */

/* Cooked press or release; the current screen scale sets click slop. */
void pointer_window_button(int code, int pressed);
#if defined(CONFIG_LIBINPUT) || defined(CONFIG_WAYLAND)
void pointer_drain_touch_timer(void);
#endif

/* The cursor, drawn by the screen where the pointer is (pixels), and the
 * scale the picture is drawn at (1 until known). */
void screen_cursor_move(int x, int y);
void screen_cursor_visible(int on);
double screen_scale(void);
/* The refresh rate, in millihertz, of the mode the current output is in; 0:
 * none known (no screen now, a window, a terminal). */
int screen_mode_millihz(void);

/* Built-in input matching (input-match.c): rc.conf / machine profile
 * internal_input="BUS:VENDOR:PRODUCT ..." (hexadecimal vendor and product).
 * Process 1 sets the active suppression list when tablet_disable_input takes
 * effect so keys_lend and pointer_lend leave those devices out. */
#define INPUT_MATCH_MAX 16
struct input_id;
struct input_match_rule {
    uint16_t bustype, vendor, product;
};
struct input_match_list {
    struct input_match_rule rules[INPUT_MATCH_MAX];
    int count;
};
int input_match_parse(const char *spec, struct input_match_list *out);
int input_match_fd(const struct input_match_list *list, int fd);
void input_suppress_set(const struct input_match_list *list);
int input_suppressed_fd(int fd);

/* Direct-mode synthetic key injection (base/keys.c) and on-screen keyboard
 * overlay hooks (base/screen.c / base/pointer.c) for framebuffer programs. */
void keys_inject(int key, int mods, const char *utf8);
struct pollfd;
enum screen_osk_ev {
    SCREEN_OSK_DOWN = 0,
    SCREEN_OSK_MOVE,
    SCREEN_OSK_UP,
    SCREEN_OSK_CANCEL,
    SCREEN_OSK_HOVER,
    SCREEN_OSK_MIDDLE,
};
int screen_osk_height(void);
void screen_osk_set(int state); /* 0 = hidden, 1 = bar, 2 = full */
void screen_osk_toggle(void);
int screen_osk_pointer(enum screen_osk_ev ev, int slot, int x, int y);
int screen_osk_tick_ms(void);
int screen_cc_key(int key);
#define SCREEN_BAR_POLL_MAX 36
int screen_bar_poll_prepare(struct pollfd *fds, int max, int *timeout_ms);
void screen_bar_poll_dispatch(const struct pollfd *fds, int n, int polled);

#endif
