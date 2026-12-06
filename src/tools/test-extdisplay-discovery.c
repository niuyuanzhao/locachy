/* Real Avahi-core peer and production lifecycle wrapper for namespace tests.
 * No system avahi-daemon is contacted. `lookup IFACE SECONDS` prints one
 * `FOUND ADDRESS PORT CODE` (or '-' for CODE in paired-only mode). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define EXTDISPLAY_BROKER_NO_OPENSSL
#include "extdisplay-broker-protocol.h"
#include "extdisplay-discovery.h"
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <avahi-common/simple-watch.h>
#include <avahi-common/malloc.h>
#include <avahi-core/core.h>
#include <avahi-core/lookup.h>
#include <avahi-core/log.h>

struct browser {
    AvahiServer *server;
    AvahiIfIndex ifindex;
    int lookup, found, removed, invalid;
};

static void quiet(AvahiLogLevel level, const char *text) { (void)level; (void)text; }

/* An advertised pairing code uses the encoder's canonical spelling. */
static int valid_code(const unsigned char *code, size_t n)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    if (n != EXTDISPLAY_BROKER_CODE_TEXT - 1) return 0;
    for (size_t i = 0; i < n; i++) {
        const char *p = memchr(alphabet, code[i], sizeof alphabet - 1);
        if (i % (EXTDISPLAY_BROKER_CODE_GROUP + 1) == EXTDISPLAY_BROKER_CODE_GROUP) {
            if (code[i] != '-') return 0;
        } else if (!p || (i == n - 1 && (p - alphabet) % 4)) {
            return 0;
        }
    }
    return 1;
}

static void resolve(AvahiSServiceResolver *r, AvahiIfIndex interface, AvahiProtocol protocol,
                    AvahiResolverEvent event, const char *name, const char *type, const char *domain,
                    const char *host, const AvahiAddress *address, uint16_t port, AvahiStringList *txt,
                    AvahiLookupResultFlags flags, void *userdata)
{
    (void)type; (void)domain; (void)flags;
    struct browser *peer = userdata;
    if (event == AVAHI_RESOLVER_FOUND && (!peer->lookup || !peer->found)) {
        char ip_text[INET6_ADDRSTRLEN];
        struct in6_addr ip = { 0 };
        if (address && address->proto == AVAHI_PROTO_INET6) memcpy(&ip, &address->data.ipv6, sizeof ip);
        int count = 0, pv = 0, extended = 0, pair = 0, code_count = 0, paired = 0, hostid = 0;
        const unsigned char *code = NULL;
        for (AvahiStringList *item = txt; item; item = avahi_string_list_get_next(item)) {
            size_t n = avahi_string_list_get_size(item);
            const unsigned char *text = avahi_string_list_get_text(item);
            count++;
            pv += n == sizeof "pv=3" - 1 && !memcmp(text, "pv=3", n);
            extended += n == sizeof "extended=1" - 1 && !memcmp(text, "extended=1", n);
            pair += n == sizeof "pair=psk128" - 1 && !memcmp(text, "pair=psk128", n);
            paired += n == sizeof "paired=1" - 1 && !memcmp(text, "paired=1", n);
            if (n > 5 && !memcmp(text, "code=", 5) && valid_code(text + 5, n - 5)) {
                code = text + 5;
                code_count++;
            }
            if (n >= 7 + 16 && n <= 7 + EXTDISPLAY_BROKER_HOST_ID_MAX - 1 && !memcmp(text, "hostid=", 7)) {
                size_t i = 7;
                while (i < n && memchr("0123456789abcdef", text[i], 16)) i++;
                hostid += i == n;
            }
        }
        int valid = interface == peer->ifindex && protocol == AVAHI_PROTO_INET6 && IN6_IS_ADDR_LINKLOCAL(&ip) &&
                    inet_ntop(AF_INET6, &ip, ip_text, sizeof ip_text) && port == EXTDISPLAY_BROKER_PORT &&
                    name && host && !strncmp(name, "LOCachy-", 8) && !strncmp(host, "LOCachy-", 8) &&
                    pv == 1 && extended == 1 && pair == 1 && code_count + paired == 1 && hostid <= 1 && count == 4 + hostid;
        if (peer->lookup) {
            if (valid) {
                peer->found++;
                printf("FOUND %s %u %.*s\n", ip_text, (unsigned)port,
                       code ? EXTDISPLAY_BROKER_CODE_TEXT - 1 : 1, code ? (const char *)code : "-");
            }
        } else {
            static const char expected[] = "AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AA";
            if (!valid || count != 4 || !code || memcmp(code, expected, sizeof expected - 1)) peer->invalid = 1;
            peer->found++;
            printf("FOUND %d %u valid=%d\n", interface, (unsigned)port, !peer->invalid);
        }
        fflush(stdout);
    }
    avahi_s_service_resolver_free(r);
}

