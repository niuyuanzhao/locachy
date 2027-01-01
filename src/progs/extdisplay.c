/*
 * extdisplay: extended display, and with --send this computer's screen on
 * another one (tools/EXTDISPLAY.md).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "internal.h"
#include "peers.h"
#include "session.h"
#include "textsel.h"
#include "ui-form.h"
#include "extdisplay-ipc.h"
#include "extdisplay-protocol.h"
#include "extdisplay-setup.h"
#include "extdisplay-update.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/close_range.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define BG           theme_rgb(THEME_BG, 0x101820)
#define PANEL        theme_rgb(THEME_PANEL, 0x203048)
#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0xD0E8FF)
#define DIM          theme_rgb(THEME_DIM, 0x90A8C0)
#define WARN         theme_rgb(THEME_WARNING, 0xFFB080)
#define ACCENT       theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ON_ACCENT    theme_rgb(THEME_ON_ACCENT, 0x101820)
#define HANDSHAKE_S 8.0
#define RELEASE_DRAIN_MS 250

static volatile sig_atomic_t stop;
static volatile sig_atomic_t leave; /* the lid was closed under the picture shown here; the views go on (init.c, lid_changed) */
static int wake = -1; /* an eventfd: a signal ends a wait that has no other end */
static struct extdisplay_setup setup = { .fd = -1, .stream = -1 };
static int diagnostics, selected_host = -1;
static struct extdisplay_auto auto_state;
enum flip_kind { FLIP_NONE, FLIP_REPAINT, FLIP_SHM, FLIP_DMABUF };
struct session_state {
    int ipc, active, outside_cancelled, dmabuf_active, panel_dark;
    uint32_t *frame, frame_w, frame_h, peer_input;
    size_t frame_bytes;
    struct pending_flip { enum flip_kind kind; int slot, scanning; double sent_at; } flip;
    int caps_offered, caps_remote_state;
    struct extdisplay_touch_frame touch_frame;
    int vx, vy, vw, vh, panel_w, panel_h;
};
static char decode_mode[16] = "auto";
static char extdisplay_card_cfg[64];
static char display_card_cfg[64];
/* How the last session stands or why it ended (untranslated, N_), shown on
 * the setup screen; final: retrying the same link cannot change it, so
 * automatic pairing waits for the person (Enter, F5) or a changed link. */
static struct session_notice { const char *state, *detail; int final; } notice;
/* The setup screen's message (what Ctrl+C copies with nothing selected) and
 * what the last copy did. */
static char message[EXTDISPLAY_SETUP_LINE + 128];
static struct ui_notice copied;
static const char *quit_viewer; /* live viewer named in the pending quit question, or NULL */

enum {
    HIT_LIST = 100, /* HIT_LIST + i: visible lobby or cable interface row i */
    HIT_ACT_BASE = 200,
    HIT_YES = HIT_ACT_BASE, HIT_NO, HIT_ENTER, HIT_ESC, HIT_PAIR, HIT_REMEMBER,
    HIT_DEFAULT, HIT_SEND_OPT, HIT_DETAILS, HIT_RESCAN, HIT_HELP, HIT_QUIT,
    HIT_ACT_END,
};
struct setup_button { const char *label; int hit, accent; };
static const struct { int key, mods; } hit_keys[HIT_ACT_END - HIT_ACT_BASE] = {
    [HIT_YES - HIT_ACT_BASE]      = { 'y', 0 },
    [HIT_NO - HIT_ACT_BASE]       = { 'n', 0 },
    [HIT_ENTER - HIT_ACT_BASE]    = { '\n', 0 },
    [HIT_ESC - HIT_ACT_BASE]      = { 27, 0 },
    [HIT_PAIR - HIT_ACT_BASE]     = { 'p', 0 },
    [HIT_REMEMBER - HIT_ACT_BASE] = { 'r', 0 },
    [HIT_DEFAULT - HIT_ACT_BASE]  = { 'd', 0 },
    [HIT_SEND_OPT - HIT_ACT_BASE] = { 's', 0 },
    [HIT_DETAILS - HIT_ACT_BASE]  = { K_F1 + 1, 0 },
    [HIT_RESCAN - HIT_ACT_BASE]   = { K_F1 + 4, 0 },
    [HIT_HELP - HIT_ACT_BASE]     = { K_F1, 0 },
    [HIT_QUIT - HIT_ACT_BASE]     = { 'q' & 31, KEYS_CTRL },
};
static int hit_items[EXTDISPLAY_BROKER_SLOTS];
static int hit_item_count, hit_item_is_iface;

/* The two ways of use (tools/EXTDISPLAY.md), and all they differ in. In the first
 * the host that is chosen shows its picture on this screen. In the second (sends)
 * it shows this computer's, once its person asks there: the offer says that there
 * is nothing else, also on wired networks without extdisplay_lan; only a paired
 * host can be chosen; and it goes on while another program has the screens. */
static const struct way {
    const char *option, *title, *keys_title;
    struct ui_help_line keys[3]; /* before setup_keys */
    int sends;
    int reasons;                 /* why the picture ended: extdisplay_setup_reason_text's kind */
    const char *intro[2];        /* with the cable only, and with the network too */
    const char *choose, *nobody, *lan_waiting;
} ways[] = {
    { .title = N_("Extended display"), .keys_title = N_("Extended display keys"), .reasons = 1,
      .keys = { { "Enter", N_("Connect the selected link or show the selected host") },
                { "S", N_("Allow paired computers to show this screen, or no more") },
                { "Super+Esc", N_("Home") } },
      .intro = { N_("Connect a Thunderbolt/USB4 link to the host."),
                 N_("Connect a Thunderbolt/USB4 cable, or connect from a host on the same network.") },
      .choose = N_("Choose a host to show its display."),
      .nobody = N_("Waiting for a host to connect automatically..."),
      .lan_waiting = N_("Waiting for a local network with IPv6 (Ethernet or Wi-Fi).") },
    { .option = "--send", .title = N_("Send screen"), .keys_title = N_("Send screen keys"), .reasons = 3, .sends = 1,
      .keys = { { "Enter", N_("Connect the selected link, or show this screen on the selected computer") },
                { "Enter", N_("While it is shown there: the keyboard and mouse go to what is shown") },
                { "Super+Esc", N_("There: home, and from home back to this panel; here: home, and the sending goes on") } },
      .intro = { N_("Connect a paired computer by Thunderbolt/USB4 or network cable."),
                 N_("A paired computer shows this screen once it is opened there.") },
      .choose = N_("Choose a computer to show this screen on."),
      .nobody = N_("No computer is paired yet.  P: pair one by code"),
      .lan_waiting = N_("No wired network yet. For Wi-Fi, see Settings, Input & Output.") },
};
static const struct way *way = ways;

/* This computer's screen on paired computers. In the first way the option
 * (rc.conf extdisplay_send) lets them ask, nothing more: while it is on the broker
 * takes viewers, beside whatever this screen shows. An engine runs for each view. */
static struct {
    struct extdisplay_views views;
    int option, installed; /* rc.conf's, and whether the engine's program is there */
    int on;                /* the broker was told to take viewers */
    int rc;                /* inotify: rc.conf changed */
    int in_session;
    double ask_at;         /* the engine's next stats are asked for */
} sending = { .views = { .fd = -1 }, .rc = -1 };

static int remote_update_enabled, reloading, need_pointer_open;
enum updater_signal { UPDATER_REQUESTED = 1, UPDATER_FLUSHED = 2, UPDATER_DONE = UPDATER_REQUESTED | UPDATER_FLUSHED };
static struct {
    pid_t pid;
    int fd, slot;
    unsigned reload;
} updater = { .fd = -1, .slot = -1 };

static void updater_close(void)
{
    base_close(updater.fd);
    if (updater.pid > 0) {
        /* EOF requests a clean exit; the grace bounds a stuck local helper. */
        if (base_child_wait(updater.pid, 200, 0, NULL) < 0 && errno == ETIMEDOUT)
            (void)base_child_wait(updater.pid, 0, 0, NULL);
    }
    updater.pid = 0;
    updater.fd = updater.slot = -1;
    updater.reload = 0;
}

/* Either the agent's request or the broker's flush can arrive first. */
static int updater_reload(enum updater_signal signal)
{
    updater.reload |= (unsigned)signal;
    if (updater.reload != UPDATER_DONE) return 0;
    reloading = stop = 1;
    return 1;
}

static void on_rc_load(void)
{
    char mode[16] = "", seconds[32] = "", host[EXTDISPLAY_SETUP_PEER_ID + 1] = "";
    struct conf_field fields[] = {
        { "extdisplay_decode", mode, sizeof mode, 0 },
        { "extdisplay_card", extdisplay_card_cfg, sizeof extdisplay_card_cfg, 0 },
        { "display_card", display_card_cfg, sizeof display_card_cfg, 0 },
        { "extdisplay_choose_seconds", seconds, sizeof seconds, 0 },
        { "extdisplay_default_host", host, sizeof host, 0 },
        { "extdisplay_send", &sending.option, CONF_FIELD_BOOL, 0 },
        { "extdisplay_remote_update", &remote_update_enabled, CONF_FIELD_BOOL, 0 },
    };
    snprintf(decode_mode, sizeof decode_mode, "auto");
    extdisplay_card_cfg[0] = display_card_cfg[0] = '\0';
    sending.option = remote_update_enabled = 0;
    rc_read_fields(fields, sizeof fields / sizeof fields[0]);
    char *end;
    long delay = strtol(seconds, &end, 10);
    auto_state.choose_seconds = end != seconds && !*end && delay >= 0 && delay <= EXTDISPLAY_CHOOSE_SECONDS_MAX ?
                                (int)delay : EXTDISPLAY_CHOOSE_SECONDS_DEFAULT;
    base_copy_z(auto_state.default_host, sizeof auto_state.default_host, base_peer_id_valid(host) ? host : "");
    if (!strcmp(mode, "auto") || !strcmp(mode, "hw") || !strcmp(mode, "sw"))
        snprintf(decode_mode, sizeof decode_mode, "%s", mode);
}

static void ending(int sig)
{
    int error = errno;
    if (sig == SIGURG) leave = 1;
    else stop = 1;
    if (write(wake, &(const uint64_t){ 1 }, sizeof(uint64_t)) < 0) { } /* it is counted already */
    errno = error;
}

/* A session is a live link: process 1 does not freeze this program, and leaves
 * the keys to the host. For the views alone it only does not freeze it: they go
 * on in the background, and Home and the lock key work here. */
static void link_hold(int session)
{
    sending.in_session = session;
    (void)base_session_hold(session ? BASE_HOLD_LINK : (sending.on || remote_update_enabled) ? BASE_HOLD_BACKGROUND : BASE_HOLD_NONE);
}

/* This computer's keyboards: with this program, or in the view, where process 1
 * brings them when it begins and at home here (session.h). */
static int keys_here(void)
{
    int fd;
    return keys_fds(&fd, 1) > 0;
}

/* What the broker does for the views: as the option says, or what this program was opened for. */
static void send_follow(void)
{
    int on = sending.installed && (way->sends || sending.option);
    if (on == sending.on ||
        extdisplay_setup_request(&setup, way->sends ? EXTDISPLAY_SETUP_SEND_NOW :
                                         on ? EXTDISPLAY_SETUP_SEND_ON : EXTDISPLAY_SETUP_SEND_OFF, -1) < 0) return;
    sending.on = on;
    link_hold(sending.in_session);
}

enum { SEND_ENGINES, SEND_RC, UPDATE_NOTIFY, SEND_FDS };

/* Insert the optional sender watchers after the caller's own descriptors. */
static int poll_display(struct pollfd *p, int own, int timeout)
{
    p[own + SEND_ENGINES] = (struct pollfd){ sending.views.fd, POLLIN, 0 };
    p[own + SEND_RC] = (struct pollfd){ sending.rc, POLLIN, 0 };
    p[own + UPDATE_NOTIFY] = (struct pollfd){ updater.fd, POLLIN, 0 };
    int key = key_poll_many(p, own + SEND_FDS, timeout);
    if (key) (void)poll(p, (nfds_t)(own + SEND_FDS), 0); /* queued input must not starve the channels */
    return key;
}

/* 1 to draw the setup screen again. */
static int send_events(const struct pollfd p[SEND_FDS])
{
    if (p[SEND_ENGINES].revents) {
        extdisplay_views_service(&sending.views, uptime());
        /* An engine that failed can end after the broker's word for it, which blames the other computer. */
        if (way->sends && sending.views.why && notice.detail == extdisplay_setup_reason_text("peer-closed", way->reasons))
            notice.detail = sending.views.why;
    }
    int changed = p[SEND_RC].revents && base_inotify_name_changed(sending.rc, base_path_name(RC_CONF));
    if (changed) {
        on_rc_load();
        if (!remote_update_enabled) updater_close();
        send_follow();
        link_hold(sending.in_session);
    }
    if (p[UPDATE_NOTIFY].fd == updater.fd && p[UPDATE_NOTIFY].revents) {
        char verb[sizeof EXTDISPLAY_UPDATE_RELOAD];
        ssize_t n = recv(updater.fd, verb, sizeof verb, MSG_DONTWAIT);
        if (n == (ssize_t)sizeof verb - 1 && !memcmp(verb, EXTDISPLAY_UPDATE_RELOAD, sizeof verb - 1))
            (void)updater_reload(UPDATER_REQUESTED);
        else if (n >= 0 || (errno != EAGAIN && errno != EINTR)) updater_close();
    }
    return p[SEND_ENGINES].revents || changed;
}

/* The session ends: the log line (format) says why, the setup screen shows
 * detail (N_). -1, with errno as it was. */
