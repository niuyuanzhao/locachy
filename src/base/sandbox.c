/* Sandboxing for helpers that read untrusted input (sandbox.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>

#include "internal.h"
#include "sandbox.h"

int base_sandbox_nobody(uid_t *uid, gid_t *gid)
{
    struct passwd *pw = getpwnam("nobody");
    if (!pw || !pw->pw_uid || !pw->pw_gid) return -1;
    if (uid) *uid = pw->pw_uid;
    if (gid) *gid = pw->pw_gid;
    return 0;
}

int base_sandbox_no_caps(void)
{
    struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct data[2];
    memset(data, 0, sizeof data);
    if (syscall(SYS_capget, &header, data) < 0) return 0;
    for (int i = 0; i < 2; i++) {
        if (data[i].effective || data[i].permitted || data[i].inheritable) return 0;
    }
    return 1;
}

int base_child_apply_sandbox(const struct base_child_sandbox *s, pid_t parent)
{
    if (!s) return 0;
    unsigned flags = s->flags;
    if ((flags & ~(BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_INITGROUPS |
                   BASE_SANDBOX_CLEAR_CAPS | BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NNP |
                   BASE_SANDBOX_NETNS | BASE_SANDBOX_CGROUP | BASE_SANDBOX_GROUP | BASE_SANDBOX_SESSION |
                   BASE_SANDBOX_NEWNET | BASE_SANDBOX_NO_ROOT | BASE_SANDBOX_NONDUMPABLE)) ||
        ((flags & BASE_SANDBOX_NETNS) && (flags & BASE_SANDBOX_NEWNET)) ||
        ((flags & BASE_SANDBOX_IDS) &&
        (s->uid == (uid_t)-1 || s->gid == (gid_t)-1)) ||
        ((flags & BASE_SANDBOX_INITGROUPS) && (!s->user || !*s->user || (flags & BASE_SANDBOX_CLEAR_GROUPS))) ||
        ((flags & BASE_SANDBOX_PDEATHSIG) && parent <= 0)) { errno = EINVAL; return -1; }
    if (flags & BASE_SANDBOX_SESSION) {
        if (setsid() < 0) return -1;
    } else if ((flags & BASE_SANDBOX_GROUP) && setpgid(0, 0) < 0) return -1;
    if ((flags & BASE_SANDBOX_CGROUP) && cgroup_write(s->cgroup_dirfd, "cgroup.procs", "0\n") < 0) return -1;
    if ((flags & BASE_SANDBOX_NEWNET) && unshare(CLONE_NEWNET) < 0) return -1;
    if ((flags & BASE_SANDBOX_NETNS) && setns(s->netns_fd, CLONE_NEWNET) < 0) return -1;
    if (flags & BASE_SANDBOX_CLEAR_CAPS) {
        for (int cap = 0; cap < 64; cap++) {
            int present = prctl(PR_CAPBSET_READ, cap, 0, 0, 0);
            if (present < 0) { if (errno != EINVAL) return -1; break; }
            if (present && prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) < 0) return -1;
        }
        if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) < 0) return -1;
    }
    if ((flags & BASE_SANDBOX_INITGROUPS) && initgroups(s->user, s->gid) < 0) return -1;
    if ((flags & BASE_SANDBOX_CLEAR_GROUPS) && setgroups(0, NULL) < 0) return -1;
    if (flags & BASE_SANDBOX_IDS) {
        uid_t ru, eu, su;
        gid_t rg, eg, sg;
        if (setresgid(s->gid, s->gid, s->gid) < 0 || setresuid(s->uid, s->uid, s->uid) < 0 ||
            getresuid(&ru, &eu, &su) < 0 || getresgid(&rg, &eg, &sg) < 0) return -1;
        if (ru != s->uid || eu != s->uid || su != s->uid || rg != s->gid || eg != s->gid || sg != s->gid) {
            errno = EPERM;
            return -1;
        }
    }
    if (flags & BASE_SANDBOX_CLEAR_CAPS) {
        struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
        struct __user_cap_data_struct data[2] = { { 0 } };
        if (syscall(SYS_capset, &header, data) < 0 || !base_sandbox_no_caps()) { errno = EPERM; return -1; }
    }
    if ((flags & BASE_SANDBOX_CLEAR_GROUPS) && getgroups(0, NULL) != 0) { errno = EPERM; return -1; }
    if ((flags & BASE_SANDBOX_NNP) && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) return -1;
    /* Credential changes clear PDEATHSIG; arm and verify only after dropping privileges. */
    if (flags & BASE_SANDBOX_PDEATHSIG) {
        if (prctl(PR_SET_PDEATHSIG, s->death_signal ? s->death_signal : SIGKILL, 0, 0, 0) < 0) return -1;
        if (getppid() != parent) { errno = ESRCH; return -1; }
    }
    if ((flags & BASE_SANDBOX_NONDUMPABLE) && prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) < 0) return -1;
    if ((flags & BASE_SANDBOX_NO_ROOT) && setuid(0) == 0) { errno = EPERM; return -1; }
    return s->cwd ? chdir(s->cwd) : 0;
}

