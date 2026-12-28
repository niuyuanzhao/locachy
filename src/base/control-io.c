/* The control channel to process 1 (internal.h) as far as it needs nothing
 * of the screen, the keys, the pointer or the clipboard: its descriptor and
 * messages; the power requests that need only them, and listening sockets
 * (base.h). control.c has what needs those (what process 1 gives and takes
 * back, requests that wait for its answer), so a program that uses only these
 * links none of it. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/kd.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "daemon-helpers.h"
#include "internal.h"
#include "session.h"
#include "tty-backend.h"

static int ctl = -2; /* -2: $LOCACHY_CONTROL not read yet */

int control_fd(void)
{
    if (ctl == -2) {
        const char *s = getenv("LOCACHY_CONTROL");
        ctl = s ? atoi(s) : -1;
        /* Keep it from children this program may start (a shell in term, the
         * shared display's compositor and its clients): the descriptor, and
         * the name, as a child would find another descriptor at that number
         * (its own Wayland connection) and break it with a control message. */
        unsetenv("LOCACHY_CONTROL");
        if (ctl >= 0) fcntl(ctl, F_SETFD, FD_CLOEXEC);
    }
    return ctl;
}

/* Linux socket UAPI (older libc headers do not name the newer options). */
#define PACKET_MAX_FDS 253u
#ifndef SCM_PIDFD
#define SCM_PIDFD 4
#endif
#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif

union packet_control {
    struct cmsghdr align;
    unsigned char bytes[CMSG_SPACE(sizeof(int) * PACKET_MAX_FDS) +
                        CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int))];
};

static int packet_size(const struct iovec *iov, size_t n, const struct base_packet_spec *s, size_t *len)
{
    if (s && n <= IOV_MAX && (!n || iov) && s->min_bytes <= s->max_bytes &&
        s->max_bytes <= SSIZE_MAX && s->min_fds <= s->max_fds && s->max_fds <= PACKET_MAX_FDS &&
        !(s->flags & ~(BP_NONBLOCK | BP_STRICT_CMSG | BP_CREDENTIALS))) {
        *len = 0;
        for (size_t i = 0; i < n; i++) {
            if (iov[i].iov_len > (size_t)SSIZE_MAX - *len) { errno = EINVAL; return -1; }
            *len += iov[i].iov_len;
        }
        return 0;
    }
    errno = EINVAL;
    return -1;
}

static int unix_wait(int fd, short events, const struct base_deadline *d)
{
    struct pollfd p = { .fd = fd, .events = events };
    for (;;) {
        int left = base_deadline_left_ms(d);
        if (d && left <= 0) { if (!left) errno = ETIMEDOUT; return -1; }
        int n = poll(&p, 1, left);
        if (n > 0) return 0;
        if (n < 0 && errno != EINTR) return -1;
    }
}

static ssize_t packet_io(int fd, struct msghdr *m, const struct base_packet_spec *s, int sending)
{
    int flags = s->deadline || (s->flags & BP_NONBLOCK) ? MSG_DONTWAIT : 0;
    for (;;) {
        ssize_t n = sending ? sendmsg(fd, m, flags | MSG_NOSIGNAL)
                            : recvmsg(fd, m, flags | MSG_CMSG_CLOEXEC);
        if (n >= 0) return n;
        if (errno == EINTR) {
            if (s->deadline && !(s->flags & BP_NONBLOCK)) {
                int left = base_deadline_left_ms(s->deadline);
                if (left <= 0) { if (!left) errno = ETIMEDOUT; return -1; }
            }
            continue;
        }
        if (errno != EAGAIN || !s->deadline || (s->flags & BP_NONBLOCK)) return -1;
        if (unix_wait(fd, sending ? POLLOUT : POLLIN, s->deadline) < 0) return -1;
    }
}

