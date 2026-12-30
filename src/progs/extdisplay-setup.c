/*
 * The client of the broker's control socket (extdisplay-setup.h) and the
 * engines of the views. Each broker line
 * is checked against the state it arrives in. Anything unexpected, a line
 * over EXTDISPLAY_SETUP_LINE, or a descriptor where none belongs leaves the channel
 * broken. The address is kept only while waiting for the sender.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extdisplay-setup.h"
#include "base.h"
#include "net-util.h"
#include "peers.h"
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
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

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
    s->implicit_end = 0;
    s->trust = (struct extdisplay_trust){ .slot = -1 };
    s->state = EXTDISPLAY_SETUP_BROKEN;
    s->lobby = LOBBY_CLOSED;
    s->lan = EXTDISPLAY_LAN_OFF;
    s->cable_ready = s->lan_listening = 0;
    s->views = 0;
    return EXTDISPLAY_SETUP_EV_BROKEN;
}

/* Save the identity and reason through a possible late worker release. */
static void end_session(struct extdisplay_setup *s, const char *reason)
{
    int slot = s->active_slot;
    s->ended_host = s->candidates[slot];
    s->ended_slot = slot;
    snprintf(s->session_reason, sizeof s->session_reason, "%s",
             s->dropping && !strcmp(reason, "peer-closed") ? "released" : reason);
    s->late_release = !strcmp(s->session_reason, "peer-closed");
    s->candidates[slot] = (struct extdisplay_candidate){0};
    s->views &= ~(1u << slot);
    s->active_slot = -1;
    s->dropping = 0;
    s->lobby = LOBBY_WAITING;
}

/* A paired host by its name, once; more than are kept are only counted. */
static void host_add(struct extdisplay_setup *s, const char *name)
{
    int kept = s->host_count < EXTDISPLAY_SETUP_HOSTS ? s->host_count : EXTDISPLAY_SETUP_HOSTS;
    if (base_text_index(s->hosts, sizeof s->hosts[0], kept, name) >= 0) return;
    if (s->host_count++ < EXTDISPLAY_SETUP_HOSTS) snprintf(s->hosts[kept], sizeof s->hosts[0], "%s", name);
}

static void lobby_reset(struct extdisplay_setup *s)
{
    /* A guest leaves with its lobby; the pairing window is the network's, closed by its own line. */
    if (s->trust.kind != TRUST_CODE) s->trust = (struct extdisplay_trust){ .slot = -1 };
    memset(s->candidates, 0, sizeof s->candidates);
    s->host_count = s->host_code = s->dropping = 0;
    s->lobby = LOBBY_CLOSED;
    s->active_slot = s->pending_slot = s->candidate_slot = -1;
}

/* If another source remains, its lobby must already have seen the removals.
 * link names the source that ended: the cable, or the network (lan and wlan). */
static int source_ended(struct extdisplay_setup *s, enum extdisplay_link link, int other_ready)
{
    if (other_ready) {
        for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
            if (s->candidates[i].link &&
                (s->candidates[i].link == EXTDISPLAY_LINK_CABLE) == (link == EXTDISPLAY_LINK_CABLE)) return -1;
    } else {
        if (s->lobby == LOBBY_PAIRED) {
            end_session(s, "peer-closed");
            s->implicit_end = 1;
        }
        lobby_reset(s);
    }
    return 0;
}

void extdisplay_setup_init(struct extdisplay_setup *s, int fd)
{
    memset(s, 0, sizeof *s);
    s->fd = fd;
    s->stream = s->ended_slot = s->viewer_slot = s->updater_slot = -1;
    lobby_reset(s);
    s->state = EXTDISPLAY_SETUP_IDLE;
}

#define PHASE(p) (1u << EXTDISPLAY_SETUP_##p)
#define CROSSING (PHASE(CANCELLING) | PHASE(RELEASING))
#define TRUSTING(p) (1u << TRUST_##p)
#define UNTIL_RELEASE (PHASE(RELEASING) - 1)

