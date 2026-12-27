/*
 * Drive archive (progs/archive.c) by its keys over archives in a scratch
 * directory, with the real archive-worker and the screen, keyboard, files'
 * chooser and home's opening as doubles: browsing the tree, preview, Ark's
 * extraction dialog and defaults, adding, removing, testing, finding, a new
 * encrypted zip and its password, and the file manager's batch actions.
 *   test-archive DIR   (DIR: a new directory; run as a user, not root)
 * Build with base/ui.c, base/text.c, base/sandbox.c, base/key-action.c and -DARCHIVE_WORKER_TEST_PATH='"WORKER"'
 * (test-interaction-regressions.sh, with the worker it builds).
 */
#define main archive_main
#include "../progs/archive.c"
#include "i18n-stub.h"
#undef main
#include <assert.h>
#include <dirent.h>

#define END     0
#define KEY(k, m) (-1000000 - ((m) << 16) - (k)) /* key k with modifiers m */

static const int *script;
static int step, mods;
static char dir[256], picked[PATH_MAX], opened_with[PATH_MAX], opened[PATH_MAX];
static struct pointer_event mouse;
uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
const char *keys_text(void) { return NULL; } /* absent: K_TEXT types nothing */
int clipboard_get(int primary, int *fd, size_t *size) { (void)primary; (void)fd; (void)size; return -1; }
int clipboard_set(int primary, const void *text, size_t size) { (void)primary; (void)text; (void)size; return -1; }
const char *clipboard_error(int status) { (void)status; return ""; }
void screen_cursor(int shape) { (void)shape; }
void key_close_kept(void) {}

void say(const char *fmt, ...) { (void)fmt; }
int screen_open(const char *font) { (void)font; return 1; }
int keys_open(void) { return 1; }
int screen_cols(void) { return 120; }
int screen_rows(void) { return 30; }
int screen_char_cells(uint32_t cp) { (void)cp; return 1; }
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
void screen_fill(int c, int r, int w, int h, uint32_t rgb) { (void)c; (void)r; (void)w; (void)h; (void)rgb; }
void screen_text(int c, int r, const char *s, uint32_t fg, uint32_t bg) { (void)c; (void)r; (void)s; (void)fg; (void)bg; }
void screen_flush(void) {}
const struct pointer_event *pointer_last(void) { return &mouse; }
int keys_modifiers(void) { return mods; }

int key_poll_timeout(int fd, int timeout)
{
    (void)fd;
    (void)timeout;
    mods = 0;
    int key = script[step];
    assert(key != END); /* the script ran out where a key was waited for */
    step++;
    if (key <= -1000000) {
        int raw = -1000000 - key;
        mods = (raw >> 16) & 0xF;
        return raw & 0xFFFF;
    }
    return key;
}

int key_get(void) { return key_poll_timeout(-1, -1); }

/* While the worker works: its output, never a key. */
int key_poll_many(struct pollfd *extra, size_t count, int timeout_ms)
{
    poll(extra, count, timeout_ms);
    return 0;
}

int files_pick(const char *from, const char *keep, const char *type, const char *what, char *out, size_t size)
{
    (void)from;
    (void)keep;
    (void)type;
    (void)what;
    if (!picked[0]) return 0;
    snprintf(out, size, "%s", picked);
    picked[0] = '\0';
    return 1;
}

int files_close_asked(void) { return 0; }

int open_type(const char *target, char *type, size_t size)
{
    const char *dot = strrchr(target, '.');
    snprintf(type, size, "%s", dot && strcmp(dot, ".txt") == 0 ? "text/plain" : "application/octet-stream");
    return 0;
}

int open_candidates(const char *type, char names[][OPEN_NAME], int max)
{
    if (strcmp(type, "text/plain") != 0 || max < 1) return 0;
    snprintf(names[0], OPEN_NAME, "program:viewer");
    return 1;
}

