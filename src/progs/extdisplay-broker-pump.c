/* extdisplay-broker-pump.c: the child that meets the network. Forked by extdisplay-broker
 * for one attempt, it enters the session namespace, binds the listener to the
 * leased device's link-local address, prepares OpenSSL, and then gives up
 * everything before it reads a byte from the peer: nobody, no groups, no
 * capabilities (bounding and ambient sets emptied), no_new_privs, not
 * dumpable, resource limits, a Landlock ruleset that grants no path and no
 * TCP bind or connect, and a seccomp filter against new sockets, programs,
 * processes, namespaces, mounts and signals. One connection is accepted; the
 * handshake must be the cable profile; then it pumps bytes until either side
 * ends. It dies with the broker (parent-death signal), so it can never keep
 * the session namespace alive on its own. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <netinet/tcp.h>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include "exec.h"
#include "extdisplay-broker.h"
#include <linux/seccomp.h>

#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif

enum { PUMP_NETNS = 3, PUMP_PLAIN = 4, PUMP_STATUS = 5 };

static void status_send(const char *text)
{
    (void)!send(PUMP_STATUS, text, strlen(text), MSG_NOSIGNAL);
}

static void __attribute__((noreturn)) fail(const char *what)
{
    char line[128];
    snprintf(line, sizeof line, "error %s", what);
    status_send(line);
    _exit(1);
}

/* The three descriptors at fixed numbers, everything else closed: the
 * broker's control socket, home namespace, netlink sockets and state lock
 * never reach the network side. */
static int keep_descriptors(const struct pump_args *a)
{
    const struct base_fd_map map[] = { { a->netns, PUMP_NETNS }, { a->plain, PUMP_PLAIN }, { a->status, PUMP_STATUS } };
    if (a->netns < 0 || a->plain < 0 || a->status < 0 ||
        base_child_prepare_fds(map, sizeof map / sizeof map[0], PUMP_NETNS) < 0) return -1;
    for (int fd = PUMP_NETNS; fd <= PUMP_STATUS; fd++)
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
    return 0;
}

static int make_listener(int ifindex, const struct in6_addr *address)
{
    struct sockaddr_in6 local = { .sin6_family = AF_INET6, .sin6_port = htons(EXTDISPLAY_BROKER_PORT),
                                  .sin6_addr = *address, .sin6_scope_id = (uint32_t)ifindex };
    int one = 1, fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX, &ifindex, sizeof ifindex) < 0 ||
        bind(fd, (struct sockaddr *)&local, sizeof local) < 0 || listen(fd, 1) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

#define DENY(call) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_##call, 0, 1), \
                   BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)

/* The listener exists; the pump needs accept once, then only reads,
 * writes, poll and memory. */
static int seccomp_base(void)
{
    struct sock_filter filter[] = {
        DENY(socket), DENY(socketpair), DENY(connect), DENY(bind), DENY(listen),
        DENY(execve), DENY(execveat), DENY(clone), DENY(clone3),
#ifdef SYS_fork
        DENY(fork), DENY(vfork),
#endif
        DENY(ptrace), DENY(kill), DENY(tkill), DENY(tgkill), DENY(pidfd_open), DENY(pidfd_send_signal),
        DENY(process_vm_readv), DENY(process_vm_writev), DENY(setns), DENY(unshare), DENY(mount),
        DENY(umount2), DENY(pivot_root), DENY(chroot), DENY(open_tree), DENY(move_mount), DENY(fsopen),
        DENY(fsmount), DENY(fsconfig), DENY(fspick), DENY(open_by_handle_at), DENY(name_to_handle_at),
        DENY(io_uring_setup), DENY(io_uring_enter), DENY(io_uring_register), DENY(bpf), DENY(perf_event_open),
        DENY(userfaultfd), DENY(keyctl), DENY(add_key), DENY(request_key), DENY(memfd_create),
        DENY(setuid), DENY(setgid), DENY(setreuid), DENY(setregid), DENY(setresuid), DENY(setresgid),
        DENY(setgroups), DENY(capset), DENY(sendmsg), DENY(sendmmsg), DENY(recvmsg), DENY(recvmmsg),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    return base_seccomp_install(filter, sizeof filter / sizeof filter[0]);
}

static int seccomp_accepted(void)
{
    struct sock_filter filter[] = {
        DENY(accept), DENY(accept4),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    return base_seccomp_install(filter, sizeof filter / sizeof filter[0]);
}

static int sandbox(void)
{
    struct rlimit memory = { 256ul << 20, 256ul << 20 }, files = { 8, 8 }, none = { 0, 0 };
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 || prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
        prctl(PR_SET_DUMPABLE, 0) < 0 || setrlimit(RLIMIT_AS, &memory) < 0 || setrlimit(RLIMIT_NOFILE, &files) < 0 ||
        setrlimit(RLIMIT_CORE, &none) < 0 || setrlimit(RLIMIT_NPROC, &none) < 0 ||
        setrlimit(RLIMIT_FSIZE, &none) < 0 || setrlimit(RLIMIT_MEMLOCK, &none) < 0) {
        return -1;
    }
    return base_landlock_deny_all() == 0 && seccomp_base() == 0 ? 0 : -1;
}

#ifdef EXTDISPLAY_BROKER_TEST_PROBES
/* Test build only: what the sandboxed pump can still do, reported to the
 * broker, which logs it. */
static void probes(void)
{
    char line[256];
    int s = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int ns = open("/proc/1/ns/net", O_RDONLY | O_CLOEXEC);
    int file = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
    pid_t child = fork();
    if (child == 0) _exit(0);
    if (child > 0) (void)base_child_wait(child, 0, 0, NULL);
    int root = setuid(0) == 0;
    int share = unshare(CLONE_NEWNET) == 0;
    snprintf(line, sizeof line, "probe socket=%s open-netns=%s open-file=%s fork=%s setuid0=%s unshare=%s caps=%s uid=%u",
             s < 0 ? "denied" : "allowed", ns < 0 ? "denied" : "allowed", file < 0 ? "denied" : "allowed",
             child < 0 ? "denied" : "allowed", root ? "allowed" : "denied", share ? "allowed" : "denied",
             base_sandbox_no_caps() ? "none" : "some", (unsigned)getuid());
    if (s >= 0) close(s);
    if (ns >= 0) close(ns);
    if (file >= 0) close(file);
    status_send(line);
}
#endif

/* Let any queued TLS alert or close_notify reach the peer before the process
 * exits and SO_LINGER {1,0} turns close into a TCP RST that can overtake it. */
static void drain_peer_close(int tcp)
{
    if (shutdown(tcp, SHUT_WR) != 0) return;
    char discard[4096];
    for (long long end = base_monotonic_ms() + 250;;) {
        long long left = end - base_monotonic_ms();
        struct pollfd p = { tcp, POLLIN, 0 };
        if (left <= 0 || poll(&p, 1, (int)left) <= 0) break;
        ssize_t n = read(tcp, discard, sizeof discard);
        if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) break;
    }
}

