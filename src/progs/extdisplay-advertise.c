/* A keyless, IPv6-only Avahi-core responder on selected interfaces in one namespace.
 * No daemon, D-Bus, system hostname, unicast DNS or reflector is involved.
 * Only DNS-SD values, never persistent PSKs, arrive on the private fd. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <net/if.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#define EXTDISPLAY_BROKER_NO_OPENSSL
#include "extdisplay-discovery.h"
#include "config.h"
#include "sandbox.h"
#include "session.h"
#include <linux/seccomp.h>
#include <avahi-common/address.h>
#include <avahi-common/malloc.h>
#include <avahi-common/simple-watch.h>
#include <avahi-common/timeval.h>
#include <avahi-core/core.h>
#include <avahi-core/log.h>
#include <avahi-core/publish.h>

#define STATUS 3

static AvahiSimplePoll *loop;
static AvahiSEntryGroup *group;
static int failed, established, sandboxed, stopping, port_count;
/* Index 1 is for wireless interfaces: their own instance and host name, so
 * that on a segment a wired and a wireless interface both reach, each name
 * resolves to one TXT and one address. One shared name would be one record
 * set whose TXT and address flip with the last announcement (mDNS cache
 * flush), and no sender could tell wired from wireless. */
static char service_name[2][40], host_name[2][48];
static struct extdisplay_discovery_offer offer;
static struct { int index, wireless; const char *name; AvahiAddress address; } ports[EXTDISPLAY_BROKER_LAN_MAX];

static void quiet_log(AvahiLogLevel level, const char *text) { (void)level; (void)text; }

static void group_event(AvahiServer *s, AvahiSEntryGroup *g, AvahiEntryGroupState state, void *userdata)
{
    (void)s; (void)g; (void)userdata;
    if (state == AVAHI_ENTRY_GROUP_ESTABLISHED) {
        established = 1;
        failed |= sandboxed && send(STATUS, "ready", 5, MSG_NOSIGNAL) != 5;
    } else failed |= state == AVAHI_ENTRY_GROUP_COLLISION || state == AVAHI_ENTRY_GROUP_FAILURE;
}

static void server_event(AvahiServer *s, AvahiServerState state, void *userdata)
{
    (void)userdata;
    failed |= state == AVAHI_SERVER_FAILURE || state == AVAHI_SERVER_COLLISION;
    if (failed || state != AVAHI_SERVER_RUNNING || group) return;
    char nonce[3 + 2 * EXTDISPLAY_BROKER_NONCE_BYTES] = "n=", code[5 + EXTDISPLAY_BROKER_CODE_TEXT] = "code=";
    char tags[EXTDISPLAY_DISCOVERY_TAG_KEYS][4 + EXTDISPLAY_DISCOVERY_TAGS_PER_KEY * EXTDISPLAY_BROKER_TAG_HEX_LEN] = {{ 0 }};
    char name[5 + EXTDISPLAY_BROKER_HOST_NAME] = "name=", does[2 + sizeof offer.does] = "o=";
    base_hex_encode(offer.nonce, sizeof offer.nonce, nonce + 2);
    memcpy(code + 5, offer.code, sizeof offer.code);
    memcpy(name + 5, offer.name, sizeof offer.name);
    memcpy(does + 2, offer.does, sizeof offer.does);
    for (unsigned i = 0; i < offer.count; i += EXTDISPLAY_DISCOVERY_TAGS_PER_KEY) {
        unsigned slot = i / EXTDISPLAY_DISCOVERY_TAGS_PER_KEY, count = offer.count - i;
        if (count > EXTDISPLAY_DISCOVERY_TAGS_PER_KEY) count = EXTDISPLAY_DISCOVERY_TAGS_PER_KEY;
        memcpy(tags[slot], "t0=", 3);
        tags[slot][1] += slot;
        base_hex_encode((const unsigned char *)&offer.tags + i * EXTDISPLAY_BROKER_TAG_BYTES,
                        count * EXTDISPLAY_BROKER_TAG_BYTES, tags[slot] + 3);
    }
    /* The last value is only in txt[1], the wireless interfaces' record. */
    const char *const values[] = { EXTDISPLAY_DISCOVERY_VERSION, nonce, tags[0], tags[1], tags[2], offer.code[0] ? code : "",
                                   offer.pair ? "pair=1" : "", offer.pair ? name : "", offer.does[0] ? does : "",
                                   EXTDISPLAY_DISCOVERY_WIRELESS };
    const size_t n_values = sizeof values / sizeof values[0];
    AvahiStringList *txt[2] = { NULL, NULL };
    int used[2] = { 0, 0 };
    for (int i = 0; i < port_count; i++) used[ports[i].wireless] = 1;
    for (int w = 0; w < 2 && !failed; w++) {
        for (size_t i = 0; used[w] && i < n_values - !w; i++) {
            if (!values[i][0]) continue;
            AvahiStringList *next = avahi_string_list_add(txt[w], values[i]);
            if (!next) { failed = 1; break; }
            txt[w] = next;
        }
    }
    explicit_bzero(offer.code, sizeof offer.code);
    explicit_bzero(code, sizeof code);
    group = avahi_s_entry_group_new(s, group_event, NULL);
    failed |= !group;
    for (int i = 0; i < port_count && !failed; i++) {
        int w = ports[i].wireless;
        failed |= !txt[w] ||
                  avahi_server_add_address(s, group, ports[i].index, AVAHI_PROTO_INET6, 0, host_name[w], &ports[i].address) < 0 ||
                  avahi_server_add_service_strlst(s, group, ports[i].index, AVAHI_PROTO_INET6, AVAHI_PUBLISH_NO_COOKIE,
                                                  service_name[w], EXTDISPLAY_DISCOVERY_SERVICE, "local", host_name[w],
                                                  EXTDISPLAY_BROKER_PORT, txt[w]) < 0;
    }
    if (!failed && avahi_s_entry_group_commit(group) < 0) failed = 1;
    avahi_string_list_free(txt[0]);
    avahi_string_list_free(txt[1]);
}

