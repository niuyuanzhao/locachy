/* extdisplay-broker-net.c: rtnetlink and sysfs for extdisplay-broker. Every rtnetlink
 * socket acts on the namespace it was created in; the broker creates one per
 * namespace. sysfs is read through the broker's own mount of it, made in the
 * home namespace (extdisplay-broker.c). */
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if_arp.h>
#ifdef EXTDISPLAY_BROKER_TEST_DRIVER
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#endif

#include "extdisplay-broker.h"
#include "file-io.h"

static unsigned sequence;
static char buffer[65536];

struct request {
    struct nlmsghdr header;
    union {
        struct ifinfomsg link;
        struct ifaddrmsg address;
        struct rtmsg route;
    };
    char attributes[256];
};

static void add_attribute(struct request *r, unsigned short type, const void *data, size_t length)
{
    struct rtattr *a = (struct rtattr *)((char *)r + NLMSG_ALIGN(r->header.nlmsg_len));
    if (NLMSG_ALIGN(r->header.nlmsg_len) + RTA_SPACE(length) > sizeof *r) return;
    a->rta_type = type;
    a->rta_len = (unsigned short)RTA_LENGTH(length);
    memcpy(RTA_DATA(a), data, length);
    r->header.nlmsg_len = NLMSG_ALIGN(r->header.nlmsg_len) + RTA_ALIGN(a->rta_len);
}

int nl_open(unsigned groups)
{
    struct sockaddr_nl local = { .nl_family = AF_NETLINK, .nl_groups = groups };
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&local, sizeof local) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

/* Walks the replies to request r. visit returns <0 to stop with an
 * error. Returns 0 at NLMSG_DONE or an ACK, -errno on a netlink error. */
typedef int (*visit_fn)(struct nlmsghdr *h, void *context);

static int nl_exchange(int nl, struct request *r, int dump, visit_fn visit, void *context)
{
    struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
    r->header.nlmsg_seq = ++sequence;
    r->header.nlmsg_pid = 0;
    int interrupted = 0;
    for (;;) {
        ssize_t n = sendto(nl, r, r->header.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof kernel);
        if (n == (ssize_t)r->header.nlmsg_len) break;
        if (n < 0 && errno == EINTR) continue;
        return -errno;
    }
    for (;;) {
        ssize_t got;
        for (;;) {
            struct pollfd p = { nl, POLLIN, 0 };
            int ready = poll(&p, 1, 3000);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) return -ETIMEDOUT;
            got = recv(nl, buffer, sizeof buffer, MSG_TRUNC);
            if (got < 0 && errno == EINTR) continue;
            break;
        }
        if (got <= 0) return got < 0 ? -errno : -EIO;
        if ((size_t)got > sizeof buffer) return -EMSGSIZE;
        int n = (int)got;
        for (struct nlmsghdr *h = (struct nlmsghdr *)buffer; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_seq != r->header.nlmsg_seq) continue; /* an event or a late reply */
            if (h->nlmsg_flags & NLM_F_DUMP_INTR) interrupted = 1;
            if (h->nlmsg_type == NLMSG_DONE) {
                if (interrupted) return -EAGAIN;
                int rc = 0;
                if (h->nlmsg_len >= NLMSG_LENGTH(sizeof rc)) memcpy(&rc, NLMSG_DATA(h), sizeof rc);
                return rc <= 0 ? rc : -EIO;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr *e = NLMSG_DATA(h);
                if (h->nlmsg_len < NLMSG_LENGTH(sizeof *e)) return -EIO;
                return e->error;
            }
            int rc = visit ? visit(h, context) : 0;
            if (rc < 0) return rc;
            if (!dump) return 0;
        }
    }
}

struct link_list {
    struct link_info *links;
    int count, max, grow;
};

