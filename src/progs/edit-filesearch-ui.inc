/* Find in Files adapter. Include after edit-session-ui.inc, before actions.
 * Hooks: filesearch_menu(); filesearch_tick() once per step; while
 * filesearch_active() clamp event timeout to 50ms; filesearch_done() on exit. */
#ifndef EDIT_FILESEARCH_UI_INCLUDED
#define EDIT_FILESEARCH_UI_INCLUDED
#include "edit-filesearch.h"
#include <glib.h>

static struct {
    struct edit_filesearch *search;
    char *root, *pattern, *replace, *include, *exclude;
    int scope, mode, match_case, recursive, hidden, follow_links;
    size_t selected;
    int initialized;
} filesearch_ui;

/* Kate's search plugin (addons/search/SearchPlugin.cpp). Scope 0 is its
 * "In Folder", 1 "In Current Project", 2 "In Open Files". */
static void filesearch_init(void)
{
    if (filesearch_ui.initialized) return;
    filesearch_ui.initialized = 1;
    /* readSessionConfig's defaults: Place 1 (In Open Files), Recursive on,
     * hidden files and symbolic links off, an empty folder. */
    filesearch_ui.scope = 2;
    filesearch_ui.recursive = 1;
    filesearch_ui.pattern = strdup(""); filesearch_ui.replace = strdup("");
    filesearch_ui.include = strdup("*"); filesearch_ui.exclude = strdup("");
    filesearch_ui.root = strdup("");
}
/* The folder of document d: "/" for a file in /, "" for a document without a
 * file. The Documents list uses it too (edit-documents.inc, included later). */
static void doc_dir(const struct doc *d, char *out, size_t size)
{
    if (!d->path[0] || base_path_parent(d->path, out, size) < 0) out[0] = '\0';
}
/* setCurrentFolder: the active document's folder (localFileDirUp of its URL;
 * an untitled document has none, which empties the folder); without an
 * active view the folder is kept. only_empty is openSearchView's case: it
 * fills an empty folder only. */