static int __attribute__((format(printf, 2, 3))) disconnected(const char *msg_detail, const char *format, ...)
{
    int error = errno;
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    say("%s", line);
    notice = (struct session_notice){ N_("Disconnected"), msg_detail, 0 };
    errno = error;
    return -1;
}

static int input_allowed(void)
{
    return base_session_fd() >= 0 ? base_session_input_allowed() : control_fd() >= 0;
}

static int send_worker(struct session_state *s, uint32_t op, uint32_t width, const char *text, int n, const char *what)
{
    int motion = op == EXTDISPLAY_IPC_INPUT_MOTION;
    if (op == EXTDISPLAY_IPC_INPUT || motion) {
        if (!text && op == EXTDISPLAY_IPC_INPUT) {
            s->outside_cancelled = 1;
            if (!s->active) return 0;
            text = EXTDISPLAY_CANCEL_JSON;
            n = sizeof EXTDISPLAY_CANCEL_JSON - 1;
        } else if (n < 0 || !input_allowed()) return 0;
    }
    if (s->ipc < 0 || n < 0 || n > (int)EXTDISPLAY_IPC_TEXT) { errno = s->ipc < 0 ? EBADF : EINVAL; return -1; }
    struct extdisplay_ipc m = { .magic = EXTDISPLAY_IPC_MAGIC, .op = op, .width = width, .length = (uint32_t)n };
    if (n) memcpy(m.text, text, (size_t)n);
    /* Only motion and scroll updates may be shed. Losing a transition would
     * leave the sender's input state out of sync until disconnect. */
    const struct iovec iov = { &m, sizeof m };
    const struct base_deadline d = { CLOCK_MONOTONIC, motion ? 0 : base_monotonic_ms() + 250 };
    const struct base_packet_spec spec = { .max_bytes = sizeof m, .deadline = &d, .flags = motion ? BP_NONBLOCK : 0 };
    int rc = base_packet_sendv(s->ipc, &iov, 1, NULL, 0, &spec);
    if (rc < 0) {
        if (motion && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (errno == ETIMEDOUT) errno = EAGAIN;
        if (what) disconnected(N_("The decoder channel ended."), "extdisplay: %s send failed (%s)", what, strerror(errno));
    }
    return rc;
}

/* Process 1's lock state is authoritative. Managed sessions use the owner
 * channel and direct-screen sessions use LOCACHY_CONTROL, both through
 * base_session_caps(). Unmanaged sessions fail closed and omit capsLock. */
static int caps_reapply(const struct session_state *s)
{
    if (s->caps_remote_state < 0 || !input_allowed()) return 0;
    if (!(s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK) && !s->caps_offered) return 0;
    return base_session_caps(s->caps_remote_state) >= 0 ? 0 :
           disconnected(N_("The authoritative Caps Lock state could not be updated."),
                        "extdisplay: authoritative Caps Lock update refused");
}

static void viewport(struct session_state *s)
{
    screen_pixels(&s->panel_w, &s->panel_h);
    s->vx = s->vy = 0;
    s->vw = s->panel_w > 0 ? s->panel_w : 1;
    s->vh = s->panel_h > 0 ? s->panel_h : 1;
    if (s->frame_w && s->frame_h) {
        if ((uint64_t)s->vw * s->frame_h <= (uint64_t)s->vh * s->frame_w) s->vh = (int)((uint64_t)s->vw * s->frame_h / s->frame_w);
        else s->vw = (int)((uint64_t)s->vh * s->frame_w / s->frame_h);
        if (s->vw < 1) s->vw = 1;
        if (s->vh < 1) s->vh = 1;
        s->vx = (s->panel_w - s->vw) / 2;
        s->vy = (s->panel_h - s->vh) / 2;
    }
}

/* New CPU pictures need an ACK; redraws of the same mapping do not. */
static int draw(struct session_state *s, enum flip_kind kind)
{
    if (!screen_output_count()) return 0;
    viewport(s);
    if (s->panel_dark) return 0;
    if (s->frame && s->frame_w && s->frame_h) {
        if (s->flip.kind) return 1;
        int result = screen_present_shm_flip(s->frame, s->frame_w, s->frame_h);
        if (result == 1) s->flip = (struct pending_flip){ .kind = kind, .slot = -1, .scanning = -1, .sent_at = uptime() };
        if (result >= 0 || kind == FLIP_SHM) return result;
        if (s->vw == (int)s->frame_w && s->vh == (int)s->frame_h) {
            if (s->vx > 0) {
                screen_fill_px(0, 0, s->vx, s->panel_h, 0x000000);
                screen_fill_px(s->vx + s->vw, 0, s->panel_w - (s->vx + s->vw), s->panel_h, 0x000000);
            }
            if (s->vy > 0) {
                screen_fill_px(0, 0, s->panel_w, s->vy, 0x000000);
                screen_fill_px(0, s->vy + s->vh, s->panel_w, s->panel_h - (s->vy + s->vh), 0x000000);
            }
            screen_blit(s->vx, s->vy, s->vw, s->vh, s->frame, s->vw);
        } else {
            screen_fill_px(0, 0, s->panel_w, s->panel_h, 0x000000);
            uint32_t *line = malloc((size_t)s->vw * sizeof *line);
            for (int y = 0; line && y < s->vh; y++) {
                const uint32_t *src = s->frame + (size_t)((uint64_t)y * s->frame_h / (unsigned)s->vh) * s->frame_w;
                for (int x = 0; x < s->vw; x++) line[x] = src[(uint64_t)x * s->frame_w / (unsigned)s->vw];
                screen_blit(s->vx, s->vy + y, s->vw, 1, line, s->vw);
            }
            free(line);
        }
    } else if (s->dmabuf_active) return 0;
    else screen_fill_px(0, 0, s->panel_w, s->panel_h, 0x000000);
    screen_flush();
    return 0;
}

static double pointer_position(double pixel, int origin, int span)
{
    if (span <= 1) return 0;
    return isnan(pixel) ? pixel : fmin(1, fmax(0, (pixel - origin) / (span - 1)));
}

/* Raw multi-touch and stylus events when negotiated with the peer. */
static int raw_pointer_input(struct session_state *s)
{
    struct pointer_raw_event re;
    char text[EXTDISPLAY_IPC_TEXT];
    while (pointer_raw_next(&re)) {
        if (!s->active) continue;
        int is_gesture = re.kind >= POINTER_RAW_GESTURE_PINCH && re.kind <= POINTER_RAW_GESTURE_PRESS;
        if (!is_gesture && re.kind != POINTER_RAW_CANCEL && (s->vw < 1 || s->vh < 1)) continue;
        double x = pointer_position(re.x, s->vx, s->vw);
        double y = pointer_position(re.y, s->vy, s->vh);
        s->outside_cancelled = 0;
        struct extdisplay_input_event event;
        int add = 0;
        enum extdisplay_touch_state st = EXTDISPLAY_TOUCH_DOWN;
        switch (re.kind) {
        case POINTER_RAW_TOUCH_DOWN: case POINTER_RAW_TOUCH_MOVE:
        case POINTER_RAW_TOUCH_UP: case POINTER_RAW_TOUCH_CANCEL: case POINTER_RAW_TOUCH_FRAME:
            add = re.kind != POINTER_RAW_TOUCH_FRAME;
            if (add && (re.slot < 0 || re.slot >= (int)EXTDISPLAY_TOUCH_POINTS_MAX)) continue;
            st = (enum extdisplay_touch_state)(re.kind - POINTER_RAW_TOUCH_DOWN);
            if (add && extdisplay_touch_frame_add(&s->touch_frame, re.slot, st, x, y, re.xmm, re.ymm) == 0) continue;
            event = (struct extdisplay_input_event){ .kind = EXTDISPLAY_INPUT_EVENT_TOUCH,
                .touch = { s->touch_frame.points, s->touch_frame.count } };
            break;
        case POINTER_RAW_TABLET_PROXIMITY: case POINTER_RAW_TABLET_AXIS:
        case POINTER_RAW_TABLET_TIP: case POINTER_RAW_TABLET_BUTTON:
            event = (struct extdisplay_input_event){ .kind = EXTDISPLAY_INPUT_EVENT_TABLET, .tablet = { &re, x, y } };
            break;
        case POINTER_RAW_GESTURE_PINCH: case POINTER_RAW_GESTURE_SWIPE:
        case POINTER_RAW_GESTURE_HOLD: case POINTER_RAW_GESTURE_TAP: case POINTER_RAW_GESTURE_PRESS:
            event = (struct extdisplay_input_event){ .kind = EXTDISPLAY_INPUT_EVENT_GESTURE, .gesture = &re };
            break;
        case POINTER_RAW_CANCEL:
            s->touch_frame.count = 0;
            if (send_worker(s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL) < 0) return -1;
            continue;
        default: continue;
        }
        enum extdisplay_ipc_op op;
        int n = extdisplay_input_json(text, sizeof text, &op, &event);
        if (event.kind == EXTDISPLAY_INPUT_EVENT_TOUCH) {
            s->touch_frame.count = 0;
            if (add) (void)extdisplay_touch_frame_add(&s->touch_frame, re.slot, st, x, y, re.xmm, re.ymm);
        }
        if (n >= 0 && send_worker(s, op, 0, text, n, NULL) < 0) return -1;
    }
    return 0;
}

/* Pure pointer motion, coalesced: the latest position and the summed deltas. */
struct motion { int have, delta, x, y; double dx, dy; };

/* Sends the coalesced motion when there is one (send), and starts anew: 0, or -1. */
static int motion_flush(struct session_state *s, struct motion *m)
{
    char text[256];
    enum extdisplay_ipc_op op;
    if (!m->have) return 0;
    int n = extdisplay_input_json(text, sizeof text, &op, &(const struct extdisplay_input_event){
        .kind = EXTDISPLAY_INPUT_EVENT_POINTER, .pointer = { pointer_position(m->x, s->vx, s->vw),
            pointer_position(m->y, s->vy, s->vh), m->delta, m->dx, m->dy },
    });
    *m = (struct motion){0};
    return n < 0 ? 0 : send_worker(s, op, 0, text, n, NULL);
}

/* In a live session, forward raw keys rather than using them as local bindings.
 * In the lobby (no stream), report whether a new key can stop the countdown. */
static int raw_input(struct session_state *s)
{
    int pressed = 0;
    struct base_raw_key e;
    while (base_raw_next(&e)) {
        if (!s) { pressed |= e.state == 1 && !(e.flags & BASE_RAW_LOCAL); continue; }
        /* A local binding is not forwarded: exclusive capture never sets LOCAL. */
        if (e.state == 3 || (e.flags & BASE_RAW_LOCAL)) {
            if ((e.state == 3 || e.state == 1) && send_worker(s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL) < 0) return -1;
            continue;
        }
        /* Once stop is set (SIGTERM from the lid path), nothing new is sent; the
         * cancel at the end of session_run releases what the sender holds. */
        if (!s->active || stop) continue;
        /* In the negotiated mode Caps is a semantic lock owned by the peer.
         * Suppress the physical press/release (and any stale local lock bits).
         * A repeat never generates another toggle. */
        if (e.keysym == 0xffe5 && (s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK)) {
            if (!input_allowed()) continue;
            if (e.state == 1) {
                /* Keep local state on Mac's confirmed value until Mac replies. */
                if (s->caps_remote_state >= 0) (void)base_session_caps(s->caps_remote_state);
                if (send_worker(s, EXTDISPLAY_IPC_CAPS_LOCK_TOGGLE, 0u, NULL, 0, NULL) < 0) return -1;
            }
            continue;
        }
        uint32_t mods = e.modifiers, locks = e.locks;
        if (s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK) { mods &= ~EXTDISPLAY_MOD_CAPS; locks &= ~EXTDISPLAY_LOCK_CAPS; }
        char text[256];
        int n = extdisplay_input_json(text, sizeof text, NULL, &(const struct extdisplay_input_event){
            .kind = EXTDISPLAY_INPUT_EVENT_KEY, .key = { e.device, e.code, e.keysym, mods, locks, (int)e.state },
        });
        if (n >= 0 && send_worker(s, EXTDISPLAY_IPC_INPUT, 0, text, n, NULL) < 0) return -1;
    }
    return pressed;
}

enum worker_mode { PRESENT, REVOKE, DRAIN };
enum { WORKER_ENDED = -1, WORKER_RELEASED = -2 };
enum flip_event { CPU_FRAME, DMA_FRAME, REVOKING, FLIP_POLL, FLIP_SHOWN };

static int service_flip(struct session_state *s, enum flip_event event)
{
    enum flip_kind kind = s->flip.kind;
    uint32_t op = EXTDISPLAY_IPC_FRAME_ACK, width = 0;
    int owed = kind == FLIP_DMABUF || kind == FLIP_SHM;
    const char *why = NULL;
    if (event == FLIP_SHOWN) {
        if (s->dmabuf_active) op = EXTDISPLAY_IPC_REFRESH;
        else if (kind != FLIP_SHM && kind != FLIP_REPAINT) return 0;
        s->flip = (struct pending_flip){ .slot = -1, .scanning = -1 };
        owed = s->dmabuf_active || kind == FLIP_SHM;
    } else if (!kind || s->ipc < 0) {
        return 0;
    } else if (screen_flip_complete() > 0) {
        s->flip.kind = FLIP_NONE;
        if (event == CPU_FRAME) owed = kind == FLIP_SHM;
        else if (kind == FLIP_DMABUF) {
            if (s->flip.scanning >= 0 && s->flip.scanning != s->flip.slot) width = (uint32_t)(s->flip.scanning + 1);
            s->flip.scanning = s->flip.slot;
            s->flip.slot = -1;
            owed = event != DMA_FRAME || width != 0;
        }
        if (event == FLIP_POLL) why = "frame ack";
    } else if (event == FLIP_POLL || event == REVOKING) {
        if (screen_flip_fd() < 0) {
            if (event == FLIP_POLL || kind == FLIP_DMABUF) width = EXTDISPLAY_DMABUF_RELEASE_ALL;
            if (event == FLIP_POLL) why = "frame ack";
        } else if (event == FLIP_POLL && uptime() - s->flip.sent_at >= 0.5) {
            say("extdisplay: DRM flip completion timed out; refreshing dma-buf slots");
            screen_flip_reset();
            if (kind == FLIP_DMABUF) op = EXTDISPLAY_IPC_REFRESH;
            else width = EXTDISPLAY_DMABUF_RELEASE_ALL;
            why = "refresh";
        } else {
            return 0;
        }
        s->flip = (struct pending_flip){ .slot = -1, .scanning = -1 };
    } else {
        return 0;
    }
    if (!owed || s->ipc < 0) return 0;
    if (event == REVOKING) {
        struct extdisplay_ipc ack = { .op = op, .width = width };
        (void)extdisplay_ipc_send(s->ipc, &ack);
        return 0;
    }
    int result = send_worker(s, op, width, NULL, 0, why);
    return why ? result : 0;
}

/* 0, 1 to redraw (while revoking: the cancel is confirmed), or WORKER_*. */
static int worker_message(struct session_state *s, enum worker_mode mode, const struct extdisplay_ipc *m,
                          const int *fds, unsigned nfds, int *inhibited, double *started)
{
    if (m->op == EXTDISPLAY_IPC_RELEASE) return WORKER_RELEASED;
    /* The broker saw EOF before we read the worker's last controls.
     * No more frames or input; only release matters now. */
    if (mode == DRAIN) return m->op == EXTDISPLAY_IPC_FAILED ? WORKER_ENDED : 0;
    struct extdisplay_dmabuf info = {0};
    if (m->op == EXTDISPLAY_IPC_DMABUF && m->length == sizeof info) memcpy(&info, m->text, sizeof info);
    int slot = info.generation && info.slot < EXTDISPLAY_DMABUF_SLOTS ? (int)info.slot : -1;
    if (m->op == EXTDISPLAY_IPC_CAPS_LOCK_STATE && m->width <= 1 &&
        (s->caps_offered || (s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK))) {
        s->caps_remote_state = (int)m->width;
        return mode == REVOKE ? 0 : caps_reapply(s);
    }
    int picture = m->op == EXTDISPLAY_IPC_FRAME || m->op == EXTDISPLAY_IPC_DMABUF;
    if (mode == REVOKE || (picture && s->panel_dark)) {
        if (picture) {
            /* Discard the frame, but neither retire the scanout nor free an in-flight slot. */
            struct extdisplay_ipc ack = { .op = EXTDISPLAY_IPC_FRAME_ACK,
                .width = slot >= 0 && slot != s->flip.scanning && slot != s->flip.slot ? (uint32_t)(slot + 1) : 0u };
            (void)extdisplay_ipc_send(s->ipc, &ack);
        }
        return m->op == EXTDISPLAY_IPC_CANCELLED;
    }
    switch (m->op) {
    case EXTDISPLAY_IPC_READY: {
        if (!(m->width & 3u) || m->width > 31u) break;
        char hello[EXTDISPLAY_IPC_TEXT], host[EXTDISPLAY_HOST_NAME_MAX], model[64] = "";
        int w, h;
        screen_pixels(&w, &h);
        double scale = screen_scale();
        int refresh = screen_mode_millihz(); /* 0: not known */
        /* At most 120: a host's program that is older than 240 refuses more. */
        uint32_t fps = refresh > 0 ? (uint32_t)base_clamp((refresh + 500) / 1000, 1, 120) : 60u;
        extdisplay_host_name(host, sizeof host); /* the one source: also TXT name= and pairing records */
        base_read_attr("/sys/class/dmi/id", NULL, "product_name", model, sizeof model);
        if (!base_dmi_meaningful(model)) base_read_attr("/sys/class/dmi/id", NULL, "board_name", model, sizeof model);
        if (!base_dmi_meaningful(model)) base_read_attr("/sys/firmware/devicetree/base", NULL, "model", model, sizeof model);
        if (!base_dmi_meaningful(model)) model[0] = '\0';
        uint32_t vcaps = extdisplay_select_video_caps(m->width, decode_mode);
        say("extdisplay: decoder ready (mode=%s, hw_caps=0x%x -> offer%s%s%s%s)", decode_mode, (m->width >> 2) & 7u,
            vcaps & EXTDISPLAY_VCAP_H264 ? " h264" : "", vcaps & EXTDISPLAY_VCAP_HEVC420 ? " hevc420" : "",
            vcaps & EXTDISPLAY_VCAP_HEVC444 ? " hevc444" : "", vcaps & EXTDISPLAY_VCAP_HEVC ? " hevc" : "");
        if (!vcaps) {
            say("extdisplay: no video codec to offer (mode=%s)", decode_mode);
            notice = (struct session_notice){ N_("Unavailable"), strcmp(decode_mode, "hw") == 0 ?
                      N_("GPU hardware decoding is selected, but VA-API decodes neither H.264 nor HEVC here. "
                         "Choose auto or CPU in Settings, Input & Output.") :
                      N_("The decoder offers no video codec."), 1 };
            return WORKER_ENDED;
        }
        s->caps_offered = base_session_caps(-1) >= 0;
        s->caps_remote_state = -1;
        uint32_t offer_input = EXTDISPLAY_INPUT_TOUCH | EXTDISPLAY_INPUT_TABLET | EXTDISPLAY_INPUT_SCREEN_STATE |
                               EXTDISPLAY_INPUT_GESTURE | (s->caps_offered ? EXTDISPLAY_INPUT_CAPS_LOCK : 0u);
        int n = extdisplay_hello_full(hello, sizeof hello, (uint32_t)(w > 0 ? w : 1), (uint32_t)(h > 0 ? h : 1),
                                      scale >= 0.5 && scale <= 4 ? scale : 1.0, fps, vcaps, host, model, offer_input);
        if (send_worker(s, EXTDISPLAY_IPC_HELLO, 0u, hello, n, NULL) < 0) {
            say("extdisplay: hello send failed (%s)", strerror(errno));
            break;
        }
        return 1;
    }
    case EXTDISPLAY_IPC_ACTIVE:
        s->active = 1;
        s->peer_input = (uint32_t)m->width & EXTDISPLAY_INPUT_ALL;
        keys_caps_owner((s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK) != 0);
        if (!(s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK)) s->caps_remote_state = -1;
        else if (caps_reapply(s) < 0) {
            keys_caps_owner(0);
            return WORKER_ENDED;
        }
        pointer_raw_direct(((s->peer_input & EXTDISPLAY_INPUT_TOUCH) ? POINTER_RAW_TOUCH : 0) |
                           ((s->peer_input & EXTDISPLAY_INPUT_TABLET) ? POINTER_RAW_TABLET : 0) |
                           ((s->peer_input & EXTDISPLAY_INPUT_GESTURE) ? POINTER_RAW_GESTURE : 0));
        screen_cursor(CURSOR_NONE);
        link_hold(1);
        if (base_session_fd() >= 0 && !*inhibited && base_session_input_allowed()) {
            if (base_sleep_inhibit(1) < 0) {
                say("extdisplay: managed sleep inhibitor refused");
                notice = (struct session_notice){ N_("Unavailable"), N_("The managed sleep inhibitor was not granted."), 0 };
                return WORKER_ENDED;
            }
            *inhibited = 1;
        }
        *started = uptime();
        notice = (struct session_notice){0};
        return 1;
    case EXTDISPLAY_IPC_CAPS_LOCK_STATE: /* invalid or not negotiated */
        break;
    case EXTDISPLAY_IPC_SCREEN_STATE:
        if (!(s->peer_input & EXTDISPLAY_INPUT_SCREEN_STATE)) break; /* not negotiated */
        if ((int)m->width == !s->panel_dark) return 0;
        s->panel_dark = !m->width;
        say("extdisplay: the sender's screen is %s", s->panel_dark ? "off; this panel follows" : "on");
        /* screen_idle_power says why a connector refused; the panel then keeps its last picture. */
        if (s->panel_dark) {
            if (screen_idle_power(0) < 0) say("extdisplay: the panel stays on with its last picture");
            return 0;
        }
        /* Refused (said above) or not shown now: the next picture or K_SHOWN draws. */
        if (screen_idle_power(1) < 0) return 0;
        (void)service_flip(s, FLIP_SHOWN);
        return 1;
    case EXTDISPLAY_IPC_FRAME: {
        void *pixels = extdisplay_frame_map(nfds ? fds[0] : -1, m);
        if (!pixels) return disconnected(N_("The decoder sent an invalid picture."), "extdisplay: worker sent invalid picture");
        (void)service_flip(s, CPU_FRAME);
        s->flip = (struct pending_flip){ .slot = -1, .scanning = -1 };
        if (s->frame) munmap(s->frame, s->frame_bytes);
        s->dmabuf_active = 0;
        s->frame = pixels;
        s->frame_bytes = (size_t)m->bytes;
        s->frame_w = m->width;
        s->frame_h = m->height;
        /* The acknowledgement (the sender's frameShown) follows the presentation: at the
         * flip's completion (service_flip), or now once the copy without a flip is on screen. */
        int flipped = draw(s, FLIP_SHM);
        if (flipped < 0 && (flipped = draw(s, FLIP_REPAINT)) == 1) s->flip.kind = FLIP_SHM;
        return flipped == 1 ? 0 : send_worker(s, EXTDISPLAY_IPC_FRAME_ACK, 0u, NULL, 0, "frame ack");
    }
    case EXTDISPLAY_IPC_DMABUF: {
        if (m->length != sizeof info) break;
        struct screen_dmabuf_planes planes = {
            .fourcc = info.fourcc, .num_planes = info.num_planes, .slot = info.slot,
            .generation = info.generation, .fds = { -1, -1, -1, -1 },
        };
        for (uint32_t i = 0; i < info.num_planes && i < SCREEN_DMABUF_MAX_PLANES; i++) {
            planes.fds[i] = info.object_index[i] < nfds ? fds[info.object_index[i]] : -1;
            planes.pitches[i] = info.pitches[i];
            planes.offsets[i] = info.offsets[i];
            planes.modifiers[i] = info.modifiers[i];
        }
        (void)service_flip(s, DMA_FRAME);
        errno = 0;
        int ok = screen_present_dmabuf_planes(&planes, m->width, m->height), err = errno;
        if (ok < 0) {
            if (err == ENOENT && slot >= 0 && info.num_planes == 0) {
                s->flip = (struct pending_flip){ .slot = -1, .scanning = -1 };
                return send_worker(s, EXTDISPLAY_IPC_REFRESH, 0u, NULL, 0, "refresh");
            }
            if (err != EAGAIN && err != EBUSY && err != EACCES && err != EPERM) {
                say("extdisplay: dma-buf scanout disabled (%s, fourcc=0x%x, planes=%u, mod=0x%llx); falling back to CPU copy",
                    strerror(err), info.fourcc, info.num_planes, (unsigned long long)info.modifiers[0]);
                s->dmabuf_active = 0;
                s->flip.scanning = s->flip.slot = -1;
                (void)send_worker(s, EXTDISPLAY_IPC_DMABUF_OFF, 0u, NULL, 0, NULL);
            }
            return send_worker(s, EXTDISPLAY_IPC_FRAME_ACK,
                               slot >= 0 && slot != s->flip.scanning ? (uint32_t)(slot + 1) : 0u, NULL, 0, "frame ack");
        }
        s->dmabuf_active = 1;
        s->frame_w = m->width;
        s->frame_h = m->height;
        viewport(s);
        if (s->frame) { munmap(s->frame, s->frame_bytes); s->frame = NULL; }
        uint32_t retired = s->flip.scanning >= 0 && s->flip.scanning != slot ? (uint32_t)(s->flip.scanning + 1) : 0;
        s->flip = ok == 1 ? (struct pending_flip){ FLIP_DMABUF, slot, s->flip.scanning, uptime() }
                          : (struct pending_flip){ FLIP_NONE, -1, slot, 0 };
        return ok == 1 ? 0 : send_worker(s, EXTDISPLAY_IPC_FRAME_ACK, retired, NULL, 0, "frame ack");
    }
    case EXTDISPLAY_IPC_UNAVAILABLE:
        say("extdisplay: worker unavailable");
        notice = (struct session_notice){ N_("Unavailable"), N_("The decoder sandbox or FFmpeg is not available."), 1 };
        return WORKER_ENDED;
    case EXTDISPLAY_IPC_FAILED: {
        char reason[64];
        size_t len = 0;
        for (uint32_t i = 0; i < m->length && len + 1 < sizeof reason; i++) {
            unsigned char ch = (unsigned char)m->text[i];
            if (ch >= 0x20 && ch <= 0x7e) reason[len++] = (char)ch;
        }
        reason[len] = '\0';
        return disconnected(N_("The sender handshake or the stream failed."), "extdisplay: worker ended (%s)",
                            reason[0] ? reason : "unknown");
    }
    case EXTDISPLAY_IPC_CANCELLED:
        return 0;
    default:
        say("extdisplay: unexpected worker op %u", m->op);
        break;
    }
    notice = (struct session_notice){ N_("Disconnected"), N_("The sender handshake or the stream failed."), 0 };
    return WORKER_ENDED;
}

/* One message from the worker, if there is one; its descriptors stay here. */
static int handle_worker(struct session_state *s, enum worker_mode mode, int *inhibited, double *started)
{
    struct extdisplay_ipc m;
    int fds[EXTDISPLAY_DMABUF_MAX_PLANES];
    unsigned nfds;
    if (extdisplay_ipc_recv_fds(s->ipc, &m, fds, EXTDISPLAY_DMABUF_MAX_PLANES, &nfds) < 0)
        return errno == EAGAIN ? 0 : mode != PRESENT ? WORKER_ENDED :
               disconnected(N_("The decoder channel ended."), "extdisplay: ipc recv failed (%s)", strerror(errno));
    int result = worker_message(s, mode, &m, fds, nfds, inhibited, started);
    for (unsigned i = 0; i < nfds; i++) close(fds[i]);
    return result;
}

/* Until the worker confirms the cancel (REVOKE) or ends, at most timeout_ms:
 * handle_worker's last result, 0 when the time ran out. */
static int await_worker(struct session_state *s, enum worker_mode mode, int timeout_ms)
{
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    struct pollfd p = { s->ipc, POLLIN, 0 };
    int result = 0;
    for (int left; !result && (left = base_deadline_left_ms(&deadline)) > 0 && poll(&p, 1, left) > 0;)
        result = handle_worker(s, mode, NULL, NULL);
    return result;
}

/* A computer shows this screen, and this program is the panel of that. */
static int viewing(void) { return way->sends && setup.lobby == LOBBY_PAIRED; }

/* The hosts that are there can be chosen and remembered, also beside a view. */
static int lobby_open(void) { return !setup.wait && (setup.lobby == LOBBY_WAITING || viewing()); }

/* This host has to be remembered before it can be chosen. */
static int unpaired(int slot)
{
    return auto_state.paired_only && !strcmp(setup.candidates[slot].peer_id, EXTDISPLAY_SETUP_SESSION);
}

/* A view began or ended, in either way. After "send now" it is the chosen host's,
 * and the keyboard and mouse go there with it. quiet: a session has the screen. */
static void view_event(enum extdisplay_setup_event ev, int quiet)
{
    const int failed = extdisplay_views_on_event(&sending.views, &setup, ev) < 0, runs = viewing() && !failed;
    if (failed && !quiet)
        notice = (struct session_notice){ N_("Unavailable"), N_("A paired computer asked for this screen, but the program that sends it did not start."), way->sends };
    if (!way->sends) return;
    if (runs) notice = (struct session_notice){0};
    else link_hold(0);
    sending.ask_at = 0;
    selected_host = setup.active_slot;
}

static void session_run(int transport);
enum { BROKER_REDRAW = 1, BROKER_STREAM = 2, BROKER_PEER_CLOSED = 4 };

/* Only the lobby can accept another stream; an active session drains up to its end. */
static int drain_broker(struct pollfd q, int streaming)
{
    int result = 0;
    for (; q.revents && setup.state < EXTDISPLAY_SETUP_RELEASED && (!streaming || setup.lobby == LOBBY_PAIRED);
         q.revents = 0, (void)poll(&q, 1, 0)) {
        enum extdisplay_setup_event ev = extdisplay_setup_read(&setup);
        if (ev == EXTDISPLAY_SETUP_EV_UPDATER) {
            updater_close();
            int stream = setup.stream;
            setup.stream = -1;
            if (!remote_update_enabled) {
                on_rc_load();
                link_hold(sending.in_session);
            }
            if (control_fd() < 0 || !remote_update_enabled) base_close(stream);
            else {
                updater.slot = setup.updater_slot;
                updater.pid = extdisplay_update_spawn(stream, &updater.fd);
                if (updater.pid < 0) say("extdisplay: cannot start the remote update agent (%s)", strerror(errno));
            }
            continue;
        }
        if (ev == EXTDISPLAY_SETUP_EV_UPDATER_ENDED || ev == EXTDISPLAY_SETUP_EV_UPDATER_FLUSHED) {
            if (updater.slot == setup.updater_slot) {
                if (ev == EXTDISPLAY_SETUP_EV_UPDATER_FLUSHED || (updater.reload & UPDATER_REQUESTED)) {
                    if (updater_reload(UPDATER_FLUSHED)) break;
                } else updater_close();
            }
            continue;
        }
        if (ev == EXTDISPLAY_SETUP_EV_BROKEN) updater_close();
        if (ev == EXTDISPLAY_SETUP_EV_VIEWER || ev == EXTDISPLAY_SETUP_EV_VIEWER_ENDED) {
            /* Beside the lobby and a session, neither of which it changes. */
            view_event(ev, streaming);
            result |= BROKER_REDRAW;
            continue;
        }
        if (ev != EXTDISPLAY_SETUP_EV_NONE) {
            result |= BROKER_REDRAW;
            if (!streaming || ev != EXTDISPLAY_SETUP_EV_BROKEN) extdisplay_auto_on_event(&auto_state, &setup, ev, uptime());
        }
        if (streaming) {
            if (setup.lobby == LOBBY_PAIRED) continue;
            if (setup.state == EXTDISPLAY_SETUP_BROKEN) {
                disconnected(N_("The pairing helper stopped"), "extdisplay: broker channel ended");
            } else if (!notice.final) {
                int cable = ev == EXTDISPLAY_SETUP_EV_ENDED;
                const char *reason = cable ? setup.reason : setup.session_reason;
                if (!strcmp(setup.session_reason, "peer-closed")) result |= BROKER_PEER_CLOSED;
                if (setup.handoff) say("extdisplay: the host moved to its new connection");
                else disconnected(extdisplay_setup_reason_text(reason, !cable), "extdisplay: broker ended (%s)", reason);
            }
        } else if (ev != EXTDISPLAY_SETUP_EV_NONE) {
            if (ev == EXTDISPLAY_SETUP_EV_SESSION_ENDED || setup.implicit_end) {
                if (!notice.final && !setup.handoff) disconnected(way->sends && sending.views.why ? sending.views.why :
                                                 extdisplay_setup_reason_text(setup.session_reason, way->reasons),
                                                 "extdisplay: session ended (%s)", setup.session_reason);
                if (way->sends) view_event(EXTDISPLAY_SETUP_EV_SESSION_ENDED, 0);
            } else if (ev == EXTDISPLAY_SETUP_EV_PAIRED && way->sends) {
                view_event(ev, 0);
            } else if (ev == EXTDISPLAY_SETUP_EV_PAIRED) {
                int stream = setup.stream;
                setup.stream = -1;
                quit_viewer = NULL;
                session_run(stream);
                textsel_clear();
                result |= BROKER_STREAM;
                if (stop) break;
            }
        }
    }
    return result;
}

static void session_run(int transport)
{
    struct session_state s = { .ipc = -1, .caps_remote_state = -1, .flip = { .slot = -1, .scanning = -1 } };
    pid_t worker = -1;
    int slot = setup.active_slot, released = 0, read_after_close = 0;
    int owner = base_session_fd(), inhibited = 0, render_fd = -1;
    char render_path[64] = "";
    on_rc_load();
    const char *env_sel = getenv("LOCACHY_DRM_CARD");
    const char *card_sel = (env_sel && *env_sel) ? env_sel :
                           (extdisplay_card_cfg[0] && strcmp(extdisplay_card_cfg, "auto") != 0) ? extdisplay_card_cfg :
                           (display_card_cfg[0] && strcmp(display_card_cfg, "auto") != 0) ? display_card_cfg : "auto";
    int hw_only = strcmp(decode_mode, "hw") == 0;
    /* Automatic decoding uses the GPU with one output only; "hw" always uses GPU. */
    if (strcmp(decode_mode, "sw") != 0 && screen_output_count() != 1 && !hw_only)
        say("extdisplay: %d outputs: software decode (automatic GPU decoding needs one output)", screen_output_count());
    else if (strcmp(decode_mode, "sw") != 0 && screen_render_node_for(card_sel, render_path, sizeof render_path) == 0) {
        if ((render_fd = open(render_path, O_RDWR | O_CLOEXEC)) < 0)
            say("extdisplay: cannot open render node %s (%s)%s", render_path, strerror(errno),
                hw_only ? "" : "; falling back to software decode");
    } else if (hw_only) say("extdisplay: no render node for card %s", card_sel);
    const char *unavailable = !base_socket_is(transport, AF_UNIX, SOCK_STREAM)
        ? N_("The transport is not a local stream from the broker.") : NULL;
    notice = (struct session_notice){0};
    if (hw_only && render_fd < 0)
        unavailable = N_("GPU hardware decoding is selected, but no GPU render node can be opened. "
                         "Choose auto or CPU in Settings, Input & Output.");
    else if (owner < 0 && control_fd() < 0) unavailable = N_("No session control channel.");
    if (transport >= 0 && !unavailable) {
        if (owner >= 0 && (base_session_service() < 0 || base_session_input_cancelled() != 0))
            notice = (struct session_notice){ N_("Unavailable"), N_("The session owner did not accept this session."), 0 };
        else if ((worker = extdisplay_worker_spawn_hw(transport, render_fd, &s.ipc)) < 0) {
            say("extdisplay: cannot start the decoder worker (%s)", strerror(errno));
            unavailable = N_("The decoder worker could not be started.");
        } else say("extdisplay: decoder worker %d started%s", (int)worker,
                   render_fd >= 0 ? " (render node passed to worker)" : "");
    }
    if (transport >= 0 && unavailable) notice = (struct session_notice){ N_("Unavailable"), unavailable, 1 };
    base_close(render_fd);
    base_close(transport);
    if (worker < 0) {
        if (notice.final) extdisplay_auto_wait(&auto_state, &setup, EXTDISPLAY_WAIT_REFUSAL);
        return;
    }
    screen_cursor(CURSOR_NONE);
    base_raw_enable(owner < 0 || base_session_input_allowed() ? BASE_RAW_EXCLUSIVE : BASE_RAW_SHARED);
    link_hold(1);
    draw(&s, FLIP_REPAINT);

    double started = uptime();
    while (!stop && setup.lobby == LOBBY_PAIRED && setup.state != EXTDISPLAY_SETUP_BROKEN) {
        if (leave) { /* until the person asks for it again (Enter), as after Esc; who views this computer still can */
            disconnected(N_("The lid was closed."), "extdisplay: the lid was closed: leaving the other computer's picture");
            setup.wait = EXTDISPLAY_WAIT_PAUSE;
            extdisplay_auto_pause(&auto_state, 1);
            break;
        }
        int drm_fd = s.flip.kind ? screen_flip_fd() : -1;
        if (drm_fd < 0 && service_flip(&s, FLIP_POLL) < 0) break;
        enum { OWN_FDS = 5, NP = OWN_FDS + SEND_FDS };
        struct pollfd p[NP] = { { s.ipc, POLLIN, 0 }, { owner, POLLIN, 0 }, { setup.fd, POLLIN, 0 },
                                { drm_fd, POLLIN, 0 }, { wake, POLLIN, 0 } };
        int key = poll_display(p, OWN_FDS, 100), redraw = 0;
        if (leave || stop) continue;
        /* Poll even when queued input made key_poll_many return early. */
        if (drm_fd >= 0 && ((p[3].revents & POLLIN) || key != 0 || uptime() - s.flip.sent_at >= 0.5) &&
            service_flip(&s, FLIP_POLL) < 0) break;
        /* Service a queued release before a simultaneously readable broker EOF;
         * leave ordinary picture/control handling behind an input policy change. */
        int owner_ready = owner >= 0 && p[1].revents;
        int r = !owner_ready && s.ipc >= 0 && p[0].revents ? handle_worker(&s, PRESENT, &inhibited, &started) : 0;
        released = r == WORKER_RELEASED;
        redraw |= r > 0;
        if (released) break;
        read_after_close = (drain_broker(p[2], 1) & BROKER_PEER_CLOSED) != 0;
        if (stop || setup.lobby != LOBBY_PAIRED || setup.state == EXTDISPLAY_SETUP_BROKEN || r < 0) break;
        (void)send_events(p + OWN_FDS);
        if (stop) break;
        extdisplay_auto_step(&auto_state, &setup, uptime());
        if (setup.state == EXTDISPLAY_SETUP_BROKEN) {
            disconnected(N_("The pairing helper stopped"), "extdisplay: broker command failed (%s)", strerror(errno));
            break;
        }
        if (owner_ready) {
            int policy = base_session_service();
            if (policy < 0) {
                owner = -1;
                if (s.active) send_worker(&s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL);
                disconnected(N_("The session owner has gone."), "extdisplay: session owner ended");
                break;
            }
            if (policy > 0) {
                key = 0;
                if (inhibited) base_sleep_inhibit(0);
                inhibited = 0;
                /* Flush held keys and leave exclusive capture until input is allowed again. */
                base_raw_enable(BASE_RAW_SHARED);
                pointer_raw_direct(0);
                while (pointer_next()) { }
                for (struct pointer_raw_event discard; pointer_raw_next(&discard);) { }
                s.touch_frame.count = 0;
                (void)service_flip(&s, REVOKING);
                if (worker > 0 && s.ipc >= 0) {
                    struct extdisplay_ipc m = { .op = EXTDISPLAY_IPC_CANCEL };
                    int answer = extdisplay_ipc_send(s.ipc, &m) == 0 ? await_worker(&s, REVOKE, EXTDISPLAY_CANCEL_WAIT_MS) : 0;
                    released = answer == WORKER_RELEASED;
                    if (answer <= 0 && !released) {
                        say("extdisplay: remote input cancel timed out; closing stream");
                        kill(worker, SIGKILL);
                        (void)base_child_wait(worker, 0, 0, NULL);
                        worker = -1;
                        close(s.ipc);
                        s.ipc = -1;
                        s.active = 0;
                        notice = (struct session_notice){ N_("Disconnected"), N_("Remote input could not be released in time; the stream was closed."), 0 };
                    }
                }
                s.outside_cancelled = 1;
                if (base_session_input_cancelled() != 0) {
                    disconnected(N_("The session owner did not accept the release."),
                                 "extdisplay: session owner rejected input release");
                    break;
                }
                if (released) break;
                if (base_session_input_allowed()) {
                    base_raw_enable(BASE_RAW_EXCLUSIVE);
                    if (s.active)
                        pointer_raw_direct(((s.peer_input & EXTDISPLAY_INPUT_TOUCH) ? POINTER_RAW_TOUCH : 0) |
                                           ((s.peer_input & EXTDISPLAY_INPUT_TABLET) ? POINTER_RAW_TABLET : 0) |
                                           ((s.peer_input & EXTDISPLAY_INPUT_GESTURE) ? POINTER_RAW_GESTURE : 0));
                    if (s.active && base_sleep_inhibit(1) == 0) inhibited = 1;
                    if (worker < 0) break;
                    if (caps_reapply(&s) < 0) break;
                    if (s.dmabuf_active && s.flip.kind != FLIP_DMABUF && s.ipc >= 0)
                        (void)send_worker(&s, EXTDISPLAY_IPC_REFRESH, (uint32_t)(s.flip.scanning + 1), NULL, 0, NULL);
                } else if (worker < 0) break;
                redraw |= !s.dmabuf_active;
            }
            if (s.ipc >= 0 && p[0].revents) {
                r = handle_worker(&s, PRESENT, &inhibited, &started);
                if (r < 0) { released = r == WORKER_RELEASED; break; }
                redraw |= r > 0;
            }
        }
        /* Drain pointer_last() (if K_POINTER) plus queued pointer events,
         * coalescing consecutive pure motion events into one wire packet. */
        int input_err = raw_input(&s) < 0;
        if (!input_err) {
            struct motion m = { 0 };
            for (int have_first = key == K_POINTER; !input_err;) {
                if (!have_first && !pointer_next()) break;
                have_first = 0;
                const struct pointer_event *pe = pointer_last();
                if (pointer_raw_pending() && (motion_flush(&s, &m) < 0 || raw_pointer_input(&s) < 0)) { input_err = 1; break; }
                if (!s.active || pe->gesture == GESTURE_RAW) continue;
                /* Focus loss must clear the peer's held buttons, not commit a click. */
                if (pe->cancelled || s.vw < 1 || s.vh < 1) {
                    m = (struct motion){0};
                    if ((pe->cancelled || !s.outside_cancelled) && send_worker(&s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL) < 0)
                        input_err = 1;
                    continue;
                }
                s.outside_cancelled = 0;
                if (!pe->button && !pe->gesture && !pe->wheel && !pe->hwheel && !pe->scroll_dx && !pe->scroll_dy) {
                    int is_delta = pe->dx != 0 || pe->dy != 0;
                    if (m.have && (m.delta != is_delta || fabs(m.dx + pe->dx) > 16000 || fabs(m.dy + pe->dy) > 16000) &&
                        motion_flush(&s, &m) < 0) { input_err = 1; break; }
                    m = (struct motion){ 1, is_delta, pe->x, pe->y, m.dx + pe->dx, m.dy + pe->dy };
                    continue;
                }
                if (motion_flush(&s, &m) < 0) { input_err = 1; break; }
                struct extdisplay_input_event event;
                if (pe->button) {
                    event = (struct extdisplay_input_event){ .kind = EXTDISPLAY_INPUT_EVENT_BUTTON,
                        .button = { (uint32_t)pe->button, pe->pressed,
                            pointer_position(pe->x, s.vx, s.vw), pointer_position(pe->y, s.vy, s.vh) } };
                } else if (pe->scroll_dx || pe->scroll_dy || (pe->gesture == GESTURE_SCROLL && pe->scroll_source != SCROLL_TOUCH)) {
                    double kx = s.frame_w ? (double)s.frame_w / s.vw : 1, ky = s.frame_h ? (double)s.frame_h / s.vh : 1;
                    int edge = (s.peer_input & EXTDISPLAY_INPUT_GESTURE) && pe->scroll_phase == SCROLL_BEGIN
                               ? pe->scroll_edge : POINTER_EDGE_NONE;
                    event = (struct extdisplay_input_event){ .kind = EXTDISPLAY_INPUT_EVENT_SCROLL,
                        .scroll = { -pe->scroll_dx * kx, -pe->scroll_dy * ky, pe->scroll_phase, pe->scroll_source, edge } };
                } else continue;
                char text[256];
                enum extdisplay_ipc_op op;
                int n = extdisplay_input_json(text, sizeof text, &op, &event);
                if (n >= 0 && send_worker(&s, op, 0, text, n, NULL) < 0) input_err = 1;
            }
            if (!input_err && (motion_flush(&s, &m) < 0 || (pointer_raw_pending() && raw_pointer_input(&s) < 0))) input_err = 1;
        }
        if (input_err || (key == K_SHOWN && (send_worker(&s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL) < 0 || caps_reapply(&s) < 0))) {
            disconnected(N_("Remote input could not be delivered."), "extdisplay: input delivery failed (%s)",
                         strerror(errno));
            break;
        }
        if (key == K_SHOWN && need_pointer_open) {
            pointer_open();
            need_pointer_open = 0;
        }
        /* A new lease lights its outputs; a dark panel stays dark. */
        if (key == K_SHOWN && s.panel_dark) {
            if (screen_idle_power(0) < 0) say("extdisplay: the panel stays on with its last picture");
        } else if (key == K_SHOWN) { (void)service_flip(&s, FLIP_SHOWN); redraw = 1; }
        if (redraw) draw(&s, FLIP_REPAINT);
        if (worker > 0 && !s.active && uptime() - started > HANDSHAKE_S) {
            say("extdisplay: sender handshake timed out");
            notice = (struct session_notice){ N_("Unavailable"), N_("The sender handshake timed out."), 0 };
            break;
        }
    }
    if (read_after_close && !stop && s.ipc >= 0)
        released |= await_worker(&s, DRAIN, RELEASE_DRAIN_MS) == WORKER_RELEASED;
    if (released) {
        if (extdisplay_auto_release(&auto_state, &setup, slot) == 0)
            disconnected(extdisplay_setup_reason_text("released", 1), "extdisplay: the sender released the display");
        else {
            disconnected(N_("Could not release the display. Reopen Extended display to try again."),
                         "extdisplay: release failed (%s)", strerror(errno));
            setup.state = EXTDISPLAY_SETUP_BROKEN;
        }
    } else if (s.active && setup.lobby == LOBBY_PAIRED) send_worker(&s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL);
    if (s.panel_dark) (void)screen_idle_power(1); /* the setup screen is shown lit */
    keys_caps_owner(0);
    pointer_raw_direct(0);
    screen_cursor(CURSOR_ARROW);
    base_raw_enable(BASE_RAW_SHARED);
    link_hold(0);
    if (inhibited) base_sleep_inhibit(0);
    if (s.ipc >= 0) { struct extdisplay_ipc end = { .op = EXTDISPLAY_IPC_STOP }; extdisplay_ipc_send(s.ipc, &end); }
    if (worker > 0) (void)base_child_wait(worker, 200, 0, NULL);
    base_close(s.ipc);
    if (s.frame) munmap(s.frame, s.frame_bytes);
    /* An ordinary stream failure doesn't stop either listener. */
    if (notice.final && !stop) extdisplay_auto_wait(&auto_state, &setup, EXTDISPLAY_WAIT_REFUSAL);
}

static int lobby_list(int slots[EXTDISPLAY_BROKER_SLOTS], struct ui_list *list)
{
    int index = -1;
    if (lobby_open()) {
        for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
            if (!setup.candidates[i].link) continue;
            if (i == selected_host) index = list->count;
            slots[list->count++] = i;
        }
    }
    list->selected = index < 0 && list->count ? 0 : index;
    selected_host = list->selected >= 0 ? slots[list->selected] : -1;
    return list->count;
}

