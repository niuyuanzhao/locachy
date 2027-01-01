/*
 * The pairing client (progs/extdisplay-setup.c) against a stub broker on a real
 * SOCK_SEQPACKET channel: the reply sequences, the refusals, the descriptor
 * rules, the clearing of endpoint diagnostics, the lobby policy, the pairing
 * window, remembering a cable guest, the views beside all of them, and the
 * views as what the lobby is for (send now). Linux only (the client uses
 * MSG_NOSIGNAL and SOCK_CLOEXEC). Build and run by tools/test-extdisplay.sh.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../progs/extdisplay-setup.c"
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define HOST_A "0123456789abcdef"
#define HOST_B "fedcba9876543210"
#define HOST_C "abcd0123456789ef"
#define CABLE_A "candidate 0 cable " HOST_A " Office Host"
#define CABLE_B "candidate 7 cable " HOST_B " Lab Host"

/* The stub broker's side: one message with n descriptors (none when 0). */
static int reply_len(int s, const char *text, size_t len, const int *fds, int n)
{
    union { struct cmsghdr align; char bytes[CMSG_SPACE(2 * sizeof(int))]; } c;
    struct iovec iov = { (void *)text, len };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    memset(&c, 0, sizeof c);
    if (n) {
        msg.msg_control = c.bytes;
        msg.msg_controllen = CMSG_SPACE(n * sizeof(int));
        struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(n * sizeof(int));
        memcpy(CMSG_DATA(h), fds, n * sizeof(int));
    }
    return sendmsg(s, &msg, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}
static int reply(int s, const char *text) { return reply_len(s, text, strlen(text), NULL, 0); }

/* What the client sent: its message, or "" when there is none. */
static const char *request(int s)
{
    static char buf[600];
    ssize_t n = recv(s, buf, sizeof buf - 1, MSG_DONTWAIT);
    buf[n < 0 ? 0 : n] = '\0';
    return buf;
}

static int channel(int sv[2]) { return socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv); }

/* A stream and a datagram socket, for the descriptor rules. */
static int stream_pair(int sv[2]) { return socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv); }

static void flow(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    extdisplay_setup_init(&s, sv[0]);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == -1);          /* not listed yet, not in LIST */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0 && s.state == EXTDISPLAY_SETUP_SCANNING);
    CHECK(strcmp(request(sv[1]), "snapshot") == 0);
    CHECK(reply(sv[1], "iface eth0 e1000e up 2 02:00:00:00:00:01") == 0);
    CHECK(reply(sv[1], "iface wlan0 iwlwifi down 3 02:00:00:00:00:02") == 0);
    CHECK(reply(sv[1], "end\n") == 0);                /* one trailing newline is accepted */
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_LIST && s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(s.count == 2 && strcmp(s.ifaces[0].name, "eth0") == 0 && strcmp(s.ifaces[0].driver, "e1000e") == 0);
    CHECK(s.ifaces[0].carrier == 1 && s.ifaces[1].carrier == 0);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, s.count) == -1);        /* not listed */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, -1) == -1);         /* invalid selection */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0 && s.state == EXTDISPLAY_SETUP_PAIRING);
    CHECK(strcmp(request(sv[1]), "pair eth0 2 02:00:00:00:00:01") == 0);
    /* Who may connect comes before ready: a paired host's name keeps its spaces. */
    CHECK(reply(sv[1], "host peer Office Mac") == 0);
    CHECK(reply(sv[1], "host code") == 0);
    CHECK(reply(sv[1], "ready eth0 fe80::a8bb:ccff:fedd:eeff 27183") == 0);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE && s.state == EXTDISPLAY_SETUP_PAIRING);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE && s.host_count == 1 && s.host_code == 1);
    CHECK(strcmp(s.hosts[0], "Office Mac") == 0);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_READY && s.state == EXTDISPLAY_SETUP_READY);
    CHECK(strcmp(s.linklocal, "fe80::a8bb:ccff:fedd:eeff") == 0 && strcmp(s.port, "27183") == 0);
    CHECK(reply(sv[1], CABLE_A) == 0);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_CANDIDATE);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 0) == 0);
    CHECK(strcmp(request(sv[1]), "choose 0") == 0);
    int pair[2];
    CHECK(stream_pair(pair) == 0);
    CHECK(reply_len(sv[1], "paired", 6, &pair[1], 1) == 0);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_PAIRED && s.lobby == LOBBY_PAIRED && s.state == EXTDISPLAY_SETUP_READY);
    /* The lobby stays open during a session: the address is kept for the return to waiting. */
    CHECK(s.stream >= 0 && strcmp(s.linklocal, "fe80::a8bb:ccff:fedd:eeff") == 0 && strcmp(s.port, "27183") == 0);
    if (s.stream >= 0) close(s.stream);
    close(pair[0]);
    close(pair[1]);
    close(sv[0]);
    close(sv[1]);
}

static void cancelled(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    reply(sv[1], "iface eth0 e1000e up 2 02:00:00:00:00:01");
    reply(sv[1], "end");
    extdisplay_setup_read(&s);
    extdisplay_setup_read(&s);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    request(sv[1]);
    reply(sv[1], "ready eth0 fe80::1%eth0 9000");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_READY);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == 0 && s.state == EXTDISPLAY_SETUP_CANCELLING);
    CHECK(strcmp(request(sv[1]), "cancel") == 0);
    reply(sv[1], "ended cancelled");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(strcmp(s.reason, "cancelled") == 0 && s.linklocal[0] == '\0');
    /* A pairing that completes as the cancel goes out: its stream is refused. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    request(sv[1]);
    reply(sv[1], "ready eth0 fe80::1%eth0 9000");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_READY);
    reply(sv[1], "candidate 3 cable session");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_CANDIDATE && s.candidate_slot == 3);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 3) == 0 && !strcmp(request(sv[1]), "choose 3"));
    int pair[2];
    CHECK(stream_pair(pair) == 0);
    reply_len(sv[1], "paired", 6, &pair[1], 1);
    close(pair[1]);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == 0);
    request(sv[1]);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE && s.state == EXTDISPLAY_SETUP_CANCELLING && s.stream == -1);
    char unused;
    CHECK(recv(pair[0], &unused, 1, MSG_DONTWAIT) == 0);
    reply(sv[1], "ended cancelled");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_LIST);
    close(pair[0]);
    close(sv[0]);
    close(sv[1]);
}

static void released(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    reply(sv[1], "iface eth0 e1000e up 2 02:00:00:00:00:01");
    reply(sv[1], "end");
    extdisplay_setup_read(&s);
    extdisplay_setup_read(&s);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    request(sv[1]);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_RELEASE, -1) == 0 && s.state == EXTDISPLAY_SETUP_RELEASING);
    CHECK(strcmp(request(sv[1]), "release") == 0);
    reply(sv[1], "ready eth0 fe80::1 27183");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE);
    reply(sv[1], CABLE_A);
    reply(sv[1], "candidate-request 0");
    reply(sv[1], "candidate-gone 0");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE && !s.candidates[0].link);
    reply(sv[1], "ended carrier-lost");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE && s.state == EXTDISPLAY_SETUP_RELEASING);
    reply(sv[1], "ended released");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_RELEASED);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_RELEASE, -1) == -1);
    close(sv[1]);                                   /* the broker exits */
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_RELEASED);
    close(sv[0]);
}

/* The broker answers "pair" before it reads a cancel sent meanwhile: the
 * ready record (or the error) come first, the cancel's answer after. */
static void crossing(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    reply(sv[1], "iface eth0 e1000e up 2 02:00:00:00:00:01");
    reply(sv[1], "end");
    extdisplay_setup_read(&s);
    extdisplay_setup_read(&s);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    request(sv[1]);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == 0 && s.state == EXTDISPLAY_SETUP_CANCELLING);
    request(sv[1]);
    reply(sv[1], "ready eth0 fe80::1%eth0 9000");
    reply(sv[1], "candidate 0 cable session");
    reply(sv[1], "ended cancelled");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_NONE && s.state == EXTDISPLAY_SETUP_CANCELLING);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_CANDIDATE && s.candidates[0].link == EXTDISPLAY_LINK_CABLE);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(!s.candidates[0].link && s.linklocal[0] == '\0' && s.port[0] == '\0');
    /* A pair refused as the cancel goes out: the error is the attempt's end. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    request(sv[1]);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == 0);
    request(sv[1]);
    reply(sv[1], "error no link on eth0 yet");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(strcmp(s.reason, "cancelled") == 0);
    close(sv[0]);
    close(sv[1]);
    /* A scan refused while a lease is active: an error shown, not a broken channel. */
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "error retry busy", NULL, 0) == EXTDISPLAY_SETUP_EV_SCAN_ERROR && s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(strcmp(s.error, "busy") == 0 && s.error_retry && s.count == 0);
    /* A ready record with another name, while cancelling, is still a broken channel. */
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_CANCELLING;
    snprintf(s.pairing, sizeof s.pairing, "%s", "eth0");
    CHECK(extdisplay_setup_line(&s, "ready eth1 fe80::1%eth1 9000", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
}

static void errors_and_eof(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    reply(sv[1], "end");
    extdisplay_setup_read(&s);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == -1 && s.state == EXTDISPLAY_SETUP_LIST); /* nothing listed */
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    reply(sv[1], "iface eth0 e1000e up 2 02:00:00:00:00:01");
    reply(sv[1], "end");
    extdisplay_setup_read(&s);
    extdisplay_setup_read(&s);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    request(sv[1]);
    reply(sv[1], "error no link on eth0 yet, plug the cable");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_ERROR && s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(strcmp(s.error, "no link on eth0 yet, plug the cable") == 0);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    request(sv[1]);
    close(sv[1]);                                   /* the broker is gone mid-pairing */
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_BROKEN && s.state == EXTDISPLAY_SETUP_BROKEN);
    close(sv[0]);
}

