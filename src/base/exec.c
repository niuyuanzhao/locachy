/* Subprocess setup, I/O and lifetime (exec.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "exec.h"
#include "internal.h"

static void close_fd(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

static int map_ceiling(const struct base_fd_map *map, size_t n)
{
    int floor = 3;
    if ((n && !map) || n > SIZE_MAX / sizeof(int)) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < n; i++) {
        if (map[i].dst < 0 || map[i].dst == INT_MAX || map[i].src < BASE_FD_NULL) {
            errno = EINVAL; return -1;
        }
        if (map[i].dst >= floor) floor = map[i].dst + 1;
        for (size_t j = 0; j < i; j++)
            if (map[j].dst == map[i].dst) { errno = EINVAL; return -1; }
    }
    return floor;
}

static int map_has_dst(const struct base_fd_map *map, size_t n, int dst)
{
    for (size_t i = 0; i < n; i++) if (map[i].dst == dst) return 1;
    return 0;
}

static int prepare_fds(const struct base_fd_map *map, size_t n, int from, int protected)
{
    int floor = map_ceiling(map, n);
    if (floor < 0) return -1;
    for (size_t i = 0; i < n; i++)
        if (map[i].src >= 0 && fcntl(map[i].src, F_GETFD) < 0) return -1;
    /* Open /dev/null only after saving caller descriptors; in a process with
     * closed stdio it can itself be assigned one of the mapped targets. */
    int *copies = n ? malloc(n * sizeof *copies) : NULL;
    if (n && !copies) return -1;
    size_t saved = 0;
    int nullfd = -1, rc = -1;
    for (; saved < n; saved++) {
        copies[saved] = map[saved].src;
        if (copies[saved] >= 0 && (copies[saved] = fcntl(copies[saved], F_DUPFD_CLOEXEC, floor)) < 0) goto done;
    }
    for (size_t i = 0; i < n; i++) {
        if (copies[i] != BASE_FD_NULL) continue;
        int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd < 0) goto done;
        nullfd = fcntl(fd, F_DUPFD_CLOEXEC, floor);
        base_close(fd);
        if (nullfd < 0) goto done;
        break;
    }
    for (size_t i = 0; i < n; i++) {
        int src = copies[i] == BASE_FD_NULL ? nullfd : copies[i];
        if (src >= 0 && dup2(src, map[i].dst) < 0) goto done;
    }
    rc = 0;
done: {
    int error = errno;
    if (nullfd >= 0) close(nullfd);
    while (saved) if (copies[--saved] >= 0) close(copies[saved]);
    free(copies);
    if (rc < 0) { errno = error; return -1; }
    if (from < 0) return 0;
    for (unsigned first = (unsigned)from;;) {
        unsigned next = protected >= 0 && (unsigned)protected >= first ? (unsigned)protected : UINT_MAX;
        for (size_t i = 0; i < n; i++) {
            unsigned dst = (unsigned)map[i].dst;
            if (dst >= first && dst < next) next = dst;
        }
        if (next > first && syscall(SYS_close_range, first, next == UINT_MAX ? next : next - 1, 0) < 0) return -1;
        if (next == UINT_MAX) return 0;
        first = next + 1;
    }
}
}

int base_child_prepare_fds(const struct base_fd_map *map, size_t count, int close_from)
{
    return prepare_fds(map, count, close_from, -1);
}

