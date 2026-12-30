/* Unprivileged TLS lobby in an empty network namespace. The broker passes
 * bound listeners and at most two active plaintext streams, a display
 * session's and a view's; the pump cannot create sockets, connect, bind or
 * open files, and dies with the broker. A LAN connection whose first byte is
 * 0x00 is a pairing exchange instead (extdisplay-pair.h); the broker passes
 * its registration record, never the code. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/tcp.h>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/rand.h>

#include "config.h"
#include "exec.h"
#include "extdisplay-broker.h"
#include "extdisplay-pair.h"
#include "extdisplay-protocol.h"
#include "file-io.h"
#include "json-helpers.h"
#include "session.h"
#include "tls.h"
#include <linux/seccomp.h>
#ifdef EXTDISPLAY_BROKER_TEST_PROBES
#include <ifaddrs.h>
#endif

enum { PUMP_STATUS = 3, FIRST_LISTENER = 4, PLACEHOLDER = FIRST_LISTENER + BROKER_LISTENERS,
       /* stdio + status + listeners + placeholder + TCP slots + active plain
        * streams + one SCM_RIGHTS command; two more for sandbox probes. */
       PUMP_NOFILE = 32 };
_Static_assert(PLACEHOLDER + 1 + EXTDISPLAY_BROKER_SLOTS + CH_COUNT + 1 <= PUMP_NOFILE,
               "pump descriptor budget");

static void __attribute__((noreturn)) fail(const char *what)
{
    (void)base_packet_printf(PUMP_STATUS, -1, MSG_DONTWAIT, "error %s", what);
    _exit(1);
}

#define ONLY_FD(call, fd) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_##call, 0, 4), \
                          BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])), \
                          BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (fd), 1, 0), \
                          BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM), \
                          BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)

static int sandbox(void)
{
    const struct sock_filter filter[] = {
        ONLY_FD(recvmsg, PUMP_STATUS),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_accept4, 0, 5),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, FIRST_LISTENER, 0, 2),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, PLACEHOLDER, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    static const int denied[] = {
        SYS_accept,
        SYS_socket, SYS_socketpair, SYS_connect, SYS_bind, SYS_listen,
        SYS_execve, SYS_execveat, SYS_clone, SYS_clone3,
#ifdef SYS_fork
        SYS_fork, SYS_vfork,
#endif
        SYS_ptrace, SYS_kill, SYS_tkill, SYS_tgkill, SYS_pidfd_open, SYS_pidfd_send_signal,
        SYS_process_vm_readv, SYS_process_vm_writev, SYS_setns, SYS_unshare, SYS_mount,
        SYS_umount2, SYS_pivot_root, SYS_chroot, SYS_open_tree, SYS_move_mount, SYS_fsopen,
        SYS_fsmount, SYS_fsconfig, SYS_fspick, SYS_open_by_handle_at, SYS_name_to_handle_at,
        SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register, SYS_bpf, SYS_perf_event_open,
        SYS_userfaultfd, SYS_keyctl, SYS_add_key, SYS_request_key, SYS_memfd_create,
        SYS_setuid, SYS_setgid, SYS_setreuid, SYS_setregid, SYS_setresuid, SYS_setresgid,
        SYS_setgroups, SYS_capset, SYS_sendmsg, SYS_sendmmsg, SYS_recvmmsg,
    };
    /* Botan's locked-memory pool was mapped before sandboxing; nothing here
     * mlocks (RLIMIT_MEMLOCK 0). */
    const struct base_sandbox_limits lim = { .as = 256ul << 20, .nofile = PUMP_NOFILE };
    if (base_sandbox_harden(&lim, filter, sizeof filter / sizeof *filter) < 0) return -1;
    return base_seccomp_deny_syscalls(denied, sizeof denied / sizeof *denied, EPERM);
}

#ifdef EXTDISPLAY_BROKER_TEST_PROBES
/* Test build only: what the sandboxed pump can still do, reported to the
 * broker, which logs it. */
static void netns_probe(void)
{
    struct ifaddrs *list = NULL;
    int loopback = 0, other = 0;
    if (getifaddrs(&list) == 0) {
        for (const struct ifaddrs *link = list; link; link = link->ifa_next) {
            if (link->ifa_flags & IFF_LOOPBACK) loopback = 1;
            else other = 1;
        }
        freeifaddrs(list);
    }
    (void)base_packet_printf(PUMP_STATUS, -1, MSG_DONTWAIT, "probe netns=%s", loopback && !other ? "loopback-only" : "unexpected");
}

static void probes(void)
{
    char line[256];
    int s = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int ns = open("/proc/1/ns/net", O_RDONLY | O_CLOEXEC);
    int file = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
    pid_t child = fork();
    if (child == 0) _exit(0);
    if (child > 0) (void)base_child_wait(child, 0, 0, NULL);
    int root = setuid(0) == 0;
    int share = unshare(CLONE_NEWNET) == 0;
    snprintf(line, sizeof line, "probe socket=%s open-netns=%s open-file=%s fork=%s setuid0=%s unshare=%s caps=%s uid=%u",
             s < 0 ? "denied" : "allowed", ns < 0 ? "denied" : "allowed", file < 0 ? "denied" : "allowed",
             child < 0 ? "denied" : "allowed", root ? "allowed" : "denied", share ? "allowed" : "denied",
             base_sandbox_no_caps() ? "none" : "some", (unsigned)getuid());
    if (s >= 0) close(s);
    if (ns >= 0) close(ns);
    if (file >= 0) close(file);
    (void)base_packet_printf(PUMP_STATUS, -1, MSG_DONTWAIT, "%s", line);
}
#endif

/* PEEK waits for the first byte, which selects HANDSHAKE (TLS) or PAIRING.
 * REPLACING writes the last frame (replaced, or a view's closing or refused). */
enum phase { FREE, PEEK, HANDSHAKE, PAIRING, AUTHENTICATED, HELD, ACTIVE, REPLACING, DRAINING, RETIRED };
/* A pairing slot reads the share, writes pair-verify and reads confirmP,
 * waits for the person, then writes its last frame and closes. */
enum pair_step { PAIR_SHARE, PAIR_CONFIRM, PAIR_PERSON, PAIR_LAST };
/* A held cable session-code guest asked to be remembered: the frame is
 * queued, then written, answered by remember-name, then remembered queued. */
enum remember { REMEMBER_NONE, REMEMBER_ASK, REMEMBER_ASKED, REMEMBER_NAMED, REMEMBER_SAVED };
enum staged { STAGED_NONE, STAGED_HELD, STAGED_REMEMBER, STAGED_CREDENTIAL, STAGED_ACTIVE };
enum { RATE_SOURCES = 64, RATE_WINDOW_MS = 60000, RATE_MAX_CONCURRENT = 2, CLOSE_MS = 250,
       LEFT_MS = 5000 /* what an engine that ended has left goes out in this time, or its viewer reads no more */ };
enum read_retry { READ_NORMAL, READ_LOBBY, READ_ACTIVE };
static const char request[] = EXTDISPLAY_REQUEST_JSON;
#define PAIR_FRAME_SIZE (sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX + 1) /* with the NUL vsnprintf adds */
#define LIVE(s) ((s)->state >= PEEK && (s)->state < DRAINING)

struct rate {
    struct in6_addr address;
    long long failed[3], blocked_until, last_seen;
    unsigned scope;
    int handshakes;
};

struct slot {
    enum phase state;
    SSL *ssl;
    struct extdisplay_broker_handshake match;
    struct rate *source; /* pinned until authenticated or a pairing share is answered */
    int tcp, plain, requested, listener;
    short handshake_events, write_want;
    enum read_retry read_want;
    long long due;
    const char *terminal, *reason; /* terminal: the status reported at retirement, or NULL */
    const char *lobby_type; /* next outbound held/replaced update */
    const char *notice;     /* a view's next frame from the pump: viewing, closing or refused */
    char lobby_name[EXTDISPLAY_BROKER_HOST_NAME];
    enum remember remember;
    enum staged staged;     /* the lobby frame in up, if any */
    struct extdisplay_pair_credential credential; /* remembered, until staged */
    enum pair_step step;
    int attempt, named;     /* a verification awaits confirmP; pair-name was reported */
    struct extdisplay_pair_session pair;
    /* One inbound frame: a lobby frame inside TLS, or a pairing frame. */
    unsigned char in[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX];
    struct base_be_framer in_frame;
    /* The worker sends control frames only. Stage a complete one before TLS
     * writes so that a takeover can finish a started frame before replaced. */
    unsigned char up[sizeof(uint32_t) + EXTDISPLAY_CONTROL_MAX];
    struct base_be_framer up_frame;
    size_t up_sent;
};

