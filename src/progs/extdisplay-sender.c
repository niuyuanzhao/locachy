/* The Linux extended-display sender. One session shows one output of the
 * shared display on another computer and takes its input: a LOCachy receiver
 * this program dials (paired TLS), or a viewer whose authenticated plain
 * stream it is given (--stream, started by extdisplay). */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/input-event-codes.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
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
#include "config.h"
#include "exec.h"
#include "extdisplay-broker-protocol.h"
#include "extdisplay-encode.h"
#include "extdisplay-pair.h"
#include "extdisplay-protocol.h"
#include "file-io.h"
#include "json-helpers.h"
#include "monitor-layout.h"
#include "periph.h"
#include "wl-capture.h"
#include "wl-client.h"
#include "wl-output.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "../pkgbuilds/labwc-locachy/locachy-vout.h"

#define TAG "locachy-extdisplay-send"
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define PERIPH "/usr/local/bin/locachy-periph"

enum { HELLO_MS = 5000, PING_MS = 2000, IDLE_MS = 8000, QUEUE_MAX = 32, POINTER_EXTENT = 65535,
       WHEEL_STEP = 15 }; /* pixels (base.h, scroll_dx) */
enum phase { WAIT_HELLO, HELD, STARTING, STREAMING };
/* What the picture waits for: every step is taken when its event is there. */
enum stage {
    NO_PICTURE,     /* no hello yet */
    WAIT_DISPLAY,   /* process 1: the shared display runs, and whether it is locked */
    WAIT_OUTPUT,    /* the compositor: its globals, the output and that output's head */
    WAIT_LAYOUT,    /* the compositor: its answer to the output's new size */
    PICTURE_READY,  /* nothing; a size asked for (asked) is set up at once */
};
enum close_reason { RUNNING, PEER_CLOSING, STREAM_EOF, FRAME_LIMIT, REPLACED, NO_DESKTOP };
/* What the receiver still lacks, cleared once an access unit is encoded: nothing,
 * the newest capture (wl.latest), or a keyframe ("kf"). */
enum owed { OWE_NONE, OWE_LATEST, OWE_KEYFRAME };
enum input_type { POINTER, BUTTON, SCROLL, TOUCH, KEY, CANCEL, MOTION, INPUT_COUNT };
static const char *const input_names[INPUT_COUNT] = { "pointer", "button", "scroll", "touch", "key", "cancel",
                                                      EXTDISPLAY_CAP_MOTION_NAME };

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

struct out_frame {
    struct out_frame *next;
    size_t size, sent;
    int video;
    unsigned char bytes[];
};

struct output {
    struct wl_output_watch watch;
    struct output *next;
};

struct desktop {
    struct wl_display *display;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct ext_output_image_capture_source_manager_v1 *sources;
    struct ext_image_copy_capture_manager_v1 *copier;
    struct zwlr_virtual_pointer_manager_v1 *pointer_manager;
    struct zwp_virtual_keyboard_manager_v1 *keyboard_manager;
    struct zwlr_virtual_pointer_v1 *pointer;
    struct zwp_virtual_keyboard_v1 *keyboard;
    struct xkb_state *keysym_state;
    xkb_mod_mask_t mod_masks[5], caps_mask, held; /* held: the modifiers down now */
    struct wl_heads heads;
    struct output *outputs, *target;
    struct wl_capture capture;
    struct wl_image image, scaled;
    const struct wl_image *latest;
    int64_t taken;    /* when latest was */
    const char *name; /* the output's: --output, or virtual_name */
    char virtual_name[LOCACHY_VOUT_NAME_MAX + 1];
    int control;      /* the virtual output lives as long as this connection to labwc-control */
    int created;      /* and labwc-control has made it */
    int fixed;        /* the output keeps its own mode: its pictures are scaled to the stream's size */
    int syncs, capturing, failed;
    enum { LAYOUT_ASKED, LAYOUT_APPLIED, LAYOUT_REFUSED, LAYOUT_STALE } layout; /* after ASKED in the events' order */
    uint32_t layout_serial, stale_serial;
};

/* What a hello or a displayConfig asks for. */
struct picture { uint32_t width, height, fps; double scale; };

struct sender {
    struct options options;
    struct credentials credentials;
    enum phase phase;
    enum stage stage;
    enum close_reason closing;
    enum remember remember;
    int fd, sig, hold, stop;
    int panel; /* --control: the panel that shows this view; -1 without one */
    char agreed[80]; /* the last streamConfig, as the panel's stats line begins */
    SSL *ssl; /* NULL: the stream is plain (--stream) */
    struct extdisplay_parser parser;
    struct out_frame *first, *last;
    unsigned queued;
    int video_pending;
    short read_wait, write_wait;
    int64_t last_rx, next_ping;
    uint32_t caps, codecs;
    /* asked: want is not answered yet (streamConfig); current: config is what want led to. */
    struct picture want;
    int resizable, asked, current;
    struct extdisplay_encode_cfg config;
    struct extdisplay_encoder *encoder;
    int backend; /* the encoder's: enum extdisplay_enc_backend */
    enum owed owed;
    /* Pictures are taken as the output makes them, or at next_picture when it is
     * faster than the stream (timed). They go out from next_frame on. Seconds. */
    int timed;
    double next_picture, next_frame;
    /* From process 1 (base_display_hold): the display runs; it is locked (-1: not said yet). */
    int running, locked;
    /* The receiver's hello had "frameAck":true: at most EXTDISPLAY_FRAME_WINDOW
     * video frames go out without its frameShown (unacked). When their pictures
     * were taken, by the frame's number, and how long the last one shown took (-1: none yet). */
    int frame_ack;
    unsigned unacked;
    int64_t taken[EXTDISPLAY_FRAME_WINDOW], delay_ms;
    /* The video so far. --synthetic: pictures made, and the picture the last frame carried. */
    unsigned frames, pictures, last_picture;
    uint64_t bytes;
    struct desktop wl;
    struct { uint32_t device, code, injected; } keys[32];
    size_t nkeys;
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

static int unsigned_arg(const char *text, unsigned min, unsigned max, unsigned *out)
{
    if (!text[0] || text[strspn(text, "0123456789")]) return -1;
    errno = 0;
    unsigned long n = strtoul(text, NULL, 10);
    if (errno || n < min || n > max) return -1;
    *out = (unsigned)n;
    return 0;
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

/* A nonblocking TCP connection to HOST:PORT in s->fd, within deadline. */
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
        if (!r) { s->fd = fd; break; }
        saved = errno;
        close(fd);
    }
    freeaddrinfo(list);
    if (s->fd >= 0) return 0;
    return s->stop ? -1 : error("cannot connect to %s: %s", s->options.host, strerror(saved));
}

static int connect_tls(struct sender *s)
{
    if (extdisplay_broker_tls_init() < 0) return tls_error("initialize TLS");
    SSL_CTX *ctx = extdisplay_broker_tls_context(NULL, psk_client);
    if (!ctx) return tls_error("configure TLS 1.2 PSK");
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + HELLO_MS };
    int r;
    if (connect_tcp(s, &deadline) == 0) s->ssl = SSL_new(ctx);
    SSL_CTX_free(ctx);
    if (s->fd < 0) return -1;
    if (s->options.peer) {
        unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES];
        if (RAND_bytes(nonce, sizeof nonce) != 1 ||
            extdisplay_broker_identity(s->credentials.psk, nonce, EXTDISPLAY_BROKER_IDENTITY_DISPLAY,
                                       s->credentials.identity) < 0)
            return tls_error("derive the paired TLS identity");
    } else strcpy(s->credentials.identity, EXTDISPLAY_BROKER_SESSION_IDENTITY);
    if (!s->ssl || !SSL_set_fd(s->ssl, s->fd) || !SSL_set_app_data(s->ssl, &s->credentials)) return tls_error("set up TLS connection");
    for (;;) {
        ERR_clear_error();
        errno = 0;
        r = SSL_connect(s->ssl);
        if (r == 1) break;
        int e = SSL_get_error(s->ssl, r);
        short wanted = e == SSL_ERROR_WANT_READ ? POLLIN : e == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
        if (!wanted || wait_socket(s, s->fd, wanted, &deadline) < 0)
            return s->stop ? -1 : tls_error("TLS handshake");
    }
    if (extdisplay_broker_tls_check(s->ssl) < 0)
        return error("Receiver did not negotiate the extended-display TLS profile");
    return 0;
}

