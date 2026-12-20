/*
 * home: container and host launcher, system jobs viewer (J), and logs viewer (L).
 * Runs on base/ui-app.h (layout, header, custom grid/jobs/logs body, ui_pane
 * with textsel_put, footer buttons, event/poll loop) with multi-output native
 * geometry on extended displays. While an update is taking effect, a second
 * header line names its pending step and what it waits for (update-state.h).
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <unistd.h>

#include "base.h"
#include "file-io.h"
#include "files.h"
#include "jobs.h"
#include "own-tor.h"
#include "program-sections.h"
#include "textsel.h"
#include "tty-backend.h"
#include "ui-app.h"
#include "update-state.h"

#ifndef HOME_APP_RUN
#define HOME_APP_RUN "/run/locachy/apps"
#endif
#ifndef HOME_UPDATE_STATE
#define HOME_UPDATE_STATE UPDATE_STATE_FILE
#endif
#ifndef HOME_CONT_CONF
#define HOME_CONT_CONF CONTAINERS_CONF
#endif
#ifndef HOME_GAMING_LOG
#define HOME_GAMING_LOG "/run/locachy/gaming.log"
#endif

#define FG          theme_rgb(THEME_FG, 0xD0D0D0)
#define BG          theme_rgb(THEME_BG, 0x101820)
#define ACCENT      theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT   theme_rgb(THEME_ON_ACCENT, 0x101820)
#define ERROR       theme_rgb(THEME_ERROR, 0xFF9090)
#define WARN        theme_rgb(THEME_WARNING, 0xE0C060)

#define MAX_ENTRIES      98
#define REFRESH_MS       500
#define REFRESH_IDLE_MS  5000
#define MIB              1048576ULL
#define HOME_LOG_LINES   2048
#define HOME_LOG_BYTES   32767
#define HOME_OUTPUTS     32
#define FOOTER_ROWS      2                       /* ui_app's notice line and footer line */
#define HIT_ROW          UI_APP_HIT_USER         /* + list position */
#define HIT_JOB          (UI_APP_HIT_USER + 4096) /* + system job index */
#define HIT_LOG          (UI_APP_HIT_USER + 8192) /* log pane area */
#define HIT_MSG          (UI_APP_HIT_USER + 8193) /* selectable footer status/error */

static const char *const section_titles[SECTIONS] = {
    N_("Containers"), N_("Programs"), N_("System and hardware")
};
#define DESKTOP_NAME "graphical-session"
static const char *const desktop_label = N_("Graphical Session");
enum builtin_entry { BUILTIN_NONE, BUILTIN_DESKTOP, BUILTIN_FILES };
enum confirmation { CONF_NONE, CONF_STOP, CONF_PROGRAM, CONF_REBOOT, CONF_POWEROFF, CONF_JOB, CONF_OWN_TOR };
enum confirmation_input { RESET_CONFIRMATION = -1 };
enum home_page { HOME_GRID, HOME_LOGS, HOME_JOBS };
enum app_operation { APP_START, APP_OPEN, APP_STOP, APP_FREEZE };

static const struct confirmation_meta {
    const char *prompt, *cancel, *yes_label, *no_label;
    int owns_names, allow_enter;
} conf_meta[] = {
    [CONF_STOP] = { .cancel = N_("Stop cancelled."), .owns_names = 1 },
    [CONF_PROGRAM] = { .prompt = N_("Y/N: Close host program %s?"), .cancel = N_("Stop cancelled.") },
    [CONF_REBOOT] = { .prompt = N_("Y/N: Reboot the host?"), .cancel = N_("Reboot cancelled.") },
    [CONF_POWEROFF] = { .prompt = N_("Y/N: Power off the host?"), .cancel = N_("Power off cancelled.") },
    [CONF_JOB] = { .prompt = N_("Y/N: Remove system job %d from the queue? It has not started."),
                   .cancel = N_("The system job was left as it is.") },
    [CONF_OWN_TOR] = { .cancel = N_("Start cancelled."), .yes_label = N_("Y / Enter: start with own Tor"),
                       .no_label = N_("N / Esc: cancel"), .owns_names = 1, .allow_enter = 1 },
};

struct entry {
    char name[OPEN_NAME], spec[256], *argv[16], key[256];
    enum builtin_entry builtin;
    enum section section;
};
struct app {
    char *name, *state, *error;
    unsigned long long ram, swap;
    int marked, has_error;
};

static struct entry entries[MAX_ENTRIES];
static int nentries, selected, scroll, sticky_col, sticky_cols, sticky_pos = -1;
static struct app *apps;
static char *app_data;
static int napps, first_failure = -1;
static char tasks[2048];
static char last[512];
static char opening[64], action_error[512], list_error[160], notice_buf[1536];
static char update_line[1024]; /* the update's pending step, "" when none (update-state.h) */
static int update_failed;
static int64_t refresh_at; /* Zero forces the next refresh to invalidate the cached view. */
static uint64_t last_refresh_hash;
static struct {
    enum confirmation kind;
    union {
        struct { char (*names)[OPEN_NAME]; int count, tor_count; enum app_operation op; } apps;
        struct { int id, running; } job;
        int program;
    } payload;
} question;
#define confirming        question.kind
#define stop_names        question.payload.apps.names
#define nstop             question.payload.apps.count
#define own_tor_count     question.payload.apps.tor_count
#define stop_program      question.payload.program
#define job_asked         question.payload.job.id
#define job_asked_running question.payload.job.running

static struct jobs_row jobs[JOBS_ROWS_MAX];
static enum home_page page;
static int njobs, job_selected, cached_job_id = -1;
static struct ui_log cached_job_tail;

static int log_system, log_from, log_all_selected, log_cached_system = -1;
static char log_name[OPEN_NAME], log_cached_name[OPEN_NAME], log_path[384];
static struct ui_log app_log;

static int home_output, output_scroll[HOME_OUTPUTS];
static struct ui_app home_app;

static const struct ui_help_line home_help[] = {
    { "Arrows, Home, End", N_("Move the selection") },
    { "Enter", N_("Open the selected container or program") },
    { "Space", N_("Mark a container") },
    { "R, F, K", N_("Start, freeze, stop") },
    { "J", N_("The system jobs (K stops the selected one)") },
    { "L", N_("The logs (Tab: the system's or the program's)") },
    { "Ctrl+C", N_("Copy the selected text") },
    { "Ctrl+A, Ctrl+C", N_("The logs: select all of the log, then copy it") },
    { "Esc", N_("Back from the logs or the jobs") },
    { NULL, NULL },
};

static void program(const char *name, const char *value, void *arg)
{
    enum section section = *(const enum section *)arg;
    if (!strcmp(name, DESKTOP_NAME) || program_section(name) != section || nentries == MAX_ENTRIES) return;
    struct entry *e = &entries[nentries];
    memset(e, 0, sizeof *e);
    base_copy_z(e->name, sizeof e->name, name);
    e->section = section;
    base_copy_z(e->spec, sizeof e->spec, value);
    int argc = 0;
    size_t len = 0;
    for (char *w = strtok(e->spec, " \t"); w && argc < 15; w = strtok(NULL, " \t")) {
        e->argv[argc++] = w;
        len += (size_t)snprintf(e->key + len, sizeof e->key - len, argc > 1 ? " %s" : "%s", w);
    }
    e->argv[argc] = NULL;
    if (argc > 0) nentries++;
}

