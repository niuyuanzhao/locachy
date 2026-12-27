/* Find in Files adapter. Include after edit-session-ui.inc, before actions.
 * Hooks: filesearch_menu(); filesearch_tick() once per step; while
 * (filesearch_ui.search && !filesearch_ui.search->done) clamp event timeout to 50ms; filesearch_done() on exit. */
#include "edit-filesearch.h"

/* Kate keeps the fields as edited even when the search form closes. Scope
 * 0 is Folder, 1 Current Project, 2 Open Documents (the default). */
static struct filesearch_fields {
    char pattern[FIELD_SIZE], root[PATH_MAX], include[512], exclude[512];
    int scope, mode, match_case, recursive, hidden, follow_links;
} filesearch_fields = { .scope = 2, .recursive = 1, .include = "*" };
static struct {
    struct edit_filesearch *search;
    char replace[FIELD_SIZE];
    size_t selected;
} filesearch_ui;
/* setCurrentFolder: the active document's folder (localFileDirUp of its URL;
 * an untitled document has none, which empties the folder); without an
 * active view the folder is kept. only_empty is openSearchView's case: it
 * fills an empty folder only. */
static void filesearch_current_folder(int only_empty)
{
    struct tab *t = cur_tab();
    if (!t || (only_empty && filesearch_fields.root[0])) return;
    if (base_path_parent(t->doc->path, filesearch_fields.root, sizeof filesearch_fields.root) < 0)
        filesearch_fields.root[0] = '\0';
}
/* 1 when results or the search's state moved. */
static int filesearch_tick(void)
{
    if (!(filesearch_ui.search && !filesearch_ui.search->done)) return 0;
    struct edit_filesearch *search = filesearch_ui.search;
    int rc = edit_filesearch_read(search);
    if (!search->done) return rc != 0;
    char text[128];
    if (rc < 0) snprintf(text, sizeof text, _("Find in Files: %.*s"), (int)ui_cut(search->error, INT_MAX, 48), search->error);
    else snprintf(text, sizeof text, P_("Find in Files: %zu match (Search menu: results)",
                                        "Find in Files: %zu matches (Search menu: results)", search->count), search->count);
    say_toast(text);
    return 1;
}

