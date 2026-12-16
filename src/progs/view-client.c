/*
 * view's end of view-proto.h: starting view-render as the user in its
 * sandbox, and the messages to and from it. Nothing view-render sends is
 * trusted: a reply of the wrong size, with more than one descriptor or a
 * memfd that can still shrink is treated as view-render having gone.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include "exec.h"
#include "file-io.h"
#include "sandbox.h"
#include "session.h"
#include "view-proto.h"

/* Tests run a renderer they built; never chosen at run time (view is root). */
#ifdef VIEW_RENDER_TEST_PATH
#define RENDER_PATH VIEW_RENDER_TEST_PATH
#else
#define RENDER_PATH VIEW_RENDER_PATH
#endif

pid_t view_spawn(int *sock)
{
    struct base_user user;
    if (base_user(VIEW_USER, &user) < 0) return -1;
    if (!user.uid || !user.gid || !user.home[0] || !user.name[0]) { errno = EINVAL; return -1; }
    char env_home[sizeof user.home + sizeof "HOME="], env_user[sizeof user.name + sizeof "USER="];
    snprintf(env_home, sizeof env_home, "HOME=%s", user.home);
    snprintf(env_user, sizeof env_user, "USER=%s", user.name);
    char *const env[] = { env_home, env_user, "LANG=C.UTF-8", "PATH=/usr/bin", NULL };
    const struct base_child_sandbox sandbox = {
        .uid = user.uid, .gid = user.gid, .cwd = user.home,
        .flags = BASE_SANDBOX_SESSION | BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS |
                 BASE_SANDBOX_CLEAR_CAPS | BASE_SANDBOX_NNP | BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NEWNET,
    };
    int err = fcntl(STDERR_FILENO, F_GETFD) < 0 ? BASE_FD_NULL : STDERR_FILENO;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) return -1;
    const struct base_fd_map map[] = { { err, STDERR_FILENO }, { sv[1], VIEW_RENDER_FD } };
    char *const argv[] = { "view-render", NULL };
    sigset_t none;
    sigemptyset(&none);
    const struct base_child_spec spec = { .path = RENDER_PATH, .argv = argv, .envp = env,
        .map = map, .nmaps = sizeof map / sizeof *map, .mask = &none, .sandbox = &sandbox,
        .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL };
    struct base_child process;
    if (base_child_start(&process, &spec) < 0) {
        int error = errno;
        close(sv[1]);
        close(sv[0]);
        errno = error;
        return -1;
    }
    struct pollfd fds[BASE_CHILD_POLL_MAX];
    for (size_t n = base_child_pollfds(&process, fds, NULL); n;) close(fds[--n].fd);
    close(sv[1]);
    *sock = sv[0];
    return process.pid;
}

int view_send(int sock, struct view_request *r)
{
    static uint32_t serial;
    r->serial = ++serial;
    r->text[VIEW_TEXT - 1] = '\0';
    return base_packet_send(sock, r, sizeof *r, NULL, 0, 0);
}

int view_recv(int sock, struct view_reply *r, int *fd)
{
    size_t count;
    *fd = -1;
    ssize_t n = base_packet_recv(sock, r, sizeof *r, fd, 1, &count, 0);
    if (n != (ssize_t)sizeof *r || (r->size > 0) != (count == 1)) {
        if (count) close(*fd);
        *fd = -1;
        return -1;
    }
    r->text[VIEW_TEXT - 1] = '\0';
    return 0;
}

int view_call(int sock, struct view_request *r, struct view_reply *rep, int *fd)
{
    if (view_send(sock, r) < 0) return -1;
    for (;;) {
        if (view_recv(sock, rep, fd) < 0) return -1;
        if (rep->serial == r->serial && rep->op == r->op) return 0;
        if (*fd >= 0) close(*fd);
        *fd = -1;
        if (rep->serial == r->serial) return -1;
    }
}

void *view_map(int fd, uint64_t size)
{
    /* Require the size and contents to stay fixed while mapped. */
    return size > SIZE_MAX ? NULL : base_memfd_map_sealed(fd, (size_t)size, F_SEAL_WRITE, BASE_MEMFD_AT_LEAST);
}
