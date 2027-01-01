/*
 * labwc-control (/usr/local/lib/locachy/labwc-control): the host's trusted
 * client of the shared compositor. locachy-seat starts it once labwc is up.
 *
 * Containers' display: $XDG_RUNTIME_DIR/locachy-0, a wp_security_context_v1
 * listener. labwc hides its privileged interfaces (screen capture, virtual
 * keyboard, window and output management, layer shell, ...) from every
 * client that connects there; wayland-0 is for host programs only.
 *
 * $XDG_RUNTIME_DIR/locachy-control.sock (root only, SOCK_SEQPACKET), one
 * request per connection and one reply:
 *   show NAME        unminimize and activate the windows of container NAME:
 *                    "ok shown N"; with none open, locachy-bar shows the
 *                    program from its tray item, or asks whether to start
 *                    its program again ("ok shown 0, ..."), or "error ..."
 *   raise NAME       the same, without locachy-bar: for a window that is
 *                    still coming (a file just handed to the program). NAME
 *                    is the exact managed app or native window name
 *   watch NAME       reply "ok mapped" once NAME owns a mapped toplevel;
 *                    the host's one outstanding watch ends on disconnect
 *   close NAME       ask the windows of container NAME to close cleanly:
 *                    "ok closed N" (0 when none is open)
 *   reload-monitors  apply MONITORS_CONF: "ok monitors" or "error ..."
 *   virtual-add NAME [only|extend]
 *                    add a transient EXTD-* output: "ok NAME" or "error ...".
 *                    With a mode it lasts as long as this connection; "only":
 *                    the other outputs are off until it is gone, then as
 *                    they were (locachy-vout.c)
 *   virtual-remove NAME remove that output: "ok" or "error ..."
 *   focused          the container of the focused window: "ok NAME", or "ok"
 *                    when no container's window has the focus
 *   home, lock,      (labwc-control --action WHAT, from the touchpad's swipes)
 *   next, prev       asked of process 1 through locachy-seat: "ok WHAT"
 * The compositor reports the managed cgroup owner of each window on a
 * private interface. App ids, titles and transient parents never identify
 * owners; an unattributed window remains visible but is not a named app.
 *
 * Screens: the exact connected physical display set selects a saved profile;
 * MONITORS_CONF remains the unchanged legacy fallback. Selection runs at
 * start, on file changes, and when a head or its enabled/mode capabilities
 * change. A proposed configuration is tested before apply; refusal keeps
 * the active layout instead of repeating the same failing request. Modes
 * may include exact millihertz (WIDTHxHEIGHT@MILLIHZ); scale and signed
 * logical coordinates are restored together.
 *
 * Idleness: labwc's inhibitable notifications separately time automatic
 * locking and display-off. The private link to locachy-seat forwards idle
 * events to process 1 and resets the timers on a seat handover. Display-off
 * uses retained output-power objects to restore only outputs switched off here,
 * never a transient one (its viewer's own screen sleeps by itself).
 * While KEEP_AWAKE_STATE (process 1's Keep awake) is there, neither is timed.
 * Input at a transient output is reported to process 1 (watch_view).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-idle-notify-v1-client-protocol.h"
#include "security-context-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-output-power-management-unstable-v1-client-protocol.h"
#include "base.h"
#include "daemon-helpers.h"
#include "control-center.h" /* KEEP_AWAKE_STATE */
#include "exec.h"
#include "file-io.h"
#include "labwc-config.h"
#include "session.h"
#include "monitor-layout.h"
#include "monitor-profile.h"
#include "wl-client.h"
#include "wl-output.h"
#include "wl-toplevel.h"
#include "../pkgbuilds/labwc-locachy/locachy-vout.h"

#define BAR_SOCKET "locachy-bar.sock"

static struct wl_display *display;
static struct wl_seat *seat;
static struct wp_security_context_manager_v1 *security;
static struct wl_toplevel_list windows; /* wl-toplevel.c keeps them */
static void heads_changed(struct wl_heads *event);
static struct wl_heads inventory = { .done = heads_changed };
static struct ext_idle_notifier_v1 *idle_notifier;
static struct ext_idle_notification_v1 *idle, *blank_idle, *view_idle;
static int idle_minutes = -1, blank_minutes = -1;
static int seat_active = 1;
/* Private, bidirectional link to locachy-seat (LOCACHY_SEAT_REQUESTS). */
static int seat_requests = -1;
static char bar_path[108];

static int seat_send(const char *event, size_t len)
{
    return seat_requests >= 0 && base_packet_send(seat_requests, event, len, NULL, 0, MSG_DONTWAIT) == 0;
}

/* Windows */

struct window {
    struct wl_toplevel tl; /* first: wl-toplevel.c's view of it */
    int announced;
};

static int map_client = -1;
static char map_owner[64];

