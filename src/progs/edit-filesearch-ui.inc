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
/* setCurrentFolder: the active document's folder (localFileDirUp of its URL;
 * an untitled document has none, which empties the folder); without an
 * active view the folder is kept. only_empty is openSearchView's case: it
 * fills an empty folder only. */
static void filesearch_current_folder(int only_empty)
{
    struct tab *t = cur_tab();
    if (!t || (only_empty && filesearch_ui.root && *filesearch_ui.root)) return;
    char folder[PATH_MAX];
    if (base_path_parent(t->doc->path, folder, sizeof folder) < 0) folder[0] = '\0';
    char *next = strdup(folder);
    if (next) { free(filesearch_ui.root); filesearch_ui.root = next; }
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
        if (rc < 0) snprintf(text, sizeof text, _("Find in Files: %.*s"), (int)ui_cut(edit_filesearch_error(filesearch_ui.search), INT_MAX, 48), edit_filesearch_error(filesearch_ui.search));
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
            snprintf(text, sizeof text, _("Search was not started as directory '%.*s' to search in doesn't exist."), (int)ui_cut(root, INT_MAX, PATH_MAX), root);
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
    t->anchor = MIN(match->start, doc_len(d)); t->cursor = MIN(match->end, doc_len(d));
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
    char replacement[FIELD_SIZE];
    base_copy_z(replacement, sizeof replacement, filesearch_ui.replace ? filesearch_ui.replace : "");
    if (!prompt_line(_("Replace checked with:"), replacement, sizeof replacement, 0)) return;
    char *next_rep = strdup(replacement);
    if (!next_rep) return;
    free(filesearch_ui.replace); filesearch_ui.replace = next_rep;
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
        if (e) { snprintf(error, sizeof error, _("Replacement refused for %.*s: %s"), (int)ui_cut(m->path, INT_MAX, 300), m->path, strerror(e)); error_box(error); edit_filesearch_plan_free(&plan); break; }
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
/* Wait on the same worker from both the form and its result list. */
static int filesearch_wait(void *arg)
{
    (void)arg;
    int fd = filesearch_active() ? edit_filesearch_fd(filesearch_ui.search) : -1;
    struct pollfd p = { fd, POLLIN, 0 };
    int key = fd >= 0 ? key_poll_many(&p, 1, 50) : key_poll_timeout(-1, -1);
    quit_key(key, keys_modifiers());
    filesearch_tick();
    return key;
}

enum { FS_PAGE = 16, FS_PREV, FS_NEXT, FS_CHECK, FS_REPLACE, FS_CLOSE };

struct filesearch_results {
    struct edit_filesearch *search;
    size_t first, count;
    int rows;
    char label[768];
};

static int filesearch_result_count(void *arg)
{
    struct filesearch_results *r = arg;
    r->count = edit_filesearch_count(r->search);
    r->rows = (int)MIN(r->count > r->first ? r->count - r->first : 0, (size_t)FS_PAGE);
    return r->rows + 1 + FS_CLOSE - FS_PAGE;
}

static const char *filesearch_result_label(int i, char *unused, size_t capacity, void *arg)
{
    (void)unused; (void)capacity;
    struct filesearch_results *r = arg;
    char *buf = r->label; size_t size = sizeof r->label;
    if (!i) {
        const char *status = *edit_filesearch_error(r->search) ? edit_filesearch_error(r->search) :
                             *edit_filesearch_warning(r->search) ? edit_filesearch_warning(r->search) :
                             filesearch_active() ? _("Searching...") : _("Results");
        snprintf(buf, size, P_("%.*s: %zu match", "%.*s: %zu matches", r->count),
                 (int)ui_cut(status, INT_MAX, 255), status, r->count);
    } else if (i <= r->rows) {
        struct edit_filematch *m = edit_filesearch_match(r->search, r->first + (size_t)i - 1);
        snprintf(buf, size, "[%c] %.*s:%zu:%zu  %.*s", m->checked ? 'x' : ' ',
                 (int)ui_cut(m->path, INT_MAX, 300), m->path, m->line, m->column,
                 (int)ui_cut(m->preview, INT_MAX, 300), m->preview);
    } else {
        static const char *const actions[] = {
            N_("Previous page"), N_("Next page"), N_("Toggle all checked"), N_("Replace checked..."), N_("Close"),
        };
        return _(actions[i - r->rows - 1]);
    }
    return buf;
}

static ui_row_id filesearch_result_id(int i, void *arg)
{
    const struct filesearch_results *r = arg;
    return (ui_row_id)(i <= r->rows ? i + 1 : FS_PAGE + 1 + i - r->rows);
}

static void filesearch_results_ui(void)
{
    struct edit_filesearch *search = filesearch_ui.search;
    if (!search) { error_box(_("Start a Find in Files search first.")); return; }
    if (screen_cols() <= 2 || screen_rows() <= 4) return;
    struct filesearch_results r = { .search = search };
    struct ui_pick picker = { .bounds = { 1, 3, -1, -1 }, .single_click = 1, .arg = &r, .wheel_rows = 1,
        .flags = UI_PICK_BARE_OVERLAY | UI_PICK_WRAP_ARROWS | UI_PICK_TAB_DOWN | UI_PICK_LIMIT_POINTER,
        .count_fn = filesearch_result_count, .label = filesearch_result_label, .id = filesearch_result_id,
        .initial = 1, .modal = { .wait = filesearch_wait, .underlay = modal_underlay } };
    for (;;) {
        filesearch_tick();
        size_t first = filesearch_ui.selected / FS_PAGE * FS_PAGE;
        r.first = first;
        int picked;
        if (!edit_modal_result(ui_pick_run(&picker, &picked)) || !picked) return;
        int action = picked <= r.rows ? 0 : FS_PAGE + picked - r.rows;
        size_t count = r.count;
        picker.initial = picked;
        if (action == FS_CLOSE) return;
        if (action == FS_PREV) { filesearch_ui.selected = first >= FS_PAGE ? first - FS_PAGE : 0; continue; }
        if (action == FS_NEXT) { if (first + FS_PAGE < count) filesearch_ui.selected = first + FS_PAGE; continue; }
        if (action == FS_CHECK) {
            int any = 0; for (size_t i = 0; i < count; i++) if (!edit_filesearch_match(search, i)->checked) any = 1;
            for (size_t i = 0; i < count; i++) edit_filesearch_match(search, i)->checked = any;
            continue;
        }
        if (action == FS_REPLACE) { filesearch_replace_checked(); continue; }
        size_t index = first + (size_t)picked - 1;
        if (picked > 0 && index < count && index < first + FS_PAGE) {
            struct edit_filematch *m = edit_filesearch_match(search, index); filesearch_ui.selected = index;
            const char *const actions[] = {_("Open result"), _("Toggle checked"), _("Cancel"), NULL};
            int menu_act = ui_menu(2, 3, actions);
            if (menu_act == UI_MENU_QUIT) edit_modal_result(menu_act);
            else if (menu_act == 0) { filesearch_open_match(m); return; }
            else if (menu_act == 1) m->checked = !m->checked;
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
    int open_results;
    char results[128];
    struct ui_field_spec spec[FSF_CLOSE];
};

static void filesearch_form_sync_to_ui(const struct filesearch_form *f)
{
    char **dsts[4] = { &filesearch_ui.pattern, &filesearch_ui.root, &filesearch_ui.include, &filesearch_ui.exclude };
    const char *srcs[4] = { f->pattern, f->root, f->include, f->exclude };
    for (int i = 0; i < 4; i++) {
        char *next = strdup(srcs[i]);
        if (next) { free(*dsts[i]); *dsts[i] = next; }
    }
    filesearch_ui.scope = f->scope;
    filesearch_ui.mode = f->mode;
    filesearch_ui.match_case = f->match_case;
    filesearch_ui.recursive = f->recursive;
    filesearch_ui.hidden = f->hidden;
    filesearch_ui.follow_links = f->follow_links;
}

static int filesearch_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct filesearch_form *f = arg;
    snprintf(f->results, sizeof f->results, filesearch_active() ? _("Results (%zu) - searching") : _("Results (%zu)"),
             edit_filesearch_count(filesearch_ui.search));
    const struct ui_field_spec spec[] = {
        { .id = FSF_FIND, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_form, pattern), .size = sizeof f->pattern,
          .prompt = _("Find in Files:"), .label = _("Find"), .edit = &edit_prompt_spec },
        { .id = FSF_SCOPE, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct filesearch_form, scope), .size = sizeof(int),
          .options = f->scopes, .noptions = 3, .label = _("Scope") },
        { .id = FSF_FOLDER, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_form, root), .size = sizeof f->root,
          .prompt = _("Search folder:"), .label = _("Folder"), .edit = &edit_prompt_spec },
        { .id = FSF_INCLUDE, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_form, include), .size = sizeof f->include,
          .prompt = _("Include globs (; separated):"), .label = _("Include"), .edit = &edit_prompt_spec },
        { .id = FSF_EXCLUDE, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_form, exclude), .size = sizeof f->exclude,
          .prompt = _("Exclude globs (; separated):"), .label = _("Exclude"), .edit = &edit_prompt_spec },
        { .id = FSF_MODE, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct filesearch_form, mode), .size = sizeof(int),
          .options = f->modes, .noptions = 4, .label = _("Mode") },
        { .id = FSF_CASE, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_form, match_case), .size = sizeof(int), .label = _("Match case") },
        { .id = FSF_RECURSIVE, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_form, recursive), .size = sizeof(int), .label = _("Recursive") },
        { .id = FSF_HIDDEN, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_form, hidden), .size = sizeof(int), .label = _("Hidden files") },
        { .id = FSF_LINKS, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_form, follow_links), .size = sizeof(int), .label = _("Follow symbolic links") },
        { .id = FSF_START, .kind = UI_FIELD_SUBMIT, .label = _("Start search") },
        { .id = FSF_RESULTS, .kind = UI_FIELD_ACTION, .label = f->results },
        { .id = FSF_CANCEL_RUN, .kind = UI_FIELD_ACTION, .label = _("Cancel running search"), .modes = 1 },
        { .id = FSF_CLOSE, .kind = UI_FIELD_ACTION, .label = _("Close") },
    };
    memcpy(f->spec, spec, sizeof spec);
    return (int)ui_form_emit_fields(out, (size_t)max, f->spec, G_N_ELEMENTS(spec), f, filesearch_active() ? 1 : 0, f);
}

static int filesearch_form_action(int id, int key, int mods, int dir, void *arg)
{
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
    return key_action(key, mods) == ACT_SAVE;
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

    preview_hide();
    language_hover_set(NULL, 0);
    ime_set_focus(1);
    struct ui_form form = {
        .bar_title = "edit",
        .info = { _("Find in Files..."), NULL, NULL },
        .label_width = 24,
        .rebuild = filesearch_form_rebuild,
        .on_action = filesearch_form_action,
        .on_submit = filesearch_form_submit,
        .modal = { .wait = filesearch_wait },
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
