/* The programs' side of the system jobs' queue (jobs.h): requests to
 * locachy-jobs on its control socket, plus local cgroup and state metadata. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "internal.h"
#include "file-io.h"
#include "jobs.h"
#include "session.h"

/* Send fields (up to NULL) and take the answer: its fields into out (max at
 * most, NUL separated in buf). How many, or -1 with why. */
static int ask_fd(const char *const fields[], int input, char *buf, size_t size, char **out, int max, char *why, size_t wsize)
{
    static char msg[JOBS_MSG_MAX];
    ssize_t len = base_packet_pack(msg, sizeof msg, fields);
    if (len < 0) {
        snprintf(why, wsize, "%s", _("The request is too long."));
        return -1;
    }
    /* Connect, send and receive each have their own five-second budget. */
    struct timeval limit = { .tv_sec = 5 };
    const struct base_deadline connect_by = { CLOCK_MONOTONIC, base_monotonic_ms() + limit.tv_sec * 1000 };
    int s = base_unix_connect(JOBS_CONTROL, SOCK_SEQPACKET, &connect_by);
    if (s < 0 || setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit) < 0 ||
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit) < 0) {
        snprintf(why, wsize, _("The job service (locachy-jobs) does not run: %s."), strerror(errno));
        if (s >= 0) close(s);
        return -1;
    }
    ssize_t got = base_packet_exchange(s, msg, (size_t)len, input, buf, size - 1, NULL, NULL, 0);
    int err = errno;
    close(s);
    if (got <= 0) {
        snprintf(why, wsize, _("The job service (locachy-jobs) did not answer: %s."),
                 got == 0 ? _("refused") : strerror(err));
        return -1;
    }
    int n = base_packet_fields(buf, (size_t)got, out, max);
    if (n > 0 && strcmp(out[0], "ok") != 0) {
        snprintf(why, wsize, "%s", n > 1 ? out[1] : out[0]);
        return strcmp(out[0], "confirm") == 0 ? -2 : -1;
    }
    return n;
}

/* A ROW (jobs.h) into row: 0, or -1 if it is not one. Accepts 8 fields
 * (legacy) or 9 fields (with the server's domain column). */
static int parse_row(char *text, struct jobs_row *row)
{
    char *f[10];
    int n = base_split_tsv(text, f, 10);
    if (n != 8 && n != 9) return -1;
    memset(row, 0, sizeof *row);
    row->id = atoi(f[0]);
    row->status = atoi(f[3]);
    row->position = atoi(f[4]);
    snprintf(row->kind, sizeof row->kind, "%s", f[1]);
    snprintf(row->state, sizeof row->state, "%s", f[2]);
    snprintf(row->from, sizeof row->from, "%s", f[5]);
    snprintf(row->args, sizeof row->args, "%s", f[6]);
    snprintf(row->last, sizeof row->last, "%s", f[7]);
    if (n == 9) snprintf(row->domain, sizeof row->domain, "%s", f[8]);
    return row->id > 0 ? 0 : -1;
}

int jobs_submit_input(const char *kind, const char *const args[], int input, int *id, int *position, char *why, size_t size)
{
    static char buf[4096];
    const char *fields[JOBS_ARGS_MAX + 3] = { "submit", kind };
    char *out[4];
    int n = 2;
    for (; args && args[n - 2] && n < JOBS_ARGS_MAX + 2; n++) {
        fields[n] = args[n - 2];
    }
    fields[n] = NULL;
    int got = ask_fd(fields, input, buf, sizeof buf, out, 4, why, size);
    if (got != 3) {
        if (got >= 0) snprintf(why, size, "%s", _("The job service gave no job."));
        return -1;
    }
    if (id) *id = atoi(out[1]);
    if (position) *position = atoi(out[2]);
    return 0;
}

int jobs_submit(const char *kind, const char *const args[], int *id, int *position, char *why, size_t size)
{
    return jobs_submit_input(kind, args, -1, id, position, why, size);
}