static int link_each(struct nlmsghdr *h, void *context)
{
    struct link_list *list = context;
    if (h->nlmsg_type != RTM_NEWLINK || h->nlmsg_len < NLMSG_LENGTH(sizeof(struct ifinfomsg))) return 0;
    if (list->count == list->max) {
        if (!list->grow) return 0;
        if (list->max > INT_MAX / 2) return -EOVERFLOW;
        int max = list->max ? list->max * 2 : 16;
        struct link_info *more = reallocarray(list->links, (size_t)max, sizeof *more);
        if (!more) return -errno;
        list->links = more;
        list->max = max;
    }
    struct link_info *info = &list->links[list->count++];
    struct ifinfomsg *ifi = NLMSG_DATA(h);
    int length = (int)h->nlmsg_len - (int)NLMSG_LENGTH(sizeof *ifi);
    *info = (struct link_info){ .ifindex = ifi->ifi_index, .flags = ifi->ifi_flags, .type = ifi->ifi_type };
    for (struct rtattr *a = IFLA_RTA(ifi); length > 0 && RTA_OK(a, length); a = RTA_NEXT(a, length)) {
        size_t size = RTA_PAYLOAD(a);
        if (a->rta_type == IFLA_IFNAME && size > 0 && size <= IFNAMSIZ) {
            memcpy(info->name, RTA_DATA(a), size);
            info->name[IFNAMSIZ - 1] = 0;
        } else if (a->rta_type == IFLA_MASTER) {
            info->enslaved = 1;
        } else if ((a->rta_type == IFLA_ADDRESS || a->rta_type == IFLA_PERM_ADDRESS) && size <= HWADDR_MAX) {
            int permanent = a->rta_type == IFLA_PERM_ADDRESS;
            memcpy(permanent ? info->perm : info->address, RTA_DATA(a), size);
            *(permanent ? &info->perm_len : &info->address_len) = (int)size;
        }
    }
    return 0;
}

static void link_req_init(struct request *r, unsigned short type, unsigned short flags, int ifindex)
{
    *r = (struct request){ .header = { .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)),
                                       .nlmsg_type = type, .nlmsg_flags = flags },
                           .link = { .ifi_family = AF_UNSPEC, .ifi_index = ifindex } };
}

/* ifindex 0 dumps the namespace, otherwise request one link. */
int nl_links(int nl, int ifindex, struct link_info *links, int max)
{
    struct request r;
    struct link_list list = { .links = links, .max = max };
    int dump = ifindex == 0;
    link_req_init(&r, RTM_GETLINK, NLM_F_REQUEST | (dump ? NLM_F_DUMP : 0), ifindex);
    int e = nl_exchange(nl, &r, dump, link_each, &list);
    if (e < 0 || (!dump && (!list.count || links[0].ifindex != ifindex))) {
        errno = e < 0 ? -e : ENODEV;
        return -1;
    }
    return list.count;
}

int nl_link_move(int nl, int ifindex, int netns_fd, const char *pattern)
{
    struct request r;
    unsigned fd = (unsigned)netns_fd;
    link_req_init(&r, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, ifindex);
    add_attribute(&r, IFLA_NET_NS_FD, &fd, sizeof fd);
    if (pattern) add_attribute(&r, IFLA_IFNAME, pattern, strlen(pattern) + 1);
    return nl_exchange(nl, &r, 0, NULL, NULL);
}

int nl_link_set(int nl, int ifindex, int up)
{
    struct request r;
    link_req_init(&r, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, ifindex);
    r.link.ifi_flags = up ? IFF_UP : 0;
    r.link.ifi_change = IFF_UP;
    return nl_exchange(nl, &r, 0, NULL, NULL) == 0 ? 0 : -1;
}

struct address_scan { struct extdisplay_endpoint *links; int count, other; };

