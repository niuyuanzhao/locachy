/* Rootless loopback regression: run the actual sender and broker TLS profile,
 * the held-phase remember exchange, --pair-code against a verifier built from
 * the same extdisplay-pair.c as the receiver's pump, and --stream as a viewer
 * on the other end of a socket pair. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>

#include "base.h"
#include "exec.h"
#include "extdisplay-broker-protocol.h"
#include "extdisplay-pair.h"
#include "extdisplay-protocol.h"
#include "file-io.h"
#include "json-helpers.h"
#include "session.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

enum scenario { CODE, PEER, WRONG, WAIT, TAKEOVER, REPLACE, BAD_HELD, RELEASE_INT, RELEASE_TERM, STOP_HELD,
                REMEMBER, REMEMBER_ANON, PAIRED, PACED, STRAY, UNASKED };
enum { PACED_WAIT_MS = 1200, QUIET_MS = 300, PACED_FPS = 30 };
static const char peer_id[] = "0011223344556677";
static const char identity[] = "locachy-peer-0011223344556677";
static const char key_hex[] = "0001020304f5e6d7c8b9aa9b8c7d6e5f";
/* What the test receiver hands over: by --pair-code, and by remember. */
static const struct extdisplay_pair_credential paired = {
    "00112233445566778899aabbccddeeff", "a1b2c3d4e5f60718293a4b5c6d7e8f90", "8899aabbccddeeff0011223344556677",
    "Receiver \"A\"" };
static const struct extdisplay_pair_credential remembered = {
    "00112233445566778899aabbccddeeff", "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf", "0f1e2d3c4b5a69788796a5b4c3d2e1f0",
    "Receiver R" };
static const char pair_code[] = "12345678";
static const unsigned char pair_nonce[EXTDISPLAY_BROKER_NONCE_BYTES] = {
    0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f };
static unsigned char pair_record[EXTDISPLAY_PAIR_RECORD_MAX];
static size_t pair_record_len;
static const struct {
    const char *description;
    int signal, request, frame_ack;
} scenarios[] = {
    [CODE] = { .description = "Base32 pairing, H.264, input, pong, forced IDR and clean closing" },
    [PEER] = { .description = "derived paired identity and two Annex-B frames" },
    [WRONG] = { .description = "wrong PSK rejected by the TLS handshake" },
    [WAIT] = { .description = "held updates and no traffic before activation, beyond the hello deadline" },
    [TAKEOVER] = { "one exact request while held, then clean exit on replacement by an unnamed host", .request = 1 },
    [REPLACE] = { "direct hello with --request sends no request; named replacement exits cleanly", .request = 1 },
    [BAD_HELD] = { "malformed held name rejected without sending a request", .request = 1 },
    [RELEASE_INT] = { "SIGINT sends release while streaming", .signal = SIGINT },
    [RELEASE_TERM] = { "SIGTERM sends release while streaming", .signal = SIGTERM },
    [STOP_HELD] = { "SIGTERM exits without a control frame while held", .signal = SIGTERM },
    [REMEMBER] = { "held remember: remember-name with --name, remembered stored where --peer reads it" },
    [REMEMBER_ANON] = { "held remember without --peers-dir answers an empty name, then streams" },
    [PAIRED] = { "the record --pair-code stored connects with its paired identity" },
    [PACED] = { "frameAck: 2 frames, none while frameShown is withheld, exactly one per frameShown, "
                "the newest picture, a kf sent meanwhile honoured", .frame_ack = 1 },
    [STRAY] = { "frameAck: more frameShown than frames closes the session with the reason", .frame_ack = 1 },
    [UNASKED] = { "frameShown without frameAck in hello closes the session with the reason" },
};

struct server {
    enum scenario scenario;
    int listener, log_fd;
    pid_t sender;
    struct extdisplay_broker_key key;
    struct base_deadline deadline;
    struct extdisplay_parser parser;
    unsigned frames;
    int welcome, caps_lock, config, requested, sent_inputs, pong, idr, sent_closing, closed, named;
    int64_t blocked_ms; /* PACED: how long the full window held frames back */
    const char *failure;
    char identity[EXTDISPLAY_BROKER_IDENTITY_LEN + 1];
    char remember_name[EXTDISPLAY_BROKER_HOST_NAME];
};

static int fail(struct server *s, const char *message)
{
    if (!s->failure) s->failure = message;
    return -1;
}

static int wait_event(const struct base_deadline *deadline, int fd, short events)
{
    for (;;) {
        int ms = base_deadline_left_ms(deadline);
        if (ms <= 0) return -1;
        struct pollfd p = { fd, events, 0 };
        int r = poll(&p, 1, ms);
        if (r < 0 && errno == EINTR) continue;
        return r > 0 && !(p.revents & POLLNVAL) ? 0 : -1;
    }
}

/* The sender reports `held` only once its handshake is done and it is in the
 * session loop; a signal sent earlier can land in the handshake, where it
 * stops without a close_notify. */
static int wait_log(struct server *s, const char *text, const char *failure)
{
    char log[8192];
    for (;;) {
        ssize_t n = pread(s->log_fd, log, sizeof log - 1, 0);
        if (n >= 0) {
            log[n] = '\0';
            if (strstr(log, text)) return 0;
        }
        if (n < 0 || base_deadline_left_ms(&s->deadline) <= 0) return fail(s, failure);
        nanosleep(&(struct timespec){ 0, 10 * 1000000L }, NULL);
    }
}

static int tls_io(struct server *s, SSL *ssl, int writing, void *buffer, size_t len, size_t *got)
{
    for (;;) {
        ERR_clear_error();
        int r = writing ? SSL_write_ex(ssl, buffer, len, got) : SSL_read_ex(ssl, buffer, len, got);
        if (r == 1) return 0;
        int e = SSL_get_error(ssl, r);
        if (!writing && e == SSL_ERROR_ZERO_RETURN) return 1;
        short event = e == SSL_ERROR_WANT_READ ? POLLIN : e == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
        if (!event || wait_event(&s->deadline, SSL_get_fd(ssl), event) < 0)
            return fail(s, writing ? "TLS frame send failed/timed out" : "TLS frame receive failed/timed out");
    }
}

/* Send several controls in one TLS write, without relying on TCP packet boundaries. */
static int controls(struct server *s, SSL *ssl, const char *const *messages, size_t n)
{
    unsigned char buffer[2048];
    size_t used = 0;
    for (size_t i = 0; i < n; i++) {
        size_t len = strlen(messages[i]);
        if (sizeof buffer - used < len + 4) return fail(s, "test control batch overflow");
        uint32_t prefix = htonl((uint32_t)len);
        memcpy(buffer + used, &prefix, 4);
        memcpy(buffer + used + 4, messages[i], len);
        used += len + 4;
    }
    for (size_t off = 0; off < used;) {
        size_t got;
        if (tls_io(s, ssl, 1, buffer + off, used - off, &got) < 0) return -1;
        off += got;
    }
    return 0;
}

static int send_inputs(struct server *s, SSL *ssl)
{
    char pointer[96], touch[256], key[160];
    struct extdisplay_touch_point point = { 0, EXTDISPLAY_TOUCH_DOWN, 0.25, 0.75, 10, 20 };
    if (extdisplay_pointer_input_json(pointer, sizeof pointer, NULL, 0.5, 0.5, 0, 0, 0) < 0 ||
        extdisplay_touch_input_json(touch, sizeof touch, NULL, &point, 1) < 0 ||
        extdisplay_key_json(key, sizeof key, 1, 30, 97, 0, 0, 1) < 0) return fail(s, "cannot format test input");
    const char *const batch[] = { "{\"type\":\"kf\"}", pointer, touch, key, EXTDISPLAY_CANCEL_JSON, "{\"type\":\"ping\",\"t\":42}" };
    return controls(s, ssl, batch, COUNT(batch));
}

