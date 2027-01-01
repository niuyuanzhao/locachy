#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extdisplay-update.h"
#include "extdisplay-protocol.h"
#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "jobs.h"
#include "json-helpers.h"
#include "peers.h"
#include "sandbox.h"
#include "tls.h"
#include "update-state.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define UPDATE_RUN "/run/locachy"
#define UPDATE_LOCKED UPDATE_RUN "/locked"
#define UPDATE_UNTRUSTED "/var/lib/locachy/builder/untrusted-keys"
#define UPDATE_BUILD "sudo /usr/local/bin/locachy-build"
#define WATCH_MASK (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR)
#define LOG_MS 500 /* Coalesce output bursts, not job state changes. */
#define OUT_MS 100 /* The same, while a person follows the output. */
#define OUT_PIECE 4096 /* Raw bytes per log frame (worst JSON expansion is 6x, under 32 KiB). */
#define OUT_AHEAD 4    /* Keep queue room for state, pong and reload frames. */
#define OUT_TAIL (256 * 1024) /* Initial tail of an existing log when following starts. */

enum intent { OBSERVE, AUTO_APPLY, AUTO_RELOAD, RELOADING };
struct update_session {
    struct jobs_row active, last;
    struct update_state host;
    struct stat before_apply;
    struct aur_key *keys;
    char (*owners)[200];
    struct aur_prov_list choices;
    struct base_tx_queue tx;
    enum intent intent;
    int notify, watch, jobs_wd, jobs_ok, locked, checked, plan_loaded;
    int pending, updates; /* rows of work in the plan; of them, new versions */
    int pause_id, pause_bad, nkeys, key_cap;
    enum { APPLY_IDLE, APPLY_SCANNING, APPLY_DONE } apply;
    unsigned changes;
    int follow, out, out_id, out_start, out_due; /* the jobs' output, for who follows it: the log read, and its job */
    off_t out_at;
    char error[512], detail[512], names[512]; /* names: the new versions */
    char *published;
};

static int stale_frontend(const char *p)
{
    static const char name[] = "extdisplay";
    for (; p; ) {
        const char *next = strchr(p, ',');
        if ((next ? (size_t)(next - p) : strlen(p)) == sizeof name - 1 && !memcmp(p, name, sizeof name - 1)) return 1;
        p = next ? next + 1 : NULL;
    }
    return 0;
}

static int pause_refresh(struct update_session *s, unsigned flags)
{
    if (s->last.id != s->pause_id) {
        s->pause_id = s->last.id;
        s->pause_bad = s->nkeys = s->choices.count = 0;
        free(s->owners);
        s->owners = NULL;
        char path[sizeof JOBS_DIR + 32];
        jobs_log_path(s->last.id, path, sizeof path);
        FILE *f = fopen(path, "re");
        if (!f) { s->pause_bad = 1; return -1; }
        char *line = NULL;
        size_t cap = 0;
        int at = -1, owners_cap = 0;
        while (getline(&line, &cap, f) >= 0) {
            if (flags & JOBS_STATE_CHOICES) { aur_prov_feed(&s->choices, line); continue; }
            int n = aur_key_feed(&s->keys, &s->nkeys, &s->key_cap, line);
            if (n < 0) { s->pause_bad = 1; break; }
            if (n > 0) {
                if (!base_grow(&s->owners, &owners_cap, (size_t)s->nkeys, sizeof *s->owners)) { s->pause_bad = 1; break; }
                at = s->nkeys - 1;
                s->owners[at][0] = '\0';
            } else if (at >= 0 && strncmp(line, "  ", 2)) at = -1;
            else if (at >= 0) {
                (void)sscanf(line, "  owner: %199[^\r\n]", s->owners[at]);
                (void)sscanf(line, "  check it at: %599[^\r\n]", s->keys[at].origin);
            }
        }
        s->pause_bad |= ferror(f);
        free(line);
        if (fclose(f) < 0) s->pause_bad = 1;
        if (flags & JOBS_STATE_CHOICES) {
            int found = s->choices.count;
            if (!found || aur_prov_finalize(&s->choices, NULL) != found) s->pause_bad = 1;
        } else if (!s->nkeys) s->pause_bad = 1;
    }
    if (s->pause_bad) return -1;
    if (flags & JOBS_STATE_CHOICES) {
        aur_prov_refresh(&s->choices, AUR_PROVIDERS);
        return aur_prov_unresolved(&s->choices);
    }
    aur_keys_refresh_untrusted(s->keys, s->nkeys, UPDATE_UNTRUSTED);
    int n = 0;
    for (int i = 0; i < s->nkeys; i++) n += !s->keys[i].trusted;
    return n;
}

