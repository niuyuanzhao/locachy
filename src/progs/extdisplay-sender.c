/* The Linux extended-display sender. One session shows this computer on
 * another one and takes its input: to a viewer whose authenticated plain stream
 * it is given (--stream, started by extdisplay) whatever is in front here, or
 * to a LOCachy receiver this program dials (paired TLS) one more output of the
 * shared display. */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/input-event-codes.h>
#include <linux/uinput.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <avahi-common/error.h>
#include <avahi-common/simple-watch.h>
#include <avahi-core/core.h>
#include <avahi-core/log.h>
#include <avahi-core/lookup.h>
#include <net/if.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "base.h"
#include "tls.h"
#include "net-util.h"
#include "peers.h"
#include "config.h"
#include "exec.h"
#include "extdisplay-audio.h"
#include "extdisplay-broker-protocol.h"
#include "extdisplay-encode.h"
#include "extdisplay-pair.h"
#include "extdisplay-protocol.h"
#include "file-io.h"
#include "json-helpers.h"
#include "monitor-layout.h"
#include "periph.h"
#include "uinput.h"
#include "view-screen.h"
#include "wl-capture.h"
#include "wl-client.h"
#include "wl-output.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "../pkgbuilds/labwc-locachy/locachy-vout.h"

#define TAG "locachy-extdisplay-send"
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define PERIPH "/usr/local/bin/locachy-periph"
/* So much more than agreed may go: else each picture of a source that is a little
 * fast (a timer of whole milliseconds: 62.5 for 60) waits longer than the one before. */
#define RATE_SLACK 1.05
#define SCALE_MIN 0.5

enum { HELLO_MS = 5000, PING_MS = 2000, IDLE_MS = 8000, QUEUE_MAX = 32, POINTER_EXTENT = 65535,
       WHEEL_STEP = 15, /* pixels (base.h, scroll_dx) */
       WHEEL_UNITS = 120, /* of a wheel step (REL_WHEEL_HI_RES) */
       SOUNDS_MAX = 16, /* messages of sound that wait for the stream: some 40 ms */
       REPORT_MS = 10000, REPORT_PICTURES = 10 /* fewer in that time are no flow to report */ };
enum phase { WAIT_HELLO, HELD, STARTING, STREAMING };
/* What the pictures wait for: every step is taken when its event is there. */
enum stage {
    NO_PICTURE,     /* no hello yet */
    WAIT_DISPLAY,   /* process 1: the lock state (and the shared display when not a view) */
    PICTURE_READY,  /* nothing; a size asked for (asked) is set up at once */
};
/* What this computer has in front (process 1; not said yet: nothing). */
enum front { FRONT_UNKNOWN, FRONT_NONE, FRONT_HOST, FRONT_DESKTOP, FRONT_GAMING, FRONT_LOCK };
static const char *const fronts[] = { "", "front none", "front host", "front desktop", "front gaming", "front lock" };
/* Where the pictures come from now: nowhere (locked, or a size is being set up), the
 * memory screen, the shared display's output, or --synthetic's in its place. */
enum source { SHOW_NOTHING, SHOW_SCREEN, SHOW_DESKTOP, SHOW_TEST };
enum close_reason { RUNNING, PEER_CLOSING, STREAM_EOF, FRAME_LIMIT, REPLACED, NO_DESKTOP };
/* What the viewer still lacks, cleared once a picture is with the encoder:
 * nothing, the newest picture, or a keyframe of it. */
enum owed { OWE_NONE, OWE_LATEST, OWE_KEYFRAME };
enum message { CONTROL_FRAME, PICTURE_FRAME, SOUND_FRAME };
enum input_type { POINTER, BUTTON, SCROLL, TOUCH, KEY, CANCEL, MOTION, GAMEPAD_STATE, INPUT_COUNT };
static const char *const input_names[INPUT_COUNT] = { "pointer", "button", "scroll", "touch", "key", "cancel",
                                                      EXTDISPLAY_CAP_MOTION_NAME, "gamepadState" };

/* Viewer wire order (A/B/X/Y = south/east/west/north) mapped to the Linux
 * generic evdev/xpad codes SDL uses for non-Sony devices (BTN_X=0x133, BTN_Y=0x134). */
static const uint16_t gamepad_buttons[] = {
    BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR,
};
static const struct { const char *name; uint16_t code; int min, max; } gamepad_axes[] = {
    { "lx", ABS_X, -32768, 32767 }, { "ly", ABS_Y, -32768, 32767 },
    { "rx", ABS_RX, -32768, 32767 }, { "ry", ABS_RY, -32768, 32767 },
    { "lt", ABS_Z, 0, 32767 }, { "rt", ABS_RZ, 0, 32767 },
    { "hx", ABS_HAT0X, -1, 1 }, { "hy", ABS_HAT0Y, -1, 1 },
};

struct options {
    char host[NI_MAXHOST];
    char port[6];
    char *peer, *code, *output, *gamepad, *pair;
    const char *peers, *nonce, *name, *viewer;
    enum extdisplay_codec codec;
    int sw, synthetic, request, peers_given;
    unsigned frames, rate; /* synthetic: frames to send, and the output's pictures a second (0: any) */
};

/* The held-phase remember exchange: asked (a name was sent, remembered may
 * follow) or answered (done, or answered without a name). */
enum remember { REMEMBER_NONE, REMEMBER_NAMED, REMEMBER_DONE };

struct credentials {
    char identity[EXTDISPLAY_BROKER_IDENTITY_LEN + 1];
    unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES];
};

struct output {
    struct wl_output_watch watch;
    struct output *next;
};

struct desktop {
    struct wl_display *display;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct ext_output_image_capture_source_manager_v1 *sources;
    struct ext_image_copy_capture_manager_v1 *copier;
    struct zwlr_virtual_pointer_manager_v1 *pointer_manager;
    struct zwlr_virtual_pointer_v1 *pointer;
    struct wl_heads heads;
    struct output *outputs, *target;
    struct wl_capture capture;
    const struct wl_dmabuf *newest; /* the capture's last picture, held */
    dev_t device;     /* the GPU its pictures are on; 0: in memory */
    int in_memory;    /* they have to be: the encoder's GPU cannot read the compositor's buffers */
    const char *name; /* the output's: --output, or virtual_name */
    char virtual_name[LOCACHY_VOUT_NAME_MAX + 1];
    int control;      /* the virtual output lives as long as this connection to labwc-control */
    int created;      /* and labwc-control has made it */
    int pointer_locked; /* a focused surface on this virtual output holds a Wayland pointer lock */
    int fixed;        /* the output keeps its own mode: its pictures are scaled to the stream's size */
    int syncs, capturing, failed;
    enum { WL_DOWN, WL_OUTPUT, WL_DEVICE, WL_LAYOUT, WL_READY } stage;
    enum { LAYOUT_NONE, LAYOUT_ASKED, LAYOUT_APPLIED, LAYOUT_REFUSED, LAYOUT_STALE } layout; /* after ASKED in the events' order */
    uint32_t layout_serial, stale_serial;
};

enum { OVERREAD = 65536 }; /* more than the 16 bytes that swscale takes past a picture, and whole pages */

/* What a hello or a displayConfig asks for. */
struct picture { uint32_t width, height, fps; double scale; };

/* The memory screen (view-screen.h): what home and the direct programs draw
 * on. drawn: a picture has been on it. */
struct screen {
    struct picture is; /* as process 1 was given it */
    int memfd, event, drawn, torn; /* torn: drawn on whenever it is read, so that a picture need not be whole */
    const struct view_screen_header *map; /* the encoder reads it while a picture of it is with it */
    size_t size;                          /* and with it bytes that swscale may read past the last row */
};

/* This computer's own keyboard and pointer for the viewer, for home and the
 * direct programs. What is less than a unit of motion or of wheel is kept. */
enum hand { KEYBOARD_HAND, POINTER_HAND, MOTION_HAND, HANDS };
struct hands {
    struct base_input_link link[HANDS];
    struct input_event events[HANDS][32];
    unsigned count[HANDS];
    double moved[2];            /* right, down */
    double turned[2];           /* by Wayland's axes, in WHEEL_UNITS */
    int notches[2];             /* of these, what does not make a whole step yet */
    int caps;                   /* the light of its Caps Lock key */
};

enum { LONG_BITS = 8 * sizeof(long), GAMEPAD_EFFECTS = 16 };
struct pad_state { unsigned buttons; int axes[COUNT(gamepad_axes)]; };
struct gamepad_effect { uint16_t strong, weak, length; int valid; };
struct viewer_gamepad {
    struct base_input_link link;
    struct pad_state state;
    struct gamepad_effect effects[GAMEPAD_EFFECTS];
    int rumble, active_effect;
    unsigned mock_request; /* the next packet is this uinput FF request's body */
};

/* The one picture that is with the encoder. */
struct encoding {
    int busy, stale; /* stale: it does not go out (a new size, the lock) */
    int key;         /* a keyframe was asked for */
    int whole;       /* the memory screen was not being drawn on when it was given (seq) */
    uint32_t seq;
    const struct wl_dmabuf *picture; /* the capture's, held; NULL: the memory screen's, or a test picture */
};

/* How many pictures may be under way (sent, not shown yet): what the path needs,
 * measured on it by the time from sending to frameShown. shortest: of the last
 * PATH_S seconds or less, and of those before (a path changes). */
#define PATH_S 5.0
#define HIDDEN_S 1.0 /* no path that carries pictures takes so long */
struct pace { unsigned window, most; double shortest[2], turn; };

/* When a picture under way was taken and sent. */
struct way { int64_t taken; double sent; };

/* For the log, since the last report: when, for how many pictures, how long, and what was dropped. */
struct tally {
    int64_t first, last, worst;
    double encoding, copying;
    unsigned pictures, shown, replaced, torn, sounds;
    unsigned waits[1000]; /* pictures by the time from capture to shown; the last: that and more */
};

struct sender {
    struct options options;
    struct credentials credentials;
    enum phase phase;
    enum stage stage;
    enum front front;
    enum source source;
    enum close_reason closing;
    enum remember remember;
    struct base_tls_io net;
    int sig, hold, stop;
    int panel; /* --control: the panel that shows this view; -1 without one */
    char agreed[80]; /* the last streamConfig, as the panel's stats line begins, */
    char window[24]; /* and how it ends when the viewer's window is larger */
    struct extdisplay_parser parser;
    struct base_tx_queue tx;
    int video_pending;
    unsigned sounds_pending;
    int64_t last_rx, next_ping;
    uint32_t caps, codecs;
    /* asked: want is not answered yet (streamConfig); current: config is what want led to. */
    struct picture want;
    int resizable, asked, current;
    struct extdisplay_encode_cfg config;
    struct extdisplay_encoder *encoder;
    int backend; /* the encoder's: enum extdisplay_enc_backend */
    struct encoding encoding;
    enum owed owed;
    int64_t newest;       /* when the newest picture of the source was taken; 0: it has none yet */
    struct wl_image copy; /* a picture that has to be copied or drawn for the encoder, which has none then */
    /* --synthetic makes a picture at next_picture. Pictures go out from next_frame on. Seconds. */
    double next_picture, next_frame;
    /* From process 1 (base_display_hold): the display runs; it is locked (-1: not said yet). */
    int running, locked;
    int extend;       /* extdisplay_send_screens: the view is one more screen and loudspeaker, not the only one */
    int screen_ready; /* process 1 takes a memory screen before the compositor is ready */
    int no_screen;    /* process 1 takes no memory screen: only the shared display is shown */
    int screen_state;   /* last screenState sent to the receiver: -1 none, 0 off, 1 on */
    int pointer_locked; /* last pointerLock sent to the receiver: 0 unlocked, 1 locked */
    int hands_tried;
    /* The receiver's hello had "frameAck":true: no more than the pace's window go out
     * without its frameShown (unacked). When they were taken and sent, by the frame's
     * number, and how long the last one shown took (-1: none yet). */
    int frame_ack;
    unsigned unacked;
    struct pace pace;
    struct way way[EXTDISPLAY_VIEW_WINDOW_MAX];
    int64_t delay_ms;
    /* The video so far. --synthetic: pictures made, and the picture the last frame carried. */
    unsigned frames, pictures, last_picture;
    uint64_t bytes;
    struct tally tally;
    int sound;       /* the viewer asked for it */
    int sound_watch; /* where the sound service says that it runs (again) */
    struct extdisplay_audio *audio;
    struct desktop wl;
    struct screen screen;
    struct hands hands;
    struct viewer_gamepad gamepads[EXTDISPLAY_GAMEPADS_MAX];
    struct xkb_state *keysym_state;
    xkb_mod_mask_t mod_masks[5];
    struct { uint32_t device, code, injected; } keys[32];
    size_t nkeys;
    uint32_t mods; /* KEYS_* of the last key message */
    unsigned buttons, scroll_axes;
    uint32_t pointer_x, pointer_y, scroll_source;
    double motion_scale; /* the output's logical pixels in one of the stream */
    int touch, positioned, relative; /* relative: the last move was a motion, and its place is not known here */
    int caps_lock; /* negotiated (capsLock): the Caps Lock of the virtual keyboard, and so of the seat */
    /* --synthetic: inputs taken, what was let go for the viewer, and scrolling by Wayland's axes. */
    unsigned inputs[INPUT_COUNT], released;
    double scrolled[2];
    int wheel_steps[2];
    struct base_child gamepad;
    unsigned gamepad_slot;
    char gamepad_out[64], gamepad_err[256];
    /* Name sent to the receiver and saved with its credential. */
    char host_name[EXTDISPLAY_BROKER_HOST_NAME];
};

static int __attribute__((format(printf, 1, 2))) error(const char *format, ...)
{
    char reason[PATH_MAX + 256];
    va_list args;
    va_start(args, format);
    vsnprintf(reason, sizeof reason, format, args);
    va_end(args);
    fprintf(stderr, TAG ": %s\n", reason);
    return -1;
}

static int tls_error(const char *operation)
{
    unsigned long code = ERR_peek_last_error();
    char detail[192];
    if (code) ERR_error_string_n(code, detail, sizeof detail);
    else snprintf(detail, sizeof detail, "%s", errno ? strerror(errno) : "connection closed");
    return error("%s: %s", operation, detail);
}

/* Deadline-based waits also notice stop requests before the main loop starts. */
static int wait_fds(struct sender *s, struct pollfd *fds, nfds_t n, int timeout)
{
    int r = poll(fds, n, timeout);
    if (r < 0 && errno == EINTR) return 0;
    if (r > 0 && fds[0].revents) {
        if (base_signalfd_drain(s->sig, NULL, NULL) < 0) return -1;
        s->stop = 1;
    }
    return r;
}

static int wait_socket(struct sender *s, int fd, short events, const struct base_deadline *deadline)
{
    for (;;) {
        int timeout = base_deadline_left_ms(deadline);
        if (timeout <= 0) { errno = ETIMEDOUT; return -1; }
        struct pollfd fds[] = {{ s->sig, POLLIN, 0 }, { fd, events, 0 }};
        if (wait_fds(s, fds, COUNT(fds), timeout) < 0) return -1;
        if (s->stop) { errno = EINTR; return -1; }
        if (fds[1].revents) return 0;
    }
}

static unsigned int psk_client(SSL *ssl, const char *hint, char *identity, unsigned int identity_max,
                               unsigned char *psk, unsigned int psk_max)
{
    (void)hint;
    const struct credentials *cred = SSL_get_app_data(ssl);
    size_t n = strlen(cred->identity) + 1;
    if (n > identity_max || sizeof cred->psk > psk_max) return 0;
    memcpy(identity, cred->identity, n);
    memcpy(psk, cred->psk, sizeof cred->psk);
    return sizeof cred->psk;
}

/* A nonblocking TCP connection to HOST:PORT in s->net.fd, within deadline. */
static int connect_tcp(struct sender *s, const struct base_deadline *deadline)
{
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICSERV }, *list;
    int r = getaddrinfo(s->options.host, s->options.port, &hints, &list);
    if (r) return error("%s", gai_strerror(r));
    int saved = ECONNREFUSED;
    for (struct addrinfo *a = list; a && !s->stop && base_deadline_left_ms(deadline) > 0; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) { saved = errno; continue; }
        r = connect(fd, a->ai_addr, a->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS && wait_socket(s, fd, POLLOUT, deadline) == 0) {
            int status;
            socklen_t len = sizeof status;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &status, &len) == 0) { errno = status; r = status ? -1 : 0; }
        }
        /* What waits here can no longer be replaced by a newer picture. */
        if (!r) r = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &(int){1}, sizeof(int)) < 0 ||
                    setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &(int){EXTDISPLAY_UNSENT_MAX}, sizeof(int)) < 0 ? -1 : 0;
        if (!r) { s->net.fd = fd; break; }
        saved = errno;
        close(fd);
    }
    freeaddrinfo(list);
    if (s->net.fd >= 0) return 0;
    return s->stop ? -1 : error("cannot connect to %s: %s", s->options.host, strerror(saved));
}

static int connect_tls(struct sender *s)
{
    if (extdisplay_broker_tls_init() < 0) return tls_error("initialize TLS");
    SSL_CTX *ctx = extdisplay_broker_tls_context(NULL, psk_client);
    if (!ctx) return tls_error("configure TLS 1.2 PSK");
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + HELLO_MS };
    if (connect_tcp(s, &deadline) == 0) s->net.ssl = SSL_new(ctx);
    SSL_CTX_free(ctx);
    if (s->net.fd < 0) return -1;
    if (s->options.peer) {
        unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES];
        if (RAND_bytes(nonce, sizeof nonce) != 1 ||
            extdisplay_broker_identity(s->credentials.psk, nonce, EXTDISPLAY_BROKER_IDENTITY_DISPLAY,
                                       s->credentials.identity) < 0)
            return tls_error("derive the paired TLS identity");
    } else strcpy(s->credentials.identity, EXTDISPLAY_BROKER_SESSION_IDENTITY);
    if (!s->net.ssl || !SSL_set_fd(s->net.ssl, s->net.fd) || !SSL_set_app_data(s->net.ssl, &s->credentials)) return tls_error("set up TLS connection");
    for (;;) {
        short wanted;
        int r = base_tls_handshake_step(s->net.ssl, 0, &wanted, NULL);
        if (r == BASE_IO_OK) break;
        if (r != BASE_IO_AGAIN || wait_socket(s, s->net.fd, wanted, &deadline) < 0)
            return s->stop ? -1 : tls_error("TLS handshake");
    }
    if (extdisplay_broker_tls_check(s->net.ssl) < 0)
        return error("Receiver did not negotiate the extended-display TLS profile");
    return 0;
}