static int queue_frame(struct sender *s, const void *data, size_t len, int video)
{
    if (!video) len = strlen(data);
    /* Leave room for release/closing even when the running queue is full. */
    if (!len || len > (video ? EXTDISPLAY_WIRE_MAX : EXTDISPLAY_CONTROL_MAX) ||
        s->queued >= QUEUE_MAX + (unsigned)(s->stop || s->closing))
        return error("Invalid or backed-up outgoing frame queue");
    struct out_frame *f = malloc(sizeof *f + 4 + len);
    if (!f) return error("Cannot allocate outgoing frame");
    *f = (struct out_frame){ .size = 4 + len, .video = video };
    periph_put_be(f->bytes, 4, len);
    memcpy(f->bytes + 4, data, len);
    if (s->last) s->last->next = f;
    else s->first = f;
    s->last = f;
    s->queued++;
    s->video_pending |= video;
    return 0;
}

__attribute__((format(printf, 2, 3))) static int queue_json(struct sender *s, const char *format, ...)
{
    char text[256];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    return n < 0 || (size_t)n >= sizeof text ? -1 : queue_frame(s, text, 0, 0);
}

/* A line for the panel, which is never waited for: one that has gone or does not read is told no more. */
static void tell_panel(struct sender *s, const char *line)
{
    if (s->panel < 0 || base_packet_send(s->panel, line, strlen(line), NULL, 0, MSG_DONTWAIT) == 0) return;
    base_close(s->panel);
    s->panel = -1;
}

/* stats W H SCALE_MILLI FPS CODEC BACKEND PICTURES KBYTES DELAY_MS */
static void tell_stats(struct sender *s)
{
    char line[160];
    snprintf(line, sizeof line, "stats %s %u %" PRIu64 " %" PRId64, s->agreed, s->frames, s->bytes / 1000, s->delay_ms);
    tell_panel(s, line);
}

static int queue_config(struct sender *s, const struct extdisplay_encode_cfg *c)
{
    const char *codec = c->codec == EXTDISPLAY_CODEC_HEVC ? "hevc" : "h264";
    if (queue_json(s, "{\"type\":\"streamConfig\",\"codec\":\"%s\",\"width\":%u,\"height\":%u,\"framesPerSecond\":%u}",
                   codec, c->width, c->height, c->fps) < 0) return -1;
    snprintf(s->agreed, sizeof s->agreed, "%u %u %u %u %s %s", c->width, c->height, (unsigned)(s->want.scale * 1000 + 0.5),
             c->fps, codec, extdisplay_enc_names[s->backend]);
    tell_stats(s);
    return 0;
}

/* Both negotiated in the hello. This end owns Caps Lock and says how it is ... */
static int queue_caps_lock(struct sender *s)
{
    return s->caps & EXTDISPLAY_INPUT_CAPS_LOCK ?
        queue_json(s, "{\"type\":\"capsLockState\",\"caps\":%s}", s->caps_lock ? "true" : "false") : 0;
}

/* ... and a locked computer shows nothing, and says so. */
static int queue_screen_state(struct sender *s)
{
    tell_panel(s, s->locked ? "state locked" : "state shown");
    return s->caps & EXTDISPLAY_INPUT_SCREEN_STATE ?
        queue_json(s, "{\"type\":\"screenState\",\"on\":%s}", s->locked ? "false" : "true") : 0;
}

static void remove_frame(struct sender *s)
{
    struct out_frame *f = s->first;
    if (f->video) s->video_pending = 0;
    if (!(s->first = f->next)) s->last = NULL;
    s->queued--;
    free(f);
}

/* Read or write what the stream takes now: the bytes, 0 when it takes none
 * (read_wait or write_wait says what to wait for), STREAM_END when the other
 * side has ended it, or -1. All of TLS after the handshake is here. */
enum { STREAM_END = -2 };
static ssize_t stream_io(struct sender *s, void *data, size_t len, int writing)
{
    const char *operation = writing ? "send extended-display frame" : "receive extended-display frame";
    short *wait = writing ? &s->write_wait : &s->read_wait;
    *wait = writing ? POLLOUT : POLLIN;
    errno = 0;
    if (!s->ssl) {
        ssize_t n = writing ? send(s->fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT) : recv(s->fd, data, len, MSG_DONTWAIT);
        if (n > 0) return n;
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
        return !n || errno == EPIPE || errno == ECONNRESET ? STREAM_END : error("%s: %s", operation, strerror(errno));
    }
    size_t done = 0;
    ERR_clear_error();
    int r = writing ? SSL_write_ex(s->ssl, data, len, &done) : SSL_read_ex(s->ssl, data, len, &done);
    if (r == 1) return (ssize_t)done;
    int e = SSL_get_error(s->ssl, r);
    if (e == SSL_ERROR_ZERO_RETURN && !writing) return STREAM_END;
    if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) return tls_error(operation);
    *wait = e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
    return 0;
}

static int write_stream(struct sender *s)
{
    while (s->first) {
        struct out_frame *f = s->first;
        ssize_t n = stream_io(s, f->bytes + f->sent, f->size - f->sent, 1);
        if (n == STREAM_END) {
            s->closing = STREAM_EOF;
            return 0;
        }
        if (n <= 0) return (int)n;
        if ((f->sent += (size_t)n) == f->size) remove_frame(s);
    }
    return 0;
}

/* A pairing or remember result, stored where --peer reads it:
 * DIR/client/PEER_ID/peer.json (private directories, written atomically). */
static int store_credential(const struct sender *s, const struct extdisplay_pair_credential *c)
{
    char dir[PATH_MAX], path[PATH_MAX], self[2 * EXTDISPLAY_BROKER_HOST_NAME + 2], host[sizeof self], text[1024];
    int n = -1;
    errno = ENAMETOOLONG;
    if (s->options.peers[0] != '/') errno = EINVAL;
    else if ((size_t)snprintf(dir, sizeof dir, "%s/client/%s", s->options.peers, c->peer) < sizeof dir &&
             base_path_join(path, sizeof path, dir, "peer.json") == 0 &&
             extdisplay_pair_quote(s->host_name, self, sizeof self) == 0 && extdisplay_pair_quote(c->name, host, sizeof host) == 0)
        n = snprintf(text, sizeof text, "{\"version\":1,\"host_id\":\"%s\",\"host_cert_sha256\":\"\",\"peer_id\":\"%s\","
                     "\"name\":%s,\"scopes\":[\"extdisplay\"],\"extdisplay_identity\":\"locachy-peer-%s\","
                     "\"extdisplay_psk_hex\":\"%s\",\"extdisplay_code\":\"\",\"client_cert_sha256\":\"\",\"host_name\":%s}\n",
                     c->host, c->peer, self, c->peer, c->psk, host);
    int rc = n > 0 && (size_t)n < sizeof text && base_mkdir_p(dir, 0700) == 0 &&
             conf_write_atomic(path, text, (size_t)n, 0600) == 0 ? 0 : -1;
    int saved = errno;
    OPENSSL_cleanse(text, sizeof text);
    return rc == 0 ? 0 : error("cannot store the credential under %s: %s", s->options.peers,
                               saved == EINVAL ? "the peers directory must be an absolute path" : strerror(saved));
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

/* The turn that follows turn, one picture of the stream's rate later. Up to half
 * of that is made up for when a turn is late, so that jitter does not add up to delay. */
static double turn_after(const struct sender *s, double turn)
{
    double period = 1.0 / s->config.fps, late = base_monotonic() - period / 2;
    return (turn > late ? turn : late) + period;
}

/* Whether the owed picture may go once it is its turn (next_frame): none is being
 * written, the window has room, and the synthetic frame limit is not reached. */
static int frame_waits(const struct sender *s)
{
    return s->phase == STREAMING && s->owed && s->wl.latest && !s->video_pending &&
           !(s->frame_ack && s->unacked >= EXTDISPLAY_FRAME_WINDOW) &&
           !(s->options.frames && s->frames == s->options.frames);
}

/* The owed picture (the newest; a keyframe when one was asked for) is encoded and
 * queued when it may go, never above the stream's rate, however fast the output
 * is. Otherwise it stays owed, replaced by newer ones. */
static int send_owed(struct sender *s)
{
    const unsigned char *data;
    size_t len;
    if (!frame_waits(s) || base_monotonic() < s->next_frame) return 0;
    s->next_frame = turn_after(s, s->next_frame);
    int r = extdisplay_encode_frame(s->encoder, s->wl.latest->px, s->wl.latest->w, s->owed == OWE_KEYFRAME, &data, &len);
    if (r <= 0) return r ? error("Video encoding failed") : 0;
    s->owed = OWE_NONE;
    if (queue_frame(s, data, len, 1) < 0) return -1;
    if (s->frame_ack) s->unacked++;
    s->taken[s->frames++ % EXTDISPLAY_FRAME_WINDOW] = s->wl.taken;
    s->bytes += len;
    s->last_picture = s->pictures;
    return 0;
}

/* A picture that may not go yet stays owed, until a newer one. */
static int offer(struct sender *s, const struct wl_image *im)
{
    s->wl.latest = im;
    if (s->owed == OWE_NONE) s->owed = OWE_LATEST;
    return send_owed(s);
}

/* --synthetic: a numbered test picture in place of a capture. */
static int make_picture(struct sender *s)
{
    struct wl_image *im = &s->wl.image;
    const int w = (int)s->config.width, h = (int)s->config.height;
    s->wl.taken = base_monotonic_ms();
    if (im->w != w || im->h != h) {
        wl_image_free(im);
        if (!(im->px = malloc((size_t)w * (size_t)h * 4))) return error("Cannot allocate synthetic frames");
        im->w = w;
        im->h = h;
    }
    unsigned shift = ++s->pictures * 5u;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++)
        im->px[(size_t)y * (size_t)w + (size_t)x] = 0xff000000u | ((((unsigned)x + shift) & 255u) << 16) |
                                                    ((((unsigned)y + shift) & 255u) << 8) | ((unsigned)(x ^ y) & 255u);
    return offer(s, im);
}

