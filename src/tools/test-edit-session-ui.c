/* Actual editor/session adapter integration over the scripted screen fixture.
 * No display, daemon or real account state: getpwuid isolates root's HOME. */
#define EDIT_SESSION_UI_TEST
/* The harness first: it renames its stand-ins before base.h is read. */
#include "i18n-stub.h"
#include "test-edit-ui.c"
#include <pwd.h>

static char session_test_home[256];
struct passwd *__real_getpwuid(uid_t uid);
struct passwd *__wrap_getpwuid(uid_t uid)
{
    struct passwd *pw = __real_getpwuid(uid);
    if (!pw || uid != EDIT_USER || !*session_test_home) return pw;
    static struct passwd copy;
    copy = *pw;
    copy.pw_dir = session_test_home;
    return &copy;
}

static void answer(const char *s)
{
    for (; *s; s++) push((unsigned char)*s, 0, NULL);
}
static void choose(int index)
{
    for (int i = 0; i < index; i++) push(K_DOWN, 0, NULL);
    push('\n', 0, NULL);
}
static void fresh_session_ui(void)
{
    reset();
    snprintf(session_name, sizeof session_name, "default");
    session_recording = SESSION_OFF; session_last_error = 0;
    session_digest[0] = 0;
    session_next = 0;
    quitting = 0;
}
static void check_doc_bytes(struct doc *d, const char *bytes, size_t length)
{
    CHECK(buffer_length(&d->buf) == length);
    char *actual = buffer_dup(&d->buf, 0, buffer_length(&d->buf));
    CHECK(actual && !memcmp(actual, bytes, length));
    free(actual);
}
static void read_saved(const char *name, struct edit_session_state *state, int recovered)
{
    CHECK(edit_session_load(name, state) == 0 && state->recovered == recovered);
}

static void test_live_restore(void)
{
    fresh_session_ui();
    session_startup();
    CHECK(session_recording == SESSION_RECORDING && ndocs == 0 && nspaces == 1 && spaces[0].cur == -1);
    struct edit_session_state state = {0};
    read_saved("default", &state, 1);
    CHECK(state.ndocuments == 0 && state.spaces[0].ntabs == 0);
    edit_session_free(&state);
    struct tab *t = open_text("session-file.txt", "disk\nold\n");
    CHECK(t);
    static const char data[] = "\xe4\xb8\xad\xe6\x96\x87\0\xf0\x9f\x8c\x8d\nsecond\nlast\n";
    CHECK(doc_set_text(t->doc, data, sizeof(data) - 1, DOC_TEXT_COPY) == 0);
    t->doc->saved = -1;
    t->doc->format = (struct file_format){ENC_UTF16BE, 1, EOL_CRLF};
    t->cursor = 11;
    t->anchor = 6;
    t->top = 12;
    t->left = 3;
    t->sub = 1;
    t->numbers = 0;
    t->wrap = 1;
    t->font_px = 28;
    struct doc *shared = t->doc;
    split_direction(1);
    CHECK(nspaces == 2);
    t = cur_tab();
    t->cursor = 6;
    t->anchor = 0;
    t->font_px = 36;
    editor_dispatch(EA_NEW, active, EDITOR_KEY);
    struct doc *untitled = cur_tab()->doc;
    static const char untitled_data[] = "unsaved\n\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\n";
    CHECK(doc_set_text(untitled, untitled_data, sizeof(untitled_data) - 1, DOC_TEXT_COPY) == 0);
    untitled->saved = -1;
    untitled->format = (struct file_format){ENC_GB18030, 0, EOL_CR};
    cur_tab()->cursor = 8;
    cur_tab()->anchor = 2;
    cur_tab()->font_px = 18;
    sidebar = 1;
    sidebar_width = 29;
    view_layout.root->ratio = 4200;
    CHECK(session_checkpoint(0, 1) == 0);
    CHECK(shared == spaces[1].tabs[0].doc);
    fresh_session_ui();
    answer("r");
    session_startup();
    CHECK(session_recording != SESSION_PROTECTED && ndocs == 2 && nspaces == 2 && active == 1 && sidebar && sidebar_width == 29);
    CHECK(view_layout.root->ratio == 4200 && spaces[1].cur == 1);
    CHECK(spaces[0].tabs[0].doc == spaces[1].tabs[0].doc);
    t = &spaces[0].tabs[0];
    CHECK(t->cursor == 11 && t->anchor == 6 && t->top == 12 && t->left == 3 && t->sub == 1);
    CHECK(t->wrap && !t->numbers && t->font_px == 28 && spaces[1].tabs[0].font_px == 36);
    check_doc_bytes(t->doc, data, sizeof(data) - 1);
    CHECK(doc_modified(t->doc) && t->doc->format.encoding == ENC_UTF16BE && t->doc->format.bom && t->doc->format.eol == EOL_CRLF);
    t = cur_tab();
    check_doc_bytes(t->doc, untitled_data, sizeof(untitled_data) - 1);
    CHECK(!t->doc->path[0] && doc_modified(t->doc) && t->font_px == 18);
    CHECK(t->doc->format.encoding == ENC_GB18030 && t->doc->format.eol == EOL_CR);
    CHECK(ask_quit(0) == 1);
    fresh_session_ui();
    session_startup();
    CHECK(ndocs == 2 && qhead == qtail && session_recording != SESSION_PROTECTED);
    check_doc_bytes(cur_tab()->doc, untitled_data, sizeof(untitled_data) - 1);
    puts("PASS actual session startup/restore/clean-quit: shared documents, NUL/Unicode, typed views/font/layout and unsaved buffers");
}