/* The plan's rows of work. Updates are what packages calls so: new versions
 * from the repositories and the AUR, not what is built again after them. */
static int plan_count(struct update_session *s, char *out, int required)
{
    int checked = 0, count = 0;
    s->updates = 0;
    s->names[0] = '\0';
    for (char *cur = out; cur && *cur; ) {
        char *f[6];
        int n = base_tsv_next(&cur, f, 6);
        if (n == 2 && !strcmp(f[0], "checked")) { checked = !!f[1][0]; continue; }
        if (n != 5 || !*f[0] || !*f[1]) return -1;
        count += strcmp(f[1], "state") && strcmp(f[1], "note");
        if (strcmp(f[1], "repo") && strcmp(f[1], "aur")) continue;
        s->updates++;
        base_append(s->names, sizeof s->names, "\n", "%s %s -> %s", f[2], f[3], f[4]);
    }
    return required && !checked ? -1 : count;
}

static void load_plan(struct update_session *s, int required)
{
    const size_t cap = 1024 * 1024;
    char *out = calloc(1, cap), why[256] = "";
    char *const argv[] = { "/usr/local/bin/locachy-pkg", "plan", "--cached", "--machine", NULL };
    const struct base_deadline limit = { CLOCK_MONOTONIC, base_monotonic_ms() + 30000 }; /* Local helper response limit. */
    const struct base_child_spec child = {
        .argv = argv, .deadline = &limit, .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_GROUP | BASE_CHILD_DEFAULT_NULL,
        .sandbox = &(const struct base_child_sandbox){ .flags = BASE_SANDBOX_PDEATHSIG },
        .out = { .buf = out, .cap = cap }, .err = { .buf = why, .cap = sizeof why, .keep = BASE_RUN_TAIL },
    };
    int rc = out ? base_child_run(&child) : -1;
    int n = rc == 0 && strlen(out) < cap - 1 ? plan_count(s, out, required) : -1;
    if (n < 0) snprintf(s->error, sizeof s->error, "%s: %s", _("Cannot read the cached update plan"),
                        rc < 0 ? strerror(errno) : *why ? why : _("Missing, incomplete or invalid plan; check again."));
    else s->pending = n;
    s->checked = required && n >= 0;
    s->plan_loaded = 1;
    free(out);
}

static void snapshot_host(struct update_session *s)
{
    s->before_apply = (struct stat){0};
    (void)stat(UPDATE_STATE_FILE, &s->before_apply);
}

static void submit(struct update_session *s, const char *kind)
{
    int id, position;
    if (!strcmp(kind, "pkg-apply")) snapshot_host(s);
    if (jobs_submit(kind, NULL, &id, &position, s->error, sizeof s->error) < 0) { s->intent = OBSERVE; return; }
    s->error[0] = '\0';
    s->active = (struct jobs_row){ .id = id, .position = position };
    base_copy_z(s->active.kind, sizeof s->active.kind, kind);
    base_copy_z(s->active.state, sizeof s->active.state, position ? "queued" : "running");
    s->apply = APPLY_IDLE;
}

static int tx_frame(struct update_session *s, const char *text, unsigned tag)
{
    return extdisplay_tx_push(&s->tx, text, strlen(text), s->tx.count < 8 ? EXTDISPLAY_CONTROL_MAX : 0, tag);
}

static int reload_request(struct update_session *s)
{
    if (tx_frame(s, EXTDISPLAY_RELOADING_JSON, RELOADING) < 0) return -1;
    s->intent = RELOADING;
    return 0;
}

