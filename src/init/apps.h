/* Host-owned application lifecycle, independent of the shared compositor. */
#ifndef LOCACHY_APPS_H
#define LOCACHY_APPS_H

#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <poll.h>

enum {
    APPS_DISPLAY_STOPPED = 0,
    APPS_DISPLAY_FROZEN  = 1,
    APPS_DISPLAY_ACTIVE  = 2,
    APPS_DISPLAY_DRAINING = 3, /* only descendants of ended native launchers are left */
};

/* Dedicated policy owner channels, bound by process 1 to a frontend PID and
 * an open cgroup directory. The returned descriptor belongs to the child. */
#define APPS_SESSION_POLL_MAX 128
void apps_sessions_revoke(const char *cgroup); /* NULL: every owner */
void apps_sessions_locked(int locked);
int apps_sleep_inhibited(void);
/* How the cgroup's owner holds a link to another computer (enum base_hold): with any it is not frozen. */
int apps_session_holding(const char *cgroup);
/* Process 1 hook for authoritative Caps Lock (desired -1 queries 0/1, desired
 * 0/1 sets Caps without touching Num Lock and syncs the shared display seat). */
int init_session_caps(int desired);
/* The managed owner that held Caps Lock has released it (hold ended or closed). */
void init_session_caps_release(void);
/* Lid close: stop every managed native extdisplay window (and cancel pending
 * starts). Returns 1 while any native extdisplay cgroup or stop job remains. */
int apps_stop_program(const char *program);

void apps_init(void);
void apps_tick(void);
/* Native readiness pipes, pending window-control sockets, session owner sockets,
 * and config/runtime watches for process 1's poll() loop, and ms until the next
 * application deadline (-1: event-driven only). */
#define APPS_POLL_MAX (48 + APPS_SESSION_POLL_MAX)
int apps_poll_prepare(struct pollfd *p, int max, int *wait_ms);
int apps_wait_ms(void);
/* The shared display has said display-ready: programs start on it from now
 * on, and on a later session's display once that one says it too. */
void apps_display_ready(void);
int apps_reap(pid_t pid, int status);
int apps_busy(void);
int apps_display_state(void);
enum apps_seat_action { APPS_SEAT_LEAVE = -1, APPS_SEAT_RESUME, APPS_SEAT_SUSPEND, APPS_SEAT_PRESTOP };
/* Applies an apps_seat_action. Returns 1 while a transition is in flight. */
int apps_seat_suspend(int action);
/* Opt in to app cgroup notifications before reading display state. The caller
 * polls and closes the returned nonblocking fd. Drain returns 1 to re-read
 * state, 0 for unrelated events, or -1 on failure (close the fd). It may
 * replace the watch set under the same fd number; use poll, not epoll. */
int apps_display_watch_open(void);
int apps_display_watch_drain(int fd);
void apps_list(char *buf, size_t size);
int apps_request(const char *action, const char *name, const char *target, char *why, size_t size);
/* Open an authorized program from the shared native catalog as a managed
 * window. Process 1 validates the filesystem target and controls the launch;
 * repeated settings requests update the page without a second instance. */
int apps_window_open(const char *program, const char *target, char *why, size_t size);
/* A window of a program with all these flags (enum base_native_flags) runs. */
int apps_window_runs(unsigned flags);
/* The requested seat window is still starting (0), mapped (1), or failed (-1). */
int apps_seat_window_status(const char *program);

/* Process 1 replacing itself (reexec.h): the containers and native windows
 * with their launchers, request pipes and session owner channels, as record
 * lines "a.N.KEY", "w.N.KEY" and "apps.KEY". apps_reexec_line takes one line
 * read back (apps_init first): 1 if it was the applications', else 0. */
void apps_reexec_save(FILE *out);
int apps_reexec_line(const char *object, const char *key, const char *value);
/* Every application with something running (its launcher or its cgroup;
 * an unknown occupancy counts as running); kind is "program" or "container". */
void apps_open_each(void (*each)(void *ctx, const char *kind, const char *name), void *ctx);

#endif