/* The view that runs as a table from row on: over what, and what its engine has
 * told, each fact "not known yet" until then. Returns the row after it. */
static int view_draw(int row, int cols)
{
    enum { LINK, SIZE, PICTURES, VIDEO, DATA, DELAY, FACTS };
    static const char *const names[FACTS] = { N_("Link"), N_("Size"), N_("Pictures"), N_("Video"), N_("Data"), N_("Delay") };
    static const char *const links[] = {
        [EXTDISPLAY_LINK_CABLE] = N_("Thunderbolt/USB4 cable"), [EXTDISPLAY_LINK_LAN] = N_("wired network"),
        [EXTDISPLAY_LINK_WLAN] = N_("wireless network"),
    };
    static const struct base_label words[] = { { "h264", "H.264" }, { "hevc", "HEVC" }, { "software", N_("on the CPU") } };
    const struct extdisplay_engine *e = extdisplay_views_current(&sending.views);
    char text[FACTS][160];
    int width = 0;
    for (int i = 0; i < FACTS; i++) {
        snprintf(text[i], sizeof text[i], "%s", _("not known yet"));
        width = base_clamp(ui_cells(_(names[i])), width, cols);
    }
    snprintf(text[LINK], sizeof text[LINK], "%s", _(links[setup.candidates[setup.active_slot].link]));
    if (e && e->stats.known) {
        const struct extdisplay_view_stats *v = &e->stats;
        /* TRANSLATORS: the picture's pixels, wide and high, and its scale in per cent. */
        snprintf(text[SIZE], sizeof text[SIZE], _("%u x %u at %u%%"), v->width, v->height, (v->scale_milli + 5) / 10);
        /* TRANSLATORS: the window's pixels on the other computer; the picture is smaller. */
        if (v->asked_width) snprintf(text[SIZE] + strlen(text[SIZE]), sizeof text[SIZE] - strlen(text[SIZE]),
                                     _(" (%u x %u is more than this computer encodes)"), v->asked_width, v->asked_height);
        /* TRANSLATORS: pictures sent a second, and how many both computers agreed on at most. */
        if (e->pictures_s >= 0) snprintf(text[PICTURES], sizeof text[PICTURES], _("%.0f a second (at most %u)"), e->pictures_s, v->fps);
        else snprintf(text[PICTURES], sizeof text[PICTURES], _("not known yet (at most %u a second)"), v->fps);
        snprintf(text[VIDEO], sizeof text[VIDEO], "%s, %s%s", _(base_label_lookup(words, sizeof words / sizeof words[0], v->codec, v->codec)),
                 _(base_label_lookup(words, sizeof words / sizeof words[0], v->backend, v->backend)),
                 v->on_gpu || !strcmp(v->backend, "software") ? "" : _(" (copied by the CPU)"));
        if (e->kbytes_s >= 0) snprintf(text[DATA], sizeof text[DATA], _("%.1f Mb/s"), e->kbytes_s * 8 / 1000);
        /* Without new pictures the last one's time is an old one. */
        if (e->pictures_s > 0 && v->delay_ms >= 0) snprintf(text[DELAY], sizeof text[DELAY], _("%d ms"), v->delay_ms);
        else if (e->pictures_s == 0) snprintf(text[DELAY], sizeof text[DELAY], "%s", _("no change on the screen"));
    }
    for (int i = 0; i < FACTS; i++)
        ui_kv_draw(&(const struct ui_kv_row){ .key = _(names[i]), .value = text[i], .key_width = width },
                   (struct ui_rect){ 1, row++, cols - 2, 1 }, FG, BG, textsel_put);
    return row;
}

