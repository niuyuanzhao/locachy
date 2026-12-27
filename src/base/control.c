/* The control channel between process 1 and its programs (see internal.h),
 * and the calls programs make through it (base.h) that need the screen, the
 * keys or the pointer: what process 1 gives and takes back (control_service),
 * the requests that wait for its answer, the owner session. Its descriptor,
 * messages, power requests and listening sockets need none of them
 * (control-io.c), nor do the app states (app-state.c): a program using only
 * those links none of this. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "exec.h"
#include "internal.h"
#include "session.h"
#include "view-screen.h"
#include "wayland-backend.h"
#include "tty-backend.h"

/* A separate restricted owner channel: never the display's privileged
 * control descriptor, and never given to a network worker. */
static int session = -2, session_allowed, session_cancelled;
static unsigned long long session_epoch, session_request;

int base_session_fd(void)
{
    if (session == -2) {
        const char *s = getenv("LOCACHY_SESSION_FD");
        char *end = NULL;
        long fd = s ? strtol(s, &end, 10) : -1;
        session = s && end && !*end && fd >= 3 && fd <= 1048576 ? (int)fd : -1;
        unsetenv("LOCACHY_SESSION_FD");
        if (session >= 0) fcntl(session, F_SETFD, FD_CLOEXEC);
    }
    return session;
}

static int session_policy(const char *text)
{
    unsigned long long epoch;
    int allowed, end = 0;
    if (sscanf(text, "policy %llu %d%n", &epoch, &allowed, &end) != 2 || text[end] ||
        (allowed != 0 && allowed != 1) || epoch < session_epoch) return 0;
    int changed = epoch != session_epoch || allowed != session_allowed;
    session_epoch = epoch;
    session_allowed = allowed;
    if (changed) session_cancelled = 0;
    return changed;
}

int base_session_service(void)
{
    int fd = base_session_fd(), changed = 0;
    if (fd < 0) return -1;
    char text[160];
    for (;;) {
        ssize_t n = recv(fd, text, sizeof text - 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return changed;
        if (n <= 0) {
            close(fd);
            session = -1;
            session_allowed = session_cancelled = 0;
            return -1;
        }
        text[n] = 0;
        changed |= session_policy(text);
    }
}

int base_session_input_allowed(void)
{
    return base_session_fd() >= 0 && session_allowed && session_cancelled;
}

/* Bounded requests: unsolicited revocations are processed before replies.
 * A request never retries after a possible side effect. Returns the code of
 * the reply for the epoch asked in (0: refused), or -1 without one. */
static int session_ask(const char *verb, int value)
{
    int fd = base_session_fd();
    if (fd < 0) return -1;
    base_session_service();
    if (session < 0) return -1;
    unsigned long long id = ++session_request, epoch = session_epoch;
    char text[160];
    int len = snprintf(text, sizeof text, "%s %llu %llu %d", verb, id, epoch, value);
    if (len < 0 || (size_t)len >= sizeof text) return -1;
    if (send(fd, text, (size_t)len, MSG_NOSIGNAL | MSG_DONTWAIT) != len) return -1;
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 1000 };
    for (;;) {
        int left = base_deadline_left_ms(&deadline);
        if (left <= 0) return -1;
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, left) < 0 && errno == EINTR) continue;
        if (!(p.revents & POLLIN)) return -1;
        ssize_t n = recv(fd, text, sizeof text - 1, MSG_DONTWAIT);
        if (n <= 0) return -1;
        text[n] = 0;
        if (strncmp(text, "policy ", 7) == 0) { session_policy(text); continue; }
        unsigned long long got, got_epoch;
        int ok, end = 0;
        if (sscanf(text, "result %llu %llu %d%n", &got, &got_epoch, &ok, &end) == 3 &&
            !text[end] && got == id) {
            return got_epoch == epoch && session_epoch == epoch ? ok : -1;
        }
    }
}

int base_session_input_cancelled(void)
{
    if (session_ask("cancelled", 0) <= 0) return -1;
    session_cancelled = 1;
    return 0;
}

int base_sleep_inhibit(int enabled)
{
    if (enabled && !base_session_input_allowed()) return -1;
    return session_ask("inhibit", !!enabled) > 0 ? 0 : -1;
}

int base_session_hold(enum base_hold hold)
{
    int fd = base_session_fd();
    char text[16];
    int len = snprintf(text, sizeof text, "hold %d", (int)hold);
    if (fd >= 0) return send(fd, text, (size_t)len, MSG_NOSIGNAL | MSG_DONTWAIT) == len ? 0 : -1;
    if (control_fd() < 0 || control_send_fields(control_fd(), (const char *const[]){ "hold", text + 5, NULL }) < 0) return -1;
    return 0;
}

int base_session_caps(int desired)
{
    if (desired < -1 || desired > 1) return -1;
    int fd = base_session_fd();
    if (fd >= 0) {
        if (desired >= 0 && !base_session_input_allowed()) return -1;
        int ok = session_ask("caps", desired);
        return ok == 1 ? 0 : ok == 2 ? 1 : -1;
    }
    if (control_fd() >= 0) {
        if (desired >= 0) {
            keys_set_caps(desired);
            const char *fields[] = { "caps", desired ? "1" : "0", NULL };
            if (control_send_fields(control_fd(), fields) < 0) return -1;
        }
        return !!(keys_locks() & KEYS_LOCK_CAPS);
    }
    return -1;
}