static void filesearch_current_folder(int only_empty)
{
    struct tab *t = cur_tab();
    if (!t || (only_empty && filesearch_ui.root && *filesearch_ui.root)) return;
    char folder[PATH_MAX];
    doc_dir(t->doc, folder, sizeof folder);
    char *next = strdup(folder);
    if (next) { free(filesearch_ui.root); filesearch_ui.root = next; }
}
static int filesearch_prompt(const char *label, char **value)
{
    struct field field = {0};
    if (*value) field_set(&field, *value);
    int ok = prompt_line(label, &field);
    if (ok) {
        char *next = strdup(field.s);
        if (!next) ok = 0; else { free(*value); *value = next; }
    }
    return ok;
}
static int filesearch_active(void)
{
    return filesearch_ui.search && !edit_filesearch_done(filesearch_ui.search);
}
static void filesearch_tick(void)
{
    if (!filesearch_ui.search || edit_filesearch_done(filesearch_ui.search)) return;
    int rc = edit_filesearch_read(filesearch_ui.search);
    if (edit_filesearch_done(filesearch_ui.search)) {
        char text[128];
        if (rc < 0) snprintf(text, sizeof text, _("Find in Files: %.*s"), utf8_fit(edit_filesearch_error(filesearch_ui.search), 48), edit_filesearch_error(filesearch_ui.search));
        else {
            size_t count = edit_filesearch_count(filesearch_ui.search);
            snprintf(text, sizeof text, P_("Find in Files: %zu match (Search menu: results)",
                                           "Find in Files: %zu matches (Search menu: results)", count), count);
        }
        say_toast(text);
    }
}
static int filesearch_start_ui(void)
{
    filesearch_init();
    /* startSearch: In Open Files without a document starts nothing. */
    if (filesearch_ui.scope == 2 && ndocs == 0) return 0;
    /* Open Documents is a scope; Folder/Project use the same snapshots only
     * as overlays on their enumerated paths, never silently widening scope. */
    struct edit_search_source *sources = calloc(ndocs ? (size_t)ndocs : 1, sizeof *sources);
    size_t count = 0;
    if (!sources) { error_box(_("Not enough memory for open-document snapshots.")); return 0; }
    for (int i = 0; i < ndocs; i++) if (docs[i]->path[0]) {
        sources[count++] = (struct edit_search_source){docs[i]->path, buffer_text(&docs[i]->buf), doc_len(docs[i])};
    }
    const char *root = filesearch_ui.root ? filesearch_ui.root : "";
    /* Kate's startSearch takes an empty folder as QDir(""), the program's
     * current folder, and searches it; so does edit. */
    char cwd[PATH_MAX];
    if (filesearch_ui.scope == 0 && !*root) {
        if (!getcwd(cwd, sizeof cwd)) {
            char text[256];
            snprintf(text, sizeof text, _("Search was not started: the current folder cannot be read (%s)."), strerror(errno));
            free(sources); error_box(text); return 0;
        }
        root = cwd;
    }
    if (filesearch_ui.scope == 1) {
        if (!project || !project->root[0]) { free(sources); error_box(_("There is no current project. Choose Folder or Open Documents.")); return 0; }
        root = project->root;
    } else if (filesearch_ui.scope == 0 && *root) {
        /* startSearch: a folder that is not there is not searched (bug 489581). */
        struct stat st;
        file_as_user(1);
        int there = stat(root, &st) == 0 && S_ISDIR(st.st_mode);
        file_as_user(0);
        if (!there) {
            char text[PATH_MAX + 128];
            snprintf(text, sizeof text, _("Search was not started as directory '%.*s' to search in doesn't exist."), utf8_fit(root, PATH_MAX), root);
            free(sources); error_box(text); return 0;
        }
    }
    struct edit_filesearch_options options = {
        .root = root, .pattern = filesearch_ui.pattern, .include = filesearch_ui.include, .exclude = filesearch_ui.exclude,
        .mode = filesearch_ui.mode, .match_case = filesearch_ui.match_case, .recursive = filesearch_ui.recursive,
        .hidden = filesearch_ui.hidden, .follow_links = filesearch_ui.follow_links,
        .sources = filesearch_ui.scope == 2 ? sources : NULL, .nsources = filesearch_ui.scope == 2 ? count : 0,
        .overlays = filesearch_ui.scope == 2 ? NULL : sources, .noverlays = filesearch_ui.scope == 2 ? 0 : count
    };
    char error[256];
    struct edit_filesearch *next = edit_filesearch_start(&options, error, sizeof error);
    free(sources);
    if (!next) { error_box(error); return 0; }
    edit_filesearch_free(filesearch_ui.search); filesearch_ui.search = next; filesearch_ui.selected = 0;
    say_toast(_("Find in Files: searching in background"));
    return 1;
}
static void filesearch_open_match(struct edit_filematch *match)
{
    if (!match) return;
    struct doc *d = doc_for_path(match->path);
    if (!d) d = open_file(match->path);
    if (!d) return;
    struct tab *t = show_doc(active, d);
    if (!t) return;
    t->anchor = min_z(match->start, doc_len(d)); t->cursor = min_z(match->end, doc_len(d));
    show_cursor(active, t, 1);
}
static void filesearch_replace_checked(void)
{
    struct edit_filesearch *search = filesearch_ui.search;
    if (!search || !edit_filesearch_done(search) || *edit_filesearch_error(search)) {
        error_box(_("Wait for a successful completed search before replacing checked matches.")); return;
    }
    size_t count = edit_filesearch_count(search), checked = 0;
    for (size_t i = 0; i < count; i++) if (edit_filesearch_match(search, i)->checked) checked++;
    if (!checked) { error_box(_("No checked matches.")); return; }
    if (!filesearch_prompt(_("Replace checked with:"), &filesearch_ui.replace)) return;
    char question[384]; snprintf(question, sizeof question,
        P_("Replace %zu checked match?\nOpen documents become unsaved undoable edits. Other files are saved atomically, preserving encoding and line endings. Changed snapshots are refused.",
           "Replace %zu checked matches?\nOpen documents become unsaved undoable edits. Other files are saved atomically, preserving encoding and line endings. Changed snapshots are refused.",
           checked), checked);
    const char *const buttons[] = {_("&Replace Checked"), _("&Cancel")};
    if (ask(_("Replace in Files"), question, buttons, 2, 1, 1) != 0) return;
    GHashTable *visited = g_hash_table_new(g_str_hash, g_str_equal);
    size_t changed = 0;
    for (size_t i = 0; i < count; i++) {
        struct edit_filematch *m = edit_filesearch_match(search, i);
        if (!m->checked || g_hash_table_contains(visited, m->path)) continue;
        g_hash_table_add(visited, m->path);
        struct doc *d = doc_for_path(m->path);
        /* Files opened from results become buffer edits, never disk overwrites.
         * They must still represent the exact unmodified on-disk snapshot. */
        if ((m->from_buffer && !d) || (d && (d->readonly || (!m->from_buffer &&
            (doc_modified(d) || d->flags || memcmp(d->digest, m->digest, DIGEST_SIZE)))))) {
            error_box(_("The document was closed, changed, wrapped or made read-only. Search again; no overwrite was performed.")); break;
        }
        const char *text = m->from_buffer ? buffer_text(&d->buf) : NULL;
        size_t length = m->from_buffer ? doc_len(d) : 0;
        struct edit_filesearch_plan plan;
        char error[512];
        int e = edit_filesearch_prepare(search, m->path, filesearch_ui.replace, text, length, &plan, error, sizeof error);
        if (e) { error_box(error); break; }
        e = edit_filesearch_plan_validate(&plan, text, length);
        if (!e && d) {
            uint8_t normalized[DIGEST_SIZE];
            file_blob_digest(buffer_text(&d->buf), doc_len(d), normalized);
            if (memcmp(normalized, plan.text_digest, DIGEST_SIZE)) e = ESTALE;
        }
        if (!e && d) {
            struct replacement r = {0, doc_len(d), plan.text, plan.length};
            doc_safe_point(d);
            if (doc_replace_many(d, &r, 1) < 0) e = ENOMEM;
            doc_safe_point(d);
        } else if (!e) {
            struct stat st; char final[PATH_MAX]; uint8_t digest[DIGEST_SIZE];
            e = file_save(plan.path, plan.text, plan.length, &plan.format, &st, final, sizeof final, digest);
        }
        if (e) { snprintf(error, sizeof error, _("Replacement refused for %.*s: %s"), utf8_fit(m->path, 300), m->path, strerror(e)); error_box(error); edit_filesearch_plan_free(&plan); break; }
        changed += plan.replacements;
        edit_filesearch_plan_free(&plan);
        for (size_t j = i; j < count; j++) {
            struct edit_filematch *same = edit_filesearch_match(search, j);
            if (!strcmp(same->path, m->path)) same->checked = 0;
        }
    }
    g_hash_table_unref(visited);
    char text[96]; snprintf(text, sizeof text, P_("Replaced %zu match; search again", "Replaced %zu matches; search again", changed), changed); say_toast(text);
}
static void filesearch_draw_row(int i, struct ui_rect r, int selected, void *arg)
{
    const char *const *items = arg;
    uint32_t bg = selected ? C_FOCUS : C_WINDOW;
    screen_fill(r.col, r.row, r.cols, r.rows, bg);
    put_text(r.col + 1, r.row, r.col + r.cols - 1, items[i], selected ? C_ON_FOCUS(0x2A2E32) : C_WTEXT, bg);
}