/* Bytes relayed as they come. The next read waits until the last one is
 * written, so a slow side stops the other. In a view frame_used and frame_size
 * (as in frame_take, with the length in head) follow the frames passing. */
static enum extdisplay_channel slot_ch(const struct slot *s)
{
    switch (s->match.kind) {
    case EXTDISPLAY_BROKER_IDENTITY_VIEW: return CH_VIEW;
    case EXTDISPLAY_BROKER_IDENTITY_UPDATE: return CH_UPDATE;
    default: return CH_DISPLAY;
    }
}

struct stream {
    size_t size, sent;
    struct base_be_framer frame;
    unsigned char head[sizeof(uint32_t)], bytes[EXTDISPLAY_BROKER_PUMP_BUFFER];
};

struct pump {
    struct slot slots[EXTDISPLAY_BROKER_SLOTS];
    struct rate sources[RATE_SOURCES];
    /* At most one stream per channel is active. down goes
     * to the plain stream; pictures is a view's other direction, where one
     * frame can be EXTDISPLAY_WIRE_MAX long. */
    struct stream down[CH_COUNT], pictures;
    int active[CH_COUNT];
    struct { int installed, ifindex; } listeners[BROKER_LISTENERS];
    struct extdisplay_broker_key *cable, *lan;
    SSL_CTX *cable_ctx, *lan_ctx;
    int status, next;
    /* The open pairing window, if any. owner is 1 + the one slot that is
     * between pair-verify and the person's answer. */
    struct {
        unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES], record[EXTDISPLAY_PAIR_RECORD_MAX];
        size_t record_len; /* 0 while no window is open */
        int wrong, owner;
    } pair;
};

static struct rate *source_for(struct pump *p, const struct sockaddr_in6 *peer, long long now)
{
    struct rate *free_entry = NULL, *oldest = NULL;
    for (size_t i = 0; i < RATE_SOURCES; i++) {
        struct rate *r = &p->sources[i];
        if (!r->handshakes && r->blocked_until <= now && (!r->failed[2] || r->failed[2] + RATE_WINDOW_MS <= now)) {
            if (!free_entry) free_entry = r;
        } else if (r->scope == peer->sin6_scope_id && !memcmp(&peer->sin6_addr, &r->address, sizeof r->address)) {
            if (r->blocked_until > now || r->handshakes >= RATE_MAX_CONCURRENT) return NULL;
            r->last_seen = now;
            return r;
        } else if (!r->handshakes && (!oldest || r->last_seen < oldest->last_seen)) {
            oldest = r;
        }
    }
    struct rate *slot = free_entry ? free_entry : oldest;
    if (slot) *slot = (struct rate){ .address = peer->sin6_addr, .scope = peer->sin6_scope_id, .last_seen = now };
    return slot;
}

/* A finished handshake or an answered pairing share no longer counts
 * against its source. */
static void release_source(struct slot *s)
{
    if (s->source) s->source->handshakes--;
    s->source = NULL;
}

/* Wrong pairing codes (bounded separately by EXTDISPLAY_PAIR_ATTEMPTS) do not
 * ban a source IP, while stalling to timeout after pair-verify or sending junk
 * frames still counts against the source. When the receiver abandons pairing
 * (pair-close), count neither a wrong code nor a failure of the source. */
enum slot_end { END_ABORTIVE, END_GRACEFUL, END_UNBLAMED, END_PAIR_ABANDON };

/* The slot's plain stream closes, and what was on its way goes with it. */
static void unplug(struct pump *p, struct slot *s)
{
    if (s->plain < 0) return;
    close(s->plain);
    s->plain = -1;
    p->active[slot_ch(s)] = 0;
    memset(&p->down[slot_ch(s)], 0, offsetof(struct stream, head));
    if (slot_ch(s) == CH_VIEW) memset(&p->pictures, 0, offsetof(struct stream, head));
}

static void end_slot(struct pump *p, struct slot *s, const char *reason, enum slot_end how, long long now)
{
    if (how == END_PAIR_ABANDON) s->attempt = 0;
    if (how == END_UNBLAMED || how == END_PAIR_ABANDON) release_source(s);
    if (s->source) {
        struct rate *r = s->source;
        r->failed[0] = r->failed[1];
        r->failed[1] = r->failed[2];
        r->failed[2] = now;
        if (r->blocked_until <= now && r->failed[0] && r->failed[0] + RATE_WINDOW_MS > now)
            r->blocked_until = now + RATE_WINDOW_MS;
        release_source(s);
    }
    unplug(p, s);
    if (s->state == PAIRING) {
        /* A verification that never saw a valid confirmP was a guess
         * (pair-wrong, then pair-gone). After pair-done or pair-decline the
         * slot leaves without a report. */
        p->pair.wrong += s->attempt;
        if (p->pair.owner == 1 + (int)(s - p->slots)) p->pair.owner = 0;
        s->terminal = s->step == PAIR_LAST && s->named ? NULL : "pair-gone";
        extdisplay_pair_end(&s->pair);
    } else s->terminal = s->state == ACTIVE || s->state == REPLACING ? "closed" : "gone";
    s->reason = reason;
    if (how == END_GRACEFUL && s->ssl && !s->write_want && !s->read_want) {
        ERR_clear_error(); (void)SSL_shutdown(s->ssl);
    }
    if (shutdown(s->tcp, SHUT_WR) < 0) now -= CLOSE_MS;
    /* Let queued TLS alerts/data and FIN arrive before abortive close. This
     * is a slot state, not a nested poll; other connections can make progress. */
    s->due = now + CLOSE_MS;
    s->state = DRAINING;
}