static int has_note(struct doc *d, const char *text)
{
    struct docui *u = d->ui;
    for (int i = 0; i < u->nnotes; i++) if (strstr(u->notes[i].text, text)) return 1;
    return 0;
}

/* Recovered edits of a file changed on disk since the checkpoint: the restore
 * warns, Save asks Save Nevertheless, and Cancel leaves the disk bytes. */
static void test_external_change(void)
{
    fresh_session_ui();
    snprintf(session_name, sizeof session_name, "external");
    session_recording = SESSION_RECORDING;
    struct tab *t = open_text("conflict.txt", "base\n");
    mc_apply(t, &(struct mc_request){ .operation = MC_TYPE, .s = active, .text = "mine ", .len = 5 });
    CHECK(doc_modified(t->doc));
    CHECK(session_checkpoint(0, 1) == 0);
    /* Unchanged disk: restored modified, no conflict. */
    fresh_session_ui();
    snprintf(session_name, sizeof session_name, "external");
    struct edit_session_state state = {0};
    CHECK(edit_session_load("external", &state) == 0 && state.documents[0].base[0]);
    CHECK(session_apply(&state, session_name) == 0);
    edit_session_free(&state);
    CHECK(ndocs == 1 && doc_modified(docs[0]) && docs[0]->disk == DISK_NONE && text_is(docs[0], "mine base\n"));
    CHECK(has_note(docs[0], "were restored from session"));
    /* Changed disk: warning and guarded Save. */
    put_file(at_dir("conflict.txt"), "theirs\n");
    fresh_session_ui();
    snprintf(session_name, sizeof session_name, "external");
    CHECK(edit_session_load("external", &state) == 0 && session_apply(&state, session_name) == 0);
    edit_session_free(&state);
    struct doc *d = docs[0];
    CHECK(d->disk == DISK_MODIFIED && doc_modified(d) && text_is(d, "mine base\n"));
    CHECK(has_note(d, "changed on disk after these unsaved changes were recorded"));
    push(27, 0, NULL); /* Cancel at Possible Data Loss */
    CHECK(save(d, 0) == -1);
    CHECK(!strcmp(file_bytes(at_dir("conflict.txt")), "theirs\n"));
    push('\n', 0, NULL); /* Save Nevertheless: an explicit choice */
    CHECK(save(d, 0) == 0);
    CHECK(!strcmp(file_bytes(at_dir("conflict.txt")), "mine base\n"));
    /* Deleted disk file: flagged deleted, still modified, nothing written. */
    mc_apply(cur_tab(), &(struct mc_request){ .operation = MC_TYPE, .s = active, .text = "x", .len = 1 });
    CHECK(session_checkpoint(0, 1) == 0);
    CHECK(unlink(at_dir("conflict.txt")) == 0);
    fresh_session_ui();
    snprintf(session_name, sizeof session_name, "external");
    CHECK(edit_session_load("external", &state) == 0 && session_apply(&state, session_name) == 0);
    edit_session_free(&state);
    CHECK(docs[0]->disk == DISK_DELETED && doc_modified(docs[0]));
    struct stat st;
    CHECK(stat(at_dir("conflict.txt"), &st) != 0);
    CHECK(edit_session_remove("external") == 0);
    puts("PASS actual restore of edits to externally changed/deleted files: warning, Save asks, Cancel keeps disk bytes");
}