static void window_done(struct wl_toplevel *t)
{
    if (map_client >= 0 && !strcmp(t->owned_by, map_owner)) {
        if (send(map_client, "ok mapped", sizeof "ok mapped" - 1, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
            say("labwc-control: cannot report mapped window: %m");
        close(map_client);
        map_client = -1;
    }
    struct window *w = (struct window *)t;
    if (!w->announced && w->tl.app_id[0]) {
        w->announced = 1;
        say("labwc-control: window opened, app_id %s", w->tl.app_id);
    }
}

/* New windows first; a closed one's handle and memory go with it. */
static const struct wl_toplevel_ops window_ops = {
    .elem_size = sizeof(struct window), .prepend = 1, .resolve_owner = 1, .on_done = window_done,
};

enum window_action { WINDOW_SHOW, WINDOW_RAISE, WINDOW_CLOSE };

/* Screens */

static int transient(const char *output)
{
    return !strncmp(output, LOCACHY_VOUT_PREFIX, LOCACHY_VOUT_PREFIX_LEN);
}

static enum power_phase { POWER_AWAKE, POWER_PROBE, POWER_OFF, POWER_DARK, POWER_ON } power_phase;

static struct wl_head_mode *pick_mode(struct wl_head *h, const struct monitor_conf *pl)
{
    struct wl_head_mode *best = NULL;
    for (struct wl_head_mode *m = h->modes; m; m = m->next) {
        if (pl->width > 0 && (m->width != pl->width || m->height != pl->height)) continue;
        if (pl->refresh_mhz > 0 && m->refresh != pl->refresh_mhz) continue;
        if (m == h->current) return m;
        if (!best || (m->preferred && !best->preferred)) best = m;
    }
    if (!best && pl->width > 0)
        say("labwc-control: %s: saved mode %dx%d@%d unavailable; current mode kept", h->name,
            pl->width, pl->height, pl->refresh_mhz);
    return best ? best : h->current;
}

static struct monitor_transaction {
    enum { LAYOUT_IDLE, LAYOUT_TEST, LAYOUT_APPLY } phase;
    double scheduled; /* uptime deadline, 0 when not scheduled */
    int reload;       /* a request deferred by a transaction, power or seat ownership */
    uint32_t serial;
    int n, transform_changed;
    struct wl_head *heads[16];
    struct wl_head_mode *modes[16];
    struct monitor_rect rects[16];
    double scales[16];
    int transforms[16];
} layout;
static void send_monitor_transaction(void);

/* zwlr_output_configuration_v1 events, in wire order. */
enum { OUTPUT_CONFIG_SUCCEEDED, OUTPUT_CONFIG_FAILED, OUTPUT_CONFIG_CANCELLED };

static int config_event(const void *impl, void *target, uint32_t opcode,
                        const struct wl_message *msg, union wl_argument *args)
{
    (void)impl; (void)msg; (void)args;
    if (opcode > OUTPUT_CONFIG_CANCELLED) return 0;
    zwlr_output_configuration_v1_destroy(target);
    if (opcode == OUTPUT_CONFIG_SUCCEEDED && layout.phase == LAYOUT_TEST && inventory.manager &&
        layout.serial == inventory.serial && !inventory.changed && seat_active) {
        layout.phase = LAYOUT_APPLY;
        send_monitor_transaction();
        return 0;
    }
    if (opcode == OUTPUT_CONFIG_SUCCEEDED && layout.phase == LAYOUT_APPLY) {
        say("labwc-control: screens configured");
        if (layout.transform_changed) base_signal_programs("gestures", SIGHUP);
    } else if (opcode == OUTPUT_CONFIG_FAILED) {
        say("labwc-control: the compositor refused the screen configuration; active layout kept");
    }
    layout.reload |= opcode == OUTPUT_CONFIG_CANCELLED || (opcode == OUTPUT_CONFIG_SUCCEEDED && layout.phase == LAYOUT_TEST);
    layout.phase = LAYOUT_IDLE;
    if (layout.reload) layout.scheduled = uptime() + 0.1;
    return 0;
}

static void send_monitor_transaction(void)
{
    struct zwlr_output_configuration_v1 *c = zwlr_output_manager_v1_create_configuration(inventory.manager, layout.serial);
    if (!c || wl_proxy_add_dispatcher((struct wl_proxy *)c, config_event, NULL, NULL) < 0) {
        say("labwc-control: cannot start the screen configuration: %s",
            c ? "cannot register its event dispatcher" : strerror(errno));
        if (c) zwlr_output_configuration_v1_destroy(c);
        layout.phase = LAYOUT_IDLE;
        if (layout.reload) layout.scheduled = uptime() + 0.1;
        return;
    }
    /* wlroots copies current state on enable_head (including custom modes)
     * and prepends each request. Restore transient positions after physical
     * mode and scale changes have reflowed the compositor's auto layout. */
    for (struct wl_head *hd = inventory.first; hd; hd = hd->next)
        if (hd->enabled && transient(hd->name))
            zwlr_output_configuration_v1_enable_head(c, hd->head);
    for (struct wl_head *hd = inventory.first; hd; hd = hd->next) {
        if (hd->enabled && transient(hd->name)) continue;
        int i = 0;
        while (i < layout.n && layout.heads[i] != hd) i++;
        if (i == layout.n) { zwlr_output_configuration_v1_disable_head(c, hd->head); continue; }
        struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(c, hd->head);
        if (layout.modes[i]) zwlr_output_configuration_head_v1_set_mode(ch, layout.modes[i]->mode);
        zwlr_output_configuration_head_v1_set_position(ch, layout.rects[i].x, layout.rects[i].y);
        zwlr_output_configuration_head_v1_set_scale(ch, wl_fixed_from_double(layout.scales[i]));
        zwlr_output_configuration_head_v1_set_transform(ch, layout.transforms[i]);
    }
    if (layout.phase == LAYOUT_APPLY) zwlr_output_configuration_v1_apply(c);
    else zwlr_output_configuration_v1_test(c);
    wl_display_flush(display);
}

/* Test the connected topology before applying it. A refused transaction
 * leaves the compositor layout active; the saved desire is not rewritten. */
static void apply_monitors(struct wl_heads *event)
{
    if (!inventory.manager || (event && !event->changed && !layout.reload)) return;
    /* Do not disable a powered-off head in the layout: its retained power
     * control can restore it only while the compositor still owns it. */
    if (layout.phase != LAYOUT_IDLE || power_phase != POWER_AWAKE || !seat_active) { layout.reload = 1; return; }
    layout.reload = layout.n = layout.transform_changed = 0;
    layout.serial = inventory.serial;
    int configured = 0;
    struct monitor_identity connected[MONITOR_PROFILE_MAX];
    int nconnected = 0, ndrm = monitor_profiles_connected(connected, MONITOR_PROFILE_MAX);
    for (int i = 0; i < ndrm; i++) {
        if (transient(connected[i].connector)) continue;
        if (nconnected != i) connected[nconnected] = connected[i];
        nconnected++;
    }
    if (!nconnected) {
        /* Without DRM sysfs the output manager still lists connected heads,
         * including not-yet-enabled ones. Transient outputs are not a profile. */
        for (struct wl_head *hd = inventory.first; hd && nconnected < MONITOR_PROFILE_MAX; hd = hd->next)
            if (hd->name[0] && !transient(hd->name))
                monitor_identity_sysfs(hd->name, &connected[nconnected++]);
    }
    monitor_profiles_select(connected, nconnected);
    for (struct wl_head *hd = inventory.first; hd && layout.n < (int)(sizeof layout.heads / sizeof *layout.heads); hd = hd->next) {
        if (!hd->enabled || !hd->name[0] || transient(hd->name)) continue;
        int i = layout.n++;
        struct monitor_conf conf;
        configured += monitor_conf(hd->name, &conf);
        layout.heads[i] = hd;
        layout.modes[i] = pick_mode(hd, &conf);
        layout.scales[i] = conf.scale > 0 ? conf.scale : hd->scale;
        layout.transforms[i] = monitor_transform(hd->name);
        layout.transform_changed |= layout.transforms[i] != hd->transform;
        int place = monitor_place_from_name(conf.place), w = 0, h = 0;
        struct wl_head_mode *mode = layout.modes[i];
        if (mode) monitor_logical_size(mode->width, mode->height, layout.scales[i], layout.transforms[i], &w, &h);
        layout.rects[i] = (struct monitor_rect){ .name = hd->name, .place = place < 0 ? MONITOR_RIGHT : place,
            .width = w, .height = h, .has_position = conf.has_position, .x = conf.x, .y = conf.y };
    }
    /* A transform alone can require rearranging even unconfigured heads. */
    if (!configured && !layout.transform_changed) return;
    monitor_layout(layout.rects, (size_t)layout.n);
    int changed = layout.transform_changed;
    for (int i = 0; !changed && i < layout.n; i++) {
        const struct wl_head *hd = layout.heads[i];
        double delta = layout.scales[i] - hd->scale;
        changed = layout.modes[i] != hd->current || layout.rects[i].x != hd->x || layout.rects[i].y != hd->y ||
                  delta > 0.001 || delta < -0.001;
    }
    if (!changed) return;
    for (int i = 0; i < layout.n; i++) {
        const struct wl_head_mode *mode = layout.modes[i];
        say("labwc-control: %s %dx%d scale %.2f transform %d at %d,%d", layout.heads[i]->name,
            mode ? mode->width : 0, mode ? mode->height : 0, layout.scales[i], layout.transforms[i], layout.rects[i].x, layout.rects[i].y);
    }
    layout.phase = LAYOUT_TEST;
    send_monitor_transaction();
}

/* Output power is separate from layout. Acquire the controls only for an
 * idle cycle; the mode event on acquisition is the initial state, not an
 * acknowledgement. Keep the same controls across OFF and ON, even if a
 * wl_output global goes away, until the power object itself fails. */
struct power_output {
    struct wl_output_watch watch; /* its name; no output once the global is gone */
    struct zwlr_output_power_v1 *control;
    /* OFF may be observed already or acknowledged as our own request. */
    enum { OUTPUT_UNKNOWN, OUTPUT_OFF, OUTPUT_ON, OUTPUT_OFF_PENDING, OUTPUT_OWNED_OFF } state;
    struct power_output *next;
};

static struct zwlr_output_power_manager_v1 *power_manager;
static uint32_t power_manager_name;
static struct power_output *power_outputs;
static struct wl_callback *power_barrier;
enum { POWER_CANCELLED = 1u, POWER_REPORTED = 2u, POWER_LOST = 4u, POWER_LOSS_REPORTED = 8u };
static unsigned power_flags;
static int power_inventory_failed, wake_tries;
static double wake_at;

static void power_batch(enum power_phase phase, int tries);
static void power_check(void *data, struct wl_callback *cb, uint32_t serial);

static void power_mode(void *data, struct zwlr_output_power_v1 *control, uint32_t mode)
{
    (void)control;
    struct power_output *o = data;
    int ours = o->state == OUTPUT_OFF_PENDING || o->state == OUTPUT_OWNED_OFF;
    if (mode == ZWLR_OUTPUT_POWER_V1_MODE_OFF) {
        o->state = ours ? OUTPUT_OWNED_OFF : OUTPUT_OFF;
    } else if (mode == ZWLR_OUTPUT_POWER_V1_MODE_ON) {
        o->state = power_phase == POWER_OFF && ours ? OUTPUT_OFF_PENDING : OUTPUT_ON;
        /* The compositor re-enabled a dark head; restore the rest too. */
        if (power_phase == POWER_DARK || (power_phase == POWER_ON && !power_barrier)) power_batch(POWER_ON, 0);
    }
}

static void power_failed(void *data, struct zwlr_output_power_v1 *control)
{
    struct power_output *o = data;
    if (o->state == OUTPUT_OWNED_OFF) power_flags |= POWER_LOST;
    o->state = OUTPUT_UNKNOWN;
    o->control = NULL;
    zwlr_output_power_v1_destroy(control);
    if (power_phase == POWER_PROBE || power_phase == POWER_OFF) power_flags |= POWER_CANCELLED;
    if (power_phase == POWER_DARK || (power_phase == POWER_ON && !power_barrier)) power_batch(POWER_ON, 0);
}

static const struct zwlr_output_power_v1_listener power_listener = { power_mode, power_failed };

static void power_finish(void)
{
    if (power_flags & POWER_LOST) {
        if (!(power_flags & POWER_LOSS_REPORTED)) seat_send("idle-power-lost", sizeof "idle-power-lost" - 1);
    } else if (power_flags & POWER_REPORTED) seat_send("idle-unblanked", sizeof "idle-unblanked" - 1);
    power_flags = 0;
    power_phase = POWER_AWAKE;
    wake_at = 0;
    for (struct power_output **p = &power_outputs; *p;) {
        struct power_output *o = *p;
        if (o->control) zwlr_output_power_v1_destroy(o->control);
        o->control = NULL;
        o->state = OUTPUT_UNKNOWN;
        if (o->watch.snapshot.output) p = &o->next;
        else { *p = o->next; free(o); }
    }
    if (seat_active && layout.reload) {
        layout.reload = 0;
        layout.scheduled = uptime() + 0.1;
    }
}

/* Send one batch, then defer acknowledgement to a display sync. "Probing"
 * only acquires controls; OFF and ON act on owned and observed state. */
static void power_batch(enum power_phase phase, int tries)
{
    static const struct wl_callback_listener checked = { power_check };
    int sent = 0, waking = phase == POWER_ON;
    if (waking) {
        if (power_phase == POWER_AWAKE) return;
        if (power_barrier) {
            if (power_phase == POWER_PROBE || power_phase == POWER_OFF) power_flags |= POWER_CANCELLED;
            return;
        }
        wake_at = 0;
        wake_tries = tries;
    }
    power_phase = phase;
    for (struct power_output *o = power_outputs; o; o = o->next) {
        if (phase == POWER_PROBE) {
            if (transient(o->watch.snapshot.name)) continue;
            o->control = zwlr_output_power_manager_v1_get_output_power(power_manager, o->watch.snapshot.output);
            if (o->control) zwlr_output_power_v1_add_listener(o->control, &power_listener, o);
            continue;
        }
        if (o->state != (waking ? OUTPUT_OWNED_OFF : OUTPUT_ON)) continue;
        if (waking) {
            if (!seat_active) return;
            if (!o->control) { power_flags |= POWER_LOST; continue; }
        } else o->state = OUTPUT_OFF_PENDING;
        zwlr_output_power_v1_set_mode(o->control, waking ? ZWLR_OUTPUT_POWER_V1_MODE_ON : ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        sent = 1;
    }
    if (phase != POWER_PROBE && !sent) { power_finish(); return; }
    if (waking) wake_tries++;
    if (power_barrier) return;
    power_barrier = wl_display_sync(display);
    if (power_barrier) wl_callback_add_listener(power_barrier, &checked, NULL);
    else say("labwc-control: cannot check output power changes");
}

/* OFF and ON are synchronous commits in labwc, but a KMS commit failure
 * need not produce a failed event. A sync after each batch lets us detect
 * missing mode acknowledgements without a blocking roundtrip. */
static void power_check(void *data, struct wl_callback *cb, uint32_t serial)
{
    (void)data;
    (void)serial;
    wl_callback_destroy(cb);
    power_barrier = NULL;
    switch (power_phase) {
    case POWER_PROBE:
        for (struct power_output *o = power_outputs; o; o = o->next)
            if (!transient(o->watch.snapshot.name) && (!o->watch.snapshot.output || o->state == OUTPUT_UNKNOWN))
                power_flags |= POWER_CANCELLED;
        if ((power_flags & POWER_CANCELLED) || !seat_active) break;
        power_batch(POWER_OFF, 0);
        return;
    case POWER_OFF: {
        int owned = 0;
        for (struct power_output *o = power_outputs; o; o = o->next) {
            if (o->state == OUTPUT_OFF_PENDING) {
                o->state = OUTPUT_ON;
                power_flags |= POWER_CANCELLED;
            }
            owned |= o->state == OUTPUT_OWNED_OFF;
        }
        if (!owned) break;
        if (!(power_flags & POWER_CANCELLED) && seat_active && seat_send("idle-blanked", sizeof "idle-blanked" - 1)) {
            power_phase = POWER_DARK;
            power_flags |= POWER_REPORTED;
        } else power_batch(POWER_ON, 0); /* partial OFF, activity or seat release raced the commit */
        return;
    }
    case POWER_ON:
        for (struct power_output *o = power_outputs; o; o = o->next) {
            if (o->state != OUTPUT_OWNED_OFF) continue;
            if (seat_active && wake_tries < 4) {
                wake_at = uptime() + 0.1 * wake_tries;
            } else if (seat_active) {
                say("labwc-control: the compositor did not restore all idle-powered outputs");
                if (!(power_flags & POWER_LOSS_REPORTED) && seat_send("idle-power-lost", sizeof "idle-power-lost" - 1))
                    power_flags |= POWER_LOSS_REPORTED;
                /* Keep controls and defer layout until a wake or seat take. */
            }
            return;
        }
        break;
    default: return;
    }
    power_finish();
}

/* Idleness: the notifications that respect idle inhibitors ask for the lock
 * and display-off. The input-only notification only logs the lack of input. */

static struct ext_idle_notification_v1 *input_idle;

/* The link to process 1 while there is a transient output. Its own keyboards
 * and pointers are all process 1 has for the idle lock and the display-off
 * while the seat is released; a person at a transient output counts too. */
static int view_link = -1;

static void view_report(const char *text)
{
    if (view_link < 0 || send(view_link, text, strlen(text), MSG_NOSIGNAL | MSG_DONTWAIT) >= 0) return;
    say("labwc-control: cannot report a view's input to process 1: %s", strerror(errno));
    close(view_link);
    view_link = -1;
}

/* ext_idle_notification_v1 events, in wire order. */
static int idle_event(const void *impl, void *target, uint32_t opcode,
                      const struct wl_message *msg, union wl_argument *args)
{
    (void)impl; (void)msg; (void)args;
    enum { IDLE_EVENT_IDLED, IDLE_EVENT_RESUMED };
    if (opcode != IDLE_EVENT_IDLED && opcode != IDLE_EVENT_RESUMED) return 0;
    if (target == view_idle) view_report(opcode == IDLE_EVENT_IDLED ? "view-idle" : "view-active");
    else if (opcode == IDLE_EVENT_RESUMED) {
        if (target == blank_idle) power_batch(POWER_ON, 0);
    } else if (seat_active && access(KEEP_AWAKE_STATE, F_OK) != 0) {
        /* A timer may end before the file's event is read. */
        if (target == input_idle) {
            say("labwc-control: no input for %d minutes", idle_minutes);
        } else if (target == blank_idle) {
            if (power_manager && power_outputs && !power_inventory_failed &&
                layout.phase == LAYOUT_IDLE && power_phase == POWER_AWAKE) power_batch(POWER_PROBE, 0);
        } else if (target == idle) {
            say("labwc-control: no input for %d minutes, and nothing holds idleness off: asking for the lock", idle_minutes);
            seat_send("idle-lock", sizeof "idle-lock" - 1);
        }
    }
    return 0;
}

static void reset_idle(struct ext_idle_notification_v1 **n, int ms, int input_only)
{
    if (*n) ext_idle_notification_v1_destroy(*n);
    *n = NULL;
    if (ms <= 0) return;
    uint32_t timeout = (uint32_t)ms;
    *n = input_only ? ext_idle_notifier_v1_get_input_idle_notification(idle_notifier, timeout, seat) :
        ext_idle_notifier_v1_get_idle_notification(idle_notifier, timeout, seat);
    if (*n && wl_proxy_add_dispatcher((struct wl_proxy *)*n, idle_event, NULL, NULL) < 0)
        say("labwc-control: cannot watch idle notifications");
}

/* Independent timers: a display-off must not postpone a due idle-lock. */
static void watch_idle(int activity)
{
    int minutes = idle_minutes, blank = blank_minutes;
    if (!activity) {
        struct rc_idle_policy rc;
        if (rc_idle_policy_read(&rc) < 0)
            say("labwc-control: cannot read idle policy: %s; using default timers", strerror(errno));
        int available = seat_active && seat_requests >= 0 && idle_notifier && seat && access(KEEP_AWAKE_STATE, F_OK) != 0;
        minutes = available && rc.auto_lock ? rc.lock_minutes : 0;
        blank = available && rc.auto_blank && power_manager && !power_inventory_failed ? rc.blank_minutes : 0;
    }
    const struct { int *old, next; struct ext_idle_notification_v1 **notification, **input_only; } timers[] = {
        { &blank_minutes, blank, &blank_idle, NULL }, { &idle_minutes, minutes, &idle, &input_idle },
    };
    for (size_t i = 0; i < sizeof timers / sizeof *timers; i++) {
        int next = timers[i].next;
        if (activity ? next <= 0 : next == *timers[i].old) continue;
        if (!i && !activity) power_batch(POWER_ON, 0);
        reset_idle(timers[i].notification, next * 60000, 0);
        if (timers[i].input_only) {
            int supported = next > 0 && ext_idle_notifier_v1_get_version(idle_notifier) >= 2;
            reset_idle(timers[i].input_only, supported ? next * 60000 : 0, 1);
        }
        *timers[i].old = next;
    }
}

/* Pauses in typing shorter than this are not reported one by one. */
#define VIEW_IDLE_MS 5000

static void heads_changed(struct wl_heads *event)
{
    int views = 0;
    for (const struct wl_head *hd = inventory.first; hd; hd = hd->next) views |= hd->enabled && transient(hd->name);
    if ((views != 0) != (view_idle != NULL) && idle_notifier && seat) {
        reset_idle(&view_idle, views ? VIEW_IDLE_MS : 0, 0);
        base_close(view_link); /* the last input counts until here */
        view_link = views ? base_unix_connect(LOCACHY_POWER_SOCK, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL) : -1;
        if (views && view_link < 0) say("labwc-control: cannot reach process 1 for a view's input: %s", strerror(errno));
        view_report("view-active");
        if (!views) watch_idle(1); /* the screens that come back count from now */
    }
    apply_monitors(event);
}

static void config_watch_event(const struct inotify_event *ev, void *arg)
{
    (void)arg;
    int lost = ev->mask & (IN_Q_OVERFLOW | IN_IGNORED);
    if (lost || (ev->len && (!strcmp(ev->name, strrchr(MONITORS_CONF, '/') + 1) ||
                             !strcmp(ev->name, strrchr(MONITOR_PROFILES_CONF, '/') + 1)))) layout.scheduled = uptime() + 0.3;
    if (ev->len && !strcmp(ev->name, strrchr(MONITOR_RUNTIME_CONF, '/') + 1)) layout.scheduled = uptime();
    if (lost || (ev->len && (!strcmp(ev->name, strrchr(RC_CONF, '/') + 1) ||
                             !strcmp(ev->name, base_path_name(KEEP_AWAKE_STATE))))) watch_idle(0);
}

static void seat_request(void)
{
    char msg[32];
    ssize_t n = recv(seat_requests, msg, sizeof msg, MSG_DONTWAIT | MSG_TRUNC);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        close(seat_requests);
        seat_requests = -1;
        watch_idle(0); /* restore what we switched off before parking the timers */
        return;
    }
    static const struct { const char *name; int active, wake, activity; } commands[] = {
        { "seat-release", 0, 1, 0 }, { "seat-take", 1, 0, 0 },
        { "wake-screen", -1, 1, 0 }, { "bar-activity", -1, 1, 1 },
    };
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
        if ((size_t)n != strlen(commands[i].name) || memcmp(msg, commands[i].name, (size_t)n)) continue;
        int active = commands[i].active;
        if (active >= 0) seat_active = active;
        if (commands[i].wake) power_batch(POWER_ON, 0);
        if (active >= 0) {
            if (active) idle_minutes = blank_minutes = -1;
            watch_idle(0);
            if (active && layout.reload && power_phase == POWER_AWAKE) layout.scheduled = uptime() + 0.1;
        } else if (commands[i].activity) {
            /* Debounce a burst of activity so it cannot repeatedly re-arm Wayland timers. */
            static double last_reset = -10.0;
            double now = uptime();
            if (seat_active && idle_notifier && seat && now - last_reset >= 2.0) {
                last_reset = now;
                watch_idle(1);
            }
        }
        return;
    }
}

/* Setup */

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    (void)data;
    static const struct wl_binding globals[] = {
        { .type = &wl_seat_interface, .max = 1, .slot = &seat },
        { .type = &ext_idle_notifier_v1_interface, .max = 2, .slot = &idle_notifier },
        { .type = &wp_security_context_manager_v1_interface, .max = 1, .slot = &security },
        { .type = &zwlr_output_power_manager_v1_interface, .max = 1, .slot = &power_manager },
    };
    const struct wl_binding *bound = wl_bind_table(registry, name, interface, version, globals,
                                                   sizeof globals / sizeof *globals, 0);
    if (bound) {
        if (bound->type == &zwlr_output_power_manager_v1_interface && !power_manager_name) {
            power_manager_name = name;
            watch_idle(0);
        }
        return;
    }
    if (strcmp(interface, wl_output_interface.name) == 0) {
        struct power_output *o = calloc(1, sizeof *o);
        if (o && wl_output_watch(&o->watch, registry, name, version) == 0) {
            o->next = power_outputs; power_outputs = o;
        } else {
            free(o);
            power_inventory_failed = 1;
        }
        power_batch(POWER_ON, 0);
    } else if (!wl_toplevel_list_bind(&windows, registry, name, interface, version)) {
        wl_heads_bind(&inventory, registry, name, interface, version);
    }
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    if (power_manager && name == power_manager_name) {
        zwlr_output_power_manager_v1_destroy(power_manager);
        power_manager = NULL;
        power_manager_name = 0;
        watch_idle(0);
        return;
    }
    for (struct power_output **p = &power_outputs; *p; p = &(*p)->next) {
        struct power_output *o = *p;
        if (!o->watch.snapshot.output || o->watch.snapshot.global != name) continue;
        wl_output_unwatch(&o->watch);
        if (power_phase == POWER_AWAKE) { *p = o->next; free(o); }
        /* During a power cycle global removal alone does not invalidate
         * the retained control. Its failed event does. */
        break;
    }
}