int base_packet_sendv(int fd, const struct iovec *iov, size_t niov, const int *fds,
                      size_t nfds, const struct base_packet_spec *s)
{
    size_t len;
    if (packet_size(iov, niov, s, &len) < 0) return -1;
    if (len < s->min_bytes || len > s->max_bytes || nfds < s->min_fds || nfds > s->max_fds ||
        (nfds && !fds)) { errno = EINVAL; return -1; }
    union packet_control space = { 0 };
    struct msghdr m = { .msg_iov = (struct iovec *)iov, .msg_iovlen = niov };
    size_t rights = nfds ? CMSG_SPACE(nfds * sizeof(int)) : 0;
    if (rights || (s->flags & BP_CREDENTIALS)) {
        m.msg_control = space.bytes;
        m.msg_controllen = rights + ((s->flags & BP_CREDENTIALS) ? CMSG_SPACE(sizeof(struct ucred)) : 0);
    }
    if (rights) {
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        *c = (struct cmsghdr){ .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS,
                               .cmsg_len = CMSG_LEN(nfds * sizeof(int)) };
        memcpy(CMSG_DATA(c), fds, nfds * sizeof(int));
    }
    if (s->flags & BP_CREDENTIALS) {
        struct cmsghdr *c = (void *)(space.bytes + rights);
        struct ucred u = { .pid = getpid(), .uid = getuid(), .gid = getgid() };
        *c = (struct cmsghdr){ .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_CREDENTIALS,
                               .cmsg_len = CMSG_LEN(sizeof u) };
        memcpy(CMSG_DATA(c), &u, sizeof u);
    }
    ssize_t n = packet_io(fd, &m, s, 1);
    if (n < 0) return -1;
    if ((size_t)n != len) { errno = EIO; return -1; }
    return 0;
}

ssize_t base_packet_recvv(int fd, const struct iovec *iov, size_t niov, int *fds,
                          const struct base_packet_spec *s, struct base_packet_result *r)
{
    size_t cap;
    if (r) *r = (struct base_packet_result){ 0 };
    if (packet_size(iov, niov, s, &cap) < 0) return -1;
    if ((s->max_fds && !fds) || ((s->max_fds || (s->flags & BP_CREDENTIALS)) && !r)) {
        errno = EINVAL; return -1;
    }
    union packet_control space;
    struct msghdr m = { .msg_iov = (struct iovec *)iov, .msg_iovlen = niov,
                        .msg_control = space.bytes, .msg_controllen = sizeof space.bytes };
    ssize_t n = packet_io(fd, &m, s, 0);
    if (n < 0) return -1;
    int error = (m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || (size_t)n > cap ||
        (size_t)n < s->min_bytes || (size_t)n > s->max_bytes ? EMSGSIZE : 0;
    struct base_packet_result got = { 0 };
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        size_t space_left = m.msg_controllen - (size_t)((unsigned char *)c - space.bytes);
        if (c->cmsg_len < CMSG_LEN(0) || c->cmsg_len > space_left) { error = EPROTO; break; }
        size_t bytes = c->cmsg_len - CMSG_LEN(0);
        if (c->cmsg_level == SOL_SOCKET && (c->cmsg_type == SCM_RIGHTS || c->cmsg_type == SCM_PIDFD)) {
            if (bytes % sizeof(int)) error = EPROTO;
            for (size_t off = 0; off + sizeof(int) <= bytes; off += sizeof(int)) {
                int passed;
                memcpy(&passed, CMSG_DATA(c) + off, sizeof passed);
                if (c->cmsg_type == SCM_PIDFD) {
                    close(passed);
                    if (s->flags & BP_STRICT_CMSG) error = EPROTO;
                } else if (got.nfds < s->max_fds) fds[got.nfds++] = passed;
                else { close(passed); error = EMSGSIZE; }
            }
        } else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
                   (s->flags & BP_CREDENTIALS) && bytes == sizeof(struct ucred) && !got.has_cred) {
            struct ucred u;
            memcpy(&u, CMSG_DATA(c), sizeof u);
            got.cred = (struct base_peer_id){ u.pid, u.uid, u.gid };
            got.has_cred = 1;
        } else if (s->flags & BP_STRICT_CMSG) error = EPROTO;
    }
    if (got.nfds < s->min_fds && !error) error = EMSGSIZE;
    if ((s->flags & BP_CREDENTIALS) && !got.has_cred && !error) error = EPROTO;
    if (error) {
        while (got.nfds) close(fds[--got.nfds]);
        errno = error;
        return -1;
    }
    if (r) *r = got;
    return n;
}

