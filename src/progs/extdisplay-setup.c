/*
 * extdisplay's client of the broker's control socket (extdisplay-setup.h). Each broker line
 * is checked against the state it arrives in. Anything unexpected, a line
 * over EXTDISPLAY_SETUP_LINE, or a descriptor where none belongs leaves the channel
 * broken. The address is kept only while waiting for the sender.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extdisplay-setup.h"
#include "base.h"
#include "exec.h"
#include "session.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/syscall.h>
#include <signal.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define REPLY_TEXT 200

/* What each broker token may hold: a kernel interface name ([A-Za-z0-9._-]),
 * a link-local address with its zone (also ':' and '%'), and a hardware
 * address (lowercase hex and ':'). */
#define ALNUM_CHARS "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
#define IFNAME_CHARS ALNUM_CHARS "._-"

/* s fits the destination including NUL; chars restricts its alphabet if set. */
static int token_ok(const char *s, size_t min, size_t capacity, const char *chars)
{
    size_t n = strlen(s);
    return n >= min && n < capacity && (!chars || strspn(s, chars) == n);
}

static enum extdisplay_setup_event broken(struct extdisplay_setup *s, const int *fds, int nfds)
{
    for (int i = 0; i < nfds; i++) close(fds[i]);
    explicit_bzero(s->linklocal, sizeof s->linklocal);
    explicit_bzero(s->port, sizeof s->port);
    s->state = EXTDISPLAY_SETUP_BROKEN;
    return EXTDISPLAY_SETUP_EV_BROKEN;
}

void extdisplay_setup_init(struct extdisplay_setup *s, int fd)
{
    memset(s, 0, sizeof *s);
    s->fd = fd;
    s->stream = -1;
    s->state = EXTDISPLAY_SETUP_IDLE;
}

#define PHASE(p) (1u << EXTDISPLAY_SETUP_##p)
#define CROSSING (PHASE(CANCELLING) | PHASE(RELEASING))

int extdisplay_setup_request(struct extdisplay_setup *s, enum extdisplay_setup_command command, int selected)
{
    static const struct { const char *text; unsigned from; enum extdisplay_setup_state to; } commands[] = {
        [EXTDISPLAY_SETUP_SNAPSHOT] = { "snapshot", PHASE(IDLE) | PHASE(LIST), EXTDISPLAY_SETUP_SCANNING },
        [EXTDISPLAY_SETUP_PAIR] = { "pair", PHASE(LIST), EXTDISPLAY_SETUP_PAIRING },
        [EXTDISPLAY_SETUP_CANCEL] = { "cancel", PHASE(PAIRING) | PHASE(WAITING) | PHASE(PAIRED), EXTDISPLAY_SETUP_CANCELLING },
        [EXTDISPLAY_SETUP_RELEASE] = { "release", PHASE(RELEASING) - 1, EXTDISPLAY_SETUP_RELEASING },
    };
    if ((unsigned)command >= sizeof commands / sizeof commands[0] || (unsigned)s->state >= EXTDISPLAY_SETUP_RELEASED ||
        !(commands[command].from & (1u << s->state))) return -1;
    const char *text = commands[command].text;
    char line[EXTDISPLAY_SETUP_LINE];
    if (command == EXTDISPLAY_SETUP_PAIR) {
        if (selected < 0 || selected >= s->count || s->changed) return -1;
        const struct extdisplay_iface *i = &s->ifaces[selected];
        snprintf(line, sizeof line, "%s %s %d %s", text, i->name, i->ifindex, i->address);
        text = line;
        memcpy(s->pairing, i->name, sizeof s->pairing);
        s->progress[0] = '\0';
        s->host_count = s->host_code = 0;
    } else if (command == EXTDISPLAY_SETUP_SNAPSHOT) {
        s->count = s->scanned = s->changed = 0;
        s->scanning = 1;
    }
    explicit_bzero(s->linklocal, sizeof s->linklocal);
    explicit_bzero(s->port, sizeof s->port);
    int rc = base_packet_send(s->fd, text, strlen(text), NULL, 0, MSG_DONTWAIT);
    s->state = rc < 0 ? EXTDISPLAY_SETUP_BROKEN : commands[command].to;
    return rc;
}