/* While waiting, drain worker progress and return -2 to rebuild labels. */
static int filesearch_result_menu(const char *const *items, int n, int *focus)
{
    screen_cursor(CURSOR_ARROW);
    if (*focus < 0 || *focus >= n) *focus = 0;
    for (;;) {
        draw(); ui_hits_clear();
        int x = 1, y = 3, width = screen_cols() - 2;
        int visible = screen_rows() - y - 1;
        if (visible < 1) return -1;
        struct ui_list rows = { .area = { x, y, width, visible }, .count = n, .selected = *focus,
            .hit_base = HIT_DIALOG, .wheel_rows = 1, .draw = filesearch_draw_row, .arg = (void *)items };
        screen_fill(x, y, width, visible, C_WINDOW);
        ui_list_draw(&rows);
        screen_flush();
        size_t before = edit_filesearch_count(filesearch_ui.search);
        int active_before = filesearch_active();
        struct pollfd p = {edit_filesearch_fd(filesearch_ui.search), POLLIN, 0};
        int key = key_poll_many(&p, 1, active_before ? 50 : -1), mods = keys_modifiers();
        filesearch_tick();
        /* A quit (Ctrl+Q, Alt+F4, the window's close) cancels the list and is
         * asked by the main loop; Esc and q cancel (the list rule). */
        if (quit_key(key, mods) || key_list_action(key, mods) == ACT_CANCEL) return -1;
        if (key == '\n') return *focus;
        struct ui_input in = ui_input_decode(key, mods, 1);
        if (key == '\t') in.key = K_DOWN;
        in.action = ACT_NONE; /* Tab advances even with Shift; other field actions do not. */
        if (in.key == K_UP || in.key == K_DOWN) rows.flags |= UI_LIST_WRAP;
        const struct pointer_event *event = in.pointer.event;
        if (event) {
            int inside = event->col >= x && event->col < x + width && event->row >= y && event->row < y + visible;
            if (!inside && event->button && event->pressed && !event->cancelled) return -1;
            if (!inside) in.pointer_kind = UI_POINTER_NONE;
        }
        if (ui_list_step(&rows, &in)) {
            *focus = rows.selected;
            if (in.pointer_kind == UI_POINTER_CLICK || in.pointer_kind == UI_POINTER_DOUBLE) return *focus;
        }
        if (before != edit_filesearch_count(filesearch_ui.search) || active_before != filesearch_active()) return -2;
    }
}
static void filesearch_results_ui(void)
{
    struct edit_filesearch *search = filesearch_ui.search;
    if (!search) { error_box(_("Start a Find in Files search first.")); return; }
    /* Bounded pages keep scanning and refreshing during keyboard/mouse waits. */
    int focus = 1;
    for (;;) {
        filesearch_tick();
        size_t count = edit_filesearch_count(search), page = filesearch_ui.selected / 16, first = page * 16;
        char labels[24][768]; const char *items[25]; int n = 0;
        const char *status = *edit_filesearch_error(search) ? edit_filesearch_error(search) :
                             *edit_filesearch_warning(search) ? edit_filesearch_warning(search) :
                             filesearch_active() ? _("Searching...") : _("Results");
        snprintf(labels[n], sizeof labels[n], P_("%.*s: %zu match", "%.*s: %zu matches", count), utf8_fit(status, 255), status, count); items[n] = labels[n]; n++;
        for (size_t i = first; i < count && i < first + 16; i++) {
            struct edit_filematch *m = edit_filesearch_match(search, i);
            snprintf(labels[n], sizeof labels[n], "[%c] %.*s:%zu:%zu  %.*s", m->checked ? 'x' : ' ', utf8_fit(m->path, 300), m->path, m->line, m->column, utf8_fit(m->preview, 300), m->preview);
            items[n] = labels[n]; n++;
        }
        int prev = n; items[n++] = _("Previous page");
        int next = n; items[n++] = _("Next page");
        int toggle = n; items[n++] = _("Toggle all checked");
        int replace = n; items[n++] = _("Replace checked...");
        int close = n; items[n++] = _("Close"); items[n] = NULL;
        int picked = filesearch_result_menu(items, n, &focus);
        if (picked == -2) continue;
        if (picked < 0 || picked == close || picked == 0) return;
        if (picked == prev) { filesearch_ui.selected = first >= 16 ? first - 16 : 0; continue; }
        if (picked == next) { if (first + 16 < count) filesearch_ui.selected = first + 16; continue; }
        if (picked == toggle) {
            int any = 0; for (size_t i = 0; i < count; i++) if (!edit_filesearch_match(search, i)->checked) any = 1;
            for (size_t i = 0; i < count; i++) edit_filesearch_match(search, i)->checked = any;
            continue;
        }
        if (picked == replace) { filesearch_replace_checked(); continue; }
        size_t index = first + (size_t)picked - 1;
        if (picked > 0 && index < count && index < first + 16) {
            struct edit_filematch *m = edit_filesearch_match(search, index); filesearch_ui.selected = index;
            const char *const actions[] = {_("Open result"), _("Toggle checked"), _("Cancel"), NULL};
            int action = edit_menu(2, 3, actions);
            if (action == 0) { filesearch_open_match(m); return; }
            if (action == 1) m->checked = !m->checked;
        }
    }
}
enum {
    FSF_FIND = 1, FSF_SCOPE, FSF_FOLDER, FSF_INCLUDE, FSF_EXCLUDE, FSF_MODE,
    FSF_CASE, FSF_RECURSIVE, FSF_HIDDEN, FSF_LINKS,
    FSF_START, FSF_RESULTS, FSF_CANCEL_RUN, FSF_CLOSE,
};