int jobs_list(struct jobs_row *rows, int max, char *why, size_t size)
{
    static char buf[JOBS_MSG_MAX];
    static const char *const fields[] = { "list", NULL };
    char *out[JOBS_ROWS_MAX + 1];
    int got = ask_fd(fields, -1,buf, sizeof buf, out, JOBS_ROWS_MAX + 1, why, size);
    if (got < 1) return -1;
    int n = 0;
    for (int i = 1; i < got && n < max; i++) {
        if (parse_row(out[i], &rows[n]) == 0) n++;
    }
    return n;
}

int jobs_status(int id, struct jobs_row *row, char *why, size_t size)
{
    static char buf[4096];
    char number[16];
    snprintf(number, sizeof number, "%d", id);
    const char *const fields[] = { "status", number, NULL };
    char *out[2];
    int got = ask_fd(fields, -1,buf, sizeof buf, out, 2, why, size);
    if (got != 2 || parse_row(out[1], row) < 0) {
        if (got >= 0) snprintf(why, size, "%s", _("The job service's answer is not a job."));
        return -1;
    }
    return 0;
}

int jobs_log(int id, char *buf, size_t size)
{
    static char reply[JOBS_LOG_TAIL + 64];
    char number[16], why[256];
    snprintf(number, sizeof number, "%d", id);
    const char *const fields[] = { "log", number, NULL };
    char *out[2];
    int got = ask_fd(fields, -1,reply, sizeof reply, out, 2, why, sizeof why);
    snprintf(buf, size, "%s", got == 2 ? out[1] : got == 1 ? "" : why);
    return got >= 1 ? 0 : -1;
}

int jobs_cancel(int id, int confirm, char *why, size_t size)
{
    static char buf[1024];
    char number[16];
    snprintf(number, sizeof number, "%d", id);
    const char *const fields[] = { "cancel", number, confirm ? "confirm" : NULL, NULL };
    char *out[2];
    int got = ask_fd(fields, -1,buf, sizeof buf, out, 2, why, size);
    if (got == -2) return 1;
    if (got < 0) return -1;
    snprintf(why, size, "%s", got == 2 ? out[1] : "");
    return 0;
}

int jobs_ended(const struct jobs_row *row)
{
    return (jobs_state_flags(row->state) & JOBS_STATE_TERMINAL) != 0;
}

void jobs_log_path(int id, char *out, size_t size)
{
    snprintf(out, size, "%s/%d.log", JOBS_DIR, id);
}

static void base_program_name(const char *comm, char *out, size_t size)
{
    size_t len = strlen(comm);
    if (len > 7 && strcmp(comm + len - 7, "-window") == 0) len -= 7;
    if (len >= size) len = size - 1;
    memcpy(out, comm, len);
    out[len] = '\0';
}

/* Active or queued jobs in the same domain are shared across the UIs that
 * touch that domain, whoever asked:
 * - When locachy-jobs supplies the 9th row field (row->domain from kinds[]),
 *   matching uses that server-declared domain ("firmware", "packages", or
 *   "system"): firmware sees "firmware" and "packages"; packages and settings
 *   see non-"firmware" active jobs.
 * - Until locachy-jobs emits the 9th field (empty row->domain), fall back to
 *   the legacy kind-prefix classification so existing tests and running daemons
 *   keep working across upgrades. Dead "tpm"/"security"/"locachy-securi"
 *   caller branches (audit a8ed83 #15) are removed. */
static int shared_active_job(const char *me, const struct jobs_row *r)
{
    if (jobs_ended(r)) return 0;
    int fw, pkg;
    if (r->domain[0]) {
        fw = strcmp(r->domain, "firmware") == 0;
        pkg = strcmp(r->domain, "packages") == 0;
    } else {
        fw = strncmp(r->kind, "fw-", 3) == 0 || strncmp(r->kind, "spi-", 4) == 0 ||
             strcmp(r->kind, "bios-set") == 0;
        pkg = strncmp(r->kind, "pkg-", 4) == 0;
    }
    if (strcmp(me, "firmware") == 0) return fw || pkg;
    if (strcmp(me, "packages") == 0 || strcmp(me, "settings") == 0) return !fw;
    return 0;
}