int extdisplay_setup_automatic(const struct extdisplay_setup *s)
{
    if (s->state != EXTDISPLAY_SETUP_LIST || s->changed) return -1;
    if (s->count == 1) return 0;
    int choice = -1;
    for (int i = 0; i < s->count; i++) {
        if (!s->ifaces[i].carrier) continue;
        if (choice >= 0) return -1;
        choice = i;
    }
    return choice;
}

/* The first two keep the rest of the line as one value (spaces allowed). */
enum { REPLY_ERROR, REPLY_HOST, REPLY_PAIRED, REPLY_CHANGED, REPLY_PREPARING, REPLY_IFACE,
       REPLY_END, REPLY_READY, REPLY_ENDED };
static const struct { const char *verb; unsigned phases; int arity, fds; } replies[] = {
    [REPLY_ERROR]     = { EXTDISPLAY_BROKER_ERROR, PHASE(PAIRING) | CROSSING | PHASE(SCANNING), 0, 0 },
    [REPLY_HOST]      = { "host ", PHASE(PAIRING) | CROSSING, 0, 0 },
    [REPLY_PAIRED]    = { "paired", PHASE(WAITING) | CROSSING, 1, 1 },
    [REPLY_CHANGED]   = { "changed", ~0u, 1, 0 },
    [REPLY_PREPARING] = { "preparing", PHASE(PAIRING) | CROSSING, 3, 0 },
    [REPLY_IFACE]    = { "iface", PHASE(SCANNING) | PHASE(RELEASING), 6, 0 },
    [REPLY_END]      = { "end", PHASE(SCANNING) | PHASE(RELEASING), 1, 0 },
    [REPLY_READY]    = { "ready", PHASE(PAIRING) | CROSSING, 4, 0 },
    [REPLY_ENDED]    = { "ended", ~0u, 2, 0 },
};

enum { REASON_RELEASED, REASON_CANCELLED };
static const struct base_label reasons[] = {
    [REASON_RELEASED]  = { "released", N_("Disconnected.") },
    [REASON_CANCELLED] = { "cancelled", N_("Pairing cancelled.") },
    { "handshake-failed", N_("The sender failed the handshake. Check the code and try again.") },
    { "timeout", N_("The sender did not answer in time.") },
    { "carrier-lost", N_("The cable was unplugged. Waiting for the cable.") },
    { "error", N_("The connection ended, or the broker failed.") },
};