static int queue_frame(struct sender *s, const void *data, size_t len, enum message kind)
{
    if (kind == CONTROL_FRAME) len = strlen(data);
    /* Leave room for release/closing even when the running queue is full. */
    if (!len || len > (kind == PICTURE_FRAME ? EXTDISPLAY_WIRE_MAX : EXTDISPLAY_CONTROL_MAX) ||
        s->tx.count >= QUEUE_MAX + (unsigned)(s->stop || s->closing))
        return error("Invalid or backed-up outgoing frame queue");
    unsigned char header[4];
    periph_put_be(header, sizeof header, len);
    if (base_tx_push(&s->tx, header, sizeof header, data, len, (unsigned)kind) < 0)
        return error("Cannot allocate outgoing frame");
    if (kind == PICTURE_FRAME) s->video_pending = 1;
    if (kind == SOUND_FRAME) s->sounds_pending++;
    return 0;
}

__attribute__((format(printf, 2, 3))) static int queue_json(struct sender *s, const char *format, ...)
{
    char text[320];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    return n < 0 || (size_t)n >= sizeof text ? -1 : queue_frame(s, text, 0, CONTROL_FRAME);
}

/* Whether c is smaller than what was asked for, by more than the pixel that makes a side even. */
static int reduced(const struct sender *s, const struct extdisplay_encode_cfg *c)
{
    return c->width + 1 < s->want.width || c->height + 1 < s->want.height;
}

/* A line for the panel, which is never waited for: one that has gone or does not read is told no more. */
static void tell_panel(struct sender *s, const char *line)
{
    if (s->panel < 0 || base_packet_send(s->panel, line, strlen(line), NULL, 0, MSG_DONTWAIT) == 0) return;
    base_close(s->panel);
    s->panel = -1;
}

/* stats W H SCALE_MILLI FPS CODEC BACKEND PICTURES KBYTES DELAY_MS ZERO_COPY (1: the CPU did not touch the last picture),
 * and ASKED_W ASKED_H when the viewer's window has more pixels than the encoder has room for */
static void tell_stats(struct sender *s)
{
    char line[192];
    snprintf(line, sizeof line, "stats %s %s %u %" PRIu64 " %" PRId64 " %d%s", s->agreed, extdisplay_enc_names[s->backend],
             s->frames, s->bytes / 1000, s->delay_ms, extdisplay_encode_zero_copy(s->encoder), s->window);
    tell_panel(s, line);
}

/* The scale of the stream c for want: in a picture that had to be made smaller, what is on
 * it keeps the size it has in the viewer's window. */
static double stream_scale(const struct sender *s, const struct extdisplay_encode_cfg *c)
{
    const double scale = s->want.scale * c->width / s->want.width;
    return !reduced(s, c) ? s->want.scale : scale < SCALE_MIN ? SCALE_MIN : scale;
}

static int queue_config(struct sender *s, const struct extdisplay_encode_cfg *c)
{
    const char *codec = c->codec == EXTDISPLAY_CODEC_HEVC ? "hevc" : "h264";
    if (queue_json(s, "{\"type\":\"streamConfig\",\"codec\":\"%s\",\"width\":%u,\"height\":%u,\"framesPerSecond\":%u}",
                   codec, c->width, c->height, c->fps) < 0) return -1;
    snprintf(s->agreed, sizeof s->agreed, "%u %u %u %u %s", c->width, c->height,
             (unsigned)(stream_scale(s, c) * 1000 + 0.5), c->fps, codec);
    s->window[0] = '\0';
    if (reduced(s, c)) snprintf(s->window, sizeof s->window, " %u %u", s->want.width, s->want.height);
    tell_stats(s);
    return 0;
}

/* Both negotiated in the hello. This end owns Caps Lock and says how it is ... */
static int queue_caps_lock(struct sender *s)
{
    return s->caps & EXTDISPLAY_INPUT_CAPS_LOCK ?
        queue_json(s, "{\"type\":\"capsLockState\",\"caps\":%s}", s->caps_lock ? "true" : "false") : 0;
}

static int is_view(const struct sender *s) { return s->options.viewer && !s->options.output; }
/* Clear the last displayed frame during the lock handoff, even before the
 * separate "locked" notification; a new picture can appear only at front lock. */
static int screen_off(const struct sender *s) { return s->front == FRONT_NONE || (s->locked && s->front != FRONT_LOCK); }
static int input_active(const struct sender *s) { return s->phase == STREAMING && !screen_off(s) && s->front > FRONT_NONE; }
static int on_screen(const struct sender *s) { return s->front == FRONT_HOST || s->front == FRONT_LOCK; }

static int pointer_lock_agreed(const struct sender *s)
{
    const uint32_t need = EXTDISPLAY_INPUT_MOTION | EXTDISPLAY_INPUT_POINTER_LOCK;
    return (s->caps & need) == need;
}

static int queue_pointer_lock(struct sender *s)
{
    const int locked = s->wl.pointer_locked && input_active(s) && !on_screen(s);
    if (s->pointer_locked == locked) return 0;
    s->pointer_locked = locked;
    return pointer_lock_agreed(s) ?
        queue_json(s, "{\"type\":\"" EXTDISPLAY_CAP_POINTER_LOCK_NAME "\",\"locked\":%s}", locked ? "true" : "false") : 0;
}

/* ... and a locked computer without a lock on the view shows nothing, and says so. */
static int queue_screen_state(struct sender *s)
{
    const int on = !screen_off(s);
    if (s->screen_state == on) return 0;
    s->screen_state = on;
    return s->caps & EXTDISPLAY_INPUT_SCREEN_STATE ?
        queue_json(s, "{\"type\":\"screenState\",\"on\":%s}", on ? "true" : "false") : 0;
}

static void frame_written(const struct base_tx_node *frame, void *arg)
{
    struct sender *s = arg;
    if (frame->tag == PICTURE_FRAME) s->video_pending = 0;
    if (frame->tag == SOUND_FRAME) s->sounds_pending--;
}

/* Keep the stream framing (including a partial write), but never start
 * sending queued media from before a lock handoff. There is at most one
 * picture in the queue, and it occupies the newest frame-accounting slot. */
static void discard_unsent_media(struct sender *s)
{
    struct base_tx_queue *q = &s->tx;
    struct base_tx_node **next = &q->head;
    q->tail = NULL;
    while (*next) {
        struct base_tx_node *n = *next;
        if (n->tag == CONTROL_FRAME || n->off || (next == &q->head && s->net.ssl && s->net.write_wait)) {
            q->tail = n;
            next = &n->next;
            continue;
        }
        if (n->tag == PICTURE_FRAME) {
            if (s->frame_ack) s->unacked--;
            s->frames--;
            s->bytes -= n->len - sizeof(uint32_t);
        } else s->tally.sounds++;
        frame_written(n, s);
        *next = n->next;
        q->bytes -= n->len;
        q->count--;
        free(n);
    }
}

static int write_stream(struct sender *s)
{
    int rc = base_tx_drain(&s->tx, &s->net, frame_written, s);
    return rc < 0 ? tls_error("send extended-display frame") : 0;
}

/* A pairing or remember result, stored where --peer reads it:
 * DIR/client/PEER_ID/peer.json (private directories, written exclusively without
 * overwriting an existing credential). */
static int store_credential(const struct sender *s, const struct extdisplay_pair_credential *c)
{
    char self[2 * EXTDISPLAY_BROKER_HOST_NAME + 2], host[sizeof self], text[1024];
    int rc = -1, root = -1, client = -1, dir = -1;
    errno = EINVAL;
    if (s->options.peers[0] == '/' && extdisplay_pair_quote(s->host_name, self, sizeof self) == 0 &&
        extdisplay_pair_quote(c->name, host, sizeof host) == 0) {
        int n = snprintf(text, sizeof text, "{\"version\":1,\"host_id\":\"%s\",\"host_cert_sha256\":\"\",\"peer_id\":\"%s\","
                     "\"name\":%s,\"scopes\":[\"extdisplay\"],\"extdisplay_identity\":\"locachy-peer-%s\","
                     "\"extdisplay_psk_hex\":\"%s\",\"extdisplay_code\":\"\",\"client_cert_sha256\":\"\",\"host_name\":%s}\n",
                     c->host, c->peer, self, c->peer, c->psk, host);
        if (n <= 0 || (size_t)n >= sizeof text) errno = EOVERFLOW;
        else if ((root = base_peer_mkdir(AT_FDCWD, s->options.peers)) >= 0 &&
                 (client = base_peer_mkdir(root, "client")) >= 0 && (dir = base_peer_mkdir(client, c->peer)) >= 0) {
            int fd = openat(dir, "peer.json", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0) {
                rc = fchmod(fd, 0600) == 0 && base_write_all(fd, text, (size_t)n, 0) == 0 && fsync(fd) == 0 ? 0 : -1;
                int werr = errno;
                if (close(fd) < 0 && rc == 0) { rc = -1; werr = errno; }
                if (rc < 0) { unlinkat(dir, "peer.json", 0); errno = werr; }
                else (void)fsync(dir);
            }
        }
    }
    base_close(dir);
    base_close(client);
    base_close(root);
    int saved = errno;
    OPENSSL_cleanse(text, sizeof text);
    return rc == 0 ? 0 : error("cannot store the credential under %s: %s", s->options.peers,
                               saved == EINVAL ? "the peers directory must be an absolute path" :
                               saved == EEXIST ? "a credential for this peer already exists" : strerror(saved));
}

static int number(struct json_object *j, const char *name, double min, double max, double *out)
{
    struct json_object *v = jobj_get(j, name);
    if (!json_object_is_type(v, json_type_double) && !json_object_is_type(v, json_type_int)) return -1;
    double n = json_object_get_double(v);
    if (!(n >= min && n <= max)) return -1;
    *out = n;
    return 0;
}

/* A line in the log about the pictures since the last one. */
static void report(struct sender *s)
{
    const struct tally *t = &s->tally;
    if (!t->pictures) return;
    const double seconds = (double)(t->last - t->first) / 1000;
    unsigned median = 0;
    for (unsigned seen = t->waits[0]; seen * 2 < t->shown && median + 1 < COUNT(t->waits);) seen += t->waits[++median];
    char shown[96] = "none was said to be shown";
    if (t->shown) snprintf(shown, sizeof shown, "from capture to shown %u ms, at worst %" PRId64 " ms", median, t->worst);
    fprintf(stderr, TAG ": %u pictures in %.1f s (%.1f a second), %s %s, %s, copying %.1f ms, encoding %.1f ms, %s; dropped: "
            "%u for newer ones, %u unfinished, %u of sound\n", t->pictures, seconds, seconds > 0 ? (t->pictures - 1) / seconds : 0,
            extdisplay_enc_names[s->backend], s->config.codec == EXTDISPLAY_CODEC_HEVC ? "HEVC" : "H.264",
            extdisplay_encode_zero_copy(s->encoder) ? "on the GPU alone" : "through the CPU", t->copying * 1000 / t->pictures,
            t->encoding * 1000 / t->pictures, shown, t->replaced, t->torn, t->sounds);
    s->tally = (struct tally){0};
}

/* A picture was shown after delay seconds, at a rate of one in period. More under way
 * than fits into the shortest delay only waits somewhere on the path, and so
 * does a picture that takes one picture's time longer than that. */
static void pace_shown(struct pace *p, double now, double delay, double period)
{
    if (now >= p->turn) {
        p->shortest[1] = p->turn ? p->shortest[0] : delay;
        p->shortest[0] = delay;
        p->turn = now + PATH_S;
    } else if (delay < p->shortest[0]) p->shortest[0] = delay;
    const double shortest = p->shortest[0] < p->shortest[1] ? p->shortest[0] : p->shortest[1];
    const double needed = shortest / period + 2; /* rounded up, and one more */
    const unsigned window = needed < p->most ? (unsigned)needed : p->most;
    if (p->window > window || (p->window > EXTDISPLAY_FRAME_WINDOW && delay > shortest + period)) p->window--;
    else if (p->window < window && delay <= shortest + period) p->window++;
}

/* The oldest picture under way has been shown (or dropped) there. A viewer whose
 * window is hidden says so only when it can be seen again: that is not the path's time. */
static void picture_shown(struct sender *s)
{
    const struct way *way = &s->way[(s->frames - s->unacked--) % COUNT(s->way)];
    struct tally *t = &s->tally;
    const double now = base_monotonic();
    if (now - way->sent > HIDDEN_S) return;
    s->delay_ms = s->last_rx - way->taken;
    pace_shown(&s->pace, now, now - way->sent, 1.0 / s->config.fps);
    t->shown++;
    t->waits[base_clamp((int)(s->delay_ms > INT_MAX ? INT_MAX : s->delay_ms), 0, COUNT(t->waits) - 1)]++;
    if (s->delay_ms > t->worst) t->worst = s->delay_ms;
}

/* The turn that follows turn, a period later. Up to half of that is made up for
 * when a turn is late, so that jitter does not add up to delay. */
static double turn_after(double turn, double period)
{
    const double late = base_monotonic() - period / 2;
    return (turn > late ? turn : late) + period;
}

/* A new picture of what is shown. One before it that has not gone yet never does. */
static void offer(struct sender *s, int64_t taken)
{
    if (s->newest && s->owed != OWE_NONE) s->tally.replaced++;
    s->newest = taken;
    if (s->owed == OWE_NONE) s->owed = OWE_LATEST;
}

/* Whether the owed picture may go once it is its turn (next_frame): there is one, the
 * encoder has none, none is being written, the window has room, and the
 * synthetic frame limit is not reached. */
static int picture_waits(const struct sender *s)
{
    return s->newest && s->owed && !s->encoding.busy && !s->video_pending && !(s->frame_ack && s->unacked >= s->pace.window) &&
           !(s->options.frames && s->frames == s->options.frames);
}

/* s->copy in the stream's size. */
static int copy_ready(struct sender *s)
{
    struct wl_image *im = &s->copy;
    const int w = (int)s->config.width, h = (int)s->config.height;
    if (im->px && im->w == w && im->h == h) return 0;
    wl_image_free(im);
    /* swscale may read 16 bytes past the last row. */
    if (!(im->px = malloc((size_t)w * (size_t)h * 4 + 16))) return error("Cannot allocate a picture: %s", strerror(errno));
    im->w = w;
    im->h = h;
    return 0;
}

/* --synthetic: a numbered test picture in place of a capture. */
static void draw_picture(struct sender *s)
{
    const struct wl_image *im = &s->copy;
    const unsigned shift = s->pictures * 5u;
    for (int y = 0; y < im->h; y++) for (int x = 0; x < im->w; x++)
        im->px[(size_t)y * (size_t)im->w + (size_t)x] = 0xff000000u | ((((unsigned)x + shift) & 255u) << 16) |
                                                        ((((unsigned)y + shift) & 255u) << 8) | ((unsigned)(x ^ y) & 255u);
}

static void global_add(void *data, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version)
{
    struct desktop *w = data;
    const struct { const struct wl_interface *interface; void *slot; uint32_t min, max; } globals[] = {
        { &wl_shm_interface, &w->shm, 1, 1 }, { &wl_seat_interface, &w->seat, 1, 1 },
        { &zwp_linux_dmabuf_v1_interface, &w->dmabuf, 3, 4 },
        { &ext_output_image_capture_source_manager_v1_interface, &w->sources, 1, 1 },
        { &ext_image_copy_capture_manager_v1_interface, &w->copier, 1, 1 },
        { &zwlr_virtual_pointer_manager_v1_interface, &w->pointer_manager, 2, 2 },
    };
    for (size_t i = 0; i < COUNT(globals); i++)
        if (version >= globals[i].min && wl_bind_once(r, id, iface, version, globals[i].interface,
                                                    globals[i].max, globals[i].slot, NULL, NULL)) return;
    if (wl_heads_bind(&w->heads, r, id, iface, version) || strcmp(iface, wl_output_interface.name) || version < 4) return;
    struct output *o = calloc(1, sizeof *o);
    if (!o || wl_output_watch(&o->watch, r, id, version) < 0) {
        w->failed = 1;
        free(o);
        return;
    }
    o->next = w->outputs;
    w->outputs = o;
}

static void global_remove(void *data, struct wl_registry *r, uint32_t id)
{
    struct desktop *w = data;
    (void)r;
    for (struct output **p = &w->outputs; *p; p = &(*p)->next) {
        struct output *o = *p;
        if (o->watch.snapshot.global != id) continue;
        if (w->target == o) { w->target = NULL; w->failed = 1; }
        *p = o->next;
        wl_output_unwatch(&o->watch);
        free(o);
        break;
    }
}

static int sync_start(struct desktop *w);

/* Asked twice: the first answer comes after the globals, the second after
 * what the objects bound to them have said. */
static int sync_event(const void *implementation, void *target, uint32_t opcode, const struct wl_message *message,
                      union wl_argument *args)
{
    struct desktop *w = wl_proxy_get_user_data(target);
    (void)implementation; (void)opcode; (void)message; (void)args;
    wl_callback_destroy(target);
    if (++w->syncs == 1 && sync_start(w) < 0) w->failed = 1;
    return 0;
}

static int sync_start(struct desktop *w)
{
    struct wl_callback *cb = wl_display_sync(w->display);
    return cb ? wl_proxy_add_dispatcher((struct wl_proxy *)cb, sync_event, NULL, w) : -1;
}

static struct wl_head *captured_head(const struct desktop *w)
{
    struct wl_head *h = w->heads.first;
    while (h && strcmp(h->name, w->name)) h = h->next;
    return h;
}

/* A picture of the output. While something else is shown the last one is kept: with no
 * change since, no other comes when the desktop is in front again. */
static void capture_ready(struct wl_capture *c, int resized)
{
    struct sender *s = c->ctx;
    struct desktop *w = &s->wl;
    (void)resized;
    wl_capture_hold(c->newest);
    if (w->newest) wl_capture_release(c, w->newest);
    w->newest = c->newest;
    if (s->source != SHOW_DESKTOP) return;
    /* Keep the next capture armed when the encoder is free; while it is busy,
     * encoded() re-arms capture so an overloaded GPU skips throwaway blits. */
    if (!s->encoding.busy) wl_capture_next_frame(c);
    offer(s, c->at_ms);
}