static void capture_ready(struct wl_capture *c, int resized)
{
    struct sender *s = c->ctx;
    struct desktop *w = &s->wl;
    const int width = (int)s->config.width, height = (int)s->config.height;
    (void)resized;
    w->taken = c->at_ms;
    if (!s->timed) {
        /* The output's own pace: the next picture is asked for before the
         * encoder takes its time over this one. */
        wl_capture_next_frame(c);
        (void)wl_display_flush(w->display);
    }
    const struct wl_image *im = c->into;
    if (im->w != width || im->h != height) {
        const struct wl_blit blit = { .sw = im->w, .sh = im->h, .dw = width, .dh = height,
                                      .filter = WL_IMAGE_BILINEAR, .alpha = 255, .flags = WL_BLIT_OPAQUE };
        struct wl_image *scaled = &w->scaled;
        if (scaled->w != width || scaled->h != height) {
            wl_image_free(scaled);
            *scaled = (struct wl_image){ malloc((size_t)width * (size_t)height * 4), width, height };
        }
        if (!scaled->px || wl_image_blit(im, scaled->px, width, height, width, &blit) < 0) {
            w->failed = 1;
            return;
        }
        im = scaled;
    }
    if (offer(s, im) < 0) w->failed = 1;
}

/* The next picture is a new one, and a keyframe. */
static void start_capture(struct sender *s)
{
    static const struct wl_capture_ops ops = { .tag = TAG, .ready = capture_ready };
    struct desktop *w = &s->wl;
    s->owed = OWE_KEYFRAME;
    s->next_picture = base_monotonic();
    w->capturing = 1;
    if (!s->options.synthetic)
        wl_capture_start(&w->capture, w->copier, w->shm, ext_output_image_capture_source_manager_v1_create_source(
            w->sources, w->target->watch.snapshot.output), &w->image, WL_CAPTURE_LIVE | WL_CAPTURE_CURSOR, s, &ops);
}

/* No picture goes out until the next start_capture, and none from before it then. */
static void stop_capture(struct sender *s)
{
    wl_capture_free(&s->wl.capture);
    s->wl.capturing = 0;
    s->wl.latest = NULL;
}

static void global_add(void *data, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version)
{
    struct desktop *w = data;
    const struct { const struct wl_interface *interface; void *slot; uint32_t min, max; } globals[] = {
        { &wl_shm_interface, &w->shm, 1, 1 }, { &wl_seat_interface, &w->seat, 1, 1 },
        { &ext_output_image_capture_source_manager_v1_interface, &w->sources, 1, 1 },
        { &ext_image_copy_capture_manager_v1_interface, &w->copier, 1, 1 },
        { &zwlr_virtual_pointer_manager_v1_interface, &w->pointer_manager, 2, 2 },
        { &zwp_virtual_keyboard_manager_v1_interface, &w->keyboard_manager, 1, 1 },
    };
    for (size_t i = 0; i < COUNT(globals); i++)
        if (version >= globals[i].min && wl_bind_once(r, id, iface, version, globals[i].interface,
                                                    globals[i].max, globals[i].slot, NULL, NULL)) return;
    if (wl_heads_bind(&w->heads, r, id, iface, version) || strcmp(iface, wl_output_interface.name) || version < 4) return;
    struct output *o = calloc(1, sizeof *o);
    if (!o || wl_output_watch(&o->watch, r, id, version, NULL, NULL) < 0) {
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
    /* A view is the only screen unless the settings say otherwise; an extended display is one more. */
    char path[sizeof ((struct sockaddr_un *)0)->sun_path], request[64], screens[16];
    (void)rc_get("extdisplay_send_screens", screens, sizeof screens);
    int extend = !s->options.viewer || !strcmp(screens, "extend");
    snprintf(w->virtual_name, sizeof w->virtual_name, LOCACHY_VOUT_PREFIX "%x", (unsigned)getpid());
    w->name = w->virtual_name;
    int n = snprintf(request, sizeof request, "virtual-add %s %s", w->name, extend ? "extend" : "only");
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

/* labwc-control's answer, and later the end of the connection the output lives by. */
static int control_event(struct desktop *w)
{
    char reply[192];
    int r = read_line(w->control, reply, sizeof reply);
    if (r <= 0) return r ? error("The shared display ended the virtual output") : 0;
    if (strcmp(reply, "ok") && strncmp(reply, "ok ", 3))
        return error("Cannot create a virtual output (%s); --output NAME takes an existing one", reply);
    w->created = 1;
    return 0;
}

/* 1 once the output and its head are there, 0 while they are still to come. */
static int find_output(struct desktop *w)
{
    if (w->syncs < 2) return 0;
    if (!w->shm || !w->seat || !w->sources || !w->copier ||
        !w->pointer_manager || !w->keyboard_manager || !w->heads.manager)
        return error("Host Wayland display lacks output management, output capture, or pinned virtual input");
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
    if (!w->pointer) return error("Cannot create an output-pinned virtual pointer");
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *map = ctx ? xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    if (!map && ctx) {
        const struct xkb_rule_names us = { .layout = "us" };
        map = xkb_keymap_new_from_names(ctx, &us, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (map) fprintf(stderr, TAG ": default XKB map unavailable; using US layout\n");
    }
    char *text = map ? xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    size_t size = text ? strlen(text) + 1 : 0;
    int fd = size && size <= UINT32_MAX ? base_memfd_sealed(TAG "-keymap", size, text) : -1;
    static const char *const mod_names[] = { XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT, XKB_MOD_NAME_LOGO, "Mod5" };
    if (fd >= 0) {
        w->keysym_state = xkb_state_new(map);
        for (size_t i = 0; i < COUNT(mod_names); i++) {
            xkb_mod_index_t mod = xkb_keymap_mod_get_index(map, mod_names[i]);
            if (mod < 8 * sizeof(xkb_mod_mask_t)) w->mod_masks[i] = (xkb_mod_mask_t)1 << mod;
        }
        xkb_mod_index_t caps = xkb_keymap_mod_get_index(map, XKB_MOD_NAME_CAPS);
        if (caps < 8 * sizeof(xkb_mod_mask_t)) w->caps_mask = (xkb_mod_mask_t)1 << caps;
        if (w->keysym_state) w->keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(w->keyboard_manager, w->seat);
        if (w->keyboard) zwp_virtual_keyboard_v1_keymap(w->keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)size);
        close(fd);
    }
    free(text);
    xkb_keymap_unref(map);
    xkb_context_unref(ctx);
    if (!w->keyboard) return error("Cannot set up virtual keyboard and XKB keymap");
    return 0;
}

/* The virtual keyboard's modifiers, whenever any change: labwc gives the seat
 * the locks of a virtual keyboard with them (keyboard-locks.patch). */
static void send_modifiers(struct sender *s)
{
    struct desktop *w = &s->wl;
    if (w->keyboard) zwp_virtual_keyboard_v1_modifiers(w->keyboard, w->held, 0, s->caps_lock ? w->caps_mask : 0, 0);
}

/* Make the seat's Caps Lock what is said here. How it is cannot be read without
 * a window that has the focus, and only a change reaches it: so the other first. */
static void assert_caps_lock(struct sender *s)
{
    for (int i = 0; i < 2 && (s->caps & EXTDISPLAY_INPUT_CAPS_LOCK); i++) {
        s->caps_lock = !s->caps_lock;
        send_modifiers(s);
    }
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
            zwlr_output_configuration_head_v1_set_scale(ch, wl_fixed_from_double(s->want.scale));
        }
        zwlr_output_configuration_head_v1_destroy(ch);
    }
    zwlr_output_configuration_v1_apply(cfg);
    s->stage = WAIT_LAYOUT;
    return 1;
}