int extdisplay_setup_request(struct extdisplay_setup *s, enum extdisplay_setup_command command, int selected)
{
    /* A new host's commands also step trust: from the states in trusting, of
     * kind (any kind from TRUST_IDLE), to next. */
    static const struct {
        const char *text; unsigned from; enum extdisplay_setup_state to;
        enum extdisplay_trust_kind kind; unsigned trusting; enum extdisplay_trust_state next;
    } commands[] = {
        [EXTDISPLAY_SETUP_SNAPSHOT] = { "snapshot", PHASE(IDLE) | PHASE(LIST), EXTDISPLAY_SETUP_SCANNING, 0, 0, 0 },
        [EXTDISPLAY_SETUP_PAIR] = { "pair", PHASE(LIST), EXTDISPLAY_SETUP_PAIRING, 0, 0, 0 },
        [EXTDISPLAY_SETUP_CANCEL] = { "cancel", PHASE(PAIRING) | PHASE(READY), EXTDISPLAY_SETUP_CANCELLING, 0, 0, 0 },
        [EXTDISPLAY_SETUP_RELEASE] = { "release", UNTIL_RELEASE, EXTDISPLAY_SETUP_RELEASING, 0, 0, 0 },
        [EXTDISPLAY_SETUP_CHOOSE] = { "choose", UNTIL_RELEASE, 0, 0, 0, 0 },
        [EXTDISPLAY_SETUP_DROP] = { "drop", UNTIL_RELEASE, 0, 0, 0, 0 },
        [EXTDISPLAY_SETUP_LAN_START] = { "lan start", UNTIL_RELEASE, 0, 0, 0, 0 },
        [EXTDISPLAY_SETUP_LAN_STOP] = { "lan stop", UNTIL_RELEASE, 0, 0, 0, 0 },
        [EXTDISPLAY_SETUP_PAIR_OPEN] = { "pair open", UNTIL_RELEASE, 0, TRUST_CODE, TRUSTING(IDLE), TRUST_ASKING },
        [EXTDISPLAY_SETUP_PAIR_CANCEL] = { "pair cancel", UNTIL_RELEASE, 0, TRUST_CODE,
                                           TRUSTING(ASKING) | TRUSTING(OPEN), TRUST_STOPPING },
        [EXTDISPLAY_SETUP_PAIR_ACCEPT] = { "pair accept", UNTIL_RELEASE, 0, TRUST_CODE, TRUSTING(CONFIRM), TRUST_SAVING },
        [EXTDISPLAY_SETUP_PAIR_DECLINE] = { "pair decline", UNTIL_RELEASE, 0, TRUST_CODE, TRUSTING(CONFIRM), TRUST_REFUSING },
        [EXTDISPLAY_SETUP_REMEMBER] = { "remember", UNTIL_RELEASE, 0, TRUST_CABLE, TRUSTING(IDLE), TRUST_ASKING },
        [EXTDISPLAY_SETUP_REMEMBER_ACCEPT] = { "remember accept", UNTIL_RELEASE, 0, TRUST_CABLE,
                                               TRUSTING(CONFIRM), TRUST_SAVING },
        [EXTDISPLAY_SETUP_REMEMBER_DECLINE] = { "remember decline", UNTIL_RELEASE, 0, TRUST_CABLE,
                                                TRUSTING(ASKING) | TRUSTING(CONFIRM), TRUST_IDLE },
        [EXTDISPLAY_SETUP_SEND_ON] = { "send on", UNTIL_RELEASE, 0, 0, 0, 0 },
        [EXTDISPLAY_SETUP_SEND_OFF] = { "send off", UNTIL_RELEASE, 0, 0, 0, 0 },
        [EXTDISPLAY_SETUP_SEND_NOW] = { "send now", UNTIL_RELEASE, 0, 0, 0, 0 },
        [EXTDISPLAY_SETUP_VIEWER_DROP] = { "viewer-drop", UNTIL_RELEASE, 0, 0, 0, 0 },
    };
    struct extdisplay_trust *t = &s->trust;
    if ((unsigned)command >= sizeof commands / sizeof commands[0] || (unsigned)s->state >= EXTDISPLAY_SETUP_RELEASED ||
        !(commands[command].from & (1u << s->state)) ||
        (commands[command].trusting && (!(commands[command].trusting & (1u << t->state)) ||
                                        (t->state != TRUST_IDLE && t->kind != commands[command].kind)))) {
        errno = EINVAL;
        return -1;
    }
    const char *text = commands[command].text;
    char line[EXTDISPLAY_SETUP_LINE];
    switch (command) {
    case EXTDISPLAY_SETUP_PAIR: {
        if (selected < 0 || selected >= s->count || s->changed) { errno = EINVAL; return -1; }
        const struct extdisplay_iface *i = &s->ifaces[selected];
        snprintf(line, sizeof line, "%s %s %d %s", text, i->name, i->ifindex, i->address);
        text = line;
        memcpy(s->pairing, i->name, sizeof s->pairing);
        s->progress[0] = '\0';
        break;
    }
    case EXTDISPLAY_SETUP_SNAPSHOT:
        s->count = s->scanned = s->changed = 0;
        break;
    case EXTDISPLAY_SETUP_RELEASE:
        s->scanning_on_release = s->state == EXTDISPLAY_SETUP_SCANNING;
        break;
    case EXTDISPLAY_SETUP_LAN_START:
        if (s->lan == EXTDISPLAY_LAN_STOPPING) { errno = EINVAL; return -1; }
        s->lan_requested = 1;
        if (s->lan != EXTDISPLAY_LAN_LISTENING) s->lan = EXTDISPLAY_LAN_STARTING;
        s->lan_error[0] = '\0';
        if (s->lan_wired) text = "lan start wired";
        break;
    case EXTDISPLAY_SETUP_LAN_STOP:
        s->lan_requested = 1;
        s->lan = EXTDISPLAY_LAN_STOPPING;
        break;
    case EXTDISPLAY_SETUP_CHOOSE: case EXTDISPLAY_SETUP_DROP:
        if (s->lobby == LOBBY_CLOSED || (unsigned)selected >= EXTDISPLAY_BROKER_SLOTS || !s->candidates[selected].link ||
            (command == EXTDISPLAY_SETUP_CHOOSE ? s->wait || s->pending_slot >= 0 || selected == s->active_slot ||
             (s->send == EXTDISPLAY_SEND_NOW && !strcmp(s->candidates[selected].peer_id, EXTDISPLAY_SETUP_SESSION)) :
                                                selected != s->active_slot || s->dropping)) {
            errno = EINVAL;
            return -1;
        }
        /* There is one choice in flight; gone clears it and the broker reuses slots round-robin. */
        snprintf(line, sizeof line, "%s %d%s", text, selected, command == EXTDISPLAY_SETUP_DROP ? " released" : "");
        text = line;
        if (command == EXTDISPLAY_SETUP_CHOOSE) s->pending_slot = selected;
        else s->dropping = 1;
        break;
    case EXTDISPLAY_SETUP_REMEMBER:
        /* Only a held session-code guest on the cable, with nothing chosen yet. */
        if (s->lobby == LOBBY_CLOSED || (unsigned)selected >= EXTDISPLAY_BROKER_SLOTS || selected == s->active_slot ||
            s->pending_slot >= 0 || s->candidates[selected].link != EXTDISPLAY_LINK_CABLE ||
            strcmp(s->candidates[selected].peer_id, EXTDISPLAY_SETUP_SESSION)) {
            errno = EINVAL;
            return -1;
        }
        /* fall through */
    case EXTDISPLAY_SETUP_REMEMBER_ACCEPT: case EXTDISPLAY_SETUP_REMEMBER_DECLINE:
        snprintf(line, sizeof line, "%s %d", text, command == EXTDISPLAY_SETUP_REMEMBER ? selected : t->slot);
        text = line;
        break;
    case EXTDISPLAY_SETUP_SEND_ON: case EXTDISPLAY_SETUP_SEND_OFF: case EXTDISPLAY_SETUP_SEND_NOW:
        s->send = command == EXTDISPLAY_SETUP_SEND_NOW ? EXTDISPLAY_SEND_NOW :
                  command == EXTDISPLAY_SETUP_SEND_ON ? EXTDISPLAY_SEND_TAKING : EXTDISPLAY_SEND_STOPPED;
        break;
    case EXTDISPLAY_SETUP_VIEWER_DROP:
        if ((unsigned)selected >= EXTDISPLAY_BROKER_SLOTS || !(s->views >> selected & 1u)) { errno = EINVAL; return -1; }
        snprintf(line, sizeof line, "%s %d", text, selected);
        text = line;
        break;
    default: /* CANCEL keeps the endpoint until its source-end report (there may be queued slots). */
        break;
    }
    if (base_packet_send(s->fd, text, strlen(text), NULL, 0, MSG_DONTWAIT) < 0) {
        broken(s, NULL, 0);
        return -1;
    }
    if (commands[command].to) s->state = commands[command].to;
    if (commands[command].trusting) {
        if (t->state == TRUST_IDLE)
            *t = (struct extdisplay_trust){ .kind = commands[command].kind,
                                            .slot = command == EXTDISPLAY_SETUP_REMEMBER ? selected : -1 };
        /* A guest not remembered (also before it named itself) is shown as it is. */
        if (command == EXTDISPLAY_SETUP_REMEMBER_DECLINE) {
            t->unanswered = t->state == TRUST_ASKING;
            t->outcome = TRUST_DECLINED;
            t->show = 1;
        }
        t->state = commands[command].next;
    }
    return 0;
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

/* The prefix replies keep the rest of the line as one value. */
enum { REPLY_ERROR, REPLY_HOST, REPLY_LAN_FAILED, REPLY_PAIRED, REPLY_CHANGED, REPLY_PREPARING, REPLY_IFACE,
       REPLY_END, REPLY_READY, REPLY_ENDED, REPLY_LAN, REPLY_PAIR, REPLY_WAITING,
       /* From here on with a slot. */
       REPLY_CANDIDATE, REPLY_CANDIDATE_REQUEST,
       REPLY_CANDIDATE_GONE, REPLY_SESSION_ENDED, REPLY_REMEMBER, REPLY_VIEWER, REPLY_VIEWER_ENDED,
       REPLY_UPDATER, REPLY_UPDATER_ENDED, REPLY_UPDATER_FLUSHED };
enum reply_flag { REPLY_IN_LOBBY = 1, REPLY_SCAN = 2 };
static const struct reply_spec {
    const char *verb;
    unsigned phases;
    int min, max; /* 0/0 is a prefix; max -1 permits more than min. */
    int fds, slot_at, flags;
} replies[] = {
    [REPLY_ERROR]     = { EXTDISPLAY_BROKER_ERROR, PHASE(PAIRING) | CROSSING | PHASE(SCANNING), 0, 0, 0, 0, 0 },
    [REPLY_HOST]      = { "host ", ~0u, 0, 0, 0, 0, 0 },
    [REPLY_LAN_FAILED] = { "lan failed ", ~0u, 0, 0, 0, 0, 0 },
    [REPLY_PAIRED]    = { "paired", ~0u, 1, 1, 1, 0, REPLY_IN_LOBBY },
    [REPLY_CHANGED]   = { "changed", ~0u, 1, 1, 0, 0, 0 },
    [REPLY_PREPARING] = { "preparing", PHASE(PAIRING) | CROSSING, 3, 3, 0, 0, 0 },
    [REPLY_IFACE]    = { "iface", PHASE(SCANNING) | PHASE(RELEASING), 6, 6, 0, 0, REPLY_SCAN },
    [REPLY_END]      = { "end", PHASE(SCANNING) | PHASE(RELEASING), 1, 1, 0, 0, REPLY_SCAN },
    [REPLY_READY]    = { "ready", PHASE(PAIRING) | CROSSING, 4, 4, 0, 0, 0 },
    [REPLY_ENDED]    = { "ended", ~0u, 2, 2, 0, 0, 0 },
    [REPLY_LAN]      = { "lan", ~0u, 2, -1, 0, 0, 0 },
    [REPLY_PAIR]     = { "pair", ~0u, 3, -1, 0, 0, 0 },
    [REPLY_WAITING]  = { "waiting", ~0u, 1, 1, 0, 0, 0 },
    [REPLY_CANDIDATE] = { "candidate", ~0u, 4, 5, 0, 1, REPLY_IN_LOBBY },
    [REPLY_CANDIDATE_REQUEST] = { "candidate-request", ~0u, 2, 2, 0, 1, REPLY_IN_LOBBY },
    [REPLY_CANDIDATE_GONE] = { "candidate-gone", ~0u, 2, 2, 0, 1, REPLY_IN_LOBBY },
    [REPLY_SESSION_ENDED] = { "session-ended", ~0u, 3, 3, 0, 1, REPLY_IN_LOBBY },
    [REPLY_REMEMBER] = { "remember", ~0u, 3, -1, 0, 2, REPLY_IN_LOBBY },
    [REPLY_VIEWER]   = { "viewer", ~0u, 5, 5, 1, 1, 0 },
    [REPLY_VIEWER_ENDED] = { "viewer-ended", ~0u, 3, 3, 0, 1, 0 },
    [REPLY_UPDATER] = { "updater", ~0u, 5, 5, 1, 1, 0 },
    [REPLY_UPDATER_ENDED] = { "updater-ended", ~0u, 3, 3, 0, 1, 0 },
    [REPLY_UPDATER_FLUSHED] = { "updater-flushed", ~0u, 2, 2, 0, 1, 0 },
};
/* Lines whose last value, from token at on, is the rest of the line: a name or a reason. */
static const struct { size_t cmd; const char *what; int at; } rest_values[] = {
    { REPLY_CANDIDATE, NULL, 4 }, { REPLY_PAIR, "name", 2 }, { REPLY_PAIR, "failed", 2 }, { REPLY_PAIR, "saved", 3 },
    { REPLY_REMEMBER, "name", 3 }, { REPLY_REMEMBER, "failed", 3 }, { REPLY_REMEMBER, "saved", 4 },
    { REPLY_VIEWER, NULL, 4 }, { REPLY_UPDATER, NULL, 4 },
};

enum { REASON_RELEASED, REASON_CANCELLED };
static const struct base_label session_reasons[] = {
    [REASON_RELEASED] = { "released", N_("The host stopped sharing its display.") },
    { "peer-closed", N_("The host disconnected.") },
    { "replaced", N_("Another host took over the display.") },
    { "error", N_("The connection ended, or the broker failed.") },
};
static const struct base_label reasons[] = {
    [REASON_RELEASED]  = { "released", N_("Disconnected.") },
    [REASON_CANCELLED] = { "cancelled", N_("Pairing cancelled.") },
    { "handshake-failed", N_("The sender failed the handshake. Check the code and try again.") },
    { "timeout", N_("The sender did not answer in time.") },
    { "carrier-lost", N_("The cable was unplugged. Waiting for the cable.") },
    { "error", N_("The connection ended, or the broker failed.") },
};
static const struct base_label pair_reasons[] = {
    { "timeout", N_("the time to type the code ran out") },
    { "cancelled", N_("pairing was stopped here") },
    { "declined", N_("the host was refused") },
    { "limit", N_("too many wrong codes were typed") },
    { "lan-off", N_("the receiver stopped listening on the network") },
};
static const struct base_label view_reasons[] = {
    { "peer-closed", N_("The other computer closed the window or disconnected.") },
    { "released", N_("It was ended here.") },
    { "replaced", N_("The picture went to another computer.") },
    { "off", N_("Paired computers may not show this screen any more.") },
    { "unpaired", N_("That computer is not paired any more.") },
    { "error", N_("The connection ended, or the program that sends the picture stopped.") },
};

/* LINK PEERID NAME, or "cable session", from tok[2] on: a host on a source that
 * is up. The cable only while it is ready, the network links only while the
 * LAN listens. */
static int host_parse(const struct extdisplay_setup *s, char *const tok[], int arity, struct extdisplay_candidate *c)
{
    enum extdisplay_link link = !strcmp(tok[2], "cable") ? EXTDISPLAY_LINK_CABLE :
                                !strcmp(tok[2], "lan") ? EXTDISPLAY_LINK_LAN :
                                !strcmp(tok[2], "wlan") ? EXTDISPLAY_LINK_WLAN : EXTDISPLAY_LINK_NONE;
    if (!link || !(link == EXTDISPLAY_LINK_CABLE ? s->cable_ready : s->lan_listening) ||
        (arity == 4 ? link != EXTDISPLAY_LINK_CABLE || strcmp(tok[3], EXTDISPLAY_SETUP_SESSION) :
         !base_peer_id_valid(tok[3]) ||
         !token_ok(tok[4], 1, sizeof c->name, NULL))) return -1;
    *c = (struct extdisplay_candidate){ .link = link };
    snprintf(c->peer_id, sizeof c->peer_id, "%s", tok[3]);
    if (arity == 5) snprintf(c->name, sizeof c->name, "%s", tok[4]);
    return 0;
}

enum extdisplay_setup_event extdisplay_setup_line(struct extdisplay_setup *s, const char *text, const int *fds, int nfds)
{
    char line[EXTDISPLAY_SETUP_LINE + 1], *tok[3 + EXTDISPLAY_BROKER_LAN_MAX] = {0};
    const int token_cap = (int)(sizeof tok / sizeof *tok);
    size_t n = text ? strlen(text) : 0;
    if ((unsigned)s->state >= EXTDISPLAY_SETUP_RELEASED || !n || n > EXTDISPLAY_SETUP_LINE) return broken(s, fds, nfds);
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)text[i] < 0x20 || (unsigned char)text[i] > 0x7e) return broken(s, fds, nfds);

    size_t cmd = REPLY_ERROR;
    int arity = 0;
    while (cmd <= REPLY_LAN_FAILED && strncmp(text, replies[cmd].verb, strlen(replies[cmd].verb))) cmd++;
    if (cmd > REPLY_LAN_FAILED) {
        memcpy(line, text, n + 1);
        for (char *p = line; arity < token_cap;) {
            int name = 0;
            for (size_t r = 0; arity >= 2 && r < sizeof rest_values / sizeof rest_values[0]; r++)
                name |= rest_values[r].cmd == cmd && rest_values[r].at == arity &&
                        (!rest_values[r].what || !strcmp(rest_values[r].what, tok[1]));
            char *e = name ? NULL : strchr(p, ' ');
            if (e == p || !*p) return broken(s, fds, nfds);
            tok[arity++] = p;
            if (e) *e = '\0';
            if (arity == 1)
                for (; cmd < sizeof replies / sizeof replies[0]; cmd++)
                    if (!strcmp(tok[0], replies[cmd].verb)) break;
            if (!e) break;
            p = e + 1;
        }
        if (arity == token_cap) return broken(s, fds, nfds);
    }
    unsigned phase = 1u << s->state;
    int crossing = (phase & CROSSING) != 0, releasing = phase == PHASE(RELEASING);
    if (cmd == sizeof replies / sizeof *replies) return broken(s, fds, nfds);
    const struct reply_spec *spec = &replies[cmd];
    if (!(phase & spec->phases) || nfds != spec->fds || arity < spec->min || (spec->max >= 0 && arity > spec->max) ||
        ((spec->flags & REPLY_SCAN) && releasing && !s->scanning_on_release) ||
        ((spec->flags & REPLY_IN_LOBBY) && s->lobby == LOBBY_CLOSED)) return broken(s, fds, nfds);
    int slot = -1;
    if (spec->slot_at) {
        const char *arg;
        slot = lobby_id(tok[spec->slot_at], &arg);
        if (slot < 0 || arg) return broken(s, fds, nfds);
    }

    s->implicit_end = s->waiting = 0;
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
        s->scanning_on_release = s->error_retry = 0;
        if (phase == PHASE(CANCELLING)) {
            reason = REASON_CANCELLED; /* pair refused just as cancel went out */
            s->error[0] = '\0';
        } else {
            base_copy_z(s->error, sizeof s->error, reply);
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
        int cable = (phase & (PHASE(PAIRING) | CROSSING)) != 0;
        if (peer ? (!cable && !s->lan_requested) ||
                   !token_ok(host + 5, 1, sizeof s->hosts[0], NULL) :
                   !cable || strcmp(host, "code")) return broken(s, fds, nfds);
        if (crossing && (!peer || s->lan == EXTDISPLAY_LAN_OFF)) return EXTDISPLAY_SETUP_EV_NONE;
        if (!peer) s->host_code = 1;
        else if (s->lobby == LOBBY_CLOSED) host_add(s, host + 5);
        return EXTDISPLAY_SETUP_EV_NONE;
    }
    case REPLY_CANDIDATE:
        if (s->candidates[slot].link || s->views >> slot & 1u || host_parse(s, tok, arity, &s->candidates[slot]) < 0)
            return broken(s, fds, nfds);
        s->candidate_slot = slot;
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_CANDIDATE;
    case REPLY_CANDIDATE_REQUEST:
    case REPLY_CANDIDATE_GONE:
        if (!s->candidates[slot].link || slot == s->active_slot) return broken(s, fds, nfds);
        s->candidate_slot = slot;
        if (cmd == REPLY_CANDIDATE_REQUEST) s->candidates[slot].requested = 1;
        else {
            s->candidates[slot] = (struct extdisplay_candidate){0};
            if (s->pending_slot == slot) s->pending_slot = -1;
            /* The broker ignores a remember command for a slot it has reported
             * gone. What came of an earlier one stays to be read. */
            struct extdisplay_trust *t = &s->trust;
            if (t->kind == TRUST_CABLE && t->slot == slot) {
                if (t->state != TRUST_IDLE) *t = (struct extdisplay_trust){0};
                t->slot = -1;
                t->show = t->unanswered = 0;
            }
        }
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_CANDIDATES;
    case REPLY_PAIR: case REPLY_REMEMBER: {
        /* Both trust flows report name/saved/failed. Code pairing also has
         * code/wrong/closed; remembering has a slot before the arguments. */
        struct extdisplay_trust *t = &s->trust;
        int cable = cmd == REPLY_REMEMBER, first = 2 + cable;
        const char *what = tok[1], *arg = tok[first];
        int one = arity == first + 1, two = arity == first + 2;
        int closing = t->state == TRUST_STOPPING || t->state == TRUST_REFUSING;
        if (t->kind != (cable ? TRUST_CABLE : TRUST_CODE) || (cable && slot != t->slot))
            return broken(s, fds, nfds);
        int named = one && !strcmp(what, "name") && token_ok(arg, 1, sizeof t->name, NULL);
        int failed = one && !strcmp(what, "failed");
        long wrong = !cable && one && !strcmp(what, "wrong") ? base_parse_uint(arg, 1, EXTDISPLAY_PAIR_ATTEMPTS, 1) : -1;
        if (t->state == TRUST_IDLE) {
            /* A late name or failure can cross an unanswered cable refusal. */
            if (!cable || !t->unanswered || !(named || failed)) return broken(s, fds, nfds);
            t->unanswered = 0;
            return EXTDISPLAY_SETUP_EV_NONE;
        }
        if (named && (cable ? t->state == TRUST_ASKING : t->state == TRUST_OPEN || closing)) {
            if (!cable && closing) return EXTDISPLAY_SETUP_EV_NONE;
            snprintf(t->name, sizeof t->name, "%s", arg);
            t->state = TRUST_CONFIRM;
        } else if (two && !strcmp(what, "saved") && t->state == TRUST_SAVING &&
                   base_peer_id_valid(arg) &&
                   token_ok(tok[first + 1], 1, sizeof t->name, NULL)) {
            snprintf(t->name, sizeof t->name, "%s", tok[first + 1]);
            host_add(s, t->name);
            t->outcome = TRUST_SAVED;
            if (cable) t->show = 1;
            t->state = TRUST_IDLE;
        } else if (failed) {
            snprintf(t->text, sizeof t->text, "%s", arg);
            t->outcome = TRUST_FAILED;
            if (cable) t->show = 1;
            t->state = TRUST_IDLE;
        } else if (!cable && two && !strcmp(what, "code")) {
            long seconds = base_parse_uint(tok[first + 1], 0, EXTDISPLAY_PAIR_SECONDS, 1);
            if (seconds < 0 || !token_ok(arg, EXTDISPLAY_PAIR_DIGITS, sizeof t->code, "0123456789"))
                return broken(s, fds, nfds);
            /* The code comes again if the host asking leaves, even across accept. */
            if (closing) return EXTDISPLAY_SETUP_EV_NONE;
            memcpy(t->code, arg, sizeof t->code);
            t->seconds = (int)seconds;
            t->deadline = 0;
            t->state = TRUST_OPEN;
        } else if (wrong > 0 && t->state != TRUST_ASKING) {
            t->wrong = (int)wrong;
        } else if (!cable && one && !strcmp(what, "closed") && extdisplay_setup_reason_text(arg, 2)) {
            snprintf(t->reason, sizeof t->reason, "%s", arg);
            t->outcome = TRUST_CLOSED;
            t->state = TRUST_IDLE;
        } else return broken(s, fds, nfds);
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_TRUST;
    }
    case REPLY_UPDATER: {
        struct extdisplay_candidate host;
        if (!base_socket_is(fds[0], AF_UNIX, SOCK_STREAM) || host_parse(s, tok, arity, &host) < 0)
            return broken(s, fds, nfds);
        if (releasing) { close(fds[0]); return EXTDISPLAY_SETUP_EV_NONE; }
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        s->stream = fds[0];
        s->updater_slot = slot;
        return EXTDISPLAY_SETUP_EV_UPDATER;
    }
    case REPLY_UPDATER_ENDED: case REPLY_UPDATER_FLUSHED:
        s->updater_slot = slot;
        return cmd == REPLY_UPDATER_ENDED ? EXTDISPLAY_SETUP_EV_UPDATER_ENDED : EXTDISPLAY_SETUP_EV_UPDATER_FLUSHED;
    case REPLY_VIEWER: case REPLY_PAIRED: {
        /* After "send now" the chosen viewer belongs to the lobby; otherwise
         * it opens independently. A report can cross its source's stop. */
        int now = s->send == EXTDISPLAY_SEND_NOW, stream = fds[0];
        if (!base_socket_is(stream, AF_UNIX, SOCK_STREAM)) return broken(s, fds, nfds);
        if (cmd == REPLY_VIEWER) {
            struct extdisplay_candidate viewer = {0};
            if (s->send == EXTDISPLAY_SEND_UNASKED || (now ? slot != s->pending_slot : s->candidates[slot].link != 0) ||
                s->views >> slot & 1u || host_parse(s, tok, arity, &viewer) < 0) return broken(s, fds, nfds);
            s->views |= 1u << slot;
            if (!now && (releasing || s->send != EXTDISPLAY_SEND_TAKING)) goto crossed_stream;
            s->viewer = viewer;
            s->viewer_slot = slot;
        } else if (now) return broken(s, fds, nfds);
        const int chosen = cmd == REPLY_PAIRED || now;
        if (chosen) {
            if (s->pending_slot < 0 || s->active_slot >= 0) return broken(s, fds, nfds);
            s->active_slot = s->pending_slot;
            s->pending_slot = s->ended_slot = -1;
            struct extdisplay_candidate *c = &s->candidates[s->active_slot];
            c->requested = 0;
            s->lobby = LOBBY_PAIRED;
            if (releasing || s->wait ||
                (c->link == EXTDISPLAY_LINK_CABLE ? phase == PHASE(CANCELLING) : s->lan == EXTDISPLAY_LAN_STOPPING))
                goto crossed_stream;
        }
        fcntl(stream, F_SETFD, FD_CLOEXEC);
        s->stream = stream;
        return chosen ? EXTDISPLAY_SETUP_EV_PAIRED : EXTDISPLAY_SETUP_EV_VIEWER;
    crossed_stream:
        close(stream); /* keep the slot for its end report */
        return EXTDISPLAY_SETUP_EV_NONE;
    }
    case REPLY_VIEWER_ENDED: case REPLY_SESSION_ENDED: {
        const int view = cmd == REPLY_VIEWER_ENDED, chosen = !view || s->send == EXTDISPLAY_SEND_NOW;
        if ((int)(s->views >> slot & 1u) != view || (chosen && slot != s->active_slot) ||
            !extdisplay_setup_reason_text(tok[2], view ? 3 : 1)) return broken(s, fds, nfds);
        if (view) s->viewer_slot = slot;
        if (chosen) end_session(s, tok[2]);
        else {
            s->views &= ~(1u << slot);
            snprintf(s->session_reason, sizeof s->session_reason, "%s", tok[2]);
        }
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : chosen ? EXTDISPLAY_SETUP_EV_SESSION_ENDED : EXTDISPLAY_SETUP_EV_VIEWER_ENDED;
    }
    case REPLY_WAITING:
        s->waiting = 1;
        return EXTDISPLAY_SETUP_EV_PROGRESS;
    case REPLY_CHANGED:
        if (!s->scanned && !s->scanning_on_release && phase != PHASE(SCANNING)) return broken(s, fds, nfds);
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
        long ifindex = base_parse_uint(tok[4], 1, INT_MAX, 1);
        if (ifindex < 0 || !base_net_ifname_valid(tok[1]) ||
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
            i->ifindex = (int)ifindex;
            snprintf(i->address, sizeof i->address, "%s", tok[5]);
        }
        return EXTDISPLAY_SETUP_EV_NONE;
    }
    case REPLY_END:
        s->scanned = 1;
        s->scanning_on_release = 0;
        if (s->scan_error) s->error[0] = '\0';
        s->scan_error = 0;
        event = releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_LIST;
        break;
    case REPLY_READY:
        if (s->cable_ready || strcmp(tok[1], s->pairing) || !token_ok(tok[2], 1, sizeof s->linklocal, IFNAME_CHARS ":%") ||
            base_parse_uint(tok[3], 1, 65535, 1) < 0) return broken(s, fds, nfds);
        s->cable_ready = 1;
        snprintf(s->linklocal, sizeof s->linklocal, "%s", tok[2]);
        snprintf(s->port, sizeof s->port, "%s", tok[3]);
        if (s->lobby == LOBBY_CLOSED) s->lobby = LOBBY_WAITING;
        if (crossing) return EXTDISPLAY_SETUP_EV_NONE;
        s->state = EXTDISPLAY_SETUP_READY;
        return EXTDISPLAY_SETUP_EV_READY;
    case REPLY_ENDED:
        for (size_t i = 0; i < sizeof reasons / sizeof reasons[0]; i++)
            if (!strcmp(tok[1], reasons[i].key)) { reason = (int)i; break; }
        if (reason < 0 || (reason == REASON_RELEASED && !releasing)) return broken(s, fds, nfds);
        if (phase == PHASE(SCANNING)) return EXTDISPLAY_SETUP_EV_NONE;
        if (phase == PHASE(CANCELLING)) reason = REASON_CANCELLED;
        s->error[0] = '\0';
        break;
    case REPLY_LAN_FAILED: case REPLY_LAN: {
        static const struct { const char *verb, *qualifier; int min, max; enum extdisplay_lan_state state; } states[] = {
            { "off", NULL, 2, 2, EXTDISPLAY_LAN_OFF }, { "waiting", NULL, 2, 2, EXTDISPLAY_LAN_WAITING },
            { "refused", "tor", 3, 3, EXTDISPLAY_LAN_REFUSED },
            { "listening", NULL, 3, 2 + EXTDISPLAY_BROKER_LAN_MAX, EXTDISPLAY_LAN_LISTENING },
        };
        enum extdisplay_lan_state next = EXTDISPLAY_LAN_FAILED;
        const char *error = "";
        char names[sizeof s->lan_ifaces] = "";
        if (!s->lan_requested) return broken(s, fds, nfds);
        if (cmd == REPLY_LAN_FAILED) {
            error = text + strlen(replies[cmd].verb);
            if (!*error) return broken(s, fds, nfds);
        } else {
            for (size_t i = 0; i < sizeof states / sizeof *states; i++)
                if (arity >= states[i].min && arity <= states[i].max && !strcmp(tok[1], states[i].verb) &&
                    (!states[i].qualifier || !strcmp(tok[2], states[i].qualifier))) { next = states[i].state; break; }
            if (next == EXTDISPLAY_LAN_FAILED) return broken(s, fds, nfds);
        }
        int listening = next == EXTDISPLAY_LAN_LISTENING;
        if (listening) {
            size_t used = 0;
            for (int i = 2; i < arity; i++) {
                if (!base_net_ifname_valid(tok[i])) return broken(s, fds, nfds);
                for (int j = 2; j < i; j++) if (!strcmp(tok[i], tok[j])) return broken(s, fds, nfds);
                used += (size_t)snprintf(names + used, sizeof names - used, "%s%s", i == 2 ? "" : ", ", tok[i]);
            }
            if (s->lobby == LOBBY_CLOSED) s->lobby = LOBBY_WAITING;
        } else if (s->lan_listening && source_ended(s, EXTDISPLAY_LINK_LAN, s->cable_ready) < 0)
            return broken(s, fds, nfds);
        s->lan_listening = listening;
        memcpy(s->lan_ifaces, names, sizeof names);
        snprintf(s->lan_error, sizeof s->lan_error, "%s", error);
        if (s->lan != EXTDISPLAY_LAN_STOPPING || next == EXTDISPLAY_LAN_OFF) s->lan = next;
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_LAN;
    }
    }
    if (cmd != REPLY_END && !(cmd == REPLY_ERROR && phase == PHASE(SCANNING))) {
        s->cable_ready = s->linklocal[0] = s->port[0] = s->host_code = 0;
        if (source_ended(s, EXTDISPLAY_LINK_CABLE, s->lan_listening && reason != REASON_RELEASED) < 0)
            return broken(s, fds, nfds);
        snprintf(s->reason, sizeof s->reason, "%s", reason < 0 ? "" : reasons[reason].key);
    }
    if (reason == REASON_RELEASED) {
        s->state = EXTDISPLAY_SETUP_RELEASED;
        s->lan = EXTDISPLAY_LAN_OFF;
        s->lan_listening = 0;
    } else if (!releasing) s->state = s->scanned ? EXTDISPLAY_SETUP_LIST : EXTDISPLAY_SETUP_IDLE;
    return releasing && reason != REASON_RELEASED ? EXTDISPLAY_SETUP_EV_NONE : event;
}