/* Measure with no origin, or draw and register hits at that row. */
static int setup_buttons(const struct setup_button *b, int n, const int *row, int max_rows, int cols)
{
    if (!row && (cols <= 4 || max_rows <= 1)) return 1;
    int r = 0, x = 1;
    for (int i = 0; i < n; i++) {
        const char *label = _(b[i].label);
        int w = ui_cells(label) + 2;
        if (x > 1 && x + w > cols - 1) {
            if (r + 1 >= max_rows) break;
            r++;
            x = 1;
        }
        if (!row) x += w + 1;
        else if (x + w <= cols - 1)
            x = b[i].accent ? ui_button_colored(x, *row + r, label, b[i].hit, ON_ACCENT, ACCENT) :
                              ui_button(x, *row + r, label, b[i].hit);
    }
    return r + 1;
}

/* Build the clickable footer buttons for the current state (max 8 entries). */
static int setup_buttons_build(struct setup_button out[10], int broken, int pairing, int remembering,
                               int shown, int listed)
{
    int n = 0;
    const struct extdisplay_trust *t = &setup.trust;
    if (quit_viewer) {
        out[n++] = (struct setup_button){ N_("Y: yes"), HIT_YES, 1 };
        out[n++] = (struct setup_button){ N_("N: no"), HIT_NO, 0 };
        return n;
    }
    if (broken) {
        out[n++] = (struct setup_button){ N_("F1: help"), HIT_HELP, 0 };
        out[n++] = (struct setup_button){ N_("Ctrl+Q: quit"), HIT_QUIT, 1 };
        return n;
    }
    if (pairing) {
        if (t->state == TRUST_CONFIRM) {
            out[n++] = (struct setup_button){ N_("Enter: pair"), HIT_ENTER, 1 };
            out[n++] = (struct setup_button){ N_("Esc: refuse"), HIT_ESC, 0 };
        } else {
            out[n++] = (struct setup_button){ N_("Esc: stop pairing"), HIT_ESC, 0 };
        }
    } else if (remembering) {
        if (t->state == TRUST_CONFIRM) {
            out[n++] = (struct setup_button){ N_("Enter: remember"), HIT_ENTER, 1 };
            out[n++] = (struct setup_button){ N_("Esc: don't"), HIT_ESC, 0 };
        } else if (t->state == TRUST_ASKING) {
            out[n++] = (struct setup_button){ N_("Esc: don't"), HIT_ESC, 0 };
        }
    } else {
        int unpaired_host = listed && selected_host >= 0 && unpaired(selected_host);
        if (shown && selected_host == setup.active_slot && keys_here())
            out[n++] = (struct setup_button){ N_("Enter: to that screen"), HIT_ENTER, 1 };
        else if (shown && listed && selected_host >= 0 && selected_host != setup.active_slot && !unpaired_host)
            out[n++] = (struct setup_button){ N_("Enter: show it there"), HIT_ENTER, 1 };
        else if (unpaired_host) {
            if (!shown && !way->sends) out[n++] = (struct setup_button){ N_("Enter: connect"), HIT_ENTER, 1 };
            out[n++] = (struct setup_button){ N_("R: remember"), HIT_REMEMBER, shown || way->sends };
        } else if (!shown && (listed || setup.wait || (setup.state == EXTDISPLAY_SETUP_LIST && setup.count > 0))) {
            out[n++] = (struct setup_button){ N_("Enter: connect"), HIT_ENTER, 1 };
        }
        if (listed && selected_host >= 0 && !unpaired_host)
            out[n++] = (struct setup_button){ N_("D: default"), HIT_DEFAULT, 0 };
        if (t->state == TRUST_IDLE && setup.pending_slot < 0)
            out[n++] = (struct setup_button){ N_("P: pair"), HIT_PAIR, 0 };
        if (!shown) {
            if (!setup.wait) out[n++] = (struct setup_button){ N_("Esc: cancel"), HIT_ESC, 0 };
            out[n++] = (struct setup_button){ N_("F5: rescan"), HIT_RESCAN, 0 };
        }
        out[n++] = (struct setup_button){ N_("F2: details"), HIT_DETAILS, 0 };
    }
    out[n++] = (struct setup_button){ N_("F1: help"), HIT_HELP, 0 };
    out[n++] = (struct setup_button){ N_("Ctrl+Q: quit"), HIT_QUIT, 0 };
    return n;
}

