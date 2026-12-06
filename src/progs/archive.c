/*
 * archive: the archive manager, laid out and keyed as KDE's Ark is. The
 * archive's entries as a tree (Name, Size, Modified, Permissions, Owner);
 * archive-worker reads and writes the archives (archive-proto.h), as the
 * user in its sandbox: this program, root for the screen, parses none.
 *   Enter: preview (in view or edit, the framebuffer program for the type;
 *   a folder opens or closes)   o: open in its application
 *   O: open with...   Ctrl+E: extract...   Ctrl+Shift+E: extract all...
 *   Alt+A: add files...   Delete: remove from the archive   Alt+T: test
 *   integrity   Alt+Return: properties   Ctrl+N: new   Ctrl+O: open
 *   Ctrl+F /: find   F3, Shift+F3: the next, previous found   Space: mark
 *   Ctrl+A, Ctrl+Shift+A: mark all, none   Left/Right: close, open a folder
 *   Ctrl+Q: quit   Esc, q: the find text away   F1: these keys
 * The pointer: a click selects, a double click previews, the wheel
 * scrolls, the right button gives the menu, the toolbar's buttons click.
 * What the file manager asks for (Ark's command line, Dolphin's menu):
 *   archive --batch --autodestination --autosubfolder FILE...   Extract here
 *   archive --batch --dialog FILE                               Extract to...
 *   archive --add-to ARCHIVE --changetofirstpath FILE...        Compress to "NAME"
 *   archive --add --changetofirstpath FILE...                   Compress to...
 * Its status then: 0 done, 1 failed, 2 cancelled.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "session.h"
#include "archive-proto.h"
#include "files.h"
#include "textsel.h"
#include "ui-app.h"
#include "ui-form.h"
#include "wayland-backend.h"

/* Tests run a worker they built; never chosen at run time (archive is root). */
#ifdef ARCHIVE_WORKER_TEST_PATH
#define WORKER_PATH ARCHIVE_WORKER_TEST_PATH
#else
#define WORKER_PATH ARCHIVE_WORKER_PATH
#endif

#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT       theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT    theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM          theme_rgb(THEME_DIM, 0x808890)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9090)
#define MARK         theme_rgb(THEME_SELECTION, 0x2C4A68)
#define BAR_BG       theme_rgb(THEME_SURFACE, 0x1C2836)
#define HIT_COMMAND UI_APP_HIT_USER
#define HIT_JOB_CANCEL (UI_APP_HIT_USER + 1000)
#define MAX_WARNINGS 64

struct node {
    char *key;   /* its path as the worker said it, escaped: given back to it */
    char *name;  /* the last part of it, to show */
    char *user, *group, *link;
    char type;   /* d f l h o */
    long long size;
    time_t mtime;
    unsigned mode;
    int enc, implicit; /* encrypted; a folder only its entries' paths have */
    int parent, first, next, kids, open, marked, match;
};

static struct node *nodes; /* nodes[0]: the archive's top */
static int nnodes, node_cap;
static int *hash;           /* open addressing: key -> node + 1 */
static size_t hash_cap;
static int *rows, *depth, nrows, row_cap, sel, top;

static struct {
    char path[PATH_MAX];
    char format[128], filters[128], backend[16], stem[NAME_MAX + 1];
    int headers, readonly, volumes, files, dirs, encrypted;
    long long bytes, packed;
    char password[1024];
    int have_password;
} arc;

static char filter[128], msg[600], user_home[PATH_MAX];
static int msg_error, quit, preview_seq;
static uid_t user_uid = ARCHIVE_USER;
static gid_t user_gid = ARCHIVE_USER;

__attribute__((format(printf, 2, 3)))
static void report(int error, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    msg_error = error;
}

/* snprintf where what is cut is only cut: text to show, and names and paths
 * whose lengths the kernel and the worker limit anyway. -1 if it was. */
__attribute__((format(printf, 3, 4)))
static int cut_fmt(char *out, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, size, fmt, ap);
    va_end(ap);
    return n < 0 || (size_t)n >= size ? -1 : 0;
}

static void as_user(int on) { setfsgid(on ? user_gid : 0); setfsuid(on ? user_uid : 0); }


static void mode_text(const struct node *n, char *out)
{
    static const char bits[] = "rwxrwxrwx";
    out[0] = n->type == 'd' ? 'd' : n->type == 'l' ? 'l' : '-';
    for (int i = 0; i < 9; i++) out[1 + i] = (n->mode >> (8 - i)) & 1 ? bits[i] : '-';
    out[10] = '\0';
}

/* ---- The tree ---- */

static size_t key_hash(const char *k)
{
    return base_fnv1a(UINT64_C(1469598103934665603), k, strlen(k));
}

static int find_node(const char *key)
{
    if (!hash_cap) return -1;
    for (size_t i = key_hash(key) & (hash_cap - 1);; i = (i + 1) & (hash_cap - 1)) {
        if (!hash[i]) return -1;
        if (strcmp(nodes[hash[i] - 1].key, key) == 0) return hash[i] - 1;
    }
}

static void hash_put(int n)
{
    if ((size_t)(nnodes + 1) * 2 >= hash_cap) {
        size_t cap = hash_cap ? hash_cap * 2 : 1024;
        int *h = calloc(cap, sizeof *h);
        if (!h) return;
        free(hash);
        hash = h;
        hash_cap = cap;
        for (int i = 0; i < nnodes; i++) {
            if (i == n) continue;
            size_t k = key_hash(nodes[i].key) & (cap - 1);
            while (hash[k]) k = (k + 1) & (cap - 1);
            hash[k] = i + 1;
        }
    }
    size_t k = key_hash(nodes[n].key) & (hash_cap - 1);
    while (hash[k]) k = (k + 1) & (hash_cap - 1);
    hash[k] = n + 1;
}

static void free_tree(void)
{
    for (int i = 0; i < nnodes; i++) {
        free(nodes[i].key);
        free(nodes[i].name);
        free(nodes[i].user);
        free(nodes[i].group);
        free(nodes[i].link);
    }
    free(hash);
    hash = NULL;
    hash_cap = 0;
    nnodes = nrows = sel = top = 0;
}

static int new_node(const char *key, int parent)
{
    if (nnodes == node_cap) {
        int cap = node_cap ? node_cap * 2 : 1024;
        struct node *n = realloc(nodes, (size_t)cap * sizeof *n);
        if (!n) return -1;
        nodes = n;
        node_cap = cap;
    }
    struct node *n = &nodes[nnodes];
    char name[NAME_MAX * 4 + 1];
    memset(n, 0, sizeof *n);
    archive_display(archive_base_name(key), name, sizeof name);
    n->key = strdup(key);
    n->name = strdup(name);
    n->parent = parent;
    n->first = n->next = -1;
    n->type = 'd';
    n->implicit = 1;
    if (!n->key || !n->name) return -1;
    if (parent >= 0) {
        n->next = nodes[parent].first;
        nodes[parent].first = nnodes;
        nodes[parent].kids++;
    }
    hash_put(nnodes);
    return nnodes++;
}

/* The node of key, with the folders above it (made as needed). */
static int node_at(const char *key)
{
    int n = find_node(key);
    if (n >= 0) return n;
    const char *slash = strrchr(key, '/');
    int parent = 0;
    if (slash) {
        char up[PATH_MAX];
        snprintf(up, sizeof up, "%.*s", (int)(slash - key), key);
        parent = node_at(up);
        if (parent < 0) return -1;
    }
    return new_node(key, parent);
}

static void start_tree(void)
{
    free_tree();
    new_node("", -1);
    nodes[0].open = 1;
}

