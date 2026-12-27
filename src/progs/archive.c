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
 * Its status then: 0 complete, 1 failed, 2 cancelled, 3 partial extraction.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#define MAX_TREE_DEPTH 128
#define MAX_TREE_NODES 200000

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
static int *rows, nrows, row_cap;
static struct ui_app main_app;

static struct {
    char path[PATH_MAX];
    char format[128], filters[128], backend[16], stem[NAME_MAX + 1];
    int headers, readonly, volumes, files, dirs, encrypted;
    long long bytes, packed;
    char password[1024];
    int have_password;
} arc;

static char filter[128], user_home[PATH_MAX];
static struct ui_notice notice;
static char *const msg = notice.text;
static int quit, preview_seq;
static uid_t user_uid = ARCHIVE_USER;

/* ---- The tree ---- */

static size_t hash_slot(const char *key)
{
    size_t k = base_fnv1a(UINT64_C(1469598103934665603), key, strlen(key)) & (hash_cap - 1);
    while (hash[k] && strcmp(nodes[hash[k] - 1].key, key) != 0) k = (k + 1) & (hash_cap - 1);
    return k;
}

static int find_node(const char *key)
{
    return hash_cap ? hash[hash_slot(key)] - 1 : -1;
}

static int new_node(const char *key, int parent)
{
    if (nnodes >= MAX_TREE_NODES) { errno = EFBIG; return -1; }
    if ((size_t)(nnodes + 1) * 2 >= hash_cap) {
        size_t cap = hash_cap ? hash_cap * 2 : 1024;
        int *h = calloc(cap, sizeof *h);
        if (!h) return -1;
        free(hash);
        hash = h;
        hash_cap = cap;
        for (int i = 0; i < nnodes; i++) hash[hash_slot(nodes[i].key)] = i + 1;
    }
    if (!base_grow(&nodes, &node_cap, (size_t)nnodes + 1, sizeof *nodes)) return -1;
    struct node *n = &nodes[nnodes];
    char name[NAME_MAX * 4 + 1];
    memset(n, 0, sizeof *n);
    archive_decode(base_path_name(key), name, sizeof name, 1);
    n->key = strdup(key);
    n->name = strdup(name);
    n->parent = parent;
    n->first = n->next = -1;
    n->type = 'd';
    n->implicit = 1;
    if (!n->key || !n->name) { free(n->key); free(n->name); errno = ENOMEM; return -1; }
    if (parent >= 0) {
        n->next = nodes[parent].first;
        nodes[parent].first = nnodes;
        nodes[parent].kids++;
    }
    hash[hash_slot(n->key)] = nnodes + 1;
    return nnodes++;
}

/* The node of key, with the folders above it (made as needed). Iterative with
 * bounded depth and node count so hostile archives cannot blow the stack. */
static int node_at(const char *key)
{
    int existing = find_node(key);
    if (existing >= 0) return existing;
    int parent = 0, depth = 0;
    const char *p = key;
    char prefix[ARCHIVE_LINE];
    while (*p) {
        if (++depth > MAX_TREE_DEPTH) return -1;
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - key) : strlen(key);
        if (len >= sizeof prefix) return -1;
        memcpy(prefix, key, len);
        prefix[len] = '\0';
        int n = find_node(prefix);
        if (n < 0) n = new_node(prefix, parent);
        if (n < 0) return -1;
        parent = n;
        if (!slash) break;
        p = slash + 1;
        while (*p == '/') p++;
    }
    return parent;
}

static int start_tree(void)
{
    for (int i = 0; i < nnodes; i++) {
        free(nodes[i].key); free(nodes[i].name); free(nodes[i].user); free(nodes[i].group); free(nodes[i].link);
    }
    free(hash);
    hash = NULL;
    hash_cap = 0;
    nnodes = nrows = main_app.list_sel = main_app.list_top = 0;
    if (new_node("", -1) < 0) return -1;
    nodes[0].open = 1;
    return 0;
}