/* What the sender can do of what was asked for: no more pictures than the
 * output makes (a virtual one takes any rate), then the codec's limits. */
static struct extdisplay_encode_cfg fitted(const struct sender *s, enum extdisplay_codec codec)
{
    const struct wl_head *head = s->wl.fixed ? captured_head(&s->wl) : NULL;
    uint32_t rate = head && head->current ? (uint32_t)(head->current->refresh + 500) / 1000 : s->options.rate;
    struct extdisplay_encode_cfg cfg = {
        .codec = codec, .width = s->want.width, .height = s->want.height,
        .fps = rate && rate < s->want.fps ? rate : s->want.fps, .software_only = s->options.sw,
    };
    extdisplay_encode_fit(&cfg);
    return cfg;
}

/* The stream's configuration for want, and an encoder for it: HEVC when the
 * receiver takes it, which also carries what is above H.264's level. The
 * codec that opened stays the stream's. */
static int negotiate(struct sender *s)
{
    static const struct { enum extdisplay_codec codec; uint32_t bit; const char *name; } order[] = {
        { EXTDISPLAY_CODEC_HEVC, EXTDISPLAY_VCAP_HEVC, "HEVC" }, { EXTDISPLAY_CODEC_H264, EXTDISPLAY_VCAP_H264, "H.264" },
    };
    for (size_t i = 0; i < COUNT(order); i++) {
        if (!(s->codecs & order[i].bit) || (s->options.codec && s->options.codec != order[i].codec)) continue;
        const struct extdisplay_encode_cfg cfg = fitted(s, order[i].codec), *old = &s->config;
        if (!s->encoder || cfg.width != old->width || cfg.height != old->height || cfg.fps != old->fps) {
            char why[256] = "encoder unavailable";
            extdisplay_encode_close(s->encoder);
            s->encoder = NULL;
            if ((s->backend = extdisplay_encode_open(&cfg, &s->encoder, why, sizeof why)) < 0) {
                fprintf(stderr, TAG ": %s encoder: %s\n", order[i].name, why);
                continue;
            }
            if (cfg.width + 1 < s->want.width || cfg.height + 1 < s->want.height)
                fprintf(stderr, TAG ": %ux%u is more than %s carries: %ux%u at %u a second\n", s->want.width, s->want.height,
                        order[i].name, cfg.width, cfg.height, cfg.fps);
        }
        s->codecs = order[i].bit;
        s->config = cfg;
        return 0;
    }
    return error("No usable encoder for the receiver's codec offer");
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
 * pictures of its size follow, from a capture begun after the output has it. */
static int answer(struct sender *s)
{
    const struct wl_head *head = s->wl.fixed ? captured_head(&s->wl) : NULL;
    const struct wl_head_mode *mode = head ? head->current : NULL;
    const int first = s->phase == STARTING;
    if (first && (queue_json(s, "{\"type\":\"welcome\",\"locachy\":%d,\"extended\":true%s,"
                             "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\"%s%s%s%s]}", EXTDISPLAY_SENDER_VERSION,
                             s->resizable ? ",\"displayConfig\":true" : "",
                             s->caps & EXTDISPLAY_INPUT_TOUCH ? ",\"" EXTDISPLAY_CAP_TOUCH_NAME "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_CAPS_LOCK ? ",\"" EXTDISPLAY_CAP_CAPS_LOCK_NAME "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_SCREEN_STATE ? ",\"" EXTDISPLAY_CAP_SCREEN_STATE_NAME "\"" : "",
                             s->caps & EXTDISPLAY_INPUT_MOTION ? ",\"" EXTDISPLAY_CAP_MOTION_NAME "\"" : "") < 0 ||
                  queue_caps_lock(s) < 0)) return -1; /* a receiver takes no streamConfig before it knows Caps Lock */
    if (queue_config(s, &s->config) < 0) return -1;
    s->asked = 0;
    s->timed = s->options.synthetic ||
               (s->wl.fixed && (!mode || mode->refresh <= 0 || mode->refresh > (int)s->config.fps * 1000 + 500));
    s->motion_scale = 1 / s->want.scale;
    if (mode) {
        int width, height;
        monitor_logical_size(mode->width, mode->height, head->scale, head->transform & 3, &width, &height);
        s->motion_scale = (double)width / s->config.width;
    }
    if (first) {
        s->phase = STREAMING;
        s->last_rx = base_monotonic_ms();
        s->next_ping = s->last_rx + PING_MS;
        if (queue_screen_state(s) < 0) return -1;
        if (s->options.viewer) fprintf(stderr, TAG ": %s sees this computer: %ux%u at %u a second\n", s->options.viewer,
                                       s->config.width, s->config.height, s->config.fps);
        if (s->options.gamepad && start_gamepad(s) < 0)
            fprintf(stderr, TAG ": warning: cannot start gamepad attach: %s; video continues\n", strerror(errno));
    }
    if (!s->locked) start_capture(s);
    return 1;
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
            if (s->hold < 0 && (s->hold = base_display_hold()) < 0)
                return error("Cannot have the shared display: %s", strerror(errno));
            s->stage = WAIT_DISPLAY;
        }
        return 1;
    case WAIT_DISPLAY:
        if (!s->running || s->locked < 0) return 0;
        s->stage = s->options.synthetic ? PICTURE_READY : WAIT_OUTPUT;
        return s->options.synthetic || open_desktop(s) == 0 ? 1 : -1;
    case WAIT_OUTPUT:
        if ((r = find_output(w)) <= 0) return r;
        s->stage = PICTURE_READY;
        if (open_input(w) < 0) return -1;
        assert_caps_lock(s);
        return 1;
    case WAIT_LAYOUT:
        if (w->layout == LAYOUT_ASKED) return 0;
        s->stage = PICTURE_READY;
        if (w->layout == LAYOUT_STALE) w->stale_serial = w->layout_serial; /* the heads' next done has another */
        else if (w->layout == LAYOUT_REFUSED) {
            (void)error("The compositor refused %ux%u at %u a second; the output's picture is scaled",
                        s->config.width, s->config.height, s->config.fps);
            w->fixed = 1;
        } else if (s->current) return answer(s);
        return 1;
    case PICTURE_READY:
        if (!s->asked || (w->display && !w->fixed && (w->heads.changed || w->heads.serial == w->stale_serial))) return 0;
        stop_capture(s);
        if (negotiate(s) < 0) return -1;
        s->current = 1;
        return s->options.synthetic || w->fixed ? answer(s) : ask_layout(s);
    }
    return 0;
}

