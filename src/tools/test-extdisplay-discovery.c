/* Real Avahi-core peer and production lifecycle wrapper for namespace tests.
 * No system avahi-daemon is contacted. `lookup IFACE SECONDS` prints one
 * `FOUND ADDRESS PORT CODE NONCE [TAGS...]` (or '-' for an absent code),
 * then `PAIR NAME` while the record carries pair=1, `DOES VALUE` while it
 * carries o, `WIRELESS` while it carries w=1, then `INSTANCE NAME`; `browse`
 * prints that for each one. `advertise NETNS IFINDEX ADDRESS NONCE
 * [--second|--second-wireless IFINDEX ADDRESS] [--does VALUE] [TAGS...]`
 * publishes through the production wrapper. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define EXTDISPLAY_BROKER_NO_OPENSSL
#include "extdisplay-broker-protocol.h"
#include "extdisplay-discovery.h"
#include "config.h"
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
        static const char *const keys[] = { "pv=", "n=", "code=", "t0=", "t1=", "t2=", "pair=", "name=", "w=", "o=" };
        enum { PV, NONCE, CODE, T0, T1, T2, PAIR, NAME, WIRELESS, DOES, KEYS };
        const unsigned char *value[KEYS] = { 0 };
        size_t length[KEYS] = { 0 }, tags = 0;
        int valid = interface == peer->ifindex && protocol == AVAHI_PROTO_INET6 && IN6_IS_ADDR_LINKLOCAL(&ip) &&
                    inet_ntop(AF_INET6, &ip, ip_text, sizeof ip_text) && port == EXTDISPLAY_BROKER_PORT &&
                    name && host && !strncmp(name, "LOCachy-", 8) && !strncmp(host, "LOCachy-", 8);
        for (AvahiStringList *item = txt; valid && item; item = avahi_string_list_get_next(item)) {
            size_t n = avahi_string_list_get_size(item), prefix = 0;
            const unsigned char *text = avahi_string_list_get_text(item);
            size_t i;
            for (i = 0; i < KEYS; i++) {
                prefix = strlen(keys[i]);
                if (n >= prefix && !memcmp(text, keys[i], prefix)) break;
            }
            if (i == KEYS || value[i]) { valid = 0; break; }
            value[i] = text + prefix;
            length[i] = n - prefix;
            if (i == PV) valid = n == sizeof EXTDISPLAY_DISCOVERY_VERSION - 1 &&
                                 !memcmp(text, EXTDISPLAY_DISCOVERY_VERSION, n);
            else if (i == WIRELESS) valid = n == sizeof EXTDISPLAY_DISCOVERY_WIRELESS - 1 &&
                                            !memcmp(text, EXTDISPLAY_DISCOVERY_WIRELESS, n);
            else if (i == DOES) valid = length[i] == 2 && (!memcmp(value[i], EXTDISPLAY_DISCOVERY_DOES_BOTH, 2) ||
                                                           !memcmp(value[i], EXTDISPLAY_DISCOVERY_DOES_NOW, 2));
            else if (i == CODE) valid = valid_code(value[i], length[i]);
            else if (i == PAIR) valid = length[i] == 1 && value[i][0] == '1';
            else if (i == NAME) {
                valid = length[i] && length[i] < EXTDISPLAY_BROKER_HOST_NAME;
                for (size_t j = 0; valid && j < length[i]; j++) valid = value[i][j] >= 0x20 && value[i][j] <= 0x7e;
            } else {
                for (size_t j = 0; valid && j < length[i]; j++)
                    valid = memchr("0123456789abcdef", value[i][j], 16) != NULL;
                if (i == NONCE) valid &= length[i] == 2 * EXTDISPLAY_BROKER_NONCE_BYTES;
                else valid &= length[i] && !(length[i] % EXTDISPLAY_BROKER_TAG_HEX_LEN) &&
                              length[i] <= EXTDISPLAY_DISCOVERY_TAGS_PER_KEY * EXTDISPLAY_BROKER_TAG_HEX_LEN;
            }
        }
        for (size_t i = T0; valid && i <= T2; i++) {
            if (i > T0 && value[i] && length[i - 1] != EXTDISPLAY_DISCOVERY_TAGS_PER_KEY * EXTDISPLAY_BROKER_TAG_HEX_LEN)
                valid = 0;
            tags += length[i] / EXTDISPLAY_BROKER_TAG_HEX_LEN;
        }
        /* pair and name come together; neither they nor w come with a code (cable). */
        valid &= value[PV] && value[NONCE] && tags <= EXTDISPLAY_BROKER_MAX_PEERS &&
                 !value[PAIR] == !value[NAME] && !((value[PAIR] || value[WIRELESS]) && value[CODE]);
        if (valid) {
            peer->found++;
            printf("FOUND %s %u %.*s %.*s", ip_text, (unsigned)port,
                   value[CODE] ? (int)length[CODE] : 1, value[CODE] ? (const char *)value[CODE] : "-",
                   (int)length[NONCE], (const char *)value[NONCE]);
            for (size_t i = T0; i <= T2; i++)
                if (value[i]) printf(" %.*s", (int)length[i], (const char *)value[i]);
            if (value[PAIR]) printf("\nPAIR %.*s", (int)length[NAME], (const char *)value[NAME]);
            if (value[DOES]) printf("\nDOES %.*s", (int)length[DOES], (const char *)value[DOES]);
            if (value[WIRELESS]) printf("\nWIRELESS");
            printf("\nINSTANCE %s\n", name);
        } else if (!peer->lookup) {
            peer->invalid = 1;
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
        EXTDISPLAY_DISCOVERY_SERVICE, "local", AVAHI_LOOKUP_USE_MULTICAST, browse, &peer) : NULL;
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
    if (argc < 6 || strcmp(argv[1], "advertise")) return 2;
    struct extdisplay_endpoint links[2] = { { .name = "rx" }, { .name = "other" } };
    int count = 1, tag_start = 6;
    links[0].ifindex = atoi(argv[3]);
    if (inet_pton(AF_INET6, argv[4], &links[0].address) != 1) return 2;
    if (argc >= 9 && (!strcmp(argv[6], "--second") || !strcmp(argv[6], "--second-wireless"))) {
        count = 2;
        tag_start = 9;
        links[1].wireless = !strcmp(argv[6], "--second-wireless");
        links[1].ifindex = atoi(argv[7]);
        if (inet_pton(AF_INET6, argv[8], &links[1].address) != 1) return 2;
    }
    const char *does = argc > tag_start + 1 && !strcmp(argv[tag_start], "--does") ? argv[tag_start + 1] : "";
    if (*does) tag_start += 2;
    if (argc - tag_start > EXTDISPLAY_BROKER_MAX_PEERS) return 2;
    struct extdisplay_discovery d = { .pid = -1, .status = -1 };
    struct extdisplay_discovery_offer offer = { .count = argc - tag_start, .instance = { 1, 2, 3, 4, 5, 6, 7, 8 } };
    snprintf(offer.does, sizeof offer.does, "%s", does);
    if (count == 1) strcpy(offer.code, "AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AA");
    if (base_hex_decode(argv[5], offer.nonce, sizeof offer.nonce) < 0) return 2;
    for (int i = 0; i < offer.count; i++)
        if (base_hex_decode(argv[tag_start + i], offer.tags[i], sizeof offer.tags[i]) < 0) return 2;
    int fd = open(argv[2], O_RDONLY | O_CLOEXEC);
    if (fd < 0 || extdisplay_discovery_start(&d, fd, links, (size_t)count, &offer) < 0) return 1;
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