enum extdisplay_setup_event extdisplay_setup_line(struct extdisplay_setup *s, const char *text, const int *fds, int nfds)
{
    char line[EXTDISPLAY_SETUP_LINE + 1], *tok[8] = {0};
    size_t n = text ? strlen(text) : 0;
    if ((unsigned)s->state >= EXTDISPLAY_SETUP_RELEASED || !n || n > EXTDISPLAY_SETUP_LINE) return broken(s, fds, nfds);
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)text[i] < 0x20 || (unsigned char)text[i] > 0x7e) return broken(s, fds, nfds);

    size_t cmd = REPLY_ERROR;
    int arity = 0;
    while (cmd <= REPLY_HOST && strncmp(text, replies[cmd].verb, strlen(replies[cmd].verb))) cmd++;
    if (cmd > REPLY_HOST) {
        memcpy(line, text, n + 1);
        for (char *p = line; arity < 8;) {
            char *e = strchr(p, ' ');
            if (e == p || !*p) return broken(s, fds, nfds);
            tok[arity++] = p;
            if (!e) break;
            *e = '\0';
            p = e + 1;
        }
        if (arity == 8) return broken(s, fds, nfds);
        for (; cmd < sizeof replies / sizeof replies[0]; cmd++)
            if (!strcmp(tok[0], replies[cmd].verb)) break;
    }
    unsigned phase = 1u << s->state;
    int crossing = (phase & CROSSING) != 0, releasing = phase == PHASE(RELEASING);
    if (cmd == sizeof replies / sizeof replies[0] || !(phase & replies[cmd].phases) ||
        nfds != replies[cmd].fds || arity != replies[cmd].arity ||
        ((cmd == REPLY_END || cmd == REPLY_IFACE) && releasing && !s->scanning)) return broken(s, fds, nfds);

    /* Positive decimal index/port, with no sign, leading zero, or suffix. */
    long number = 0;
    if (cmd == REPLY_IFACE || cmd == REPLY_READY) {
        const char *value = tok[cmd == REPLY_IFACE ? 4 : 3];
        char *end;
        if (value[0] < '1' || value[0] > '9') return broken(s, fds, nfds);
        errno = 0;
        number = strtol(value, &end, 10);
        if (errno || *end || number > (cmd == REPLY_IFACE ? INT_MAX : 65535)) return broken(s, fds, nfds);
    }
    enum extdisplay_setup_event event = EXTDISPLAY_SETUP_EV_ENDED;
    int reason = -1;
    switch (cmd) {
    case REPLY_ERROR: {
        /* "error [retry] TEXT" preserves spaces in TEXT. */
        const char *reply = text + strlen(EXTDISPLAY_BROKER_ERROR);
        int retry = strncmp(reply, EXTDISPLAY_BROKER_RETRY, strlen(EXTDISPLAY_BROKER_RETRY)) == 0;
        if (retry) reply += strlen(EXTDISPLAY_BROKER_RETRY);
        if (!*reply) return broken(s, fds, nfds);
        if ((s->scan_error = phase == PHASE(SCANNING))) {
            s->scanned = 1;
            s->count = s->changed = 0; /* discard any partial snapshot */
        }
        s->scanning = s->error_retry = 0;
        if (phase == PHASE(CANCELLING)) {
            reason = REASON_CANCELLED; /* pair refused just as cancel went out */
            s->error[0] = '\0';
        } else {
            snprintf(s->error, sizeof s->error, "%.*s", REPLY_TEXT, reply);
            s->error_retry = retry;
            event = releasing ? EXTDISPLAY_SETUP_EV_NONE :
                    s->scan_error ? EXTDISPLAY_SETUP_EV_SCAN_ERROR : EXTDISPLAY_SETUP_EV_ERROR;
        }
        break;
    }
    case REPLY_HOST: {
        /* "host peer NAME" (a paired host's stored name) or "host code". */
        const char *host = text + strlen(replies[cmd].verb);
        int peer = strncmp(host, "peer ", 5) == 0;
        if (peer ? !token_ok(host + 5, 1, sizeof s->hosts[0], NULL) : strcmp(host, "code")) return broken(s, fds, nfds);
        if (crossing) return EXTDISPLAY_SETUP_EV_NONE;
        if (!peer) s->host_code = 1;
        else if (s->host_count++ < EXTDISPLAY_SETUP_HOSTS)
            snprintf(s->hosts[s->host_count - 1], sizeof s->hosts[0], "%s", host + 5);
        return EXTDISPLAY_SETUP_EV_NONE;
    }
    case REPLY_PAIRED: {
        int stream = fds[0];
        if (!base_socket_is(stream, AF_UNIX, SOCK_STREAM)) return broken(s, fds, nfds);
        if (crossing) {
            /* The sender paired as cancel/release went out: refuse the stream. */
            close(stream);
            return EXTDISPLAY_SETUP_EV_NONE;
        }
        fcntl(stream, F_SETFD, FD_CLOEXEC);
        explicit_bzero(s->linklocal, sizeof s->linklocal);
        explicit_bzero(s->port, sizeof s->port);
        s->stream = stream;
        s->state = EXTDISPLAY_SETUP_PAIRED;
        return EXTDISPLAY_SETUP_EV_PAIRED;
    }
    case REPLY_CHANGED:
        if (!s->scanned && !s->scanning) return broken(s, fds, nfds);
        s->changed = 1;
        return EXTDISPLAY_SETUP_EV_CHANGED;
    case REPLY_PREPARING:
        if (strcmp(tok[1], s->pairing) ||
            (strcmp(tok[2], "carrier") && strcmp(tok[2], "address") && strcmp(tok[2], "discovery") && strcmp(tok[2], "listener")))
            return broken(s, fds, nfds);
        if (crossing) return EXTDISPLAY_SETUP_EV_NONE;
        snprintf(s->progress, sizeof s->progress, "%s", tok[2]);
        return EXTDISPLAY_SETUP_EV_PROGRESS;
    case REPLY_IFACE: {
        if (!token_ok(tok[1], 1, sizeof s->ifaces[0].name, IFNAME_CHARS) ||
            !token_ok(tok[2], 1, sizeof s->ifaces[0].driver, NULL)) return broken(s, fds, nfds);
        int up = strcmp(tok[3], "up") == 0, down = strcmp(tok[3], "down") == 0;
        if (!up && !down) return broken(s, fds, nfds);
        if (!token_ok(tok[5], 2, sizeof s->ifaces[0].address, "0123456789abcdef:"))
            return broken(s, fds, nfds);
        for (int j = 0; j < s->count; j++)
            if (!strcmp(s->ifaces[j].name, tok[1])) return broken(s, fds, nfds);
        if (s->count < EXTDISPLAY_SETUP_IFACES) {
            struct extdisplay_iface *i = &s->ifaces[s->count++];
            snprintf(i->name, sizeof i->name, "%s", tok[1]);
            snprintf(i->driver, sizeof i->driver, "%s", tok[2]);
            i->carrier = up;
            i->ifindex = (int)number;
            snprintf(i->address, sizeof i->address, "%s", tok[5]);
        }
        return EXTDISPLAY_SETUP_EV_NONE;
    }
    case REPLY_END:
        s->scanned = 1;
        s->scanning = 0;
        if (s->scan_error) s->error[0] = '\0';
        s->scan_error = 0;
        event = releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_LIST;
        break;
    /* Replies crossing cancel/release are still checked but not kept. */
    case REPLY_READY:
        if (strcmp(tok[1], s->pairing) || !token_ok(tok[2], 1, sizeof s->linklocal, IFNAME_CHARS ":%"))
            return broken(s, fds, nfds);
        if (crossing) return EXTDISPLAY_SETUP_EV_NONE;
        snprintf(s->linklocal, sizeof s->linklocal, "%s", tok[2]);
        snprintf(s->port, sizeof s->port, "%s", tok[3]);
        s->state = EXTDISPLAY_SETUP_WAITING;
        return EXTDISPLAY_SETUP_EV_READY;
    case REPLY_ENDED:
        for (size_t i = 0; i < sizeof reasons / sizeof reasons[0]; i++)
            if (!strcmp(tok[1], reasons[i].key)) { reason = (int)i; break; }
        if (reason < 0) return broken(s, fds, nfds);
        /* Late cancellation does not interrupt a new scan or a release. */
        if (reason != REASON_RELEASED && (releasing || phase == PHASE(SCANNING))) return EXTDISPLAY_SETUP_EV_NONE;
        if (phase == PHASE(CANCELLING) && reason != REASON_RELEASED) reason = REASON_CANCELLED;
        s->error[0] = '\0';
        break;
    }
    if (cmd != REPLY_END) {
        explicit_bzero(s->linklocal, sizeof s->linklocal);
        explicit_bzero(s->port, sizeof s->port);
        snprintf(s->reason, sizeof s->reason, "%s", reason < 0 ? "" : reasons[reason].key);
    }
    if (reason == REASON_RELEASED) s->state = EXTDISPLAY_SETUP_RELEASED;
    else if (!releasing) s->state = s->scanned ? EXTDISPLAY_SETUP_LIST : EXTDISPLAY_SETUP_IDLE;
    return event;
}