static int position(struct json_object *j, uint32_t *x, uint32_t *y)
{
    double dx, dy;
    if (number(j, "x", 0, 1, &dx) || number(j, "y", 0, 1, &dy)) return -1;
    *x = dx == 1 ? POINTER_EXTENT - 1 : (uint32_t)(dx * POINTER_EXTENT);
    *y = dy == 1 ? POINTER_EXTENT - 1 : (uint32_t)(dy * POINTER_EXTENT);
    return 0;
}

static void move_to(struct sender *s, uint32_t t, uint32_t x, uint32_t y)
{
    s->pointer_x = x;
    s->pointer_y = y;
    s->positioned = 1;
    s->relative = 0;
    if (s->wl.pointer) zwlr_virtual_pointer_v1_motion_absolute(s->wl.pointer, t, x, y, POINTER_EXTENT, POINTER_EXTENT);
}

/* Merge touch and physical button state before emitting changed Wayland edges. */
static void apply_buttons(struct sender *s, uint32_t t, unsigned buttons, int touch)
{
    unsigned before = s->buttons | (s->touch >= 0 ? 1u : 0u);
    unsigned after = buttons | (touch >= 0 ? 1u : 0u);
    s->buttons = buttons;
    s->touch = touch;
    if (s->wl.pointer) for (unsigned i = 0; i <= BTN_TASK - BTN_LEFT; i++)
        if ((before ^ after) & (1u << i)) zwlr_virtual_pointer_v1_button(s->wl.pointer, t, BTN_LEFT + i, (after >> i) & 1u);
}

static void scroll_stop(struct sender *s, uint32_t t)
{
    if (s->wl.pointer && s->scroll_axes) {
        zwlr_virtual_pointer_v1_axis_source(s->wl.pointer, s->scroll_source);
        for (unsigned axis = 0; axis < 2; axis++)
            if (s->scroll_axes & (1u << axis)) zwlr_virtual_pointer_v1_axis_stop(s->wl.pointer, t, axis);
    }
    s->scroll_axes = 0;
}

static void release_input(struct sender *s, uint32_t t)
{
    s->released += (unsigned)s->nkeys + (unsigned)__builtin_popcount(s->buttons) + (s->touch >= 0);
    if ((s->buttons || s->touch >= 0 || s->scroll_axes) && s->positioned && !s->relative)
        move_to(s, t, s->pointer_x, s->pointer_y);
    apply_buttons(s, t, 0, -1);
    scroll_stop(s, t);
    if (s->wl.pointer) zwlr_virtual_pointer_v1_frame(s->wl.pointer);
    if (s->wl.keyboard) {
        for (size_t i = 0; i < s->nkeys; i++) {
            size_t k = 0;
            while (k < i && s->keys[k].injected != s->keys[i].injected) k++;
            if (k == i) zwp_virtual_keyboard_v1_key(s->wl.keyboard, t, s->keys[i].injected, 0);
        }
    }
    s->wl.held = 0;
    send_modifiers(s);
    s->nkeys = 0;
}

/* One scroll. Left and up are positive on the wire, right and down on Wayland's axes. */
static void scroll_by(struct sender *s, uint32_t t, uint32_t source, double left, double up)
{
    const double delta[] = { [WL_POINTER_AXIS_VERTICAL_SCROLL] = -up, [WL_POINTER_AXIS_HORIZONTAL_SCROLL] = -left };
    struct zwlr_virtual_pointer_v1 *pointer = s->wl.pointer;
    if (s->scroll_axes && s->scroll_source != source) {
        scroll_stop(s, t);
        if (pointer) zwlr_virtual_pointer_v1_frame(pointer);
    }
    s->scroll_source = source;
    if (pointer) zwlr_virtual_pointer_v1_axis_source(pointer, source);
    for (unsigned axis = 0; axis < COUNT(delta); axis++) {
        if (!delta[axis]) continue;
        /* A wheel's whole steps are also counted as such, for programs that go by them. */
        const double steps = source == WL_POINTER_AXIS_SOURCE_WHEEL ? delta[axis] / WHEEL_STEP : 0;
        int whole = (int)(steps + (steps < 0 ? -0.5 : 0.5));
        if (steps - whole > 0.01 || steps - whole < -0.01) whole = 0;
        s->scrolled[axis] += delta[axis];
        s->wheel_steps[axis] += whole;
        if (source != WL_POINTER_AXIS_SOURCE_WHEEL) s->scroll_axes |= 1u << axis;
        if (pointer && whole) zwlr_virtual_pointer_v1_axis_discrete(pointer, t, axis, wl_fixed_from_double(delta[axis]), whole);
        else if (pointer) zwlr_virtual_pointer_v1_axis(pointer, t, axis, wl_fixed_from_double(delta[axis]));
    }
}

/* There is no shared display (any more): stopped or gaming. Who views is told
 * why, and their computer asks again by itself. */
static int desktop_gone(struct sender *s, const char *why)
{
    if (!s->options.viewer) return -1;
    char line[24];
    snprintf(line, sizeof line, "state %s", why);
    tell_panel(s, line);
    s->closing = NO_DESKTOP;
    return queue_json(s, "{\"type\":\"unavailable\",\"reason\":\"%s\"}", why);
}

/* Process 1's words about the shared display (base_display_hold). A locked
 * computer shows nothing and takes no input; what was held is let go. */
static int hold_event(struct sender *s)
{
    char line[32];
    int r = read_line(s->hold, line, sizeof line);
    if (r <= 0) return r ? error("Process 1 no longer keeps the shared display running") : 0;
    int gaming = !strcmp(line, "gaming");
    if (gaming || !strcmp(line, "stopped")) {
        (void)error(gaming ? "An exclusive gaming session has this computer" : "The shared display has ended or cannot start");
        return desktop_gone(s, line);
    }
    int locked = !strcmp(line, "locked");
    if (!strcmp(line, "ready")) s->running = 1;
    if ((!locked && strcmp(line, "unlocked")) || locked == s->locked) return 0;
    s->locked = locked;
    if (s->phase != STREAMING) return 0;
    if (locked) {
        release_input(s, (uint32_t)base_monotonic_ms());
        stop_capture(s);
    } else {
        assert_caps_lock(s); /* whoever had the seat meanwhile left its own */
        if (!s->asked) start_capture(s);
    }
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
        jobj_int_range(j, "displayMaxFrameRate", 1, UINT32_MAX, &fps) || number(j, "scale", 0.5, 4, &scale)) return -1;
    *out = (struct picture){ (uint32_t)width, (uint32_t)height, (uint32_t)fps, scale };
    return 0;
}