static int check_frame(void *data, const unsigned char *payload, size_t len)
{
    struct server *s = data;
    if (s->closed) return fail(s, "sender sent a payload after closing");
    if (len == sizeof EXTDISPLAY_REQUEST_JSON - 1 && !memcmp(payload, EXTDISPLAY_REQUEST_JSON, len)) {
        if (s->scenario != TAKEOVER || s->requested || s->welcome) return fail(s, "unexpected takeover request");
        s->requested = 1;
        return 0;
    }
    struct json_object *answer = extdisplay_pair_parse(payload, len, "remember-name", 2);
    if (answer) {
        const char *name = jobj_str_strict(answer, "name");
        int ok = (s->scenario == REMEMBER || s->scenario == REMEMBER_ANON) && !s->named && !s->welcome && name &&
                 strlen(name) < sizeof s->remember_name;
        if (ok) strcpy(s->remember_name, name);
        s->named = 1;
        json_object_put(answer);
        return ok ? 0 : fail(s, "unexpected or malformed remember-name");
    }
    struct extdisplay_control c;
    if (extdisplay_control_parse(payload, len, &c) < 0) return fail(s, "invalid framed sender payload");
    if (s->scenario == STOP_HELD || s->scenario == BAD_HELD || (s->scenario == TAKEOVER && !s->requested))
        return fail(s, "unexpected lobby payload");
    if (!s->welcome) {
        if (c.type != EXTDISPLAY_MSG_WELCOME || c.input_caps != (EXTDISPLAY_INPUT_TOUCH | EXTDISPLAY_INPUT_CAPS_LOCK))
            return fail(s, "expected extended welcome with core input, touch and capsLock only");
        s->welcome = 1;
    } else if (!s->caps_lock) {
        if (c.type != EXTDISPLAY_MSG_CAPS_LOCK_STATE || c.caps_lock) return fail(s, "expected Caps Lock off before the streamConfig");
        s->caps_lock = 1;
    } else if (!s->config) {
        if (c.type != EXTDISPLAY_MSG_CONFIG || c.codec != EXTDISPLAY_CODEC_H264 ||
            c.width != 320 || c.height != 240 || c.fps != 30)
            return fail(s, "expected H.264 streamConfig at 320x240/30");
        s->config = 1;
    } else if (c.type == EXTDISPLAY_MSG_VIDEO) {
        if (c.video_offset || extdisplay_annex_b(payload, len) < 0) return fail(s, "video lacks four-byte Annex-B start codes");
        unsigned nals = 0;
        for (size_t i = 0; i + 4 < len; i++) if (!memcmp(payload + i, "\0\0\0\1", 4))
            nals |= 1u << (payload[i + 4] & 31);
        const unsigned idr = 1u << 5, headers = (1u << 7) | (1u << 8);
        if (!(nals & ((1u << 1) | idr))) return fail(s, "video frame has no H.264 slice");
        s->frames++;
        if (s->frames == 1 && (nals & (idr | headers)) != (idr | headers))
            return fail(s, "initial H.264 frame is not an IDR with SPS/PPS");
        if (s->frames == 2 && (nals & idr)) return fail(s, "second H.264 frame unexpectedly contains an IDR before kf");
        /* PACED: the kf came while the window was full; the frame the next frameShown releases honours it. */
        if (s->scenario == PACED && s->frames == EXTDISPLAY_FRAME_WINDOW + 1) s->idr = (nals & (idr | headers)) == (idr | headers);
        if (s->sent_inputs && (nals & idr)) {
            if ((nals & headers) != headers) return fail(s, "requested IDR has no SPS/PPS");
            s->idr = 1;
        }
    } else if (c.type == EXTDISPLAY_MSG_PONG) {
        if (!s->sent_inputs || c.timestamp != 42 || s->pong) return fail(s, "wrong pong response");
        s->pong = 1;
    } else if (c.type == EXTDISPLAY_MSG_RELEASE) {
        if (s->scenario != RELEASE_INT && s->scenario != RELEASE_TERM) return fail(s, "unexpected release");
        s->closed = 1;
    } else if (c.type == EXTDISPLAY_MSG_PING) {
        /* A slow encoder startup or release can leave a ping in flight; the frameAck cases run for seconds. */
        if (s->scenario != RELEASE_INT && s->scenario != RELEASE_TERM && !scenarios[s->scenario].frame_ack &&
            s->scenario != UNASKED) return fail(s, "unexpected sender ping");
    } else if (c.type == EXTDISPLAY_MSG_CLOSING) {
        if (s->scenario != CODE && s->scenario != PEER && s->scenario != WAIT && s->scenario != REMEMBER &&
            s->scenario != REMEMBER_ANON && s->scenario != PAIRED && s->scenario != PACED)
            return fail(s, "unexpected closing instead of release or peer close");
        s->closed = 1;
    } else return fail(s, "unexpected sender control");
    return 0;
}

/* 0 means data, 1 means TLS close_notify. The same parser spans lobby and session. */
static int read_frames(struct server *s, SSL *ssl)
{
    unsigned char buffer[16384];
    size_t got;
    int r = tls_io(s, ssl, 0, buffer, sizeof buffer, &got);
    if (r) return r;
    return extdisplay_parser_feed(&s->parser, buffer, got, check_frame, s);
}

/* Only keepalives for ms: a video frame now would be one the window should hold back. */
static int quiet(struct server *s, SSL *ssl, int ms, const char *failure)
{
    unsigned frames = s->frames;
    const struct base_deadline until = { CLOCK_MONOTONIC, base_monotonic_ms() + ms };
    while (SSL_pending(ssl) || wait_event(&until, SSL_get_fd(ssl), POLLIN) == 0) {
        if (read_frames(s, ssl) != 0) return fail(s, "sender stopped while its window was full");
        if (s->frames != frames) return fail(s, failure);
    }
    return 0;
}

/* frameAck: the window fills with two frames and stays full while frameShown is
 * withheld; a kf sent meanwhile and each frameShown then release exactly one frame. */
static int paced(struct server *s, SSL *ssl)
{
    const char *const shown = EXTDISPLAY_FRAME_SHOWN_JSON, *const kf = "{\"type\":\"kf\"}";
    while (s->frames < EXTDISPLAY_FRAME_WINDOW)
        if (read_frames(s, ssl) != 0) return fail(s, "sender stopped before filling its window");
    int64_t full = base_monotonic_ms();
    if (controls(s, ssl, &kf, 1) < 0 ||
        quiet(s, ssl, PACED_WAIT_MS, "a frame went out beyond the window before any frameShown") < 0) return -1;
    s->blocked_ms = base_monotonic_ms() - full;
    for (unsigned want = EXTDISPLAY_FRAME_WINDOW + 1; want <= EXTDISPLAY_FRAME_WINDOW + 2; want++) {
        if (controls(s, ssl, &shown, 1) < 0) return -1;
        while (s->frames < want) if (read_frames(s, ssl) != 0) return fail(s, "frameShown did not release a frame");
        if (quiet(s, ssl, QUIET_MS, "one frameShown released more than one frame") < 0) return -1;
    }
    if (!s->idr) return fail(s, "the frame after a kf sent while the window was full is not an IDR with SPS/PPS");
    if (controls(s, ssl, (const char *const[]){ "{\"type\":\"closing\"}" }, 1) < 0) return -1;
    while (!s->closed) if (read_frames(s, ssl) != 0) return fail(s, "sender stopped before answering closing");
    return 0;
}

/* A frameShown the sender cannot match (more than it sent, or none announced):
 * the sender ends the session, without close_notify, and says why. */
static int stray(struct server *s, SSL *ssl)
{
    const char *const shown[] = { EXTDISPLAY_FRAME_SHOWN_JSON, EXTDISPLAY_FRAME_SHOWN_JSON, EXTDISPLAY_FRAME_SHOWN_JSON };
    SSL_set_options(ssl, SSL_OP_IGNORE_UNEXPECTED_EOF);
    while (!s->frames) if (read_frames(s, ssl) != 0) return fail(s, "sender stopped before its first frame");
    /* One record: no frame can go out between them, so at most two of three match. */
    if (controls(s, ssl, shown, s->scenario == STRAY ? COUNT(shown) : 1) < 0) return -1;
    for (int r; (r = read_frames(s, ssl)) != 1;)
        if (r < 0) return fail(s, "sender did not end the session after a stray frameShown");
    return 0;
}

static int exchange(struct server *s, SSL *ssl)
{
    /* videoCaps uses the broker receiver's real object schema. */
#define HELLO_HEAD "{\"type\":\"hello\",\"pv\":3,\"locachy\":1,\"device\":\"LOCachy\",\"extendedOnly\":true,"
#define HELLO_TAIL "\"pixelsWide\":320,\"pixelsHigh\":240,\"scale\":1.0,\"displayMaxFrameRate\":30," \
        "\"videoCaps\":[{\"codec\":\"h264\",\"maxWidth\":4096,\"maxHeight\":4096,\"maxFrameRate\":60}]," \
        "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\",\"touch\",\"capsLock\",\"tablet\"]}"
    const char *const hello = scenarios[s->scenario].frame_ack ? HELLO_HEAD "\"frameAck\":true," HELLO_TAIL
                                                               : HELLO_HEAD HELLO_TAIL;
#undef HELLO_HEAD
#undef HELLO_TAIL
    if (s->scenario == WAIT || s->scenario == TAKEOVER || s->scenario == STOP_HELD || s->scenario == BAD_HELD) {
        const char *held = s->scenario == BAD_HELD ? "{\"type\":\"held\",\"showing\":\"\\u001b[31m\"}" :
            "{\"type\":\"held\",\"showing\":\"Desk \\\"A\\\"\"}";
        if (controls(s, ssl, &held, 1) < 0) return -1;
        if (s->scenario == STOP_HELD || s->scenario == BAD_HELD) {
            if (s->scenario == BAD_HELD) {
                /* This test expects an abort, not necessarily a close_notify. */
                SSL_set_options(ssl, SSL_OP_IGNORE_UNEXPECTED_EOF);
            } else if (wait_log(s, "Receiver is showing Desk \"A\"; waiting", "sender did not report the held state") < 0) return -1;
            else if (kill(s->sender, scenarios[s->scenario].signal) < 0) return fail(s, "cannot signal held sender");
            return read_frames(s, ssl) == 1 && !extdisplay_parser_eof(&s->parser) ? 0 :
                fail(s, "sender did not close without sending a control");
        }
        if (s->scenario == TAKEOVER) {
            while (!s->requested) if (read_frames(s, ssl) != 0) return fail(s, "sender did not request takeover");
            if (s->welcome || extdisplay_parser_eof(&s->parser)) return fail(s, "sender sent extra bytes with request");
        }
        if (controls(s, ssl, (const char *const[]){ "{\"type\":\"held\",\"showing\":\"\"}" }, 1) < 0) return -1;
        int quiet_ms = s->scenario == WAIT ? 5250 : 150;
        const struct base_deadline quiet = { CLOCK_MONOTONIC, base_monotonic_ms() + quiet_ms };
        if (SSL_pending(ssl) || wait_event(&quiet, SSL_get_fd(ssl), POLLIN) == 0)
            return fail(s, "sender spoke or closed instead of waiting for hello");
    }
    if (s->scenario == REMEMBER || s->scenario == REMEMBER_ANON) {
        /* Held, then asked: a name only when the sender can store the result. */
        const char *const ask[] = { "{\"type\":\"held\",\"showing\":\"\"}", "{\"type\":\"remember\"}" };
        if (controls(s, ssl, ask, COUNT(ask)) < 0) return -1;
        while (!s->named) if (read_frames(s, ssl) != 0) return fail(s, "sender did not answer remember");
        if (strcmp(s->remember_name, s->scenario == REMEMBER ? "Desk Host" : ""))
            return fail(s, "remember-name carries the wrong name");
        if (s->scenario == REMEMBER) {
            char text[512];
            const char *frame = text;
            if (extdisplay_pair_credential_json("\"type\":\"remembered\"", &remembered, text, sizeof text) < 0)
                return fail(s, "cannot format the remembered frame");
            if (controls(s, ssl, &frame, 1) < 0 ||
                wait_log(s, "Remembered by Receiver R (peer a0a1a2a3a4a5a6a7a8a9aaabacadaeaf)\n",
                         "sender did not report the stored remembered credential") < 0) return -1;
        }
    }
    if (controls(s, ssl, &hello, 1) < 0) return -1;
    if (s->scenario == PACED) return paced(s, ssl);
    if (s->scenario == STRAY || s->scenario == UNASKED) return stray(s, ssl);
    int signalled = 0;
    while (!s->closed) {
        if (read_frames(s, ssl) != 0) return fail(s, "sender stopped before the terminal frame");
        switch (s->scenario) {
        case CODE:
            if (!s->sent_inputs && s->frames >= 2) {
                if (send_inputs(s, ssl) < 0) return -1;
                s->sent_inputs = 1;
            }
            if (s->pong && s->idr && !s->sent_closing) {
                if (s->closed || controls(s, ssl, (const char *const[]){ "{\"type\":\"closing\"}" }, 1) < 0)
                    return fail(s, "sender closed before receiver closing");
                s->sent_closing = 1;
            }
            break;
        case TAKEOVER: case REPLACE:
            if (s->frames) {
                const char *replaced = s->scenario == TAKEOVER ? "{\"type\":\"replaced\",\"by\":\"\"}" :
                    "{\"type\":\"replaced\",\"by\":\"Desk B\"}";
                return controls(s, ssl, &replaced, 1);
            }
            break;
        case RELEASE_INT: case RELEASE_TERM:
            if (s->frames && !signalled) {
                if (s->closed || kill(s->sender, scenarios[s->scenario].signal) < 0)
                    return fail(s, "cannot signal active sender");
                signalled = 1;
            }
            break;
        default:
            break;
        }
    }
    if (extdisplay_parser_eof(&s->parser) || !s->welcome || !s->config ||
        ((s->scenario == PEER || s->scenario == WAIT || s->scenario == REMEMBER || s->scenario == REMEMBER_ANON ||
          s->scenario == PAIRED) && s->frames != 2) ||
        ((s->scenario == RELEASE_INT || s->scenario == RELEASE_TERM) && !signalled) ||
        (s->scenario == CODE && (!s->pong || !s->idr || !s->sent_closing || s->frames < 3 || s->frames > 6)))
        return fail(s, "round-trip ended before all checks completed");
    return 0;
}

