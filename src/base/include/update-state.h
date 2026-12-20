/*
 * How an update takes effect (tools/UPDATES.md): the state process 1 alone
 * writes to UPDATE_STATE_FILE after each staleness scan and whenever what it
 * waits for changes, atomically (a temporary file renamed over it), as plain
 * KEY=VALUE lines (conf_kv_read's grammar: the rest of the line is the value;
 * unknown keys are ignored):
 *   state=idle|services|waiting_init|waiting_restart|swapping|failed
 *   restarted=NAME,...          services restarted by the last scan
 *   stale_programs=NAME,...     the person's programs still on old files
 *   kernel=RUNNING INSTALLED    only when the kernel differs
 *   restart_why=kernel|service:NAME   why a restart is pending
 *   method=kexec|reboot
 *   method_reason=TEXT          why not kexec ("" when kexec)
 *   blockers=KIND:NAME,...      job, handover, lock, program, container, ssh, compute
 *   error=TEXT                  the reason of the last failure
 * The top bar (status.c), home, packages and locachy-pkg read it; what they
 * show says only what the file says.
 */
#ifndef LOCACHY_UPDATE_STATE_H
#define LOCACHY_UPDATE_STATE_H

#include <stddef.h>
#include <time.h>

#define UPDATE_STATE_FILE "/run/locachy/update-state"

enum update_step {
    UPDATE_NONE,            /* no file: nothing checked since boot */
    UPDATE_IDLE,
    UPDATE_SERVICES,        /* services restarted; programs on old files remain */
    UPDATE_WAITING_INIT,    /* process 1 is replaced in place once transient blockers end */
    UPDATE_WAITING_RESTART, /* the kernel or a service that cannot restart live: a restart once nothing is open */
    UPDATE_SWAPPING,
    UPDATE_FAILED,
    UPDATE_UNREADABLE,      /* a file without a known state= line, or one that cannot be read */
};

/* On-disk state names, indexed by UPDATE_IDLE through UPDATE_FAILED. */
extern const char *const base_update_step_names[UPDATE_FAILED + 1];

struct update_state {
    enum update_step step;
    int manual;     /* rc.conf's update_apply is "services" or "off": the pending step waits for a restart by hand */
    int nblockers, nstale; /* entries of blockers= and stale_programs= */
    char state[24]; /* state= as written */
    char restarted[256], stale_programs[256], kernel[128], restart_why[96];
    char method[16], method_reason[256], blockers[1024], error[256];
    struct timespec written; /* the file's modification time; zero without one */
};

/* Read path (UPDATE_STATE_FILE) into *out. 1 with a known state, 0 when there
 * is no file (UPDATE_NONE), -1 when it cannot be read or says no known state
 * (UPDATE_UNREADABLE, errno set). manual is read from rc.conf only for the
 * two waiting steps. */
int base_update_state(const char *path, struct update_state *out);
/* The top bar's block: a title and a short detail; both "" when nothing is
 * pending (no file, idle). */
void base_update_badge(const struct update_state *s, char *top, size_t tsize, char *detail, size_t dsize);
/* One line naming the pending step and what it waits for (blocker kinds as
 * words); "" when nothing is pending. */
void base_update_line(const struct update_state *s, char *out, size_t size);

#endif
