/*
 * search (/usr/local/bin/search): LOCachy global search UI (tools/SEARCH.md).
 *
 * Runs both on the direct host framebuffer and as a managed Wayland window
 * (LOCACHY_BACKEND=wayland, via locachy-seat --window search). Combines instant
 * local matching of installed containers and host programs with non-blocking
 * two-layer queries streamed over locachy-searchd's Unix socket
 * (/run/locachy/search.sock):
 *   - Layer 1 (names): file names returned first and shown immediately.
 *   - Layer 2 (content): document and text body matches with snippets, merged
 *     in place (deduplicating paths already shown from layer 1 while keeping
 *     the richer snippet).
 *
 * Protocol with locachy-searchd (AF_UNIX SOCK_STREAM):
 *   Request:  Q <scope> <query>\n   (scope: names | content | all; <= 256 bytes)
 *   Response: zero or more lines of
 *               R <layer> <kind>\t<path>\t<name>\t<snippet>\n
 *             terminated by E\n (or DONE\n in legacy test fixtures).
 *   Optional status lines ("S <files>\t<docs>\t<indexing>" or "STATUS ...")
 *   are also accepted if a peer emits them.
 *
 * Keys (all standard actions via base/key-action.c):
 *   Typing / UTF-8 / IME   Edit the query
 *   Left, Right, Home, End Move cursor in query
 *   Backspace, Delete      Delete character
 *   Ctrl+A / Ctrl+U / Ctrl+K / Ctrl+W  Select all / clear before / after / word
 *   Ctrl+C / Ctrl+X / Ctrl+V           Copy / cut / paste query (clipboard)
 *   Up, Down, PgUp, PgDn   Move selection in results (or mouse wheel)
 *   Tab, Shift+Tab         Cycle category filter (All, Apps, Files, Content)
 *   Enter / double-click   Open selected app, file, or folder
 *   Ctrl+O                 Open selected result's parent folder in files
 *   Esc                    Clear non-empty query; close when query is empty
 *   Ctrl+Q, Alt+F4, Close  Close search
 *   F1                     Help overlay (base/help.c)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "base.h"
#include "config.h"
#include "exec.h"
#include "session.h"
#include "ime.h"
#include "ui-app.h"
#include "wayland-backend.h"
#include "search-index.h"

#ifndef SEARCH_SOCK_PATH
#define SEARCH_SOCK_PATH "/run/locachy/search.sock"
#endif
#ifndef SEARCH_CONTAINERS_DIR
#define SEARCH_CONTAINERS_DIR CONTAINERS_CONF
#endif
#ifndef SEARCH_SEAT_BIN
#define SEARCH_SEAT_BIN "/usr/local/bin/locachy-seat"
#endif
#ifndef SEARCH_FILES_BIN
#define SEARCH_FILES_BIN "/usr/local/bin/files"
#endif

/* Theme colors matching LOCachy's palette tokens. */
#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT       theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT    theme_rgb(THEME_ON_ACCENT, 0x101820)
#define SURFACE      theme_rgb(THEME_SURFACE, 0x1C2836)
#define CONTROL      theme_rgb(THEME_CONTROL, 0x26384C)
#define BORDER       theme_rgb(THEME_BORDER, 0x385068)
#define DIM          theme_rgb(THEME_DIM, 0x808890)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9090)
#define SUCCESS      theme_rgb(THEME_SUCCESS, 0x80E0A0)

/* Timing and sizing constants. */
#define SEARCH_DEBOUNCE_MS      40
#define SEARCH_FAST_TYPE_MS     180
#define SEARCH_BLINK_MS         530
#define SEARCH_REQ_MAX          256
#define SEARCH_QUERY_BUF        240 /* fits "Q content " + query + "\n" inside 256 bytes */
#define SEARCH_MAX_APPS         128
#define SEARCH_MAX_DAEMON_HITS  SEARCH_MAX_RESULTS
#define SEARCH_MAX_VIEW_HITS    (SEARCH_MAX_APPS + SEARCH_MAX_DAEMON_HITS)
#define SEARCH_SOCK_BUF         16384

/* Pointer hit regions. */
#define HIT_INPUT       1
#define HIT_CLEAR       2
#define HIT_TAB_BASE    10      /* + enum search_tab */
#define HIT_ROW_BASE    1000    /* + visible item index in filtered view */

enum search_tab {
    TAB_ALL = 0,
    TAB_APPS,
    TAB_FILES,
    TAB_CONTENT,
    TAB_COUNT
};

static const struct {
    const char *scope, *label;
    int apps, layers;
} search_tabs[TAB_COUNT] = {
    [TAB_ALL]     = { "all",     N_("All"),     1, 3 },
    [TAB_APPS]    = { "all",     N_("Apps"),    1, 0 },
    [TAB_FILES]   = { "names",   N_("Files"),   0, 1 },
    [TAB_CONTENT] = { "content", N_("Content"), 0, 2 },
};

enum result_source {
    RES_APP = 0,     /* container or built-in host program */
    RES_FILE = 1,    /* layer 1 daemon hit (file / directory name) */
    RES_CONTENT = 2  /* layer 2 daemon hit (document / text content with snippet) */
};

enum app_kind {
    APP_BUILTIN = 0,
    APP_CONTAINER = 1
};

struct app_entry {
    enum app_kind kind;
    char id[OPEN_NAME];       /* container name or host program key ("files", "settings", ...) */
    char label[128];          /* display name */
    char keywords[128];       /* extra search terms (command / section / package) */
    int  has_window;          /* supported by locachy-seat --window */
};

struct search_result {
    enum result_source source;
    int  layer;                         /* 0 = app, 1 = names, 2 = content */
    int  layers_mask;                   /* bit 1 = layer 1 (names), bit 2 = layer 2 (content) */
    int  kind;                          /* enum search_kind for files/content */
    int  app_idx;                       /* index in app catalog if source == RES_APP */
    int  score;                         /* local ranking score for apps */
    char path[SEARCH_PATH_MAX];         /* full path (empty for apps) */
    char name[SEARCH_NAME_MAX];         /* display name */
    char snippet[SEARCH_SNIPPET_MAX];   /* layer 2 excerpt, or subtitle for apps */
};

static const struct ui_edit_spec query_spec = {
    .flags = UI_EDIT_RANGE | UI_EDIT_PASTE | UI_EDIT_PRIMARY_PASTE | UI_EDIT_READLINE | UI_EDIT_PATH_WORD,
};

struct daemon_stats {
    int     known;
    int64_t files;
    int64_t docs;
    int     indexing;
    int     docs_off;
    int     docs_paused;
};

struct search_state {
    char query[SEARCH_QUERY_BUF];
    struct ui_edit q;
    enum search_tab tab;

    /* Local app catalog (containers + host programs). */
    struct app_entry apps[SEARCH_MAX_APPS];
    size_t napp_entries;

    /* Daemon results for the latest active generation (deduplicated by path). */
    struct search_result *daemon_hits;
    size_t daemon_count;
    size_t daemon_cap;

    /* Merged + filtered view results currently displayed. */
    struct search_result *view;
    size_t view_count;
    size_t view_cap;

    int sel;          /* selected index in view */
    int top;          /* first visible index in view */

    /* Non-blocking socket state. */
    int      sock_fd;
    int      daemon_down;
    int      query_inflight;
    int      probes;              /* "S" requests on sock_fd whose E has not come yet */
    uint64_t generation;          /* bumped on every query change */
    uint64_t inflight_gen;        /* generation of the current request on sock_fd */

