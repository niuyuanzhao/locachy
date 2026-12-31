/*
 * Compute environment activity and idle detection (base/compute-activity.c).
 *
 * One shared implementation linked by process 1 (static musl) and
 * locachy-config (glibc, queried by locachy-compute): determines whether a
 * running compute environment (env-NAME or vm-NAME under COMPUTE_CGROUP_DEFAULT)
 * is genuinely idle or busy, using only kernel cgroups, /proc, standard Linux
 * DRM/accelerator and CDI GPU device nodes, and guest systemd-inhibit locks.
 * No guest agent, job queue, or vendor/driver names in code.
 */
#ifndef LOCACHY_COMPUTE_ACTIVITY_H
#define LOCACHY_COMPUTE_ACTIVITY_H

#include <stddef.h>
#include <sys/types.h>

#define COMPUTE_CGROUP_DEFAULT "/sys/fs/cgroup/locachy-compute"

struct compute_activity {
    int populated;        /* 1: cgroup has live processes; 0: stopped/empty */
    int structured;       /* 1: systemd container layout (init.scope + system.slice + user.slice) */
    int busy_restart;     /* 1: holds back an idle system restart (kexec/reboot) */
    int busy_sleep;       /* 1: inhibits host sleep (lid / explicit suspend) */
    int ssh_sessions;     /* active SSH sessions (session-*.scope with sshd*, plus system sshd children) */
    int detached;         /* populated user session scopes without an sshd process */
    int user_services;    /* populated user@UID.service sub-cgroups outside init.scope */
    int local_exec;       /* processes directly in container root cgroup or non-conmon in launcher */
    int gpu_procs;        /* >0 when a guest process holds an open GPU/accelerator char device fd */
    int gpu_unreadable;   /* 1: at least one guest /proc/PID/fd returned EACCES/EPERM */
    int inhibit_shutdown; /* guest systemd-inhibit block locks covering shutdown */
    int inhibit_sleep;    /* guest systemd-inhibit block locks covering sleep */
    pid_t init_pid;       /* guest PID 1 host PID (from init.scope), or 0 */
    char container_dir[512]; /* container cgroup root when structured, else "" */
};

/* Optional path overrides for unit tests; NULL or NULL fields use system defaults. */
struct compute_probe_paths {
    const char *cgroup_root; /* default: COMPUTE_CGROUP_DEFAULT */
    const char *proc_root;   /* default: "/proc" */
    const char *dev_root;    /* default: "/dev" */
    const char *cdi_dirs[2]; /* default: { "/etc/cdi", "/var/run/cdi" } */
};

/* True for env-NAME and vm-NAME (user compute environments, never podman or service). */
int compute_env_entry(const char *name);

/* Inspect ENTRY (env-NAME or vm-NAME) under cgroup_root into *out.
 * Returns 0 on success (including missing/stopped: populated=0), -1 on EINVAL. */
int compute_activity_probe(const struct compute_probe_paths *paths, const char *entry,
                           struct compute_activity *out);

/* Add kernel inotify watches to watch_fd for every event that can change ENTRY's
 * activity state (cgroup.events, user.slice/user-*.slice/sessions/user@ services,
 * guest /run/systemd/inhibit, and GPU device IN_CLOSE when GPU-only blocked). */
void compute_activity_watch(const struct compute_probe_paths *paths, const char *entry,
                            const struct compute_activity *act, int watch_fd);

/* Format a concise, comma-free English summary of *act (e.g. "idle",
 * "1 SSH; GPU active", "4 detached", "inhibited", "running"). */
void compute_activity_summary(const struct compute_activity *act, int for_sleep,
                              char *out, size_t size);

#endif