static int address_each(struct nlmsghdr *h, void *context)
{
    struct address_scan *scan = context;
    struct ifaddrmsg *ifa = NLMSG_DATA(h);
    int length = (int)h->nlmsg_len - (int)NLMSG_LENGTH(sizeof *ifa);
    const struct in6_addr *local = NULL;
    if (h->nlmsg_type != RTM_NEWADDR || length < 0 || ifa->ifa_scope == RT_SCOPE_HOST) return 0;
    unsigned flags = ifa->ifa_flags;
    for (struct rtattr *a = IFA_RTA(ifa); RTA_OK(a, length); a = RTA_NEXT(a, length)) {
        if (a->rta_type == IFA_FLAGS && RTA_PAYLOAD(a) >= sizeof(unsigned)) memcpy(&flags, RTA_DATA(a), sizeof flags);
        if (a->rta_type == IFA_ADDRESS && ifa->ifa_family == AF_INET6 && RTA_PAYLOAD(a) == sizeof(struct in6_addr))
            local = RTA_DATA(a);
    }
    if (local && IN6_IS_ADDR_LINKLOCAL(local)) {
        for (int i = 0; i < scan->count; i++) {
            struct extdisplay_endpoint *link = &scan->links[i];
            if ((unsigned)link->ifindex != ifa->ifa_index) continue;
            if (!(flags & (IFA_F_TENTATIVE | IFA_F_DADFAILED)) &&
                (IN6_IS_ADDR_UNSPECIFIED(&link->address) || memcmp(local, &link->address, sizeof *local) < 0))
                link->address = *local;
            return 0;
        }
    }
    scan->other = 1;
    return 0;
}

static int scan_addresses(int nl, int family, struct address_scan *scan)
{
    struct request r = { .header = { .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)),
                                     .nlmsg_type = RTM_GETADDR, .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP },
                         .address = { .ifa_family = family } };
    int rc = nl_exchange(nl, &r, 1, address_each, scan);
    if (rc < 0) { errno = -rc; return -1; }
    return 0;
}

int nl_linklocal(int nl, int ifindex, struct in6_addr *address, int *other)
{
    struct extdisplay_endpoint link = { .ifindex = ifindex };
    struct address_scan scan = { &link, 1, 0 };
    if (scan_addresses(nl, AF_UNSPEC, &scan) < 0) return -1;
    *other = scan.other;
    if (IN6_IS_ADDR_UNSPECIFIED(&link.address)) return 0;
    *address = link.address;
    return 1;
}

static int compare_ifindices(const void *a, const void *b)
{
    int x = ((const struct extdisplay_endpoint *)a)->ifindex, y = ((const struct extdisplay_endpoint *)b)->ifindex;
    return (x > y) - (x < y);
}

/* The kernel's own marks of a wireless interface: cfg80211 links the netdev
 * to its wiphy as phy80211 (net/wireless/core.c), and net/core/net-sysfs.c
 * adds the "wireless" group for cfg80211 and wireless-extensions devices.
 * Both are entries to test for, with no value to read; NetworkManager's
 * nm_wifi_utils_is_wifi tests phy80211 the same way.
 * 1: wireless, 0: wired, -1: cannot tell (errno). */
static int sysfs_wireless(const char *name)
{
    static const char *const marks[] = { "phy80211", "wireless" };
    for (size_t i = 0; i < sizeof marks / sizeof *marks; i++) {
        char path[PATH_MAX];
        int n = snprintf(path, sizeof path, "%s/%s/%s", BROKER_WIRELESS_DIR, name, marks[i]);
        if (n < 0 || (size_t)n >= sizeof path) { errno = ENAMETOOLONG; return -1; }
        if (access(path, F_OK) == 0) return 1;
        if (errno != ENOENT && errno != ENOTDIR) return -1;
    }
    return 0;
}