static void load(void)
{
    int host = selected - napps;
    int tail = host == nentries ? 0 : host == nentries + 1 ? 1 : -1;
    char name[sizeof entries[0].name] = "";
    if (host >= 0 && host < nentries) base_copy_z(name, sizeof name, entries[host].name);
    memset(entries, 0, 2 * sizeof entries[0]);
    base_copy_z(entries[0].name, sizeof entries[0].name, DESKTOP_NAME);
    entries[0].builtin = BUILTIN_DESKTOP; entries[0].section = SECTION_PROGRAMS;
    base_copy_z(entries[1].name, sizeof entries[1].name, "files");
    entries[1].builtin = BUILTIN_FILES; entries[1].section = SECTION_PROGRAMS;
    nentries = 2;
    for (enum section s = SECTION_PROGRAMS; s < SECTIONS; s++) base_programs_each(program, &s);
    if (host < 0) return;
    selected = napps + (tail >= 0 ? nentries + tail : 0);
    for (int i = 0; name[0] && i < nentries; i++)
        if (strcmp(entries[i].name, name) == 0) { selected = napps + i; break; }
}

static void refresh_log(void)
{
    if (!log_system) {
        snprintf(log_path, sizeof log_path, "%s/%s.log", HOME_APP_RUN, log_name);
        if (!strcmp(log_name, "gaming") && access(log_path, R_OK) < 0 && access(HOME_GAMING_LOG, R_OK) == 0)
            base_copy_z(log_path, sizeof log_path, HOME_GAMING_LOG);
    }
    if (!app_log.lines && ui_log_init(&app_log, &(struct ui_log_spec){
            .tail_bytes = HOME_LOG_BYTES, .max_lines = HOME_LOG_LINES, .flags = UI_LOG_CR_REPLACE | UI_LOG_SANITIZE,
        }, NULL) < 0) return;
    if (log_system) {
        ui_log_reset(&app_log);
        int cap = klogctl(10, NULL, 0);
        if (cap > 0) {
            char *raw = malloc((size_t)cap + 1);
            int got = raw ? klogctl(3, raw, cap) : -1;
            if (raw && got > 0) {
                char *line = raw + (got > HOME_LOG_BYTES ? got - HOME_LOG_BYTES : 0), *end = raw + got;
                if (line > raw && line[-1] != '\n') {
                    char *nl = memchr(line, '\n', (size_t)(end - line));
                    line = nl ? nl + 1 : end;
                }
                *end = '\0';
                while (line < end) {
                    char *next = memchr(line, '\n', (size_t)(end - line)), *prefix = line;
                    long pri = *line == '<' ? strtol(line + 1, &prefix, 10) : -1;
                    if (pri >= 8 && *prefix == '>' && prefix < (next ? next : end))
                        ui_log_feed(&app_log, prefix + 1, (size_t)((next ? next + 1 : end) - prefix - 1));
                    line = next ? next + 1 : end;
                }
            }
            free(raw);
        }
    } else {
        if (log_cached_system != log_system || strcmp(log_cached_name, log_name)) ui_log_reset(&app_log);
        int fd = base_valid_app_name(log_name, 1) ? open(log_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
        if (fd < 0 || (ui_log_tail_fd(&app_log, fd) < 0 && errno != EAGAIN)) ui_log_reset(&app_log);
        if (fd >= 0) close(fd);
    }
    log_cached_system = log_system;
    base_copy_z(log_cached_name, sizeof log_cached_name, log_name);
}

static int refresh(void)
{
    char why[256];
    size_t size = 8192;
    char *data = NULL;
    const char *list_failure = N_("Cannot refresh containers: out of memory.");
    for (;;) {
        char *p = realloc(data, size);
        if (!p) goto apps_failed;
        data = p; data[0] = data[size - 1] = '\0';
        base_apps(data, size);
        data[size - 1] = '\0';
        if (strlen(data) < size - 1) break;
        if (size > SIZE_MAX / 2) { list_failure = N_("Cannot refresh containers: list too large."); goto apps_failed; }
        size *= 2;
    }
    size_t capacity = 1;
    for (char *p = data; *p; p++) capacity += *p == '\n';
    if (capacity > (size_t)(INT_MAX - MAX_ENTRIES - 2) || capacity > SIZE_MAX / sizeof(struct app)) {
        list_failure = N_("Cannot refresh containers: too many rows.");
        goto apps_failed;
    }
    struct app *next = calloc(capacity, sizeof *next);
    if (!next) goto apps_failed;

    int count = 0, invalid = 0, focus = -1, failed = -1, host = selected - napps;
    const char *focus_name = selected >= 0 && host < 0 ? apps[selected].name : NULL;
    char *cursor = data, *f[5];
    for (int fields; (fields = base_tsv_next(&cursor, f, 5)) > 0;) {
        struct app a = { 0 };
        int ok = fields == 5 && base_valid_app_name(f[0], 1) && base_app_state_valid(f[1]);
        unsigned long long *usage[] = { &a.ram, &a.swap };
        for (int k = 0; ok && k < 2; k++) {
            const char *s = f[2 + k];
            char *end;
            errno = 0;
            *usage[k] = strtoull(s, &end, 10);
            ok = *s && !s[strspn(s, "0123456789")] && !*end && !errno;
        }
        for (int i = 0; ok && i < count; i++) if (!strcmp(next[i].name, f[0])) ok = 0;
        if (ok) {
            a.name = f[0]; a.state = f[1]; a.error = f[4];
            for (char *p = a.error; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p == 127) *p = ' ';
            a.has_error = a.error[0] || !strcmp(a.state, "failed");
            if (a.has_error && failed < 0) failed = count;
            for (int i = 0; i < napps; i++) if (!strcmp(apps[i].name, a.name)) { a.marked = apps[i].marked; break; }
            if (focus_name && !strcmp(focus_name, a.name)) focus = count;
            next[count++] = a;
        } else invalid++;
    }
    selected = host >= 0 ? count + host : focus >= 0 ? focus : count;
    free(apps); free(app_data);
    apps = next; app_data = data; napps = count; first_failure = failed;
    for (int i = 0; opening[0] && i < napps; i++) {
        if (strcmp(apps[i].name, opening) != 0) continue;
        if (strcmp(apps[i].state, "failed") == 0) snprintf(last, sizeof last, _("open %s: error"), opening);
        if (strcmp(apps[i].state, "starting") != 0 && strcmp(apps[i].state, "opening") != 0) opening[0] = '\0';
    }
    list_error[0] = '\0';
    if (invalid) snprintf(list_error, sizeof list_error, P_("Ignored %d invalid container record.", "Ignored %d invalid container records.", invalid), invalid);
    goto after_apps;

apps_failed:
    free(data);
    base_copy_z(list_error, sizeof list_error, _(list_failure));
after_apps:
    base_tasks(tasks, sizeof tasks);
    njobs = jobs_list(jobs, JOBS_ROWS_MAX, why, sizeof why);
    if (njobs < 0) njobs = 0;
    if (job_selected >= njobs) job_selected = njobs > 0 ? njobs - 1 : 0;
    cached_job_id = -1; /* Reload the selected job's output on the next draw. */
    if (page == HOME_LOGS) refresh_log();
    struct update_state upd;
    (void)base_update_state(HOME_UPDATE_STATE, &upd);
    base_update_line(&upd, update_line, sizeof update_line);
    update_failed = upd.step == UPDATE_FAILED || upd.step == UPDATE_UNREADABLE;

    uint64_t h = 14695981039346656037ULL;
    h = base_fnv1a(h, &napps, sizeof napps);
    for (int i = 0; i < napps; i++) {
        h = base_fnv1a(h, apps[i].name, strlen(apps[i].name) + 1);
        h = base_fnv1a(h, apps[i].state, strlen(apps[i].state) + 1);
        h = base_fnv1a(h, apps[i].error, strlen(apps[i].error) + 1);
        h = base_fnv1a(h, &apps[i].ram, sizeof apps[i].ram);
        h = base_fnv1a(h, &apps[i].swap, sizeof apps[i].swap);
    }
    h = base_fnv1a(h, tasks, strlen(tasks) + 1);
    h = base_fnv1a(h, &njobs, sizeof njobs);
    for (int i = 0; i < njobs; i++) {
        h = base_fnv1a(h, &jobs[i].id, sizeof jobs[i].id);
        h = base_fnv1a(h, &jobs[i].status, sizeof jobs[i].status);
        h = base_fnv1a(h, jobs[i].state, strlen(jobs[i].state) + 1);
        h = base_fnv1a(h, jobs[i].kind, strlen(jobs[i].kind) + 1);
        h = base_fnv1a(h, jobs[i].last, strlen(jobs[i].last) + 1);
    }
    h = base_fnv1a(h, last, strlen(last) + 1);
    h = base_fnv1a(h, list_error, strlen(list_error) + 1);
    h = base_fnv1a(h, update_line, strlen(update_line) + 1);
    int changed = !refresh_at || h != last_refresh_hash || page != HOME_GRID;
    last_refresh_hash = h;
    if (changed) panel_containers_invalidate();
    int busy = opening[0] || page != HOME_GRID;
    for (int i = 0; !busy && i < napps; i++) {
        const char *st = apps[i].state;
        busy = !strcmp(st, "starting") || !strcmp(st, "opening") || !strcmp(st, "stopping") || !strcmp(st, "freezing");
    }
    for (int i = 0; !busy && i < njobs; i++) busy = !jobs_ended(&jobs[i]);
    refresh_at = base_monotonic_ms() + (busy ? REFRESH_MS : REFRESH_IDLE_MS);
    return changed;
}

static int marked_count(void)
{
    int n = 0;
    for (int i = 0; i < napps; i++) n += apps[i].marked != 0;
    return n;
}

static struct ui_kv_row home_pane_line(int index, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size;
    return (struct ui_kv_row){ .value = ui_log_line(arg, (size_t)index, NULL), .indent = 1, .right_pad = 1 };
}

/* App logs remember the distance from the bottom; job output follows it. */
static int home_log_tail(const struct ui_log *log, struct ui_pane *pane)
{
    pane->nlines = log->count + !!log->used;
    int tail = base_clamp(pane->nlines - pane->area.rows, 0, pane->nlines);
    if (pane->hit == HIT_LOG) log_from = base_clamp(log_from, 0, tail);
    pane->top = tail - (pane->hit == HIT_LOG ? log_from : 0);
    return tail;
}

/* Grid geometry across three titled sections. */
static int grid_columns(void) { return base_clamp((screen_cols() - 2) / 26, 1, 5); }

struct grid { int columns, start[SECTIONS], count[SECTIONS], title[SECTIONS], first_row[SECTIONS], rows, lines; };

static struct grid grid_layout(void)
{
    struct grid g = { .columns = grid_columns() };
    int progs = 0;
    while (progs < nentries && entries[progs].section == SECTION_PROGRAMS) progs++;
    g.count[SECTION_CONTAINERS] = napps;
    g.count[SECTION_PROGRAMS] = progs;
    g.count[SECTION_SYSTEM] = nentries - progs + 2;
    int line = 0;
    for (int s = 0; s < SECTIONS; s++) {
        int rows = (g.count[s] + g.columns - 1) / g.columns;
        g.start[s] = s > 0 ? g.start[s - 1] + g.count[s - 1] : 0;
        g.first_row[s] = g.rows;
        g.title[s] = rows > 0 ? line : -1;
        line += rows > 0 ? 1 + 3 * rows : 0;
        g.rows += rows;
    }
    g.lines = line > 0 ? line - 1 : 0;
    return g;
}

static int grid_place(const struct grid *g, int pos, int *row, int *column, int *line)
{
    pos = base_clamp(pos, 0, g->start[SECTIONS - 1] + g->count[SECTIONS - 1] - 1);
    int s = SECTIONS - 1;
    while (s > 0 && (pos < g->start[s] || g->count[s] == 0)) s--;
    int k = pos - g->start[s];
    *row = g->first_row[s] + k / g->columns;
    *column = k % g->columns;
    *line = g->title[s] + 1 + k / g->columns * 3;
    return s;
}

static void move_selection(int key)
{
    if (page == HOME_LOGS) {
        int rows = screen_rows() - FOOTER_ROWS - 2 - home_app.header_rows;
        struct ui_pane pane = { .area.rows = rows > 1 ? rows : 1, .hit = HIT_LOG, .flags = UI_PANE_WHEEL_OUTSIDE };
        int tail = home_log_tail(&app_log, &pane);
        ui_pane_key(&pane, key, key == K_POINTER ? 0 : keys_modifiers());
        log_from = tail - pane.top;
        return;
    }
    int last_item = napps + nentries + 1;
    if (key == K_BOL || key == K_EOL || key == K_LEFT || key == K_RIGHT) {
        selected = base_clamp(key == K_BOL ? 0 : key == K_EOL ? last_item : selected + (key == K_LEFT ? -1 : 1), 0, last_item);
        sticky_pos = -1;
        return;
    }
    struct grid g = grid_layout();
    int page_rows = (screen_rows() - FOOTER_ROWS - 1 - home_app.header_rows) / 3;
    int rows = (key == K_PGUP || key == K_PGDN) && page_rows > 1 ? page_rows : 1;
    int64_t delta = key == K_POINTER ? -(int64_t)pointer_last()->wheel : key == K_UP || key == K_PGUP ? -rows : rows;
    if (!delta || g.rows <= 0) return;
    int row, column, line;
    grid_place(&g, selected, &row, &column, &line);
    if (sticky_cols != g.columns || sticky_pos != selected) { sticky_col = column; sticky_cols = g.columns; }
    int target_col = sticky_col, step = delta > 0 ? 1 : -1;
    int to = row + delta < 0 ? 0 : row + delta >= g.rows ? g.rows - 1 : (int)(row + delta);
    if (to != row) {
        for (int r = to; r >= 0 && r < g.rows; r += step) {
            int s = SECTIONS - 1;
            while (s > 0 && (r < g.first_row[s] || g.count[s] == 0)) s--;
            int k = (r - g.first_row[s]) * g.columns, rem = g.count[s] - k;
            int rs = g.start[s] + k, rl = rem < g.columns ? rem : g.columns;
            if (r == to) selected = rs + rl - 1;
            if (target_col < rl) { selected = rs + target_col; break; }
        }
    }
    sticky_pos = selected = base_clamp(selected, 0, last_item);
}

static void open_logs(void)
{
    int already_open = page == HOME_LOGS;
    textsel_clear();
    page = already_open ? HOME_GRID : HOME_LOGS;
    if (already_open) return;
    log_from = 0;
    const char *host_name = selected >= napps && selected < napps + nentries &&
                            !entries[selected - napps].builtin &&
                            strcmp(entries[selected - napps].name, "gaming") == 0
                            ? "gaming" : NULL;
    const char *want = selected < napps ? apps[selected].name : host_name ? host_name :
                       first_failure >= 0 ? apps[first_failure].name : NULL;
    log_system = !base_valid_app_name(want, 1);
    base_copy_z(log_name, sizeof log_name, log_system ? "" : want);
    refresh_log();
}

static void copy_log(int all)
{
    char msg[512], *selection = NULL;
    const char *txt;
    if (all) {
        refresh_log();
        txt = ui_log_text(&app_log, 0);
    } else {
        txt = selection = textsel_get();
        if (!txt || !txt[0]) {
            int failure = selected < napps && apps[selected].has_error ? selected : first_failure;
            if (failure >= 0) txt = apps[failure].error;
        }
    }
    if (txt && txt[0]) textsel_copy(0, txt, msg, sizeof msg);
    else base_copy_z(msg, sizeof msg, all ? _("Nothing to copy here.") :
                  _("Nothing selected: drag over text, or double-click a word, or triple-click a line."));
    if (msg[0]) base_copy_z(last, sizeof last, msg);
    free(selection);
}

static void draw_header_cb(struct ui_rect area, void *arg)
{
    (void)arg;
    int running = 0, waiting = 0;
    for (int i = 0; i < njobs; i++) {
        running += !strcmp(jobs[i].state, "running") || !strcmp(jobs[i].state, "stopping");
        waiting += !strcmp(jobs[i].state, "queued");
    }
    char summary[160] = "", line[512];
    if (running || waiting) snprintf(summary, sizeof summary, _("   system jobs: %d running, %d waiting (J)"), running, waiting);
    snprintf(line, sizeof line, _("%d containers   %d marked (operation targets only)%s"), napps, marked_count(), summary);
    ui_put_fit(1, area.row, line, area.cols > 2 ? area.cols - 2 : 1, 0, ACCENT_TEXT, BG);
    if (update_line[0] && area.rows > 1)
        ui_put_fit(1, area.row + 1, update_line, area.cols > 2 ? area.cols - 2 : 1, 0, update_failed ? ERROR : WARN, BG);
}

static void draw_body_cb(struct ui_rect area, int focused, void *arg)
{
    (void)focused; (void)arg;
    int cols = area.cols, footer = area.row + area.rows;
    int is_active = home_app.frame_is_input, output = home_app.frame_output;
    if (is_active) textsel_frame();

    char line[1024];
    struct ui_log *log = NULL;
    int log_row = 0, log_rows = 0;
    if (confirming != CONF_NONE) {
        const char *prompt = conf_meta[confirming].prompt;
        if (confirming == CONF_STOP)
            snprintf(line, sizeof line, P_("Y/N: Stop %d container completely?", "Y/N: Stop %d containers completely?", nstop), nstop);
        else if (confirming == CONF_PROGRAM)
            snprintf(line, sizeof line, _(prompt), entries[stop_program].name);
        else if (confirming == CONF_JOB) {
            if (job_asked_running)
                prompt = N_("Y/N: Stop system job %d while it runs? A package transaction stopped midway can leave the system half-changed.");
            snprintf(line, sizeof line, _(prompt), job_asked);
        } else if (confirming == CONF_OWN_TOR) {
            if (nstop == 1) snprintf(line, sizeof line, _("Full-system Tor is off: %s will run its own Tor without the host Tor firewall."), stop_names[0]);
            else snprintf(line, sizeof line, P_("Full-system Tor is off: %d container will run its own Tor without the host Tor firewall.",
                                                "Full-system Tor is off: %d containers will run their own Tor without the host Tor firewall.", own_tor_count), own_tor_count);
        } else base_copy_z(line, sizeof line, _(prompt));
        screen_text(1, area.row, line, ERROR, BG);
        int visible = area.rows > 1 ? area.rows - 1 : 1;
        if (confirming == CONF_OWN_TOR)
            screen_text(1, area.row + 1, _("Turn Tor on in settings for full-system Tor enforcement, or confirm to start anyway."), FG, BG);
        else if (confirming == CONF_STOP) {
            for (int i = 0; i < nstop && i < visible; i++) {
                if (i == visible - 1 && nstop > visible) {
                    snprintf(line, sizeof line, P_("... %d more container", "... %d more containers", nstop - i), nstop - i);
                    screen_text(1, area.row + 1 + i, line, FG, BG);
                } else screen_text(1, area.row + 1 + i, stop_names[i], FG, BG);
            }
        }
    } else if (page == HOME_JOBS) {
        int shown = area.rows > 7 ? area.rows - 7 : 1;
        screen_text(1, area.row, _("System jobs, one at a time in order: id, kind, state, its arguments, who asked   K: remove or stop   Esc: back"), FG, BG);
        if (!njobs) { screen_text(1, area.row + 1, _("No system job yet."), FG, BG); goto draw_status; }
        int first = job_selected >= shown ? job_selected - shown + 1 : 0;
        for (int i = first; i < njobs && i - first < shown; i++) {
            const struct jobs_row *j = &jobs[i];
            char how[48] = "";
            if (!strcmp(j->state, "queued")) snprintf(how, sizeof how, _("(%d before it)"), j->position);
            else if (jobs_ended(j)) snprintf(how, sizeof how, _("(status %d)"), j->status);
            snprintf(line, sizeof line, "%5d  %-18s %-16s %-14s %.80s  [%s]", j->id, j->kind, jobs_state_label(j->state), how, j->args, j->from);
            int row = area.row + 1 + i - first, on = i == job_selected;
            screen_fill(1, row, cols - 2, 1, on ? ACCENT : BG);
            screen_text(1, row, line, on ? ON_ACCENT : !strcmp(j->state, "failed") ? ERROR : FG, on ? ACCENT : BG);
            ui_hit(1, row, cols - 2, 1, HIT_JOB + i);
        }
        const struct jobs_row *j = &jobs[job_selected];
        int top = area.row + 1 + (njobs - first < shown ? njobs - first : shown) + 1, rows = footer - top - 1;
        snprintf(line, sizeof line, _("Output of job %d, its last lines:"), j->id);
        screen_text(1, top, line, ACCENT_TEXT, BG);
        if (rows >= 1) {
            if (cached_job_id != j->id && (cached_job_tail.lines || ui_log_init(&cached_job_tail,
                    &(struct ui_log_spec){ .flags = UI_LOG_CR_REPLACE | UI_LOG_SANITIZE }, NULL) == 0)) {
                char tail[JOBS_LOG_TAIL + 64];
                ui_log_reset(&cached_job_tail);
                cached_job_id = jobs_log(j->id, tail, sizeof tail) >= 0 &&
                                ui_log_feed(&cached_job_tail, tail, strlen(tail)) >= 0 ? j->id : -1;
            }
            if (cached_job_id == j->id) { log = &cached_job_tail; log_row = top + 1; log_rows = rows; }
        }
    } else if (page == HOME_LOGS) {
        if (!app_log.lines || log_cached_system != log_system || (!log_system && strcmp(log_cached_name, log_name)))
            refresh_log();
        log = &app_log; log_row = area.row + 1; log_rows = area.rows > 1 ? area.rows - 1 : 1;
    } else {
        struct grid g = grid_layout();
        int width = (screen_cols() - 2) / g.columns, height = area.rows;
        if (width < 1) width = 1;
        int tile_row, column, at, s = grid_place(&g, selected, &tile_row, &column, &at);
        int top_want = tile_row == g.first_row[s] ? g.title[s] : at;
        int have_scroll = output >= 0 && output < HOME_OUTPUTS;
        int other_scroll = screen_is_extended() && output != home_output;
        int top = other_scroll && have_scroll ? output_scroll[output] : scroll;
        if (top > top_want) top = top_want;
        ui_scroll_to_entry(at + 1, g.lines, height, &top, NULL);
        if (have_scroll) output_scroll[output] = top;
        if (!other_scroll) scroll = top;
        for (int sec = 0; sec < SECTIONS; sec++) {
            int row = area.row + g.title[sec] - top;
            if (g.title[sec] < 0 || row < area.row || row >= footer) continue;
            const char *title = _(section_titles[sec]);
            screen_text(1, row, title, ACCENT_TEXT, BG);
            if (sec == SECTION_CONTAINERS && 1 + ui_cells(title) + 3 < screen_cols())
                screen_text(1 + ui_cells(title) + 3, row, _("state, RAM / swap MiB"), FG, BG);
        }
        for (int pos = 0; pos < napps + nentries + 2; pos++) {
            grid_place(&g, pos, &tile_row, &column, &at);
            int row = area.row + at - top, col = 1 + column * width;
            if (row < area.row || row + 1 >= footer) continue;
            uint32_t fg = pos == selected ? ON_ACCENT : FG, bg = pos == selected ? ACCENT : BG;
            char app_name[OPEN_NAME + 4], task_state[200];
            const char *title, *sub = "";
            screen_fill(col, row, width - 1, 2, bg);
            if (pos < napps) {
                const struct app *a = &apps[pos];
                if (pos != selected && !strcmp(a->state, "failed")) fg = ERROR;
                snprintf(app_name, sizeof app_name, "[%c] %s", a->marked ? 'x' : ' ', a->name);
                snprintf(line, sizeof line, "%s  %llu/%llu MiB", base_app_state_label(a->state), a->ram / MIB, a->swap / MIB);
                title = app_name; sub = line;
            } else if (pos < napps + nentries) {
                const struct entry *e = &entries[pos - napps];
                title = e->builtin == BUILTIN_DESKTOP ? _(desktop_label) : e->name;
                sub = e->builtin == BUILTIN_DESKTOP ? _("Open the shared desktop") :
                      e->builtin == BUILTIN_FILES ? _("home and the shared folders") : _("not running");
                if (!e->builtin) {
                    size_t k = strlen(e->key);
                    for (const char *tl = tasks; tl && *tl;) {
                        const char *next = strchr(tl, '\n');
                        size_t len = next ? (size_t)(next - tl) : strlen(tl);
                        if (len > k && !strncmp(tl, e->key, k) && tl[k] == ':') {
                            const char *rest = tl + k + 1;
                            while (rest < tl + len && (*rest == ' ' || *rest == '\t')) rest++;
                            snprintf(task_state, sizeof task_state, "%.*s", (int)(tl + len - rest), rest);
                            sub = task_state;
                            break;
                        }
                        tl = next ? next + 1 : NULL;
                    }
                }
            } else title = pos == napps + nentries ? _("reboot") : _("power off");
            ui_put_fit(col + 1, row, title, width - 2, 0, fg, bg);
            ui_put_fit(col + 1, row + 1, sub, width - 2, 0, fg, bg);
            ui_hit(col, row, width - 1, 2, HIT_ROW + pos);
        }
    }
    if (log) {
        int is_app = page == HOME_LOGS;
        struct ui_pane pane = {
            .area = { 1, log_row, cols > 2 ? cols - 2 : 0, log_rows }, .hit = is_app ? HIT_LOG : -1,
            .fg = FG, .bg = BG, .line = home_pane_line, .arg = log, .put = is_app ? textsel_put : NULL,
        };
        home_log_tail(log, &pane);
        int n = pane.nlines;
        if (is_app) {
            int last_ln = pane.top + log_rows < n ? pane.top + log_rows : n;
            char where[96] = "";
            if (last_ln > pane.top) snprintf(where, sizeof where, _("lines %d-%d of %d"), pane.top + 1, last_ln, n);
            snprintf(line, sizeof line, _("Log: %s  %s%sTab: %s  PgUp/PgDn: scroll  Ctrl+A, Ctrl+C: copy all  Esc: back"),
                     log_system ? _("system log") : log_path, where, where[0] ? "  " : "",
                     log_system && log_name[0] ? _("container log") : _("system log"));
            screen_text(1, area.row, line, ACCENT_TEXT, BG);
        }
        ui_pane_draw(&pane);
        if (is_app && !n) textsel_put(2, log_row, log_system ? _("No LOCachy system log lines found.") :
                                     _("No log yet for this container (press Tab for the system log)."), FG, BG);
    }
draw_status:
    /* Put selectable status/error text into textsel on the notice row (same cell as ui_app notice). */
    if (is_active) {
        if (notice_buf[0] && home_app.layout.notice.rows > 0) {
            textsel_put_fit(1, home_app.layout.notice.row, notice_buf, cols > 2 ? cols - 2 : 1, 0,
                          home_app.notice_role == THEME_ERROR ? ERROR : ACCENT_TEXT, BG);
            ui_hit(0, home_app.layout.notice.row, cols, 1, HIT_MSG);
        }
        textsel_draw(ON_ACCENT, ACCENT);
    }
}

static void draw(int ready)
{
    char failure[512] = "";
    int failed = selected < napps && apps[selected].has_error ? selected : first_failure;
    if (failed >= 0) {
        const struct app *a = &apps[failed];
        snprintf(failure, sizeof failure, "%s: %s [%.80s]", base_app_state_label(a->state),
                 a->error[0] ? a->error : _("No failure reason reported."), a->name);
    }
    const char *last_msg = last[0] ? last :
        _("Container actions stay here; state refreshes every 500 ms while busy, every 5 s when idle.");
    const char *err_msg = action_error[0] ? action_error : list_error[0] ? list_error : failure;
    base_copy_z(notice_buf, sizeof notice_buf, err_msg[0] ? err_msg : last_msg);
    home_app.notice = notice_buf;
    home_app.notice_role = err_msg[0] ? THEME_ERROR : THEME_ACCENT_TEXT;
    home_app.header_rows = update_line[0] ? 2 : 1;

    enum { GRID_BAR = 1, LOG_BAR = 2, QUESTION_BAR = 4 };
    static const struct { int key, bars; const char *label; } buttons[] = {
        { 'y', QUESTION_BAR, N_("Y: confirm") }, { 'n', QUESTION_BAR, N_("N: cancel") },
        { '\t', LOG_BAR, N_("Tab: system log") }, { K_ACT_COPY, LOG_BAR, N_("Ctrl+C: copy") },
        { K_ACT_SELECT_ALL, LOG_BAR, N_("Ctrl+A: select all") },
        { '\n', GRID_BAR, N_("Enter: open") }, { ' ', GRID_BAR, N_("Space: mark") },
        { 'r', GRID_BAR, N_("R: start/resume") }, { 'f', GRID_BAR, N_("F: freeze") },
        { 'k', GRID_BAR, N_("K: stop/close") }, { 'j', GRID_BAR | LOG_BAR, N_("J: system jobs") },
        { 'l', GRID_BAR, N_("L: logs") }, { 27, LOG_BAR, N_("Esc: back") },
    };
    static struct ui_app_button btns[sizeof buttons / sizeof *buttons];
    int bar = confirming != CONF_NONE ? QUESTION_BAR : page == HOME_LOGS ? LOG_BAR : GRID_BAR;
    const struct confirmation_meta *meta = &conf_meta[confirming];
    home_app.nbuttons = 0;
    for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
        if (!(buttons[i].bars & bar)) continue;
        int key = buttons[i].key;
        const char *label = key == 'y' && meta->yes_label ? meta->yes_label :
                            key == 'n' && meta->no_label ? meta->no_label :
                            key == '\t' && log_system && log_name[0] ? N_("Tab: container log") :
                            key == 'j' && page == HOME_JOBS ? N_("J: containers") : buttons[i].label;
        btns[home_app.nbuttons++] = (struct ui_app_button){ key, _(label), 1 };
    }
    home_app.buttons = btns;
    home_app.footer = bar == QUESTION_BAR ? _("Any other key cancels without acting.") :
                      bar == LOG_BAR ? _("Arrows/PgUp/PgDn: scroll   Super+Esc: home") : _("Super+Esc: home");
    int count = screen_is_extended() ? screen_output_count() : 1;
    if (home_output < 0 || home_output >= count || home_output >= HOME_OUTPUTS) home_output = 0;
    if (screen_is_extended()) screen_output_select(home_output);
    home_app.multi_output = screen_is_extended();
    ui_app_draw(&home_app);
    if (ready) say("home> ");
}

