/* Sandboxing for helpers that read untrusted input (base/sandbox.c): the
 * unprivileged user, the privilege drop, a Landlock ruleset that grants
 * nothing, and seccomp filters behind one architecture check. Used by
 * extdisplay-broker's pump, extdisplay-worker and extdisplay-advertise. */
#ifndef LOCACHY_SANDBOX_H
#define LOCACHY_SANDBOX_H

#include <sys/types.h>
#include <linux/filter.h>

/* nobody's uid and gid from the user database (never uid or gid 0): 0, or -1. */
int base_sandbox_nobody(uid_t *uid, gid_t *gid);
/* 1 when the process has no effective, permitted or inheritable capability. */
int base_sandbox_no_caps(void);
/* Empty the bounding and ambient capability sets, drop supplementary groups
 * and become uid/gid (real, effective and saved), then check all of it. A
 * credential change clears the parent-death signal: with parent > 0 it is set
 * again (SIGKILL) and parent must still be the parent. 0, or -1. */
int base_sandbox_drop(uid_t uid, gid_t gid, pid_t parent);
/* Restrict the process with a Landlock ruleset that handles every filesystem
 * access, TCP bind and connect, and the signal and abstract-socket scopes the
 * running kernel's ABI knows (1 to 6), and grants none of them. Needs
 * no_new_privs. 0, or -1 (also when the kernel has no Landlock). */
int base_landlock_deny_all(void);
/* Install a seccomp filter: the architecture check (any other architecture,
 * and on x86-64 the x32 ABI, kill the process) with the syscall number loaded,
 * then body (n instructions, jumps relative within it). 0, or -1 (ENOSYS on an
 * architecture without a check). */
int base_seccomp_install(const struct sock_filter *body, unsigned short n);

#endif
