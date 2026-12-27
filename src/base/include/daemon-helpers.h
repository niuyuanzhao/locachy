#ifndef LOCACHY_DAEMON_HELPERS_H
#define LOCACHY_DAEMON_HELPERS_H

#include "session.h"

struct base_child_spec;

/* Iterate positive PIDs in path (default cgroup.procs); stop on nonzero from
 * visit and return it, 0 on completion, or -1 on an open/read/parse error. */
int cgroup_procs_each(int dirfd, const char *path, int (*visit)(pid_t, void *), void *arg);

/* Admit a host or native window process with the specified UID. On failure
 * return BASE_PEER_UNKNOWN with errno. The caller owns the peer descriptor. */
enum base_cgroup_peer_kind base_unix_host_peer(int fd, uid_t uid, const char *proc_root,
                                               struct base_unix_peer *peer);

/* Open a bound kobject socket with the supplied type/flags and buffer size;
 * require SCM_CREDENTIALS when receive_credentials is set. */
int base_uevent_open(unsigned groups, int type, int rcvbuf, int receive_credentials);

/* Wait for udev's control socket, then run the trigger with its own command
 * deadline. With settle_ms > 0, an already settled service only needs settle. */
int base_udev_wait_and_trigger(const struct base_child_spec *trigger, int timeout_ms, int settle_ms);

#endif