static void setup_draw(double now)
{
    if (!screen_output_count()) return;
    char text[EXTDISPLAY_SETUP_LINE + 128];
    const struct extdisplay_trust *t = &setup.trust;
    int panel_w, panel_h;
    int pairing = t->kind == TRUST_CODE && t->state != TRUST_IDLE;
    int remembering = t->kind == TRUST_CABLE && t->state != TRUST_IDLE && lobby_open();
    const int shown = viewing() && lobby_open() && !pairing;
    static const char *const waiting = N_("Waiting until the other mode has ended here");
    screen_pixels(&panel_w, &panel_h);
    screen_fill_px(0, 0, panel_w, panel_h, BG);
    textsel_frame();
    ui_hits_clear();
    hit_item_count = hit_item_is_iface = 0;
    screen_bar(_(way->title), NULL);
    int rows = screen_rows(), cols = screen_cols();
    struct setup_button btns[10];
    if (quit_viewer) {
        int nbtns = setup_buttons_build(btns, 0, 0, 0, 0, 0);
        int btn_rows = setup_buttons(btns, nbtns, NULL, rows > 10 ? 2 : 1, cols);
        ui_draw_fit(1, 2, _("Stop sending and quit?"), cols - 2, 0, ACCENT_TEXT, BG);
        snprintf(text, sizeof text, _("%s shows this computer's screen. Quitting ends that."), quit_viewer);
        char *p = text;
        for (int row = 4; *p && row < rows - btn_rows && cols > 2; row++) {
            size_t next, len = ui_wrap_cut(p, cols - 2, sizeof text - 1, &next);
            char end = p[len];
            p[len] = '\0';
            screen_text(1, row, p, FG, BG);
            p[len] = end;
            p += next;
        }
        screen_fill(0, rows - btn_rows, cols, btn_rows, PANEL);
        setup_buttons(btns, nbtns, &(const int){ rows - btn_rows }, btn_rows, cols);
        screen_flush();
        return;
    }
    if (auto_state.selected >= setup.count) auto_state.selected = setup.count ? setup.count - 1 : 0;
    int slots[EXTDISPLAY_BROKER_SLOTS];
    struct ui_list lobby = {0};
    int listed = lobby_list(slots, &lobby);
    int nbtns = setup_buttons_build(btns, setup.state == EXTDISPLAY_SETUP_BROKEN, pairing, remembering, shown, listed);
    int max_btn_rows = rows > 18 ? 3 : rows > 14 ? 2 : 1;
    int btn_rows = setup_buttons(btns, nbtns, NULL, max_btn_rows, cols);
    int foot_rows = 2 + btn_rows;
    int foot = rows - foot_rows;
    int top = foot - (shown && !diagnostics ? 3 : 6), list_row = 4;
    if (viewing()) {
        const struct extdisplay_engine *e = extdisplay_views_current(&sending.views);
        snprintf(text, sizeof text, e && e->locked ? _("%s waits for this screen: this computer is locked.") :
                 _("%s shows this computer's screen."), setup.candidates[setup.active_slot].name);
        textsel_put_fit(1, 2, text, cols - 2, 0, ACCENT_TEXT, BG);
    } else screen_text(1, 2, _(way->intro[!setup.wait && setup.lan == EXTDISPLAY_LAN_LISTENING]), ACCENT_TEXT, BG);
    if (shown) {
        list_row = view_draw(list_row, cols) + 1;
        screen_text(1, list_row++, _("Paired computers"), ACCENT_TEXT, BG);
    }
    lobby.area = (struct ui_rect){ .col = 1, .row = list_row, .rows = top - list_row, .cols = cols - 2 };
    if (pairing) {
        /* The pairing window: the code to type on the host, then who typed it. */
        int row = 4;
        if (t->state == TRUST_OPEN) {
            char code[2 * sizeof t->code]; /* the digits split by a space */
            int half = EXTDISPLAY_PAIR_DIGITS / 2, left = (int)ceil(fmax(0, t->deadline - now));
            snprintf(code, sizeof code, "%.*s %s", half, t->code, t->code + half);
            /* Bold type about three text rows high, or plain text without the font. */
            int cw, ch, top_px, font_w, h;
            screen_cells(&cw, &ch, &top_px);
            const struct panel_font *font = panel_font(3 * ch, 1);
            panel_font_size(font, &font_w, &h);
            int w = panel_text_width(code, font);
            uint32_t *px = w > 0 && h > 0 ? calloc((size_t)w * (size_t)h, sizeof *px) : NULL;
            if (px) {
                panel_text(px, w, h, w, 0, 0, code, ACCENT_TEXT, BG, font);
                screen_blit(cw, top_px + row * ch, w, h, px, w);
                free(px);
                row += (h + ch - 1) / ch + 1;
            } else {
                screen_text(1, row, code, ACCENT_TEXT, BG);
                row += 2;
            }
            snprintf(text, sizeof text, _("Type this code on the host within %d:%02d"), left / 60, left % 60);
            screen_text(1, row++, text, FG, BG);
            if (t->wrong) {
                snprintf(text, sizeof text, _("Wrong code (%d of %d)"), t->wrong, EXTDISPLAY_PAIR_ATTEMPTS);
                screen_text(1, row++, text, WARN, BG);
            }
            screen_text(1, row + 1, _("Esc: stop pairing"), DIM, BG);
        } else if (t->state == TRUST_CONFIRM) {
            snprintf(text, sizeof text, _("Pair with %s? Enter: pair   Esc: refuse"), t->name);
            screen_text(1, row, text, ACCENT_TEXT, BG);
        } else if (t->state == TRUST_SAVING) {
            snprintf(text, sizeof text, _("Saving %s..."), t->name);
            screen_text(1, row, text, DIM, BG);
        } else {
            screen_text(1, row, t->state == TRUST_ASKING ? _("Opening a pairing window...") :
                        _("Closing the pairing window..."), DIM, BG);
        }
    } else if (listed) {
        int first, last;
        ui_list_visible(&lobby, &first, &last);
        for (int i = first; i >= 0 && i < last; i++) {
            const struct extdisplay_candidate *c = &setup.candidates[slots[i]];
            struct ui_rect row = ui_list_item_rect(&lobby, i);
            char name[EXTDISPLAY_BROKER_HOST_NAME * 4], tag[128];
            const char *link = c->link == EXTDISPLAY_LINK_CABLE ? _("cable") :
                               c->link == EXTDISPLAY_LINK_LAN ? _("network") : _("wireless network");
            const int is_default = !strcmp(c->peer_id, auto_state.default_host);
            if (unpaired(slots[i])) snprintf(tag, sizeof tag, _("%s · not paired yet"), link);
            else if (slots[i] == setup.active_slot)
                snprintf(tag, sizeof tag, is_default ? _("%s · default · shows this screen") : _("%s · shows this screen"), link);
            else snprintf(tag, sizeof tag, is_default ? _("%s · default") : "%s", link);
            int width = row.cols - ui_cells(tag) - 4;
            ui_fit(name, sizeof name, c->name[0] ? c->name : _("New host"), width > 1 ? width : 1, 0);
            snprintf(text, sizeof text, "%s %s  %s", i == lobby.selected ? ">" : " ", name, tag);
            screen_text(row.col, row.row, text, i == lobby.selected ? ACCENT_TEXT : FG, BG);
            if (hit_item_count < EXTDISPLAY_BROKER_SLOTS) {
                hit_items[hit_item_count] = slots[i];
                ui_hit(row.col, row.row, row.cols, 1, HIT_LIST + hit_item_count++);
            }
        }
        /* Under those that are there, the paired ones that are not. */
        int below = lobby.area.row + lobby.count;
        for (int i = 0; shown && i < setup.host_count && i < EXTDISPLAY_SETUP_HOSTS && below < top; i++) {
            int here = 0;
            for (int k = 0; k < lobby.count; k++) here |= !strcmp(setup.candidates[slots[k]].name, setup.hosts[i]);
            if (here) continue;
            snprintf(text, sizeof text, _("%s  not connected"), setup.hosts[i]);
            ui_draw_fit(3, below++, text, cols - 4, 0, DIM, BG);
        }
    } else if (setup.count == 0) {
        const char *hint = setup.waiting ? _(waiting) :
                           setup.state == EXTDISPLAY_SETUP_SCANNING ? _("Looking for a Thunderbolt/USB4 network...") :
                           auto_state.retry_at ? _("Retrying cable setup") :
                           setup.scan_error ? _("No result from the scan. F5: scan again.") :
                           _("Waiting for a Thunderbolt/USB4 network.");
        screen_text(1, 4, hint, DIM, BG);
    } else if (diagnostics || setup.state == EXTDISPLAY_SETUP_LIST) {
        hit_item_is_iface = !diagnostics;
        for (int i = 0; i < setup.count && i < 8 && 4 + i < top; i++) {
            const struct extdisplay_iface *f = &setup.ifaces[i];
            if (diagnostics)
                snprintf(text, sizeof text, "%s  %s  %s  #%d  %s", f->name, f->driver,
                         f->carrier ? _("carrier up") : _("waiting for carrier"), f->ifindex,
                         f->address[0] ? f->address : _("identity unavailable"));
            else
                snprintf(text, sizeof text, "%s %s  %s", i == auto_state.selected ? ">" : " ", f->name,
                         f->carrier ? _("link ready") : _("waiting for link"));
            screen_text(1, 4 + i, text, diagnostics ? DIM : i == auto_state.selected ? ACCENT_TEXT : FG, BG);
            if (!diagnostics && hit_item_count < EXTDISPLAY_BROKER_SLOTS) {
                hit_items[hit_item_count] = i;
                ui_hit(1, 4 + i, cols - 2, 1, HIT_LIST + hit_item_count++);
            }
        }
    }
    int panel_end = foot - 2;
    if (panel_end > top) screen_fill(0, top, cols, panel_end - top, PANEL);
    static const char *const labels[] = {
        [EXTDISPLAY_SETUP_IDLE]       = N_("Idle"),
        [EXTDISPLAY_SETUP_SCANNING]   = N_("Scanning"),
        [EXTDISPLAY_SETUP_READY]      = N_("Waiting for the host to connect"),
        [EXTDISPLAY_SETUP_CANCELLING] = N_("Cancelling"),
        [EXTDISPLAY_SETUP_RELEASING]  = N_("Releasing"),
        [EXTDISPLAY_SETUP_RELEASED]   = N_("Released"),
        [EXTDISPLAY_SETUP_BROKEN]     = N_("The pairing helper stopped"),
    };
    static const struct base_label progress_labels[] = {
        { "carrier", N_("Waiting for the cable link") },
        { "address", N_("Preparing the link-local address") },
        { "discovery", N_("Making the receiver discoverable") },
    };
    const char *status;
    if (setup.state == EXTDISPLAY_SETUP_LIST)
        status = auto_state.retry_at ? N_("Retrying cable setup") :
                 setup.scan_error ? N_("Thunderbolt/USB4 scan failed") :
                 setup.count ? N_("Ready to connect") : N_("Waiting for a Thunderbolt/USB4 network");
    else if (setup.state == EXTDISPLAY_SETUP_PAIRING)
        status = base_label_lookup(progress_labels, sizeof progress_labels / sizeof progress_labels[0],
                                   setup.progress, N_("Preparing the connection"));
    else
        status = (unsigned)setup.state < sizeof labels / sizeof labels[0] && labels[setup.state]
                 ? labels[setup.state] : N_("Unknown");
    status = _(shown ? N_("Sending this computer's screen") : setup.waiting ? waiting : status);
    if (setup.state == EXTDISPLAY_SETUP_PAIRING && setup.lobby == LOBBY_CLOSED) screen_text(1, top, status, FG, PANEL);
    if (lobby_open() && !pairing) {
        const struct extdisplay_choice *timer = &auto_state.countdown;
        if (remembering && t->state == TRUST_CONFIRM) {
            snprintf(text, sizeof text, _("Remember %s? Enter: remember   Esc: don't"), t->name);
        } else if (remembering && t->state == TRUST_SAVING) {
            snprintf(text, sizeof text, _("Remembering %s..."), t->name);
        } else if (remembering) {
            snprintf(text, sizeof text, "%s", _("Asking the new host for its name...   Esc: don't"));
        } else if (timer->slot >= 0 && !strcmp(setup.candidates[timer->slot].peer_id, EXTDISPLAY_SETUP_SESSION)) {
            snprintf(text, sizeof text, _("New host on the cable — showing it in %d s.  R: remember it   Enter: show it now"),
                     (int)ceil(fmax(0, timer->deadline - now)));
        } else if (timer->slot >= 0) {
            const struct extdisplay_candidate *c = &setup.candidates[timer->slot];
            char name[EXTDISPLAY_BROKER_HOST_NAME * 4];
            ui_fit(name, sizeof name, c->name[0] ? c->name : _("New host"), cols / 3 > 1 ? cols / 3 : 1, 0);
            snprintf(text, sizeof text, _("Connecting to %s in %d s — press any key to choose"),
                     name, (int)ceil(fmax(0, timer->deadline - now)));
        } else if (lobby.count) {
            snprintf(text, sizeof text, "%s", setup.pending_slot >= 0 ? _("Connecting...") :
                     unpaired(selected_host) ? _("New host on the cable.  R: remember it to show this screen there") :
                     !shown ? _(way->choose) : keys_here() ?
                     _("The keyboard and mouse work here.") : _("The keyboard and mouse work there."));
        } else if (setup.host_count) {
            /* Before anyone arrives, show who may connect. */
            enum { NAMED = 4 };
            char names[200] = "";
            for (int i = 0; i < setup.host_count && i < NAMED; i++)
                base_append(names, sizeof names, ", ", "%s", setup.hosts[i]);
            if (setup.host_count > NAMED) base_append(names, sizeof names, ", ", "...");
            snprintf(text, sizeof text, way->sends ? setup.host_count == 1 ? _("Open this screen on %s.") :
                     _("Open this screen on one of %s.") :
                     setup.host_code ? _("Waiting for %s or a new host to connect automatically...") :
                     setup.host_count == 1 ? _("Waiting for %s to connect automatically...") :
                     _("Waiting for one of %s to connect automatically..."), names);
        } else snprintf(text, sizeof text, "%s", _(way->nobody));
        ui_draw_fit(1, top, text, cols - 2, 0, ACCENT_TEXT, PANEL);
    }
    if (diagnostics && setup.state == EXTDISPLAY_SETUP_READY) {
        snprintf(text, sizeof text, _("Interface %s   Address %s   Port %s"), setup.pairing, setup.linklocal, setup.port);
        ui_draw_fit(1, top + 1, text, cols - 2, 0, DIM, PANEL);
    }
    if (diagnostics && !setup.wait && setup.lan == EXTDISPLAY_LAN_LISTENING) {
        snprintf(text, sizeof text, _("Network: %s  Port %d"), setup.lan_ifaces, EXTDISPLAY_BROKER_PORT);
        ui_draw_fit(1, top + 2, text, cols - 2, 0, DIM, PANEL);
    }
    if (sending.installed && !way->sends && top + 3 < panel_end) {
        const struct extdisplay_engine *viewer = extdisplay_views_current(&sending.views);
        /* TRANSLATORS: S is the S key; keep it. */
        if (viewer) snprintf(text, sizeof text, _("Shown on %s   S: end it and allow no more"), viewer->name);
        else snprintf(text, sizeof text, "%s", sending.option ?
                      /* TRANSLATORS: S is the S key; keep it. */
                      _("S: allow paired computers to show this screen (on)") :
                      /* TRANSLATORS: S is the S key; keep it. */
                      _("S: allow paired computers to show this screen (off)"));
        char fit[sizeof text];
        ui_fit(fit, sizeof fit, text, cols > 4 ? cols - 4 : 1, 0);
        ui_button_colored(1, top + 3, fit, HIT_SEND_OPT, viewer ? ACCENT_TEXT : sending.option ? FG : DIM,
                          theme_rgb(THEME_CONTROL, 0x304860));
    }
    static const char *const lan_status[] = {
        [EXTDISPLAY_LAN_STARTING] = N_("Starting the local network listener."),
        [EXTDISPLAY_LAN_LISTENING] = N_("Also listening on the local network."),
        [EXTDISPLAY_LAN_REFUSED] = N_("Not listening on the local network: full-system Tor is on."),
        [EXTDISPLAY_LAN_STOPPING] = N_("Stopping the local network listener."),
    };
    enum extdisplay_lan_state lan = setup.wait && setup.lan != EXTDISPLAY_LAN_OFF ? EXTDISPLAY_LAN_STOPPING : setup.lan;
    if (lan == EXTDISPLAY_LAN_FAILED) {
        snprintf(text, sizeof text, _("Not listening on the local network: %s"), setup.lan_error);
        textsel_put_fit(1, foot - 1, text, cols - 2, 0, WARN, BG);
    } else if (lan == EXTDISPLAY_LAN_WAITING || (lan < sizeof lan_status / sizeof lan_status[0] && lan_status[lan]))
        ui_draw_fit(1, foot - 1, _(lan == EXTDISPLAY_LAN_WAITING ? way->lan_waiting : lan_status[lan]),
                    cols - 2, 0, lan == EXTDISPLAY_LAN_REFUSED ? WARN : FG, BG);
    if (copied.text[0]) ui_draw_fit(1, foot - 2, copied.text, cols - 2, 0, theme_rgb(copied.role, 0x90A8C0), BG);
    else if (shown && !keys_here())
        ui_draw_fit(1, foot - 2, _("Super+Esc at home there: back to this panel"), cols - 2, 0, DIM, BG);
    screen_fill(0, foot, cols, foot_rows, PANEL);
    snprintf(text, sizeof text, _("Status: %s"), status);
    ui_draw_fit(1, foot, text, cols - 2, 0, ACCENT_TEXT, PANEL);
    /* The latest outcome first (a new host, then an error, then why the last
     * session ended: kept until the next session or the person's Enter or F5);
     * selectable and copied by Ctrl+C. */
    uint32_t message_fg = WARN;
    message[0] = '\0';
    if (t->state == TRUST_IDLE && t->outcome == TRUST_SAVED) {
        snprintf(message, sizeof message, t->kind == TRUST_CODE ? _("Paired with %s") : _("Remembered %s"), t->name);
        message_fg = ACCENT_TEXT;
    } else if (t->state == TRUST_IDLE && t->outcome == TRUST_CLOSED) {
        snprintf(message, sizeof message, _("Pairing closed: %s"), _(extdisplay_setup_reason_text(t->reason, 2)));
    } else if (t->state == TRUST_IDLE && t->outcome == TRUST_FAILED) {
        snprintf(message, sizeof message, t->kind == TRUST_CODE ? _("Pairing failed: %s") :
                 _("Could not remember the host: %s"), t->text);
    } else if (setup.error[0] && !notice.final) {
        snprintf(message, sizeof message, "%s",
                 strcmp(setup.error, "busy") == 0 ? _("The broker is busy: a pairing is still active.") : setup.error);
    } else if (notice.detail && notice.detail[0]) {
        snprintf(message, sizeof message, "%s: %s", _(notice.state), _(notice.detail));
    } else if (setup.reason[0] && extdisplay_setup_reason_text(setup.reason, 0)) {
        snprintf(message, sizeof message, "%s", _(extdisplay_setup_reason_text(setup.reason, 0)));
        message_fg = FG;
    }
    if (message[0]) textsel_put_fit(1, foot + 1, message, cols - 2, 0, message_fg, PANEL);
    setup_buttons(btns, nbtns, &(const int){ foot + 2 }, btn_rows, cols);
    textsel_draw(ON_ACCENT, ACCENT);
    screen_flush();
}