    /* Write and read buffers for non-blocking socket I/O. */
    char   outbuf[SEARCH_REQ_MAX + 16];
    size_t out_off;
    size_t out_len;
    char   inbuf[SEARCH_SOCK_BUF];
    struct base_lines input;
    int hits_changed;

    /* Debounce + cursor blink timers (monotonic milliseconds). */
    int64_t pending_at_ms; /* Zero when no debounced query is pending. */
    int64_t last_edit_ms;
    int64_t blink_ms;
    int     cursor_on;

    /* Optional index statistics from STATUS / S line. */
    struct daemon_stats stats;

    /* User home directory (for '~' path compaction). */
    char home_dir[PATH_MAX];

    /* Status / error banner and lifecycle flags. */
    char msg[256];
    int  msg_error;
    int  dirty;
    int  quit;
    int  launched; /* 1 when exiting after opening a result (status 2 for PID 1) */

    /* Last drawn floating card bounds (for click-outside dismiss on framebuffer). */
    int  card_x;
    int  card_y;
    int  card_w;
    int  card_h;

    /* Optional LOCACHY_REQUEST_FD from apps.c ("close\n" toggles floating overlay). */
    int  req_fd;
    char request_buf[16];
    struct base_lines requests;
};

static const struct ui_command search_commands[] = {
    { .projections = UI_CMD_HELP, .shortcut = "Type", .description = N_("Search apps, file names, and document contents") },
    { .projections = UI_CMD_HELP, .shortcut = "Up, Down, PgUp, PgDn", .description = N_("Move selection in the results list") },
    { .projections = UI_CMD_HELP, .shortcut = "Enter", .description = N_("Open the selected app, file, or folder") },
    { .projections = UI_CMD_HELP, .shortcut = "Ctrl+O", .description = N_("Open the selected result's parent folder in files") },
    { .projections = UI_CMD_HELP, .shortcut = "Tab, Shift+Tab", .description = N_("Switch filter: All, Apps, Files, Content") },
    { .projections = UI_CMD_HELP, .shortcut = "Left, Right, Home, End", .description = N_("Move the cursor in the search box") },
    { .projections = UI_CMD_HELP, .shortcut = "Ctrl+U, Ctrl+K, Ctrl+W", .description = N_("Delete to start, to end, or previous word") },
    { .projections = UI_CMD_HELP, .shortcut = "Ctrl+A, Ctrl+C, Ctrl+V", .description = N_("Select all, copy, or paste in the search box") },
    { .projections = UI_CMD_HELP, .shortcut = "Esc", .description = N_("Clear the query, or close search when empty") },
    { .projections = UI_CMD_HELP, .shortcut = "Ctrl+Q", .description = N_("Close search") },
};

/* --- UTF-8 / string helpers --- */

/* Span of the trimmed query, borrowing the editor or command-line text. */
static const char *trim_query(const char *query, size_t *len)
{
    query += strspn(query, " \t");
    *len = strlen(query);
    while (*len && (query[*len - 1] == ' ' || query[*len - 1] == '\t')) --*len;
    return query;
}

/* Replace runs of ASCII controls with a space and trim trailing spaces. */
static void sanitize_display(const char *src, char *dst, size_t dst_size)
{
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && w + 1 < dst_size; p++) {
        if (*p >= 0x20u && *p != 0x7Fu) dst[w++] = (char)*p;
        else if (w > 0 && dst[w - 1] != ' ') dst[w++] = ' ';
    }
    while (w > 0 && dst[w - 1] == ' ') w--;
    dst[w] = '\0';
}

/* Format path with home directory abbreviated as '~'. */
static void compact_parent_path(const char *full_path, const char *home_dir,
                                char *out, size_t out_size)
{
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!full_path || !full_path[0]) return;
    char dir[SEARCH_PATH_MAX];
    if (base_path_parent(full_path, dir, sizeof dir) != 0) return;
    if (home_dir && home_dir[0] && base_path_has_prefix(dir, home_dir)) {
        size_t hlen = strlen(home_dir);
        while (hlen > 1 && home_dir[hlen - 1] == '/') hlen--;
        if (hlen > 1) {
            snprintf(out, out_size, "~%s", dir + hlen);
            return;
        }
    }
    base_copy_z(out, out_size, dir);
}

/* --- Query editor (UTF-8 safe) --- */

/* Ctrl+A selects all in search rather than following readline's Home binding.
 * Distinguish edits that need a new daemon query from cursor-only changes. */
static int query_edit_key(struct ui_edit *q, int key, int mods, int act)
{
    struct ui_input input = ui_input_decode(act == ACT_SELECT_ALL ? K_ACT_SELECT_ALL : key, mods, 0);
    char before[SEARCH_QUERY_BUF];
    base_copy_z(before, sizeof before, q->text);
    if (!ui_edit_step(q, &input)) return 0;
    return strcmp(before, q->text) != 0 ? 2 : 1;
}

/* --- Search protocol framing & parsing --- */

/* Format a query line for locachy-searchd: "Q <scope> <query>\n".
 * Returns formatted byte length (> 0) or -1 if query is empty or too long. */
static int search_format_query(enum search_tab tab, const char *query, char *out, size_t out_size)
{
    if (!query || !out || out_size < 8) return -1;
    size_t qlen;
    query = trim_query(query, &qlen);
    const char *scope = search_tabs[(unsigned)tab < TAB_COUNT ? tab : TAB_ALL].scope;
    if (!qlen || qlen > SEARCH_REQ_MAX - 3 - strlen(scope)) return -1;
    for (size_t i = 0; i < qlen; i++) {
        if ((unsigned char)query[i] < 0x20u || (unsigned char)query[i] == 0x7Fu) return -1;
    }
    int n = snprintf(out, out_size, "Q %s %.*s\n", scope, (int)qlen, query);
    return n > 0 && (size_t)n < out_size ? n : -1;
}

static const char *const search_badges[] = {
    [SEARCH_KIND_FILE]    = N_("[File]"),
    [SEARCH_KIND_TEXT]    = N_("[Text]"),
    [SEARCH_KIND_DOC]     = N_("[Doc]"),
    [SEARCH_KIND_IMAGE]   = N_("[Img]"),
    [SEARCH_KIND_MEDIA]   = N_("[Media]"),
    [SEARCH_KIND_ARCHIVE] = N_("[Arc]"),
    [SEARCH_KIND_DIR]     = N_("[Dir]"),
};

enum proto_line_kind {
    PROTO_IGNORE = 0,
    PROTO_HIT,
    PROTO_END,
    PROTO_STATUS,
    PROTO_ERROR
};

/* Parse one newline-stripped protocol line from locachy-searchd.
 * Expected daemon hit format:
 *   R <layer> <kind>\t<path>\t<name>\t<snippet>
 * Terminator:
 *   E   (or DONE)
 * Optional status:
 *   S <files>\t<docs>\t<indexing>
 *   STATUS files=<n> docs=<n> indexing=<0|1>
 */