static void serve(struct server *s)
{
    SSL_CTX *ctx = extdisplay_broker_tls_context(&s->key, NULL);
    SSL *ssl = ctx ? SSL_new(ctx) : NULL;
    struct extdisplay_broker_handshake match;
    int fd = -1;
    if (!ssl) fail(s, "cannot initialize broker TLS context");
    else if (wait_event(&s->deadline, s->listener, POLLIN) < 0 ||
             (fd = accept4(s->listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) < 0) fail(s, "sender did not connect");
    else {
        const char *reason;
        int accepted = extdisplay_broker_tls_begin(ssl, fd, &match);
        if (accepted == 0) while ((accepted = extdisplay_broker_tls_step(ssl, &match, &reason)) > 0) {
            if (wait_event(&s->deadline, fd, (short)accepted) < 0) { accepted = -1; break; }
        }
        if (s->scenario == WRONG) {
            int bad_mac = 0;
            for (unsigned long err; (err = ERR_get_error()) != 0;)
                if (ERR_GET_REASON(err) == SSL_R_DECRYPTION_FAILED_OR_BAD_RECORD_MAC) bad_mac = 1;
            if (accepted == 0 || !bad_mac)
                fail(s, "expected bad-record-MAC rejection, not a timeout or unrelated failure");
        } else if (accepted < 0) fail(s, "broker rejected sender TLS profile or PSK");
        else if (match.peer != (s->scenario == PEER || s->scenario == PAIRED ? 1 : EXTDISPLAY_BROKER_SESSION))
            fail(s, "wrong authenticated credential");
        else {
            if (s->scenario == PEER) base_copy_z(s->identity, sizeof s->identity, SSL_get_psk_identity(ssl));
            if (exchange(s, ssl) == 0) {
                /* Closed as the broker closes: what the sender still writes is read
                 * first, for a close with data unread resets the connection under a
                 * sender in the middle of a frame. */
                char rest[16384];
                (void)SSL_shutdown(ssl);
                while (wait_event(&s->deadline, fd, POLLIN) == 0 && read(fd, rest, sizeof rest) > 0) {}
            }
        }
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    if (fd >= 0) close(fd);
    extdisplay_parser_clear(&s->parser);
}

static int listen_loopback(char *endpoint, size_t size)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr = { .s_addr = htonl(INADDR_LOOPBACK) } };
    socklen_t n = sizeof addr;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&addr, n) < 0 || listen(fd, 1) < 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &n) < 0) {
        close(fd);
        return -1;
    }
    snprintf(endpoint, size, "127.0.0.1:%u", (unsigned)ntohs(addr.sin_port));
    return fd;
}

/* The record the sender stored for a credential: private, where --peer reads
 * it, with the receiver's fields and our own name. NULL when it matches. */
static const char *check_record(const char *tmp, const struct extdisplay_pair_credential *c, const char *own)
{
    char dir[PATH_MAX], path[PATH_MAX], text[2048], wanted[64];
    struct stat st;
    snprintf(dir, sizeof dir, "%s/client/%s", tmp, c->peer);
    snprintf(path, sizeof path, "%s/peer.json", dir);
    snprintf(wanted, sizeof wanted, "locachy-peer-%s", c->peer);
    if (stat(dir, &st) < 0 || (st.st_mode & 0777) != 0700) return "the record's directory is not private";
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t n = fd >= 0 && fstat(fd, &st) == 0 && (st.st_mode & 0777) == 0600 ? base_read_regular_fd(fd, text, sizeof text) : -1;
    if (fd >= 0) close(fd);
    struct json_object *o = n > 0 ? jobj_parse_strict(text, (size_t)n, 4, 0) : NULL;
    const char *const fields[][2] = {
        { "host_id", c->host }, { "peer_id", c->peer }, { "extdisplay_psk_hex", c->psk },
        { "extdisplay_identity", wanted }, { "name", own }, { "host_name", c->name },
    };
    const char *failure = o ? NULL : "no private, readable record where --peer reads it";
    for (size_t i = 0; !failure && i < COUNT(fields); i++) {
        const char *value = jobj_str_strict(o, fields[i][0]);
        if (!value || strcmp(value, fields[i][1])) failure = "the stored record has the wrong fields";
    }
    json_object_put(o);
    return failure;
}

static int run_case(char *binary, enum scenario kind, char *tmp, char *peer_identity)
{
    char code[EXTDISPLAY_BROKER_CODE_TEXT], address[32], log[8192] = "";
    struct server s = { .scenario = kind };
    int paired_identity = kind == PEER || kind == PAIRED;
    if (!OPENSSL_hexstr2buf_ex(s.key.key, sizeof s.key.key, NULL, kind == PAIRED ? paired.psk : key_hex, '\0'))
        return -1;
    if (paired_identity) {
        s.key.peer_count = 2;
        memcpy(s.key.peers[1], s.key.key, sizeof s.key.key);
    } else {
        s.key.set = 1;
        unsigned char offer[EXTDISPLAY_BROKER_KEY_BYTES];
        memcpy(offer, s.key.key, sizeof offer);
        if (kind == WRONG) offer[0] ^= 1;
        if (extdisplay_broker_code_encode(offer, code, sizeof code) < 0) return -1;
        /* Exercise both separators without introducing a noncanonical final symbol. */
        code[4] = ' ';
    }
    s.listener = listen_loopback(address, sizeof address);
    if (s.listener < 0) { perror("listen on loopback"); return -1; }
    int log_fd = memfd_create("extdisplay-sender-test-log", MFD_CLOEXEC);
    if (log_fd < 0) { perror("create sender log"); close(s.listener); return -1; }
    s.log_fd = log_fd;
    int two = kind == PEER || kind == WAIT || kind == REMEMBER || kind == REMEMBER_ANON || kind == PAIRED;
    char *argv[16] = { binary, address, "--sw", "--synthetic-frames", kind == CODE ? "6" : two ? "2" : "0",
        paired_identity ? "--peer" : "--code", kind == PAIRED ? (char *)paired.peer : kind == PEER ? (char *)peer_id : code };
    size_t used = 7;
    if (scenarios[kind].request) argv[used++] = "--request";
    if (paired_identity || kind == REMEMBER) { argv[used++] = "--peers-dir"; argv[used++] = tmp; }
    if (kind == REMEMBER) { argv[used++] = "--name"; argv[used++] = "Desk Host"; }
    const struct base_child_setup setup = { .fd = { BASE_CHILD_NULL, log_fd, log_fd }, .flags = BASE_CHILD_GROUP };
    s.deadline = (struct base_deadline){ CLOCK_MONOTONIC, base_monotonic_ms() + 12000 };
    s.sender = base_child_spawn(NULL, argv, &setup);
    int status = -1, raw;
    if (s.sender < 0) perror("spawn sender");
    else {
        serve(&s);
        if (base_child_wait(s.sender, 1000, BASE_CHILD_GROUP, &raw) == 0)
            status = WIFEXITED(raw) ? WEXITSTATUS(raw) : WIFSIGNALED(raw) ? 128 + WTERMSIG(raw) : -1;
    }
    close(s.listener);
    if (lseek(log_fd, 0, SEEK_SET) < 0 || base_read_regular_fd(log_fd, log, sizeof log) < 0)
        fail(&s, "cannot read sender output");
    close(log_fd);
    if (!s.failure && status != (kind == WRONG || kind == BAD_HELD || kind == STRAY || kind == UNASKED ? 1 : 0))
        s.failure = "unexpected sender exit status";
    if (!s.failure && kind == WRONG && !strstr(log, "TLS handshake")) s.failure = "missing TLS handshake error";
    if (!s.failure && ((kind == STRAY && !strstr(log, "Receiver acknowledged more video frames than were sent\n")) ||
                       (kind == UNASKED && !strstr(log, "Receiver sent frameShown without announcing frameAck in its hello\n"))))
        s.failure = "missing reason for the stray frameShown";
    if (!s.failure && kind == PACED) {
        /* Pictures are made at the frame rate while the window is full; the frames
         * frameShown released carry the newest, far past the one made when it filled. */
        unsigned pictures = 0, frames = 0, last = 0;
        const char *video = strstr(log, "synthetic video: ");
        if (!video || sscanf(video, "synthetic video: pictures=%u frames=%u last=%u", &pictures, &frames, &last) != 3 ||
            frames != EXTDISPLAY_FRAME_WINDOW + 2 || last > pictures)
            s.failure = "missing or inconsistent synthetic video report";
        else if (last < EXTDISPLAY_FRAME_WINDOW + 1 + (unsigned)(s.blocked_ms * PACED_FPS / 1000) / 2)
            s.failure = "a frame released by frameShown carried a stale picture, not the newest";
    }
    if (!s.failure && kind == BAD_HELD && !strstr(log, "Malformed or unserviceable receiver frame"))
        s.failure = "missing invalid frame error";
    const char *waiting = "Receiver is showing Desk \"A\"; waiting (--request to take over)\n";
    const char *empty = "Receiver is waiting to choose a host (--request to take over)\n";
    if (!s.failure && (kind == WAIT || kind == TAKEOVER) && (!strstr(log, waiting) || !strstr(log, empty)))
        s.failure = "missing held status updates";
    if (!s.failure && ((kind == TAKEOVER && !strstr(log, "Receiver switched to another host\n")) ||
                       (kind == REPLACE && !strstr(log, "Receiver switched to Desk B\n"))))
        s.failure = "missing replacement message";
    if (!s.failure && kind == CODE && !strstr(log, "synthetic input: pointer=1 button=0 scroll=0 touch=1 key=1 cancel=1 motion=0 released=2\n"))
        s.failure = "sender did not accept the expected input events";
    if (!s.failure && kind == REMEMBER) s.failure = check_record(tmp, &remembered, "Desk Host");
    if (s.failure) {
        fprintf(stderr, "FAIL %s: %s (sender exit %d)\n%s", scenarios[kind].description, s.failure, status, log);
        return -1;
    }
    if (peer_identity) strcpy(peer_identity, s.identity);
    printf("PASS %s\n", scenarios[kind].description);
    return 0;
}