struct filesearch_form {
    char pattern[1024], root[PATH_MAX], include[512], exclude[512];
    int scope, mode, match_case, recursive, hidden, follow_links;
    const char *scopes[3];
    const char *modes[4];
    int ids[16];
    int open_results;
};

static int filesearch_set_str(char **dst, const char *src)
{
    char *next = strdup(src ? src : "");
    if (!next) return 0;
    free(*dst);
    *dst = next;
    return 1;
}

static void filesearch_form_sync_to_ui(const struct filesearch_form *f)
{
    filesearch_set_str(&filesearch_ui.pattern, f->pattern);
    filesearch_set_str(&filesearch_ui.root, f->root);
    filesearch_set_str(&filesearch_ui.include, f->include);
    filesearch_set_str(&filesearch_ui.exclude, f->exclude);
    filesearch_ui.scope = f->scope;
    filesearch_ui.mode = f->mode;
    filesearch_ui.match_case = f->match_case;
    filesearch_ui.recursive = f->recursive;
    filesearch_ui.hidden = f->hidden;
    filesearch_ui.follow_links = f->follow_links;
}

static int filesearch_form_wait(void *arg)
{
    (void)arg;
    int key;
    if (filesearch_active()) {
        struct pollfd p = { edit_filesearch_fd(filesearch_ui.search), POLLIN, 0 };
        key = key_poll_many(&p, 1, 50);
    } else {
        key = key_poll_timeout(-1, -1);
    }
    quit_key(key, keys_modifiers());
    filesearch_tick();
    return key;
}