/* Lines that must end the channel, each in the state it arrives in. */
static void refusals(void)
{
    struct extdisplay_setup s;
    int fds[2];
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "iface eth0 e1000e sideways 2 02:00:00:00:00:01", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "iface bad!name e1000e up 2 02:00:00:00:00:01", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "iface eth0 e1000e", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "end extra", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "frobnicate", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_IDLE;
    CHECK(extdisplay_setup_line(&s, "end", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    CHECK(s.state == EXTDISPLAY_SETUP_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(stream_pair(fds) == 0);
    CHECK(extdisplay_setup_line(&s, "iface eth0 e1000e up 2 02:00:00:00:00:01", &fds[0], 1) == EXTDISPLAY_SETUP_EV_BROKEN);
    close(fds[1]);

    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    for (int i = 0; i < 20; i++) {
        char line[64];
        snprintf(line, sizeof line, "iface n%d e1000e up %d 02:00:00:00:00:01", i, i + 1);
        CHECK(extdisplay_setup_line(&s, line, NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    }
    CHECK(s.count == EXTDISPLAY_SETUP_IFACES && s.state == EXTDISPLAY_SETUP_SCANNING);

    struct { const char *line; } lease_bad[] = {
        { "ready eth1 fe80::1%eth0 9000" }, { "ready eth0 fe80::1 0" }, { "ready eth0 fe80::1 65536" },
        { "ready eth0 fe80::1 09" }, { "ready eth0 fe80::1 9000 extra" }, { "ready eth0 fe80::1/64 9000" },
    };
    for (size_t i = 0; i < sizeof lease_bad / sizeof lease_bad[0]; i++) {
        extdisplay_setup_init(&s, -1);
        s.state = EXTDISPLAY_SETUP_PAIRING;
        snprintf(s.pairing, sizeof s.pairing, "%s", "eth0");
        CHECK(extdisplay_setup_line(&s, lease_bad[i].line, NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    }

    /* host lines: a 1..64 character name or the code, only while pairing; more
     * names than kept are counted; one crossing a cancel is checked, not kept. */
    static const char *const host_bad[] = { "host", "host ", "host peer ", "host peers x", "host code x", "host other",
        "host peer 01234567890123456789012345678901234567890123456789012345678901234" };
    for (size_t i = 0; i < sizeof host_bad / sizeof host_bad[0]; i++) {
        extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_PAIRING;
        CHECK(extdisplay_setup_line(&s, host_bad[i], NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    }
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_LIST;
    CHECK(extdisplay_setup_line(&s, "host code", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_PAIRING;
    for (int i = 0; i < EXTDISPLAY_SETUP_HOSTS + 2; i++) {
        char line[32];
        snprintf(line, sizeof line, "host peer h%d", i);
        CHECK(extdisplay_setup_line(&s, line, NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    }
    CHECK(s.host_count == EXTDISPLAY_SETUP_HOSTS + 2 && s.host_code == 0);
    char last_host[32];
    snprintf(last_host, sizeof last_host, "h%d", EXTDISPLAY_SETUP_HOSTS - 1);
    CHECK(strcmp(s.hosts[EXTDISPLAY_SETUP_HOSTS - 1], last_host) == 0);
    CHECK(extdisplay_setup_line(&s, "host peer 0123456789012345678901234567890123456789012345678901234567890123", NULL, 0) ==
          EXTDISPLAY_SETUP_EV_NONE);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_CANCELLING;
    CHECK(extdisplay_setup_line(&s, "host peer Office Mac", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE && s.host_count == 0);
    CHECK(extdisplay_setup_line(&s, "host code", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE && s.host_code == 0);

    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_PAIRING; snprintf(s.pairing, sizeof s.pairing, "%s", "eth0");
    CHECK(extdisplay_setup_line(&s, "code ABCDE-FGHIJ", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_PAIRING; strcpy(s.pairing, "eth0");
    CHECK(extdisplay_setup_line(&s, "ready eth0 fe80::1 9000", NULL, 0) == EXTDISPLAY_SETUP_EV_READY);
    CHECK(extdisplay_setup_line(&s, "ready eth0 fe80::1 9000", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_PAIRING; snprintf(s.pairing, sizeof s.pairing, "%s", "eth0");
    CHECK(extdisplay_setup_line(&s, "error ", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_PAIRING; snprintf(s.pairing, sizeof s.pairing, "%s", "eth0");
    CHECK(extdisplay_setup_line(&s, "error retry ", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_PAIRING;
    CHECK(stream_pair(fds) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &fds[0], 1) == EXTDISPLAY_SETUP_EV_BROKEN && s.stream == -1);
    CHECK(fcntl(fds[0], F_GETFD) == -1);
    close(fds[1]);

    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_READY;
    CHECK(extdisplay_setup_line(&s, "paired", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_READY;
    CHECK(stream_pair(fds) == 0);
    int two[2] = { fds[0], fds[1] };
    CHECK(extdisplay_setup_line(&s, "paired", two, 2) == EXTDISPLAY_SETUP_EV_BROKEN);
    int dgram[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, dgram) == 0);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_READY; s.lobby = LOBBY_WAITING; s.pending_slot = 2;
    CHECK(extdisplay_setup_line(&s, "paired", &dgram[0], 1) == EXTDISPLAY_SETUP_EV_BROKEN);
    close(dgram[1]);

    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_READY;
    CHECK(extdisplay_setup_line(&s, "ended bogus", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_READY;
    CHECK(extdisplay_setup_line(&s, "frobnicate", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_LIST; s.scanned = 1;
    CHECK(extdisplay_setup_line(&s, "ended cancelled", NULL, 0) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_LIST);
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_READY;           /* nothing scanned: back to idle */
    CHECK(extdisplay_setup_line(&s, "ended timeout", NULL, 0) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_IDLE);
    /* A late "ended cancelled" during the rescan that followed an unsolicited end. */
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "ended cancelled", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE && s.state == EXTDISPLAY_SETUP_SCANNING);
    /* The session ended here first: cancel is allowed while paired. */
    extdisplay_setup_init(&s, -1); s.state = EXTDISPLAY_SETUP_READY; s.lobby = LOBBY_PAIRED;
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == -1 && s.state == EXTDISPLAY_SETUP_BROKEN); /* no channel to send on */
}

/* Over the channel: an overlong line, and a line with a control character. */
static void framing(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    char big[EXTDISPLAY_SETUP_LINE + 2];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    reply_len(sv[1], big, EXTDISPLAY_SETUP_LINE + 1, NULL, 0);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_BROKEN && s.state == EXTDISPLAY_SETUP_BROKEN);
    close(sv[0]);
    close(sv[1]);
    CHECK(channel(sv) == 0);
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    reply(sv[1], "iface eth0\x07 e1000e up 2 02:00:00:00:00:01");
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1);
    request(sv[1]);
    const char nul[] = "end\0extra";
    reply_len(sv[1], nul, sizeof nul - 1, NULL, 0);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_BROKEN);
    close(sv[0]);
    close(sv[1]);
}

/* Run as the broker by extdisplay_setup_spawn_broker ("--control-fd 3"): checks that
 * nothing but stdio and fd 3 came along, then answers as the broker does. */
static int stub_send(const char *text)
{
    return send(EXTDISPLAY_BROKER_FD, text, strlen(text), MSG_NOSIGNAL) == (ssize_t)strlen(text) ? 0 : -1;
}

static int stub(void)
{
    struct stat null_device, stdio;
    if (stat("/dev/null", &null_device) < 0) return 9;
    for (int fd = 0; fd < EXTDISPLAY_BROKER_FD; fd++) {
        if (fstat(fd, &stdio) < 0 || !S_ISCHR(stdio.st_mode) || stdio.st_rdev != null_device.st_rdev) return 9;
    }
    if (fcntl(EXTDISPLAY_BROKER_FD, F_GETFD) != 0) return 4;
    for (int fd = EXTDISPLAY_BROKER_FD + 1; fd < 256; fd++) {
        if (fcntl(fd, F_GETFD) != -1) return 3; /* a descriptor leaked into the broker */
    }
    int type = 0;
    socklen_t size = sizeof type;
    if (getsockopt(EXTDISPLAY_BROKER_FD, SOL_SOCKET, SO_TYPE, &type, &size) < 0 || type != SOCK_SEQPACKET) return 4;
    int pairs = 0, held = -1;
    for (;;) {
        char buf[600];
        ssize_t n = recv(EXTDISPLAY_BROKER_FD, buf, sizeof buf - 1, 0);
        if (n <= 0) return held >= 0 ? 6 : 0;
        buf[n] = '\0';
        if (strcmp(buf, "snapshot") == 0) {
            stub_send("iface eth0 thunderbolt-net up 2 02:00:00:00:00:01");
            stub_send("iface eth1 thunderbolt-net down 3 02:00:00:00:00:02");
            stub_send("end");
        } else if (strcmp(buf, "pair eth0 2 02:00:00:00:00:01") == 0) {
            stub_send("ready eth0 fe80::a8bb:ccff:fedd:eeff 27183");
            if (++pairs == 2) stub_send(CABLE_A);
        } else if (pairs == 2 && !strcmp(buf, "choose 0")) {
            int sv[2];
            if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) return 7;
            if (reply_len(EXTDISPLAY_BROKER_FD, "paired", 6, &sv[1], 1) < 0) return 8;
            close(sv[1]);
            held = sv[0];
        } else if (strcmp(buf, "cancel") == 0) {
            stub_send("ended cancelled");
        } else if (strcmp(buf, "release") == 0) {
            char got[8] = "";
            if (held < 0 || recv(held, got, 4, MSG_DONTWAIT) != 4 || memcmp(got, "ping", 4) != 0) return 5;
            stub_send("ended released");
            close(held);
            return 0;
        } else {
            stub_send("error unknown command");
        }
    }
}

static enum extdisplay_setup_event wait_event(struct extdisplay_setup *s)
{
    for (int i = 0; i < 300; i++) {
        struct pollfd p = { s->fd, POLLIN, 0 };
        if (poll(&p, 1, 10) > 0) {
            enum extdisplay_setup_event e = extdisplay_setup_read(s);
            if (e != EXTDISPLAY_SETUP_EV_NONE) return e;
        }
    }
    return EXTDISPLAY_SETUP_EV_NONE;
}

/* The broker as a real child: spawned with fd 5 open (the session owner's
 * place), scan, pair, cancel, pair to the stream, bytes through it, release. */
static void spawned(const char *self)
{
    int owner = open("/dev/null", O_RDONLY), ctl = -1, status = -1;
    if (owner >= 0 && owner != 5) {
        dup2(owner, 5);
        close(owner);
        owner = 5;
    }
    pid_t pid = extdisplay_setup_spawn_broker(self, &ctl);
    CHECK(owner == 5 && pid > 0 && ctl >= 0);
    if (pid <= 0) return;
    struct extdisplay_setup s;
    extdisplay_setup_init(&s, ctl);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
    CHECK(wait_event(&s) == EXTDISPLAY_SETUP_EV_LIST && s.count == 2 && s.ifaces[1].carrier == 0);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    CHECK(wait_event(&s) == EXTDISPLAY_SETUP_EV_READY && strcmp(s.port, "27183") == 0);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == 0);
    CHECK(wait_event(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    CHECK(wait_event(&s) == EXTDISPLAY_SETUP_EV_READY);
    CHECK(wait_event(&s) == EXTDISPLAY_SETUP_EV_CANDIDATE);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 0) == 0);
    CHECK(wait_event(&s) == EXTDISPLAY_SETUP_EV_PAIRED && s.stream >= 0);
    if (s.stream >= 0) {
        CHECK(write(s.stream, "ping", 4) == 4);
        close(s.stream);
    }
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_RELEASE, -1) == 0);
    CHECK(wait_event(&s) == EXTDISPLAY_SETUP_EV_ENDED && s.state == EXTDISPLAY_SETUP_RELEASED);
    close(ctl);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (WIFEXITED(status) && WEXITSTATUS(status)) printf("stub broker exited %d\n", WEXITSTATUS(status));
    close(owner);
}

static void automatic_flow(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    struct extdisplay_setup s;
    extdisplay_setup_init(&s, sv[0]);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
    CHECK(!strcmp(request(sv[1]), "snapshot"));
    CHECK(extdisplay_setup_line(&s, "iface cable0 thunderbolt-net down 8 02:00:00:00:00:01", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "end", NULL, 0) == EXTDISPLAY_SETUP_EV_LIST);
    CHECK(extdisplay_setup_automatic(&s) == 0); /* bring up the only candidate even without carrier */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
    CHECK(!strcmp(request(sv[1]), "pair cable0 8 02:00:00:00:00:01"));
    CHECK(extdisplay_setup_line(&s, "preparing cable0 carrier", NULL, 0) == EXTDISPLAY_SETUP_EV_PROGRESS);
    CHECK(!strcmp(s.progress, "carrier"));
    CHECK(extdisplay_setup_line(&s, "preparing cable0 address", NULL, 0) == EXTDISPLAY_SETUP_EV_PROGRESS);
    CHECK(extdisplay_setup_line(&s, "preparing cable0 discovery", NULL, 0) == EXTDISPLAY_SETUP_EV_PROGRESS);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == 0);
    CHECK(extdisplay_setup_line(&s, "preparing cable0 listener", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "ended cancelled", NULL, 0) == EXTDISPLAY_SETUP_EV_ENDED);
    CHECK(extdisplay_setup_line(&s, "changed", NULL, 0) == EXTDISPLAY_SETUP_EV_CHANGED);
    CHECK(s.changed && extdisplay_setup_automatic(&s) == -1);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == -1); /* stale list cannot select a new same-name device */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
    CHECK(extdisplay_setup_line(&s, "iface cable0 thunderbolt-net down 9 02:00:00:00:00:02", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "iface cable1 thunderbolt-net up 10 02:00:00:00:00:03", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "end", NULL, 0) == EXTDISPLAY_SETUP_EV_LIST);
    CHECK(extdisplay_setup_automatic(&s) == 1);
    s.ifaces[0].carrier = 1;
    CHECK(extdisplay_setup_automatic(&s) == -1); /* multiple live links need a choice */
    s.ifaces[0].carrier = s.ifaces[1].carrier = 0;
    CHECK(extdisplay_setup_automatic(&s) == -1);
    close(sv[0]);
    close(sv[1]);
    extdisplay_setup_init(&s, -1);
    CHECK(extdisplay_setup_line(&s, "changed", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "iface cable0 thunderbolt-net up 0 02:00", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_SCANNING;
    CHECK(extdisplay_setup_line(&s, "iface cable0 thunderbolt-net up 8 invalid", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_PAIRING; strcpy(s.pairing, "cable0");
    CHECK(extdisplay_setup_line(&s, "preparing cable1 carrier", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
}

static void auto_reply(struct extdisplay_auto *a, struct extdisplay_setup *s, const char *line,
                       enum extdisplay_setup_event expected, double now)
{
    enum extdisplay_setup_event ev = extdisplay_setup_line(s, line, NULL, 0);
    CHECK(ev == expected);
    extdisplay_auto_on_event(a, s, ev, now);
}

static void auto_list(struct extdisplay_auto *a, struct extdisplay_setup *s, const char *iface, double now)
{
    if (iface) auto_reply(a, s, iface, EXTDISPLAY_SETUP_EV_NONE, now);
    auto_reply(a, s, "end", EXTDISPLAY_SETUP_EV_LIST, now);
}

static void auto_request(struct extdisplay_auto *a, struct extdisplay_setup *s, int broker, double now,
                         const char *expected)
{
    CHECK(extdisplay_auto_step(a, s, now) == (*expected != '\0'));
    CHECK(strcmp(request(broker), expected) == 0);
}

static const char tb_up[] = "iface tb0 thunderbolt-net up 8 02:00:00:00:00:01";
static const char tb_down[] = "iface tb0 thunderbolt-net down 8 02:00:00:00:00:01";
static const char tb_pair[] = "pair tb0 8 02:00:00:00:00:01";
static const char prep_address[] = "error retry the cable has carrier but no usable IPv6 link-local address";

static void scan_recovery(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
    CHECK(!strcmp(request(sv[1]), "snapshot"));

    /* Scan errors never immediately scan again or suppress a future pair.
     * A refused initial snapshot did not subscribe on the broker side. */
    auto_reply(&a, &s, "error retry busy", EXTDISPLAY_SETUP_EV_SCAN_ERROR, 10.0);
    auto_request(&a, &s, sv[1], 10.0, "");
    auto_request(&a, &s, sv[1], 10.49, "");
    auto_request(&a, &s, sv[1], 10.5, "snapshot");
    auto_reply(&a, &s, "error retry busy", EXTDISPLAY_SETUP_EV_SCAN_ERROR, 10.5);
    auto_request(&a, &s, sv[1], 11.49, "");
    auto_request(&a, &s, sv[1], 11.5, "snapshot");
    auto_reply(&a, &s, "error retry busy", EXTDISPLAY_SETUP_EV_SCAN_ERROR, 11.5);
    auto_request(&a, &s, sv[1], 13.49, "");
    auto_request(&a, &s, sv[1], 13.5, "snapshot");
    auto_reply(&a, &s, "error retry busy", EXTDISPLAY_SETUP_EV_SCAN_ERROR, 13.5);
    auto_request(&a, &s, sv[1], 1000.0, "");
    CHECK(s.count == 0 && !a.suppressed && !strcmp(s.error, "busy"));

    /* F5 can retry the initial subscription after the bounded burst ends. */
    extdisplay_auto_pause(&a, 1);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
    CHECK(!strcmp(request(sv[1]), "snapshot"));
    auto_list(&a, &s, NULL, 1001.0);
    CHECK(s.scanned && !s.error[0]);
    auto_request(&a, &s, sv[1], 2000.0, "");
    auto_reply(&a, &s, "changed", EXTDISPLAY_SETUP_EV_CHANGED, 2000.0);
    auto_request(&a, &s, sv[1], 2000.0, "snapshot");
    auto_reply(&a, &s, "error retry busy", EXTDISPLAY_SETUP_EV_SCAN_ERROR, 2000.0);
    auto_request(&a, &s, sv[1], 2000.49, "");
    auto_request(&a, &s, sv[1], 2000.5, "snapshot");
    auto_list(&a, &s, tb_up, 2000.5);
    auto_request(&a, &s, sv[1], 2000.5, tb_pair);

    /* A timeout waiting for a sender is not an authentication failure: keep
     * the established long-running availability on the same connected link. */
    auto_reply(&a, &s, "ready tb0 fe80::1 27183", EXTDISPLAY_SETUP_EV_READY, 2001.0);
    auto_reply(&a, &s, "ended timeout", EXTDISPLAY_SETUP_EV_ENDED, 2301.0);
    CHECK(!strcmp(request(sv[1]), "snapshot"));
    auto_list(&a, &s, tb_up, 2301.0);
    auto_request(&a, &s, sv[1], 2301.0, tb_pair);
    close(sv[0]);
    close(sv[1]);
}

static void preparation_recovery(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
    CHECK(!strcmp(request(sv[1]), "snapshot"));
    auto_list(&a, &s, tb_up, 0.0);
    auto_request(&a, &s, sv[1], 0.0, tb_pair);

    /* A stale lease and two empty snapshots, without any netlink event.
     * The original name, identity and carrier are unchanged on return. */
    auto_reply(&a, &s, "error retry the previous lease of this device did not end cleanly; it is not back in locachy-net yet",
               EXTDISPLAY_SETUP_EV_ERROR, 20.0);
    auto_request(&a, &s, sv[1], 20.49, "");
    auto_request(&a, &s, sv[1], 20.5, "snapshot");
    auto_list(&a, &s, NULL, 20.5);
    CHECK(s.error[0] && s.count == 0);
    auto_request(&a, &s, sv[1], 21.49, "");
    auto_request(&a, &s, sv[1], 21.5, "snapshot");
    auto_list(&a, &s, NULL, 21.5);
    auto_request(&a, &s, sv[1], 23.49, "");
    auto_request(&a, &s, sv[1], 23.5, "snapshot");
    auto_list(&a, &s, tb_up, 23.5);
    auto_request(&a, &s, sv[1], 23.5, tb_pair);

    /* A repeated preparation failure exhausts rather than renewing the
     * budget just because the same interface is present. */
    auto_reply(&a, &s, "preparing tb0 address", EXTDISPLAY_SETUP_EV_PROGRESS, 23.5);
    auto_reply(&a, &s, prep_address, EXTDISPLAY_SETUP_EV_ERROR, 33.5);
    CHECK(!strcmp(request(sv[1]), "snapshot"));
    CHECK(a.suppressed && !strcmp(s.error, prep_address + strlen("error retry ")));
    auto_list(&a, &s, tb_up, 1000.0);
    auto_request(&a, &s, sv[1], 1000.0, "");
    CHECK(s.count == 1 && a.suppressed);
    auto_reply(&a, &s, "changed", EXTDISPLAY_SETUP_EV_CHANGED, 1001.0);
    auto_request(&a, &s, sv[1], 1001.0, "snapshot");
    auto_list(&a, &s, tb_up, 1001.0);
    auto_request(&a, &s, sv[1], 1001.0, "");
    auto_reply(&a, &s, "changed", EXTDISPLAY_SETUP_EV_CHANGED, 1002.0);
    auto_request(&a, &s, sv[1], 1002.0, "snapshot");
    auto_list(&a, &s, tb_down, 1002.0);
    auto_request(&a, &s, sv[1], 1002.0, "");
    auto_reply(&a, &s, "changed", EXTDISPLAY_SETUP_EV_CHANGED, 1003.0);
    auto_request(&a, &s, sv[1], 1003.0, "snapshot");
    auto_list(&a, &s, tb_up, 1003.0);
    auto_request(&a, &s, sv[1], 1003.0, tb_pair);

    /* The first post-retry snapshot may already find the same restored link. */
    auto_reply(&a, &s, "error retry the cable interface disappeared", EXTDISPLAY_SETUP_EV_ERROR, 1004.0);
    auto_request(&a, &s, sv[1], 1004.0, "");
    auto_request(&a, &s, sv[1], 1004.5, "snapshot");
    auto_list(&a, &s, tb_up, 1004.5);
    auto_request(&a, &s, sv[1], 1004.5, tb_pair);
    auto_reply(&a, &s, "ready tb0 fe80::1 27183", EXTDISPLAY_SETUP_EV_READY, 1004.5);
    CHECK(s.state == EXTDISPLAY_SETUP_READY);
    close(sv[0]);
    close(sv[1]);
}

static void manual_and_auth_refusals(void)
{
    static const struct {
        const char *line;
        enum extdisplay_setup_event ev;
        int manual, cancel;
    } cases[] = {
        { "error the selected interface changed; choose it again", EXTDISPLAY_SETUP_EV_ERROR, 0, 0 },
        { "error the session namespace is not link-local only", EXTDISPLAY_SETUP_EV_ERROR, 0, 0 },
        /* The class decides, not the wording: a final refusal is never retried. */
        { "error the cable interface disappeared", EXTDISPLAY_SETUP_EV_ERROR, 0, 0 },
        { "ended handshake-failed", EXTDISPLAY_SETUP_EV_ENDED, 0, 0 },
        { "ended error", EXTDISPLAY_SETUP_EV_ENDED, 0, 0 },
        { "ended carrier-lost", EXTDISPLAY_SETUP_EV_ENDED, 0, 1 }, /* old result crossed Esc */
        { prep_address, EXTDISPLAY_SETUP_EV_ERROR, 1, 0 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int sv[2];
        CHECK(channel(sv) == 0);
        if (failures) return;
        struct extdisplay_setup s;
        struct extdisplay_auto a;
        extdisplay_setup_init(&s, sv[0]);
        extdisplay_auto_init(&a);
        CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
        CHECK(!strcmp(request(sv[1]), "snapshot"));
        auto_list(&a, &s, tb_up, 0.0);
        if (cases[i].manual) {
            extdisplay_auto_pause(&a, 0);
            a.selection = s.ifaces[0];
            CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR, 0) == 0);
            CHECK(!strcmp(request(sv[1]), tb_pair));
        } else {
            auto_request(&a, &s, sv[1], 0.0, tb_pair);
        }
        if (cases[i].cancel) {
            extdisplay_auto_pause(&a, 1);
            CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CANCEL, -1) == 0);
            CHECK(!strcmp(request(sv[1]), "cancel"));
        }
        auto_reply(&a, &s, cases[i].line, cases[i].ev, 1.0);
        if (cases[i].cancel) CHECK(!strcmp(s.reason, "cancelled"));
        CHECK(!strcmp(request(sv[1]), "snapshot"));
        auto_list(&a, &s, tb_up, 1.0);
        auto_request(&a, &s, sv[1], 1000.0, "");
        CHECK(a.suppressed && s.count == 1);
        close(sv[0]);
        close(sv[1]);
    }
}

static void carrier_lost_hotplug(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);

    /* initial snapshot -> single candidate -> automatic pair -> paired session. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0);
    CHECK(strcmp(request(sv[1]), "snapshot") == 0);
    CHECK(extdisplay_setup_line(&s, "iface tb0 thunderbolt-net up 8 02:00:00:00:00:01", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "end", NULL, 0) == EXTDISPLAY_SETUP_EV_LIST);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_LIST, 0.0);
    CHECK(extdisplay_auto_step(&a, &s, 0.0) == 1 && s.state == EXTDISPLAY_SETUP_PAIRING);
    CHECK(strcmp(request(sv[1]), "pair tb0 8 02:00:00:00:00:01") == 0);
    CHECK(extdisplay_setup_line(&s, "ready tb0 fe80::1 27183", NULL, 0) == EXTDISPLAY_SETUP_EV_READY);
    auto_reply(&a, &s, CABLE_A, EXTDISPLAY_SETUP_EV_CANDIDATE, 0.0);
    auto_request(&a, &s, sv[1], 0.0, "choose 0");
    int pair[2];
    CHECK(stream_pair(pair) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &pair[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED);
    close(s.stream);
    s.stream = -1;
    close(pair[0]);

    /* Cable unplugged mid-session: broker reports carrier-lost. */
    CHECK(extdisplay_setup_line(&s, "ended carrier-lost", NULL, 0) == EXTDISPLAY_SETUP_EV_ENDED);
    CHECK(s.state == EXTDISPLAY_SETUP_LIST);
    CHECK(strstr(extdisplay_setup_reason_text(s.reason, 0), "Waiting for the cable") != NULL);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_ENDED, 0.0);
    CHECK(a.enabled == 1 && a.suppressed == 0 && s.state == EXTDISPLAY_SETUP_SCANNING);
    CHECK(strcmp(request(sv[1]), "snapshot") == 0);
    /* Empty scan while cable is out: stays waiting, does not close or pair. */
    CHECK(extdisplay_setup_line(&s, "end", NULL, 0) == EXTDISPLAY_SETUP_EV_LIST);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_LIST, 0.0);
    CHECK(extdisplay_auto_step(&a, &s, 0.0) == 0 && s.state == EXTDISPLAY_SETUP_LIST && s.count == 0);

    /* Cable replugged: broker announces changed -> rescan -> auto-pairs new interface. */
    CHECK(extdisplay_setup_line(&s, "changed", NULL, 0) == EXTDISPLAY_SETUP_EV_CHANGED);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_CHANGED, 0.0);
    CHECK(extdisplay_auto_step(&a, &s, 0.0) == 1 && s.state == EXTDISPLAY_SETUP_SCANNING);
    CHECK(strcmp(request(sv[1]), "snapshot") == 0);
    CHECK(extdisplay_setup_line(&s, "iface tb1 thunderbolt-net up 11 02:00:00:00:00:01", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "end", NULL, 0) == EXTDISPLAY_SETUP_EV_LIST);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_LIST, 0.0);
    CHECK(extdisplay_auto_step(&a, &s, 0.0) == 1 && s.state == EXTDISPLAY_SETUP_PAIRING);
    CHECK(strcmp(request(sv[1]), "pair tb1 11 02:00:00:00:00:01") == 0);

    /* Carrier-lost during waiting also returns to waiting and auto-pairs on return,
     * while ambiguity (two live candidates) still waits for user choice. */
    CHECK(extdisplay_setup_line(&s, "ended carrier-lost", NULL, 0) == EXTDISPLAY_SETUP_EV_ENDED);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_ENDED, 0.0);
    CHECK(a.enabled == 1 && a.suppressed == 0 && s.state == EXTDISPLAY_SETUP_SCANNING);
    CHECK(strcmp(request(sv[1]), "snapshot") == 0);
    CHECK(extdisplay_setup_line(&s, "iface tb1 thunderbolt-net up 12 02:00:00:00:00:01", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "iface tb2 thunderbolt-net up 13 02:00:00:00:00:02", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_line(&s, "end", NULL, 0) == EXTDISPLAY_SETUP_EV_LIST);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_LIST, 0.0);
    CHECK(extdisplay_auto_step(&a, &s, 0.0) == 0 && s.state == EXTDISPLAY_SETUP_LIST);

    close(sv[0]);
    close(sv[1]);
}

static void lobby_flow(void)
{
    int sv[2], stream[2];
    CHECK(channel(sv) == 0 && stream_pair(stream) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    s.state = EXTDISPLAY_SETUP_PAIRING;
    strcpy(s.pairing, "tb0");
    auto_reply(&a, &s, "ready tb0 fe80::1 27183", EXTDISPLAY_SETUP_EV_READY, 1);
    auto_reply(&a, &s, CABLE_A, EXTDISPLAY_SETUP_EV_CANDIDATE, 2);
    CHECK(!strcmp(s.candidates[0].name, "Office Host") && !strcmp(s.candidates[0].peer_id, HOST_A));
    auto_request(&a, &s, sv[1], 2, "choose 0");
    auto_reply(&a, &s, "candidate-gone 0", EXTDISPLAY_SETUP_EV_CANDIDATES, 3);
    CHECK(!s.candidates[0].link && s.pending_slot == -1);
    auto_reply(&a, &s, CABLE_B, EXTDISPLAY_SETUP_EV_CANDIDATE, 4);
    auto_request(&a, &s, sv[1], 4, "choose 7");
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == 7);
    close(s.stream);
    s.stream = -1;
    auto_reply(&a, &s, CABLE_A, EXTDISPLAY_SETUP_EV_CANDIDATE, 5);
    auto_request(&a, &s, sv[1], 5, ""); /* a second cable does not steal it */
    auto_reply(&a, &s, "candidate-request 0", EXTDISPLAY_SETUP_EV_CANDIDATES, 6);
    auto_request(&a, &s, sv[1], 6, "choose 0");
    auto_reply(&a, &s, "session-ended 7 replaced", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 6);
    CHECK(s.state == EXTDISPLAY_SETUP_READY && s.ended_slot == 7 && s.pending_slot == 0 && s.active_slot == -1);
    CHECK(a.grace_until == 16 && a.n_excluded == 1 && !strcmp(a.excluded[0], HOST_B));
    close(stream[0]);
    CHECK(stream_pair(stream) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == 0);
    close(s.stream);
    s.stream = -1;
    auto_reply(&a, &s, CABLE_B, EXTDISPLAY_SETUP_EV_CANDIDATE, 7);
    auto_request(&a, &s, sv[1], 7, ""); /* no automatic cable takeovers after either host redials */
    CHECK(extdisplay_auto_release(&a, &s, 0) == 0 && !strcmp(request(sv[1]), "drop 0 released"));
    auto_reply(&a, &s, "session-ended 0 peer-closed", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 8); /* crosses the drop */
    CHECK(s.state == EXTDISPLAY_SETUP_READY && !strcmp(s.session_reason, "released") && a.n_excluded == 2);
    auto_reply(&a, &s, CABLE_A, EXTDISPLAY_SETUP_EV_CANDIDATE, 9);
    auto_request(&a, &s, sv[1], 30, ""); /* neither replaced nor released redials are auto-picked */
    auto_reply(&a, &s, "candidate-request 7", EXTDISPLAY_SETUP_EV_CANDIDATES, 30);
    CHECK(a.n_excluded == 1 && !strcmp(a.excluded[0], HOST_A));
    auto_request(&a, &s, sv[1], 30, "choose 7");
    close(stream[0]);
    CHECK(stream_pair(stream) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED);
    close(s.stream);
    s.stream = -1;
    auto_reply(&a, &s, "session-ended 7 peer-closed", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 31);
    CHECK(extdisplay_auto_release(&a, &s, 7) == 0 && !strcmp(s.session_reason, "released") && a.n_excluded == 2);
    CHECK(!*request(sv[1])); /* already gone: no late drop needed */
    CHECK(s.lobby == LOBBY_WAITING && s.state == EXTDISPLAY_SETUP_READY);
    close(stream[0]);
    close(sv[0]);
    close(sv[1]);
    free(a.excluded);
}

static void bad_lobby_lines(void)
{
    static const char *const bad[] = {
        "candidate", "candidate -1 cable session", "candidate 16 cable session", "candidate 00 cable session",
        "candidate 1 bogus " HOST_A " Host", "candidate 1 cable session Name", "candidate 1 cable " HOST_A,
        "candidate 1 cable " HOST_A " ", "candidate 1 cable 123456789abcdef TooShort",
        "candidate 1 cable A123456789abcdef Uppercase", "candidate 1 cable " HOST_A "0123456789abcdef0 TooLong",
        "candidate 1 cable " HOST_A " 01234567890123456789012345678901234567890123456789012345678901234",
        "candidate 1 cable " HOST_A " bad\tname", "candidate-gone 1", "candidate-request 1", "candidate-request 0 extra",
        "candidate-gone 0 ", "session-ended 0 peer-closed", CABLE_A,
        "candidate 1 lan " HOST_A " Host", "candidate 1 wlan " HOST_A " Host", /* the LAN is not listening */
    };
    struct extdisplay_setup s;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        extdisplay_setup_init(&s, -1);
        s.state = EXTDISPLAY_SETUP_PAIRING;
        strcpy(s.pairing, "tb0");
        CHECK(extdisplay_setup_line(&s, "ready tb0 fe80::1 27183", NULL, 0) == EXTDISPLAY_SETUP_EV_READY);
        CHECK(extdisplay_setup_line(&s, CABLE_A, NULL, 0) == EXTDISPLAY_SETUP_EV_CANDIDATE);
        CHECK(extdisplay_setup_line(&s, bad[i], NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    }
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_PAIRING;
    CHECK(extdisplay_setup_line(&s, CABLE_A, NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    static const char *const bad_active[] = { "session-ended 7 release", "session-ended 7 carrier-lost",
                                             "session-ended 0 error", "candidate-gone 7", "candidate-request 7" };
    for (size_t i = 0; i < sizeof bad_active / sizeof bad_active[0]; i++) {
        extdisplay_setup_init(&s, -1);
        s.state = EXTDISPLAY_SETUP_READY;
        s.lobby = LOBBY_PAIRED;
        s.active_slot = 7;
        s.candidates[7].link = EXTDISPLAY_LINK_CABLE;
        CHECK(extdisplay_setup_line(&s, bad_active[i], NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    }
    int pair[2];
    CHECK(stream_pair(pair) == 0);
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_READY;
    s.lobby = LOBBY_WAITING;
    CHECK(extdisplay_setup_line(&s, "paired", &pair[1], 1) == EXTDISPLAY_SETUP_EV_BROKEN); /* no choose */
    close(pair[0]);
    CHECK(stream_pair(pair) == 0);
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_READY;
    s.lobby = LOBBY_WAITING;
    CHECK(extdisplay_setup_line(&s, CABLE_A, &pair[1], 1) == EXTDISPLAY_SETUP_EV_BROKEN);
    CHECK(fcntl(pair[1], F_GETFD) == -1);
    close(pair[0]);
}

static void lan_lobby(void)
{
    int sv[2], stream[2];
    CHECK(channel(sv) == 0 && stream_pair(stream) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_LAN_START, -1) == 0 && !strcmp(request(sv[1]), "lan start"));
    CHECK(s.lan == EXTDISPLAY_LAN_STARTING && s.lobby == LOBBY_CLOSED);
    auto_reply(&a, &s, "lan off", EXTDISPLAY_SETUP_EV_LAN, 0);
    CHECK(s.lan == EXTDISPLAY_LAN_OFF && s.lan_requested && !s.lan_ifaces[0]);
    auto_reply(&a, &s, "lan waiting", EXTDISPLAY_SETUP_EV_LAN, 0);
    CHECK(s.lan == EXTDISPLAY_LAN_WAITING);
    auto_reply(&a, &s, "lan refused tor", EXTDISPLAY_SETUP_EV_LAN, 0);
    CHECK(s.lan == EXTDISPLAY_LAN_REFUSED);
    auto_reply(&a, &s, "lan failed cannot open the firewall: no such set", EXTDISPLAY_SETUP_EV_LAN, 0);
    CHECK(s.lan == EXTDISPLAY_LAN_FAILED && !strcmp(s.lan_error, "cannot open the firewall: no such set"));
    auto_reply(&a, &s, "host peer Office Host", EXTDISPLAY_SETUP_EV_NONE, 1);
    auto_reply(&a, &s, "lan listening eth0 wlan0", EXTDISPLAY_SETUP_EV_LAN, 1);
    CHECK(s.lan == EXTDISPLAY_LAN_LISTENING && s.lobby == LOBBY_WAITING && s.state == EXTDISPLAY_SETUP_IDLE);
    CHECK(!strcmp(s.lan_ifaces, "eth0, wlan0") && !s.lan_error[0] && s.host_count == 1 && !s.host_code);
    auto_reply(&a, &s, "lan listening interface000001 interface000002 interface000003 interface000004", EXTDISPLAY_SETUP_EV_LAN, 1);
    CHECK(!strcmp(s.lan_ifaces, "interface000001, interface000002, interface000003, interface000004"));
    auto_reply(&a, &s, "candidate 1 lan " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 1);
    CHECK(s.candidates[1].link == EXTDISPLAY_LINK_LAN && !strcmp(s.candidates[1].name, "Office Host"));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 1) == 0 && !strcmp(request(sv[1]), "choose 1"));
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.lobby == LOBBY_PAIRED);
    close(s.stream);
    s.stream = -1;
    close(stream[0]);

    /* A cable can be scanned, paired, unplugged and retried while LAN stays active. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SNAPSHOT, -1) == 0 && !strcmp(request(sv[1]), "snapshot"));
    auto_list(&a, &s, tb_up, 2);
    auto_request(&a, &s, sv[1], 2, tb_pair);
    auto_reply(&a, &s, "host peer Office Host", EXTDISPLAY_SETUP_EV_NONE, 3);
    auto_reply(&a, &s, "host code", EXTDISPLAY_SETUP_EV_NONE, 3);
    auto_reply(&a, &s, "ready tb0 fe80::1 27183", EXTDISPLAY_SETUP_EV_READY, 3);
    CHECK(s.host_count == 1 && s.host_code && s.lobby == LOBBY_PAIRED);
    auto_reply(&a, &s, "ended carrier-lost", EXTDISPLAY_SETUP_EV_ENDED, 4);
    CHECK(!s.host_code && s.host_count == 1 && s.lobby == LOBBY_PAIRED && s.active_slot == 1);
    CHECK(!strcmp(request(sv[1]), "snapshot"));
    auto_list(&a, &s, tb_up, 5);
    auto_request(&a, &s, sv[1], 5, tb_pair);
    auto_reply(&a, &s, "ready tb0 fe80::1 27183", EXTDISPLAY_SETUP_EV_READY, 6);
    auto_reply(&a, &s, CABLE_A, EXTDISPLAY_SETUP_EV_CANDIDATE, 6);
    auto_request(&a, &s, sv[1], 6, "choose 0");
    auto_reply(&a, &s, "session-ended 1 replaced", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 7);
    CHECK(s.handoff && !a.n_excluded && s.pending_slot == 0 && s.lobby == LOBBY_WAITING);
    CHECK(stream_pair(stream) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == 0);
    close(s.stream);
    s.stream = -1;
    close(stream[0]);

    /* A settings-driven off crosses Esc. Another queued LAN ready and slot
     * can still arrive before the stop's final off; its removal must count. */
    extdisplay_auto_wait(&a, &s, EXTDISPLAY_WAIT_PAUSE);
    CHECK(!strcmp(request(sv[1]), "cancel"));
    CHECK(!strcmp(request(sv[1]), "lan stop") && s.lan == EXTDISPLAY_LAN_STOPPING && s.wait);
    auto_reply(&a, &s, "lan off", EXTDISPLAY_SETUP_EV_LAN, 8);
    CHECK(s.lobby == LOBBY_PAIRED && s.active_slot == 0);
    auto_reply(&a, &s, "lan listening wlan0", EXTDISPLAY_SETUP_EV_LAN, 8);
    CHECK(s.lan == EXTDISPLAY_LAN_LISTENING && !strcmp(s.lan_ifaces, "wlan0"));
    auto_reply(&a, &s, "candidate 2 lan " HOST_B " Lab Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 8);
    auto_reply(&a, &s, "candidate-gone 2", EXTDISPLAY_SETUP_EV_CANDIDATES, 8);
    CHECK(!s.candidates[2].link && s.wait);
    auto_reply(&a, &s, "session-ended 0 peer-closed", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 8);
    auto_reply(&a, &s, "ended cancelled", EXTDISPLAY_SETUP_EV_ENDED, 8);
    CHECK(!strcmp(request(sv[1]), "snapshot") && s.lobby == LOBBY_WAITING);
    auto_reply(&a, &s, "lan off", EXTDISPLAY_SETUP_EV_LAN, 8);
    CHECK(s.lan == EXTDISPLAY_LAN_OFF && s.lobby == LOBBY_CLOSED && s.pending_slot == -1);
    auto_list(&a, &s, tb_up, 8);
    auto_request(&a, &s, sv[1], 8, "");
    extdisplay_auto_wait(&a, &s, EXTDISPLAY_WAIT_RESUME);
    auto_request(&a, &s, sv[1], 9, "snapshot");
    CHECK(!strcmp(request(sv[1]), "lan start") && !s.wait);

    /* Last LAN source closes the lobby and preserves a late worker release. */
    auto_reply(&a, &s, "lan listening eth0", EXTDISPLAY_SETUP_EV_LAN, 10);
    auto_reply(&a, &s, "candidate 1 lan " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 10);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 1) == 0 && !strcmp(request(sv[1]), "choose 1"));
    CHECK(stream_pair(stream) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED);
    close(s.stream);
    close(stream[0]);
    extdisplay_auto_wait(&a, &s, EXTDISPLAY_WAIT_PAUSE);
    CHECK(!strcmp(request(sv[1]), "lan stop"));
    auto_reply(&a, &s, "lan off", EXTDISPLAY_SETUP_EV_LAN, 11);
    CHECK(s.lobby == LOBBY_CLOSED && s.implicit_end && !strcmp(s.session_reason, "peer-closed"));
    CHECK(extdisplay_auto_release(&a, &s, 1) == 0 && a.n_excluded == 1);
    CHECK(!strcmp(s.session_reason, "released") && !*request(sv[1]));

    /* Unlike Esc, a final local refusal may resume on a real cable change. */
    auto_list(&a, &s, tb_up, 12);
    a.selection = s.ifaces[0];
    extdisplay_auto_wait(&a, &s, EXTDISPLAY_WAIT_REFUSAL);
    CHECK(!strcmp(request(sv[1]), "lan stop"));
    auto_reply(&a, &s, "lan off", EXTDISPLAY_SETUP_EV_LAN, 12);
    auto_request(&a, &s, sv[1], 12, "");
    auto_reply(&a, &s, "changed", EXTDISPLAY_SETUP_EV_CHANGED, 13);
    auto_request(&a, &s, sv[1], 13, "snapshot");
    auto_list(&a, &s, tb_down, 13);
    auto_request(&a, &s, sv[1], 13, "");
    auto_reply(&a, &s, "changed", EXTDISPLAY_SETUP_EV_CHANGED, 14);
    auto_request(&a, &s, sv[1], 14, "snapshot");
    auto_list(&a, &s, tb_up, 14);
    auto_request(&a, &s, sv[1], 14, "snapshot");
    CHECK(!strcmp(request(sv[1]), "lan start") && !s.wait);
    close(sv[0]);
    close(sv[1]);
    free(a.excluded);
}

static void bad_lan_lines(void)
{
    static const char *const bad[] = {
        "lan", "lan waiting eth0", "lan listening", "lan listening eth0 eth0",
        "lan listening bad!name", "lan listening verylongifname00", "lan listening ..",
        "lan listening a b c d e", "lan refused", "lan refused proxy", "lan refused tor extra", "lan failed ", "lan off extra",
        "candidate 1 lan session", "candidate 1 lan session Guest", "candidate 1 lan " HOST_A,
        "candidate 1 lan " HOST_A " ", "host code",
        "candidate 1 wlan session", "candidate 1 wlan session Guest", "candidate 1 wlan " HOST_A,
        "candidate 1 wlan " HOST_A " ", "candidate 1 WLAN " HOST_A " Host", "candidate 1 wifi " HOST_A " Host",
    };
    struct extdisplay_setup s;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        extdisplay_setup_init(&s, -1);
        s.lan_requested = 1;
        CHECK(extdisplay_setup_line(&s, "lan listening lan0", NULL, 0) == EXTDISPLAY_SETUP_EV_LAN);
        CHECK(extdisplay_setup_line(&s, bad[i], NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    }
    extdisplay_setup_init(&s, -1);
    CHECK(extdisplay_setup_line(&s, "lan listening lan0", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
}

/* A host shown over a wireless interface whose wired candidate arrives, then
 * another on that same link, as the sender moves it: each chosen at once and not
 * demoted. Another host's wired candidate waits; when the person shows it, that
 * is a takeover. */
static void rank_lobby(void)
{
    int sv[2], stream[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_LAN_START, -1) == 0 && !strcmp(request(sv[1]), "lan start"));
    auto_reply(&a, &s, "lan listening eth0 wlan0", EXTDISPLAY_SETUP_EV_LAN, 0);
    auto_reply(&a, &s, "candidate 3 wlan " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 0);
    CHECK(s.candidates[3].link == EXTDISPLAY_LINK_WLAN && !strcmp(s.candidates[3].peer_id, HOST_A) &&
          !strcmp(s.candidates[3].name, "Office Host"));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 3) == 0 && !strcmp(request(sv[1]), "choose 3"));
    CHECK(stream_pair(stream) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == 3);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_PAIRED, 1);
    close(s.stream);
    s.stream = -1;
    close(stream[0]);
    auto_reply(&a, &s, "candidate 4 lan " HOST_B " Lab Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 2);
    auto_request(&a, &s, sv[1], 2, "");
    for (int slot = 5; slot <= 6; slot++) {
        char line[64];
        snprintf(line, sizeof line, "candidate %d lan " HOST_A " Office Host", slot);
        auto_reply(&a, &s, line, EXTDISPLAY_SETUP_EV_CANDIDATE, 3);
        snprintf(line, sizeof line, "choose %d", slot);
        auto_request(&a, &s, sv[1], 3, line);
        snprintf(line, sizeof line, "session-ended %d replaced", slot == 5 ? 3 : 5);
        auto_reply(&a, &s, line, EXTDISPLAY_SETUP_EV_SESSION_ENDED, 3);
        CHECK(s.handoff && !a.n_excluded && s.pending_slot == slot && s.lobby == LOBBY_WAITING);
        CHECK(stream_pair(stream) == 0);
        CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == slot);
        extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_PAIRED, 3);
        close(s.stream);
        s.stream = -1;
        close(stream[0]);
        auto_request(&a, &s, sv[1], 4, "");
    }
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 4) == 0 && !strcmp(request(sv[1]), "choose 4"));
    auto_reply(&a, &s, "session-ended 6 replaced", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 5);
    CHECK(!s.handoff && a.n_excluded == 1 && !strcmp(a.excluded[0], HOST_A));
    close(sv[0]);
    close(sv[1]);
    free(a.excluded);
}

/* The pure policy over the candidates c with the state a, both in scope. */
#define CHOICE(active, now, what, slot_) do { \
        struct extdisplay_choice r = extdisplay_auto_choice(&a, c, (active), (now)); \
        CHECK(r.action == EXTDISPLAY_CHOICE_##what && r.slot == (slot_)); \
    } while (0)

static void lobby_policy(void)
{
    struct extdisplay_auto a;
    extdisplay_auto_init(&a);
    struct extdisplay_candidate c[EXTDISPLAY_BROKER_SLOTS] = {0};
    CHOICE(-1, 0, NONE, -1);
    c[0] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_A, .seen_at = 10 };
    CHOICE(-1, 10, COUNTDOWN, 0);
    a.countdown = extdisplay_auto_choice(&a, c, -1, 10);
    CHECK(a.countdown.deadline == 13);
    CHOICE(-1, 12.9, COUNTDOWN, 0);
    CHOICE(-1, 13, NOW, 0);
    CHOICE(0, 13, NONE, -1);
    a.countdown_stopped = 1;
    CHOICE(-1, 20, NONE, -1);
    a.countdown_stopped = 0;
    a.grace_until = 20;
    CHOICE(-1, 19.9, NONE, -1);
    CHOICE(-1, 20, NOW, 0); /* already seen for at least three seconds */
    c[2] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_B, .seen_at = 20 };
    CHOICE(-1, 20, NONE, -1);
    strcpy(a.default_host, HOST_B);
    CHOICE(-1, 20, COUNTDOWN, 2);
    CHOICE(-1, 23, NOW, 2);
    a.choose_seconds = 0;
    CHOICE(-1, 20, NOW, 2);
    char excluded[][EXTDISPLAY_SETUP_PEER_ID] = { HOST_B, HOST_A, EXTDISPLAY_SETUP_SESSION };
    a.excluded = excluded;
    a.n_excluded = 1;
    CHOICE(-1, 20, NOW, 0); /* excluded default: fall back to sole eligible host */
    a.n_excluded = 2;
    CHOICE(-1, 20, NONE, -1);
    c[4] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_CABLE, .peer_id = HOST_C, .seen_at = 20 };
    CHOICE(-1, 15, NOW, 4); /* cable ignores grace */
    CHOICE(0, 15, NOW, 4); /* cable beats LAN */
    strcpy(c[4].peer_id, HOST_A);
    a.n_excluded = 1;
    CHOICE(0, 15, NOW, 4); /* same paired host moves from LAN to cable */
    a.n_excluded = 2;
    CHOICE(0, 20, NONE, -1); /* released/replaced cable redial */
    strcpy(c[4].peer_id, EXTDISPLAY_SETUP_SESSION);
    a.n_excluded = 3;
    CHOICE(-1, 20, NONE, -1); /* unpaired guest remains excluded */
    c[7] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_CABLE, .peer_id = HOST_C, .seen_at = 18 };
    c[2].requested = 1;
    a.countdown_stopped = 1;
    CHOICE(0, 15, NOW, 2); /* even excluded, while active, grace/stopped and cable present */
    CHOICE(7, 15, NOW, 2); /* request takes over an active cable */
    c[2].requested = 0;
    CHOICE(7, 20, NONE, -1);
    a.n_excluded = 0;
    CHOICE(-1, 20, NOW, 7); /* earliest cable, not the LAN default */
    strcpy(c[4].peer_id, HOST_B);
    c[2].link = EXTDISPLAY_LINK_NONE;
    CHOICE(-1, 20, NOW, 4); /* a later cable candidate wins as the default */
    CHOICE(7, 20, NONE, -1);
    c[4].link = c[7].link = EXTDISPLAY_LINK_NONE;
    CHOICE(-1, 20, NONE, -1);
    a.countdown_stopped = 0;
    c[2].link = EXTDISPLAY_LINK_NONE;
    strcpy(a.default_host, HOST_B);
    CHOICE(-1, 20, NOW, 0); /* absent default and one host, zero delay */
}

/* An unpaired cable guest on an idle screen counts down so it can be
 * remembered; everything else about the cable is as before. */
static void guest_policy(void)
{
    struct extdisplay_auto a;
    extdisplay_auto_init(&a);
    struct extdisplay_candidate c[EXTDISPLAY_BROKER_SLOTS] = {0};
    c[3] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_CABLE, .peer_id = EXTDISPLAY_SETUP_SESSION, .seen_at = 10 };
    struct extdisplay_choice timed = extdisplay_auto_choice(&a, c, -1, 10);
    CHECK(timed.action == EXTDISPLAY_CHOICE_COUNTDOWN && timed.slot == 3 && timed.deadline == 13);
    CHOICE(-1, 12.9, COUNTDOWN, 3);
    CHOICE(-1, 13, NOW, 3);
    a.grace_until = 30;
    CHOICE(-1, 13, NOW, 3); /* the cable is not held by the pause after a session */
    a.grace_until = 0;
    a.countdown_stopped = 1;
    CHOICE(-1, 20, NONE, -1); /* stopped by a key: it waits for the person */
    a.countdown_stopped = 0;
    c[1] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_A, .seen_at = 5 };
    CHOICE(1, 11, NONE, -1); /* an unpaired cable guest never silently hijacks an active session */
    c[3].requested = 1;
    CHOICE(1, 11, NONE, -1); /* nor via candidate-request */
    c[3].requested = 0;
    c[1].link = EXTDISPLAY_LINK_CABLE;
    CHOICE(1, 11, NONE, -1); /* beside a cable session an unpaired guest cannot hijack either */
    c[3].requested = 1;
    CHOICE(1, 11, NONE, -1);
    c[3].requested = 0;
    c[1].link = EXTDISPLAY_LINK_NONE;
    c[6] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_CABLE, .peer_id = HOST_B, .seen_at = 12 };
    CHOICE(-1, 12, NOW, 6); /* a paired cable host is shown at once, before an earlier guest */
    c[6].link = EXTDISPLAY_LINK_NONE;
    c[2] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_C, .seen_at = 0 };
    strcpy(a.default_host, HOST_C);
    CHOICE(-1, 11, COUNTDOWN, 3); /* the cable guest comes before a network default */
    a.choose_seconds = 0;
    CHOICE(-1, 10, NOW, 3); /* no countdown: shown at once, nothing to remember */
    char excluded[][EXTDISPLAY_SETUP_PEER_ID] = { EXTDISPLAY_SETUP_SESSION };
    a.excluded = excluded;
    a.n_excluded = 1;
    a.choose_seconds = 3;
    CHOICE(-1, 20, NOW, 2); /* a released guest stays held; the network default is chosen */
}

/* The links rank cable, wired, wireless: the shown host's own better link is
 * chosen at once; another host's only when it is the cable. */
static void rank_policy(void)
{
    struct extdisplay_auto a;
    extdisplay_auto_init(&a);
    struct extdisplay_candidate c[EXTDISPLAY_BROKER_SLOTS] = {0};
    c[0] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_WLAN, .peer_id = HOST_A, .seen_at = 1 };
    c[1] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_B, .seen_at = 2 };
    strcpy(a.default_host, HOST_B);
    CHOICE(0, 9, NONE, -1); /* another host's wired link, even the default's, does not take over */
    c[2] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_A, .seen_at = 3 };
    a.grace_until = 10;
    a.countdown_stopped = 1;
    CHOICE(0, 4, NOW, 2); /* the shown host's own wired link: at once, through grace and a stopped countdown */
    c[0].link = EXTDISPLAY_LINK_LAN;
    CHOICE(0, 4, NOW, 2); /* connecting again on the same link: the host left a worse one of its own */
    c[2].link = EXTDISPLAY_LINK_WLAN;
    CHOICE(0, 4, NONE, -1); /* a worse link is no move */
    c[2].link = EXTDISPLAY_LINK_CABLE;
    CHOICE(0, 4, NOW, 2); /* from wired to its own cable */
    c[0].link = EXTDISPLAY_LINK_WLAN;
    CHOICE(0, 4, NOW, 2); /* and from wireless */
    c[2].link = EXTDISPLAY_LINK_LAN;
    c[1] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_CABLE, .peer_id = HOST_C, .seen_at = 5 };
    a.default_host[0] = '\0';
    CHOICE(0, 5, NOW, 1); /* the better link first: a later cable host before the shown host's wired link */
    c[0].link = EXTDISPLAY_LINK_CABLE;
    c[2].link = EXTDISPLAY_LINK_NONE;
    CHOICE(0, 5, NONE, -1); /* beside a cable session, no other host moves on its own */
    c[0].link = EXTDISPLAY_LINK_WLAN;
    c[1].link = EXTDISPLAY_LINK_NONE;
    c[2].link = EXTDISPLAY_LINK_LAN;
    char excluded[][EXTDISPLAY_SETUP_PEER_ID] = { HOST_A };
    a.excluded = excluded;
    a.n_excluded = 1;
    CHOICE(0, 5, NONE, -1); /* a released or replaced host's better link waits for its request */
    c[2].requested = 1;
    CHOICE(0, 5, NOW, 2);
}
#undef CHOICE

