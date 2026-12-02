/* The control channel to process 1 (internal.h) as far as it needs nothing
 * of the screen, the keys, the pointer or the clipboard: its descriptor and
 * messages; the power requests that need only them, and listening sockets
 * (base.h). control.c has what needs those (what process 1 gives and takes
 * back, requests that wait for its answer), so a program that uses only these
 * links none of it. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "internal.h"
#include "tty-backend.h"

#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif
static int ctl = -2; /* -2: $LOCACHY_CONTROL not read yet */

int control_fd(void)
{
    if (ctl == -2) {
        const char *s = getenv("LOCACHY_CONTROL");
        ctl = s != NULL ? atoi(s) : -1;
        /* Keep it from children this program may start (a shell in term, the
         * shared display's compositor and its clients): the descriptor, and
         * the name, as a child would find another descriptor at that number
         * (its own Wayland connection) and break it with a control message. */
        unsetenv("LOCACHY_CONTROL");
        if (ctl >= 0) {
            fcntl(ctl, F_SETFD, FD_CLOEXEC);
        }
    }
    return ctl;
}

int control_send(int sock, const char *msg, size_t len, const int *fds, int nfds)
{
    char space[CMSG_SPACE(sizeof(int) * CONTROL_MAX_FDS)] = { 0 };
    struct iovec iov = { .iov_base = (void *)msg, .iov_len = len };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };

    if (nfds > 0) {
        m.msg_control = space;
        m.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)nfds);
    }
    return sendmsg(sock, &m, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

int control_send_fields(int sock, const char *const *fields)
{
    char msg[CONTROL_MAX];
    size_t len = 0;

    for (; *fields != NULL; fields++) {
        size_t n = strlen(*fields) + 1;
        if (len + n > sizeof msg) {
            return -1;
        }
        memcpy(msg + len, *fields, n);
        len += n;
    }
    return control_send(sock, msg, len ? len - 1 : 0, NULL, 0);
}

int control_recv(int sock, char *msg, size_t size, int *fds, int *nfds)
{
    char space[CMSG_SPACE(sizeof(int) * CONTROL_MAX_FDS)];
    struct iovec iov = { .iov_base = msg, .iov_len = size - 1 };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1,
                        .msg_control = space, .msg_controllen = sizeof space };

    *nfds = 0;
    ssize_t n = recvmsg(sock, &m, MSG_CMSG_CLOEXEC);
    if (n < 0) {
        return -1;
    }
    msg[n] = '\0';
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c != NULL; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            memcpy(fds + *nfds, CMSG_DATA(c), sizeof(int) * (size_t)k);
            *nfds += k;
        }
    }
    return (int)n;
}

int control_fields(char *msg, int len, char **fields, int max)
{
    int n = 0;

    for (int i = 0; i < len && n < max; i += (int)strlen(msg + i) + 1) {
        fields[n++] = msg + i;
    }
    return n;
}

static void tty_power_action(const char *cmd, const char *name, int sig)
{
    if (tty_backend_close) tty_backend_close();
    if (geteuid() != 0) {
        execl(cmd, name, (char *)NULL);
        fprintf(stderr, "%s: exec %s: %s\n", name, cmd, strerror(errno));
        _exit(127);
    }
    fprintf(stderr, "%s: requested (if a system job is running, init waits for it to finish).\n", name);
    fflush(stderr);
    if (kill(1, sig) < 0) {
        fprintf(stderr, "%s: signal init: %s\n", name, strerror(errno));
        _exit(1);
    }
    _exit(0);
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
        control_send_fields(ctl, msg);
        pause();
    } else if (tty_backend_active && tty_backend_active()) {
        tty_power_action(cmd, verb, sig);
    }
}

void base_reboot(void)
{
    power_action("reboot", "/usr/local/bin/reboot", SIGTERM);
}

void base_poweroff(void)
{
    power_action("poweroff", "/usr/local/bin/poweroff", SIGUSR2);
}

int base_unix_listen(const char *path, int type, mode_t mode)
{
    if (!path || !path[0]) {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    size_t len = strlen(path);
    if (len >= sizeof addr.sun_path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(addr.sun_path, path, len + 1);
    unlink(path);
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    if (chmod(path, mode) < 0 || listen(fd, 16) < 0) {
        int saved = errno;
        close(fd);
        unlink(path);
        errno = saved;
        return -1;
    }
    return fd;
}