static void open_entry(int host);
static void confirm_key(int key);

static int run_requested(void)
{
    char name[OPEN_NAME];
    if (!files_program_request(name, sizeof name, 1)) return 0;
    load();
    if (!strcmp(name, HOME_REQUEST_REBOOT) || !strcmp(name, HOME_REQUEST_POWEROFF)) {
        int reboot = !strcmp(name, HOME_REQUEST_REBOOT);
        confirm_key(RESET_CONFIRMATION);
        page = HOME_GRID;
        selected = napps + nentries + (reboot ? 0 : 1);
        confirming = reboot ? CONF_REBOOT : CONF_POWEROFF;
        return 1;
    }
    for (int i = 0; i < nentries; i++) {
        if (!entries[i].builtin && !strcmp(entries[i].name, name)) {
            say("home: run %s, as asked", entries[i].name);
            open_entry(i);
            return 1;
        }
    }
    say("home: a request to run %s refused: not one of home's programs", base_valid_app_name(name, 1) ? name : "?");
    snprintf(last, sizeof last, _("There is no program %s."), base_valid_app_name(name, 1) ? name : "?");
    return 1;
}

static int take_requests(void)
{
    int took = run_requested();
    if (files_request()) { files_view(); run_requested(); took = 1; }
    return took;
}