static int by_kind_name(const void *a, const void *b)
{
    const struct node *x = &nodes[*(const int *)a], *y = &nodes[*(const int *)b];
    if ((x->type == 'd') != (y->type == 'd')) return x->type == 'd' ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

/* Each folder's entries in Ark's order: folders first, by name. */
static void sort_tree(void)
{
    int *kids = NULL, cap = 0;
    for (int p = 0; p < nnodes; p++) {
        if (nodes[p].kids < 2) continue;
        if (nodes[p].kids > cap) {
            int *k = realloc(kids, (size_t)nodes[p].kids * sizeof *k);
            if (!k) break;
            kids = k;
            cap = nodes[p].kids;
        }
        int n = 0;
        for (int c = nodes[p].first; c >= 0; c = nodes[c].next) kids[n++] = c;
        qsort(kids, (size_t)n, sizeof *kids, by_kind_name);
        nodes[p].first = kids[0];
        for (int i = 0; i < n; i++) nodes[kids[i]].next = i + 1 < n ? kids[i + 1] : -1;
    }
    free(kids);
}


static void add_row(int n, int d)
{
    if (nrows == row_cap) {
        int cap = row_cap ? row_cap * 2 : 1024;
        int *r = realloc(rows, (size_t)cap * sizeof *r);
        if (!r) return;
        rows = r;
        int *dp = realloc(depth, (size_t)cap * sizeof *dp);
        if (!dp) return;
        depth = dp;
        row_cap = cap;
    }
    rows[nrows] = n;
    depth[nrows++] = d;
}

static void add_rows(int parent, int d)
{
    for (int c = nodes[parent].first; c >= 0; c = nodes[c].next) {
        if (filter[0] && !nodes[c].match) continue;
        add_row(c, d);
        if (nodes[c].type == 'd' && (nodes[c].open || filter[0])) add_rows(c, d + 1);
    }
}

/* The rows shown: open folders' entries; with a find text, what has it in
 * its name and the folders down to it (Ark's filter). keep: the node to
 * stay selected (-1: the one selected now). */
static void build_rows(int keep)
{
    int was = keep >= 0 ? keep : sel < nrows ? rows[sel] : -1;
    if (filter[0]) {
        for (int i = 0; i < nnodes; i++) nodes[i].match = 0;
        for (int i = nnodes - 1; i > 0; i--) {
            if (str_find_ci(nodes[i].name, filter)) nodes[i].match = 1;
            if (nodes[i].match) nodes[nodes[i].parent].match = 1;
        }
    }
    nrows = 0;
    add_rows(0, 0);
    sel = 0;
    for (int i = 0; i < nrows; i++) {
        if (rows[i] == was) sel = i;
    }
}

/* ---- The worker ---- */

struct worker_launch { char *const *argv, *const *env; uid_t uid; gid_t gid; };

/* The shared launcher handles the session and FDs. A fresh empty network
 * namespace (not an existing namespace fd) is created before dropping IDs. */
static int worker_entry(void *arg)
{
    const struct worker_launch *w = arg;
    if (geteuid() == 0 && (unshare(CLONE_NEWNET) < 0 || base_sandbox_drop(w->uid, w->gid, 0) < 0)) return 127;
    if (chdir(user_home) < 0) return 127;
    execve(WORKER_PATH, w->argv, w->env);
    return 127;
}

/* What one run of the worker ended with. */
struct job {
    int status;
    char error[512], done[PATH_MAX], hashes[3][160];
    char warnings[MAX_WARNINGS][300];
    int nwarnings, more_warnings;
    long long bytes;      /* progress: what the worker has read or written */
    long long total;      /* what it will read or write, when known; 0: not (no percentage) */
    char at[PATH_MAX];
    const char *title;
    void (*on_entry)(char **f, int n);
    int quiet;            /* nothing shown */
};

static int edit_text(const char *label, char *text, size_t size, int masked);
static void ask_exists(const char *path, int dir, char *answer, size_t size);
static void help_screen(void *arg);

static void draw_job(const struct job *j)
{
    int cols = screen_cols(), r = screen_rows() / 2 - 1;
    char line[64], at[PATH_MAX];
    screen_fill(0, 0, cols, screen_rows(), BG);
    ui_hits_clear();
    screen_bar(_("archive"), NULL);
    screen_text(2, r, j->title, ACCENT_TEXT, BG);
    if (j->bytes > 0 && j->total > 0) {
        int pct = base_clamp((int)(j->bytes * 100 / j->total), 0, 100), w = cols - 12;
        screen_fill(2, r + 1, w, 1, BAR_BG);
        screen_fill(2, r + 1, w * pct / 100, 1, ACCENT);
        snprintf(line, sizeof line, "%3d%%", pct);
        screen_text(w + 3, r + 1, line, FG, BG);
    } else if (j->bytes > 0) {
        /* The total is not known (adding, compressing): what is done, no percentage. */
        char size[32];
        text_human_size(j->bytes, size, sizeof size);
        /* TRANSLATORS: %s is a size, such as "3.2 MiB"; "so far" means until now. */
        snprintf(line, sizeof line, _("%s so far"), size);
        screen_text(2, r + 1, line, DIM, BG);
    }
    archive_display(j->at, at, sizeof at);
    screen_text(2, r + 2, at, DIM, BG);
    /* TRANSLATORS: Esc is the key; keep it. */
    ui_button(2, r + 4, _("Esc: cancel"), HIT_JOB_CANCEL);
    screen_flush();
}

/* A question the worker asked: the answer line written to it. */
static void answer_question(char **f, int n, int to)
{
    char line[sizeof arc.password + 8], path[PATH_MAX];
    if (n >= 2 && strcmp(f[1], "password") == 0) {
        int again = n >= 3 && strcmp(f[2], "again") == 0;
        if (!again && arc.have_password) {
            snprintf(line, sizeof line, "p%s\n", arc.password);
        } else {
            char pw[sizeof arc.password] = "", label[NAME_MAX * 4 + 64];
            snprintf(label, sizeof label, again ? _("Wrong password. Password for %s:") : _("Password for %s:"),
                     archive_base_name(arc.path));
            if (edit_text(label, pw, sizeof pw, 1) && pw[0]) {
                snprintf(arc.password, sizeof arc.password, "%s", pw);
                arc.have_password = 1;
                snprintf(line, sizeof line, "p%s\n", pw);
            } else {
                arc.have_password = 0;
                snprintf(line, sizeof line, "c\n");
            }
            explicit_bzero(pw, sizeof pw);
        }
    } else if (n >= 4 && strcmp(f[1], "exists") == 0) {
        char a[NAME_MAX * 4 + 2];
        archive_display(f[2], path, sizeof path);
        ask_exists(path, f[3][0] == '1', a, sizeof a);
        snprintf(line, sizeof line, "%s\n", a);
    } else {
        snprintf(line, sizeof line, "c\n");
    }
    if (base_packet_send(to, line, strlen(line), NULL, 0, MSG_DONTWAIT) < 0) shutdown(to, SHUT_WR);
    explicit_bzero(line, sizeof line);
}

struct worker_output { struct job *job; int to; };

static int take_message(const char *line, size_t len, void *arg)
{
    struct worker_output *out = arg;
    struct job *j = out->job;
    char *f[16];
    /* base_lines supplies the writable, NUL-terminated record buffer. */
    if (memchr(line, '\0', len)) return 0;
    int n = base_split_tsv((char *)line, f, 16);
    if (!n) return 0;
    char type = f[0][0];
    if (type == 'E' && j->on_entry && n >= 10) {
        j->on_entry(f, n);
    } else if (type == 'F' && n >= 9) {
        archive_display(f[1], arc.format, sizeof arc.format);
        archive_display(f[2], arc.filters, sizeof arc.filters);
        archive_display(f[3], arc.backend, sizeof arc.backend);
        arc.headers = f[4][0] == '1';
        arc.readonly = f[5][0] == '1';
        arc.volumes = atoi(f[6]);
        arc.packed = atoll(f[7]);
        archive_display(f[8], arc.stem, sizeof arc.stem);
    } else if (type == 'P' && n >= 3) {
        j->bytes = atoll(f[1]);
        snprintf(j->at, sizeof j->at, "%s", f[2]);
    } else if (type == 'Q') {
        answer_question(f, n, out->to);
    } else if (type == 'W' && n >= 3) {
        if (j->nwarnings < MAX_WARNINGS) {
            char p[PATH_MAX], why[256];
            archive_display(f[1], p, sizeof p);
            archive_display(f[2], why, sizeof why);
            cut_fmt(j->warnings[j->nwarnings++], sizeof j->warnings[0], "%s%s%s", p, p[0] ? ": " : "", why);
        } else {
            j->more_warnings++;
        }
    } else if (type == 'D' && n >= 2) {
        snprintf(j->done, sizeof j->done, "%s", f[1]);
        archive_unescape(j->done);
    } else if (type == 'H' && n >= 4) {
        for (int i = 0; i < 3; i++) archive_display(f[1 + i], j->hashes[i], sizeof j->hashes[i]);
    } else if (type == 'X' && n >= 2) {
        archive_display(f[1], j->error, sizeof j->error);
    }
    return 0;
}

static int worker_feed(const void *data, size_t size, void *arg)
{
    return base_lines_feed(arg, data, size);
}

/* archive-worker ARGS, showing title and its progress meanwhile (Esc
 * cancels), answering what it asks; first: a line it reads first. Its
 * status (WORKER_*), what it said in j. */
static int run_worker(struct job *j, const char *title, char *const args[], const char *first)
{
    char *argv[512];
    int n = 0, answer[2];
    argv[n++] = "archive-worker";
    for (int i = 0; args[i] && n < 511; i++) argv[n++] = args[i];
    argv[n] = NULL;
    void (*on_entry)(char **, int) = j->on_entry;
    int quiet = j->quiet;
    long long total = j->total;
    memset(j, 0, sizeof *j);
    j->on_entry = on_entry;
    j->quiet = quiet;
    j->total = total;
    j->title = title;
    struct passwd *pw = getpwuid(user_uid);
    if (!pw || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, answer) < 0) {
        snprintf(j->error, sizeof j->error, _("Cannot start archive-worker: %s."), strerror(pw ? errno : ENOENT));
        return j->status = WORKER_FAILED;
    }
    char env_home[PATH_MAX + 8], env_user[264];
    snprintf(env_home, sizeof env_home, "HOME=%s", user_home);
    snprintf(env_user, sizeof env_user, "USER=%s", pw->pw_name);
    char *const env[] = { env_home, env_user, "LANG=C.UTF-8", "PATH=/usr/bin", NULL };
    struct worker_launch launch = { argv, env, pw->pw_uid, pw->pw_gid };
    struct worker_output output = { j, answer[0] };
    static char buf[ARCHIVE_LINE * 2];
    struct base_lines lines = { .buf = buf, .cap = sizeof buf, .flags = BASE_LINES_LF | BASE_LINES_DROP,
                               .line = take_message, .arg = &output };
    struct base_child child;
    sigset_t none;
    sigemptyset(&none);
    int rc = base_child_start(&child, &(struct base_child_spec){
        .entry = worker_entry, .entry_arg = &launch, .mask = &none,
        .map = &(struct base_fd_map){ answer[1], STDIN_FILENO }, .nmaps = 1,
        .sandbox = &(struct base_child_sandbox){ .flags = BASE_SANDBOX_NNP },
        .flags = BASE_CHILD_SESSION | BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL,
        .out = { .feed = worker_feed, .arg = &lines }, .grace_ms = 2000,
    });
    int error = errno;
    close(answer[1]);
    if (rc < 0) {
        close(answer[0]);
        snprintf(j->error, sizeof j->error, _("Cannot start archive-worker: %s."), strerror(error));
        return j->status = WORKER_FAILED;
    }
    if (first) {
        char line[sizeof arc.password + 2];
        snprintf(line, sizeof line, "%s\n", first);
        if (base_packet_send(answer[0], line, strlen(line), NULL, 0, MSG_DONTWAIT) < 0) base_child_terminate(&child);
        explicit_bzero(line, sizeof line);
    }
    int64_t shown = -200;
    int cancelled = 0;
    do {
        int64_t now = base_monotonic_ms();
        if (!j->quiet && now - shown >= 200) {
            draw_job(j);
            shown = now;
        }
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        int timeout;
        size_t count = base_child_pollfds(&child, fds, &timeout);
        int key = key_poll_many(fds, count, timeout), mods = keys_modifiers();
        if (!j->quiet && (key == K_SHOWN || key == K_REPAINT)) draw_job(j);
        struct ui_input input = ui_input_decode(key, mods, 0);
        int act = !j->quiet && input.pointer.hit == HIT_JOB_CANCEL &&
                  (input.pointer_kind == UI_POINTER_CLICK || input.pointer_kind == UI_POINTER_DOUBLE)
                  ? ACT_CANCEL : input.action;
        if (act == ACT_CANCEL || act == ACT_QUIT) {
            if (key == K_CLOSE) key_close_kept();
            /* TRANSLATORS: the question when Esc (or Ctrl+Q) is pressed while the archive is worked on. */
            if (ui_ask_yes_run(&(struct ui_yes_spec){ .title = _("Cancel it?"), .on_help = help_screen,
                                                     .quit_flag = &quit }) == 1) {
                cancelled = 1;
                shutdown(answer[0], SHUT_WR);
                base_child_terminate(&child);
                if (act == ACT_QUIT) quit = 1; /* then the program leaves */
            }
            if (!j->quiet) draw_job(j);
        }
        rc = base_child_step(&child, fds, count);
    } while (!rc);
    error = errno;
    close(answer[0]);
    base_child_close(&child);
    int st = child.status;
    j->status = cancelled ? WORKER_CANCELLED : rc > 0 && WIFEXITED(st) && WEXITSTATUS(st) <= WORKER_NO_PASSWORD
                ? WEXITSTATUS(st) : WORKER_FAILED;
    if (rc < 0 && !j->error[0] && !cancelled)
        snprintf(j->error, sizeof j->error, _("archive-worker: %s."), strerror(error));
    if (j->status == WORKER_FAILED && !j->error[0]) {
        snprintf(j->error, sizeof j->error, _("archive-worker stopped (status %d)."),
                 WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    }
    if (j->status == WORKER_NO_PASSWORD) arc.have_password = 0;
    return j->status;
}

/* ---- Lines typed, questions ---- */

/* F1's own keys (ui_help adds the common bindings). */
static const struct ui_help_line archive_keys[] = {
    { "Up, Down, PgUp, PgDn, Home, End", N_("Choose an entry") },
    { "Left, Right", N_("Close a folder, or go to the one it is in; open a folder") },
    { "Enter", N_("Preview the entry (in view or edit); a folder opens or closes") },
    { "o, O", N_("Open in its application; open with...") },
    { "Space", N_("Mark the entry") },
    { "Ctrl+A, Ctrl+Shift+A", N_("Mark all; mark none") },
    { "Ctrl+E, Ctrl+Shift+E", N_("Extract the marked (or the selected); extract all") },
    { "Alt+A", N_("Add files to the archive") },
    { "Delete", N_("Remove the marked (or the selected) from the archive") },
    { "Alt+T", N_("Test the archive's integrity") },
    { "Alt+Enter", N_("The archive's properties") },
    { "Ctrl+N, Ctrl+O", N_("A new archive; open another") },
    { "Ctrl+F, /", N_("Find (the entries whose names have the text)") },
    { "F3, Shift+F3", N_("The next or previous found") },
    { "Esc, q", N_("The find text away") },
    { "Shift+F10", N_("The entry's menu") },
    { "Tab, Shift+Tab", N_("A dialog's next or previous line") },
    { "y, n", N_("A question: y yes; n, Esc or Enter no") },
    { "Ctrl+A, Home, End", N_("In a line you type: select all, the start, the end") },
    { "Ctrl+W, Ctrl+U, Ctrl+K", N_("In a line you type: delete the word before the cursor, to the start, to the end") },
    { NULL, NULL },
};

/* F1 over the screen; Ctrl+Q or the window's close there quits. */
static void help_screen(void *arg)
{
    (void)arg;
    if (ui_help(_("Archive keys"), archive_keys) == ACT_QUIT) quit = 1;
}

/* A screen that any key leaves (not home's key); Ctrl+Q and the window's
 * close leave the program too. */
static int any_key(void)
{
    int key;
    for (;;) {
        key = key_get();
        if (key == K_ACT_HOME) continue;
        if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (e && textsel_pointer_copy(e, e->row >= 2 && e->row < screen_rows() - 1, NULL, NULL)) return 1;
            if (!e || e->cancelled || !e->pressed || e->button != BTN_LEFT) continue;
        }
        if (key_action(key, keys_modifiers()) == ACT_COPY) {
            char *text = textsel_get();
            if (text) {
                textsel_copy(0, text, msg, sizeof msg);
                free(text);
                return 1;
            }
        }
        break;
    }
    if (key_action(key, keys_modifiers()) == ACT_QUIT) quit = 1;
    return key == K_SHOWN || key == K_REPAINT; /* the caller redraws its own screen */
}