enum extdisplay_setup_event extdisplay_setup_read(struct extdisplay_setup *s)
{
    char buf[EXTDISPLAY_SETUP_LINE + 1];
    size_t nfds;
    int stream;
    if (s->state == EXTDISPLAY_SETUP_BROKEN) return EXTDISPLAY_SETUP_EV_BROKEN;
    ssize_t n = base_packet_recv(s->fd, buf, EXTDISPLAY_SETUP_LINE, &stream, 1, &nfds, MSG_DONTWAIT);
    /* A broker that ended with commands unread: the reset comes before what it said last. */
    if (n < 0 && errno == ECONNRESET)
        n = base_packet_recv(s->fd, buf, EXTDISPLAY_SETUP_LINE, &stream, 1, &nfds, MSG_DONTWAIT);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? EXTDISPLAY_SETUP_EV_NONE : broken(s, NULL, 0);
    if (n == 0) { /* the broker closed its end: released, or gone */
        if (nfds || (s->state != EXTDISPLAY_SETUP_RELEASING && s->state != EXTDISPLAY_SETUP_RELEASED))
            return broken(s, &stream, (int)nfds);
        s->implicit_end = s->cable_ready = s->lan_listening = 0;
        lobby_reset(s);
        s->lan = EXTDISPLAY_LAN_OFF;
        s->state = EXTDISPLAY_SETUP_RELEASED;
        return EXTDISPLAY_SETUP_EV_ENDED;
    }
    if (buf[n - 1] == '\n') n--;
    if (memchr(buf, '\0', (size_t)n)) return broken(s, &stream, (int)nfds);
    buf[n] = '\0';
    return extdisplay_setup_line(s, buf, &stream, (int)nfds);
}

