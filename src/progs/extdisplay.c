/*
 * extdisplay: extended-display receiver (tools/EXTDISPLAY.md).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "internal.h"
#include "session.h"
#include "textsel.h"
#include "ui-form.h"
#include "extdisplay-ipc.h"
#include "extdisplay-protocol.h"
#include "extdisplay-setup.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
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

static void on_rc_load(void)
{
    char mode[16] = "", seconds[32] = "", host[EXTDISPLAY_SETUP_PEER_ID + 1] = "";
    struct conf_field fields[] = {
        { "extdisplay_decode", mode, sizeof mode, 0 },
        { "extdisplay_card", extdisplay_card_cfg, sizeof extdisplay_card_cfg, 0 },
        { "display_card", display_card_cfg, sizeof display_card_cfg, 0 },
        { "extdisplay_choose_seconds", seconds, sizeof seconds, 0 },
        { "extdisplay_default_host", host, sizeof host, 0 },
    };
    snprintf(decode_mode, sizeof decode_mode, "auto");
    extdisplay_card_cfg[0] = display_card_cfg[0] = '\0';
    rc_read_fields(fields, sizeof fields / sizeof fields[0]);
    char *end;
    long delay = strtol(seconds, &end, 10);
    auto_state.choose_seconds = end != seconds && !*end && delay >= 0 && delay <= EXTDISPLAY_CHOOSE_SECONDS_MAX ?
                                (int)delay : EXTDISPLAY_CHOOSE_SECONDS_DEFAULT;
    size_t id_len = strspn(host, "0123456789abcdef");
    auto_state.default_host[0] = '\0';
    if (id_len >= EXTDISPLAY_PAIR_ID_MIN && id_len < sizeof auto_state.default_host && !host[id_len])
        memcpy(auto_state.default_host, host, id_len + 1);
    if (!strcmp(mode, "auto") || !strcmp(mode, "hw") || !strcmp(mode, "sw"))
        snprintf(decode_mode, sizeof decode_mode, "%s", mode);
}

static void ending(int sig) { (void)sig; stop = 1; }

/* The session ends: the log line (format) says why, the setup screen shows
 * detail (N_). -1. */