/* An optional boolean: its value, 0 without it, -1 for anything else. */
static int flag(struct json_object *j, const char *name)
{
    struct json_object *v = jobj_get(j, name);
    return !v ? 0 : json_object_is_type(v, json_type_boolean) ? json_object_get_boolean(v) : -1;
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
    else if (s->ssl && (!strcmp(type, "held") || !strcmp(type, "replaced"))) { /* the lobby of a receiver dialled */
        int held = !strcmp(type, "held");
        const char *name = jobj_str_strict(j, held ? "showing" : "by");
        size_t n = name ? strlen(name) : 0;
        if (!name || !extdisplay_pair_name_valid(name, 0) || json_object_object_length(j) != 2 ||
            held != (s->phase < STARTING)) r = -1;
        if (!r && held) {
            /* TRANSLATORS: Leave the --request option name unchanged. */
            if (n) fprintf(stderr, _("Receiver is showing %s; waiting (--request to take over)"), name);
            /* TRANSLATORS: Leave the --request option name unchanged. */
            else fputs(_("Receiver is waiting to choose a host (--request to take over)"), stderr);
            fputc('\n', stderr);
            if (s->phase == WAIT_HELLO && s->options.request)
                r = queue_frame(s, EXTDISPLAY_REQUEST_JSON, 0, 0);
            s->phase = HELD;
        } else if (!r) {
            if (n) fprintf(stderr, _("Receiver switched to %s"), name);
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
        else s->delay_ms = s->last_rx - s->taken[(s->frames - s->unacked--) % EXTDISPLAY_FRAME_WINDOW];
    } else if (s->phase < STARTING) {
        struct json_object *codecs = jobj_arr(j, "videoCaps");
        s->frame_ack = flag(j, "frameAck");
        s->resizable = flag(j, "displayConfig");
        if (s->frame_ack < 0 || s->resizable < 0 || jobj_int_range(j, "pv", 3, 3, NULL) ||
            jobj_int_range(j, "locachy", EXTDISPLAY_SENDER_VERSION, EXTDISPLAY_SENDER_VERSION, NULL) ||
            read_picture(j, &s->want) < 0 || !codecs || extdisplay_hello_input_caps((const char *)payload, len, &s->caps) < 0)
            r = error("Invalid extended-display hello");
        for (size_t i = 0; !r && i < json_object_array_length(codecs); i++) {
            struct json_object *v = json_object_array_get_idx(codecs, i);
            const char *cname = jobj_str_strict(v, json_object_is_type(v, json_type_object) ? "codec" : NULL);
            if (!cname) r = error("Invalid codec in receiver hello");
            else if (!strcmp(cname, "h264")) s->codecs |= EXTDISPLAY_VCAP_H264;
            else if (!strcmp(cname, "hevc") || !strcmp(cname, "hevc420") || !strcmp(cname, "hevc444"))
                s->codecs |= EXTDISPLAY_VCAP_HEVC;
        }
        s->asked = 1;
        s->phase = STARTING;
    } else if (!strcmp(type, "displayConfig")) {
        struct picture next;
        if (!s->resizable || s->phase != STREAMING) r = error("Receiver sent displayConfig without negotiating it");
        else if (read_picture(j, &next) < 0) r = error("Invalid displayConfig from the receiver");
        else {
            /* No picture of the old size goes out after an answer. A size still being
             * set up is answered here, in its turn, and gets no pictures. */
            stop_capture(s);
            if (s->asked) {
                const struct extdisplay_encode_cfg passed_over = fitted(s, s->config.codec);
                r = queue_config(s, &passed_over);
            }
            s->want = next;
            s->asked = 1;
            s->current = 0;
        }
    } else if (!strcmp(type, "capsLockToggle")) {
        if ((s->caps & EXTDISPLAY_INPUT_CAPS_LOCK) && s->phase == STREAMING && !s->locked) {
            s->caps_lock = !s->caps_lock;
            send_modifiers(s);
            r = queue_caps_lock(s);
        }
    } else if (!strcmp(type, "closing")) s->closing = PEER_CLOSING;
    else if (!strcmp(type, "kf")) {
        if (s->owed == OWE_NONE) s->wl.taken = s->last_rx; /* the last picture again, as the screen is now */
        s->owed = OWE_KEYFRAME;
    } else if (!strcmp(type, "ping") || !strcmp(type, "pong")) {
        int64_t t = 0;
        if (json_object_object_get_ex(j, "t", NULL)) r = jobj_int_range(j, "t", 0, INT64_MAX, &t);
        if (!r && !strcmp(type, "ping")) r = queue_json(s, "{\"type\":\"pong\",\"t\":%" PRId64 "}", t);
    } else if (!strcmp(type, "hello")) r = -1;
    else if (s->phase == STREAMING && !s->locked) for (size_t i = 0; i < COUNT(input_names); i++) {
        if (strcmp(type, input_names[i])) continue;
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
            size_t ki = 0;
            while (ki < s->nkeys && (s->keys[ki].device != (uint32_t)dev || s->keys[ki].code != (uint32_t)code)) ki++;
            if ((!state && ki == s->nkeys) || (state && (ki < s->nkeys || s->nkeys == COUNT(s->keys)))) break;
            uint32_t inject = (uint32_t)code;
            if (s->wl.keyboard) {
                xkb_mod_mask_t mask = 0;
                for (size_t k = 0; k < COUNT(s->wl.mod_masks); k++) if (mods & (1u << k)) mask |= s->wl.mod_masks[k];
                /* The receiver's lock bits aren't the host's: only held modifiers travel, and capsLockToggle. */
                xkb_state_update_mask(s->wl.keysym_state, mask, 0, 0, 0, 0, 0);
                if (state && sym && xkb_state_key_get_one_sym(s->wl.keysym_state, inject + 8) != (xkb_keysym_t)sym) {
                    struct xkb_keymap *map = xkb_state_get_keymap(s->wl.keysym_state);
                    xkb_keycode_t lo = xkb_keymap_min_keycode(map), hi = xkb_keymap_max_keycode(map);
                    for (xkb_keycode_t k = lo < 9 ? 9 : lo; k <= hi && k <= KEY_MAX + 8; k++) {
                        if (xkb_state_key_get_one_sym(s->wl.keysym_state, k) != (xkb_keysym_t)sym) continue;
                        inject = k - 8;
                        break;
                    }
                }
                s->wl.held = mask;
                send_modifiers(s);
            }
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
            if (s->wl.keyboard) {
                int dup = 0;
                for (size_t k = 0; k < s->nkeys; k++)
                    if ((!state || k != ki) && s->keys[k].injected == inject) { dup = 1; break; }
                if (!dup) zwp_virtual_keyboard_v1_key(s->wl.keyboard, t, inject, (uint32_t)state);
            }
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
                size_t k = 0;
                while (k < COUNT(states) && strcmp(state, states[k])) k++;
                if (k == COUNT(states)) { r = -1; break; }
                p[pi].id = (int)id;
                p[pi].state = (int)k;
            }
            if (r < 0) break;
            for (size_t pi = 0; pi < count; pi++) {
                int down = p[pi].state == EXTDISPLAY_TOUCH_DOWN;
                if (down ? s->touch >= 0 : s->touch != p[pi].id) continue;
                if (p[pi].state != EXTDISPLAY_TOUCH_CANCEL) move_to(s, t, p[pi].x, p[pi].y);
                int touch = down ? p[pi].id : p[pi].state == EXTDISPLAY_TOUCH_MOVE ? s->touch : -1;
                apply_buttons(s, t, s->buttons, touch);
                if (s->wl.pointer) zwlr_virtual_pointer_v1_frame(s->wl.pointer);
            }
            r = 1;
            break;
        }
        case CANCEL: {
            const char *scope = jobj_str_strict(j, "scope");
            if (!scope || strcmp(scope, "all")) r = -1;
            else { release_input(s, t); r = 1; }
            break;
        }
        case MOTION: {
            double dx, dy;
            if (!(s->caps & EXTDISPLAY_INPUT_MOTION)) break;
            if (number(j, "dx", -100000, 100000, &dx) || number(j, "dy", -100000, 100000, &dy)) { r = -1; break; }
            /* The peer holds its pointer: until its next absolute position, buttons and scrolls stay where this leads. */
            s->relative = 1;
            if (s->wl.pointer) {
                zwlr_virtual_pointer_v1_motion(s->wl.pointer, t, wl_fixed_from_double(dx * s->motion_scale),
                                               wl_fixed_from_double(dy * s->motion_scale));
                zwlr_virtual_pointer_v1_frame(s->wl.pointer);
            }
            r = 1;
            break;
        }
        default: {
            if (i == SCROLL) {
                double dx, dy;
                int64_t phase, source;
                if (number(j, "dx", -100000, 100000, &dx) || number(j, "dy", -100000, 100000, &dy) ||
                    jobj_int_range(j, "phase", EXTDISPLAY_PHASE_NONE, EXTDISPLAY_PHASE_CANCEL, &phase) ||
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
            } else {
                uint32_t x, y;
                int64_t button, state;
                if (position(j, &x, &y) || (i == BUTTON && (jobj_int_range(j, "button", BTN_LEFT, BTN_TASK, &button) ||
                                                            jobj_int_range(j, "state", 0, 1, &state)))) { r = -1; break; }
                if (s->touch < 0 && (i == POINTER || !s->relative)) move_to(s, t, x, y);
                if (i == BUTTON) {
                    unsigned bit = 1u << (button - BTN_LEFT);
                    apply_buttons(s, t, state ? s->buttons | bit : s->buttons & ~bit, s->touch);
                }
            }
            if (s->wl.pointer) zwlr_virtual_pointer_v1_frame(s->wl.pointer);
            r = 1;
            break;
        }
        }
        if (r > 0 && s->options.synthetic) s->inputs[i]++;
        break;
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
    if (r < 0 || !WIFEXITED(s->gamepad.status) || WEXITSTATUS(s->gamepad.status) ||
        unsigned_arg(s->gamepad_out, 1, UINT16_MAX, &s->gamepad_slot)) {
        const char *reason = *s->gamepad_err ? s->gamepad_err : r < 0 ? strerror(errno) : "no attachment slot received";
        fprintf(stderr, TAG ": warning: cannot attach gamepad (is periphd running?): %s; video continues\n", reason);
    }
    base_child_close(&s->gamepad);
}