static void start_capture(struct sender *s)
{
    static const struct wl_capture_ops ops = { .tag = TAG, .ready = capture_ready, .takes = extdisplay_encode_takes };
    struct desktop *w = &s->wl;
    wl_capture_start(&w->capture, w->copier, w->shm, ext_output_image_capture_source_manager_v1_create_source(
        w->sources, w->target->watch.snapshot.output), NULL, WL_CAPTURE_LIVE | WL_CAPTURE_CURSOR, s, &ops);
    if (!w->in_memory) wl_capture_dmabuf(&w->capture, w->dmabuf);
    w->capturing = 1;
}

/* Its buffers go too: the encoder has none of them then. */
static void stop_capture(struct desktop *w)
{
    wl_capture_free(&w->capture);
    w->newest = NULL;
    w->capturing = 0;
}

/* Connect to the compositor and ask for the output (WAIT_OUTPUT waits for both). */
static int open_desktop(struct sender *s)
{
    static const struct wl_registry_listener listener = { global_add, global_remove };
    struct desktop *w = &s->wl;
    w->display = wl_display_connect(NULL);
    if (!w->display) return error("Cannot connect to the host Wayland display");
    struct wl_registry *registry = wl_display_get_registry(w->display);
    if (!registry || wl_registry_add_listener(registry, &listener, w) < 0 || sync_start(w) < 0)
        return error("Cannot watch host Wayland globals");
    if ((w->fixed = s->options.output != NULL)) {
        w->name = s->options.output;
        return 0;
    }
    char path[sizeof ((struct sockaddr_un *)0)->sun_path], request[64];
    snprintf(w->virtual_name, sizeof w->virtual_name, LOCACHY_VOUT_PREFIX "%x", (unsigned)getpid());
    w->name = w->virtual_name;
    int n = snprintf(request, sizeof request, "virtual-add %s %s", w->name, s->extend ? "extend" : "only");
    if (base_runtime_socket("locachy-control.sock", path, sizeof path) < 0 ||
        (w->control = base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL)) < 0 ||
        base_packet_send(w->control, request, (size_t)n, NULL, 0, MSG_DONTWAIT) < 0)
        return error("Cannot ask for a virtual output: %s", strerror(errno));
    return 0;
}

/* A packet of text: 1, 0 when none is there yet, or -1 when the other end has gone. */
static int read_line(int fd, char *line, size_t size)
{
    ssize_t n = recv(fd, line, size - 1, MSG_DONTWAIT);
    line[n > 0 ? n : 0] = '\0';
    return n > 0 ? 1 : n < 0 && (errno == EAGAIN || errno == EINTR) ? 0 : -1;
}

/* labwc-control's answer, pointer-lock updates on the held virtual output, and EOF when it ends. */
static int control_event(struct sender *s)
{
    struct desktop *w = &s->wl;
    char reply[192];
    int r;
    while ((r = read_line(w->control, reply, sizeof reply)) > 0) {
        if (!w->created) {
            if (strcmp(reply, "ok") && strncmp(reply, "ok ", 3))
                return error("Cannot create a virtual output (%s); --output NAME takes an existing one", reply);
            w->created = 1;
            if (pointer_lock_agreed(s))
                (void)base_packet_send(w->control, "watch pointer", sizeof "watch pointer" - 1, NULL, 0, MSG_DONTWAIT);
        } else if (!strcmp(reply, "pointer locked")) w->pointer_locked = 1;
        else if (!strcmp(reply, "pointer unlocked")) w->pointer_locked = 0;
    }
    return r < 0 ? error("The shared display ended the virtual output") : 0;
}

/* 1 once the output and its head are there, 0 while they are still to come. */
static int find_output(struct desktop *w)
{
    if (w->syncs < 2) return 0;
    if (!w->shm || !w->seat || !w->sources || !w->copier || !w->pointer_manager || !w->heads.manager)
        return error("Host Wayland display lacks output management, output capture, or pinned virtual pointer");
    struct output *out = w->outputs;
    while (out && (!out->watch.snapshot.valid || strcmp(out->watch.snapshot.name, w->name))) out = out->next;
    if ((!out || !captured_head(w)) && w->fixed) return error("There is no enabled output %s", w->name);
    if (!out || !captured_head(w) || w->heads.changed || (!w->fixed && !w->created)) return 0;
    w->target = out;
    return 1;
}

static int open_input(struct desktop *w)
{
    w->pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(w->pointer_manager, w->seat,
                                                                                   w->target->watch.snapshot.output);
    return w->pointer ? 0 : error("Cannot create an output-pinned virtual pointer");
}

/* This computer's layout, as its own keyboards have it (seat.c, keys.c), to map
 * keysyms from a receiver whose layout differs. Independent of the compositor. */
static void open_keymap(struct sender *s)
{
    const struct xkb_rule_names names = { .layout = keys_layout_name("layout"), .model = keys_layout_name("model"),
                                          .variant = keys_layout_name("variant"), .options = keys_layout_name("options") };
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *map = ctx ? xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    if (!map && ctx) {
        const struct xkb_rule_names us = { .layout = "us" };
        map = xkb_keymap_new_from_names(ctx, &us, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (map) fprintf(stderr, TAG ": the keyboard layout is not to be had; using the US one\n");
    }
    static const char *const mod_names[] = { XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT, XKB_MOD_NAME_LOGO, "Mod5" };
    if (map) {
        s->keysym_state = xkb_state_new(map);
        for (size_t i = 0; i < COUNT(mod_names); i++) {
            xkb_mod_index_t mod = xkb_keymap_mod_get_index(map, mod_names[i]);
            if (mod < 8 * sizeof(xkb_mod_mask_t)) s->mod_masks[i] = (xkb_mod_mask_t)1 << mod;
        }
    }
    xkb_keymap_unref(map);
    xkb_context_unref(ctx);
}

static int layout_event(const void *implementation, void *target, uint32_t opcode, const struct wl_message *message,
                        union wl_argument *args)
{
    struct desktop *w = wl_proxy_get_user_data(target);
    (void)implementation; (void)message; (void)args;
    w->layout = LAYOUT_APPLIED + opcode; /* succeeded, failed, cancelled */
    zwlr_output_configuration_v1_destroy(target);
    return 0;
}

/* Ask for the virtual output at the stream's size, rate and scale, right of the other screens. */
static int ask_layout(struct sender *s)
{
    struct desktop *w = &s->wl;
    struct wl_head *head = captured_head(w);
    int x = 0, y = 0, have = 0;
    if (!head) return error("The virtual output is gone");
    for (struct wl_head *h = w->heads.first; h; h = h->next) {
        /* EXTD outputs are session-owned virtual heads, not placement anchors. */
        if (h == head || !h->enabled || !h->current || !strncmp(h->name, LOCACHY_VOUT_PREFIX, LOCACHY_VOUT_PREFIX_LEN)) continue;
        int width, height;
        monitor_logical_size(h->current->width, h->current->height, h->scale, h->transform & 3, &width, &height);
        if ((int64_t)h->x + width > INT_MAX) return error("Output layout exceeds compositor coordinates");
        if (!have || h->x + width > x) { x = h->x + width; y = h->y; have = 1; }
    }
    w->layout = LAYOUT_ASKED;
    w->layout_serial = w->heads.serial;
    struct zwlr_output_configuration_v1 *cfg = w->heads.manager ?
        zwlr_output_manager_v1_create_configuration(w->heads.manager, w->layout_serial) : NULL;
    if (!cfg || wl_proxy_add_dispatcher((struct wl_proxy *)cfg, layout_event, NULL, w) < 0)
        return error("Cannot create output configuration");
    for (struct wl_head *h = w->heads.first; h; h = h->next) {
        if (!h->enabled && h != head) { zwlr_output_configuration_v1_disable_head(cfg, h->head); continue; }
        struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(cfg, h->head);
        if (!ch) return error("Cannot create output configuration");
        /* The protocol requires accounting for every head; unspecified properties stay as they are. */
        if (h == head) {
            struct wl_head_mode *mode = h->modes;
            int width = (int)s->config.width, height = (int)s->config.height, refresh = (int)s->config.fps * 1000;
            while (mode && (mode->width != width || mode->height != height || mode->refresh != refresh)) mode = mode->next;
            if (mode) zwlr_output_configuration_head_v1_set_mode(ch, mode->mode);
            else zwlr_output_configuration_head_v1_set_custom_mode(ch, width, height, refresh);
            zwlr_output_configuration_head_v1_set_position(ch, x, y);
            zwlr_output_configuration_head_v1_set_transform(ch, WL_OUTPUT_TRANSFORM_NORMAL);
            zwlr_output_configuration_head_v1_set_scale(ch, wl_fixed_from_double(stream_scale(s, &s->config)));
        }
        zwlr_output_configuration_head_v1_destroy(ch);
    }
    zwlr_output_configuration_v1_apply(cfg);
    w->stage = WL_LAYOUT;
    return 1;
}

static void close_encoder(struct sender *s)
{
    extdisplay_encode_close(s->encoder);
    s->encoder = NULL;
    if (s->encoding.picture) wl_capture_release(&s->wl.capture, s->encoding.picture);
    s->encoding = (struct encoding){0};
}

/* What the sender can do of what was asked for: no more pictures than the output makes
 * (a virtual one takes any rate), then the codec's limits, and its encoder's once that is known. */
static struct extdisplay_encode_cfg fitted(const struct sender *s, enum extdisplay_codec codec)
{
    const struct wl_head *head = s->wl.fixed ? captured_head(&s->wl) : NULL;
    uint32_t rate = head && head->current ? (uint32_t)(head->current->refresh + 500) / 1000 : s->options.rate;
    struct extdisplay_encode_cfg cfg = {
        .codec = codec, .width = s->want.width, .height = s->want.height, .fps = rate && rate < s->want.fps ? rate : s->want.fps,
        .device = s->wl.device,
    };
    if (s->encoder && s->config.codec == codec && s->config.device == cfg.device) {
        cfg.max_width = s->config.max_width;
        cfg.max_height = s->config.max_height;
    }
    extdisplay_encode_fit(&cfg);
    return cfg;
}

/* The stream's configuration for want, and an encoder for it: on a GPU, the pictures' own first, in HEVC when
 * the receiver takes it, which also carries what is above H.264's level; on the CPU only where no GPU encodes,
 * and then in H.264, which costs it a fraction. The codec that opened stays the stream's. A size the encoder has
 * no room for is made smaller. 1: another encoder, 0: the same goes on. */
static int negotiate(struct sender *s)
{
    static const struct { enum extdisplay_codec codec; uint32_t bit; const char *name; int software; } order[] = {
        { EXTDISPLAY_CODEC_HEVC, EXTDISPLAY_VCAP_HEVC, "HEVC", 0 }, { EXTDISPLAY_CODEC_H264, EXTDISPLAY_VCAP_H264, "H.264", 0 },
        { EXTDISPLAY_CODEC_H264, EXTDISPLAY_VCAP_H264, "H.264", 1 }, { EXTDISPLAY_CODEC_HEVC, EXTDISPLAY_VCAP_HEVC, "HEVC", 1 },
    };
    for (size_t i = 0; i < COUNT(order); i++) {
        if (!(s->codecs & order[i].bit) || (s->options.codec && s->options.codec != order[i].codec) ||
            (s->options.sw && !order[i].software)) continue;
        struct extdisplay_encode_cfg cfg = fitted(s, order[i].codec);
        const struct extdisplay_encode_cfg *old = &s->config;
        if (s->encoder && cfg.codec == old->codec && cfg.width == old->width && cfg.height == old->height && cfg.fps == old->fps &&
            cfg.device == old->device) return 0;
        char why[256] = "encoder unavailable";
        close_encoder(s);
        cfg.software = order[i].software;
        const int backend = extdisplay_encode_open(&cfg, &s->encoder, why, sizeof why);
        if (backend < 0) {
            fprintf(stderr, TAG ": %s\n", why);
            continue;
        }
        if (reduced(s, &cfg)) {
            uint32_t w, h;
            extdisplay_encode_most(&cfg, &w, &h);
            fprintf(stderr, TAG ": %ux%u is more than %s carries by %s here (%ux%u): %ux%u at %u a second\n", s->want.width,
                    s->want.height, order[i].name, extdisplay_enc_names[backend], w, h, cfg.width, cfg.height, cfg.fps);
        }
        s->backend = backend;
        s->codecs = order[i].bit;
        s->config = cfg;
        return 1;
    }
    return error("No usable encoder for the receiver's codec offer");
}

static int position(struct json_object *j, uint32_t *x, uint32_t *y)
{
    double dx, dy;
    if (number(j, "x", 0, 1, &dx) || number(j, "y", 0, 1, &dy)) return -1;
    *x = dx == 1 ? POINTER_EXTENT - 1 : (uint32_t)(dx * POINTER_EXTENT);
    *y = dy == 1 ? POINTER_EXTENT - 1 : (uint32_t)(dy * POINTER_EXTENT);
    return 0;
}

static void hands_close(struct hands *h)
{
    for (int i = 0; i < HANDS; i++) { base_uinput_close(&h->link[i]); h->count[i] = 0; }
}

/* They stay for as long as the view does: programs take a moment to notice a new keyboard. */
static void hands_open(struct hands *h)
{
    unsigned long keys[KEY_CNT / LONG_BITS] = {0}, buttons[KEY_CNT / LONG_BITS] = {0};
    static const unsigned long repeats[1], light[] = { 1ul << LED_CAPSL }, moves[] = { 1ul << REL_X | 1ul << REL_Y },
        wheels[] = { 1ul << REL_WHEEL | 1ul << REL_HWHEEL | 1ul << REL_WHEEL_HI_RES | 1ul << REL_HWHEEL_HI_RES },
        places[ABS_CNT / LONG_BITS] = { 1ul << ABS_X | 1ul << ABS_Y };
    static const struct input_absinfo place[] = {
        [ABS_X] = { .maximum = POINTER_EXTENT - 1 }, [ABS_Y] = { .maximum = POINTER_EXTENT - 1 },
    };
    for (unsigned code = 1; code < BTN_TRIGGER_HAPPY; code++) {
        const unsigned long bit = 1ul << (code % LONG_BITS);
        /* A keyboard's keys, not the buttons whose codes lie between them, and without SysRq,
         * which the kernel itself acts on (drivers/tty/sysrq.c). */
        if ((code < BTN_MISC || code >= KEY_OK) && (code < BTN_DPAD_UP || code > BTN_DPAD_RIGHT) && code != KEY_SYSRQ)
            keys[code / LONG_BITS] |= bit;
        if (code >= BTN_LEFT && code <= BTN_TASK) buttons[code / LONG_BITS] |= bit;
    }
    /* udev takes what has buttons for a mouse, with places or with moves (udev-builtin-input_id.c). */
    const struct base_uinput_spec specs[HANDS] = {
        [KEYBOARD_HAND] = { .name = "LOCachy viewer's keyboard", .id = BASE_VIEW_INPUT_ID,
                            .bits = { [EV_KEY] = keys, [EV_LED] = light, [EV_REP] = repeats } },
        [POINTER_HAND] = { .name = "LOCachy viewer's pointer", .id = BASE_VIEW_INPUT_ID,
                           .bits = { [EV_KEY] = buttons, [EV_REL] = wheels, [EV_ABS] = places }, .absinfo = place },
        [MOTION_HAND] = { .name = "LOCachy viewer's mouse", .id = BASE_VIEW_INPUT_ID,
                          .bits = { [EV_KEY] = buttons, [EV_REL] = moves } },
    };
    for (int i = 0; i < HANDS; i++) {
        if (base_uinput_open(&h->link[i]) == 0 && base_uinput_create(&h->link[i], &specs[i]) == 0) continue;
        (void)error("Cannot make a keyboard and a pointer here for the viewer (%s): home and the programs on it take no "
                    "input from there", strerror(errno));
        hands_close(h);
        return;
    }
}

/* Write a nonempty report, with room for its terminator. */
static int input_report(const struct base_input_link *link, struct input_event *events, size_t n)
{
    if (!n) return 0;
    events[n++] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT };
    return base_input_link_write(link, events, n * sizeof *events);
}

static void hand_send(struct hands *h, enum hand hand)
{
    if (input_report(&h->link[hand], h->events[hand], h->count[hand]) < 0) {
        (void)error("The viewer's keyboard and pointer are lost here: %s", strerror(errno));
        hands_close(h);
    } else h->count[hand] = 0;
}

static void hand_does(struct hands *h, enum hand hand, unsigned type, unsigned code, int value)
{
    if (h->link[hand].fd < 0) return;
    h->events[hand][h->count[hand]++] = (struct input_event){ .type = (uint16_t)type, .code = (uint16_t)code, .value = value };
    if (h->count[hand] == COUNT(h->events[hand]) - 1) hand_send(h, hand);
}

static int gamepad_rumble(struct sender *s, unsigned id, int effect, uint32_t duration)
{
    struct viewer_gamepad *p = &s->gamepads[id];
    if (effect < 0 && p->active_effect < 0) return 0;
    const struct gamepad_effect *fx = effect < 0 ? NULL : &p->effects[effect];
    p->active_effect = effect;
    if (s->phase != STREAMING) return 0;
    return queue_json(s, "{\"type\":\"gamepadRumble\",\"id\":%u,\"strong\":%u,\"weak\":%u,\"duration\":%u}",
                      id, fx ? (unsigned)fx->strong : 0u, fx ? (unsigned)fx->weak : 0u, (unsigned)duration);
}

static void gamepad_close(struct viewer_gamepad *p)
{
    base_uinput_close(&p->link);
    *p = (struct viewer_gamepad){ .link.fd = -1, .active_effect = -1 };
}

static void gamepads_close(struct sender *s)
{
    for (unsigned i = 0; i < COUNT(s->gamepads); i++) gamepad_close(&s->gamepads[i]);
}

static int gamepad_lost(struct sender *s, unsigned id, const char *reason)
{
    (void)error("The viewer's gamepad is lost here: %s", reason);
    int r = gamepad_rumble(s, id, -1, 0);
    gamepad_close(&s->gamepads[id]);
    return r;
}

