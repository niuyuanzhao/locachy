#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <linux/netlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file-io.h"
#include "net-util.h"

#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif

long long base_parse_uint(const char *text, unsigned min, unsigned max, int canonical)
{
    if (!text || !*text || text[strspn(text, "0123456789")] || (canonical && *text == '0' && text[1])) return -1;
    errno = 0;
    unsigned long n = strtoul(text, NULL, 10);
    return errno || n < min || n > max ? -1 : (long long)n;
}

int base_net_endpoint(const char *text, int default_port, unsigned min_port,
                      char *host, size_t size, unsigned *port)
{
    const char *end = text + strlen(text), *service = NULL;
    if (*text == '[') {
        end = strchr(++text, ']');
        if (!end || (end[1] && end[1] != ':')) return EAI_NONAME;
        if (end[1]) service = end + 2;
    } else {
        const char *colon = strchr(text, ':');
        if (colon && !strchr(colon + 1, ':')) { end = colon; service = colon + 1; }
    }
    long long value = service ? base_parse_uint(service, min_port, UINT16_MAX, 0) : default_port;
    if (value < (long long)min_port || value > UINT16_MAX) return EAI_SERVICE;
    size_t len = (size_t)(end - text);
    if (!len || len >= size) return EAI_NONAME;
    memcpy(host, text, len);
    host[len] = '\0';
    *port = (unsigned)value;
    return 0;
}

int base_net_resolve(const char *text, unsigned min_port, int flags, struct addrinfo **out)
{
    char host[NI_MAXHOST], service[6];
    unsigned port;
    int rc = base_net_endpoint(text, -1, min_port, host, sizeof host, &port);
    if (rc) return rc;
    snprintf(service, sizeof service, "%u", (unsigned)(uint16_t)port);
    const struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
                                    .ai_flags = AI_NUMERICSERV | flags };
    return getaddrinfo(host, service, &hints, out);
}

int base_net_route_open(unsigned groups)
{
    const struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_groups = groups };
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | (groups ? SOCK_NONBLOCK : 0), NETLINK_ROUTE);
    if (fd < 0 || bind(fd, (const struct sockaddr *)&address, sizeof address) == 0) return fd;
    base_close(fd);
    return -1;
}

int base_net_listen(const struct sockaddr *addr, socklen_t len, int ifindex, int backlog)
{
    int fd = socket(addr->sa_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP), one = 1;
    if (fd < 0) return -1;
    if ((!ifindex || setsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX, &ifindex, sizeof ifindex) == 0) &&
        (addr->sa_family != AF_INET6 || setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) == 0) &&
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0 &&
        bind(fd, addr, len) == 0 && listen(fd, backlog) == 0) return fd;
    base_close(fd);
    return -1;
}

int base_net_ifname_valid(const char *name)
{
    size_t n = strlen(name);
    return n > 0 && n < IFNAMSIZ && strcmp(name, ".") && strcmp(name, "..") &&
           strspn(name, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._-") == n;
}

int base_net_sysfs_driver(const char *name, char *driver, size_t size)
{
    char path[PATH_MAX], target[PATH_MAX];
    if (!base_net_ifname_valid(name)) { errno = EINVAL; return -1; }
    snprintf(path, sizeof path, "/sys/class/net/%s/device/driver", name);
    ssize_t n = readlink(path, target, sizeof target - 1);
    if (n <= 0) return -1;
    if ((size_t)n >= sizeof target - 1) { errno = ENAMETOOLONG; return -1; }
    target[n] = '\0';
    const char *base = base_path_name(target);
    if (strlen(base) >= size) { errno = ENAMETOOLONG; return -1; }
    strcpy(driver, base);
    return 0;
}
