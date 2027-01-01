/* Actual editor callbacks with the established framebuffer/key harness. */
/* The harness first: it renames its stand-ins before base.h is read. */
#include "i18n-stub.h"
#include "test-edit-lsp-ui-harness.inc"
#include <pwd.h>

/* The user's home for edit-lsp.json: a folder beside the fixtures, never the
 * account's own (built with --wrap=getpwuid; the user is EDIT_USER as root,
 * the account running the test otherwise). */
static char lsp_test_home[PATH_MAX];
struct passwd *__real_getpwuid(uid_t uid);
struct passwd *__wrap_getpwuid(uid_t uid)
{
    struct passwd *pw = __real_getpwuid(uid);
    if (!pw || (uid != EDIT_USER && uid != getuid()) || !*lsp_test_home) return pw;
    static struct passwd copy;
    copy = *pw;
    copy.pw_dir = lsp_test_home;
    return &copy;
}
/* A note of d's has s. */
static int note_has(struct doc *d, const char *s)
{
    struct docui *u = d->ui;
    for (int i = 0; i < u->nnotes; i++) if (strstr(u->notes[i].text, s)) return 1;
    return 0;
}

static void lsp_ui_wait(struct language_document *binding)
{
    int64_t end = g_get_monotonic_time() + 10000000;
    while (g_get_monotonic_time() < end) {
        language_tick();
        if (binding && ed_lsp_status(binding->server->client).state == ED_LSP_READY && !language_requests->len) return;
        poll(NULL, 0, 2);
    }
    CHECK(0 && "Language request timed out");
}
/* A workspace edit's documentChanges built as the client decodes them, then
 * applied through the editor's real language_apply. */