const char *extdisplay_setup_reason_text(const char *reason, int kind)
{
#define LABELS(table) table, sizeof table / sizeof table[0]
    static const struct { const struct base_label *table; size_t n; const char *fallback; } kinds[] = {
        { LABELS(reasons), N_("The broker ended the pairing.") }, { LABELS(session_reasons), NULL },
        { LABELS(pair_reasons), NULL }, { LABELS(view_reasons), NULL },
    };
#undef LABELS
    return (unsigned)kind < sizeof kinds / sizeof kinds[0] ?
           base_label_lookup(kinds[kind].table, kinds[kind].n, reason, kinds[kind].fallback) : NULL;
}

static int same_iface(const struct extdisplay_iface *a, const struct extdisplay_iface *b)
{ return a->ifindex == b->ifindex && strcmp(a->address, b->address) == 0; }

/* Only the refusals the broker classes as retry are repeated automatically
 * (extdisplay-broker-protocol.h), never identity, isolation or configuration
 * refusals. Only finite bursts: never poll an idle, empty watch indefinitely. */
static const double retry_delays[] = { 0.5, 1.0, 2.0 };

void extdisplay_auto_init(struct extdisplay_auto *a)
{
    *a = (struct extdisplay_auto){ .enabled = 1, .choose_seconds = EXTDISPLAY_CHOOSE_SECONDS_DEFAULT,
                                   .countdown.slot = -1 };
}

