/*
 * extdisplay's end of extdisplay-ipc.h: starting extdisplay-worker as nobody with no groups and no
 * new privileges, and checking everything it sends. A message of the wrong
 * size, a descriptor where none belongs, or a picture memfd that is not
 * sealed or not exactly its picture's size is the worker having failed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extdisplay-ipc.h"
#include "extdisplay-protocol.h"
#include "exec.h"
#include "sandbox.h"
#include "session.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

pid_t extdisplay_worker_spawn_hw(int transport, int render_fd, int *ipc)
{
    int sv[2];
    uid_t uid;
    gid_t gid;
    if (transport < 0) { errno = EBADF; return -1; }
    if (geteuid() != 0) {
        errno = EPERM; /* it could not drop to nobody */
        return -1;
    }
    if (base_sandbox_nobody(&uid, &gid) < 0) {
        errno = ESRCH; /* no unprivileged user to run it as */
        return -1;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) < 0) return -1;
    int buf = 1024 * 1024;
    for (int i = 0; i < 2; i++) {
        (void)setsockopt(sv[i], SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
        (void)setsockopt(sv[i], SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    }
    const struct base_fd_map map[] = {
        { sv[1], EXTDISPLAY_IPC_FD }, { transport, EXTDISPLAY_TRANSPORT_FD },
        { render_fd, EXTDISPLAY_RENDER_FD },
    };
    const struct base_child_sandbox sandbox = { .uid = uid, .gid = gid, .cwd = "/",
        .flags = BASE_SANDBOX_SESSION | BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS |
                 BASE_SANDBOX_NNP | BASE_SANDBOX_NO_ROOT };
    sigset_t none;
    sigemptyset(&none);
    char *const argv[] = { "extdisplay-worker", NULL }, *const env[] = { "LANG=C", "PATH=/usr/bin", NULL };
    const struct base_child_spec spec = { .path = EXTDISPLAY_WORKER_PATH, .argv = argv, .envp = env,
        .map = map, .nmaps = sizeof map / sizeof *map - (render_fd < 0), .mask = &none, .sandbox = &sandbox,
        .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL };
    struct base_child process;
    pid_t pid = base_child_start(&process, &spec) == 0 ? process.pid : -1;
    if (pid > 0) {
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        for (size_t n = base_child_pollfds(&process, fds, NULL); n;) close(fds[--n].fd);
    }
    close(sv[1]);
    if (pid < 0) {
        close(sv[0]);
        return -1;
    }
    *ipc = sv[0];
    return pid;
}

int extdisplay_ipc_send(int fd, struct extdisplay_ipc *m)
{
    m->magic = EXTDISPLAY_IPC_MAGIC;
    m->reserved = 0;
    return base_packet_send(fd, m, sizeof *m, NULL, 0, MSG_DONTWAIT);
}

int extdisplay_ipc_recv_fds(int fd, struct extdisplay_ipc *m, int *fds, unsigned max_fds, unsigned *nfds_out)
{
    const struct iovec iov = { m, sizeof *m };
    const struct base_packet_spec spec = {
        .min_bytes = sizeof *m, .max_bytes = sizeof *m,
        .max_fds = max_fds < EXTDISPLAY_DMABUF_MAX_PLANES ? max_fds : EXTDISPLAY_DMABUF_MAX_PLANES,
        .flags = BP_NONBLOCK | BP_STRICT_CMSG,
    };
    struct base_packet_result got;
    if (nfds_out) *nfds_out = 0;
    if (base_packet_recvv(fd, &iov, 1, fds, &spec, &got) < 0) {
        for (unsigned i = 0; i < max_fds; i++) fds[i] = -1;
        if (errno == EMSGSIZE) errno = EPROTO;
        return -1;
    }
    unsigned nfds = (unsigned)got.nfds;
    for (unsigned i = nfds; i < max_fds; i++) fds[i] = -1;
    int fd_bad = m->op == EXTDISPLAY_IPC_FRAME ? nfds != 1 :
                 m->op != EXTDISPLAY_IPC_DMABUF && nfds != 0;
    int dmabuf_bad = 0;
    if (m->op == EXTDISPLAY_IPC_DMABUF) {
        struct extdisplay_dmabuf info;
        if (m->length != sizeof info) dmabuf_bad = 1;
        else {
            memcpy(&info, m->text, sizeof info);
            int cached = !info.num_planes && !info.num_objects;
            dmabuf_bad = info.num_objects != nfds || (info.generation && info.slot >= EXTDISPLAY_DMABUF_SLOTS) ||
                         (cached ? !info.generation : !info.num_objects || !info.num_planes ||
                                   info.num_planes > EXTDISPLAY_DMABUF_MAX_PLANES ||
                                   info.num_objects > EXTDISPLAY_DMABUF_MAX_PLANES);
            for (uint32_t i = 0; !dmabuf_bad && i < info.num_planes; i++)
                if (info.object_index[i] >= info.num_objects) dmabuf_bad = 1;
        }
    }
    if (m->magic != EXTDISPLAY_IPC_MAGIC || m->reserved || m->length > EXTDISPLAY_IPC_TEXT ||
        (m->op != EXTDISPLAY_IPC_FRAME && m->bytes) || fd_bad || dmabuf_bad ||
        ((m->op == EXTDISPLAY_IPC_CAPS_LOCK_STATE || m->op == EXTDISPLAY_IPC_SCREEN_STATE) &&
         (m->width > 1 || m->height || m->length)) ||
        ((m->op == EXTDISPLAY_IPC_CAPS_LOCK_TOGGLE || m->op == EXTDISPLAY_IPC_RELEASE) &&
         (m->width || m->height || m->length))) {
        for (unsigned i = 0; i < nfds; i++) {
            close(fds[i]);
            fds[i] = -1;
        }
        errno = EPROTO;
        return -1;
    }
    if (nfds_out) *nfds_out = nfds;
    return 0;
}

void *extdisplay_frame_map(int fd, const struct extdisplay_ipc *m)
{
    const unsigned int need = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL;
    size_t expected;
    if (m->op != EXTDISPLAY_IPC_FRAME || m->length || extdisplay_dimensions(m->width, m->height, &expected) < 0 ||
        m->bytes != expected) return NULL;
    return base_memfd_map_sealed(fd, expected, need, 0);
}