#define PEER_X "00112233445566778899aabbccddeeff"

/* Opens a pairing window on the channel and shows its code at now. */
static void pair_open(struct extdisplay_auto *a, struct extdisplay_setup *s, int broker, double now)
{
    CHECK(extdisplay_setup_request(s, EXTDISPLAY_SETUP_PAIR_OPEN, -1) == 0 && !strcmp(request(broker), "pair open"));
    CHECK(s->trust.kind == TRUST_CODE && s->trust.state == TRUST_ASKING && s->trust.outcome == TRUST_NO_OUTCOME);
    auto_reply(a, s, "pair code 12345678 120", EXTDISPLAY_SETUP_EV_TRUST, now);
    CHECK(s->trust.state == TRUST_OPEN && !strcmp(s->trust.code, "12345678") && s->trust.deadline == now + 120);
}

/* The pairing window's states: the code and its time, wrong codes, the host
 * asking, then saved, stopped, refused, too many wrong codes, failed, and the
 * window closing by itself. */
static void pairing_window(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_CANCEL, -1) == -1 && !*request(sv[1])); /* no window */
    pair_open(&a, &s, sv[1], 50);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_OPEN, -1) == -1);   /* one window at a time */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_ACCEPT, -1) == -1); /* nobody is asking yet */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 0) == -1);     /* nor a guest meanwhile */
    auto_reply(&a, &s, "pair wrong 1", EXTDISPLAY_SETUP_EV_TRUST, 60);
    CHECK(s.trust.wrong == 1 && s.trust.state == TRUST_OPEN && s.trust.deadline == 170); /* the time runs on */
    auto_reply(&a, &s, "pair name Office Mac", EXTDISPLAY_SETUP_EV_TRUST, 70);
    CHECK(s.trust.state == TRUST_CONFIRM && !strcmp(s.trust.name, "Office Mac"));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_CANCEL, -1) == -1); /* Esc refuses it instead */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_ACCEPT, -1) == 0 && !strcmp(request(sv[1]), "pair accept"));
    CHECK(s.trust.state == TRUST_SAVING);
    auto_reply(&a, &s, "pair wrong 2", EXTDISPLAY_SETUP_EV_TRUST, 71); /* another host guessing meanwhile */
    auto_reply(&a, &s, "pair saved " PEER_X " Office Mac", EXTDISPLAY_SETUP_EV_TRUST, 72);
    CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == TRUST_SAVED && !strcmp(s.trust.name, "Office Mac"));

    /* Esc stops it; a code crossing the cancel is checked, not shown. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_OPEN, -1) == 0 && !strcmp(request(sv[1]), "pair open"));
    CHECK(s.trust.outcome == TRUST_NO_OUTCOME && !s.trust.code[0]);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_CANCEL, -1) == 0 && !strcmp(request(sv[1]), "pair cancel"));
    auto_reply(&a, &s, "pair code 87654321 120", EXTDISPLAY_SETUP_EV_NONE, 80);
    CHECK(s.trust.state == TRUST_CLOSING && !s.trust.code[0]);
    auto_reply(&a, &s, "pair closed cancelled", EXTDISPLAY_SETUP_EV_TRUST, 81);
    CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == TRUST_CLOSED && !strcmp(s.trust.reason, "cancelled"));

    /* The host asking leaves, before or across Enter: the code again, with the
     * broker's seconds left (0 just before the window closes) and the wrong count kept. */
    pair_open(&a, &s, sv[1], 82);
    auto_reply(&a, &s, "pair wrong 1", EXTDISPLAY_SETUP_EV_TRUST, 83);
    auto_reply(&a, &s, "pair name Office Mac", EXTDISPLAY_SETUP_EV_TRUST, 84);
    auto_reply(&a, &s, "pair code 12345678 100", EXTDISPLAY_SETUP_EV_TRUST, 85);
    CHECK(s.trust.state == TRUST_OPEN && s.trust.deadline == 185 && s.trust.wrong == 1);
    auto_reply(&a, &s, "pair name Office Mac", EXTDISPLAY_SETUP_EV_TRUST, 86);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_ACCEPT, -1) == 0 && !strcmp(request(sv[1]), "pair accept"));
    auto_reply(&a, &s, "pair code 12345678 0", EXTDISPLAY_SETUP_EV_TRUST, 87);
    CHECK(s.trust.state == TRUST_OPEN && s.trust.deadline == 87);
    auto_reply(&a, &s, "pair closed timeout", EXTDISPLAY_SETUP_EV_TRUST, 88);

    /* Refusing the host asking closes the window; a name crossing it is not shown. */
    pair_open(&a, &s, sv[1], 90);
    auto_reply(&a, &s, "pair name Unknown Laptop", EXTDISPLAY_SETUP_EV_TRUST, 91);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_DECLINE, -1) == 0 && !strcmp(request(sv[1]), "pair decline"));
    CHECK(s.trust.state == TRUST_CLOSING);
    auto_reply(&a, &s, "pair name Another Laptop", EXTDISPLAY_SETUP_EV_NONE, 92);
    auto_reply(&a, &s, "pair closed declined", EXTDISPLAY_SETUP_EV_TRUST, 92);
    CHECK(s.trust.outcome == TRUST_CLOSED && !strcmp(s.trust.reason, "declined") && !strcmp(s.trust.name, "Unknown Laptop"));

    /* Too many wrong codes. */
    pair_open(&a, &s, sv[1], 100);
    for (int i = 1; i <= EXTDISPLAY_PAIR_ATTEMPTS; i++) {
        char line[32];
        snprintf(line, sizeof line, "pair wrong %d", i);
        auto_reply(&a, &s, line, EXTDISPLAY_SETUP_EV_TRUST, 100 + i);
    }
    CHECK(s.trust.wrong == EXTDISPLAY_PAIR_ATTEMPTS && s.trust.state == TRUST_OPEN);
    auto_reply(&a, &s, "pair closed limit", EXTDISPLAY_SETUP_EV_TRUST, 106);
    CHECK(s.trust.outcome == TRUST_CLOSED && !strcmp(s.trust.reason, "limit"));

    /* The time runs out while the person decides; the network stops. */
    pair_open(&a, &s, sv[1], 200);
    auto_reply(&a, &s, "pair name Office Mac", EXTDISPLAY_SETUP_EV_TRUST, 300);
    auto_reply(&a, &s, "pair closed timeout", EXTDISPLAY_SETUP_EV_TRUST, 320);
    CHECK(s.trust.state == TRUST_IDLE && !strcmp(s.trust.reason, "timeout"));
    pair_open(&a, &s, sv[1], 400);
    auto_reply(&a, &s, "pair closed lan-off", EXTDISPLAY_SETUP_EV_TRUST, 401);
    CHECK(!strcmp(s.trust.reason, "lan-off"));

    /* Opening it with the network not listening: the broker's reason, kept whole. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_OPEN, -1) == 0 && !strcmp(request(sv[1]), "pair open"));
    auto_reply(&a, &s, "pair failed the receiver is not listening on the network: off", EXTDISPLAY_SETUP_EV_TRUST, 500);
    CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == TRUST_FAILED &&
          !strcmp(s.trust.text, "the receiver is not listening on the network: off"));
    /* Saving refused by the peer store: its message. */
    pair_open(&a, &s, sv[1], 600);
    auto_reply(&a, &s, "pair name Office Mac", EXTDISPLAY_SETUP_EV_TRUST, 601);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_ACCEPT, -1) == 0 && !strcmp(request(sv[1]), "pair accept"));
    auto_reply(&a, &s, "pair failed locachy-pair: the peer store is full", EXTDISPLAY_SETUP_EV_TRUST, 602);
    CHECK(s.trust.outcome == TRUST_FAILED && !strcmp(s.trust.text, "locachy-pair: the peer store is full"));

    /* Every close reason has its text; unknown ones and kinds have none. */
    static const char *const closed[] = { "timeout", "cancelled", "declined", "limit", "lan-off" };
    for (size_t i = 0; i < sizeof closed / sizeof closed[0]; i++) CHECK(extdisplay_setup_reason_text(closed[i], 2) != NULL);
    CHECK(!extdisplay_setup_reason_text("bogus", 2) && !extdisplay_setup_reason_text("timeout", 3));
    CHECK(extdisplay_setup_reason_text("timeout", 0) && extdisplay_setup_reason_text("replaced", 1));
    close(sv[0]);
    close(sv[1]);
}