static void gamepad_report(struct viewer_gamepad *p, const struct pad_state *next)
{
    if (p->link.fd < 0) return;
    struct input_event events[COUNT(gamepad_buttons) + COUNT(gamepad_axes) + 1];
    size_t n = 0;
    unsigned changed = p->state.buttons ^ next->buttons;
    for (unsigned i = 0; i < COUNT(gamepad_buttons); i++)
        if (changed & (1u << i)) events[n++] = (struct input_event){ .type = EV_KEY, .code = gamepad_buttons[i],
                                                                   .value = (int)((next->buttons >> i) & 1u) };
    for (size_t i = 0; i < COUNT(gamepad_axes); i++)
        if (p->state.axes[i] != next->axes[i]) events[n++] = (struct input_event){ .type = EV_ABS, .code = gamepad_axes[i].code,
                                                                                 .value = next->axes[i] };
    if (input_report(&p->link, events, n) < 0) (void)error("Cannot send the viewer's gamepad input: %s", strerror(errno));
    else p->state = *next;
}

static int gamepad_connect(struct sender *s, struct json_object *j)
{
    int64_t id;
    struct json_object *connected = jobj_get(j, "connected"), *rumble = NULL;
    if (jobj_int_range(j, "id", 0, EXTDISPLAY_GAMEPADS_MAX - 1, &id) || !json_object_is_type(connected, json_type_boolean) ||
        (json_object_object_get_ex(j, "rumble", &rumble) && !json_object_is_type(rumble, json_type_boolean))) return -1;
    struct viewer_gamepad *p = &s->gamepads[id];
    int on = json_object_get_boolean(connected), ff = rumble && json_object_get_boolean(rumble);
    int r = gamepad_rumble(s, (unsigned)id, -1, 0);
    if (on && p->link.fd >= 0 && p->rumble == ff) {
        gamepad_report(p, &(struct pad_state){0});
        return r;
    }
    gamepad_close(p);
    if (!on) return r;

    unsigned long keys[(KEY_CNT + LONG_BITS - 1) / LONG_BITS] = {0}, abs[(ABS_CNT + LONG_BITS - 1) / LONG_BITS] = {0};
    static const unsigned long feedback[(FF_CNT + LONG_BITS - 1) / LONG_BITS] = {
        [FF_RUMBLE / LONG_BITS] = 1ul << (FF_RUMBLE % LONG_BITS),
    };
    struct input_absinfo axes[ABS_CNT] = {0};
    for (size_t i = 0; i < COUNT(gamepad_buttons); i++) {
        unsigned code = gamepad_buttons[i];
        keys[code / LONG_BITS] |= 1ul << (code % LONG_BITS);
    }
    for (size_t i = 0; i < COUNT(gamepad_axes); i++) {
        unsigned code = gamepad_axes[i].code;
        abs[code / LONG_BITS] |= 1ul << (code % LONG_BITS);
        axes[code] = (struct input_absinfo){ .minimum = gamepad_axes[i].min, .maximum = gamepad_axes[i].max };
    }
    const struct base_uinput_spec spec = {
        .name = "LOCachy viewer's gamepad", .id = BASE_VIEW_INPUT_ID,
        .bits = { [EV_KEY] = keys, [EV_ABS] = abs, [EV_FF] = ff ? feedback : NULL },
        .absinfo = axes, .effects = ff ? GAMEPAD_EFFECTS : 0,
    };
    if (base_uinput_open(&p->link) < 0 || base_uinput_create(&p->link, &spec) < 0) {
        (void)error("Cannot make a gamepad here for the viewer (%s)", strerror(errno));
        gamepad_close(p);
    } else p->rumble = ff;
    return r;
}

static int gamepad_update(struct sender *s, struct json_object *j)
{
    int64_t id, value;
    struct pad_state next;
    if (jobj_int_range(j, "id", 0, EXTDISPLAY_GAMEPADS_MAX - 1, &id) ||
        jobj_int_range(j, "buttons", 0, (1u << COUNT(gamepad_buttons)) - 1, &value)) return -1;
    next.buttons = (unsigned)value;
    for (size_t i = 0; i < COUNT(gamepad_axes); i++) {
        if (jobj_int_range(j, gamepad_axes[i].name, gamepad_axes[i].min, gamepad_axes[i].max, &value)) return -1;
        next.axes[i] = (int)value;
    }
    gamepad_report(&s->gamepads[id], &next);
    return 1;
}

/* uinput.rst: begin and end an upload/erase ioctl. Like periph-hid, the mock
 * sends the request body as a separate packet; the next poll reads it. */
static int gamepad_ff_request(struct sender *s, unsigned id, unsigned code, uint32_t request)
{
    struct viewer_gamepad *p = &s->gamepads[id];
    const int upload = code == UI_FF_UPLOAD;
    union { struct uinput_ff_upload up; struct uinput_ff_erase er; } rq = {0};
    size_t size = upload ? sizeof rq.up : sizeof rq.er;
    if (p->link.mock) {
        ssize_t n = base_input_link_read(&p->link, &rq, size);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n != (ssize_t)size) return gamepad_lost(s, id, n < 0 ? strerror(errno) : "an invalid force feedback request");
        p->mock_request = 0;
    } else {
        if (upload) rq.up.request_id = request;
        else rq.er.request_id = request;
        if (ioctl(p->link.fd, upload ? UI_BEGIN_FF_UPLOAD : UI_BEGIN_FF_ERASE, &rq) < 0) {
            (void)error("Cannot read the viewer's gamepad force feedback request: %s", strerror(errno));
            return 0;
        }
    }
    int r = 0;
    if (upload) {
        const struct ff_effect *fx = &rq.up.effect;
        rq.up.retval = -EINVAL;
        if (fx->type == FF_RUMBLE && fx->id >= 0 && fx->id < GAMEPAD_EFFECTS) {
            p->effects[fx->id] = (struct gamepad_effect){ fx->u.rumble.strong_magnitude, fx->u.rumble.weak_magnitude,
                                                        fx->replay.length, 1 };
            rq.up.retval = 0;
        }
    } else {
        uint32_t effect = rq.er.effect_id;
        rq.er.retval = -EINVAL;
        if (effect < GAMEPAD_EFFECTS) {
            if ((int)effect == p->active_effect) r = gamepad_rumble(s, id, -1, 0);
            p->effects[effect].valid = 0;
            rq.er.retval = 0;
        }
    }
    int end = p->link.mock ? base_input_link_write(&p->link, &rq, size) :
              ioctl(p->link.fd, upload ? UI_END_FF_UPLOAD : UI_END_FF_ERASE, &rq);
    if (end < 0) (void)error("Cannot answer the viewer's gamepad force feedback request: %s", strerror(errno));
    return r;
}

static int viewer_gamepad_event(struct sender *s, unsigned id)
{
    struct viewer_gamepad *p = &s->gamepads[id];
    if (p->mock_request) return gamepad_ff_request(s, id, p->mock_request, 0);
    struct input_event ev;
    ssize_t n = base_input_link_read(&p->link, &ev, sizeof ev);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    if (n != (ssize_t)sizeof ev) return gamepad_lost(s, id, n < 0 ? strerror(errno) : "an invalid event");
    if (ev.type == EV_UINPUT && (ev.code == UI_FF_UPLOAD || ev.code == UI_FF_ERASE)) {
        if (p->link.mock) p->mock_request = ev.code;
        else return gamepad_ff_request(s, id, ev.code, (uint32_t)ev.value);
    } else if (ev.type == EV_FF && ev.code < GAMEPAD_EFFECTS && p->effects[ev.code].valid) {
        if (ev.value > 0 && input_active(s)) {
            uint64_t duration = (uint64_t)p->effects[ev.code].length * (uint32_t)ev.value;
            return gamepad_rumble(s, id, ev.code, duration > UINT16_MAX ? UINT16_MAX : (uint32_t)duration);
        }
        if (!ev.value && p->active_effect == ev.code) return gamepad_rumble(s, id, -1, 0);
    }
    return 0;
}

/* The whole units of value and what was left of the last ones; the rest is kept. */
static int whole(double *rest, double value)
{
    *rest += value;
    const int units = (int)*rest;
    *rest -= units;
    return units;
}

/* The viewer's pointer goes to what is in front: to home, direct programs and
 * the lock by devices of this computer, to the shared display by its pinned
 * virtual pointer. Keys always go through the viewer's keyboard device so
 * seat, bar, IME and shortcuts see one keyboard everywhere. */
static void move_to(struct sender *s, uint32_t t, uint32_t x, uint32_t y)
{
    s->pointer_x = x;
    s->pointer_y = y;
    s->positioned = 1;
    s->relative = 0;
    if (on_screen(s)) {
        hand_does(&s->hands, POINTER_HAND, EV_ABS, ABS_X, (int)x);
        hand_does(&s->hands, POINTER_HAND, EV_ABS, ABS_Y, (int)y);
    } else if (s->wl.pointer) zwlr_virtual_pointer_v1_motion_absolute(s->wl.pointer, t, x, y, POINTER_EXTENT, POINTER_EXTENT);
}

/* Relative, in the stream's pixels. The peer holds its pointer: buttons and scrolls stay where this leads. */
static void move_by(struct sender *s, uint32_t t, double dx, double dy)
{
    s->relative = 1;
    if (on_screen(s)) {
        const int x = whole(&s->hands.moved[0], dx), y = whole(&s->hands.moved[1], dy);
        if (x) hand_does(&s->hands, MOTION_HAND, EV_REL, REL_X, x);
        if (y) hand_does(&s->hands, MOTION_HAND, EV_REL, REL_Y, y);
    } else if (s->wl.pointer)
        zwlr_virtual_pointer_v1_motion(s->wl.pointer, t, wl_fixed_from_double(dx * s->motion_scale),
                                       wl_fixed_from_double(dy * s->motion_scale));
}

/* Merge touch and physical button state before emitting changed edges. */
static void apply_buttons(struct sender *s, uint32_t t, unsigned buttons, int touch)
{
    unsigned before = s->buttons | (s->touch >= 0 ? 1u : 0u);
    unsigned after = buttons | (touch >= 0 ? 1u : 0u);
    s->buttons = buttons;
    s->touch = touch;
    for (unsigned i = 0; i <= BTN_TASK - BTN_LEFT; i++) {
        if (!((before ^ after) & (1u << i))) continue;
        if (on_screen(s)) hand_does(&s->hands, POINTER_HAND, EV_KEY, BTN_LEFT + i, (int)((after >> i) & 1u));
        else if (s->wl.pointer) zwlr_virtual_pointer_v1_button(s->wl.pointer, t, BTN_LEFT + i, (after >> i) & 1u);
    }
}

static void press_key(struct sender *s, uint32_t code, int down)
{
    hand_does(&s->hands, KEYBOARD_HAND, EV_KEY, code, down);
    hand_send(&s->hands, KEYBOARD_HAND);
}

/* What the pointer did so far belongs together. */
static void input_frame(struct sender *s)
{
    if (on_screen(s)) for (int i = POINTER_HAND; i < HANDS; i++) hand_send(&s->hands, (enum hand)i);
    else if (s->wl.pointer) zwlr_virtual_pointer_v1_frame(s->wl.pointer);
}

static void scroll_stop(struct sender *s, uint32_t t)
{
    if (s->wl.pointer && s->scroll_axes && !on_screen(s)) {
        zwlr_virtual_pointer_v1_axis_source(s->wl.pointer, s->scroll_source);
        for (unsigned axis = 0; axis < 2; axis++)
            if (s->scroll_axes & (1u << axis)) zwlr_virtual_pointer_v1_axis_stop(s->wl.pointer, t, axis);
    }
    s->scroll_axes = 0;
}

/* Everything the viewer holds is let go, where it was pressed: before the front changes. */
static int release_input(struct sender *s, uint32_t t)
{
    int r = 0;
    for (unsigned i = 0; i < COUNT(s->gamepads); i++) {
        if (gamepad_rumble(s, i, -1, 0) < 0) r = -1;
        gamepad_report(&s->gamepads[i], &(struct pad_state){0});
    }
    s->released += (unsigned)s->nkeys + (unsigned)__builtin_popcount(s->buttons) + (s->touch >= 0);
    if ((s->buttons || s->touch >= 0 || s->scroll_axes) && s->positioned && !s->relative)
        move_to(s, t, s->pointer_x, s->pointer_y);
    apply_buttons(s, t, 0, -1);
    scroll_stop(s, t);
    input_frame(s);
    for (size_t i = 0; i < s->nkeys; i++) {
        size_t k = 0;
        while (k < i && s->keys[k].injected != s->keys[i].injected) k++;
        if (k == i) press_key(s, s->keys[i].injected, 0);
    }
    s->mods = 0;
    s->nkeys = 0;
    return r;
}

static int toggle_caps_lock(struct sender *s)
{
    if (s->hands.link[KEYBOARD_HAND].fd >= 0 || s->options.synthetic) s->caps_lock = !s->caps_lock;
    for (int down = 1; down >= 0; down--) press_key(s, KEY_CAPSLOCK, down);
    return queue_caps_lock(s);
}

/* This computer's own Caps Lock counts everywhere: process 1 and the bar show it on every keyboard's LED. */
static int follow_caps_lock(struct sender *s)
{
    if (s->hands.link[KEYBOARD_HAND].fd < 0 || s->hands.caps == s->caps_lock) return 0;
    s->caps_lock = s->hands.caps;
    return s->phase == STREAMING ? queue_caps_lock(s) : 0;
}

static int keyboard_event(struct sender *s)
{
    struct input_event ev;
    ssize_t n;
    while ((n = base_input_link_read(&s->hands.link[KEYBOARD_HAND], &ev, sizeof ev)) == (ssize_t)sizeof ev)
        if (ev.type == EV_LED && ev.code == LED_CAPSL) s->hands.caps = ev.value != 0;
    if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        (void)error("The viewer's keyboard and pointer are lost here: %s", n < 0 ? strerror(errno) : "an invalid event");
        hands_close(&s->hands);
    }
    return follow_caps_lock(s);
}

/* One scroll. Left and up are positive on the wire, right and down on Wayland's axes. */
static void scroll_by(struct sender *s, uint32_t t, uint32_t source, double left, double up)
{
    const double delta[] = { [WL_POINTER_AXIS_VERTICAL_SCROLL] = -up, [WL_POINTER_AXIS_HORIZONTAL_SCROLL] = -left };
    struct zwlr_virtual_pointer_v1 *pointer = on_screen(s) ? NULL : s->wl.pointer;
    if (s->scroll_axes && s->scroll_source != source) {
        scroll_stop(s, t);
        input_frame(s);
    }
    s->scroll_source = source;
    if (pointer) zwlr_virtual_pointer_v1_axis_source(pointer, source);
    for (unsigned axis = 0; axis < COUNT(delta); axis++) {
        if (!delta[axis]) continue;
        /* A wheel's whole steps are also counted as such, for programs that go by them. */
        const double steps = source == WL_POINTER_AXIS_SOURCE_WHEEL ? delta[axis] / WHEEL_STEP : 0;
        int count = (int)(steps + (steps < 0 ? -0.5 : 0.5));
        if (steps - count > 0.01 || steps - count < -0.01) count = 0;
        s->scrolled[axis] += delta[axis];
        s->wheel_steps[axis] += count;
        if (source != WL_POINTER_AXIS_SOURCE_WHEEL) s->scroll_axes |= 1u << axis;
        if (pointer && count) zwlr_virtual_pointer_v1_axis_discrete(pointer, t, axis, wl_fixed_from_double(delta[axis]), count);
        else if (pointer) zwlr_virtual_pointer_v1_axis(pointer, t, axis, wl_fixed_from_double(delta[axis]));
        if (!on_screen(s)) continue;
        /* The device's wheel turns up and right (Documentation/input/event-codes.rst): its
         * finer steps, and a whole one each time they add up to it. */
        const int vertical = axis == WL_POINTER_AXIS_VERTICAL_SCROLL;
        const int units = whole(&s->hands.turned[axis], (vertical ? -delta[axis] : delta[axis]) * WHEEL_UNITS / WHEEL_STEP);
        int *notches = &s->hands.notches[axis];
        *notches += units;
        if (units) hand_does(&s->hands, POINTER_HAND, EV_REL, vertical ? REL_WHEEL_HI_RES : REL_HWHEEL_HI_RES, units);
        if (*notches / WHEEL_UNITS)
            hand_does(&s->hands, POINTER_HAND, EV_REL, vertical ? REL_WHEEL : REL_HWHEEL, *notches / WHEEL_UNITS);
        *notches %= WHEEL_UNITS;
    }
}

/* Whether a program has drawn on it since this was asked last. */
static int screen_drawn(struct screen *v)
{
    uint64_t times;
    if (read(v->event, &times, sizeof times) != (ssize_t)sizeof times) return 0;
    v->drawn = 1;
    return 1;
}

static void screen_close(struct screen *v)
{
    if (v->map) munmap((void *)v->map, v->size + OVERREAD);
    base_close(v->memfd);
    base_close(v->event);
    *v = (struct screen){ .memfd = -1, .event = -1 };
}

/* The memory screen in the size and scale asked for goes to process 1, which
 * gives it to the program that is to be on it and says what is in front. */
