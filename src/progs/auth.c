/*
 * progs/auth.c: a PAM transaction in a child process of its own (auth.h).
 * Lines from the child: "secret TEXT" (asks, not to be shown: a password),
 * "ask TEXT" (asks), "info TEXT", "error TEXT" (what a module says), "failed
 * TEXT" (PAM's own word when it fails), "passed" (it succeeded); each
 * "secret"/"ask" waits for one line back. It succeeded only if it said
 * "passed" and exited 0: a process that reaps children itself (or ignores
 * SIGCHLD) can take its exit status first, and then "passed" decides. Tests
 * build it with AUTH_TEST and set auth_confdir: a directory of their own
 * services (pam_start_confdir), never the system's.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <security/pam_appl.h>

#include "auth.h"
#include "file-io.h"

#ifdef AUTH_TEST
const char *auth_confdir;
#endif

struct child {
    int in, out;
};

#ifndef N_
#define N_(s) (s)
#endif

#define AUTH_WAY_ENTRY(kind, rc, service, label, prompt, bus) \
    { kind, rc, service, label, prompt, bus },
const struct auth_way auth_biometric_ways[] = {
    AUTH_BIOMETRIC_WAYS(AUTH_WAY_ENTRY)
};
#undef AUTH_WAY_ENTRY
const int auth_biometric_count = sizeof auth_biometric_ways / sizeof auth_biometric_ways[0];

const struct auth_way *auth_biometric_for(const char *service)
{
    for (int i = 0; i < auth_biometric_count; i++) {
        if (strcmp(auth_biometric_ways[i].service, service) == 0) {
            return &auth_biometric_ways[i];
        }
    }
    return NULL;
}

static void put_line(int fd, const char *kind, const char *text)
{
    char line[1024];
    int n = snprintf(line, sizeof line, "%s %s", kind, text ? text : "");
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    for (int i = 0; i < n; i++)
        if (line[i] == '\n' || line[i] == '\r') line[i] = ' ';
    line[n++] = '\n';
    base_write_all(fd, line, (size_t)n, 0);
}

static int converse(int n, const struct pam_message **msg, struct pam_response **resp, void *data)
{
    struct child *c = data;
    struct pam_response *r = calloc((size_t)n, sizeof *r);
    if (r == NULL) {
        return PAM_BUF_ERR;
    }
    for (int i = 0; i < n; i++) {
        int style = msg[i]->msg_style;
        if (style == PAM_PROMPT_ECHO_OFF || style == PAM_PROMPT_ECHO_ON) {
            put_line(c->out, style == PAM_PROMPT_ECHO_OFF ? "secret" : "ask", msg[i]->msg);
            char line[1024], ch;
            size_t len = 0;
            ssize_t got;
            for (;;) {
                got = read(c->in, &ch, 1);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0 || ch == '\n') break;
                if (len < sizeof line - 1) line[len++] = ch;
            }
            line[len] = '\0';
            if (got > 0) r[i].resp = strdup(line);
            explicit_bzero(line, sizeof line);
            if (!r[i].resp) {
                for (int k = 0; k < i; k++) {
                    if (r[k].resp) explicit_bzero(r[k].resp, strlen(r[k].resp));
                    free(r[k].resp);
                }
                free(r);
                return PAM_CONV_ERR;
            }
        } else {
            put_line(c->out, style == PAM_ERROR_MSG ? "error" : "info", msg[i]->msg);
        }
    }
    *resp = r;
    return PAM_SUCCESS;
}

int auth_start(struct auth *a, const char *service, const char *user, int what)
{
    int up[2], down[2];
    memset(a, 0, sizeof *a);
    a->from = a->to = -1;
    if (pipe2(up, O_CLOEXEC) < 0) {
        return -1;
    }
    if (pipe2(down, O_CLOEXEC) < 0) {
        close(up[0]);
        close(up[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0); /* auth_stop ends whatever its modules started too */
        signal(SIGPIPE, SIG_DFL);
        close(up[0]);
        close(down[1]);
        struct child c = { down[0], up[1] };
        /* This child sees passwords. Exec by a PAM module resets dumpability. */
        if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) < 0)
            dprintf(STDERR_FILENO, "auth: cannot disable process dumps: %s\n", strerror(errno));
        struct pam_conv conv = { converse, &c };
        pam_handle_t *h = NULL;
#ifdef AUTH_TEST
        int rc = pam_start_confdir(service, user, &conv, auth_confdir, &h);
#else
        int rc = pam_start(service, user, &conv, &h);