/* A cable lobby on the channel fd with an unpaired guest at slot 3, seen at 10. */
static void guest_lobby(struct extdisplay_setup *s, struct extdisplay_auto *a, int fd)
{
    extdisplay_setup_init(s, fd);
    extdisplay_auto_init(a);
    s->state = EXTDISPLAY_SETUP_PAIRING;
    strcpy(s->pairing, "tb0");
    auto_reply(a, s, "ready tb0 fe80::1 27183", EXTDISPLAY_SETUP_EV_READY, 1);
    auto_reply(a, s, "candidate 3 cable session", EXTDISPLAY_SETUP_EV_CANDIDATE, 10);
}

/* What extdisplay does on a key while a countdown runs: it stops. */
static void key_stops_countdown(struct extdisplay_auto *a)
{
    a->countdown_stopped = 1;
    a->countdown = (struct extdisplay_choice){ .slot = -1 };
}

/* The unpaired cable guest: its countdown, R and the answers to "Remember
 * NAME?", a host that keeps no credential, a failure, and choose_seconds 0. */
static void remember_guest(void)
{
    int sv[2];
    CHECK(channel(sv) == 0);
    if (failures) return;
    struct extdisplay_setup s;
    struct extdisplay_auto a;

    /* Untouched, the countdown shows it. */
    guest_lobby(&s, &a, sv[0]);
    CHECK(extdisplay_auto_step(&a, &s, 10) == 1 && !*request(sv[1]));
    CHECK(a.countdown.action == EXTDISPLAY_CHOICE_COUNTDOWN && a.countdown.slot == 3 && a.countdown.deadline == 13);
    CHECK(extdisplay_auto_step(&a, &s, 12.9) == 0 && !*request(sv[1]));
    auto_request(&a, &s, sv[1], 13, "choose 3");

    /* choose_seconds 0 shows it at once, with no prompt. */
    guest_lobby(&s, &a, sv[0]);
    a.choose_seconds = 0;
    auto_request(&a, &s, sv[1], 10, "choose 3");

    /* R, then Enter: remembered, then shown. Nothing is chosen on its own
     * while the person decides, not even a paired cable host. */
    guest_lobby(&s, &a, sv[0]);
    CHECK(extdisplay_auto_step(&a, &s, 10) == 1);
    key_stops_countdown(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_ACCEPT, -1) == -1); /* nothing asked yet */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
    CHECK(s.trust.kind == TRUST_CABLE && s.trust.state == TRUST_ASKING && s.trust.slot == 3);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_PAIR_OPEN, -1) == -1);      /* one new host at a time */
    auto_reply(&a, &s, CABLE_A, EXTDISPLAY_SETUP_EV_CANDIDATE, 11);
    CHECK(extdisplay_auto_step(&a, &s, 11) == 0 && !*request(sv[1]));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_ACCEPT, -1) == -1); /* no name yet */
    auto_reply(&a, &s, "remember name 3 Lab Mac", EXTDISPLAY_SETUP_EV_TRUST, 12);
    CHECK(s.trust.state == TRUST_CONFIRM && !strcmp(s.trust.name, "Lab Mac"));
    CHECK(extdisplay_auto_step(&a, &s, 30) == 0 && !*request(sv[1]));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_ACCEPT, -1) == 0 && !strcmp(request(sv[1]), "remember accept 3"));
    CHECK(s.trust.state == TRUST_SAVING);
    auto_reply(&a, &s, "remember saved 3 " PEER_X " Lab Mac", EXTDISPLAY_SETUP_EV_TRUST, 31);
    CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == TRUST_SAVED && !strcmp(s.trust.name, "Lab Mac"));
    auto_request(&a, &s, sv[1], 31, "choose 3");
    CHECK(s.pending_slot == 3 && !s.trust.show);
    auto_request(&a, &s, sv[1], 32, ""); /* chosen once */
    int stream[2];
    CHECK(stream_pair(stream) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &stream[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == 3);
    extdisplay_auto_on_event(&a, &s, EXTDISPLAY_SETUP_EV_PAIRED, 33);
    CHECK(s.trust.outcome == TRUST_NO_OUTCOME); /* the picture shows it */
    auto_request(&a, &s, sv[1], 34, ""); /* the paired cable host waits: no takeover of a cable session */
    close(s.stream);
    close(stream[0]);

    /* R, then Esc: shown without being remembered. */
    guest_lobby(&s, &a, sv[0]);
    key_stops_countdown(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
    auto_reply(&a, &s, "remember name 3 Lab Mac", EXTDISPLAY_SETUP_EV_TRUST, 12);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_DECLINE, -1) == 0 &&
          !strcmp(request(sv[1]), "remember decline 3"));
    CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == TRUST_DECLINED);
    auto_request(&a, &s, sv[1], 13, "choose 3");

    /* Esc while asking for the name: shown without being remembered; one name
     * crossing the refusal is checked, not shown. */
    guest_lobby(&s, &a, sv[0]);
    key_stops_countdown(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_DECLINE, -1) == 0 &&
          !strcmp(request(sv[1]), "remember decline 3"));
    CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == TRUST_DECLINED && s.trust.unanswered);
    auto_request(&a, &s, sv[1], 12, "choose 3");
    auto_reply(&a, &s, "remember name 3 Lab Mac", EXTDISPLAY_SETUP_EV_NONE, 12);
    CHECK(!s.trust.unanswered && s.trust.state == TRUST_IDLE && !s.trust.name[0]);
    auto_reply(&a, &s, "remember failed 3 too late", EXTDISPLAY_SETUP_EV_BROKEN, 12); /* only one crosses */

    /* A failure is shown, and the guest counts down again from then. */
    guest_lobby(&s, &a, sv[0]);
    key_stops_countdown(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
    auto_reply(&a, &s, "remember name 3 Lab Mac", EXTDISPLAY_SETUP_EV_TRUST, 12);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_ACCEPT, -1) == 0 && !strcmp(request(sv[1]), "remember accept 3"));
    auto_reply(&a, &s, "remember failed 3 locachy-pair: the peer store is full", EXTDISPLAY_SETUP_EV_TRUST, 20);
    CHECK(s.trust.outcome == TRUST_FAILED && !strcmp(s.trust.text, "locachy-pair: the peer store is full"));
    CHECK(extdisplay_auto_step(&a, &s, 20) == 1 && !*request(sv[1]));
    CHECK(a.countdown.action == EXTDISPLAY_CHOICE_COUNTDOWN && a.countdown.slot == 3 && a.countdown.deadline == 23);
    CHECK(s.trust.outcome == TRUST_FAILED); /* still shown during the countdown */
    auto_request(&a, &s, sv[1], 23, "choose 3");

    /* A host that keeps no credential fails before naming itself, with that reason. */
    guest_lobby(&s, &a, sv[0]);
    key_stops_countdown(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
    auto_reply(&a, &s, "remember failed 3 the host cannot store a pairing", EXTDISPLAY_SETUP_EV_TRUST, 12);
    CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == TRUST_FAILED &&
          !strcmp(s.trust.text, "the host cannot store a pairing"));
    CHECK(extdisplay_auto_step(&a, &s, 12) == 1 && a.countdown.slot == 3 && a.countdown.deadline == 15);

    /* The guest leaves while the person decides: nothing is left open. */
    guest_lobby(&s, &a, sv[0]);
    key_stops_countdown(&a);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
    auto_reply(&a, &s, "remember name 3 Lab Mac", EXTDISPLAY_SETUP_EV_TRUST, 12);
    auto_reply(&a, &s, "candidate-gone 3", EXTDISPLAY_SETUP_EV_CANDIDATES, 13);
    CHECK(s.trust.state == TRUST_IDLE && s.trust.kind == TRUST_NONE && s.trust.slot == -1);
    CHECK(extdisplay_auto_step(&a, &s, 14) == 0 && !*request(sv[1]));

    /* A guest that goes right after leaves what came of it to be read, whether
     * the policy has stepped in between or not, and nothing about its slot. */
    for (int i = 0; i < 4; i++) {
        const int saved = i & 1, stepped = i >> 1;
        guest_lobby(&s, &a, sv[0]);
        a.paired_only = 1;
        CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
        auto_reply(&a, &s, "remember name 3 Lab Mac", EXTDISPLAY_SETUP_EV_TRUST, 12);
        CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_ACCEPT, -1) == 0 && !strcmp(request(sv[1]), "remember accept 3"));
        auto_reply(&a, &s, saved ? "remember saved 3 " PEER_X " Lab Mac" : "remember failed 3 the peer store is full",
                   EXTDISPLAY_SETUP_EV_TRUST, 20);
        if (stepped) auto_request(&a, &s, sv[1], 20, "");
        auto_reply(&a, &s, "candidate-gone 3", EXTDISPLAY_SETUP_EV_CANDIDATES, 21);
        CHECK(s.trust.state == TRUST_IDLE && s.trust.outcome == (saved ? TRUST_SAVED : TRUST_FAILED) &&
              s.trust.slot == -1 && !s.trust.show);
        CHECK(!strcmp(s.trust.name, "Lab Mac") && (saved || !strcmp(s.trust.text, "the peer store is full")));
        auto_request(&a, &s, sv[1], 22, "");
        /* The next guest in that slot can be asked. */
        auto_reply(&a, &s, "candidate 3 cable session", EXTDISPLAY_SETUP_EV_CANDIDATE, 23);
        CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3") &&
              s.trust.slot == 3 && s.trust.outcome == TRUST_NO_OUTCOME);
    }

    /* Only an unpaired guest on the cable, with nothing being chosen. */
    guest_lobby(&s, &a, sv[0]);
    auto_reply(&a, &s, CABLE_B, EXTDISPLAY_SETUP_EV_CANDIDATE, 11);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 7) == -1); /* paired */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 5) == -1); /* nobody there */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 8) == -1);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 7) == 0 && !strcmp(request(sv[1]), "choose 7"));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == -1); /* a choice is in flight */
    CHECK(!*request(sv[1]) && s.trust.state == TRUST_IDLE);
    close(sv[0]);
    close(sv[1]);
}