static enum proto_line_kind search_parse_line(const char *line,
                                              struct search_result *hit_out,
                                              struct daemon_stats *stats_out)
{
    if (!line || !line[0]) return PROTO_IGNORE;
    if (strcmp(line, "E") == 0 || strcmp(line, "DONE") == 0) return PROTO_END;
    if (strncmp(line, "ERR", 3) == 0 && (!line[3] || line[3] == ' ' || line[3] == '\t')) return PROTO_ERROR;
    if ((line[0] == 'S' && line[1] == ' ') || strncmp(line, "STATUS ", 7) == 0) {
        long long files = 0, docs = 0;
        int indexing = 0, ok = 0, docs_off = 0, docs_paused = 0;
        if (line[0] == 'S' && line[1] == ' ') {
            ok = sscanf(line + 2, "%lld %lld %d", &files, &docs, &indexing) >= 2;
        } else {
            const char *pf = strstr(line + 7, "files="), *pd = strstr(line + 7, "docs=");
            const char *pi = strstr(line + 7, "indexing="), *pm = strstr(line + 7, "docs_mode=");
            if (pf) files = strtoll(pf + 6, NULL, 10);
            if (pd) docs = strtoll(pd + 5, NULL, 10);
            if (pi) indexing = atoi(pi + 9);
            docs_off = pm && strncmp(pm + 10, "off", 3) == 0;
            docs_paused = pm && strncmp(pm + 10, "paused", 6) == 0;
            ok = pf || pd;
        }
        if (!ok || !stats_out) return PROTO_IGNORE;
        *stats_out = (struct daemon_stats){
            .known = 1, .files = files > 0 ? files : 0, .docs = docs > 0 ? docs : 0,
            .indexing = indexing != 0, .docs_off = docs_off, .docs_paused = docs_paused,
        };
        return PROTO_STATUS;
    }
    if (line[0] != 'R' || line[1] != ' ') return PROTO_IGNORE;

    /* R <layer> <kind>\t<path>\t<name>\t<snippet> */
    char *endptr = NULL;
    long layer = strtol(line + 2, &endptr, 10);
    if (!endptr || endptr == line + 2 || *endptr != ' ' || (layer != 1 && layer != 2)) return PROTO_IGNORE;
    const char *p = endptr + 1, *t1 = strchr(p, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
    if (!t1 || t1 == p || !t2 || t2 == t1 + 1) return PROTO_IGNORE;
    const char *t3 = strchr(t2 + 1, '\t');

    if (hit_out) {
        memset(hit_out, 0, sizeof *hit_out);
        hit_out->layer = (int)layer;
        hit_out->layers_mask = layer == 2 ? 2 : 1;
        hit_out->source = layer == 2 ? RES_CONTENT : RES_FILE;
        hit_out->kind = SEARCH_KIND_FILE;
        for (int i = SEARCH_KIND_FILE; i <= SEARCH_KIND_DIR; i++) {
            const char *tok = search_kind_name(i);
            if ((size_t)(t1 - p) == strlen(tok) && memcmp(p, tok, (size_t)(t1 - p)) == 0) {
                hit_out->kind = i;
                break;
            }
        }
        hit_out->app_idx = -1;
        snprintf(hit_out->path, sizeof hit_out->path, "%.*s", (int)(t2 - (t1 + 1)), t1 + 1);
        size_t nlen = t3 ? (size_t)(t3 - (t2 + 1)) : strlen(t2 + 1);
        snprintf(hit_out->name, sizeof hit_out->name, "%.*s", (int)nlen, t2 + 1);
        if (!hit_out->name[0]) {
            const char *slash = strrchr(hit_out->path, '/');
            base_copy_z(hit_out->name, sizeof hit_out->name, slash && slash[1] ? slash + 1 : hit_out->path);
        }
        if (t3 && t3[1]) sanitize_display(t3 + 1, hit_out->snippet, sizeof hit_out->snippet);
    }
    return PROTO_HIT;
}

/* --- Local catalog: built-in host programs + installed containers --- */

static const struct {
    const char *id;
    const char *label;
    const char *keywords;
    int         has_window;
} builtin_programs[] = {
    { "files",     N_("Files"),     "file manager folder browser explorer", 1 },
    { "settings",  N_("Settings"),  "preferences display network power sound keyboard", 1 },
    { "packages",  N_("Packages"),  "software install update pacman aur apps", 1 },
    { "firmware",  N_("Firmware"),  "bios ec fwupd hardware update", 1 },
    { "archive",   N_("Archive"),   "zip tar 7z extract compress ark", 1 },
    { "term",      N_("Term"),      "terminal shell console command bash", 1 },
    { "view",      N_("View"),      "document viewer pdf image epub okular", 1 },
    { "edit",      N_("Edit"),      "text code editor", 1 },
    { "mixer",     N_("Mixer"),     "audio volume sound pipewire", 1 },
    { "network",   N_("Network"),   "wifi ethernet vpn nmtui connection", 1 },
    { "bluetooth", N_("Bluetooth"), "bt wireless audio bluetui", 1 },
    { "monitor",   N_("System Monitor"), "btop htop top cpu memory ram swap processes monitor", 1 },
};


static void add_app_entry(struct search_state *st, const struct app_entry *entry)
{
    if (!st || !entry || !entry->id[0] || st->napp_entries >= SEARCH_MAX_APPS) return;
    for (size_t i = 0; i < st->napp_entries; i++) {
        if (st->apps[i].kind == entry->kind && strcmp(st->apps[i].id, entry->id) == 0) {
            return;
        }
    }
    st->apps[st->napp_entries++] = *entry;
}

static void on_rc_program(const char *id, const char *val, void *arg)
{
    (void)val;
    struct search_state *st = arg;
    if (strcmp(id, "search") == 0) return;
    struct app_entry e;
    memset(&e, 0, sizeof e);
    e.kind = APP_BUILTIN;
    snprintf(e.id, sizeof e.id, "%s", id);
    snprintf(e.label, sizeof e.label, "%s", id);
    if (e.label[0] >= 'a' && e.label[0] <= 'z') e.label[0] = (char)(e.label[0] - 'a' + 'A');
    add_app_entry(st, &e);
}

static int add_container(const char *name, const char *path, void *arg)
{
    struct search_state *st = arg;
    if (st->napp_entries >= SEARCH_MAX_APPS) return 1;
    struct app_entry e = { .kind = APP_CONTAINER };
    snprintf(e.id, sizeof e.id, "%s", name);
    open_label(e.id, NULL, e.label, sizeof e.label);
    if (!e.label[0]) snprintf(e.label, sizeof e.label, "%s", name);

    char package[128] = "", command[128] = "";
    struct conf_field fields[] = {
        { "package", package, sizeof package, 0 },
        { "command", command, sizeof command, 0 },
    };
    conf_read_fields(path, fields, sizeof fields / sizeof fields[0]);
    const char *cmd_base = strrchr(command, '/');
    snprintf(e.keywords, sizeof e.keywords, "%.62s %.62s", package, cmd_base ? cmd_base + 1 : command);
    add_app_entry(st, &e);
    return 0;
}

static int cmp_app_results(const void *a, const void *b)
{
    const struct search_result *ra = a, *rb = b;
    return ra->score != rb->score ? rb->score - ra->score : strcasecmp(ra->name, rb->name);
}

/* --- Daemon hit storage, deduplication, and view rebuilding --- */

static int result_vec_push(struct search_result **vec, size_t *count, size_t *cap,
                           size_t limit, const struct search_result *r)
{
    if (*count >= limit) return 0;
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        if (ncap > limit) ncap = limit;
        struct search_result *n = realloc(*vec, ncap * sizeof *n);
        if (!n) return -1;
        *vec = n;
        *cap = ncap;
    }
    (*vec)[(*count)++] = *r;
    return 1;
}

static void daemon_hits_clear(struct search_state *st) { st->daemon_count = 0; }