static int lan_links_once(int nl, struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX],
                          void (*log)(const char *, ...))
{
    const unsigned required = IFF_UP | IFF_LOWER_UP | IFF_MULTICAST;
    struct request r;
    struct link_list list = { .grow = 1 };
    link_req_init(&r, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 0);
    int rc = nl_exchange(nl, &r, 1, link_each, &list);
    if (rc < 0) { free(list.links); errno = -rc; return -1; }
    struct address_scan scan = { .links = calloc((size_t)list.count + 1, sizeof *scan.links) };
    if (!scan.links) { free(list.links); return -1; }
    for (int i = 0; i < list.count; i++) {
        const struct link_info *link = &list.links[i];
        char driver[64];
        if (link->type != ARPHRD_ETHER || (link->flags & required) != required ||
            (link->flags & (IFF_LOOPBACK | IFF_POINTOPOINT | IFF_NOARP)) || link->enslaved ||
            sysfs_ifindex(link->name) != link->ifindex || sysfs_driver(link->name, driver, sizeof driver) < 0 ||
            !strcmp(driver, BROKER_DRIVER)) continue;
        int wireless = sysfs_wireless(link->name);
        if (wireless < 0) {
            log("LAN interface %s skipped: cannot tell whether it is wireless: %s", link->name, strerror(errno));
            continue;
        }
        struct extdisplay_endpoint *out = &scan.links[scan.count++];
        out->ifindex = link->ifindex;
        out->wireless = (unsigned char)wireless;
        strcpy(out->name, link->name);
    }
    free(list.links);
    rc = scan_addresses(nl, AF_INET6, &scan);
    if (rc == 0) {
        qsort(scan.links, (size_t)scan.count, sizeof scan.links[0], compare_ifindices);
        for (int i = 0; i < scan.count; i++) {
            if (!IN6_IS_ADDR_LINKLOCAL(&scan.links[i].address)) continue;
            if (rc < EXTDISPLAY_BROKER_LAN_MAX) links[rc++] = scan.links[i];
            else log("LAN interface %s skipped: listener limit reached", scan.links[i].name);
        }
    }
    free(scan.links);
    return rc;
}

/* A change can interrupt either dump; take the next consistent snapshot. */
int nl_lan_links(int nl, struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX],
                 void (*log)(const char *, ...))
{
    for (int attempt = 0;; attempt++) {
        int rc = lan_links_once(nl, links, log);
        if (rc >= 0 || errno != EAGAIN || attempt == 2) return rc;
    }
}

int listener_open(int netns, int home_ns, const struct extdisplay_endpoint *link, int *stranded)
{
    *stranded = 0;
    if (link->ifindex <= 0 || !IN6_IS_ADDR_LINKLOCAL(&link->address)) { errno = EINVAL; return -1; }
    if (netns >= 0 && setns(netns, CLONE_NEWNET) < 0) return -1;
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), one = 1;
    if (netns >= 0 && setns(home_ns, CLONE_NEWNET) < 0) {
        int error = errno;
        *stranded = 1;
        if (fd >= 0) close(fd);
        errno = error;
        return -1;
    }
    if (fd < 0) return -1;
    struct sockaddr_in6 address = { .sin6_family = AF_INET6, .sin6_port = htons(EXTDISPLAY_BROKER_PORT),
                                   .sin6_addr = link->address, .sin6_scope_id = (unsigned)link->ifindex };
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX, &link->ifindex, sizeof link->ifindex) < 0 ||
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
        bind(fd, (struct sockaddr *)&address, sizeof address) < 0 || listen(fd, EXTDISPLAY_BROKER_SLOTS) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

static int route_each(struct nlmsghdr *h, void *context)
{
    struct rtmsg *rt = NLMSG_DATA(h);
    if (h->nlmsg_type == RTM_NEWROUTE && h->nlmsg_len >= NLMSG_LENGTH(sizeof *rt) &&
        rt->rtm_dst_len == 0 && rt->rtm_type == RTN_UNICAST) *(int *)context = 1;
    return 0;
}

int nl_default_route(int nl)
{
    static const unsigned char families[] = { AF_INET, AF_INET6 };
    int found = 0;
    for (size_t i = 0; i < sizeof families; i++) {
        struct request r = { .header = { .nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg)),
                                         .nlmsg_type = RTM_GETROUTE, .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP },
                             .route = { .rtm_family = families[i] } };
        if (nl_exchange(nl, &r, 1, route_each, &found) < 0) return -1;
    }
    return found;
}