/* Pairing and remember lines that must end the channel, each in its state. */
static void bad_trust_lines(void)
{
    char wrong_over[32], window_over[48], long_name[80];
    snprintf(wrong_over, sizeof wrong_over, "pair wrong %d", EXTDISPLAY_PAIR_ATTEMPTS + 1);
    snprintf(window_over, sizeof window_over, "pair code 12345678 %d", EXTDISPLAY_PAIR_SECONDS + 1);
    snprintf(long_name, sizeof long_name, "pair name %065d", 0);
    static const struct { enum extdisplay_trust_kind kind; enum extdisplay_trust_state state; const char *line; } bad[] = {
        { TRUST_NONE, TRUST_IDLE, "pair code 12345678 120" }, { TRUST_NONE, TRUST_IDLE, "pair closed timeout" },
        { TRUST_CODE, TRUST_IDLE, "pair failed late" }, { TRUST_CABLE, TRUST_ASKING, "pair code 12345678 120" },
        { TRUST_CODE, TRUST_ASKING, "pair wrong 1" }, { TRUST_CODE, TRUST_ASKING, "pair name Office Mac" },
        { TRUST_CODE, TRUST_OPEN, "pair code 1234567 120" }, { TRUST_CODE, TRUST_OPEN, "pair code 123456789 120" },
        { TRUST_CODE, TRUST_OPEN, "pair code 1234567a 120" },
        { TRUST_CODE, TRUST_OPEN, "pair code 12345678 090" }, { TRUST_CODE, TRUST_OPEN, "pair code 12345678" },
        { TRUST_CODE, TRUST_OPEN, "pair code 12345678 00" }, { TRUST_CODE, TRUST_OPEN, "pair code 12345678 -1" },
        { TRUST_CODE, TRUST_OPEN, "pair code 12345678 120 extra" }, { TRUST_CODE, TRUST_OPEN, "pair wrong 0" },
        { TRUST_CODE, TRUST_OPEN, "pair wrong 1 extra" }, { TRUST_CODE, TRUST_OPEN, "pair wrong -1" },
        { TRUST_CODE, TRUST_OPEN, "pair name " }, { TRUST_CODE, TRUST_OPEN, "pair name" },
        { TRUST_CODE, TRUST_OPEN, "pair saved " PEER_X " Office Mac" }, { TRUST_CODE, TRUST_OPEN, "pair closed bogus" },
        { TRUST_CODE, TRUST_OPEN, "pair closed" }, { TRUST_CODE, TRUST_OPEN, "pair closed timeout extra" },
        { TRUST_CODE, TRUST_OPEN, "pair failed " }, { TRUST_CODE, TRUST_OPEN, "pair frobnicate x" },
        { TRUST_CODE, TRUST_OPEN, "pair" }, { TRUST_CODE, TRUST_CONFIRM, "pair name Second Host" },
        { TRUST_CODE, TRUST_SAVING, "pair saved 0123 Office Mac" },
        { TRUST_CODE, TRUST_SAVING, "pair saved 00112233445566778899AABBCCDDEEFF Office Mac" },
        { TRUST_CODE, TRUST_SAVING, "pair saved " PEER_X }, { TRUST_CODE, TRUST_SAVING, "pair saved " PEER_X " " },
        { TRUST_NONE, TRUST_IDLE, "remember name 3 Lab Mac" }, { TRUST_CODE, TRUST_OPEN, "remember name 3 Lab Mac" },
        { TRUST_CABLE, TRUST_ASKING, "remember name 4 Lab Mac" }, { TRUST_CABLE, TRUST_ASKING, "remember name 3 " },
        { TRUST_CABLE, TRUST_ASKING, "remember name 3" },
        { TRUST_CABLE, TRUST_ASKING, "remember name x Lab Mac" }, { TRUST_CABLE, TRUST_ASKING, "remember name 33 Lab Mac" },
        { TRUST_CABLE, TRUST_ASKING, "remember saved 3 " PEER_X " Lab Mac" }, { TRUST_CABLE, TRUST_ASKING, "remember failed 3" },
        { TRUST_CABLE, TRUST_ASKING, "remember 3" }, { TRUST_CABLE, TRUST_ASKING, "remember frobnicate 3 x" },
        { TRUST_CABLE, TRUST_CONFIRM, "remember name 3 Lab Mac" }, { TRUST_CABLE, TRUST_SAVING, "remember saved 3 0123 Lab Mac" },
        { TRUST_CABLE, TRUST_SAVING, "remember saved 3 " PEER_X }, { TRUST_CABLE, TRUST_IDLE, "remember failed 3 late" },
    };
    struct extdisplay_setup s;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0] + 3; i++) {
        extdisplay_setup_init(&s, -1);
        s.state = EXTDISPLAY_SETUP_READY;
        s.lobby = LOBBY_WAITING;
        strcpy(s.port, "27183");
        s.candidates[3] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_CABLE, .peer_id = EXTDISPLAY_SETUP_SESSION };
        const char *line = i == sizeof bad / sizeof bad[0] ? wrong_over :
                           i == sizeof bad / sizeof bad[0] + 1 ? window_over :
                           i == sizeof bad / sizeof bad[0] + 2 ? long_name : bad[i].line;
        s.trust = i < sizeof bad / sizeof bad[0] ?
                  (struct extdisplay_trust){ .kind = bad[i].kind, .state = bad[i].state, .slot = bad[i].kind == TRUST_CABLE ? 3 : -1 } :
                  (struct extdisplay_trust){ .kind = TRUST_CODE, .state = TRUST_OPEN, .slot = -1 };
        CHECK(extdisplay_setup_line(&s, line, NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
        if (s.state != EXTDISPLAY_SETUP_BROKEN) printf("  accepted: %s\n", line);
        CHECK(s.trust.state == TRUST_IDLE && s.trust.kind == TRUST_NONE); /* nothing is left open */
    }
    /* A guest's line with its lobby closed; a 64-character name is the longest. */
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_LIST;
    s.trust = (struct extdisplay_trust){ .kind = TRUST_CABLE, .state = TRUST_ASKING, .slot = 3 };
    CHECK(extdisplay_setup_line(&s, "remember name 3 Lab Mac", NULL, 0) == EXTDISPLAY_SETUP_EV_BROKEN);
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_LIST;
    s.trust = (struct extdisplay_trust){ .kind = TRUST_CODE, .state = TRUST_OPEN, .slot = -1 };
    snprintf(long_name, sizeof long_name, "pair name %064d", 0);
    CHECK(extdisplay_setup_line(&s, long_name, NULL, 0) == EXTDISPLAY_SETUP_EV_TRUST && strlen(s.trust.name) == 64);
    /* While releasing, the window's lines are still checked but not shown. */
    extdisplay_setup_init(&s, -1);
    s.state = EXTDISPLAY_SETUP_RELEASING;
    s.trust = (struct extdisplay_trust){ .kind = TRUST_CODE, .state = TRUST_OPEN, .slot = -1 };
    CHECK(extdisplay_setup_line(&s, "pair closed lan-off", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE && s.trust.state == TRUST_IDLE);
}

/* This computer's picture on a paired computer (a view), beside a display
 * session: its lines change neither the lobby nor how the session ended. */
static void views(void)
{
    int sv[2], pair[2];
    char unused;
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    CHECK(channel(sv) == 0);
    if (failures) return;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    CHECK(s.viewer_slot == -1 && s.send == EXTDISPLAY_SEND_UNASKED && !s.views);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SEND_ON, -1) == 0 && !strcmp(request(sv[1]), "send on"));
    /* No such view: refused here, nothing sent, the channel stays. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_VIEWER_DROP, 3) == -1 && !*request(sv[1]) &&
          s.state == EXTDISPLAY_SETUP_IDLE);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_VIEWER_DROP, -1) == -1 &&
          extdisplay_setup_request(&s, EXTDISPLAY_SETUP_VIEWER_DROP, EXTDISPLAY_BROKER_SLOTS) == -1);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_LAN_START, -1) == 0 && !strcmp(request(sv[1]), "lan start"));
    CHECK(extdisplay_setup_line(&s, "lan listening eth0", NULL, 0) == EXTDISPLAY_SETUP_EV_LAN);
    CHECK(extdisplay_setup_line(&s, "candidate 0 lan " HOST_A " Office Host", NULL, 0) == EXTDISPLAY_SETUP_EV_CANDIDATE);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 0) == 0 && !strcmp(request(sv[1]), "choose 0"));
    CHECK(stream_pair(pair) == 0);
    CHECK(extdisplay_setup_line(&s, "paired", &pair[1], 1) == EXTDISPLAY_SETUP_EV_PAIRED && s.lobby == LOBBY_PAIRED);
    close(pair[0]);
    close(pair[1]);

    CHECK(stream_pair(pair) == 0);
    CHECK(reply_len(sv[1], "viewer 3 wlan " HOST_B " Lab Host", strlen("viewer 3 wlan " HOST_B " Lab Host"), &pair[1], 1) == 0);
    close(pair[1]);
    CHECK(extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_VIEWER && s.viewer_slot == 3 && s.views == 1u << 3);
    CHECK(s.viewer.link == EXTDISPLAY_LINK_WLAN && !strcmp(s.viewer.peer_id, HOST_B) && !strcmp(s.viewer.name, "Lab Host"));
    CHECK(s.stream >= 0 && fcntl(s.stream, F_GETFD) == FD_CLOEXEC);
    CHECK(s.lobby == LOBBY_PAIRED && s.active_slot == 0 && s.candidate_slot == 0 && !s.candidates[3].link &&
          s.lan == EXTDISPLAY_LAN_LISTENING && s.state == EXTDISPLAY_SETUP_IDLE);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_VIEWER_DROP, 3) == 0 && !strcmp(request(sv[1]), "viewer-drop 3"));
    if (s.stream >= 0) close(s.stream);
    close(pair[0]);
    /* The session ends, then the view: the session's late release is still found. */
    CHECK(extdisplay_setup_line(&s, "session-ended 0 peer-closed", NULL, 0) == EXTDISPLAY_SETUP_EV_SESSION_ENDED);
    CHECK(extdisplay_setup_line(&s, "viewer-ended 3 replaced", NULL, 0) == EXTDISPLAY_SETUP_EV_VIEWER_ENDED &&
          s.viewer_slot == 3 && !s.views && !strcmp(s.session_reason, "replaced") && s.lobby == LOBBY_WAITING);
    CHECK(extdisplay_auto_release(&a, &s, 0) == 0 && a.n_excluded == 1 && !strcmp(s.session_reason, "released"));
    CHECK(extdisplay_auto_release(&a, &s, 0) == 0 && a.n_excluded == 1);

    /* A view that crossed "send off" is not taken; its end report still comes. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SEND_OFF, -1) == 0 && !strcmp(request(sv[1]), "send off"));
    CHECK(stream_pair(pair) == 0);
    CHECK(extdisplay_setup_line(&s, "viewer 4 lan " HOST_A " Office Host", &pair[1], 1) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(recv(pair[0], &unused, 1, MSG_DONTWAIT) == 0);
    close(pair[0]);
    CHECK(extdisplay_setup_line(&s, "viewer-ended 4 off", NULL, 0) == EXTDISPLAY_SETUP_EV_VIEWER_ENDED && !s.views);
    /* The same once the client releases the broker. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SEND_ON, -1) == 0 &&
          extdisplay_setup_request(&s, EXTDISPLAY_SETUP_RELEASE, -1) == 0);
    CHECK(stream_pair(pair) == 0);
    CHECK(extdisplay_setup_line(&s, "viewer 5 lan " HOST_A " Office Host", &pair[1], 1) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(recv(pair[0], &unused, 1, MSG_DONTWAIT) == 0);
    close(pair[0]);
    CHECK(extdisplay_setup_line(&s, "viewer-ended 5 error", NULL, 0) == EXTDISPLAY_SETUP_EV_NONE);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SEND_ON, -1) == -1); /* nothing after release */
    free(a.excluded);
    close(sv[0]);
    close(sv[1]);
}