static void test_live_actions(void)
{
    /* The actual menu routes to Save Session As, then New Session. */
    choose(3);
    answer("alpha\n");
    session_menu();
    CHECK(!strcmp(session_name, "alpha") && ndocs == 2);
    choose(0);
    answer("beta\n");
    session_menu();
    CHECK(!strcmp(session_name, "beta") && ndocs == 0 && nspaces == 1 && spaces[0].cur == -1);
    editor_dispatch(EA_NEW, active, EDITOR_KEY);
    mc_apply(cur_tab(), &(struct mc_request){ .operation = MC_TYPE, .s = active, .text = "beta work", .len = 9 });
    choose(1);
    choose(1); /* title, alpha, beta, default */
    session_menu();
    CHECK(!strcmp(session_name, "alpha") && ndocs == 2 && nspaces == 2);
    choose(1);
    choose(2);
    session_menu();
    CHECK(!strcmp(session_name, "beta") && ndocs == 1 && text_is(cur_tab()->doc, "beta work"));
    struct edit_session_state state = {0};
    read_saved("alpha", &state, 0);
    CHECK(state.ndocuments == 2 && state.documents[0].modified);
    edit_session_free(&state);
    /* The real editor's Sessions menu (Kate's: after Tools) exposes this menu. */
    const struct ui_command_set *menu = editor_menu_set(MENU_SESSIONS);
    CHECK(strcmp(editor_titles[MENU_SESSIONS].title, "Sessions") == 0 && MENU_SESSIONS == EDITOR_MENUS - 1);
    int session_action = 0;
    for (size_t i = 0; i < menu->count; i++) if (menu->commands[i].id == EA_SESSION_MANAGE) session_action = 1;
    CHECK(session_action);
    choose(2);
    editor_dispatch(EA_SESSION_MANAGE, active, 0);
    /* Explicit Save action and periodic view-only checkpoint. */
    choose(2);
    session_menu();
    cur_tab()->font_px = 44;
    cur_tab()->numbers = 0;
    clock_now += 3;
    session_tick();
    read_saved("beta", &state, 1);
    CHECK(state.spaces[0].tabs[0].font_px == 44 && !state.spaces[0].tabs[0].numbers);
    edit_session_free(&state);
    CHECK(session_recording == SESSION_RECORDING && session_next >= clock_now);
    double deadlines[] = { session_next, clock_now + 0.001 };
    CHECK(editor_timeout(clock_now, deadlines, G_N_ELEMENTS(deadlines)) <= 2);
    choose(4);
    choose(1); /* delete alpha */
    answer("d");
    session_menu();
    CHECK(edit_session_load("alpha", &state) == ENOENT);
    /* Both quit routes ask with an active session. Discard records a clean
     * exit so the next startup does not recover the discarded edits. */
    push(27, 0, NULL);
    key('q', KEYS_CTRL);
    CHECK(!quitting && qhead == qtail);
    push(K_UP, 0, NULL); /* File > Quit */
    push('\n', 0, NULL);
    push(27, 0, NULL);
    key('f', KEYS_ALT);
    CHECK(!quitting && qhead == qtail);
    push(K_UP, 0, NULL);
    push('\n', 0, NULL);
    answer("d");
    key('f', KEYS_ALT);
    CHECK(quitting && qhead == qtail);
    read_saved("beta", &state, 0);
    CHECK(state.ndocuments == 0 && state.spaces[0].ntabs == 0);
    edit_session_free(&state);
    quitting = 0;
    puts("PASS actual File/Sessions actions and Ctrl+Q, create/save-as/switch/save/delete and periodic view/font checkpoint");
}