static int accept_slot(struct pump *p, int id, long long now)
{
    struct sockaddr_in6 peer;
    socklen_t size = sizeof peer;
    int ifindex = p->listeners[id].ifindex;
    int tcp = accept4(FIRST_LISTENER + id, (struct sockaddr *)&peer, &size, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (tcp < 0) {
        /* Linux may return a pending TCP network error directly from accept4. */
        switch (errno) {
        case EAGAIN: case EINTR: case ECONNABORTED: case EPROTO: case ENETDOWN:
        case ENOPROTOOPT: case EHOSTDOWN: case ENONET: case EHOSTUNREACH:
        case EOPNOTSUPP: case ENETUNREACH: return 0;
        default: return -1;
        }
    }
    int i = p->next, count = 0;
    while (count < EXTDISPLAY_BROKER_SLOTS && p->slots[i].state != FREE) {
        i = (i + 1) % EXTDISPLAY_BROKER_SLOTS;
        count++;
    }
    int scoped = size == sizeof peer && peer.sin6_family == AF_INET6 &&
                 IN6_IS_ADDR_LINKLOCAL(&peer.sin6_addr) && peer.sin6_scope_id == (uint32_t)ifindex;
#ifdef EXTDISPLAY_BROKER_TEST_LOOPBACK
    /* The loopback harness: ::1, or 127.0.0.0/8 (one source per case)
     * through a dual-stack listener bound to lo. */
    scoped |= size == sizeof peer && peer.sin6_family == AF_INET6 &&
              (IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr) ||
               (IN6_IS_ADDR_V4MAPPED(&peer.sin6_addr) && peer.sin6_addr.s6_addr[12] == 127));
#endif
    /* Unanswered connections (handshake or pairing share) hold their source. */
    int lan_handshakes = 0;
    for (int j = 0; id && j < EXTDISPLAY_BROKER_SLOTS; j++)
        lan_handshakes += p->slots[j].source && p->slots[j].listener != 0;
    struct rate *source = !scoped || count == EXTDISPLAY_BROKER_SLOTS || lan_handshakes >= EXTDISPLAY_BROKER_LAN_MAX
        ? NULL : source_for(p, &peer, now);
    if (!source) { close(tcp); return 0; }
    p->next = (i + 1) % EXTDISPLAY_BROKER_SLOTS;
    struct slot *s = &p->slots[i];
    s->state = PEEK;
    s->tcp = tcp;
    s->plain = -1;
    s->listener = id;
    const struct linger abort_close = { 1, 0 };
    if (setsockopt(tcp, SOL_SOCKET, SO_LINGER, &abort_close, sizeof abort_close) < 0 ||
        setsockopt(tcp, SOL_SOCKET, SO_KEEPALIVE, &(int){1}, sizeof(int)) < 0 ||
        setsockopt(tcp, IPPROTO_TCP, TCP_KEEPIDLE, &(int){5}, sizeof(int)) < 0 ||
        setsockopt(tcp, IPPROTO_TCP, TCP_KEEPINTVL, &(int){2}, sizeof(int)) < 0 ||
        setsockopt(tcp, IPPROTO_TCP, TCP_KEEPCNT, &(int){3}, sizeof(int)) < 0 ||
        setsockopt(tcp, IPPROTO_TCP, TCP_NODELAY, &(int){1}, sizeof(int)) < 0 ||
        setsockopt(tcp, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &(int){EXTDISPLAY_UNSENT_MAX}, sizeof(int)) < 0) {
        end_slot(p, s, "cannot configure peer socket", 0, now);
    } else {
        s->source = source;
        source->handshakes++;
        s->due = now + EXTDISPLAY_BROKER_HANDSHAKE_SECONDS * 1000LL;
    }
    return 0;
}

/* The first byte, within the handshake deadline: 0x16 is TLS; 0x00 is a
 * pairing frame, on a LAN listener while a window is open. Anything else
 * fails like a handshake and counts against the source. */
static void peek_slot(struct pump *p, struct slot *s, long long now)
{
    unsigned char first = 0;
    ssize_t n = now >= s->due ? 0 : recv(s->tcp, &first, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n == 1 && first == 0x16) {
        if (!(s->ssl = SSL_new(s->listener ? p->lan_ctx : p->cable_ctx)) ||
            extdisplay_broker_tls_begin(s->ssl, s->tcp, &s->match) < 0)
            end_slot(p, s, "cannot initialize TLS handshake", 0, now);
        else {
            s->state = HANDSHAKE;
            s->handshake_events = POLLIN;
        }
    } else if (n == 1 && first == EXTDISPLAY_PAIR_FRAME_BYTE && s->listener && p->pair.record_len) {
        s->state = PAIRING;
        s->step = PAIR_SHARE;
    } else {
        end_slot(p, s, now >= s->due ? "TLS handshake timed out" : n < 0 ? "connection failed before a handshake" :
                       !n ? "peer-closed" : first ? "not a TLS or pairing connection" :
                       s->listener ? "pairing frame while no pairing window is open" : "pairing frame on the cable",
                 0, now);
    }
}

/* The next lobby frame in up (only at a frame boundary): a view's notice, or
 * held updates, then the remember exchange; a remembered credential also
 * between two frames of an active session. */
static int stage_lobby(struct slot *s)
{
    char text[EXTDISPLAY_PAIR_FRAME_MAX];
    ssize_t n = -1;
    if (s->notice) {
        n = extdisplay_pair_frame(s->up, sizeof s->up, "%s", s->notice);
        s->notice = NULL;
        s->staged = s->state == ACTIVE ? STAGED_ACTIVE : STAGED_HELD;
    } else if (s->lobby_type) {
        if (slot_ch(s) == CH_VIEW && !s->lobby_name[0]) /* a viewer is told who has the picture only if somebody has */
            n = extdisplay_pair_frame(s->up, sizeof s->up, "{\"type\":\"%s\"}", s->lobby_type);
        else if (extdisplay_pair_quote(s->lobby_name, text, sizeof text) == 0)
            n = extdisplay_pair_frame(s->up, sizeof s->up, "{\"type\":\"%s\",\"%s\":%s}", s->lobby_type,
                                      s->state == REPLACING ? "by" : "showing", text);
        s->lobby_type = NULL;
        s->staged = STAGED_HELD;
    } else if (s->remember == REMEMBER_ASK) {
        n = extdisplay_pair_frame(s->up, sizeof s->up, "%s", "{\"type\":\"remember\"}");
        s->staged = STAGED_REMEMBER;
    } else {
        if (extdisplay_pair_credential_json("\"type\":\"remembered\"", &s->credential, text, sizeof text) > 0)
            n = extdisplay_pair_frame(s->up, sizeof s->up, "%s", text);
        OPENSSL_cleanse(text, sizeof text);
        OPENSSL_cleanse(&s->credential, sizeof s->credential);
        s->staged = STAGED_CREDENTIAL;
    }
    if (n < 0) return -1;
    s->up_frame.used = s->up_frame.size = (size_t)n;
    return 0;
}

/* Account for frame boundaries even when forwarding a partial frame. */
static int stream_take(struct stream *t, size_t n, size_t max)
{
    t->size = n;
    for (size_t at = 0, part; at < n; at += part) {
        part = base_be_frame_want(&t->frame);
        if (part > n - at) part = n - at;
        if (!t->frame.size) memcpy(t->head + t->frame.used, t->bytes + at, part);
        int done = base_be_frame_take(&t->frame, t->head, part, 1, max);
        if (done < 0) return -1;
        if (done) t->frame = (struct base_be_framer){0};
    }
    return 0;
}

/* A complete frame from a held peer: the exact request, or remember-name
 * once remember is out. */
static int lobby_heard(struct pump *p, struct slot *s, int i, const char **why)
{
    const unsigned char *payload = s->in + sizeof(uint32_t);
    size_t len = s->in_frame.size - sizeof(uint32_t);
    s->in_frame = (struct base_be_framer){0};
    if (len == sizeof request - 1 && !memcmp(payload, request, len)) {
        if (s->state != HELD || s->requested) return 0;
        s->requested = 1; /* one report per change of the shown host */
        return base_packet_printf(p->status, -1, MSG_DONTWAIT, "request %d", i);
    }
    struct json_object *o = s->remember == REMEMBER_ASKED ? extdisplay_pair_parse(payload, len, "remember-name", 2) : NULL;
    const char *name = jobj_str_strict(o, "name");
    int rc = 0;
    if (!name || !extdisplay_pair_name_valid(name, 0)) *why = "invalid lobby frame payload";
    else {
        /* An empty name: the sender cannot store a credential. */
        s->remember = REMEMBER_NAMED;
        if (s->state == HELD) rc = base_packet_printf(p->status, -1, MSG_DONTWAIT, "remember-name %d %s", i, name);
    }
    json_object_put(o);
    return rc;
}

/* Message 1: refuse (closed, stale, busy) or answer with pair-verify. One
 * verification at a time, so no more guesses than the window allows. Every
 * pair-verify is a guess (the prover, and an attacker, can check confirmV
 * and leave): the slot keeps its source and counts as wrong until a valid
 * confirmP and an opening box prove the code. */