int base_sandbox_drop(uid_t uid, gid_t gid, pid_t parent)
{
    if (!uid || !gid) { errno = EINVAL; return -1; }
    const struct base_child_sandbox s = { .uid = uid, .gid = gid,
        .flags = BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_CLEAR_CAPS |
                 (parent > 0 ? BASE_SANDBOX_PDEATHSIG : 0) };
    return base_child_apply_sandbox(&s, parent);
}

/* Deny all access the running Landlock ABI knows. Requires no_new_privs. */
static int base_landlock_deny_all(void)
{
    struct landlock_ruleset_attr rules = {
        .handled_access_fs =
            LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_READ_FILE |
            LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
            LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
            LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
            LANDLOCK_ACCESS_FS_MAKE_SYM,
    };
    long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) return -1;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) rules.handled_access_fs |= LANDLOCK_ACCESS_FS_REFER;
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) rules.handled_access_fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
#ifdef LANDLOCK_ACCESS_NET_BIND_TCP
    if (abi >= 4) rules.handled_access_net = LANDLOCK_ACCESS_NET_BIND_TCP | LANDLOCK_ACCESS_NET_CONNECT_TCP;
#endif
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
    if (abi >= 5) rules.handled_access_fs |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
#endif
#ifdef LANDLOCK_SCOPE_SIGNAL
    if (abi >= 6) rules.scoped = LANDLOCK_SCOPE_SIGNAL | LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET;
#endif
    int fd = (int)syscall(SYS_landlock_create_ruleset, &rules, sizeof rules, 0);
    if (fd < 0) return -1;
    int r = (int)syscall(SYS_landlock_restrict_self, fd, 0);
    close(fd);
    return r;
}

/* The architecture check (any other architecture, and on x86-64 the x32 ABI,
 * kills the process) with the syscall number loaded, then body (n
 * instructions, jumps relative within it). */
static int seccomp_install(const struct sock_filter *body, unsigned short n)
{
    static const struct sock_filter head[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
#if defined(__x86_64__)
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1), /* x32 */
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
#elif defined(__aarch64__)
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
#endif
    };
    size_t nhead = sizeof head / sizeof head[0];
    if (nhead < 2) {
        errno = ENOSYS; /* no architecture check here: fail closed */
        return -1;
    }
    if (!body || !n || nhead + n > BPF_MAXINSNS) {
        errno = EINVAL;
        return -1;
    }
    struct sock_filter *all = malloc((nhead + n) * sizeof *all);
    if (!all) return -1;
    memcpy(all, head, sizeof head);
    memcpy(all + nhead, body, n * sizeof *all);
    struct sock_fprog program = { .len = (unsigned short)(nhead + n), .filter = all };
    int r = prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program);
    free(all);
    return r;
}

int base_seccomp_deny_syscalls(const int *syscalls, size_t count, int err_no)
{
    if ((count && !syscalls) || count > (BPF_MAXINSNS - 1) / 2 || err_no < 1 || err_no > 4095) {
        errno = EINVAL;
        return -1;
    }
    struct sock_filter *body = malloc((2 * count + 1) * sizeof *body);
    if (!body) return -1;
    for (size_t i = 0; i < count; i++) {
        if (syscalls[i] < 0) { free(body); errno = EINVAL; return -1; }
        body[2 * i] = (struct sock_filter){ .code = BPF_JMP | BPF_JEQ | BPF_K, .jf = 1, .k = (unsigned)syscalls[i] };
        body[2 * i + 1] = (struct sock_filter){ .code = BPF_RET | BPF_K, .k = SECCOMP_RET_ERRNO | (unsigned)err_no };
    }
    body[2 * count] = (struct sock_filter){ .code = BPF_RET | BPF_K, .k = SECCOMP_RET_ALLOW };
    int rc = seccomp_install(body, (unsigned short)(2 * count + 1)), error = errno;
    free(body);
    errno = error;
    return rc;
}

int base_sandbox_harden(const struct base_sandbox_limits *lim, const struct sock_filter *bpf, unsigned short nbpf)
{
    if (!lim || !bpf || !nbpf) { errno = EINVAL; return -1; }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) return -1;
    if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) { errno = EPERM; return -1; }
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) < 0) return -1;
    const struct { int resource; rlim_t ceiling; } limits[] = {
        { RLIMIT_AS, lim->as }, { RLIMIT_NOFILE, lim->nofile }, { RLIMIT_CORE, lim->core },
        { RLIMIT_NPROC, lim->nproc }, { RLIMIT_FSIZE, lim->fsize }, { RLIMIT_MEMLOCK, lim->memlock },
    };
    for (size_t i = 0; i < sizeof limits / sizeof *limits; i++) {
        rlim_t n = limits[i].ceiling;
        if (n != RLIM_INFINITY && setrlimit(limits[i].resource, &(struct rlimit){ n, n }) < 0) return -1;
    }
    return base_landlock_deny_all() < 0 ? -1 : seccomp_install(bpf, nbpf);
}