/* A line typed at the bottom, after label; masked: shown as stars. 1 with
 * Enter, 0 with Esc (Ctrl+Q and the window's close too: quit). */
static int edit_text(const char *label, char *text, size_t size, int masked)
{
    int r = ui_prompt_line(&(struct ui_prompt){
        .title = label,
        .line_flags = UI_LINE_SLASH_WORD | (masked ? UI_LINE_HIDDEN : 0),
        .on_help = help_screen,
    }, text, size);
    if (r == UI_FORM_QUIT) { quit = 1; return 0; }
    return r == 1;
}

/* Ark's overwrite question: the worker's answer in answer. */
static void ask_exists(const char *path, int dir, char *answer, size_t size)
{
    char line[PATH_MAX + 200];
    snprintf(line, sizeof line, dir ? _("%s is there and not a folder.") : _("%s is there already."), path);
    /* TRANSLATORS: the letters and Esc are keys; keep them. */
    const char *btns[6];
    int keys[6], n = 0;
    btns[n] = _("o: overwrite"); keys[n++] = 'o';
    btns[n] = _("O: all");       keys[n++] = 'O';
    btns[n] = _("s: skip");      keys[n++] = 's';
    btns[n] = _("S: all");       keys[n++] = 'S';
    if (!dir) { btns[n] = _("r: rename"); keys[n++] = 'r'; }
    btns[n] = _("Esc: cancel");  keys[n++] = 27;
    for (;;) {
        int r = ui_ask_buttons_run(&(struct ui_buttons){
            .title = line, .buttons = btns, .n = n, .def = n - 1, .cancel = n - 1,
            .keys = keys, .on_help = help_screen,
        });
        if (r == UI_FORM_QUIT) quit = 1;
        if (r < 0 || r >= n || keys[r] == 27) break;
        char name[NAME_MAX + 1] = "";
        if (keys[r] == 'r') {
            cut_fmt(name, sizeof name, "%s", archive_base_name(path));
            if (!edit_text(_("Another name:"), name, sizeof name, 0) || !name[0] || strchr(name, '/')) {
                if (quit) break;
                continue;
            }
        }
        snprintf(answer, size, "%c%s", keys[r], name);
        return;
    }
    snprintf(answer, size, "c");
}


/* The properties and worker diagnostics share the selectable detail screen.
 * Keep each row's original inset and leave room for the warning overflow line. */
static void show_details(const char *title, const struct ui_kv_row *kv, int n, const struct job *j)
{
    textsel_clear();
    do {
        int cols = screen_cols(), rows_n = screen_rows();
        screen_fill(0, 0, cols, rows_n, BG);
        ui_hits_clear();
        textsel_frame();
        screen_bar(_("archive"), NULL);
        screen_text(1, 1, title, j ? ERROR : ACCENT_TEXT, BG);
        if (j) {
            char line[PATH_MAX];
            if (j->error[0]) {
                ui_fit(line, sizeof line, j->error, cols - 2, 1);
                textsel_put(1, 2, line, ERROR, BG);
            }
            int r = 4;
            for (int i = 0; i < j->nwarnings && r < rows_n - 2; i++, r++) {
                ui_fit(line, sizeof line, j->warnings[i], cols - 4, 1);
                textsel_put(3, r, line, FG, BG);
            }
            if (j->more_warnings) {
                snprintf(line, sizeof line, P_("and %d more", "and %d more", j->more_warnings), j->more_warnings);
                textsel_put(3, r, line, DIM, BG);
            }
        } else {
            int r = 3;
            for (int i = 0; i < n && r < rows_n - 1; i++) {
                if (!kv[i].value) continue;
                struct ui_kv_row line = kv[i];
                line.key_width = 24; line.indent = line.right_pad = 2;
                ui_kv_draw(&line, (struct ui_rect){ 0, r++, cols, 1 }, FG, BG, textsel_put);
            }
        }
        textsel_draw(ON_ACCENT, ACCENT);
        screen_text(1, rows_n - 1, _("Any key: back"), DIM, BG);
        screen_flush();
    } while (any_key());
}

/* Report any warnings emitted by a job that still exited WORKER_DONE. */
static int report_done_warnings(const struct job *j, const char *what)
{
    int nw = j->nwarnings + j->more_warnings;
    if (nw > 0) show_details(what, NULL, 0, j);
    return nw;
}

/* ---- The archive ---- */

static void on_entry(char **f, int n)
{
    (void)n;
    if (strcmp(f[1], ".") == 0 || !f[1][0]) return;
    int i = node_at(f[1]);
    if (i <= 0) return;
    struct node *e = &nodes[i];
    char text[PATH_MAX];
    if (!e->implicit) return; /* the same path twice: the first one */
    e->implicit = 0;
    e->type = strchr("dflho", f[2][0]) ? f[2][0] : 'o';
    e->size = atoll(f[3]);
    e->mtime = (time_t)atoll(f[4]);
    e->mode = (unsigned)strtoul(f[5], NULL, 8);
    archive_display(f[6], text, sizeof text);
    e->user = strdup(text);
    archive_display(f[7], text, sizeof text);
    e->group = strdup(text);
    archive_display(f[8], text, sizeof text);
    e->link = strdup(text);
    e->enc = f[9][0] == '1';
    if (e->type == 'd') arc.dirs++;
    else arc.files++;
    arc.bytes += e->type == 'd' ? 0 : e->size;
    arc.encrypted |= e->enc;
}

/* The archive at path, read again: its tree, what it is. 0, or -1 (said). */
static int load_archive(const char *where)
{
    struct job j = { .on_entry = on_entry };
    char title[PATH_MAX + 32], keep[PATH_MAX] = "", path[PATH_MAX];
    char **was_open = NULL;
    int nopen = 0;
    snprintf(path, sizeof path, "%s", where);
    if (strcmp(path, arc.path) != 0) {
        explicit_bzero(arc.password, sizeof arc.password);
        arc.have_password = 0;
    } else {
        /* The same archive again (after adding or removing): as it was shown. */
        if (sel < nrows) snprintf(keep, sizeof keep, "%s", nodes[rows[sel]].key);
        was_open = calloc((size_t)nnodes + 1, sizeof *was_open);
        for (int i = 1; was_open && i < nnodes; i++) {
            if (nodes[i].open) was_open[nopen++] = strdup(nodes[i].key);
        }
    }
    snprintf(arc.path, sizeof arc.path, "%s", path);
    arc.files = arc.dirs = arc.encrypted = 0;
    arc.bytes = 0;
    arc.format[0] = '\0';
    start_tree();
    snprintf(title, sizeof title, _("Loading %s..."), archive_base_name(path));
    char *args[] = { "list", arc.path, NULL };
    if (run_worker(&j, title, args, NULL) != WORKER_DONE) {
        report(1, "%s: %s", archive_base_name(path), j.status == WORKER_NO_PASSWORD ? _("no password: not opened.") : j.error);
        for (int i = 0; i < nopen; i++) free(was_open[i]);
        free(was_open);
        start_tree();
        return -1;
    }
    sort_tree();
    for (int i = 0; i < nopen; i++) {
        int n = was_open[i] ? find_node(was_open[i]) : -1;
        if (n > 0) nodes[n].open = 1;
        free(was_open[i]);
    }
    free(was_open);
    build_rows(keep[0] ? find_node(keep) : -1);
    int nw = report_done_warnings(&j, _("Opened with warnings."));
    if (nw > 0) report(1, P_("Opened with %d warning.", "Opened with %d warnings.", nw), nw);
    else report(0, "%s", "");
    return 0;
}

/* ---- Drawing ---- */

enum archive_cmd {
    ARC_OPEN = 1, ARC_NEW, ARC_PREVIEW, ARC_EXTERNAL, ARC_OPEN_WITH, ARC_EXTRACT, ARC_EXTRACT_ALL,
    ARC_ADD, ARC_REMOVE, ARC_TEST, ARC_PROPERTIES, ARC_FIND, ARC_FIND_NEXT, ARC_FIND_PREV,
    ARC_MARK_ALL, ARC_MARK_NONE, ARC_MARK, ARC_LEFT, ARC_RIGHT,
};