static int shown;    /* a "take" arrived that key_get has not reported */

/* The screen came (ok: it is usable), with these keyboards and locks (-1: not
 * said): what process 1 changes with it is read again. */
static int taken(int ok, const int *keyboards, int n, int locks)
{
    keys_reload(); /* rc.conf's keys and the key table, as settings may have left them */
    keys_take(keyboards, n);
    if (locks >= 0) keys_set_locks(locks);
    pointer_resume();
    if (ok) shown = 1; /* else another take comes (screen_take) */
    return 1;
}

int control_service(char *other, size_t size, int *len)
{
    char msg[CONTROL_MAX];
    int fds[CONTROL_MAX_FDS], n;

    int got = control_fd() < 0 ? 0 : control_recv(control_fd(), msg, sizeof msg, fds, &n);
    if (got <= 0) {
        return 0;
    }
    /* "take", "take-view" and "keys" may carry the locks, process 1's, as their last field. */
    int locks = got > 5 && (strcmp(msg, "take") == 0 || strcmp(msg, "keys") == 0) ? atoi(msg + 5) : -1;
    if (strcmp(msg, "take") == 0 && n >= 1) return taken(screen_take(fds[0]), fds + 1, n - 1, locks);
    if (strcmp(msg, "take-view") == 0 && n >= 2) {
        char *f[6];
        int count = control_fields(msg, got, f, 6);
        if (count >= 5)
            return taken(screen_take_view(f[4], fds[0], fds[1], (uint32_t)strtoul(f[1], NULL, 10),
                                          (uint32_t)strtoul(f[2], NULL, 10), atoi(f[3]) / 1000.0),
                         fds + 2, n - 2, count > 5 ? atoi(f[5]) : -1);
    }
    if (strcmp(msg, "keys") == 0) {
        int held[CONTROL_MAX_FDS], had = keys_fds(held, CONTROL_MAX_FDS);
        keys_update(fds, n);
        if (locks >= 0 && had == 0 && n > 0) keys_set_locks(locks); /* a program's own presses stand */
        return 1;
    }
    if (strcmp(msg, "pointer-retry") == 0 && n == 0) {
        pointer_retry();
        return 1;
    }
    if (strncmp(msg, "pointer-remove", 15) == 0 && n == 0 && got > 15) {
        pointer_remove(msg + 15);
        return 1;
    }
    if (strncmp(msg, "pointer", 8) == 0 && n == 1 && got > 8) {
        pointer_take(fds[0], msg + 8); /* "pointer" NUL PATH */
        return 1;
    }
    if (n == 0 && (strcmp(msg, "screens") == 0 || strcmp(msg, "pointer-enter") == 0 ||
                   strcmp(msg, "pointer-left") == 0)) {
        char *fields[1 + 5 * 8];
        int count = control_fields(msg, got, fields, (int)(sizeof fields / sizeof fields[0]));
        if (strcmp(msg, "screens") == 0) {
            screen_desk(fields + 1, count - 1); /* before a take: where its screens are */
        } else if (strcmp(msg, "pointer-enter") == 0 && count == 3) {
            pointer_came(atoi(fields[1]), atoi(fields[2]));
        } else if (strcmp(msg, "pointer-left") == 0) {
            pointer_went();
        }
        return 1;
    }
    for (int i = 0; i < n; i++) {
        close(fds[i]);
    }
    if (strcmp(msg, "rescale") == 0) {
        if (screen_rescale()) shown = 1;
        return 1;
    }
    if (strcmp(msg, "release") == 0) {
        screen_release();
        keys_release();
        pointer_release();
        control_send(control_fd(), "released", 8, NULL, 0);
        return 1;
    }
    if (other != NULL && (size_t)got < size) {
        memcpy(other, msg, (size_t)got + 1);
        *len = got;
        return 2;
    }
    return 1;
}

void control_wait_take(void)
{
    while (!shown && control_service(NULL, 0, NULL)) {
    }
}

int control_shown(void)
{
    int s = shown;

    shown = 0;
    return s;
}

/* Send verb ARG... and wait for an answer whose first field is one of
 * want (up to a NULL); its fields go into fields. Returns how many fields,
 * 0 if there is no process 1 to ask. */
static int ask(const char *verb, char *const argv[], const char *const *want,
               char *msg, size_t size, char **fields, int max)
{
    const char *out[16] = { verb };
    int n = 1, len;

    for (; argv != NULL && argv[n - 1] != NULL && n < 15; n++) {
        out[n] = argv[n - 1];
    }
    out[n] = NULL;
    if (control_fd() < 0 || control_send_fields(control_fd(), out) < 0) {
        return 0;
    }
    for (;;) {
        int r = control_service(msg, size, &len);
        if (r == 0) {
            return 0;
        }
        if (r != 2) {
            continue;
        }
        for (const char *const *w = want; *w != NULL; w++) {
            if (strcmp(msg, *w) == 0) {
                return control_fields(msg, len, fields, max);
            }
        }
    }
}