static void bad_view_lines(void)
{
    static const struct { const char *line; int stream; } bad[] = {
        { "viewer 5 lan " HOST_B " Lab Host", 0 },         /* no stream */
        { "viewer 5 lan " HOST_B, 1 },                     /* no name */
        { "viewer 5 lan nothex0123456789 Lab Host", 1 },
        { "viewer 5 cable " HOST_B " Lab Host", 1 },       /* the cable is not ready */
        { "viewer 5 cable session", 1 },                   /* the session code never views */
        { "viewer 16 lan " HOST_B " Lab Host", 1 },
        { "viewer 0 lan " HOST_B " Lab Host", 1 },         /* a display candidate's slot */
        { "viewer 3 lan " HOST_B " Lab Host", 1 },         /* a view is open there */
        { "candidate 3 lan " HOST_B " Lab Host", 0 },
        { "viewer-ended 5 released", 0 }, { "viewer-ended 3 bogus", 0 }, { "viewer-ended 3", 0 },
        { "viewer-ended 3 released", 1 },
    };
    struct extdisplay_setup s;
    int pair[2];
    for (size_t i = 0; i <= sizeof bad / sizeof bad[0]; i++) {
        int unasked = i == sizeof bad / sizeof bad[0]; /* a viewer before "send on" */
        extdisplay_setup_init(&s, -1);
        s.lobby = LOBBY_WAITING;
        s.lan = EXTDISPLAY_LAN_LISTENING;
        s.lan_listening = s.lan_requested = 1;
        s.candidates[0].link = EXTDISPLAY_LINK_LAN;
        s.send = unasked ? EXTDISPLAY_SEND_UNASKED : EXTDISPLAY_SEND_TAKING;
        s.views = 1u << 3;
        const char *line = unasked ? "viewer 5 lan " HOST_B " Lab Host" : bad[i].line;
        int stream = unasked || bad[i].stream;
        CHECK(stream_pair(pair) == 0);
        CHECK(extdisplay_setup_line(&s, line, &pair[1], stream) == EXTDISPLAY_SETUP_EV_BROKEN);
        if (s.state != EXTDISPLAY_SETUP_BROKEN) printf("  accepted: %s\n", line);
        CHECK(!stream || fcntl(pair[1], F_GETFD) == -1); /* the stream does not leak */
        if (!stream) close(pair[1]);
        close(pair[0]);
    }
}