static void child_launch(const struct base_child_spec *s, const struct base_child_setup *old,
                         pid_t parent, int report, const int pipes[3])
{
    struct base_child_sandbox sandbox = s->sandbox ? *s->sandbox : (struct base_child_sandbox){ 0 };
    if (s->flags & BASE_CHILD_SESSION) sandbox.flags |= BASE_SANDBOX_SESSION;
    if (s->flags & BASE_CHILD_GROUP) sandbox.flags |= BASE_SANDBOX_GROUP;
    if (s->mask && sigprocmask(SIG_SETMASK, s->mask, NULL) < 0) goto failed;
    if (old && old->unblock && sigprocmask(SIG_UNBLOCK, old->unblock, NULL) < 0) goto failed;
    if (base_child_apply_sandbox(&sandbox, parent) < 0) goto failed;
    int close_from = s->flags & BASE_CHILD_CLOSE_FDS ? 3 : -1;
    if (prepare_fds(s->map, s->nmaps, close_from, report) < 0) goto failed;
    if (pipes && close_from < 0)
        for (size_t i = 0; i < 3; i++)
            if (pipes[i] >= 0 && !map_has_dst(s->map, s->nmaps, pipes[i])) close(pipes[i]);
    if (old && old->env_name && setenv(old->env_name, old->env_value, 1) < 0) goto failed;
    if (s->entry) { close_fd(&report); _exit(s->entry(s->entry_arg)); }
    const char *path = s->path ? s->path : s->argv[0];
    if (!s->path && !strchr(path, '/')) {
        if (s->envp) {
            /* execvp searches PATH from the selected environment. */
            extern char **environ;
            environ = (char **)s->envp;
        }
        execvp(path, s->argv);
    } else if (s->envp) execve(path, s->argv, s->envp);
    else execv(path, s->argv);
failed:
    if (report >= 0) {
        int error = errno;
        while (base_write_no_sigpipe(report, &error, sizeof error) < 0 && errno == EINTR) { }
    }
    _exit(127);
}

pid_t base_child_spawn(const char *path, char *const argv[], const struct base_child_setup *setup)
{
    if (!argv || !argv[0]) { errno = EINVAL; return -1; }
    struct base_fd_map map[3];
    struct base_child_spec s = { .path = path, .argv = argv, .map = map };
    if (setup) {
        for (int i = 0; i < 3; i++) map[i] = (struct base_fd_map){ setup->fd[i], i };
        s.nmaps = 3;
        s.flags = setup->flags & (BASE_CHILD_GROUP | BASE_CHILD_SESSION);
    }
    pid_t pid = fork();
    if (pid == 0) child_launch(&s, setup, 0, -1, NULL);
    return pid;
}

void base_signal_programs(const char *comm_name, int sig)
{
    DIR *proc = opendir("/proc");
    struct dirent *e;
    while (proc && (e = readdir(proc)) != NULL) {
        char path[300], comm[32];
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        snprintf(path, sizeof path, "/proc/%.255s/comm", e->d_name);
        base_read_line(path, comm, sizeof comm);
        if (!strcmp(comm, comm_name)) kill(atoi(e->d_name), sig);
    }
    if (proc) closedir(proc);
}

static void child_signal(pid_t pid, unsigned flags, int sig)
{
    if ((flags & (BASE_CHILD_GROUP | BASE_CHILD_SESSION)) && kill(-pid, sig) == 0) return;
    /* The fork may not yet have reached setsid/setpgid. */
    (void)kill(pid, sig);
}

static int wait_until(pid_t pid, const struct base_deadline *d, int *status)
{
    for (;;) {
        pid_t done = waitpid(pid, status, d ? WNOHANG : 0);
        if (done == pid) return 0;
        if (done < 0 && errno != EINTR) return -1;
        if (!d) continue;
        int left = base_deadline_left_ms(d);
        if (left <= 0) { if (!left) errno = ETIMEDOUT; return -1; }
        if (poll(NULL, 0, left < 10 ? left : 10) < 0 && errno != EINTR) return -1;
    }
}

int base_child_wait(pid_t pid, int timeout_ms, unsigned flags, int *status)
{
    if (pid <= 0) { errno = EINVAL; return -1; }
    struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    int rc = wait_until(pid, timeout_ms > 0 ? &d : NULL, status);
    if (rc < 0 && errno == ETIMEDOUT) {
        child_signal(pid, flags, SIGKILL);
        d.at_ms = base_monotonic_ms() + 500;
        (void)wait_until(pid, &d, NULL);
        errno = ETIMEDOUT;
    }
    return rc;
}

enum child_fd { CHILD_IN, CHILD_OUT, CHILD_ERR, CHILD_REPORT };
/* Preserve base_run_io's historical 127 for failed exec/setup. */
enum { CHILD_LEGACY_EXIT = 32u };