enum extdisplay_setup_event extdisplay_setup_read(struct extdisplay_setup *s)
{
    char buf[EXTDISPLAY_SETUP_LINE + 1];
    size_t nfds;
    int stream;
    if (s->state == EXTDISPLAY_SETUP_BROKEN) return EXTDISPLAY_SETUP_EV_BROKEN;
    ssize_t n = base_packet_recv(s->fd, buf, EXTDISPLAY_SETUP_LINE, &stream, 1, &nfds, MSG_DONTWAIT);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? EXTDISPLAY_SETUP_EV_NONE : broken(s, NULL, 0);
    if (n == 0) { /* the broker closed its end: released, or gone */
        if (nfds || (s->state != EXTDISPLAY_SETUP_RELEASING && s->state != EXTDISPLAY_SETUP_RELEASED))
            return broken(s, &stream, (int)nfds);
        s->state = EXTDISPLAY_SETUP_RELEASED;
        return EXTDISPLAY_SETUP_EV_ENDED;
    }
    if (buf[n - 1] == '\n') n--;
    if (memchr(buf, '\0', (size_t)n)) return broken(s, &stream, (int)nfds);
    buf[n] = '\0';
    return extdisplay_setup_line(s, buf, &stream, (int)nfds);
}

const char *extdisplay_setup_reason_text(const char *reason)
{ return base_label_lookup(reasons, sizeof reasons / sizeof reasons[0], reason, N_("The broker ended the pairing.")); }

