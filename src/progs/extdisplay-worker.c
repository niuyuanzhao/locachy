/*
 * extdisplay-worker: the extended-display receiver's untrusted half (extdisplay-ipc.h).
 * It alone reads the paired stream: framing, JSON and video (distribution
 * FFmpeg, extdisplay-decode.c). It runs as nobody with no groups, no new
 * privileges, a Landlock ruleset that grants no path, resource limits and a
 * seccomp filter against new sockets, processes and signals; it refuses to
 * run without them. Pictures go to extdisplay as sealed memfds, one in flight; a
 * newer picture replaces an unsent one, never queues behind it. Every video
 * message is answered with one frameShown, in order, once extdisplay acknowledged
 * its picture (FRAME_ACK after the page flip, or after dropping it) or the picture
 * was dropped here (decode failure, replaced, new streamConfig).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extdisplay-ipc.h"
#include "extdisplay-decode.h"
#include "sandbox.h"
#include "session.h"
#include <arpa/inet.h>
#include <linux/seccomp.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#define TX_MAX (256u * 1024u)
#define MOTION_SHED (32u * 1024u) /* pending bytes above which motion is dropped */
#define DECODE_ERRORS_MAX 5        /* consecutive recoverable decode errors before failing */
#define TIMEOUT_S 8.0      /* nothing from the peer: it is gone */
#define PING_S 2.0         /* OpenDisplay's cadence */
#define FLUSH_MS 100       /* a cancel is written within this, or the stream closes */

static struct {
    struct extdisplay_decoder *decoder;
    struct extdisplay_parser parser;
    unsigned char tx[TX_MAX];
    size_t tx_start, tx_end;
    double last_rx, last_ping;
    enum { WAIT_HELLO, WAIT_WELCOME, WAIT_CAPS, WAIT_CONFIG, STREAMING, RELEASE_PENDING, WAIT_DROP } phase;
    int frame_pending, dmabuf_off;
    int pending_caps, pending_screen; /* latest unsent Caps Lock and sender screen state: -1/0/1 */
    int decode_errors;
    struct dmabuf_slots {
        unsigned char busy[EXTDISPLAY_DMABUF_SLOTS], exported[EXTDISPLAY_DMABUF_SLOTS];
        int ready, sent;
        uint64_t seq; /* the video message whose picture is in the ready slot, or 0 */
    } slots;
    /* Receiver pacing (EXTDISPLAY_FRAME_WINDOW): video messages received, frameShown
     * sent, and the message whose picture the decoder holds (decoded) or the
     * frontend has not acknowledged yet (flight, while frame_pending); 0: none.
     * A message no picture holds was presented or dropped. */
    struct { uint64_t received, shown, decoded, flight; } seq;
    uint32_t width, height;
    unsigned hw_caps;
    uint32_t offer_caps, input_caps;
} session = { .pending_caps = -1, .pending_screen = -1, .slots = { .ready = -1, .sent = -1 } };

static const char *fail_reason = "unknown";

/* m to extdisplay with nfds descriptors, closed here after the send attempt. */
static int ipc_out(struct extdisplay_ipc *m, const int *fds, unsigned nfds)
{
    if (nfds > EXTDISPLAY_DMABUF_MAX_PLANES) { errno = EINVAL; return -1; }
    m->magic = EXTDISPLAY_IPC_MAGIC;
    int rc = base_packet_send(EXTDISPLAY_IPC_FD, m, sizeof *m, fds, nfds, MSG_DONTWAIT);
    int error = errno;
    for (unsigned i = 0; i < nfds; i++) if (fds[i] >= 0) close(fds[i]);
    errno = error;
    return rc;
}

static int status(uint32_t op, const char *reason)
{
    struct extdisplay_ipc m = { .op = op };
    if (op == EXTDISPLAY_IPC_READY) {
        m.width = (extdisplay_decoder_available(EXTDISPLAY_CODEC_H264) ? 1u : 0u) |
                  (extdisplay_decoder_available(EXTDISPLAY_CODEC_HEVC) ? 2u : 0u) |
                  ((session.hw_caps & 7u) << 2);
    } else if (op == EXTDISPLAY_IPC_ACTIVE) {
        m.width = session.input_caps;
    } else if (op == EXTDISPLAY_IPC_FAILED && reason && reason[0]) {
        size_t len = strlen(reason);
        if (len > EXTDISPLAY_IPC_TEXT) len = EXTDISPLAY_IPC_TEXT;
        memcpy(m.text, reason, len);
        m.length = (uint32_t)len;
    }
    return ipc_out(&m, NULL, 0);
}