static GPtrArray *ui_changes;
static void ui_text_free(gpointer p) { EdLspTextEdit *e = p; g_free(e->new_text); g_free(e); }
static void ui_change_free(gpointer p) { EdLspDocumentEdit *c = p; g_free(c->uri); g_free(c->old_uri); g_ptr_array_unref(c->edits); g_free(c); }
static EdLspDocumentEdit *ui_change(EdLspEditKind kind, const char *rel, const char *old_rel)
{
    if (!ui_changes) ui_changes = g_ptr_array_new_with_free_func(ui_change_free);
    EdLspDocumentEdit *c = g_new0(EdLspDocumentEdit, 1); c->kind = kind; c->version = -1;
    c->uri = g_filename_to_uri(at_dir(rel), NULL, NULL); c->old_uri = old_rel ? g_filename_to_uri(at_dir(old_rel), NULL, NULL) : NULL;
    c->edits = g_ptr_array_new_with_free_func(ui_text_free); g_ptr_array_add(ui_changes, c); return c;
}
static void ui_edit(EdLspDocumentEdit *c, EdLspRange range, const char *text)
{
    EdLspTextEdit *e = g_new0(EdLspTextEdit, 1); e->range = range; e->new_text = g_strdup(text); g_ptr_array_add(c->edits, e);
}
static int ui_apply_confirm(struct language_server *s, struct doc *origin, int confirm_yes)
{
    GPtrArray *annotations = g_ptr_array_new(); EdLspWorkspaceEdit w = {.documents = ui_changes, .annotations = annotations};
    if (confirm_yes) push('\n', 0, NULL);
    int ok = language_apply(s, &w, ed_lsp_status(s->client).revision, origin, 0);
    g_ptr_array_unref(annotations); g_clear_pointer(&ui_changes, g_ptr_array_unref); return ok;
}
static int ui_apply(struct language_server *s, struct doc *origin)
{
    return ui_apply_confirm(s, origin, 1);
}
static int reject_noreplace, populate_staged_dir;
int __real_rename(const char *from, const char *to);
int __real_rmdir(const char *path);
int __wrap_rename(const char *from, const char *to)
{
    int r = __real_rename(from, to);
    if (!r && populate_staged_dir == 1 && strstr(to, "/.edit-lsp-")) {
        char entry[PATH_MAX];
        CHECK(base_path_join(entry, sizeof entry, to, "appeared.txt") == 0);
        int fd = open(entry, O_WRONLY | O_CREAT | O_EXCL, 0600); CHECK(fd >= 0 && !close(fd));
        populate_staged_dir = 0;
    }
    return r;
}
int __wrap_rmdir(const char *path)
{
    if (populate_staged_dir == 2 && strstr(path, "/.edit-lsp-") && !strcmp(base_path_name(path), "entry")) {
        char entry[PATH_MAX];
        CHECK(base_path_join(entry, sizeof entry, path, "appeared.txt") == 0);
        int fd = open(entry, O_WRONLY | O_CREAT | O_EXCL, 0600); CHECK(fd >= 0 && !close(fd));
        populate_staged_dir = 0;
    }
    return __real_rmdir(path);
}
int __real_renameat2(int olddir, const char *from, int newdir, const char *to, unsigned int flags);
int __wrap_renameat2(int olddir, const char *from, int newdir, const char *to, unsigned int flags)
{
    if (reject_noreplace && flags == RENAME_NOREPLACE) { errno = EINVAL; return -1; }
    return __real_renameat2(olddir, from, newdir, to, flags);
}
static int ui_exists(const char *rel) { struct stat st; return lstat(at_dir(rel), &st) == 0; }
static struct doc *ui_doc(const char *rel) { for (int i = 0; i < ndocs; i++) if (!strcmp(docs[i]->path, at_dir(rel))) return docs[i]; return NULL; }
/* Nothing moved aside is left behind in the folder. */
static int ui_leftovers(void)
{
    DIR *dir = opendir(test_dir); struct dirent *e; int n = 0; CHECK(dir);
    while ((e = readdir(dir))) n += strstr(e->d_name, ".edit-lsp-") != NULL;
    closedir(dir); return n;
}
static void lsp_ui_resources(struct language_server *s, struct doc *d)
{
    static const EdLspRange start = {{0, 0}, {0, 0}};
    /* CreateFile, then a text edit into it: the new file is the user's, and
     * opened and edited as Kate opens a document it edits (unsaved). */
    puts("LSP UI: create");
    ui_change(ED_LSP_EDIT_CREATE, "created.c", NULL); ui_edit(ui_change(ED_LSP_EDIT_TEXT, "created.c", NULL), start, "int created;\n");
    CHECK(ui_apply(s, d)); CHECK(ui_exists("created.c")); CHECK(file_bytes(at_dir("created.c"))[0] == '\0');
    struct stat st; CHECK(stat(at_dir("created.c"), &st) == 0); if (is_root) CHECK(st.st_uid == EDIT_USER);
    struct doc *created = ui_doc("created.c"); CHECK(created && text_is(created, "int created;\n") && doc_modified(created));
    close_doc_views(created);
    put_file(at_dir("exists.txt"), "kept\n");
    ui_change(ED_LSP_EDIT_CREATE, "exists.txt", NULL); CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "already exists"));
    ui_change(ED_LSP_EDIT_CREATE, "exists.txt", NULL)->ignore_if_exists = TRUE; CHECK(ui_apply(s, d)); CHECK(!strcmp(file_bytes(at_dir("exists.txt")), "kept\n"));
    put_file(at_dir("replaced.txt"), "old\n");
    EdLspDocumentEdit *over = ui_change(ED_LSP_EDIT_CREATE, "replaced.txt", NULL); over->overwrite = over->ignore_if_exists = TRUE; /* overwrite wins */
    CHECK(ui_apply(s, d)); CHECK(file_bytes(at_dir("replaced.txt"))[0] == '\0'); CHECK(ui_leftovers() == 0);
    if (is_root) {
        /* The editor runs as root; operations are the user's: a root folder refuses them. */
        CHECK(mkdir(at_dir("root-only"), 0755) == 0); FILE *f = fopen(at_dir("root-only/file.txt"), "w"); CHECK(f && fclose(f) == 0);
        ui_change(ED_LSP_EDIT_CREATE, "root-only/new.txt", NULL); CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "Permission denied") && !ui_exists("root-only/new.txt"));
        ui_change(ED_LSP_EDIT_DELETE, "root-only/file.txt", NULL); CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "Permission denied") && ui_exists("root-only/file.txt"));
        ui_change(ED_LSP_EDIT_RENAME, "taken.txt", "root-only/file.txt"); CHECK(!ui_apply(s, d)); CHECK(ui_exists("root-only/file.txt") && !ui_exists("taken.txt"));
    }

    /* RenameFile of an open, modified document: it follows (path, name, watch,
     * session state, language binding); its text and undo stay. */
    puts("LSP UI: rename open document");
    put_file(at_dir("moved-from.cpp"), "int moved;\n");
    struct doc *moved = open_file(at_dir("moved-from.cpp")); CHECK(moved && language_attach(moved, 1));
    CHECK(doc_edit(moved, 0, "// edited\n", 10) == 0); show_doc(active, d);
    ui_change(ED_LSP_EDIT_RENAME, "moved-to.cpp", "moved-from.cpp"); CHECK(ui_apply(s, d));
    CHECK(!ui_exists("moved-from.cpp") && !strcmp(file_bytes(at_dir("moved-to.cpp")), "int moved;\n"));
    CHECK(ui_doc("moved-to.cpp") == moved && !ui_doc("moved-from.cpp") && moved->watch >= 0);
    CHECK(text_is(moved, "// edited\nint moved;\n") && doc_modified(moved));
    char name[256]; doc_name(moved, name, sizeof name); CHECK(!strcmp(name, "moved-to.cpp"));
    struct edit_session_state state; CHECK(session_capture(&state, 0) == 0); int in_session = 0;
    for (size_t i = 0; i < state.ndocuments; i++) in_session |= state.documents[i].path && !strcmp(state.documents[i].path, at_dir("moved-to.cpp"));
    edit_session_free(&state); CHECK(in_session);
    language_tick(); struct language_document *follow = language_binding(moved); char *moved_uri = g_filename_to_uri(at_dir("moved-to.cpp"), NULL, NULL);
    CHECK(follow && !strcmp(follow->uri, moved_uri)); g_free(moved_uri); lsp_ui_wait(follow);
    size_t c, a; CHECK(doc_history_step(moved, DOC_UNDO, &c, &a)); CHECK(text_is(moved, "int moved;\n")); language_changed(moved);

    /* RenameFile onto an existing file without overwrite is refused; with
     * ignoreIfExists it does nothing; onto a modified open document it is
     * refused even with overwrite. */
    puts("LSP UI: rename onto existing");
    put_file(at_dir("b.txt"), "bee\n");
    ui_change(ED_LSP_EDIT_RENAME, "exists.txt", "b.txt"); CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "already exists"));
    CHECK(!strcmp(file_bytes(at_dir("b.txt")), "bee\n") && !strcmp(file_bytes(at_dir("exists.txt")), "kept\n"));
    reject_noreplace = 1;
    put_file(at_dir("fallback.txt"), "safe\n");
    ui_change(ED_LSP_EDIT_RENAME, "atomic-unavailable.txt", "fallback.txt");
    CHECK(ui_apply(s, d) && !ui_exists("fallback.txt") && !strcmp(file_bytes(at_dir("atomic-unavailable.txt")), "safe\n"));
    ui_change(ED_LSP_EDIT_DELETE, "atomic-unavailable.txt", NULL);
    CHECK(ui_apply(s, d) && !ui_exists("atomic-unavailable.txt") && !ui_leftovers());
    CHECK(mkdir(at_dir("fallback-dir"), 0755) == 0);
    ui_change(ED_LSP_EDIT_RENAME, "no-directory-fallback", "fallback-dir");
    CHECK(!ui_apply(s, d) && ui_exists("fallback-dir") && !ui_exists("no-directory-fallback"));
    CHECK(strstr(language_failure, "this drive cannot rename"));
    reject_noreplace = 0;
    ui_change(ED_LSP_EDIT_RENAME, "exists.txt", "b.txt")->ignore_if_exists = TRUE; CHECK(ui_apply(s, d)); CHECK(ui_exists("b.txt"));
    struct doc *target = open_file(at_dir("exists.txt")); CHECK(target && doc_edit(target, 0, "x", 1) == 0); show_doc(active, d);
    ui_change(ED_LSP_EDIT_RENAME, "exists.txt", "b.txt")->overwrite = TRUE; CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "unsaved changes"));
    CHECK(!strcmp(file_bytes(at_dir("b.txt")), "bee\n") && !strcmp(file_bytes(at_dir("exists.txt")), "kept\n") && text_is(target, "xkept\n"));
    CHECK(doc_history_step(target, DOC_UNDO, &c, &a)); close_doc_views(target); CHECK(ui_leftovers() == 0);

    /* DeleteFile of an open modified document asks for confirmation, then asks
     * as closing does: Cancel aborts the whole edit (the earlier CreateFile is
     * undone), Discard applies. */
    puts("LSP UI: delete open modified document");
    put_file(at_dir("doomed.txt"), "doomed\n");
    struct doc *doomed = open_file(at_dir("doomed.txt")); CHECK(doomed && doc_edit(doomed, 0, "unsaved ", 8) == 0); show_doc(active, d);
    ui_change(ED_LSP_EDIT_CREATE, "side.txt", NULL); ui_change(ED_LSP_EDIT_DELETE, "doomed.txt", NULL);
    push('\n', 0, NULL); push(27, 0, NULL); CHECK(!ui_apply_confirm(s, d, 0)); CHECK(qhead == qtail); CHECK(strstr(language_failure, "cancelled"));
    CHECK(!ui_exists("side.txt") && !strcmp(file_bytes(at_dir("doomed.txt")), "doomed\n"));
    CHECK(live_document(doomed) == doomed && text_is(doomed, "unsaved doomed\n") && doc_modified(doomed));
    ui_change(ED_LSP_EDIT_CREATE, "side.txt", NULL); ui_change(ED_LSP_EDIT_DELETE, "doomed.txt", NULL);
    push('\n', 0, NULL); push('d', 0, NULL); CHECK(ui_apply_confirm(s, d, 0)); CHECK(qhead == qtail);
    CHECK(ui_exists("side.txt") && !ui_exists("doomed.txt") && !ui_doc("doomed.txt") && ui_leftovers() == 0);
    /* A folder: not without recursive when it has contents; recursive removes it. */
    CHECK(mkdir(at_dir("folder"), 0755) == 0); if (is_root) CHECK(chown(at_dir("folder"), EDIT_USER, EDIT_USER) == 0);
    put_file(at_dir("folder/inner.txt"), "inner\n");
    CHECK(mkdir(at_dir("empty"), 0755) == 0); if (is_root) CHECK(chown(at_dir("empty"), EDIT_USER, EDIT_USER) == 0);
    ui_change(ED_LSP_EDIT_DELETE, "empty", NULL); ui_change(ED_LSP_EDIT_DELETE, "folder", NULL);
    CHECK(!ui_apply(s, d) && ui_exists("empty") && ui_exists("folder/inner.txt") && !ui_leftovers());
    CHECK(strstr(language_failure, "not empty"));
    ui_change(ED_LSP_EDIT_DELETE, "folder", NULL)->recursive = TRUE; CHECK(ui_apply(s, d)); CHECK(!ui_exists("folder") && ui_leftovers() == 0);
    populate_staged_dir = 1;
    ui_change(ED_LSP_EDIT_CREATE, "before-rmdir.txt", NULL); ui_change(ED_LSP_EDIT_DELETE, "empty", NULL);
    CHECK(!ui_apply(s, d) && !populate_staged_dir && strstr(language_failure, "not empty"));
    CHECK(ui_exists("empty/appeared.txt") && !ui_exists("before-rmdir.txt") && ui_leftovers() == 0);
    CHECK(unlink(at_dir("empty/appeared.txt")) == 0);
    populate_staged_dir = 2;
    ui_change(ED_LSP_EDIT_DELETE, "empty", NULL);
    CHECK(ui_apply(s, d) && !populate_staged_dir && !ui_exists("empty") && ui_leftovers() == 1);
    CHECK(note_has(d, "could not be removed"));
    DIR *staged = opendir(test_dir); CHECK(staged);
    for (struct dirent *entry; (entry = readdir(staged));) {
        if (strncmp(entry->d_name, ".edit-lsp-", 10)) continue;
        char relative[PATH_MAX]; snprintf(relative, sizeof relative, "%s/entry/appeared.txt", entry->d_name);
        CHECK(ui_exists(relative) && base_remove_tree(at_dir(entry->d_name)) == 0);
    }
    closedir(staged);
    CHECK(!ui_leftovers());
    ui_change(ED_LSP_EDIT_DELETE, "gone.txt", NULL); CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "does not exist"));
    ui_change(ED_LSP_EDIT_DELETE, "gone.txt", NULL)->ignore_if_not_exists = TRUE; CHECK(ui_apply(s, d));

    /* Replacing a directory link changes the meaning of later resource URIs. */
    CHECK(!mkdir(at_dir("original-dir"), 0755) && !mkdir(at_dir("new-dir"), 0755));
    if (is_root) {
        CHECK(!chown(at_dir("original-dir"), EDIT_USER, EDIT_USER));
        CHECK(!chown(at_dir("new-dir"), EDIT_USER, EDIT_USER));
    }
    put_file(at_dir("original-dir/notes.txt"), "original\n");
    put_file(at_dir("new-dir/notes.txt"), "new\n");
    CHECK(!symlink("original-dir", at_dir("dir-link")));
    for (int kind = 0; kind < 3; kind++) {
        ui_change(ED_LSP_EDIT_RENAME, "moved-link", "dir-link");
        ui_change(ED_LSP_EDIT_RENAME, "dir-link", "new-dir");
        if (!kind) ui_change(ED_LSP_EDIT_DELETE, "dir-link/notes.txt", NULL);
        else if (kind == 1) ui_change(ED_LSP_EDIT_RENAME, "wrong.txt", "dir-link/notes.txt");
        else ui_change(ED_LSP_EDIT_RENAME, "dir-link/wrong.txt", "b.txt");
        CHECK(!ui_apply(s, d) && strstr(language_failure, "no longer names"));
        CHECK(!strcmp(file_bytes(at_dir("original-dir/notes.txt")), "original\n"));
        CHECK(!strcmp(file_bytes(at_dir("new-dir/notes.txt")), "new\n"));
        CHECK(ui_exists("dir-link") && !ui_exists("moved-link") && !ui_exists("wrong.txt"));
    }
    /* A failure in the middle: everything before it undone, applied=false. */
    puts("LSP UI: rollback");
    put_file(at_dir("keep.txt"), "keep\n");
    struct language_document *binding = language_binding(d); char *before = text_of(d); size_t done = d->done;
    EdLspDocumentEdit *text = ui_change(ED_LSP_EDIT_TEXT, "sample.cpp", NULL); CHECK(ed_lsp_document(binding->server->client, binding->uri, &text->version)); ui_edit(text, start, "// rolled back\n");
    ui_change(ED_LSP_EDIT_DELETE, "keep.txt", NULL); ui_change(ED_LSP_EDIT_RENAME, "c.txt", "b.txt");
    ui_change(ED_LSP_EDIT_CREATE, "exists.txt", NULL); ui_change(ED_LSP_EDIT_CREATE, "never.txt", NULL);
    CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "already exists"));
    CHECK(text_is(d, before) && d->done == done); free(before);
    CHECK(!strcmp(file_bytes(at_dir("keep.txt")), "keep\n") && !strcmp(file_bytes(at_dir("b.txt")), "bee\n"));
    CHECK(!ui_exists("c.txt") && !ui_exists("never.txt") && ui_leftovers() == 0);
    /* A text edit failing after a CreateFile: the created file is removed and
     * the document opened for it closed again. */
    ui_change(ED_LSP_EDIT_CREATE, "later.txt", NULL); ui_edit(ui_change(ED_LSP_EDIT_TEXT, "later.txt", NULL), (EdLspRange){{3, 0}, {3, 0}}, "x");
    CHECK(!ui_apply(s, d)); CHECK(strstr(language_failure, "Invalid workspace edit")); CHECK(!ui_exists("later.txt") && !ui_doc("later.txt"));
    /* A stale versioned text edit is found before any file changes or confirmation. */
    text = ui_change(ED_LSP_EDIT_TEXT, "sample.cpp", NULL); CHECK(ed_lsp_document(binding->server->client, binding->uri, &text->version)); text->version += 7; ui_edit(text, start, "x");
    ui_change(ED_LSP_EDIT_RENAME, "c.txt", "b.txt"); ui_change(ED_LSP_EDIT_RENAME, "b.txt", "c.txt");
    CHECK(!ui_apply_confirm(s, d, 0)); CHECK(strstr(language_failure, "Stale")); CHECK(ui_exists("b.txt") && !ui_exists("c.txt"));
    /* Malformed operations are refused before anything changes or confirmation. */
    ui_change(ED_LSP_EDIT_CREATE, "never.txt", NULL); ui_change(ED_LSP_EDIT_INVALID, "never.txt", NULL);
    CHECK(!ui_apply_confirm(s, d, 0)); CHECK(strstr(language_failure, "malformed") && !ui_exists("never.txt"));
    /* Cancelling confirmation on a resource operation refuses the edit. */
    ui_change(ED_LSP_EDIT_CREATE, "declined.txt", NULL);
    push(27, 0, NULL); CHECK(!ui_apply_confirm(s, d, 0)); CHECK(qhead == qtail);
    CHECK(strstr(language_failure, "did not apply") && !ui_exists("declined.txt"));
    show_doc(active, d);
}
static void lsp_ui_text_targets(struct language_server *server, struct doc *origin)
{
    static const EdLspRange start = {{0, 0}, {0, 0}};
    char outside[PATH_MAX]; CHECK(base_path_join(outside, sizeof outside, lsp_test_home, "outside.txt") == 0);
    put_file(outside, "outside\n");
    CHECK(symlink(outside, at_dir("link.txt")) == 0);
    ui_edit(ui_change(ED_LSP_EDIT_TEXT, "link.txt", NULL), start, "edited ");
    push(27, 0, NULL); CHECK(!ui_apply_confirm(server, origin, 0) && qhead == qtail);
    CHECK(!doc_for_path(outside) && !strcmp(file_bytes(outside), "outside\n"));
    ui_edit(ui_change(ED_LSP_EDIT_TEXT, "link.txt", NULL), start, "edited ");
    CHECK(ui_apply(server, origin));
    struct doc *external = doc_for_path(outside);
    CHECK(external && text_is(external, "edited outside\n") && doc_modified(external));
    ui_change(ED_LSP_EDIT_RENAME, "link-renamed.txt", "link.txt");
    CHECK(ui_apply(server, origin) && !ui_exists("link.txt") && ui_exists("link-renamed.txt"));
    ui_change(ED_LSP_EDIT_DELETE, "link-renamed.txt", NULL);
    CHECK(ui_apply(server, origin) && !ui_exists("link-renamed.txt") && doc_for_path(outside) == external);
    CHECK(!strcmp(file_bytes(outside), "outside\n"));
    close_doc_views(external);

    static const char binary[] = "before\0after\n";
    const char *path = at_dir("nul.txt");
    CHECK(g_file_set_contents(path, binary, sizeof binary - 1, NULL));
    if (is_root) CHECK(chown(path, EDIT_USER, EDIT_USER) == 0);
    struct doc *d = open_file(path); CHECK(d && buffer_length(&d->buf) == sizeof binary - 1);
    ui_edit(ui_change(ED_LSP_EDIT_TEXT, "nul.txt", NULL), start, "edited ");
    CHECK(!ui_apply_confirm(server, origin, 0) && strstr(language_failure, "NUL"));
    CHECK(!memcmp(buffer_text(&d->buf), binary, sizeof binary - 1) && !doc_modified(d));
    close_doc_views(d);
    show_doc(active, origin);
    puts("PASS workspace text edits check symlink targets and preserve documents containing NUL");
}
/* Toggle Diagnostic Notifications (the menu's 24th row) through the menu. */
static void toggle_diagnostics(void)
{
    for (int i = 0; i < 23; i++) push(K_DOWN, 0, NULL);
    push('\n', 0, NULL); language_menu(); CHECK(qhead == qtail);
}
/* edit-lsp.json: one changed member merged into the file's current bytes
 * under the shared transaction's lock; other keys kept; an invalid file left
 * as it is, with the reason shown. */