/* The keys of both ways, after way->keys. */
static const struct ui_help_line setup_keys[] = {
    { "Up, Down", N_("Select a cable interface or a waiting host") },
    { "D", N_("Set or clear the selected paired host as default") },
    { "P", N_("Pair a new host over the network with a code") },
    { "R", N_("Remember the selected new host on the cable, so it connects as paired next time") },
    { "Ctrl+C", N_("Copy the selected text, or the message") },
    { "Esc", N_("Cancel waiting, stop pairing, or refuse the host asking") }, { "F2", N_("Show interface and address details") },
    { "F5", N_("Rescan cable interfaces and listen on the network again") }, { "F1", N_("Help") },
    { "Ctrl+Q", N_("Quit") }, { NULL, NULL },
};

static int quit_action(int act, int key, int plain)
{
    if (!quit_viewer && act != ACT_QUIT) return act;
    const struct extdisplay_engine *e = extdisplay_views_current(&sending.views);
    const char *viewer = !e ? NULL : viewing() ? setup.candidates[setup.active_slot].name : e->name;
    if (!viewer || (quit_viewer && plain && (key == 'y' || key == 'Y'))) {
        quit_viewer = NULL;
        return ACT_QUIT;
    }
    if (quit_viewer && plain && (key == 'n' || key == 'N' || key == '\n' || act == ACT_CANCEL))
        viewer = NULL;
    quit_viewer = viewer;
    return ACT_NONE;
}