static size_t excluded_index(const struct extdisplay_auto *a, const char *peer)
{
    for (size_t i = 0; i < a->n_excluded; i++)
        if (!strcmp(peer, a->excluded[i])) return i;
    return a->n_excluded;
}

static int exclude_peer(struct extdisplay_auto *a, const char *peer, int on)
{
    size_t i = excluded_index(a, peer);
    if (!*peer || (i < a->n_excluded) == on) return 0;
    if (!on) {
        if (i != --a->n_excluded) memcpy(a->excluded[i], a->excluded[a->n_excluded], sizeof *a->excluded);
    } else {
        void *p = reallocarray(a->excluded, a->n_excluded + 1, sizeof *a->excluded);
        if (!p) return -1;
        a->excluded = p;
        snprintf(a->excluded[a->n_excluded++], sizeof *a->excluded, "%s", peer);
    }
    return 0;
}

/* 1 when to is from's own paired host connecting again on as good a link or a
 * better one: a move, not a takeover. On the same link of this computer the host
 * has a better one of its own (its Ethernet after its Wi-Fi), or a new window.
 * All session-code guests share one ID, so those never count. */
static int own_move(const struct extdisplay_candidate *from, const struct extdisplay_candidate *to)
{
    return to->link && to->link <= from->link && strcmp(to->peer_id, EXTDISPLAY_SETUP_SESSION) && !strcmp(to->peer_id, from->peer_id);
}

