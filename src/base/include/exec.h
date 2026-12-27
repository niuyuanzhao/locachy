/* Bounded subprocess execution with stdout/stderr capture (base/exec.c). */
#ifndef LOCACHY_EXEC_H
#define LOCACHY_EXEC_H

#include <poll.h>
#include <signal.h>
#include "file-io.h"
#include "sandbox.h"
#include <stddef.h>
#include <sys/types.h>

#define BASE_CHILD_GROUP 1u      /* separate process group; wait may kill the group */
#define BASE_CHILD_SESSION 2u    /* separate session (also a separate group) */
#define BASE_CHILD_INHERIT (-1)
#define BASE_CHILD_NULL (-2)

struct base_child_setup {
    int fd[3];                   /* child stdin/stdout/stderr; >= 0 duplicates a caller fd */
    unsigned flags;
    const sigset_t *unblock;      /* additional signals to unblock before exec, or NULL */
    const char *env_name, *env_value; /* optional single environment override */
};
/* Spawn a helper, leaving its lifecycle/accounting to the caller. NULL path
 * uses argv[0] (PATH search unless it contains '/'); NULL setup inherits I/O. */
pid_t base_child_spawn(const char *path, char *const argv[], const struct base_child_setup *setup);
/* Send sig to every running process whose /proc/PID/comm is comm_name (a
 * program asked to read its configuration again: SIGHUP). */
void base_signal_programs(const char *comm_name, int sig);

struct base_notification {
    const char *bus, *app, *summary, *body;
    unsigned replaces;
    int expire_ms;
    int critical;
    /* If supplied, launch asynchronously using this spawn seam and unblock
     * these signals in the new session; the caller reaps the child. */
    pid_t (*spawn)(const char *, char *const [], const struct base_child_setup *);
    const sigset_t *unblock;
};
/* Send a session-bus notification. Return 0 if sent (or spawned), -1 on
 * error. In synchronous mode return the assigned ID through id, if given. */
int base_notify(const struct base_notification *note, unsigned *id);
/* Wait for an owned child and store its raw waitpid status (if requested).
 * <= 0 timeout means unbounded; on expiry signal the child (and its group
 * for GROUP/SESSION), reap for up to another 500 ms, and return ETIMEDOUT.
 * If still present after that grace, the caller must arrange for reaping. */
int base_child_wait(pid_t pid, int timeout_ms, unsigned flags, int *status);

/* Run argv (execv when argv[0] contains '/', else execvp) in its own process
 * group.
 * - stdin_data/stdin_len: if non-NULL, piped to child stdin (non-blocking alongside
 *   stdout/stderr drain); pass NULL/0 to redirect stdin from /dev/null.
 * - out/out_size: stdout buffer (NUL-terminated; pass NULL/0 to discard).
 * - err/err_size: stderr buffer (NUL-terminated; pass NULL/0 to discard;
 *   pass err == out with err_size == out_size to merge stderr into stdout).
 * - timeout_ms: <= 0 waits without timeout; > 0 kills the child's process
 *   group on expiry and returns -1 with errno == ETIMEDOUT.
 * Returns child exit code (0..127), or 128 + signal if killed by signal, or
 * -1 on fork/pipe/timeout failure. */
/* flags: BASE_RUN_TAIL keeps the last bytes of a full out or err, not the first
 * (an error's last line says why); BASE_RUN_ERR_TAIL does so for err only. */
#define BASE_RUN_TAIL 1u
#define BASE_RUN_ERR_TAIL 2u
int base_run_io(char *const argv[], const void *stdin_data, size_t stdin_len,
                char *out, size_t out_size, char *err, size_t err_size, int timeout_ms,
                unsigned flags);

/* Convenience wrapper around base_run_io with stdin from /dev/null. */
static inline int base_run_capture(char *const argv[], char *out, size_t out_size,
                                   char *err, size_t err_size, int timeout_ms)
{ return base_run_io(argv, NULL, 0, out, out_size, err, err_size, timeout_ms, 0); }

/* Run argv with stdin/stdout/stderr redirected to /dev/null.
 * Same return convention as base_run_capture. */
static inline int base_run_status(char *const argv[], int timeout_ms)
{ return base_run_capture(argv, NULL, 0, NULL, 0, timeout_ms); }

#define BASE_FD_INHERIT BASE_CHILD_INHERIT
#define BASE_FD_NULL BASE_CHILD_NULL
struct base_fd_map { int src, dst; };
/* Duplicate all sources before touching targets; retain mapped targets and
 * close other descriptors >= close_from (negative means leave them alone). */
int base_child_prepare_fds(const struct base_fd_map *map, size_t count, int close_from);

struct base_child_sink {
    void *buf;
    size_t cap;
    unsigned keep; /* BASE_RUN_TAIL keeps last cap-1 bytes, else first; NUL terminated */
    int (*feed)(const void *, size_t, void *); /* 0 continues, nonzero aborts */
    void *arg;
};
enum base_child_flags {
    BASE_CHILD_MERGE_ERR = 4u, BASE_CHILD_CLOSE_FDS = 8u,
    BASE_CHILD_DEFAULT_NULL = 16u
};
struct base_child_spec {
    const char *path;
    char *const *argv, *const *envp;
    const struct base_fd_map *map;
    size_t nmaps;
    const sigset_t *mask; /* replace child's signal mask */
    unsigned flags;
    const struct base_child_sandbox *sandbox;
    const void *input;
    size_t input_len;
    struct base_child_sink out, err;
    const struct base_deadline *deadline;
    int grace_ms;
    int (*entry)(void *);
    void *entry_arg;
};
enum base_child_phase { BC_RUNNING, BC_TERM_SENT, BC_KILL_SENT, BC_DRAINING, BC_DONE };
enum { BASE_CHILD_POLL_MAX = 4 };
struct base_child {
    pid_t pid;
    enum base_child_phase phase;
    /* Private state; callers may read pid and phase. */
    struct base_child_spec spec;
    struct base_deadline deadline;
    int fd[BASE_CHILD_POLL_MAX];
    size_t in_off, out_len, err_len;
    int64_t phase_until;
    int status, error, reaped;
};
/* The spec's input and sink buffers and callback state must outlive the child;
 * the other pointed-to launch configuration is consumed at start. */
int base_child_start(struct base_child *c, const struct base_child_spec *s);
/* The same for a child that a socket of its own controls: only its PID is
 * kept, for the caller to reap; its exec failure is not reported. */
pid_t base_child_start_pid(const struct base_child_spec *s);
/* Fill up to BASE_CHILD_POLL_MAX slots, return count and next timeout in ms.
 * Call step again after poll even if no descriptor is ready. */
size_t base_child_pollfds(const struct base_child *c, struct pollfd fds[BASE_CHILD_POLL_MAX], int *timeout_ms);
/* 0 active, 1 done, -1 failed (errno). Terminal status read via base_child_run
 * or waitpid-format c->status. */
int base_child_step(struct base_child *c, const struct pollfd *fds, size_t n);
void base_child_terminate(struct base_child *c);
/* Mandatory after a successful start: close fds, kill & try to reap. If an
 * uninterruptible child survives the bounded wait, the caller must arrange
 * later reaping of c->pid (c->reaped remains false). */
void base_child_close(struct base_child *c);
/* The same without waiting, for a program that draws: killed at once, and
 * reaped by a thread of its own if it has not ended. c is done afterwards. */
void base_child_dispose(struct base_child *c);
/* Same exit convention as base_run_io; pre-exec failures return -1 and errno. */
int base_child_run(const struct base_child_spec *s);

#endif
