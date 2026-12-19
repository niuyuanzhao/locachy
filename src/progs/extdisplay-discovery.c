/* The broker's lifecycle wrapper for the separate, keyless DNS-SD process. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extdisplay-discovery.h"
#include "exec.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef EXTDISPLAY_DISCOVERY_PATH
#define EXTDISPLAY_DISCOVERY_PATH "/usr/local/lib/locachy/extdisplay-advertise"
#endif

int extdisplay_discovery_start(struct extdisplay_discovery *d, int netns,
                               const struct extdisplay_endpoint *links, size_t count,
                               const struct extdisplay_discovery_offer *offer)
{
    int pair[2];
    char index[EXTDISPLAY_BROKER_LAN_MAX][16], ip[EXTDISPLAY_BROKER_LAN_MAX][INET6_ADDRSTRLEN], parent[24];
    char *args[5 + 4 * EXTDISPLAY_BROKER_LAN_MAX] = { EXTDISPLAY_DISCOVERY_PATH, "--status-fd", "3", parent };
    if (!d || d->pid > 0 || netns < 0 || !links || !count || count > EXTDISPLAY_BROKER_LAN_MAX ||
        !offer || offer->count > EXTDISPLAY_BROKER_MAX_PEERS) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < count; i++) {
        const struct extdisplay_endpoint *link = &links[i];
        if (link->ifindex <= 0 || !link->name[0] || !memchr(link->name, 0, sizeof link->name) ||
            !IN6_IS_ADDR_LINKLOCAL(&link->address) || !inet_ntop(AF_INET6, &link->address, ip[i], sizeof ip[i])) {
            errno = EINVAL;
            return -1;
        }
        snprintf(index[i], sizeof index[i], "%d", link->ifindex);
        args[4 + 4*i] = index[i];
        args[5 + 4*i] = (char *)link->name;
        args[6 + 4*i] = ip[i];
        args[7 + 4*i] = link->wireless ? "wireless" : "wired";
    }
    d->pid = -1;
    d->status = -1;
    pid_t owner = getpid();
    snprintf(parent, sizeof parent, "%ld", (long)owner);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) return -1;
    char *const env[] = { "PATH=/usr/bin", "LC_ALL=C", NULL };
    const struct base_fd_map map = { pair[1], 3 };
    const struct base_child_sandbox sandbox = { .netns_fd = netns,
        .flags = BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NETNS };
    const struct base_child_spec spec = { .path = EXTDISPLAY_DISCOVERY_PATH, .argv = args, .envp = env, .map = &map, .nmaps = 1,
        .sandbox = &sandbox, .flags = BASE_CHILD_CLOSE_FDS };
    struct base_child process;
    int started = base_child_start(&process, &spec);
    close(pair[1]);
    if (started < 0 || send(pair[0], offer, sizeof *offer, MSG_NOSIGNAL) != (ssize_t)sizeof *offer ||
        fcntl(pair[0], F_SETFL, O_NONBLOCK) < 0) {
        int error = errno;
        close(pair[0]);
        if (started == 0) base_child_close(&process);
        errno = error;
        return -1;
    }
    /* The status socket owns the lifetime; close the base child's exec report. */
    struct pollfd fds[BASE_CHILD_POLL_MAX];
    for (size_t i = base_child_pollfds(&process, fds, NULL); i > 0;) close(fds[--i].fd);
    d->pid = process.pid;
    d->status = pair[0];
    return 0;
}

int extdisplay_discovery_status(struct extdisplay_discovery *d)
{
    char reply[16];
    if (!d || d->status < 0) return -1;
    ssize_t n = recv(d->status, reply, sizeof reply, MSG_DONTWAIT | MSG_TRUNC);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return n == 5 && memcmp(reply, "ready", 5) == 0 ? 1 : -1;
}

void extdisplay_discovery_stop(struct extdisplay_discovery *d)
{
    if (!d) return;
    if (d->status >= 0) {
        /* A bounded stop message wakes Avahi before the namespace is removed. */
        (void)!send(d->status, "stop", 4, MSG_NOSIGNAL | MSG_DONTWAIT);
        shutdown(d->status, SHUT_WR);
    }
    if (d->pid > 0 && base_child_wait(d->pid, 500, 0, NULL) < 0 && errno == ETIMEDOUT)
        (void)base_child_wait(d->pid, 0, 0, NULL);
    if (d->status >= 0) close(d->status);
    d->pid = -1;
    d->status = -1;
}