static int pair_share(struct pump *p, struct slot *s, int i, size_t len, long long now)
{
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES], share[EXTDISPLAY_PAIR_SHARE_BYTES];
    unsigned char reply[EXTDISPLAY_PAIR_SHARE_BYTES + EXTDISPLAY_PAIR_CONFIRM_BYTES];
    char share_hex[2 * EXTDISPLAY_PAIR_SHARE_BYTES + 1];
    char confirm_hex[2 * EXTDISPLAY_PAIR_CONFIRM_BYTES + 1];
    struct json_object *o = extdisplay_pair_parse(s->in + sizeof(uint32_t), len, "pair", 3);
    int valid = o && extdisplay_pair_hex(o, "n", nonce, sizeof nonce) == 0 &&
                extdisplay_pair_hex(o, "share", share, sizeof share) == 0;
    json_object_put(o);
    if (!valid) {
        end_slot(p, s, "invalid pairing frame", 0, now);
        return 0;
    }
    s->reason = !p->pair.record_len || p->pair.wrong >= EXTDISPLAY_PAIR_ATTEMPTS ? "closed" :
                CRYPTO_memcmp(nonce, p->pair.nonce, sizeof nonce) ? "stale" : p->pair.owner ? "busy" : NULL;
    ssize_t n;
    if (s->reason) {
        release_source(s); /* an answer, not a failure of the source */
        n = extdisplay_pair_frame(s->up, PAIR_FRAME_SIZE, "{\"type\":\"pair-refused\",\"reason\":\"%s\"}", s->reason);
    } else if (extdisplay_pair_start(&s->pair, 0, p->pair.record, p->pair.record_len, nonce, share, reply) < 0) {
        end_slot(p, s, "pairing key share refused", 0, now);
        return 0;
    } else {
        s->attempt = 1;
        p->pair.owner = i + 1;
        base_hex_encode(reply, EXTDISPLAY_PAIR_SHARE_BYTES, share_hex);
        base_hex_encode(reply + EXTDISPLAY_PAIR_SHARE_BYTES, EXTDISPLAY_PAIR_CONFIRM_BYTES, confirm_hex);
        n = extdisplay_pair_frame(s->up, PAIR_FRAME_SIZE, "{\"type\":\"pair-verify\",\"share\":\"%s\",\"confirm\":\"%s\"}",
                                  share_hex, confirm_hex);
    }
    if (n < 0) end_slot(p, s, "cannot encode a pairing frame", END_ABORTIVE, now);
    else {
        s->up_frame.size = (size_t)n;
        s->step = s->reason ? PAIR_LAST : PAIR_CONFIRM;
    }
    return 0;
}

/* Message 3: anything but a valid confirmP with an opening box naming the
 * sender closes without a frame (pair-wrong); otherwise wait for the person. */
static int pair_confirm(struct pump *p, struct slot *s, int i, size_t len, long long now)
{
    unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES];
    char plain[EXTDISPLAY_PAIR_BOX_MAX + 1];
    struct json_object *o = extdisplay_pair_parse(s->in + sizeof(uint32_t), len, "pair-confirm", 3), *box = NULL;
    int r = o && extdisplay_pair_hex(o, "confirm", confirm, sizeof confirm) == 0
            ? extdisplay_pair_finish(&s->pair, confirm, NULL) : -1;
    int n = r ? -1 : extdisplay_pair_box(&s->pair, 0, "pair-confirm", jobj_str_strict(o, "box"), plain, sizeof plain);
    json_object_put(o);
    if (n > 0) box = jobj_parse_strict(plain, (size_t)n, 2, 1);
    const char *name = box && json_object_object_length(box) == 1 ? jobj_str_strict(box, "name") : NULL;
    int rc = 0;
    if (r < 0) end_slot(p, s, "invalid pairing confirmation", 0, now);
    else if (!extdisplay_pair_name_valid(name, 1))
        end_slot(p, s, r ? "wrong pairing code" : "pairing box does not open to a name", END_UNBLAMED, now);
    else {
        s->attempt = 0;
        release_source(s);
        s->named = 1;
        s->step = PAIR_PERSON;
        rc = base_packet_printf(p->status, -1, MSG_DONTWAIT, "pair-name %d %s", i, name);
    }
    json_object_put(box);
    OPENSSL_cleanse(plain, sizeof plain);
    return rc;
}

/* The person's answer (pair-done with a credential line, or pair-decline). */
static int pair_finish(struct slot *s, const char *line, long long now)
{
    struct extdisplay_pair_credential c;
    char plain[EXTDISPLAY_PAIR_BOX_MAX + 1];
    char box[2 * (EXTDISPLAY_PAIR_BOX_MAX + EXTDISPLAY_PAIR_TAG_BYTES) + 1];
    int ok = line ? extdisplay_pair_credential_line(line, &c) == 0 &&
                    extdisplay_pair_credential_json("\"result\":\"paired\"", &c, plain, sizeof plain) > 0
                  : snprintf(plain, sizeof plain, "%s", "{\"result\":\"declined\"}") > 0;
    ssize_t n = ok && extdisplay_pair_box(&s->pair, 1, "pair-done", plain, box, sizeof box) > 0
                ? extdisplay_pair_frame(s->up, PAIR_FRAME_SIZE, "{\"type\":\"pair-done\",\"box\":\"%s\"}", box) : -1;
    if (n >= 0) {
        s->up_frame.size = (size_t)n;
        s->step = PAIR_LAST;
    }
    OPENSSL_cleanse(&c, sizeof c);
    OPENSSL_cleanse(plain, sizeof plain);
    s->due = now + EXTDISPLAY_BROKER_HANDSHAKE_SECONDS * 1000LL;
    return n >= 0 ? 0 : -1;
}