static void tx_sent(const struct base_tx_node *node, void *arg)
{
    struct update_session *s = arg;
    if (node->tag == RELOADING)
        (void)send(s->notify, EXTDISPLAY_UPDATE_RELOAD, sizeof EXTDISPLAY_UPDATE_RELOAD - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void host_read(struct update_session *s)
{
    s->locked = access(UPDATE_LOCKED, F_OK) == 0 || errno != ENOENT;
    if (base_update_state(UPDATE_STATE_FILE, &s->host) < 0)
        snprintf(s->error, sizeof s->error, "%s: %s", _("Cannot read update state"), strerror(errno));
    struct stat now;
    if (s->apply == APPLY_SCANNING && !s->active.id && stat(UPDATE_STATE_FILE, &now) == 0 &&
        !base_stat_matches(&now, &s->before_apply, BASE_STAT_MTIME)) s->apply = APPLY_DONE;
}

static void jobs_read(struct update_session *s)
{
    struct jobs_row rows[JOBS_ROWS_MAX], active = {0}, last = {0}, tracked = {0};
    char why[512];
    int n = jobs_list(rows, JOBS_ROWS_MAX, why, sizeof why), watched = s->active.id;
    s->jobs_ok = n >= 0;
    if (n < 0) { base_copy_z(s->error, sizeof s->error, why); return; }
    for (int i = 0; i < n; i++) {
        struct jobs_row *r = &rows[i];
        if (strncmp(r->kind, "pkg-", 4) && strcmp(r->kind, "locachy-source")) continue;
        if (jobs_ended(r)) {
            if (r->id > last.id) last = *r;
            if (r->id == watched) tracked = *r;
        } else if (!active.id || (active.id != watched && (r->id == watched || r->position < active.position))) active = *r;
    }
    if (active.id != watched && !strcmp(active.kind, "pkg-apply")) snapshot_host(s);
    s->active = active;
    if (tracked.id && !active.id) last = tracked;
    unsigned flags = jobs_state_flags(last.state);
    if (last.id && last.id != s->last.id && (flags & JOBS_STATE_DONE)) {
        if (!strcmp(last.kind, "pkg-plan")) load_plan(s, 1);
        else if (!strcmp(last.kind, "pkg-apply")) {
            s->pending = s->updates = 0;
            s->plan_loaded = 1;
            s->apply = last.id == watched ? APPLY_SCANNING : APPLY_DONE;
        }
    }
    s->last = last;
    if (!s->plan_loaded && !s->active.id && !(flags & (JOBS_STATE_KEYS | JOBS_STATE_CHOICES))) load_plan(s, 0);
    if (!s->active.id && (flags & (JOBS_STATE_KEYS | JOBS_STATE_CHOICES))) (void)pause_refresh(s, flags);
    if (!tracked.id || s->intent == OBSERVE || s->intent == RELOADING) return;
    unsigned ended = jobs_state_flags(tracked.state);
    if ((ended & JOBS_STATE_DONE) == 0) s->intent = OBSERVE;
    else if (active.id) s->intent = !strcmp(active.kind, "pkg-apply") ? AUTO_RELOAD : AUTO_APPLY;
    else if (!strcmp(tracked.kind, "pkg-apply")) s->intent = AUTO_RELOAD;
    else if (strcmp(tracked.kind, "pkg-plan")) submit(s, "pkg-plan");
    else if (s->checked && s->pending > 0) { s->intent = AUTO_RELOAD; submit(s, "pkg-apply"); }
    else s->intent = OBSERVE;
}

static struct json_object *state_json(struct update_session *s)
{
    const char *phase = "idle", *summary = _("Ready to check for updates"), *detail = "";
    unsigned active = jobs_state_flags(s->active.state), ended = jobs_state_flags(s->last.state);
    int paused = !s->active.id && (ended & (JOBS_STATE_KEYS | JOBS_STATE_CHOICES));
    struct json_object *state = json_object_new_object(), *keys = json_object_new_array(), *choices = json_object_new_array();
    char *command = NULL;
    if (!state || !keys || !choices) goto fail;
    if (s->active.id) {
        if (active & JOBS_STATE_QUEUED) { phase = "queued"; summary = _("Update job queued"); }
        else if (!strcmp(s->active.kind, "pkg-plan")) { phase = "checking"; summary = _("Checking for updates"); }
        else { phase = "applying"; summary = _("Running the update"); }
        detail = s->active.last;
    } else if (paused) {
        phase = ended & JOBS_STATE_KEYS ? "trust_needed" : "choices_needed";
        summary = ended & JOBS_STATE_KEYS ? _("Source signing keys need a local decision") : _("Dependency providers need a local choice");
        detail = s->pause_bad ? _("The job did not report usable details. Check its log on this computer.") : s->last.last;
    } else if ((ended & JOBS_STATE_FAILED) || s->host.step == UPDATE_FAILED || s->host.step == UPDATE_UNREADABLE) {
        phase = "failed"; summary = _("Update did not complete"); detail = *s->host.error ? s->host.error : s->last.last;
    } else if (s->apply == APPLY_SCANNING) { phase = "applying"; summary = _("Waiting for the system to check what can take effect"); }
    else if (s->jobs_ok && !s->active.id && stale_frontend(s->host.stale_programs)) {
        phase = "reconnect_to_apply"; summary = _("Reconnect to use the new Extended Display");
    } else if (s->host.step == UPDATE_WAITING_RESTART || s->host.step == UPDATE_SWAPPING) {
        phase = "restart_needed"; summary = _("Restart required");
    } else if (s->apply == APPLY_DONE || s->host.step == UPDATE_SERVICES || s->host.step == UPDATE_WAITING_INIT) {
        phase = "applied_live"; summary = _("Updates applied");
    } else if (s->pending) {
        summary = s->updates ? _("Updates available") : _("Programs to build again");
        detail = s->names;
    }
    else if (s->checked) summary = _("Up to date");
    if (*s->error) { phase = "failed"; summary = _("Update request failed"); detail = s->error; }
    if (*s->detail) detail = s->detail;
    if (paused && !s->pause_bad && (ended & JOBS_STATE_KEYS)) {
        if (aur_key_command(s->keys, s->nkeys, UPDATE_BUILD, 1, &command) < 0) goto fail;
        for (int i = 0; i < s->nkeys; i++) {
            const struct aur_key *k = &s->keys[i];
            if (k->trusted) continue;
            struct json_object *v = json_object_new_object();
            if (!v) goto fail;
            json_object_array_add(keys, v);
            json_object_object_add(v, "package", json_object_new_string(k->name));
            json_object_object_add(v, "fingerprint", json_object_new_string(k->fpr));
            json_object_object_add(v, "origin", json_object_new_string(k->origin));
            json_object_object_add(v, "owner", json_object_new_string(s->owners ? s->owners[i] : ""));
        }
    }
    if (paused && !s->pause_bad && (ended & JOBS_STATE_CHOICES))
        for (int i = 0; i < s->choices.count; i++) {
            const struct aur_prov_need *need = &s->choices.items[i];
            if (*need->chosen) continue;
            struct json_object *v = json_object_new_object(), *opts = json_object_new_array();
            if (!v || !opts) { json_object_put(v); json_object_put(opts); goto fail; }
            char cmd[160];
            snprintf(cmd, sizeof cmd, UPDATE_BUILD " --set-provider %s PACKAGE", need->cap);
            json_object_array_add(choices, v);
            json_object_object_add(v, "capability", json_object_new_string(need->cap));
            json_object_object_add(v, "spec", json_object_new_string(need->spec));
            json_object_object_add(v, "command", json_object_new_string(cmd));
            json_object_object_add(v, "options", opts);
            for (int k = 0; k < need->nopts; k++) json_object_array_add(opts, json_object_new_string(need->opts[k].name));
        }
    const struct { const char *name, *text; } fields[] = {
        { "type", "state" }, { "phase", phase }, { "summary", summary }, { "detail", detail },
        { "stalePrograms", s->host.stale_programs }, { "restartWhy", s->host.restart_why },
        { "kernel", s->host.kernel }, { "method", s->host.method },
        { "methodReason", s->host.method_reason }, { "blockers", s->host.blockers }, { "trustCommand", command ? command : "" },
    };
    for (size_t i = 0; i < sizeof fields / sizeof *fields; i++)
        json_object_object_add(state, fields[i].name, json_object_new_string(fields[i].text));
    free(command);
    json_object_object_add(state, "trustKeys", keys);
    json_object_object_add(state, "choices", choices);
    json_object_object_add(state, "pendingCount", json_object_new_int(s->updates));
    json_object_object_add(state, "locked", json_object_new_boolean(s->locked));
    json_object_object_add(state, "canReload", json_object_new_boolean(s->jobs_ok && !s->active.id));
    json_object_object_add(state, "canLog", json_object_new_boolean(1));
    json_object_object_add(state, "canCancel", json_object_new_boolean(s->jobs_ok && (active & (JOBS_STATE_RUNNING | JOBS_STATE_QUEUED))));
    return state;
fail:
    free(command);
    json_object_put(keys);
    json_object_put(choices);
    json_object_put(state);
    return NULL;
}

static int push_state(struct update_session *s, int force)
{
    if (s->intent == RELOADING) return 0;
    struct json_object *state = state_json(s);
    if (!state) return -1;
    const char *text = json_object_to_json_string_ext(state, JSON_C_TO_STRING_PLAIN);
    int rc = 0;
    if (force || !s->published || strcmp(s->published, text)) {
        free(s->published);
        s->published = strdup(text);
        rc = s->published ? tx_frame(s, text, 0) : -1;
    }
    json_object_put(state);
    return rc;
}

/* The log of job id, from its start; the first one followed only from a whole
 * line in its last OUT_TAIL bytes. A queued job has none yet. */
static void out_open(struct update_session *s, int id)
{
    char path[sizeof JOBS_DIR + 32], piece[OUT_PIECE];
    struct stat st;
    base_close(s->out);
    jobs_log_path(id, path, sizeof path);
    s->out = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    s->out_id = id;
    s->out_at = 0;
    if (!s->out_start || s->out < 0 || fstat(s->out, &st) < 0 || st.st_size <= OUT_TAIL) return;
    s->out_at = st.st_size - OUT_TAIL;
    ssize_t n = pread(s->out, piece, sizeof piece, s->out_at);
    const char *line = n > 0 ? memchr(piece, '\n', (size_t)n) : NULL;
    if (line) s->out_at += line + 1 - piece;
}

/* What the jobs print, as they print it: each log to its end, then the next
 * job's. out_due stays set while there is more than the queue takes now. */
static int out_push(struct update_session *s)
{
    while (s->follow && s->out_due && s->tx.count < OUT_AHEAD && s->intent != RELOADING) {
        const int id = s->active.id ? s->active.id : s->last.id;
        unsigned char raw[OUT_PIECE];
        char text[3 * OUT_PIECE]; /* a byte that is no UTF-8 is sent as U+FFFD */
        if (id && s->out < 0) out_open(s, id);
        ssize_t n = s->out >= 0 ? pread(s->out, raw, sizeof raw, s->out_at) : 0;
        const unsigned char *p = raw, *end = raw + (n > 0 ? n : 0);
        size_t used = 0;
        while (p < end) {
            if (*p >= 0xC2 && *p <= 0xF4 && end - p < (*p >= 0xF0 ? 4 : *p >= 0xE0 ? 3 : 2)) break; /* its rest comes later */
            uint32_t c = base_utf8_next(&p, end, BASE_UTF8_STRICT);
            if (c) used += (size_t)base_utf8_encode(c, text + used);
        }
        s->out_at += p - raw;
        if (!used && !s->out_start) {
            if (s->out < 0 || s->out_id == id) s->out_due = 0;
            else out_open(s, id);
            continue;
        }
        struct json_object *o = json_object_new_object();
        if (!o) return -1;
        json_object_object_add(o, "type", json_object_new_string("log"));
        json_object_object_add(o, "job", json_object_new_int(s->out_id));
        json_object_object_add(o, "start", json_object_new_boolean(s->out_start));
        json_object_object_add(o, "text", json_object_new_string_len(text, (int)used));
        int rc = tx_frame(s, json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE), 0);
        json_object_put(o);
        if (rc < 0) return -1;
        s->out_start = 0;
    }
    return 0;
}

enum command { STATUS, CHECK, UPDATE, CANCEL, RELOAD, PING, LOG };
static int command(struct update_session *s, const char *text, size_t len)
{
    static const char *const verbs[] = { "status", "check", "update", "cancel", "reload", "ping", "log" };
    struct json_object *obj = jobj_parse_strict(text, len, 6, 1);
    int cmd = base_text_index(verbs, 0, sizeof verbs / sizeof *verbs, jobj_str_strict(obj, "type"));
    if (cmd < 0) { json_object_put(obj); return -1; }
    if (cmd == PING) {
        int64_t stamp;
        char pong[80] = "{\"type\":\"pong\"}";
        if (json_object_object_get_ex(obj, "t", NULL)) {
            if (jobj_int_range(obj, "t", 0, INT64_MAX, &stamp) < 0) { json_object_put(obj); return -1; }
            snprintf(pong, sizeof pong, "{\"type\":\"pong\",\"t\":%lld}", (long long)stamp);
        }
        json_object_put(obj);
        return tx_frame(s, pong, 0);
    }
    if (cmd == LOG) {
        struct json_object *follow = jobj_get(obj, "follow");
        int ok = json_object_is_type(follow, json_type_boolean);
        base_close(s->out);
        s->out = -1;
        s->out_id = 0;
        s->follow = s->out_start = s->out_due = ok && json_object_get_boolean(follow);
        json_object_put(obj);
        return ok ? 0 : -1;
    }
    json_object_put(obj);
    if (s->intent == RELOADING) return 0;
    if (cmd == CANCEL) s->intent = OBSERVE;
    s->error[0] = s->detail[0] = '\0';
    jobs_read(s);
    host_read(s);
    if (!s->jobs_ok) return push_state(s, 1);
    unsigned flags = jobs_state_flags(s->last.state);
    switch (cmd) {
    case CHECK:
        if (!s->active.id) { s->intent = OBSERVE; submit(s, "pkg-plan"); }
        break;
    case UPDATE:
        s->intent = s->active.id && !strcmp(s->active.kind, "pkg-apply") ? AUTO_RELOAD : AUTO_APPLY;
        if (s->active.id) break;
        if (flags & (JOBS_STATE_KEYS | JOBS_STATE_CHOICES)) {
            if (pause_refresh(s, flags) == 0) { s->intent = AUTO_RELOAD; submit(s, "pkg-apply"); }
            else s->intent = OBSERVE;
        } else submit(s, "pkg-plan");
        break;
    case CANCEL:
        if (s->active.id) {
            if (jobs_cancel(s->active.id, 1, s->error, sizeof s->error) == 0) { s->error[0] = '\0'; jobs_read(s); }
        }
        break;
    case RELOAD:
        if (s->jobs_ok && !s->active.id) return reload_request(s);
        base_copy_z(s->detail, sizeof s->detail, _("Extended Display cannot reload while an update job is running."));
        break;
    case STATUS: case PING: case LOG: break;
    }
    return push_state(s, 1);
}

enum { UPD_WATCH_LOST = 1, UPD_WATCH_JOBS = 2, UPD_WATCH_HOST = 4, UPD_WATCH_LOG = 8 };
static void update_event(const struct inotify_event *e, void *arg)
{
    struct update_session *s = arg;
    if (base_inotify_watch_lost(e, NULL, NULL)) s->changes |= UPD_WATCH_LOST;
    if (!e->len) return;
    if (e->wd == s->jobs_wd) {
        const char *suffix = strrchr(e->name, '.');
        if (suffix && !strcmp(suffix, ".log")) {
            char live[32];
            snprintf(live, sizeof live, "%d.log", s->active.id);
            if (!strcmp(live, e->name)) s->changes |= UPD_WATCH_LOG;
        } else if ((suffix && !strcmp(suffix, ".state")) || !strcmp(e->name, "control")) s->changes |= UPD_WATCH_JOBS;
    } else if (!strcmp(e->name, "jobs")) s->changes |= UPD_WATCH_LOST;
    else if (!strcmp(e->name, "update-state") || !strcmp(e->name, "locked")) s->changes |= UPD_WATCH_HOST;
}

static int watch_open(struct update_session *s)
{
    base_close(s->watch);
    s->watch = base_inotify_open(&(const struct base_watch_spec){ UPDATE_RUN, WATCH_MASK }, 1, NULL);
    if (s->watch < 0) return -1;
    s->jobs_wd = inotify_add_watch(s->watch, JOBS_DIR, WATCH_MASK | IN_MODIFY);
    return s->jobs_wd >= 0 || errno == ENOENT ? 0 : -1;
}

static int update_loop(int stream, int notify)
{
    struct update_session *s = calloc(1, sizeof *s);
    if (!s) return 1;
    s->notify = notify;
    s->watch = s->out = -1;
    struct base_tls_io io = { .fd = stream };
    struct base_be_framer frame = {0};
    unsigned char in[sizeof(uint32_t) + EXTDISPLAY_CONTROL_MAX];
    int64_t log_due = 0, last_log = 0;
    int result = watch_open(s) < 0;
    if (!result) { jobs_read(s); host_read(s); }
    else snprintf(s->error, sizeof s->error, "%s: %s", _("Cannot watch update state"), strerror(errno));
    if (push_state(s, 1) < 0) result = 1;
    if (result) (void)base_tx_drain(&s->tx, &io, NULL, NULL);
    int dirty = 0;
    while (!result) {
        if (out_push(s) < 0) break;
        enum { STREAM, NOTIFY, WATCH };
        struct pollfd p[] = {
            [STREAM] = { stream, base_tls_io_poll(&io, s->intent != RELOADING && s->tx.count < 8, !!s->tx.head, NULL), 0 },
            [NOTIFY] = { notify, POLLIN, 0 }, [WATCH] = { s->watch, POLLIN, 0 },
        };
        const struct base_deadline deadline = { CLOCK_MONOTONIC, log_due };
        if (poll(p, sizeof p / sizeof *p, base_deadline_left_ms(log_due ? &deadline : NULL)) < 0) {
            if (errno == EINTR) continue;
            result = 1;
            break;
        }
        if (p[NOTIFY].revents || (p[STREAM].revents & (POLLHUP | POLLERR | POLLNVAL))) break;
        if (p[WATCH].revents) {
            s->changes = 0;
            if (base_inotify_drain(s->watch, 1, update_event, s) < 0) s->changes |= UPD_WATCH_LOST;
            if ((s->changes & UPD_WATCH_LOST) && watch_open(s) < 0) {
                snprintf(s->error, sizeof s->error, "%s: %s", _("Cannot watch update state"), strerror(errno));
                (void)push_state(s, 1);
                (void)base_tx_drain(&s->tx, &io, NULL, NULL);
                break;
            }
            if (s->changes & (UPD_WATCH_LOST | UPD_WATCH_JOBS)) { jobs_read(s); s->out_due = 1; }
            if (s->changes & (UPD_WATCH_LOST | UPD_WATCH_JOBS | UPD_WATCH_HOST)) { host_read(s); dirty = 1; }
            if ((s->changes & UPD_WATCH_LOG) && !log_due) log_due = last_log + (s->follow ? OUT_MS : LOG_MS);
        }
        int64_t now = base_monotonic_ms();
        if (log_due && now >= log_due) {
            jobs_read(s); /* the running job's last line */
            s->out_due = 1;
            last_log = now;
            log_due = 0;
            dirty = 1;
        }
        if (s->tx.head && base_tx_drain(&s->tx, &io, tx_sent, s) < 0) break;
        if (s->tx.count < 8 && s->intent == AUTO_RELOAD && s->apply == APPLY_DONE &&
            s->jobs_ok && !s->active.id && stale_frontend(s->host.stale_programs)) {
            if (reload_request(s) < 0) break;
        } else if (dirty && s->tx.count < 8) {
            if (push_state(s, 0) < 0) break;
            dirty = 0;
        }
        if (s->intent != RELOADING && (p[STREAM].revents & POLLIN) && s->tx.count < 8) {
            ssize_t n = base_tls_io_rw(&io, in + frame.used, base_be_frame_want(&frame), 0);
            if (n < 0) break;
            int done = base_be_frame_take(&frame, in, (size_t)n, 1, EXTDISPLAY_CONTROL_MAX);
            if (done < 0) break;
            if (done) {
                if (command(s, (const char *)in + sizeof(uint32_t), frame.size - sizeof(uint32_t)) < 0) break;
                frame = (struct base_be_framer){0};
            }
        }
    }
    base_close(s->out);
    base_close(s->watch);
    free(s->keys);
    free(s->owners);
    free(s->published);
    base_tx_clear(&s->tx);
    free(s);
    return result;
}

pid_t extdisplay_update_spawn(int stream, int *notify)
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) < 0) {
        int error = errno;
        close(stream);
        errno = error;
        return -1;
    }
    pid_t owner = getpid(), pid = fork();
    if (!pid) {
        const struct base_child_sandbox sandbox = { .flags = BASE_SANDBOX_PDEATHSIG };
        const struct base_fd_map map[] = { { stream, 3 }, { pair[1], 4 } };
        if (base_child_apply_sandbox(&sandbox, owner) < 0 || base_child_prepare_fds(map, 2, 0) < 0 ||
            fcntl(3, F_SETFD, FD_CLOEXEC) < 0 || fcntl(4, F_SETFD, FD_CLOEXEC) < 0) _exit(1);
        signal(SIGHUP, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGURG, SIG_DFL);
        _exit(update_loop(3, 4));
    }
    int error = errno;
    close(stream);
    close(pair[1]);
    if (pid > 0) *notify = pair[0];
    else { close(pair[0]); errno = error; }
    return pid;
}