int base_packet_send(int fd, const void *buf, size_t len, const int *fds, size_t count, int flags)
{
    const struct iovec iov = { (void *)buf, len };
    if (flags & ~MSG_DONTWAIT) { errno = EINVAL; return -1; }
    const struct base_packet_spec s = { .max_bytes = len, .max_fds = count, .flags = flags ? BP_NONBLOCK : 0 };
    return base_packet_sendv(fd, &iov, 1, fds, count, &s);
}

int base_packet_printf(int fd, int send_fd, int flags, const char *fmt, ...)
{
    char line[513];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    int rc = -1;
    if (n <= 0 || (size_t)n >= sizeof line) errno = EMSGSIZE;
    else if (send_fd < 0 && flags == MSG_DONTWAIT) {
        /* The sandboxed status channel permits send, not sendmsg. */
        ssize_t wrote;
        do wrote = send(fd, line, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT); while (wrote < 0 && errno == EINTR);
        if (wrote == n) rc = 0;
        else if (wrote >= 0) errno = EIO;
    } else rc = base_packet_send(fd, line, (size_t)n, &send_fd, send_fd >= 0, flags);
    explicit_bzero(line, sizeof line);
    return rc;
}

ssize_t base_packet_recv(int fd, void *buf, size_t len, int *fds, size_t capacity, size_t *count, int flags)
{
    const struct iovec iov = { buf, len };
    if (count) *count = 0;
    if (flags & ~MSG_DONTWAIT) { errno = EINVAL; return -1; }
    const struct base_packet_spec s = { .max_bytes = len, .max_fds = capacity, .flags = flags ? BP_NONBLOCK : 0 };
    struct base_packet_result got;
    ssize_t n = base_packet_recvv(fd, &iov, 1, fds, &s, count ? &got : NULL);
    if (count) *count = got.nfds;
    return n;
}

ssize_t base_packet_pack(char *buf, size_t size, const char *const fields[])
{
    size_t len = 0;
    if (size > SSIZE_MAX) { errno = EINVAL; return -1; }
    for (; *fields; fields++) {
        size_t n = strlen(*fields) + 1;
        if (n > size - len) { errno = EMSGSIZE; return -1; }
        memcpy(buf + len, *fields, n);
        len += n;
    }
    return len ? (ssize_t)len - 1 : 0;
}

int base_packet_fields(char *buf, size_t len, char **fields, int max)
{
    int n = 0;
    if (!len || max <= 0) return 0;
    buf[len] = '\0';
    for (size_t i = 0; i < len && n < max; i += strlen(buf + i) + 1) fields[n++] = buf + i;
    return n;
}

int control_send(int sock, const char *msg, size_t len, const int *fds, int nfds)
{
    if (nfds < 0 || nfds > CONTROL_MAX_FDS || len >= CONTROL_MAX) { errno = EMSGSIZE; return -1; }
    return base_packet_send(sock, msg, len, fds, (size_t)nfds, MSG_DONTWAIT);
}

int control_send_fields(int sock, const char *const *fields)
{
    char msg[CONTROL_MAX];
    ssize_t len = base_packet_pack(msg, sizeof msg, fields);
    return len < 0 ? -1 : control_send(sock, msg, (size_t)len, NULL, 0);
}

int control_recv(int sock, char *msg, size_t size, int *fds, int *nfds)
{
    *nfds = 0;
    if (!size) { errno = EINVAL; return -1; }
    size_t count, cap = size < CONTROL_MAX ? size : CONTROL_MAX;
    ssize_t n = base_packet_recv(sock, msg, cap - 1, fds, CONTROL_MAX_FDS, &count, 0);
    if (n < 0) return -1;
    if (!n) while (count) close(fds[--count]);
    *nfds = (int)count;
    msg[n] = '\0';
    return (int)n;
}

int control_fields(char *msg, int len, char **fields, int max)
{
    return len > 0 ? base_packet_fields(msg, (size_t)len, fields, max) : 0;
}

int base_socket_is(int fd, int family, int type)
{
    int value;
    socklen_t size = sizeof value;
    if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &value, &size) < 0 || value != family) return 0;
    size = sizeof value;
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &value, &size) == 0 && value == type;
}

static int unix_address(const char *path, struct sockaddr_un *a)
{
    if (!path || !*path) { errno = EINVAL; return -1; }
    size_t len = strlen(path);
    if (len >= sizeof a->sun_path) { errno = ENAMETOOLONG; return -1; }
    *a = (struct sockaddr_un){ .sun_family = AF_UNIX };
    memcpy(a->sun_path, path, len + 1);
    return 0;
}