/* One step of a pairing slot: finish the staged frame, or read the next. */
static int pair_io(struct pump *p, struct slot *s, int i, short ev, long long now)
{
    if (s->up_frame.size) {
        if (!(ev & (POLLOUT | POLLHUP | POLLERR))) return 0;
        ssize_t n = send(s->tcp, s->up + s->up_sent, s->up_frame.size - s->up_sent, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
        /* Only pair-verify's slot still holds a source. */
        if (n <= 0) end_slot(p, s, "peer-closed", END_UNBLAMED, now);
        else if ((s->up_sent += (size_t)n) == s->up_frame.size) {
            s->up_sent = s->up_frame.size = s->up_frame.used = 0;
            if (s->step == PAIR_LAST) end_slot(p, s, s->named ? "finished" : s->reason, 1, now);
        }
        return 0;
    }
    if (!(ev & (POLLIN | POLLHUP | POLLERR | POLLRDHUP))) return 0;
    unsigned char extra;
    ssize_t n = s->step == PAIR_PERSON ? recv(s->tcp, &extra, 1, MSG_DONTWAIT)
                                       : recv(s->tcp, s->in + s->in_frame.used, base_be_frame_want(&s->in_frame), MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    int done = n > 0 && s->step != PAIR_PERSON
               ? base_be_frame_take(&s->in_frame, s->in, (size_t)n, 1, EXTDISPLAY_PAIR_FRAME_MAX) : -1;
    if (done < 0) {
        const char *why = !n ? "peer-closed" : n < 0 ? "pairing connection failed" :
                          s->step == PAIR_PERSON ? "data while waiting for the person" : "invalid pairing frame length";
        /* The prover leaving after pair-verify is how a wrong code ends; timeouts still count as abortive. */
        end_slot(p, s, why, n <= 0 && s->attempt ? END_UNBLAMED : END_ABORTIVE, now);
        return 0;
    }
    if (!done) return 0;
    size_t len = s->in_frame.size - sizeof(uint32_t);
    s->in_frame = (struct base_be_framer){0};
    return s->step == PAIR_SHARE ? pair_share(p, s, i, len, now) : pair_confirm(p, s, i, len, now);
}

/* pair-open NONCEHEX RECORDHEX: open a window, or follow a new offer nonce
 * while it is open (the wrong-code count stays). */
static int pair_open(struct pump *p, const char *arg)
{
    static const char hex[] = "0123456789abcdef";
    char nonce[2 * EXTDISPLAY_BROKER_NONCE_BYTES + 1];
    const char *record = strchr(arg, ' ');
    size_t n = record ? strlen(++record) : 0;
    if (!record || record - arg != (ptrdiff_t)sizeof nonce || !n || n % 2 || n > 2 * EXTDISPLAY_PAIR_RECORD_MAX ||
        strspn(arg, hex) != sizeof nonce - 1 || strspn(record, hex) != n) return -1;
    memcpy(nonce, arg, sizeof nonce - 1);
    nonce[sizeof nonce - 1] = 0;
    if (!p->pair.record_len) p->pair.wrong = 0;
    OPENSSL_cleanse(p->pair.record, sizeof p->pair.record);
    p->pair.record_len = 0;
    if (base_hex_decode(nonce, p->pair.nonce, sizeof p->pair.nonce) < 0 ||
        base_hex_decode(record, p->pair.record, n / 2) < 0) return -1;
    p->pair.record_len = n / 2;
    return 0;
}

/* pair-close: every pairing slot before its last frame ends; a last frame
 * (pair-done, a refusal) still goes out. */
static void pair_close(struct pump *p, long long now)
{
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
        struct slot *s = &p->slots[i];
        if (s->state == PAIRING && s->step != PAIR_LAST) end_slot(p, s, "closed", END_PAIR_ABANDON, now);
    }
    OPENSSL_cleanse(&p->pair, sizeof p->pair);
}

/* peers + a sealed memfd: the whole PSK table in load order. It only grows,
 * so every index already in use keeps its meaning. */
static int peers_command(struct pump *p, int fd)
{
    unsigned char table[EXTDISPLAY_BROKER_MAX_PEERS][EXTDISPLAY_BROKER_KEY_BYTES];
    struct stat st;
    if (base_memfd_check(fd, 0, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE, BASE_MEMFD_AT_LEAST) < 0 ||
        fstat(fd, &st) < 0 || st.st_size < 0 || (size_t)st.st_size > sizeof table ||
        st.st_size % EXTDISPLAY_BROKER_KEY_BYTES) return -1;
    size_t size = (size_t)st.st_size, count = size / EXTDISPLAY_BROKER_KEY_BYTES;
    size_t known = (size_t)p->cable->peer_count * EXTDISPLAY_BROKER_KEY_BYTES;
    int ok = size >= known && pread(fd, table, size, 0) == (ssize_t)size && !CRYPTO_memcmp(table, p->cable->peers, known);
    if (ok) {
        memcpy(p->cable->peers, table, size);
        memcpy(p->lan->peers, table, size);
        p->cable->peer_count = p->lan->peer_count = (int)count;
    }
    OPENSSL_cleanse(table, sizeof table);
    return ok ? 0 : -1;
}

/* A received listener must really be an IPv6 TCP listener bound to the
 * declared interface; keep the fixed descriptor occupied until replacement. */
static int listener_command(struct pump *p, int id, const char *arg, int fd, long long now)
{
    int installed = p->listeners[id].installed;
    int target = FIRST_LISTENER + id;
    if (fd < 0) {
        if (arg || !installed) return -1;
        if (dup3(PLACEHOLDER, target, O_CLOEXEC) < 0) return -1;
        p->listeners[id].installed = 0;
        if (!id) {
            p->cable->set = 0;
            OPENSSL_cleanse(p->cable->key, sizeof p->cable->key);
        }
        for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
            struct slot *s = &p->slots[i];
            if (s->listener == id && s->state == PAIRING) end_slot(p, s, "peer-closed", END_PAIR_ABANDON, now);
            else if (s->listener == id && LIVE(s)) end_slot(p, s, "peer-closed", 0, now);
        }
        return 0;
    }
    const char *kind = id ? "lan " : "cable ";
    size_t len = strlen(kind);
    if (installed || !arg || strncmp(arg, kind, len)) return -1;
    arg += len;
    char *end;
    errno = 0;
    long idx = strtol(arg, &end, 10);
    if (errno || arg == end || *arg < '0' || *arg > '9' || idx > INT_MAX ||
        (*end && (*end != ' ' || id))) return -1;
#ifdef EXTDISPLAY_BROKER_TEST_LOOPBACK
    if (!idx && id) return -1;
#else
    if (!idx) return -1;
#endif
    int bound = -1, accepting = 0, protocol = 0;
    socklen_t size = sizeof bound;
    if (!base_socket_is(fd, AF_INET6, SOCK_STREAM) ||
        getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &protocol, &size) < 0 || size != sizeof protocol || protocol != IPPROTO_TCP ||
        getsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX, &bound, &size) < 0 || size != sizeof bound || bound != idx ||
        getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &size) < 0 || size != sizeof accepting || accepting != 1)
        return -1;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || !(flags & O_NONBLOCK)) return -1;
    if (*end) {
        const char *hex = end + 1;
        if (base_hex_decode_lower(hex, p->cable->key, sizeof p->cable->key) < 0) return -1;
        p->cable->set = 1;
    }
    if (dup3(fd, target, O_CLOEXEC) < 0) return -1;
    p->listeners[id].ifindex = (int)idx;
    p->listeners[id].installed = 1;
    return base_packet_printf(p->status, -1, MSG_DONTWAIT, "listening %d", id);
}

/* One command from the broker with fds descriptors (0 or 1), the first in *fd: 0,
 * or -1 when it is not valid now. The active stream is taken out of *fd. */
static int run_command(struct pump *p, char *line, int *fd, size_t fds, long long now)
{
    if (!strcmp(line, "peers") && fds == 1) return peers_command(p, *fd);
    if (!strcmp(line, "pair-close") && !fds) { pair_close(p, now); return 0; }
    if (!strncmp(line, "pair-open ", 10) && !fds) return pair_open(p, line + 10);
    char *id = strchr(line, ' ');
    const char *arg;
    int i = id ? lobby_id(id + 1, &arg) : -1;
    if (i < 0) return -1;
    struct slot *s = &p->slots[i];
    enum { UNKNOWN, LISTEN, UNLISTEN, FORGET, ACTIVATE, PAIR_DONE, PAIR_DECLINE,
           REMEMBER, REMEMBERED, HOLD, DROP };
    static const char *const commands[] = {
        [LISTEN] = "listen", [UNLISTEN] = "unlisten", [FORGET] = "forget", [ACTIVATE] = "activate",
        [PAIR_DONE] = "pair-done", [PAIR_DECLINE] = "pair-decline", [REMEMBER] = "remember",
        [REMEMBERED] = "remembered", [HOLD] = "hold", [DROP] = "drop",
    };
    *id = 0;
    unsigned cmd = UNKNOWN;
    for (unsigned k = 1; k < sizeof commands / sizeof *commands; k++)
        if (!strcmp(line, commands[k])) { cmd = k; break; }
    if (i < BROKER_LISTENERS && ((cmd == LISTEN && fds == 1) || (cmd == UNLISTEN && !fds)))
        return listener_command(p, i, arg, *fd, now);
    if (!fds && !arg && cmd == FORGET) {
        if (s->state == RETIRED) s->state = FREE;
        return 0;
    }
    if (s->state == RETIRED || s->state == DRAINING) return 0; /* crossed the terminal event */
    if (fds == 1 && !arg && cmd == ACTIVATE && !p->active[slot_ch(s)] &&
        (s->state == AUTHENTICATED || s->state == HELD) && base_socket_is(*fd, AF_UNIX, SOCK_STREAM)) {
        /* Finish only a frame that has actually started, and a remembered
         * credential; otherwise hello can be the first frame. Never change
         * a pending SSL_write's args. */
        if (!s->up_sent && !s->write_want && s->staged != STAGED_CREDENTIAL) {
            if (s->staged == STAGED_REMEMBER) s->remember = REMEMBER_NONE;
            s->up_frame.size = s->up_frame.used = 0;
            s->staged = STAGED_NONE;
        }
        if (s->remember == REMEMBER_ASK && s->staged != STAGED_REMEMBER) s->remember = REMEMBER_NONE;
        s->lobby_type = NULL;
        if (!s->up_frame.used && s->credential.psk[0] && stage_lobby(s) < 0) return -1;
        s->state = ACTIVE;
        s->plain = *fd;
        *fd = -1;
        p->active[slot_ch(s)] = 1;
        if (slot_ch(s) == CH_DISPLAY) return base_packet_printf(p->status, -1, MSG_DONTWAIT, "active %d", i);
        s->notice = slot_ch(s) == CH_VIEW ? EXTDISPLAY_VIEWING_JSON : EXTDISPLAY_UPDATING_JSON;
        s->due = 0;                          /* until its engine ends (LEFT_MS) */
        return 0;
    }
    if (!fds && s->state == PAIRING && s->step == PAIR_PERSON &&
        ((arg && cmd == PAIR_DONE) || (!arg && cmd == PAIR_DECLINE))) return pair_finish(s, arg, now);
    /* Only a held cable guest that authenticated with the session code;
     * one already chosen meanwhile is late, not wrong. */
    if (!fds && !arg && cmd == REMEMBER && s->state >= AUTHENTICATED &&
        (s->state != HELD || (!s->listener && s->match.peer == EXTDISPLAY_BROKER_SESSION))) {
        if (s->state == HELD && s->remember == REMEMBER_NONE) s->remember = REMEMBER_ASK;
        return 0;
    }
    /* Also after activation: it goes out between two worker frames. */
    if (!fds && arg && cmd == REMEMBERED && (s->state == HELD || s->state == ACTIVE) &&
        s->remember == REMEMBER_NAMED && extdisplay_pair_credential_line(arg, &s->credential) == 0) {
        s->remember = REMEMBER_SAVED;
        return 0;
    }
    if (!fds && arg && cmd == HOLD && strlen(arg) < sizeof s->lobby_name &&
        (s->state == AUTHENTICATED || s->state == HELD)) {
        s->state = HELD;
        s->requested = 0; /* one report per change of the shown host */
        s->lobby_type = "held";
        strcpy(s->lobby_name, arg);
        return 0;
    }
    if (fds || !arg || cmd != DROP || (s->state != AUTHENTICATED && s->state != HELD && s->state != ACTIVE)) return -1;
    if (!strcmp(arg, "released")) {
        end_slot(p, s, "released", 1, now);
        return 0;
    }
    if (slot_ch(s) != CH_DISPLAY) {
        static const struct { const char *why, *frame; } last[] = {
            { "closing", "{\"type\":\"closing\"}" },
            { "refused off", EXTDISPLAY_REFUSED_JSON("off") }, { "refused busy", EXTDISPLAY_REFUSED_JSON("busy") },
            { "refused scope", EXTDISPLAY_REFUSED_JSON("scope") },
        };
        s->notice = s->lobby_type = NULL;
        for (size_t k = 0; k < sizeof last / sizeof *last; k++) if (!strcmp(arg, last[k].why)) s->notice = last[k].frame;
        /* No further commands may reach an update agent after revocation.
         * A started outbound control frame remains in up[] for TLS to finish. */
        if (slot_ch(s) == CH_UPDATE) {
            unplug(p, s);
            if (!s->up_sent && !s->write_want) {
                s->up_frame = (struct base_be_framer){0};
                s->staged = STAGED_NONE;
            }
        }
        s->state = REPLACING; /* a view keeps its stream until a started picture is out */
        s->due = now + CLOSE_MS;
        return s->notice ? 0 : -1;
    }
    if (s->state != ACTIVE || strncmp(arg, "replaced ", 9) || strlen(arg + 9) >= sizeof s->lobby_name) return -1;
    unplug(p, s);
    if (!s->up_sent && !s->write_want && s->staged != STAGED_CREDENTIAL) s->up_frame.size = s->up_frame.used = 0;
    s->state = REPLACING;
    s->due = now + CLOSE_MS;
    s->lobby_type = "replaced";
    strcpy(s->lobby_name, arg + 9);
    return 0;
}

