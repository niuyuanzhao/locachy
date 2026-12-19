/* Internal interfaces of extdisplay-broker (tools/EXTDISPLAY.md): extdisplay-broker.c (control,
 * lease lifecycle, NetworkManager, recovery record), extdisplay-broker-net.c
 * (rtnetlink and sysfs) and extdisplay-broker-pump.c (the unprivileged TLS pump). */
#ifndef LOCACHY_EXTDISPLAY_BROKER_H
#define LOCACHY_EXTDISPLAY_BROKER_H

#include <net/if.h>
#include <netinet/in.h>
#include <sys/types.h>

#include "extdisplay-discovery.h"

#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif

enum { BROKER_LISTENERS = 1 + EXTDISPLAY_BROKER_LAN_MAX }; /* cable is ID 0 */

/* glibc's net/if.h stops at IFF_DYNAMIC; linux/if.h, which has the rest,
 * conflicts with it. The kernel's value (include/uapi/linux/if.h). */
#ifndef IFF_LOWER_UP
#define IFF_LOWER_UP (1 << 16)
#endif

/* Compile-time configuration; the tests build with fixtures, there is no
 * runtime override of any of these. */
#ifdef EXTDISPLAY_BROKER_TEST_DRIVER
#define BROKER_DRIVER EXTDISPLAY_BROKER_TEST_DRIVER
#else
#define BROKER_DRIVER "thunderbolt-net"
#endif
/* Where NetworkManager has the network (link/network-client). Required: the
 * broker refuses to start without it, never using the host's namespace. */
#ifdef EXTDISPLAY_BROKER_TEST_HOME_NETNS
#define BROKER_HOME_NETNS EXTDISPLAY_BROKER_TEST_HOME_NETNS
#else
#define BROKER_HOME_NETNS "/run/netns/locachy-net"
#endif
#ifdef EXTDISPLAY_BROKER_TEST_STATE_DIR
#define BROKER_STATE_DIR EXTDISPLAY_BROKER_TEST_STATE_DIR
#else
#define BROKER_STATE_DIR "/run/locachy/extdisplay-broker"
#endif
#ifdef EXTDISPLAY_BROKER_TEST_PEERS_DIR
#define BROKER_PEERS_DIR EXTDISPLAY_BROKER_TEST_PEERS_DIR
#elif defined(EXTDISPLAY_BROKER_TEST_DRIVER)
/* Test builds never read the host's paired devices. */
#define BROKER_PEERS_DIR "/nonexistent/locachy-test-peers"
#else
#define BROKER_PEERS_DIR "/etc/locachy/peers"
#endif
#ifdef EXTDISPLAY_BROKER_TEST_RC_CONF
#define BROKER_RC_CONF EXTDISPLAY_BROKER_TEST_RC_CONF
#elif defined(EXTDISPLAY_BROKER_TEST_DRIVER)
/* Test builds never read the host's configuration (shared-link mode). */
#define BROKER_RC_CONF "/nonexistent/locachy-test-rc.conf"
#else
#define BROKER_RC_CONF "/etc/locachy/rc.conf"
#endif
#ifdef EXTDISPLAY_BROKER_TEST_TB_PCI_DIR
#define BROKER_TB_PCI_DIR EXTDISPLAY_BROKER_TEST_TB_PCI_DIR
#elif defined(EXTDISPLAY_BROKER_TEST_DRIVER)
/* Test builds never toggle the host's real Thunderbolt runtime PM. */
#define BROKER_TB_PCI_DIR "/nonexistent/locachy-test-tb-pci"
#else
#define BROKER_TB_PCI_DIR "/sys/bus/pci/drivers/thunderbolt"
#endif
/* The one save path for pairing and remember (link/locachy-pair). */
#ifdef EXTDISPLAY_BROKER_TEST_PAIR_TOOL
#define BROKER_PAIR_TOOL EXTDISPLAY_BROKER_TEST_PAIR_TOOL
#elif defined(EXTDISPLAY_BROKER_TEST_DRIVER)
#define BROKER_PAIR_TOOL "/nonexistent/locachy-test-pair"
#else
#define BROKER_PAIR_TOOL "/usr/local/bin/locachy-pair"
#endif
/* How long a pairing window stays open (extdisplay-pair.h). */
#ifdef EXTDISPLAY_BROKER_TEST_PAIR_SECONDS
#define BROKER_PAIR_SECONDS EXTDISPLAY_BROKER_TEST_PAIR_SECONDS
#else
#define BROKER_PAIR_SECONDS EXTDISPLAY_PAIR_SECONDS
#endif
#ifdef EXTDISPLAY_BROKER_TEST_TB_BUS_DIR
#define BROKER_TB_BUS_DIR EXTDISPLAY_BROKER_TEST_TB_BUS_DIR
#elif defined(EXTDISPLAY_BROKER_TEST_DRIVER)
#define BROKER_TB_BUS_DIR "/nonexistent/locachy-test-tb-bus"
#else
#define BROKER_TB_BUS_DIR "/sys/bus/thunderbolt/devices"
#endif
/* Where a LAN interface's wireless marks (IFNAME/phy80211, IFNAME/wireless)
 * are looked up. A test build marks fixture interfaces in a tree of its own. */
