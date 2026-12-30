/* Scoped DNS-SD advertisement for a cable or LAN source. The keyless
 * child never touches the TLS or plaintext stream. */
#ifndef LOCACHY_EXTDISPLAY_DISCOVERY_H
#define LOCACHY_EXTDISPLAY_DISCOVERY_H

#include <net/if.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <string.h>

#include "extdisplay-broker-protocol.h"

struct extdisplay_discovery {
    pid_t pid;
    int status; /* nonblocking status socket; -1 when stopped */
};

struct extdisplay_endpoint {
    int ifindex;
    char name[IFNAMSIZ];
    struct in6_addr address;
    unsigned char wireless; /* LAN only: published with EXTDISPLAY_DISCOVERY_WIRELESS */
};

/* One packet over the private status fd; no persistent credentials. */
struct extdisplay_discovery_offer {
    unsigned char instance[EXTDISPLAY_DISCOVERY_INSTANCE_BYTES];
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES];
    unsigned char tags[EXTDISPLAY_BROKER_MAX_PEERS][EXTDISPLAY_BROKER_TAG_BYTES];
    unsigned char count;
    unsigned char pair; /* LAN only: 1 while a pairing window is open (TXT pair=1) */
    char code[EXTDISPLAY_BROKER_CODE_TEXT]; /* empty when no session key is accepted */
    char name[EXTDISPLAY_BROKER_HOST_NAME]; /* the receiver's name with pair, else empty */
    char does[sizeof EXTDISPLAY_DISCOVERY_DOES]; /* TXT o: a subset of EXTDISPLAY_DISCOVERY_DOES */
};

/* Reject duplicates, unknown letters and unterminated offers. */
static inline int extdisplay_discovery_does_valid(const struct extdisplay_discovery_offer *offer)
{
    if (offer->does[sizeof offer->does - 1]) return 0;
    for (const char *o = offer->does; *o; o++)
        if (!strchr(EXTDISPLAY_DISCOVERY_DOES, *o) || strchr(o + 1, *o)) return 0;
    return 1;
}

/* Publish the same offer on each selected interface in netns; a wireless
 * endpoint's publication adds EXTDISPLAY_DISCOVERY_WIRELESS. */
int extdisplay_discovery_start(struct extdisplay_discovery *d, int netns,
                               const struct extdisplay_endpoint *links, size_t count,
                               const struct extdisplay_discovery_offer *offer);
/* 1: advertisement established, 0: still starting, -1: failed or gone. */
int extdisplay_discovery_status(struct extdisplay_discovery *d);
void extdisplay_discovery_stop(struct extdisplay_discovery *d);

#endif