int base_child_start(struct base_child *c, const struct base_child_spec *s)
{
    if (!c || !s || (!s->entry && (!s->argv || !s->argv[0])) || (!s->input && s->input_len) ||
        s->nmaps > SIZE_MAX / sizeof(struct base_fd_map) - 3 || s->grace_ms < 0) {
        errno = EINVAL; return -1;
    }
    int floor = map_ceiling(s->map, s->nmaps), stdout_src = -1;
    if (floor < 0) return -1;
    unsigned stdio = 0;
    for (size_t i = 0; i < s->nmaps; i++) {
        if (s->map[i].src >= 0 && fcntl(s->map[i].src, F_GETFD) < 0) return -1;
        if (s->map[i].dst < 3) stdio |= 1u << s->map[i].dst;
        if (s->map[i].dst == STDOUT_FILENO) stdout_src = s->map[i].src;
    }
    if (s->sandbox &&
        (((s->sandbox->flags & BASE_SANDBOX_NETNS) && fcntl(s->sandbox->netns_fd, F_GETFD) < 0) ||
         ((s->sandbox->flags & BASE_SANDBOX_CGROUP) && fcntl(s->sandbox->cgroup_dirfd, F_GETFD) < 0)))
        return -1;
    int wanted[] = {
        s->input != NULL, (s->out.buf && s->out.cap) || s->out.feed,
        (s->err.buf && s->err.cap) || s->err.feed, 1
    };
    if (((s->flags & BASE_CHILD_MERGE_ERR) && (wanted[CHILD_ERR] || (stdio & 4))) ||
        (stdio & ((unsigned)wanted[CHILD_IN] | (unsigned)wanted[CHILD_OUT] << 1 |
                  (unsigned)wanted[CHILD_ERR] << 2))) { errno = EINVAL; return -1; }
    *c = (struct base_child){ .pid = -1, .phase = BC_DONE, .spec = *s, .fd = { -1, -1, -1, -1 } };
    if (s->sandbox) {
        if (s->sandbox->flags & BASE_SANDBOX_GROUP) c->spec.flags |= BASE_CHILD_GROUP;
        if (s->sandbox->flags & BASE_SANDBOX_SESSION) c->spec.flags |= BASE_CHILD_SESSION;
    }
    if (s->deadline) { c->deadline = *s->deadline; c->spec.deadline = &c->deadline; }
    struct base_fd_map *map = malloc((s->nmaps + 3) * sizeof *map);
    if (!map) return -1;
    if (s->nmaps) memcpy(map, s->map, s->nmaps * sizeof *map);
    size_t nmaps = s->nmaps;
    int pipes[BASE_CHILD_POLL_MAX][2] = { { -1, -1 }, { -1, -1 }, { -1, -1 }, { -1, -1 } };
    int report = -1, error = 0;
    for (int i = 0; i < BASE_CHILD_POLL_MAX; i++) {
        if (wanted[i]) {
            /* Keep pipe ends above all caller fd-map targets. */
            if (pipe2(pipes[i], O_CLOEXEC | O_NONBLOCK) < 0) { error = errno; break; }
            for (int j = 0; j < 2; j++) {
                if (pipes[i][j] >= floor) continue;
                int fd = fcntl(pipes[i][j], F_DUPFD_CLOEXEC, floor);
                if (fd < 0) { error = errno; break; }
                close(pipes[i][j]);
                pipes[i][j] = fd;
            }
            if (error) break;
        }
        if (i == CHILD_REPORT) break;
        int fd = pipes[i][i != CHILD_IN];
        if (wanted[i] && fcntl(fd, F_SETFL, 0) < 0) { error = errno; break; }
        if (i == CHILD_ERR && (s->flags & BASE_CHILD_MERGE_ERR))
            fd = wanted[CHILD_OUT] ? pipes[CHILD_OUT][1] :
                 (stdio & 2) ? (stdout_src == BASE_FD_INHERIT ? STDOUT_FILENO : stdout_src) :
                 (s->flags & BASE_CHILD_DEFAULT_NULL) ? BASE_FD_NULL : STDOUT_FILENO;
        if (!(stdio & (1u << i)) && (fd != -1 || (s->flags & BASE_CHILD_DEFAULT_NULL)))
            map[nmaps++] = (struct base_fd_map){ fd != -1 ? fd : BASE_FD_NULL, i };
    }
    if (!error) {
        report = pipes[CHILD_REPORT][1];
        pipes[CHILD_REPORT][1] = -1;
        struct base_child_spec child = *s;
        child.map = map;
        child.nmaps = nmaps;
        pid_t parent = getpid();
        if ((c->pid = fork()) == 0) {
            for (int i = 0; i < BASE_CHILD_POLL_MAX; i++) close_fd(&pipes[i][i == CHILD_IN]);
            const int child_pipes[] = { pipes[CHILD_IN][0], pipes[CHILD_OUT][1], pipes[CHILD_ERR][1] };
            child_launch(&child, NULL, parent, report, child_pipes);
        }
        if (c->pid < 0) error = errno;
    }
    close_fd(&report);
    free(map);
    for (int i = 0; i < BASE_CHILD_POLL_MAX; i++) {
        int parent_end = i == CHILD_IN;
        close_fd(&pipes[i][!parent_end]);
        if (error || (i == CHILD_IN && !s->input_len)) close_fd(&pipes[i][parent_end]);
        c->fd[i] = pipes[i][parent_end];
    }
    if (error) { errno = error; return -1; }
    c->phase = BC_RUNNING;
    if (s->out.buf && s->out.cap) ((char *)s->out.buf)[0] = '\0';
    if (s->err.buf && s->err.cap) ((char *)s->err.buf)[0] = '\0';
    return 0;
}