void pump_main(struct pump_args *a)
{
    sigset_t none;
    SSL_CTX *ctx;
    SSL *ssl;
    int listener, tcp, one = 1;
    unsigned char warm[16];
    struct sockaddr_in6 peer;
    socklen_t peer_len = sizeof peer;

    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    signal(SIGPIPE, SIG_IGN);
    const struct base_child_sandbox owner = { .flags = BASE_SANDBOX_PDEATHSIG };
    if (base_child_apply_sandbox(&owner, a->parent) < 0 || keep_descriptors(a) < 0) _exit(1);
    const struct base_child_sandbox net = { .flags = BASE_SANDBOX_NETNS, .netns_fd = PUMP_NETNS };
    if (base_child_apply_sandbox(&net, 0) < 0) fail("cannot enter the session namespace");
    close(PUMP_NETNS);
    if ((listener = make_listener(a->ifindex, &a->linklocal)) < 0) fail("cannot listen on the link-local address");
    if (extdisplay_broker_tls_init() < 0 || !(ctx = extdisplay_broker_tls_context(&a->key)) || !(ssl = SSL_new(ctx)) ||
        RAND_bytes(warm, sizeof warm) != 1) {
        fail("TLS setup failed");
    }
    OPENSSL_cleanse(warm, sizeof warm);
    if (base_sandbox_drop(a->uid, a->gid, a->parent) < 0 || sandbox() < 0) fail("sandbox unavailable");
#ifdef EXTDISPLAY_BROKER_TEST_PROBES
    probes();
#endif
    status_send("listening");

    for (;;) {
        long long left = a->deadline_ms - base_monotonic_ms();
        struct pollfd p = { listener, POLLIN, 0 };
        if (left <= 0) {
            status_send("timeout");
            _exit(0);
        }
        int n = poll(&p, 1, left > 60000 ? 60000 : (int)left);
        if (n < 0 && errno != EINTR) fail("poll");
        if (n <= 0) continue;
        tcp = accept4(listener, (struct sockaddr *)&peer, &peer_len, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (tcp >= 0) break;
        if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) fail("accept");
    }
    close(listener);
    if (seccomp_accepted() < 0) fail("sandbox unavailable");
    if (peer.sin6_family != AF_INET6 || !IN6_IS_ADDR_LINKLOCAL(&peer.sin6_addr) ||
        peer.sin6_scope_id != (uint32_t)a->ifindex) {
        status_send("handshake-failed");
        _exit(0);
    }
    (void)setsockopt(tcp, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* Abortive close: when this process dies (killed with the broker) the
     * connection is reset and freed at once, so no orphaned TCP socket
     * keeps the session namespace, and the leased device, alive. */
    struct linger abort_close = { 1, 0 };
    if (setsockopt(tcp, SOL_SOCKET, SO_LINGER, &abort_close, sizeof abort_close) < 0) fail("socket options");
    long long deadline = base_monotonic_ms() + EXTDISPLAY_BROKER_HANDSHAKE_SECONDS * 1000LL;
    if (deadline > a->deadline_ms) deadline = a->deadline_ms;
    int handshake = extdisplay_broker_tls_accept(ssl, tcp, deadline);
    OPENSSL_cleanse(&a->key, sizeof a->key);
    if (handshake < 0) {
        drain_peer_close(tcp);
        status_send(base_monotonic_ms() >= a->deadline_ms ? "timeout" : "handshake-failed");
        _exit(0);
    }
    status_send("paired");
    /* The broker shuts its end of the status socket down to stop the pump. */
    char detail[128] = "";
    int pumped = extdisplay_broker_pump(ssl, tcp, PUMP_PLAIN, PUMP_STATUS, detail, sizeof detail);
    /* close_notify is queued: FIN after it, then up to 250 ms for the peer
     * to close too, so the reset of the abortive close cannot overtake it. */
    drain_peer_close(tcp);
    for (size_t i = 0; detail[i]; i++) {
        unsigned char c = (unsigned char)detail[i];
        if (c < 0x20 || c > 0x7e) detail[i] = ' ';
    }
    char closed_msg[192];
    if (detail[0]) snprintf(closed_msg, sizeof closed_msg, "closed %s", detail);
    else snprintf(closed_msg, sizeof closed_msg, "%s", pumped == 0 ? "closed" : "closed error");
    status_send(closed_msg);
    _exit(0);
}