struct extdisplay_choice extdisplay_auto_choice(const struct extdisplay_auto *a,
                                               const struct extdisplay_candidate candidates[EXTDISPLAY_BROKER_SLOTS],
                                               int active_slot, double now)
{
    const struct extdisplay_candidate *active = active_slot >= 0 ? &candidates[active_slot] : NULL;
    int request = -1, move = -1, move_rank = -1, def = -1, sole = -1, count = 0;
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
        const struct extdisplay_candidate *c = &candidates[i];
        const int paired = strcmp(c->peer_id, EXTDISPLAY_SETUP_SESSION) != 0;
        if (i == active_slot || !c->link || (a->paired_only && !paired)) continue;
        if (paired && c->requested && (request < 0 || c->seen_at < candidates[request].seen_at)) request = i;
        const int own = active ? own_move(active, c) : a->last[0] && !strcmp(c->peer_id, a->last);
        if ((active || !a->paired_only) && excluded_index(a, c->peer_id) < a->n_excluded) continue;
        int is_default = !strcmp(c->peer_id, a->default_host);
        if (is_default && (def < 0 || c->seen_at < candidates[def].seen_at)) def = i;
        /* The picture moves at once to the cable from nothing or from a network
         * session (paired hosts only), or to the shown host's own new connection;
         * never between two hosts on the network, and an unpaired session-code
         * guest never silently hijacks an active session. Of these the better
         * link comes first, then the default, then paired hosts, then unpaired
         * guests (rank 0); then the earliest.
         * A viewer that was cut off dials again: another one's cable waits for that. */
        int moves = own || (c->link == EXTDISPLAY_LINK_CABLE &&
                            (active ? paired && active->link != EXTDISPLAY_LINK_CABLE : !a->paired_only || now >= a->grace_until));
        int rank = 2 * is_default + paired;
        const struct extdisplay_candidate *m = move >= 0 ? &candidates[move] : NULL;
        if (moves && (!m || c->link < m->link ||
                      (c->link == m->link && (rank > move_rank || (rank == move_rank && c->seen_at < m->seen_at))))) {
            move = i;
            move_rank = rank;
        }
        sole = i;
        count++;
    }
    if (request >= 0) return (struct extdisplay_choice){ EXTDISPLAY_CHOICE_NOW, request, 0 };
    int target;
    if (move >= 0) {
        /* A paired host is shown at once; an unpaired cable guest counts down
         * on an idle screen so the person can remember or refuse it first, and
         * never takes over an active session automatically. */
        if (move_rank || (!active && !a->choose_seconds))
            return (struct extdisplay_choice){ EXTDISPLAY_CHOICE_NOW, move, 0 };
        if (active) return (struct extdisplay_choice){ .slot = -1 };
        target = move;
    } else if (active || now < a->grace_until || (def < 0 && count != 1)) {
        return (struct extdisplay_choice){ .slot = -1 };
    } else {
        target = def >= 0 ? def : sole;
    }
    if (a->countdown_stopped) return (struct extdisplay_choice){ .slot = -1 };
    /* Time is measured from when the eligible host first appeared; a previously
     * returned countdown for that slot retains its deadline. */
    double deadline = a->countdown.action == EXTDISPLAY_CHOICE_COUNTDOWN && a->countdown.slot == target ?
                      a->countdown.deadline : candidates[target].seen_at + a->choose_seconds;
    if (!a->choose_seconds || now >= deadline) return (struct extdisplay_choice){ EXTDISPLAY_CHOICE_NOW, target, 0 };
    return (struct extdisplay_choice){ EXTDISPLAY_CHOICE_COUNTDOWN, target, deadline };
}

int extdisplay_auto_release(struct extdisplay_auto *a, struct extdisplay_setup *s, int slot)
{
    if (slot >= 0 && slot == s->active_slot) {
        int marked = exclude_peer(a, s->candidates[slot].peer_id, 1);
        int err = errno;
        if (extdisplay_setup_request(s, EXTDISPLAY_SETUP_DROP, slot) < 0) return -1;
        if (marked < 0) errno = err;
        return marked;
    }
    /* The release crossed the broker's peer-closed: no drop is needed. */
    if (slot >= 0 && slot == s->ended_slot && s->late_release) {
        s->late_release = 0;
        snprintf(s->session_reason, sizeof s->session_reason, "%s", "released");
        return exclude_peer(a, s->ended_host.peer_id, 1);
    }
    return 0;
}

void extdisplay_auto_shown(struct extdisplay_auto *a, struct extdisplay_setup *s, int shown, double now)
{
    for (int i = 0; shown && a->hidden && i < EXTDISPLAY_BROKER_SLOTS; i++)
        if (s->candidates[i].link) s->candidates[i].seen_at = now;
    a->hidden = !shown;
}

void extdisplay_auto_pause(struct extdisplay_auto *a, int suppress)
{
    a->enabled = a->automatic_attempt = a->recovering = a->manual_pair = 0;
    a->suppressed = suppress;
    a->suppressed_iface = a->selection;
    a->scan_retries = a->preparation_retries = 0;
    a->retry_at = 0;
}

