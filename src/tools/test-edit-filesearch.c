/* Generated fixtures only: never enumerate a real home directory. Including
 * the backend also tests its private framed parser with arbitrary fragments. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "base.h"
#include "i18n-stub.h"
#include "../progs/edit-filesearch.c"
#include <assert.h>
#include <sys/wait.h>
#include <time.h>

static char root[256];
static int failures;
static _Thread_local pid_t worker_with_slow_exit;
pid_t __real_waitpid(pid_t pid, int *status, int options);
pid_t __wrap_waitpid(pid_t pid, int *status, int options)
{
    if (pid > 0 && pid == worker_with_slow_exit) {
        /* Model a killed worker still in kernel I/O. Its exit becomes
         * visible only to the background waiter, not on the UI thread. */
        if (options & WNOHANG) return 0;
        struct timespec delay = {0, 300000000};
        nanosleep(&delay, NULL);
    }
    return __real_waitpid(pid, status, options);
}
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static double now(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void name(char *out, size_t n, const char *rel) { snprintf(out, n, "%s/%s", root, rel); }
static void directory(const char *rel, mode_t mode)
{
    char p[1024]; name(p, sizeof p, rel); assert(mkdir(p, mode) == 0); assert(chown(p, EDIT_USER, EDIT_USER) == 0);
}
static void file_bytes(const char *rel, const char *text, size_t len, mode_t mode)
{
    char p[1024]; name(p, sizeof p, rel);
    int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, mode); assert(fd >= 0);
    assert(write(fd, text, len) == (ssize_t)len); assert(fchmod(fd, mode) == 0); close(fd);
    assert(chown(p, EDIT_USER, EDIT_USER) == 0);
}
static void file_text(const char *rel, const char *text) { file_bytes(rel, text, strlen(text), 0644); }
static struct edit_filesearch_options options(const char *pattern)
{
    return (struct edit_filesearch_options){.root = root, .pattern = pattern, .mode = SEARCH_PLAIN,
        .match_case = 1, .recursive = 1, .include = "*.txt"};
}
static struct edit_filesearch *start(struct edit_filesearch_options o)
{
    char error[256]; struct edit_filesearch *s = edit_filesearch_start(&o, error, sizeof error);
    if (!s) { fprintf(stderr, "start failed: %s\n", error); failures++; }
    return s;
}
/* WNOWAIT observes exit without taking the reaper's wait status. */
static int eventually_reaped(pid_t pid)
{
    struct timespec delay = {0, 1000000};
    double end = now() + 2;
    do {
        siginfo_t info = {0};
        if (waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT | WNOHANG) < 0 && errno == ECHILD) return 1;
        nanosleep(&delay, NULL);
    } while (now() < end);
    return 0;
}
static void finish(struct edit_filesearch *s)
{
    assert(s); double deadline = now() + 15;
    pid_t pid = ((struct edit_filesearch_state *)s)->child.pid;
    while (!s->done && now() < deadline) {
        double before = now(); (void)edit_filesearch_read(s);
        CHECK(now() - before < 0.2);
        struct pollfd p = {s->fd, POLLIN, 0}; (void)poll(&p, 1, 5);
    }
    CHECK(s->done && s->fd == -1);
    /* Retaining results does not retain an owned child. */
    if (pid > 0) CHECK(eventually_reaped(pid));
}
static size_t hits(struct edit_filesearch *s, const char *rel)
{
    size_t n = 0; char p[1024]; name(p, sizeof p, rel);
    for (size_t i = 0; i < s->count; i++) if (!strcmp(s->matches[i].path, p)) n++;
    return n;
}
static void fixtures(void)
{
    snprintf(root, sizeof root, "/tmp/edit-filesearch-fixture-XXXXXX"); assert(mkdtemp(root));
    assert(chmod(root, 0755) == 0); assert(chown(root, EDIT_USER, EDIT_USER) == 0);
    directory("sub", 0755); directory("omit", 0755); directory(".secret", 0755);
    file_text("a.txt", "needle one\nneedle two\nneedles\n");
    file_text("b.c", "needle code\n"); file_text("sub/c.txt", "needle sub\n");
    file_text("omit/o.txt", "needle excluded\n"); file_text(".dot.txt", "needle hidden\n");
    file_text(".secret/s.txt", "needle secret\n");
    file_bytes("nul.txt", "needle\0payload", 14, 0644);
    file_bytes("control.txt", "needle\001payload", 14, 0644);
    const char utf16[] = "\xff\xfe" "n\0e\0e\0d\0l\0e\0\r\0\n\0";
    file_bytes("utf16.txt", utf16, sizeof utf16 - 1, 0644);
    file_bytes("locked.txt", "needle forbidden\n", 17, 0000);
    char p[1024]; name(p, sizeof p, "root-only.txt");
    int fd = open(p, O_CREAT | O_WRONLY, 0600); assert(fd >= 0); assert(write(fd, "needle root\n", 12) == 12); close(fd);
    assert(chown(p, 0, 0) == 0);
    name(p, sizeof p, "sub/loop"); assert(symlink("..", p) == 0);
    name(p, sizeof p, "alias.txt"); assert(symlink("a.txt", p) == 0);
    name(p, sizeof p, "pipe.txt"); assert(mkfifo(p, 0600) == 0);
    /* A valid near-NAME_MAX name must not be truncated. */
    char longname[256]; memset(longname, 'x', 245); memcpy(longname + 245, ".txt", 5);
    file_text(longname, "needle long\n");
}
static void test_tree(void)
{
    struct edit_filesearch_options o = options("needle"); o.exclude = "omit/";
    struct edit_filesearch *s = start(o); finish(s);
    CHECK(!*s->error); CHECK(hits(s, "a.txt") == 3); CHECK(hits(s, "sub/c.txt") == 1);
    CHECK(!hits(s, "root-only.txt"));
    CHECK(!hits(s, "b.c") && !hits(s, "omit/o.txt") && !hits(s, ".dot.txt") && !hits(s, "alias.txt"));
    CHECK(!hits(s, "nul.txt") && !hits(s, "control.txt") && !hits(s, "locked.txt"));
    CHECK(hits(s, "utf16.txt") == 1); CHECK(s->stats.binary == 2); CHECK(s->stats.errors >= 1);
    CHECK(strstr(s->warning, "Permission denied") != NULL);
    char a[1024]; name(a, sizeof a, "a.txt");
    for (size_t i = 0; i < s->count; i++) if (!strcmp(s->matches[i].path, a)) {
        struct edit_filematch *m = &s->matches[i];
        CHECK(m->checked && !m->from_buffer && m->column == 1);
        CHECK(m->line >= 1 && m->line <= 3); CHECK(m->start == (m->line - 1) * 11); CHECK(m->end - m->start == 6);
        CHECK(strstr(m->preview, "needle") != NULL);
    }
    edit_filesearch_free(s);
    o.recursive = 0; s = start(o); finish(s); CHECK(!hits(s, "sub/c.txt")); edit_filesearch_free(s);
    o.recursive = o.hidden = o.follow_links = 1; o.exclude = "omit/*;root-only.txt";
    s = start(o); finish(s); CHECK(!*s->error); CHECK(hits(s, ".dot.txt") == 1 && hits(s, ".secret/s.txt") == 1);
    CHECK(hits(s, "alias.txt") == 3); CHECK(s->count < 30); edit_filesearch_free(s);
    o.include = "sub/*.txt"; o.hidden = o.follow_links = 0; o.exclude = "";
    s = start(o); finish(s); CHECK(s->count == 1 && hits(s, "sub/c.txt") == 1); edit_filesearch_free(s);
    o = options("needle"); o.mode = SEARCH_WORDS; o.include = "a.txt";
    s = start(o); finish(s); CHECK(s->count == 2); edit_filesearch_free(s);
    o.pattern = "NEEDLE"; o.match_case = 0; s = start(o); finish(s); CHECK(s->count == 2); edit_filesearch_free(s);
    puts("PASS tree filters, hidden, recursion, symlinks/loops, binary/UTF-16, permission boundaries, positions");
}
static void test_replacement(void)
{
    file_text("replace.txt", "foo12 foo34\r\nfoo56\r\n");
    struct edit_filesearch_options o = options("foo([0-9]+)"); o.mode = SEARCH_REGEX; o.include = "replace.txt";
    struct edit_filesearch *s = start(o); finish(s); CHECK(s->count == 3 && !*s->error);
    char path[1024], error[256]; name(path, sizeof path, "replace.txt");
    struct edit_filesearch_plan p;
    s->matches[1].checked = 0;
    CHECK(edit_filesearch_prepare(s, path, "bar\\1-\\#", NULL, 0, &p, error, sizeof error) == 0);
    CHECK(p.replacements == 2 && !strcmp(p.text, "bar12-1 foo34\nbar56-2\n"));
    CHECK(p.format.eol == EOL_CRLF); CHECK(edit_filesearch_prepare(NULL, NULL, NULL, NULL, 0, &p, NULL, 0) == 0);
    /* Preparing has not saved anything. Explicit file_save preserves CRLF. */
    char *text = NULL; size_t len; struct file_format f; uint8_t d[20];
    CHECK(user_snapshot(path, 0, &text, &len, &f, d) == 0); CHECK(!strcmp(text, "foo12 foo34\nfoo56\n")); free(text);
    char restricted[1024]; name(restricted, sizeof restricted, "root-only.txt");
    text = NULL;
    CHECK(user_snapshot(restricted, 0, &text, &len, &f, d) == EACCES && !text);
    free(text);
    struct stat st; char final[4096];
    CHECK(file_save(path, p.text, p.length, &p.format, 0, &st, final, sizeof final, d) == 0);
    CHECK(edit_filesearch_prepare(NULL, NULL, NULL, NULL, 0, &p, NULL, 0) == ESTALE);
    edit_filesearch_plan_free(&p);
    CHECK(edit_filesearch_prepare(s, path, "x", NULL, 0, &p, error, sizeof error) == ESTALE);
    CHECK(strstr(error, "changed") != NULL); edit_filesearch_free(s);
    /* Staleness includes EOL-only changes even with identical normalized text. */
    file_text("replace.txt", "foo12\r\n"); s = start(o); finish(s); file_text("replace.txt", "foo12\n");
    CHECK(edit_filesearch_prepare(s, path, "x", NULL, 0, &p, error, sizeof error) == ESTALE); edit_filesearch_free(s);
    puts("PASS checked regex capture/counter replacement plans, no implicit writes, encoding/EOL, stale disk refusal");
}
static void test_sources(void)
{
    char path[1024]; name(path, sizeof path, "a.txt");
    const char *text = "\xe4\xb8\xad needle\nneedle!\n";
    struct edit_search_source source[] = {{path, text, strlen(text)}};
    struct edit_filesearch_options o = options("needle"); o.sources = source; o.nsources = 1;
    struct edit_filesearch *s = start(o); finish(s); CHECK(s->count == 2);
    CHECK(s->matches[0].from_buffer && s->matches[0].column == 3 && s->matches[0].start == 4);
    struct edit_filesearch_plan p; char error[256];
    CHECK(edit_filesearch_prepare(s, path, "word", text, strlen(text), &p, error, sizeof error) == 0);
    CHECK(!strcmp(p.text, "\xe4\xb8\xad word\nword!\n"));
    CHECK(edit_filesearch_prepare(NULL, NULL, NULL, text, strlen(text), &p, NULL, 0) == 0);
    CHECK(edit_filesearch_prepare(NULL, NULL, NULL, "changed", 7, &p, NULL, 0) == ESTALE);
    CHECK(edit_filesearch_prepare(NULL, NULL, NULL, NULL, 0, &p, NULL, 0) == EINVAL);
    edit_filesearch_plan_free(&p);
    CHECK(edit_filesearch_prepare(s, path, "word", NULL, 0, &p, error, sizeof error) == EINVAL);
    CHECK(edit_filesearch_prepare(s, path, "word", "changed", 7, &p, error, sizeof error) == ESTALE);
    edit_filesearch_free(s);
    struct edit_search_source duplicates[] = {{path, NULL, 0}, {path, text, strlen(text)}};
    o.sources = duplicates; o.nsources = 2; s = start(o); finish(s);
    CHECK(s->count == 2 && s->matches[0].from_buffer); edit_filesearch_free(s);
    o.nsources = 0; s = start(o); finish(s); CHECK(s->count == 0); edit_filesearch_free(s);
    puts("PASS open-document-only scope, buffer precedence, Unicode columns, stale refusal and non-mutation");
}
static void test_folder_overlays(void)
{
    char path[1024], outside[1024], sub[1024], hidden[1024];
    name(path, sizeof path, "a.txt"); name(outside, sizeof outside, "outside-missing.txt");
    name(sub, sizeof sub, "sub/c.txt"); name(hidden, sizeof hidden, ".dot.txt");
    const char *text = "only-unsaved-token\n";
    struct edit_search_source overlay[] = {
        {path, text, strlen(text)}, {outside, text, strlen(text)},
        {sub, text, strlen(text)}, {hidden, text, strlen(text)}
    };
    struct edit_filesearch_options o = options("only-unsaved-token");
    o.overlays = overlay; o.noverlays = 4; o.include = "a.txt";
    struct edit_filesearch *s = start(o); finish(s);
    CHECK(s->count == 1 && s->matches[0].from_buffer && hits(s, "a.txt") == 1);
    struct edit_filesearch_plan p; char error[256];
    CHECK(edit_filesearch_prepare(s, path, "changed", text, strlen(text), &p, error, sizeof error) == 0);
    CHECK(!strcmp(p.text, "changed\n")); edit_filesearch_plan_free(&p); edit_filesearch_free(s);
    o.pattern = "needle"; s = start(o); finish(s); CHECK(s->count == 0); edit_filesearch_free(s);
    o.pattern = "only-unsaved-token"; o.include = "*"; o.recursive = 0;
    s = start(o); finish(s); CHECK(s->count == 1); edit_filesearch_free(s);
    o.recursive = 1; s = start(o); finish(s); CHECK(s->count == 2 && hits(s, "sub/c.txt") == 1); edit_filesearch_free(s);
    o.exclude = "sub/"; o.hidden = 1; s = start(o); finish(s);
    CHECK(s->count == 2 && hits(s, ".dot.txt") == 1 && !hits(s, "sub/c.txt")); edit_filesearch_free(s);
    /* Lexical root spellings still select the same open buffer. */
    char rootdot[512]; snprintf(rootdot, sizeof rootdot, "%s/.", root);
    o.root = rootdot; o.include = "a.txt"; s = start(o); finish(s);
    CHECK(s->count == 1 && s->matches[0].from_buffer && !strcmp(s->matches[0].path, path)); edit_filesearch_free(s);
    puts("PASS folder/project buffer overlays: unsaved text replaces disk, respects scope/globs/hidden/recursion, checked plan");
}
static void test_nofollow_components(void)
{
    char alias[1024], sub[1024], file[1024];
    name(alias, sizeof alias, "alias-dir"); CHECK(symlink("sub", alias) == 0);
    CHECK(base_path_join(file, sizeof file, alias, "c.txt") == 0);
    struct edit_search_source source = {file, NULL, 0};
    struct edit_filesearch_options o = options("needle");
    o.sources = &source; o.nsources = 1;
    struct edit_filesearch *s = start(o); finish(s);
    CHECK(!s->count && s->stats.errors == 1 && *s->warning); edit_filesearch_free(s);
    o.follow_links = 1;
    s = start(o); finish(s); CHECK(s->count == 1); edit_filesearch_free(s);
    /* The configured root can itself have an intermediate link. */
    CHECK(base_path_join(sub, sizeof sub, alias, ".") == 0);
    o.root = sub; o.sources = NULL; o.nsources = 0; o.follow_links = 0;
    s = start(o); finish(s); CHECK(!s->count && s->stats.errors == 1 && *s->warning); edit_filesearch_free(s);
    CHECK(unlink(alias) == 0);
    puts("PASS no-follow policy checks intermediate components in both disk source and folder scopes");
}
static void test_errors(void)
{
    struct edit_filesearch_options o = options("("); o.mode = SEARCH_REGEX;
    struct edit_filesearch *s = start(o); finish(s); CHECK(*s->error && !s->count); edit_filesearch_free(s);
    char error[256]; o = options(""); CHECK(!edit_filesearch_start(&o, error, sizeof error)); CHECK(*error);
    o = options("x"); o.include = "[unterminated"; CHECK(!edit_filesearch_start(&o, error, sizeof error));
    o.include = "trailing\\"; CHECK(!edit_filesearch_start(&o, error, sizeof error));
    o = options("x"); o.root = "/tmp/edit-filesearch-nonexistent-fixture";
    s = start(o); finish(s); CHECK(s->stats.errors == 1 && *s->warning && !s->count); edit_filesearch_free(s);
    /* Over-PATH_MAX roots must produce a diagnostic, never truncate/scan elsewhere. */
    char *longpath = malloc(8193); memset(longpath, 'q', 8192); longpath[0] = '/'; longpath[8192] = 0;
    o.root = longpath; s = start(o); finish(s); CHECK(s->stats.errors == 1 && *s->warning); edit_filesearch_free(s); free(longpath);
    puts("PASS malformed patterns/globs, nonexistent folder and overlong path diagnostics");
}
static void test_fd_load(void)
{
    const char bytes[] = "\xef\xbb\xbf" "a\0\xe4\xb8\xad\r\n";
    const char text[] = "a\0\xe4\xb8\xad\n";
    char path[1024];
    name(path, sizeof path, "fd-load.txt");
    file_bytes("fd-load.txt", bytes, sizeof bytes - 1, 0644);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0 && !unlink(path));
    struct edit_file_image image;
    CHECK(file_load_fd(fd, sizeof bytes - 1, -1, 0, &image) == 0);
    CHECK(image.text && image.length == sizeof text - 1 && !memcmp(image.text, text, sizeof text));
    CHECK(!image.flags && image.format.encoding == ENC_UTF8 && image.format.bom && image.format.eol == EOL_CRLF);
    uint8_t digest[DIGEST_SIZE];
    file_blob_digest(bytes, sizeof bytes - 1, NULL, digest);
    CHECK(!memcmp(image.digest, digest, sizeof digest));
    free(image.text);
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && file_load_fd(fd, sizeof bytes - 2, -1, 0, &image) == EFBIG);
    close(fd);

    /* GB18030's two-byte form grows to three bytes in UTF-8. */
    file_bytes("fd-load.txt", "\xd6\xd0", 2, 0644);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    CHECK(file_load_fd(fd, 2, -1, 0, &image) == EFBIG && !image.text);
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && file_load_fd(fd, 3, -1, 0, &image) == 0);
    CHECK(image.text && image.length == 3 && !memcmp(image.text, "\xe4\xb8\xad", 4) &&
          !image.flags && image.format.encoding == ENC_GB18030);
    free(image.text);
    close(fd);

    /* A cut-off UTF-16 unit must keep even the valid prefix read-only. */
    file_bytes("fd-load.txt", "a\0b", 3, 0644);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    CHECK(file_load_fd(fd, 3, ENC_UTF16LE, 0, &image) == 0);
    CHECK(image.text && image.length == 3 && !memcmp(image.text, "a\0b", 4) && (image.flags & FILE_BROKEN));
    free(image.text);
    close(fd);
    assert(!unlink(path));

    /* Validation must resume after an embedded NUL, not stop at it. */
    file_bytes("fd-load.txt", "a\0\xff", 3, 0644);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    CHECK(file_load_fd(fd, 3, ENC_UTF8, 0, &image) == 0);
    CHECK(image.text && image.length == 3 && !memcmp(image.text, "a\0\xff", 4) && (image.flags & FILE_BROKEN));
    free(image.text);
    close(fd);
    assert(!unlink(path));
    puts("PASS fd snapshot without a path, raw/decoded byte limits, BOM/NUL/CRLF/digest and invalid encodings");
}