static int same_iface(const struct extdisplay_iface *a, const struct extdisplay_iface *b)
{ return a->ifindex == b->ifindex && strcmp(a->address, b->address) == 0; }

/* Only the refusals the broker classes as retry are repeated automatically
 * (extdisplay-broker-protocol.h), never identity, isolation or configuration
 * refusals. Only finite bursts: never poll an idle, empty watch indefinitely. */
static const double retry_delays[] = { 0.5, 1.0, 2.0 };

void extdisplay_auto_init(struct extdisplay_auto *a) { memset(a, 0, sizeof *a); a->enabled = 1; }

void extdisplay_auto_pause(struct extdisplay_auto *a, int suppress)
{
    a->enabled = a->automatic_attempt = a->recovering = 0;
    a->suppressed = suppress;
    a->suppressed_iface = a->selection;
    a->scan_retries = a->preparation_retries = 0;
    a->retry_at = 0;
}

void extdisplay_auto_on_event(struct extdisplay_auto *a, struct extdisplay_setup *s,
                             enum extdisplay_setup_event ev, double now)
{
    unsigned *retry = &a->preparation_retries;
    switch (ev) {
    case EXTDISPLAY_SETUP_EV_CHANGED:
        /* An actual link notification can wake a failed scan after its burst
         * stops, but cannot bypass an active delay or renew that burst. */
        if (s->state == EXTDISPLAY_SETUP_LIST || s->state == EXTDISPLAY_SETUP_SCANNING)
            a->enabled = 1;
        break;
    case EXTDISPLAY_SETUP_EV_LIST: {
        a->scan_retries = 0;
        int selected = -1, blocked = -1;
        for (int i = 0; i < s->count; i++) {
            if (same_iface(&a->selection, &s->ifaces[i])) selected = i;
            if (same_iface(&a->suppressed_iface, &s->ifaces[i])) blocked = i;
        }
        if (selected >= 0) a->selected = selected;
        if (a->suppressed) {
            if (blocked < 0 || (s->ifaces[blocked].carrier && !a->suppressed_iface.carrier)) a->suppressed = 0;
            else a->suppressed_iface.carrier = s->ifaces[blocked].carrier;
        }
        /* A failed lease can hide the interface briefly without a distinct
         * link notification. Keep looking only within the same retry budget. */
        if (s->changed) break;
        if (!s->count && a->recovering) goto schedule_scan;
        a->recovering = 0;
        break;
    }
    case EXTDISPLAY_SETUP_EV_SCAN_ERROR:
        retry = &a->scan_retries;
        if (s->error_retry) goto schedule_scan;
        a->recovering = 0;
        break;
    case EXTDISPLAY_SETUP_EV_ERROR:
        if (a->automatic_attempt && s->error_retry) {
            a->automatic_attempt = 0;
            if (*retry < sizeof retry_delays / sizeof retry_delays[0]) {
                a->recovering = a->enabled = 1;
                goto schedule_scan;
            }
        }
        /* The broker may already have consumed the link change while preparing.
         * Refresh the list once even without a notification. */
        extdisplay_auto_pause(a, 1);
        extdisplay_setup_request(s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
        break;
    case EXTDISPLAY_SETUP_EV_ENDED:
        if (s->state != EXTDISPLAY_SETUP_IDLE && s->state != EXTDISPLAY_SETUP_LIST) break;
        if (!strcmp(s->reason, "carrier-lost") || !strcmp(s->reason, "timeout") ||
            (!strcmp(s->reason, "cancelled") && a->enabled && !a->suppressed)) {
            /* A finished stream can send cancel after re-arming; a local Esc
             * instead disables automatic listening before sending cancel. */
            extdisplay_auto_after_session(a, s);
        } else {
            /* Local cancel, authentication failure, or an opaque broker
             * failure: do not run another attempt on this same link. */
            extdisplay_auto_pause(a, 1);
            extdisplay_setup_request(s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
        }
        break;
    default:
        break;
    }
    goto clamp_selection;
schedule_scan:
    if (*retry < sizeof retry_delays / sizeof retry_delays[0]) a->retry_at = now + retry_delays[(*retry)++];
    else a->recovering = 0;
clamp_selection:
    if (s->state == EXTDISPLAY_SETUP_LIST && a->selected >= s->count) a->selected = 0;
}

void extdisplay_auto_after_session(struct extdisplay_auto *a, struct extdisplay_setup *s)
{
    extdisplay_auto_pause(a, 0);
    a->enabled = 1;
    if (s->state == EXTDISPLAY_SETUP_IDLE || s->state == EXTDISPLAY_SETUP_LIST) extdisplay_setup_request(s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
}

int extdisplay_auto_step(struct extdisplay_auto *a, struct extdisplay_setup *s, double now)
{
    if (s->state != EXTDISPLAY_SETUP_LIST) return 0;
    if (a->retry_at && now < a->retry_at) return 0;
    if (a->retry_at || s->changed) {
        a->retry_at = 0;
        extdisplay_setup_request(s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
        return 1;
    }
    if (!a->enabled || a->suppressed) return 0;
    int choice = extdisplay_setup_automatic(s);
    if (choice < 0) return 0;
    if (!same_iface(&a->selection, &s->ifaces[choice])) a->preparation_retries = 0;
    a->selected = choice;
    a->selection = s->ifaces[choice];
    s->error[0] = s->reason[0] = '\0';
    a->enabled = a->recovering = 0;
    a->automatic_attempt = 1;
    extdisplay_setup_request(s, EXTDISPLAY_SETUP_PAIR, choice);
    return 1;
}

/* The broker's end of the channel is fd 3; everything else the child holds is
 * closed before it runs (the session owner's descriptor included). */
pid_t extdisplay_setup_spawn_broker(const char *path, int *control)
{
    int sv[2];
    if (!path || !control) { errno = EINVAL; return -1; }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) return -1;
    struct base_child child;
    const struct base_fd_map map = { sv[1], EXTDISPLAY_BROKER_FD };
    sigset_t none;
    sigemptyset(&none);
    char *const argv[] = { "extdisplay-broker", "--control-fd", "3", NULL };
    char *const env[] = { "LANG=C", "PATH=/usr/bin", NULL };
    const struct base_child_spec spec = { .path = path, .argv = argv, .envp = env, .map = &map, .nmaps = 1,
        .mask = &none, .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL };
    pid_t pid = base_child_start(&child, &spec) == 0 ? child.pid : -1;
    /* The control socket owns lifecycle/error reporting; transfer only the PID. */
    if (pid > 0) {
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        for (size_t i = base_child_pollfds(&child, fds, NULL); i > 0;) close(fds[--i].fd);
    }
    close(sv[1]);
    if (pid < 0) {
        close(sv[0]);
        return -1;
    }
    *control = sv[0];
    return pid;
}

void extdisplay_setup_reap_broker(pid_t pid)
{
    if (pid <= 0) return;
    pid_t done;
    do { done = waitpid(pid, NULL, WNOHANG); } while (done < 0 && errno == EINTR);
    if (done != 0) return;
    /* Let the broker process EOF and restore the link before sending a
     * signal. base_child_wait() kills on timeout, so observe via pidfd first. */
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    struct pollfd p = { (int)syscall(SYS_pidfd_open, pid, 0), POLLIN, 0 };
    if (p.fd >= 0) {
        int left, ready = 0;
        while ((left = base_deadline_left_ms(&deadline)) > 0 && (ready = poll(&p, 1, left)) < 0 && errno == EINTR) { }
        close(p.fd);
        if (ready > 0 && (p.revents & POLLIN)) { (void)base_child_wait(pid, 0, 0, NULL); return; }
    }
    kill(pid, SIGTERM);
    if (base_child_wait(pid, 1000, 0, NULL) < 0 && errno == ETIMEDOUT)
        (void)base_child_wait(pid, 0, 0, NULL);
}