int base_unix_connect(const char *path, int type, const struct base_deadline *d)
{
    struct sockaddr_un a;
    if (unix_address(path, &a) < 0) return -1;
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC | (d ? SOCK_NONBLOCK : 0), 0);
    if (fd < 0) return -1;
    int error = 0;
    for (;;) {
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0 || errno == EISCONN) { error = 0; break; }
        error = errno;
        if (error == EINPROGRESS || error == EALREADY || error == EINTR) {
            if ((type & SOCK_NONBLOCK) && !d) break;
            if (unix_wait(fd, POLLOUT, d) < 0) { error = errno; break; }
            socklen_t len = sizeof error;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) error = errno;
            break;
        }
        /* Unix sockets report EAGAIN (not EINPROGRESS) for a full backlog. */
        if (error != EAGAIN || !d) break;
        int left = base_deadline_left_ms(d);
        if (left <= 0) { error = left ? errno : ETIMEDOUT; break; }
        if (poll(NULL, 0, left < 10 ? left : 10) < 0 && errno != EINTR) { error = errno; break; }
        error = 0;
    }
    if (!error && d && !(type & SOCK_NONBLOCK) && fcntl(fd, F_SETFL, 0) < 0) error = errno;
    if (!error) return fd;
    close(fd);
    errno = error;
    return -1;
}

ssize_t base_packet_exchange(int fd, const void *req, size_t req_len, int send_fd,
                             void *reply, size_t reply_cap, int *recv_fd,
                             const struct base_deadline *d, unsigned flags)
{
    if (recv_fd) *recv_fd = -1;
    if ((!req && req_len) || (!reply && reply_cap) || reply_cap > SSIZE_MAX) { errno = EINVAL; return -1; }
    const struct iovec tx = { (void *)req, req_len }, rx = { reply, reply_cap };
    struct base_packet_spec spec = { .max_bytes = req_len, .max_fds = send_fd >= 0,
                                     .deadline = d, .flags = flags };
    if (base_packet_sendv(fd, &tx, 1, &send_fd, send_fd >= 0, &spec) < 0) return -1;
    spec.max_bytes = reply_cap;
    spec.max_fds = recv_fd != NULL;
    struct base_packet_result r;
    int received = -1;
    ssize_t n = base_packet_recvv(fd, &rx, 1, recv_fd ? &received : NULL, &spec, &r);
    if (n >= 0 && recv_fd) *recv_fd = received;
    return n;
}

int base_unix_exchange(const char *path, const void *req, size_t req_len,
                       char *reply, size_t reply_size, int timeout_ms)
{
    if (!reply || !reply_size || reply_size - 1 > INT_MAX || timeout_ms < 0 || (!req && req_len)) {
        errno = EINVAL;
        return -1;
    }
    int64_t now = base_monotonic_ms();
    if (now < 0) { reply[0] = '\0'; return -1; }
    const struct base_deadline deadline = { CLOCK_MONOTONIC, now + timeout_ms };
    int fd = base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, &deadline);
    if (fd < 0) { reply[0] = '\0'; return -1; }
    ssize_t n = base_packet_exchange(fd, req, req_len, -1, reply, reply_size - 1,
                                     NULL, &deadline, BP_STRICT_CMSG);
    base_close(fd);
    reply[n < 0 ? 0 : (size_t)n] = '\0';
    return (int)n;
}

int base_runtime_socket(const char *name, char *out, size_t size)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || !*runtime) { errno = ENOENT; return -1; }
    if (*runtime != '/' || !name || !*name) { errno = EINVAL; return -1; }
    return base_path_join(out, size, runtime, name);
}

static int peer_attr(int dirfd, const char *name, char *out, size_t size)
{
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t n = base_read_bytes_fd(fd, out, size);
    base_close(fd);
    if (n < 0) return -1;
    if ((size_t)n == size) { errno = EMSGSIZE; return -1; }
    out[n] = '\0';
    return 0;
}