static void test_limits_and_zero_width(void)
{
    char path[1024]; name(path, sizeof path, "oversize.txt");
    int fd = open(path, O_CREAT | O_WRONLY, 0644); assert(fd >= 0);
    assert(ftruncate(fd, (off_t)FILE_MAX + 1) == 0); close(fd); assert(chown(path, EDIT_USER, EDIT_USER) == 0);
    struct edit_filesearch_options o = options("needle"); o.include = "oversize.txt";
    struct edit_filesearch *s = start(o); finish(s);
    CHECK(!s->count && s->stats.skipped == 1 && strstr(s->warning, "File too large")); edit_filesearch_free(s);
    const char *text = "one\ntwo\n";
    struct edit_search_source source = {"/generated-zero.txt", text, strlen(text)};
    o = options("^"); o.mode = SEARCH_REGEX; o.sources = &source; o.nsources = 1;
    s = start(o); finish(s); CHECK(s->count == 3);
    struct edit_filesearch_plan p; char error[256];
    CHECK(edit_filesearch_prepare(s, source.path, ">", text, strlen(text), &p, error, sizeof error) == 0);
    CHECK(!strcmp(p.text, ">one\n>two\n>")); edit_filesearch_plan_free(&p); edit_filesearch_free(s);
    /* PCRE2 multiline/escape behavior is shared with the editor search bar. */
    source.text = "first\nsecond\n"; source.length = strlen(source.text);
    o.pattern = "first\\nsecond"; s = start(o); finish(s); CHECK(s->count == 1 && s->matches[0].end == 12);
    edit_filesearch_free(s); o.mode = SEARCH_ESCAPES; s = start(o); finish(s); CHECK(s->count == 1); edit_filesearch_free(s);
    source.text = "\\E needle"; source.length = strlen(source.text); o.mode = SEARCH_PLAIN; o.pattern = "\\E";
    s = start(o); finish(s); CHECK(s->count == 1 && s->matches[0].end == 2); edit_filesearch_free(s);
    char *many = malloc(RESULTS_MAX + 2); assert(many); memset(many, 'x', RESULTS_MAX + 1); many[RESULTS_MAX + 1] = 0;
    source.text = many; source.length = RESULTS_MAX + 1; o.pattern = "x";
    s = start(o); finish(s); CHECK(s->count > 0 && s->count <= RESULTS_MAX && strstr(s->error, "limit"));
    CHECK(edit_filesearch_prepare(s, source.path, "y", many, source.length, &p, error, sizeof error) == EINVAL);
    edit_filesearch_free(s); free(many);
    puts("PASS file/result bounds, incomplete-search replacement refusal, zero-width/multiline/escape semantics");
}
static void test_protocol(void)
{
    for (int fragment = 1; fragment <= 83; fragment++) {
        int pair[2]; assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
        struct edit_filesearch_state *state = calloc(1, sizeof *state); assert(state);
        struct edit_filesearch *s = &state->search; s->fd = pair[0];
        const struct match_record match = { .end = 1, .line = 1, .column = 1, .path_len = 5, .preview_len = 1 };
        const struct frame_header header = { sizeof match + 6, MSG_MATCH };
        unsigned char wire[sizeof header + sizeof match + 6];
        memcpy(wire, &header, sizeof header);
        memcpy(wire + sizeof header, &match, sizeof match);
        memcpy(wire + sizeof header + sizeof match, "/testx", 6);
        for (size_t offset = 0; offset < sizeof wire;) {
            size_t n = sizeof wire - offset; if (n > (size_t)fragment) n = (size_t)fragment;
            assert(base_write_all(pair[1], wire + offset, n, 1) == 0); (void)edit_filesearch_read(s); offset += n;
        }
        CHECK(s->count == 1 && !strcmp(s->matches[0].path, "/test") && !strcmp(s->matches[0].preview, "x"));
        assert(frame(pair[1], MSG_DONE, &header, sizeof header) == 0); /* Wrong completion size. */
        CHECK(edit_filesearch_read(s) == -1 && *s->error);
        close(pair[1]); edit_filesearch_free(s);
    }
    const uint32_t invalid[] = { FRAME_MAX + 1, 10 };
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; i++) {
        int pair[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        struct edit_filesearch_state *state = calloc(1, sizeof *state); assert(state);
        struct edit_filesearch *s = &state->search; s->fd = pair[0];
        struct frame_header header = { invalid[i], MSG_MATCH };
        assert(base_write_all(pair[1], &header, sizeof header, 1) == 0);
        close(pair[1]); CHECK(edit_filesearch_read(s) == -1 && *s->error); edit_filesearch_free(s);
    }
    puts("PASS framed transport fragmentation (1..83 bytes), malformed/oversized/truncated frames");
}
static void test_cancellation(void)
{
    char *text = malloc(8U * 1024U * 1024U + 1); assert(text);
    memset(text, 'x', 8U * 1024U * 1024U); text[8U * 1024U * 1024U] = 0;
    struct edit_search_source source = {"/fixture-only-many-matches.txt", text, 8U * 1024U * 1024U};
    struct edit_filesearch_options o = options("x"); o.sources = &source; o.nsources = 1;
    for (int i = 0; i < 20; i++) {
        double before = now(); struct edit_filesearch *s = start(o);
        pid_t pid = ((struct edit_filesearch_state *)s)->child.pid;
        (void)edit_filesearch_read(s); edit_filesearch_free(s);
        CHECK(now() - before < 0.2); CHECK(eventually_reaped(pid));
    }
    struct edit_filesearch *slow = start(o); assert(slow);
    worker_with_slow_exit = ((struct edit_filesearch_state *)slow)->child.pid;
    double before = now();
    edit_filesearch_free(slow);
    CHECK(now() - before < 0.2 && eventually_reaped(worker_with_slow_exit));
    worker_with_slow_exit = 0;
    /* Old queued results must not appear in a newer search generation. */
    struct edit_filesearch *old = start(o);
    struct edit_filesearch_options newer = options("no-such-pattern"); newer.include = "a.txt";
    struct edit_filesearch *s = start(newer); edit_filesearch_free(old); finish(s); CHECK(!s->count && !*s->error); edit_filesearch_free(s);
    /* Even under a continuously writable worker, each read has a byte budget. */
    s = start(o); double deadline = now() + 1;
    while (!s->done && now() < deadline) {
        struct pollfd p = {s->fd, POLLIN, 0}; (void)poll(&p, 1, 5);
        double before = now(); (void)edit_filesearch_read(s); CHECK(now() - before < 0.2);
    }
    edit_filesearch_free(s); free(text);
    puts("PASS cancellation kill/wait, no zombies/stale generations, bounded nonblocking UI drains");
}
int main(void)
{
    if (getuid() != 0) { fprintf(stderr, "Run in the disposable Linux root as root\n"); return 2; }
    fixtures(); test_tree(); test_replacement(); test_sources(); test_folder_overlays();
    test_nofollow_components(); test_errors(); test_fd_load();
    test_limits_and_zero_width(); test_protocol(); test_cancellation();
    /* Cleanup only the exact mkdtemp fixture, using nftw would need extra test
     * scaffolding; the disposable root also removes /tmp when it exits. */
    if (failures) fprintf(stderr, "%d failures\n", failures);
    else puts("PASS all asynchronous file-search backend tests");
    return failures ? 1 : 0;
}