static int edit_modal_wait(void *arg)
{
    /* Only the language picker presents LSP events; the search can drain in any modal. */
    int lsp = arg && arg == language_picker_arg;
    struct pollfd worker = { (filesearch_ui.search && !filesearch_ui.search->done) ? filesearch_ui.search->fd : -1, POLLIN, 0 };
    int timeout = lsp ? 25 : worker.fd >= 0 ? 50 : -1;
    int key = worker.fd >= 0 ? key_poll_many(&worker, 1, timeout) : key_poll_timeout(-1, timeout);
    if (key_meaning(key, keys_modifiers()) == ACT_QUIT) {
        if (key == K_CLOSE) key_close_kept();
        quit_requested = 1;
    }
    filesearch_tick();
    if (lsp) language_tick();
    return key;
}
static int filesearch_start_ui(void *arg)
{
    (void)arg;
    const struct filesearch_fields *f = &filesearch_fields;
    /* startSearch: In Open Files without a document starts nothing. */
    if (f->scope == 2 && ndocs == 0) return 0;
    /* Open Documents is a scope; Folder/Project use the same snapshots only
     * as overlays on their enumerated paths, never silently widening scope. */
    struct edit_search_source *sources = calloc(ndocs ? (size_t)ndocs : 1, sizeof *sources);
    size_t count = 0;
    if (!sources) { error_box(_("Not enough memory for open-document snapshots.")); return 0; }
    for (int i = 0; i < ndocs; i++) if (docs[i]->path[0]) {
        sources[count++] = (struct edit_search_source){docs[i]->path, buffer_text(&docs[i]->buf), buffer_length(&docs[i]->buf)};
    }
    const char *root = f->root;
    /* Kate's startSearch takes an empty folder as QDir(""), the program's
     * current folder, and searches it; so does edit. */
    char cwd[PATH_MAX];
    if (f->scope == 0 && !*root) {
        if (!getcwd(cwd, sizeof cwd)) {
            char text[256];
            snprintf(text, sizeof text, _("Search was not started: the current folder cannot be read (%s)."), strerror(errno));
            free(sources); error_box(text); return 0;
        }
        root = cwd;
    }
    if (f->scope == 1) {
        if (!project || !project->root[0]) { free(sources); error_box(_("There is no current project. Choose Folder or Open Documents.")); return 0; }
        root = project->root;
    } else if (f->scope == 0 && *root) {
        /* startSearch: a folder that is not there is not searched (bug 489581). */
        struct stat st;
        int there = 0;
        if (file_as_user(1) == 0) {
            there = stat(root, &st) == 0 && S_ISDIR(st.st_mode);
            if (file_as_user(0) < 0) there = 0;
        }
        if (!there) {
            char text[PATH_MAX + 128];
            snprintf(text, sizeof text, _("Search was not started as directory '%.*s' to search in doesn't exist."), (int)ui_cut(root, INT_MAX, PATH_MAX), root);
            free(sources); error_box(text); return 0;
        }
    }
    struct edit_filesearch_options options = {
        .root = root, .pattern = f->pattern, .include = f->include, .exclude = f->exclude,
        .mode = f->mode, .match_case = f->match_case, .recursive = f->recursive,
        .hidden = f->hidden, .follow_links = f->follow_links,
        .sources = f->scope == 2 ? sources : NULL, .nsources = f->scope == 2 ? count : 0,
        .overlays = f->scope == 2 ? NULL : sources, .noverlays = f->scope == 2 ? 0 : count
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
    t->anchor = MIN(match->start, buffer_length(&d->buf)); t->cursor = MIN(match->end, buffer_length(&d->buf));
    show_cursor(active, t, 1);
}
static void filesearch_replace_checked(void)
{
    struct edit_filesearch *search = filesearch_ui.search;
    if (!search || !search->done || *search->error) {
        error_box(_("Wait for a successful completed search before replacing checked matches.")); return;
    }
    size_t count = search->count, checked = 0;
    for (size_t i = 0; i < count; i++) if (search->matches[i].checked) checked++;
    if (!checked) { error_box(_("No checked matches.")); return; }
    if (!prompt_line(_("Replace checked with:"), filesearch_ui.replace, sizeof filesearch_ui.replace, 0)) return;
    char question[384]; snprintf(question, sizeof question,
        P_("Replace %zu checked match?\nOpen documents become unsaved undoable edits. Other files are saved atomically, preserving encoding and line endings. Changed snapshots are refused.",
           "Replace %zu checked matches?\nOpen documents become unsaved undoable edits. Other files are saved atomically, preserving encoding and line endings. Changed snapshots are refused.",
           checked), checked);
    if (!confirm(_("Replace in Files"), question, _("&Replace Checked"), 1)) return;
    GHashTable *visited = g_hash_table_new(g_str_hash, g_str_equal);
    size_t changed = 0;
    for (size_t i = 0; i < count; i++) {
        struct edit_filematch *m = &search->matches[i];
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
        size_t length = m->from_buffer ? buffer_length(&d->buf) : 0;
        struct edit_filesearch_plan plan;
        char error[512];
        int e = edit_filesearch_prepare(search, m->path, filesearch_ui.replace, text, length, &plan, error, sizeof error);
        if (e) { error_box(error); break; }
        e = edit_filesearch_plan_validate(&plan, text, length);
        if (!e && d) {
            uint8_t normalized[DIGEST_SIZE];
            file_blob_digest(buffer_text(&d->buf), buffer_length(&d->buf), normalized);
            if (memcmp(normalized, plan.text_digest, DIGEST_SIZE)) e = ESTALE;
        }
        if (!e && d) {
            struct replacement r = {0, buffer_length(&d->buf), plan.text, plan.length};
            doc_safe_point(d);
            if (doc_replace_many(d, &r, 1) < 0) e = ENOMEM;
            doc_safe_point(d);
        } else if (!e) {
            struct stat st; char final[PATH_MAX]; uint8_t digest[DIGEST_SIZE];
            e = file_save(plan.path, plan.text, plan.length, &plan.format, 0, &st, final, sizeof final, digest);
        }
        if (e) { snprintf(error, sizeof error, _("Replacement refused for %.*s: %s"), (int)ui_cut(m->path, INT_MAX, 300), m->path, strerror(e)); error_box(error); edit_filesearch_plan_free(&plan); break; }
        changed += plan.replacements;
        edit_filesearch_plan_free(&plan);
        for (size_t j = i; j < count; j++) {
            struct edit_filematch *same = &search->matches[j];
            if (!strcmp(same->path, m->path)) same->checked = 0;
        }
    }
    g_hash_table_unref(visited);
    char text[96]; snprintf(text, sizeof text, P_("Replaced %zu match; search again", "Replaced %zu matches; search again", changed), changed); say_toast(text);
}
enum { FS_PAGE = 16, FS_PREV, FS_NEXT, FS_CHECK, FS_REPLACE, FS_CLOSE };
static const char *const filesearch_actions[] = {
    N_("Previous page"), N_("Next page"), N_("Toggle all checked"), N_("Replace checked..."), N_("Close"),
};

struct filesearch_results {
    const struct edit_filesearch *search;
    size_t first, count;
    int rows;
    char label[768];
};

static int filesearch_result_count(void *arg)
{
    struct filesearch_results *r = arg;
    r->count = r->search->count;
    r->rows = (int)MIN(r->count > r->first ? r->count - r->first : 0, (size_t)FS_PAGE);
    return r->rows + 1 + (int)G_N_ELEMENTS(filesearch_actions);
}

static const char *filesearch_result_label(int i, char *unused, size_t capacity, void *arg)
{
    (void)unused; (void)capacity;
    struct filesearch_results *r = arg;
    char *buf = r->label; size_t size = sizeof r->label;
    if (!i) {
        const char *status = *r->search->error ? r->search->error : *r->search->warning ? r->search->warning :
                             r->search->done ? _("Results") : _("Searching...");
        snprintf(buf, size, P_("%.*s: %zu match", "%.*s: %zu matches", r->count),
                 (int)ui_cut(status, INT_MAX, 255), status, r->count);
    } else if (i <= r->rows) {
        const struct edit_filematch *m = &r->search->matches[r->first + (size_t)i - 1];
        snprintf(buf, size, "[%c] %.*s:%zu:%zu  %.*s", m->checked ? 'x' : ' ',
                 (int)ui_cut(m->path, INT_MAX, 300), m->path, m->line, m->column,
                 (int)ui_cut(m->preview, INT_MAX, 300), m->preview);
    } else return _(filesearch_actions[i - r->rows - 1]);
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
        .initial = 1, .modal = { .wait = edit_modal_wait, .underlay = modal_underlay } };
    for (;;) {
        filesearch_tick();
        size_t first = filesearch_ui.selected / FS_PAGE * FS_PAGE;
        r.first = first;
        int picked;
        if (!edit_pick_run(&picker, &picked) || !picked) return;
        picker.initial = picked;
        if (picked <= r.rows) {
            size_t i = filesearch_ui.selected = first + (size_t)picked - 1;
            static const struct ui_command actions[] = {
                { .id = 1, .projections = UI_CMD_MENU, .name = N_("Open result") },
                { .id = 2, .projections = UI_CMD_MENU, .name = N_("Toggle checked") },
                { .id = 3, .projections = UI_CMD_MENU, .name = N_("Cancel") },
            };
            int act = edit_menu_run(&(struct ui_command_set){ actions, G_N_ELEMENTS(actions), menu_select, NULL }, 2, 3);
            if (quit_requested) return;
            if (act == 1) { filesearch_open_match(&search->matches[i]); return; }
            if (act == 2) search->matches[i].checked = !search->matches[i].checked;
        } else switch (FS_PAGE + picked - r.rows) {
        case FS_CLOSE: return;
        case FS_PREV: filesearch_ui.selected = first >= FS_PAGE ? first - FS_PAGE : 0; break;
        case FS_NEXT: if (first + FS_PAGE < r.count) filesearch_ui.selected = first + FS_PAGE; break;
        case FS_CHECK: {
            size_t i = 0;
            while (i < r.count && search->matches[i].checked) i++;
            int any = i < r.count;
            for (i = 0; i < r.count; i++) search->matches[i].checked = any;
            break;
        }
        case FS_REPLACE: filesearch_replace_checked(); break;
        }
    }
}
enum {
    FSF_FIND = 1, FSF_SCOPE, FSF_FOLDER, FSF_INCLUDE, FSF_EXCLUDE, FSF_MODE,
    FSF_CASE, FSF_RECURSIVE, FSF_HIDDEN, FSF_LINKS,
    FSF_START, FSF_RESULTS, FSF_CANCEL_RUN, FSF_CLOSE,
};