static int offer_screen(struct sender *s)
{
    struct screen *v = &s->screen, next = { .is = { s->config.width, s->config.height, 0, stream_scale(s, &s->config) } };
    if (!is_view(s) || s->no_screen || s->hold < 0) return 0;
    const int first = v->memfd < 0;
    if (!first && v->is.width == next.is.width && v->is.height == next.is.height && v->is.scale == next.is.scale) return 0;
    const struct view_screen_header head = { .magic = VIEW_SCREEN_MAGIC, .width = next.is.width, .height = next.is.height,
                                             .stride = next.is.width * 4 };
    next.size = VIEW_SCREEN_PIXELS + (size_t)head.stride * head.height;
    next.memfd = base_memfd_sealed(TAG "-screen", next.size, NULL);
    next.event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    void *map = next.memfd < 0 || next.event < 0 || pwrite(next.memfd, &head, sizeof head, 0) != (ssize_t)sizeof head ?
        MAP_FAILED : mmap(NULL, next.size + OVERREAD, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    next.map = map == MAP_FAILED ? NULL : map;
    /* Writable, though nothing here writes: a GPU's driver maps no other memory for the GPU to read. */
    if (next.map && mmap(map, next.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, next.memfd, 0) == MAP_FAILED) {
        munmap(map, next.size + OVERREAD);
        next.map = NULL;
    }
    char line[64];
    const int n = snprintf(line, sizeof line, "view-screen %u %u %u%s", next.is.width, next.is.height,
                           (unsigned)(next.is.scale * 1000 + 0.5), s->extend ? " extend" : "");
    if (!next.map || base_packet_send(s->hold, line, (size_t)n, (const int[]){ next.memfd, next.event }, 2, MSG_DONTWAIT) < 0) {
        (void)error("Cannot give process 1 a screen for this view: %s", strerror(errno));
        screen_close(&next);
        return -1;
    }
    screen_close(v);
    *v = next;
    if (first) s->front = FRONT_UNKNOWN;
    return 0;
}

static enum source source_wanted(const struct sender *s)
{
    if (s->phase != STREAMING || s->asked || screen_off(s) || s->front <= FRONT_NONE) return SHOW_NOTHING;
    if (on_screen(s)) return s->screen.memfd >= 0 ? SHOW_SCREEN : SHOW_NOTHING;
    if (s->options.synthetic) return SHOW_TEST;
    return s->wl.stage == WL_READY ? SHOW_DESKTOP : SHOW_NOTHING;
}

/* What is shown follows what is in front, the lock and the size asked for. A source
 * that takes another's place changes nothing about the stream; after an answer
 * and after the lock it begins with a keyframe. */
static void show(struct sender *s)
{
    const enum source next = source_wanted(s), last = s->source;
    struct desktop *w = &s->wl;
    if (next == last) return;
    if (last == SHOW_SCREEN) (void)screen_drawn(&s->screen); /* what was drawn so far is no news later */
    s->source = next;
    s->newest = 0;
    s->owed = last == SHOW_NOTHING || s->owed == OWE_KEYFRAME ? OWE_KEYFRAME : OWE_LATEST;
    switch (next) {
    case SHOW_NOTHING: s->encoding.stale = 1; break;
    case SHOW_SCREEN: /* another program draws it anew; the same one after the lock need not */
        if (last == SHOW_NOTHING && s->screen.drawn) s->newest = base_monotonic_ms();
        break;
    case SHOW_DESKTOP:
        if (!w->capturing) start_capture(s);
        else wl_capture_next_frame(&w->capture);
        if (w->newest) s->newest = base_monotonic_ms();
        break;
    case SHOW_TEST: s->next_picture = base_monotonic(); break;
    }
}

/* The owed picture (the newest; a keyframe when one was asked for) goes to the
 * encoder when it may, never above the stream's rate however fast its source
 * is. Otherwise it stays owed, replaced by newer ones. */
static int send_newest(struct sender *s)
{
    struct desktop *w = &s->wl;
    if (!picture_waits(s) || base_monotonic() < s->next_frame) return 0;
    struct extdisplay_picture picture = { .w = (int)s->config.width, .h = (int)s->config.height,
                                          .stride_px = (int)s->config.width };
    if (s->source == SHOW_DESKTOP) {
        if (w->capture.device && w->capture.device != s->config.device) { /* the compositor changed to another GPU */
            w->device = w->capture.device;
            if (negotiate(s) < 0) return -1;
            s->owed = OWE_KEYFRAME;
        }
        picture = (struct extdisplay_picture){ .w = w->newest->w, .h = w->newest->h, .dma = w->newest };
    } else if (s->source == SHOW_SCREEN) {
        /* One that is drawn on meanwhile is left once: the writer's event brings it again. Not
         * twice, and none after it until one was not, for a pointer that moves draws all the time. */
        picture.px = (const uint32_t *)((const char *)s->screen.map + VIEW_SCREEN_PIXELS);
        picture.screen = s->screen.torn ? NULL : s->screen.map;
    } else {
        if (copy_ready(s) < 0) return -1;
        draw_picture(s);
        picture.px = s->copy.px;
    }
    if (extdisplay_encode_submit(s->encoder, &picture, s->owed == OWE_KEYFRAME, (uint64_t)s->newest) <= 0)
        return error("The video encoder takes no picture");
    s->encoding = (struct encoding){ .busy = 1, .key = s->owed == OWE_KEYFRAME, .picture = picture.dma };
    s->encoding.whole = s->source == SHOW_SCREEN && view_screen_copy_begin(s->screen.map, &s->encoding.seq);
    if (picture.dma) wl_capture_hold(picture.dma);
    s->last_picture = s->pictures;
    s->owed = OWE_NONE;
    s->next_frame = turn_after(s->next_frame, 1 / (s->config.fps * RATE_SLACK));
    return 0;
}

/* The encoder's packet goes to the viewer, unless it is no longer wanted. */
static int encoded(struct sender *s)
{
    struct desktop *w = &s->wl;
    struct extdisplay_packet packet;
    const struct encoding was = s->encoding;
    const int r = extdisplay_encode_take(s->encoder, &packet);
    if (!r) return 0;
    if (r < 0) {
        if (!was.picture || !was.picture->planes) return error("Video encoding failed");
        (void)error("The encoder cannot read the compositor's pictures on the GPU: they go through memory");
        close_encoder(s);
        stop_capture(w);
        w->in_memory = 1;
        w->device = 0;
        if (negotiate(s) < 0) return -1;
        s->owed = OWE_KEYFRAME;
        if (s->source == SHOW_DESKTOP) { s->newest = 0; start_capture(s); }
        return 0;
    }
    s->encoding = (struct encoding){0};
    if (was.picture) wl_capture_release(&w->capture, was.picture);
    if (s->source == SHOW_DESKTOP) wl_capture_next_frame(&w->capture);
    if (was.stale) return 0;
    struct tally *t = &s->tally;
    if (s->screen.torn && was.whole) s->screen.torn = !view_screen_copy_end(s->screen.map, was.seq);
    if (!packet.len) {
        s->screen.torn = 1;
        t->torn++;
        if (s->owed == OWE_NONE) s->newest = 0; /* else the event has come already */
        if (was.key || s->owed == OWE_NONE) s->owed = was.key ? OWE_KEYFRAME : OWE_LATEST;
        return 0;
    }
    if (queue_frame(s, packet.data, packet.len, PICTURE_FRAME) < 0) return -1;
    const int64_t now = base_monotonic_ms();
    if (now - t->first >= REPORT_MS && t->pictures >= REPORT_PICTURES) report(s);
    if (!t->pictures++) t->first = now;
    t->last = now;
    t->copying += (double)packet.load_us / 1e6;
    t->encoding += (double)(packet.encode_us - packet.load_us) / 1e6;
    s->way[s->frames++ % COUNT(s->way)] = (struct way){ (int64_t)packet.tag, base_monotonic() };
    if (s->frame_ack) s->unacked++;
    s->bytes += packet.len;
    return 0;
}

/* The sound of this computer, for a viewer that asked for it, for as long as the view
 * goes on. Its service may be started again: the socket's name in the runtime
 * directory says when it is there (link/audio-client). Watched first, then tried. */
static void open_sound(struct sender *s)
{
    const struct base_watch_spec runtime = { getenv("XDG_RUNTIME_DIR"), IN_CREATE | IN_MOVED_TO };
    if (s->sound_watch < 0 && runtime.path && (s->sound_watch = base_inotify_open(&runtime, 1, NULL)) < 0)
        (void)error("Cannot see when the sound service starts again: %s", strerror(errno));
    s->audio = extdisplay_audio_open(!s->extend);
}

/* It goes out as it comes. What the stream has not taken for a while is dropped, for
 * late it is of no use. A locked computer's goes nowhere; it stays open, for the
 * speakers here would have it otherwise. */
static int sound_event(struct sender *s)
{
    unsigned char message[EXTDISPLAY_AUDIO_MAX];
    ssize_t n;
    while ((n = extdisplay_audio_take(s->audio, message, sizeof message)) > 0) {
        if (s->locked) continue;
        if (s->sounds_pending >= SOUNDS_MAX) s->tally.sounds++;
        else if (queue_frame(s, message, (size_t)n, SOUND_FRAME) < 0) return -1;
    }
    if (n < 0) {
        extdisplay_audio_close(s->audio);
        s->audio = NULL;
    }
    return 0;
}

static int start_gamepad(struct sender *s)
{
    char address[NI_MAXHOST + 10];
    snprintf(address, sizeof address, strchr(s->options.host, ':') ? "[%s]:%d" : "%s:%d",
             s->options.host, LOCACHY_PERIPH_DEFAULT_PORT);
    char *argv[] = { PERIPH, "attach", s->options.peer, address, "hid", s->options.gamepad, NULL };
    const struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + 7000 };
    sigset_t mask;
    sigemptyset(&mask);
    struct base_child_spec child = {
        .argv = argv, .flags = BASE_CHILD_DEFAULT_NULL, .deadline = &d, .mask = &mask,
        .out = { .buf = s->gamepad_out, .cap = sizeof s->gamepad_out },
        .err = { .buf = s->gamepad_err, .cap = sizeof s->gamepad_err },
    };
    return base_child_start(&s->gamepad, &child);
}

/* The one streamConfig that answers want (after the welcome, for a hello);
 * pictures of its size follow, begun after what they come from has it. */
static int answer(struct sender *s)
{
    const struct wl_head *head = s->wl.fixed ? captured_head(&s->wl) : NULL;
    const struct wl_head_mode *mode = head ? head->current : NULL;
    const int first = s->phase == STARTING;
    uint32_t w, h;
    char resizable[96] = "";
    extdisplay_encode_most(&s->config, &w, &h); /* the largest window that a picture fills pixel for pixel */
    if (s->resizable) snprintf(resizable, sizeof resizable, ",\"displayConfig\":true,\"maxEncodeWide\":%u,\"maxEncodeHigh\":%u", w, h);
    if (first && (queue_json(s, "{\"type\":\"welcome\",\"locachy\":%d,\"extended\":true%s%s,"
                             "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\"%s%s%s%s%s%s]}", EXTDISPLAY_SENDER_VERSION,
                             resizable,
                             s->sound ? ",\"audio\":\"" EXTDISPLAY_SOUND_FORMAT "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_TOUCH ? ",\"" EXTDISPLAY_CAP_TOUCH_NAME "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_CAPS_LOCK ? ",\"" EXTDISPLAY_CAP_CAPS_LOCK_NAME "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_SCREEN_STATE ? ",\"" EXTDISPLAY_CAP_SCREEN_STATE_NAME "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_MOTION ? ",\"" EXTDISPLAY_CAP_MOTION_NAME "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_GAMEPAD ? ",\"" EXTDISPLAY_CAP_GAMEPAD_NAME "\"" : "",
                             pointer_lock_agreed(s) ? ",\"" EXTDISPLAY_CAP_POINTER_LOCK_NAME "\"" : "") < 0 ||
                  queue_caps_lock(s) < 0)) return -1; /* a receiver takes no streamConfig before it knows Caps Lock */
    if (queue_config(s, &s->config) < 0) return -1;
    s->asked = 0;
    s->motion_scale = 1 / stream_scale(s, &s->config);
    if (mode) {
        int width, height;
        monitor_logical_size(mode->width, mode->height, head->scale, head->transform & 3, &width, &height);
        s->motion_scale = (double)width / s->config.width;
    }
    if (first) {
        s->phase = STREAMING;
        s->last_rx = base_monotonic_ms();
        s->next_ping = s->last_rx + PING_MS;
        tell_panel(s, s->locked ? "state locked" : "state shown");
        if (queue_screen_state(s) < 0 || queue_pointer_lock(s) < 0) return -1;
        if (s->options.viewer) fprintf(stderr, TAG ": %s sees this computer: %ux%u at %u a second\n", s->options.viewer,
                                       s->config.width, s->config.height, s->config.fps);
        if (s->options.gamepad && start_gamepad(s) < 0)
            fprintf(stderr, TAG ": warning: cannot start gamepad attach: %s; video continues\n", strerror(errno));
        if (s->sound) open_sound(s);
    }
    show(s);
    return 1;
}

static void close_desktop(struct sender *s)
{
    struct desktop *w = &s->wl;
    if (s->encoding.busy && s->encoding.picture) close_encoder(s);
    if (w->display) {
        stop_capture(w);
        if (w->pointer) zwlr_virtual_pointer_v1_destroy(w->pointer);
        while (w->outputs) {
            struct output *out = w->outputs;
            w->outputs = out->next;
            wl_output_unwatch(&out->watch);
            free(out);
        }
        while (w->heads.first) {
            struct wl_head *h = w->heads.first;
            w->heads.first = h->next;
            while (h->modes) {
                struct wl_head_mode *m = h->modes;
                h->modes = m->next;
                free(m);
            }
            free(h);
        }
        (void)wl_display_flush(w->display);
        wl_display_disconnect(w->display);
    }
    base_close(w->control);
    *w = (struct desktop){ .control = -1 };
    if (s->source == SHOW_DESKTOP) show(s);
}

/* There is no shared display (any more): stopped or gaming. Who views is told
 * why, and their computer asks again by itself. */
static int desktop_gone(struct sender *s, const char *why)
{
    if (!s->options.viewer) return -1;
    char line[24];
    snprintf(line, sizeof line, "state %s", why);
    tell_panel(s, line);
    if (release_input(s, (uint32_t)base_monotonic_ms()) < 0) return -1;
    s->closing = NO_DESKTOP;
    return queue_json(s, "{\"type\":\"unavailable\",\"reason\":\"%s\"}", why);
}

/* The compositor ended or cannot start: a view with a memory screen keeps showing
 * home and direct programs; a session without one ends. */
static int desktop_failed(struct sender *s)
{
    close_desktop(s);
    s->running = 0;
    return is_view(s) && s->screen_ready && !s->no_screen ? 0 : desktop_gone(s, "stopped");
}

/* One step of the Wayland desktop connection, independent of the memory screen. */
static int advance_desktop(struct sender *s)
{
    struct desktop *w = &s->wl;
    int r;
    if (s->phase < STARTING || !s->running || s->options.synthetic) return 0;
    switch (w->stage) {
    case WL_DOWN:
        if (open_desktop(s) < 0) return -1;
        w->stage = WL_OUTPUT;
        return 1;
    case WL_OUTPUT:
        if ((r = find_output(w)) <= 0) return r;
        if (open_input(w) < 0) return -1;
        start_capture(s);
        w->stage = WL_DEVICE;
        return 1;
    case WL_DEVICE:
        if (!w->capture.frame && !w->capture.params && !w->capture.done) return 0;
        w->device = w->capture.device;
        w->stage = WL_READY;
        if (s->current && !w->fixed) return ask_layout(s);
        if (s->phase == STREAMING) show(s);
        return 1;
    case WL_LAYOUT:
        if (w->layout == LAYOUT_ASKED) return 0;
        w->stage = WL_READY;
        if (w->layout == LAYOUT_STALE) w->stale_serial = w->layout_serial; /* the heads' next done has another */
        else if (w->layout == LAYOUT_REFUSED) {
            (void)error("The compositor refused %ux%u at %u a second; the output's picture is scaled",
                        s->config.width, s->config.height, s->config.fps);
            w->fixed = 1;
        } else if (s->asked && s->current) return answer(s);
        if (s->phase == STREAMING) show(s);
        return 1;
    case WL_READY:
        if (s->current && !w->fixed && w->layout != LAYOUT_APPLIED && !w->heads.changed && w->heads.serial != w->stale_serial)
            return ask_layout(s);
        return 0;
    }
    return 0;
}

/* One step towards the picture: 1 when it was taken, 0 when its event is still to come. */
static int advance(struct sender *s)
{
    struct desktop *w = &s->wl;
    int r;
    switch (s->stage) {
    case NO_PICTURE:
        if (s->phase != STARTING) return 0;
        if (s->options.synthetic && s->hold < 0) {
            s->locked = 0;
            s->stage = PICTURE_READY;
        } else {
            if (s->hold < 0 && (s->hold = base_display_hold(is_view(s) ? &s->screen_ready : NULL)) < 0)
                return error("Cannot have the shared display: %s", strerror(errno));
            if (!s->hands_tried) { s->hands_tried = 1; hands_open(&s->hands); }
            s->stage = WAIT_DISPLAY;
        }
        return 1;
    case WAIT_DISPLAY:
        if (is_view(s) && !s->no_screen) {
            if (!s->screen_ready && !s->running) return 0; /* old process 1 requires ready first */
            if (s->screen.memfd < 0) {
                if (negotiate(s) < 0 || offer_screen(s) < 0) return -1;
                s->current = 1;
                return 1;
            }
            if (s->locked < 0) return 0;
            s->stage = PICTURE_READY;
            return 1;
        }
        if (!s->running || s->locked < 0) return 0;
        if (!s->options.synthetic && w->stage < WL_READY) return 0;
        s->stage = PICTURE_READY;
        return 1;
    case PICTURE_READY: {
        if (!s->asked) return 0;
        const int need_desktop = !is_view(s) || s->no_screen || s->front == FRONT_DESKTOP || s->front == FRONT_GAMING;
        if (need_desktop && w->display && !w->fixed && (w->heads.changed || w->heads.serial == w->stale_serial)) return 0;
        if ((r = negotiate(s)) < 0) return -1;
        if (!r && s->encoding.busy && !s->encoding.picture) return 0; /* it reads the memory screen, which may go now */
        if (r && w->display && !w->fixed) stop_capture(w); /* its pictures were of another size */
        if (offer_screen(s) < 0) return -1;
        s->current = 1;
        if (!s->options.synthetic && w->stage == WL_READY && !w->fixed) {
            if (ask_layout(s) < 0) return desktop_failed(s);
            if (need_desktop) return 1;
        }
        return answer(s);
    }
    }
    return 0;
}

/* Process 1's words about what is in front and the lock (base_display_hold). A
 * locked computer shows nothing and takes no input; what was held is let go. */
static int hold_event(struct sender *s)
{
    char line[64];
    int r = read_line(s->hold, line, sizeof line);
    if (r <= 0) return r ? error("Process 1 no longer keeps the shared display running") : 0;
    if (!strcmp(line, "gaming")) { /* one before the view's screen: such a session cannot be shown */
        (void)error("An exclusive gaming session has this computer");
        return desktop_gone(s, line);
    }
    if (!strcmp(line, "stopped")) {
        (void)error("The shared display has ended or cannot start");
        return desktop_failed(s);
    }
    int front = base_text_index(fronts, 0, COUNT(fronts), line);
    if (!strncmp(line, "error ", 6)) {
        /* Or one that knows no such screen: an update has not replaced it yet. */
        (void)error("Process 1 takes no screen for this view (%s): only the shared display is shown", line + 6);
        s->no_screen = 1;
        screen_close(&s->screen);
        front = FRONT_DESKTOP;
    }
    if (front > 0) {
        if (front == (int)s->front) return 0;
        if (release_input(s, (uint32_t)base_monotonic_ms()) < 0) return -1;
        s->front = (enum front)front;
        if (front == FRONT_NONE) discard_unsent_media(s);
        show(s);
        if (s->phase == STREAMING && queue_screen_state(s) < 0) return -1;
        return follow_caps_lock(s);
    }
    int locked = !strcmp(line, "locked");
    if (!strcmp(line, "view-ready")) s->screen_ready = 1;
    if (!strcmp(line, "ready")) s->running = 1;
    if ((!locked && strcmp(line, "unlocked")) || locked == s->locked) return 0;
    s->locked = locked;
    if (s->phase != STREAMING) return 0;
    if (locked) {
        if (release_input(s, (uint32_t)base_monotonic_ms()) < 0) return -1;
        discard_unsent_media(s);
    }
    show(s);
    tell_panel(s, s->locked ? "state locked" : "state shown");
    return queue_screen_state(s);
}