/* The sender's latest absolute states (Caps Lock, its screen), for the
 * frontend. Only the newest value of each is kept: every message is absolute,
 * so a later state replaces an unsent one and the frontend ends on the sender's
 * final state. strict: they must go now (before ACTIVE), or the stream fails,
 * as ACTIVE itself must. */
static int flush_pending(int strict)
{
    const struct { int *value; uint32_t op; } latest[] = {
        { &session.pending_caps, EXTDISPLAY_IPC_CAPS_LOCK_STATE },
        { &session.pending_screen, EXTDISPLAY_IPC_SCREEN_STATE },
    };
    for (size_t i = 0; i < sizeof latest / sizeof latest[0]; i++) {
        if (*latest[i].value < 0) continue;
        struct extdisplay_ipc m = { .op = latest[i].op, .width = (uint32_t)*latest[i].value };
        if (ipc_out(&m, NULL, 0) == 0) {
            *latest[i].value = -1;
            continue;
        }
        if (!strict && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        fail_reason = "frontend-err";
        return -1;
    }
    return 0;
}

static int enqueue(const void *data, size_t n)
{
    uint32_t length = htonl((uint32_t)n);
    size_t pending = session.tx_end - session.tx_start;
    if (!n || n > EXTDISPLAY_CONTROL_MAX || n + sizeof length > sizeof session.tx - pending) {
        fail_reason = "tx-overflow";
        return -1;
    }
    if (session.tx_start) {
        memmove(session.tx, session.tx + session.tx_start, pending);
        session.tx_start = 0;
    }
    memcpy(session.tx + pending, &length, sizeof length);
    memcpy(session.tx + pending + sizeof length, data, n);
    session.tx_end = pending + sizeof length + n;
    return 0;
}

static int flush(void)
{
    while (session.tx_start < session.tx_end) {
        ssize_t n = send(EXTDISPLAY_TRANSPORT_FD, session.tx + session.tx_start, session.tx_end - session.tx_start,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n <= 0) { fail_reason = "tx-write-err"; return -1; }
        session.tx_start += (size_t)n;
    }
    session.tx_start = session.tx_end = 0;
    return 0;
}

static int send_cancel(void)
{
    char cancel[64];
    if (session.phase == WAIT_HELLO) return 0; /* nothing can have been sent */
    if (enqueue(cancel, (size_t)extdisplay_cancel_json(cancel, sizeof cancel)) != 0) return -1;
    double deadline = base_monotonic() + FLUSH_MS / 1000.0;
    while (session.tx_start < session.tx_end) {
        if (flush() < 0) return -1;
        if (session.tx_start == session.tx_end) break;
        int left = (int)((deadline - base_monotonic()) * 1000);
        struct pollfd p = { EXTDISPLAY_TRANSPORT_FD, POLLOUT, 0 };
        if (left <= 0 || (poll(&p, 1, left) < 0 && errno != EINTR)) {
            fail_reason = "tx-write-err";
            return -1;
        }
    }
    return 0;
}

/* One frameShown per video message, in order: every message older than the
 * oldest one a picture still stands for is done (presented or dropped). Never
 * skipped, never sent before that. */
static int frames_shown(void)
{
    const uint64_t held[] = { session.seq.decoded, session.slots.seq, session.frame_pending ? session.seq.flight : 0 };
    uint64_t done = session.seq.received;
    for (size_t i = 0; i < sizeof held / sizeof held[0]; i++)
        if (held[i] && held[i] <= done) done = held[i] - 1;
    for (; session.seq.shown < done; session.seq.shown++)
        if (enqueue(EXTDISPLAY_FRAME_SHOWN_JSON, sizeof EXTDISPLAY_FRAME_SHOWN_JSON - 1) < 0) return -1;
    return 0;
}

static int prepare_dmabuf_slot(void)
{
    if (session.dmabuf_off || !session.decoder) return 0;
    int slot = session.slots.ready;
    /* Defensive guard: never write into a slot owned by the frontend. */
    if (slot >= 0 && session.slots.busy[slot]) {
        slot = session.slots.ready = -1;
        session.slots.seq = 0;
    }
    for (int s = 0; slot < 0 && s < (int)EXTDISPLAY_DMABUF_SLOTS; s++)
        if (!session.slots.busy[s]) slot = s;
    if (slot < 0) return -1; /* all slots currently owned by frontend; wait for ACK */
    if (extdisplay_decoder_prepare_dmabuf(session.decoder, (uint32_t)slot) <= 0) {
        session.slots.ready = -1;
        session.slots.seq = 0;
        return 0;
    }
    /* The decoder's picture moved into the slot, replacing any older one there. */
    session.slots.ready = slot;
    session.slots.seq = session.seq.decoded;
    session.seq.decoded = 0;
    return 1;
}

/* Send the ready dma-buf slot (exporting PRIME fds once) or fall back to CPU memfd. */
static int send_latest(void)
{
    if (session.frame_pending) return 0;
    struct extdisplay_ipc m;
    int fds[EXTDISPLAY_DMABUF_MAX_PLANES];
    unsigned nfds = 0;
    int slot = -1;
    uint64_t picture = 0; /* the video message it stands for (0: one already done) */
    if (!session.dmabuf_off) {
        if (session.slots.ready < 0 &&
            (!extdisplay_decoder_size(session.decoder, NULL, NULL) || prepare_dmabuf_slot() < 0)) return 0;
        slot = session.slots.ready;
        if (slot >= 0) {
            struct extdisplay_dmabuf info = { .slot = (uint32_t)slot,
                .generation = extdisplay_decoder_dmabuf_gen(session.decoder) };
            if (!info.generation) {
                session.slots.ready = -1;
                session.slots.seq = 0;
                return 0;
            }
            if (!session.slots.exported[slot]) {
                for (unsigned i = 0; i < EXTDISPLAY_DMABUF_MAX_PLANES; i++) fds[i] = -1;
                if (extdisplay_decoder_export_slot(session.decoder, (uint32_t)slot, fds, &info) <= 0 ||
                    info.num_objects < 1 || info.num_objects > EXTDISPLAY_DMABUF_MAX_PLANES) {
                    for (unsigned i = 0; i < EXTDISPLAY_DMABUF_MAX_PLANES; i++)
                        if (fds[i] >= 0) close(fds[i]);
                    session.dmabuf_off = 1;
                    session.slots = (struct dmabuf_slots){ .ready = -1, .sent = -1 };
                    slot = -1;
                } else nfds = info.num_objects;
            }
            if (slot >= 0) {
                m = (struct extdisplay_ipc){ .op = EXTDISPLAY_IPC_DMABUF, .width = session.width,
                                             .height = session.height, .length = sizeof info };
                memcpy(m.text, &info, sizeof info);
                picture = session.slots.seq;
                goto send;
            }
        }
    }
    uint32_t w, h;
    size_t size;
    if (!extdisplay_decoder_size(session.decoder, &w, &h)) return 0;
    if (extdisplay_dimensions(w, h, &size) < 0) return -1;
    int fd = memfd_create("extdisplay-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    uint32_t *dest = ftruncate(fd, (off_t)size) == 0
                         ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (dest == MAP_FAILED) { close(fd); return -1; }
    (void)madvise(dest, size, MADV_HUGEPAGE);
    int rendered = extdisplay_decoder_render(session.decoder, dest);
    picture = session.seq.decoded; /* the decoder no longer holds it: shown or dropped */
    session.seq.decoded = 0;
    munmap(dest, size);
    if (rendered < 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) < 0) {
        close(fd);
        return -1;
    }
    m = (struct extdisplay_ipc){ .op = EXTDISPLAY_IPC_FRAME, .width = w, .height = h, .bytes = size };
    fds[0] = fd;
    nfds = 1;
send:
    if (ipc_out(&m, fds, nfds) < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    session.frame_pending = 1;
    session.seq.flight = picture; /* done when the frontend acknowledges it */
    if (slot >= 0) {
        if (nfds) session.slots.exported[slot] = 1;
        session.slots.busy[slot] = 1;
        session.slots.sent = slot;
        session.slots.ready = -1;
        session.slots.seq = 0;
    }
    return 0;
}

static int receive(void *unused, const unsigned char *data, size_t n)
{
    (void)unused;
    struct extdisplay_control c;
    /* A held host's request can cross activation. The broker already chose it. */
    if (n == sizeof EXTDISPLAY_REQUEST_JSON - 1 && memcmp(data, EXTDISPLAY_REQUEST_JSON, n) == 0) return 0;
    if (session.phase == WAIT_HELLO || extdisplay_control_parse(data, n, &c) < 0) goto parse_err;
    switch (c.type) {
    case EXTDISPLAY_MSG_WELCOME:
        if (session.phase != WAIT_WELCOME) goto parse_err;
        session.input_caps = session.offer_caps & c.input_caps;
        session.phase = (session.input_caps & EXTDISPLAY_INPUT_CAPS_LOCK) ? WAIT_CAPS : WAIT_CONFIG;
        break;
    case EXTDISPLAY_MSG_CAPS_LOCK_STATE:
        if (session.phase < WAIT_CAPS || !(session.input_caps & EXTDISPLAY_INPUT_CAPS_LOCK)) goto parse_err;
        if (session.phase == WAIT_CAPS) session.phase = WAIT_CONFIG;
        session.pending_caps = c.caps_lock;
        return session.phase == STREAMING ? flush_pending(0) : 0;
    case EXTDISPLAY_MSG_SCREEN_STATE: /* negotiated, after streamConfig */
        if (session.phase != STREAMING || !(session.input_caps & EXTDISPLAY_INPUT_SCREEN_STATE)) goto parse_err;
        session.pending_screen = c.screen_on;
        return flush_pending(0);
    case EXTDISPLAY_MSG_RELEASE:
        session.phase = RELEASE_PENDING; /* also valid during startup after hello */
        return 1; /* this is the final frame; the frontend, not the worker, drops the slot */
    case EXTDISPLAY_MSG_CAPS_LOCK_TOGGLE: case EXTDISPLAY_MSG_FRAME_SHOWN:
        goto parse_err; /* receiver-to-sender only */
    case EXTDISPLAY_MSG_CONFIG:
        if (session.phase < WAIT_CONFIG) goto config_err;
        session.phase = WAIT_CONFIG;
        /* Every picture of the old stream is dropped (frames_shown below acknowledges them). */
        session.frame_pending = 0;
        session.decode_errors = 0;
        session.slots = (struct dmabuf_slots){ .ready = -1, .sent = -1 };
        session.seq.decoded = 0;
        extdisplay_decoder_close(session.decoder);
        if (!(session.decoder = extdisplay_decoder_open(c.codec, c.width, c.height))) goto config_err;
        if (session.dmabuf_off) extdisplay_decoder_disable_dmabuf(session.decoder);
        session.width = c.width;
        session.height = c.height;
        /* The Mac's state is with the frontend before ACTIVE opens its input. */
        if (flush_pending(1) < 0) return -1;
        session.phase = STREAMING;
        if (status(EXTDISPLAY_IPC_ACTIVE, NULL) < 0) goto frontend_err;
        return frames_shown();
    case EXTDISPLAY_MSG_VIDEO: {
        if (session.phase != STREAMING) goto parse_err; /* video before streamConfig */
        session.seq.received++;
        int r = extdisplay_decoder_step(session.decoder, data + c.video_offset, n - c.video_offset);
        if (r < 0) {
            /* Dropped: it failed to decode. */
            static const char kf[] = "{\"type\":\"kf\"}";
            if (++session.decode_errors > DECODE_ERRORS_MAX) {
                fail_reason = "video-decode-err";
                return -1;
            }
            if (enqueue(kf, sizeof kf - 1) < 0) return -1;
        } else if (r > 0) {
            /* Its picture replaces an older one the decoder still held (dropped). */
            session.decode_errors = 0;
            session.seq.decoded = session.seq.received;
            if ((session.dmabuf_off || prepare_dmabuf_slot() >= 0) && !session.frame_pending && send_latest() < 0)
                goto frontend_err;
        }
        return frames_shown(); /* without a picture (r == 0) it is done too */
    }
    case EXTDISPLAY_MSG_PING: {
        char pong[64];
        int pn = snprintf(pong, sizeof pong, "{\"type\":\"pong\",\"t\":%lld}", (long long)c.timestamp);
        return enqueue(pong, (size_t)pn);
    }
    case EXTDISPLAY_MSG_CLOSING:
        fail_reason = "peer-closing";
        return -1;
    default:
        break; /* unknown types are ignored (OpenDisplay 6) */
    }
    return 0;
parse_err:
    fail_reason = "parse-err";
    return -1;
config_err:
    fail_reason = "config-err";
    return -1;
frontend_err:
    fail_reason = "frontend-err";
    return -1;
}

int main(void)
{
    int render_fd = fcntl(EXTDISPLAY_RENDER_FD, F_GETFD) >= 0 ? EXTDISPLAY_RENDER_FD : -1;
    const struct { int fd, type; } channels[] = {
        { EXTDISPLAY_IPC_FD, SOCK_SEQPACKET }, { EXTDISPLAY_TRANSPORT_FD, SOCK_STREAM },
    };
    for (size_t i = 0; i < sizeof channels / sizeof channels[0]; i++) {
        int fd = channels[i].fd, flags = fcntl(fd, F_GETFL);
        if (flags < 0 || !base_socket_is(fd, AF_UNIX, channels[i].type) || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
            goto unavailable;
    }
    if (render_fd >= 0 && extdisplay_vaapi_init(render_fd, &session.hw_caps) < 0) {
        close(render_fd);
        render_fd = -1;
    }
#ifndef EXTDISPLAY_WORKER_TEST_NO_SANDBOX
    {
        int hw = render_fd >= 0;
        /* The FFmpeg decoder at 4096x4096 with VA-API/FFmpeg surface pools, the
         * picture and the sealed copy: 2.5 GiB virtual address headroom. VA-API
         * keeps DRM surface fds open. Hardware decode also holds one PRIME fd per
         * GBM scanout slot plus dup'd exports to the frontend, so it gets 256
         * descriptors rather than 64 to avoid EMFILE during slot exports. */
        const struct base_sandbox_limits lim = {
            .as = 2560ul << 20, .nofile = hw ? 256 : 16, .fsize = 64ul << 20, .memlock = RLIM_INFINITY,
        };
#define DENY(call) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_##call, 0, 1), \
                   BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
        /* No new sockets, connections, programs, processes, threads or signals to
         * others: the two inherited AF_UNIX descriptors are all it talks through. */
        struct sock_filter filter[] = {
            DENY(socket), DENY(socketpair), DENY(connect), DENY(bind), DENY(listen),
            DENY(accept), DENY(accept4), DENY(execve), DENY(execveat), DENY(clone), DENY(clone3),
#ifdef SYS_fork
            DENY(fork), DENY(vfork),
#endif
            DENY(ptrace), DENY(kill), DENY(tkill), DENY(tgkill), DENY(pidfd_open),
            DENY(process_vm_readv), DENY(process_vm_writev),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        };
#undef DENY
        if (!getuid() || getuid() != geteuid() || getgid() != getegid() || getgroups(0, NULL) != 0 ||
            prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
            base_sandbox_harden(&lim, filter, sizeof filter / sizeof *filter) < 0) goto unavailable;
    }
#endif
    if (!extdisplay_decoder_available(EXTDISPLAY_CODEC_H264) && !extdisplay_decoder_available(EXTDISPLAY_CODEC_HEVC))
        goto unavailable;
    if (status(EXTDISPLAY_IPC_READY, NULL) < 0) return 1;
    session.last_rx = session.last_ping = base_monotonic();
    int exit_code = 0, transport_ended = 0;
    for (;;) {
        int releasing = session.phase >= RELEASE_PENDING;
        int ipc_want_out = session.phase == RELEASE_PENDING ||
                           (session.phase == STREAMING &&
                            (session.pending_caps >= 0 || session.pending_screen >= 0 ||
                             (!session.frame_pending && (session.slots.ready >= 0 ||
                              (session.dmabuf_off && extdisplay_decoder_size(session.decoder, NULL, NULL))))));
        struct pollfd p[2] = {
            { EXTDISPLAY_IPC_FD, (short)(POLLIN | (ipc_want_out ? POLLOUT : 0)), 0 },
            { releasing ? -1 : EXTDISPLAY_TRANSPORT_FD,
              POLLIN | (session.tx_end > session.tx_start ? POLLOUT : 0), 0 },
        };
        int r = poll(p, 2, releasing ? -1 : transport_ended ? 0 : 100);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 || (p[1].revents & POLLNVAL)) { fail_reason = "transport-poll-err"; break; }
        if (p[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            if (session.phase == WAIT_DROP && (p[0].revents & POLLHUP)) goto done;
            fail_reason = "ipc-poll-err";
            break;
        }
        transport_ended |= !!(p[1].revents & (POLLHUP | POLLERR));
        if ((releasing || !transport_ended) && (p[0].revents & POLLIN)) {
            for (int count = 0; count < 128; count++) {
                struct extdisplay_ipc m;
                /* recv, not recvmsg: a descriptor from the frontend is never taken. */
                ssize_t n = recv(EXTDISPLAY_IPC_FD, &m, sizeof m, MSG_TRUNC | MSG_DONTWAIT);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                if (n != (ssize_t)sizeof m || m.magic != EXTDISPLAY_IPC_MAGIC || m.reserved ||
                    m.length > EXTDISPLAY_IPC_TEXT || m.bytes) { fail_reason = "frontend-err"; goto ended; }
                if (releasing) {
                    /* The peer no longer accepts input. Do not acknowledge an unwritten cancel. */
                    if (m.op == EXTDISPLAY_IPC_STOP) goto done;
                    continue;
                }
                switch (m.op) {
                case EXTDISPLAY_IPC_STOP:
                    send_cancel();
                    fail_reason = "frontend-stop";
                    goto ended;
                case EXTDISPLAY_IPC_CANCEL:
                    /* Answer only once written. A concurrent peer close can carry release. */
                    if (send_cancel() < 0) {
                        if (errno != EPIPE && errno != ECONNRESET) goto ended;
                        transport_ended = 1;
                        goto read_transport;
                    }
                    if (status(EXTDISPLAY_IPC_CANCELLED, NULL) != 0) { fail_reason = "frontend-err"; goto ended; }
                    break;
                case EXTDISPLAY_IPC_FRAME_ACK:
                    session.frame_pending = 0;
                    if (m.width == EXTDISPLAY_DMABUF_RELEASE_ALL) memset(session.slots.busy, 0, sizeof session.slots.busy);
                    else if (m.width >= 1 && m.width <= EXTDISPLAY_DMABUF_SLOTS) session.slots.busy[m.width - 1] = 0;
                    if (session.phase == STREAMING && flush_pending(0) < 0) goto ended;
                    if (send_latest() < 0) { fail_reason = "frontend-err"; goto ended; }
                    break;
                case EXTDISPLAY_IPC_DMABUF_OFF:
                    session.dmabuf_off = 1;
                    session.slots = (struct dmabuf_slots){ .ready = -1, .sent = -1 };
                    extdisplay_decoder_disable_dmabuf(session.decoder);
                    break;
                case EXTDISPLAY_IPC_REFRESH: {
                    if (session.phase != STREAMING || session.dmabuf_off) break;
                    int target = session.slots.ready >= 0 ? session.slots.ready : session.slots.sent;
                    /* The frontend gave up the picture it had (dropped); the ready one keeps its
                     * message, and a resent old one stands for none. */
                    session.slots = (struct dmabuf_slots){ .ready = -1, .sent = -1, .seq = session.slots.seq };
                    session.frame_pending = 0;
                    if (m.width >= 1 && m.width <= EXTDISPLAY_DMABUF_SLOTS && (int)(m.width - 1) != target)
                        session.slots.busy[m.width - 1] = 1;
                    session.slots.ready = target;
                    if (send_latest() < 0) { fail_reason = "frontend-err"; goto ended; }
                    break;
                }
                case EXTDISPLAY_IPC_HELLO:
                    if (session.phase != WAIT_HELLO || extdisplay_hello_input_caps(m.text, m.length, &session.offer_caps) < 0) {
                        fail_reason = "frontend-err";
                        goto ended;
                    }
                    if (enqueue(m.text, m.length) < 0) goto ended;
                    session.phase = WAIT_WELCOME;
                    session.last_rx = base_monotonic();
                    break;
                case EXTDISPLAY_IPC_CAPS_LOCK_TOGGLE: {
                    if (m.length || m.height || m.width ||
                        session.phase != STREAMING || !(session.input_caps & EXTDISPLAY_INPUT_CAPS_LOCK)) {
                        fail_reason = "frontend-err";
                        goto ended;
                    }
                    char text[64];
                    int len = extdisplay_caps_lock_toggle_json(text, sizeof text);
                    if (len < 0 || enqueue(text, (size_t)len) < 0) goto ended;
                    break;
                }
                case EXTDISPLAY_IPC_INPUT:
                case EXTDISPLAY_IPC_INPUT_MOTION:
                    if (!m.length) { fail_reason = "frontend-err"; goto ended; }
                    /* Shed only motion when the peer lags. */
                    if (session.phase != STREAMING || (m.op == EXTDISPLAY_IPC_INPUT_MOTION &&
                        session.tx_end - session.tx_start > MOTION_SHED)) break;
                    if (enqueue(m.text, m.length) < 0) goto ended;
                    break;
                default:
                    fail_reason = "frontend-err";
                    goto ended;
                }
            }
        }
        if (!transport_ended && (p[0].revents & POLLOUT) && session.phase == STREAMING) {
            if (flush_pending(0) < 0) break;
            if (!session.frame_pending && (session.slots.ready >= 0 || session.dmabuf_off) && send_latest() < 0) {
                fail_reason = "frontend-err";
                break;
            }
        }
        if (releasing) goto notify_release;
        /* The frontend's acknowledgements (presented or dropped) become frameShown. */
        if (frames_shown() < 0) break;
read_transport:
        /* Prefer low-latency output, but read buffered frames even if the peer closed. */
        if (!transport_ended && flush() < 0) {
            if (errno != EPIPE && errno != ECONNRESET) break;
            transport_ended = 1;
        }
        if (transport_ended || (p[1].revents & POLLIN)) {
            for (int reads = 0; reads < 8; reads++) {
                unsigned char data[65536];
                ssize_t n = recv(EXTDISPLAY_TRANSPORT_FD, data, sizeof data, MSG_DONTWAIT);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && !transport_ended) break;
                if (n <= 0) { fail_reason = n ? "transport-read-err" : "transport-eof"; goto ended; }
                session.last_rx = base_monotonic();
                fail_reason = "parse-err";
                int parsed = extdisplay_parser_feed(&session.parser, data, (size_t)n, receive, NULL);
                if (parsed < 0) goto ended;
                if (parsed > 0) goto notify_release;
            }
        }
        if (transport_ended) continue;
        double t = base_monotonic();
        if (t - session.last_rx > TIMEOUT_S) { fail_reason = "peer-timeout"; break; }
        if (session.phase != WAIT_HELLO && t - session.last_ping >= PING_S) {
            char ping[96];
            int n = snprintf(ping, sizeof ping, "{\"type\":\"ping\",\"t\":%lld}", (long long)(t * 1000));
            if (enqueue(ping, (size_t)n) < 0) break;
            session.last_ping = t;
        }
        continue;
notify_release:
        /* A full IPC socket leaves the terminal event pending for POLLOUT. */
        if (session.phase == RELEASE_PENDING) {
            if (status(EXTDISPLAY_IPC_RELEASE, NULL) == 0) session.phase = WAIT_DROP;
            else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                fail_reason = "frontend-err";
                break;
            }
        }
    }
ended:
    exit_code = 1;
    status(EXTDISPLAY_IPC_FAILED, fail_reason);
done:
    extdisplay_decoder_close(session.decoder);
    extdisplay_parser_clear(&session.parser);
    return exit_code;
unavailable:
    if (render_fd >= 0) close(render_fd);
    status(EXTDISPLAY_IPC_UNAVAILABLE, NULL);
    return 78;
}