#ifdef EXTDISPLAY_BROKER_TEST_WIRELESS_DIR
#define BROKER_WIRELESS_DIR EXTDISPLAY_BROKER_TEST_WIRELESS_DIR
#elif defined(EXTDISPLAY_BROKER_TEST_DRIVER)
#define BROKER_WIRELESS_DIR "/nonexistent/locachy-test-wireless"
#else
#define BROKER_WIRELESS_DIR "/sys/class/net"
#endif
#define HWADDR_MAX 32

/* extdisplay-broker-net.c */
struct link_info {
    int ifindex, enslaved;
    unsigned flags;     /* IFF_* */
    unsigned short type; /* ARPHRD_* */
    char name[IFNAMSIZ];
    unsigned char address[HWADDR_MAX];
    int address_len;
    unsigned char perm[HWADDR_MAX];
    int perm_len;
};

int nl_open(unsigned groups);
/* Qualifying link-local LAN endpoints in ascending ifindex, each marked
 * wired or wireless from sysfs. Returns count or -1. */
int nl_lan_links(int nl, struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX],
                 void (*log)(const char *, ...));
/* netns is -1 when already in the owning namespace. Returns fd or -1; a
 * separate stranded result means the caller must terminate without using it. */
int listener_open(int netns, int home_ns, const struct extdisplay_endpoint *link, int *stranded);
/* One interface or, for ifindex 0, a dump. Returns the count or -1. */
int nl_links(int nl, int ifindex, struct link_info *links, int max);
/* Into the namespace of netns_fd; pattern (with %d) only when the name is
 * taken there. Returns 0 or -errno. */
int nl_link_move(int nl, int ifindex, int netns_fd, const char *pattern);
/* Administratively up (up != 0) or down. Returns 0 or -1. */
int nl_link_set(int nl, int ifindex, int up);
/* 1: a usable fe80::/10 address is on ifindex (copied out); 0: none yet;
 * -1: error. *other is set when any other address exists in the namespace
 * besides loopback's. */
int nl_linklocal(int nl, int ifindex, struct in6_addr *address, int *other);
/* 1: a default route (IPv4 or IPv6) exists, 0: none, -1: error. */
int nl_default_route(int nl);
/* Separate monitor socket: 1 matching event, 0 none, -1 recheck the snapshot.
 * ifindex 0 watches link events on all interfaces. */
enum { NL_EV_LINK = 1, NL_EV_ADDRESS = 2, NL_EV_CARRIER_LOST = 4 };
int nl_drain_events(int nl, int ifindex, unsigned mask);

/* The identity that names a device whatever its name or namespace: its
 * permanent hardware address (or the current one when it has none) and the
 * sysfs path of its parent device ("-" for a virtual device). */
struct identity {
    char address[3 * HWADDR_MAX];
    char device[512];
};
int sysfs_driver(const char *name, char *driver, size_t size);
int sysfs_ifindex(const char *name);
int valid_ifname(const char *name);
int format_hwaddr(const struct link_info *info, char *out, size_t size);

/* extdisplay-broker-pump.c
 *
 * Pairing and remember lines, one per SOCK_SEQPACKET packet, besides the
 * listen/hold/activate/drop/forget lobby lines. Hex is lowercase; NAME is the
 * rest of the line, 1-64 printable ASCII.
 * Broker → pump:
 *   pair-open NONCEHEX RECORDHEX: open the window, or replace its record; the
 *     record is the SPAKE2+ registration record for the offer nonce NONCEHEX,
 *     the only nonce a pairing frame may carry (else pair-refused stale);
 *   pair-close: the window ended: refuse new pairing frames (closed) and end
 *     every pairing slot not yet told pair-done or pair-decline;
 *   pair-done SLOT HOSTID PEERID PSKHEX NAME, pair-decline SLOT: the person's
 *     answer for the slot of pair-name (NAME is the receiver's); that slot
 *     writes its sealed pair-done frame, closes and frees itself;
 *   remember SLOT: write {"type":"remember"} to that held session-code slot;
 *   remembered SLOT HOSTID PEERID PSKHEX NAME: write the remembered frame;
 *   peers + SCM_RIGHTS of a sealed memfd: the full PSK table in load order,
 *     16 bytes per peer; it only grows, so earlier indices keep their peer.
 * Pump → broker:
 *   pair-name SLOT NAME: the code matched and the box opened; at most one
 *     slot at a time (others are refused busy);
 *   pair-wrong SLOT: a slot that received pair-verify ended without a valid
 *     confirmation (a wrong confirmP, end of stream or its deadline), before
 *     its pair-gone. It counts toward the window's EXTDISPLAY_PAIR_ATTEMPTS,
 *     not toward the per-source handshake limit;
 *   pair-gone SLOT REASON: a pairing slot ended before pair-done or
 *     pair-decline (exactly once per such slot); the broker answers
 *     forget SLOT, as for gone;
 *   remember-name SLOT NAME: the held slot's answer to remember; an empty
 *     NAME (or none) is a sender that cannot store a credential. */
struct pump_args {
    int status;     /* SOCK_SEQPACKET to the broker */
    uid_t uid;
    gid_t gid;
    pid_t parent;
    struct extdisplay_broker_key key;
};
/* Runs in the forked child and never returns. */
void pump_main(struct pump_args *args) __attribute__((noreturn));
#ifdef EXTDISPLAY_BROKER_TEST_LOOPBACK
/* Run the real pump loop without sandboxing for the local TLS relay test. */
int extdisplay_broker_pump_test(struct extdisplay_broker_key *key, int status);
#endif

#endif