/* 1 a command was handled or none is there, 0 the broker closed, -1 failed. */
static int pump_command(struct pump *p, long long now)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 1];
    int fd = -1, rc = 1;
    size_t fds;
    ssize_t n = base_packet_recv(p->status, line, sizeof line - 1, &fd, 1, &fds, MSG_DONTWAIT);
    if (n <= 0) rc = n < 0 && errno == EAGAIN ? 1 : (int)n;
    else {
        line[n] = 0;
        if (memchr(line, 0, (size_t)n) || run_command(p, line, &fd, fds, now) < 0) {
            errno = EPROTO;
            rc = -1;
        }
        OPENSSL_cleanse(line, sizeof line);
    }
    int error = errno;
    if (fd >= 0) close(fd);
    errno = error;
    return rc;
}

/* How much to read from the plain side now: the rest of the worker's control
 * frame, or a buffer of a view's pictures (only the rest of a started frame when
 * the view ends). 0: what it sent is not written yet. */
static size_t plain_want(const struct pump *p, const struct slot *s)
{
    if (slot_ch(s) != CH_VIEW) return base_be_frame_want(&s->up_frame);
    size_t want = base_be_frame_want(&p->pictures.frame);
    return p->pictures.size ? 0 : s->state == ACTIVE || want > sizeof p->pictures.bytes ? sizeof p->pictures.bytes : want;
}

/* What the TLS side is to be sent now (its length, 0 for nothing): the frame in
 * up, else a view's pictures. */
static size_t tls_ready(const struct pump *p, const struct slot *s, const unsigned char **from)
{
    if (s->up_frame.size || s->plain < 0 || slot_ch(s) != CH_VIEW) {
        *from = s->up + s->up_sent;
        return s->up_frame.used == s->up_frame.size ? s->up_frame.size - s->up_sent : 0;
    }
    *from = p->pictures.bytes + p->pictures.sent;
    return p->pictures.size - p->pictures.sent;
}

/* One nonblocking plaintext operation in each direction. The worker's control
 * frames are read one at a time, a view's pictures as they come. */
static const char *relay_plain(struct pump *p, struct slot *s, short events)
{
    struct stream *down = &p->down[slot_ch(s)];
    if (down->size && (events & (POLLOUT | POLLHUP | POLLERR))) {
        ssize_t n = send(s->plain, down->bytes + down->sent, down->size - down->sent, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            down->sent += (size_t)n;
            if (down->sent == down->size) down->size = down->sent = 0;
        } else if (n < 0 && slot_ch(s) == CH_VIEW && (errno == EPIPE || errno == ECONNRESET)) {
            down->size = down->sent = 0; /* its engine has ended: what it said last still goes out */
        } else if (n == 0 || errno == EPIPE || errno == ECONNRESET) return "peer-closed";
        else if (errno != EAGAIN && errno != EINTR) return "error writing to worker";
    }
    size_t want = plain_want(p, s);
    if (want && (events & (POLLIN | POLLHUP | POLLERR))) {
        ssize_t n = recv(s->plain, slot_ch(s) == CH_VIEW ? p->pictures.bytes : s->up + s->up_frame.used, want, MSG_DONTWAIT);
        if (n > 0) {
            if ((slot_ch(s) == CH_VIEW ? stream_take(&p->pictures, (size_t)n, EXTDISPLAY_WIRE_MAX)
                         : base_be_frame_take(&s->up_frame, s->up, (size_t)n, 1, EXTDISPLAY_CONTROL_MAX)) < 0)
                return "error invalid worker frame size";
        } else if (n == 0 || errno == ECONNRESET) return "peer-closed";
        else if (errno != EAGAIN && errno != EINTR) return "error reading from worker";
    }
    return NULL;
}

/* A pending SSL_write must be retried with the same buffer, size and offset
 * before any SSL_read (neither source of tls_ready changes before it is
 * written). A read that wants write also takes precedence. */