static const struct wl_registry_listener registry_listener = { global, global_remove };

/* Both client forms become one bounded packet on the private seat link. */
static void seat_forward_request(const char *action, const char *args, char *reply, size_t size)
{
    if (seat_requests < 0) {
        snprintf(reply, size, "error no seat to pass window requests to");
        return;
    }
    char program[64], msg[16 + sizeof program + BASE_NATIVE_TARGET_MAX];
    const char *fields[4] = { "app", action, args, NULL }, *ok;
    if (!action) {
        size_t len = strcspn(args, " ");
        const char *target = args[len] ? args + len + 1 : "";
        if (!len || len >= sizeof program) goto malformed;
        memcpy(program, args, len);
        program[len] = '\0';
        const struct base_native_program *p = base_native_find(program);
        if (!p || (p->flags & BASE_NATIVE_DIRECT_ONLY) || !base_native_validate(p, target, 0)) goto malformed;
        fields[0] = "window";
        fields[1] = program;
        fields[2] = *target ? target : NULL;
        ok = "ok window requested";
    } else {
        int stop = !strcmp(action, "stop");
        if ((!stop && strcmp(action, "open") && strcmp(action, "open-own-tor")) || !base_valid_app_name(args, 0))
            goto malformed;
        ok = stop ? "ok stop requested" : "ok open requested";
    }
    ssize_t n = base_packet_pack(msg, sizeof msg, fields);
    if (n < 0) goto malformed;
    snprintf(reply, size, "%s", seat_send(msg, (size_t)n) ? ok : "error the seat does not take window requests now");
    return;
malformed:
    snprintf(reply, size, "error malformed %s request", action ? "container" : "window");
}