struct filesearch_form {
    const char *scopes[3];
    const char *modes[4];
    int open_results;
    char results[128];
    struct ui_field_spec spec[FSF_CLOSE];
};

static int filesearch_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct filesearch_form *f = arg;
    const struct filesearch_fields *draft = &filesearch_fields;
    snprintf(f->results, sizeof f->results, (filesearch_ui.search && !filesearch_ui.search->done) ? _("Results (%zu) - searching") : _("Results (%zu)"),
             filesearch_ui.search ? filesearch_ui.search->count : 0);
    const struct ui_field_spec spec[] = {
        { .id = FSF_FIND, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_fields, pattern), .size = sizeof draft->pattern,
          .prompt = _("Find in Files:"), .label = _("Find"), .edit = &edit_prompt_spec },
        { .id = FSF_SCOPE, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct filesearch_fields, scope), .size = sizeof(int),
          .options = f->scopes, .noptions = 3, .label = _("Scope") },
        { .id = FSF_FOLDER, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_fields, root), .size = sizeof draft->root,
          .prompt = _("Search folder:"), .label = _("Folder"), .edit = &edit_prompt_spec },
        { .id = FSF_INCLUDE, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_fields, include), .size = sizeof draft->include,
          .prompt = _("Include globs (; separated):"), .label = _("Include"), .edit = &edit_prompt_spec },
        { .id = FSF_EXCLUDE, .kind = UI_FIELD_TEXT, .offset = offsetof(struct filesearch_fields, exclude), .size = sizeof draft->exclude,
          .prompt = _("Exclude globs (; separated):"), .label = _("Exclude"), .edit = &edit_prompt_spec },
        { .id = FSF_MODE, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct filesearch_fields, mode), .size = sizeof(int),
          .options = f->modes, .noptions = 4, .label = _("Mode") },
        { .id = FSF_CASE, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_fields, match_case), .size = sizeof(int), .label = _("Match case") },
        { .id = FSF_RECURSIVE, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_fields, recursive), .size = sizeof(int), .label = _("Recursive") },
        { .id = FSF_HIDDEN, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_fields, hidden), .size = sizeof(int), .label = _("Hidden files") },
        { .id = FSF_LINKS, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct filesearch_fields, follow_links), .size = sizeof(int), .label = _("Follow symbolic links") },
        { .id = FSF_START, .kind = UI_FIELD_SUBMIT, .label = _("Start search") },
        { .id = FSF_RESULTS, .kind = UI_FIELD_ACTION, .label = f->results },
        { .id = FSF_CANCEL_RUN, .kind = UI_FIELD_ACTION, .label = _("Cancel running search"), .modes = 1 },
        { .id = FSF_CLOSE, .kind = UI_FIELD_ACTION, .label = _("Close") },
    };
    memcpy(f->spec, spec, sizeof spec);
    return (int)ui_form_emit_fields(out, (size_t)max, f->spec, G_N_ELEMENTS(spec), &filesearch_fields, (filesearch_ui.search && !filesearch_ui.search->done) ? 1 : 0, f);
}