static int invoke_command(int id, void *arg);
static unsigned entry_menu_state(int id, void *menu)
{
    if (!menu) return 0;
    if (id == ARC_ADD || id == ARC_REMOVE) return arc.readonly ? UI_CMD_HIDDEN : 0;
    return sel >= nrows || nodes[rows[sel]].type == 'd' ? UI_CMD_HIDDEN : 0;
}

static const struct ui_command commands[] = {
#define CHORD(...) .chords = (const struct ui_chord[]){ __VA_ARGS__ }, \
    .nchords = sizeof((const struct ui_chord[]){ __VA_ARGS__ }) / sizeof(struct ui_chord)
    { .id = ARC_OPEN, .action = ACT_OPEN, .projections = UI_CMD_TOOLBAR, .name = N_("Open") },
    { .id = ARC_NEW, .action = ACT_NEW, .projections = UI_CMD_TOOLBAR, .name = N_("New") },
    { .id = ARC_PREVIEW, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Preview"),
      .state = entry_menu_state, CHORD({ '\n', 0 }, { '\n', KEYS_SHIFT }) },
    { .id = ARC_EXTERNAL, .projections = UI_CMD_MENU, .name = N_("Open in External Application"),
      .state = entry_menu_state, CHORD({ 'o', 0 }) },
    { .id = ARC_OPEN_WITH, .projections = UI_CMD_MENU, .name = N_("Open With..."),
      .state = entry_menu_state, CHORD({ 'O', 0 }, { 'O', KEYS_SHIFT }) },
    { .id = ARC_EXTRACT, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Extract..."),
      CHORD({ 'e' & 0x1F, KEYS_CTRL }) },
    { .id = ARC_EXTRACT_ALL, .projections = UI_CMD_MENU, .name = N_("Extract All..."),
      CHORD({ 'e' & 0x1F, KEYS_CTRL | KEYS_SHIFT }) },
    { .id = ARC_ADD, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Add Files..."), .state = entry_menu_state,
      CHORD({ 'a', KEYS_ALT }, { 'A', KEYS_ALT }, { 'a', KEYS_ALT | KEYS_SHIFT }, { 'A', KEYS_ALT | KEYS_SHIFT }) },
    { .id = ARC_REMOVE, .action = ACT_DELETE, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR,
      .name = N_("Remove from Archive"), .state = entry_menu_state },
    { .id = ARC_REMOVE, .action = ACT_DELETE_PERMANENT },
    { .id = ARC_TEST, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Test Integrity"),
      CHORD({ 't', KEYS_ALT }, { 'T', KEYS_ALT }, { 't', KEYS_ALT | KEYS_SHIFT }, { 'T', KEYS_ALT | KEYS_SHIFT }) },
    { .id = ARC_PROPERTIES, .action = ACT_PROPERTIES, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Properties") },
    { .id = ARC_FIND, .action = ACT_FIND, CHORD({ '/', 0 }, { '/', KEYS_SHIFT }) },
    { .id = ARC_FIND_NEXT, .action = ACT_FIND_NEXT },
    { .id = ARC_FIND_PREV, .action = ACT_FIND_PREV },
    { .id = ARC_MARK_ALL, .action = ACT_SELECT_ALL },
    { .id = ARC_MARK_NONE, .action = ACT_DESELECT },
    { .id = ARC_MARK, CHORD({ ' ', 0 }, { ' ', KEYS_SHIFT }) },
    { .id = ARC_LEFT, CHORD({ K_LEFT, 0 }, { K_LEFT, KEYS_SHIFT }) },
    { .id = ARC_RIGHT, CHORD({ K_RIGHT, 0 }, { K_RIGHT, KEYS_SHIFT }) },
#undef CHORD
};

static const struct ui_command_set archive_commands = {
    .commands = commands, .count = sizeof commands / sizeof *commands, .invoke = invoke_command,
};

/* The columns' widths: Name takes what the others leave. */
static void columns(int *name, int *size, int *mtime, int *perm, int *owner)
{
    int cols = screen_cols();
    *size = 11;
    *mtime = 17;
    *perm = cols >= 80 ? 11 : 0;
    *owner = cols >= 110 ? 18 : 0;
    *name = cols - 1 - *size - *mtime - *perm - *owner;
}

static void draw_header(struct ui_rect area, void *arg)
{
    (void)arg;
    int cols = area.cols, wn, ws, wm, wp, wo;
    char line[PATH_MAX + 256], name[PATH_MAX];
    screen_fill(area.col, area.row, cols, 1, BAR_BG);
    ui_command_draw(&archive_commands, UI_CMD_TOOLBAR, (struct ui_rect){ 1, area.row, cols - 1, 1 }, HIT_COMMAND);
    if (arc.path[0]) {
        cut_fmt(line, sizeof line, "%s   %s%s%s%s%s", archive_base_name(arc.path), arc.format,
                arc.filters[0] ? ", " : "", arc.filters, arc.readonly ? _("   read-only") : "",
                arc.encrypted || arc.headers ? _("   encrypted") : "");
    } else {
        snprintf(line, sizeof line, "%s", _("No archive: Ctrl+O opens one, Ctrl+N makes a new one."));
    }
    ui_fit(name, sizeof name, line, cols - 2, 1);
    screen_text(1, area.row + 1, name, ACCENT_TEXT, BG);
    if (filter[0]) {
        snprintf(line, sizeof line, _("Find: %s"), filter);
        screen_text(cols - ui_cells(line) - 1 > 0 ? cols - ui_cells(line) - 1 : 0, area.row + 1, line, ON_ACCENT, ACCENT);
    }
    columns(&wn, &ws, &wm, &wp, &wo);
    screen_fill(area.col, area.row + 2, cols, 1, BAR_BG);
    screen_text(1, area.row + 2, _("Name"), DIM, BAR_BG);
    snprintf(line, sizeof line, "%*s", ws - 1, _("Size"));
    screen_text(1 + wn, area.row + 2, line, DIM, BAR_BG);
    screen_text(2 + wn + ws, area.row + 2, _("Modified"), DIM, BAR_BG);
    if (wp) screen_text(1 + wn + ws + wm, area.row + 2, _("Permissions"), DIM, BAR_BG);
    if (wo) screen_text(1 + wn + ws + wm + wp, area.row + 2, _("Owner"), DIM, BAR_BG);
}

static void draw_row(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused;
    (void)arg;
    const struct node *e = &nodes[rows[i]];
    int r = area.row, wn, ws, wm, wp, wo;
    char cell[PATH_MAX], text[PATH_MAX], tm[32], perm[16];
    uint32_t bg = selected ? ACCENT : e->marked ? MARK : BG;
    uint32_t fg = selected ? ON_ACCENT : e->implicit ? DIM : FG;
    columns(&wn, &ws, &wm, &wp, &wo);
    screen_fill(area.col, r, area.cols, 1, bg);
    snprintf(text, sizeof text, "%*s%s%s%s", depth[i] * 2, "",
             e->type == 'd' ? (e->open || filter[0] ? "- " : "+ ") : "  ", e->name, e->enc ? " *" : "");
    ui_fit(cell, sizeof cell, text, wn - 1, 1);
    screen_text(1, r, cell, fg, bg);
    int c = 1 + wn;
    if (e->type == 'd') {
        snprintf(text, sizeof text, P_("%d item", "%d items", e->kids), e->kids);
    } else {
        text_human_size(e->size, text, sizeof text);
    }
    snprintf(cell, sizeof cell, "%*s", ws - 1, text);
    screen_text(c, r, cell, fg, bg);
    c += ws;
    if (e->mtime && !e->implicit) {
        struct tm t;
        localtime_r(&e->mtime, &t);
        strftime(tm, sizeof tm, "%Y-%m-%d %H:%M", &t);
        screen_text(c + 1, r, tm, fg, bg);
    }
    c += wm;
    if (wp && !e->implicit) {
        mode_text(e, perm);
        screen_text(c, r, perm, fg, bg);
    }
    c += wp;
    if (wo && e->user && (e->user[0] || e->group[0])) {
        snprintf(text, sizeof text, "%s:%s", e->user, e->group);
        ui_fit(cell, sizeof cell, text, wo - 1, 1);
        screen_text(c, r, cell, fg, bg);
    }
}

static void status_line(char *out, size_t size)
{
    char a[32], b[32];
    int marked = 0;
    long long bytes = 0;
    for (int i = 1; i < nnodes; i++) {
        if (nodes[i].marked) {
            marked++;
            bytes += nodes[i].size;
        }
    }
    if (marked) {
        text_human_size(bytes, a, sizeof a);
        snprintf(out, size, P_("%d entry marked (%s)", "%d entries marked (%s)", marked), marked, a);
        return;
    }
    if (sel < nrows) {
        const struct node *e = &nodes[rows[sel]];
        char path[PATH_MAX];
        archive_display(e->key, path, sizeof path);
        if (e->link && e->link[0]) {
            snprintf(out, size, "%s -> %s", path, e->link);
        } else {
            text_human_size(e->size, a, sizeof a);
            snprintf(out, size, "%s   %s%s", path, e->type == 'd' ? "" : a, e->enc ? _("   encrypted") : "");
        }
        return;
    }
    text_human_size(arc.bytes, a, sizeof a);
    text_human_size(arc.packed, b, sizeof b);
    snprintf(out, size, _("%d files, %d folders: %s (%s packed)"), arc.files, arc.dirs, a, b);
}

static int app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                     const struct ui_pointer *ptr, void *arg);

static char status_buf[PATH_MAX + 256];

static struct ui_app main_app = {
    .header_rows = 3,
    .draw_header = draw_header,
    .draw_row = draw_row,
    .wheel_moves_sel = 1,
    .focus = UI_FOCUS_LIST,
    .timeout_ms = -1,
    .on_event = app_event,
    .on_help = help_screen,
};

static void sync_app(void)
{
    main_app.bar_title = _("archive");
    main_app.list_count = nrows;
    if (sel >= nrows) sel = nrows ? nrows - 1 : 0;
    main_app.list_sel = sel;
    main_app.list_top = top;
    if (msg[0]) {
        main_app.notice = msg;
        main_app.notice_role = msg_error ? THEME_ERROR : THEME_ACCENT_TEXT;
    } else {
        status_line(status_buf, sizeof status_buf);
        main_app.notice = status_buf;
        main_app.notice_role = THEME_FG;
    }
    /* TRANSLATORS: key names (Enter, Ctrl+E, Alt+A, Del, Alt+T, Alt+Return, Ctrl+F, Ctrl+Q, F1); keep them. */
    main_app.footer = _("Enter preview  o open  Ctrl+E extract  Alt+A add  Del remove  "
                        "Alt+T test  Alt+Return properties  Ctrl+F find  Ctrl+Q quit  F1 help");
}

