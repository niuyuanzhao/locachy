/* Kernel event sources (base.h): the kobject uevent netlink socket shared by
 * drives, battery-history, modload and init, and draining an inotify watch
 * for one name. */
#include <errno.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <unistd.h>

#include "base.h"

int open_uevent_socket_groups(unsigned int groups)
{
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    int rcv = 256 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rcv, sizeof rcv);
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof sa);
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = groups;
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int open_uevent_socket(void)
{
    return open_uevent_socket_groups(1u);
}

int base_drain_uevents(int fd, const char *subsystem, int *overflow)
{
    char buf[4096], want[64];
    int seen = 0;
    if (overflow) *overflow = 0;
    if (fd < 0 || !subsystem || snprintf(want, sizeof want, "SUBSYSTEM=%s", subsystem) >= (int)sizeof want) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf - 1, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOBUFS) { /* the kernel dropped events: the caller rescans */
                if (overflow) *overflow = 1;
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return -1;
        }
        if (n == 0) return -1;
        buf[n] = '\0';
        for (ssize_t i = 0; i < n;) {
            const char *s = buf + i;
            if (strcmp(s, want) == 0) seen = 1;
            i += (ssize_t)strlen(s) + 1;
        }
    }
    return seen;
}

int base_inotify_name_changed(int fd, const char *name)
{
    union { struct inotify_event alignment; char bytes[4096]; } events;
    int changed = 0;
    ssize_t n;
    while ((n = read(fd, events.bytes, sizeof events.bytes)) > 0) {
        for (size_t i = 0; i + sizeof(struct inotify_event) <= (size_t)n;) {
            const struct inotify_event *ev = (const void *)(events.bytes + i);
            if ((name && ev->len && strcmp(ev->name, name) == 0) || (ev->mask & (IN_Q_OVERFLOW | IN_IGNORED))) {
                changed = 1;
            }
            i += sizeof *ev + ev->len;
        }
    }
    return changed;
}
