/*
 * view's end of view-proto.h: starting view-render as the user in its
 * sandbox, and the messages to and from it. Nothing view-render sends is
 * trusted: a reply of the wrong size, with more than one descriptor or a
 * memfd that can still shrink is treated as view-render having gone.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <pwd.h>
#include <sched.h>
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

static uint32_t serial;

/* The renderer needs a fresh isolated network namespace, not an existing
 * namespace fd (the base child's NETNS flag joins an existing one). */
static void child(int sock, const struct base_child_sandbox *sandbox, pid_t parent, char *const env[], int err)
{
    /* stderr is view's log; the separate session keeps it from being the
     * renderer's controlling terminal. Supplementary groups are not inherited. */
    const struct base_fd_map map[] = {
        { BASE_FD_NULL, STDIN_FILENO }, { BASE_FD_NULL, STDOUT_FILENO },
        { err, STDERR_FILENO }, { sock, VIEW_RENDER_FD },
    };
    sigset_t none;
    sigemptyset(&none);
    if (sigprocmask(SIG_SETMASK, &none, NULL) == 0 && unshare(CLONE_NEWNET) == 0 &&
        base_child_prepare_fds(map, sizeof map / sizeof map[0], 3) == 0 &&
        base_child_apply_sandbox(sandbox, parent) == 0) {
        char *const argv[] = { "view-render", NULL };
        execve(RENDER_PATH, argv, env);
    }
    _exit(127);
}

pid_t view_spawn(int *sock)
{
    struct passwd *pw = getpwuid(VIEW_USER);
    if (!pw || !pw->pw_uid || !pw->pw_gid || !pw->pw_dir || !pw->pw_name) return -1;
    static char env_home[4096 + 8], env_user[256 + 8];
    if (snprintf(env_home, sizeof env_home, "HOME=%s", pw->pw_dir) >= (int)sizeof env_home ||
        snprintf(env_user, sizeof env_user, "USER=%s", pw->pw_name) >= (int)sizeof env_user) {
        return -1;
    }
    char *const env[] = { env_home, env_user, "LANG=C.UTF-8", "PATH=/usr/bin", NULL };
    const struct base_child_sandbox sandbox = {
        .uid = pw->pw_uid, .gid = pw->pw_gid, .cwd = env_home + 5,
        .flags = BASE_SANDBOX_SESSION | BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS |
                 BASE_SANDBOX_CLEAR_CAPS | BASE_SANDBOX_NNP | BASE_SANDBOX_PDEATHSIG,
    };
    int err = fcntl(STDERR_FILENO, F_GETFD) < 0 ? BASE_FD_NULL : STDERR_FILENO;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) return -1;
    pid_t parent = getpid(), pid = fork();
    if (pid == 0) child(sv[1], &sandbox, parent, env, err);
    close(sv[1]);
    if (pid < 0) {
        close(sv[0]);
        return -1;
    }
    *sock = sv[0];
    return pid;
}

int view_send(int sock, struct view_request *r)
{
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