static void owner_event(AvahiWatch *watch, int fd, AvahiWatchEvent events, void *userdata)
{
    char byte;
    (void)watch; (void)events; (void)userdata;
    /* A byte or EOF asks the responder to withdraw its records. */
    if (recv(fd, &byte, 1, MSG_DONTWAIT) >= 0 || errno != EAGAIN) stopping = 1;
}

static void goodbye_done(AvahiTimeout *timeout, void *userdata) { (void)timeout; (void)userdata; avahi_simple_poll_quit(loop); }

int main(int argc, char **argv)
{
    uid_t uid = 0;
    gid_t gid = 0;
    /* --status-fd 3 OWNER, then IFINDEX IFNAME LINKLOCAL wired|wireless per interface. */
    if (argc < 8 || argc > 4 + 4 * EXTDISPLAY_BROKER_LAN_MAX || (argc - 4) % 4 ||
        strcmp(argv[1], "--status-fd") || strcmp(argv[2], "3")) return 78;
    port_count = (argc - 4) / 4;
    int any_wireless = 0;
    pid_t parent = getppid();
    char *end;
    errno = 0;
    long owner = strtol(argv[3], &end, 10);
    if (errno || *end || owner <= 0 || owner != parent || geteuid() != 0 ||
        !base_socket_is(STATUS, AF_UNIX, SOCK_SEQPACKET) || base_sandbox_nobody(&uid, &gid) < 0) return 78;
    for (int i = 0; i < port_count; i++) {
        struct in6_addr ip;
        int at = 4 + 4*i;
        const char *ifname = argv[at + 1];
        errno = 0;
        long idx = strtol(argv[at], &end, 10);
        if (errno || *end || idx <= 0 || idx > INT_MAX || strlen(ifname) >= IFNAMSIZ ||
            if_nametoindex(ifname) != (unsigned)idx || inet_pton(AF_INET6, argv[at + 2], &ip) != 1 ||
            !IN6_IS_ADDR_LINKLOCAL(&ip) || (strcmp(argv[at + 3], "wired") && strcmp(argv[at + 3], "wireless"))) return 78;
        for (int j = 0; j < i; j++) if (ports[j].index == idx) return 78;
        ports[i].index = (int)idx;
        ports[i].wireless = !strcmp(argv[at + 3], "wireless");
        any_wireless |= ports[i].wireless;
        ports[i].name = ifname;
        ports[i].address.proto = AVAHI_PROTO_INET6;
        memcpy(&ports[i].address.data.ipv6, &ip, sizeof ip);
    }
    if (syscall(SYS_close_range, 4, ~0U, 0) < 0 ||
        recv(STATUS, &offer, sizeof offer, MSG_TRUNC) != (ssize_t)sizeof offer || offer.count > EXTDISPLAY_BROKER_MAX_PEERS ||
        offer.code[sizeof offer.code - 1] || ((port_count > 1 || any_wireless) && offer.code[0])) return 78;
    /* A pairing offer is the LAN's (never with a code) and names the receiver. */
    if (offer.pair > 1 || offer.name[sizeof offer.name - 1] || (offer.pair && offer.code[0]) ||
        !offer.pair != !offer.name[0]) return 78;
    if (offer.does[sizeof offer.does - 1] || (offer.does[0] && strcmp(offer.does, EXTDISPLAY_DISCOVERY_DOES_BOTH) &&
                                              strcmp(offer.does, EXTDISPLAY_DISCOVERY_DOES_NOW))) return 78;
    for (size_t i = 0; offer.name[i]; i++)
        if (offer.name[i] < 0x20 || offer.name[i] > 0x7e) return 78;
    for (size_t i = 0; offer.code[0] && i < sizeof offer.code - 1; i++) {
        unsigned char c = offer.code[i];
        const char *allowed = i % (EXTDISPLAY_BROKER_CODE_GROUP + 1) == EXTDISPLAY_BROKER_CODE_GROUP
            ? "-" : i == sizeof offer.code - 2 ? "AEIMQUY4" : "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
        if (!c || !strchr(allowed, c)) return 78;
    }
    /* The wireless name's token is the offer's complemented: as random,
     * and kept across a restart with the same offer, like the wired one. */
    for (int w = 0; w < 2; w++) {
        unsigned char token[sizeof offer.instance];
        for (size_t i = 0; i < sizeof token; i++) token[i] = w ? (unsigned char)~offer.instance[i] : offer.instance[i];
        memcpy(service_name[w], "LOCachy-", sizeof "LOCachy-");
        base_hex_encode(token, sizeof token, service_name[w] + sizeof "LOCachy-" - 1);
        snprintf(host_name[w], sizeof host_name[w], "%s.local", service_name[w]);
    }
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    signal(SIGPIPE, SIG_IGN);
    if (base_sandbox_drop(uid, gid, parent) < 0) return 78;
    avahi_set_log_function(quiet_log);
    loop = avahi_simple_poll_new();
    if (!loop) return 78;
    const AvahiPoll *api = avahi_simple_poll_get(loop);
    AvahiWatch *watch = api->watch_new(api, STATUS, AVAHI_WATCH_IN | AVAHI_WATCH_HUP | AVAHI_WATCH_ERR,
                                       owner_event, NULL);
    AvahiServerConfig config;
    avahi_server_config_init(&config);
    avahi_free(config.host_name);
    config.host_name = avahi_strdup(service_name[0]);
    config.use_ipv4 = 0;
    config.use_ipv6 = 1;
    int all_interfaces = 1;
    for (int i = 0; i < port_count; i++) {
        AvahiStringList *next = avahi_string_list_add(config.allow_interfaces, ports[i].name);
        if (!next) { all_interfaces = 0; break; }
        config.allow_interfaces = next;
    }
    config.publish_addresses = config.publish_hinfo = config.publish_workstation = config.publish_domain = 0;
    config.enable_reflector = config.enable_wide_area = 0;
    config.publish_a_on_ipv6 = config.publish_aaaa_on_ipv4 = 0;
    config.n_cache_entries_max = 32;
    config.ratelimit_interval = 1000000;
    config.ratelimit_burst = 50;
    int error;
    AvahiServer *server = watch && config.host_name && all_interfaces
        ? avahi_server_new(api, &config, server_event, NULL, &error) : NULL;
    avahi_server_config_free(&config);
    if (!server || failed) return 78;
    {
        const struct base_sandbox_limits lim = { .as = 128ul << 20, .nofile = 64 };
#define ALLOW(call) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_##call, 0, 1), \
                    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
        struct sock_filter filter[] = {
            /* Avahi asks the pending UDP datagram size before recvmsg. No other
             * ioctl is needed, especially no network configuration operation. */
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_ioctl, 0, 4),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, FIONREAD, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
            ALLOW(read), ALLOW(write), ALLOW(close), ALLOW(recvfrom), ALLOW(sendto),
            ALLOW(recvmsg), ALLOW(sendmsg), ALLOW(ppoll),
#ifdef SYS_poll
            ALLOW(poll),
#endif
            ALLOW(clock_gettime), ALLOW(gettimeofday), ALLOW(getrandom),
            ALLOW(mmap), ALLOW(mprotect), ALLOW(munmap), ALLOW(mremap), ALLOW(madvise), ALLOW(brk),
            ALLOW(futex), ALLOW(fcntl), ALLOW(getpid), ALLOW(getuid), ALLOW(geteuid),
            ALLOW(getgid), ALLOW(getegid), ALLOW(getsockname), ALLOW(getsockopt), ALLOW(setsockopt),
            ALLOW(rt_sigreturn), ALLOW(rt_sigprocmask), ALLOW(restart_syscall), ALLOW(exit), ALLOW(exit_group),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
        };
#undef ALLOW
        if (base_sandbox_harden(&lim, filter, sizeof filter / sizeof *filter) < 0) return 78;
    }
    sandboxed = 1;
    if (established && send(STATUS, "ready", 5, MSG_NOSIGNAL) != 5) failed = 1;
    while (!failed && !stopping) failed = avahi_simple_poll_iterate(loop, -1) < 0 || failed;
    api->watch_free(watch);
    if (group) {
        avahi_s_entry_group_free(group);
        /* Cleanup can queue more than one immediate timer before the goodbye.
         * Run until a fixed deadline, rather than counting dispatches. */
        if (!failed) {
            struct timeval deadline;
            avahi_elapse_time(&deadline, 200, 0);
            AvahiTimeout *timer = api->timeout_new(api, &deadline, goodbye_done, NULL);
            if (timer) {
                avahi_simple_poll_loop(loop);
                api->timeout_free(timer);
            }
        }
    }
    avahi_server_free(server); /* withdraw any remaining records */
    avahi_simple_poll_free(loop);
    return failed ? 78 : 0;
}