static int request(const char *action, const char *name)
{
    char why[256] = "";
    int rc = base_app_action(action, name, why, sizeof why);
    why[sizeof why - 1] = '\0';
    for (char *p = why; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p == 127) *p = ' ';
    say("home: %s %s: %s%s%s", action, name, rc == 0 ? "accepted" : "error", why[0] ? ": " : "", why);
    if (rc != 0 && !action_error[0])
        snprintf(action_error, sizeof action_error, "%s %s: %s", action, name, why[0] ? why : _("Request failed without a reason."));
    if (!strcmp(action, "open") || !strcmp(action, "open-own-tor")) {
        snprintf(last, sizeof last, rc == 0 ? _("open %s: accepted") : _("open %s: error"), name);
        base_copy_z(opening, sizeof opening, rc == 0 ? name : "");
    }
    if (rc == 0) {
        panel_containers_invalidate();
        int64_t soon = base_monotonic_ms() + REFRESH_MS;
        if (refresh_at > soon) refresh_at = soon;
    }
    return rc == 0;
}

static int app_needs_tor(const struct app *a)
{
    return (!strcmp(a->state, "closed") || !strcmp(a->state, "failed")) &&
           base_valid_app_name(a->name, 0) && own_tor_needed(HOME_CONT_CONF, NULL, a->name);
}