static int by_kind_name(const void *a, const void *b)
{
    const struct node *x = &nodes[*(const int *)a], *y = &nodes[*(const int *)b];
    if ((x->type == 'd') != (y->type == 'd')) return x->type == 'd' ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

static void add_rows(int parent)
{
    for (int c = nodes[parent].first; c >= 0; c = nodes[c].next) {
        if (filter[0] && !nodes[c].match) continue;
        if (!base_grow(&rows, &row_cap, (size_t)nrows + 1, sizeof *rows)) return;
        rows[nrows++] = c;
        if (nodes[c].type == 'd' && (nodes[c].open || filter[0])) add_rows(c);
    }
}

/* The rows shown: open folders' entries; with a find text, what has it in
 * its name and the folders down to it (Ark's filter). keep: the node to
 * stay selected (-1: the one selected now). */
static void build_rows(int keep)
{
    int cur = main_app.list_sel;
    int was = keep >= 0 ? keep : cur < nrows ? rows[cur] : -1;
    if (filter[0]) {
        for (int i = 0; i < nnodes; i++) nodes[i].match = 0;
        for (int i = nnodes - 1; i > 0; i--) {
            if (str_find_ci(nodes[i].name, filter)) nodes[i].match = 1;
            if (nodes[i].match) nodes[nodes[i].parent].match = 1;
        }
    }
    nrows = 0;
    if (nnodes) add_rows(0);
    main_app.list_sel = 0;
    for (int i = 0; i < nrows; i++) if (rows[i] == was) main_app.list_sel = i;
}

/* ---- The worker ---- */

/* What one run of the worker ended with. */
struct job {
    int status;
    char error[512], done[PATH_MAX], hashes[3][160];
    char warnings[MAX_WARNINGS][300];
    int nwarnings, more_warnings;
    long long bytes;      /* progress: what the worker has read or written */
    long long total;      /* what it will read or write, when known; 0: not (no percentage) */
    char at[PATH_MAX];
    int load_entries, have_format, bad_listing;
    int quiet;            /* nothing shown */
};

static int edit_text(const char *label, char *text, size_t size, int masked, struct ui_app *underlay);
static void help_screen(void *arg);

struct worker_output { struct job *job; int to; };

static int decimal(const char *text, long long *result)
{
    char *end;
    errno = 0;
    long long n = strtoll(text, &end, 10);
    if (errno || end == text || *end) return 0;
    *result = n;
    return 1;
}

static int take_message(const char *line, size_t len, void *arg)
{
    struct worker_output *out = arg;
    struct job *j = out->job;
    char *f[10];
    /* base_lines supplies the writable, NUL-terminated record buffer. */
    if (memchr(line, '\0', len)) { j->bad_listing |= j->load_entries; return 0; }
    int n = base_split_tsv((char *)line, f, sizeof f / sizeof *f);
    if (!n) return 0;
    switch (f[0][0]) {
    case 'E': {
        if (!j->load_entries || j->bad_listing) break;
        if (n != 10 || !f[1][0] || strlen(f[1]) >= ARCHIVE_LINE) goto bad_listing;
        if (!strcmp(f[1], ".")) break;
        char decoded[ARCHIVE_LINE];
        archive_decode(f[1], decoded, sizeof decoded, 0);
        if (strlen(decoded) >= PATH_MAX) goto bad_listing;
        int idx = node_at(f[1]);
        if (idx <= 0) goto bad_listing;
        if (!nodes[idx].implicit) break;
        long long size, mtime;
        if (!decimal(f[3], &size) || size < 0 || !decimal(f[4], &mtime) || (long long)(time_t)mtime != mtime)
            goto bad_listing;
        struct node *e = &nodes[idx];
        char text[PATH_MAX];
        e->implicit = 0;
        e->type = f[2][0] && strchr("dflho", f[2][0]) ? f[2][0] : 'o';
        e->size = size;
        e->mtime = (time_t)mtime;
        e->mode = (unsigned)strtoul(f[5], NULL, 8);
        archive_decode(f[6], text, sizeof text, 1); e->user = strdup(text);
        archive_decode(f[7], text, sizeof text, 1); e->group = strdup(text);
        archive_decode(f[8], text, sizeof text, 1); e->link = strdup(text);
        e->enc = f[9][0] == '1';
        if (!e->user || !e->group || !e->link) goto bad_listing;
        if (e->type == 'd') arc.dirs++;
        else {
            if (size > LLONG_MAX - arc.bytes) goto bad_listing;
            arc.files++;
            arc.bytes += size;
        }
        arc.encrypted |= e->enc;
        break;
    }
    case 'F':
        if (j->load_entries) {
            long long volumes;
            if (n != 9 || !decimal(f[6], &volumes) || volumes <= 0 || volumes > INT_MAX ||
                !decimal(f[7], &arc.packed) || arc.packed < 0) goto bad_listing;
            j->have_format = 1;
            arc.volumes = (int)volumes;
            archive_decode(f[1], arc.format, sizeof arc.format, 1);
            archive_decode(f[2], arc.filters, sizeof arc.filters, 1);
            archive_decode(f[3], arc.backend, sizeof arc.backend, 1);
            arc.headers = f[4][0] == '1';
            arc.readonly = f[5][0] == '1';
            archive_decode(f[8], arc.stem, sizeof arc.stem, 1);
        }
        break;
    case 'P':
        if (n >= 3 && decimal(f[1], &j->bytes)) base_copy_z(j->at, sizeof j->at, f[2]);
        break;
    case 'Q': {
        char reply[sizeof arc.password + 8] = "c\n";
        if (n >= 2 && !strcmp(f[1], "password")) {
            int again = n >= 3 && !strcmp(f[2], "again");
            if (again || !arc.have_password) {
                char pw[sizeof arc.password] = "", label[NAME_MAX * 4 + 64];
                snprintf(label, sizeof label, again ? _("Wrong password. Password for %s:") : _("Password for %s:"),
                         base_path_name(arc.path));
                arc.have_password = edit_text(label, pw, sizeof pw, 1, NULL) && pw[0];
                if (arc.have_password) base_copy_z(arc.password, sizeof arc.password, pw);
                explicit_bzero(pw, sizeof pw);
            }
            if (arc.have_password) snprintf(reply, sizeof reply, "p%s\n", arc.password);
        } else if (n >= 4 && !strcmp(f[1], "exists")) {
            int dir = f[3][0] == '1';
            char qline[PATH_MAX + 200], path[PATH_MAX];
            archive_decode(f[2], path, sizeof path, 1);
            snprintf(qline, sizeof qline, dir ? _("%s is there and not a folder.") : _("%s is there already."), path);
            /* TRANSLATORS: the letters and Esc are keys; keep them. */
            const char *btns[6] = { _("o: overwrite"), _("O: all"), _("s: skip"), _("S: all") };
            int keys[6] = { 'o', 'O', 's', 'S' }, nb = 4;
            if (!dir) { btns[nb] = _("r: rename"); keys[nb++] = 'r'; }
            btns[nb] = _("Esc: cancel"); keys[nb++] = 27;
            for (;;) {
                int r = ui_ask_buttons_run(&(struct ui_buttons){
                    .title = qline, .buttons = btns, .n = nb, .def = nb - 1, .cancel = nb - 1,
                    .keys = keys, .on_help = help_screen,
                });
                if (r == UI_FORM_QUIT) quit = 1;
                if (r < 0 || r >= nb || keys[r] == 27) break;
                char name[NAME_MAX + 1] = "";
                if (keys[r] == 'r') {
                    base_copy_z(name, sizeof name, base_path_name(path));
                    if (!edit_text(_("Another name:"), name, sizeof name, 0, NULL) || !name[0] || strchr(name, '/')) {
                        if (quit) break;
                        continue;
                    }
                }
                snprintf(reply, sizeof reply, "%c%s\n", keys[r], name);
                break;
            }
        }
        if (base_packet_send(out->to, reply, strlen(reply), NULL, 0, MSG_DONTWAIT) < 0) shutdown(out->to, SHUT_WR);
        explicit_bzero(reply, sizeof reply);
        break;
    }
    case 'W':
        if (n >= 3) {
            if (j->nwarnings < MAX_WARNINGS) {
                char p[PATH_MAX], why[256];
                archive_decode(f[1], p, sizeof p, 1);
                archive_decode(f[2], why, sizeof why, 1);
                char *warning = j->warnings[j->nwarnings++];
                base_copy_z(warning, sizeof j->warnings[0], p);
                base_append(warning, sizeof j->warnings[0], ": ", "%s", why);
            } else j->more_warnings++;
        }
        break;
    case 'D': if (n >= 2) { base_copy_z(j->done, sizeof j->done, f[1]); archive_decode(j->done, j->done, strlen(j->done) + 1, 0); } break;
    case 'H': if (n >= 4) for (int i = 0; i < 3; i++) archive_decode(f[1 + i], j->hashes[i], sizeof j->hashes[i], 1); break;
    case 'X': if (n >= 2) archive_decode(f[1], j->error, sizeof j->error, 1); break;
    }
    return 0;

bad_listing:
    j->bad_listing = 1;
    return 0;
}

static int worker_feed(const void *data, size_t size, void *arg) { return base_lines_feed(arg, data, size); }

/* archive-worker ARGS, showing title and its progress meanwhile (Esc
 * cancels), answering what it asks; first: a line it reads first. Its
 * status (WORKER_*), what it said in the caller-initialized j. */
static int run_worker(struct job *j, const char *title, char *const args[], const char *first)
{
    char *argv[512];
    int n = 0, answer[2];
    argv[n++] = "archive-worker";
    for (int i = 0; args[i]; i++) {
        if (n == 511) {
            base_copy_z(j->error, sizeof j->error, _("Too many files were selected."));
            return j->status = WORKER_FAILED;
        }
        argv[n++] = args[i];
    }
    argv[n] = NULL;
    struct passwd *pw = getpwuid(user_uid);
    struct worker_output output = { .job = j };
    static char buf[ARCHIVE_LINE * 2];
    struct base_lines lines = { .buf = buf, .cap = sizeof buf, .flags = BASE_LINES_LF,
                               .line = take_message, .arg = &output };
    struct base_child child;
    int rc, st, cancelled = 0, need_draw = 1, error = ENOENT;
    int64_t shown = -200;
    if (!pw) goto start_failed;
    unsigned sandbox_flags = BASE_SANDBOX_NNP;
    if (geteuid() == 0) {
        if (!pw->pw_uid || !pw->pw_gid) { error = EINVAL; goto start_failed; }
        sandbox_flags |= BASE_SANDBOX_NEWNET | BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_CLEAR_CAPS;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, answer) < 0) { error = errno; goto start_failed; }
    output.to = answer[0];
    {
        char env_home[PATH_MAX + 8], env_user[264];
        snprintf(env_home, sizeof env_home, "HOME=%s", user_home);
        snprintf(env_user, sizeof env_user, "USER=%s", pw->pw_name);
        char *const env[] = { env_home, env_user, "LANG=C.UTF-8", "PATH=/usr/bin", NULL };
        sigset_t none;
        sigemptyset(&none);
        rc = base_child_start(&child, &(struct base_child_spec){
            .path = WORKER_PATH, .argv = argv, .envp = env, .mask = &none,
            .map = &(struct base_fd_map){ answer[1], STDIN_FILENO }, .nmaps = 1,
            .sandbox = &(struct base_child_sandbox){
                .flags = sandbox_flags, .uid = pw->pw_uid, .gid = pw->pw_gid, .cwd = user_home,
            },
            .flags = BASE_CHILD_SESSION | BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL,
            .out = { .feed = worker_feed, .arg = &lines }, .grace_ms = 2000,
        });
        error = errno;
        close(answer[1]);
        if (rc < 0) { close(answer[0]); goto start_failed; }
    }
    if (first) {
        char line[sizeof arc.password + 2];
        snprintf(line, sizeof line, "%s\n", first);
        if (base_packet_send(answer[0], line, strlen(line), NULL, 0, MSG_DONTWAIT) < 0) base_child_terminate(&child);
        explicit_bzero(line, sizeof line);
    }
    do {
        int64_t now = base_monotonic_ms();
        if (!j->quiet && (need_draw || now - shown >= 200)) {
            int cols = screen_cols(), r = screen_rows() / 2 - 1;
            char line[64], at[PATH_MAX];
            screen_fill(0, 0, cols, screen_rows(), BG);
            ui_hits_clear();
            screen_bar(_("archive"), NULL);
            screen_text(2, r, title, ACCENT_TEXT, BG);
            if (j->bytes > 0 && j->total > 0) {
                int pct = base_clamp((int)(j->bytes >= j->total ? 100 : 100.0 * j->bytes / j->total), 0, 100), w = cols - 12;
                screen_fill(2, r + 1, w, 1, BAR_BG);
                screen_fill(2, r + 1, w * pct / 100, 1, ACCENT);
                snprintf(line, sizeof line, "%3d%%", pct);
                screen_text(w + 3, r + 1, line, FG, BG);
            } else if (j->bytes > 0) {
                char size[32];
                text_human_size(j->bytes, size, sizeof size);
                /* TRANSLATORS: %s is a size, such as "3.2 MiB"; "so far" means until now. */
                snprintf(line, sizeof line, _("%s so far"), size);
                screen_text(2, r + 1, line, DIM, BG);
            }
            archive_decode(j->at, at, sizeof at, 1);
            screen_text(2, r + 2, at, DIM, BG);
            /* TRANSLATORS: Esc is the key; keep it. */
            ui_button(2, r + 4, _("Esc: cancel"), HIT_JOB_CANCEL);
            screen_flush();
            shown = now;
            need_draw = 0;
        }
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        int timeout;
        size_t count = base_child_pollfds(&child, fds, &timeout);
        int key = key_poll_many(fds, count, timeout), mods = keys_modifiers();
        if (!j->quiet && (key == K_SHOWN || key == K_REPAINT)) need_draw = 1;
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
                if (act == ACT_QUIT) quit = 1;
            }
            need_draw = 1;
        }
        rc = base_child_step(&child, fds, count);
    } while (!rc);
    error = errno;
    close(answer[0]);
    base_child_close(&child);
    st = child.status;
    j->status = cancelled ? WORKER_CANCELLED : rc > 0 && WIFEXITED(st) && WEXITSTATUS(st) <= WORKER_PARTIAL
                ? WEXITSTATUS(st) : WORKER_FAILED;
    if (j->status == WORKER_PARTIAL && strcmp(args[0], "extract")) j->status = WORKER_FAILED;
    if (j->load_entries && lines.len) j->bad_listing = 1;
    if (rc < 0 && !j->error[0] && !cancelled && (!child.reaped || !WIFEXITED(st) || WEXITSTATUS(st) != 127))
        snprintf(j->error, sizeof j->error, _("archive-worker: %s."), strerror(error));
    if (j->status == WORKER_FAILED && !j->error[0])
        snprintf(j->error, sizeof j->error, _("archive-worker stopped (status %d)."), WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    if (j->status == WORKER_NO_PASSWORD) arc.have_password = 0;
    return j->status;

start_failed:
    snprintf(j->error, sizeof j->error, _("Cannot start archive-worker: %s."), strerror(error));
    return j->status = WORKER_FAILED;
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

/* A line typed at the bottom, after label; masked: shown as stars. 1 with
 * Enter, 0 with Esc (Ctrl+Q and the window's close too: quit). */
static int edit_text(const char *label, char *text, size_t size, int masked, struct ui_app *underlay)
{
    return ui_prompt_ask(&(struct ui_prompt){
        .line_flags = UI_LINE_SLASH_WORD, .on_help = help_screen, .quit_flag = &quit,
        .arg = underlay, .modal = { .underlay = underlay ? ui_app_underlay : NULL },
    }, label, text, size, masked ? UI_LINE_HIDDEN : 0) == 1;
}

/* The properties and worker diagnostics share the selectable detail screen. */
static int show_details(const char *title, const struct ui_kv_row *kv, int n,
                        const struct job *j, const char *why)
{
    char saved[sizeof ((struct job *)0)->error];
    if (why) base_copy_z(saved, sizeof saved, why);
    const char *error_text = j ? j->error : why ? saved : NULL;
    textsel_clear();
    for (;;) {
        int cols = screen_cols(), rows_n = screen_rows();
        screen_fill(0, 0, cols, rows_n, BG);
        ui_hits_clear();
        textsel_frame();
        screen_bar(_("archive"), NULL);
        screen_text(1, 1, title, j || why ? ERROR : ACCENT_TEXT, BG);
        if (error_text && error_text[0]) textsel_put_fit(1, 2, error_text, cols - 2, 1, ERROR, BG);
        if (j) {
            int r = 4;
            for (int i = 0; i < j->nwarnings && r < rows_n - 2; i++, r++)
                textsel_put_fit(3, r, j->warnings[i], cols - 4, 1, FG, BG);
            if (j->more_warnings) {
                char line[128];
                snprintf(line, sizeof line, P_("and %d more", "and %d more", j->more_warnings), j->more_warnings);
                textsel_put(3, r, line, DIM, BG);
            }
        } else {
            for (int i = 0, r = 3; i < n && r < rows_n - 1; i++) {
                if (!kv[i].value) continue;
                struct ui_kv_row line = kv[i];
                line.key_width = 24; line.indent = line.right_pad = 2;
                ui_kv_draw(&line, (struct ui_rect){ 0, r++, cols, 1 }, FG, BG, textsel_put);
            }
        }
        textsel_draw(ON_ACCENT, ACCENT);
        screen_text(1, rows_n - 1, _("Any key: back"), DIM, BG);
        screen_flush();
        int key, redraw = 0;
        for (;;) {
            key = key_get();
            if (key == K_ACT_HOME) continue;
            if (key == K_POINTER) {
                const struct pointer_event *e = pointer_last();
                if (e && textsel_pointer_copy(e, e->row >= 2 && e->row < screen_rows() - 1, NULL, NULL)) { redraw = 1; break; }
                if (!e || e->cancelled || !e->pressed || e->button != BTN_LEFT) continue;
            }
            int act = key_action(key, keys_modifiers());
            if (act == ACT_COPY) {
                char *text = textsel_get();
                if (text) { textsel_copy_to_notice(0, text, &notice); free(text); redraw = 1; break; }
            }
            if (act == ACT_QUIT) quit = 1;
            redraw = key == K_SHOWN || key == K_REPAINT;
            break;
        }
        if (!redraw) return 1;
    }
}

/* Report warnings on WORKER_DONE, or show error details on failure. Returns warning count. */
static int finish_job(const struct job *j, const char *warn_title, const char *fail_title)
{
    int done = j->status == WORKER_DONE || j->status == WORKER_PARTIAL;
    int nw = done ? j->nwarnings + j->more_warnings : 0;
    const char *title = j->status == WORKER_PARTIAL ? _("Extraction incomplete.") :
                        done ? (nw > 0 ? warn_title : NULL) : j->status != WORKER_CANCELLED ? fail_title : NULL;
    if (title) show_details(title, NULL, 0, j, NULL);
    return nw;
}

/* ---- The archive ---- */

/* The archive at path (arc.path itself too), read again: its tree, what it is. 0, or -1 (said). */
static int load_archive(const char *path)
{
    struct job j = { .load_entries = 1 };
    char title[PATH_MAX + 32], keep[ARCHIVE_LINE] = "";
    char **was_open = NULL;
    int nopen = 0;
    if (strcmp(path, arc.path) != 0) {
        explicit_bzero(arc.password, sizeof arc.password);
        arc.have_password = 0;
        base_copy_z(arc.path, sizeof arc.path, path);
    } else {
        /* The same archive again (after adding or removing): as it was shown. */
        if (main_app.list_sel < nrows) snprintf(keep, sizeof keep, "%s", nodes[rows[main_app.list_sel]].key);
        was_open = calloc((size_t)nnodes + 1, sizeof *was_open);
        for (int i = 1; was_open && i < nnodes; i++)
            if (nodes[i].open) was_open[nopen++] = strdup(nodes[i].key);
    }
    arc.files = arc.dirs = arc.encrypted = 0;
    arc.bytes = 0;
    arc.format[0] = '\0';
    snprintf(title, sizeof title, _("Loading %s..."), base_path_name(path));
    int loaded = start_tree() == 0 && run_worker(&j, title, (char *[]){ "list", arc.path, NULL }, NULL) == WORKER_DONE;
    loaded = loaded && !j.bad_listing && j.have_format;
    /* Each folder's entries in Ark's order: folders first, by name. */
    int *kids = NULL, cap = 0;
    for (int p = 0; loaded && p < nnodes; p++) {
        if (nodes[p].kids < 2) continue;
        if (nodes[p].kids > cap) {
            int *k = realloc(kids, (size_t)nodes[p].kids * sizeof *k);
            if (!k) { loaded = 0; break; }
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
    for (int i = 0; i < nopen; i++) {
        int n = loaded && was_open[i] ? find_node(was_open[i]) : -1;
        if (n > 0) nodes[n].open = 1;
        free(was_open[i]);
    }
    free(was_open);
    if (!loaded) {
        ui_notice_set(&notice, THEME_ERROR, "%s: %s", base_path_name(path), j.status == WORKER_NO_PASSWORD ? _("no password: not opened.") :
                      j.error[0] ? j.error : _("The archive listing is incomplete: too large, invalid, or out of memory."));
        arc.path[0] = arc.format[0] = '\0';
        arc.files = arc.dirs = arc.encrypted = arc.headers = arc.readonly = 0;
        arc.bytes = arc.packed = 0;
        start_tree();
        return -1;
    }
    build_rows(keep[0] ? find_node(keep) : -1);
    int nw = finish_job(&j, _("Opened with warnings."), NULL);
    if (nw > 0) ui_notice_set(&notice, THEME_ERROR, P_("Opened with %d warning.", "Opened with %d warnings.", nw), nw);
    else msg[0] = '\0';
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
    return main_app.list_sel >= nrows || nodes[rows[main_app.list_sel]].type == 'd' ? UI_CMD_HIDDEN : 0;
}

static const struct ui_command commands[] = {
    { .id = ARC_OPEN, .action = ACT_OPEN, .projections = UI_CMD_TOOLBAR, .name = N_("Open") },
    { .id = ARC_NEW, .action = ACT_NEW, .projections = UI_CMD_TOOLBAR, .name = N_("New") },
    { .id = ARC_PREVIEW, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Preview"), .state = entry_menu_state,
      .chords = (const struct ui_chord[]){ { '\n', 0 }, { '\n', KEYS_SHIFT } }, .nchords = 2 },
    { .id = ARC_EXTERNAL, .projections = UI_CMD_MENU, .name = N_("Open in External Application"), .state = entry_menu_state,
      .chords = (const struct ui_chord[]){ { 'o', 0 } }, .nchords = 1 },
    { .id = ARC_OPEN_WITH, .projections = UI_CMD_MENU, .name = N_("Open With..."), .state = entry_menu_state,
      .chords = (const struct ui_chord[]){ { 'O', 0 }, { 'O', KEYS_SHIFT } }, .nchords = 2 },
    { .id = ARC_EXTRACT, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Extract..."),
      .chords = (const struct ui_chord[]){ { 'e' & 0x1F, KEYS_CTRL } }, .nchords = 1 },
    { .id = ARC_EXTRACT_ALL, .projections = UI_CMD_MENU, .name = N_("Extract All..."),
      .chords = (const struct ui_chord[]){ { 'e' & 0x1F, KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = ARC_ADD, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Add Files..."), .state = entry_menu_state,
      .chords = (const struct ui_chord[]){ { 'a', KEYS_ALT }, { 'A', KEYS_ALT },
                                         { 'a', KEYS_ALT | KEYS_SHIFT }, { 'A', KEYS_ALT | KEYS_SHIFT } }, .nchords = 4 },
    { .id = ARC_REMOVE, .action = ACT_DELETE, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR,
      .name = N_("Remove from Archive"), .state = entry_menu_state },
    { .id = ARC_REMOVE, .action = ACT_DELETE_PERMANENT },
    { .id = ARC_TEST, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Test Integrity"),
      .chords = (const struct ui_chord[]){ { 't', KEYS_ALT }, { 'T', KEYS_ALT },
                                         { 't', KEYS_ALT | KEYS_SHIFT }, { 'T', KEYS_ALT | KEYS_SHIFT } }, .nchords = 4 },
    { .id = ARC_PROPERTIES, .action = ACT_PROPERTIES, .projections = UI_CMD_MENU | UI_CMD_TOOLBAR, .name = N_("Properties") },
    { .id = ARC_FIND, .action = ACT_FIND, .chords = (const struct ui_chord[]){ { '/', 0 }, { '/', KEYS_SHIFT } }, .nchords = 2 },
    { .id = ARC_FIND_NEXT, .action = ACT_FIND_NEXT },
    { .id = ARC_FIND_PREV, .action = ACT_FIND_PREV },
    { .id = ARC_MARK_ALL, .action = ACT_SELECT_ALL },
    { .id = ARC_MARK_NONE, .action = ACT_DESELECT },
    { .id = ARC_MARK, .chords = (const struct ui_chord[]){ { ' ', 0 }, { ' ', KEYS_SHIFT } }, .nchords = 2 },
    { .id = ARC_LEFT, .chords = (const struct ui_chord[]){ { K_LEFT, 0 }, { K_LEFT, KEYS_SHIFT } }, .nchords = 2 },
    { .id = ARC_RIGHT, .chords = (const struct ui_chord[]){ { K_RIGHT, 0 }, { K_RIGHT, KEYS_SHIFT } }, .nchords = 2 },
};

static const struct ui_command_set archive_commands = {
    .commands = commands, .count = sizeof commands / sizeof *commands, .invoke = invoke_command,
};

static void draw_header(struct ui_rect area, void *arg)
{
    (void)arg;
    int cols = area.cols, ws = 11, wm = 17, wp = cols >= 80 ? 11 : 0, wo = cols >= 110 ? 18 : 0;
    int wn = cols - 1 - ws - wm - wp - wo;
    char line[PATH_MAX + sizeof arc.format + sizeof arc.filters + 64];
    screen_fill(area.col, area.row, cols, 1, BAR_BG);
    ui_command_draw(&archive_commands, UI_CMD_TOOLBAR, (struct ui_rect){ 1, area.row, cols - 1, 1 }, HIT_COMMAND);
    if (arc.path[0]) {
        snprintf(line, sizeof line, "%s   %s%s%s%s%s", base_path_name(arc.path), arc.format,
                arc.filters[0] ? ", " : "", arc.filters, arc.readonly ? _("   read-only") : "",
                arc.encrypted || arc.headers ? _("   encrypted") : "");
    } else snprintf(line, sizeof line, "%s", _("No archive: Ctrl+O opens one, Ctrl+N makes a new one."));
    ui_draw_fit(1, area.row + 1, line, cols - 2, 1, ACCENT_TEXT, BG);
    if (filter[0]) {
        snprintf(line, sizeof line, _("Find: %s"), filter);
        int col = cols - ui_cells(line) - 1;
        screen_text(col > 0 ? col : 0, area.row + 1, line, ON_ACCENT, ACCENT);
    }
    screen_fill(area.col, area.row + 2, cols, 1, BAR_BG);
    screen_text(1, area.row + 2, _("Name"), DIM, BAR_BG);
    snprintf(line, sizeof line, "%*s", ws - 1, _("Size"));
    screen_text(1 + wn, area.row + 2, line, DIM, BAR_BG);
    screen_text(2 + wn + ws, area.row + 2, _("Modified"), DIM, BAR_BG);
    if (wp) screen_text(1 + wn + ws + wm, area.row + 2, _("Permissions"), DIM, BAR_BG);
    if (wo) screen_text(1 + wn + ws + wm + wp, area.row + 2, _("Owner"), DIM, BAR_BG);
}

static void format_time(time_t mtime, char *out, size_t size)
{
    struct tm t;
    if (!localtime_r(&mtime, &t) || !strftime(out, size, "%Y-%m-%d %H:%M", &t)) base_copy_z(out, size, "—");
}

static void draw_row(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused;
    (void)arg;
    const struct node *e = &nodes[rows[i]];
    int cols = screen_cols(), r = area.row;
    int ws = 11, wm = 17, wp = cols >= 80 ? 11 : 0, wo = cols >= 110 ? 18 : 0;
    int wn = cols - 1 - ws - wm - wp - wo;
    char cell[PATH_MAX], text[PATH_MAX], tm[32], perm[16];
    uint32_t bg = selected ? ACCENT : e->marked ? MARK : BG;
    uint32_t fg = selected ? ON_ACCENT : e->implicit ? DIM : FG;
    screen_fill(area.col, r, area.cols, 1, bg);
    int depth = 0;
    for (int p = e->parent; p > 0; p = nodes[p].parent) depth++;
    snprintf(text, sizeof text, "%*s%s%s%s", depth * 2, "",
             e->type == 'd' ? (e->open || filter[0] ? "- " : "+ ") : "  ", e->name, e->enc ? " *" : "");
    ui_draw_fit(1, r, text, wn - 1, 1, fg, bg);
    int c = 1 + wn;
    if (e->type == 'd') snprintf(text, sizeof text, P_("%d item", "%d items", e->kids), e->kids);
    else text_human_size(e->size, text, sizeof text);
    snprintf(cell, sizeof cell, "%*s", ws - 1, text);
    screen_text(c, r, cell, fg, bg);
    c += ws;
    if (e->mtime && !e->implicit) {
        format_time(e->mtime, tm, sizeof tm);
        screen_text(c + 1, r, tm, fg, bg);
    }
    c += wm;
    if (wp && !e->implicit) {
        static const char bits[] = "rwxrwxrwx";
        perm[0] = e->type == 'd' ? 'd' : e->type == 'l' ? 'l' : '-';
        for (int b = 0; b < 9; b++) perm[1 + b] = (e->mode >> (8 - b)) & 1 ? bits[b] : '-';
        perm[10] = '\0';
        screen_text(c, r, perm, fg, bg);
    }
    c += wp;
    if (wo && e->user && (e->user[0] || e->group[0])) {
        snprintf(text, sizeof text, "%s:%s", e->user, e->group);
        ui_draw_fit(c, r, text, wo - 1, 1, fg, bg);
    }
}

static int app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                     const struct ui_pointer *ptr, void *arg);

static char status_buf[PATH_MAX + 256];
static void sync_app(struct ui_app *app, void *arg);

static struct ui_app main_app = {
    .header_rows = 3,
    .draw_header = draw_header,
    .draw_row = draw_row,
    .wheel_moves_sel = 1,
    .focus = UI_FOCUS_LIST,
    .timeout_ms = -1,
    .notice = status_buf, .notice_role = THEME_FG,
    .on_event = app_event,
    .on_sync = sync_app,
    .help.lines = archive_keys,
};

static void sync_app(struct ui_app *app, void *arg)
{
    (void)arg;
    app->bar_title = _("archive");
    app->help.title = _("Archive keys");
    app->list_count = nrows;
    if (app->list_sel >= nrows) app->list_sel = nrows ? nrows - 1 : 0;
    app->notice_buf = msg[0] ? &notice : NULL;
    if (!app->notice_buf) {
        char a[32], b[32];
        int marked = 0;
        long long bytes = 0;
        for (int i = 1; i < nnodes; i++) if (nodes[i].marked) {
            marked++;
            bytes += nodes[i].size > LLONG_MAX - bytes ? LLONG_MAX - bytes : nodes[i].size;
        }
        if (marked) {
            text_human_size(bytes, a, sizeof a);
            snprintf(status_buf, sizeof status_buf, P_("%d entry marked (%s)", "%d entries marked (%s)", marked), marked, a);
        } else if (app->list_sel < nrows) {
            const struct node *e = &nodes[rows[app->list_sel]];
            char path[PATH_MAX];
            archive_decode(e->key, path, sizeof path, 1);
            if (e->link && e->link[0]) snprintf(status_buf, sizeof status_buf, "%s -> %s", path, e->link);
            else {
                text_human_size(e->size, a, sizeof a);
                snprintf(status_buf, sizeof status_buf, "%s   %s%s", path, e->type == 'd' ? "" : a, e->enc ? _("   encrypted") : "");
            }
        } else {
            text_human_size(arc.bytes, a, sizeof a);
            text_human_size(arc.packed, b, sizeof b);
            snprintf(status_buf, sizeof status_buf, _("%d files, %d folders: %s (%s packed)"), arc.files, arc.dirs, a, b);
        }
    }
    /* TRANSLATORS: key names (Enter, Ctrl+E, Alt+A, Del, Alt+T, Alt+Return, Ctrl+F, Ctrl+Q, F1); keep them. */
    app->footer = _("Enter preview  o open  Ctrl+E extract  Alt+A add  Del remove  "
                        "Alt+T test  Alt+Return properties  Ctrl+F find  Ctrl+Q quit  F1 help");
}

/* ---- Preview and open ---- */

/* The folder of this run's preview number seq: 0, or -1 when its path is too long. */
static int preview_dir(char *out, size_t size, int seq)
{
    return snprintf(out, size, "%s/%s/%d-%d", user_home, ARCHIVE_PREVIEW_DIR, (int)getpid(), seq) < (int)size ? 0 : -1;
}

/* ARC_PREVIEW (the framebuffer program for its type, as Ark's internal
 * viewer), ARC_EXTERNAL (its application), or ARC_OPEN_WITH (home asks). */
static void open_entry(int command)
{
    char path[PATH_MAX], dir[PATH_MAX], key[ARCHIVE_LINE], title[PATH_MAX + 32], type[OPEN_TYPE], names[8][OPEN_NAME];
    const char *with = command == ARC_OPEN_WITH ? "ask" : NULL;
    if (main_app.list_sel >= nrows) return;
    struct node *e = &nodes[rows[main_app.list_sel]];
    if (e->type == 'd') { e->open = !e->open; build_rows(rows[main_app.list_sel]); return; }
    if (preview_dir(dir, sizeof dir, ++preview_seq) < 0) return;
    snprintf(key, sizeof key, "%s", e->key);
    snprintf(title, sizeof title, _("Extracting %s..."), e->name);
    struct job j = { .total = e->size };
    run_worker(&j, title, (char *[]){ "extract", arc.path, dir, key, NULL }, NULL);
    finish_job(&j, _("Extracted with warnings."), _("It could not be extracted."));
    if (j.status != WORKER_DONE) return;
    archive_decode(key, key, strlen(key) + 1, 0);
    int len = snprintf(path, sizeof path, "%s/%s", dir, base_path_name(key));
    if (len < 0 || len >= (int)sizeof path) return;
    if (command == ARC_PREVIEW) {
        int user = base_user_enter();
        int typed = user >= 0 && base_user_leave(user, open_type(path, type, sizeof type)) == 0;
        int n = typed ? open_candidates(type, names, 8) : 0;
        for (int i = 0; i < n && !with; i++)
            if (!strncmp(names[i], OPEN_PROGRAM, strlen(OPEN_PROGRAM))) with = names[i];
        if (!with) {
            /* TRANSLATORS: o is the key; keep it. */
            ui_notice_set(&notice, THEME_ERROR, _("Nothing here previews %s: o opens it in its application."), typed ? type : base_path_name(path));
            return;
        }
    }
    if (open_in_home(with, path) < 0) {
        ui_notice_set(&notice, THEME_ERROR, wl_backend_requested() > 0
                      ? _("Could not open %s on the shared display. See the log for the reason.")
                      : _("Cannot ask home to open %s."), base_path_name(path));
    } else ui_notice_set(&notice, THEME_ACCENT_TEXT, _("Open request accepted for %s."), base_path_name(path));
}

/* ---- Dialogs ---- */

/* Ark's extraction dialog. */
struct extraction {
    char dest[PATH_MAX], sub[NAME_MAX + 1];
    int use_sub, auto_sub, selected, preserve, close_after;
};

/* Ark's create dialog (with its compression options). */
struct creation {
    char folder[PATH_MAX], name[NAME_MAX + 1], password[sizeof arc.password];
    int type, level, encrypt_list, volumes;
    long long volume_mb;
};

static int pick_path(const char *from, const char *keep, int want_dir, const char *what, char *out, size_t size)
{
    int picked = files_pick(from, keep, want_dir ? "inode/directory" : "", what, out, size);
    if (!picked) quit |= files_close_asked();
    return picked;
}

enum {
    EX_DEST = 1, EX_SUB, EX_SCOPE, EX_PRESERVE, EX_CLOSE, EX_SUBMIT,
    CR_FOLDER = 10, CR_NAME, CR_TYPE, CR_LEVEL, CR_PASS, CR_ENCLIST, CR_METHOD, CR_VOL, CR_SUBMIT,
};

struct dialog_ctx {
    struct extraction *x;
    int can_select;
    struct creation *c;
};

static int dialog_fmt(int idx, char *buf, size_t size, void *arg)
{
    const struct dialog_ctx *ctx = arg;
    char pad[96], val[128];
    if (!ctx->c) {
        const struct extraction *x = ctx->x;
        snprintf(buf, size, "%s [%c] %s", ui_pad(pad, sizeof pad, _("Extraction into subfolder:"), 30),
                 x->use_sub ? 'x' : ' ', x->sub);
        return 0;
    }
    const struct creation *c = ctx->c;
    const struct archive_type *t = &archive_types[c->type];
    if (idx == 1) {
        snprintf(buf, size, "%s %s%s", ui_pad(pad, sizeof pad, _("Filename:"), 26),
                 c->name, archive_ends_with(c->name, t->suffix) ? "" : t->suffix);
    } else if (idx == 2) {
        snprintf(buf, size, "%s < %s (%s) >", ui_pad(pad, sizeof pad, _("Type:"), 26), _(t->name), t->suffix);
    } else {
        if (c->volumes) snprintf(val, sizeof val, _("[x] volumes of %lld MB"), c->volume_mb);
        else base_copy_z(val, sizeof val, "[ ]");
        snprintf(buf, size, "%s %s", ui_pad(pad, sizeof pad, _("Multi-volume archive:"), 26), val);
    }
    return 0;
}

static int dialog_on_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods;
    struct dialog_ctx *ctx = arg;
    struct extraction *x = ctx->x;
    struct creation *c = ctx->c;
    int activate = key == '\n' || key == K_POINTER;
    switch (id) {
    case EX_DEST: case CR_FOLDER: {
        int extract = id == EX_DEST;
        char *dest = extract ? x->dest : c->folder;
        size_t size = extract ? sizeof x->dest : sizeof c->folder;
        if (activate) pick_path(dest, NULL, 1, extract ? _("Extract to: o chooses the selected folder.") :
                               _("Create in: o chooses the selected folder."), dest, size);
        else if (extract && key == K_F1 + 1) edit_text(_("Destination:"), dest, size, 0, NULL);
        else return extract;
        break;
    }
    case EX_SUB:
        if (key == ' ') { x->use_sub = !x->use_sub; return 1; }
        if (!activate) return 0;
        if (edit_text(_("Subfolder:"), x->sub, sizeof x->sub, 0, NULL)) x->use_sub = 1;
        break;
    case EX_SCOPE: return !ctx->can_select && (key == ' ' || activate || dir);
    case CR_TYPE: {
        if (!activate && !dir) return 0;
        enum { ntypes = sizeof archive_types / sizeof *archive_types - 1 };
        if (dir) c->type = (c->type + (dir > 0 ? 1 : ntypes - 1)) % ntypes;
        else {
            enum { count = ntypes < 15 ? ntypes : 15 };
            const char *items[count + 1];
            for (int i = 0; i < count; i++) items[i] = _(archive_types[i].name);
            items[count] = NULL;
            int got = ui_menu(34, 5, items);
            if (got == UI_MENU_QUIT) { quit = 1; return UI_FORM_QUIT; }
            if (got >= 0) c->type = got;
        }
        c->level = archive_types[c->type].ldef;
        return 1;
    }
    case CR_PASS: {
        if (!activate) return 0;
        char pw[sizeof c->password] = "", again[sizeof c->password] = "";
        if (edit_text(_("Password:"), pw, sizeof pw, 1, NULL) &&
            (!pw[0] || edit_text(_("Confirm password:"), again, sizeof again, 1, NULL))) {
            if (!strcmp(pw, again) || !pw[0]) base_copy_z(c->password, sizeof c->password, pw);
            else ui_notice_set(&notice, THEME_ERROR, "%s", _("The passwords do not match."));
        }
        explicit_bzero(pw, sizeof pw);
        explicit_bzero(again, sizeof again);
        break;
    }
    case CR_VOL: {
        if (key == ' ') { c->volumes = !c->volumes; return 1; }
        if (!activate) return 0;
        char text[32];
        snprintf(text, sizeof text, "%lld", c->volume_mb);
        if (edit_text(_("Volume size (MB):"), text, sizeof text, 0, NULL)) {
            long long mb;
            if (decimal(text, &mb) && mb > 0 && mb <= LLONG_MAX / 1000000) { c->volume_mb = mb; c->volumes = 1; }
            else ui_notice_set(&notice, THEME_ERROR, "%s", _("Invalid volume size."));
        }
        break;
    }
    default: return 0;
    }
    return quit ? UI_FORM_QUIT : 1;
}

static int dialog_validate(void *arg)
{
    const struct dialog_ctx *ctx = arg;
    if (!ctx->c) {
        const struct extraction *x = ctx->x;
        if (!x->dest[0]) { ui_notice_set(&notice, THEME_ERROR, "%s", _("Where to? No destination.")); return 0; }
        if (x->use_sub && (!x->sub[0] || strchr(x->sub, '/'))) {
            ui_notice_set(&notice, THEME_ERROR, "%s", _("The subfolder needs a name (without /)."));
            return 0;
        }
        return 1;
    }
    const struct creation *c = ctx->c;
    const struct archive_type *t = &archive_types[c->type];
    char path[PATH_MAX];
    struct stat st;
    if (!c->name[0] || strchr(c->name, '/') ||
        snprintf(path, sizeof path, "%s/%s%s", c->folder, c->name, archive_ends_with(c->name, t->suffix) ? "" : t->suffix) >= (int)sizeof path) {
        ui_notice_set(&notice, THEME_ERROR, "%s", _("The archive needs a name (without /)."));
        return 0;
    }
    if (base_user_stat(path, &st, 1) == 0) { ui_notice_set(&notice, THEME_ERROR, _("%s is there already."), base_path_name(path)); return 0; }
    if (t->password == 2 && c->password[0] && access(ARCHIVE_7Z, X_OK) != 0) {
        ui_notice_set(&notice, THEME_ERROR, "%s", _("A 7z archive with a password needs 7-Zip (settings: Optional Components)."));
        return 0;
    }
    return 1;
}

static int creation_rebuild(struct ui_field *out, int max, void *arg);

static int archive_dialog(struct dialog_ctx *ctx, const char *title)
{
    struct ui_form form = {
        .bar_title = _("archive"), .info = { title }, .show_back = 1, .tab_nav = 1,
        .notice = msg, .on_help = help_screen,
        .on_action = dialog_on_action, .validate = dialog_validate, .arg = ctx,
    };
    const char *scopes[2] = { _("All files"), _("Selected files only") };
    const struct ui_field_spec spec[] = {
        { .id = EX_DEST, .label = N_("Destination:"), .kind = UI_FIELD_TEXT,
          .offset = offsetof(struct extraction, dest), .size = sizeof ctx->x->dest },
        { .id = EX_SUB, .label = N_("Extraction into subfolder:"), .kind = UI_FIELD_ACTION },
        { .id = EX_SCOPE, .label = N_("Extract:"), .kind = UI_FIELD_CHOICE,
          .offset = offsetof(struct extraction, selected), .options = scopes, .noptions = 2,
          .flags = ctx->can_select ? 0 : UI_FIELD_READONLY },
        { .id = EX_PRESERVE, .label = N_("Preserve paths when extracting:"), .kind = UI_FIELD_TOGGLE,
          .offset = offsetof(struct extraction, preserve) },
        { .id = EX_CLOSE, .label = N_("Close after extraction:"), .kind = UI_FIELD_TOGGLE,
          .offset = offsetof(struct extraction, close_after) },
        { .id = EX_SUBMIT, .label = N_("Extract"), .kind = UI_FIELD_SUBMIT },
    };
    struct ui_field fields[sizeof spec / sizeof *spec];
    if (ctx->c) {
        form.footer = _("Up/Down: line   Enter: edit or choose   Left/Right: type, level   Space: switch   Esc: cancel");
        form.label_width = 26;
        form.initial_sel = 1;
        form.rebuild = creation_rebuild;
    } else {
        form.footer = _("Up/Down: line   Enter: choose or edit   Space: switch   F2: type the destination   Esc: cancel");
        form.label_width = 30;
        form.nfields = (int)ui_form_emit_fields(fields, sizeof fields / sizeof *fields, spec, sizeof spec / sizeof *spec, ctx->x, 0, NULL);
        form.fields = fields;
        fields[1].format = dialog_fmt;
    }
    msg[0] = '\0';
    int r = ui_form_run(&form);
    quit |= r == UI_FORM_QUIT;
    if (ctx->c && r != 1) explicit_bzero(ctx->c->password, sizeof ctx->c->password);
    return r == 1;
}

/* The defaults as Ark's: here (the archive's folder), into a subfolder
 * named as the archive when it holds more than one thing. */
static void extraction_defaults(struct extraction *x, int selected)
{
    memset(x, 0, sizeof *x);
    archive_dir_of(arc.path, x->dest, sizeof x->dest);
    int single_folder = nnodes && nodes[0].kids == 1 && nodes[nodes[0].first].type == 'd';
    snprintf(x->sub, sizeof x->sub, "%s", single_folder ? nodes[nodes[0].first].name : arc.stem);
    x->use_sub = nnodes && nodes[0].kids > 1;
    x->selected = selected;
    x->preserve = 1;
}

/* Marks take precedence over the cursor. The worker argv takes up to 500.
 * When bytes is non-NULL, estimate progress over the complete selection, including descendants. */
static int chosen_entries(char **keys, long long *bytes)
{
    int n = 0, current = main_app.list_sel < nrows ? rows[main_app.list_sel] : -1;
    for (int i = 1; i < nnodes; i++) if (nodes[i].marked) {
        if (n == 500) return -1;
        keys[n++] = nodes[i].key;
    }
    int any = n > 0;
    if (!any && current >= 0) keys[n++] = nodes[current].key;
    keys[n] = NULL;
    if (bytes) {
        long long sum = 0;
        for (int i = 1; i < nnodes; i++) {
            if (nodes[i].type == 'd') continue;
            for (int k = i; k > 0; k = nodes[k].parent) {
                if (any ? nodes[k].marked : k == current) { sum += nodes[i].size; break; }
            }
        }
        *bytes = sum;
    }
    return n;
}

/* Extract as x says: the worker's status. */
static int extract_with(const struct extraction *x, int batch_direct)
{
    struct job j = { 0 };
    char *args[520], title[PATH_MAX + 32];
    int n = 0;
    args[n++] = "extract";
    if (x->preserve) args[n++] = "-p";
    if (x->use_sub) { args[n++] = "-n"; args[n++] = (char *)x->sub; }
    else if (x->auto_sub) args[n++] = "-s";
    args[n++] = arc.path;
    args[n++] = (char *)x->dest;
    args[n] = NULL;
    if (x->selected && chosen_entries(args + n, &j.total) < 0)
        return show_details(_("Extraction failed."), NULL, 0, NULL, _("Too many files were selected."));
    if (!x->selected) j.total = arc.bytes;
    snprintf(title, sizeof title, _("Extracting %s..."), base_path_name(arc.path));
    run_worker(&j, title, args, NULL);
    int nw = finish_job(&j, _("Extracted with warnings."), !batch_direct && j.status == WORKER_NO_PASSWORD
                        ? _("No password: nothing extracted.") : _("Extraction failed."));
    if (batch_direct) return j.status;
    if (j.status == WORKER_PARTIAL) ui_notice_set(&notice, THEME_ERROR, _("Extraction incomplete: some files were extracted to %s."), j.done);
    else if (nw > 0) ui_notice_set(&notice, THEME_ERROR, P_("Extracted to %s (%d warning).", "Extracted to %s (%d warnings).", nw), j.done, nw);
    else if (j.status == WORKER_DONE) ui_notice_set(&notice, THEME_ACCENT_TEXT, _("Extracted to %s."), j.done);
    else ui_notice_set(&notice, THEME_ERROR, "%s", j.status == WORKER_CANCELLED ? _("Extraction cancelled.") : _("Extraction failed."));
    return j.status;
}

static int creation_rebuild(struct ui_field *out, int max, void *arg)
{
    struct creation *c = ((struct dialog_ctx *)arg)->c;
    const struct archive_type *t = &archive_types[c->type];
    if (c->password[0] && !t->password) explicit_bzero(c->password, sizeof c->password);
    if (!c->password[0] || t->password != 2) c->encrypt_list = 0;
    enum { M_LEVEL = 1u, M_PASS = 2u, M_ENCLIST = 4u, M_METHOD = 8u };
    unsigned modes = (t->lmax ? M_LEVEL : 0u) | (t->password ? M_PASS : 0u) |
                     (t->password == 2 && c->password[0] ? M_ENCLIST : 0u) |
                     (t->password == 1 && c->password[0] ? M_METHOD : 0u);
    const struct ui_field_spec spec[] = {
        { .id = CR_FOLDER, .label = _("Folder:"), .kind = UI_FIELD_TEXT,
          .offset = offsetof(struct creation, folder), .size = sizeof c->folder },
        { .id = CR_NAME, .label = _("Filename:"), .kind = UI_FIELD_TEXT,
          .offset = offsetof(struct creation, name), .size = sizeof c->name },
        { .id = CR_TYPE, .label = _("Type:"), .kind = UI_FIELD_ACTION },
        { .id = CR_LEVEL, .modes = M_LEVEL, .label = _("Compression level:"), .kind = UI_FIELD_INT,
          .offset = offsetof(struct creation, level), .size = sizeof c->level, .min = t->lmin, .max = t->lmax, .step = 1 },
        { .id = CR_PASS, .modes = M_PASS, .label = _("Password:"), .kind = UI_FIELD_TEXT,
          .offset = offsetof(struct creation, password), .size = sizeof c->password },
        { .id = CR_ENCLIST, .modes = M_ENCLIST, .label = _("Encrypt the file list too:"), .kind = UI_FIELD_TOGGLE,
          .offset = offsetof(struct creation, encrypt_list), .size = sizeof c->encrypt_list },
        { .id = CR_METHOD, .modes = M_METHOD, .label = _("Encryption method:"), .kind = UI_FIELD_STATIC,
          .hint = "AES-256", .flags = UI_FIELD_READONLY },
        { .id = CR_VOL, .label = _("Multi-volume archive:"), .kind = UI_FIELD_ACTION },
        { .id = CR_SUBMIT, .label = _("Create"), .kind = UI_FIELD_SUBMIT },
    };
    size_t n = ui_form_emit_fields(out, (size_t)max, spec, sizeof spec / sizeof *spec, c, modes, NULL);
    for (size_t i = 0; i < n; i++) {
        out[i].spec = NULL;
        if (out[i].id == CR_NAME || out[i].id == CR_TYPE || out[i].id == CR_VOL) out[i].format = dialog_fmt;
        if (out[i].id == CR_PASS) out[i].text_flags = UI_LINE_HIDDEN;
    }
    return (int)n;
}

/* The archive c describes made of names in dir: the worker's status (done:
 * its path in made). */
static int create_with(const struct creation *c, const char *dir, char **names, int n, char *made, size_t size)
{
    struct job j = { 0 };
    char *args[520], path[PATH_MAX], level[16], vol[32], title[PATH_MAX + 32];
    const char *suffix = archive_types[c->type].suffix;
    int k = 0;
    if (snprintf(path, sizeof path, "%s/%s%s", c->folder, c->name, archive_ends_with(c->name, suffix) ? "" : suffix) >= (int)sizeof path)
        return WORKER_FAILED;
    args[k++] = "create";
    if (archive_types[c->type].lmax) { snprintf(level, sizeof level, "%d", c->level); args[k++] = "-l"; args[k++] = level; }
    if (c->volumes) {
        if (c->volume_mb <= 0 || c->volume_mb > LLONG_MAX / 1000000)
            return show_details(_("The archive could not be made."), NULL, 0, NULL, _("Invalid volume size."));
        snprintf(vol, sizeof vol, "%lld", c->volume_mb * 1000000);
        args[k++] = "-v";
        args[k++] = vol;
    }
    if (c->password[0]) args[k++] = "-P";
    if (c->encrypt_list) args[k++] = "-H";
    args[k++] = path;
    args[k++] = (char *)dir;
    for (int i = 0; i < n && k < 518; i++) args[k++] = names[i];
    args[k] = NULL;
    snprintf(title, sizeof title, _("Compressing into %s..."), base_path_name(path));
    run_worker(&j, title, args, c->password[0] ? c->password : NULL);
    if (j.status == WORKER_DONE) base_copy_z(made, size, j.done);
    finish_job(&j, _("Archive made with warnings."), _("The archive could not be made."));
    return j.status;
}

/* What files_pick chose to add: a file or a folder (asked first). 1 with
 * its folder in dir and its name in name. */
static void archive_folder(char *out, size_t size)
{
    if (arc.path[0]) archive_dir_of(arc.path, out, size);
    else base_copy_z(out, size, user_home);
}

static int pick_to_add(char *dir, size_t dsize, char *name, size_t nsize)
{
    const char *items[] = { _("Add a file..."), _("Add a folder..."), NULL };
    char out[PATH_MAX], from[PATH_MAX];
    int got = ui_menu(2, 2, items);
    if (got == UI_MENU_QUIT) { quit = 1; return 0; }
    if (got < 0) return 0;
    archive_folder(from, sizeof from);
    if (!pick_path(from, NULL, got,
                   got ? _("Add: o chooses the selected folder.") : _("Add: Enter chooses the selected file."),
                   out, sizeof out)) return 0;
    archive_dir_of(out, dir, dsize);
    base_copy_z(name, nsize, base_path_name(out));
    return 1;
}

/* ---- Keys and the pointer ---- */

static void absolute(const char *path, char *out, size_t size)
{
    char real[PATH_MAX];
    int user = base_user_enter();
    int ok = user >= 0 && base_user_leave(user, realpath(path, real) != NULL);
    snprintf(out, size, "%s", ok ? real : path);
}

static int invoke_command(int id, void *arg)
{
    (void)arg;
    struct node *e = main_app.list_sel < nrows ? &nodes[rows[main_app.list_sel]] : NULL;
    msg[0] = '\0';
    if (id == ARC_ADD || id == ARC_REMOVE) {
        if (!arc.path[0]) { ui_notice_set(&notice, THEME_ERROR, "%s", _("No archive is open.")); return 1; }
        if (arc.readonly) { ui_notice_set(&notice, THEME_ERROR, "%s", _("The archive can only be read.")); return 1; }
    }
    switch (id) {
    case ARC_OPEN: {
        char from[PATH_MAX], out[PATH_MAX];
        archive_folder(from, sizeof from);
        if (!pick_path(from, arc.path[0] ? base_path_name(arc.path) : NULL, 0,
                       _("Open an archive: Enter chooses it."), out, sizeof out)) break;
        filter[0] = '\0';
        load_archive(out);
        break;
    }
    case ARC_NEW: {
        struct creation c = { .level = archive_types[0].ldef, .volume_mb = 100 };
        char dir[PATH_MAX], name[NAME_MAX + 1], made[PATH_MAX];
        archive_folder(c.folder, sizeof c.folder);
        base_copy_z(c.name, sizeof c.name, _("Archive"));
        if (!archive_dialog(&(struct dialog_ctx){ .c = &c }, _("New archive"))) break;
        /* As Ark's: written when something is added to it. */
        if (!pick_to_add(dir, sizeof dir, name, sizeof name)) {
            ui_notice_set(&notice, THEME_ERROR, "%s", _("Nothing added: no archive made."));
            explicit_bzero(c.password, sizeof c.password);
            break;
        }
        char *names[] = { name };
        if (create_with(&c, dir, names, 1, made, sizeof made) == WORKER_DONE && load_archive(made) == 0 && c.password[0]) {
            base_copy_z(arc.password, sizeof arc.password, c.password);
            arc.have_password = 1;
        }
        explicit_bzero(c.password, sizeof c.password);
        break;
    }
    case ARC_PREVIEW: case ARC_EXTERNAL: case ARC_OPEN_WITH: open_entry(id); break;
    case ARC_EXTRACT: case ARC_EXTRACT_ALL: {
        /* The selection, as Ark's, is what is marked; with nothing marked,
         * "Selected files only" is the entry at the cursor. */
        struct extraction x;
        int marked = 0;
        if (!arc.path[0]) break;
        for (int i = 1; i < nnodes; i++) marked |= nodes[i].marked;
        extraction_defaults(&x, id != ARC_EXTRACT_ALL && marked);
        if (archive_dialog(&(struct dialog_ctx){ .x = &x, .can_select = nrows > 0 }, _("Extract")) &&
            extract_with(&x, 0) == WORKER_DONE && x.close_after) quit = 1;
        break;
    }
    case ARC_ADD: {
        struct job j = { 0 };
        char dir[PATH_MAX], name[NAME_MAX + 1], inside[ARCHIVE_LINE], title[PATH_MAX + 32];
        if (!pick_to_add(dir, sizeof dir, name, sizeof name)) break;
        base_copy_z(inside, sizeof inside, !e ? "" : e->type == 'd' ? e->key : nodes[e->parent].key);
        char *args[7] = { "add" };
        int n = 1;
        if (inside[0]) { args[n++] = "-i"; args[n++] = inside; }
        args[n++] = arc.path;
        args[n++] = dir;
        args[n] = name;
        snprintf(title, sizeof title, _("Adding %s..."), name);
        run_worker(&j, title, args, NULL);
        if (j.status == WORKER_DONE) load_archive(arc.path);
        int nw = finish_job(&j, _("Added with warnings."), _("Nothing was added."));
        if (nw > 0) ui_notice_set(&notice, THEME_ERROR, P_("%s added (%d warning).", "%s added (%d warnings).", nw), name, nw);
        else if (j.status == WORKER_DONE) ui_notice_set(&notice, THEME_ACCENT_TEXT, _("%s added."), name);
        break;
    }
    case ARC_REMOVE: {
        struct job j = { 0 };
        char *args[520], question[256];
        long long selected_bytes = 0;
        args[0] = "delete";
        args[1] = arc.path;
        int n = chosen_entries(args + 2, &selected_bytes);
        if (n < 0) ui_notice_set(&notice, THEME_ERROR, "%s", _("Too many files were selected."));
        if (n <= 0) break;
        snprintf(question, sizeof question, P_("Remove %d entry from the archive?", "Remove %d entries from the archive?", n), n);
        if (ui_ask_yes_run(&(struct ui_yes_spec){ .title = question, .on_help = help_screen, .quit_flag = &quit }) != 1) break;
        j.total = arc.bytes > selected_bytes ? arc.bytes - selected_bytes : 0;
        run_worker(&j, _("Removing..."), args, NULL);
        if (j.status == WORKER_DONE) load_archive(arc.path);
        int nw = finish_job(&j, _("Removed with warnings."), _("Nothing was removed."));
        if (nw > 0) ui_notice_set(&notice, THEME_ERROR, P_("Removed with %d warning.", "Removed with %d warnings.", nw), nw);
        else if (j.status == WORKER_DONE) ui_notice_set(&notice, THEME_ACCENT_TEXT, P_("%d entry removed.", "%d entries removed.", n), n);
        break;
    }
    case ARC_TEST: {
        struct job j = { .total = arc.bytes };
        if (!arc.path[0]) break;
        run_worker(&j, _("Testing the archive..."), (char *[]){ "test", arc.path, NULL }, NULL);
        int nw = finish_job(&j, _("The archive passed the integrity test with warnings."),
                            _("The archive failed the integrity test."));
        if (nw > 0) ui_notice_set(&notice, THEME_ERROR, P_("Integrity test finished with %d warning.",
                                  "Integrity test finished with %d warnings.", nw), nw);
        else if (j.status == WORKER_DONE)
            ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("The archive passed the integrity test."));
        else if (j.status != WORKER_CANCELLED)
            ui_notice_set(&notice, THEME_ERROR, "%s", _("The archive failed the integrity test."));
        break;
    }
    case ARC_PROPERTIES: {
        /* Ark's properties dialog. */
        struct job j = { 0 };
        struct stat st;
        char a[32], b[32], when[64] = "", type[OPEN_TYPE] = "", kind[300], vols[16], count[128], ratio[32];
        if (!arc.path[0]) break;
        run_worker(&j, _("Reading the archive..."), (char *[]){ "hash", arc.path, NULL }, NULL);
        int user = base_user_enter();
        if (user >= 0) {
            if (stat(arc.path, &st) == 0) format_time(st.st_mtime, when, sizeof when);
            if (base_user_leave(user, open_type(arc.path, type, sizeof type)) != 0) type[0] = '\0';
        }
        text_human_size(arc.bytes, a, sizeof a);
        text_human_size(arc.packed, b, sizeof b);
        snprintf(kind, sizeof kind, "%s%s%s", arc.format, arc.filters[0] ? ", " : "", arc.filters);
        snprintf(count, sizeof count, _("%d (%d files, %d folders)"), arc.files + arc.dirs, arc.files, arc.dirs);
        snprintf(ratio, sizeof ratio, "%.1f%%", arc.bytes > 0 ? 100.0 * (double)arc.packed / (double)arc.bytes : 0.0);
        snprintf(vols, sizeof vols, "%d", arc.volumes);
        const struct ui_kv_row kv[] = {
            { .key = _("Archive name:"), .value = base_path_name(arc.path) },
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
        show_details(_("Properties"), kv, sizeof kv / sizeof *kv, NULL, NULL);
        break;
    }
    case ARC_FIND: if (edit_text(_("Find:"), filter, sizeof filter, 0, &main_app)) build_rows(-1); break;
    case ARC_FIND_NEXT: case ARC_FIND_PREV: {
        int dir = id == ARC_FIND_NEXT ? 1 : -1;
        for (int i = main_app.list_sel + dir; filter[0] && i >= 0 && i < nrows; i += dir)
            if (str_find_ci(nodes[rows[i]].name, filter)) { main_app.list_sel = i; break; }
        break;
    }
    case ARC_MARK_ALL: case ARC_MARK_NONE:
        for (int i = 1; i < nnodes; i++) nodes[i].marked = id == ARC_MARK_ALL;
        break;
    case ARC_LEFT:
        if (e && e->type == 'd' && e->open && !filter[0]) { e->open = 0; build_rows(rows[main_app.list_sel]); }
        else if (e && e->parent > 0) build_rows(e->parent);
        break;
    case ARC_RIGHT:
        if (e && e->type == 'd') {
            if (!e->open) { e->open = 1; build_rows(rows[main_app.list_sel]); }
            else main_app.list_sel = base_clamp(main_app.list_sel + 1, 0, nrows - 1);
        }
        break;
    case ARC_MARK:
        if (e) { e->marked = !e->marked; main_app.list_sel = base_clamp(main_app.list_sel + 1, 0, nrows - 1); }
        break;
    }
    return 1;
}

static int app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                     const struct ui_pointer *ptr, void *arg)
{
    (void)index;
    (void)arg;
    if (ev == UI_APP_EV_SELECT) {
        msg[0] = '\0';
        return UI_APP_REDRAW;
    }
    if (ev == UI_APP_EV_CANCEL) {
        if (filter[0]) { filter[0] = '\0'; build_rows(-1); }
        return quit ? UI_APP_QUIT : UI_APP_REDRAW;
    }
    int command = 0, menu = 0, col = 2, row = app->layout.body.row + app->list_sel - app->list_top;
    if (ev == UI_APP_EV_POINTER && ptr && ptr->event) {
        const struct pointer_event *e = ptr->event;
        if (e->pressed && e->button == BTN_LEFT && ptr->hit >= HIT_COMMAND) {
            command = ptr->hit - HIT_COMMAND;
        } else if (e->pressed && e->button == BTN_RIGHT &&
                   ptr->hit >= UI_APP_HIT_LIST && ptr->hit < UI_APP_HIT_PANE) {
            int i = app->list_top + (ptr->hit - UI_APP_HIT_LIST);
            if (i >= 0 && i < nrows) {
                app->list_sel = i;
                menu = 1;
                col = e->col + 1;
                row = e->row;
            }
        }
    } else if (ev == UI_APP_EV_ACTIVATE && ptr) {
        command = ARC_PREVIEW;
    } else if (ev == UI_APP_EV_KEY || ev == UI_APP_EV_ACTIVATE) {
        if (ev == UI_APP_EV_KEY && key != K_ACT_HOME && key != K_SHOWN) msg[0] = '\0';
        menu = ev == UI_APP_EV_KEY && key_list_action(key, mods) == ACT_CONTEXT_MENU;
        if (row <= 0) row = 4;
        if (!menu) {
            const struct ui_command *c = ui_command_match(&archive_commands, key, mods, 1);
            if (c) command = c->id;
        }
    } else return UI_APP_CONT;
    if (menu) {
        struct ui_command_set context = archive_commands;
        context.arg = &context; /* Menu-only visibility. */
        if (ui_command_menu(&context, col, row) == UI_FORM_QUIT) quit = 1;
    } else if (command) ui_command_invoke(&archive_commands, command);
    return quit ? UI_APP_QUIT : UI_APP_REDRAW;
}

/* ---- What the file manager asks for ---- */

/* Ark's batch extraction: each archive into its folder (autodestination) or
 * destination, a subfolder as "Extract here" decides (autosubfolder); with
 * dialog, the extraction dialog first. */
static int batch_extract(char **files, int n, int dialog, int autosub, const char *destination)
{
    int result = 0;
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX];
        struct extraction x = { .preserve = 1, .auto_sub = autosub };
        absolute(files[i], path, sizeof path);
        if (dialog) {
            if (load_archive(path) < 0) return show_details(_("The archive could not be opened."), NULL, 0, NULL, msg);
            extraction_defaults(&x, 0);
        } else {
            base_copy_z(arc.path, sizeof arc.path, path);
            arc.bytes = 0;
            archive_dir_of(path, x.dest, sizeof x.dest);
        }
        if (destination) base_copy_z(x.dest, sizeof x.dest, destination);
        if (dialog && !archive_dialog(&(struct dialog_ctx){ .x = &x }, _("Extract"))) return 2;
        int status = extract_with(&x, !dialog);
        if (status == WORKER_PARTIAL) result = ARCHIVE_BATCH_PARTIAL;
        else if (status != WORKER_DONE) return status == WORKER_CANCELLED ? 2 : 1;
    }
    return result;
}