static int __attribute__((format(printf, 2, 3))) disconnected(const char *msg_detail, const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    say("%s", line);
    notice = (struct session_notice){ N_("Disconnected"), msg_detail, 0 };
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
    return base_session_caps(s->caps_remote_state) < 0 ? -1 : 0;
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

/* Raw multi-touch and stylus events when negotiated with the peer. */
static int raw_pointer_input(struct session_state *s)
{
    struct pointer_raw_event re;
    char text[EXTDISPLAY_IPC_TEXT];
    while (pointer_raw_next(&re)) {
        if (!s->active || s->vw < 1 || s->vh < 1) continue;
        double x = s->vw <= 1 ? 0 : isnan(re.x) ? re.x : fmin(1, fmax(0, (re.x - s->vx) / (double)(s->vw - 1)));
        double y = s->vh <= 1 ? 0 : isnan(re.y) ? re.y : fmin(1, fmax(0, (re.y - s->vy) / (double)(s->vh - 1)));
        s->outside_cancelled = 0;
        int n = -1;
        enum extdisplay_ipc_op op = EXTDISPLAY_IPC_INPUT;
        switch (re.kind) {
        case POINTER_RAW_TOUCH_DOWN: case POINTER_RAW_TOUCH_MOVE:
        case POINTER_RAW_TOUCH_UP: case POINTER_RAW_TOUCH_CANCEL: case POINTER_RAW_TOUCH_FRAME: {
            int add = re.kind != POINTER_RAW_TOUCH_FRAME;
            if (add && (re.slot < 0 || re.slot >= (int)EXTDISPLAY_TOUCH_POINTS_MAX)) break;
            enum extdisplay_touch_state st = (enum extdisplay_touch_state)(re.kind - POINTER_RAW_TOUCH_DOWN);
            if (add && extdisplay_touch_frame_add(&s->touch_frame, re.slot, st, x, y, re.xmm, re.ymm) == 0) break;
            n = extdisplay_touch_input_json(text, sizeof text, &op, s->touch_frame.points, s->touch_frame.count);
            s->touch_frame.count = 0;
            if (add) (void)extdisplay_touch_frame_add(&s->touch_frame, re.slot, st, x, y, re.xmm, re.ymm);
            break;
        }
        case POINTER_RAW_TABLET_PROXIMITY: case POINTER_RAW_TABLET_AXIS:
        case POINTER_RAW_TABLET_TIP: case POINTER_RAW_TABLET_BUTTON:
            n = extdisplay_tablet_json(text, sizeof text, &op, &re, x, y);
            break;
        case POINTER_RAW_CANCEL:
            s->touch_frame.count = 0;
            if (send_worker(s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL) < 0) return -1;
            break;
        default: break;
        }
        if (n >= 0 && send_worker(s, op, 0, text, n, NULL) < 0) return -1;
    }
    return 0;
}

/* Pure pointer motion, coalesced: the latest position and the summed deltas. */
struct motion { int have, delta; double x, y, dx, dy; };

/* Sends the coalesced motion when there is one (send), and starts anew: 0, or -1. */
static int motion_flush(struct session_state *s, struct motion *m)
{
    char text[256];
    enum extdisplay_ipc_op op;
    if (!m->have) return 0;
    int n = extdisplay_pointer_input_json(text, sizeof text, &op, m->x, m->y, m->delta, m->dx, m->dy);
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
        int n = extdisplay_key_json(text, sizeof text, e.device, e.code, e.keysym, mods, locks, (int)e.state);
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

static int handle_worker(struct session_state *s, enum worker_mode mode, int *inhibited, double *started)
{
    struct extdisplay_ipc m;
    int fds[EXTDISPLAY_DMABUF_MAX_PLANES];
    unsigned nfds;
    if (extdisplay_ipc_recv_fds(s->ipc, &m, fds, EXTDISPLAY_DMABUF_MAX_PLANES, &nfds) < 0)
        return errno == EAGAIN ? 0 : mode != PRESENT ? WORKER_ENDED :
               disconnected(N_("The decoder channel ended."), "extdisplay: ipc recv failed (%s)", strerror(errno));
    int result = WORKER_ENDED;
    if (m.op == EXTDISPLAY_IPC_RELEASE) {
        result = WORKER_RELEASED;
        goto close_fds;
    }
    if (mode == DRAIN) {
        /* The broker saw EOF before we read the worker's last controls.
         * No more frames or input; only release matters now. */
        result = m.op == EXTDISPLAY_IPC_FAILED ? WORKER_ENDED : 0;
        goto close_fds;
    }
    struct extdisplay_dmabuf info = {0};
    if (m.op == EXTDISPLAY_IPC_DMABUF && m.length == sizeof info) memcpy(&info, m.text, sizeof info);
    int slot = info.generation && info.slot < EXTDISPLAY_DMABUF_SLOTS ? (int)info.slot : -1;
    if (m.op == EXTDISPLAY_IPC_CAPS_LOCK_STATE && m.width <= 1 &&
        (s->caps_offered || (s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK))) {
        s->caps_remote_state = (int)m.width;
        result = mode == REVOKE || caps_reapply(s) == 0 ? 0 :
                 disconnected(N_("The authoritative Caps Lock state could not be updated."),
                              "extdisplay: authoritative Caps Lock update refused");
        goto close_fds;
    }
    int picture = m.op == EXTDISPLAY_IPC_FRAME || m.op == EXTDISPLAY_IPC_DMABUF;
    if (mode == REVOKE || (picture && s->panel_dark)) {
        if (picture) {
            /* Discard the frame, but neither retire the scanout nor free an in-flight slot. */
            struct extdisplay_ipc ack = { .op = EXTDISPLAY_IPC_FRAME_ACK,
                .width = slot >= 0 && slot != s->flip.scanning && slot != s->flip.slot ? (uint32_t)(slot + 1) : 0u };
            (void)extdisplay_ipc_send(s->ipc, &ack);
        }
        result = m.op == EXTDISPLAY_IPC_CANCELLED;
        goto close_fds;
    }
    switch (m.op) {
    case EXTDISPLAY_IPC_READY: {
        if (!(m.width & 3u) || m.width > 31u) break;
        char hello[EXTDISPLAY_IPC_TEXT], host[EXTDISPLAY_HOST_NAME_MAX], model[64] = "";
        int w, h;
        screen_pixels(&w, &h);
        double scale = screen_scale();
        extdisplay_host_name(host, sizeof host); /* the one source: also TXT name= and pairing records */
        base_read_attr("/sys/class/dmi/id", NULL, "product_name", model, sizeof model);
        if (!base_dmi_meaningful(model)) base_read_attr("/sys/class/dmi/id", NULL, "board_name", model, sizeof model);
        if (!base_dmi_meaningful(model)) model[0] = '\0';
        uint32_t vcaps = extdisplay_select_video_caps(m.width, decode_mode);
        say("extdisplay: decoder ready (mode=%s, hw_caps=0x%x -> offer%s%s%s%s)", decode_mode, (m.width >> 2) & 7u,
            vcaps & EXTDISPLAY_VCAP_H264 ? " h264" : "", vcaps & EXTDISPLAY_VCAP_HEVC420 ? " hevc420" : "",
            vcaps & EXTDISPLAY_VCAP_HEVC444 ? " hevc444" : "", vcaps & EXTDISPLAY_VCAP_HEVC ? " hevc" : "");
        if (!vcaps) {
            say("extdisplay: no video codec to offer (mode=%s)", decode_mode);
            notice = (struct session_notice){ N_("Unavailable"), strcmp(decode_mode, "hw") == 0 ?
                      N_("GPU hardware decoding is selected, but VA-API decodes neither H.264 nor HEVC here. "
                         "Choose auto or CPU in Settings, Input & Output.") :
                      N_("The decoder offers no video codec."), 1 };
            goto close_fds;
        }
        s->caps_offered = base_session_caps(-1) >= 0;
        s->caps_remote_state = -1;
        uint32_t offer_input = EXTDISPLAY_INPUT_TOUCH | EXTDISPLAY_INPUT_TABLET | EXTDISPLAY_INPUT_SCREEN_STATE |
                               (s->caps_offered ? EXTDISPLAY_INPUT_CAPS_LOCK : 0u);
        int n = extdisplay_hello_full(hello, sizeof hello, (uint32_t)(w > 0 ? w : 1), (uint32_t)(h > 0 ? h : 1),
                                      scale >= 0.5 && scale <= 4 ? scale : 1.0, vcaps, host, model, offer_input);
        if (send_worker(s, EXTDISPLAY_IPC_HELLO, 0u, hello, n, NULL) < 0) {
            say("extdisplay: hello send failed (%s)", strerror(errno));
            break;
        }
        goto redraw;
    }
    case EXTDISPLAY_IPC_ACTIVE:
        s->active = 1;
        s->peer_input = (uint32_t)m.width & EXTDISPLAY_INPUT_ALL;
        keys_caps_owner((s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK) != 0);
        if (!(s->peer_input & EXTDISPLAY_INPUT_CAPS_LOCK)) s->caps_remote_state = -1;
        else if (caps_reapply(s) < 0) {
            keys_caps_owner(0);
            result = disconnected(N_("The authoritative Caps Lock state could not be updated."),
                                  "extdisplay: authoritative Caps Lock update refused");
            goto close_fds;
        }
        pointer_raw_direct(((s->peer_input & EXTDISPLAY_INPUT_TOUCH) ? POINTER_RAW_TOUCH : 0) |
                           ((s->peer_input & EXTDISPLAY_INPUT_TABLET) ? POINTER_RAW_TABLET : 0));
        screen_cursor(CURSOR_NONE);
        (void)base_session_hold(1);
        if (base_session_fd() >= 0 && !*inhibited && base_session_input_allowed()) {
            if (base_sleep_inhibit(1) < 0) {
                say("extdisplay: managed sleep inhibitor refused");
                notice = (struct session_notice){ N_("Unavailable"), N_("The managed sleep inhibitor was not granted."), 0 };
                goto close_fds;
            }
            *inhibited = 1;
        }
        *started = uptime();
        notice = (struct session_notice){0};
        goto redraw;
    case EXTDISPLAY_IPC_CAPS_LOCK_STATE: /* invalid or not negotiated */
        break;
    case EXTDISPLAY_IPC_SCREEN_STATE:
        if (!(s->peer_input & EXTDISPLAY_INPUT_SCREEN_STATE)) break; /* not negotiated */
        result = 0;
        if ((int)m.width == !s->panel_dark) goto close_fds;
        s->panel_dark = !m.width;
        say("extdisplay: the sender's screen is %s", s->panel_dark ? "off; this panel follows" : "on");
        /* screen_idle_power says why a connector refused; the panel then keeps its last picture. */
        if (s->panel_dark) {
            if (screen_idle_power(0) < 0) say("extdisplay: the panel stays on with its last picture");
            goto close_fds;
        }
        /* Refused (said above) or not shown now: the next picture or K_SHOWN draws. */
        if (screen_idle_power(1) < 0) goto close_fds;
        (void)service_flip(s, FLIP_SHOWN);
        goto redraw;
    case EXTDISPLAY_IPC_FRAME: {
        void *pixels = extdisplay_frame_map(nfds ? fds[0] : -1, &m);
        if (!pixels) {
            result = disconnected(N_("The decoder sent an invalid picture."), "extdisplay: worker sent invalid picture");
            goto close_fds;
        }
        (void)service_flip(s, CPU_FRAME);
        s->flip = (struct pending_flip){ .slot = -1, .scanning = -1 };
        if (s->frame) munmap(s->frame, s->frame_bytes);
        s->dmabuf_active = 0;
        s->frame = pixels;
        s->frame_bytes = (size_t)m.bytes;
        s->frame_w = m.width;
        s->frame_h = m.height;
        /* The acknowledgement (the sender's frameShown) follows the presentation: at the
         * flip's completion (service_flip), or now once the copy without a flip is on screen. */
        int flipped = draw(s, FLIP_SHM);
        if (flipped < 0 && (flipped = draw(s, FLIP_REPAINT)) == 1) s->flip.kind = FLIP_SHM;
        result = flipped == 1 ? 0 : send_worker(s, EXTDISPLAY_IPC_FRAME_ACK, 0u, NULL, 0, "frame ack") < 0 ? -1 : 0;
        goto close_fds;
    }
    case EXTDISPLAY_IPC_DMABUF: {
        if (m.length != sizeof info) break;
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
        int ok = screen_present_dmabuf_planes(&planes, m.width, m.height), err = errno;
        if (ok < 0) {
            if (err == ENOENT && slot >= 0 && info.num_planes == 0) {
                s->flip = (struct pending_flip){ .slot = -1, .scanning = -1 };
                result = send_worker(s, EXTDISPLAY_IPC_REFRESH, 0u, NULL, 0, "refresh");
                goto close_fds;
            }
            if (err != EAGAIN && err != EBUSY && err != EACCES && err != EPERM) {
                say("extdisplay: dma-buf scanout disabled (%s, fourcc=0x%x, planes=%u, mod=0x%llx); falling back to CPU copy",
                    strerror(err), info.fourcc, info.num_planes, (unsigned long long)info.modifiers[0]);
                s->dmabuf_active = 0;
                s->flip.scanning = s->flip.slot = -1;
                (void)send_worker(s, EXTDISPLAY_IPC_DMABUF_OFF, 0u, NULL, 0, NULL);
            }
            result = send_worker(s, EXTDISPLAY_IPC_FRAME_ACK,
                                 slot >= 0 && slot != s->flip.scanning ? (uint32_t)(slot + 1) : 0u, NULL, 0, "frame ack");
            goto close_fds;
        }
        s->dmabuf_active = 1;
        s->frame_w = m.width;
        s->frame_h = m.height;
        viewport(s);
        if (s->frame) { munmap(s->frame, s->frame_bytes); s->frame = NULL; }
        if (ok == 1) { s->flip = (struct pending_flip){ FLIP_DMABUF, slot, s->flip.scanning, uptime() }; result = 0; }
        else {
            uint32_t retired = s->flip.scanning >= 0 && s->flip.scanning != slot ? (uint32_t)(s->flip.scanning + 1) : 0;
            s->flip = (struct pending_flip){ FLIP_NONE, -1, slot, 0 };
            result = send_worker(s, EXTDISPLAY_IPC_FRAME_ACK, retired, NULL, 0, "frame ack");
        }
        goto close_fds;
    }
    case EXTDISPLAY_IPC_UNAVAILABLE:
        say("extdisplay: worker unavailable");
        notice = (struct session_notice){ N_("Unavailable"), N_("The decoder sandbox or FFmpeg is not available."), 1 };
        goto close_fds;
    case EXTDISPLAY_IPC_FAILED: {
        char reason[64];
        size_t len = 0;
        for (uint32_t i = 0; i < m.length && len + 1 < sizeof reason; i++) {
            unsigned char ch = (unsigned char)m.text[i];
            if (ch >= 0x20 && ch <= 0x7e) reason[len++] = (char)ch;
        }
        reason[len] = '\0';
        result = disconnected(N_("The sender handshake or the stream failed."), "extdisplay: worker ended (%s)",
                              reason[0] ? reason : "unknown");
        goto close_fds;
    }
    case EXTDISPLAY_IPC_CANCELLED:
        result = 0;
        goto close_fds;
    default:
        say("extdisplay: unexpected worker op %u", m.op);
        break;
    }
    notice = (struct session_notice){ N_("Disconnected"), N_("The sender handshake or the stream failed."), 0 };
    goto close_fds;
redraw:
    result = 1;
close_fds:
    for (unsigned i = 0; i < nfds; i++) close(fds[i]);
    return result;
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
                if (setup.handoff) say("extdisplay: the host moved to a better link");
                else disconnected(extdisplay_setup_reason_text(reason, !cable), "extdisplay: broker ended (%s)", reason);
            }
        } else if (ev != EXTDISPLAY_SETUP_EV_NONE) {
            if (ev == EXTDISPLAY_SETUP_EV_SESSION_ENDED || setup.implicit_end) {
                if (!notice.final && !setup.handoff) disconnected(extdisplay_setup_reason_text(setup.session_reason, 1),
                                                 "extdisplay: session ended (%s)", setup.session_reason);
            } else if (ev == EXTDISPLAY_SETUP_EV_PAIRED) {
                int stream = setup.stream;
                setup.stream = -1;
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
    if (render_fd >= 0) close(render_fd);
    if (transport >= 0) close(transport);
    if (worker < 0) {
        if (notice.final) extdisplay_auto_wait(&auto_state, &setup, EXTDISPLAY_WAIT_REFUSAL);
        return;
    }
    screen_cursor(CURSOR_NONE);
    base_raw_enable(owner < 0 || base_session_input_allowed() ? BASE_RAW_EXCLUSIVE : BASE_RAW_SHARED);
    (void)base_session_hold(1);
    draw(&s, FLIP_REPAINT);

    double started = uptime();
    while (!stop && setup.lobby == LOBBY_PAIRED && setup.state != EXTDISPLAY_SETUP_BROKEN) {
        int drm_fd = s.flip.kind ? screen_flip_fd() : -1;
        if (drm_fd < 0 && service_flip(&s, FLIP_POLL) < 0) break;
        struct pollfd p[4] = { { s.ipc, POLLIN, 0 }, { owner, POLLIN, 0 }, { setup.fd, POLLIN, 0 }, { drm_fd, POLLIN, 0 } };
        int np = drm_fd >= 0 ? 4 : 3;
        int key = key_poll_many(p, np, 100), redraw = 0;
        if (key) (void)poll(p, (nfds_t)np, 0); /* queued keys must not starve the broker or worker */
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
        if (setup.lobby != LOBBY_PAIRED || setup.state == EXTDISPLAY_SETUP_BROKEN || r < 0) break;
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
                while (pointer_next()) { }
                for (struct pointer_raw_event discard; pointer_raw_next(&discard);) { }
                s.touch_frame.count = 0;
                (void)service_flip(&s, REVOKING);
                if (worker > 0 && s.ipc >= 0) {
                    struct extdisplay_ipc m = { .op = EXTDISPLAY_IPC_CANCEL };
                    int confirmed = 0;
                    double deadline = uptime() + EXTDISPLAY_CANCEL_WAIT_MS / 1000.0;
                    if (extdisplay_ipc_send(s.ipc, &m) == 0) {
                        while (!confirmed) {
                            int left = (int)((deadline - uptime()) * 1000);
                            struct pollfd pf = { s.ipc, POLLIN, 0 };
                            if (left <= 0 || poll(&pf, 1, left) <= 0) break;
                            int r = handle_worker(&s, REVOKE, NULL, NULL);
                            if (r < 0) { released = r == WORKER_RELEASED; break; }
                            confirmed = r > 0;
                        }
                    }
                    if (!confirmed && !released) {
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
                    if (s.active && base_sleep_inhibit(1) == 0) inhibited = 1;
                    if (worker < 0) break;
                    if (caps_reapply(&s) < 0) {
                        disconnected(N_("The authoritative Caps Lock state could not be updated."),
                                     "extdisplay: authoritative Caps Lock update refused");
                        break;
                    }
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
                double x = s.vw > 1 ? fmin(1, fmax(0, (pe->x - s.vx) / (double)(s.vw - 1))) : 0;
                double y = s.vh > 1 ? fmin(1, fmax(0, (pe->y - s.vy) / (double)(s.vh - 1))) : 0;
                s.outside_cancelled = 0;
                if (!pe->button && !pe->gesture && !pe->wheel && !pe->hwheel && !pe->scroll_dx && !pe->scroll_dy) {
                    int is_delta = pe->dx != 0 || pe->dy != 0;
                    if (m.have && (m.delta != is_delta || fabs(m.dx + pe->dx) > 16000 || fabs(m.dy + pe->dy) > 16000) &&
                        motion_flush(&s, &m) < 0) { input_err = 1; break; }
                    m = (struct motion){ 1, is_delta, x, y, m.dx + pe->dx, m.dy + pe->dy };
                    continue;
                }
                if (motion_flush(&s, &m) < 0) { input_err = 1; break; }
                char text[256];
                int n;
                enum extdisplay_ipc_op op = EXTDISPLAY_IPC_INPUT;
                if (pe->button) n = extdisplay_button_json(text, sizeof text, (uint32_t)pe->button, pe->pressed, x, y);
                else if (pe->scroll_dx || pe->scroll_dy || (pe->gesture == GESTURE_SCROLL && pe->scroll_source != SCROLL_TOUCH)) {
                    double kx = s.frame_w ? (double)s.frame_w / s.vw : 1, ky = s.frame_h ? (double)s.frame_h / s.vh : 1;
                    n = extdisplay_scroll_json(text, sizeof text, &op, -pe->scroll_dx * kx, -pe->scroll_dy * ky,
                                               pe->scroll_phase, pe->scroll_source);
                } else continue;
                if (n >= 0 && send_worker(&s, op, 0, text, n, NULL) < 0) input_err = 1;
            }
            if (!input_err && (motion_flush(&s, &m) < 0 || (pointer_raw_pending() && raw_pointer_input(&s) < 0))) input_err = 1;
        }
        if (input_err || (key == K_SHOWN && (send_worker(&s, EXTDISPLAY_IPC_INPUT, 0, NULL, 0, NULL) < 0 || caps_reapply(&s) < 0))) {
            disconnected(N_("Remote input could not be delivered."), "extdisplay: input delivery failed (%s)",
                         strerror(errno));
            break;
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
    if (read_after_close && !stop && s.ipc >= 0) {
        struct pollfd p = { s.ipc, POLLIN, 0 };
        const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + RELEASE_DRAIN_MS };
        for (int left; (left = base_deadline_left_ms(&deadline)) > 0 && poll(&p, 1, left) > 0;) {
            int r = handle_worker(&s, DRAIN, NULL, NULL);
            if (r < 0) { released = r == WORKER_RELEASED; break; }
        }
    }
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
    (void)base_session_hold(0);
    if (inhibited) base_sleep_inhibit(0);
    if (s.ipc >= 0) { struct extdisplay_ipc end = { .op = EXTDISPLAY_IPC_STOP }; extdisplay_ipc_send(s.ipc, &end); }
    if (worker > 0) (void)base_child_wait(worker, 200, 0, NULL);
    if (s.ipc >= 0) close(s.ipc);
    if (s.frame) munmap(s.frame, s.frame_bytes);
    /* An ordinary stream failure doesn't stop either listener. */
    if (notice.final && !stop) extdisplay_auto_wait(&auto_state, &setup, EXTDISPLAY_WAIT_REFUSAL);
}

static int lobby_list(int slots[EXTDISPLAY_BROKER_SLOTS], struct ui_list *list)
{
    int index = -1;
    if (setup.lobby == LOBBY_WAITING && !setup.wait) {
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

/* s in large type from cell (col, row): bold Terminus about three text rows
 * high (panel_font), drawn through a pixel buffer. Plain text when no such
 * font can be read. Returns the rows it covers. */
static int big_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    int cw, ch, top, glyph_w, h;
    screen_cells(&cw, &ch, &top);
    const struct panel_font *f = panel_font(3 * ch, 1);
    panel_font_size(f, &glyph_w, &h);
    int w = panel_text_width(s, f);
    uint32_t *px = w > 0 && h > 0 ? calloc((size_t)w * (size_t)h, sizeof *px) : NULL;
    if (!px) {
        screen_text(col, row, s, fg, bg);
        return 1;
    }
    panel_text(px, w, h, w, 0, 0, s, fg, bg, f);
    screen_blit(col * cw, top + row * ch, w, h, px, w);
    free(px);
    return (h + ch - 1) / ch;
}

static void setup_draw(double now)
{
    char text[EXTDISPLAY_SETUP_LINE + 128];
    const struct extdisplay_trust *t = &setup.trust;
    int panel_w, panel_h;
    int pairing = t->kind == TRUST_CODE && t->state != TRUST_IDLE;
    int remembering = t->kind == TRUST_CABLE && t->state != TRUST_IDLE && setup.lobby == LOBBY_WAITING && !setup.wait;
    screen_pixels(&panel_w, &panel_h);
    screen_fill_px(0, 0, panel_w, panel_h, BG);
    textsel_frame();
    screen_bar(_("Extended display"), NULL);
    int rows = screen_rows(), cols = screen_cols();
    if (auto_state.selected >= setup.count) auto_state.selected = setup.count ? setup.count - 1 : 0;
    screen_text(1, 2, !setup.wait && setup.lan == EXTDISPLAY_LAN_LISTENING ?
                _("Connect a Thunderbolt/USB4 cable, or connect from a host on the same network.") :
                _("Connect a Thunderbolt/USB4 link to the host."), ACCENT_TEXT, BG);
    int top = rows - 9;
    int slots[EXTDISPLAY_BROKER_SLOTS];
    struct ui_list lobby = { .area = { .col = 1, .row = 4, .rows = top - 4, .cols = cols - 2 } };
    int listed = lobby_list(slots, &lobby);
    if (pairing) {
        /* The pairing window: the code to type on the host, then who typed it. */
        int row = 4;
        if (t->state == TRUST_OPEN) {
            char code[2 * sizeof t->code]; /* the digits split by a space */
            int half = EXTDISPLAY_PAIR_DIGITS / 2, left = (int)ceil(fmax(0, t->deadline - now));
            snprintf(code, sizeof code, "%.*s %s", half, t->code, t->code + half);
            row += big_text(1, row, code, ACCENT_TEXT, BG) + 1;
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
            if (!strcmp(c->peer_id, auto_state.default_host)) snprintf(tag, sizeof tag, _("%s · default"), link);
            else snprintf(tag, sizeof tag, "%s", link);
            int width = row.cols - ui_cells(tag) - 4;
            ui_fit(name, sizeof name, c->name[0] ? c->name : _("New host"), width > 1 ? width : 1, 0);
            snprintf(text, sizeof text, "%s %s  %s", i == lobby.selected ? ">" : " ", name, tag);
            screen_text(row.col, row.row, text, i == lobby.selected ? ACCENT_TEXT : FG, BG);
        }
    } else if (setup.count == 0) {
        const char *hint = setup.state == EXTDISPLAY_SETUP_SCANNING ? _("Looking for a Thunderbolt/USB4 network...") :
                           auto_state.retry_at ? _("Retrying cable setup") :
                           setup.scan_error ? _("No result from the scan. F5: scan again.") :
                           _("Waiting for a Thunderbolt/USB4 network.");
        screen_text(1, 4, hint, DIM, BG);
    } else if (diagnostics || setup.state == EXTDISPLAY_SETUP_LIST) {
        for (int i = 0; i < setup.count && i < 8; i++) {
            const struct extdisplay_iface *f = &setup.ifaces[i];
            if (diagnostics)
                snprintf(text, sizeof text, "%s  %s  %s  #%d  %s", f->name, f->driver,
                         f->carrier ? _("carrier up") : _("waiting for carrier"), f->ifindex,
                         f->address[0] ? f->address : _("identity unavailable"));
            else
                snprintf(text, sizeof text, "%s %s  %s", i == auto_state.selected ? ">" : " ", f->name,
                         f->carrier ? _("link ready") : _("waiting for link"));
            screen_text(1, 4 + i, text, diagnostics ? DIM : i == auto_state.selected ? ACCENT_TEXT : FG, BG);
        }
    }
    screen_fill(0, top, cols, 4, PANEL);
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
    status = _(status);
    if (setup.state == EXTDISPLAY_SETUP_PAIRING && setup.lobby == LOBBY_CLOSED) screen_text(1, top, status, FG, PANEL);
    if (setup.lobby == LOBBY_WAITING && !setup.wait && !pairing) {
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
            snprintf(text, sizeof text, "%s", setup.pending_slot >= 0 ? _("Connecting...") : _("Choose a host to show its display."));
        } else if (setup.host_count) {
            /* Before anyone arrives, show who may connect. */
            char names[200] = "";
            size_t used = 0;
            for (int i = 0; i < setup.host_count && i < EXTDISPLAY_SETUP_HOSTS && used < sizeof names; i++)
                used += (size_t)snprintf(names + used, sizeof names - used, "%s%s", i ? ", " : "", setup.hosts[i]);
            if (setup.host_count > EXTDISPLAY_SETUP_HOSTS && used < sizeof names)
                snprintf(names + used, sizeof names - used, ", ...");
            snprintf(text, sizeof text, setup.host_code ? _("Waiting for %s or a new host to connect automatically...") :
                     setup.host_count == 1 ? _("Waiting for %s to connect automatically...") :
                     _("Waiting for one of %s to connect automatically..."), names);
        } else snprintf(text, sizeof text, "%s", _("Waiting for a host to connect automatically..."));
        screen_text(1, top, text, ACCENT_TEXT, PANEL);
    }
    if (diagnostics && setup.state == EXTDISPLAY_SETUP_READY) {
        snprintf(text, sizeof text, _("Interface %s   Address %s   Port %s"), setup.pairing, setup.linklocal, setup.port);
        screen_text(1, top + 1, text, DIM, PANEL);
    }
    if (diagnostics && !setup.wait && setup.lan == EXTDISPLAY_LAN_LISTENING) {
        snprintf(text, sizeof text, _("Network: %s  Port %d"), setup.lan_ifaces, EXTDISPLAY_BROKER_PORT);
        screen_text(1, top + 2, text, DIM, PANEL);
    }
    static const char *const lan_status[] = {
        [EXTDISPLAY_LAN_STARTING] = N_("Starting the local network listener."),
        [EXTDISPLAY_LAN_WAITING] = N_("Waiting for a local network with IPv6 (Ethernet or Wi-Fi)."),
        [EXTDISPLAY_LAN_LISTENING] = N_("Also listening on the local network."),
        [EXTDISPLAY_LAN_REFUSED] = N_("Not listening on the local network: full-system Tor is on."),
        [EXTDISPLAY_LAN_STOPPING] = N_("Stopping the local network listener."),
    };
    enum extdisplay_lan_state lan = setup.wait && setup.lan != EXTDISPLAY_LAN_OFF ? EXTDISPLAY_LAN_STOPPING : setup.lan;
    if (lan == EXTDISPLAY_LAN_FAILED) {
        snprintf(text, sizeof text, _("Not listening on the local network: %s"), setup.lan_error);
        textsel_put_fit(1, rows - 4, text, cols - 2, 0, WARN, BG);
    } else if (lan < sizeof lan_status / sizeof lan_status[0] && lan_status[lan])
        screen_text(1, rows - 4, _(lan_status[lan]), lan == EXTDISPLAY_LAN_REFUSED ? WARN : FG, BG);
    if (copied.text[0]) screen_text(1, rows - 5, copied.text, theme_rgb(copied.role, 0x90A8C0), BG);
    screen_fill(0, rows - 3, cols, 3, PANEL);
    snprintf(text, sizeof text, _("Status: %s"), status);
    screen_text(1, rows - 3, text, ACCENT_TEXT, PANEL);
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
    if (message[0]) textsel_put_fit(1, rows - 2, message, cols - 2, 0, message_fg, PANEL);
    screen_text(1, rows - 1,
                pairing && t->state == TRUST_CONFIRM ? _("Enter pair   Esc refuse   F1 help   Ctrl+Q quit") :
                pairing ? _("Esc stop pairing   F1 help   Ctrl+Q quit") :
                remembering && t->state == TRUST_CONFIRM ? _("Enter remember   Esc don't   F1 help   Ctrl+Q quit") :
                remembering && t->state == TRUST_ASKING ? _("Esc don't   F1 help   Ctrl+Q quit") :
                lobby.count ? _("Enter connect   D set or clear default   P pair by code   Esc cancel   F1 help   Ctrl+Q quit") :
                _("Enter connect   P pair by code   Esc cancel   F2 details   F1 help   Ctrl+Q quit"), FG, PANEL);
    textsel_draw(ON_ACCENT, ACCENT);
    screen_flush();
}

static const struct ui_help_line setup_keys[] = {
    { "Up, Down", N_("Select a cable interface or a waiting host") },
    { "Enter", N_("Connect the selected link or show the selected host") },
    { "D", N_("Set or clear the selected paired host as default") },
    { "P", N_("Pair a new host over the network with a code") },
    { "R", N_("Remember the selected new host on the cable, so it connects as paired next time") },
    { "Ctrl+C", N_("Copy the selected text, or the message") },
    { "Esc", N_("Cancel waiting, stop pairing, or refuse the host asking") }, { "F2", N_("Show interface and address details") },
    { "F5", N_("Rescan cable interfaces and listen on the network again") }, { "F1", N_("Help") },
    { "Super+Esc", N_("Home") }, { "Ctrl+Q", N_("Quit") }, { NULL, NULL },
};

int main(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        fprintf(stderr, "usage: extdisplay\n");
        return 64;
    }
    static const int endings[] = { SIGTERM, SIGINT, SIGHUP };
    for (size_t i = 0; i < sizeof endings / sizeof endings[0]; i++) signal(endings[i], ending);
    signal(SIGPIPE, SIG_IGN);
    const char *env_card = getenv("LOCACHY_DRM_CARD");
    int temp_card_env = 0;
    extdisplay_auto_init(&auto_state);
    on_rc_load();
    if (control_fd() < 0 && (!env_card || !*env_card) &&
        extdisplay_card_cfg[0] && strcmp(extdisplay_card_cfg, "auto") != 0 &&
        setenv("LOCACHY_DRM_CARD", extdisplay_card_cfg, 1) == 0)
        temp_card_env = 1;
    screen_direct_only();
    int opened = screen_open(BASE_FONT);
    if (temp_card_env) unsetenv("LOCACHY_DRM_CARD");
    if (!opened) return 1;
    keys_open();
    base_raw_enable(BASE_RAW_SHARED);
    pointer_scroll_events(1);
    pointer_scroll_precision(1);
    base_session_fd();
    int control = -1;
    pid_t broker = extdisplay_setup_spawn_broker(EXTDISPLAY_BROKER_PATH, &control);
    extdisplay_setup_init(&setup, control);
    if (broker < 0) setup.state = EXTDISPLAY_SETUP_BROKEN;
    else if (extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0)
        extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_LAN_START, -1);
    int leaving = 0, quit_ticks = 0, shown_seconds = -1;
    setup_draw(uptime());
    while (!stop && setup.state != EXTDISPLAY_SETUP_RELEASED) {
        struct pollfd p = { setup.fd, POLLIN, 0 };
        if (setup.state == EXTDISPLAY_SETUP_BROKEN) p.fd = -1;
        int key = key_poll_many(&p, 1, p.fd < 0 ? 250 : 100);
        int redraw = 0, mods = keys_modifiers();
        if (leaving && (setup.state == EXTDISPLAY_SETUP_BROKEN || ++quit_ticks > 30)) break;
        int pressed = raw_input(NULL);
        if (key && key != K_POINTER && key != K_RAW_KEY && key != K_SHOWN && key != K_REPAINT &&
            !key_action_is_system(key)) pressed = 1;
        int broker_events = drain_broker(p, 0);
        redraw |= (broker_events & BROKER_REDRAW) != 0;
        if (broker_events & BROKER_STREAM) key = pressed = 0; /* a pre-session key no longer applies */
        if (stop || setup.state == EXTDISPLAY_SETUP_RELEASED) break;
        /* Any key stops a running countdown and keeps its own meaning, for the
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
        int broken = setup.state == EXTDISPLAY_SETUP_BROKEN;
        int act = broken ? key_action(key, mods) : key_list_action(key, mods);
        int plain = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR));
        struct ui_list list = {0};
        int slots[EXTDISPLAY_BROKER_SLOTS];
        struct extdisplay_trust *trust = &setup.trust;
        int remembering = trust->kind == TRUST_CABLE && trust->state != TRUST_IDLE &&
                          setup.lobby == LOBBY_WAITING && !setup.wait;
        if (act == ACT_HELP) {
            if (ui_help(_("Extended display keys"), setup_keys) == ACT_QUIT) act = ACT_QUIT;
            redraw = 1;
        }
        /* Messages and errors can be selected with the pointer and copied. */
        const struct pointer_event *pointer = key == K_POINTER ? pointer_last() : NULL;
        if (pointer && textsel_pointer_copy(pointer, 1, textsel_copy_notice, &copied) != TEXTSEL_NONE) redraw = 1;
        if (act == ACT_COPY) {
            char *selection = textsel_get();
            if (selection || message[0]) textsel_copy_to_notice(0, selection ? selection : message, &copied);
            free(selection);
            redraw = 1;
        }
        if (broken) {
            if (stop || act == ACT_QUIT) break;
            if (redraw || key == K_SHOWN || key == K_REPAINT) setup_draw(uptime());
            continue;
        }
        if (act == ACT_QUIT) {
            (void)base_session_hold(0);
            leaving = 1;
            if (extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_RELEASE, -1) != 0) break;
            redraw = 1;
        } else if (key == K_SHOWN || key == K_REPAINT) {
            redraw = 1;
        } else if (act == ACT_RENAME) { /* F2 in the shared table: here, the details view */
            diagnostics = !diagnostics;
            redraw = 1;
        } else if (!leaving && trust->kind == TRUST_CODE && trust->state != TRUST_IDLE) {
            /* The pairing window answers only Enter (pair the host asking) and Esc
             * (refuse it, or stop pairing). */
            if (trust->state == TRUST_CONFIRM && (act == ACT_CANCEL || (plain && key == '\n')))
                extdisplay_setup_request(&setup, act == ACT_CANCEL ? EXTDISPLAY_SETUP_PAIR_DECLINE :
                                                 EXTDISPLAY_SETUP_PAIR_ACCEPT, -1);
            else if (act == ACT_CANCEL)
                extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_PAIR_CANCEL, -1);
            redraw = 1;
        } else if (!leaving && remembering && ((plain && key == '\n') || (act == ACT_CANCEL && trust->state != TRUST_SAVING))) {
            /* Enter and Esc answer "Remember NAME?"; Esc while asking for the
             * name also shows the host without remembering it. While saving,
             * Esc still cancels waiting. */
            if (act == ACT_CANCEL)
                extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_REMEMBER_DECLINE, -1);
            else if (trust->state == TRUST_CONFIRM)
                extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_REMEMBER_ACCEPT, -1);
            redraw = 1;
        } else if (!leaving && plain && (key == 'p' || key == 'P') && trust->state == TRUST_IDLE && setup.pending_slot < 0) {
            /* The broker answers pair failed with the reason when the network is not listening. */
            trust->outcome = TRUST_NO_OUTCOME;
            notice = (struct session_notice){0};
            extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_PAIR_OPEN, -1);
            redraw = 1;
        } else if (!leaving && setup.lobby == LOBBY_WAITING && setup.pending_slot < 0 && trust->state == TRUST_IDLE &&
                   plain && (key == K_UP || key == K_DOWN || key == '\n' || key == 'd' || key == 'D' ||
                             key == 'r' || key == 'R') &&
                   lobby_list(slots, &list)) {
            if (key == K_UP || key == K_DOWN) {
                ui_list_step(&list, &(struct ui_input){ .key = key });
                selected_host = slots[list.selected];
            } else if (key == '\n') {
                notice = (struct session_notice){0};
                extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_CHOOSE, selected_host);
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
            redraw = 1;
        } else if (setup.state == EXTDISPLAY_SETUP_LIST && ((key == K_UP && auto_state.selected > 0) ||
                                                            (key == K_DOWN && auto_state.selected + 1 < setup.count))) {
            extdisplay_auto_pause(&auto_state, 0);
            auto_state.selected += key == K_UP ? -1 : 1;
            auto_state.selection = setup.ifaces[auto_state.selected];
            redraw = 1;
        } else if (act == ACT_CANCEL && !leaving) {
            extdisplay_auto_wait(&auto_state, &setup, EXTDISPLAY_WAIT_PAUSE);
            redraw = 1;
        } else if (!leaving && (act == ACT_RELOAD || (plain && key == '\n'))) {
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
            redraw = 1;
        }
        double now = uptime();
        if (!leaving && extdisplay_auto_step(&auto_state, &setup, now)) redraw = 1;
        int seconds = auto_state.countdown.slot >= 0 ? (int)ceil(auto_state.countdown.deadline - now) :
                      trust->state == TRUST_OPEN ? (int)ceil(trust->deadline - now) : -1;
        if (seconds != shown_seconds) redraw = 1;
        shown_seconds = seconds;
        if (redraw) setup_draw(now);
    }
    if (setup.fd >= 0) close(setup.fd);
    free(auto_state.excluded);
    extdisplay_setup_reap_broker(broker);
    base_raw_enable(BASE_RAW_OFF);
    pointer_scroll_events(0);
    pointer_scroll_precision(0);
    return 0;
}