int base_unix_peer(int fd, const struct base_unix_policy *p, struct base_unix_peer *out)
{
    if (!out) { errno = EINVAL; return -1; }
    *out = (struct base_unix_peer){ .pidfd = -1 };
    if (p && ((p->nuids && !p->uids) || (p->flags & ~BASE_UNIX_ALLOW_NO_PIDFD))) {
        errno = EINVAL; return -1;
    }
    struct ucred u;
    socklen_t len = sizeof u;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &len) < 0) return -1;
    if (len != sizeof u || u.pid <= 0) { errno = EPROTO; return -1; }
    out->id = (struct base_peer_id){ u.pid, u.uid, u.gid };
    if (p && p->nuids) {
        size_t i = 0;
        while (i < p->nuids && p->uids[i] != u.uid) i++;
        if (i == p->nuids) { errno = EACCES; return -1; }
    }
    len = sizeof out->pidfd;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERPIDFD, &out->pidfd, &len) < 0) {
        out->pidfd = -1;
        if (!p || !(p->flags & BASE_UNIX_ALLOW_NO_PIDFD) ||
            (errno != ENOPROTOOPT && errno != EOPNOTSUPP)) return -1;
    } else if (len != sizeof out->pidfd || fcntl(out->pidfd, F_SETFD, FD_CLOEXEC) < 0) {
        if (len != sizeof out->pidfd) errno = EPROTO;
        goto fail;
    }
    char path[PATH_MAX], groups[4096];
    int n = snprintf(path, sizeof path, "%s/%ld", p && p->proc_root ? p->proc_root : "/proc", (long)u.pid);
    if (n < 0 || (size_t)n >= sizeof path) { errno = ENAMETOOLONG; goto fail; }
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) goto fail;
    int rc = peer_attr(dir, "cgroup", groups, sizeof groups);
    if (!rc) rc = peer_attr(dir, "comm", out->comm, sizeof out->comm);
    base_close(dir);
    if (rc < 0) goto fail;
    if (out->pidfd >= 0) {
        struct pollfd monitor = { .fd = out->pidfd, .events = POLLIN };
        do { rc = poll(&monitor, 1, 0); } while (rc < 0 && errno == EINTR);
        if (rc != 0) { if (rc > 0) errno = ESRCH; goto fail; }
    }
    /* Unified cgroup v2 only: require the first line to be "0::/...", fail closed otherwise. */
    size_t line_len = strcspn(groups, "\r\n");
    if (strncmp(groups, "0::/", 4) != 0) { errno = EPROTO; goto fail; }
    if (line_len - 3 >= sizeof out->cgroup) { errno = EMSGSIZE; goto fail; }
    memcpy(out->cgroup, groups + 3, line_len - 3);
    out->cgroup[line_len - 3] = '\0';
    size_t comm_len = strcspn(out->comm, "\n");
    while (comm_len && (out->comm[comm_len - 1] == '\r' || out->comm[comm_len - 1] == '\n')) comm_len--;
    out->comm[comm_len] = '\0';
    if (p && p->admit && p->admit(&out->id, out->cgroup, p->arg) <= 0) { errno = EACCES; goto fail; }
    return 0;
fail:
    base_close(out->pidfd);
    out->pidfd = -1;
    return -1;
}

enum base_cgroup_peer_kind base_unix_host_peer(int fd, uid_t uid, const char *proc_root,
                                               struct base_unix_peer *peer)
{
    const struct base_unix_policy policy = { .uids = &uid, .nuids = 1, .proc_root = proc_root,
                                             .flags = BASE_UNIX_ALLOW_NO_PIDFD };
    if (base_unix_peer(fd, &policy, peer) < 0) return BASE_PEER_UNKNOWN;
    enum base_cgroup_peer_kind kind = base_cgroup_peer_kind(peer->cgroup);
    if (kind == BASE_PEER_HOST || kind == BASE_PEER_WINDOW) return kind;
    errno = EACCES;
    return BASE_PEER_UNKNOWN;
}

void base_unix_peer_close(struct base_unix_peer *p)
{
    if (!p) return;
    if (p->pidfd >= 0) close(p->pidfd);
    *p = (struct base_unix_peer){ .pidfd = -1 };
}