/* Use live selection before asking, fixed names (but current states) after Yes.
 * Return true only for a successful open, which needs no immediate redraw. */
static int act(enum app_operation op, int confirmed)
{
    static const struct { const char *verb, *summary; } ops[] = {
        [APP_START] = { "start", N_("Start/resume: %d accepted, %d error(s); state is refreshed from base.") },
        [APP_OPEN] = { "open", NULL },
        [APP_STOP] = { "stop", N_("Stop: %d accepted, %d error(s); state is refreshed from base.") },
        [APP_FREEZE] = { "freeze", N_("Freeze: %d accepted, %d error(s); state is refreshed from base.") },
    };
    int marked = 0;
    if (!confirmed) {
        refresh();
        marked = op == APP_OPEN ? 0 : marked_count();
        if (!marked && selected >= napps) {
            int host = selected - napps;
            if (op == APP_STOP) {
                if (host >= nentries) base_copy_z(last, sizeof last, _("K does not power off the host."));
                else if (entries[host].builtin)
                    snprintf(last, sizeof last, _("%s is part of home: nothing to close."),
                             entries[host].builtin == BUILTIN_DESKTOP ? _(desktop_label) : entries[host].name);
                else { confirm_key(RESET_CONFIRMATION); stop_program = host; confirming = CONF_PROGRAM; }
            } else if (op != APP_OPEN) base_copy_z(last, sizeof last, _("Select a container or mark containers first."));
            return 0;
        }
        int tor_count = 0, stopping = op == APP_STOP, ask = stopping;
        if (!stopping && op != APP_FREEZE && !own_tor_service_on()) {
            for (int i = 0; i < napps; i++)
                if ((marked ? apps[i].marked : i == selected) && app_needs_tor(&apps[i])) tor_count++;
            ask = tor_count > 0;
        }
        if (ask) {
            confirm_key(RESET_CONFIRMATION);
            stop_names = calloc((size_t)(marked ? marked : 1), sizeof *stop_names);
            if (!stop_names) {
                base_copy_z(action_error, sizeof action_error, stopping ? _("Cannot prepare stop confirmation: out of memory.") :
                            _("Cannot prepare confirmation: out of memory."));
                return 0;
            }
            for (int i = 0; i < napps; i++)
                if (marked ? apps[i].marked : i == selected)
                    base_copy_z(stop_names[nstop++], sizeof *stop_names, apps[i].name);
            confirming = stopping ? CONF_STOP : CONF_OWN_TOR;
            question.payload.apps.op = op;
            own_tor_count = tor_count;
            return 0;
        }
    }
    action_error[0] = '\0';
    int accepted = 0, count = 0, limit = confirmed ? nstop : napps;
    for (int i = 0; i < limit; i++) {
        if (!confirmed && !(marked ? apps[i].marked : i == selected)) continue;
        const char *name = confirmed ? stop_names[i] : apps[i].name, *verb = ops[op].verb;
        if (op == APP_START) {
            int k = i;
            if (confirmed) for (k = 0; k < napps && strcmp(apps[k].name, name); k++) {}
            if (k < napps && !strcmp(apps[k].state, "frozen")) verb = "resume";
            else if (confirmed && k < napps && app_needs_tor(&apps[k])) verb = "start-own-tor";
        } else if (op == APP_OPEN && confirmed) verb = "open-own-tor";
        accepted += request(verb, name);
        count++;
    }
    if (ops[op].summary) snprintf(last, sizeof last, _(ops[op].summary), accepted, count - accepted);
    if (!confirmed && !(op == APP_OPEN && accepted)) refresh();
    return op == APP_OPEN && accepted;
}