int nl_drain_events(int nl, int ifindex, unsigned mask)
{
    unsigned events = 0, up = IFF_UP | IFF_LOWER_UP;
    for (;;) {
        ssize_t got = recv(nl, buffer, sizeof buffer, MSG_DONTWAIT | MSG_TRUNC);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return (events & mask) != 0;
        if (got <= 0 || got > (ssize_t)sizeof buffer) return -1;
        int n = (int)got;
        for (struct nlmsghdr *h = (struct nlmsghdr *)buffer; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
            switch (h->nlmsg_type) {
            case RTM_NEWLINK: case RTM_DELLINK: {
                const struct ifinfomsg *i = NLMSG_DATA(h);
                if (h->nlmsg_len < NLMSG_LENGTH(sizeof *i)) return -1;
                if (ifindex && i->ifi_index != ifindex) break;
                events |= NL_EV_LINK;
                if (h->nlmsg_type == RTM_DELLINK || (i->ifi_flags & up) != up) events |= NL_EV_CARRIER_LOST;
                break;
            }
            case RTM_NEWADDR: case RTM_DELADDR: {
                const struct ifaddrmsg *a = NLMSG_DATA(h);
                if (!(mask & NL_EV_ADDRESS)) break;
                if (h->nlmsg_len < NLMSG_LENGTH(sizeof *a)) return -1;
                if (!ifindex || (int)a->ifa_index == ifindex) events |= NL_EV_ADDRESS;
                break;
            }
            case NLMSG_OVERRUN: case NLMSG_ERROR: return -1;
            }
        }
        if (n) return -1;
    }
}

int valid_ifname(const char *name)
{
    size_t n = strlen(name);
    return n > 0 && n < IFNAMSIZ && strcmp(name, ".") && strcmp(name, "..") &&
           strspn(name, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._-") == n;
}

/* The driver bound to the interface's parent device. Virtual devices have
 * none and are never candidates; a test build lets them stand in for
 * hardware through their ethtool driver name (the fixture veth). */
int sysfs_driver(const char *name, char *driver, size_t size)
{
    char path[PATH_MAX], target[PATH_MAX];
    ssize_t n;
    if (!valid_ifname(name)) return -1;
    snprintf(path, sizeof path, "/sys/class/net/%s/device/driver", name);
    n = readlink(path, target, sizeof target - 1);
    if (n > 0) {
        target[n] = 0;
        const char *base = strrchr(target, '/');
        base = base ? base + 1 : target;
        if (strlen(base) >= size) return -1;
        strcpy(driver, base);
        return 0;
    }
#ifdef EXTDISPLAY_BROKER_TEST_DRIVER
    struct ethtool_drvinfo info = { .cmd = ETHTOOL_GDRVINFO };
    struct ifreq request = { 0 };
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    snprintf(request.ifr_name, sizeof request.ifr_name, "%s", name);
    request.ifr_data = (char *)&info;
    int r = ioctl(fd, SIOCETHTOOL, &request);
    close(fd);
    if (r < 0 || strlen(info.driver) >= size) return -1;
    strcpy(driver, info.driver);
    return 0;
#else
    return -1;
#endif
}

int sysfs_ifindex(const char *name)
{
    long long v;
    return valid_ifname(name) && base_read_attr_ll("/sys/class/net", name, "ifindex", &v) == 0 &&
           v > 0 && v <= INT_MAX ? (int)v : -1;
}

int format_hwaddr(const struct link_info *info, char *out, size_t size)
{
    const unsigned char *a = info->perm;
    int length = info->perm_len, any = 0;
    for (int i = 0; i < length; i++) any |= a[i];
    if (!any) {
        a = info->address;
        length = info->address_len;
    }
    if (length <= 0 || (size_t)length * 3 > size) return -1;
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < length; i++) used += (size_t)sprintf(out + used, i ? ":%02x" : "%02x", a[i]);
    return 0;
}