/* Ark's --add-to ARCHIVE (made, or added to if it is there), --add (its
 * create dialog) or --autofilename SUFFIX: of files in one folder (Ark's
 * --changetofirstpath: their paths from it). */
static int batch_add(char **files, int n, const char *add_to, int dialog, const char *suffix)
{
    char dir[PATH_MAX], other[PATH_MAX], name[NAME_MAX + 1], made[PATH_MAX], path[PATH_MAX];
    static char name_of[500][NAME_MAX + 1];
    char *names[500];
    struct stat st;
    if (n <= 0 || n > 500) return 1;
    for (int i = 0; i < n; i++) {
        absolute(files[i], path, sizeof path);
        archive_dir_of(path, i ? other : dir, PATH_MAX);
        if (i && strcmp(other, dir) != 0)
            return show_details(_("Nothing was compressed."), NULL, 0, NULL, _("The files to compress are to be in one folder."));
        base_copy_z(name_of[i], sizeof name_of[i], base_path_name(path));
        names[i] = name_of[i];
    }
    archive_name_for((const char *const *)names, n, _("Archive"), name, sizeof name);
    struct creation c = { .level = archive_types[0].ldef, .volume_mb = 100 };
    base_copy_z(c.folder, sizeof c.folder, dir);
    base_copy_z(c.name, sizeof c.name, name);
    if (add_to) {
        absolute(add_to, path, sizeof path);
        if (base_user_stat(path, &st, 0) == 0) {
            struct job j = { 0 };
            char *args[510] = { "add", path, dir };
            memcpy(args + 3, names, (size_t)n * sizeof *names);
            base_copy_z(arc.path, sizeof arc.path, path);
            run_worker(&j, _("Compressing..."), args, NULL);
            finish_job(&j, _("Added with warnings."), _("Nothing was added."));
            return j.status == WORKER_DONE ? 0 : j.status == WORKER_CANCELLED ? 2 : 1;
        }
        archive_dir_of(path, c.folder, sizeof c.folder);
        base_copy_z(c.name, sizeof c.name, base_path_name(path));
    }
    if (add_to || suffix) {
        const struct archive_type *type = archive_types;
        for (; type->suffix; type++) {
            if (add_to ? archive_ends_with(c.name, type->suffix) : !strcmp(type->suffix + 1, suffix)) break;
        }
        if (!type->suffix) {
            char why[512];
            if (!add_to) return 1;
            snprintf(why, sizeof why, _("%s: not a kind of archive that can be written."), c.name);
            return show_details(_("Nothing was compressed."), NULL, 0, NULL, why);
        }
        c.type = (int)(type - archive_types);
        c.level = type->ldef;
        if (!add_to) {
            char want[NAME_MAX + 1];
            size_t used = base_copy_z(want, sizeof want, name);
            base_copy_z(want + used, sizeof want - used, type->suffix);
            int user = base_user_enter();
            if (user < 0 || base_user_leave(user, archive_suggest_name(dir, want, c.name, sizeof c.name)) < 0) return 1;
        }
    } else if (dialog && !archive_dialog(&(struct dialog_ctx){ .c = &c }, _("Compress"))) {
        return 2;
    }
    int st_ = create_with(&c, dir, names, n, made, sizeof made);
    explicit_bzero(c.password, sizeof c.password);
    return st_ == WORKER_DONE ? 0 : st_ == WORKER_CANCELLED ? 2 : 1;
}