int open_in_home(const char *with, const char *target)
{
    snprintf(opened_with, sizeof opened_with, "%s", with ? with : "");
    snprintf(opened, sizeof opened, "%s", target);
    return 0;
}

static const char *at(const char *rel)
{
    static char paths[4][PATH_MAX];
    static int i;
    i = (i + 1) % 4;
    snprintf(paths[i], sizeof paths[i], "%s/%s", dir, rel);
    return paths[i];
}

static void sh(const char *cmd)
{
    char line[PATH_MAX * 2];
    snprintf(line, sizeof line, "cd '%s' && %s", dir, cmd);
    assert(system(line) == 0);
}

static int exists(const char *rel)
{
    struct stat st;
    return lstat(at(rel), &st) == 0;
}

static char *text_of(const char *path)
{
    static char buf[256];
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = '\0';
    return buf;
}

/* The keys, as the main loop takes them, until the script ends. */
static void run(const char *what, const int *keys)
{
    printf("== %s\n", what);
    script = keys;
    step = 0;
    quit = 0;
    while (script[step] != END && !quit) {
        ui_app_draw(&main_app);
        int key = key_get();
        int r = ui_app_step(&main_app, key, mods);
        if (r == UI_APP_QUIT) quit = 1;
    }
}

/* What is shown, for a failing check. */
static void dump(void)
{
    fprintf(stderr, "msg: %s\nrows: %d, stem: %s, format: %s\n", msg, nrows, arc.stem, arc.format);
    for (int i = 0; i < nrows; i++) fprintf(stderr, "  %s (%c)\n", nodes[rows[i]].name, nodes[rows[i]].type);
}

/* assert, with what is shown when it fails. */
#define check(c) do { if (!(c)) dump(); assert(c); } while (0)

static int row_named(const char *name)
{
    for (int i = 0; i < nrows; i++) {
        if (strcmp(nodes[rows[i]].name, name) == 0) return i;
    }
    return -1;
}

