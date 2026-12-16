/* Sandboxing for helpers that read untrusted input (base/sandbox.c): the
 * unprivileged user, the privilege drop, a Landlock ruleset that grants
 * nothing, and seccomp filters behind one architecture check. Used by
 * extdisplay-broker's pump, extdisplay-worker and extdisplay-advertise. */
#ifndef LOCACHY_SANDBOX_H
#define LOCACHY_SANDBOX_H

#include <sys/resource.h>
#include <sys/types.h>
#include <linux/filter.h>

enum base_child_sandbox_flags {
    BASE_SANDBOX_IDS = 1, BASE_SANDBOX_CLEAR_GROUPS = 2, BASE_SANDBOX_INITGROUPS = 4,
    BASE_SANDBOX_CLEAR_CAPS = 8, BASE_SANDBOX_PDEATHSIG = 16, BASE_SANDBOX_NNP = 32,
    BASE_SANDBOX_NETNS = 64, BASE_SANDBOX_CGROUP = 128,
    BASE_SANDBOX_GROUP = 256, BASE_SANDBOX_SESSION = 512,
    BASE_SANDBOX_NEWNET = 1024, BASE_SANDBOX_NO_ROOT = 2048, BASE_SANDBOX_NONDUMPABLE = 4096
};
struct base_child_sandbox {
    uid_t uid;
    gid_t gid;
    const char *user, *cwd;
    unsigned flags;
    int netns_fd, cgroup_dirfd;
    int death_signal; /* 0 defaults to SIGKILL when PDEATHSIG is set */
};
/* Irreversible operations in the child. Discard the child on failure. */
int base_child_apply_sandbox(const struct base_child_sandbox *s, pid_t parent);

/* nobody's uid and gid from the user database (never uid or gid 0): 0, or -1. */
int base_sandbox_nobody(uid_t *uid, gid_t *gid);
/* 1 when the process has no effective, permitted or inheritable capability. */
int base_sandbox_no_caps(void);
/* Empty the bounding and ambient capability sets, drop supplementary groups
 * and become uid/gid (real, effective and saved), then check all of it. A
 * credential change clears the parent-death signal: with parent > 0 it is set
 * again (SIGKILL) and parent must still be the parent. 0, or -1. */
int base_sandbox_drop(uid_t uid, gid_t gid, pid_t parent);
/* Install a seccomp filter: the architecture check (any other architecture,
 * and on x86-64 the x32 ABI, kill the process) with the syscall number loaded,
 * then body (n instructions, jumps relative within it). 0, or -1 (ENOSYS on an
 * architecture without a check). */
int base_seccomp_install(const struct sock_filter *body, unsigned short n);

/* Equal soft/hard ceilings; RLIM_INFINITY leaves that limit unchanged. */
struct base_sandbox_limits { rlim_t as, nofile, core, nproc, fsize, memlock; };
/* For a child already at its intended credentials: set/verify NNP, clear
 * dumpability, apply ceilings, deny all via Landlock and install BPF.
 * Discard the child on any failure (nonzero). */
int base_sandbox_harden(const struct base_sandbox_limits *lim, const struct sock_filter *bpf, unsigned short nbpf);

#endif