/* Add a daemon hit, deduplicating by exact path and upgrading layer 1 hits with layer 2 snippets. */
static int daemon_hits_add(struct search_state *st, const struct search_result *hit)
{
    if (!st || !hit || !hit->path[0]) return 0;
    for (size_t i = 0; i < st->daemon_count; i++) {
        struct search_result *cur = &st->daemon_hits[i];
        if (strcmp(cur->path, hit->path) != 0) continue;
        cur->layers_mask |= hit->layers_mask;
        if (hit->snippet[0] && !cur->snippet[0]) base_copy_z(cur->snippet, sizeof cur->snippet, hit->snippet);
        if (hit->layer == 2 && cur->layer == 1) {
            cur->layer = 2;
            cur->source = RES_CONTENT;
        }
        return 0;
    }
    return result_vec_push(&st->daemon_hits, &st->daemon_count, &st->daemon_cap, SEARCH_MAX_DAEMON_HITS, hit);
}

static void rebuild_view(struct search_state *st)
{
    char norm[SEARCH_QUERY_BUF];
    size_t len;
    const char *query = trim_query(st->q.text, &len);
    if (len >= sizeof norm) len = sizeof norm - 1;
    memcpy(norm, query, len);
    norm[len] = '\0';

    /* Preserve selected path/app across streaming updates when possible. */
    char prev_key[SEARCH_PATH_MAX] = "";
    enum result_source prev_src = RES_APP;
    if (st->sel >= 0 && (size_t)st->sel < st->view_count) {
        const struct search_result *selected = &st->view[st->sel];
        prev_src = selected->source;
        base_copy_z(prev_key, sizeof prev_key, prev_src == RES_APP ? selected->name : selected->path);
    }

    st->view_count = 0;

    /* 1. Matching apps (instant, 0 ms) for All and Apps tabs. */
    int layers = (unsigned)st->tab < TAB_COUNT ? search_tabs[st->tab].layers : 3;
    if ((unsigned)st->tab < TAB_COUNT && search_tabs[st->tab].apps) {
        for (size_t i = 0; i < st->napp_entries; i++) {
            const struct app_entry *a = &st->apps[i];
            int sc = 10;
            if (norm[0]) {
                if (!strcasecmp(a->id, norm) || !strcasecmp(a->label, norm)) sc = 1000;
                else {
                    const char *id = str_find_ci(a->id, norm), *label = str_find_ci(a->label, norm);
                    sc = id == a->id || label == a->label ? 600 : id || label ? 300
                       : str_find_ci(a->keywords, norm) ? 120 : 0;
                }
            }
            if (!sc) continue;
            struct search_result r = { .source = RES_APP, .app_idx = (int)i, .score = sc };
            base_copy_z(r.name, sizeof r.name, a->label);
            base_copy_z(r.snippet, sizeof r.snippet, a->kind == APP_CONTAINER ? _("Container app") : _("Host program"));
            if (result_vec_push(&st->view, &st->view_count, &st->view_cap, SEARCH_MAX_VIEW_HITS, &r) < 0) {
                say("search: cannot store app results: %s", strerror(errno));
                break;
            }
        }
        if (st->view_count > 1) qsort(st->view, st->view_count, sizeof *st->view, cmp_app_results);
    }

    /* 2. Daemon results (only when query is non-empty): Layer 1 before Layer 2. */
    for (int bit = 1; norm[0] && bit <= 2; bit++) {
        if (!(layers & bit)) continue;
        for (size_t i = 0; i < st->daemon_count; i++) {
            const struct search_result *h = &st->daemon_hits[i];
            if ((h->layers_mask & bit) && !(bit == 2 && st->tab == TAB_ALL && (h->layers_mask & 1)))
                (void)result_vec_push(&st->view, &st->view_count, &st->view_cap, SEARCH_MAX_VIEW_HITS, h);
        }
    }

    if (!st->view_count) st->sel = st->top = 0;
    else st->sel = base_clamp(st->sel, 0, (int)st->view_count - 1);
    for (size_t i = 0; prev_key[0] && i < st->view_count; i++) {
        const struct search_result *r = &st->view[i];
        if (r->source == prev_src && strcmp(prev_src == RES_APP ? r->name : r->path, prev_key) == 0) {
            st->sel = (int)i;
            break;
        }
    }
    st->dirty = 1;
}

/* --- Non-blocking Unix socket client for locachy-searchd --- */

static void sock_close(struct search_state *st)
{
    if (st->sock_fd >= 0) { close(st->sock_fd); st->sock_fd = -1; }
    st->query_inflight = st->probes = 0;
    st->out_off = st->out_len = 0;
    base_lines_finish(&st->input);
}

static int sock_connect_nb(struct search_state *st)
{
    if (st->sock_fd >= 0) return 0;
    const char *env = getenv("LOCACHY_SEARCH_SOCK");
    st->sock_fd = base_unix_connect(env && env[0] ? env : SEARCH_SOCK_PATH, SOCK_STREAM | SOCK_NONBLOCK, NULL);
    st->daemon_down = st->sock_fd < 0;
    return st->daemon_down ? -1 : 0;
}

static void sock_flush_out(struct search_state *st)
{
    if (st->sock_fd < 0) return;
    while (st->out_off < st->out_len) {
        ssize_t n = send(st->sock_fd, st->outbuf + st->out_off, st->out_len - st->out_off, MSG_NOSIGNAL);
        if (n > 0) { st->out_off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        sock_close(st);
        st->daemon_down = st->dirty = 1;
        return;
    }
    if (st->out_off >= st->out_len) st->out_off = st->out_len = 0;
}

enum query_event { QUERY_EDIT = 0, QUERY_NOW = 1, QUERY_DUE };

static void schedule_query(struct search_state *st, enum query_event event)
{
    if (event != QUERY_DUE) {
        st->generation++;
        if (st->tab != TAB_APPS && st->q.text[strspn(st->q.text, " \t")]) {
            rebuild_view(st);
            int64_t now = base_monotonic_ms();
            int fast_typing = now - st->last_edit_ms < SEARCH_FAST_TYPE_MS;
            st->last_edit_ms = now;
            if (event == QUERY_EDIT && fast_typing) {
                st->pending_at_ms = now + SEARCH_DEBOUNCE_MS;
                return;
            }
        }
    }
    /* Reconnect for a stale query so no old streamed line can be mistaken for
     * a reply to the new one. */
    st->pending_at_ms = 0;
    if (st->query_inflight) sock_close(st);
    daemon_hits_clear(st);
    rebuild_view(st);
    if (st->tab == TAB_APPS) return;
    int rlen = search_format_query(st->tab, st->q.text, st->outbuf, sizeof st->outbuf);
    if (rlen <= 0) return;
    /* Closing the socket resets its offsets, not the request bytes. */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (sock_connect_nb(st) != 0) return;
        st->out_off = 0;
        st->out_len = (size_t)rlen;
        st->query_inflight = 1;
        st->inflight_gen = st->generation;
        sock_flush_out(st);
        if (st->sock_fd >= 0 || !st->daemon_down) break;
    }
}

static int daemon_line(const char *line, size_t len, void *arg)
{
    struct search_state *st = arg;
    if (memchr(line, '\0', len)) return 0;
    if (len && line[len - 1] == '\r') st->inbuf[len - 1] = '\0';
    struct search_result hit;
    switch (search_parse_line(line, &hit, &st->stats)) {
    case PROTO_HIT:
        if (st->query_inflight && st->inflight_gen == st->generation && daemon_hits_add(st, &hit) >= 0)
            st->hits_changed = 1;
        break;
    case PROTO_END:
        /* An E owed to an earlier status probe does not end the query. */
        if (st->probes > 0) st->probes--;
        else if (st->inflight_gen == st->generation) {
            st->query_inflight = 0;
            st->hits_changed = 1;
        }
        break;
    case PROTO_ERROR:
        st->query_inflight = 0;
        /* fall through */
    case PROTO_STATUS:
        st->dirty = 1;
        break;
    default:
        break;
    }
    return 0;
}