static void filesearch_form_tick(void *arg)
{
    (void)arg;
    filesearch_tick();
}

static int filesearch_form_format(int idx, char *buf, size_t size, void *arg)
{
    const struct filesearch_form *f = arg;
    char val[128];
    switch (f->ids[idx]) {
    case FSF_FIND:
        snprintf(buf, size, _("Find: %.*s"), utf8_fit(f->pattern, 450), f->pattern);
        break;
    case FSF_SCOPE:
        snprintf(val, sizeof val, "< %s >", f->scopes[f->scope]);
        snprintf(buf, size, _("Scope: %s"), val);
        break;
    case FSF_FOLDER:
        snprintf(buf, size, _("Folder: %.*s"), utf8_fit(f->root, 450), f->root);
        break;
    case FSF_INCLUDE:
        snprintf(buf, size, _("Include: %.*s"), utf8_fit(f->include, 450), f->include);
        break;
    case FSF_EXCLUDE:
        snprintf(buf, size, _("Exclude: %.*s"), utf8_fit(f->exclude, 450), f->exclude);
        break;
    case FSF_MODE:
        snprintf(val, sizeof val, "< %s >", f->modes[f->mode]);
        snprintf(buf, size, _("Mode: %s"), val);
        break;
    case FSF_RESULTS:
        snprintf(buf, size, filesearch_active() ? _("Results (%zu) - searching") : _("Results (%zu)"),
                 edit_filesearch_count(filesearch_ui.search));
        break;
    case FSF_CANCEL_RUN:
        base_copy_z(buf, size, _("Cancel running search"));
        break;
    case FSF_CLOSE:
        base_copy_z(buf, size, _("Close"));
        break;
    default:
        buf[0] = '\0';
        break;
    }
    return 0;
}