/* Signal order matches the real-time offsets for next, prev and tablet. */
static const char *const actions[] = { "home", "lock", "next", "prev", "tablet" };

static void serve(int listener)
{
    int client = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client < 0) return;
    struct base_unix_peer peer;
    int ok = base_unix_host_peer(client, 0, NULL, &peer) != BASE_PEER_UNKNOWN;
    int from_init = ok && peer.id.pid == 1;
    if (!ok)
        say("labwc-control: pid %d (%s) refused: %s%s", (int)peer.id.pid, peer.comm[0] ? peer.comm : "?",
            peer.cgroup[0] ? "0::" : "", peer.cgroup[0] ? peer.cgroup : errno == ESRCH ? "gone" : strerror(errno));
    base_unix_peer_close(&peer);
    if (!ok) { close(client); return; }
    char request[16 + 64 + 1024], reply[160] = "error unknown request";
    struct pollfd wait = { .fd = client, .events = POLLIN };
    ssize_t n = poll(&wait, 1, 200) > 0 && (wait.revents & POLLIN) ?
        recv(client, request, sizeof request - 1, MSG_DONTWAIT) : -1;
    if (n <= 0) { close(client); return; }
    request[n] = '\0';

    enum dispatch { WATCH = WINDOW_CLOSE + 1, NATIVE, APP, FOCUSED, MONITORS, VIRTUAL };
    static const struct { const char *name; int op, takes_arg, refresh; } commands[] = {
        { "show", WINDOW_SHOW, 1, 1 }, { "raise", WINDOW_RAISE, 1, 1 }, { "close", WINDOW_CLOSE, 1, 1 },
        { "watch", WATCH, 1, 0 }, { "window", NATIVE, 1, 0 }, { "open", APP, 1, 0 },
        { "open-own-tor", APP, 1, 0 }, { "stop", APP, 1, 0 }, { "focused", FOCUSED, 0, 1 },
        { "reload-monitors", MONITORS, 0, 1 }, { "virtual-add", VIRTUAL, 1, 0 }, { "virtual-remove", VIRTUAL, 1, 0 },
    };
    int action = base_text_index(actions, 0, sizeof actions / sizeof *actions, request);
    int sig = action < 0 ? 0 : action == 0 ? SIGUSR1 : action == 1 ? SIGUSR2 : SIGRTMIN + action - 2;
    if (sig) snprintf(reply, sizeof reply, "ok %s", actions[action]);
    for (size_t i = 0; !sig && i < sizeof commands / sizeof *commands; i++) {
        const char *name = commands[i].name;
        size_t len = strlen(name);
        if (strncmp(request, name, len) || request[len] != (commands[i].takes_arg ? ' ' : '\0')) continue;
        const char *args = request + len + commands[i].takes_arg;
        if (commands[i].refresh) wl_display_roundtrip(display);
        switch (commands[i].op) {
        case NATIVE: case APP:
            seat_forward_request(commands[i].op == APP ? name : NULL, args, reply, sizeof reply);
            break;
        case VIRTUAL: {
            const char *act = name + sizeof "virtual-" - 1;
            size_t alen = strcspn(args, " ");
            const char *mode = args + alen;
            int only = !strcmp(mode, " only"), bound = only || !strcmp(mode, " extend");
            if (memchr(request, '\0', (size_t)n)) { snprintf(reply, sizeof reply, "error invalid packet"); break; }
            if (alen <= LOCACHY_VOUT_PREFIX_LEN || alen > LOCACHY_VOUT_NAME_MAX || !transient(args) ||
                strspn(args, LOCACHY_VOUT_NAME_CHARS) != alen || (*mode && (!bound || strcmp(act, "add")))) {
                snprintf(reply, sizeof reply, "error invalid output name or mode");
                break;
            }
            char vpath[sizeof bar_path], vreq[sizeof "remove  extend" + LOCACHY_VOUT_NAME_MAX];
            snprintf(vreq, sizeof vreq, "%s %s", act, args);
            const struct base_deadline dl = { CLOCK_MONOTONIC, base_monotonic_ms() + (only ? 5000 : 1000) };
            int vfd = base_runtime_socket(LOCACHY_VOUT_SOCKET, vpath, sizeof vpath) < 0 ? -1 :
                base_unix_connect(vpath, SOCK_SEQPACKET | SOCK_NONBLOCK, &dl);
            ssize_t vn = vfd < 0 ? -1 : base_packet_exchange(vfd, vreq, strlen(vreq), bound ? client : -1,
                                                             reply, sizeof reply - 1, NULL, &dl, BP_STRICT_CMSG);
            if (vn > 0) reply[vn] = '\0';
            else snprintf(reply, sizeof reply, "error no reply from virtual output control: %s",
                          vn < 0 ? strerror(errno) : "empty reply");
            if (vfd >= 0) close(vfd);
            if (only && vn > 0 && !strncmp(reply, "ok", 2) && power_phase != POWER_AWAKE) power_finish();
            break;
        }
        case WATCH:
            if (!from_init || memchr(request, '\0', (size_t)n) || !base_valid_app_name(args, 1)) {
                snprintf(reply, sizeof reply, "error invalid window watch");
                break;
            }
            if (!windows.mgr || !windows.ownership) {
                snprintf(reply, sizeof reply, "error the compositor offers no managed window control");
                break;
            }
            /* The window list is already subscribed. Arm before checking it;
             * window_done also handles a map received in a later dispatch. */
            base_close(map_client);
            map_client = client;
            base_copy_z(map_owner, sizeof map_owner, args);
            for (struct wl_toplevel *t = windows.first; t; t = t->next)
                if (!strcmp(t->owned_by, map_owner)) { window_done(t); break; }
            return;
        case WINDOW_SHOW: case WINDOW_RAISE: case WINDOW_CLOSE: {
            int do_close = commands[i].op == WINDOW_CLOSE;
            if (!base_valid_app_name(args, 1)) { snprintf(reply, sizeof reply, "error invalid container name"); break; }
            if (!windows.mgr || !windows.ownership || (!seat && !do_close)) {
                snprintf(reply, sizeof reply, "error the compositor offers no managed window control");
                break;
            }
            int count = 0;
            for (struct wl_toplevel *t = windows.first; t; t = t->next) {
                if (strcmp(t->owned_by, args)) continue;
                if (do_close) zwlr_foreign_toplevel_handle_v1_close(t->handle);
                else wl_toplevel_activate(t, seat);
                count++;
            }
            wl_display_flush(display);
            if (count || do_close) { snprintf(reply, sizeof reply, "ok %s %d", do_close ? "closed" : "shown", count); break; }
            char bar_req[96], answer[128];
            snprintf(bar_req, sizeof bar_req, "show %.63s", args);
            if (commands[i].op == WINDOW_SHOW &&
                base_unix_exchange(bar_path, bar_req, strlen(bar_req), answer, sizeof answer, 100) > 3 &&
                !strncmp(answer, "ok ", 3))
                snprintf(reply, sizeof reply, "ok shown 0, %s", answer + 3);
            else snprintf(reply, sizeof reply, "error no window of %.63s is open", args);
            break;
        }
        case FOCUSED: {
            const struct wl_toplevel *w = windows.first;
            while (w && !w->activated) w = w->next;
            const char *owner = wl_toplevel_container(w);
            snprintf(reply, sizeof reply, owner[0] ? "ok %.63s" : "ok", owner);
            break;
        }
        case MONITORS:
            apply_monitors(NULL);
            snprintf(reply, sizeof reply, inventory.manager ? "ok monitors" :
                     "error the compositor offers no output management");
            break;
        }
        break;
    }
    const struct iovec out = { reply, strlen(reply) };
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 100 };
    (void)base_packet_sendv(client, &out, 1, NULL, 0, &(struct base_packet_spec){
        .max_bytes = out.iov_len, .deadline = &deadline });
    close(client);
    if (sig) kill(getppid(), sig); /* The seat asks process 1 after the reply. */
}