static void test_recovery_protection(void)
{
    snprintf(session_name, sizeof session_name, "protected");
    CHECK(session_checkpoint(0, 1) == 0 && edit_session_selection("protected", NULL) == 0);
    fresh_session_ui();
    snprintf(session_name, sizeof session_name, "protected");
    push(27, 0, NULL);
    session_startup();
    CHECK(session_recording == SESSION_PROTECTED && ndocs == 0);
    editor_dispatch(EA_NEW, active, EDITOR_KEY);
    mc_apply(cur_tab(), &(struct mc_request){ .operation = MC_TYPE, .s = active, .text = "new work", .len = 8 });
    clock_now += 3;
    session_tick();
    struct edit_session_state state = {0};
    read_saved("protected", &state, 1);
    CHECK(state.ndocuments == 1 && state.documents[0].length == 9 && !memcmp(state.documents[0].text, "beta work", 9));
    edit_session_free(&state);
    answer("safe\n");
    session_invoke(SESSION_COPY, NULL);
    CHECK(session_recording != SESSION_PROTECTED && !strcmp(session_name, "safe") && text_is(cur_tab()->doc, "new work"));
    CHECK(ask_quit(0) == 1);
    fresh_session_ui();
    session_startup();
    CHECK(!strcmp(session_name, "safe") && text_is(cur_tab()->doc, "new work"));
    /* A malformed named target must not replace the running documents. */
    char malformed[PATH_MAX];
    snprintf(malformed, sizeof malformed, "%s/.local/state/locachy/edit/sessions/tampered.json", session_test_home);
    put_file(malformed, "{\"version\":99}");
    CHECK(chmod(malformed, 0600) == 0); /* private, as sessions are: listed, then refused at load */
    choose(1);
    choose(5); /* title, beta, default, protected, safe, tampered */
    answer("o");
    session_menu();
    CHECK(qhead == qtail && on_screen("Could not switch session 'tampered'") >= 0);
    CHECK(!strcmp(session_name, "safe") && text_is(cur_tab()->doc, "new work"));
    puts("PASS actual recovery decline protects old unsaved data; Save As escapes safely; malformed switch preserves running editor");
}

/* Discarding edits to a named file writes a clean session that still reopens
 * the file from disk without a recovery prompt or the discarded changes. */
static void test_discard_named_file(void)
{
    fresh_session_ui();
    snprintf(session_name, sizeof session_name, "discard-named");
    session_recording = SESSION_RECORDING;
    CHECK(edit_session_selection("discard-named", NULL) == 0);
    struct tab *t = open_text("discard-me.txt", "clean disk\n");
    mc_apply(t, &(struct mc_request){ .operation = MC_TYPE, .s = active, .text = "dropped ", .len = 8 });
    CHECK(doc_modified(t->doc));
    CHECK(session_checkpoint(0, 1) == 0); /* periodic dirty crash checkpoint */
    answer("d");
    key('q', KEYS_CTRL);
    CHECK(quitting);
    quitting = 0;
    struct edit_session_state state = {0};
    read_saved("discard-named", &state, 0);
    CHECK(state.ndocuments == 1 && state.documents[0].path && !state.documents[0].modified && !state.documents[0].text);
    edit_session_free(&state);
    /* Next startup restores cleanly with no recovery prompt and disk bytes only. */
    fresh_session_ui();
    session_startup();
    CHECK(session_recording != SESSION_PROTECTED && qhead == qtail && ndocs == 1 && !doc_modified(docs[0]) && text_is(docs[0], "clean disk\n"));
    CHECK(edit_session_remove("discard-named") == 0);
    puts("PASS Discard on named file drops unsaved edits and closes cleanly without triggering recovery");
}

/* One edit window per session. A second holder of the owner lock stands for
 * another edit window: a window started on its session records nothing and
 * says why; Switch, New, Save As and Delete refuse a session another window
 * owns and keep this window's session; once released it can be switched to. */