/* Drain complete lines for the current generation; the framer drops overlong lines. */
static void sock_read_in(struct search_state *st)
{
    if (st->sock_fd < 0) return;

    st->hits_changed = 0;
    for (;;) {
        char buf[4096];
        ssize_t n = recv(st->sock_fd, buf, sizeof buf, 0);
        if (n > 0 && base_lines_feed(&st->input, buf, (size_t)n) == 0) continue;
        if (n == 0) {
            /* Peer closed cleanly. */
            int was_inflight = st->query_inflight;
            sock_close(st);
            if (was_inflight) {
                st->dirty = 1;
            }
            break;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        sock_close(st);
        st->daemon_down = 1;
        st->dirty = 1;
        break;
    }

    if (st->hits_changed) rebuild_view(st);
}

/* --- Drawing --- */

/* Rows per result item: 2 when item carries a content snippet, 1 otherwise. */
static int item_height(int i, void *arg)
{
    const struct search_state *st = arg;
    const struct search_result *r = &st->view[i];
    return 1 + (r->source == RES_CONTENT && r->snippet[0]);
}

static void draw_result(int i, struct ui_rect row, int selected, void *arg)
{
    const struct search_state *st = arg;
    const struct search_result *it = &st->view[i];
    int app = it->source == RES_APP, end = row.col + row.cols - 1;
    uint32_t bg = selected ? ACCENT : BG, fg = selected ? ON_ACCENT : FG;
    uint32_t dim = selected ? ON_ACCENT : DIM;
    screen_fill(row.col, row.row, row.cols, row.rows, bg);

    size_t kidx = (unsigned)it->kind < sizeof search_badges / sizeof search_badges[0]
                ? (size_t)it->kind : SEARCH_KIND_FILE;
    int prominent = it->layer == 2 || it->kind == SEARCH_KIND_DOC;
    const char *badge = app ? _("[App]") : it->layer == 2 && it->kind != SEARCH_KIND_DOC && it->kind != SEARCH_KIND_TEXT
                                      ? _("[Match]") : _(search_badges[kidx]);
    char badge_pad[24];
    screen_text(row.col + 1, row.row, ui_pad(badge_pad, sizeof badge_pad, badge, 8),
                selected ? ON_ACCENT : app ? SUCCESS : prominent ? ACCENT_TEXT : DIM, bg);

    int col = row.col + 10, avail = end - col;
    if (avail <= 0) return;
    char clean[SEARCH_NAME_MAX], fit[SEARCH_PATH_MAX], parent_path[SEARCH_PATH_MAX];
    const char *detail = it->snippet;
    if (!app) {
        compact_parent_path(it->path, st->home_dir, parent_path, sizeof parent_path);
        detail = parent_path;
    }
    sanitize_display(it->name, clean, sizeof clean);
    int width = avail;
    if (detail[0] && avail > 20) {
        int cap = base_clamp(avail * 55 / 100, 14, avail), cells = ui_cells(clean);
        width = cells < cap ? cells : cap;
    }
    ui_fit(fit, SEARCH_NAME_MAX, clean, width, 0);
    screen_text(col, row.row, fit, fg, bg);

    int after = col + ui_cells(fit) + 2, detail_cols = end - after;
    if (detail[0] && detail_cols > 4) {
        ui_fit(fit, sizeof fit, detail, detail_cols, 0);
        int right = end - ui_cells(fit);
        screen_text(ui_cells(detail) < detail_cols && right > after ? right : after,
                    row.row, fit, dim, bg);
    }
    if (row.rows >= 2 && avail > 5) ui_draw_fit(col, row.row + 1, it->snippet, avail - 1, 0, dim, bg);
}

static void draw_search(struct ui_app *app, int cols, int rows, void *arg)
{
    struct search_state *st = arg;
    (void)app;
    if (cols < 16 || rows < 10) return;

    int wayland = wl_backend_requested() > 0;
    int ime_rows = 0;
    char ime_r1[512] = "", ime_r2[512] = "";
    if (!wayland && ime_get_overlay(ime_r1, ime_r2, sizeof ime_r1)) ime_rows = ime_r2[0] ? 2 : 1;

    int avail_top = 1;
    int avail_bottom = rows - ime_rows;
    if (avail_bottom < avail_top + 6) avail_bottom = rows;
    int avail_h = avail_bottom - avail_top;
    int cx = 0, cy = avail_top, cw = cols, ch = avail_h;
    if (!wayland && cols >= 56 && avail_h >= 14) {
        cw = cols - 6 < 86 ? cols - 6 : 86;
        ch = avail_h - 4 < 24 ? avail_h - 4 : 24;
        int y = avail_top + (avail_h - ch) / 3;
        cx = (cols - cw) / 2;
        cy = y < avail_top + 1 ? avail_top + 1 : y;
    }
    st->card_x = cx;
    st->card_y = cy;
    st->card_w = cw;
    st->card_h = ch;

    int framed = (cw >= 24 && ch >= 10);
    int ix = framed ? cx + 1 : cx;
    int iw = framed ? cw - 2 : cw;

    uint32_t backdrop = (!wayland && (cx > 0 || cy > 1))
                        ? theme_rgb(THEME_OUTPUT, 0x05080C) : BG;
    int px_w = 0, px_h = 0;
    screen_pixels(&px_w, &px_h);
    if (px_w > 0 && px_h > 0) screen_fill_px(0, 0, px_w, px_h, backdrop);
    screen_fill(0, 0, cols, rows, backdrop);
    ui_hits_clear();

    const char *ime_tag = ime_mode() != IME_MODE_RAW ? ime_mode_label() : NULL;
    screen_bar(_("search"), ime_tag);

    int box_row = cy + framed, sep_row = box_row + 2;
    int list_top = sep_row + 1, footer_top = cy + ch - (framed ? 3 : 2);
    if (footer_top < list_top + 1) footer_top = list_top + 1;

    /* Paint the border once, including the separator and the two surface rows. */
    screen_fill(cx, cy, cw, ch, BG);
    if (framed || !st->daemon_down) {
        for (int row = cy; row < cy + ch; row++) {
            int top = row == cy, bottom = row == cy + ch - 1;
            int divider = row == sep_row && !st->daemon_down;
            if (!framed && !divider) continue;
            uint32_t bg = framed && (top || row == box_row || row == footer_top) ? SURFACE : BG;
            if (framed) {
                screen_text(cx, row, top ? "┌" : bottom ? "└" : divider ? "├" : "│", BORDER, bg);
                screen_text(cx + cw - 1, row, top ? "┐" : bottom ? "┘" : divider ? "┤" : "│", BORDER, bg);
            }
            if ((framed && (top || bottom)) || divider)
                for (int c = 1; c < cw - 1; c++) screen_text(cx + c, row, "─", BORDER, bg);
        }
    }
    if (framed) {
        const char *title = _(" Search ");
        if (ui_cells(title) + 4 < cw) screen_text(cx + 2, cy, title, ACCENT_TEXT, SURFACE);
    }

    /* Search input row at top of floating card. */
    screen_fill(ix, box_row, iw, 1, SURFACE);
    const char *prompt = _("Search: ");
    int pcols = ui_cells(prompt);
    screen_text(ix + 1, box_row, prompt, ACCENT_TEXT, SURFACE);

    const char *clear_lbl = _("[x]");
    int clear_w = st->q.text[0] ? ui_cells(clear_lbl) + 1 : 0;

    int input_col = ix + 1 + pcols;
    int input_w = iw - 2 - pcols - clear_w;
    if (input_w < 6) input_w = 6;
    if (input_col + input_w > ix + iw - 1) input_w = ix + iw - 1 - input_col;

    int active_caret = st->cursor_on || st->q.anchor != st->q.caret;
    ui_edit_draw(&st->q, (struct ui_rect){ input_col, box_row, input_w, 1 },
                 FG, CONTROL, active_caret ? ON_ACCENT : FG, active_caret ? ACCENT : CONTROL);
    ui_hit(input_col, box_row, input_w, 1, HIT_INPUT);
    if (!st->q.text[0])
        ui_draw_fit(input_col + !!st->cursor_on, box_row,
                    _("Type to search apps, files, and documents..."), input_w - 2, 0, DIM, CONTROL);

    if (st->q.text[0]) {
        int ccol = ix + iw - clear_w;
        screen_text(ccol, box_row, clear_lbl, DIM, SURFACE);
        ui_hit(ccol, box_row, ui_cells(clear_lbl), 1, HIT_CLEAR);
    }

    /* Category filter pills + result counter right below the search bar. */
    int tab_row = box_row + 1;
    screen_fill(ix, tab_row, iw, 1, BG);
    int tc = ix + 1;
    for (int t = 0; t < TAB_COUNT; t++) {
        char btn[48];
        snprintf(btn, sizeof btn, "[%s]", _(search_tabs[t].label));
        int bw = ui_cells(btn);
        if (tc + bw >= ix + iw) break;
        int active = st->tab == (enum search_tab)t;
        ui_draw_fit(tc, tab_row, btn, bw, 0, active ? ON_ACCENT : FG, active ? ACCENT : SURFACE);
        ui_hit(tc, tab_row, bw, 1, HIT_TAB_BASE + t);
        tc += bw + 1;
    }

    if (st->query_inflight || st->view_count || st->q.text[0]) {
        char count_lbl[96];
        snprintf(count_lbl, sizeof count_lbl,
                 st->query_inflight ? P_("%zu result (searching...)", "%zu results (searching...)", st->view_count)
                                    : P_("%zu result", "%zu results", st->view_count), st->view_count);
        int col = ix + iw - ui_cells(count_lbl) - 1;
        if (count_lbl[0] && col > tc + 1) screen_text(col, tab_row, count_lbl, DIM, BG);
    }

    if (st->daemon_down)
        ui_draw_fit(ix + 1, sep_row, _("Search index unavailable — showing programs only"), iw - 2, 0, ERROR, BG);

    /* Results list inside the floating card. */
    struct ui_list list = {
        .area = { ix, list_top, iw, footer_top - list_top }, .count = (int)st->view_count,
        .selected = st->sel, .top = st->top, .hit_base = HIT_ROW_BASE,
        .height = item_height, .draw = draw_result, .arg = st,
    };
    ui_list_draw(&list);
    st->top = list.top;
    if (st->view_count) st->sel = list.selected;
    else
        ui_draw_fit(ix + 2, list_top + 1,
                    st->query_inflight ? _("Searching...") :
                    st->q.text[0] ? _("No matching apps, files, or documents.") :
                                    _("Start typing to search apps, files, and document contents."),
                    iw - 4, 0, DIM, BG);

    /* Footer rows: status message or index statistics, then key hints. */
    char status_line[256];
    uint32_t status_fg = DIM;
    const char *status = status_line;
    if (st->msg[0]) {
        status = st->msg;
        status_fg = st->msg_error ? ERROR : ACCENT_TEXT;
    } else if (st->stats.known) {
        const struct daemon_stats *stats = &st->stats;
        char nums[2][32];
        int64_t vals[] = { stats->files, stats->docs };
        for (int k = 0; k < 2; k++) {
            char raw[32];
            snprintf(raw, sizeof raw, "%lld", (long long)(vals[k] < 0 ? 0 : vals[k]));
            size_t len = strlen(raw);
            char *p = nums[k];
            for (size_t i = 0; i < len; i++) {
                if (i && (len - i) % 3 == 0) *p++ = ',';
                *p++ = raw[i];
            }
            *p = '\0'; /* at most 19 digits and 6 separators for an int64_t */
        }
        if (stats->docs_off)
            snprintf(status_line, sizeof status_line,
                     stats->indexing ? _("%s files · document content off · indexing...")
                                     : _("%s files · document content off"), nums[0]);
        else
            snprintf(status_line, sizeof status_line,
                     stats->docs_paused ? _("%s files · %s docs · document scan paused on low battery") :
                     stats->indexing    ? _("%s files · %s docs · indexing...")
                                        : _("%s files · %s docs indexed"), nums[0], nums[1]);
    } else {
        snprintf(status_line, sizeof status_line,
                 st->daemon_down ? P_("%zu program available", "%zu programs available", st->napp_entries)
                                 : P_("%zu program · search service connected",
                                      "%zu programs · search service connected", st->napp_entries),
                 st->napp_entries);
    }
    /* TRANSLATORS: key names (Enter, Ctrl+O, Tab, F1, Esc); keep them. */
    const char *hints = _("Enter: open  Ctrl+O: folder  Tab: filter  F1: help  Esc: close");
    for (int i = 0; i < 2; i++) {
        uint32_t bg = i ? BG : SURFACE;
        screen_fill(ix, footer_top + i, iw, 1, bg);
        ui_draw_fit(ix + 1, footer_top + i, i ? hints : status, iw - 2, 0, i ? DIM : status_fg, bg);
    }

    if (ime_rows > 0) {
        int iy = rows - ime_rows;
        uint32_t ibg = theme_rgb(THEME_PANEL, 0x182848);
        screen_fill(0, iy, cols, ime_rows, ibg);
        screen_text(1, iy, ime_r1, FG, ibg);
        if (ime_rows == 2) screen_text(1, iy + 1, ime_r2, ACCENT_TEXT, ibg);
    }
    st->dirty = 0;
}

/* --- Input handling --- */

enum search_action {
    SA_CLEAR, SA_SET_TAB, SA_MOVE_SEL, SA_OPEN_SEL, SA_OPEN_PARENT
};

static void search_do(struct search_state *st, enum search_action act, int arg)
{
    switch (act) {
    case SA_CLEAR:
        if (st->q.text[0]) {
            ui_edit_reset(&st->q, "");
            schedule_query(st, QUERY_NOW);
        } else if (arg) {
            st->quit = 1;
        }
        return;
    case SA_SET_TAB:
        if ((enum search_tab)arg != st->tab) {
            st->tab = (enum search_tab)arg;
            st->sel = 0;
            st->top = 0;
            schedule_query(st, QUERY_NOW);
        }
        return;
    case SA_MOVE_SEL:
        if (st->view_count == 0) return;
        st->sel = base_clamp(st->sel + arg, 0, (int)st->view_count - 1);
        st->dirty = 1;
        return;
    case SA_OPEN_SEL:
    case SA_OPEN_PARENT: {
        if (st->view_count == 0 || st->sel < 0 || (size_t)st->sel >= st->view_count) return;
        const struct search_result *res = &st->view[st->sel];
        int parent_only = act == SA_OPEN_PARENT, in_wl = wl_backend_requested() > 0;
        char *seat_mode = NULL;
        const char *program = NULL, *target = NULL, *opener = NULL, *label = res->name, *error;
        char parent[SEARCH_PATH_MAX], with[OPEN_NAME + 16];
        int container = 0, fallback_files = 0;
        if (res->source == RES_APP) {
            if (parent_only) {
                base_copy_z(st->msg, sizeof st->msg, _("Applications do not have a parent folder."));
                st->msg_error = 0;
                st->dirty = 1;
                return;
            }
            if (res->app_idx < 0 || (size_t)res->app_idx >= st->napp_entries) return;
            const struct app_entry *app = &st->apps[res->app_idx];
            program = app->id;
            label = app->label;
            container = app->kind == APP_CONTAINER;
            if (container) {
                if (in_wl) seat_mode = "--open";
                label = program;
                error = _("Cannot open container %s.");
            } else if (in_wl && app->has_window) {
                seat_mode = "--window";
                error = _("Cannot open %s window.");
            } else {
                if (strcmp(program, "files") == 0) {
                    target = st->home_dir[0] ? st->home_dir : NULL;
                    fallback_files = 1;
                } else {
                    snprintf(with, sizeof with, OPEN_PROGRAM "%s", program);
                    opener = with;
                    target = "";
                }
                error = _("Cannot launch %s.");
            }
        } else {
            target = res->path;
            if (parent_only) {
                if (target[0] != '/' || base_path_parent(target, parent, sizeof parent) != 0) return;
                target = label = parent;
                fallback_files = 1;
            }
            struct stat sb;
            if (parent_only || res->kind == SEARCH_KIND_DIR || (stat(target, &sb) == 0 && S_ISDIR(sb.st_mode))) {
                if (in_wl) { seat_mode = "--window"; program = "files"; }
                error = _("Cannot open folder %s.");
            } else {
                error = _("Cannot open %s.");
            }
        }
        int ok;
        if (seat_mode) {
            char *argv[] = { "locachy-seat", seat_mode, (char *)program, (char *)target, NULL };
            ok = base_child_run(&(struct base_child_spec){ .path = SEARCH_SEAT_BIN, .argv = argv,
                    .flags = BASE_CHILD_SESSION | BASE_CHILD_DEFAULT_NULL }) == 0;
        } else if (container) {
            char why[256] = "";
            ok = base_app_action("open", program, why, sizeof why) == 0;
        } else {
            ok = target && open_in_home(opener, target) == 0;
            if (!ok && fallback_files && access(SEARCH_FILES_BIN, X_OK) == 0) {
                char *argv[] = { SEARCH_FILES_BIN, (char *)target, NULL };
                ok = base_call(argv) >= 0;
            }
        }
        if (ok) {
            st->launched = st->quit = 1;
        } else {
            snprintf(st->msg, sizeof st->msg, error, label);
            st->msg_error = st->dirty = 1;
        }
        return;
    }
    }
}

static void handle_pointer(struct search_state *st)
{
    struct ui_pointer ptr;
    enum ui_pointer_kind kind = ui_pointer_event(K_POINTER, 0, &ptr);
    if (!ptr.event) return;
    if (ptr.hit == HIT_INPUT || st->q.dragging) {
        int edited = query_edit_key(&st->q, K_POINTER, 0, ACT_NONE);
        if (edited == 2) schedule_query(st, QUERY_EDIT);
        else if (edited) st->dirty = 1;
        if (edited) return;
    }
    if (kind == UI_POINTER_NONE || kind == UI_POINTER_CANCEL) return;
    if (kind == UI_POINTER_SCROLL) {
        if (ptr.event->wheel) search_do(st, SA_MOVE_SEL, -3 * ptr.event->wheel);
        return;
    }
    if (kind != UI_POINTER_PRESS && kind != UI_POINTER_CLICK && kind != UI_POINTER_DOUBLE) return;
    if (ptr.event->button != BTN_LEFT) return;

    /* Clicking outside the floating card on the host framebuffer dismisses search. */
    if (st->card_w > 0 && st->card_h > 0 &&
        (ptr.event->col < st->card_x || ptr.event->col >= st->card_x + st->card_w ||
         ptr.event->row < st->card_y || ptr.event->row >= st->card_y + st->card_h)) {
        st->quit = 1;
        return;
    }
    if (ptr.hit == HIT_CLEAR) {
        search_do(st, SA_CLEAR, 0);
    } else if (ptr.hit >= HIT_TAB_BASE && ptr.hit < HIT_TAB_BASE + TAB_COUNT) {
        search_do(st, SA_SET_TAB, ptr.hit - HIT_TAB_BASE);
    } else if (ptr.hit >= HIT_ROW_BASE && ptr.hit < HIT_ROW_BASE + (int)st->view_count) {
        st->sel = ptr.hit - HIT_ROW_BASE;
        st->dirty = 1;
        if (ptr.event->clicks >= 2) search_do(st, SA_OPEN_SEL, 0);
    }
}

static void handle_key(struct search_state *st, int key, int mods)
{
    if (key == K_SHOWN || key == K_REPAINT) { st->dirty = 1; return; }
    if (key == K_ACT_HOME) return;
    if (key == K_ACT_SEARCH) { st->quit = 1; return; }

    st->msg[0] = '\0';
    st->msg_error = 0;
    st->cursor_on = 1;
    st->blink_ms = base_monotonic_ms();

    int act = key_action(key, mods);

    /* Window close, explicit quit, and F1 help take precedence over IME
     * composition so the user is never trapped in the search overlay. */
    if (act == ACT_QUIT) { st->quit = 1; return; }
    if (act == ACT_HELP) {
        struct ui_command_set commands = { .commands = search_commands, .count = sizeof search_commands / sizeof search_commands[0] };
        if (ui_command_help(&commands, _("Search keys")) == ACT_QUIT) st->quit = 1;
        st->dirty = 1;
        return;
    }

    /* Mode / punctuation, width, then active composition before normal editing. */
    const char *ime_notice = NULL;
    int taken = ime_action(key, &ime_notice), read_commit = taken;
    if (!taken) {
        if (ime_mode() == IME_MODE_CN && ime_width_key(key, mods)) {
            ime_notice = ime_toggle_width();
            taken = 1;
        } else if (ime_mode() != IME_MODE_RAW && key > 0) {
            taken = ime_process_key(key);
            read_commit = 1;
            ime_notice = NULL;
        }
    }
    if (read_commit) {
        const char *commit = ime_get_commit();
        if (commit && *commit && ui_edit_replace(&st->q, commit)) schedule_query(st, QUERY_EDIT);
    }
    if (taken) {
        if (ime_notice) base_copy_z(st->msg, sizeof st->msg, ime_notice);
        st->dirty = 1;
        return;
    }
    if (act == ACT_CANCEL) { search_do(st, SA_CLEAR, 1); return; }
    if (act == ACT_NEXT_FIELD || act == ACT_NEXT_TAB || act == ACT_PREV_FIELD || act == ACT_PREV_TAB) {
        int step = act == ACT_NEXT_FIELD || act == ACT_NEXT_TAB ? 1 : TAB_COUNT - 1;
        search_do(st, SA_SET_TAB, ((int)st->tab + step) % TAB_COUNT);
        return;
    }
    if (act == ACT_OPEN) { search_do(st, SA_OPEN_PARENT, 0); return; }

    /* Navigation and open in results list. */
    switch (key) {
    case K_UP: case K_DOWN: case K_PGUP: case K_PGDN: {
        int rows = screen_rows(), page = rows > 8 ? rows - 6 : 5;
        int step = key == K_UP || key == K_DOWN ? 1 : page;
        search_do(st, SA_MOVE_SEL, key == K_UP || key == K_PGUP ? -step : step);
        return;
    }
    case '\n':
        if (!(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META))) {
            search_do(st, SA_OPEN_SEL, 0);
            return;
        }
        break;
    }

    /* Query box text editing (UTF-8, cursor, Ctrl+A/U/K/W/C/X/V). */
    int edited = query_edit_key(&st->q, key, mods, act);
    if (edited == 2) schedule_query(st, QUERY_EDIT);
    else if (edited) st->dirty = 1;
}