/* The panel asks for its line. Before the first streamConfig that one's line is the answer. */
static void panel_event(struct sender *s)
{
    char line[16];
    int r = read_line(s->panel, line, sizeof line);
    if (r < 0) {
        base_close(s->panel);
        s->panel = -1;
    } else if (r && s->agreed[0] && !strcmp(line, "stats")) tell_stats(s);
}

/* Read what a hello or a displayConfig asks for; fitted() brings it into the limits. */
static int read_picture(struct json_object *j, struct picture *out)
{
    int64_t width, height, fps;
    double scale;
    if (jobj_int_range(j, "pixelsWide", 1, UINT32_MAX, &width) || jobj_int_range(j, "pixelsHigh", 1, UINT32_MAX, &height) ||
        jobj_int_range(j, "displayMaxFrameRate", 1, UINT32_MAX, &fps) || number(j, "scale", SCALE_MIN, 4, &scale)) return -1;
    *out = (struct picture){ (uint32_t)width, (uint32_t)height, (uint32_t)fps, scale };
    return 0;
}

/* Keys that are this computer's own alone: the switch to another console
 * (Ctrl+Alt+F1..F12, XF86Switch_VT_*) and SysRq. */
static int guarded_key(const struct sender *s, uint32_t code, uint32_t sym, uint32_t mods)
{
    const uint32_t both = KEYS_CTRL | KEYS_ALT;
    uint32_t held = 0; /* the keys themselves */
    for (size_t i = 0; i < s->nkeys; i++) {
        const uint32_t key = s->keys[i].injected;
        held |= key == KEY_LEFTCTRL || key == KEY_RIGHTCTRL ? KEYS_CTRL : key == KEY_LEFTALT || key == KEY_RIGHTALT ? KEYS_ALT : 0;
    }
    return code == KEY_SYSRQ || sym == XKB_KEY_Sys_Req || (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) ||
           (((mods & both) == both || (s->mods & both) == both || held == both) &&
            ((code >= KEY_F1 && code <= KEY_F10) || code == KEY_F11 || code == KEY_F12 ||
             (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12)));
}

/* The key that types sym in this computer's layout with the modifiers held now
 * (s->mods); else the one in code's place. */
static uint32_t key_here(struct sender *s, uint32_t code, xkb_keysym_t sym)
{
    if (!s->keysym_state) return code;
    xkb_mod_mask_t mask = 0;
    for (size_t k = 0; k < COUNT(s->mod_masks); k++) if (s->mods & (1u << k)) mask |= s->mod_masks[k];
    /* The receiver's lock bits aren't the host's: only held modifiers travel, and capsLockToggle. */
    xkb_state_update_mask(s->keysym_state, mask, 0, 0, 0, 0, 0);
    if (!sym || xkb_state_key_get_one_sym(s->keysym_state, code + 8) == sym) return code;
    struct xkb_keymap *map = xkb_state_get_keymap(s->keysym_state);
    xkb_keycode_t lo = xkb_keymap_min_keycode(map), hi = xkb_keymap_max_keycode(map);
    for (xkb_keycode_t k = lo < 9 ? 9 : lo; k <= hi && k <= KEY_MAX + 8; k++)
        if (xkb_state_key_get_one_sym(s->keysym_state, k) == sym) return k - 8;
    return code;
}

static int receive(void *data, const unsigned char *payload, size_t len)
{
    struct sender *s = data;
    if (s->closing) return 0;
    if (!len || len > EXTDISPLAY_CONTROL_MAX || *payload != '{' || memchr(payload, 0, len)) return -1;
    struct json_object *j = jobj_parse_strict((const char *)payload, len, 16, 1);
    if (!j) return -1;
    const char *type = jobj_str_strict(j, "type");
    int r = 0;
    s->last_rx = base_monotonic_ms();
    if (!type) r = -1;
    else if (s->net.ssl && (!strcmp(type, "held") || !strcmp(type, "replaced"))) { /* the lobby of a receiver dialled */
        int held = !strcmp(type, "held");
        const char *name = jobj_str_strict(j, held ? "showing" : "by");

        if (!name || !extdisplay_pair_name_valid(name, 0) || json_object_object_length(j) != 2 ||
            held != (s->phase < STARTING)) r = -1;
        if (!r && held) {
            /* TRANSLATORS: Leave the --request option name unchanged. */
            if (*name) fprintf(stderr, _("Receiver is showing %s; waiting (--request to take over)"), name);
            /* TRANSLATORS: Leave the --request option name unchanged. */
            else fputs(_("Receiver is waiting to choose a host (--request to take over)"), stderr);
            fputc('\n', stderr);
            if (s->phase == WAIT_HELLO && s->options.request)
                r = queue_frame(s, EXTDISPLAY_REQUEST_JSON, 0, 0);
            s->phase = HELD;
        } else if (!r) {
            if (*name) fprintf(stderr, _("Receiver switched to %s"), name);
            else fputs(_("Receiver switched to another host"), stderr);
            fputc('\n', stderr);
            s->closing = REPLACED;
        }
    } else if (!strcmp(type, "remember")) {
        /* Held, once: our name when a peers directory was given (we can store
         * the result), else the empty name (we cannot). */
        char quoted[2 * EXTDISPLAY_BROKER_HOST_NAME + 2];
        if (s->phase != HELD || s->remember != REMEMBER_NONE || json_object_object_length(j) != 1) r = -1;
        else {
            if (s->options.peers_given && !s->host_name[0] &&
                !extdisplay_host_name(s->host_name, sizeof s->host_name))
                fputs(TAG ": no printable host name to be remembered by; use --name NAME\n", stderr);
            r = extdisplay_pair_quote(s->host_name, quoted, sizeof quoted) < 0 ? -1 :
                queue_json(s, "{\"type\":\"remember-name\",\"name\":%s}", quoted);
            s->remember = s->host_name[0] ? REMEMBER_NAMED : REMEMBER_DONE;
        }
    } else if (!strcmp(type, "remembered")) {
        /* Stored like a pairing result; this connection stays a session-code one. */
        struct extdisplay_pair_credential c;
        if (s->remember != REMEMBER_NAMED || extdisplay_pair_credential_parse(j, &c) < 0) r = -1;
        else {
            s->remember = REMEMBER_DONE;
            if (store_credential(s, &c) == 0) {
                /* TRANSLATORS: %1$s is the receiver's name, %2$s the peer ID for --peer. */
                fprintf(stderr, _("Remembered by %1$s (peer %2$s)"), c.name, c.peer);
                fputc('\n', stderr);
            }
        }
        OPENSSL_cleanse(&c, sizeof c);
    } else if (!strcmp(type, "frameShown")) {
        /* The receiver is done with one more video frame: presented or dropped. */
        if (json_object_object_length(j) != 1) r = error("Invalid frameShown from the receiver");
        else if (!s->frame_ack) r = error("Receiver sent frameShown without announcing frameAck in its hello");
        else if (!s->unacked) r = error("Receiver acknowledged more video frames than were sent");
        else picture_shown(s);
    } else if (s->phase < STARTING) {
        struct json_object *codecs = jobj_arr(j, "videoCaps");
        const struct json_field flags[] = {
            { "frameAck", JSON_F_BOOL, &s->frame_ack, 0, JSON_F_STRICT },
            { "displayConfig", JSON_F_BOOL, &s->resizable, 0, JSON_F_STRICT },
        };
        if (jobj_decode_fields(j, flags, COUNT(flags)) || jobj_int_range(j, "pv", 3, 3, NULL) ||
            jobj_int_range(j, "locachy", EXTDISPLAY_SENDER_VERSION, EXTDISPLAY_SENDER_VERSION, NULL) ||
            read_picture(j, &s->want) < 0 || !codecs || strcmp(type, "hello") || extdisplay_input_caps(j, &s->caps) < 0)
            r = error("Invalid extended-display hello");
        for (size_t i = 0; !r && i < json_object_array_length(codecs); i++) {
            struct json_object *v = json_object_array_get_idx(codecs, i);
            const char *cname = jobj_str_strict(v, json_object_is_type(v, json_type_object) ? "codec" : NULL);
            if (!cname) r = error("Invalid codec in receiver hello");
            else if (!strcmp(cname, "h264")) s->codecs |= EXTDISPLAY_VCAP_H264;
            else if (!strcmp(cname, "hevc") || !strcmp(cname, "hevc420") || !strcmp(cname, "hevc444"))
                s->codecs |= EXTDISPLAY_VCAP_HEVC;
        }
        s->sound = jobj_arr_has(jobj_arr(j, "audio"), EXTDISPLAY_SOUND_FORMAT);
        s->asked = 1;
        s->phase = STARTING;
    } else if (!strcmp(type, "displayConfig")) {
        struct picture next;
        if (!s->resizable || s->phase != STREAMING) r = error("Receiver sent displayConfig without negotiating it");
        else if (read_picture(j, &next) < 0) r = error("Invalid displayConfig from the receiver");
        else {
            /* No picture of the old size goes out after an answer. A size still being
             * set up is answered here, in its turn, and gets no pictures. */
            if (s->asked) {
                const struct extdisplay_encode_cfg passed_over = fitted(s, s->config.codec);
                r = queue_config(s, &passed_over);
            }
            s->want = next;
            s->asked = 1;
            s->current = 0;
            show(s);
        }
    } else if (!strcmp(type, "capsLockToggle")) {
        if ((s->caps & EXTDISPLAY_INPUT_CAPS_LOCK) && input_active(s)) r = toggle_caps_lock(s);
    } else if (!strcmp(type, EXTDISPLAY_CAP_GAMEPAD_NAME)) {
        if (s->phase == STREAMING && (s->caps & EXTDISPLAY_INPUT_GAMEPAD)) r = gamepad_connect(s, j);
    } else if (!strcmp(type, "closing")) s->closing = PEER_CLOSING;
    else if (!strcmp(type, "kf")) {
        if (s->newest && s->owed == OWE_NONE) s->newest = s->last_rx; /* the last picture again, as the screen is now */
        s->owed = OWE_KEYFRAME;
    } else if (!strcmp(type, "ping") || !strcmp(type, "pong")) {
        int64_t t = 0;
        if (json_object_object_get_ex(j, "t", NULL)) r = jobj_int_range(j, "t", 0, INT64_MAX, &t);
        if (!r && !strcmp(type, "ping")) r = queue_json(s, "{\"type\":\"pong\",\"t\":%" PRId64 "}", t);
    } else if (!strcmp(type, "hello")) r = -1;
    else if (input_active(s)) {
        int i = base_text_index(input_names, 0, COUNT(input_names), type);
        if (i < 0) { json_object_put(j); return 0; }
        uint32_t t = (uint32_t)s->last_rx;
        switch (i) {
        case KEY: {
            int64_t dev, code, state, sym, mods;
            const char *mapping = jobj_str_strict(j, "mapping");
            if (jobj_int_range(j, "device", 1, UINT32_MAX, &dev) || jobj_int_range(j, "code", 1, KEY_MAX, &code) ||
                jobj_int_range(j, "state", 0, 2, &state) || jobj_int_range(j, "keysym", 0, UINT32_MAX, &sym) ||
                jobj_int_range(j, "modifiers", 0, 127, &mods) || jobj_int_range(j, "locks", 0, 3, NULL) ||
                !mapping || strcmp(mapping, "logical")) { r = -1; break; }
            /* Caps Lock itself comes as capsLockToggle where that was agreed on. */
            if (state == 2 || ((s->caps & EXTDISPLAY_INPUT_CAPS_LOCK) && sym == XKB_KEY_Caps_Lock)) break;
            if (state && guarded_key(s, (uint32_t)code, (uint32_t)sym, (uint32_t)mods)) break;
            size_t ki = 0;
            while (ki < s->nkeys && (s->keys[ki].device != (uint32_t)dev || s->keys[ki].code != (uint32_t)code)) ki++;
            if ((!state && ki == s->nkeys) || (state && (ki < s->nkeys || s->nkeys == COUNT(s->keys)))) break;
            s->mods = (uint32_t)mods;
            uint32_t inject = key_here(s, (uint32_t)code, state ? (xkb_keysym_t)sym : 0);
            if (state) {
                s->keys[ki].device = (uint32_t)dev;
                s->keys[ki].code = (uint32_t)code;
                s->keys[ki].injected = inject;
                s->nkeys++;
            } else {
                inject = s->keys[ki].injected;
                s->keys[ki] = s->keys[--s->nkeys];
            }
            r = 1;
            int dup = 0;
            for (size_t k = 0; k < s->nkeys; k++)
                if ((!state || k != ki) && s->keys[k].injected == inject) { dup = 1; break; }
            if (!dup) press_key(s, inject, (int)state);
            break;
        }
        case TOUCH: {
            if (!(s->caps & EXTDISPLAY_INPUT_TOUCH)) break;
            const char *phase = jobj_str_strict(j, "phase");
            struct json_object *points = jobj_arr(j, "points");
            size_t count = points ? json_object_array_length(points) : 0;
            if (!phase || strcmp(phase, "frame") || !count || count > EXTDISPLAY_TOUCH_POINTS_MAX) { r = -1; break; }
            struct { int id, state; uint32_t x, y; } p[EXTDISPLAY_TOUCH_POINTS_MAX];
            static const char *const states[] = { "down", "move", "up", "cancel" };
            for (size_t pi = 0; pi < count; pi++) {
                struct json_object *pt = json_object_array_get_idx(points, pi);
                const char *state = jobj_str_strict(pt, "state");
                int64_t id;
                if (!state || jobj_int_range(pt, "id", 0, EXTDISPLAY_TOUCH_POINTS_MAX - 1, &id) || position(pt, &p[pi].x, &p[pi].y)) { r = -1; break; }
                int k = base_text_index(states, 0, COUNT(states), state);
                if (k < 0) { r = -1; break; }
                p[pi].id = (int)id;
                p[pi].state = k;
            }
            if (r < 0) break;
            for (size_t pi = 0; pi < count; pi++) {
                int down = p[pi].state == EXTDISPLAY_TOUCH_DOWN;
                if (down ? s->touch >= 0 : s->touch != p[pi].id) continue;
                if (p[pi].state != EXTDISPLAY_TOUCH_CANCEL) move_to(s, t, p[pi].x, p[pi].y);
                int touch = down ? p[pi].id : p[pi].state == EXTDISPLAY_TOUCH_MOVE ? s->touch : -1;
                apply_buttons(s, t, s->buttons, touch);
                input_frame(s);
            }
            r = 1;
            break;
        }
        case CANCEL: {
            const char *scope = jobj_str_strict(j, "scope");
            if (!scope || strcmp(scope, "all")) r = -1;
            else r = release_input(s, t) < 0 ? -1 : 1;
            break;
        }
        case GAMEPAD_STATE:
            if (s->caps & EXTDISPLAY_INPUT_GAMEPAD) r = gamepad_update(s, j);
            break;
        case MOTION: case SCROLL: {
            double dx, dy;
            if (i == MOTION && !(s->caps & EXTDISPLAY_INPUT_MOTION)) break;
            if (number(j, "dx", -100000, 100000, &dx) || number(j, "dy", -100000, 100000, &dy)) { r = -1; break; }
            if (i == MOTION) move_by(s, t, dx, dy);
            else {
                int64_t phase, source;
                if (jobj_int_range(j, "phase", EXTDISPLAY_PHASE_NONE, EXTDISPLAY_PHASE_CANCEL, &phase) ||
                    jobj_int_range(j, "source", EXTDISPLAY_SOURCE_NONE, EXTDISPLAY_SOURCE_TOUCH, &source)) { r = -1; break; }
                if (s->touch < 0) {
                    /* A local pointer can move the shared seat between remote events. */
                    if (!s->relative) move_to(s, t, s->positioned ? s->pointer_x : POINTER_EXTENT / 2,
                                                    s->positioned ? s->pointer_y : POINTER_EXTENT / 2);
                    if (phase == EXTDISPLAY_PHASE_END || phase == EXTDISPLAY_PHASE_CANCEL) scroll_stop(s, t);
                    else if (dx || dy) scroll_by(s, t, source == EXTDISPLAY_SOURCE_WHEEL ? WL_POINTER_AXIS_SOURCE_WHEEL :
                        source == EXTDISPLAY_SOURCE_FINGER || source == EXTDISPLAY_SOURCE_TOUCH ? WL_POINTER_AXIS_SOURCE_FINGER :
                        WL_POINTER_AXIS_SOURCE_CONTINUOUS, dx, dy);
                }
            }
            goto pointer_frame;
        }
        case POINTER: case BUTTON: {
            uint32_t x, y;
            int64_t button = 0, state = 0;
            if (position(j, &x, &y) || (i == BUTTON && (jobj_int_range(j, "button", BTN_LEFT, BTN_TASK, &button) ||
                                                        jobj_int_range(j, "state", 0, 1, &state)))) { r = -1; break; }
            if (s->touch < 0 && (i == POINTER || !s->relative)) move_to(s, t, x, y);
            if (i == BUTTON) {
                unsigned bit = 1u << (button - BTN_LEFT);
                apply_buttons(s, t, state ? s->buttons | bit : s->buttons & ~bit, s->touch);
            }
        }
        pointer_frame:
            input_frame(s);
            r = 1;
            break;
        }
        if (r > 0 && s->options.synthetic) s->inputs[i]++;
    }
    json_object_put(j);
    return r < 0 ? -1 : 0;
}

static void gamepad_step(struct sender *s, struct pollfd *fds, size_t n)
{
    if (s->gamepad.phase == BC_DONE) return;
    int r = base_child_step(&s->gamepad, fds, n);
    if (!r) return;
    s->gamepad_out[strcspn(s->gamepad_out, "\r\n")] = '\0';
    long long slot;
    if (r < 0 || !WIFEXITED(s->gamepad.status) || WEXITSTATUS(s->gamepad.status) ||
        (slot = base_parse_uint(s->gamepad_out, 1, UINT16_MAX, 0)) < 0) {
        const char *reason = *s->gamepad_err ? s->gamepad_err : r < 0 ? strerror(errno) : "no attachment slot received";
        fprintf(stderr, TAG ": warning: cannot attach gamepad (is periphd running?): %s; video continues\n", reason);
    } else s->gamepad_slot = (unsigned)slot;
    base_child_close(&s->gamepad);
}