pid_t base_child_start_pid(const struct base_child_spec *s)
{
    struct base_child c;
    if (base_child_start(&c, s) < 0) return -1;
    for (int i = 0; i < BASE_CHILD_POLL_MAX; i++) close_fd(&c.fd[i]);
    return c.pid;
}

static int drain_output(int *fd, const struct base_child_sink *sink, size_t *used)
{
    char chunk[4096];
    /* Bound work per wakeup so input and deadlines cannot starve. */
    for (int i = 0; i < 16; i++) {
        ssize_t n = read(*fd, chunk, sizeof chunk);
        if (n > 0) {
            if (sink->feed && sink->feed(chunk, (size_t)n, sink->arg)) { errno = ECANCELED; return -1; }
            if (!sink->buf || !sink->cap) continue;
            char *buf = sink->buf;
            size_t size = (size_t)n, limit = sink->cap - 1, room = limit - *used;
            const char *src = chunk;
            if (sink->keep & BASE_RUN_TAIL) {
                if (size > limit) { src += size - limit; size = limit; }
                if (size > room) { *used -= size - room; memmove(buf, buf + (size - room), *used); }
            } else if (size > room) size = room;
            memcpy(buf + *used, src, size);
            buf[*used += size] = '\0';
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return 0;
        if (n < 0) return -1;
        close_fd(fd);
        break;
    }
    return 0;
}

ssize_t base_write_no_sigpipe(int fd, const void *buf, size_t n)
{
    sigset_t block, old, pending;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    int error = pthread_sigmask(SIG_BLOCK, &block, &old);
    if (error) { errno = error; return -1; }
    int had_pipe = sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE);
    ssize_t w = write(fd, buf, n > SSIZE_MAX ? SSIZE_MAX : n);
    error = errno;
    if (w < 0 && error == EPIPE && !had_pipe) {
        const struct timespec zero = { 0 };
        while (sigtimedwait(&block, NULL, &zero) < 0 && errno == EINTR) { }
    }
    (void)pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = error;
    return w;
}