static void lsp_ui_settings(struct doc *d)
{
    puts("LSP UI: settings writer");
    char dir[PATH_MAX], cfg[PATH_MAX], lock[PATH_MAX + 8];
    snprintf(dir, sizeof dir, "%s/.config/locachy", lsp_test_home);
    snprintf(cfg, sizeof cfg, "%s/edit-lsp.json", dir); snprintf(lock, sizeof lock, "%s.lock", cfg);
    CHECK(g_mkdir_with_parents(dir, 0700) == 0);
    if (is_root) { char up[PATH_MAX]; snprintf(up, sizeof up, "%s/.config", lsp_test_home); CHECK(chown(up, EDIT_USER, EDIT_USER) == 0 && chown(dir, EDIT_USER, EDIT_USER) == 0); }
    put_file(cfg, "{\"servers\":{\"python\":{\"command\":[\"pylsp\",\"-v\"]}},\"options\":{\"hover\":false,\"diagnostics\":true},\"extra\":1}\n");
    show_doc(active, d); CHECK(language_show_diagnostics == 1);
    toggle_diagnostics(); CHECK(language_show_diagnostics == 0);
    JsonParser *p = json_parser_new(); CHECK(json_parser_load_from_file(p, cfg, NULL) && json_parser_get_root(p) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p)));
    JsonNode *root = json_parser_get_root(p), *options = ed_lsp_json_member(root, "options");
    JsonNode *command = ed_lsp_json_member(ed_lsp_json_member(ed_lsp_json_member(root, "servers"), "python"), "command");
    CHECK(ed_lsp_json_member(root, "extra") && json_node_get_int(ed_lsp_json_member(root, "extra")) == 1);
    CHECK(ed_lsp_json_member(options, "hover") && !json_node_get_boolean(ed_lsp_json_member(options, "hover")));
    CHECK(ed_lsp_json_member(options, "diagnostics") && !json_node_get_boolean(ed_lsp_json_member(options, "diagnostics")));
    CHECK(command && JSON_NODE_HOLDS_ARRAY(command) && json_array_get_length(json_node_get_array(command)) == 2 &&
          !strcmp(json_array_get_string_element(json_node_get_array(command), 1), "-v"));
    g_object_unref(p);
    JsonNode *memory = ed_lsp_json_member(ed_lsp_json_member(language_settings, "options"), "diagnostics");
    CHECK(memory && !json_node_get_boolean(memory));
    CHECK(json_node_get_int(ed_lsp_json_member(language_settings, "extra")) == 1);
    struct stat st; CHECK(stat(lock, &st) == 0 && S_ISREG(st.st_mode)); /* the shared transaction's lock */
    /* Not JSON: byte for byte as it was, the value in use unchanged, the reason shown. */
    static const char broken[] = "{ \"options\": not json\n";
    put_file(cfg, broken);
    toggle_diagnostics(); CHECK(language_show_diagnostics == 0);
    CHECK(!strcmp(file_bytes(cfg), broken) && note_has(d, "is not valid JSON") && note_has(d, "nothing was changed"));
    /* A key on the way that is not an object: the same. */
    static const char shape[] = "{\"options\":\"x\",\"extra\":2}\n";
    put_file(cfg, shape);
    toggle_diagnostics(); CHECK(language_show_diagnostics == 0);
    CHECK(!strcmp(file_bytes(cfg), shape) && note_has(d, "\"options\" is not a JSON object"));
    /* A valid small input whose reserialization would exceed the same limit. */
    static const char prefix[] = "{\"padding\":\"";
    g_autofree char *padding = g_strnfill(LANGUAGE_CONFIG_MAX - sizeof prefix - 1, 'x');
    g_autofree char *near_limit = g_strconcat(prefix, padding, "\"}", NULL);
    CHECK(strlen(near_limit) == LANGUAGE_CONFIG_MAX);
    put_file(cfg, near_limit);
    toggle_diagnostics(); CHECK(language_show_diagnostics == 0);
    CHECK(stat(cfg, &st) == 0 && st.st_size == LANGUAGE_CONFIG_MAX && note_has(d, strerror(EFBIG)));
    puts("PASS edit-lsp.json writes: one option merged into the file's current bytes under its lock, other keys kept, "
         "the toggle changed after the write; invalid JSON and a non-object key left byte-identical with the reason shown");
}
/* Format on Save as Kate's LSP client does it: the file is written at once,
 * then formatted and written again when the server answers. Ctrl+S: both
 * writes. Ctrl+W, Save: the edits are on disk before the document closes;
 * the formatter's answer for a closed document is dropped. */
