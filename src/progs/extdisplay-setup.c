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
    s->candidates[slot] = (struct extdisplay_candidate){0};
    s->active_slot = -1;
    s->dropping = 0;
    s->lobby = LOBBY_WAITING;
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
    s->stream = s->ended_slot = -1;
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
    case EXTDISPLAY_SETUP_CANCEL:
        /* Keep the endpoint until its source-end report (there may be queued slots). */
        break;
    case EXTDISPLAY_SETUP_LAN_START:
        if (s->lan == EXTDISPLAY_LAN_STOPPING) { errno = EINVAL; return -1; }
        s->lan_requested = 1;
        if (s->lan != EXTDISPLAY_LAN_LISTENING) s->lan = EXTDISPLAY_LAN_STARTING;
        s->lan_error[0] = '\0';
        break;
    case EXTDISPLAY_SETUP_LAN_STOP:
        s->lan_requested = 1;
        s->lan = EXTDISPLAY_LAN_STOPPING;
        break;
    case EXTDISPLAY_SETUP_CHOOSE: case EXTDISPLAY_SETUP_DROP:
        if (s->lobby == LOBBY_CLOSED || (unsigned)selected >= EXTDISPLAY_BROKER_SLOTS || !s->candidates[selected].link ||
            (command == EXTDISPLAY_SETUP_CHOOSE ? s->wait || s->pending_slot >= 0 || selected == s->active_slot :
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
    default:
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
       REPLY_END, REPLY_READY, REPLY_ENDED, REPLY_LAN, REPLY_PAIR, REPLY_CANDIDATE, REPLY_CANDIDATE_REQUEST,
       REPLY_CANDIDATE_GONE, REPLY_SESSION_ENDED, REPLY_REMEMBER };
static const struct { const char *verb; unsigned phases; int arity, fds; } replies[] = {
    [REPLY_ERROR]     = { EXTDISPLAY_BROKER_ERROR, PHASE(PAIRING) | CROSSING | PHASE(SCANNING), 0, 0 },
    [REPLY_HOST]      = { "host ", ~0u, 0, 0 },
    [REPLY_LAN_FAILED] = { "lan failed ", ~0u, 0, 0 },
    [REPLY_PAIRED]    = { "paired", ~0u, 1, 1 },
    [REPLY_CHANGED]   = { "changed", ~0u, 1, 0 },
    [REPLY_PREPARING] = { "preparing", PHASE(PAIRING) | CROSSING, 3, 0 },
    [REPLY_IFACE]    = { "iface", PHASE(SCANNING) | PHASE(RELEASING), 6, 0 },
    [REPLY_END]      = { "end", PHASE(SCANNING) | PHASE(RELEASING), 1, 0 },
    [REPLY_READY]    = { "ready", PHASE(PAIRING) | CROSSING, 4, 0 },
    [REPLY_ENDED]    = { "ended", ~0u, 2, 0 },
    [REPLY_LAN]      = { "lan", ~0u, -1, 0 },
    [REPLY_PAIR]     = { "pair", ~0u, -1, 0 },
    [REPLY_CANDIDATE] = { "candidate", ~0u, -1, 0 },
    [REPLY_CANDIDATE_REQUEST] = { "candidate-request", ~0u, 2, 0 },
    [REPLY_CANDIDATE_GONE] = { "candidate-gone", ~0u, 2, 0 },
    [REPLY_SESSION_ENDED] = { "session-ended", ~0u, 3, 0 },
    [REPLY_REMEMBER] = { "remember", ~0u, -1, 0 },
};
/* Lines whose last value, from token at on, is the rest of the line: a name or a reason. */
static const struct { size_t cmd; const char *what; int at; } rest_values[] = {
    { REPLY_CANDIDATE, NULL, 4 }, { REPLY_PAIR, "name", 2 }, { REPLY_PAIR, "failed", 2 }, { REPLY_PAIR, "saved", 3 },
    { REPLY_REMEMBER, "name", 3 }, { REPLY_REMEMBER, "failed", 3 }, { REPLY_REMEMBER, "saved", 4 },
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
    if (cmd == sizeof replies / sizeof replies[0] || !(phase & replies[cmd].phases) || nfds != replies[cmd].fds ||
        (replies[cmd].arity >= 0 && arity != replies[cmd].arity) ||
        (cmd == REPLY_CANDIDATE && arity != 4 && arity != 5) ||
        ((cmd == REPLY_PAIR || cmd == REPLY_REMEMBER) && arity < 3) ||
        ((cmd == REPLY_END || cmd == REPLY_IFACE) && releasing && !s->scanning_on_release)) return broken(s, fds, nfds);
    if ((cmd == REPLY_PAIRED || cmd >= REPLY_CANDIDATE) && s->lobby == LOBBY_CLOSED)
        return broken(s, fds, nfds);
    int slot = -1;
    if (cmd >= REPLY_CANDIDATE) {
        const char *at = tok[cmd == REPLY_REMEMBER ? 2 : 1];
        slot = at[0] - '0';
        if (at[1] || (unsigned)slot >= EXTDISPLAY_BROKER_SLOTS) return broken(s, fds, nfds);
    }

    /* Decimal index, port, count or window's seconds left, with no sign, leading
     * zero, or suffix; only the seconds left may be 0. */
    const char *value = NULL;
    long number = 0, min = 1, max = 0;
    if (cmd == REPLY_IFACE) {
        value = tok[4];
        max = INT_MAX;
    } else if (cmd == REPLY_READY) {
        value = tok[3];
        max = 65535;
    } else if (cmd == REPLY_PAIR && arity == 4 && !strcmp(tok[1], "code")) {
        value = tok[3];
        min = 0;
        max = EXTDISPLAY_PAIR_SECONDS;
    } else if (cmd == REPLY_PAIR && arity == 3 && !strcmp(tok[1], "wrong")) {
        value = tok[2];
        max = EXTDISPLAY_PAIR_ATTEMPTS;
    }
    if (value) {
        char *end;
        if (value[0] < '0' || value[0] > '9' || (value[0] == '0' && (value[1] || min))) return broken(s, fds, nfds);
        errno = 0;
        number = strtol(value, &end, 10);
        if (errno || *end || number > max) return broken(s, fds, nfds);
    }
    s->implicit_end = 0;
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
        else if (s->lobby == LOBBY_CLOSED && s->host_count++ < EXTDISPLAY_SETUP_HOSTS)
            snprintf(s->hosts[s->host_count - 1], sizeof s->hosts[0], "%s", host + 5);
        return EXTDISPLAY_SETUP_EV_NONE;
    }
    case REPLY_CANDIDATE: {
        struct extdisplay_candidate *c = &s->candidates[slot];
        /* The cable only while it is ready, the network links only while the LAN listens. */
        enum extdisplay_link link = !strcmp(tok[2], "cable") ? EXTDISPLAY_LINK_CABLE :
                                    !strcmp(tok[2], "lan") ? EXTDISPLAY_LINK_LAN :
                                    !strcmp(tok[2], "wlan") ? EXTDISPLAY_LINK_WLAN : EXTDISPLAY_LINK_NONE;
        if (!link || !(link == EXTDISPLAY_LINK_CABLE ? s->port[0] : s->lan_ifaces[0]) || c->link ||
            (arity == 4 ? link != EXTDISPLAY_LINK_CABLE || strcmp(tok[3], EXTDISPLAY_SETUP_SESSION) :
             !token_ok(tok[3], EXTDISPLAY_PAIR_ID_MIN, sizeof c->peer_id, "0123456789abcdef") ||
             !token_ok(tok[4], 1, sizeof c->name, NULL))) return broken(s, fds, nfds);
        *c = (struct extdisplay_candidate){ .link = link };
        snprintf(c->peer_id, sizeof c->peer_id, "%s", tok[3]);
        if (arity == 5) snprintf(c->name, sizeof c->name, "%s", tok[4]);
        s->candidate_slot = slot;
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_CANDIDATE;
    }
    case REPLY_CANDIDATE_REQUEST:
    case REPLY_CANDIDATE_GONE:
        if (!s->candidates[slot].link || slot == s->active_slot) return broken(s, fds, nfds);
        s->candidate_slot = slot;
        if (cmd == REPLY_CANDIDATE_REQUEST) s->candidates[slot].requested = 1;
        else {
            s->candidates[slot] = (struct extdisplay_candidate){0};
            if (s->pending_slot == slot) s->pending_slot = -1;
            /* The broker ignores a remember command for a slot it has reported gone. */
            if (s->trust.kind == TRUST_CABLE && s->trust.slot == slot) s->trust = (struct extdisplay_trust){ .slot = -1 };
        }
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_CANDIDATES;
    case REPLY_PAIR: {
        /* The pairing window, after pair open: its code and seconds left, wrong
         * codes, the host that typed it, then saved, closed or failed. The code
         * comes again when the host asking leaves (also across pair accept):
         * the window is open for the next. A code or name that crosses pair
         * cancel or decline is checked, not shown; the broker ignores a cancel,
         * accept or decline once the window is closed or nobody is asking. */
        struct extdisplay_trust *t = &s->trust;
        const char *what = tok[1];
        int closing = t->state == TRUST_STOPPING || t->state == TRUST_REFUSING;
        if (t->kind != TRUST_CODE || t->state == TRUST_IDLE) return broken(s, fds, nfds);
        if (!strcmp(what, "code") && arity == 4) {
            if (!token_ok(tok[2], EXTDISPLAY_PAIR_DIGITS, sizeof t->code, "0123456789")) return broken(s, fds, nfds);
            if (closing) return EXTDISPLAY_SETUP_EV_NONE;
            memcpy(t->code, tok[2], sizeof t->code);
            t->seconds = (int)number;
            t->deadline = 0;
            t->state = TRUST_OPEN;
        } else if (!strcmp(what, "wrong") && arity == 3 && t->state != TRUST_ASKING) {
            t->wrong = (int)number;
        } else if (!strcmp(what, "name") && arity == 3) {
            if (!token_ok(tok[2], 1, sizeof t->name, NULL) || (t->state != TRUST_OPEN && !closing))
                return broken(s, fds, nfds);
            if (closing) return EXTDISPLAY_SETUP_EV_NONE;
            snprintf(t->name, sizeof t->name, "%s", tok[2]);
            t->state = TRUST_CONFIRM;
        } else if (!strcmp(what, "saved") && arity == 4 && t->state == TRUST_SAVING &&
                   token_ok(tok[2], EXTDISPLAY_PAIR_ID_MIN, EXTDISPLAY_SETUP_PEER_ID, "0123456789abcdef") &&
                   token_ok(tok[3], 1, sizeof t->name, NULL)) {
            snprintf(t->name, sizeof t->name, "%s", tok[3]);
            t->outcome = TRUST_SAVED;
            t->state = TRUST_IDLE;
        } else if (!strcmp(what, "closed") && arity == 3 && extdisplay_setup_reason_text(tok[2], 2)) {
            snprintf(t->reason, sizeof t->reason, "%s", tok[2]);
            t->outcome = TRUST_CLOSED;
            t->state = TRUST_IDLE;
        } else if (!strcmp(what, "failed") && arity == 3) {
            snprintf(t->text, sizeof t->text, "%s", tok[2]);
            t->outcome = TRUST_FAILED;
            t->state = TRUST_IDLE;
        } else return broken(s, fds, nfds);
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_TRUST;
    }
    case REPLY_REMEMBER: {
        /* Remembering the guest at trust.slot, after remember SLOT: its name,
         * then saved, or failed at any step (a host that keeps no credential
         * fails with that reason). One name or failure crossing a refusal sent
         * before the name is checked, not shown. */
        struct extdisplay_trust *t = &s->trust;
        const char *what = tok[1];
        int named = !strcmp(what, "name") && arity == 4 && token_ok(tok[3], 1, sizeof t->name, NULL);
        int failed = !strcmp(what, "failed") && arity == 4;
        if (t->kind != TRUST_CABLE || slot != t->slot) return broken(s, fds, nfds);
        if (t->state == TRUST_IDLE && t->unanswered && (named || failed)) {
            t->unanswered = 0;
            return EXTDISPLAY_SETUP_EV_NONE;
        }
        if (t->state == TRUST_IDLE) return broken(s, fds, nfds);
        if (named && t->state == TRUST_ASKING) {
            snprintf(t->name, sizeof t->name, "%s", tok[3]);
            t->state = TRUST_CONFIRM;
        } else if (!strcmp(what, "saved") && arity == 5 && t->state == TRUST_SAVING &&
                   token_ok(tok[3], EXTDISPLAY_PAIR_ID_MIN, EXTDISPLAY_SETUP_PEER_ID, "0123456789abcdef") &&
                   token_ok(tok[4], 1, sizeof t->name, NULL)) {
            snprintf(t->name, sizeof t->name, "%s", tok[4]);
            t->outcome = TRUST_SAVED;
            t->show = 1;
            t->state = TRUST_IDLE;
        } else if (failed) {
            snprintf(t->text, sizeof t->text, "%s", tok[3]);
            t->outcome = TRUST_FAILED;
            t->show = 1;
            t->state = TRUST_IDLE;
        } else return broken(s, fds, nfds);
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_TRUST;
    }
    case REPLY_PAIRED: {
        int stream = fds[0];
        if (!base_socket_is(stream, AF_UNIX, SOCK_STREAM) ||
            s->pending_slot < 0 || s->active_slot >= 0) return broken(s, fds, nfds);
        s->active_slot = s->pending_slot;
        s->pending_slot = s->ended_slot = -1;
        struct extdisplay_candidate *c = &s->candidates[s->active_slot];
        c->requested = 0;
        s->lobby = LOBBY_PAIRED;
        if (releasing || s->wait ||
            (c->link == EXTDISPLAY_LINK_CABLE ? phase == PHASE(CANCELLING) : s->lan == EXTDISPLAY_LAN_STOPPING)) {
            /* A stream can cross its source's stop. Keep the slot for its end report. */
            close(stream);
            return EXTDISPLAY_SETUP_EV_NONE;
        }
        fcntl(stream, F_SETFD, FD_CLOEXEC);
        s->stream = stream;
        return EXTDISPLAY_SETUP_EV_PAIRED;
    }
    case REPLY_SESSION_ENDED:
        if (slot != s->active_slot || !extdisplay_setup_reason_text(tok[2], 1)) return broken(s, fds, nfds);
        end_session(s, tok[2]);
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_SESSION_ENDED;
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
        s->scanning_on_release = 0;
        if (s->scan_error) s->error[0] = '\0';
        s->scan_error = 0;
        event = releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_LIST;
        break;
    case REPLY_READY:
        if (s->port[0] || strcmp(tok[1], s->pairing) || !token_ok(tok[2], 1, sizeof s->linklocal, IFNAME_CHARS ":%"))
            return broken(s, fds, nfds);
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
        enum extdisplay_lan_state next;
        const char *error = "";
        char names[sizeof s->lan_ifaces] = "";
        size_t used = 0;
        if (!s->lan_requested) return broken(s, fds, nfds);
        if (cmd == REPLY_LAN_FAILED) {
            error = text + strlen(replies[cmd].verb);
            if (!*error) return broken(s, fds, nfds);
            next = EXTDISPLAY_LAN_FAILED;
        } else if (arity == 2 && !strcmp(tok[1], "off")) next = EXTDISPLAY_LAN_OFF;
        else if (arity == 2 && !strcmp(tok[1], "waiting")) next = EXTDISPLAY_LAN_WAITING;
        else if (arity == 3 && !strcmp(tok[1], "refused") && !strcmp(tok[2], "tor")) next = EXTDISPLAY_LAN_REFUSED;
        else if (arity >= 3 && arity <= 2 + EXTDISPLAY_BROKER_LAN_MAX && !strcmp(tok[1], "listening")) {
            next = EXTDISPLAY_LAN_LISTENING;
            for (int i = 2; i < arity; i++) {
                if (!token_ok(tok[i], 1, EXTDISPLAY_SETUP_NAME, IFNAME_CHARS) ||
                    !strcmp(tok[i], ".") || !strcmp(tok[i], "..")) return broken(s, fds, nfds);
                for (int j = 2; j < i; j++) if (!strcmp(tok[i], tok[j])) return broken(s, fds, nfds);
                used += (size_t)snprintf(names + used, sizeof names - used, "%s%s", i == 2 ? "" : ", ", tok[i]);
            }
            if (s->lobby == LOBBY_CLOSED) s->lobby = LOBBY_WAITING;
        } else return broken(s, fds, nfds);
        if (next != EXTDISPLAY_LAN_LISTENING && s->lan_ifaces[0] &&
            source_ended(s, EXTDISPLAY_LINK_LAN, s->port[0]) < 0)
            return broken(s, fds, nfds);
        memcpy(s->lan_ifaces, names, sizeof names);
        snprintf(s->lan_error, sizeof s->lan_error, "%s", error);
        if (s->lan != EXTDISPLAY_LAN_STOPPING || next == EXTDISPLAY_LAN_OFF) s->lan = next;
        return releasing ? EXTDISPLAY_SETUP_EV_NONE : EXTDISPLAY_SETUP_EV_LAN;
    }
    }
    if (cmd != REPLY_END && !(cmd == REPLY_ERROR && phase == PHASE(SCANNING))) {
        s->linklocal[0] = s->port[0] = s->host_code = 0;
        if (source_ended(s, EXTDISPLAY_LINK_CABLE, s->lan_ifaces[0] && reason != REASON_RELEASED) < 0)
            return broken(s, fds, nfds);
        snprintf(s->reason, sizeof s->reason, "%s", reason < 0 ? "" : reasons[reason].key);
    }
    if (reason == REASON_RELEASED) {
        s->state = EXTDISPLAY_SETUP_RELEASED;
        s->lan = EXTDISPLAY_LAN_OFF;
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
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? EXTDISPLAY_SETUP_EV_NONE : broken(s, NULL, 0);
    if (n == 0) { /* the broker closed its end: released, or gone */
        if (nfds || (s->state != EXTDISPLAY_SETUP_RELEASING && s->state != EXTDISPLAY_SETUP_RELEASED))
            return broken(s, &stream, (int)nfds);
        s->implicit_end = 0;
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
        { LABELS(pair_reasons), NULL },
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

/* 1 when to is from's own paired host on a better link: a move, not a takeover.
 * Session-code guests are on the cable only, where nothing is better. */
static int link_upgrade(const struct extdisplay_candidate *from, const struct extdisplay_candidate *to)
{
    return to->link && to->link < from->link && !strcmp(to->peer_id, from->peer_id);
}

struct extdisplay_choice extdisplay_auto_choice(const struct extdisplay_auto *a,
                                               const struct extdisplay_candidate candidates[EXTDISPLAY_BROKER_SLOTS],
                                               int active_slot, double now)
{
    const struct extdisplay_candidate *active = active_slot >= 0 ? &candidates[active_slot] : NULL;
    int request = -1, move = -1, move_rank = -1, def = -1, sole = -1, count = 0;
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
        const struct extdisplay_candidate *c = &candidates[i];
        if (i == active_slot || !c->link) continue;
        if (c->requested && (request < 0 || c->seen_at < candidates[request].seen_at)) request = i;
        if (excluded_index(a, c->peer_id) < a->n_excluded) continue;
        int is_default = !strcmp(c->peer_id, a->default_host);
        if (is_default && (def < 0 || c->seen_at < candidates[def].seen_at)) def = i;
        /* The picture moves at once to the cable from nothing or from a network
         * session, or to the shown host's own better link; never between two
         * hosts on the network. Of these the better link comes first, then the
         * default, then paired hosts, then unpaired guests (rank 0); then the earliest. */
        int moves = c->link == EXTDISPLAY_LINK_CABLE ? !active || active->link != EXTDISPLAY_LINK_CABLE
                                                      : active && link_upgrade(active, c);
        int rank = 2 * is_default + (strcmp(c->peer_id, EXTDISPLAY_SETUP_SESSION) != 0);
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
        /* A paired host, or any host beside a session, is shown at once; an
         * unpaired cable guest on an idle screen counts down, so the person
         * can remember it first. */
        if (active || !a->choose_seconds || move_rank)
            return (struct extdisplay_choice){ EXTDISPLAY_CHOICE_NOW, move, 0 };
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
    if (slot >= 0 && slot == s->ended_slot && !strcmp(s->session_reason, "peer-closed")) {
        snprintf(s->session_reason, sizeof s->session_reason, "%s", "released");
        return exclude_peer(a, s->ended_host.peer_id, 1);
    }
    return 0;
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
        /* The same paired host moving to a better link is not demoted. */
        int replaced = !strcmp(s->session_reason, "replaced");
        s->handoff = replaced && s->pending_slot >= 0 && link_upgrade(&s->ended_host, &s->candidates[s->pending_slot]);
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
        int deciding = t->state != TRUST_IDLE; /* the person decides about a new host: nothing automatic */
        if (!deciding && t->show) {
            /* The guest is shown once remembered or refused; after a failure it
             * counts down again, its reason shown. */
            t->show = 0;
            if (t->outcome == TRUST_FAILED) {
                s->candidates[t->slot].seen_at = now;
                a->countdown_stopped = 0;
            } else if (s->pending_slot < 0 && extdisplay_setup_request(s, EXTDISPLAY_SETUP_CHOOSE, t->slot) == 0) {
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