size_t base_child_pollfds(const struct base_child *c, struct pollfd fds[BASE_CHILD_POLL_MAX], int *timeout_ms)
{
    size_t n = 0;
    /* No SIGCHLD handler or pidfd dependency: poll waitpid on platforms where
     * the caller's signal loop does not provide a child-exit wakeup. */
    int timeout = c->phase == BC_DONE ? 0 : 20;
    for (size_t i = 0; i < BASE_CHILD_POLL_MAX; i++)
        if (c->fd[i] >= 0) fds[n++] = (struct pollfd){ .fd = c->fd[i], .events = i == CHILD_IN ? POLLOUT : POLLIN };
    struct base_deadline phase_d = { CLOCK_MONOTONIC, c->phase_until };
    const struct base_deadline *d = (c->phase == BC_RUNNING || c->phase == BC_DRAINING) ? c->spec.deadline :
                                    c->phase != BC_DONE ? &phase_d : NULL;
    if (d) {
        int left = base_deadline_left_ms(d);
        if (left < timeout) timeout = left < 0 ? 0 : left;
    }
    if (timeout_ms) *timeout_ms = timeout;
    return n;
}

static void child_end_io(struct base_child *c)
{
    for (size_t i = 0; i < BASE_CHILD_POLL_MAX; i++) close_fd(&c->fd[i]);
}

void base_child_terminate(struct base_child *c)
{
    if (!c || c->pid <= 0 || c->reaped || c->phase == BC_TERM_SENT || c->phase == BC_KILL_SENT) return;
    close_fd(&c->fd[CHILD_IN]);
    int grace = c->spec.grace_ms;
    child_signal(c->pid, c->spec.flags, grace ? SIGTERM : SIGKILL);
    c->phase = grace ? BC_TERM_SENT : BC_KILL_SENT;
    c->phase_until = base_monotonic_ms() + (grace ? grace : 500);
}

int base_child_step(struct base_child *c, const struct pollfd *fds, size_t n)
{
    if (!c || (n && !fds)) { errno = EINVAL; return -1; }
    if (c->phase == BC_DONE) goto done;
    /* In particular, surface a queued pre-exec errno before checking deadline. */
    if (c->fd[CHILD_REPORT] >= 0) {
        int error;
        ssize_t r;
        do { r = read(c->fd[CHILD_REPORT], &error, sizeof error); } while (r < 0 && errno == EINTR);
        if (r >= 0 || errno != EAGAIN) {
            if (r && !c->error && !(r == (ssize_t)sizeof error && (c->spec.flags & CHILD_LEGACY_EXIT)))
                c->error = r == (ssize_t)sizeof error ? error : r < 0 ? errno : EIO;
            close_fd(&c->fd[CHILD_REPORT]);
        }
    }
    for (size_t i = 0; i < n; i++) {
        if (!fds[i].revents || fds[i].fd < 0) continue;
        int slot = 0;
        while (slot < BASE_CHILD_POLL_MAX && c->fd[slot] != fds[i].fd) slot++;
        if (slot == CHILD_IN) {
            const unsigned char *buf = c->spec.input;
            ssize_t w = base_write_no_sigpipe(c->fd[slot], buf + c->in_off, c->spec.input_len - c->in_off);
            if (w > 0) {
                if ((c->in_off += (size_t)w) == c->spec.input_len) close_fd(&c->fd[slot]);
            } else if (w < 0 && errno != EINTR && errno != EAGAIN) {
                if (errno != EPIPE && !c->error) c->error = errno;
                close_fd(&c->fd[slot]);
            }
        } else if (slot == CHILD_OUT || slot == CHILD_ERR) {
            if (drain_output(&c->fd[slot], slot == CHILD_OUT ? &c->spec.out : &c->spec.err,
                             slot == CHILD_OUT ? &c->out_len : &c->err_len) < 0) {
                if (!c->error) c->error = errno;
                close_fd(&c->fd[slot]);
            }
        }
    }
    if (c->phase == BC_RUNNING || c->phase == BC_DRAINING) {
        int left = c->spec.deadline ? base_deadline_left_ms(c->spec.deadline) : 1;
        if (!c->error && left <= 0) c->error = left == 0 ? ETIMEDOUT : errno;
        if (c->error) base_child_terminate(c);
    }
    int64_t now = base_monotonic_ms();
    if (c->phase == BC_TERM_SENT && now >= c->phase_until) {
        child_signal(c->pid, c->spec.flags, SIGKILL);
        c->phase = BC_KILL_SENT;
        c->phase_until = now + 500;
    }
    /* Keep the child unreaped until the drain is complete: it pins its PID
     * for group signalling even if a descendant holds an I/O pipe open. */
    if (c->phase == BC_RUNNING && !(c->spec.flags & CHILD_LEGACY_EXIT)) {
        siginfo_t info = { 0 };
        if (waitid(P_PID, (id_t)c->pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0) {
            if (info.si_pid) { c->phase = BC_DRAINING; close_fd(&c->fd[CHILD_IN]); }
        } else if (errno != EINTR) {
            goto wait_failed;
        }
    }
    int pending = 0;
    for (size_t i = 0; i < BASE_CHILD_POLL_MAX; i++) pending |= c->fd[i] >= 0;
    if (c->phase != BC_TERM_SENT && (!pending || c->phase == BC_KILL_SENT)) {
        pid_t pid = waitpid(c->pid, &c->status, WNOHANG);
        if (pid == c->pid) { c->reaped = 1; goto finish; }
        if (pid < 0 && errno != EINTR) goto wait_failed;
    }
    if (c->phase != BC_KILL_SENT || now < c->phase_until) return 0;
    if (!c->error) c->error = ETIMEDOUT;
    goto finish;
wait_failed:
    if (!c->error) c->error = errno;
    c->reaped = errno == ECHILD;
finish:
    child_end_io(c);
    c->phase = BC_DONE;
done:
    if (c->error) { errno = c->error; return -1; }
    return 1;
}

void base_child_close(struct base_child *c)
{
    if (!c) return;
    int error = errno;
    child_end_io(c);
    if (c->pid > 0 && !c->reaped) {
        child_signal(c->pid, c->spec.flags, SIGKILL);
        struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + 500 };
        c->reaped = wait_until(c->pid, &d, &c->status) == 0 || errno == ECHILD;
    }
    c->phase = BC_DONE;
    errno = error;
}