static void remove_previews(void)
{
    for (int i = 1; i <= preview_seq; i++) {
        struct job j = { .quiet = 1 };
        char dir[PATH_MAX];
        if (preview_dir(dir, sizeof dir, i) == 0) run_worker(&j, "", (char *[]){ "remove", dir, NULL }, NULL);
    }
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "batch", no_argument, NULL, 'b' }, { "autodestination", no_argument, NULL, 'e' },
        { "autosubfolder", no_argument, NULL, 'a' }, { "destination", required_argument, NULL, 'o' },
        { "dialog", no_argument, NULL, 'd' }, { "add", no_argument, NULL, 'c' },
        { "add-to", required_argument, NULL, 't' }, { "changetofirstpath", no_argument, NULL, 'p' },
        { "autofilename", required_argument, NULL, 'f' }, { NULL, 0, NULL, 0 },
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
    base_copy_z(user_home, sizeof user_home, pw->pw_dir);
    screen_open(BASE_FONT);
    keys_open();
    if (add || add_to || suffix) status = batch_add(argv + optind, argc - optind, add_to, add, suffix);
    else if (is_batch) status = batch_extract(argv + optind, argc - optind, dialog, autosub, dest);
    else {
        start_tree();
        if (optind < argc) {
            char path[PATH_MAX];
            absolute(argv[optind], path, sizeof path);
            load_archive(path);
        } else {
            invoke_command(ARC_OPEN, NULL);
            if (!arc.path[0]) return 0; /* nothing chosen: back */
        }
        if (!quit) ui_app_run(&main_app);
    }
    remove_previews();
    explicit_bzero(arc.password, sizeof arc.password);
    return status;
}