#endif
        if (rc == PAM_SUCCESS) {
            rc = what == AUTH_CHANGE ? pam_chauthtok(h, 0) : pam_authenticate(h, 0);
        }
        if (rc == PAM_SUCCESS && what == AUTH_AUTHENTICATE) {
            rc = pam_acct_mgmt(h, 0);
        }
        if (rc != PAM_SUCCESS) {
            put_line(c.out, "failed", pam_strerror(h, rc));
        } else {
            put_line(c.out, "passed", "");
        }
        if (h != NULL) {
            pam_end(h, rc);
        }
        _exit(rc == PAM_SUCCESS ? 0 : 1);
    }
    close(up[1]);
    close(down[0]);
    if (pid < 0) {
        close(up[0]);
        close(down[1]);
        return -1;
    }
    fcntl(up[0], F_SETFL, O_NONBLOCK);
    a->pid = pid;
    a->from = up[0];
    a->to = down[1];
    return 0;
}

static void ended(struct auth *a)
{
    int status = 0;
    pid_t pid = a->pid, r;
    while ((r = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
    }
    close(a->from);
    close(a->to);
    a->from = a->to = -1;
    a->pid = 0;
    a->asking = AUTH_IDLE;
    a->done = 1;
    if (r != pid) {
        a->status = a->passed ? 0 : 255; /* reaped by someone else: what it said */
    } else {
        a->status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (a->status == 0 && !a->passed) {
            a->status = 255;
        }
    }
}

struct auth_batch { struct auth *auth; int lines; };

static int got_line(const char *line, size_t len, void *arg)
{
    struct auth_batch *batch = arg;
    struct auth *a = batch->auth;
    int at_once = batch->lines++ > 0;
    const char *text = strchr(line, ' ');
    text = text ? text + 1 : line + len;
    if (strncmp(line, "secret ", 7) == 0 || strncmp(line, "ask ", 4) == 0) {
        a->asking = line[0] == 's' ? AUTH_ASKS_HIDDEN : AUTH_ASKS_SHOWN;
        snprintf(a->prompt, sizeof a->prompt, "%s", text);
        a->said = 0;
    } else if (strncmp(line, "passed ", 7) == 0) {
        a->passed = 1;
    } else if (strncmp(line, "failed ", 7) == 0) {
        if (!a->said) {
            snprintf(a->message, sizeof a->message, "%s", text);
        }
    } else if (*text) {
        size_t n = a->said && at_once ? strlen(a->message) : 0;
        snprintf(a->message + n, sizeof a->message - n, "%s%s", n ? " " : "", text);
        a->said = 1;
    }
    return 0;
}

int auth_read(struct auth *a)
{
    if (!a->pid) return 0;
    struct auth_batch batch = { a, 0 };
    struct base_lines lines = {
        .buf = a->line, .cap = sizeof a->line,
        .len = a->len < sizeof a->line ? a->len : 0,
        .overflow = a->len == sizeof a->line,
        .flags = BASE_LINES_LF | BASE_LINES_DROP, .line = got_line, .arg = &batch,
    };
    char buf[1024];
    for (;;) {
        ssize_t r = read(a->from, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) break;
        if (!r) { ended(a); return 1; }
        if (base_lines_feed(&lines, buf, (size_t)r) < 0) break;
    }
    /* Persist the drop state in a length that cannot be a valid line. */
    a->len = lines.overflow ? sizeof a->line : lines.len;
    return batch.lines != 0;
}

int auth_answer(struct auth *a, const char *text)
{
    if (a->pid == 0 || a->asking == AUTH_IDLE) {
        return -1;
    }
    a->asking = AUTH_IDLE;
    size_t n = strlen(text);
    char *line = malloc(n + 1);
    if (line == NULL) {
        return -1;
    }
    memcpy(line, text, n);
    line[n] = '\n';
    int ok = write(a->to, line, n + 1) == (ssize_t)(n + 1);
    explicit_bzero(line, n + 1);
    free(line);
    return ok ? 0 : -1;
}

void auth_stop(struct auth *a)
{
    if (a->pid == 0) {
        return;
    }
    /* At once: a module waiting on a device or a bus would not end on a
     * request, and its service notices the client gone. A command a module
     * runs in a session of its own (pam_exec) is not in the group: the
     * lock's cgroup ends it when the lock exits (process 1). */
    kill(-a->pid, SIGKILL);
    kill(a->pid, SIGKILL);
    ended(a);
    a->done = 0;
}