int base_call(char *const argv[])
{
    if (tty_backend_active && tty_backend_active() && tty_backend_run) {
        return tty_backend_run(argv);
    }
    static const char *const want[] = { "returned", NULL };
    char msg[CONTROL_MAX], *f[3];

    return ask("call", argv, want, msg, sizeof msg, f, 3) == 3 ? atoi(f[2]) : -1;
}

void base_open_on(const char *screen, char *const argv[], char *why, size_t size)
{
    if (tty_backend_active && tty_backend_active()) {
        snprintf(why, size, "cannot open a graphical task from a terminal session");
        return;
    }
    char *on[16];
    int k = 0;
    if (argv && screen) on[k++] = (char *)screen;
    for (int i = 0; argv && argv[i] && k < 15; i++) on[k++] = argv[i];
    on[k] = NULL;
    static const char *const want[] = { "back", "ended", "shown", NULL };
    char msg[CONTROL_MAX], *f[3];
    int n = ask(!argv ? "desktop-open" : screen ? "open-on" : "open", argv ? on : NULL, want, msg, sizeof msg, f, 3);

    if (n == 0) {
        snprintf(why, size, "no process 1 to ask");
    } else if (n == 3) {
        snprintf(why, size, "%s %s %s", f[0], f[1], f[2]);
    } else {
        snprintf(why, size, "%s %s", f[0], n > 1 ? f[1] : "?");
    }
}

void base_tasks(char *buf, size_t size)
{
    static const char *const want[] = { "tasks", NULL };
    char msg[CONTROL_MAX], *f[32];
    int n = ask("tasks?", NULL, want, msg, sizeof msg, f, 32);
    size_t len = 0;

    buf[0] = '\0';
    for (int i = 1; i < n && len < size; i++) {
        len += (size_t)snprintf(buf + len, size - len, "%s\n", f[i]);
    }
}

void base_kill(char *const argv[])
{
    static const char *const want[] = { "ended", NULL };
    char msg[CONTROL_MAX], *f[3];

    ask("kill", argv, want, msg, sizeof msg, f, 3);
}

void base_apps(char *buf, size_t size)
{
    static const char *const want[] = { "apps", NULL };
    char msg[CONTROL_MAX], *fields[2];
    int n = ask("apps?", NULL, want, msg, sizeof msg, fields, 2);

    if (size > 0) {
        snprintf(buf, size, "%s", n == 2 ? fields[1] : "");
    }
}

int base_app_request(const char *verb, const char *name, const char *target, char *why, size_t size)
{
    static const char *const want[] = { "app-result", NULL };
    char msg[CONTROL_MAX], *fields[4];
    char *argv[] = { (char *)verb, (char *)name, (char *)target, NULL };
    int n = ask("app", argv, want, msg, sizeof msg, fields, 4);

    if (size > 0) {
        snprintf(why, size, "%s", n == 4 ? fields[3] : "container control unavailable");
    }
    return n == 4 && strcmp(fields[1], "ok") == 0 ? 0 : -1;
}

int base_app_action(const char *action, const char *name, char *why, size_t size)
{
    return base_app_request(action, name, NULL, why, size);
}

/* Optional, HOOK_OPEN in tools/base-library.sh: weak, as process 1 links no open.c. */
__attribute__((weak)) int open_request_publish(const char *with, const char *target);

int open_in_home(const char *with, const char *target)
{
    static const char *const home[] = { "home", NULL };
    if ((target && strchr(target, '\n')) || (with && strchr(with, '\n'))) {
        return -1;
    }
    if (wl_backend_requested() > 0) {
        const char *prog = with;
        if (prog && strncmp(prog, "program:", 8) == 0) prog += 8;
        const struct base_native_program *native = base_native_find(prog);
        if (native && !(native->flags & BASE_NATIVE_DIRECT_ONLY)) {
            char *argv[] = { "locachy-seat", "--window", (char *)native->program,
                             (char *)(target && *target ? target : NULL), NULL };
            int rc = base_child_run(&(struct base_child_spec){ .path = "/usr/local/bin/locachy-seat",
                                          .argv = argv, .flags = BASE_CHILD_SESSION });
            if (rc == 0) return 0;
            if (rc < 0) say("open_in_home: locachy-seat --window %s: %s", prog, strerror(errno));
            else say("open_in_home: locachy-seat --window %s failed (status %d)", prog, rc);
            return -1;
        }
        char why[512];
        /* The bar can wait for a choice, as with xdg-open. */
        if (base_open_request(BASE_OPEN_HOST_SOCKET, prog && *prog ? prog : NULL,
                              target, 5 * 60 * 1000, why, sizeof why) == 0) return 0;
        say("open_in_home: %s", why);
        return -1;
    }
    /* One unique request in the queue (open.c), never a shared slot that a
     * second producer could overwrite. */
    if (!open_request_publish || open_request_publish(with, target ? target : "") != 0) {
        return -1;
    }
    if (control_fd() >= 0) {
        control_send_fields(control_fd(), home);
    }
    return 0;
}