int base_cgroup_peer_name(const char *cgroup, const char *prefix, char *out, size_t cap)
{
    if (!cgroup || !prefix || !*prefix || !out || !cap) { errno = EINVAL; return -1; }
    out[0] = '\0';
    size_t n = strlen(prefix);
    if (strncmp(cgroup, prefix, n)) return 0;
    const char *name = cgroup + n;
    n = strcspn(name, "/\r\n");
    if (!n) return 0;
    if (n >= cap) { errno = ENAMETOOLONG; return -1; }
    memcpy(out, name, n);
    out[n] = '\0';
    return 1;
}

enum base_cgroup_peer_kind base_cgroup_peer_kind(const char *cgroup)
{
    if (cgroup && !strncmp(cgroup, "0::/", 4)) cgroup += 3;
    if (!cgroup || cgroup[0] != '/') return BASE_PEER_UNKNOWN;
    char name[64];
    int rc = base_cgroup_peer_name(cgroup, "/app_", name, sizeof name);
    if (rc < 0) return BASE_PEER_UNKNOWN;
    if (!rc) return strncmp(cgroup, "/app_", 5) ? BASE_PEER_HOST : BASE_PEER_UNKNOWN;
    if (!base_valid_app_name(name, 1)) return BASE_PEER_UNKNOWN;
    return base_native_window_name(name) ? BASE_PEER_WINDOW : BASE_PEER_CONTAINER;
}

int base_open_request(const char *path, const char *with, const char *target,
                      int timeout_ms, char *why, size_t size)
{
    struct sockaddr_un a;
    char request[PATH_MAX + 128], reply[512];
    if (!target) target = "";
    int n = with ? snprintf(request, sizeof request, "with %s %s", with, target)
                 : snprintf(request, sizeof request, "open %s", target);
    if (!path || !*path || strlen(path) >= sizeof a.sun_path || timeout_ms < 0 ||
        (with && strchr(with, '\n')) || strchr(target, '\n') || n < 0 || (size_t)n >= sizeof request) {
        snprintf(why, size, "%s", "invalid or oversized open request");
        errno = EINVAL;
        return -3;
    }
    struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    int fd = base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, &d);
    const struct iovec tx = { request, (size_t)n }, rx = { reply, sizeof reply - 1 };
    struct base_packet_spec spec = { .max_bytes = (size_t)n, .deadline = &d, .flags = BP_STRICT_CMSG };
    int sent = fd >= 0 && base_packet_sendv(fd, &tx, 1, NULL, 0, &spec) == 0;
    spec.max_bytes = sizeof reply - 1;
    ssize_t got = sent ? base_packet_recvv(fd, &rx, 1, NULL, &spec, NULL) : -1;
    int saved = got == 0 ? ECONNRESET : errno;
    if (fd >= 0) close(fd);
    if (!sent) {
        snprintf(why, size, "cannot reach %s: %s", path, strerror(saved));
        errno = saved;
        return -1;
    }
    if (got <= 0) {
        snprintf(why, size, "no reply from %s: %s", path, strerror(saved));
    } else {
        reply[got] = '\0';
        if (!memchr(reply, '\0', (size_t)got) && (!strcmp(reply, "ok") || !strncmp(reply, "ok ", 3))) {
            if (size) why[0] = '\0';
            return 0;
        }
        saved = EPROTO;
        const char *detail = !strncmp(reply, "error ", 6) ? reply + 6 : reply;
        snprintf(why, size, "%s", *detail ? detail : "invalid open reply");
    }
    errno = saved;
    return -2;
}

int base_display_hold(int *view)
{
    static const char ask_view[] = "view-hold", ask_display[] = "display-hold";
    char reply[64];
    /* Process 1 answers at once but for what it does itself: a freeze or a
     * sleep's hooks can take it some seconds. */
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    int fd = base_unix_connect(LOCACHY_POWER_SOCK, SOCK_SEQPACKET, &deadline);
    if (fd < 0) return -1;
    ssize_t n;
    if (view) {
        n = base_packet_exchange(fd, ask_view, sizeof ask_view - 1, -1, reply, sizeof reply, NULL, &deadline, BP_STRICT_CMSG);
        if (n == 2 && !memcmp(reply, "ok", 2)) { *view = 1; return fd; }
        /* An older process 1 knows display-hold alone and answers "error ..." while keeping the socket. */
        if (n < 6 || memcmp(reply, "error ", 6)) {
            int error = n < 0 ? errno : n == 0 ? ECONNRESET : EPROTO;
            close(fd);
            errno = error;
            return -1;
        }
        *view = 0;
    }
    n = base_packet_exchange(fd, ask_display, sizeof ask_display - 1, -1, reply, sizeof reply, NULL, &deadline, BP_STRICT_CMSG);
    if (n == 2 && !memcmp(reply, "ok", 2)) return fd;
    int error = n < 0 ? errno : n == 0 ? ECONNRESET : EPROTO; /* closed: every slot is taken */
    close(fd);
    errno = error;
    return -1;
}