static int filesearch_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct filesearch_form *f = arg;
    int n = 0;
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_FIND, .label = _("Find in Files:"), .kind = UI_FIELD_TEXT,
        .text = f->pattern, .text_size = sizeof f->pattern, .format = filesearch_form_format,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_SCOPE, .kind = UI_FIELD_CHOICE, .ival = &f->scope,
        .choices = f->scopes, .nchoices = 3, .format = filesearch_form_format,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_FOLDER, .label = _("Search folder:"), .kind = UI_FIELD_TEXT,
        .text = f->root, .text_size = sizeof f->root, .format = filesearch_form_format,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_INCLUDE, .label = _("Include globs (; separated):"), .kind = UI_FIELD_TEXT,
        .text = f->include, .text_size = sizeof f->include, .format = filesearch_form_format,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_EXCLUDE, .label = _("Exclude globs (; separated):"), .kind = UI_FIELD_TEXT,
        .text = f->exclude, .text_size = sizeof f->exclude, .format = filesearch_form_format,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_MODE, .kind = UI_FIELD_CHOICE, .ival = &f->mode,
        .choices = f->modes, .nchoices = 4, .format = filesearch_form_format,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_CASE, .label = _("Match case"), .kind = UI_FIELD_TOGGLE,
        .ival = &f->match_case, .on_label = _("ON"), .off_label = _("OFF"),
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_RECURSIVE, .label = _("Recursive"), .kind = UI_FIELD_TOGGLE,
        .ival = &f->recursive, .on_label = _("ON"), .off_label = _("OFF"),
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_HIDDEN, .label = _("Hidden files"), .kind = UI_FIELD_TOGGLE,
        .ival = &f->hidden, .on_label = _("ON"), .off_label = _("OFF"),
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_LINKS, .label = _("Follow symbolic links"), .kind = UI_FIELD_TOGGLE,
        .ival = &f->follow_links, .on_label = _("ON"), .off_label = _("OFF"),
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_START, .label = _("Start search"), .kind = UI_FIELD_SUBMIT,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_RESULTS, .kind = UI_FIELD_ACTION, .format = filesearch_form_format,
    };
    if (filesearch_active() && n < max) out[n++] = (struct ui_field){
        .id = FSF_CANCEL_RUN, .kind = UI_FIELD_ACTION, .format = filesearch_form_format,
    };
    if (n < max) out[n++] = (struct ui_field){
        .id = FSF_CLOSE, .kind = UI_FIELD_ACTION, .format = filesearch_form_format,
    };
    for (int i = 0; i < n && i < 16; i++) f->ids[i] = out[i].id;
    return n;
}