static void confirm_job(void)
{
    refresh();
    if (job_selected >= njobs) { base_copy_z(last, sizeof last, _("No system job is selected.")); return; }
    const struct jobs_row *j = &jobs[job_selected];
    if (jobs_ended(j)) { snprintf(last, sizeof last, _("System job %d has ended: nothing to stop."), j->id); return; }
    confirm_key(RESET_CONFIRMATION);
    job_asked = j->id;
    job_asked_running = strcmp(j->state, "queued") != 0;
    confirming = CONF_JOB;
}

static void confirm_key(int key)
{
    if (key == K_ACT_HOME || confirming == CONF_NONE) return;
    const struct confirmation_meta *meta = &conf_meta[confirming];
    int refresh_after = 0;
    if (key != 'y' && key != 'Y' && !(meta->allow_enter && key == '\n')) {
        if (key != RESET_CONFIRMATION) base_copy_z(last, sizeof last, _(meta->cancel));
        goto done;
    }
    refresh_after = 1;
    if (!meta->owns_names) action_error[0] = '\0';
    switch (confirming) {
    case CONF_OWN_TOR:
    case CONF_STOP:
        refresh_after = !act(question.payload.apps.op, 1);
        break;
    case CONF_JOB: {
        char why[256] = "";
        int r = jobs_cancel(job_asked, job_asked_running, why, sizeof why);
        if (r == 1) snprintf(last, sizeof last, _("System job %d has started meanwhile: K again to stop it."), job_asked);
        else if (r == 0)
            snprintf(last, sizeof last, !strcmp(why, "stopping") ? _("System job %d: stopping.") :
                     !strcmp(why, "removed") ? _("System job %d: removed from the queue.") : _("System job %d had ended."), job_asked);
        else snprintf(action_error, sizeof action_error, _("System job %d: %s"), job_asked, why);
        break;
    }
    case CONF_PROGRAM:
        base_kill(entries[stop_program].argv);
        snprintf(last, sizeof last, _("Close requested for host program %s."), entries[stop_program].name);
        break;
    case CONF_REBOOT:
    case CONF_POWEROFF: {
        int reboot = confirming == CONF_REBOOT;
        struct jobs_row running = { 0 };
        int pending = jobs_pending(&running);
        if (pending > 0) {
            snprintf(last, sizeof last,
                     P_("%s refused: %d system job runs or waits (job %d, %s). Wait for it, or stop it in the system jobs (J).",
                        "%s refused: %d system jobs run or wait (job %d, %s). Wait for them, or stop them in the system jobs (J).", pending),
                     reboot ? _("Reboot") : _("Power off"), pending, running.id, running.kind[0] ? running.kind : "?");
        } else {
            say("home: %s", reboot ? "reboot" : "power off");
            if (reboot) base_reboot(); else base_poweroff();
        }
        refresh_after = 0;
        break;
    }
    case CONF_NONE: return;
    }
done:
    if (meta->owns_names) free(stop_names);
    memset(&question, 0, sizeof question);
    if (refresh_after) refresh();
}