static void *child_reap(void *pid)
{
    (void)wait_until((pid_t)(intptr_t)pid, NULL, NULL);
    return NULL;
}

void base_child_dispose(struct base_child *c)
{
    child_end_io(c);
    if (c->pid > 0 && !c->reaped) {
        child_signal(c->pid, c->spec.flags, SIGKILL);
        /* Killed, it can still be held up in the kernel by a slow drive. The
         * program's signals stay with its own thread. */
        pid_t done = waitpid(c->pid, NULL, WNOHANG);
        if (done == 0 || (done < 0 && errno == EINTR)) {
            sigset_t all, old;
            pthread_t thread;
            sigfillset(&all);
            pthread_sigmask(SIG_SETMASK, &all, &old);
            int error = pthread_create(&thread, NULL, child_reap, (void *)(intptr_t)c->pid);
            pthread_sigmask(SIG_SETMASK, &old, NULL);
            if (!error) pthread_detach(thread);
            else say("exec: process %d stays unreaped until this program ends: %s", (int)c->pid, strerror(error));
        }
    }
    c->pid = 0;
    c->phase = BC_DONE;
}

int base_child_run(const struct base_child_spec *s)
{
    struct base_child c;
    if (base_child_start(&c, s) < 0) return -1;
    int rc;
    do {
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        int timeout;
        size_t n = base_child_pollfds(&c, fds, &timeout);
        if (poll(fds, n, timeout) < 0) {
            if (errno != EINTR) { rc = -1; break; }
            n = 0;
        }
        rc = base_child_step(&c, fds, n);
    } while (rc == 0);
    base_child_close(&c);
    if (rc < 0) return -1;
    if (WIFEXITED(c.status)) return WEXITSTATUS(c.status);
    if (WIFSIGNALED(c.status)) return 128 + WTERMSIG(c.status);
    errno = ECHILD;
    return -1;
}

