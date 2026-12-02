/* Bounded subprocess execution with stdout/stderr capture (exec.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "exec.h"

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void drain_into(int *fd, char *buf, size_t cap, size_t *len)
{
    char sink[512];
    for (;;) {
        ssize_t r;
        if (buf && cap > 1 && *len + 1 < cap) {
            r = read(*fd, buf + *len, cap - 1 - *len);
        } else {
            r = read(*fd, sink, sizeof sink);
        }
        if (r > 0) {
            if (buf && cap > 1 && *len + 1 < cap) {
                *len += (size_t)r;
                if (*len >= cap) *len = cap - 1;
                buf[*len] = '\0';
            }
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        close(*fd);
        *fd = -1;
        break;
    }
}

/* Keep the tail of a full buffer (BASE_RUN_TAIL): shift out the oldest bytes. */
static void drain_tail(int *fd, char *buf, size_t cap, size_t *len)
{
    char chunk[512];
    if (cap < 2) {
        drain_into(fd, buf, cap, len);
        return;
    }
    for (;;) {
        ssize_t r = read(*fd, chunk, sizeof chunk);
        if (r > 0) {
            size_t n = (size_t)r < sizeof chunk ? (size_t)r : sizeof chunk, keep = cap - 1;
            if (n >= keep) {
                memcpy(buf, chunk + (n - keep), keep);
                *len = keep;
            } else {
                if (*len + n > keep) {
                    size_t drop = *len + n - keep;
                    memmove(buf, buf + drop, *len - drop);
                    *len -= drop;
                }
                memcpy(buf + *len, chunk, n);
                *len += n;
            }
            buf[*len] = '\0';
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        close(*fd);
        *fd = -1;
        break;
    }
}

int base_run_io(char *const argv[], const void *stdin_data, size_t stdin_len,
                char *out, size_t out_size, char *err, size_t err_size, int timeout_ms,
                unsigned flags)
{
    if (!argv || !argv[0]) {
        errno = EINVAL;
        return -1;
    }
    if (out && out_size > 0) out[0] = '\0';
    int merged = (err && err == out && out_size > 0);
    if (err && err_size > 0 && !merged) err[0] = '\0';

    int ip[2] = { -1, -1 }, op[2] = { -1, -1 }, ep[2] = { -1, -1 };
    int want_in = (stdin_data != NULL);
    int want_out = (out != NULL && out_size > 0);
    int want_err = (!merged && err != NULL && err_size > 0);
    if (want_in && pipe2(ip, O_CLOEXEC | O_NONBLOCK) < 0) return -1;
    if (want_out && pipe2(op, O_CLOEXEC | O_NONBLOCK) < 0) {
        if (ip[0] >= 0) { close(ip[0]); close(ip[1]); }
        return -1;
    }
    if (want_err && pipe2(ep, O_CLOEXEC | O_NONBLOCK) < 0) {
        if (ip[0] >= 0) { close(ip[0]); close(ip[1]); }
        if (op[0] >= 0) { close(op[0]); close(op[1]); }
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        if (ip[0] >= 0) { close(ip[0]); close(ip[1]); }
        if (op[0] >= 0) { close(op[0]); close(op[1]); }
        if (ep[0] >= 0) { close(ep[0]); close(ep[1]); }
        errno = e;
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            if (!want_in) dup2(nullfd, STDIN_FILENO);
            if (!want_out) dup2(nullfd, STDOUT_FILENO);
            if (!want_err && !merged) dup2(nullfd, STDERR_FILENO);
            if (nullfd > STDERR_FILENO) close(nullfd);
        }
        if (want_in) {
            int fl = fcntl(ip[0], F_GETFL);
            if (fl >= 0) fcntl(ip[0], F_SETFL, fl & ~O_NONBLOCK);
            dup2(ip[0], STDIN_FILENO);
        }
        if (want_out) {
            dup2(op[1], STDOUT_FILENO);
            if (merged) dup2(op[1], STDERR_FILENO);
        }
        if (want_err) dup2(ep[1], STDERR_FILENO);
        if (strchr(argv[0], '/')) execv(argv[0], argv);
        else execvp(argv[0], argv);
        _exit(127);
    }

    if (ip[0] >= 0) close(ip[0]);
    if (op[1] >= 0) close(op[1]);
    if (ep[1] >= 0) close(ep[1]);
    if (want_in && stdin_len == 0) {
        close(ip[1]);
        ip[1] = -1;
    }

    const unsigned char *ibuf = stdin_data;
    size_t ioff = 0, olen = 0, elen = 0;
    /* A child that closes stdin early must not kill us with SIGPIPE. */
    struct sigaction ignore_pipe = { .sa_handler = SIG_IGN }, saved_pipe;
    if (want_in) sigaction(SIGPIPE, &ignore_pipe, &saved_pipe);
    long long deadline = timeout_ms > 0 ? mono_ms() + timeout_ms : 0;
    int timed_out = 0;

    while (ip[1] >= 0 || op[0] >= 0 || ep[0] >= 0) {
        struct pollfd pfds[3];
        int nf = 0, ii = -1, oi = -1, ei = -1;
        if (ip[1] >= 0) { ii = nf; pfds[nf++] = (struct pollfd){ .fd = ip[1], .events = POLLOUT }; }
        if (op[0] >= 0) { oi = nf; pfds[nf++] = (struct pollfd){ .fd = op[0], .events = POLLIN }; }
        if (ep[0] >= 0) { ei = nf; pfds[nf++] = (struct pollfd){ .fd = ep[0], .events = POLLIN }; }
        int wait_ms = -1;
        if (timeout_ms > 0) {
            long long rem = deadline - mono_ms();
            if (rem <= 0) {
                timed_out = 1;
                break;
            }
            wait_ms = rem > 30000 ? 30000 : (int)rem;
        }
        int pr = poll(pfds, (nfds_t)nf, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            if (timeout_ms > 0 && mono_ms() >= deadline) {
                timed_out = 1;
                break;
            }
            continue;
        }
        if (ii >= 0 && pfds[ii].revents) {
            if (pfds[ii].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(ip[1]);
                ip[1] = -1;
            } else {
                ssize_t w = write(ip[1], ibuf + ioff, stdin_len - ioff);
                if (w > 0) {
                    ioff += (size_t)w;
                    if (ioff >= stdin_len) { close(ip[1]); ip[1] = -1; }
                } else if (w < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    close(ip[1]);
                    ip[1] = -1;
                }
            }
        }
        if (oi >= 0 && pfds[oi].revents) {
            if (flags & BASE_RUN_TAIL) drain_tail(&op[0], out, out_size, &olen);
            else drain_into(&op[0], out, out_size, &olen);
        }
        if (ei >= 0 && pfds[ei].revents) {
            if (flags & (BASE_RUN_TAIL | BASE_RUN_ERR_TAIL)) drain_tail(&ep[0], err, err_size, &elen);
            else drain_into(&ep[0], err, err_size, &elen);
        }
    }

    if (ip[1] >= 0) close(ip[1]);
    if (op[0] >= 0) close(op[0]);
    if (ep[0] >= 0) close(ep[0]);
    if (want_in) sigaction(SIGPIPE, &saved_pipe, NULL);

    int status = 0;
    if (timed_out) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        errno = ETIMEDOUT;
        return -1;
    }

    for (;;) {
        pid_t w = waitpid(pid, &status, timeout_ms > 0 ? WNOHANG : 0);
        if (w == pid) break;
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (timeout_ms > 0 && mono_ms() >= deadline) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            errno = ETIMEDOUT;
            return -1;
        }
        struct timespec sl = { 0, 10 * 1000 * 1000 };
        nanosleep(&sl, NULL);
    }

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

int base_run_capture(char *const argv[], char *out, size_t out_size,
                     char *err, size_t err_size, int timeout_ms)
{
    return base_run_io(argv, NULL, 0, out, out_size, err, err_size, timeout_ms, 0);
}

int base_run_status(char *const argv[], int timeout_ms)
{
    return base_run_capture(argv, NULL, 0, NULL, 0, timeout_ms);
}

int base_drop_to_user(const char *user, uid_t uid, gid_t gid)
{
    uid_t ru, eu, su;
    gid_t rg, eg, sg;
    if (uid == 0 || gid == 0) {
        errno = EINVAL;
        return -1;
    }
    if (user && user[0]) {
        if (initgroups(user, gid) < 0) return -1;
    } else {
        if (setgroups(0, NULL) < 0) return -1;
    }
    if (setresgid(gid, gid, gid) < 0 || setresuid(uid, uid, uid) < 0) return -1;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) return -1;
    if (getresuid(&ru, &eu, &su) < 0 || ru != uid || eu != uid || su != uid ||
        getresgid(&rg, &eg, &sg) < 0 || rg != gid || eg != gid || sg != gid) {
        errno = EPERM;
        return -1;
    }
    return 0;
}