static int menu_key(int id, void *arg) { (void)arg; return id; }

static void open_entry(int host)
{
    const struct entry *e = &entries[host];
    if (e->builtin == BUILTIN_FILES) { files_view(); run_requested(); refresh(); return; }
    action_error[0] = '\0';
    snprintf(last, sizeof last, _("opening %s..."), e->builtin == BUILTIN_DESKTOP ? _(desktop_label) : e->name);
    draw(0);
    int desktop = e->builtin == BUILTIN_DESKTOP;
    struct screen_output on;
    int several = !desktop && screen_is_extended() && screen_output_count() > 1 &&
                  screen_output_get(home_output, &on) == 0;
    if (desktop) base_desktop_open(last, sizeof last);
    else base_open_on(several ? on.name : NULL, e->argv, last, sizeof last);
    say("home: %s", last);
    if (several && !strncmp(last, "shown ", 6)) snprintf(last, sizeof last, _("%s is open on %s."), e->name, on.name);
    if (!desktop && strncmp(last, "ended ", 6) == 0 && strcmp(e->name, "gaming") == 0) {
        const char *sp = strrchr(last + 6, ' ');
        char *ep = NULL;
        long st = sp ? strtol(sp + 1, &ep, 10) : 0;
        if (sp && ep && *ep == '\0' && st != 0) {
            char detail[256] = "", raw[4096];
            int fd = open(HOME_GAMING_LOG, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
            if (fd >= 0) {
                off_t end = lseek(fd, 0, SEEK_END);
                lseek(fd, end > (off_t)(sizeof raw - 1) ? end - (off_t)(sizeof raw - 1) : 0, SEEK_SET);
                ssize_t got = read(fd, raw, sizeof raw - 1);
                close(fd);
                if (got > 0) {
                    raw[got] = '\0';
                    char *p = raw + got;
                    while (p > raw) {
                        while (p > raw && (p[-1] == '\n' || p[-1] == '\r')) p--;
                        char *line = p;
                        while (line > raw && line[-1] != '\n' && line[-1] != '\r') line--;
                        size_t w = 0;
                        for (const unsigned char *s = (const unsigned char *)line; s < (const unsigned char *)p && w + 1 < sizeof detail;) {
                            if (*s == 0x1b) {
                                s++;
                                if (s < (const unsigned char *)p && *s == '[') {
                                    s++;
                                    while (s < (const unsigned char *)p && !(*s >= 0x40 && *s <= 0x7e)) s++;
                                    if (s < (const unsigned char *)p) s++;
                                }
                                continue;
                            }
                            if (*s >= 0x20 && *s != 0x7f) detail[w++] = (char)*s;
                            else if (*s == '\t') detail[w++] = ' ';
                            s++;
                        }
                        while (w > 0 && detail[w - 1] == ' ') w--;
                        detail[w] = '\0';
                        size_t lead = strspn(detail, " ");
                        if (lead) memmove(detail, detail + lead, w - lead + 1);
                        if (detail[0]) break;
                        p = line;
                    }
                }
            }
            if (detail[0]) snprintf(action_error, sizeof action_error, _("%s exited (%ld): %s (press L for logs)"), e->name, st, detail);
            else snprintf(action_error, sizeof action_error, _("%s exited (%ld); press L for logs."), e->name, st);
        }
    }
}

static int pointer_key(void)
{
    const struct pointer_event *e = pointer_last();
    if (e->cancelled) return textsel_pointer(e, 0) != TEXTSEL_NONE ? -1 : 0;
    if (screen_is_extended()) {
        int prev = home_output;
        if (e->output < 0 || e->output >= HOME_OUTPUTS || screen_output_select(e->output) < 0) return 0;
        output_scroll[prev] = scroll; home_output = e->output; scroll = output_scroll[home_output];
        if (!e->button && !e->wheel && !e->hwheel && !e->gesture && !(textsel_active() && e->buttons == 1))
            return prev == home_output ? 0 : -1;
    }
    if (e->wheel && confirming == CONF_NONE) {
        move_selection(K_POINTER);
        return -1;
    }
    int id = ui_hit_at(e->col, e->row);
    if (confirming == CONF_NONE && textsel_pointer_copy(e, id == HIT_LOG || id == HIT_MSG,
                                                        NULL, NULL) != TEXTSEL_NONE) return -1;
    if (!e->pressed || (e->button != BTN_LEFT && e->button != BTN_RIGHT)) return 0;
    if (id >= UI_APP_HIT_BUTTON && id < UI_APP_HIT_USER) {
        int bi = id - UI_APP_HIT_BUTTON;
        return e->button == BTN_LEFT && bi >= 0 && bi < home_app.nbuttons ? home_app.buttons[bi].id : 0;
    }
    if (id >= HIT_JOB && id < HIT_LOG) { if (confirming == CONF_NONE && id - HIT_JOB < njobs) job_selected = id - HIT_JOB; return -1; }
    if (page == HOME_LOGS || id < HIT_ROW || id - HIT_ROW >= napps + nentries + 2 || confirming != CONF_NONE) return 0;
    int pos = id - HIT_ROW;
    selected = pos; sticky_pos = -1;
    if (e->button == BTN_RIGHT) {
        static const struct ui_command actions[] = {
            { .id = '\n', .projections = UI_CMD_MENU, .name = N_("Open") },
            { .id = 'r', .projections = UI_CMD_MENU, .name = N_("Start / resume") },
            { .id = 'f', .projections = UI_CMD_MENU, .name = N_("Freeze") },
            { .id = 'k', .projections = UI_CMD_MENU, .name = N_("Stop...") },
            { .id = ' ', .projections = UI_CMD_MENU, .name = N_("Mark / unmark") },
            { .id = 'l', .projections = UI_CMD_MENU, .name = N_("Log") },
        };
        struct ui_command_set set = { .commands = actions, .count = sizeof actions / sizeof actions[0], .invoke = menu_key };
        struct ui_command items[] = { actions[0], { .id = 'k', .projections = UI_CMD_MENU, .name = N_("Close...") } };
        if (selected >= napps) {
            set.commands = items;
            set.count = 1;
            if (selected >= napps + nentries)
                items[0].name = selected == napps + nentries ? N_("Reboot...") : N_("Power off...");
            else if (!entries[selected - napps].builtin) set.count = 2;
        }
        draw(0);
        int key = ui_command_menu(&set, e->col + 1, e->row);
        return key > 0 ? key : -1;
    }
    if (pos < napps) {
        struct grid g = grid_layout(); int tr, col, at, gw = (screen_cols() - 2) / g.columns;
        grid_place(&g, pos, &tr, &col, &at);
        if (e->col - (1 + col * (gw > 0 ? gw : 1)) <= 3) return ' ';
    }
    return e->clicks == 2 ? '\n' : -1;
}

static int home_on_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    int redraw = 0;
    if (base_monotonic_ms() >= refresh_at) {
        redraw = refresh();
        if (confirming == CONF_NONE && take_requests()) { refresh_at = 0; redraw = refresh(); }
    }
    int64_t rem = refresh_at - base_monotonic_ms();
    app->timeout_ms = rem <= 0 ? 0 : rem < REFRESH_IDLE_MS ? (int)rem : REFRESH_IDLE_MS;
    if (redraw) draw(0);
    return UI_APP_CONT;
}

