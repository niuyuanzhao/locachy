/* Internal interfaces of extdisplay-broker (tools/EXTDISPLAY.md): extdisplay-broker.c (control,
 * lease lifecycle, NetworkManager, recovery record), extdisplay-broker-net.c
 * (rtnetlink and sysfs) and extdisplay-broker-pump.c (the unprivileged TLS pump). */
#ifndef LOCACHY_EXTDISPLAY_BROKER_H
#define LOCACHY_EXTDISPLAY_BROKER_H

#include <net/if.h>
#include <netinet/in.h>
#include <sys/types.h>

#include "extdisplay-broker-protocol.h"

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
#ifdef EXTDISPLAY_BROKER_TEST_TB_BUS_DIR
#define BROKER_TB_BUS_DIR EXTDISPLAY_BROKER_TEST_TB_BUS_DIR
#elif defined(EXTDISPLAY_BROKER_TEST_DRIVER)
#define BROKER_TB_BUS_DIR "/nonexistent/locachy-test-tb-bus"
#else
#define BROKER_TB_BUS_DIR "/sys/bus/thunderbolt/devices"
#endif
#define HWADDR_MAX 32

void broker_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* extdisplay-broker-net.c */
struct link_info {
    int ifindex;
    unsigned flags;     /* IFF_* */
    unsigned short type; /* ARPHRD_* */
    char name[IFNAMSIZ];
    unsigned char address[HWADDR_MAX];
    int address_len;
    unsigned char perm[HWADDR_MAX];
    int perm_len;
};

int nl_open(unsigned groups);
int nl_link_get(int nl, int ifindex, struct link_info *info);
/* Every link; at most max entries. Returns the count or -1. */
int nl_link_list(int nl, struct link_info *links, int max);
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
/* Reads RTM_NEWLINK/RTM_DELLINK events from a socket bound to RTMGRP_LINK:
 * 1 when ifindex lost its carrier or vanished, 0 otherwise, -1 on overrun
 * (the caller re-reads the link). */
int nl_carrier_event(int nl, int ifindex);
/* Drains link and IPv6-address events. Returns 1 when the selected link
 * changed, 0 when unrelated events were received, -1 on an overrun/error. */
int nl_prepare_event(int nl, int ifindex);
/* Drains a home-namespace link monitor. Returns 1 when a link event arrived,
 * 0 when there was nothing, and -1 when the kernel reported an overrun. */
int nl_link_event(int nl);

/* The identity that names a device whatever its name or namespace: its
 * permanent hardware address (or the current one when it has none) and the
 * sysfs path of its parent device ("-" for a virtual device). */
struct identity {
    char address[3 * HWADDR_MAX];
    char device[512];
};
int sysfs_driver(const char *name, char *driver, size_t size);
int sysfs_carrier(const char *name);
int sysfs_ifindex(const char *name);
int identity_of(int nl, const char *name, int ifindex, struct identity *id);
int identity_equal(const struct identity *a, const struct identity *b);
int valid_ifname(const char *name);
int format_hwaddr(const struct link_info *info, char *out, size_t size);

/* extdisplay-broker-pump.c */
struct pump_args {
    int netns;      /* session namespace */
    int ifindex;    /* the leased device there */
    struct in6_addr linklocal;
    int plain;      /* plaintext stream end */
    int status;     /* SOCK_SEQPACKET to the broker */
    uid_t uid;
    gid_t gid;
    pid_t parent;
    long long deadline_ms;
    struct extdisplay_broker_key key;
};
/* Runs in the forked child and never returns. */
void pump_main(struct pump_args *args) __attribute__((noreturn));

#endif
