/* locachy-net-udev: keep locachy-net's net-only systemd-udevd restricted to
 * SUBSYSTEM=net kernel events (via a kernel-verified BPF socket filter passed
 * over standard systemd LISTEN_FDS socket activation) and relay host-enriched
 * non-net udev broadcasts verbatim into locachy-net. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/netlink.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

enum {
    UEVENT_GROUP_KERNEL = 1u,
    UEVENT_GROUP_UDEV = 2u,
    UDEV_LISTEN_FD = 3,
    NET_UDEVD_RCVBUF = 128 * 1024 * 1024,
    RELAY_RCVBUF = 16 * 1024 * 1024,
    BPF_SCAN_LIMIT = 1024,
    BPF_ACCEPT_LEN = 0x40000,
    LIBUDEV_HDR_MIN = 32,
};

static volatile sig_atomic_t relay_stop;

static void on_stop_signal(int sig)
{
    (void)sig;
    relay_stop = 1;
}

static int open_raw_uevent(unsigned int groups, int rcvbuf, int cloexec)
{
    int type = SOCK_RAW | (cloexec ? SOCK_CLOEXEC : 0);
    int fd = socket(AF_NETLINK, type, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof one) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    if (rcvbuf > 0 && setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof rcvbuf) < 0)
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof sa);
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = groups;
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static int in_initial_userns(void)
{
    FILE *f = fopen("/proc/self/uid_map", "r");
    if (!f) return 1;
    unsigned long inside = 0, outside = 0, len = 0;
    int ok = fscanf(f, " %lu %lu %lu", &inside, &outside, &len) == 3 &&
             inside == 0 && outside == 0 && len == 4294967295UL;
    fclose(f);
    return ok;
}

static int attach_net_filter(int fd)
{
    /* Match "\0SUBSYSTEM=net\0" in skb[0..BPF_SCAN_LIMIT-1] using kernel-verified
     * eBPF socket filter; BPF_LD|BPF_IND loads big-endian words and drops on OOB. */
    const struct bpf_insn prog[] = {
        /*  0 */ { BPF_ALU64 | BPF_MOV | BPF_X, BPF_REG_6, BPF_REG_1, 0, 0 },
        /*  1 */ { BPF_LDX | BPF_W | BPF_MEM, BPF_REG_8, BPF_REG_6, 0, 0 },
        /*  2 */ { BPF_ALU64 | BPF_MOV | BPF_K, BPF_REG_7, 0, 0, 0 },
        /*  3 */ { BPF_JMP | BPF_JGE | BPF_K, BPF_REG_7, 0, 14, BPF_SCAN_LIMIT },
        /*  4 */ { BPF_JMP | BPF_JGE | BPF_X, BPF_REG_7, BPF_REG_8, 13, 0 },
        /*  5 */ { BPF_LD | BPF_B | BPF_IND, 0, BPF_REG_7, 0, 0 },
        /*  6 */ { BPF_JMP | BPF_JNE | BPF_K, BPF_REG_0, 0, 9, 0 },
        /*  7 */ { BPF_LD | BPF_W | BPF_IND, 0, BPF_REG_7, 0, 1 },
        /*  8 */ { BPF_JMP | BPF_JNE | BPF_K, BPF_REG_0, 0, 7, 0x53554253 }, /* "SUBS" */
        /*  9 */ { BPF_LD | BPF_W | BPF_IND, 0, BPF_REG_7, 0, 5 },
        /* 10 */ { BPF_JMP | BPF_JNE | BPF_K, BPF_REG_0, 0, 5, 0x59535445 }, /* "YSTE" */
        /* 11 */ { BPF_LD | BPF_W | BPF_IND, 0, BPF_REG_7, 0, 9 },
        /* 12 */ { BPF_JMP | BPF_JNE | BPF_K, BPF_REG_0, 0, 3, 0x4d3d6e65 }, /* "M=ne" */
        /* 13 */ { BPF_LD | BPF_H | BPF_IND, 0, BPF_REG_7, 0, 13 },
        /* 14 */ { BPF_JMP | BPF_JNE | BPF_K, BPF_REG_0, 0, 1, 0x7400 },     /* "t\0" */
        /* 15 */ { BPF_JMP | BPF_JA, 0, 0, 4, 0 },
        /* 16 */ { BPF_ALU64 | BPF_ADD | BPF_K, BPF_REG_7, 0, 0, 1 },
        /* 17 */ { BPF_JMP | BPF_JA, 0, 0, -15, 0 },
        /* 18 */ { BPF_ALU64 | BPF_MOV | BPF_K, BPF_REG_0, 0, 0, 0 },
        /* 19 */ { BPF_JMP | BPF_EXIT, 0, 0, 0, 0 },
        /* 20 */ { BPF_ALU64 | BPF_MOV | BPF_K, BPF_REG_0, 0, 0, BPF_ACCEPT_LEN },
        /* 21 */ { BPF_JMP | BPF_EXIT, 0, 0, 0, 0 },
    };
    union bpf_attr attr;
    memset(&attr, 0, sizeof attr);
    attr.prog_type = BPF_PROG_TYPE_SOCKET_FILTER;
    attr.insn_cnt = (uint32_t)(sizeof prog / sizeof prog[0]);
    attr.insns = (uint64_t)(uintptr_t)prog;
    attr.license = (uint64_t)(uintptr_t)"GPL";
    int pfd = (int)syscall(__NR_bpf, BPF_PROG_LOAD, &attr, sizeof attr);
    if (pfd < 0) return -1;
    int rc = setsockopt(fd, SOL_SOCKET, SO_ATTACH_BPF, &pfd, sizeof pfd);
    int saved = errno;
    close(pfd);
    errno = saved;
    return rc;
}