int jobs_mine(struct jobs_row *rows, int max)
{
    static struct jobs_row all[JOBS_ROWS_MAX];
    char why[256], raw[32] = "", me[32] = "", from[32];
    base_read_line("/proc/self/comm", raw, sizeof raw);
    base_program_name(raw, me, sizeof me);
    int n = jobs_list(all, JOBS_ROWS_MAX, why, sizeof why), k = 0;
    for (int i = 0; i < n && k < max; i++) {
        base_program_name(all[i].from, from, sizeof from);
        if (me[0] && (strcmp(from, me) == 0 || shared_active_job(me, &all[i]))) {
            rows[k++] = all[i];
        }
    }
    return n < 0 ? -1 : k;
}

int jobs_running_cgroups_at(const char *root, int watchfd, int *id)
{
    DIR *d = opendir(root);
    struct dirent *e;
    int n = 0, first = 0, error = 0;
    if (id) *id = 0;
    if (!d) return errno == ENOENT ? 0 : -1;
    for (;;) {
        errno = 0;
        if (!(e = readdir(d))) { if (errno) error = errno; break; }
        if (strncmp(e->d_name, "job-", 4)) continue;
        const char *number = e->d_name + 4;
        if (*number < '0' || *number > '9') continue;
        char *end;
        long k = strtol(number, &end, 10);
        if (errno == ERANGE || *end || k <= 0 || k > INT_MAX) continue;
        int cg = openat(dirfd(d), e->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (cg < 0) {
            if (errno != ENOENT && errno != ENOTDIR) error = errno;
            continue;
        }
        if (watchfd >= 0) {
            char events[64];
            snprintf(events, sizeof events, "/proc/self/fd/%d/cgroup.events", cg);
            if (inotify_add_watch(watchfd, events, IN_MODIFY | IN_DELETE_SELF) < 0 && errno != ENOENT)
                error = errno;
        }
        struct cgroup_events state;
        if (cgroup_events_at(cg, NULL, &state) < 0) {
            /* A removed cgroup is empty; an existing one without readable
             * events does not tell us that the job finished. */
            struct stat st;
            int saved = errno;
            if (saved != ENOENT || fstat(cg, &st) < 0 || st.st_nlink != 0) error = saved;
        } else if (state.populated < 0) {
            error = EIO;
        } else if (state.populated == 1) {
            n++;
            if (!first || k < first) first = (int)k;
        }
        close(cg);
    }
    closedir(d);
    if (id) *id = first;
    if (error) { errno = error; return -1; }
    return n;
}

int jobs_running_cgroups(int watchfd, int *id)
{
    return jobs_running_cgroups_at(JOBS_CGROUP, watchfd, id);
}

int jobs_read_kind_at(const char *dir, int id, char *out, size_t size)
{
    if (!out || !size) { errno = EINVAL; return -1; }
    out[0] = '\0';
    if (id <= 0) { errno = EINVAL; return -1; }
    char path[PATH_MAX], line[64];
    int len = snprintf(path, sizeof path, "%s/%d.state", dir, id);
    if (len < 0 || len >= (int)sizeof path) { errno = ENAMETOOLONG; return -1; }
    int n = base_read_line(path, line, sizeof line);
    if (n < 0) return -1;
    if (n <= 5 || n >= (int)sizeof line - 1 || memcmp(line, "kind=", 5)) { errno = EINVAL; return -1; }
    size_t k = strspn(line + 5, "abcdefghijklmnopqrstuvwxyz0123456789-");
    if (k != (size_t)n - 5) { errno = EINVAL; return -1; }
    if (k >= size) { errno = ENOSPC; return -1; }
    memcpy(out, line + 5, k + 1);
    return 0;
}

int jobs_read_kind(int id, char *out, size_t size)
{
    return jobs_read_kind_at(JOBS_DIR, id, out, size);
}

static const struct jobs_row *select_job(const struct jobs_row *rows, int n, unsigned policy)
{
    const struct jobs_row *best = NULL;
    for (int i = 0; i < n; i++) {
        const struct jobs_row *r = &rows[i];
        if (jobs_ended(r)) continue;
        if (policy & JOBS_WATCH_NEWEST) best = r;
        else if (r->position == 0) return r;
        else if (!best) best = r;
    }
    return best ? best : (policy & JOBS_WATCH_LAST_ENDED) && n > 0 ? &rows[n - 1] : NULL;
}

int jobs_pending(struct jobs_row *running)
{
    static struct jobs_row rows[JOBS_ROWS_MAX];
    char why[256];
    int n = jobs_list(rows, JOBS_ROWS_MAX, why, sizeof why), pending = 0;
    if (n < 0) {
        int id;
        n = jobs_running_cgroups(-1, &id);
        if (running && id) *running = (struct jobs_row){ .id = id, .state = "running" };
        return n;
    }
    for (int i = 0; i < n; i++) pending += !jobs_ended(&rows[i]);
    const struct jobs_row *r = running ? select_job(rows, n, 0) : NULL;
    if (r) *running = *r;
    return pending;
}

static const struct job_state {
    const char *name, *label;
    unsigned flags;
} job_states[] = {
    { "queued", N_("queued"), JOBS_STATE_QUEUED },
    { "running", N_("running"), JOBS_STATE_RUNNING },
    { "stopping", N_("stopping"), JOBS_STATE_STOPPING },
    { "done", N_("done"), JOBS_STATE_TERMINAL | JOBS_STATE_DONE },
    { "failed", N_("failed"), JOBS_STATE_TERMINAL | JOBS_STATE_FAILED },
    { "cancelled", N_("cancelled"), JOBS_STATE_TERMINAL | JOBS_STATE_CANCELLED },
    { "keys", N_("waiting for keys"), JOBS_STATE_TERMINAL | JOBS_STATE_KEYS },
    { "choices", N_("waiting for choices"), JOBS_STATE_TERMINAL | JOBS_STATE_CHOICES },
};

static const struct job_state *job_state_lookup(const char *state)
{
    for (size_t i = 0; state && i < sizeof job_states / sizeof job_states[0]; i++)
        if (!strcmp(job_states[i].name, state)) return &job_states[i];
    return NULL;
}

unsigned jobs_state_flags(const char *state)
{
    const struct job_state *s = job_state_lookup(state);
    return s ? s->flags : 0;
}

const char *jobs_state_label(const char *state)
{
    const struct job_state *s = job_state_lookup(state);
    return s ? _(s->label) : state;
}

int jobs_watch_step(struct jobs_watch *watch, double now, unsigned attach_policy, struct jobs_watch_event *event)
{
    event->kind = JOBS_WATCH_IDLE;
    if (now < watch->next) return 0;
    watch->next = now + watch->interval;
    if (watch->id > 0) {
        char why[256];
        if (jobs_status(watch->id, &event->row, why, sizeof why) < 0) return -1;
        event->kind = jobs_ended(&event->row) ? JOBS_WATCH_END : JOBS_WATCH_ACTIVE;
        if (event->kind == JOBS_WATCH_END) watch->id = 0;
        return 1;
    }
    static struct jobs_row rows[JOBS_ROWS_MAX];
    int n = jobs_mine(rows, JOBS_ROWS_MAX);
    if (n < 0) return -1;
    const struct jobs_row *row = select_job(rows, n, attach_policy);
    if (!row) return 0;
    event->row = *row;
    event->kind = JOBS_WATCH_ATTACH;
    if (!jobs_ended(row)) watch->id = row->id;
    return 1;
}
