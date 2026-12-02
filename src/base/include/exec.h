/* Bounded subprocess execution with stdout/stderr capture (base/exec.c). */
#ifndef LOCACHY_EXEC_H
#define LOCACHY_EXEC_H

#include <stddef.h>
#include <sys/types.h>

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
int base_run_capture(char *const argv[], char *out, size_t out_size,
                     char *err, size_t err_size, int timeout_ms);

/* Run argv with stdin/stdout/stderr redirected to /dev/null.
 * Same return convention as base_run_capture. */
int base_run_status(char *const argv[], int timeout_ms);

/* Drop privileges to a non-root user (user may be NULL to clear supplementary
 * groups instead of calling initgroups). Sets PR_SET_NO_NEW_PRIVS, calls
 * setresgid/setresuid, and verifies non-root credentials. Returns 0 or -1. */
int base_drop_to_user(const char *user, uid_t uid, gid_t gid);

#endif