static int read_stream(struct sender *s)
{
    unsigned char buffer[16384];
    for (int i = 0; i < 16 && !s->closing; i++) {
        ssize_t n = stream_io(s, buffer, sizeof buffer, 0);
        if (n == STREAM_END) {
            s->closing = STREAM_EOF;
            return s->phase == WAIT_HELLO || extdisplay_parser_eof(&s->parser) < 0 ?
                error("Receiver closed an incomplete session") : 0;
        }
        if (n <= 0) return (int)n;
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
    s->read_wait = POLLIN;
    s->write_wait = POLLOUT;
    while (!s->closing && !s->stop) {
        enum stage stage = s->stage; /* advance can change it before failing */
        int r;
        /* Process 1 may report the display's end after Wayland does. */
        if ((w->display && wl_display_dispatch_pending(w->display) < 0 && error("Host Wayland connection failed")) ||
            ((w->failed || (w->capturing && w->display && !w->capture.session)) &&
             error("Host output capture or output was lost")) ||
            ((r = advance(s)) < 0 && stage <= WAIT_OUTPUT)) {
            if (desktop_gone(s, "stopped") < 0) return -1;
            break;
        }
        if (r < 0) return -1;
        if (r > 0) continue;
        if (send_owed(s) < 0) return -1;
        enum { SIGNAL, STREAM, WAYLAND, HOLD, CONTROL, PANEL, CHILD };
        struct pollfd fds[CHILD + BASE_CHILD_POLL_MAX] = {
            [SIGNAL] = { s->sig, POLLIN, 0 }, [STREAM] = { s->fd, 0, 0 }, [WAYLAND] = { -1, 0, 0 },
            [HOLD] = { s->hold, POLLIN, 0 }, [CONTROL] = { w->control, POLLIN, 0 }, [PANEL] = { s->panel, POLLIN, 0 },
        };
        int64_t now = base_monotonic_ms(), wake = hello_until;
        int timed = 0;
        if (s->phase == WAIT_HELLO) {
            if (now >= hello_until) return error("Timed out waiting for receiver hello or lobby status");
        } else if (s->phase == STREAMING) {
            int at_limit = s->options.frames && s->frames == s->options.frames;
            if (at_limit && !s->first) { s->closing = FRAME_LIMIT; break; }
            wake = s->last_rx + IDLE_MS;
            if (now >= wake) return error("No traffic from the receiver for 8 seconds");
            if (now >= s->next_ping) {
                if (queue_json(s, "{\"type\":\"ping\",\"t\":%" PRId64 "}", now) < 0) return -1;
                s->next_ping = now + PING_MS;
            }
            if (s->next_ping < wake) wake = s->next_ping;
            if (frame_waits(s)) wake = wake_by(wake, now, s->next_frame);
            /* A new picture at the stream's rate, whether or not a frame may go now (a write
             * or a full window): only the newest is kept, owed until it may. */
            timed = w->capturing && s->timed && !at_limit &&
                    (s->options.synthetic || (w->capture.done && !w->capture.frame));
            if (timed) wake = wake_by(wake, now, s->next_picture);
        }
        /* Held, or waiting for the picture: for as long as it takes. */
        int timeout = s->phase == HELD || s->phase == STARTING ? -1 : wake > now ? (int)(wake - now) : 0;
        int retry_write = s->first && s->write_wait == POLLIN;
        int retry_read = s->read_wait == POLLOUT;
        fds[STREAM].events = retry_write ? POLLIN : retry_read ? POLLOUT : POLLIN | (s->first ? POLLOUT : 0);
        int pending = !retry_read && s->ssl && SSL_pending(s->ssl) > 0;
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
                if (desktop_gone(s, "stopped") < 0) return -1;
                break;
            }
        }
        int n = wait_fds(s, fds, CHILD + nchild, timeout);
        int wl_result = w->display ? wl_poll_finish(w->display, fds[WAYLAND].revents, n) : 0;
        if (s->stop) break;
        if (n < 0) return error("Polling extended-display session failed");
        gamepad_step(s, fds + CHILD, nchild);
        /* The lock first: no input that comes with it is let in. */
        if (fds[HOLD].revents && hold_event(s) < 0) return -1;
        if (!s->closing && ((wl_result < 0 && error("Cannot read host Wayland events")) ||
                            (fds[CONTROL].revents && control_event(w) < 0)) && desktop_gone(s, "stopped") < 0) return -1;
        if (s->closing) break;
        if (fds[PANEL].revents) panel_event(s);
        /* Read first on ordinary readiness so kf/input precede the next frame. */
        short ready = fds[STREAM].revents;
        if (ready & POLLNVAL) return error("Extended-display socket was lost");
        if (retry_write && (pending || (ready & (POLLIN | POLLHUP | POLLERR))) && write_stream(s) < 0) return -1;
        if ((!s->first || s->write_wait != POLLIN) &&
            (pending || (ready & (s->read_wait | POLLHUP | POLLERR))) && read_stream(s) < 0) return -1;
        if (s->closing) break;
        if (s->first && s->write_wait == POLLOUT && s->read_wait != POLLOUT && (ready & POLLOUT) &&
            write_stream(s) < 0) return -1;
        /* Unless the capture has stopped meanwhile (a new size, the lock). */
        if (!timed || !w->capturing || base_monotonic() < s->next_picture) continue;
        s->next_picture = turn_after(s, s->next_picture);
        if (!s->options.synthetic) wl_capture_next_frame(&w->capture); /* capture_ready sends or keeps it */
        else if (make_picture(s) < 0) return -1;
    }
    if (s->closing == REPLACED) return 0;
    if (s->phase != STREAMING && !s->stop && s->closing != NO_DESKTOP)
        return error("Receiver closed before the video stream started");
    if (s->closing == STREAM_EOF) return 0;

    if (s->phase >= STARTING || s->closing == NO_DESKTOP) {
        const char *end = s->stop ? "{\"type\":\"release\"}" : "{\"type\":\"closing\"}";
        struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + 350 };
        if (s->closing != NO_DESKTOP && queue_frame(s, end, 0, 0) < 0) return -1;
        /* Preserve any in-flight write; a latched stop must not prevent the final write. */
        while (s->first) {
            if (write_stream(s) < 0) return s->closing == PEER_CLOSING ? 0 : -1;
            if (!s->first || s->closing == STREAM_EOF) break;
            struct pollfd p = { s->fd, s->write_wait, 0 };
            int left = base_deadline_left_ms(&d);
            if (left <= 0 || poll(&p, 1, left) <= 0)
                return s->closing == PEER_CLOSING ? 0 : error("Cannot flush %s frame", s->stop ? "release" : "closing");
        }
    }
    if (s->ssl) (void)SSL_shutdown(s->ssl);
    return s->closing == NO_DESKTOP ? -1 : 0;
}

/* Pairing frames (extdisplay-pair.h): a u32 big-endian length, then JSON. */
static int pair_write(struct sender *s, const char *json, const struct base_deadline *deadline)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX + 1];
    ssize_t n = extdisplay_pair_frame(frame, sizeof frame, "%s", json), sent = 0;
    if (n < 0) return error("Cannot encode a pairing frame");
    while (sent < n) {
        ssize_t w = send(s->fd, frame + sent, (size_t)(n - sent), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w > 0) sent += w;
        else if (w < 0 && errno != EAGAIN && errno != EINTR) break;
        else if (wait_socket(s, s->fd, POLLOUT, deadline) < 0) break;
    }
    if (sent == n) return 0;
    return s->stop ? -1 : error("cannot send to the receiver: %s", strerror(errno));
}

