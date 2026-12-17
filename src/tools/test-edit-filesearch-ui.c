/* Reuse the framebuffer editor harness without changing its owned source. */
#ifndef EDIT_FILESEARCH_HARNESS
#error Build with test-edit-filesearch-ui.sh
#endif
/* The harness first: it renames its stand-ins before base.h is read. */
#include "i18n-stub.h"
#include EDIT_FILESEARCH_HARNESS
#include "../progs/edit-filesearch-ui.inc"

static void filesearch_test_wait(void)
{
    double deadline = ms() + 10000;
    while (filesearch_active() && ms() < deadline) {
        struct pollfd p = {edit_filesearch_fd(filesearch_ui.search), POLLIN, 0};
        (void)poll(&p, 1, 10); filesearch_tick();
    }
    CHECK(!filesearch_active()); CHECK(!*edit_filesearch_error(filesearch_ui.search));
}
/* Supply Escape only after the running picker repaints its final count. */
static int leave_finished_results(void)
{
    static double deadline;
    if (!deadline) deadline = ms() + 10000;
    CHECK(ms() < deadline);
    return !filesearch_active() && on_screen("Searching...") < 0 && on_screen("0 matches") >= 0 ? 27 : 0;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2); setlocale(LC_CTYPE, "C.UTF-8"); is_root = geteuid() == 0;
    CHECK(mkdir(argv[1], 0755) == 0);
    char *real = realpath(argv[1], NULL); snprintf(test_dir, sizeof test_dir, "%s", real); free(real);
    if (is_root) CHECK(chown(test_dir, EDIT_USER, EDIT_USER) == 0);
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    reset();
    struct tab *t = open_text("filesearch-open.txt", "needle one\nneedle two\n");
    filesearch_init();
    /* Kate's readSessionConfig defaults: In Open Files, an empty folder,
     * Recursive on, hidden files, symbolic links and Match case off. */
    CHECK(filesearch_ui.scope == 2 && filesearch_ui.root && !*filesearch_ui.root && filesearch_ui.recursive &&
          !filesearch_ui.hidden && !filesearch_ui.follow_links && !filesearch_ui.match_case);
    free(filesearch_ui.pattern); filesearch_ui.pattern = strdup("needle");
    filesearch_ui.scope = 2;
    CHECK(filesearch_start_ui()); filesearch_test_wait();
    CHECK(edit_filesearch_count(filesearch_ui.search) == 2);
    struct edit_filematch *match = edit_filesearch_match(filesearch_ui.search, 0);
    CHECK(match->from_buffer); filesearch_open_match(match); CHECK(cur_tab()->cursor == 6 && cur_tab()->anchor == 0);
    /* Replace first checked occurrence only; prompt then explicit confirmation. */
    edit_filesearch_match(filesearch_ui.search, 1)->checked = 0;
    push('w', 0, NULL); push('o', 0, NULL); push('r', 0, NULL); push('d', 0, NULL); push('\n', 0, NULL); push('r', 0, NULL);
    filesearch_replace_checked(); CHECK(qhead == qtail);
    CHECK(doc_len(t->doc) == strlen("word one\nneedle two\n") && !memcmp(buffer_text(&t->doc->buf), "word one\nneedle two\n", doc_len(t->doc))); CHECK(doc_modified(t->doc));
    CHECK(!strcmp(file_bytes(at_dir("filesearch-open.txt")), "needle one\nneedle two\n"));
    size_t cursor, anchor; CHECK(doc_undo(t->doc, &cursor, &anchor));
    CHECK(doc_len(t->doc) == strlen("needle one\nneedle two\n") && !memcmp(buffer_text(&t->doc->buf), "needle one\nneedle two\n", doc_len(t->doc)));
    /* Folder and current-project scopes must search unsaved text, not the old
     * bytes still on disk. Their results must remain buffer replacements. */
    doc_safe_point(t->doc); CHECK(doc_insert(t->doc, 0, "unsaved-project-only ", 21) == 0); doc_safe_point(t->doc);
    free(filesearch_ui.pattern); filesearch_ui.pattern = strdup("unsaved-project-only");
    filesearch_ui.scope = 0; free(filesearch_ui.root); filesearch_ui.root = strdup(test_dir);
    CHECK(filesearch_start_ui()); filesearch_test_wait();
    CHECK(edit_filesearch_count(filesearch_ui.search) == 1 && edit_filesearch_match(filesearch_ui.search, 0)->from_buffer);
    CHECK(!strstr(file_bytes(at_dir("filesearch-open.txt")), "unsaved-project-only"));
    CHECK(project && !strcmp(project->root, test_dir)); filesearch_ui.scope = 1;
    CHECK(filesearch_start_ui()); filesearch_test_wait();
    CHECK(edit_filesearch_count(filesearch_ui.search) == 1 && edit_filesearch_match(filesearch_ui.search, 0)->from_buffer);
    free(filesearch_ui.pattern); filesearch_ui.pattern = strdup("needle");
    /* Disk scope only the generated fixture; not any home/project root. */
    put_file(at_dir("filesearch-disk.txt"), "needle disk\r\n");
    filesearch_ui.scope = 0; free(filesearch_ui.root); filesearch_ui.root = strdup(test_dir);
    free(filesearch_ui.include); filesearch_ui.include = strdup("filesearch-disk.txt");
    CHECK(filesearch_start_ui()); filesearch_test_wait(); CHECK(edit_filesearch_count(filesearch_ui.search) == 1);
    push('\n', 0, NULL); push('r', 0, NULL); filesearch_replace_checked(); CHECK(qhead == qtail);
    CHECK(!strcmp(file_bytes(at_dir("filesearch-disk.txt")), "word disk\r\n"));
    /* Cancel configuration/results menus: real paths execute without mutation. */
    push(27, 0, NULL); filesearch_menu(); CHECK(qhead == qtail);
    push(27, 0, NULL); filesearch_results_ui(); CHECK(qhead == qtail);
    /* The results list: q cancels (the list rule, never a quit); Ctrl+Q and the
     * window's close cancel it and leave the quit question to the main loop. */
    push('q', 0, NULL); filesearch_results_ui(); CHECK(qhead == qtail && !quit_requested);
    push('q' & 0x1F, KEYS_CTRL, NULL); filesearch_results_ui(); CHECK(qhead == qtail && quit_requested);
    quit_requested = 0;
    push(K_CLOSE, 0, NULL); filesearch_results_ui(); CHECK(qhead == qtail && quit_requested);
    quit_requested = 0;
    puts("PASS Find in Files results list: q cancels without quitting, Ctrl+Q and the window's close cancel and ask to quit");
    /* Kate's folder (SearchPlugin.cpp). openSearchView: an empty folder
     * becomes the active document's folder, a chosen one is kept, the place
     * stays. */
    struct edit_filesearch *kept = filesearch_ui.search;
    CHECK(mkdir(at_dir("sub"), 0755) == 0);
    open_text("sub/doc.txt", "sub\n");
    char sub[PATH_MAX]; snprintf(sub, sizeof sub, "%s", at_dir("sub"));
    filesearch_ui.scope = 2; free(filesearch_ui.root); filesearch_ui.root = strdup("");
    push(27, 0, NULL); filesearch_menu(); CHECK(qhead == qtail);
    CHECK(!strcmp(filesearch_ui.root, sub) && filesearch_ui.scope == 2);
    free(filesearch_ui.root); filesearch_ui.root = strdup(test_dir);
    push(27, 0, NULL); filesearch_menu(); CHECK(qhead == qtail && !strcmp(filesearch_ui.root, test_dir));
    /* searchPlaceChanged: choosing In Folder sets the active document's folder
     * (setCurrentFolder), also over a chosen one. */
    push(K_DOWN, 0, NULL); push('\n', 0, NULL); push(27, 0, NULL); filesearch_menu();
    CHECK(qhead == qtail && filesearch_ui.scope == 0 && !strcmp(filesearch_ui.root, sub));
    /* An Untitled document has no folder: opening keeps an empty folder empty,
     * choosing In Folder empties it. */
    key('n', KEYS_CTRL); CHECK(cur_tab() && !cur_tab()->doc->path[0]);
    filesearch_ui.scope = 2;
    push(K_DOWN, 0, NULL); push('\n', 0, NULL); push(27, 0, NULL); filesearch_menu();
    CHECK(qhead == qtail && filesearch_ui.scope == 0 && !*filesearch_ui.root);
    push(27, 0, NULL); filesearch_menu(); CHECK(qhead == qtail && !*filesearch_ui.root);
    /* Single form: editing fields and activating Start search starts the search
     * directly from one form screen (no prompt chain). */
    filesearch_ui.scope = 2;
    char *saved_include = filesearch_ui.include;
    free(filesearch_ui.pattern); filesearch_ui.pattern = strdup("");
    filesearch_ui.include = strdup("*");
    push('\n', 0, NULL); /* edit Find */
    push('s', 0, NULL); push('u', 0, NULL); push('b', 0, NULL); push('\n', 0, NULL);
    for (int step = 0; step < 10; step++) push(K_DOWN, 0, NULL); /* -> Start search */
    push('\n', 0, NULL);
    filesearch_menu();
    CHECK(qhead == qtail && !strcmp(filesearch_ui.pattern, "sub") && filesearch_ui.scope == 2);
    filesearch_test_wait();
    CHECK(edit_filesearch_count(filesearch_ui.search) >= 1);
    kept = filesearch_ui.search;
    free(filesearch_ui.pattern); filesearch_ui.pattern = strdup("needle");
    free(filesearch_ui.include); filesearch_ui.include = saved_include;
    filesearch_ui.scope = 0;
    /* startSearch: a folder that is not there is not searched (Kate's error). */
    free(filesearch_ui.root); filesearch_ui.root = strdup(at_dir("missing"));
    push('\n', 0, NULL); CHECK(!filesearch_start_ui() && qhead == qtail && filesearch_ui.search == kept);
    CHECK(on_screen("Search was not started as directory") >= 0);
    /* An empty folder: Kate's startSearch takes QDir(""), the program's
     * current folder, and searches it. */
    char old_cwd[PATH_MAX], *old_pattern = filesearch_ui.pattern, *old_include = filesearch_ui.include;
    CHECK(getcwd(old_cwd, sizeof old_cwd) && chdir(sub) == 0);
    filesearch_ui.pattern = strdup("sub"); filesearch_ui.include = strdup("*");
    free(filesearch_ui.root); filesearch_ui.root = strdup("");
    CHECK(filesearch_start_ui()); filesearch_test_wait();
    CHECK(edit_filesearch_count(filesearch_ui.search) >= 1 &&
          strstr(edit_filesearch_match(filesearch_ui.search, 0)->path, "/sub/doc.txt"));
    CHECK(chdir(old_cwd) == 0);
    free(filesearch_ui.pattern); free(filesearch_ui.include);
    filesearch_ui.pattern = old_pattern; filesearch_ui.include = old_include;
    free(filesearch_ui.root); filesearch_ui.root = strdup(test_dir);
    puts("PASS Find in Files place and folder (Kate): In Open Files and an empty folder by default; opening fills an "
         "empty folder with the active document's folder and keeps a chosen one; choosing In Folder sets it (none for "
         "Untitled); a missing folder is not searched (Kate's error); an empty folder searches the current folder");
    /* Results view drains the real socket while waiting, then repaints without
     * blocking on the entire search or leaking keys into the open document. */
    CHECK(filesearch_start_ui());
    poll_test_key = leave_finished_results;
    filesearch_results_ui();
    poll_test_key = NULL;
    CHECK(qhead == qtail && on_screen("Searching...") < 0 && on_screen("0 matches") >= 0);
    CHECK(!filesearch_active() && edit_filesearch_count(filesearch_ui.search) == 0);
    /* Kate's startSearch: In Open Files without a document starts nothing. */
    kept = filesearch_ui.search; reset(); filesearch_ui.scope = 2;
    CHECK(!filesearch_start_ui() && qhead == qtail && filesearch_ui.search == kept);
    puts("PASS Find in Files without a document: In Open Files starts nothing (Kate's startSearch)");
    filesearch_done(); CHECK(!filesearch_active());
    puts("PASS Find in Files actual UI adapter: start/tick/open/checked buffer undo, disk CRLF, menus and cleanup");
    return 0;
}