int main(int argc, char **argv)
{
    if (argc == 3 && (!strcmp(argv[1], "--action") || !strcmp(argv[1], "--close"))) {
        int close_window = argv[1][2] == 'c', count = 0;
        const char *arg = argv[2];
        char request[96], reply[64], path[sizeof bar_path];
        if (close_window) {
            if (!base_valid_app_name(arg, 1)) return 2;
            snprintf(request, sizeof request, "close %.63s", arg);
            arg = request;
        } else if (base_text_index(actions, 0, sizeof actions / sizeof *actions, arg) < 0) return 2;
        if (base_runtime_socket("locachy-control.sock", path, sizeof path) < 0 ||
            base_unix_exchange(path, arg, strlen(arg), reply, sizeof reply, 1000) <= 0 || strncmp(reply, "ok ", 3)) return 1;
        return close_window && (sscanf(reply, "ok closed %d", &count) != 1 || count <= 0);
    }
    if (argc != 1) return 2;
    char container_path[sizeof bar_path], control_path[sizeof bar_path];
    if (base_runtime_socket("locachy-0", container_path, sizeof container_path) < 0 ||
        base_runtime_socket("locachy-control.sock", control_path, sizeof control_path) < 0 ||
        base_runtime_socket(BAR_SOCKET, bar_path, sizeof bar_path) < 0) {
        say("labwc-control: cannot use XDG_RUNTIME_DIR: %m");
        return 1;
    }
    const char *requests = getenv("LOCACHY_SEAT_REQUESTS");
    if (requests && *requests) {
        seat_requests = atoi(requests);
        if (seat_requests < 3 || fcntl(seat_requests, F_SETFD, FD_CLOEXEC) < 0) seat_requests = -1;
    }
    unsetenv("LOCACHY_SEAT_REQUESTS");
    const int signals[] = { SIGTERM, SIGINT };
    int sigfd = base_signalfd_open(signals, sizeof signals / sizeof *signals, 1, NULL);
    if (sigfd < 0) { say("labwc-control: signalfd: %m"); return 1; }
    display = wl_display_connect_wait();
    if (!display) { say("labwc-control: cannot connect to the compositor"); return 1; }
    windows.ops = &window_ops;
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    if (!security) { say("labwc-control: the compositor has no security contexts; no display for containers"); return 1; }
    /* Set up the containers' display before exposing the control socket. */
    int fd = base_unix_listen(container_path, SOCK_STREAM, 0666), keep[2];
    if (fd < 0) { say("labwc-control: cannot listen on %s: %m", container_path); return 1; }
    if (pipe2(keep, O_CLOEXEC) < 0) {
        say("labwc-control: no pipe for the containers' display: %m");
        unlink(container_path);
        return 1;
    }
    struct wp_security_context_v1 *context = wp_security_context_manager_v1_create_listener(security, fd, keep[0]);
    int ready = 0;
    if (context) {
        wp_security_context_v1_set_sandbox_engine(context, "locachy");
        wp_security_context_v1_set_app_id(context, "container");
        wp_security_context_v1_commit(context);
        wp_security_context_v1_destroy(context);
        ready = wl_display_roundtrip(display) >= 0;
    }
    if (!ready) say("labwc-control: cannot create the containers' display: %m");
    close(fd);
    close(keep[0]);
    if (!ready) { unlink(container_path); return 1; }
    int listener = base_unix_listen(control_path, SOCK_SEQPACKET, 0600);
    if (listener < 0) {
        say("labwc-control: cannot listen on %s: %m", control_path);
        unlink(container_path);
        return 1;
    }
    mkdir("/run/locachy", 0755);
    const struct base_watch_spec wspec[] = {
        { "/etc/locachy", IN_CLOSE_WRITE | IN_MOVED_TO },
        { "/run/locachy", IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE },
    };
    int watch = base_inotify_open(wspec, 2, NULL);
    if (watch < 0) watch = base_inotify_open(wspec, 1, NULL);
    watch_idle(0);
    say("labwc-control: containers' display %s (window control %s, output management %s, idle notify %s, output power %s)",
        container_path, windows.mgr ? "yes" : "no", inventory.manager ? "yes" : "no", idle_notifier ? "yes" : "no",
        power_manager ? "yes" : "no");
    int status = 0;
    for (;;) {
        struct pollfd p[] = {
            {0}, { listener, POLLIN, 0 }, { watch, POLLIN, 0 },
            { seat_requests, POLLIN, 0 }, { sigfd, POLLIN, 0 }, { map_client, POLLIN, 0 },
        };
        int prepared;
        while ((prepared = wl_poll_prepare(display, &p[0])) > 0 && wl_display_dispatch_pending(display) >= 0) {}
        if (prepared != 0) break;
        double next = layout.scheduled > 0 && (wake_at <= 0 || layout.scheduled < wake_at) ? layout.scheduled : wake_at;
        double left = next - uptime();
        int timeout = next <= 0 ? -1 : left > 0 ? (int)(left * 1000) + 1 : 0;
        int ready = poll(p, sizeof p / sizeof *p, timeout);
        if (wl_poll_finish(display, p[0].revents, ready) < 0) {
            if (ready < 0 && errno == EINTR) continue;
            break;
        }
        if (p[4].revents) {
            if (!(p[4].revents & POLLIN) || base_signalfd_drain(sigfd, NULL, NULL) < 0) {
                say("labwc-control: cannot read termination signals");
                status = 1;
            }
            break;
        }
        if (p[5].revents && map_client >= 0) { close(map_client); map_client = -1; }
        if (p[3].revents & (POLLIN | POLLHUP | POLLERR)) seat_request();
        if (wl_display_dispatch_pending(display) < 0) break;
        if (p[1].revents & POLLIN) serve(listener);
        if ((p[2].revents & POLLIN) && base_inotify_drain(watch, 1, config_watch_event, NULL) < 0)
            say("labwc-control: reading configuration events: %s", strerror(errno));
        if (wake_at > 0 && uptime() >= wake_at && power_phase == POWER_ON) power_batch(POWER_ON, wake_tries);
        if (layout.scheduled > 0 && uptime() >= layout.scheduled) {
            layout.scheduled = 0;
            wl_display_roundtrip(display);
            apply_monitors(NULL);
        }
    }
    unlink(container_path); unlink(control_path); close(keep[1]); close(sigfd);
    return status;
}
