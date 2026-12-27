#ifndef LOCACHY_NET_UTIL_H
#define LOCACHY_NET_UTIL_H

#include <netdb.h>
#include <stddef.h>
#include <sys/socket.h>

/* Unsigned ASCII decimal in range, or -1. Canonical form rejects leading zeroes. */
long long base_parse_uint(const char *text, unsigned min, unsigned max, int canonical);
/* HOST:PORT or [IPv6%zone]:PORT. A nonnegative default permits a missing
 * port (and permits a bare IPv6 literal). Returns a getaddrinfo error or 0. */
int base_net_endpoint(const char *text, int default_port, unsigned min_port,
                      char *host, size_t size, unsigned *port);
int base_net_resolve(const char *text, unsigned min_port, int flags, struct addrinfo **out);
/* Open in the current network namespace. Multicast monitors are nonblocking. */
int base_net_route_open(unsigned groups);
/* Nonblocking TCP listener; ifindex zero leaves it unbound to a device. */
int base_net_listen(const struct sockaddr *addr, socklen_t len, int ifindex, int backlog);
int base_net_ifname_valid(const char *name);
int base_net_sysfs_driver(const char *name, char *driver, size_t size);

#endif