int main(int argc, char **argv)
{
    assert(argc == 2 && geteuid() != 0);
    snprintf(dir, sizeof dir, "%s", argv[1]);
    assert(mkdir(dir, 0755) == 0);
    struct passwd *pw = getpwuid(geteuid());
    user_uid = pw->pw_uid;
    snprintf(user_home, sizeof user_home, "%s", at("home"));
    sh("mkdir -p home src/docs/deep && echo alpha > src/docs/a.txt && echo beta > src/docs/deep/b.txt && "
       "echo top > src/top.txt && echo new > new.txt && cd src && bsdtar -czf ../multi.tar.gz docs top.txt");

    char escaped[] = "line\\nbad\\x01" "\\\\" "\\x4z\\x4";
    char shown[sizeof escaped];
    archive_decode(escaped, shown, sizeof shown, 1);
    check(!strcmp(shown, "line?bad?\\?4z?4"));
    archive_decode(escaped, shown, 3, 1);
    check(!strcmp(shown, "li"));
    archive_decode(escaped, escaped, sizeof escaped, 0);
    check(!strcmp(escaped, "line\nbad\x01\\x4zx4"));

    /* Opened: the top level, folders first; Right opens a folder. */
    check(load_archive(at("multi.tar.gz")) == 0);
    check(nrows == 2 && strcmp(nodes[rows[0]].name, "docs") == 0 && strcmp(arc.stem, "multi") == 0);
    check(arc.files == 3 && arc.dirs == 2 && !arc.readonly && strstr(arc.filters, "gzip"));
    run("open docs, preview a.txt", (const int[]){ K_RIGHT, END });
    check(nrows == 4 && strcmp(nodes[rows[1]].name, "deep") == 0 && strcmp(nodes[rows[2]].name, "a.txt") == 0);
    run("preview", (const int[]){ K_DOWN, K_DOWN, '\n', END });
    check(strcmp(opened_with, "program:viewer") == 0 && strstr(opened, "/home/.cache/locachy/archive/"));
    check(strcmp(text_of(opened), "alpha\n") == 0);
    run("open with: home asks", (const int[]){ KEY('O', KEYS_SHIFT), END });
    check(strcmp(opened_with, "ask") == 0);
    opened[0] = opened_with[0] = '\0';
    run("context menu invokes the same Open With command",
        (const int[]){ KEY(K_F1 + 9, KEYS_SHIFT), K_DOWN, K_DOWN, '\n', END });
    check(strcmp(opened_with, "ask") == 0 && strcmp(text_of(opened), "alpha\n") == 0);

    /* Ctrl+E: Ark's defaults, a subfolder named as the archive (two things
     * at its top); Down to the buttons, Enter: Extract. */
    run("extract all", (const int[]){ KEY('e' & 0x1F, KEYS_CTRL | KEYS_SHIFT), K_DOWN, K_DOWN, K_DOWN, K_DOWN, K_DOWN,
                                      '\n', END });
    check(exists("multi/docs/deep/b.txt") && exists("multi/top.txt"));
    /* Only what is marked, into a subfolder typed for it. */
    main_app.list_sel = row_named("deep");
    run("extract marked", (const int[]){ ' ', KEY('e' & 0x1F, KEYS_CTRL), K_DOWN, '\n', KEY('a' & 0x1F, KEYS_CTRL), 'o', 'n',
                                         'l', 'y', '\n', K_DOWN, K_DOWN, K_DOWN, K_DOWN, '\n', END }); /* Ctrl+A: typed over */
    check(exists("only/docs/deep/b.txt") && !exists("only/top.txt") && !exists("only/docs/a.txt"));
    for (int i = 0; i < nnodes; i++) nodes[i].marked = 0;

    /* Remove from the archive, add into the selected folder. */
    main_app.list_sel = row_named("top.txt");
    run("remove", (const int[]){ K_DEL, 'y', END });
    check(row_named("top.txt") < 0 && find_node("docs/a.txt") > 0);
    snprintf(picked, sizeof picked, "%s", at("new.txt"));
    main_app.list_sel = row_named("deep");
    run("add a file", (const int[]){ KEY('a', KEYS_ALT), '\n', END });
    check(find_node("docs/deep/new.txt") > 0);
    run("test", (const int[]){ KEY('t', KEYS_ALT), END });
    check(strstr(msg, "passed the integrity test"));

    /* Find: what has it in its name, with its folders. */
    run("find", (const int[]){ '/', 'b', '.', 't', '\n', END });
    check(nrows == 3 && row_named("b.txt") == 2);
    run("find again: F3 to the next found, Shift+F3 none before it; q takes the find text away",
        (const int[]){ '/', KEY('a' & 0x1F, KEYS_CTRL), 'b', '.', 't', '\n', K_BOL, K_F1 + 2, END }); /* typed over */
    check(nrows == 3 && main_app.list_sel == row_named("b.txt"));
    run("Shift+F3: none before it", (const int[]){ KEY(K_F1 + 2, KEYS_SHIFT), END });
    check(main_app.list_sel == row_named("b.txt"));
    run("q: the find text away", (const int[]){ 'q', END });
    check(!quit && !filter[0] && row_named("b.txt") < 0);
    run("find gone", (const int[]){ '/', 'b', '.', 't', '\n', 27, END });
    check(!quit && nrows == 3 && row_named("b.txt") < 0); /* docs open, deep shut, as they were */

    /* Nothing quits but Ctrl+Q (Alt+F4, the window's close): Esc and q at
     * the top, Alt+q, home's key; F1 shows the keys; Ctrl+P is no preview.
     * A question waits through home's key and Alt+y; Enter is no; Ctrl+Q
     * there is no and quits. */
    opened[0] = '\0';
    run("no quit but Ctrl+Q", (const int[]){ 27, 'q', KEY('q', KEYS_ALT), K_ACT_HOME, K_F1, 27, KEY('p' & 0x1F, KEYS_CTRL),
                                             END });
    check(!quit && !opened[0]);
    main_app.list_sel = row_named("docs");
    run("a question waits; Enter is no", (const int[]){ K_DEL, K_ACT_HOME, KEY('y', KEYS_ALT), '\n', END });
    check(!quit && find_node("docs") > 0);
    run("Ctrl+Q in a question: no, and quit", (const int[]){ K_DEL, KEY('q' & 0x1F, KEYS_CTRL), END });
    check(quit && find_node("docs") > 0);
    run("Ctrl+Q quits", (const int[]){ KEY('q' & 0x1F, KEYS_CTRL), END });
    check(quit);
    run("the window's close quits", (const int[]){ K_CLOSE, END });
    check(quit);
    quit = 0;
    /* Tab / Shift+Tab navigate form fields through ui_form_run (tab_nav = 1). */
    struct extraction tx;
    extraction_defaults(&tx, 0);
    script = (const int[]){ '\t', KEY('\t', KEYS_SHIFT), '\t', '\t', '\t', '\t', '\t', '\n', END };
    step = 0;
    int extract_ok = archive_dialog(&(struct dialog_ctx){ .x = &tx }, "Extract") == 1; /* once: check() evaluates twice */
    check(extract_ok && !quit);

    /* Ctrl+N: a zip (Right nine times from tar.gz) with a password, made
     * of top.txt; the password kept for the session, then asked again. */
    snprintf(picked, sizeof picked, "%s", at("src/top.txt"));
    run("new zip", (const int[]){ KEY('n' & 0x1F, KEYS_CTRL), '\n', 's', 'e', 'c', '\n',
                                  K_DOWN, K_RIGHT, K_RIGHT, K_RIGHT, K_RIGHT, K_RIGHT, K_RIGHT, K_RIGHT, K_RIGHT, K_RIGHT,
                                  K_DOWN, K_DOWN, '\n', 'p', 'w', '1', '\n', 'p', 'w', '1', '\n',
                                  K_DOWN, K_DOWN, K_DOWN, '\n', '\n', END });
    check(strstr(arc.path, "/Archivesec.zip") && arc.encrypted && arc.have_password);
    run("preview with the kept password", (const int[]){ '\n', END });
    check(strcmp(text_of(opened), "top\n") == 0);
    arc.have_password = 0;
    run("preview asks", (const int[]){ '\n', 'x', '\n', 'p', 'w', '1', '\n', END });
    check(strcmp(text_of(opened), "top\n") == 0 && arc.have_password);

    /* The file manager's: Extract here (a subfolder as Ark decides), and
     * Compress to "NAME" (made, then added to). */
    char *files[] = { (char *)at("multi.tar.gz") };
    /* Only docs at its top now (top.txt removed): it comes out as it is. */
    check(batch_extract(files, 1, 0, 1, NULL) == 0);
    check(exists("docs/deep/new.txt") && !exists("multi (1)"));
    char *srcs[] = { (char *)at("src/docs"), (char *)at("src/top.txt") };
    check(batch_add(srcs, 2, at("src/both.tar.zst"), 0, NULL) == 0);
    char *more[] = { (char *)at("new.txt") };
    check(batch_add(more, 1, at("src/both.tar.zst"), 0, NULL) == 0);
    check(load_archive(at("src/both.tar.zst")) == 0 && find_node("docs/deep/b.txt") > 0 && find_node("new.txt") > 0);
    check(batch_add(srcs, 2, NULL, 0, "zip") == 0 && exists("src/Archive.zip"));
    check(batch_add(srcs, 2, NULL, 0, "zip") == 0 && exists("src/Archive (1).zip"));

    /* Security regressions: deep nesting hits the iterative depth cap without
     * crashing; ".." components are rejected by archive-worker; '@' entry names
     * cannot trigger 7-Zip listfile interpretation. */
    {
        char deep[PATH_MAX];
        size_t pos = 0;
        for (int i = 0; i < MAX_TREE_DEPTH + 10 && pos + 3 < sizeof deep; i++) {
            deep[pos++] = 'a';
            deep[pos++] = '/';
        }
        deep[pos++] = 'x';
        deep[pos] = '\0';
        check(node_at(deep) < 0);
        struct job listing = { .load_entries = 1 };
        struct worker_output output = { .job = &listing };
        char record[PATH_MAX + 64];
        snprintf(record, sizeof record, "E\t%s\tf\t1\t0\t644\t\t\t\t0", deep);
        take_message(record, strlen(record), &output);
        check(listing.bad_listing);
        struct job escaped_listing = { .load_entries = 1 };
        output.job = &escaped_listing;
        char escaped_key[ARCHIVE_LINE], large_record[ARCHIVE_LINE + 64];
        size_t at_ = 0;
        for (int i = 0; i < 10; i++) {
            memset(escaped_key + at_, '\\', 480);
            at_ += 480;
            escaped_key[at_++] = '/';
        }
        snprintf(escaped_key + at_, sizeof escaped_key - at_, "file");
        check(strlen(escaped_key) > PATH_MAX);
        snprintf(large_record, sizeof large_record, "E\t%s\tf\t0\t0\t644\t\t\t\t0", escaped_key);
        take_message(large_record, strlen(large_record), &output);
        check(!escaped_listing.bad_listing && find_node(escaped_key) > 0);
        char when[32];
        format_time((time_t)LLONG_MAX, when, sizeof when);
        check(!strcmp(when, "—"));
        long long bytes;
        check(!decimal("9223372036854775808", &bytes) && decimal("9223372036854775807", &bytes));
        puts("PASS archive tree: deeply nested path rejected iteratively without stack overflow");

        sh("python3 -c 'import io, tarfile\n"
           "with tarfile.open(\"dotdot.tar\", \"w\") as t:\n"
           "    ti = tarfile.TarInfo(\"../escape.txt\"); ti.size = 1; t.addfile(ti, io.BytesIO(b\"x\"))\n"
           "    ti = tarfile.TarInfo(\"sub/../escape2.txt\"); ti.size = 1; t.addfile(ti, io.BytesIO(b\"y\"))\n"
           "    ti = tarfile.TarInfo(\"safe.txt\"); ti.size = 2; t.addfile(ti, io.BytesIO(b\"ok\"))\n"
           "'");
        check(load_archive(at("dotdot.tar")) < 0);
        check(!arc.path[0] && !nrows && msg[0]);
        char *dotdot_files[] = { (char *)at("dotdot.tar"), (char *)at("multi.tar.gz") };
        script = (const int[]){'x', END};
        step = 0;
        int partial = batch_extract(dotdot_files, 2, 0, 1, at("dotdot-out"));
        check(partial == ARCHIVE_BATCH_PARTIAL && script[step] == END);
        check(!exists("escape.txt") && !exists("escape2.txt") && exists("dotdot-out/safe.txt") && exists("dotdot-out/docs/a.txt"));
        puts("PASS archive-worker: '..' entry paths rejected on list and extract");

        /* '@listfile' archive entry rejected when handed to archive-worker delete on 7z/encrypted path or safely handled. */
        sh("python3 -c 'import io, tarfile\n"
           "with tarfile.open(\"atfile.tar\", \"w\") as t:\n"
           "    ti = tarfile.TarInfo(\"@list.txt\"); ti.size = 2; t.addfile(ti, io.BytesIO(b\"hi\"))\n"
           "'");
        check(load_archive(at("atfile.tar")) == 0 && find_node("@list.txt") > 0);
        puts("PASS archive: '@listfile' entry name handled safely");
    }

    remove_previews();
    DIR *d = opendir(at("home/.cache/locachy/archive"));
    int left = 0;
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) left += e->d_name[0] != '.';
    if (d) closedir(d);
    check(left == 0);
    puts("ALL PASSED");
    return 0;
}