static int peer_case(char *binary)
{
    char *tmpdir = getenv("TMPDIR");
    char tmp[PATH_MAX], dir[PATH_MAX], path[PATH_MAX], json[512];
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    if ((size_t)snprintf(tmp, sizeof tmp, "%s/extdisplay-sender.XXXXXX", tmpdir) >= sizeof tmp || !mkdtemp(tmp))
        return -1;
    char file[sizeof peer_id + sizeof ".json"];
    snprintf(file, sizeof file, "%s.json", peer_id);
    int rc = -1;
    if (base_path_join(dir, sizeof dir, tmp, "peers") == 0 && mkdir(dir, 0700) == 0 &&
        base_path_join(path, sizeof path, dir, file) == 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0) {
            int n = snprintf(json, sizeof json, "{\"extdisplay_identity\":\"%s\",\"extdisplay_psk_hex\":\"%s\","
                             "\"scopes\":[\"extdisplay\"]}\n", identity, key_hex);
            int wrote = base_write_all(fd, json, (size_t)n, 0);
            if (close(fd) == 0 && wrote == 0) {
                char first[EXTDISPLAY_BROKER_IDENTITY_LEN + 1], second[sizeof first];
                if (run_case(binary, PEER, tmp, first) == 0 && run_case(binary, PEER, tmp, second) == 0 &&
                    memcmp(first + 1, second + 1, 2 * EXTDISPLAY_BROKER_NONCE_BYTES)) {
                    puts("PASS paired sender generates a fresh nonce per connection");
                    rc = 0;
                }
            }
            unlink(path);
        }
        rmdir(dir);
    }
    rmdir(tmp);
    return rc;
}

/* --pair-code against a verifier from extdisplay-pair.c, on loopback with an
 * explicit --pair-nonce (no DNS-SD here; the broker's tests cover lookup). */
enum pairing { PAIR_WRONG, PAIR_DECLINE, PAIR_ACCEPT };
static const char *const pairing_names[] = {
    [PAIR_WRONG] = "--pair-code: a wrong code shows in confirmV; the sender closes without pair-confirm",
    [PAIR_DECLINE] = "--pair-code: a declined pairing is reported and stores nothing",
    [PAIR_ACCEPT] = "--pair-code: the right code, a sealed name, a sealed credential stored where --peer reads it",
};

static int frame_out(int fd, const struct base_deadline *deadline, const char *json)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX + 1];
    ssize_t n = extdisplay_pair_frame(frame, sizeof frame, "%s", json), sent = 0;
    while (n > 0 && sent < n) {
        ssize_t w = send(fd, frame + sent, (size_t)(n - sent), MSG_NOSIGNAL);
        if (w > 0) sent += w;
        else if (w == 0 || (errno != EAGAIN && errno != EINTR) || wait_event(deadline, fd, POLLOUT) < 0) return -1;
    }
    return n > 0 ? 0 : -1;
}

/* The next frame as a JSON object; NULL, with *eof when the sender closed
 * between frames. */
static struct json_object *frame_in(int fd, const struct base_deadline *deadline, int *eof)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX];
    size_t want = sizeof(uint32_t), got = 0;
    *eof = 0;
    while (got < want) {
        ssize_t n = recv(fd, frame + got, want - got, 0);
        if (n > 0 && (got += (size_t)n) == sizeof(uint32_t) && want == sizeof(uint32_t)) {
            uint32_t length;
            memcpy(&length, frame, sizeof length);
            length = ntohl(length);
            if (!length || length > EXTDISPLAY_PAIR_FRAME_MAX) return NULL;
            want += length;
        } else if (!n || (n < 0 && errno == ECONNRESET)) {
            *eof = !got;
            return NULL;
        } else if (n < 0 && ((errno != EAGAIN && errno != EINTR) || wait_event(deadline, fd, POLLIN) < 0)) return NULL;
    }
    return extdisplay_pair_parse(frame + sizeof(uint32_t), want - sizeof(uint32_t), NULL, 0);
}

/* The receiver's side of one exchange, then the sender's result. */
static const char *pair_serve(int listener, enum pairing kind, const struct base_deadline *deadline)
{
    char text[EXTDISPLAY_PAIR_FRAME_MAX], plain[EXTDISPLAY_PAIR_BOX_MAX + 1];
    char share_hex[2 * EXTDISPLAY_PAIR_SHARE_BYTES + 1], confirm_hex[2 * EXTDISPLAY_PAIR_CONFIRM_BYTES + 1];
    char box[2 * (EXTDISPLAY_PAIR_BOX_MAX + EXTDISPLAY_PAIR_TAG_BYTES) + 1];
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES], share[EXTDISPLAY_PAIR_SHARE_BYTES];
    unsigned char reply[EXTDISPLAY_PAIR_SHARE_BYTES + EXTDISPLAY_PAIR_CONFIRM_BYTES], confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES];
    struct extdisplay_pair_session v = { 0 };
    struct json_object *o = NULL;
    const char *failure = NULL;
    int fd = -1, eof = 0;
    if (wait_event(deadline, listener, POLLIN) < 0 || (fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) < 0)
        failure = "sender did not connect";
    else if (!(o = frame_in(fd, deadline, &eof)) || strcmp(jobj_str_strict(o, "type"), "pair") ||
             json_object_object_length(o) != 3 || extdisplay_pair_hex(o, "n", nonce, sizeof nonce) < 0 ||
             memcmp(nonce, pair_nonce, sizeof nonce) || extdisplay_pair_hex(o, "share", share, sizeof share) < 0)
        failure = "the first frame is not pair with the offer's nonce";
    else if (extdisplay_pair_start(&v, 0, pair_record, pair_record_len, nonce, share, reply) < 0)
        failure = "the test verifier refused the share";
    else {
        base_hex_encode(reply, EXTDISPLAY_PAIR_SHARE_BYTES, share_hex);
        base_hex_encode(reply + EXTDISPLAY_PAIR_SHARE_BYTES, EXTDISPLAY_PAIR_CONFIRM_BYTES, confirm_hex);
        snprintf(text, sizeof text, "{\"type\":\"pair-verify\",\"share\":\"%s\",\"confirm\":\"%s\"}", share_hex, confirm_hex);
        json_object_put(o);
        o = NULL;
        if (frame_out(fd, deadline, text) < 0) failure = "cannot send pair-verify";
        else if (!(o = frame_in(fd, deadline, &eof))) {
            if (kind != PAIR_WRONG || !eof) failure = "no pair-confirm after pair-verify";
        } else if (kind == PAIR_WRONG) failure = "a wrong code still sent pair-confirm";
        else if (strcmp(jobj_str_strict(o, "type"), "pair-confirm") || json_object_object_length(o) != 3 ||
                 extdisplay_pair_hex(o, "confirm", confirm, sizeof confirm) < 0 ||
                 extdisplay_pair_finish(&v, confirm, NULL) != 0)
            failure = "pair-confirm does not prove the code";
        else if (extdisplay_pair_box(&v, 0, "pair-confirm", jobj_str_strict(o, "box"), plain, sizeof plain) <= 0 ||
                 strcmp(plain, "{\"name\":\"Test Host\"}"))
            failure = "the sealed name is not the sender's";
        else if ((kind == PAIR_ACCEPT ? extdisplay_pair_credential_json("\"result\":\"paired\"", &paired, plain, sizeof plain)
                                      : snprintf(plain, sizeof plain, "%s", "{\"result\":\"declined\"}")) <= 0 ||
                 extdisplay_pair_box(&v, 1, "pair-done", plain, box, sizeof box) < 0 ||
                 snprintf(text, sizeof text, "{\"type\":\"pair-done\",\"box\":\"%s\"}", box) >= (int)sizeof text ||
                 frame_out(fd, deadline, text) < 0)
            failure = "cannot send pair-done";
    }
    json_object_put(o);
    extdisplay_pair_end(&v);
    if (fd >= 0) close(fd);
    return failure;
}