static int read_stream(struct sender *s)
{
    unsigned char buffer[16384];
    for (int i = 0; i < 16 && !s->closing; i++) {
        ssize_t n = base_tls_io_rw(&s->net, buffer, sizeof buffer, 0);
        if (n == BASE_IO_EOF) {
            s->closing = STREAM_EOF;
            /* A local viewer that closes needs no more pictures; a receiver on the network ends what it asked for. */
            return (s->net.ssl && s->tx.head) || s->phase == WAIT_HELLO || extdisplay_parser_eof(&s->parser) < 0 ?
                error("Receiver closed an incomplete session") : 0;
        }
        if (n <= 0) return n < 0 ? tls_error("receive extended-display frame") : 0;
        if (extdisplay_parser_feed(&s->parser, buffer, (size_t)n, receive, s) < 0)
            return error("Malformed or unserviceable receiver frame");
    }
    return 0;
}

/* wake, or the millisecond in which the time when (seconds) comes if that is earlier. */
static int64_t wake_by(int64_t wake, int64_t now, double when)
{
    double left = when - base_monotonic();
    int64_t at = left <= 0 ? now : now + 1 + (int64_t)(left * 1000);
    return at < wake ? at : wake;
}

static int session_loop(struct sender *s)
{
    struct desktop *w = &s->wl;
    int64_t hello_until = base_monotonic_ms() + HELLO_MS;
    open_keymap(s);
    while (!s->closing && !s->stop) {
        int r, wd;
        /* Process 1 may report the display's end after Wayland does. */
        if ((w->display && wl_display_dispatch_pending(w->display) < 0 && error("Host Wayland connection failed")) ||
            ((w->failed || (w->capturing && !w->capture.session)) && error("Host output capture or output was lost")) ||
            (wd = advance_desktop(s)) < 0) {
            if (desktop_failed(s) < 0) return -1;
            if (s->closing) break;
            continue;
        }
        if (wd > 0) continue;
        if ((r = advance(s)) < 0) return -1;
        if (r > 0) continue;
        if (send_newest(s) < 0) return -1;
        enum { SIGNAL, STREAM, WAYLAND, HOLD, CONTROL, PANEL, ENCODER, SCREEN, SOUND, SOUND_SERVICE, KEYBOARD,
               GAMEPADS, CHILD = GAMEPADS + EXTDISPLAY_GAMEPADS_MAX };
        struct pollfd fds[CHILD + BASE_CHILD_POLL_MAX] = {
            [SIGNAL] = { s->sig, POLLIN, 0 }, [STREAM] = { s->net.fd, 0, 0 }, [WAYLAND] = { -1, 0, 0 },
            [HOLD] = { s->hold, POLLIN, 0 }, [CONTROL] = { w->control, POLLIN, 0 }, [PANEL] = { s->panel, POLLIN, 0 },
            [ENCODER] = { s->encoder ? extdisplay_encode_fd(s->encoder) : -1, POLLIN, 0 },
            [SCREEN] = { s->source == SHOW_SCREEN ? s->screen.event : -1, POLLIN, 0 },
            [SOUND] = { s->audio ? extdisplay_audio_fd(s->audio) : -1, POLLIN, 0 },
            [SOUND_SERVICE] = { s->audio ? -1 : s->sound_watch, POLLIN, 0 },
            [KEYBOARD] = { s->hands.link[KEYBOARD_HAND].fd, POLLIN, 0 },
        };
        for (unsigned i = 0; i < COUNT(s->gamepads); i++) {
            const struct viewer_gamepad *p = &s->gamepads[i];
            fds[GAMEPADS + i] = (struct pollfd){ p->rumble ? p->link.fd : -1, POLLIN, 0 };
        }
        int64_t now = base_monotonic_ms(), wake = hello_until;
        int timed = 0;
        if (s->phase == WAIT_HELLO) {
            if (now >= hello_until) return error("Timed out waiting for receiver hello or lobby status");
        } else if (s->phase == STREAMING) {
            int at_limit = s->options.frames && s->frames == s->options.frames;
            if (at_limit && !s->tx.head) { s->closing = FRAME_LIMIT; break; }
            wake = s->last_rx + IDLE_MS;
            if (now >= wake) return error("No traffic from the receiver for 8 seconds");
            if (now >= s->next_ping) {
                if (queue_json(s, "{\"type\":\"ping\",\"t\":%" PRId64 "}", now) < 0) return -1;
                s->next_ping = now + PING_MS;
            }
            if (s->next_ping < wake) wake = s->next_ping;
            if (picture_waits(s)) wake = wake_by(wake, now, s->next_frame);
            /* --synthetic: a new picture at the stream's rate, whether or not one may go now. */
            timed = s->source == SHOW_TEST && !at_limit;
            if (timed) wake = wake_by(wake, now, s->next_picture);
        }
        /* Held, or waiting for the picture: for as long as it takes. */
        int timeout = s->phase == HELD || s->phase == STARTING ? -1 : wake > now ? (int)(wake - now) : 0;
        int retry_write = s->tx.head && s->net.write_wait == POLLIN;
        int pending;
        const short wanted = fds[STREAM].events = base_tls_io_poll(&s->net, 1, s->tx.head != NULL, &pending);
        if (pending) timeout = 0;
        size_t nchild = 0;
        if (s->gamepad.phase != BC_DONE) {
            int child_timeout;
            nchild = base_child_pollfds(&s->gamepad, fds + CHILD, &child_timeout);
            if (child_timeout >= 0 && child_timeout < timeout) timeout = child_timeout;
        }
        if (w->display) {
            int prep = wl_poll_prepare(w->display, &fds[WAYLAND]);
            if (prep > 0) continue;
            if (prep < 0) {
                (void)error("Cannot prepare host Wayland events");
                if (desktop_failed(s) < 0) return -1;
                if (s->closing) break;
                continue;
            }
        }
        int n = wait_fds(s, fds, CHILD + nchild, timeout);
        int wl_result = w->display ? wl_poll_finish(w->display, fds[WAYLAND].revents, n) : 0;
        if (s->stop) break;
        if (n < 0) return error("Polling extended-display session failed");
        gamepad_step(s, fds + CHILD, nchild);
        /* The lock, and what is in front, first: no input that comes with them goes where it no longer belongs. */
        if (fds[HOLD].revents) {
            struct pollfd hold = { .fd = s->hold, .events = POLLIN };
            do {
                if (hold_event(s) < 0) return -1;
            } while (!s->closing && poll(&hold, 1, 0) > 0);
        }
        if (!s->closing && ((wl_result < 0 && error("Cannot read host Wayland events")) ||
                            (fds[CONTROL].revents && control_event(s) < 0)) && desktop_failed(s) < 0) return -1;
        if (!s->closing && s->phase == STREAMING && queue_pointer_lock(s) < 0) return -1;
        if (s->closing) break;
        if (fds[PANEL].revents) panel_event(s);
        if (fds[KEYBOARD].revents && s->hands.link[KEYBOARD_HAND].fd >= 0 && keyboard_event(s) < 0) return -1;
        for (unsigned i = 0; i < COUNT(s->gamepads); i++)
            if (fds[GAMEPADS + i].revents && s->gamepads[i].link.fd >= 0 && viewer_gamepad_event(s, i) < 0) return -1;
        if (fds[SOUND].revents && sound_event(s) < 0) return -1;
        if (fds[SOUND_SERVICE].revents && base_inotify_name_changed(s->sound_watch, "pipewire-0")) open_sound(s);
        if (fds[SCREEN].revents && s->source == SHOW_SCREEN && screen_drawn(&s->screen)) offer(s, base_monotonic_ms());
        if (fds[ENCODER].revents && encoded(s) < 0) return -1;
        /* Read first on ordinary readiness so kf/input precede the next frame. */
        short ready = fds[STREAM].revents;
        if (ready & POLLNVAL) return error("Extended-display socket was lost");
        if (retry_write && (ready & (POLLIN | POLLHUP | POLLERR)) && write_stream(s) < 0) return -1;
        short read_events = s->net.read_wait ? s->net.read_wait : POLLIN;
        if (s->net.write_wait != POLLIN &&
            (pending || (ready & (read_events | POLLHUP | POLLERR))) && read_stream(s) < 0) return -1;
        if (s->closing) break;
        /* What has come up only now is tried at once. */
        if (s->tx.head && s->net.write_wait != POLLIN && s->net.read_wait != POLLOUT &&
            ((ready & POLLOUT) || !(wanted & POLLOUT)) && write_stream(s) < 0) return -1;
        if (timed && s->source == SHOW_TEST && base_monotonic() >= s->next_picture) {
            s->next_picture = turn_after(s->next_picture, 1.0 / s->config.fps);
            s->pictures++;
            offer(s, base_monotonic_ms());
        }
    }
    if (s->closing == REPLACED) return 0;
    if (s->phase != STREAMING && !s->stop && s->closing != NO_DESKTOP)
        return error("Receiver closed before the video stream started");
    if (s->closing != STREAM_EOF && (s->phase >= STARTING || s->closing == NO_DESKTOP)) {
        if (release_input(s, (uint32_t)base_monotonic_ms()) < 0) return -1;
        const char *end = s->stop ? "{\"type\":\"release\"}" : "{\"type\":\"closing\"}";
        struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + 350 };
        if (s->closing != NO_DESKTOP && queue_frame(s, end, 0, CONTROL_FRAME) < 0) return -1;
        /* Preserve any in-flight write; a latched stop must not prevent the final write. */
        while (s->tx.head) {
            if (write_stream(s) < 0) return s->closing == PEER_CLOSING ? 0 : -1;
            if (!s->tx.head) break;
            struct pollfd p = { s->net.fd, s->net.write_wait, 0 };
            int left = base_deadline_left_ms(&d);
            if (left <= 0 || poll(&p, 1, left) <= 0)
                return s->closing == PEER_CLOSING ? 0 : error("Cannot flush %s frame", s->stop ? "release" : "closing");
        }
    }
    if (s->net.ssl) (void)SSL_shutdown(s->net.ssl);
    return s->closing == NO_DESKTOP ? -1 : 0;
}

/* Pairing frames (extdisplay-pair.h): a u32 big-endian length, then JSON. */
static int pair_write(struct sender *s, const char *json, const struct base_deadline *deadline)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX + 1];
    ssize_t n = extdisplay_pair_frame(frame, sizeof frame, "%s", json), sent = 0;
    if (n < 0) return error("Cannot encode a pairing frame");
    while (sent < n) {
        ssize_t w = send(s->net.fd, frame + sent, (size_t)(n - sent), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w > 0) sent += w;
        else if (w < 0 && errno != EAGAIN && errno != EINTR) break;
        else if (wait_socket(s, s->net.fd, POLLOUT, deadline) < 0) break;
    }
    if (sent == n) return 0;
    return s->stop ? -1 : error("cannot send to the receiver: %s", strerror(errno));
}

/* Read the next typed frame; report and consume refusals here. */
static struct json_object *pair_read(struct sender *s, const struct base_deadline *deadline)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX];
    struct base_be_framer f = {0};
    int done = 0;
    while (!done) {
        ssize_t n = base_tls_io_rw(&s->net, frame + f.used, base_be_frame_want(&f), 0);
        if (n > 0) done = base_be_frame_take(&f, frame, (size_t)n, 1, EXTDISPLAY_PAIR_FRAME_MAX);
        else if ((n == BASE_IO_EOF || n == BASE_IO_LOST) && !f.used) {
            error("The pairing window on the receiver closed");
            return NULL;
        } else if (n != BASE_IO_AGAIN) break;
        else if (wait_socket(s, s->net.fd, POLLIN, deadline) < 0) {
            if (!s->stop) error("%s", errno == ETIMEDOUT ? "The receiver did not answer the pairing in time" : strerror(errno));
            return NULL;
        }
    }
    struct json_object *o = done > 0 ? extdisplay_pair_parse(frame + sizeof(uint32_t), f.size - sizeof(uint32_t), NULL, 0) : NULL;
    if (!o) error("The receiver sent an invalid pairing frame");
    else if (!strcmp(jobj_str_strict(o, "type"), "pair-refused")) {
        const char *reason = json_object_object_length(o) == 2 ? jobj_str_strict(o, "reason") : NULL;
        error("%s", reason && !strcmp(reason, "closed") ? "The pairing window on the receiver closed" :
              reason && !strcmp(reason, "stale") ? "The receiver's pairing offer changed; use its current nonce" :
              reason && !strcmp(reason, "busy") ? "Another host is pairing; try again" :
              "The receiver refused the pairing for an unknown reason");
        json_object_put(o);
        return NULL;
    }
    return o;
}

/* The pairing offer's nonce (n) from the receiver's own DNS-SD record with
 * pair=1: the instance on the dialed link-local address's interface whose
 * address and port are the dialed ones (a receiver's wired and wireless
 * interfaces publish distinct instances, so the dialed address picks one).
 * Only pv, pair and n are read; the tags and w=1 are not needed to pair.
 * Avahi-core in this process, IPv6 on that interface only, like the
 * receiver's advertiser; no system daemon. */
struct offer_lookup {
    AvahiServer *server;
    AvahiIfIndex ifindex;
    struct in6_addr address;
    uint16_t port;
    unsigned char *nonce;
    int found, failed;
};

static void avahi_quiet(AvahiLogLevel level, const char *text) { (void)level; (void)text; }

static int txt_is(AvahiStringList *item, const char *text)
{
    return item && avahi_string_list_get_size(item) == strlen(text) &&
           !memcmp(avahi_string_list_get_text(item), text, strlen(text));
}

static void offer_resolved(AvahiSServiceResolver *r, AvahiIfIndex interface, AvahiProtocol protocol,
                           AvahiResolverEvent event, const char *name, const char *type, const char *domain,
                           const char *host, const AvahiAddress *address, uint16_t port, AvahiStringList *txt,
                           AvahiLookupResultFlags flags, void *userdata)
{
    struct offer_lookup *l = userdata;
    AvahiStringList *n = avahi_string_list_find(txt, "n");
    char hex[2 * EXTDISPLAY_BROKER_NONCE_BYTES + 1];
    (void)name; (void)type; (void)domain; (void)host; (void)flags;
    if (event == AVAHI_RESOLVER_FOUND && !l->found && interface == l->ifindex && protocol == AVAHI_PROTO_INET6 &&
        address && address->proto == AVAHI_PROTO_INET6 && port == l->port &&
        !memcmp(&address->data.ipv6, &l->address, sizeof l->address) &&
        txt_is(avahi_string_list_find(txt, "pv"), EXTDISPLAY_DISCOVERY_VERSION) &&
        txt_is(avahi_string_list_find(txt, "pair"), EXTDISPLAY_PAIR_TXT) &&
        n && avahi_string_list_get_size(n) == 2 + sizeof hex - 1) {
        memcpy(hex, avahi_string_list_get_text(n) + 2, sizeof hex - 1);
        hex[sizeof hex - 1] = '\0';
        l->found = base_hex_decode_lower(hex, l->nonce, EXTDISPLAY_BROKER_NONCE_BYTES) == 0;
    }
    avahi_s_service_resolver_free(r);
}

static void offer_browsed(AvahiSServiceBrowser *b, AvahiIfIndex interface, AvahiProtocol protocol,
                          AvahiBrowserEvent event, const char *name, const char *type, const char *domain,
                          AvahiLookupResultFlags flags, void *userdata)
{
    struct offer_lookup *l = userdata;
    (void)b; (void)flags;
    if (event == AVAHI_BROWSER_NEW &&
        !avahi_s_service_resolver_new(l->server, interface, protocol, name, type, domain, AVAHI_PROTO_INET6,
                                      AVAHI_LOOKUP_USE_MULTICAST, offer_resolved, l)) l->failed = 1;
    else if (event == AVAHI_BROWSER_FAILURE) l->failed = 1;
}

static void offer_server(AvahiServer *server, AvahiServerState state, void *userdata)
{
    (void)server;
    if (state == AVAHI_SERVER_FAILURE) ((struct offer_lookup *)userdata)->failed = 1;
}

static int pair_offer(struct sender *s, unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES])
{
    struct addrinfo hints = { .ai_family = AF_INET6, .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV };
    struct addrinfo *list = NULL;
    struct offer_lookup l = { .nonce = nonce };
    char ifname[IF_NAMESIZE];
    int code = 0;
    const struct sockaddr_in6 *to = getaddrinfo(s->options.host, s->options.port, &hints, &list) ? NULL :
                                    (const struct sockaddr_in6 *)list->ai_addr;
    if (to && IN6_IS_ADDR_LINKLOCAL(&to->sin6_addr) && to->sin6_scope_id && if_indextoname(to->sin6_scope_id, ifname)) {
        l.ifindex = (AvahiIfIndex)to->sin6_scope_id;
        l.address = to->sin6_addr;
        l.port = ntohs(to->sin6_port);
    }
    if (list) freeaddrinfo(list);
    if (!l.ifindex) return error("Pairing needs the receiver's link-local address and interface (fe80::...%%IF), or --pair-nonce");
    avahi_set_log_function(avahi_quiet);
    AvahiSimplePoll *loop = avahi_simple_poll_new();
    AvahiServerConfig config;
    avahi_server_config_init(&config);
    config.use_ipv4 = 0;
    config.use_ipv6 = 1;
    config.disable_publishing = 1;
    config.enable_reflector = config.enable_wide_area = 0;
    config.allow_interfaces = avahi_string_list_new(ifname, NULL);
    l.server = loop && config.allow_interfaces ? avahi_server_new(avahi_simple_poll_get(loop), &config, offer_server, &l, &code) : NULL;
    avahi_server_config_free(&config);
    AvahiSServiceBrowser *b = l.server ? avahi_s_service_browser_new(l.server, l.ifindex, AVAHI_PROTO_INET6,
        EXTDISPLAY_DISCOVERY_SERVICE, "local", AVAHI_LOOKUP_USE_MULTICAST, offer_browsed, &l) : NULL;
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + HELLO_MS };
    while (b && !l.found && !l.failed && !s->stop && base_deadline_left_ms(&deadline) > 0) {
        struct pollfd stop = { s->sig, POLLIN, 0 };
        if (avahi_simple_poll_iterate(loop, 100) < 0) l.failed = 1;
        if (poll(&stop, 1, 0) > 0 && base_signalfd_drain(s->sig, NULL, NULL) == 0) s->stop = 1;
    }
    if (b) avahi_s_service_browser_free(b);
    if (l.server) avahi_server_free(l.server);
    if (loop) avahi_simple_poll_free(loop);
    if (l.found || s->stop) return l.found ? 0 : -1;
    return error("cannot find the receiver's pairing offer on %s: %s", ifname,
                 !b ? (code ? avahi_strerror(code) : "DNS-SD lookup could not start") : l.failed ? "DNS-SD lookup failed" :
                 "no offer with pair=1 from that address; open pairing on the receiver");
}