static void lsp_ui_format_on_save(struct doc *d, struct language_document *binding)
{
    puts("LSP UI: format on save (Ctrl+S, then Ctrl+W Save)");
    show_doc(active, d);
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s", d->path);
    CHECK(strstr(file_bytes(path), "a+b"));
    language_format_save = 1; lsp_ui_wait(binding);
    CHECK(doc_edit(d, 0, "// saved\n", 9) == 0); language_changed(d); CHECK(doc_modified(d));
    key('s', KEYS_CTRL); /* written at once, unformatted */
    CHECK(!doc_modified(d) && strstr(file_bytes(path), "// saved\n") && strstr(file_bytes(path), "a+b"));
    lsp_ui_wait(binding); /* clangd's answer applied, then written again */
    char *text = text_of(d);
    CHECK(text && !doc_modified(d) && !strcmp(file_bytes(path), text) && strstr(text, "a + b"));
    free(text);
    CHECK(doc_edit(d, 0, "// closing\n", 11) == 0); language_changed(d); CHECK(doc_modified(d));
    push('s', 0, NULL); key('w', KEYS_CTRL); /* Close Document: Save */
    CHECK(qhead == qtail && live_document(d) == NULL);
    CHECK(strstr(file_bytes(path), "// closing\n// saved\n"));
    for (int i = 0; i < 50; i++) { language_tick(); poll(NULL, 0, 2); } /* a late answer finds no document */
    CHECK(strstr(file_bytes(path), "// closing\n// saved\n"));
    language_format_save = 0;
    puts("PASS format on save as Kate: Ctrl+S writes at once and again with clangd's formatting; Ctrl+W Save writes "
         "the edits before the document closes, and a late answer changes nothing");
}
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    setlocale(LC_CTYPE, "C.UTF-8"); is_root = geteuid() == 0;
    CHECK(mkdir(argv[1], 0755) == 0); if (is_root) CHECK(chown(argv[1], EDIT_USER, EDIT_USER) == 0);
    char *real = realpath(argv[1], NULL); snprintf(test_dir, sizeof test_dir, "%s", real); free(real);
    snprintf(lsp_test_home, sizeof lsp_test_home, "%s-home", test_dir);
    CHECK(mkdir(lsp_test_home, 0700) == 0); if (is_root) CHECK(chown(lsp_test_home, EDIT_USER, EDIT_USER) == 0);
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    spaces[0] = (struct space){.cur = -1};
    CHECK(edit_layout_init(&view_layout) == 0);
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s/sample.cpp", test_dir);
    const char *code = "// Unicode 😀 中\nint add(int a, int b) { return a+b; }\nint main() { int value=add(1, 2); return value; }\n";
    CHECK(chmod(test_dir, 0755) == 0); /* mktemp parent must also be searchable by EDIT_USER. */
    char *parent = g_path_get_dirname(test_dir); CHECK(chmod(parent, 0755) == 0); g_free(parent);
    CHECK(g_file_set_contents(path, code, -1, NULL)); if (is_root) CHECK(chown(path, EDIT_USER, EDIT_USER) == 0);
    struct doc *d = open_file(path); CHECK(d); struct tab *t = cur_tab(); CHECK(t && t->doc == d);
    setbuf(stdout, NULL); puts("LSP UI: attach");
    language_init(); language_auto_completion = language_auto_signature = language_auto_hover = 0;
    language_tick(); CHECK(language_binding(d) == NULL && language_servers->len == 0);
    struct language_document *binding = language_attach(d, 1); CHECK(binding); lsp_ui_wait(binding);
    t->cursor = t->anchor = (size_t)(strstr(code, "value=") - code) + 2;
    /* Rename prompt -> actual clangd response -> actual doc/undo transaction. */
    push('r', 0, NULL); push('e', 0, NULL); push('n', 0, NULL); push('a', 0, NULL); push('m', 0, NULL); push('e', 0, NULL); push('d', 0, NULL); push('\n', 0, NULL);
    ime_set_mode(IME_MODE_EN); puts("LSP UI: rename"); language_request_action(ED_LSP_RENAME); lsp_ui_wait(binding);
    CHECK(strstr(buffer_text(&d->buf), "int renamed")); CHECK(strstr(buffer_text(&d->buf), "return renamed"));
    undo_redo(active, t, 0); language_changed(d); CHECK(text_is(d, code));
    /* Format callback is an undoable real edit, not just a backend result. */
    puts("LSP UI: format"); language_request_action(ED_LSP_FORMAT); lsp_ui_wait(binding); CHECK(strstr(buffer_text(&d->buf), "a + b"));
    undo_redo(active, t, 0); language_changed(d);
    /* Definition response navigates the current editor cursor. */
    t->cursor = t->anchor = (size_t)(strstr(code, "add(1") - code) + 1;
    language_request_action(ED_LSP_DEFINITION); lsp_ui_wait(binding); CHECK(buffer_line_of(&d->buf, cur_tab()->cursor) == 1);
    /* Signature/hover use real result viewers; Escape closes each. */
    cur_tab()->cursor = cur_tab()->anchor = (size_t)(strstr(code, "add(1") - code) + 1;
    push(27, 0, NULL); language_request_action(ED_LSP_HOVER); lsp_ui_wait(binding);
    /* Language menu actually dispatches Symbol Outline and its selected row. */
    for (int i = 0; i < 8; i++) push(K_DOWN, 0, NULL);
    push('\n', 0, NULL); push('\n', 0, NULL);
    language_menu(); lsp_ui_wait(binding); CHECK(buffer_line_of(&d->buf, cur_tab()->cursor) == 1);
    /* Cross-file rename-style edits stage every document, then one undo step
     * per document; accepting the confirmation must not drop the other file. */
    char other_path[PATH_MAX]; snprintf(other_path, sizeof other_path, "%s/other.cpp", test_dir);
    CHECK(g_file_set_contents(other_path, "int beta;\n", -1, NULL)); if (is_root) CHECK(chown(other_path, EDIT_USER, EDIT_USER) == 0);
    struct doc *other = open_file(other_path); CHECK(other); struct language_document *other_binding = language_attach(other, 1); CHECK(other_binding); lsp_ui_wait(other_binding);
    GPtrArray *documents = g_ptr_array_new(), *annotations = g_ptr_array_new(), *first_edits = g_ptr_array_new(), *other_edits = g_ptr_array_new();
    EdLspTextEdit first_edit = {.range = {{1, 4}, {1, 7}}, .new_text = "sum"}; EdLspTextEdit other_edit = {.range = {{0, 4}, {0, 8}}, .new_text = "gamma"};
    g_ptr_array_add(first_edits, &first_edit); g_ptr_array_add(other_edits, &other_edit);
    int64_t first_version, other_version;
    CHECK(ed_lsp_document(binding->server->client, binding->uri, &first_version));
    CHECK(ed_lsp_document(other_binding->server->client, other_binding->uri, &other_version));
    EdLspDocumentEdit first_change = {.uri = binding->uri, .version = first_version, .edits = first_edits};
    EdLspDocumentEdit other_change = {.uri = other_binding->uri, .version = other_version, .edits = other_edits};
    g_ptr_array_add(documents, &first_change); g_ptr_array_add(documents, &other_change); EdLspWorkspaceEdit workspace = {.documents = documents, .annotations = annotations};
    push('\n', 0, NULL); CHECK(language_apply(binding->server, &workspace, ed_lsp_status(binding->server->client).revision, d, 0));
    CHECK(strstr(ed_lsp_document(binding->server->client, binding->uri, NULL), "int sum")); CHECK(strstr(ed_lsp_document(other_binding->server->client, other_binding->uri, NULL), "int gamma"));
    size_t c, a; CHECK(doc_history_step(d, DOC_UNDO, &c, &a)); CHECK(doc_history_step(other, DOC_UNDO, &c, &a)); language_changed(d); language_changed(other);
    CHECK(text_is(d, code)); CHECK(text_is(other, "int beta;\n"));
    g_ptr_array_unref(documents); g_ptr_array_unref(annotations); g_ptr_array_unref(first_edits); g_ptr_array_unref(other_edits); show_doc(active, d);
    /* Restart Current from another tab must leave all existing bindings and
     * pending UI requests intact. Choose a document with no language id. */
    struct doc *unbound = new_doc(1); CHECK(unbound); show_doc(active, unbound);
    CHECK(!language_binding(unbound));
    EdLspRequest pending = {.method = ED_LSP_HIGHLIGHT};
    CHECK(language_send(binding, &pending, LANGUAGE_AUTOMATIC));
    guint servers = language_servers->len, requests = language_requests->len;
    language_restart(unbound, 0);
    CHECK(language_servers->len == servers && language_requests->len == requests);
    CHECK(language_binding(d) == binding && language_binding(other) == other_binding);
    CHECK(note_has(unbound, "No language server is attached"));
    close_doc_views(unbound); show_doc(active, d); lsp_ui_wait(binding);
    puts("PASS restarting the current server from an unbound document preserves other requests and bindings");
    lsp_ui_resources(binding->server, d); lsp_ui_text_targets(binding->server, d); lsp_ui_wait(binding);
    /* Formatting an attached buffer needs no disk file. Do not dispatch its
     * watch event: this tests the real LSP response against the live buffer. */
    CHECK(doc_edit(other, 0, "int sum=1+2;\n", 13) == 0); language_changed(other);
    CHECK(!unlink(other_path)); show_doc(active, other);
    language_request_action(ED_LSP_FORMAT); lsp_ui_wait(other_binding);
    CHECK(strstr(buffer_text(&other->buf), "int sum = 1 + 2;"));
    show_doc(active, d);
    CHECK(save(d, 0) == 0); lsp_ui_wait(binding);
    lsp_ui_format_on_save(d, binding);
    show_doc(active, other); lsp_ui_settings(other);
    char cfg[PATH_MAX]; CHECK(language_config_path(cfg) == 0 && !unlink(cfg));
    /* Both names are open and attached before Save As; the destination URI
     * must be released before the source's format-on-save request. */
    put_file(at_dir("save-src.cpp"), "int answer=40+2;\n");
    put_file(at_dir("save-dest.cpp"), "int old;\n");
    struct doc *dest = open_file(at_dir("save-dest.cpp")); CHECK(dest && language_attach(dest, 1));
    struct doc *src = open_file(at_dir("save-src.cpp")); CHECK(src);
    lsp_ui_wait(language_attach(src, 1)); language_format_save = 1;
    snprintf(pick_result, sizeof pick_result, "%s", test_dir);
    for (const char *p = "save-dest.cpp"; *p; p++) push(*p, 0, NULL);
    push('\n', 0, NULL); push(K_LEFT, 0, NULL); push('\n', 0, NULL);
    CHECK(save(src, 1) == 0 && qhead == qtail && !live_document(dest));
    struct language_document *saved = language_binding(src);
    CHECK(saved && saved->saving); lsp_ui_wait(saved);
    CHECK(strstr(file_bytes(at_dir("save-dest.cpp")), "int answer = 40 + 2;"));
    language_format_save = 0;
    /* A failed launch leaves a cached entry with no client. Install the
     * configured executable and retry from the still-unbound document. */
    const char *type; language_id(src, &type);
    g_autofree char *bin = g_build_filename(lsp_test_home, "clangd", NULL);
    g_autofree char *clangd = g_find_program_in_path("clangd"); CHECK(clangd);
    JsonArray *argv_override = json_array_new();
    json_array_add_string_element(argv_override, bin);
    JsonNode *command = json_node_new(JSON_NODE_ARRAY); json_node_take_array(command, argv_override);
    CHECK(language_store("servers", type, "command", command) == 0); json_node_free(command);
    language_restart(src, 0);
    CHECK(!language_binding(src));
    struct language_server *cached = language_find_server(type, test_dir);
    CHECK(cached && !cached->client);
    CHECK(!symlink(clangd, bin)); language_restart(src, 0);
    saved = language_binding(src); CHECK(saved); lsp_ui_wait(saved);
    language_done(); CHECK(language_servers == NULL);
    char settings_path[PATH_MAX]; CHECK(language_config_path(settings_path) == 0);
    int fd = open(settings_path, O_WRONLY | O_TRUNC); CHECK(fd >= 0);
    CHECK(!ftruncate(fd, LANGUAGE_CONFIG_MAX + 1) && !close(fd));
    language_init(); CHECK(language_config_error && strstr(language_config_error, strerror(EFBIG)) && !language_command("clangd"));
    language_done();
    if (is_root) {
        put_file(settings_path, "{}"); CHECK(!chmod(settings_path, 0000));
        language_init(); CHECK(language_config_error && strstr(language_config_error, strerror(EACCES)) && !language_settings);
        language_done();
    }
    CHECK(!unlink(settings_path));
    language_init(); CHECK(language_settings && !language_config_error); language_done();
    puts("PASS language configuration distinguishes absent, oversized and unreadable files and bounds writes");
    puts("PASS actual editor LSP callbacks: clangd rename/undo/format/navigation/hover/menu/save/cleanup, workspace create/rename/delete/rollback");
    return 0;
}