static const char *relay_tls(struct pump *p, struct slot *s, int i, short events)
{
    int lobby_read = s->state == HELD || s->in_frame.used || s->read_want == READ_LOBBY;
    struct stream *down = &p->down[slot_ch(s)];
    const unsigned char *from = NULL;
    size_t left = s->read_want ? 0 : tls_ready(p, s, &from);
    if (left && (events & ((s->write_want ? s->write_want : POLLOUT) | POLLERR | POLLHUP))) {
        struct base_tls_io io = { .fd = s->tcp, .ssl = s->ssl };
        ssize_t sent = base_tls_io_rw(&io, (void *)from, left, 1);
        s->write_want = io.write_wait;
        if (sent > 0) {
            size_t n = (size_t)sent;
            if (!s->up_frame.size) {
                p->pictures.sent += n;
                if (p->pictures.sent == p->pictures.size) p->pictures.size = p->pictures.sent = 0;
            } else if ((s->up_sent += n) == s->up_frame.size) {
                /* A sent remember question can now be answered. */
                if (s->staged == STAGED_REMEMBER) s->remember = REMEMBER_ASKED;
                if (s->staged == STAGED_CREDENTIAL) OPENSSL_cleanse(s->up, s->up_frame.size);
                int activated = s->staged == STAGED_ACTIVE;
                static const char reloading[] = EXTDISPLAY_RELOADING_JSON;
                int reload = slot_ch(s) == CH_UPDATE && s->state == ACTIVE &&
                    s->up_frame.size == sizeof(uint32_t) + sizeof reloading - 1 &&
                    !memcmp(s->up + sizeof(uint32_t), reloading, sizeof reloading - 1);
                s->staged = STAGED_NONE;
                s->up_sent = s->up_frame.size = s->up_frame.used = 0;
                if ((activated || reload) && base_packet_printf(p->status, -1, MSG_DONTWAIT,
                       "%s %d", activated ? "active" : "reloading", i) < 0) return "error reporting sent control";
            }
        } else if (sent != BASE_IO_AGAIN)
            return sent == BASE_IO_EOF || sent == BASE_IO_LOST ? "peer-closed" : "error writing TLS";
    }
    if (s->state == REPLACING || s->write_want || (s->state == ACTIVE && down->size)) return NULL;
    if (!(events & ((s->read_want ? POLLOUT : POLLIN) | POLLHUP | POLLERR)) &&
        (s->read_want || !SSL_pending(s->ssl))) return NULL;
    struct base_tls_io io = { .fd = s->tcp, .ssl = s->ssl };
    ssize_t got = base_tls_io_rw(&io, lobby_read ? s->in + s->in_frame.used : down->bytes,
                                 lobby_read ? base_be_frame_want(&s->in_frame) : sizeof down->bytes, 0);
    s->read_want = io.read_wait == POLLOUT ? (lobby_read ? READ_LOBBY : READ_ACTIVE) : READ_NORMAL;
    if (got == BASE_IO_AGAIN) return NULL;
    if (got < 0) return got == BASE_IO_EOF || got == BASE_IO_LOST ? "peer-closed" : "error reading TLS";
    size_t n = (size_t)got;
    if (!lobby_read) {
        down->size = n;
        /* A viewer sends control frames only. */
        if (slot_ch(s) != CH_DISPLAY && stream_take(down, n, EXTDISPLAY_CONTROL_MAX) < 0)
            return slot_ch(s) == CH_VIEW ? "invalid viewer frame length" : "invalid update frame length";
    } else if (slot_ch(s) != CH_DISPLAY) {
        return slot_ch(s) == CH_VIEW ? "spoke before viewing" : "spoke before updating";
    } else {
        /* Only the exact request, unless remember is out (then remember-name too). */
        size_t min = s->remember == REMEMBER_ASKED ? 1 : sizeof request - 1;
        size_t max = s->remember == REMEMBER_ASKED ? EXTDISPLAY_PAIR_FRAME_MAX : sizeof request - 1;
        if (base_be_frame_take(&s->in_frame, s->in, n, min, max) < 0) return "invalid lobby frame length";
    }
    return NULL;
}

/* Statuses are bounded by slot retirement: the broker consumes a terminal
 * packet before acknowledging reuse. A held slot reports one request per hold. */