/* --- Lifecycle --- */

static int request_line(const char *line, size_t len, void *arg)
{
    struct search_state *st = arg;
    return len == 5 && !memcmp(line, "close", len) ? (st->quit = 1) : 0;
}

static void search_state_init(struct search_state *st, const char *containers_dir)
{
    memset(st, 0, sizeof *st);
    ui_edit_init(&st->q, &query_spec, st->query, sizeof st->query, NULL);
    st->input = (struct base_lines){ .buf = st->inbuf, .cap = sizeof st->inbuf,
                                    .flags = BASE_LINES_LF | BASE_LINES_DROP,
                                    .line = daemon_line, .arg = st };
    st->requests = (struct base_lines){ .buf = st->request_buf, .cap = sizeof st->request_buf,
                                       .flags = BASE_LINES_LF | BASE_LINES_DROP,
                                       .line = request_line, .arg = st };
    st->sock_fd = st->req_fd = -1;
    st->tab = TAB_ALL;
    st->cursor_on = st->dirty = 1;
    st->blink_ms = base_monotonic_ms();
    struct passwd *pw = getpwuid(geteuid() == 0 ? (uid_t)1000 : geteuid());
    const char *home = pw && pw->pw_dir && pw->pw_dir[0] == '/' ? pw->pw_dir : getenv("HOME");
    if (home && home[0] == '/') base_copy_z(st->home_dir, sizeof st->home_dir, home);

    /* Load local catalog: built-in host programs, rc.conf program_*, and containers. */
    for (size_t i = 0; i < sizeof builtin_programs / sizeof builtin_programs[0]; i++) {
        struct app_entry e;
        memset(&e, 0, sizeof e);
        e.kind = APP_BUILTIN;
        snprintf(e.id, sizeof e.id, "%s", builtin_programs[i].id);
        snprintf(e.label, sizeof e.label, "%s", _(builtin_programs[i].label));
        snprintf(e.keywords, sizeof e.keywords, "%s", builtin_programs[i].keywords);
        e.has_window = builtin_programs[i].has_window;
        add_app_entry(st, &e);
    }
    base_programs_each(on_rc_program, st);
    const char *cdir = containers_dir;
    if (!cdir || !cdir[0]) {
        cdir = getenv("LOCACHY_CONTAINERS_CONF");
        if (!cdir || !cdir[0]) cdir = SEARCH_CONTAINERS_DIR;
    }
    if (base_presets_each(cdir, add_container, st) < 0) say("%s: cannot list presets: %s", cdir, strerror(errno));
    rebuild_view(st);
}