int base_run_io(char *const argv[], const void *stdin_data, size_t stdin_len,
                char *out, size_t out_size, char *err, size_t err_size, int timeout_ms,
                unsigned flags)
{
    struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    int merged = err && err == out && out_size;
    if (out && out_size) out[0] = '\0';
    if (err && err_size && !merged) err[0] = '\0';
    const struct base_child_spec s = {
        .argv = argv, .flags = BASE_CHILD_GROUP | BASE_CHILD_DEFAULT_NULL | CHILD_LEGACY_EXIT |
                               (merged ? BASE_CHILD_MERGE_ERR : 0),
        .input = stdin_data, .input_len = stdin_data ? stdin_len : 0,
        .out = { .buf = out, .cap = out_size, .keep = flags & BASE_RUN_TAIL },
        .err = { .buf = merged ? NULL : err, .cap = err_size,
                 .keep = (flags & (BASE_RUN_TAIL | BASE_RUN_ERR_TAIL)) ? BASE_RUN_TAIL : 0 },
        .deadline = timeout_ms > 0 ? &d : NULL,
    };
    return base_child_run(&s);
}

int base_notify(const struct base_notification *note, unsigned *id)
{
    static const char tool[] = "/usr/bin/gdbus";
    if (id) *id = 0;
    if (!note || !note->bus || !note->app || !note->summary || !note->body) { errno = EINVAL; return -1; }
    if (access(note->bus, F_OK) < 0 || access(tool, X_OK) < 0) return -1;
    char address[PATH_MAX + 16], replaces[16], ms[16], out[128];
    int n = snprintf(address, sizeof address, "unix:path=%s", note->bus);
    if (n < 0 || (size_t)n >= sizeof address) { errno = ENAMETOOLONG; return -1; }
    snprintf(replaces, sizeof replaces, "%u", note->replaces);
    snprintf(ms, sizeof ms, "%d", note->expire_ms);
    const char *in[] = { note->app, note->summary, note->body };
    char *strings[3] = { 0 };
    int rc = -1;
    for (size_t i = 0; i < sizeof strings / sizeof *strings; i++) {
        size_t len = strlen(in[i]);
        if (len > (SIZE_MAX - 3) / 2) { errno = EOVERFLOW; goto done; }
        char *p = strings[i] = malloc(2 * len + 3);
        if (!p) goto done;
        *p++ = '\'';
        for (const char *s = in[i]; *s; s++) {
            switch (*s) {
            case '\n': *p++ = '\\'; *p++ = 'n'; break;
            case '\r': *p++ = '\\'; *p++ = 'r'; break;
            case '\t': *p++ = '\\'; *p++ = 't'; break;
            case '\'': case '\\': *p++ = '\\'; /* fall through */
            default: *p++ = *s; break;
            }
        }
        *p++ = '\'';
        *p = '\0';
    }
    char *argv[] = { (char *)tool, "call", "--address", address, "--timeout", "2", "--dest",
        "org.freedesktop.Notifications", "--object-path", "/org/freedesktop/Notifications",
        "--method", "org.freedesktop.Notifications.Notify", strings[0], replaces, "''",
        strings[1], strings[2], "[]", note->critical ? "{'urgency': <byte 2>}" : "{}", ms, NULL };
    if (note->spawn) {
        const struct base_child_setup setup = { .fd = { BASE_CHILD_NULL, BASE_CHILD_INHERIT, BASE_CHILD_INHERIT },
            .flags = BASE_CHILD_SESSION, .unblock = note->unblock };
        rc = note->spawn(tool, argv, &setup) < 0 ? -1 : 0;
    } else {
        rc = base_run_capture(argv, out, sizeof out, NULL, 0, 2000);
        if (rc > 0 || (rc == 0 && id && sscanf(out, "(uint32 %u,)", id) != 1 && sscanf(out, "(%u,)", id) != 1)) {
            errno = EIO;
            rc = -1;
        }
    }
done: {
    int error = errno;
    for (size_t i = 0; i < sizeof strings / sizeof *strings; i++) free(strings[i]);
    errno = error;
    return rc;
}
}