static int filesearch_form_action(int id, int key, int mods, int dir, void *arg)
{
    struct filesearch_form *f = arg;
    int act = key == '\n' || key == ' ' || key == K_POINTER;
    if (id == FSF_SCOPE && (act || dir)) {
        /* searchPlaceChanged: choosing In Folder sets the current folder. */
        filesearch_fields.scope = (filesearch_fields.scope + (dir < 0 ? 2 : 1)) % 3;
        if (!filesearch_fields.scope) filesearch_current_folder(0);
        return 1;
    }
    if (id == FSF_RESULTS && act) {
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

/* openSearchView (Find in Files): an empty folder becomes the active
 * document's; the place is kept. */
static void filesearch_menu(void)
{
    filesearch_current_folder(1);
    filesearch_tick();
    struct filesearch_form f = {
        .scopes = { _("Folder"), _("Current Project"), _("Open Documents") },
        .modes = { _(mode_names[0]), _(mode_names[1]), _(mode_names[2]), _(mode_names[3]) },
    };

    edit_modal_begin();
    ime_set_focus(1);
    struct ui_form form = {
        .bar_title = "edit",
        .info = { _("Find in Files..."), NULL, NULL },
        .label_width = 24,
        .rebuild = filesearch_form_rebuild,
        .on_action = filesearch_form_action,
        .on_submit = filesearch_start_ui,
        .modal.wait = edit_modal_wait,
        .tab_nav = 1,
        .arg = &f,
    };
    int r = ui_form_run(&form);
    edit_modal_result(r);
    if (r != UI_FORM_QUIT && f.open_results) filesearch_results_ui();
    draw();
}
static void filesearch_done(void)
{
    edit_filesearch_free(filesearch_ui.search);
    memset(&filesearch_ui, 0, sizeof filesearch_ui);
    filesearch_fields = (struct filesearch_fields){ .scope = 2, .recursive = 1, .include = "*" };
}