/* ---- What is acted on ---- */

/* The marked entries' keys, else the selected one's: how many. */
static int targets(char **keys, int max)
{
    int n = 0;
    for (int i = 1; i < nnodes && n < max; i++) {
        if (nodes[i].marked) keys[n++] = nodes[i].key;
    }
    if (n == 0 && sel < nrows && max > 0) keys[n++] = nodes[rows[sel]].key;
    return n;
}

static int writable(void)
{
    if (!arc.path[0]) { report(1, "%s", _("No archive is open.")); return 0; }
    if (arc.readonly) { report(1, "%s", _("The archive can only be read.")); return 0; }
    return 1;
}

/* ---- Preview and open ---- */

/* The selected file extracted alone into the user's ARCHIVE_PREVIEW_DIR
 * (a folder of this run's): its path there in out. 0, or -1. */
static int extract_for_preview(char *out, size_t size)
{
    struct job j = { 0 };
    char dir[PATH_MAX], key[PATH_MAX], title[PATH_MAX + 32];
    if (sel >= nrows) return -1;
    const struct node *e = &nodes[rows[sel]];
    if (e->type == 'd') return -1;
    if (cut_fmt(dir, sizeof dir, "%s/%s/%d-%d", user_home, ARCHIVE_PREVIEW_DIR, (int)getpid(), ++preview_seq) < 0) {
        return -1;
    }
    snprintf(key, sizeof key, "%s", e->key);
    snprintf(title, sizeof title, _("Extracting %s..."), e->name);
    j.total = e->size;
    char *args[] = { "extract", arc.path, dir, key, NULL };
    if (run_worker(&j, title, args, NULL) != WORKER_DONE) {
        if (j.status != WORKER_CANCELLED) show_details(_("It could not be extracted."), NULL, 0, &j);
        return -1;
    }
    report_done_warnings(&j, _("Extracted with warnings."));
    archive_unescape(key);
    return cut_fmt(out, size, "%s/%s", dir, archive_base_name(key));
}

/* Preview (the framebuffer program for its type, as Ark's internal
 * viewer), open (its application), or open with (home asks). */
enum { OPEN_PREVIEW, OPEN_APP, OPEN_ASK };

static void open_entry(int how)
{
    char path[PATH_MAX], type[OPEN_TYPE], names[8][OPEN_NAME];
    const char *with = how == OPEN_ASK ? "ask" : NULL;
    if (sel < nrows && nodes[rows[sel]].type == 'd') {
        nodes[rows[sel]].open = !nodes[rows[sel]].open;
        build_rows(rows[sel]);
        return;
    }
    if (extract_for_preview(path, sizeof path) < 0) return;
    if (how == OPEN_PREVIEW) {
        as_user(1);
        int typed = open_type(path, type, sizeof type) == 0;
        as_user(0);
        int n = typed ? open_candidates(type, names, 8) : 0;
        for (int i = 0; i < n && !with; i++) {
            if (strncmp(names[i], OPEN_PROGRAM, strlen(OPEN_PROGRAM)) == 0) with = names[i];
        }
        if (!with) {
            /* TRANSLATORS: o is the key; keep it. */
            report(1, _("Nothing here previews %s: o opens it in its application."), typed ? type : archive_base_name(path));
            return;
        }
    }
    if (open_in_home(with, path) < 0) {
        if (wl_backend_requested() > 0) {
            report(1, _("Could not open %s on the shared display. See the log for the reason."), archive_base_name(path));
        } else {
            report(1, _("Cannot ask home to open %s."), archive_base_name(path));
        }
    } else {
        report(0, _("Open request accepted for %s."), archive_base_name(path));
    }
}

/* ---- Dialogs ---- */

/* Ark's extraction dialog. */
struct extraction {
    char dest[PATH_MAX], sub[NAME_MAX + 1];
    int use_sub, selected, preserve, close_after;
};

static int pick_folder(char *dir, size_t size, const char *what)
{
    char out[PATH_MAX];
    if (!files_pick(dir, NULL, "inode/directory", what, out, sizeof out)) {
        quit |= files_close_asked(); /* the window's close, read by the file chooser */
        return 0;
    }
    snprintf(dir, size, "%s", out);
    return 1;
}

enum { EX_DEST = 1, EX_SUB, EX_SCOPE, EX_PRESERVE, EX_CLOSE, EX_SUBMIT };

struct extract_ctx {
    struct extraction *x;
    int can_select;
};

static int extract_fmt_sub(int idx, char *buf, size_t size, void *arg)
{
    (void)idx;
    const struct extraction *x = ((struct extract_ctx *)arg)->x;
    char pad[96];
    snprintf(buf, size, "%s [%c] %s", ui_pad(pad, sizeof pad, _("Extraction into subfolder:"), 30),
             x->use_sub ? 'x' : ' ', x->sub);
    return 0;
}

static int extract_on_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods;
    (void)dir;
    struct extract_ctx *c = arg;
    struct extraction *x = c->x;
    if (id == EX_DEST) {
        if (key == '\n' || key == K_POINTER) {
            pick_folder(x->dest, sizeof x->dest, _("Extract to: o chooses the selected folder."));
            return quit ? UI_FORM_QUIT : 1;
        }
        if (key == K_F1 + 1) {
            edit_text(_("Destination:"), x->dest, sizeof x->dest, 0);
            return quit ? UI_FORM_QUIT : 1;
        }
        return 1;
    }
    if (id == EX_SUB) {
        if (key == ' ') { x->use_sub = !x->use_sub; return 1; }
        if (key == '\n' || key == K_POINTER) {
            if (edit_text(_("Subfolder:"), x->sub, sizeof x->sub, 0)) x->use_sub = 1;
            return quit ? UI_FORM_QUIT : 1;
        }
    }
    if (id == EX_SCOPE && !c->can_select && (key == ' ' || key == '\n' || key == K_POINTER || dir)) return 1;
    return 0;
}

static int extract_validate(void *arg)
{
    const struct extraction *x = ((struct extract_ctx *)arg)->x;
    if (!x->dest[0]) { report(1, "%s", _("Where to? No destination.")); return 0; }
    if (x->use_sub && (!x->sub[0] || strchr(x->sub, '/'))) {
        report(1, "%s", _("The subfolder needs a name (without /)."));
        return 0;
    }
    return 1;
}

static int extraction_dialog(struct extraction *x, int can_select)
{
    struct extract_ctx ctx = { x, can_select };
    const char *scopes[2] = { _("All files"), _("Selected files only") };
    const struct ui_field_spec spec[] = {
        { .id = EX_DEST, .label = N_("Destination:"), .kind = UI_FIELD_TEXT,
          .offset = offsetof(struct extraction, dest), .size = sizeof x->dest },
        { .id = EX_SUB, .label = N_("Extraction into subfolder:"), .kind = UI_FIELD_ACTION },
        { .id = EX_SCOPE, .label = N_("Extract:"), .kind = UI_FIELD_CHOICE,
          .offset = offsetof(struct extraction, selected), .options = scopes, .noptions = 2,
          .flags = can_select ? 0 : UI_FIELD_READONLY },
        { .id = EX_PRESERVE, .label = N_("Preserve paths when extracting:"), .kind = UI_FIELD_TOGGLE,
          .offset = offsetof(struct extraction, preserve) },
        { .id = EX_CLOSE, .label = N_("Close after extraction:"), .kind = UI_FIELD_TOGGLE,
          .offset = offsetof(struct extraction, close_after) },
        { .id = EX_SUBMIT, .label = N_("Extract"), .kind = UI_FIELD_SUBMIT },
    };
    struct ui_field fields[sizeof spec / sizeof *spec];
    size_t count = ui_form_emit_fields(fields, sizeof fields / sizeof *fields, spec, sizeof spec / sizeof *spec, x, 0, NULL);
    fields[1].format = extract_fmt_sub;
    report(0, "%s", "");
    int r = ui_form_run(&(struct ui_form){
        .bar_title = _("archive"),
        .info = { _("Extract") },
        .footer = _("Up/Down: line   Enter: choose or edit   Space: switch   F2: type the destination   Esc: cancel"),
        .label_width = 30,
        .show_back = 1,
        .notice = msg, .notice_size = sizeof msg,
        .fields = fields, .nfields = (int)count,
        .on_action = extract_on_action,
        .validate = extract_validate,
        .on_help = help_screen,
        .tab_nav = 1,
        .arg = &ctx,
    });
    if (r == UI_FORM_QUIT) { quit = 1; return 0; }
    return r == 1;
}

/* The defaults as Ark's: here (the archive's folder), into a subfolder
 * named as the archive when it holds more than one thing. */
static void extraction_defaults(struct extraction *x, int selected)
{
    memset(x, 0, sizeof *x);
    archive_dir_of(arc.path, x->dest, sizeof x->dest);
    int single_folder = nodes[0].kids == 1 && nodes[nodes[0].first].type == 'd';
    snprintf(x->sub, sizeof x->sub, "%s", single_folder ? nodes[nodes[0].first].name : arc.stem);
    x->use_sub = nodes[0].kids > 1;
    x->selected = selected;
    x->preserve = 1;
}

/* The bytes the chosen entries hold, as extract_with takes them: the marked
 * ones with what is in their folders, else the selected one's. */
static long long chosen_bytes(void)
{
    int any = 0;
    long long total = 0;
    for (int i = 1; i < nnodes; i++) any |= nodes[i].marked;
    for (int i = 1; i < nnodes; i++) {
        if (nodes[i].type == 'd') continue;
        for (int k = i; k > 0; k = nodes[k].parent) {
            int chosen_here = any ? nodes[k].marked : (sel < nrows && k == rows[sel]);
            if (chosen_here) {
                total += nodes[i].size > 0 ? nodes[i].size : 0;
                break;
            }
        }
    }
    return total;
}

/* Extract as x says: the worker's status. */
static int extract_with(const struct extraction *x)
{
    struct job j = { 0 };
    char *args[520], *keys[500], title[PATH_MAX + 32];
    int n = 0;
    args[n++] = "extract";
    if (x->preserve) args[n++] = "-p";
    if (x->use_sub) {
        args[n++] = "-n";
        args[n++] = (char *)x->sub;
    }
    args[n++] = arc.path;
    args[n++] = (char *)x->dest;
    int k = x->selected ? targets(keys, 500) : 0;
    for (int i = 0; i < k; i++) args[n++] = keys[i];
    args[n] = NULL;
    snprintf(title, sizeof title, _("Extracting %s..."), archive_base_name(arc.path));
    j.total = x->selected ? chosen_bytes() : arc.bytes;
    run_worker(&j, title, args, NULL);
    if (j.status == WORKER_DONE) {
        int nw = report_done_warnings(&j, _("Extracted with warnings."));
        if (nw > 0) report(1, P_("Extracted to %s (%d warning).", "Extracted to %s (%d warnings).", nw), j.done, nw);
        else report(0, _("Extracted to %s."), j.done);
    } else if (j.status == WORKER_CANCELLED) {
        report(1, "%s", _("Extraction cancelled."));
    } else {
        show_details(j.status == WORKER_NO_PASSWORD ? _("No password: nothing extracted.") : _("Extraction failed."),
                     NULL, 0, &j);
        report(1, "%s", _("Extraction failed."));
    }
    return j.status;
}