/* Translate a pointer or touch event on the setup screen into text selection,
 * list navigation, or a synthetic key from the shared button table. Returns 1
 * when the display must be redrawn. */
static int setup_pointer(const struct pointer_event *e, int *key_out, int *mods_out, int *pressed_out)
{
    if (!e) return 0;
    int hit = e->cancelled ? -1 : ui_hit_at(e->col, e->row);
    int redraw = textsel_pointer_copy(e, !quit_viewer && hit < HIT_LIST, textsel_copy_notice, &copied) != TEXTSEL_NONE;
    if (e->cancelled) return redraw;
    if (e->wheel && !quit_viewer) {
        *key_out = e->wheel > 0 ? K_UP : K_DOWN;
        *mods_out = 0;
        *pressed_out = 1;
        return 1;
    }
    if (!e->pressed || e->button != BTN_LEFT) return redraw;
    *pressed_out = 1;
    if (hit >= HIT_ACT_BASE && hit < HIT_ACT_END) {
        *key_out = hit_keys[hit - HIT_ACT_BASE].key;
        *mods_out = hit_keys[hit - HIT_ACT_BASE].mods;
        return 1;
    }
    if (!quit_viewer && hit >= HIT_LIST && hit - HIT_LIST < hit_item_count) {
        int target = hit_items[hit - HIT_LIST];
        if (hit_item_is_iface) {
            int same = auto_state.selected == target;
            extdisplay_auto_pause(&auto_state, 0);
            auto_state.selected = target;
            if (target >= 0 && target < setup.count) auto_state.selection = setup.ifaces[target];
            if (same || e->clicks >= 2) { *key_out = '\n'; *mods_out = 0; }
        } else {
            int same = selected_host == target && auto_state.countdown.slot < 0;
            if (auto_state.countdown.slot >= 0) {
                auto_state.countdown_stopped = 1;
                auto_state.countdown = (struct extdisplay_choice){ .slot = -1 };
            }
            selected_host = target;
            if ((same || e->clicks >= 2) && !(viewing() && target == setup.active_slot && !keys_here())) {
                *key_out = way->sends && unpaired(target) ? 'r' : '\n';
                *mods_out = 0;
            }
        }
        return 1;
    }
    return redraw;
}

/* Dispatch one translated setup key (real keyboard or pointer button).
 * Returns 1 when handled (redraw needed), 0 when ignored. */