static int pump_loop(struct extdisplay_broker_key *cable_key, struct extdisplay_broker_key *lan_key,
                     SSL_CTX *cable, SSL_CTX *lan, int status)
{
    struct pump p = { .cable = cable_key, .lan = lan_key, .cable_ctx = cable, .lan_ctx = lan, .status = status };
    int stopping = 0, result = 0;
    while (result == 0) {
        enum { CONTROL, PLAIN, VIEW_PLAIN, UPDATE_PLAIN, LISTENER, FIRST_SLOT = LISTENER + BROKER_LISTENERS };
        struct pollfd fds[FIRST_SLOT + EXTDISPLAY_BROKER_SLOTS] = {
            [CONTROL] = { stopping ? -1 : status, POLLIN, 0 }, [PLAIN] = { -1, 0, 0 }, [VIEW_PLAIN] = { -1, 0, 0 },
            [UPDATE_PLAIN] = { -1, 0, 0 },
        };
        for (int i = 0; i < BROKER_LISTENERS; i++)
            fds[LISTENER + i] = (struct pollfd){ !stopping && p.listeners[i].installed ? FIRST_LISTENER + i : -1, POLLIN, 0 };
        long long now = base_monotonic_ms(), due = 0;
        int pending = 0, live = 0;
        for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
            struct slot *s = &p.slots[i];
            short events = 0;
            if (s->state == PEEK) events = POLLIN;
            else if (s->state == HANDSHAKE) events = s->handshake_events;
            else if (s->state == PAIRING) events = s->up_frame.size ? POLLOUT : POLLIN | (s->step == PAIR_PERSON ? POLLRDHUP : 0);
            else if (s->state == AUTHENTICATED) events = POLLRDHUP | (slot_ch(s) != CH_DISPLAY ? POLLIN : 0);
            else if (s->state == DRAINING) events = POLLIN;
            else if (s->state == HELD || s->state == ACTIVE || s->state == REPLACING) {
                const struct stream *down = &p.down[slot_ch(s)];
                const unsigned char *from;
                /* A view that ends: its last picture is complete, closing can follow. */
                if (s->state == REPLACING && slot_ch(s) == CH_VIEW && s->plain >= 0 && !p.pictures.size && !p.pictures.frame.used) unplug(&p, s);
                if (!s->up_frame.used && ((s->notice && (s->state == ACTIVE || s->plain < 0)) || s->lobby_type ||
                                   (s->state == HELD && s->remember == REMEMBER_ASK) ||
                                   (s->state != REPLACING && s->credential.psk[0])) && stage_lobby(s) < 0) {
                    end_slot(&p, s, "error encoding lobby frame", END_ABORTIVE, now);
                    events = POLLIN;
                } else {
                    if (s->write_want) events = s->write_want;
                    else if (s->read_want && s->state != REPLACING) events = POLLOUT;
                    else {
                        if (s->state == HELD || (s->state == ACTIVE && !down->size)) {
                            events |= POLLIN;
                            if (SSL_pending(s->ssl)) pending = 1;
                        }
                        if (!s->read_want && tls_ready(&p, s, &from)) events |= POLLOUT;
                    }
                    if (s->plain >= 0) {
                        short plain = (down->size ? POLLOUT : 0) | (plain_want(&p, s) ? POLLIN : 0);
                        /* Without events for its end alone, which is noticed once. */
                        if (plain || (slot_ch(s) == CH_VIEW && s->state == ACTIVE && !s->due))
                            fds[PLAIN + slot_ch(s)] = (struct pollfd){ s->plain, plain, 0 };
                    }
                }
            }
            fds[FIRST_SLOT + i] = (struct pollfd){ events ? s->tcp : -1, events, 0 };
            if (LIVE(s) || s->state == DRAINING) live = 1;
            if ((s->state == PEEK || s->state == HANDSHAKE || (s->state == PAIRING && s->step != PAIR_PERSON) ||
                 s->state == REPLACING || s->state == DRAINING || (s->state == ACTIVE && slot_ch(s) == CH_VIEW && s->due)) &&
                (!due || s->due < due))
                due = s->due;
        }
        if (stopping && !live) break;
        const struct base_deadline deadline = { CLOCK_MONOTONIC, due };
        int wait_ms = pending ? 0 : base_deadline_left_ms(due ? &deadline : NULL);
        if (poll(fds, sizeof fds / sizeof *fds, wait_ms) < 0) {
            if (errno == EINTR) continue;
            result = -1;
            break;
        }
        now = base_monotonic_ms();
        /* Service existing slots before accepting again: fd reuse cannot make
         * an old poll event apply to a newly accepted socket. */
        for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS && result == 0; i++) {
            struct slot *s = &p.slots[i];
            short ev = fds[FIRST_SLOT + i].revents;
            if (s->state == PEEK && (ev || now >= s->due)) {
                peek_slot(&p, s, now);
            } else if (s->state == HANDSHAKE && (ev || now >= s->due)) {
                const char *reason = "TLS handshake timed out";
                int step = now >= s->due ? -1 : extdisplay_broker_tls_step(s->ssl, &s->match, &reason);
                if (step < 0) end_slot(&p, s, reason, 0, now);
                else if (step > 0) s->handshake_events = (short)step;
                else {
                    release_source(s);
                    s->state = AUTHENTICATED;
                    static const char *const auth[CH_COUNT] = { "auth", "view", "update" };
                    result = base_packet_printf(status, -1, MSG_DONTWAIT, "%s %d %d %d",
                                                auth[slot_ch(s)], i, s->match.peer, s->listener);
                }
            } else if (s->state == PAIRING && (ev || (s->step != PAIR_PERSON && now >= s->due))) {
                if (s->step == PAIR_PERSON || now < s->due) result = pair_io(&p, s, i, ev, now);
                else end_slot(&p, s, s->attempt ? "pairing timed out after pair-verify" : "pairing timed out",
                              END_ABORTIVE, now);
            } else if (s->state == AUTHENTICATED && ev) {
                end_slot(&p, s, slot_ch(s) == CH_VIEW ? "closed or spoke before viewing" :
                          slot_ch(s) == CH_UPDATE ? "closed or spoke before updating" : "peer-closed", 1, now);
            } else if (s->state == DRAINING) {
                unsigned char discard[4096];
                if (now < s->due && !(ev & (POLLIN | POLLHUP | POLLERR))) continue;
                if (now < s->due && recv(s->tcp, discard, sizeof discard, MSG_DONTWAIT) > 0) continue;
                /* Every slot the broker may know ends with one terminal status
                 * (a wrong code's pair-wrong first) and waits for forget; a
                 * finished pairing needs neither. */
                int retire = s->terminal != NULL;
                if (!stopping && retire && s->attempt) result = base_packet_printf(status, -1, MSG_DONTWAIT, "pair-wrong %d", i);
                if (!stopping && retire && !result) result = base_packet_printf(status, -1, MSG_DONTWAIT, "%s %d %s", s->terminal, i, s->reason);
                SSL_free(s->ssl);
                close(s->tcp);
                OPENSSL_cleanse(s, sizeof *s);
                s->state = retire ? RETIRED : FREE;
            } else if (s->state == HELD || s->state == ACTIVE || s->state == REPLACING) {
                /* A commanded drop precedes the EOF from the frontend closing
                 * its worker. Otherwise takeover could lose its replaced frame. */
                if (s->state == ACTIVE && fds[CONTROL].revents) continue;
                const char *why = NULL;
                if (s->state == ACTIVE && slot_ch(s) == CH_VIEW) {
                    if (!s->due && (fds[VIEW_PLAIN].revents & POLLHUP)) s->due = now + LEFT_MS;
                    else if (s->due && now >= s->due) {
                        end_slot(&p, s, "the viewer stopped reading", END_ABORTIVE, now);
                        continue;
                    }
                }
                if (s->plain >= 0) why = relay_plain(&p, s, fds[PLAIN + slot_ch(s)].revents);
                if (!why && !(s->state == REPLACING && now >= s->due)) why = relay_tls(&p, s, i, ev);
                if (!why && s->in_frame.size && s->in_frame.used == s->in_frame.size) result = lobby_heard(&p, s, i, &why);
                if (s->state == REPLACING && (why || now >= s->due ||
                                              (!s->lobby_type && !s->notice && !s->up_frame.used && s->plain < 0)))
                    end_slot(&p, s, why || now >= s->due ? "dropped before its last frame was sent" : "dropped", !why, now);
                else if (why) end_slot(&p, s, why, !strcmp(why, "peer-closed"), now);
            }
        }
        if (result == 0 && fds[CONTROL].revents) {
            int command = pump_command(&p, now);
            if (command < 0) { result = -1; break; }
            if (command == 0) {
                stopping = 1;
                for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
                    struct slot *s = &p.slots[i];
                    if (LIVE(s)) end_slot(&p, s, "stopped", s->state >= AUTHENTICATED, now);
                }
                continue;
            }
        }
        for (int i = 0; i < BROKER_LISTENERS && result == 0; i++) {
            short events = fds[LISTENER + i].revents;
            if (!p.listeners[i].installed) continue; /* unlisten crossed this poll */
            if (events & (POLLHUP | POLLERR | POLLNVAL)) { errno = EIO; result = -1; }
            else if (events & POLLIN) result = accept_slot(&p, i, now);
        }
    }
    int saved = errno;
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
        struct slot *s = &p.slots[i];
        if (s->state < PEEK || s->state > DRAINING) continue;
        if (s->plain >= 0) close(s->plain);
        extdisplay_pair_end(&s->pair);
        SSL_free(s->ssl);
        close(s->tcp);
    }
    OPENSSL_cleanse(&p, sizeof p);
    errno = saved;
    return result;
}

static int pump_run(struct extdisplay_broker_key *cable, const struct pump_args *a)
{
    struct extdisplay_broker_key lan = *cable;
    lan.set = 0;
    OPENSSL_cleanse(lan.key, sizeof lan.key);
    unsigned char warm[16];
    SSL_CTX *cable_ctx = NULL, *lan_ctx = NULL;
    /* fd 4 is free after base_child_prepare_fds; keep all five listener
     * positions occupied so accept and SCM_RIGHTS cannot reuse one. */
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    int reserved = fd == FIRST_LISTENER;
    if (fd >= 0 && !reserved) { close(fd); errno = EBUSY; }
    for (int i = FIRST_LISTENER + 1; reserved && i <= PLACEHOLDER; i++)
        reserved = dup3(fd, i, O_CLOEXEC) >= 0;
    /* Botan's SPAKE2+ (group, hash, system RNG) is set up before the sandbox;
     * afterwards it needs only getrandom and memory, as OpenSSL does. */
    const char *botan = NULL;
    int ready = reserved && extdisplay_broker_tls_init() == 0 &&
                (cable_ctx = extdisplay_broker_tls_context(cable, NULL)) &&
                (lan_ctx = extdisplay_broker_tls_context(&lan, NULL)) && RAND_bytes(warm, sizeof warm) == 1 &&
                !(botan = extdisplay_pair_init());
    if (a && !ready) fail(botan ? botan : "cannot reserve listeners or set up TLS");
    OPENSSL_cleanse(warm, sizeof warm);
#ifdef EXTDISPLAY_BROKER_TEST_PROBES
    if (a) netns_probe();
#endif
    if (a && (base_sandbox_drop(a->uid, a->gid, a->parent) < 0 || sandbox() < 0)) fail("sandbox unavailable");
#ifdef EXTDISPLAY_BROKER_TEST_PROBES
    if (a) probes();
#endif
    int result = ready ? pump_loop(cable, &lan, cable_ctx, lan_ctx, PUMP_STATUS) : -1, saved = errno;
    OPENSSL_cleanse(&lan, sizeof lan);
    OPENSSL_cleanse(cable, sizeof *cable);
    SSL_CTX_free(cable_ctx);
    SSL_CTX_free(lan_ctx);
    errno = saved;
    return result;
}

#ifdef EXTDISPLAY_BROKER_TEST_LOOPBACK
int extdisplay_broker_pump_test(struct extdisplay_broker_key *key, int status)
{
    if (status != PUMP_STATUS) { errno = EINVAL; return -1; }
    return pump_run(key, NULL);
}
#endif

void pump_main(struct pump_args *a)
{
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    signal(SIGPIPE, SIG_IGN);
    const struct base_fd_map map[] = { { a->status, PUMP_STATUS } };
    if (base_child_prepare_fds(map, sizeof map / sizeof map[0], PUMP_STATUS) < 0) _exit(1);
    const struct base_child_sandbox owner = { .flags = BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NEWNET };
    if (base_child_apply_sandbox(&owner, a->parent) < 0) fail("cannot create the empty pump namespace");
    if (pump_run(&a->key, a) < 0) fail(strerror(errno));
    _exit(0);
}