/* The viewer line of a slot with its stream; the event it makes, the policy told. */
static enum extdisplay_setup_event viewer(struct extdisplay_auto *a, struct extdisplay_setup *s, const char *line, double now)
{
    int pair[2];
    CHECK(stream_pair(pair) == 0);
    enum extdisplay_setup_event ev = extdisplay_setup_line(s, line, &pair[1], 1);
    if (ev == EXTDISPLAY_SETUP_EV_PAIRED) {
        CHECK(s->stream >= 0 && fcntl(s->stream, F_GETFD) == FD_CLOEXEC);
        close(s->stream);
        s->stream = -1;
    }
    close(pair[0]);
    extdisplay_auto_on_event(a, s, ev, now);
    return ev;
}

/* "send now": the lobby, its countdown, the default and the exclusions are for
 * views, a chosen host's one by one; the cable's session code only pairs. */
static void send_now(void)
{
    int sv[2];
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    CHECK(channel(sv) == 0);
    if (failures) return;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    s.lan_wired = a.paired_only = 1;
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_SEND_NOW, -1) == 0 && !strcmp(request(sv[1]), "send now"));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_LAN_START, -1) == 0 && !strcmp(request(sv[1]), "lan start wired"));
    auto_reply(&a, &s, "waiting", EXTDISPLAY_SETUP_EV_PROGRESS, 0); /* the last broker is still ending */
    CHECK(s.waiting && s.lan == EXTDISPLAY_LAN_STARTING);
    auto_reply(&a, &s, "host peer Office Host", EXTDISPLAY_SETUP_EV_NONE, 1);
    CHECK(!s.waiting);
    auto_reply(&a, &s, "lan listening eth0", EXTDISPLAY_SETUP_EV_LAN, 1);
    auto_reply(&a, &s, "candidate 0 lan " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 1);
    CHECK(extdisplay_auto_step(&a, &s, 1) == 1 && a.countdown.slot == 0 && !*request(sv[1]));
    auto_request(&a, &s, sv[1], 1 + EXTDISPLAY_CHOOSE_SECONDS_DEFAULT, "choose 0");
    CHECK(viewer(&a, &s, "viewer 0 lan " HOST_A " Office Host", 5) == EXTDISPLAY_SETUP_EV_PAIRED);
    CHECK(s.lobby == LOBBY_PAIRED && s.active_slot == 0 && s.viewer_slot == 0 && s.views == 1u && s.pending_slot == -1);

    /* Another one waits; the person moves the picture there. */
    auto_reply(&a, &s, "candidate 1 lan " HOST_B " Lab Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 6);
    auto_request(&a, &s, sv[1], 60, "");
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 0) == -1 && !*request(sv[1]));
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 1) == 0 && !strcmp(request(sv[1]), "choose 1"));
    auto_reply(&a, &s, "viewer-ended 0 replaced", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 61);
    CHECK(s.lobby == LOBBY_WAITING && !s.views && s.viewer_slot == 0 && !s.candidates[0].link && !s.handoff);
    CHECK(a.n_excluded == 1 && !strcmp(a.excluded[0], HOST_A));
    CHECK(viewer(&a, &s, "viewer 1 lan " HOST_B " Lab Host", 61) == EXTDISPLAY_SETUP_EV_PAIRED && s.views == 1u << 1);
    auto_reply(&a, &s, "candidate 0 lan " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 62);
    auto_request(&a, &s, sv[1], 90, ""); /* it dials again and waits */

    /* The person picks the first again, which is excluded no more; with a new window it takes its own place. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 0) == 0 && !strcmp(request(sv[1]), "choose 0"));
    auto_reply(&a, &s, "viewer-ended 1 replaced", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 90);
    CHECK(viewer(&a, &s, "viewer 0 lan " HOST_A " Office Host", 90) == EXTDISPLAY_SETUP_EV_PAIRED &&
          a.n_excluded == 1 && !strcmp(a.excluded[0], HOST_B));
    auto_reply(&a, &s, "candidate 5 lan " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 90);
    auto_request(&a, &s, sv[1], 90, "choose 5");
    auto_reply(&a, &s, "viewer-ended 0 replaced", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 90);
    CHECK(s.handoff && a.n_excluded == 1);
    CHECK(viewer(&a, &s, "viewer 5 lan " HOST_A " Office Host", 90) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == 5);

    /* A guest on the cable is no reason to move the picture, and cannot have it. */
    s.cable_ready = 1;
    auto_reply(&a, &s, "candidate 3 cable session", EXTDISPLAY_SETUP_EV_CANDIDATE, 91);
    auto_request(&a, &s, sv[1], 100, "");
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_CHOOSE, 3) == -1 && s.state != EXTDISPLAY_SETUP_BROKEN);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER, 3) == 0 && !strcmp(request(sv[1]), "remember 3"));
    auto_reply(&a, &s, "remember name 3 New Host", EXTDISPLAY_SETUP_EV_TRUST, 101);
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_REMEMBER_ACCEPT, -1) == 0 && !strcmp(request(sv[1]), "remember accept 3"));
    auto_reply(&a, &s, "remember saved 3 " HOST_C " New Host", EXTDISPLAY_SETUP_EV_TRUST, 102);
    CHECK(s.host_count == 2 && !strcmp(s.hosts[1], "New Host"));
    auto_request(&a, &s, sv[1], 103, "");
    auto_reply(&a, &s, "candidate-gone 3", EXTDISPLAY_SETUP_EV_CANDIDATES, 104);

    /* The viewer's own better link moves the view; nobody is excluded for it. */
    auto_reply(&a, &s, "candidate 4 cable " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 105);
    auto_request(&a, &s, sv[1], 105, "choose 4");
    auto_reply(&a, &s, "viewer-ended 5 replaced", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 105);
    CHECK(s.handoff && a.n_excluded == 1);
    CHECK(viewer(&a, &s, "viewer 4 cable " HOST_A " Office Host", 105) == EXTDISPLAY_SETUP_EV_PAIRED && s.active_slot == 4);

    /* An engine that cannot run ends its view; its host is not tried again at once. */
    CHECK(extdisplay_setup_request(&s, EXTDISPLAY_SETUP_VIEWER_DROP, 4) == 0 && !strcmp(request(sv[1]), "viewer-drop 4"));
    auto_reply(&a, &s, "viewer-ended 4 released", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 106);
    CHECK(a.n_excluded == 2 && !a.last[0]);
    auto_reply(&a, &s, "candidate 4 cable " HOST_A " Office Host", EXTDISPLAY_SETUP_EV_CANDIDATE, 107);
    auto_request(&a, &s, sv[1], 107, "");
    auto_request(&a, &s, sv[1], 106 + EXTDISPLAY_SETUP_GRACE_SECONDS, "choose 4");
    auto_reply(&a, &s, "candidate-gone 4", EXTDISPLAY_SETUP_EV_CANDIDATES, 117);

    /* Listening stopped and resumed keeps its kind. */
    s.cable_ready = 0;
    extdisplay_auto_wait(&a, &s, EXTDISPLAY_WAIT_PAUSE);
    CHECK(!strcmp(request(sv[1]), "lan stop"));
    auto_reply(&a, &s, "lan off", EXTDISPLAY_SETUP_EV_LAN, 107);
    extdisplay_auto_wait(&a, &s, EXTDISPLAY_WAIT_RESUME);
    auto_request(&a, &s, sv[1], 108, "snapshot");
    CHECK(!strcmp(request(sv[1]), "lan start wired") && s.send == EXTDISPLAY_SEND_NOW);
    free(a.excluded);

    /* What ends the channel: a view nobody chose, a display session, an end of no view. */
    static const struct { const char *line; int stream; } bad[] = {
        { "viewer 1 lan " HOST_B " Lab Host", 1 }, { "viewer 5 lan " HOST_B " Lab Host", 1 }, { "paired", 1 },
        { "viewer-ended 1 replaced", 0 }, { "session-ended 0 replaced", 0 },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int pair[2];
        extdisplay_setup_init(&s, -1);
        s.send = EXTDISPLAY_SEND_NOW;
        s.lobby = i < 4 ? LOBBY_WAITING : LOBBY_PAIRED;
        s.lan_listening = 1;
        s.candidates[0] = s.candidates[1] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_A };
        if (i < 4) s.pending_slot = 0;
        else s.active_slot = 0, s.views = 1u;
        CHECK(stream_pair(pair) == 0);
        CHECK(extdisplay_setup_line(&s, bad[i].line, &pair[1], bad[i].stream) == EXTDISPLAY_SETUP_EV_BROKEN);
        if (!bad[i].stream) close(pair[1]);
        close(pair[0]);
    }
    close(sv[0]);
    close(sv[1]);
}

