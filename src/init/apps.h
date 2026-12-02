/* Host-owned application lifecycle, independent of the shared compositor. */
#ifndef LOCACHY_APPS_H
#define LOCACHY_APPS_H

#include <stddef.h>
#include <sys/types.h>
#include <poll.h>

enum {
    APPS_DISPLAY_STOPPED = 0,
    APPS_DISPLAY_FROZEN  = 1,
    APPS_DISPLAY_ACTIVE  = 2,
};

/* Dedicated policy owner channels, bound by process 1 to a frontend PID and
 * an open cgroup directory. The returned descriptor belongs to the child. */
#define APPS_SESSION_POLL_MAX 128
int apps_session_create(const char *cgroup, int *child);
void apps_session_bind(int owner, pid_t pid);
void apps_session_close(int owner);
void apps_sessions_revoke(const char *cgroup); /* NULL: every owner */
void apps_sessions_locked(int locked);
int apps_sessions_poll(struct pollfd *p, int max);
void apps_sessions_dispatch(const struct pollfd *p, int n);
int apps_sleep_inhibited(void);
/* The cgroup's owner holds a live link (base_session_hold): not frozen. */
int apps_session_holding(const char *cgroup);
/* Process 1 hook for authoritative Caps Lock (desired -1 queries 0/1, desired
 * 0/1 sets Caps without touching Num Lock and syncs the shared display seat). */
int init_session_caps(int desired);
/* The managed owner that held Caps Lock has released it (hold ended or closed). */
void init_session_caps_release(void);
/* Lid close: stop every managed native extdisplay window (and cancel pending
 * starts). Returns 1 while any native extdisplay cgroup or stop job remains. */
int apps_stop_program(const char *program);
int apps_program_active(const char *program);

void apps_init(void);
void apps_tick(void);
/* Native readiness pipes and config/runtime watches for process 1's poll()
 * loop, and ms until the next application deadline (-1: event-driven only). */
#define APPS_POLL_MAX 32
int apps_poll_fds(struct pollfd *p, int max);
int apps_wait_ms(void);
/* The shared display has said display-ready: programs start on it from now
 * on, and on a later session's display once that one says it too. */
void apps_display_ready(void);
int apps_reap(pid_t pid, int status);
int apps_busy(void);
int apps_display_state(void);
/* Opt in to app cgroup notifications before reading display state. The caller
 * polls and closes the returned nonblocking fd. Drain returns 1 to re-read
 * state, 0 for unrelated events, or -1 on failure (close the fd). It may
 * replace the watch set under the same fd number; use poll, not epoll. */
int apps_display_watch_open(void);
int apps_display_watch_drain(int fd);
void apps_list(char *buf, size_t size);
/* Process 1 may stop a native window on a power/lid boundary. */
int apps_action(const char *action, const char *name, char *why, size_t size);
int apps_open(const char *name, const char *target, char *why, size_t size);
int apps_open_mode(const char *name, const char *target, int own_tor, char *why, size_t size);
/* Open a whitelisted host tool as a managed Wayland window on the shared
 * display: view, files, settings, mixer, bluetooth, network, term, search. For
 * an already running settings window, updates its page via its request channel
 * without spawning a second instance. */
int apps_window_open(const char *program, const char *target, char *why, size_t size);

#endif