static void test_owned_elsewhere(void)
{
    int other = -1, pending = -1, fd = -1;
    CHECK(edit_session_lock("elsewhere", 1, &other) == 0 && edit_session_lock("pending", 1, &pending) == 0);
    struct edit_session_space welcome = { .current = -1 };
    struct edit_session_state theirs = { .spaces = &welcome, .nspaces = 1, .layout = "0" };
    CHECK(edit_session_save("elsewhere", &theirs, 0, 0) == 0 && edit_session_selection("elsewhere", NULL) == 0);
    fresh_session_ui();
    answer("o");
    session_startup();
    CHECK(session_recording == SESSION_OFF && qhead == qtail && ndocs == 0);
    CHECK(on_screen("Session 'elsewhere' is open in another edit window.") >= 0);
    CHECK(on_screen("This window does not record a session") >= 0);
    editor_dispatch(EA_NEW, active, EDITOR_KEY);
    mc_apply(cur_tab(), &(struct mc_request){ .operation = MC_TYPE, .s = active, .text = "second window", .len = 13 });
    clock_now += 3;
    session_tick();
    CHECK(session_recording != SESSION_RECORDING);
    struct edit_session_state state = {0};
    read_saved("elsewhere", &state, 1);
    CHECK(state.ndocuments == 0);
    edit_session_free(&state);
    /* Unrecorded unsaved work is never replaced by a switch. */
    choose(1);
    choose(2); /* title, beta, default, elsewhere, protected, safe, tampered */
    answer("o");
    session_menu();
    CHECK(session_recording == SESSION_OFF && qhead == qtail && on_screen("unsaved changes would be lost") >= 0);
    CHECK(ndocs == 1 && text_is(cur_tab()->doc, "second window"));
    /* Save Session As claims a free name and records from then on. */
    choose(3);
    answer("mine\n");
    session_menu();
    CHECK(session_recording == SESSION_RECORDING && !strcmp(session_name, "mine") && text_is(cur_tab()->doc, "second window"));
    /* A name another window owns is refused by Save As and New. */
    choose(3);
    answer("pending\n");
    answer("o");
    session_menu();
    CHECK(!strcmp(session_name, "mine") && qhead == qtail && on_screen("'pending' is open in another edit window.") >= 0);
    choose(0);
    answer("pending\n");
    answer("o");
    session_menu();
    CHECK(!strcmp(session_name, "mine") && qhead == qtail && on_screen("'pending' is open in another edit window.") >= 0);
    CHECK(ndocs == 1 && text_is(cur_tab()->doc, "second window"));
    CHECK(edit_session_load("pending", &state) == ENOENT);
    /* Switch and Delete refuse the session the other window records. */
    choose(1);
    choose(3); /* title, beta, default, elsewhere, mine, ... */
    answer("o");
    session_menu();
    CHECK(!strcmp(session_name, "mine") && qhead == qtail && on_screen("'elsewhere' is open in another edit window.") >= 0);
    CHECK(ndocs == 1 && text_is(cur_tab()->doc, "second window"));
    choose(4);
    choose(3);
    answer("o");
    session_menu();
    CHECK(qhead == qtail && on_screen("cannot be deleted") >= 0);
    read_saved("elsewhere", &state, 1);
    edit_session_free(&state);
    /* The other window closes: the switch claims it and releases "mine". */
    edit_session_lock(NULL, 0, &other);
    choose(1);
    choose(3);
    answer("r"); /* its checkpoint is unclean: Restore */
    session_menu();
    CHECK(session_recording == SESSION_RECORDING && qhead == qtail && !strcmp(session_name, "elsewhere") && ndocs == 0);
    CHECK(edit_session_lock("elsewhere", 1, &fd) == EBUSY && fd == -1);
    CHECK(edit_session_lock("mine", 1, &fd) == 0);
    edit_session_lock(NULL, 0, &fd);
    read_saved("mine", &state, 0);
    CHECK(state.ndocuments == 1 && state.documents[0].length == 13 && !memcmp(state.documents[0].text, "second window", 13));
    edit_session_free(&state);
    edit_session_lock(NULL, 0, &pending);
    puts("PASS one edit window per session: a window on a session another window owns records nothing and says why; "
         "Switch/New/Save As/Delete refuse an owned session and keep the current one; a released session can be switched to");
}

int main(int argc, char **argv)
{
    CHECK(argc == 2 && geteuid() == 0);
    setlocale(LC_CTYPE, "C.UTF-8");
    is_root = 1;
    CHECK(mkdir(argv[1], 0755) == 0 && chown(argv[1], EDIT_USER, EDIT_USER) == 0);
    char *real = realpath(argv[1], NULL);
    CHECK(real && strlen(real) < sizeof test_dir);
    snprintf(test_dir, sizeof test_dir, "%s", real);
    free(real);
    snprintf(session_test_home, sizeof session_test_home, "%s", test_dir);
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    test_live_restore();
    test_live_actions();
    test_recovery_protection();
    test_external_change();
    test_discard_named_file();
    test_owned_elsewhere();
    reset();
    close(ino);
    free(docs);
    docs = NULL;
    projects_free();
    puts("PASS all actual editor/session integration tests");
    return 0;
}