/* The selection, as Ark's, is what is marked; with nothing marked,
 * "Selected files only" is the entry at the cursor. */
static void extract(int all)
{
    struct extraction x;
    int marked = 0;
    if (!arc.path[0]) return;
    for (int i = 1; i < nnodes; i++) marked |= nodes[i].marked;
    extraction_defaults(&x, !all && marked);
    if (!extraction_dialog(&x, nrows > 0)) return;
    if (extract_with(&x) == WORKER_DONE && x.close_after) quit = 1;
}

/* Ark's create dialog (with its compression options). */
struct creation {
    char folder[PATH_MAX], name[NAME_MAX + 1], password[sizeof arc.password];
    int type, level, encrypt_list, volumes;
    long long volume_mb;
};


static int creation_path(const struct creation *c, char *out, size_t size)
{
    const char *suffix = archive_types[c->type].suffix;
    int has = archive_ends_with(c->name, suffix);
    return snprintf(out, size, "%s/%s%s", c->folder, c->name, has ? "" : suffix) < (int)size ? 0 : -1;
}

enum { CR_FOLDER = 1, CR_NAME, CR_TYPE, CR_LEVEL, CR_PASS, CR_ENCLIST, CR_METHOD, CR_VOL, CR_SUBMIT };

static int create_fmt(int idx, char *buf, size_t size, void *arg)
{
    const struct creation *c = arg;
    const struct archive_type *t = &archive_types[c->type];
    char pad[96], val[128];
    if (idx == 1) {
        snprintf(buf, size, "%s %s%s", ui_pad(pad, sizeof pad, _("Filename:"), 26),
                 c->name, archive_ends_with(c->name, t->suffix) ? "" : t->suffix);
    } else if (idx == 2) {
        snprintf(buf, size, "%s < %s (%s) >", ui_pad(pad, sizeof pad, _("Type:"), 26), _(t->name), t->suffix);
    } else {
        if (c->volumes) snprintf(val, sizeof val, _("[x] volumes of %lld MB"), c->volume_mb);
        else snprintf(val, sizeof val, "[ ]");
        snprintf(buf, size, "%s %s", ui_pad(pad, sizeof pad, _("Multi-volume archive:"), 26), val);
    }
    return 0;
}

static int creation_rebuild(struct ui_field *out, int max, void *arg)
{
    struct creation *c = arg;
    const struct archive_type *t = &archive_types[c->type];
    int n = 0;
    if (c->password[0] && !t->password) explicit_bzero(c->password, sizeof c->password);
    if (!c->password[0] || t->password != 2) c->encrypt_list = 0;
    if (n < max) out[n++] = (struct ui_field){ .id = CR_FOLDER, .label = _("Folder:"), .kind = UI_FIELD_TEXT,
                                               .text = c->folder, .text_size = sizeof c->folder };
    if (n < max) out[n++] = (struct ui_field){ .id = CR_NAME, .label = _("Filename:"), .kind = UI_FIELD_TEXT,
                                               .text = c->name, .text_size = sizeof c->name, .format = create_fmt };
    if (n < max) out[n++] = (struct ui_field){ .id = CR_TYPE, .label = _("Type:"), .kind = UI_FIELD_ACTION,
                                               .format = create_fmt };
    if (t->lmax && n < max)
        out[n++] = (struct ui_field){ .id = CR_LEVEL, .label = _("Compression level:"), .kind = UI_FIELD_INT,
                                      .ival = &c->level, .min = t->lmin, .max = t->lmax, .step = 1 };
    if (t->password && n < max)
        out[n++] = (struct ui_field){ .id = CR_PASS, .label = _("Password:"), .kind = UI_FIELD_TEXT,
                                      .text = c->password, .text_size = sizeof c->password,
                                      .text_flags = UI_LINE_HIDDEN };
    if (t->password == 2 && c->password[0] && n < max)
        out[n++] = (struct ui_field){ .id = CR_ENCLIST, .label = _("Encrypt the file list too:"),
                                      .kind = UI_FIELD_TOGGLE, .ival = &c->encrypt_list };
    if (t->password == 1 && c->password[0] && n < max)
        out[n++] = (struct ui_field){ .id = CR_METHOD, .label = _("Encryption method:"), .kind = UI_FIELD_STATIC,
                                      .empty_hint = "AES-256", .readonly = 1 };
    if (n < max) out[n++] = (struct ui_field){ .id = CR_VOL, .label = _("Multi-volume archive:"),
                                               .kind = UI_FIELD_ACTION, .format = create_fmt };
    if (n < max) out[n++] = (struct ui_field){ .id = CR_SUBMIT, .label = _("Create"), .kind = UI_FIELD_SUBMIT };
    return n;
}

static int creation_on_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods;
    struct creation *c = arg;
    if (id == CR_FOLDER && (key == '\n' || key == K_POINTER)) {
        pick_folder(c->folder, sizeof c->folder, _("Create in: o chooses the selected folder."));
        return quit ? UI_FORM_QUIT : 1;
    }
    if (id == CR_TYPE && (dir || key == '\n' || key == K_POINTER)) {
        int ntypes = 0;
        while (archive_types[ntypes].suffix) ntypes++;
        if (dir) {
            c->type = (c->type + (dir > 0 ? 1 : ntypes - 1)) % ntypes;
        } else {
            const char *items[16];
            for (int i = 0; i < ntypes && i < 15; i++) items[i] = _(archive_types[i].name);
            items[ntypes < 15 ? ntypes : 15] = NULL;
            int got = ui_menu(34, 5, items);
            if (got == UI_MENU_QUIT) { quit = 1; return UI_FORM_QUIT; }
            if (got >= 0) c->type = got;
        }
        c->level = archive_types[c->type].ldef;
        return 1;
    }
    if (id == CR_PASS && (key == '\n' || key == K_POINTER)) {
        char pw[sizeof c->password] = "", again[sizeof c->password] = "";
        if (edit_text(_("Password:"), pw, sizeof pw, 1) &&
            (!pw[0] || edit_text(_("Confirm password:"), again, sizeof again, 1))) {
            if (strcmp(pw, again) == 0 || !pw[0]) snprintf(c->password, sizeof c->password, "%s", pw);
            else report(1, "%s", _("The passwords do not match."));
        }
        explicit_bzero(pw, sizeof pw);
        explicit_bzero(again, sizeof again);
        return quit ? UI_FORM_QUIT : 1;
    }
    if (id == CR_VOL) {
        if (key == ' ') { c->volumes = !c->volumes; return 1; }
        if (key == '\n' || key == K_POINTER) {
            char text[32];
            snprintf(text, sizeof text, "%lld", c->volume_mb);
            if (edit_text(_("Volume size (MB):"), text, sizeof text, 0) && atoll(text) > 0) {
                c->volume_mb = atoll(text);
                c->volumes = 1;
            }
            return quit ? UI_FORM_QUIT : 1;
        }
    }
    return 0;
}

static int creation_validate(void *arg)
{
    const struct creation *c = arg;
    const struct archive_type *t = &archive_types[c->type];
    char path[PATH_MAX];
    struct stat st;
    if (!c->name[0] || strchr(c->name, '/') || creation_path(c, path, sizeof path) < 0) {
        report(1, "%s", _("The archive needs a name (without /)."));
        return 0;
    }
    as_user(1);
    int there = lstat(path, &st) == 0;
    as_user(0);
    if (there) { report(1, _("%s is there already."), archive_base_name(path)); return 0; }
    if (t->password == 2 && c->password[0] && access(ARCHIVE_7Z, X_OK) != 0) {
        report(1, "%s", _("A 7z archive with a password needs 7-Zip (settings: Optional Components)."));
        return 0;
    }
    return 1;
}

static int creation_dialog(struct creation *c, const char *title)
{
    report(0, "%s", "");
    int r = ui_form_run(&(struct ui_form){
        .bar_title = _("archive"),
        .info = { title },
        .footer = _("Up/Down: line   Enter: edit or choose   Left/Right: type, level   Space: switch   Esc: cancel"),
        .label_width = 26,
        .initial_sel = 1,
        .show_back = 1,
        .notice = msg, .notice_size = sizeof msg,
        .rebuild = creation_rebuild,
        .on_action = creation_on_action,
        .validate = creation_validate,
        .on_help = help_screen,
        .tab_nav = 1,
        .arg = c,
    });
    if (r != 1) explicit_bzero(c->password, sizeof c->password);
    if (r == UI_FORM_QUIT) { quit = 1; return 0; }
    return r == 1;
}

static void creation_defaults(struct creation *c, const char *folder, const char *name)
{
    memset(c, 0, sizeof *c);
    snprintf(c->folder, sizeof c->folder, "%s", folder);
    snprintf(c->name, sizeof c->name, "%s", name);
    c->level = archive_types[0].ldef;
    c->volume_mb = 100;
}

/* The archive c describes made of names in dir: the worker's status (done:
 * its path in made). */
static int create_with(const struct creation *c, const char *dir, char **names, int n, char *made, size_t size)
{
    struct job j = { 0 };
    char *args[520], path[PATH_MAX], level[16], vol[32], title[PATH_MAX + 32];
    int k = 0;
    if (creation_path(c, path, sizeof path) < 0) return WORKER_FAILED;
    args[k++] = "create";
    if (archive_types[c->type].lmax) {
        snprintf(level, sizeof level, "%d", c->level);
        args[k++] = "-l";
        args[k++] = level;
    }
    if (c->volumes) {
        snprintf(vol, sizeof vol, "%lld", c->volume_mb * 1000 * 1000);
        args[k++] = "-v";
        args[k++] = vol;
    }
    if (c->password[0]) args[k++] = "-P";
    if (c->encrypt_list) args[k++] = "-H";
    args[k++] = path;
    args[k++] = (char *)dir;
    for (int i = 0; i < n && k < 518; i++) args[k++] = names[i];
    args[k] = NULL;
    snprintf(title, sizeof title, _("Compressing into %s..."), archive_base_name(path));
    run_worker(&j, title, args, c->password[0] ? c->password : NULL);
    if (j.status == WORKER_DONE) {
        snprintf(made, size, "%s", j.done);
        report_done_warnings(&j, _("Archive made with warnings."));
    } else if (j.status != WORKER_CANCELLED) {
        show_details(_("The archive could not be made."), NULL, 0, &j);
    }
    return j.status;
}