/* The person's choice of a slot, from the command to its view. */
static void pick(struct extdisplay_auto *a, struct extdisplay_setup *s, int broker, int slot, const char *view, double now)
{
    char line[64];
    snprintf(line, sizeof line, "choose %d", slot);
    CHECK(extdisplay_setup_request(s, EXTDISPLAY_SETUP_CHOOSE, slot) == 0 && !strcmp(request(broker), line));
    if (s->active_slot >= 0) {
        snprintf(line, sizeof line, "viewer-ended %d replaced", s->active_slot);
        auto_reply(a, s, line, EXTDISPLAY_SETUP_EV_SESSION_ENDED, now);
    }
    CHECK(viewer(a, s, view, now) == EXTDISPLAY_SETUP_EV_PAIRED && s->active_slot == slot);
}

/* Two viewers and no default: whose view was cut off has it again at once, and
 * the one that gave way to the other has it again when that has left. */
static void view_again(void)
{
    static const char *const cut_off[] = { "viewer-ended 0 peer-closed", "viewer-ended 0 error" };
#define A_LAN(slot) #slot " lan " HOST_A " Office Host"
#define A_CABLE(slot) #slot " cable " HOST_A " Office Host"
#define B_LAN(slot) #slot " lan " HOST_B " Lab Host"
    int sv[2];
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    CHECK(channel(sv) == 0);
    if (failures) return;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    s.send = EXTDISPLAY_SEND_NOW;
    s.lobby = LOBBY_WAITING;
    a.paired_only = s.cable_ready = s.lan_listening = 1;
    auto_reply(&a, &s, "candidate " A_LAN(0), EXTDISPLAY_SETUP_EV_CANDIDATE, 1);
    auto_reply(&a, &s, "candidate " B_LAN(1), EXTDISPLAY_SETUP_EV_CANDIDATE, 1);
    auto_request(&a, &s, sv[1], 10, ""); /* the person decides */
    pick(&a, &s, sv[1], 0, "viewer " A_LAN(0), 10);
    for (int i = 0; i < 2; i++) {
        double now = 20 + i;
        auto_reply(&a, &s, cut_off[i], EXTDISPLAY_SETUP_EV_SESSION_ENDED, now);
        auto_request(&a, &s, sv[1], now, "");
        auto_reply(&a, &s, "candidate " A_LAN(0), EXTDISPLAY_SETUP_EV_CANDIDATE, now + 0.3);
        auto_request(&a, &s, sv[1], now + 0.3, "choose 0");
        CHECK(viewer(&a, &s, "viewer " A_LAN(0), now + 0.4) == EXTDISPLAY_SETUP_EV_PAIRED && !a.last[0]);
    }

    /* B is picked and keeps it, also when A comes by the better link, and when its own is cut off. */
    pick(&a, &s, sv[1], 1, "viewer " B_LAN(1), 30);
    auto_reply(&a, &s, "candidate " A_CABLE(3), EXTDISPLAY_SETUP_EV_CANDIDATE, 30);
    auto_request(&a, &s, sv[1], 30, "");
    auto_reply(&a, &s, "viewer-ended 1 peer-closed", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 31);
    auto_request(&a, &s, sv[1], 31, "");
    auto_reply(&a, &s, "candidate " B_LAN(1), EXTDISPLAY_SETUP_EV_CANDIDATE, 31.3);
    auto_request(&a, &s, sv[1], 31.3, "choose 1");
    CHECK(viewer(&a, &s, "viewer " B_LAN(1), 31.4) == EXTDISPLAY_SETUP_EV_PAIRED && a.n_excluded == 1);

    /* It leaves for good: A comes back. */
    auto_reply(&a, &s, "viewer-ended 1 peer-closed", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 40);
    auto_request(&a, &s, sv[1], 49.9, "");
    auto_request(&a, &s, sv[1], 40 + EXTDISPLAY_SETUP_GRACE_SECONDS, "choose 3");
    CHECK(viewer(&a, &s, "viewer " A_CABLE(3), 50) == EXTDISPLAY_SETUP_EV_PAIRED && !a.n_excluded);

    /* Picked again after B, A is excluded no more: its cable out and in, it is
     * chosen, even if B has it by then. */
    auto_reply(&a, &s, "candidate " B_LAN(1), EXTDISPLAY_SETUP_EV_CANDIDATE, 51);
    auto_request(&a, &s, sv[1], 51, "");
    pick(&a, &s, sv[1], 1, "viewer " B_LAN(1), 52);
    auto_reply(&a, &s, "candidate " A_CABLE(3), EXTDISPLAY_SETUP_EV_CANDIDATE, 52);
    auto_request(&a, &s, sv[1], 52, "");
    pick(&a, &s, sv[1], 3, "viewer " A_CABLE(3), 53);
    auto_reply(&a, &s, "candidate " B_LAN(1), EXTDISPLAY_SETUP_EV_CANDIDATE, 53);
    auto_reply(&a, &s, "viewer-ended 3 peer-closed", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 60);
    auto_request(&a, &s, sv[1], 61, "");
    auto_reply(&a, &s, "candidate " A_CABLE(3), EXTDISPLAY_SETUP_EV_CANDIDATE, 65);
    auto_request(&a, &s, sv[1], 65, "choose 3");
    CHECK(viewer(&a, &s, "viewer " A_CABLE(3), 65) == EXTDISPLAY_SETUP_EV_PAIRED);
    auto_reply(&a, &s, "viewer-ended 3 peer-closed", EXTDISPLAY_SETUP_EV_SESSION_ENDED, 70);
    auto_request(&a, &s, sv[1], 70 + EXTDISPLAY_SETUP_GRACE_SECONDS, "choose 1");
    CHECK(viewer(&a, &s, "viewer " B_LAN(1), 80) == EXTDISPLAY_SETUP_EV_PAIRED && !a.n_excluded);
    auto_reply(&a, &s, "candidate " A_CABLE(3), EXTDISPLAY_SETUP_EV_CANDIDATE, 85);
    auto_request(&a, &s, sv[1], 85, "choose 3");
#undef A_LAN
#undef A_CABLE
#undef B_LAN
    free(a.excluded);
    close(sv[0]);
    close(sv[1]);
}

/* Running on in the background, the frontend shows nobody by itself; back on
 * a screen, the countdown starts where the person sees it. */
static void hidden_policy(void)
{
    int sv[2];
    struct extdisplay_setup s;
    struct extdisplay_auto a;
    CHECK(channel(sv) == 0);
    if (failures) return;
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_auto_init(&a);
    s.lobby = LOBBY_WAITING;
    s.lan_listening = 1;
    extdisplay_auto_shown(&a, &s, 0, 1);
    s.candidates[1] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_A, .name = "Office Host", .seen_at = 1 };
    CHECK(extdisplay_auto_step(&a, &s, 100) == 0 && a.countdown.slot == -1 && !*request(sv[1]));
    s.candidates[1].requested = 1; /* not even one that asks to take over */
    CHECK(extdisplay_auto_step(&a, &s, 100) == 0 && !*request(sv[1]));
    s.candidates[1].requested = 0;
    extdisplay_auto_shown(&a, &s, 1, 200);
    CHECK(extdisplay_auto_step(&a, &s, 200) == 1 && a.countdown.slot == 1 &&
          a.countdown.deadline == 200 + EXTDISPLAY_CHOOSE_SECONDS_DEFAULT && !*request(sv[1]));
    extdisplay_auto_shown(&a, &s, 1, 201); /* shown all along: the countdown goes on */
    CHECK(s.candidates[1].seen_at == 200);
    CHECK(extdisplay_auto_step(&a, &s, 200 + EXTDISPLAY_CHOOSE_SECONDS_DEFAULT) == 1 && !strcmp(request(sv[1]), "choose 1"));
    close(sv[0]);
    close(sv[1]);
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--control-fd") == 0 && strcmp(argv[2], "3") == 0) return stub();
    flow();
    automatic_flow();
    scan_recovery();
    preparation_recovery();
    manual_and_auth_refusals();
    carrier_lost_hotplug();
    cancelled();
    released();
    errors_and_eof();
    crossing();
    refusals();
    framing();
    lobby_flow();
    bad_lobby_lines();
    lan_lobby();
    bad_lan_lines();
    rank_lobby();
    lobby_policy();
    guest_policy();
    rank_policy();
    pairing_window();
    remember_guest();
    bad_trust_lines();
    views();
    bad_view_lines();
    send_now();
    view_again();
    hidden_policy();
    spawned(argv[0]);
    printf("%s: extdisplay pairing client against a stub broker\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