static int home_on_quit(void *arg) { (void)arg; return tty_backend_active && tty_backend_active(); }

static int home_on_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                         const struct ui_pointer *ptr, void *arg)
{
    (void)app; (void)index; (void)ptr; (void)arg;
    switch (ev) {
    case UI_APP_EV_SHOWN:
        confirm_key(0);
        take_requests(); load(); refresh_at = 0; refresh();
        draw(1);
        return UI_APP_CONT;
    case UI_APP_EV_POINTER:
        key = pointer_key();
        if (key <= 0) { if (key == -1) draw(0); return UI_APP_CONT; }
        mods = 0;
        break;
    case UI_APP_EV_CANCEL:
        if (confirming != CONF_NONE) confirm_key(27);
        else if (page != HOME_GRID) page = HOME_GRID;
        else if (textsel_active()) textsel_clear();
        else return UI_APP_CONT;
        goto redraw;
    case UI_APP_EV_KEY:
        break;
    default:
        return UI_APP_CONT;
    }
    int ka = key_action(key, mods), cancel_job = key == 'k' || key == 'K';
    if (key > 0 && ka != ACT_COPY && ka != ACT_SELECT_ALL && key != K_ACT_HOME) {
        textsel_clear(); log_all_selected = 0;
    }
    if (confirming != CONF_NONE) confirm_key(key);
    else if (ka == ACT_HELP) ui_help(_("Home keys"), home_help);
    else if (ka == ACT_COPY) { copy_log(page == HOME_LOGS && log_all_selected); log_all_selected = 0; }
    else if (page == HOME_LOGS && ka == ACT_SELECT_ALL) {
        textsel_clear(); log_all_selected = 1;
        base_copy_z(last, sizeof last, _("All of the log is selected: Ctrl+C copies it."));
    } else if (key == 'j' || key == 'J' || key == 'l' || key == 'L') {
        if (key == 'l' || key == 'L') open_logs();
        else page = page == HOME_JOBS ? HOME_GRID : HOME_JOBS;
        refresh();
    } else if (page != HOME_GRID && ka == ACT_CANCEL) page = HOME_GRID;
    else if (page == HOME_LOGS) {
        if (key == '\t' || ka == ACT_NEXT_TAB || ka == ACT_PREV_TAB || key == 't' || key == 'T') {
            log_system = !log_system || !log_name[0]; log_from = 0; refresh_log();
        } else move_selection(key);
    } else if (page == HOME_JOBS) {
        if (cancel_job) confirm_job();
        else if (njobs && (key == K_UP || key == K_DOWN))
            job_selected = base_clamp(job_selected + (key == K_UP ? -1 : 1), 0, njobs - 1);
    } else if (key == K_UP || key == K_DOWN || key == K_LEFT || key == K_RIGHT ||
               key == K_PGUP || key == K_PGDN || key == K_BOL || key == K_EOL) move_selection(key);
    else if (key == ' ' && selected < napps) apps[selected].marked = !apps[selected].marked;
    else if (key == 'r' || key == 'R') act(APP_START, 0);
    else if (key == 'f' || key == 'F') act(APP_FREEZE, 0);
    else if (cancel_job || (key == 'x' && !marked_count() && selected >= napps && selected < napps + nentries)) act(APP_STOP, 0);
    else if (key == '\n') {
        if (selected < napps) { if (act(APP_OPEN, 0)) return UI_APP_CONT; }
        else if (selected >= napps + nentries) confirming = selected == napps + nentries ? CONF_REBOOT : CONF_POWEROFF;
        else open_entry(selected - napps);
    }
redraw:
    draw(0);
    return UI_APP_CONT;
}

int main(void)
{
    load();
    screen_open(BASE_FONT);
    screen_extended(1);
    keys_open();
    refresh();
    selected = 0;
    say("home: %d containers, %d host programs", napps, nentries);
    home_app = (struct ui_app){
        .bar_title = _("home"),
        .header_rows = 1, .draw_header = draw_header_cb,
        .draw_body = draw_body_cb,
        .focus = UI_FOCUS_LIST, .timeout_ms = REFRESH_MS, .raw_pointer = 1,
        .on_tick = home_on_tick, .on_event = home_on_event,
        .on_quit = home_on_quit,
    };
    draw(0);
    ui_app_run(&home_app);
    return 0;
}