static void req_read_in(struct search_state *st)
{
    if (st->req_fd < 0) return;
    char buf[128];
    for (;;) {
        ssize_t n = read(st->req_fd, buf, sizeof buf);
        if (n > 0) { if (base_lines_feed(&st->requests, buf, (size_t)n) == 0) continue; return; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        close(st->req_fd);
        st->req_fd = -1;
        return;
    }
}

static void search_state_free(struct search_state *st)
{
    sock_close(st);
    if (st->req_fd >= 0) { close(st->req_fd); st->req_fd = -1; }
    free(st->daemon_hits);
    free(st->view);
    st->daemon_hits = st->view = NULL;
    st->daemon_count = st->daemon_cap = st->view_count = st->view_cap = 0;
}

static int search_tick(struct ui_app *app, void *arg)
{
    struct search_state *st = arg;
    if (st->quit) return UI_APP_EXIT;
    int64_t now = base_monotonic_ms();
    if (st->pending_at_ms && now >= st->pending_at_ms) schedule_query(st, QUERY_DUE);
    if (now - st->blink_ms >= SEARCH_BLINK_MS) {
        st->cursor_on = !st->cursor_on;
        st->blink_ms = now;
        st->dirty = 1;
    }
    int64_t next = st->blink_ms + SEARCH_BLINK_MS;
    if (st->pending_at_ms && st->pending_at_ms < next) next = st->pending_at_ms;
    app->timeout_ms = (int)(next > now ? next - now : 0);
    size_t n = 0;
    if (st->sock_fd >= 0) {
        short events = POLLIN;
        if (st->out_len) events |= POLLOUT;
        app->extra_fds[n++] = (struct pollfd){ .fd = st->sock_fd, .events = events };
    }
    if (st->req_fd >= 0) app->extra_fds[n++] = (struct pollfd){ .fd = st->req_fd, .events = POLLIN };
    app->nextra_fds = n;
    return st->dirty ? UI_APP_REDRAW : UI_APP_CONT;
}

static int search_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t n, void *arg)
{
    (void)app; (void)why;
    struct search_state *st = arg;
    for (size_t i = 0; i < n; i++) {
        short events = fds[i].revents;
        if (fds[i].fd == st->sock_fd) {
            if (events & (POLLOUT | POLLHUP | POLLERR)) sock_flush_out(st);
            if (events & (POLLIN | POLLHUP | POLLERR)) sock_read_in(st);
        } else if (fds[i].fd == st->req_fd && (events & (POLLIN | POLLHUP | POLLERR))) req_read_in(st);
    }
    return st->quit ? UI_APP_EXIT : UI_APP_CONT;
}