static int setup_handle_key(int key, int act, int plain, int broken, int asking)
{
    struct ui_list list = {0};
    int slots[EXTDISPLAY_BROKER_SLOTS];
    struct extdisplay_trust *trust = &setup.trust;
    int remembering = trust->kind == TRUST_CABLE && trust->state != TRUST_IDLE && lobby_open();
    if (broken || asking || quit_viewer) return 0;
    if (act == ACT_RENAME) { /* F2 in the shared table: here, the details view */
        diagnostics = !diagnostics;
    } else if ((trust->kind == TRUST_CODE && trust->state != TRUST_IDLE) ||
               (remembering && ((plain && key == '\n') || (act == ACT_CANCEL && trust->state != TRUST_SAVING)))) {
        /* Enter and Esc answer for the host asking. Esc before it named itself stops
         * pairing, or shows the cable's guest without remembering it; while that is
         * being saved, Esc still cancels waiting (below). */
        const int cable = remembering;
        if (trust->state == TRUST_CONFIRM && plain && key == '\n')
            extdisplay_setup_request(&setup, cable ? EXTDISPLAY_SETUP_REMEMBER_ACCEPT : EXTDISPLAY_SETUP_PAIR_ACCEPT, -1);
        else if (act == ACT_CANCEL)
            extdisplay_setup_request(&setup, cable ? EXTDISPLAY_SETUP_REMEMBER_DECLINE :
                trust->state == TRUST_CONFIRM ? EXTDISPLAY_SETUP_PAIR_DECLINE : EXTDISPLAY_SETUP_PAIR_CANCEL, -1);
    } else if (plain && (key == 's' || key == 'S') && trust->state == TRUST_IDLE && sending.installed && !way->sends) {
        if (rc_set("extdisplay_send", sending.option ? "0" : "1") < 0) {
            say("extdisplay: cannot save the option (%s)", strerror(errno));
            notice = (struct session_notice){ N_("Unavailable"), N_("Could not save the option. Try again in Settings."), 0 };
        } else {
            sending.option = !sending.option;
            notice = (struct session_notice){0};
            send_follow();
        }
    } else if (plain && (key == 'p' || key == 'P') && trust->state == TRUST_IDLE && setup.pending_slot < 0) {
        /* The broker answers pair failed with the reason when the network is not listening. */
        trust->outcome = TRUST_NO_OUTCOME;
        notice = (struct session_notice){0};
        extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_PAIR_OPEN, -1);
    } else if (setup.pending_slot < 0 && trust->state == TRUST_IDLE &&
               plain && (key == K_UP || key == K_DOWN || key == '\n' || key == 'd' || key == 'D' ||
                         key == 'r' || key == 'R') &&
               lobby_list(slots, &list)) {
        if (key == K_UP || key == K_DOWN) {
            ui_list_step(&list, &(struct ui_input){ .key = key });
            selected_host = slots[list.selected];
        } else if (key == '\n') {
            notice = (struct session_notice){0};
            /* Home is in the view: the keyboard and the mouse go to what is there. */
            if (selected_host == setup.active_slot) control_send_fields(control_fd(), (const char *const[]){ "home", NULL });
            else if (unpaired(selected_host))
                notice = (struct session_notice){ N_("Unavailable"),
                                                  N_("Only a paired computer can show this screen. R: remember this one."), 0 };
            else extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_CHOOSE, selected_host);
        } else if (key == 'r' || key == 'R') {
            trust->outcome = TRUST_NO_OUTCOME;
            notice = (struct session_notice){0};
            if (extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_REMEMBER, selected_host) < 0 &&
                setup.state != EXTDISPLAY_SETUP_BROKEN)
                notice = (struct session_notice){ N_("Unavailable"),
                                                  N_("Only a new host on the cable can be remembered."), 0 };
        } else {
            const char *id = setup.candidates[selected_host].peer_id;
            const char *value = strcmp(id, auto_state.default_host) ? id : "";
            if (!strcmp(id, EXTDISPLAY_SETUP_SESSION))
                notice = (struct session_notice){ N_("Unavailable"), N_("Only a paired host can be the default."), 0 };
            else if (rc_set("extdisplay_default_host", value) < 0) {
                say("extdisplay: cannot save the default host (%s)", strerror(errno));
                notice = (struct session_notice){ N_("Unavailable"), N_("Could not save the default host. Try again in Settings."), 0 };
            } else {
                snprintf(auto_state.default_host, sizeof auto_state.default_host, "%s", value);
                notice = (struct session_notice){0};
            }
        }
    } else if (setup.state == EXTDISPLAY_SETUP_LIST && ((key == K_UP && auto_state.selected > 0) ||
                                                        (key == K_DOWN && auto_state.selected + 1 < setup.count))) {
        extdisplay_auto_pause(&auto_state, 0);
        auto_state.selected += key == K_UP ? -1 : 1;
        auto_state.selection = setup.ifaces[auto_state.selected];
    } else if (act == ACT_CANCEL && !viewing()) {
        extdisplay_auto_wait(&auto_state, &setup, EXTDISPLAY_WAIT_PAUSE);
    } else if ((act == ACT_RELOAD || (plain && key == '\n'))) {
        /* Both resume the LAN. F5 rescans without re-pairing the same
         * cable at once; Enter pairs the selected cable. */
        setup.error[0] = setup.reason[0] = '\0';
        notice = (struct session_notice){0};
        trust->outcome = TRUST_NO_OUTCOME;
        extdisplay_auto_wait(&auto_state, &setup, EXTDISPLAY_WAIT_RESUME);
        if (act == ACT_RELOAD) extdisplay_auto_pause(&auto_state, 1);
        else if (setup.state == EXTDISPLAY_SETUP_LIST && setup.count > 0 && !setup.changed) {
            auto_state.selection = setup.ifaces[auto_state.selected];
            auto_state.manual_pair = 1;
        }
    } else {
        return 0;
    }
    return 1;
}

static int turn_end(double now)
{
    const int visible = screen_output_count() > 0;
    extdisplay_auto_shown(&auto_state, &setup, visible || way->sends, now);
    int stepped = extdisplay_auto_step(&auto_state, &setup, now);
    if (visible && viewing() && now >= sending.ask_at) {
        extdisplay_views_ask(&sending.views);
        sending.ask_at = now + 1;
    }
    return stepped;
}

/* How long nothing is due by the clock alone, in milliseconds; -1 for ever, as
 * everything else is an event. now is when the last step was taken. */
static int idle_ms(double now)
{
    const int visible = screen_output_count() > 0;
    const double until = auto_state.countdown.slot >= 0 ? auto_state.countdown.deadline :
                         setup.trust.state == TRUST_OPEN ? setup.trust.deadline : 0;
    const double due[] = {
        auto_state.retry_at, auto_state.grace_until,
        /* The seconds left are shown. */
        visible && until > 0 ? until - ceil(until - now) + 1 : until,
        visible && viewing() ? fmax(sending.ask_at, now) : 0,
    };
    double next = 0;
    for (size_t i = 0; i < sizeof due / sizeof due[0]; i++)
        if (due[i] >= now && (next <= 0 || due[i] < next)) next = due[i];
    return next > 0 ? (int)ceil(fmax(0, next - uptime()) * 1000) : -1;
}

int main(int argc, char **argv)
{
    way = argc == 1 ? &ways[0] : argc == 2 && !strcmp(argv[1], ways[1].option) ? &ways[1] : NULL;
    if (!way) {
        fprintf(stderr, "usage: extdisplay [%s]\n", ways[1].option);
        return 64;
    }
    static const int endings[] = { SIGTERM, SIGINT, SIGHUP, SIGURG };
    wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    for (size_t i = 0; i < sizeof endings / sizeof endings[0]; i++) signal(endings[i], ending);
    signal(SIGPIPE, SIG_IGN);
    const char *env_card = getenv("LOCACHY_DRM_CARD");
    int temp_card_env = 0;
    extdisplay_auto_init(&auto_state);
    if ((sending.rc = theme_watch_open()) < 0) say("extdisplay: cannot watch %s (%s)", RC_CONF, strerror(errno));
    on_rc_load();
    if (control_fd() < 0 && (!env_card || !*env_card) &&
        extdisplay_card_cfg[0] && strcmp(extdisplay_card_cfg, "auto") != 0 &&
        setenv("LOCACHY_DRM_CARD", extdisplay_card_cfg, 1) == 0)
        temp_card_env = 1;
    screen_direct_only();
    const char *reload_env = getenv("LOCACHY_RELOADED");
    int reloaded = reload_env && !strcmp(reload_env, "1");
    unsetenv("LOCACHY_RELOADED");
    int opened = reloaded ? screen_open_deferred(BASE_FONT) : screen_open(BASE_FONT);
    if (temp_card_env) unsetenv("LOCACHY_DRM_CARD");
    if (!opened) return 1;
    if (!reloaded) keys_open(); /* keys_reload, keys_take and deferred pointer_open run on the first take. */
    else need_pointer_open = 1;
    base_raw_enable(BASE_RAW_SHARED);
    pointer_scroll_events(1);
    pointer_scroll_precision(1);
    base_session_fd();
    extdisplay_views_init(&sending.views);
    sending.installed = access(EXTDISPLAY_SEND_PROGRAM, X_OK) == 0;
    if (reloaded || remote_update_enabled) link_hold(0);
    int control = -1;
    pid_t broker = extdisplay_setup_spawn_broker(EXTDISPLAY_BROKER_PATH, &control);
    extdisplay_setup_init(&setup, control);
    if (broker < 0) setup.state = EXTDISPLAY_SETUP_BROKEN;
    if (reloaded && control_send_fields(control_fd(), (const char *const[]){ "reloaded", NULL }) < 0)
        say("extdisplay: cannot acknowledge reload to process 1 (%s)", strerror(errno));
    setup.lan_wired = auto_state.paired_only = way->sends;
    if (way->sends && !sending.installed)
        notice = (struct session_notice){ N_("Unavailable"), N_("The program that sends the picture is not installed. It comes with the desktop: Settings, Software & Updates."), 1 };
    send_follow(); /* before it listens: its first offer says it */
    if (extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0)
        extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_LAN_START, -1);
    int shown_seconds = -1, stepped = 1;
    int had_keys = keys_here();
    double now = uptime();
    setup_draw(now);
    while (!stop && setup.state != EXTDISPLAY_SETUP_RELEASED) {
        enum { OWN_FDS = 2, NP = OWN_FDS + SEND_FDS };
        struct pollfd p[NP] = { { setup.state == EXTDISPLAY_SETUP_BROKEN ? -1 : setup.fd, POLLIN, 0 }, { wake, POLLIN, 0 } };
        /* Kept running in the background (link_hold), it wakes only for events. */
        const int leaving = setup.state == EXTDISPLAY_SETUP_RELEASING;
        int key = poll_display(p, OWN_FDS, leaving || p[0].fd < 0 ? -1 : stepped ? 100 : idle_ms(now));
        if (p[1].revents & POLLIN) {
            uint64_t count;
            (void)eventfd_read(wake, &count);
            leave = 0; /* there is no received picture here */
        }
        int mods = keys_modifiers();
        int pressed = raw_input(NULL);
        if (key && key != K_POINTER && key != K_RAW_KEY && key != K_SHOWN && key != K_REPAINT &&
            !key_action_is_system(key)) pressed = 1;
        int redraw = send_events(p + OWN_FDS);
        int broker_events = stop ? 0 : drain_broker(p[0], 0);
        redraw |= (broker_events & BROKER_REDRAW) != 0;
        if (broker_events & BROKER_STREAM) key = pressed = 0; /* a pre-session key no longer applies */
        if (stop || setup.state == EXTDISPLAY_SETUP_RELEASED ||
            (leaving && (setup.state == EXTDISPLAY_SETUP_BROKEN || setup.waiting))) break;
        if (leaving) continue;
        /* Pointer/touch clicks on controls map onto the same key state machine;
         * clicks outside controls support text selection and stop countdowns. */
        const struct pointer_event *pointer = key == K_POINTER ? pointer_last() : NULL;
        if (pointer) {
            int pkey = 0, pmods = 0;
            redraw |= setup_pointer(pointer, &pkey, &pmods, &pressed);
            if (pkey) { key = pkey; mods = pmods; }
        }
        /* Any key or tap stops a running countdown and keeps its own meaning, for the
         * host it counted down to (Enter shows it, R remembers a guest). */
        if (pressed && auto_state.countdown.slot >= 0) {
            selected_host = auto_state.countdown.slot;
            auto_state.countdown_stopped = redraw = 1;
            auto_state.countdown = (struct extdisplay_choice){ .slot = -1 };
        }
        if (pressed && copied.text[0]) {
            copied.text[0] = '\0';
            redraw = 1;
        }
        if (key == K_SHOWN && need_pointer_open) {
            pointer_open();
            need_pointer_open = 0;
        }
        redraw |= key == K_SHOWN || key == K_REPAINT || keys_here() != had_keys;
        had_keys = keys_here();
        int broken = setup.state == EXTDISPLAY_SETUP_BROKEN;
        int act = broken || quit_viewer ? key_action(key, mods) : key_list_action(key, mods);
        int plain = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR));
        struct extdisplay_trust *trust = &setup.trust;
        if (!quit_viewer && act == ACT_HELP) {
            enum { OWN = sizeof way->keys / sizeof way->keys[0] };
            struct ui_help_line lines[OWN + sizeof setup_keys / sizeof setup_keys[0]];
            memcpy(lines, way->keys, sizeof way->keys);
            memcpy(lines + OWN, setup_keys, sizeof setup_keys);
            /* The help pane takes only translated keys, not raw queue notifications. */
            enum base_raw_mode raw = base_raw_enable(BASE_RAW_OFF);
            act = ui_help(_(way->keys_title), lines);
            base_raw_enable(raw);
            if (stop) break;
            redraw = 1;
        }
        /* Ask before releasing a live view. Only yes or the view's end proceeds. */
        const int asking = quit_viewer != NULL;
        act = quit_action(act, key, plain);
        redraw |= asking != (quit_viewer != NULL);
        if (act == ACT_COPY) {
            char *selection = textsel_get();
            if (selection || message[0]) textsel_copy_to_notice(0, selection ? selection : message, &copied);
            free(selection);
            redraw = 1;
        }
        if (act == ACT_QUIT) {
            (void)base_session_hold(BASE_HOLD_NONE);
            if (broken || setup.waiting || extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_RELEASE, -1) != 0) break;
            continue;
        }
        redraw |= setup_handle_key(key, act, plain, broken, asking);
        /* The end of a turn: update visibility, advance auto policy, poll view stats. */
        now = uptime();
        stepped = !broken && turn_end(now);
        redraw |= stepped;
        int seconds = auto_state.countdown.slot >= 0 ? (int)ceil(auto_state.countdown.deadline - now) :
                      trust->state == TRUST_OPEN ? (int)ceil(trust->deadline - now) : -1;
        if (seconds != shown_seconds) redraw = 1;
        shown_seconds = seconds;
        if (redraw) setup_draw(now);
    }
    updater_close();
    extdisplay_views_close(&sending.views);
    base_close(setup.fd);
    free(auto_state.excluded);
    extdisplay_setup_reap_broker(broker);
    base_raw_enable(BASE_RAW_OFF);
    pointer_scroll_events(0);
    pointer_scroll_precision(0);
    if (reloading) {
        int fd = control_fd();
        char number[32];
        snprintf(number, sizeof number, "%d", fd);
        screen_release();
        keys_release();
        pointer_release();
        if (fd >= 3 && syscall(SYS_close_range, 3u, ~0u, CLOSE_RANGE_CLOEXEC) == 0 &&
            control_send_fields(fd, (const char *const[]){ "reload", NULL }) == 0 && fcntl(fd, F_SETFD, 0) == 0 &&
            setenv("LOCACHY_CONTROL", number, 1) == 0 && setenv("LOCACHY_RELOADED", "1", 1) == 0)
            execv("/usr/local/bin/extdisplay", argv);
        say("extdisplay: cannot reload in place (%s)", strerror(errno));
        return 1;
    }
    return 0;
}