/* What files_pick chose to add: a file or a folder (asked first). 1 with
 * its folder in dir and its name in name. */
static int pick_to_add(char *dir, size_t dsize, char *name, size_t nsize)
{
    const char *items[] = { _("Add a file..."), _("Add a folder..."), NULL };
    char out[PATH_MAX], from[PATH_MAX];
    int got = ui_menu(2, 2, items);
    if (got == UI_MENU_QUIT) { quit = 1; return 0; }
    if (got < 0) return 0;
    if (arc.path[0]) archive_dir_of(arc.path, from, sizeof from);
    else snprintf(from, sizeof from, "%s", user_home);
    if (!files_pick(from, NULL, got ? "inode/directory" : "", got ? _("Add: o chooses the selected folder.")
                                                              : _("Add: Enter chooses the selected file."),
                    out, sizeof out)) {
        quit |= files_close_asked();
        return 0;
    }
    archive_dir_of(out, dir, dsize);
    cut_fmt(name, nsize, "%s", archive_base_name(out));
    return 1;
}

static void new_archive(void)
{
    struct creation c;
    char from[PATH_MAX], dir[PATH_MAX], name[NAME_MAX + 1], made[PATH_MAX];
    snprintf(from, sizeof from, "%s", user_home);
    if (arc.path[0]) archive_dir_of(arc.path, from, sizeof from);
    creation_defaults(&c, from, _("Archive"));
    if (!creation_dialog(&c, _("New archive"))) return;
    /* As Ark's: written when something is added to it. */
    if (!pick_to_add(dir, sizeof dir, name, sizeof name)) {
        report(1, "%s", _("Nothing added: no archive made."));
        return;
    }
    char *names[] = { name };
    if (create_with(&c, dir, names, 1, made, sizeof made) == WORKER_DONE && load_archive(made) == 0 && c.password[0]) {
        /* As Ark's: the password it was made with, for this session. */
        snprintf(arc.password, sizeof arc.password, "%s", c.password);
        arc.have_password = 1;
    }
    explicit_bzero(c.password, sizeof c.password);
}

static void add_files(void)
{
    struct job j = { 0 };
    char dir[PATH_MAX], name[NAME_MAX + 1], inside[PATH_MAX], title[PATH_MAX + 32];
    if (!writable() || !pick_to_add(dir, sizeof dir, name, sizeof name)) return;
    const struct node *cur = sel < nrows ? &nodes[rows[sel]] : NULL;
    snprintf(inside, sizeof inside, "%s", !cur ? "" : cur->type == 'd' ? cur->key : nodes[cur->parent].key);
    char *args[] = { "add", "-i", inside, arc.path, dir, name, NULL };
    char *noin[] = { "add", arc.path, dir, name, NULL };
    snprintf(title, sizeof title, _("Adding %s..."), name);
    run_worker(&j, title, inside[0] ? args : noin, NULL);
    if (j.status == WORKER_DONE) {
        load_archive(arc.path);
        int nw = report_done_warnings(&j, _("Added with warnings."));
        if (nw > 0) report(1, P_("%s added (%d warning).", "%s added (%d warnings).", nw), name, nw);
        else report(0, _("%s added."), name);
    } else if (j.status != WORKER_CANCELLED) {
        show_details(_("Nothing was added."), NULL, 0, &j);
    }
}

static void remove_entries(void)
{
    struct job j = { 0 };
    char *args[520], question[256];
    int k = 0;
    if (!writable()) return;
    args[k++] = "delete";
    args[k++] = arc.path;
    int n = targets(args + k, 500);
    if (n == 0) return;
    k += n;
    args[k] = NULL;
    snprintf(question, sizeof question, P_("Remove %d entry from the archive?", "Remove %d entries from the archive?", n), n);
    if (ui_ask_yes_run(&(struct ui_yes_spec){ .title = question, .on_help = help_screen, .quit_flag = &quit }) != 1) return;
    long long kept = arc.bytes - chosen_bytes();
    j.total = kept > 0 ? kept : 0;
    run_worker(&j, _("Removing..."), args, NULL);
    if (j.status == WORKER_DONE) {
        load_archive(arc.path);
        int nw = report_done_warnings(&j, _("Removed with warnings."));
        if (nw > 0) report(1, P_("Removed with %d warning.", "Removed with %d warnings.", nw), nw);
        else report(0, P_("%d entry removed.", "%d entries removed.", n), n);
    } else if (j.status != WORKER_CANCELLED) {
        show_details(_("Nothing was removed."), NULL, 0, &j);
    }
}

static void test_archive(void)
{
    struct job j = { 0 };
    char *args[] = { "test", arc.path, NULL };
    if (!arc.path[0]) return;
    j.total = arc.bytes;
    run_worker(&j, _("Testing the archive..."), args, NULL);
    if (j.status == WORKER_DONE) {
        int nw = report_done_warnings(&j, _("The archive passed the integrity test with warnings."));
        if (nw > 0) report(1, P_("Integrity test finished with %d warning.",
                                 "Integrity test finished with %d warnings.", nw), nw);
        else report(0, "%s", _("The archive passed the integrity test."));
    } else if (j.status != WORKER_CANCELLED) {
        show_details(_("The archive failed the integrity test."), NULL, 0, &j);
        report(1, "%s", _("The archive failed the integrity test."));
    }
}

/* Ark's properties dialog. */
static void properties(void)
{
    struct job j = { 0 };
    struct stat st;
    char *args[] = { "hash", arc.path, NULL };
    char a[32], b[32], when[64] = "", type[OPEN_TYPE] = "", kind[300], vols[16], count[128], ratio[32];
    if (!arc.path[0]) return;
    run_worker(&j, _("Reading the archive..."), args, NULL);
    as_user(1);
    if (stat(arc.path, &st) == 0) strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&st.st_mtime));
    if (open_type(arc.path, type, sizeof type) != 0) type[0] = '\0';
    as_user(0);
    text_human_size(arc.bytes, a, sizeof a);
    text_human_size(arc.packed, b, sizeof b);
    cut_fmt(kind, sizeof kind, "%s%s%s", arc.format, arc.filters[0] ? ", " : "", arc.filters);
    cut_fmt(count, sizeof count, _("%d (%d files, %d folders)"), arc.files + arc.dirs, arc.files, arc.dirs);
    snprintf(ratio, sizeof ratio, "%.1f%%", arc.bytes > 0 ? 100.0 * (double)arc.packed / (double)arc.bytes : 0.0);
    snprintf(vols, sizeof vols, "%d", arc.volumes);
    const struct ui_kv_row kv[] = {
        { .key = _("Archive name:"), .value = archive_base_name(arc.path) },
        { .key = _("Archive type:"), .value = kind }, { .key = _("Mime-type:"), .value = type },
        { .key = _("Opened by:"), .value = arc.backend },
        { .key = _("Opened read-only:"), .value = arc.readonly ? _("yes") : _("no") },
        { .key = _("Password-protected:"), .value = arc.encrypted || arc.headers ? _("yes") : _("no") },
        { .key = _("Number of entries:"), .value = count },
        { .key = _("Unpacked size:"), .value = a }, { .key = _("Packed size:"), .value = b },
        { .key = _("Compression ratio:"), .value = arc.bytes > 0 ? ratio : NULL },
        { .key = _("Last modified:"), .value = when },
        { .key = _("Multi-volume:"), .value = arc.volumes > 1 ? _("yes") : _("no") },
        { .key = _("Number of volumes:"), .value = arc.volumes > 1 ? vols : NULL },
        { .key = _("MD5 hash:"), .value = j.hashes[0] }, { .key = _("SHA-1 hash:"), .value = j.hashes[1] },
        { .key = _("SHA-256 hash:"), .value = j.hashes[2] },
    };
    show_details(_("Properties"), kv, sizeof kv / sizeof *kv, NULL);
}

/* ---- Keys and the pointer ---- */

static void absolute(const char *path, char *out, size_t size)
{
    char real[PATH_MAX];
    as_user(1);
    int ok = realpath(path, real) != NULL;
    as_user(0);
    snprintf(out, size, "%s", ok ? real : path);
}

static void open_other(void)
{
    char from[PATH_MAX], out[PATH_MAX];
    if (arc.path[0]) archive_dir_of(arc.path, from, sizeof from);
    else snprintf(from, sizeof from, "%s", user_home);
    if (!files_pick(from, arc.path[0] ? archive_base_name(arc.path) : NULL, "", _("Open an archive: Enter chooses it."),
                    out, sizeof out)) {
        quit |= files_close_asked();
        return;
    }
    filter[0] = '\0';
    load_archive(out);
}

static void entry_menu(int col, int row)
{
    struct ui_command_set menu = archive_commands;
    menu.arg = &menu; /* For menu-only visibility; toolbar and shortcuts are unchanged. */
    if (ui_command_menu(&menu, col, row) == UI_FORM_QUIT) quit = 1;
}

static int invoke_command(int id, void *arg)
{
    (void)arg;
    struct node *e = sel < nrows ? &nodes[rows[sel]] : NULL;
    report(0, "%s", "");
    switch (id) {
    case ARC_OPEN: open_other(); break;
    case ARC_NEW: new_archive(); break;
    case ARC_PREVIEW: open_entry(OPEN_PREVIEW); break;
    case ARC_EXTERNAL: open_entry(OPEN_APP); break;
    case ARC_OPEN_WITH: open_entry(OPEN_ASK); break;
    case ARC_EXTRACT: case ARC_EXTRACT_ALL: extract(id == ARC_EXTRACT_ALL); break;
    case ARC_ADD: add_files(); break;
    case ARC_REMOVE: remove_entries(); break;
    case ARC_TEST: test_archive(); break;
    case ARC_PROPERTIES: properties(); break;
    case ARC_FIND:
        if (edit_text(_("Find:"), filter, sizeof filter, 0)) build_rows(-1);
        break;
    case ARC_FIND_NEXT: case ARC_FIND_PREV: {
        int dir = id == ARC_FIND_NEXT ? 1 : -1;
        for (int i = sel + dir; filter[0] && i >= 0 && i < nrows; i += dir) {
            if (str_find_ci(nodes[rows[i]].name, filter)) { sel = i; break; }
        }
        break;
    }
    case ARC_MARK_ALL: case ARC_MARK_NONE:
        for (int i = 1; i < nnodes; i++) nodes[i].marked = id == ARC_MARK_ALL;
        break;
    case ARC_LEFT:
        if (e && e->type == 'd' && e->open && !filter[0]) { e->open = 0; build_rows(rows[sel]); }
        else if (e && e->parent > 0) build_rows(e->parent);
        break;
    case ARC_RIGHT:
        if (e && e->type == 'd') {
            if (!e->open) { e->open = 1; build_rows(rows[sel]); }
            else sel = base_clamp(sel + 1, 0, nrows - 1);
        }
        break;
    case ARC_MARK:
        if (e) { e->marked = !e->marked; sel = base_clamp(sel + 1, 0, nrows - 1); }
        break;
    }
    return 1;
}