static void browse(AvahiSServiceBrowser *b, AvahiIfIndex interface, AvahiProtocol protocol,
                   AvahiBrowserEvent event, const char *name, const char *type, const char *domain,
                   AvahiLookupResultFlags flags, void *userdata)
{
    (void)b; (void)flags;
    struct browser *peer = userdata;
    if (event == AVAHI_BROWSER_NEW) {
        if (!avahi_s_service_resolver_new(peer->server, interface, protocol, name, type, domain,
                                          AVAHI_PROTO_INET6, AVAHI_LOOKUP_USE_MULTICAST, resolve, peer)) peer->invalid = 1;
    } else if (event == AVAHI_BROWSER_REMOVE && !peer->lookup) {
        peer->removed++;
        puts("REMOVED");
        fflush(stdout);
    } else if (event == AVAHI_BROWSER_FAILURE) peer->invalid = 1;
}

static void server_state(AvahiServer *server, AvahiServerState state, void *userdata)
{
    struct browser *peer = userdata;
    if (state == AVAHI_SERVER_FAILURE) peer->invalid = 1;
    (void)server;
}

static int browser(const char *name, int seconds, int lookup)
{
    unsigned index = if_nametoindex(name);
    if (!index || index > INT_MAX) {
        fputs("DNS-SD: interface does not exist\n", stderr);
        return 1;
    }
    struct browser peer = { .ifindex = (AvahiIfIndex)index, .lookup = lookup };
    avahi_set_log_function(quiet);
    AvahiSimplePoll *loop = avahi_simple_poll_new();
    if (!loop) {
        fputs("DNS-SD: cannot create poll loop\n", stderr);
        return 1;
    }
    AvahiServerConfig config;
    avahi_server_config_init(&config);
    config.use_ipv4 = 0;
    config.use_ipv6 = 1;
    config.disable_publishing = 1;
    config.enable_reflector = config.enable_wide_area = 0;
    config.allow_interfaces = avahi_string_list_new(name, NULL);
    peer.server = config.allow_interfaces ? avahi_server_new(avahi_simple_poll_get(loop), &config, server_state, &peer, NULL) : NULL;
    avahi_server_config_free(&config);
    AvahiSServiceBrowser *b = peer.server ? avahi_s_service_browser_new(peer.server, peer.ifindex, AVAHI_PROTO_INET6,
        "_locachy-ext._tcp", "local", AVAHI_LOOKUP_USE_MULTICAST, browse, &peer) : NULL;
    if (b) {
        if (!lookup) {
            puts("BROWSING");
            fflush(stdout);
        }
        struct timespec now = { 0 };
        if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) peer.invalid = 1;
        time_t deadline = now.tv_sec + seconds;
        long fraction = now.tv_nsec;
        while (!peer.invalid && !(lookup && peer.found) &&
               (now.tv_sec < deadline || (now.tv_sec == deadline && now.tv_nsec < fraction))) {
            if (avahi_simple_poll_iterate(loop, 100) < 0 || clock_gettime(CLOCK_MONOTONIC, &now) < 0) peer.invalid = 1;
        }
        avahi_s_service_browser_free(b);
    } else {
        peer.invalid = 1;
    }
    if (peer.server) avahi_server_free(peer.server);
    avahi_simple_poll_free(loop);
    if (lookup) {
        if (peer.found) return 0;
        fputs(peer.invalid ? "DNS-SD: scoped browse failed\n" : "DNS-SD: no valid IPv6 pairing advertisement before timeout\n", stderr);
        return 1;
    }
    printf("RESULT found=%d removed=%d invalid=%d\n", peer.found, peer.removed, peer.invalid);
    return peer.invalid ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && (!strcmp(argv[1], "browse") || !strcmp(argv[1], "lookup"))) {
        char *end;
        errno = 0;
        long seconds = strtol(argv[3], &end, 10);
        if (errno || *end || seconds <= 0 || seconds > INT_MAX) {
            fputs("DNS-SD: timeout must be a positive number of seconds\n", stderr);
            return 2;
        }
        return browser(argv[2], (int)seconds, !strcmp(argv[1], "lookup"));
    }
    if (argc != 5 || strcmp(argv[1], "advertise")) return 2;
    struct in6_addr ip;
    struct extdisplay_discovery d = { .pid = -1, .status = -1 };
    int fd = open(argv[2], O_RDONLY | O_CLOEXEC);
    if (fd < 0 || inet_pton(AF_INET6, argv[4], &ip) != 1 ||
        extdisplay_discovery_start_ex(&d, fd, atoi(argv[3]), "rx", &ip, "AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AA", NULL, 0) < 0) return 1;
    close(fd);
    int ready = 0;
    for (int i = 0; i < 100 && !ready; i++) {
        struct pollfd p = { d.status, POLLIN, 0 };
        if (poll(&p, 1, 100) > 0) ready = extdisplay_discovery_status(&d);
    }
    if (ready != 1) { extdisplay_discovery_stop(&d); return 1; }
    printf("READY %ld\n", (long)d.pid);
    fflush(stdout);
    char byte;
    (void)!read(0, &byte, 1);
    extdisplay_discovery_stop(&d);
    puts("STOPPED");
    return 0;
}