static int search_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    (void)app;
    struct search_state *st = arg;
    if (in->key == K_POINTER) handle_pointer(st);
    else handle_key(st, in->key, in->mods);
    return st->quit ? UI_APP_EXIT : st->dirty ? UI_APP_REDRAW : UI_APP_TAKEN;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    if (!screen_open(BASE_FONT)) {
        return 1;
    }
    keys_open();
    ime_init(NULL, NULL);
    ime_set_focus(1);
    screen_cursor(CURSOR_ARROW);

    static struct search_state st;
    search_state_init(&st, NULL);
    const char *req_env = getenv("LOCACHY_REQUEST_FD");
    if (req_env && req_env[0]) {
        char *end = NULL;
        long fd = strtol(req_env, &end, 10);
        int fl = end && !*end && fd >= 3 && fd <= 1023 ? fcntl((int)fd, F_GETFL) : -1;
        if (fl >= 0) {
            (void)fcntl((int)fd, F_SETFL, fl | O_NONBLOCK);
            (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC);
            st.req_fd = (int)fd;
        }
    }

    /* Probe daemon availability and index status non-blockingly at startup. */
    if (sock_connect_nb(&st) == 0 && argc <= 1) {
        memcpy(st.outbuf, "S\n", 2);
        st.out_off = 0;
        st.out_len = 2;
        st.probes = 1;
        sock_flush_out(&st);
        /* Not sent whole (still connecting): no probe; the first query connects anew. */
        if (st.out_len != 0) sock_close(&st);
    }

    /* Optional initial query passed as command-line arguments. */
    if (argc > 1) {
        for (int i = 1; i < argc; i++) {
            if (i > 1) ui_edit_replace(&st.q, " ");
            ui_edit_replace(&st.q, argv[i]);
        }
        schedule_query(&st, 1);
    }

    struct pollfd fds[2];
    ui_app_run(&(struct ui_app){ .custom_frame = 1, .extra_fds = fds, .arg = &st,
                                .on_frame = draw_search, .on_tick = search_tick,
                                .on_wake = search_wake, .on_input = search_input });

    int launched = st.launched;
    search_state_free(&st);
    ime_done();
    return launched ? 2 : 0;
}