/* Whether a restart or power-off request can reach process 1 or a terminal session
 * (over SSH, the session's own sudo runs the helper). */
int base_power_ready(void)
{
    return control_fd() >= 0 || (tty_backend_active && tty_backend_active());
}

/* With neither, nothing is sent and the call returns: a window has no way to reach
 * process 1, and the caller says so before asking. */
static void power_action(const char *verb, const char *cmd, int sig)
{
    const char *const msg[] = { verb, NULL };
    if (control_fd() >= 0) {
        if (control_send_fields(ctl, msg) == 0) pause();
        else fprintf(stderr, "%s: cannot reach process 1: %s\n", verb, strerror(errno));
    } else if (tty_backend_active && tty_backend_active()) {
        if (tty_backend_close) tty_backend_close();
        if (geteuid() != 0) {
            execl(cmd, verb, (char *)NULL);
            fprintf(stderr, "%s: exec %s: %s\n", verb, cmd, strerror(errno));
            _exit(127);
        }
        fprintf(stderr, "%s: requested (if a system job is running, init waits for it to finish).\n", verb);
        fflush(stderr);
        if (kill(1, sig) < 0) {
            fprintf(stderr, "%s: signal init: %s\n", verb, strerror(errno));
            _exit(1);
        }
        _exit(0);
    }
}

__attribute__((weak)) void base_reboot(void)
{
    power_action("reboot", "/usr/local/bin/reboot", SIGTERM);
}

__attribute__((weak)) void base_poweroff(void)
{
    power_action("poweroff", "/usr/local/bin/poweroff", SIGUSR2);
}

void base_console_restore(int fd, int keyboard_mode)
{
    int mode;
    if (fd < 0 || ioctl(fd, KDGETMODE, &mode) < 0) return;
    /* Also called on fatal-signal cleanup; do not use stdio here. */
    ioctl(fd, KDSKBMODE, keyboard_mode < 0 ? K_UNICODE : keyboard_mode);
    ioctl(fd, KDSETMODE, KD_TEXT);
    tcflush(fd, TCIFLUSH);
}

int base_console_take(int fd, int *keyboard_mode)
{
    int mode;
    if (ioctl(fd, KDGETMODE, &mode) < 0) return -1;
    if (ioctl(fd, KDGKBMODE, keyboard_mode) < 0 || *keyboard_mode == K_OFF) *keyboard_mode = K_UNICODE;
    if (ioctl(fd, KDSETMODE, KD_GRAPHICS) == 0 && ioctl(fd, KDSKBMODE, K_OFF) == 0) return 0;
    int error = errno;
    base_console_restore(fd, *keyboard_mode);
    say("console: take graphics mode: %s", strerror(error));
    errno = error;
    return -1;
}

int base_unix_listen(const char *path, int type, mode_t mode)
{
    struct sockaddr_un addr;
    if (unix_address(path, &addr) < 0) return -1;
    unlink(path);
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    mode_t prev = umask(0177);
    int bound = bind(fd, (struct sockaddr *)&addr, sizeof addr) == 0;
    int bind_errno = errno;
    umask(prev);
    errno = bind_errno;
    if (bound && chmod(path, mode) == 0 && listen(fd, 16) == 0) return fd;
    int error = errno;
    if (bound) unlink(path);
    close(fd);
    errno = error;
    return -1;
}

#ifdef CONFIG_OPENSSL
#include "tls.h"

int base_tls_alpn_select(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                         const unsigned char *in, unsigned int inlen, void *arg)
{
    const unsigned char *wire = arg;
    unsigned char *selected;
    (void)ssl;
    if (!wire || SSL_select_next_proto(&selected, outlen, wire, 1u + wire[0], in, inlen) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}
#endif