static int exec_net_udevd(char **argv)
{
    int s = open_raw_uevent(UEVENT_GROUP_KERNEL, NET_UDEVD_RCVBUF, 0);
    if (s < 0) {
        fprintf(stderr, "locachy-net-udev: cannot open kernel uevent socket: %s\n", strerror(errno));
        return 1;
    }
    if (attach_net_filter(s) < 0) {
        int err = errno;
        if (err == EPERM && !in_initial_userns()) {
            fprintf(stderr, "locachy-net-udev: non-initial user namespace cannot load BPF filter; continuing unfiltered\n");
        } else {
            fprintf(stderr, "locachy-net-udev: cannot attach SUBSYSTEM=net BPF filter: %s\n", strerror(err));
            close(s);
            return 1;
        }
    }
    if (s != UDEV_LISTEN_FD) {
        if (dup2(s, UDEV_LISTEN_FD) < 0) {
            fprintf(stderr, "locachy-net-udev: dup2(%d, %d): %s\n", s, UDEV_LISTEN_FD, strerror(errno));
            close(s);
            return 1;
        }
        close(s);
    }
    int flags = fcntl(UDEV_LISTEN_FD, F_GETFD);
    if (flags < 0 || fcntl(UDEV_LISTEN_FD, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
        fprintf(stderr, "locachy-net-udev: cannot clear FD_CLOEXEC on listen fd: %s\n", strerror(errno));
        return 1;
    }
    char pidbuf[32];
    snprintf(pidbuf, sizeof pidbuf, "%ld", (long)getpid());
    if (setenv("LISTEN_PID", pidbuf, 1) < 0 ||
        setenv("LISTEN_FDS", "1", 1) < 0 ||
        setenv("LISTEN_FDNAMES", "systemd-udevd-kernel.socket", 1) < 0) {
        fprintf(stderr, "locachy-net-udev: cannot set LISTEN_* environment: %s\n", strerror(errno));
        return 1;
    }
    execv(argv[0], argv);
    fprintf(stderr, "locachy-net-udev: exec %s: %s\n", argv[0], strerror(errno));
    return 127;
}

static int udev_packet_is_net(const char *buf, size_t len)
{
    if (len < LIBUDEV_HDR_MIN || memcmp(buf, "libudev", 8) != 0 ||
        memcmp(buf + 8, "\xfe\xed\xca\xfe", 4) != 0)
        return -1;
    uint32_t props_off = 0, props_len = 0;
    memcpy(&props_off, buf + 16, sizeof props_off);
    memcpy(&props_len, buf + 20, sizeof props_len);
    if (props_off < LIBUDEV_HDR_MIN || props_off > len || props_len > len - props_off)
        return -1;
    const char *p = buf + props_off, *end = p + props_len;
    while (p < end) {
        const char *nul = memchr(p, '\0', (size_t)(end - p));
        if (!nul) break;
        if ((size_t)(nul - p) == 13 && memcmp(p, "SUBSYSTEM=net", 13) == 0) return 1;
        p = nul + 1;
    }
    return 0;
}

static int relay_host_udev(int host_ns_fd)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    int ns_tx = open_raw_uevent(0u, 0, 1);
    if (ns_tx < 0) {
        fprintf(stderr, "locachy-net-udev: cannot open netns udev transmit socket: %s\n", strerror(errno));
        return 1;
    }
    if (setns(host_ns_fd, CLONE_NEWNET) < 0) {
        fprintf(stderr, "locachy-net-udev: cannot enter host netns (fd %d): %s\n", host_ns_fd, strerror(errno));
        close(ns_tx);
        return 1;
    }
    close(host_ns_fd);

    int host_rx = open_raw_uevent(UEVENT_GROUP_UDEV, RELAY_RCVBUF, 1);
    if (host_rx < 0) {
        fprintf(stderr, "locachy-net-udev: cannot open host udev monitor socket: %s\n", strerror(errno));
        close(ns_tx);
        return 1;
    }

    char buf[16384];
    union {
        char raw[CMSG_SPACE(sizeof(struct ucred))];
        struct cmsghdr align;
    } cbuf;
    struct sockaddr_nl dst;
    memset(&dst, 0, sizeof dst);
    dst.nl_family = AF_NETLINK;
    dst.nl_groups = UEVENT_GROUP_UDEV;

    while (!relay_stop) {
        struct sockaddr_nl src;
        memset(&src, 0, sizeof src);
        struct iovec iov = { .iov_base = buf, .iov_len = sizeof buf };
        struct msghdr msg;
        memset(&msg, 0, sizeof msg);
        msg.msg_name = &src;
        msg.msg_namelen = sizeof src;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf.raw;
        msg.msg_controllen = sizeof cbuf.raw;

        ssize_t n = recvmsg(host_rx, &msg, MSG_TRUNC);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOBUFS) {
                fprintf(stderr, "locachy-net-udev: host udev monitor buffer overflow\n");
                continue;
            }
            fprintf(stderr, "locachy-net-udev: recvmsg failed: %s\n", strerror(errno));
            close(host_rx);
            close(ns_tx);
            return 1;
        }
        if ((size_t)n > sizeof buf || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
            src.nl_groups != UEVENT_GROUP_UDEV)
            continue;
        int root_sender = 0;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_CREDENTIALS &&
                cm->cmsg_len >= CMSG_LEN(sizeof(struct ucred))) {
                struct ucred cred;
                memcpy(&cred, CMSG_DATA(cm), sizeof cred);
                root_sender = (cred.uid == 0);
                break;
            }
        }
        if (!root_sender) continue;
        if (udev_packet_is_net(buf, (size_t)n) != 0) continue;
        if (sendto(ns_tx, buf, (size_t)n, 0, (struct sockaddr *)&dst, sizeof dst) < 0 &&
            errno != ESRCH && errno != ENOBUFS && errno != ECONNREFUSED && errno != EINTR) {
            fprintf(stderr, "locachy-net-udev: sendto netns failed: %s\n", strerror(errno));
        }
    }

    close(host_rx);
    close(ns_tx);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--exec-net-udevd") == 0)
        return exec_net_udevd(argv + 2);
    if (argc == 4 && strcmp(argv[1], "--relay-host-udev") == 0 && strcmp(argv[2], "--host-ns-fd") == 0) {
        char *end = NULL;
        errno = 0;
        long fd = strtol(argv[3], &end, 10);
        if (errno || !end || *end || fd < 3 || fd > 65535) {
            fprintf(stderr, "locachy-net-udev: invalid --host-ns-fd: %s\n", argv[3]);
            return 2;
        }
        return relay_host_udev((int)fd);
    }
    fprintf(stderr, "usage: locachy-net-udev --exec-net-udevd PATH [ARGS...]\n"
                    "       locachy-net-udev --relay-host-udev --host-ns-fd FD\n");
    return 2;
}