static int pair_case(char *binary, enum pairing kind, char *tmp)
{
    char address[32], log[8192] = "", nonce_hex[2 * EXTDISPLAY_BROKER_NONCE_BYTES + 1], path[PATH_MAX];
    const char *typed = kind == PAIR_WRONG ? "8765 4321\n" : "1234 5678\n", *failure = NULL;
    int listener = listen_loopback(address, sizeof address), status = -1, raw;
    int in = memfd_create("extdisplay-sender-test-code", MFD_CLOEXEC);
    int log_fd = memfd_create("extdisplay-sender-test-log", MFD_CLOEXEC);
    base_hex_encode(pair_nonce, sizeof pair_nonce, nonce_hex);
    char *argv[] = { binary, address, "--pair-code", "-", "--pair-nonce", nonce_hex, "--peers-dir", tmp,
                     "--name", "Test Host", NULL };
    const struct base_child_setup setup = { .fd = { in, log_fd, log_fd }, .flags = BASE_CHILD_GROUP };
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 20000 };
    pid_t sender = -1;
    if (listener < 0 || in < 0 || log_fd < 0 || base_write_all(in, typed, strlen(typed), 0) < 0 || lseek(in, 0, SEEK_SET) < 0)
        failure = "cannot set up the case";
    else if ((sender = base_child_spawn(NULL, argv, &setup)) < 0) failure = "cannot spawn the sender";
    else failure = pair_serve(listener, kind, &deadline);
    if (sender > 0 && base_child_wait(sender, 5000, BASE_CHILD_GROUP, &raw) == 0)
        status = WIFEXITED(raw) ? WEXITSTATUS(raw) : WIFSIGNALED(raw) ? 128 + WTERMSIG(raw) : -1;
    if (log_fd >= 0 && (lseek(log_fd, 0, SEEK_SET) < 0 || base_read_regular_fd(log_fd, log, sizeof log) < 0) && !failure)
        failure = "cannot read sender output";
    const char *said = kind == PAIR_WRONG ? "The code did not match\n" : kind == PAIR_DECLINE ? "The receiver refused the pairing\n"
                       : "Paired with Receiver \"A\" (peer a1b2c3d4e5f60718293a4b5c6d7e8f90)\n";
    snprintf(path, sizeof path, "%s/client", tmp);
    if (!failure && status != (kind == PAIR_ACCEPT ? 0 : 1)) failure = "unexpected sender exit status";
    if (!failure && !strstr(log, said)) failure = "missing pairing result message";
    if (!failure && kind == PAIR_ACCEPT) failure = check_record(tmp, &paired, "Test Host");
    else if (!failure && access(path, F_OK) == 0) failure = "a failed pairing stored a record";
    const int fds[] = { listener, in, log_fd };
    for (size_t i = 0; i < COUNT(fds); i++) if (fds[i] >= 0) close(fds[i]);
    if (failure) {
        fprintf(stderr, "FAIL %s: %s (sender exit %d)\n%s", pairing_names[kind], failure, status, log);
        return -1;
    }
    printf("PASS %s\n", pairing_names[kind]);
    return 0;
}