static int app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                     const struct ui_pointer *ptr, void *arg)
{
    (void)index;
    (void)arg;
    sel = app->list_sel;
    top = app->list_top;
    if (ev == UI_APP_EV_SELECT) {
        if (msg[0]) report(0, "%s", "");
        return UI_APP_REDRAW;
    }
    if (ev == UI_APP_EV_ACTIVATE) {
        if (ptr) ui_command_invoke(&archive_commands, ARC_PREVIEW);
        else {
            const struct ui_command *c = ui_command_match(&archive_commands, key, mods, 1);
            if (c) ui_command_invoke(&archive_commands, c->id);
        }
    } else if (ev == UI_APP_EV_CANCEL) {
        if (filter[0]) { filter[0] = '\0'; build_rows(-1); }
        return quit ? UI_APP_QUIT : UI_APP_REDRAW;
    } else if (ev == UI_APP_EV_POINTER && ptr && ptr->event) {
        const struct pointer_event *e = ptr->event;
        if (e->pressed && e->button == BTN_LEFT && ptr->hit >= HIT_COMMAND) {
            ui_command_invoke(&archive_commands, ptr->hit - HIT_COMMAND);
        } else if (e->pressed && e->button == BTN_RIGHT &&
                   ptr->hit >= UI_APP_HIT_LIST && ptr->hit < UI_APP_HIT_PANE) {
            int i = app->list_top + (ptr->hit - UI_APP_HIT_LIST);
            if (i >= 0 && i < nrows) {
                sel = app->list_sel = i;
                entry_menu(e->col + 1, e->row);
            }
        }
    } else if (ev == UI_APP_EV_KEY) {
        if (key != K_ACT_HOME && key != K_SHOWN) report(0, "%s", "");
        if (key_list_action(key, mods) == ACT_CONTEXT_MENU) {
            int row = app->layout.body.row + sel - top;
            entry_menu(2, row > 0 ? row : 4);
        } else {
            const struct ui_command *c = ui_command_match(&archive_commands, key, mods, 1);
            if (c) ui_command_invoke(&archive_commands, c->id);
        }
    } else {
        return UI_APP_CONT;
    }
    sync_app();
    return quit ? UI_APP_QUIT : UI_APP_REDRAW;
}

static int app_tick(struct ui_app *app, void *arg)
{
    (void)app;
    (void)arg;
    if (quit) return UI_APP_QUIT;
    sync_app();
    return UI_APP_CONT;
}

/* ---- What the file manager asks for ---- */

static int job_exit(int status)
{
    return status == WORKER_DONE ? 0 : status == WORKER_CANCELLED ? 2 : 1;
}

/* Ark's batch extraction: each archive into its folder (autodestination) or
 * destination, a subfolder as "Extract here" decides (autosubfolder); with
 * dialog, the extraction dialog first. */
static int batch_extract(char **files, int n, int dialog, int autosub, const char *destination)
{
    for (int i = 0; i < n; i++) {
        struct job j = { 0 };
        char path[PATH_MAX], dest[PATH_MAX], title[PATH_MAX + 32];
        absolute(files[i], path, sizeof path);
        if (dialog) {
            struct extraction x;
            if (load_archive(path) < 0) {
                cut_fmt(j.error, sizeof j.error, "%s", msg);
                show_details(_("The archive could not be opened."), NULL, 0, &j);
                return 1;
            }
            extraction_defaults(&x, 0);
            if (destination) snprintf(x.dest, sizeof x.dest, "%s", destination);
            if (!extraction_dialog(&x, 0)) return 2;
            int st = job_exit(extract_with(&x));
            if (st) return st;
            continue;
        }
        snprintf(arc.path, sizeof arc.path, "%s", path);
        arc.bytes = 0;
        if (destination) snprintf(dest, sizeof dest, "%s", destination);
        else archive_dir_of(path, dest, sizeof dest);
        char *with_sub[] = { "extract", "-p", "-s", path, dest, NULL };
        char *without[] = { "extract", "-p", path, dest, NULL };
        snprintf(title, sizeof title, _("Extracting %s..."), archive_base_name(path));
        if (run_worker(&j, title, autosub ? with_sub : without, NULL) != WORKER_DONE) {
            if (j.status != WORKER_CANCELLED) show_details(_("Extraction failed."), NULL, 0, &j);
            return job_exit(j.status);
        }
        report_done_warnings(&j, _("Extracted with warnings."));
    }
    return 0;
}

/* Ark's --add-to ARCHIVE (made, or added to if it is there), --add (its
 * create dialog) or --autofilename SUFFIX: of files in one folder (Ark's
 * --changetofirstpath: their paths from it). */
static int batch_add(char **files, int n, const char *add_to, int dialog, const char *suffix)
{
    char dir[PATH_MAX], other[PATH_MAX], name[NAME_MAX + 1], made[PATH_MAX], path[PATH_MAX];
    static char name_of[500][NAME_MAX + 1];
    char *names[500];
    struct creation c;
    struct stat st;
    if (n <= 0 || n > 500) return 1;
    for (int i = 0; i < n; i++) {
        absolute(files[i], path, sizeof path);
        archive_dir_of(path, i ? other : dir, PATH_MAX);
        if (i && strcmp(other, dir) != 0) {
            struct job j = { 0 };
            snprintf(j.error, sizeof j.error, "%s", _("The files to compress are to be in one folder."));
            show_details(_("Nothing was compressed."), NULL, 0, &j);
            return 1;
        }
        cut_fmt(name_of[i], sizeof name_of[i], "%s", archive_base_name(path));
        names[i] = name_of[i];
    }
    archive_name_for((const char *const *)names, n, _("Archive"), name, sizeof name);
    creation_defaults(&c, dir, name);
    if (add_to) {
        struct job j = { 0 };
        absolute(add_to, path, sizeof path);
        as_user(1);
        int there = stat(path, &st) == 0;
        as_user(0);
        if (there) {
            char *args[510];
            int k = 0;
            args[k++] = "add";
            args[k++] = path;
            args[k++] = dir;
            for (int i = 0; i < n; i++) args[k++] = names[i];
            args[k] = NULL;
            snprintf(arc.path, sizeof arc.path, "%s", path);
            run_worker(&j, _("Compressing..."), args, NULL);
            if (j.status == WORKER_DONE) report_done_warnings(&j, _("Added with warnings."));
            else if (j.status != WORKER_CANCELLED) show_details(_("Nothing was added."), NULL, 0, &j);
            return job_exit(j.status);
        }
        archive_dir_of(path, c.folder, sizeof c.folder);
        cut_fmt(c.name, sizeof c.name, "%s", archive_base_name(path));
        c.type = -1;
        for (int t = 0; archive_types[t].suffix && c.type < 0; t++) {
            if (archive_ends_with(c.name, archive_types[t].suffix)) c.type = t;
        }
        if (c.type < 0) {
            snprintf(j.error, sizeof j.error, _("%s: not a kind of archive that can be written."), c.name);
            show_details(_("Nothing was compressed."), NULL, 0, &j);
            return 1;
        }
        c.level = archive_types[c.type].ldef;
    } else if (suffix) {
        char want[NAME_MAX + 1], unique[NAME_MAX + 1];
        c.type = -1;
        for (int t = 0; archive_types[t].suffix && c.type < 0; t++) {
            if (strcmp(archive_types[t].suffix + 1, suffix) == 0) c.type = t;
        }
        if (c.type < 0) return 1;
        c.level = archive_types[c.type].ldef;
        cut_fmt(want, sizeof want, "%s.%s", name, suffix);
        as_user(1);
        int ok = archive_suggest_name(dir, want, unique, sizeof unique) == 0;
        as_user(0);
        if (!ok) return 1;
        snprintf(c.name, sizeof c.name, "%s", unique);
    } else if (dialog && !creation_dialog(&c, _("Compress"))) {
        return 2;
    }
    int st_ = create_with(&c, dir, names, n, made, sizeof made);
    explicit_bzero(c.password, sizeof c.password);
    return job_exit(st_);
}

static void remove_previews(void)
{
    for (int i = 1; i <= preview_seq; i++) {
        struct job j = { .quiet = 1 };
        char dir[PATH_MAX];
        cut_fmt(dir, sizeof dir, "%s/%s/%d-%d", user_home, ARCHIVE_PREVIEW_DIR, (int)getpid(), i);
        char *args[] = { "remove", dir, NULL };
        run_worker(&j, "", args, NULL);
    }
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "batch", no_argument, NULL, 'b' },
        { "autodestination", no_argument, NULL, 'e' },
        { "autosubfolder", no_argument, NULL, 'a' },
        { "destination", required_argument, NULL, 'o' },
        { "dialog", no_argument, NULL, 'd' },
        { "add", no_argument, NULL, 'c' },
        { "add-to", required_argument, NULL, 't' },
        { "changetofirstpath", no_argument, NULL, 'p' },
        { "autofilename", required_argument, NULL, 'f' },
        { NULL, 0, NULL, 0 },
    };
    int is_batch = 0, autosub = 0, dialog = 0, add = 0, c, status = 0;
    const char *dest = NULL, *add_to = NULL, *suffix = NULL;
    while ((c = getopt_long(argc, argv, "beao:dct:pf:", opts, NULL)) != -1) {
        if (c == 'b') is_batch = 1;
        else if (c == 'a') autosub = 1;
        else if (c == 'o') dest = optarg;
        else if (c == 'd') dialog = 1;
        else if (c == 'c') add = 1;
        else if (c == 't') add_to = optarg;
        else if (c == 'f') suffix = optarg;
        else if (c != 'e' && c != 'p') return 1;
    }
    struct passwd *pw = getpwuid(geteuid() == 0 ? ARCHIVE_USER : geteuid());
    if (!pw || !pw->pw_dir) return 1;
    user_uid = pw->pw_uid;
    user_gid = pw->pw_gid;
    snprintf(user_home, sizeof user_home, "%s", pw->pw_dir);
    screen_open(BASE_FONT);
    keys_open();
    if (add || add_to || suffix) {
        status = batch_add(argv + optind, argc - optind, add_to, add, suffix);
    } else if (is_batch) {
        status = batch_extract(argv + optind, argc - optind, dialog, autosub, dest);
    } else {
        start_tree();
        if (optind < argc) {
            char path[PATH_MAX];
            absolute(argv[optind], path, sizeof path);
            load_archive(path);
        } else {
            open_other();
            if (!arc.path[0]) return 0; /* nothing chosen: back */
        }
        main_app.on_tick = app_tick;
        sync_app();
        ui_app_run(&main_app);
    }
    remove_previews();
    explicit_bzero(arc.password, sizeof arc.password);
    return status;
}
