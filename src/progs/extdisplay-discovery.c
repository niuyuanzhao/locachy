/* The broker's lifecycle wrapper for the separate, keyless DNS-SD process. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extdisplay-discovery.h"
#include "exec.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef EXTDISPLAY_DISCOVERY_PATH
#define EXTDISPLAY_DISCOVERY_PATH "/usr/local/lib/locachy/extdisplay-advertise"
#endif

int extdisplay_discovery_start_ex(struct extdisplay_discovery *d, int netns, int ifindex,
                                  const char *name, const struct in6_addr *address,
                                  const char *code, const char *host_id, int paired_only)
{
    int pair[2];
    char index[16], ip[INET6_ADDRSTRLEN], parent[24];
    const char *wire_code = paired_only ? "PAIRED-ONLY" : code;
    if (!d || d->pid > 0 || netns < 0 || ifindex <= 0 || !name || !*name ||
        !address || !IN6_IS_ADDR_LINKLOCAL(address) || !wire_code || !*wire_code ||
        !inet_ntop(AF_INET6, address, ip, sizeof ip)) return -1;
    d->pid = -1;
    d->status = -1;
    pid_t owner = getpid();
    snprintf(index, sizeof index, "%d", ifindex);
    snprintf(parent, sizeof parent, "%ld", (long)owner);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) return -1;
    char *args[12];
    size_t n = 0;
    args[n++] = EXTDISPLAY_DISCOVERY_PATH;
    if (host_id && *host_id) { args[n++] = "--host-id"; args[n++] = (char *)host_id; }
    if (paired_only) args[n++] = "--paired-only";
    char *tail[] = { "--status-fd", "3", index, (char *)name, ip, parent, NULL };
    memcpy(args + n, tail, sizeof tail);
    char *const env[] = { "PATH=/usr/bin", "LC_ALL=C", NULL };
    const struct base_fd_map map = { pair[1], 3 };
    const struct base_child_sandbox sandbox = { .netns_fd = netns,
        .flags = BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NETNS };
    const struct base_child_spec spec = { .path = EXTDISPLAY_DISCOVERY_PATH, .argv = args, .envp = env, .map = &map, .nmaps = 1,
        .sandbox = &sandbox, .flags = BASE_CHILD_CLOSE_FDS };
    struct base_child process;
    pid_t child = base_child_start(&process, &spec) == 0 ? process.pid : -1;
    /* The responder status socket owns the lifetime after start. */
    if (child > 0) {
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        for (size_t i = base_child_pollfds(&process, fds, NULL); i > 0;) close(fds[--i].fd);
    }
    close(pair[1]);
    if (child < 0) {
        close(pair[0]);
        return -1;
    }
    size_t code_len = strlen(wire_code);
    if (send(pair[0], wire_code, code_len, MSG_NOSIGNAL) != (ssize_t)code_len ||
        fcntl(pair[0], F_SETFL, O_NONBLOCK) < 0) {
        int error = errno;
        close(pair[0]);
        kill(child, SIGKILL);
        (void)base_child_wait(child, 0, 0, NULL);
        errno = error;
        return -1;
    }
    d->pid = child;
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