void extdisplay_auto_on_event(struct extdisplay_auto *a, struct extdisplay_setup *s,
                             enum extdisplay_setup_event ev, double now)
{
    unsigned *retry = &a->preparation_retries;
    if (ev == EXTDISPLAY_SETUP_EV_SESSION_ENDED ||
        ((ev == EXTDISPLAY_SETUP_EV_ENDED || ev == EXTDISPLAY_SETUP_EV_LAN) && s->implicit_end)) {
        a->grace_until = now + EXTDISPLAY_SETUP_GRACE_SECONDS;
        a->countdown_stopped = 0;
        const int cut_off = a->paired_only && (!strcmp(s->session_reason, "peer-closed") || !strcmp(s->session_reason, "error"));
        snprintf(a->last, sizeof a->last, "%s", cut_off ? s->ended_host.peer_id : "");
        /* The same paired host moving to its new connection is not demoted. */
        int replaced = !strcmp(s->session_reason, "replaced");
        s->handoff = replaced && s->pending_slot >= 0 && own_move(&s->ended_host, &s->candidates[s->pending_slot]);
        if ((!strcmp(s->session_reason, "released") || (replaced && !s->handoff)) &&
            exclude_peer(a, s->ended_host.peer_id, 1) < 0) {
            say("extdisplay: cannot remember an excluded host (%s)", strerror(errno));
            broken(s, NULL, 0);
        }
    }
    if (s->lobby == LOBBY_CLOSED) {
        a->countdown = (struct extdisplay_choice){ .slot = -1 };
        a->countdown_stopped = 0;
    }
    switch (ev) {
    case EXTDISPLAY_SETUP_EV_CANDIDATE:
        s->candidates[s->candidate_slot].seen_at = now;
        break;
    case EXTDISPLAY_SETUP_EV_CANDIDATES: {
        const struct extdisplay_candidate *c = &s->candidates[s->candidate_slot];
        if (!c->link && a->countdown.slot == s->candidate_slot) a->countdown = (struct extdisplay_choice){ .slot = -1 };
        if (c->requested) exclude_peer(a, c->peer_id, 0);
        break;
    }
    case EXTDISPLAY_SETUP_EV_PAIRED:
        a->countdown = (struct extdisplay_choice){ .slot = -1 };
        if (s->trust.state == TRUST_IDLE) s->trust.outcome = TRUST_NO_OUTCOME; /* the picture shows what happened */
        a->last[0] = '\0';
        if (a->paired_only) exclude_peer(a, s->candidates[s->active_slot].peer_id, 0);
        break;
    case EXTDISPLAY_SETUP_EV_TRUST:
        /* The window's time counts down here from when its code arrived. */
        if (s->trust.state == TRUST_OPEN && !s->trust.deadline) s->trust.deadline = now + s->trust.seconds;
        break;
    case EXTDISPLAY_SETUP_EV_CHANGED:
        /* An actual link notification can wake a failed scan after its burst
         * stops, but cannot bypass an active delay or renew that burst. */
        if (s->state == EXTDISPLAY_SETUP_LIST || s->state == EXTDISPLAY_SETUP_SCANNING)
            a->enabled = 1;
        /* A LAN-only refusal has no selected cable: any cable change counts. */
        if (s->wait == EXTDISPLAY_WAIT_REFUSAL && !a->suppressed_iface.ifindex) a->suppressed = 0;
        break;
    case EXTDISPLAY_SETUP_EV_LIST: {
        a->scan_retries = 0;
        int selected = -1, blocked = -1;
        for (int i = 0; i < s->count; i++) {
            if (same_iface(&a->selection, &s->ifaces[i])) selected = i;
            if (same_iface(&a->suppressed_iface, &s->ifaces[i])) blocked = i;
        }
        if (selected >= 0) a->selected = selected;
        else a->manual_pair = 0; /* never reuse the same row number for another device */
        if (a->suppressed) {
            if (blocked >= 0 ? s->ifaces[blocked].carrier && !a->suppressed_iface.carrier :
                               a->suppressed_iface.ifindex || s->wait != EXTDISPLAY_WAIT_REFUSAL) a->suppressed = 0;
            else if (blocked >= 0) a->suppressed_iface.carrier = s->ifaces[blocked].carrier;
        }
        if (s->wait == EXTDISPLAY_WAIT_REFUSAL && !s->changed && !a->suppressed && s->count) {
            extdisplay_auto_wait(a, s, EXTDISPLAY_WAIT_RESUME);
            break;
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
    case EXTDISPLAY_SETUP_EV_ENDED: {
        /* A pending resume owns the next scan and any manual choice. */
        if ((s->state != EXTDISPLAY_SETUP_IDLE && s->state != EXTDISPLAY_SETUP_LIST) || s->wait == EXTDISPLAY_WAIT_RESUME) break;
        /* The cable can recover without resetting the LAN lobby or its policy. */
        int retry_link = !s->wait && (!strcmp(s->reason, "carrier-lost") || !strcmp(s->reason, "timeout"));
        extdisplay_auto_pause(a, !retry_link);
        a->enabled = retry_link;
        extdisplay_setup_request(s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
        break;
    }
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

void extdisplay_auto_wait(struct extdisplay_auto *a, struct extdisplay_setup *s, enum extdisplay_wait_action action)
{
    s->wait = action;
    a->countdown = (struct extdisplay_choice){ .slot = -1 };
    extdisplay_auto_pause(a, action != EXTDISPLAY_WAIT_RESUME);
    if (action == EXTDISPLAY_WAIT_RESUME || s->state >= EXTDISPLAY_SETUP_RELEASING) return;
    if (s->state == EXTDISPLAY_SETUP_PAIRING || s->state == EXTDISPLAY_SETUP_READY)
        extdisplay_setup_request(s, EXTDISPLAY_SETUP_CANCEL, -1);
    if (s->lan != EXTDISPLAY_LAN_STOPPING)
        extdisplay_setup_request(s, EXTDISPLAY_SETUP_LAN_STOP, -1);
}

int extdisplay_auto_step(struct extdisplay_auto *a, struct extdisplay_setup *s, double now)
{
    if (s->wait == EXTDISPLAY_WAIT_RESUME && s->lan != EXTDISPLAY_LAN_STOPPING && s->state < EXTDISPLAY_SETUP_CANCELLING) {
        s->wait = EXTDISPLAY_WAIT_RUN;
        a->countdown_stopped = 0;
        a->enabled = 1;
        /* A scan already in flight or a live cable attempt need not be restarted. */
        if ((s->state != EXTDISPLAY_SETUP_IDLE && s->state != EXTDISPLAY_SETUP_LIST) ||
            extdisplay_setup_request(s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0)
            extdisplay_setup_request(s, EXTDISPLAY_SETUP_LAN_START, -1);
        return 1;
    }
    int changed = 0;
    if (!s->wait && s->lobby != LOBBY_CLOSED && s->state < EXTDISPLAY_SETUP_RELEASING) {
        struct extdisplay_trust *t = &s->trust;
        /* The person decides about a new host, or sees no screen of ours: nothing automatic. */
        int deciding = t->state != TRUST_IDLE || a->hidden;
        if (!deciding && t->show) {
            /* The guest is shown once remembered or refused, where it can be;
             * after a failure it counts down again, its reason shown. */
            t->show = 0;
            if (t->outcome == TRUST_FAILED) {
                s->candidates[t->slot].seen_at = now;
                a->countdown_stopped = 0;
            } else if (!a->paired_only && s->pending_slot < 0 &&
                       extdisplay_setup_request(s, EXTDISPLAY_SETUP_CHOOSE, t->slot) == 0) {
                changed = 1;
            }
        }
        struct extdisplay_choice choice = { .slot = -1 };
        if (s->pending_slot < 0 && !s->dropping && !deciding)
            choice = extdisplay_auto_choice(a, s->candidates, s->active_slot, now);
        int choose = choice.action == EXTDISPLAY_CHOICE_NOW;
        if (choose) {
            extdisplay_setup_request(s, EXTDISPLAY_SETUP_CHOOSE, choice.slot);
            choice = (struct extdisplay_choice){ .slot = -1 };
        }
        changed |= choose || a->countdown.slot != choice.slot || a->countdown.deadline != choice.deadline;
        a->countdown = choice;
    }
    if (s->state != EXTDISPLAY_SETUP_LIST || (a->retry_at && now < a->retry_at)) return changed;
    if (a->retry_at || s->changed) {
        a->retry_at = 0;
        extdisplay_setup_request(s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
        return 1;
    }
    if (s->wait || (!a->manual_pair && (!a->enabled || a->suppressed))) return changed;
    int choice = a->manual_pair ? a->selected : extdisplay_setup_automatic(s);
    if (choice < 0) return changed;
    if (!same_iface(&a->selection, &s->ifaces[choice])) a->preparation_retries = 0;
    a->selected = choice;
    a->selection = s->ifaces[choice];
    s->error[0] = s->reason[0] = '\0';
    a->enabled = a->recovering = 0;
    a->automatic_attempt = !a->manual_pair;
    a->manual_pair = 0;
    extdisplay_setup_request(s, EXTDISPLAY_SETUP_PAIR, choice);
    return 1;
}

/* A child with these descriptors; everything else it would hold is closed before
 * it runs (the session owner's descriptor included). In a process group of its
 * own: a signal to this program's group must not cut off what it still has to
 * say on the link; it ends by its channel. */
static pid_t spawn_with(const char *path, char *const argv[], char *const env[], const struct base_fd_map *map, size_t nmaps,
                        unsigned extra_sandbox)
{
    sigset_t none;
    sigemptyset(&none);
    const struct base_child_sandbox group = { .flags = BASE_SANDBOX_GROUP | extra_sandbox };
    const struct base_child_spec spec = { .path = path, .argv = argv, .envp = env, .map = map, .nmaps = nmaps,
        .mask = &none, .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL, .sandbox = &group };
    return base_child_start_pid(&spec);
}

pid_t extdisplay_setup_spawn_broker(const char *path, int *control)
{
    int sv[2];
    if (!path || !control) { errno = EINVAL; return -1; }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) return -1;
    char *const argv[] = { "extdisplay-broker", "--control-fd", "3", NULL };
    char *const env[] = { "LANG=C", "PATH=/usr/bin", NULL };
    pid_t pid = spawn_with(path, argv, env, &(const struct base_fd_map){ sv[1], EXTDISPLAY_BROKER_FD }, 1, 0);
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
    if (waitpid(pid, NULL, WNOHANG) != 0) return;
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

/* An engine with the view's stream, which is closed here either way; *control is
 * the panel's end of its counters (-1: the view goes without them). */
static pid_t view_spawn(int stream, const char *viewer, int *control)
{
    /* The shared display's runtime directory, as process 1 gives it to its programs. */
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char runtime[256];
    snprintf(runtime, sizeof runtime, "XDG_RUNTIME_DIR=%s", dir && *dir ? dir : "/run/user/0");
    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) say("extdisplay: no counters for a view (%s)", strerror(errno));
    const size_t nfds = sv[1] < 0 ? 1 : 2;
    const struct base_fd_map map[] = { { stream, 3 }, { sv[1], 4 } };
    char *const argv[] = { "locachy-extdisplay-send", "--stream", "3", "--viewer", (char *)viewer,
                           nfds > 1 ? "--control" : NULL, "4", NULL };
    char *const env[] = { "LANG=C", "PATH=/usr/bin", runtime, NULL };
    pid_t pid = spawn_with(EXTDISPLAY_SEND_PROGRAM, argv, env, map, nfds,
                           BASE_SANDBOX_NNP | (geteuid() == 0 ? BASE_SANDBOX_CLEAR_CAPS : 0));
    int error = errno;
    close(stream);
    base_close(sv[1]);
    if (pid < 0) base_close(sv[0]);
    *control = pid < 0 ? -1 : sv[0];
    errno = error;
    return pid;
}

void extdisplay_views_init(struct extdisplay_views *v)
{
    *v = (struct extdisplay_views){ .fd = epoll_create1(EPOLL_CLOEXEC) };
}

struct extdisplay_engine *extdisplay_views_current(struct extdisplay_views *v)
{
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if (v->engines[i].pid > 0 && v->engines[i].slot >= 0) return &v->engines[i];
    return NULL;
}

/* An engine has two descriptors in the set: its end, and what it says. */
enum { ENGINE_ENDED, ENGINE_SAYS, ENGINE_EVENTS };

static int engine_watch(struct extdisplay_views *v, const struct extdisplay_engine *e, int what, int fd)
{
    struct epoll_event ready = { .events = EPOLLIN, .data.u32 = (uint32_t)((e - v->engines) * ENGINE_EVENTS + what) };
    return epoll_ctl(v->fd, EPOLL_CTL_ADD, fd, &ready);
}

/* Its process has been waited for; its descriptors leave the set as they are closed. */
static void engine_free(struct extdisplay_engine *e)
{
    base_close(e->pidfd);
    base_close(e->control);
    *e = (struct extdisplay_engine){0};
}

int extdisplay_views_on_event(struct extdisplay_views *v, struct extdisplay_setup *s, enum extdisplay_setup_event ev)
{
    const int now = s->send == EXTDISPLAY_SEND_NOW; /* the views are the lobby's sessions */
    struct extdisplay_engine *e = v->engines, *const end = e + EXTDISPLAY_BROKER_SLOTS;
    if (ev == (now ? EXTDISPLAY_SETUP_EV_SESSION_ENDED : EXTDISPLAY_SETUP_EV_VIEWER_ENDED)) /* none, when its engine ended first */
        for (; e < end; e++) if (e->pid > 0 && e->slot == s->viewer_slot) e->slot = -1;
    if (ev != (now ? EXTDISPLAY_SETUP_EV_PAIRED : EXTDISPLAY_SETUP_EV_VIEWER)) return 0;
    int stream = s->stream, control = -1, error = 0;
    s->stream = -1;
    while (e < end && e->pid > 0) e++;
    pid_t pid = -1;
    v->why = NULL;
    if (e < end) pid = view_spawn(stream, s->viewer.name, &control);
    else { close(stream); errno = EAGAIN; }
    if (pid > 0) {
        *e = (struct extdisplay_engine){ .pid = pid, .pidfd = (int)syscall(SYS_pidfd_open, pid, 0), .control = control,
                                         .slot = s->viewer_slot, .pictures_s = -1, .kbytes_s = -1 };
        snprintf(e->name, sizeof e->name, "%s", s->viewer.name);
        if (e->pidfd < 0 || engine_watch(v, e, ENGINE_ENDED, e->pidfd) < 0 ||
            (control >= 0 && engine_watch(v, e, ENGINE_SAYS, control) < 0)) {
            error = errno;
            kill(pid, SIGKILL);
            (void)base_child_wait(pid, 0, 0, NULL);
            engine_free(e);
        }
    } else error = errno ? errno : ECHILD;
    if (!error) {
        say("extdisplay: this computer's picture goes to %s", s->viewer.name);
        return 0;
    }
    say("extdisplay: cannot start the engine for %s (%s)", s->viewer.name, strerror(error));
    extdisplay_setup_request(s, EXTDISPLAY_SETUP_VIEWER_DROP, s->viewer_slot);
    errno = error;
    return -1;
}

/* A stats line. An answer makes rates with the answer before it, unless this
 * panel did not ask for a while (nobody saw it) or it comes at once. */
static void engine_stats(struct extdisplay_engine *e, const struct extdisplay_view_stats *stats, double now)
{
    e->stats = *stats;
    if (!e->asked) return;
    const double apart = e->answer.at > 0 ? now - e->answer.at : 0;
    const int rates = apart > 0.5 && apart < 3;
    e->pictures_s = rates ? (double)(stats->pictures - e->answer.pictures) / apart : -1;
    e->kbytes_s = rates ? (double)(stats->kbytes - e->answer.kbytes) / apart : -1;
    e->answer.at = now;
    e->answer.pictures = stats->pictures;
    e->answer.kbytes = stats->kbytes;
    e->asked = 0;
}

static void engine_says(struct extdisplay_views *v, struct extdisplay_engine *e, double now)
{
    char line[192];
    ssize_t n;
    while ((n = base_packet_recv(e->control, line, sizeof line - 1, NULL, 0, NULL, MSG_DONTWAIT)) > 0) {
        struct extdisplay_view_stats st = { .known = 1 };
        int end = 0;
        line[n] = '\0';
        if (sscanf(line, "stats %u %u %u %u %15s %15s %llu %llu %d %d%n %u %u%n", &st.width, &st.height, &st.scale_milli, &st.fps,
                   st.codec, st.backend, &st.pictures, &st.kbytes, &st.delay_ms, &st.on_gpu, &end, &st.asked_width,
                   &st.asked_height, &end) >= 10 && !line[end])
            engine_stats(e, &st, now);
        else if (!strcmp(line, "state locked") || !strcmp(line, "state shown")) e->locked = !strcmp(line, "state locked");
        else if (!strcmp(line, "state gaming")) v->why = N_("An exclusive gaming session has this computer.");
        else if (!strcmp(line, "state stopped")) v->why = N_("The shared desktop has ended or cannot start.");
        else say("extdisplay: the engine for %s said something unknown", e->name);
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    /* It tells no more; the view goes on. */
    close(e->control);
    e->control = -1;
    e->pictures_s = e->kbytes_s = -1;
}

void extdisplay_views_ask(struct extdisplay_views *v)
{
    struct extdisplay_engine *e = extdisplay_views_current(v);
    if (e && e->control >= 0 && !e->asked)
        e->asked = base_packet_send(e->control, "stats", sizeof "stats" - 1, NULL, 0, MSG_DONTWAIT) == 0;
}

void extdisplay_views_service(struct extdisplay_views *v, double now)
{
    struct epoll_event ready[EXTDISPLAY_BROKER_SLOTS * ENGINE_EVENTS];
    int n = epoll_wait(v->fd, ready, EXTDISPLAY_BROKER_SLOTS * ENGINE_EVENTS, 0);
    for (int i = 0; i < n; i++) {
        struct extdisplay_engine *e = &v->engines[ready[i].data.u32 / ENGINE_EVENTS];
        if (e->pid <= 0) continue; /* its end came first */
        if (ready[i].data.u32 % ENGINE_EVENTS == ENGINE_SAYS) {
            engine_says(v, e, now);
            continue;
        }
        if (e->control >= 0) engine_says(v, e, now); /* its last words */
        int status = 0;
        (void)base_child_wait(e->pid, 0, 0, &status);
        say("extdisplay: the engine for %s ended (status %d)", e->name,
            WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
        /* It failed, which the broker takes for the viewer's end; its word can also have come first. */
        if (status && !v->why && (e->slot >= 0 || !extdisplay_views_current(v))) v->why = extdisplay_setup_reason_text("error", 3);
        engine_free(e);
    }
}

void extdisplay_views_close(struct extdisplay_views *v)
{
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
        struct extdisplay_engine *e = &v->engines[i];
        if (e->pid <= 0) continue;
        extdisplay_setup_reap_broker(e->pid);
        engine_free(e);
    }
    base_close(v->fd);
    v->fd = -1;
}