/* The exchange with the receiver, and the credential stored. A wrong code
 * shows in confirmV: close without sending pair-confirm. */
static int pair_exchange(struct sender *s, struct extdisplay_pair_session *pair,
                         const unsigned char share[EXTDISPLAY_PAIR_SHARE_BYTES])
{
    char text[EXTDISPLAY_PAIR_FRAME_MAX + 1], quoted[2 * EXTDISPLAY_BROKER_HOST_NAME + 2], nonce[2 * sizeof pair->nonce + 1];
    char a[2 * EXTDISPLAY_PAIR_SHARE_BYTES + 1], b[2 * (EXTDISPLAY_PAIR_BOX_MAX + EXTDISPLAY_PAIR_TAG_BYTES) + 1];
    unsigned char reply[EXTDISPLAY_PAIR_SHARE_BYTES + EXTDISPLAY_PAIR_CONFIRM_BYTES], confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES];
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + HELLO_MS };
    if (connect_tcp(s, &deadline) < 0) return -1;
    base_hex_encode(pair->nonce, sizeof pair->nonce, nonce);
    base_hex_encode(share, EXTDISPLAY_PAIR_SHARE_BYTES, a);
    snprintf(text, sizeof text, "{\"type\":\"pair\",\"n\":\"%s\",\"share\":\"%s\"}", nonce, a);
    struct json_object *o = pair_write(s, text, &deadline) == 0 ? pair_read(s, &deadline) : NULL;
    if (!o) return -1;
    int r = !strcmp(jobj_str_strict(o, "type"), "pair-verify") && json_object_object_length(o) == 3 &&
            extdisplay_pair_hex(o, "share", reply, EXTDISPLAY_PAIR_SHARE_BYTES) == 0 &&
            extdisplay_pair_hex(o, "confirm", reply + EXTDISPLAY_PAIR_SHARE_BYTES, EXTDISPLAY_PAIR_CONFIRM_BYTES) == 0
            ? extdisplay_pair_finish(pair, reply, confirm) : -1;
    json_object_put(o);
    if (r > 0) return error("The code did not match");
    if (r < 0) return error("The receiver's pairing reply is invalid");
    snprintf(text, sizeof text, "{\"name\":%s}",
             extdisplay_pair_quote(s->host_name, quoted, sizeof quoted) == 0 ? quoted : "\"\"");
    base_hex_encode(confirm, sizeof confirm, a);
    if (extdisplay_pair_box(pair, 1, "pair-confirm", text, b, sizeof b) < 0) return error("Cannot seal the pairing name");
    if (snprintf(text, sizeof text, "{\"type\":\"pair-confirm\",\"confirm\":\"%s\",\"box\":\"%s\"}", a, b) >= (int)sizeof text)
        return error("Cannot encode a pairing frame");
    if (pair_write(s, text, &deadline) < 0) return -1;
    /* The receiver's person decides within its window. */
    fputs(_("Waiting for the receiver to accept the pairing"), stderr);
    fputc('\n', stderr);
    deadline.at_ms = base_monotonic_ms() + (EXTDISPLAY_PAIR_SECONDS + 10) * 1000LL;
    if (!(o = pair_read(s, &deadline))) return -1;
    char plain[EXTDISPLAY_PAIR_BOX_MAX + 1];
    int len = !strcmp(jobj_str_strict(o, "type"), "pair-done") && json_object_object_length(o) == 2
              ? extdisplay_pair_box(pair, 0, "pair-done", jobj_str_strict(o, "box"), plain, sizeof plain) : -1;
    json_object_put(o);
    struct json_object *box = len > 0 ? jobj_parse_strict(plain, (size_t)len, 2, 1) : NULL;
    const char *result = jobj_str_strict(box, "result");
    struct extdisplay_pair_credential c = { 0 };
    OPENSSL_cleanse(plain, sizeof plain);
    if (result && !strcmp(result, "declined") && json_object_object_length(box) == 1)
        r = error("The receiver refused the pairing");
    else if (!result || strcmp(result, "paired") || extdisplay_pair_credential_parse(box, &c) < 0)
        r = error("The receiver's pairing result is invalid");
    else if ((r = store_credential(s, &c)) == 0) {
        /* TRANSLATORS: %1$s is the receiver's name, %2$s the peer ID for --peer. */
        printf(_("Paired with %1$s (peer %2$s)"), c.name, c.peer);
        putchar('\n');
    }
    json_object_put(box);
    OPENSSL_cleanse(&c, sizeof c);
    return r;
}

/* --pair-code -: SPAKE2+ as the prover (extdisplay-pair.h), then the
 * credential stored where --peer reads it. The secret is derived (Argon2id)
 * before connecting. */
static int pair_with(struct sender *s)
{
    char line[64] = "", code[EXTDISPLAY_PAIR_DIGITS + 1];
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES], secret[EXTDISPLAY_PAIR_SECRET_MAX], share[EXTDISPLAY_PAIR_SHARE_BYTES];
    struct extdisplay_pair_session pair = { 0 };
    const char *why = extdisplay_pair_init();
    if (why) return error("%s", why);
    if (s->options.peers[0] != '/') return error("--peers-dir must be an absolute path");
    if (!s->host_name[0] && !extdisplay_host_name(s->host_name, sizeof s->host_name))
        return error("No printable host name to pair as; use --name NAME");
    if (!s->options.nonce) {
        if (pair_offer(s, nonce) < 0) return -1;
    } else if (base_hex_decode_lower(s->options.nonce, nonce, sizeof nonce) < 0)
        return error("--pair-nonce needs the 32 lowercase hexadecimal digits of the receiver's n");
    int bad = !fgets(line, sizeof line, stdin);
    line[strcspn(line, "\r\n")] = '\0';
    bad = bad || extdisplay_pair_code_parse(line, code) < 0;
    OPENSSL_cleanse(line, sizeof line);
    if (bad) return error("The pairing code must be 8 digits on standard input");
    int n = extdisplay_pair_secret(code, nonce, secret, sizeof secret);
    OPENSSL_cleanse(code, sizeof code);
    int rc = n > 0 && extdisplay_pair_start(&pair, 1, secret, (size_t)n, nonce, NULL, share) == 0 ? 0 :
             error("Botan could not derive the pairing secret");
    OPENSSL_cleanse(secret, sizeof secret);
    if (!rc) rc = pair_exchange(s, &pair, share);
    extdisplay_pair_end(&pair);
    return rc;
}

/* The PSK of --peer's record or of --code. */
static int load_credentials(struct sender *s)
{
    const struct options *o = &s->options;
    if (!o->peer) {
        size_t len = strlen(o->code);
        int r = extdisplay_broker_code_decode(o->code, len, s->credentials.psk);
        OPENSSL_cleanse(o->code, len);
        return r < 0 ? error("Pairing code must be a 26-symbol Base32 PSK") : 0;
    }
    /* Only an absent record permits the other layout, not a broken/denied record. */
    int rc = base_peer_lookup_store(o->peers, o->peer, BASE_PEER_PSK, 0, NULL,
                                    s->credentials.psk, sizeof s->credentials.psk, NULL);
    return rc == 0 ? 0 : error("cannot read credential for peer %s under %s: %s", o->peer, o->peers, strerror(errno));
}

int main(int argc, char **argv)
{
    struct sender s = { .net.fd = -1, .sig = -1, .hold = -1, .panel = -1, .locked = -1, .screen_state = -1, .touch = -1,
                        .motion_scale = 1, .delay_ms = -1, .wl.control = -1, .gamepad.phase = BC_DONE, .front = FRONT_DESKTOP,
                        .sound_watch = -1, .screen = { .memfd = -1, .event = -1 }, .pace.window = EXTDISPLAY_FRAME_WINDOW };
    for (int i = 0; i < HANDS; i++) s.hands.link[i].fd = -1;
    for (unsigned i = 0; i < COUNT(s.gamepads); i++) {
        s.gamepads[i].link.fd = -1;
        s.gamepads[i].active_effect = -1;
    }
    static const struct option opts[] = {
        { "peer", required_argument, NULL, 'p' }, { "code", required_argument, NULL, 'c' },
        { "output", required_argument, NULL, 'o' }, { "codec", required_argument, NULL, 'v' },
        { "sw", no_argument, NULL, 'w' }, { "gamepad", required_argument, NULL, 'g' },
        { "peers-dir", required_argument, NULL, 'd' }, { "request", no_argument, NULL, 'r' },
        { "synthetic-frames", required_argument, NULL, 'n' }, { "synthetic-rate", required_argument, NULL, 'R' },
        { "pair-code", required_argument, NULL, 'P' }, { "pair-nonce", required_argument, NULL, 'N' },
        { "name", required_argument, NULL, 'm' },
        { "stream", required_argument, NULL, 'S' }, { "viewer", required_argument, NULL, 'V' },
        { "control", required_argument, NULL, 'C' }, { "hold", required_argument, NULL, 'H' },
        { "synthetic", no_argument, NULL, 's' }, { "help", no_argument, NULL, 'h' }, { NULL, 0, NULL, 0 }
    };
    struct options *o = &s.options;
    o->peers = "/etc/locachy/peers";
    int opt, r = 0;
    long long fd, number_arg;
    while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (opt) {
        case 'p': o->peer = optarg; break;
        case 'c': o->code = optarg; break;
        case 'o': o->output = optarg; break;
        case 'v':
            if (!strcmp(optarg, "auto")) o->codec = EXTDISPLAY_CODEC_NONE;
            else if (!strcmp(optarg, "h264")) o->codec = EXTDISPLAY_CODEC_H264;
            else if (!strcmp(optarg, "hevc")) o->codec = EXTDISPLAY_CODEC_HEVC;
            else r = -1;
            break;
        case 'w': o->sw = 1; break;
        case 'g': o->gamepad = optarg; break;
        case 'd': o->peers = optarg; o->peers_given = 1; break;
        case 'r': o->request = 1; break;
        case 'P': o->pair = optarg; break;
        case 'N': o->nonce = optarg; break;
        case 'm': o->name = optarg; break;
        case 'V': o->viewer = optarg; break;
        /* Descriptors: the viewer's stream, the panel, and (tests) a display hold in place of process 1's. */
        case 'S': case 'C': case 'H':
            if ((fd = base_parse_uint(optarg, 3, INT_MAX, 0)) < 0 ||
                !base_socket_is((int)fd, AF_UNIX, opt == 'S' ? SOCK_STREAM : SOCK_SEQPACKET)) r = -1;
            else {
                (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC);
                *(opt == 'S' ? &s.net.fd : opt == 'C' ? &s.panel : &s.hold) = (int)fd;
            }
            break;
        case 'n': case 'R':
            number_arg = base_parse_uint(optarg, 0, UINT_MAX, 0);
            if (number_arg < 0) r = -1;
            else { *(opt == 'n' ? &o->frames : &o->rate) = (unsigned)number_arg; o->synthetic = 1; }
            break;
        case 's': o->synthetic = 1; break;
        case 'h': r = 1; break;
        default: r = -1; break;
        }
        if (r) break;
    }
    const int streaming = s.net.fd >= 0;
    if (!r && streaming) {
        /* The connection is made and authenticated already. */
        if (argc != optind || o->peer || o->code || o->pair || o->nonce || o->name || o->gamepad || o->request || o->peers_given ||
            !o->viewer || !extdisplay_pair_name_valid(o->viewer, 1) || (o->output && (!*o->output || o->synthetic))) r = -1;
    } else if (!r) {
        /* Pairing only pairs: the code comes from standard input, never argv. */
        int pairing = o->pair != NULL;
        if (argc - optind != 1 || !!o->peer + !!o->code + pairing != 1 || (o->gamepad && !o->peer) ||
            (o->peer && !base_peer_id_valid(o->peer)) || o->viewer || s.panel >= 0 ||
            (o->output && (!*o->output || o->synthetic)) ||
            (o->name && !extdisplay_pair_name_valid(o->name, 1)) || (o->nonce && !pairing) ||
            (pairing && (strcmp(o->pair, "-") || !o->peers_given || o->request || o->output || o->synthetic))) r = -1;
        else {
            unsigned port;
            if (base_net_endpoint(argv[optind], EXTDISPLAY_BROKER_PORT, 1, o->host, sizeof o->host, &port)) r = -1;
            else snprintf(o->port, sizeof o->port, "%u", (unsigned)(uint16_t)port);
        }
    }
    if (r) {
        fprintf(r > 0 ? stdout : stderr, "%s\n%s\n%s\n", _("Usage: locachy-extdisplay-send HOST[:PORT] (--peer PEER_ID | --code BASE32_CODE) "
            "[--output NAME] [--codec auto|h264|hevc] [--sw] [--gamepad HID_DEV_ID] [--peers-dir DIR] [--name NAME] "
            "[--request] [--synthetic-frames N | --synthetic]"),
            /* TRANSLATORS: Leave the option names unchanged; the 8 digits are read from standard input. */
            _("       locachy-extdisplay-send HOST[:PORT] --pair-code - --peers-dir DIR [--name NAME] [--pair-nonce N_HEX]"),
            /* What extdisplay starts: one viewer's stream. */
            "       locachy-extdisplay-send --stream FD --viewer NAME [--control FD] [--output NAME] "
            "[--codec auto|h264|hevc] [--sw]");
        return r > 0 ? 0 : 2;
    }
    if (s.options.name && (s.options.pair || s.options.peers_given))
        base_copy_z(s.host_name, sizeof s.host_name, s.options.name);
    /* A view is the only screen and loudspeaker unless the settings say otherwise; an extended display is one
     * more, and its receiver takes EXTDISPLAY_FRAME_WINDOW pictures. The stream to the broker holds as little
     * back as the network's sockets do (the kernel doubles this, for what it keeps beside the bytes). */
    char screens[16];
    (void)rc_get("extdisplay_send_screens", screens, sizeof screens);
    s.extend = !streaming || !strcmp(screens, "extend");
    s.pace.most = streaming ? EXTDISPLAY_VIEW_WINDOW_MAX : EXTDISPLAY_FRAME_WINDOW;
    if (streaming) (void)setsockopt(s.net.fd, SOL_SOCKET, SO_SNDBUF, &(int){EXTDISPLAY_UNSENT_MAX / 2}, sizeof(int));
    /* Started without a terminal (by extdisplay): what is said here goes to the log. */
    base_kmsg_redirect();
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) return error("Cannot set up signal handling") < 0;
    const int sigs[] = { SIGINT, SIGTERM };
    s.sig = base_signalfd_open(sigs, COUNT(sigs), 1, NULL);
    if (s.sig < 0) r = error("Cannot set up signal handling");
    else if (s.options.pair) r = pair_with(&s);
    else r = !streaming && (load_credentials(&s) < 0 || connect_tls(&s) < 0) ? -1 : session_loop(&s);
    (void)release_input(&s, (uint32_t)base_monotonic_ms());
    report(&s);
    extdisplay_audio_close(s.audio);
    close_encoder(&s); /* before the pictures it reads */
    hands_close(&s.hands);
    gamepads_close(&s);
    close_desktop(&s);
    /* The virtual output goes with its connection; with the hold the view's screen goes, and the
     * shared display may rest again. */
    base_close(s.hold);
    base_close(s.panel);
    base_close(s.sound_watch);
    xkb_state_unref(s.keysym_state);
    screen_close(&s.screen);
    wl_image_free(&s.copy);
    base_tx_clear(&s.tx);
    extdisplay_parser_clear(&s.parser);
    SSL_free(s.net.ssl);
    OPENSSL_cleanse(s.credentials.psk, sizeof s.credentials.psk);
    if (s.net.fd >= 0) close(s.net.fd);
    if (s.sig >= 0) close(s.sig);
    /* An attach racing with closing may already have obtained its slot. Let
     * the bounded command finish so that slot can also be detached. */
    while (s.gamepad.phase != BC_DONE) {
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        int timeout;
        size_t n = base_child_pollfds(&s.gamepad, fds, &timeout);
        if (poll(fds, n, timeout) < 0) {
            if (errno == EINTR) continue;
            base_child_close(&s.gamepad);
            fprintf(stderr, TAG ": warning: cannot read pending gamepad attachment: %s\n", strerror(errno));
            break;
        }
        gamepad_step(&s, fds, n);
    }
    if (s.gamepad_slot) {
        char slot[16], err[256];
        snprintf(slot, sizeof slot, "%u", s.gamepad_slot);
        char *gargv[] = { PERIPH, "detach", slot, NULL };
        int dr = base_run_capture(gargv, NULL, 0, err, sizeof err, 2000);
        if (dr) fprintf(stderr, TAG ": warning: gamepad detach: %s\n", *err ? err : dr < 0 ? strerror(errno) : "periphd refused detach");
    }
    if (s.options.synthetic) {
        fprintf(stderr, "synthetic input:");
        for (size_t i = 0; i < COUNT(input_names); i++) fprintf(stderr, " %s=%u", input_names[i], s.inputs[i]);
        fprintf(stderr, " released=%u\n", s.released);
        fprintf(stderr, "synthetic scroll: right=%g down=%g steps right=%d down=%d\n",
                s.scrolled[WL_POINTER_AXIS_HORIZONTAL_SCROLL], s.scrolled[WL_POINTER_AXIS_VERTICAL_SCROLL],
                s.wheel_steps[WL_POINTER_AXIS_HORIZONTAL_SCROLL], s.wheel_steps[WL_POINTER_AXIS_VERTICAL_SCROLL]);
        /* Pictures are made at the frame rate and numbered; last is the one the last frame carried. */
        fprintf(stderr, "synthetic video: pictures=%u frames=%u last=%u\n", s.pictures, s.frames, s.last_picture);
    }
    return r < 0 && !s.stop ? 1 : 0;
}