static void remove_record(const char *tmp, const char *peer)
{
    static const char *const files[] = { "peer.json", "peer.json.lock" };
    char dir[PATH_MAX], path[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/client/%s", tmp, peer);
    for (size_t i = 0; i < COUNT(files); i++)
        if (base_path_join(path, sizeof path, dir, files[i]) == 0) unlink(path);
    rmdir(dir);
}

static int pairing_cases(char *binary)
{
    char *tmpdir = getenv("TMPDIR"), made[PATH_MAX], tmp[PATH_MAX];
    const char *why = extdisplay_pair_init();
    int n = why ? -1 : extdisplay_pair_record(pair_code, pair_nonce, pair_record, sizeof pair_record);
    if (n <= 0) {
        fprintf(stderr, "FAIL the test verifier cannot compute a registration record: %s\n", why ? why : "Botan failed");
        return -1;
    }
    pair_record_len = (size_t)n;
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    /* --peers-dir must be absolute. */
    if ((size_t)snprintf(made, sizeof made, "%s/extdisplay-sender-pair.XXXXXX", tmpdir) >= sizeof made || !mkdtemp(made) ||
        !realpath(made, tmp)) {
        perror("create the pairing directory");
        return -1;
    }
    int r = 0;
    for (int kind = PAIR_WRONG; kind <= PAIR_ACCEPT; kind++)
        if (pair_case(binary, (enum pairing)kind, tmp) < 0) r = -1;
    if (run_case(binary, PAIRED, tmp, NULL) < 0) r = -1;
    if (run_case(binary, REMEMBER, tmp, NULL) < 0) r = -1;
    if (run_case(binary, REMEMBER_ANON, NULL, NULL) < 0) r = -1;
    remove_record(tmp, paired.peer);
    remove_record(tmp, remembered.peer);
    char client[PATH_MAX];
    if (base_path_join(client, sizeof client, tmp, "client") == 0) rmdir(client);
    rmdir(tmp);
    return r;
}

/* --stream: this test is the viewer, its stream a socket pair as the broker's
 * is; where a case has them, process 1's display hold and the panel are others. */
enum { OUTPUT_RATE = 120 };
enum { HOLD = 1, PANEL = 2, NO_WAYLAND = 4 };
struct viewer {
    int fd, hold, panel, log_fd, acks; /* hold, panel: -1 without; acks: every frame is acknowledged at once */
    pid_t engine;
    struct base_deadline deadline;
    const char *failure;
    const unsigned char *data; /* the last message, and what it says */
    size_t size;
    struct extdisplay_control c;
    uint32_t width, height; /* the last streamConfig's, and no frame of it yet (fresh) */
    int fresh;
    unsigned frames;
    uint64_t bytes; /* of video */
};

static int view_fail(struct viewer *v, const char *message)
{
    if (!v->failure) v->failure = message;
    return -1;
}

struct bits { const unsigned char *data; size_t size, at; };
static unsigned one_bit(struct bits *b)
{
    unsigned v = b->at / 8 < b->size ? b->data[b->at / 8] >> (7 - b->at % 8) & 1u : 0;
    b->at++;
    return v;
}
static unsigned golomb(struct bits *b)
{
    int zeros = 0;
    while (zeros < 31 && b->at / 8 < b->size && !one_bit(b)) zeros++;
    unsigned v = 1;
    while (zeros-- > 0) v = v << 1 | one_bit(b);
    return v - 1;
}

/* The picture size an H.264 access unit's own parameter set gives (ITU-T H.264 7.3.2.1.1); 0 without one. */
static int h264_size(const unsigned char *data, size_t len, uint32_t *width, uint32_t *height)
{
    unsigned char sps[128];
    size_t n = 0, at = 0;
    while (at + 4 < len && (memcmp(data + at, "\0\0\0\1", 4) || (data[at + 4] & 31) != 7)) at++;
    if (at + 4 >= len) return 0;
    for (at += 5; at < len && n < sizeof sps; at++) {
        if (at + 3 < len && !memcmp(data + at, "\0\0\0\1", 4)) break;
        if (data[at] == 3 && n >= 2 && !sps[n - 1] && !sps[n - 2]) continue; /* emulation prevention */
        sps[n++] = data[at];
    }
    if (n < 4) return 0;
    struct bits b = { sps, n, 24 };
    (void)golomb(&b);
    if (sps[0] == 100 || sps[0] == 110 || sps[0] == 122 || sps[0] == 244) {
        if (golomb(&b) == 3) (void)one_bit(&b);
        (void)golomb(&b);
        (void)golomb(&b);
        (void)one_bit(&b);
        if (one_bit(&b)) return 0; /* scaling lists: not from these encoder settings */
    }
    (void)golomb(&b);
    unsigned order = golomb(&b);
    if (order == 1) return 0;
    if (!order) (void)golomb(&b);
    (void)golomb(&b);
    (void)one_bit(&b);
    *width = (golomb(&b) + 1) * 16;
    *height = (golomb(&b) + 1) * 16;
    if (!one_bit(&b)) return 0; /* interlaced */
    (void)one_bit(&b);
    if (one_bit(&b)) {
        for (int i = 0; i < 2; i++) *width -= 2 * golomb(&b);
        for (int i = 0; i < 2; i++) *height -= 2 * golomb(&b);
    }
    return 1;
}

/* Whole messages in one write. */
static int view_send(struct viewer *v, const char *const *messages, size_t n)
{
    unsigned char buffer[4096];
    size_t used = 0;
    for (size_t i = 0; i < n; i++) {
        size_t len = strlen(messages[i]);
        if (sizeof buffer - used < len + 4) return view_fail(v, "test message batch overflow");
        uint32_t prefix = htonl((uint32_t)len);
        memcpy(buffer + used, &prefix, 4);
        memcpy(buffer + used + 4, messages[i], len);
        used += len + 4;
    }
    return base_write_all(v->fd, buffer, used, 1) == 0 ? 0 : view_fail(v, "the engine closed the stream");
}

static int view_say(struct viewer *v, const char *message) { return view_send(v, &message, 1); }

static int view_read(struct viewer *v, void *out, size_t n)
{
    for (size_t got = 0; got < n;) {
        if (wait_event(&v->deadline, v->fd, POLLIN) < 0) return view_fail(v, "the engine sent nothing in time");
        ssize_t r = recv(v->fd, (char *)out + got, n - got, 0);
        if (r <= 0) return view_fail(v, "the engine ended the stream");
        got += (size_t)r;
    }
    return 0;
}

/* The next message but a ping: 1, 0 when none comes within ms, or -1. A frame is
 * held against the last streamConfig: the first after it a keyframe of its size. */
static int view_next(struct viewer *v, int ms)
{
    static unsigned char data[1 << 20];
    const struct base_deadline until = { CLOCK_MONOTONIC, base_monotonic_ms() + ms };
    do {
        uint32_t size;
        if (wait_event(&until, v->fd, POLLIN) < 0) return 0;
        if (view_read(v, &size, sizeof size) < 0) return -1;
        size = ntohl(size);
        if (!size || size > sizeof data) return view_fail(v, "a message of an impossible size");
        if (view_read(v, data, size) < 0) return -1;
        if (extdisplay_control_parse(data, size, &v->c) < 0) return view_fail(v, "invalid message from the engine");
        v->data = data;
        v->size = size;
    } while (v->c.type == EXTDISPLAY_MSG_PING);
    if (v->c.type == EXTDISPLAY_MSG_CONFIG) {
        v->width = v->c.width;
        v->height = v->c.height;
        v->fresh = 1;
    } else if (v->c.type == EXTDISPLAY_MSG_VIDEO) {
        uint32_t width = 0, height = 0;
        int key = h264_size(data, v->size, &width, &height);
        if (!v->width) return view_fail(v, "video before the streamConfig");
        if (v->fresh && !key) return view_fail(v, "the first video after a streamConfig is not a keyframe");
        if (key && (width != v->width || height != v->height))
            return view_fail(v, "a frame of another size than the streamConfig before it");
        v->fresh = 0;
        v->frames++;
        v->bytes += v->size;
        if (v->acks && view_say(v, EXTDISPLAY_FRAME_SHOWN_JSON) < 0) return -1;
    }
    return 1;
}

/* The next message that is no video; frames before it are of the stream so far. */
static int view_expect(struct viewer *v, enum extdisplay_message type, const char *failure)
{
    int r;
    while ((r = view_next(v, 5000)) > 0 && v->c.type == EXTDISPLAY_MSG_VIDEO && type != EXTDISPLAY_MSG_VIDEO) {}
    return r > 0 && v->c.type == type ? 0 : view_fail(v, failure);
}

static int view_config(struct viewer *v, uint32_t width, uint32_t height, uint32_t fps, const char *failure)
{
    if (view_expect(v, EXTDISPLAY_MSG_CONFIG, failure) < 0) return -1;
    return v->c.codec == EXTDISPLAY_CODEC_H264 && v->c.width == width && v->c.height == height && v->c.fps == fps ? 0 :
        view_fail(v, failure);
}

static int view_screen(struct viewer *v, int on, const char *failure)
{
    return view_expect(v, EXTDISPLAY_MSG_SCREEN_STATE, failure) == 0 && v->c.screen_on == on ? 0 : view_fail(v, failure);
}

static int view_silent(struct viewer *v, const char *failure)
{
    int r = view_next(v, QUIET_MS);
    return !r ? 0 : r < 0 ? -1 : view_fail(v, failure);
}

#define DISPLAY(w, h, scale, fps) "\"pixelsWide\":" #w ",\"pixelsHigh\":" #h ",\"scale\":" #scale ",\"displayMaxFrameRate\":" #fps
#define DISPLAY_CONFIG(w, h, scale, fps) "{\"type\":\"displayConfig\"," DISPLAY(w, h, scale, fps) "}"
#define VIEW_HELLO(more, fps) "{\"type\":\"hello\",\"pv\":3,\"locachy\":1,\"frameAck\":true," more DISPLAY(320, 240, 1.0, fps) \
    ",\"videoCaps\":[{\"codec\":\"h264\"}],\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\",\"touch\"," \
    "\"capsLock\",\"screenState\",\"motion\"]}"
#define RESIZABLE "\"displayConfig\":true,"

static int view_caps(struct viewer *v, int on, const char *failure)
{
    return view_expect(v, EXTDISPLAY_MSG_CAPS_LOCK_STATE, failure) == 0 && v->c.caps_lock == on ? 0 : view_fail(v, failure);
}

/* What answers a hello before the streamConfig: the welcome, then Caps Lock. */
static int view_welcome(struct viewer *v, int resizable)
{
    if (view_expect(v, EXTDISPLAY_MSG_WELCOME, "the hello is not answered by a welcome first") < 0) return -1;
    if (v->c.input_caps != (EXTDISPLAY_INPUT_TOUCH | EXTDISPLAY_INPUT_CAPS_LOCK | EXTDISPLAY_INPUT_SCREEN_STATE |
                            EXTDISPLAY_INPUT_MOTION))
        return view_fail(v, "the welcome does not echo touch, capsLock, screenState and motion");
    if ((memmem(v->data, v->size, "\"displayConfig\":true", 20) != NULL) != resizable)
        return view_fail(v, "the welcome's displayConfig is not what the hello asked for");
    return view_caps(v, 0, "Caps Lock is not said to be off before the streamConfig");
}

/* hello, and what answers it up to the first streamConfig: 60 of the output's 120 pictures for a 60 Hz viewer. */
static int view_start(struct viewer *v)
{
    if (view_say(v, VIEW_HELLO(RESIZABLE, 60)) < 0 || view_welcome(v, 1) < 0) return -1;
    return view_config(v, 320, 240, 60, "the streamConfig is not 320x240 at min(viewer 60, output 120)");
}

static int view_close(struct viewer *v)
{
    v->acks = 0; /* the engine reads no more */
    if (view_say(v, "{\"type\":\"closing\"}") < 0) return -1;
    return view_expect(v, EXTDISPLAY_MSG_CLOSING, "closing is not answered");
}

static int sizes_case(struct viewer *v)
{
    if (view_start(v) < 0 || view_screen(v, 1, "no screenState on after the first streamConfig") < 0) return -1;
    /* The window fills with two frames of the old size; a new size is answered all the same. */
    while (v->frames < EXTDISPLAY_FRAME_WINDOW)
        if (view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after the streamConfig") < 0) return -1;
    if (view_say(v, DISPLAY_CONFIG(640, 360, 2.0, 60)) < 0 ||
        view_config(v, 640, 360, 60, "a displayConfig is not answered while the frame window is full") < 0 ||
        view_silent(v, "a frame went out beyond the window after a change of size") < 0) return -1;
    if (view_say(v, EXTDISPLAY_FRAME_SHOWN_JSON) < 0 ||
        view_expect(v, EXTDISPLAY_MSG_VIDEO, "an acknowledgement of an old frame does not count after the change") < 0 ||
        view_silent(v, "one frameShown released two frames across the change") < 0) return -1;
    v->acks = 1;
    const char *const shown[] = { EXTDISPLAY_FRAME_SHOWN_JSON, EXTDISPLAY_FRAME_SHOWN_JSON };
    if (view_send(v, shown, COUNT(shown)) < 0) return -1;
    /* The same again, an odd size, and more pictures than the output has. */
    static const struct { const char *ask; uint32_t width, height, fps; const char *failure; } asks[] = {
        { DISPLAY_CONFIG(640, 360, 2.0, 60), 640, 360, 60, "an unchanged displayConfig is not answered" },
        { DISPLAY_CONFIG(333, 201, 1.0, 60), 332, 200, 60, "an odd size is not made even, downwards" },
        { DISPLAY_CONFIG(332, 200, 1.0, 240), 332, 200, OUTPUT_RATE, "the rate is not min(viewer 240, output 120)" },
    };
    for (size_t i = 0; i < COUNT(asks); i++)
        if (view_say(v, asks[i].ask) < 0 || view_config(v, asks[i].width, asks[i].height, asks[i].fps, asks[i].failure) < 0 ||
            view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after an answered displayConfig") < 0) return -1;
    /* Two at once: both are answered, in order, and only the last has pictures. */
    const char *const two[] = { DISPLAY_CONFIG(400, 300, 1.0, 60), DISPLAY_CONFIG(480, 320, 1.0, 60) };
    if (view_send(v, two, COUNT(two)) < 0 || view_config(v, 400, 300, 60, "the first of two displayConfigs is not answered") < 0)
        return -1;
    if (view_next(v, 5000) != 1 || v->c.type != EXTDISPLAY_MSG_CONFIG || v->c.width != 480 || v->c.height != 320)
        return view_fail(v, "the second of two displayConfigs is not answered right after the first");
    return view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after two displayConfigs") < 0 ? -1 : view_close(v);
}

static int input_case(struct viewer *v)
{
    char press[BTN_TASK - BTN_LEFT + 1][96], pointer[96], scroll[2][160];
    const char *batch[COUNT(press) + 4];
    size_t n = 0;
    v->acks = 1;
    if (view_start(v) < 0 || view_screen(v, 1, "no screenState on after the first streamConfig") < 0) return -1;
    if (extdisplay_pointer_input_json(pointer, sizeof pointer, NULL, 0.5, 0.5, 0, 0, 0) < 0 ||
        extdisplay_scroll_json(scroll[0], sizeof scroll[0], NULL, -15, 30, EXTDISPLAY_PHASE_UPDATE, EXTDISPLAY_SOURCE_WHEEL) < 0 ||
        extdisplay_scroll_json(scroll[1], sizeof scroll[1], NULL, 0, -2.5, EXTDISPLAY_PHASE_UPDATE, EXTDISPLAY_SOURCE_FINGER) < 0)
        return view_fail(v, "cannot format input");
    const char *const toggle = EXTDISPLAY_CAPS_LOCK_TOGGLE_JSON;
    if (view_say(v, toggle) < 0 || view_caps(v, 1, "capsLockToggle does not turn Caps Lock on") < 0 ||
        view_say(v, toggle) < 0 || view_caps(v, 0, "a second capsLockToggle does not turn it off") < 0) return -1;
    batch[n++] = pointer;
    /* Two wheel steps up and one to the right, then a finger's two and a half pixels down. */
    batch[n++] = scroll[0];
    batch[n++] = scroll[1];
    batch[n++] = "{\"type\":\"motion\",\"dx\":-12.5,\"dy\":3}";
    for (unsigned i = 0; i < COUNT(press); i++) {
        if (extdisplay_button_json(press[i], sizeof press[i], BTN_LEFT + i, 1, 0.5, 0.5) < 0)
            return view_fail(v, "cannot format input");
        batch[n++] = press[i];
    }
    return view_send(v, batch, n) < 0 ? -1 : view_close(v);
}

static int hold_say(struct viewer *v, const char *line)
{
    return base_packet_send(v->hold, line, strlen(line), NULL, 0, 0) == 0 ? 0 : view_fail(v, "the engine dropped the display hold");
}

static int lock_case(struct viewer *v)
{
    char press[96], key[160], pointer[96];
    v->acks = 1;
    if (extdisplay_button_json(press, sizeof press, BTN_LEFT, 1, 0.5, 0.5) < 0 ||
        extdisplay_pointer_input_json(pointer, sizeof pointer, NULL, 0.25, 0.25, 0, 0, 0) < 0 ||
        extdisplay_key_json(key, sizeof key, 1, 30, 97, 0, 0, 1) < 0) return view_fail(v, "cannot format input");
    if (view_say(v, VIEW_HELLO(RESIZABLE, 60)) < 0 || view_silent(v, "an answer before the display is ready") < 0 ||
        hold_say(v, "ready") < 0 || view_silent(v, "an answer before it is known whether the computer is locked") < 0 ||
        hold_say(v, "locked") < 0 || view_welcome(v, 1) < 0 ||
        view_config(v, 320, 240, 60, "no streamConfig while locked") < 0 ||
        view_screen(v, 0, "a locked computer does not say that its screen is off") < 0 ||
        view_silent(v, "a locked computer showed something") < 0) return -1;
    /* A new size is answered while locked; its picture comes with the unlocking. */
    if (view_say(v, DISPLAY_CONFIG(400, 300, 1.0, 60)) < 0 ||
        view_config(v, 400, 300, 60, "no answer to a displayConfig while locked") < 0 ||
        view_silent(v, "a locked computer showed something of the new size") < 0 || hold_say(v, "unlocked") < 0 ||
        view_screen(v, 1, "the unlocking is not said") < 0 || view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after the unlocking") < 0)
        return -1;
    /* A key and a button held when it is locked are let go; what comes then is dropped. */
    const char *const held[] = { key, press, "{\"type\":\"ping\",\"t\":1}" };
    const char *const locked[] = { pointer, key, press, EXTDISPLAY_CAPS_LOCK_TOGGLE_JSON };
    if (view_send(v, held, COUNT(held)) < 0 || view_expect(v, EXTDISPLAY_MSG_PONG, "no pong") < 0 || hold_say(v, "locked") < 0 ||
        view_screen(v, 0, "the locking is not said") < 0 || view_send(v, locked, COUNT(locked)) < 0 ||
        view_silent(v, "a frame went out after the locking, or Caps Lock was toggled") < 0 || hold_say(v, "unlocked") < 0 ||
        view_screen(v, 1, "the second unlocking is not said") < 0) return -1;
    v->fresh = 1; /* a keyframe, as after a streamConfig */
    return view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after the second unlocking") < 0 ? -1 : view_close(v);
}

/* More than 60 a second when both ends do, and never more than was agreed. */
static int rate_case(struct viewer *v)
{
    int64_t times[70] = { 0 };
    v->acks = 1;
    if (view_say(v, VIEW_HELLO(RESIZABLE, 240)) < 0 || view_welcome(v, 1) < 0 ||
        view_config(v, 320, 240, OUTPUT_RATE, "the streamConfig is not at min(viewer 240, output 120)") < 0 ||
        view_screen(v, 1, "no screenState on after the first streamConfig") < 0) return -1;
    int64_t first = base_monotonic_ms();
    for (;;) {
        if (view_expect(v, EXTDISPLAY_MSG_VIDEO, "the stream stopped before 70 frames came within a second") < 0) return -1;
        int64_t now = base_monotonic_ms(), *slot = &times[v->frames % COUNT(times)];
        if (v->frames > (now - first) * OUTPUT_RATE / 1000 + 4) return view_fail(v, "more frames than the streamConfig's rate");
        if (*slot && now - *slot < 1000) return view_close(v);
        *slot = now;
    }
}

static int unnegotiated_case(struct viewer *v)
{
    if (view_say(v, VIEW_HELLO("", 60)) < 0 || view_welcome(v, 0) < 0) return -1;
    return view_say(v, DISPLAY_CONFIG(640, 360, 2.0, 60));
}

/* The last message of a view that ends for want of a desktop: a message this side has no name for. */
static int view_unavailable(struct viewer *v, const char *reason)
{
    char expected[96];
    int n = snprintf(expected, sizeof expected, "{\"type\":\"unavailable\",\"reason\":\"%s\"}", reason);
    v->acks = 0; /* the engine reads no more */
    if (view_expect(v, EXTDISPLAY_MSG_UNKNOWN, "the viewer is not told why there is no desktop") < 0) return -1;
    if (v->size != (size_t)n || memcmp(v->data, expected, v->size)) return view_fail(v, "the viewer is told another reason");
    char extra;
    return wait_event(&v->deadline, v->fd, POLLIN) == 0 && recv(v->fd, &extra, 1, 0) == 0 ? 0 :
        view_fail(v, "the stream did not end after unavailable");
}

static int stopped_case(struct viewer *v)
{
    v->acks = 1;
    if (hold_say(v, "ready") < 0 || hold_say(v, "unlocked") < 0 || view_start(v) < 0 ||
        view_screen(v, 1, "no screenState on after the first streamConfig") < 0) return -1;
    return hold_say(v, "stopped") < 0 ? -1 : view_unavailable(v, "stopped");
}

static int gaming_case(struct viewer *v)
{
    /* Wait for the hello to be read before the hold can end the stream. */
    const char *const hello[] = { VIEW_HELLO(RESIZABLE, 60), "{\"type\":\"ping\",\"t\":1}" };
    if (view_send(v, hello, COUNT(hello)) < 0 || view_expect(v, EXTDISPLAY_MSG_PONG, "no pong before gaming") < 0 ||
        hold_say(v, "gaming") < 0) return -1;
    return view_unavailable(v, "gaming");
}

static int panel_ask(struct viewer *v)
{
    return base_packet_send(v->panel, "stats", 5, NULL, 0, 0) == 0 ? 0 : view_fail(v, "the engine dropped a panel that reads");
}

/* The panel's next line is expected, or begins with it when rest is given (what follows). */
static int panel_line(struct viewer *v, const char *expected, long long *rest, const char *failure)
{
    char line[160], *end;
    ssize_t n = wait_event(&v->deadline, v->panel, POLLIN) == 0 ? recv(v->panel, line, sizeof line - 1, 0) : -1;
    size_t size = strlen(expected);
    line[n > 0 ? n : 0] = '\0';
    if (n <= 0 || strncmp(line, expected, size) || (!rest && line[size])) return view_fail(v, failure);
    if (!rest) return 0;
    *rest = strtoll(line + size, &end, 10);
    return end > line + size && !*end ? 0 : view_fail(v, failure);
}

static int no_wayland_case(struct viewer *v)
{
    if (view_say(v, VIEW_HELLO(RESIZABLE, 60)) < 0 || hold_say(v, "ready") < 0 || hold_say(v, "unlocked") < 0 ||
        view_unavailable(v, "stopped") < 0) return -1;
    return v->panel < 0 ? 0 : panel_line(v, "state stopped", NULL, "the panel is not told the desktop could not start");
}

/* The line of counters: what was agreed on, every frame so far (all have come here: the window is
 * full), and the delay: at least ms, or -1 while nothing is acknowledged. */
static int panel_stats(struct viewer *v, const char *agreed, int ms, const char *failure)
{
    char line[160];
    long long delay = 0;
    snprintf(line, sizeof line, "stats %s %u %llu ", agreed, v->frames, (unsigned long long)(v->bytes / 1000));
    if (panel_line(v, line, &delay, failure) < 0) return -1;
    return ms < 0 ? delay == -1 ? 0 : view_fail(v, "a delay before the first frameShown") :
        delay >= ms && delay < 15000 ? 0 : view_fail(v, "the delay is not from the picture's capture to its frameShown");
}

/* How often the engine has slept, and so been woken. */
static long view_sleeps(struct viewer *v)
{
    static const char key[] = "\nvoluntary_ctxt_switches:";
    char path[48], text[8192] = "";
    snprintf(path, sizeof path, "/proc/%d/status", (int)v->engine);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && base_read_regular_fd(fd, text, sizeof text) < 0) text[0] = '\0';
    base_close(fd);
    const char *at = strstr(text, key);
    return at ? strtol(at + sizeof key - 1, NULL, 10) : -1;
}

static int panel_case(struct viewer *v)
{
    static const char small[] = "320 240 1000 60 h264 software", large[] = "640 360 2000 60 h264 software";
    if (panel_ask(v) < 0 || hold_say(v, "ready") < 0 || hold_say(v, "locked") < 0 || view_start(v) < 0 ||
        view_screen(v, 0, "a locked computer does not say that its screen is off") < 0 ||
        panel_stats(v, small, -1, "the first streamConfig, or the question before it, is not answered by one line") < 0 ||
        panel_line(v, "state locked", NULL, "the panel is not told after the first streamConfig that the computer is locked") < 0)
        return -1;
    long slept = view_sleeps(v);
    if (view_silent(v, "a locked computer showed something") < 0) return -1;
    if (slept < 0 || view_sleeps(v) - slept > 3)
        return view_fail(v, "the engine is woken with nothing to show and a panel that does not ask");
    if (hold_say(v, "unlocked") < 0 || view_screen(v, 1, "the unlocking is not said") < 0 ||
        panel_line(v, "state shown", NULL, "the panel is not told of the unlocking") < 0) return -1;
    /* The viewer's window is hidden: nothing is acknowledged, and in that state the size changes. */
    while (v->frames < EXTDISPLAY_FRAME_WINDOW)
        if (view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after the unlocking") < 0) return -1;
    if (panel_ask(v) < 0 || panel_stats(v, small, -1, "the counters are not the frames and bytes sent") < 0 ||
        view_silent(v, "a frame went out beyond the window") < 0 || view_say(v, DISPLAY_CONFIG(640, 360, 2.0, 60)) < 0 ||
        view_config(v, 640, 360, 60, "a displayConfig is not answered while the window is full") < 0 ||
        panel_stats(v, large, -1, "a later streamConfig is not told to the panel") < 0 ||
        view_silent(v, "a frame of the new size went out beyond the window") < 0) return -1;
    /* Shown again: the picture is of the new size, and the first had waited through both silences. */
    if (view_say(v, EXTDISPLAY_FRAME_SHOWN_JSON) < 0 ||
        view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video of the new size once a frame is acknowledged") < 0 ||
        panel_ask(v) < 0 || panel_stats(v, large, 2 * QUIET_MS, "the counters do not run on across a change of size") < 0)
        return -1;
    /* Only a change is told; what is not a question is not answered. */
    if (base_packet_send(v->panel, "status", 6, NULL, 0, 0) < 0 || hold_say(v, "unlocked") < 0 || hold_say(v, "locked") < 0 ||
        view_screen(v, 0, "the locking is not said") < 0 ||
        panel_line(v, "state locked", NULL, "the panel is not told of the locking, or of something else first") < 0 ||
        hold_say(v, "unlocked") < 0 || view_screen(v, 1, "the second unlocking is not said") < 0 ||
        panel_line(v, "state shown", NULL, "the panel is not told of the second unlocking") < 0) return -1;
    base_close(v->panel);
    v->panel = -1;
    v->acks = 1;
    const char *const shown[] = { EXTDISPLAY_FRAME_SHOWN_JSON, EXTDISPLAY_FRAME_SHOWN_JSON };
    if (view_send(v, shown, COUNT(shown)) < 0 || view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after the panel has gone") < 0 ||
        view_expect(v, EXTDISPLAY_MSG_VIDEO, "the video stops after the panel has gone") < 0) return -1;
    return view_close(v);
}

/* A panel that asks and never reads is dropped once its end is full. */
static int deaf_case(struct viewer *v)
{
    const struct iovec ask = { (void *)"stats", 5 };
    const struct base_packet_spec spec = { .max_bytes = 5, .deadline = &v->deadline };
    v->acks = 1;
    if (view_start(v) < 0 || view_screen(v, 1, "no screenState on after the first streamConfig") < 0) return -1;
    while (base_packet_sendv(v->panel, &ask, 1, NULL, 0, &spec) == 0) {}
    if (errno != EPIPE && errno != ECONNRESET) return view_fail(v, "a panel that does not read is not dropped");
    if (view_expect(v, EXTDISPLAY_MSG_VIDEO, "no video after a panel that does not read") < 0 ||
        view_expect(v, EXTDISPLAY_MSG_VIDEO, "the video stops after a panel that does not read") < 0) return -1;
    return view_close(v);
}

static int gone_case(struct viewer *v)
{
    return view_start(v) < 0 ? -1 : shutdown(v->fd, SHUT_WR) == 0 ? 0 : view_fail(v, "cannot end the stream");
}

static const struct {
    const char *description, *log;
    int (*run)(struct viewer *);
    int flags, status; /* HOLD, PANEL, NO_WAYLAND */
    const char *malformed; /* without run: sent once the stream runs, and refused */
} view_cases[] = {
    { "--stream: every displayConfig is answered in order by one streamConfig, then a keyframe of that size and none of "
      "the old; the frame window runs on across it; 60 pictures of a 120 Hz output for a 60 Hz viewer", NULL, sizes_case, 0, 0, NULL },
    { "--stream: Caps Lock toggled and answered; scrolling in Wayland's directions; motion and the eight mouse buttons, let go "
      "at the end", "synthetic input: pointer=1 button=8 scroll=2 touch=0 key=0 cancel=0 motion=1 released=8\n"
      "synthetic scroll: right=15 down=-27.5 steps right=1 down=-2\n", input_case, 0, 0, NULL },
    { "--stream: nothing before the display is ready; locked it shows nothing, takes no input and lets go what was held",
      "synthetic input: pointer=0 button=1 scroll=0 touch=0 key=1 cancel=0 motion=0 released=2\n", lock_case, HOLD, 0, NULL },
    { "--stream: above 60 pictures a second, never above the agreed rate", NULL, rate_case, 0, 0, NULL },
    { "--stream: a displayConfig that was not negotiated ends the view with the reason",
      "Receiver sent displayConfig without negotiating it\n", unnegotiated_case, 0, 1, NULL },
    { "--stream: the end of the shared display ends the view with the reason",
      "The shared display has ended or cannot start\n", stopped_case, HOLD, 1, NULL },
    { "--stream: failure to open the shared display tells the viewer and the panel it stopped",
      "Cannot connect to the host Wayland display\n", no_wayland_case, HOLD | PANEL | NO_WAYLAND, 1, NULL },
    { "--stream: an exclusive gaming session is reported before the view starts",
      "An exclusive gaming session has this computer\n", gaming_case, HOLD, 1, NULL },
    { "--control: the panel is told the counters after every streamConfig and when it asks, and each change of the lock; it "
      "wakes nothing by itself, also while the viewer's window is hidden and changes its size; the view outlives it",
      NULL, panel_case, HOLD | PANEL, 0, NULL },
    { "--control: a panel that does not read is dropped, and the view goes on", NULL, deaf_case, PANEL, 0, NULL },
    { "--stream: the end of the stream ends the engine",
      "Test Mac sees this computer: 320x240 at 60 a second\n", gone_case, 0, 0, NULL },
#define REFUSED(what, message) { "--stream: refused: " what, "Invalid displayConfig from the receiver\n", NULL, 0, 1, message }
    REFUSED("a displayConfig without a height",
            "{\"type\":\"displayConfig\",\"pixelsWide\":640,\"scale\":1.0,\"displayMaxFrameRate\":60}"),
    REFUSED("a displayConfig of no width", DISPLAY_CONFIG(0, 360, 1.0, 60)),
    REFUSED("a displayConfig of a scale out of range", DISPLAY_CONFIG(640, 360, 4.5, 60)),
    REFUSED("a displayConfig of no pictures", DISPLAY_CONFIG(640, 360, 1.0, 0)),
    REFUSED("a displayConfig with text for a number", DISPLAY_CONFIG("640", 360, 1.0, 60)),
#undef REFUSED
    { "--stream: refused: a mouse button after the eighth", "Malformed or unserviceable receiver frame\n", NULL, 0, 1,
      "{\"type\":\"button\",\"button\":280,\"state\":1,\"x\":0.5,\"y\":0.5}" },
};

static int view_case(char *binary, size_t kind)
{
    char rate[16], log[8192] = "";
    int status = -1, raw;
    int flags = view_cases[kind].flags;
    struct viewer v = { .hold = -1, .panel = -1, .log_fd = memfd_create("extdisplay-sender-test-log", MFD_CLOEXEC) };
    struct { char *option; int wanted, type, *mine, theirs; char fd[16]; } ends[] = {
        { "--stream", 1, SOCK_STREAM, &v.fd, -1, "" },
        { "--hold", flags & HOLD, SOCK_SEQPACKET, &v.hold, -1, "" },
        { "--control", flags & PANEL, SOCK_SEQPACKET, &v.panel, -1, "" },
    };
    char *argv[7 + 2 * COUNT(ends)] = { binary, "--viewer", "Test Mac", "--sw" };
    size_t used = 4;
    if (!(flags & NO_WAYLAND)) {
        snprintf(rate, sizeof rate, "%d", OUTPUT_RATE);
        argv[used++] = "--synthetic-rate";
        argv[used++] = rate;
    }
    for (size_t i = 0; i < COUNT(ends); i++) {
        int pair[2];
        if (!ends[i].wanted) continue;
        if (v.log_fd < 0 || socketpair(AF_UNIX, ends[i].type, 0, pair) < 0) {
            perror("set up a --stream case");
            return -1;
        }
        (void)fcntl(*ends[i].mine = pair[0], F_SETFD, FD_CLOEXEC);
        snprintf(ends[i].fd, sizeof ends[i].fd, "%d", ends[i].theirs = pair[1]);
        argv[used++] = ends[i].option;
        argv[used++] = ends[i].fd;
    }
    const struct base_child_setup setup = {
        .fd = { BASE_CHILD_NULL, v.log_fd, v.log_fd }, .flags = BASE_CHILD_GROUP,
        .env_name = flags & NO_WAYLAND ? "WAYLAND_DISPLAY" : NULL, .env_value = "/dev/null/wayland-0",
    };
    v.deadline = (struct base_deadline){ CLOCK_MONOTONIC, base_monotonic_ms() + 15000 };
    v.engine = base_child_spawn(NULL, argv, &setup);
    for (size_t i = 0; i < COUNT(ends); i++) base_close(ends[i].theirs);
    if (v.engine < 0) v.failure = "cannot spawn the engine";
    else if (view_cases[kind].run) (void)view_cases[kind].run(&v);
    else if (view_start(&v) == 0) (void)view_say(&v, view_cases[kind].malformed);
    if (v.engine > 0 && base_child_wait(v.engine, 3000, BASE_CHILD_GROUP, &raw) == 0)
        status = WIFEXITED(raw) ? WEXITSTATUS(raw) : WIFSIGNALED(raw) ? 128 + WTERMSIG(raw) : -1;
    if (lseek(v.log_fd, 0, SEEK_SET) < 0 || base_read_regular_fd(v.log_fd, log, sizeof log) < 0)
        view_fail(&v, "cannot read the engine's output");
    if (status != view_cases[kind].status) view_fail(&v, "unexpected exit status of the engine");
    if (view_cases[kind].log && !strstr(log, view_cases[kind].log))
        view_fail(&v, "the engine's output lacks the expected line");
    close(v.fd);
    base_close(v.hold);
    base_close(v.panel);
    close(v.log_fd);
    if (v.failure) {
        fprintf(stderr, "FAIL %s: %s (engine exit %d)\n%s", view_cases[kind].description, v.failure, status, log);
        return -1;
    }
    printf("PASS %s\n", view_cases[kind].description);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "Usage: %s PATH-TO-LOCACHY-EXTDISPLAY-SEND\n", argv[0]); return 2; }
    /* An inherited socket would bypass the Wayland pathname in the failure case. */
    if (unsetenv("WAYLAND_SOCKET") < 0) { perror("FAIL cannot clear WAYLAND_SOCKET"); return 1; }
    if (setenv("LOCACHY_LANG", "C", 1) < 0 || signal(SIGPIPE, SIG_IGN) == SIG_ERR || extdisplay_broker_tls_init() < 0) {
        fputs("FAIL cannot initialize test TLS server\n", stderr);
        return 1;
    }
    int r = run_case(argv[1], CODE, NULL, NULL);
    if (peer_case(argv[1]) < 0) { fputs("FAIL persistent peer scenario\n", stderr); r = -1; }
    for (size_t i = WRONG; i <= STOP_HELD; i++)
        if (run_case(argv[1], i, NULL, NULL) < 0) r = -1;
    /* Receiver-paced frames; the cases above (no frameAck in hello) keep today's pacing. */
    for (size_t i = PACED; i <= UNASKED; i++)
        if (run_case(argv[1], i, NULL, NULL) < 0) r = -1;
    if (pairing_cases(argv[1]) < 0) r = -1;
    for (size_t i = 0; i < COUNT(view_cases); i++) if (view_case(argv[1], i) < 0) r = -1;
    return r < 0;
}