static int filesearch_form_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods;
    struct filesearch_form *f = arg;
    int act = key == '\n' || key == ' ' || key == K_POINTER;
    if (id == FSF_SCOPE && (act || dir)) {
        /* searchPlaceChanged: choosing In Folder sets the current folder. */
        f->scope = (f->scope + (dir < 0 ? 2 : 1)) % 3;
        filesearch_ui.scope = f->scope;
        if (f->scope == 0) {
            filesearch_current_folder(0);
            base_copy_z(f->root, sizeof f->root, filesearch_ui.root ? filesearch_ui.root : "");
        }
        return 1;
    }
    if (act && (id == FSF_FIND || id == FSF_FOLDER || id == FSF_INCLUDE || id == FSF_EXCLUDE)) {
        char *dst = id == FSF_FIND ? f->pattern : id == FSF_FOLDER ? f->root :
                    id == FSF_INCLUDE ? f->include : f->exclude;
        size_t sz = id == FSF_FIND ? sizeof f->pattern : id == FSF_FOLDER ? sizeof f->root :
                    id == FSF_INCLUDE ? sizeof f->include : sizeof f->exclude;
        const char *title = id == FSF_FIND ? _("Find in Files:") : id == FSF_FOLDER ? _("Search folder:") :
                            id == FSF_INCLUDE ? _("Include globs (; separated):") : _("Exclude globs (; separated):");
        struct field field = {0};
        field_set(&field, dst);
        if (prompt_line(title, &field)) base_copy_z(dst, sz, field.s);
        return quit_requested ? UI_FORM_QUIT : 1;
    }
    if (id == FSF_RESULTS && act) {
        filesearch_form_sync_to_ui(f);
        f->open_results = 1;
        return -1;
    }
    if (id == FSF_CANCEL_RUN && act) {
        edit_filesearch_free(filesearch_ui.search);
        filesearch_ui.search = NULL;
        say_toast(_("Find in Files cancelled"));
        return -1;
    }
    if (id == FSF_CLOSE && act) return -1;
    return 0;
}

static int filesearch_form_submit(void *arg)
{
    struct filesearch_form *f = arg;
    filesearch_form_sync_to_ui(f);
    return filesearch_start_ui();
}

/* openSearchView (Find in Files): an empty folder becomes the active
 * document's; the place is kept. */
static void filesearch_menu(void)
{
    filesearch_init();
    filesearch_current_folder(1);
    filesearch_tick();
    struct filesearch_form f = {
        .scope = filesearch_ui.scope,
        .mode = filesearch_ui.mode,
        .match_case = filesearch_ui.match_case,
        .recursive = filesearch_ui.recursive,
        .hidden = filesearch_ui.hidden,
        .follow_links = filesearch_ui.follow_links,
        .scopes = { _("Folder"), _("Current Project"), _("Open Documents") },
        .modes = { _(mode_names[0]), _(mode_names[1]), _(mode_names[2]), _(mode_names[3]) },
    };
    base_copy_z(f.pattern, sizeof f.pattern, filesearch_ui.pattern ? filesearch_ui.pattern : "");
    base_copy_z(f.root, sizeof f.root, filesearch_ui.root ? filesearch_ui.root : "");
    base_copy_z(f.include, sizeof f.include, filesearch_ui.include ? filesearch_ui.include : "");
    base_copy_z(f.exclude, sizeof f.exclude, filesearch_ui.exclude ? filesearch_ui.exclude : "");

    struct ui_form form = {
        .bar_title = "edit",
        .info = { _("Find in Files..."), NULL, NULL },
        .label_width = 24,
        .rebuild = filesearch_form_rebuild,
        .on_action = filesearch_form_action,
        .on_submit = filesearch_form_submit,
        .modal = { .wait = filesearch_form_wait, .tick = filesearch_form_tick },
        .tab_nav = 1,
        .arg = &f,
    };
    int r = ui_form_run(&form);
    filesearch_form_sync_to_ui(&f);
    edit_modal_result(r);
    if (r != UI_FORM_QUIT && f.open_results) filesearch_results_ui();
    draw();
}
static void filesearch_done(void)
{
    edit_filesearch_free(filesearch_ui.search);
    free(filesearch_ui.root); free(filesearch_ui.pattern); free(filesearch_ui.replace);
    free(filesearch_ui.include); free(filesearch_ui.exclude);
    memset(&filesearch_ui, 0, sizeof filesearch_ui);
}
#endif