/* Read the next typed frame; report and consume refusals here. */
static struct json_object *pair_read(struct sender *s, const struct base_deadline *deadline)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX];
    size_t want = sizeof(uint32_t), got = 0;
    while (got < want) {
        ssize_t n = recv(s->fd, frame + got, want - got, MSG_DONTWAIT);
        if (n > 0 && (got += (size_t)n) == sizeof(uint32_t) && want == sizeof(uint32_t)) {
            uint32_t length;
            memcpy(&length, frame, sizeof length);
            length = ntohl(length);
            if (!length || length > EXTDISPLAY_PAIR_FRAME_MAX) break;
            want += length;
        } else if ((!n || (n < 0 && errno == ECONNRESET)) && !got) {
            error("The pairing window on the receiver closed");
            return NULL;
        } else if (!n || (n < 0 && errno != EAGAIN && errno != EINTR)) break;
        else if (n < 0 && wait_socket(s, s->fd, POLLIN, deadline) < 0) {
            if (!s->stop) error("%s", errno == ETIMEDOUT ? "The receiver did not answer the pairing in time" : strerror(errno));
            return NULL;
        }
    }
    struct json_object *o = got == want ? extdisplay_pair_parse(frame + sizeof(uint32_t), want - sizeof(uint32_t), NULL, 0) : NULL;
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
        l->found = strspn(hex, "0123456789abcdef") == sizeof hex - 1 &&
                   base_hex_decode(hex, l->nonce, EXTDISPLAY_BROKER_NONCE_BYTES) == 0;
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
    } else if (strlen(s->options.nonce) != 2 * sizeof nonce ||
               strspn(s->options.nonce, "0123456789abcdef") != 2 * sizeof nonce ||
               base_hex_decode(s->options.nonce, nonce, sizeof nonce) < 0)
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
    static const char *const forms[] = { "%s/peers/%s.json", "%s/client/%s/peer.json" };
    char path[PATH_MAX], text[8192];
    int fd = -1;
    for (size_t i = 0; i < COUNT(forms); i++) {
        if ((size_t)snprintf(path, sizeof path, forms[i], o->peers, o->peer) >= sizeof path)
            return error("Peer record path is too long");
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0 || errno != ENOENT) break;
    }
    if (fd < 0) return error("cannot open peer record %s: %s", path, strerror(errno));
    ssize_t n = base_read_regular_fd(fd, text, sizeof text);
    close(fd);
    struct json_object *obj = n > 0 ? jobj_parse_strict(text, (size_t)n, 16, 1) : NULL;
    OPENSSL_cleanse(text, sizeof text);
    if (!obj) return error("Peer record is not readable JSON");
    const char *identity = jobj_str_strict(obj, "extdisplay_identity");
    const char *hex = jobj_str_strict(obj, "extdisplay_psk_hex");
    int valid = identity && *identity && strlen(identity) <= PSK_MAX_IDENTITY_LEN &&
                hex && base_hex_decode(hex, s->credentials.psk, sizeof s->credentials.psk) == 0;
    if (hex) OPENSSL_cleanse((char *)hex, strlen(hex));
    json_object_put(obj);
    return valid ? 0 : error("Peer record needs an extended-display identity and a 16-byte hexadecimal PSK");
}

int main(int argc, char **argv)
{
    struct sender s = { .fd = -1, .sig = -1, .hold = -1, .panel = -1, .locked = -1, .touch = -1, .motion_scale = 1,
                        .delay_ms = -1, .wl.control = -1, .gamepad.phase = BC_DONE };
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
    unsigned fd = 0;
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
            if (unsigned_arg(optarg, 3, INT_MAX, &fd) ||
                !base_socket_is((int)fd, AF_UNIX, opt == 'S' ? SOCK_STREAM : SOCK_SEQPACKET)) r = -1;
            else {
                (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC);
                *(opt == 'S' ? &s.fd : opt == 'C' ? &s.panel : &s.hold) = (int)fd;
            }
            break;
        case 'n': case 'R':
            if (unsigned_arg(optarg, 0, UINT_MAX, opt == 'n' ? &o->frames : &o->rate)) r = -1;
            else o->synthetic = 1;
            break;
        case 's': o->synthetic = 1; break;
        case 'h': r = 1; break;
        default: r = -1; break;
        }
        if (r) break;
    }
    const int streaming = s.fd >= 0;
    if (!r && streaming) {
        /* The connection is made and authenticated already. */
        if (argc != optind || o->peer || o->code || o->pair || o->nonce || o->name || o->gamepad || o->request || o->peers_given ||
            !o->viewer || !extdisplay_pair_name_valid(o->viewer, 1) || (o->output && (!*o->output || o->synthetic))) r = -1;
    } else if (!r) {
        /* Pairing only pairs: the code comes from standard input, never argv. */
        int pairing = o->pair != NULL;
        if (argc - optind != 1 || !!o->peer + !!o->code + pairing != 1 || (o->gamepad && !o->peer) ||
            (o->peer && !base_valid_app_name(o->peer, 0)) || o->viewer || s.panel >= 0 ||
            (o->output && (!*o->output || o->synthetic)) ||
            (o->name && !extdisplay_pair_name_valid(o->name, 1)) || (o->nonce && !pairing) ||
            (pairing && (strcmp(o->pair, "-") || !o->peers_given || o->request || o->output || o->synthetic))) r = -1;
        else {
            const char *text = argv[optind], *host = text, *end = text + strlen(text), *port = NULL;
            if (*host == '[') {
                end = strchr(++host, ']');
                if (!end || (end[1] && end[1] != ':')) r = -1;
                else if (end[1]) port = end + 2;
            } else {
                const char *colon = strchr(host, ':');
                if (colon && !strchr(colon + 1, ':')) { end = colon; port = colon + 1; }
            }
            size_t n = !r ? (size_t)(end - host) : 0;
            unsigned port_num = EXTDISPLAY_BROKER_PORT;
            if (!r && (!n || n >= sizeof o->host || (port && unsigned_arg(port, 1, UINT16_MAX, &port_num)))) r = -1;
            if (!r) {
                memcpy(o->host, host, n);
                o->host[n] = '\0';
                snprintf(o->port, sizeof o->port, "%u", (unsigned)(uint16_t)port_num);
            }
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
    /* Started without a terminal (by extdisplay): what is said here goes to the log. */
    struct stat err;
    if (fstat(STDERR_FILENO, &err) == 0 && S_ISCHR(err.st_mode) && err.st_rdev == makedev(1, 3)) {
        int kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
        if (kmsg >= 0) {
            (void)dup2(kmsg, STDERR_FILENO);
            close(kmsg);
        }
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) return error("Cannot set up signal handling") < 0;
    const int sigs[] = { SIGINT, SIGTERM };
    s.sig = base_signalfd_open(sigs, COUNT(sigs), 1, NULL);
    if (s.sig < 0) r = error("Cannot set up signal handling");
    else if (s.options.pair) r = pair_with(&s);
    else r = !streaming && (load_credentials(&s) < 0 || connect_tls(&s) < 0) ? -1 : session_loop(&s);
    struct desktop *w = &s.wl;
    release_input(&s, (uint32_t)base_monotonic_ms());
    if (w->display) {
        wl_capture_free(&w->capture);
        if (w->keyboard) zwp_virtual_keyboard_v1_destroy(w->keyboard);
        if (w->pointer) zwlr_virtual_pointer_v1_destroy(w->pointer);
        while (w->outputs) {
            struct output *out = w->outputs;
            w->outputs = out->next;
            wl_output_unwatch(&out->watch);
            free(out);
        }
        (void)wl_display_flush(w->display);
        wl_display_disconnect(w->display);
    }
    /* The virtual output goes with its connection, and the shared display may rest again without the hold. */
    base_close(w->control);
    base_close(s.hold);
    base_close(s.panel);
    xkb_state_unref(w->keysym_state);
    wl_image_free(&w->image);
    wl_image_free(&w->scaled);
    extdisplay_encode_close(s.encoder);
    while (s.first) remove_frame(&s);
    extdisplay_parser_clear(&s.parser);
    SSL_free(s.ssl);
    OPENSSL_cleanse(s.credentials.psk, sizeof s.credentials.psk);
    if (s.fd >= 0) close(s.fd);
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
