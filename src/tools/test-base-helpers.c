/*
 * The base library's shared helpers, device-free: text (natural order, sizes,
 * TSV), names (base_valid_app_name), Unicode widths and UTF-8, the growable
 * transaction buffer, app states, str_find_ci, url_has_scheme,
 * cgroup_populated, kernel event drains (uevent socket, uevent and inotify
 * drains), base_unix_listen and ui.c's line editor, fit and scroll.
 * test-base-helpers DIR (DIR: a new directory for fixtures). Build with
 * base/text.c, base/cgroup.c, base/uevent.c, base/font.c (no FreeType),
 * base/rc.c, base/control.c, base/ui.c, base/key-action.c and --gc-sections.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base.h"
#include "clipboard.h"
#include "config.h"
#include "exec.h"
#include "file-io.h"
#include "internal.h"
#ifdef CONFIG_JSONC
#include "json-helpers.h"
#endif
#include "labwc-config.h"
#include "png-write.h"
#include "save.h"
#include "session.h"
#include "ui-app.h"
#include "ui-form.h"

uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
void screen_cursor(int shape) { (void)shape; }
static int kept_closes;
void key_close_kept(void) { kept_closes++; }
int keys_modifiers(void) { return 0; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
int key_poll_many(struct pollfd *extra, size_t n, int timeout) { (void)extra; (void)n; (void)timeout; return 27; }
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* What the helpers call elsewhere in the base, as doubles. */
void say(const char *fmt, ...) { (void)fmt; }
const char *base_tr(const char *msgid) { return strcmp(msgid, "running") == 0 ? "RUNNING" : msgid; }
const char *base_trc(const char *ctx, const char *msgid) { (void)ctx; return msgid; }
const char *base_trn(const char *one, const char *many, unsigned long n) { return n == 1 ? one : many; }
int screen_char_cells(uint32_t cp) { return base_unicode_char_cells(cp); }
int screen_cols(void) { return 80; }
int screen_rows(void) { return 25; }
void screen_fill(int c, int r, int w, int h, uint32_t rgb) { (void)c; (void)r; (void)w; (void)h; (void)rgb; }
void screen_text(int c, int r, const char *s, uint32_t fg, uint32_t bg) { (void)c; (void)r; (void)s; (void)fg; (void)bg; }
void screen_flush(void) {}
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
int key_get(void) { return 27; }
int key_poll_timeout(int fd, int timeout) { (void)fd; (void)timeout; return 27; }
static struct pointer_event mouse;
const struct pointer_event *pointer_last(void) { return &mouse; }
const char *keys_text(void) { return "\xe4\xb8\xad"; } /* K_TEXT: U+4E2D */
static char clip[2][256], copied[256];
static int copies, refused;
int clipboard_get(int primary, int *fd, size_t *size)
{
    int p[2];
    size_t n = strlen(clip[primary ? 1 : 0]);
    if (pipe(p) != 0) return -1;
    if (write(p[1], clip[primary ? 1 : 0], n) != (ssize_t)n) { close(p[0]); close(p[1]); return -1; }
    close(p[1]);
    *fd = p[0];
    *size = n;
    return 0;
}
int clipboard_set(int primary, const void *text, size_t size)
{
    (void)primary;
    copies++;
    snprintf(copied, sizeof copied, "%.*s", (int)size, (const char *)text);
    return 0;
}
const char *clipboard_error(int status) { (void)status; return ""; }
static void refusal_notice(int status, const char *msg, void *arg)
{
    (void)arg;
    CHECK(status == CLIPBOARD_FAILED && !strcmp(msg, "Copy is disabled for this field."));
    refused++;
}

static int edit_key(struct ui_edit *edit, int key, int mods)
{
    struct ui_input in = ui_input_decode(key, mods, 0);
    return ui_edit_step(edit, &in);
}

static void test_text(void)
{
    CHECK(natural_cmp("a2", "a10", 0) < 0 && natural_cmp("a10", "a2", 0) > 0);
    CHECK(natural_cmp("file007", "file7", 0) == 0 && natural_cmp("x00", "x0", 0) == 0);
    CHECK(natural_cmp("Apple", "apple", 0) == 0 && natural_cmp("Apple", "apple", 1) < 0);
    CHECK(natural_cmp("b", "a10", 0) > 0 && natural_cmp("", "a", 0) < 0);
    char s[32];
    text_human_size(0, s, sizeof s); CHECK(strcmp(s, "0 B") == 0);
    text_human_size(1023, s, sizeof s); CHECK(strcmp(s, "1023 B") == 0);
    text_human_size(1024, s, sizeof s); CHECK(strcmp(s, "1.0 KiB") == 0);
    text_human_size(1536LL * 1024 * 1024, s, sizeof s); CHECK(strcmp(s, "1.5 GiB") == 0);
    text_human_size(5LL << 50, s, sizeof s); CHECK(strcmp(s, "5120.0 TiB") == 0);
    char line[] = "a\t\tc\td\r\n", *f[3];
    CHECK(base_split_tsv(line, f, 3) == 3 && !strcmp(f[0], "a") && !f[1][0] && !strcmp(f[2], "c"));
    char one[] = "single\n", *g[4];
    CHECK(base_split_tsv(one, g, 4) == 1 && !strcmp(g[0], "single"));
    puts("PASS natural_cmp, text_human_size and base_split_tsv");

    CHECK(str_find_ci("Hello World", "WORLD") && !strcmp(str_find_ci("Hello World", "WORLD"), "World"));
    CHECK(!str_find_ci("Hello", "") && !str_find_ci(NULL, "a") && !str_find_ci("abc", "abcd"));
    CHECK(str_find_ci("\xc3\x84pfel", "\xc3\x84") && !str_find_ci("\xc3\x84pfel", "\xc3\xa4")); /* non-ASCII: exact */
    CHECK(url_has_scheme("https://x") && url_has_scheme("x-scheme+a.b:rest") && url_has_scheme("mailto:a@b"));
    CHECK(!url_has_scheme("/abs/path") && !url_has_scheme("1http://x") && !url_has_scheme("relative") &&
          !url_has_scheme("") && !url_has_scheme(NULL));
    puts("PASS str_find_ci and url_has_scheme");
}

/* Every growing array and appended text of the programs goes through these two. */
static void test_grow_append(void)
{
    struct wide { char name[40]; int at; } *v = NULL;
    int cap = 0, moves = 0;
    CHECK(base_grow(&v, &cap, 0, sizeof *v) && !v && !cap);
    for (int n = 0; n < 1000; n++) {
        int had = cap;
        CHECK(base_grow(&v, &cap, (size_t)n + 1, sizeof *v) && cap > n && (cap == had || cap >= 2 * had));
        moves += cap != had;
        v[n] = (struct wide){ "row", n };
    }
    CHECK(moves < 12);
    for (int n = 0; n < 1000; n++) CHECK(v[n].at == n && !strcmp(v[n].name, "row"));
    /* Refused (more than an int counts, more bytes than there are): the array as it was. */
    struct wide *was = v;
    volatile size_t most = (size_t)INT_MAX + 1, huge = SIZE_MAX / 2;
    int full = cap;
    errno = 0;
    CHECK(!base_grow(&v, &cap, most, sizeof *v) && errno == EOVERFLOW && v == was && cap == full);
    errno = 0;
    CHECK(!base_grow(&v, &cap, (size_t)cap + 1, huge) && errno == ENOMEM && v == was && cap == full && v[999].at == 999);
    free(v);

    char s[8] = "";
    base_append(s, sizeof s, ", ", "%d", 12); CHECK(!strcmp(s, "12"));
    base_append(s, sizeof s, ", ", "%s", "ab"); CHECK(!strcmp(s, "12, ab"));
    base_append(s, sizeof s, ", ", "%s", "cd"); CHECK(!strcmp(s, "12, ab,"));
    base_append(s, sizeof s, NULL, "%s", "x"); CHECK(!strcmp(s, "12, ab,"));
    puts("PASS base_grow keeps the array through growth and refusal; base_append separates and cuts");
}

static void test_names(void)
{
    CHECK(base_valid_app_name("firefox", 0) && base_valid_app_name("A1.b_c-d", 0));
    CHECK(!base_valid_app_name("", 0) && !base_valid_app_name(NULL, 0) && !base_valid_app_name(".hidden", 0));
    CHECK(!base_valid_app_name("-x", 0) && !base_valid_app_name("_x", 0) && !base_valid_app_name("a..b", 0));
    CHECK(!base_valid_app_name("a/b", 0) && !base_valid_app_name("a b", 0) && !base_valid_app_name("\xc3\xa4", 0));
    char n63[64], n64[65];
    memset(n63, 'a', 63); n63[63] = '\0';
    memset(n64, 'a', 64); n64[64] = '\0';
    CHECK(base_valid_app_name(n63, 0) && !base_valid_app_name(n64, 0));
    CHECK(!base_valid_app_name("window-files-1", 0) && base_valid_app_name("window-files-1", 1));
    puts("PASS base_valid_app_name: ASCII, 1..63, alphanumeric first, no '..', window- only when allowed");

    CHECK(base_app_state_valid("frozen") && base_app_state_valid("failed") && !base_app_state_valid("paused") &&
          !base_app_state_valid(NULL));
    CHECK(!strcmp(base_app_state_label("running"), "RUNNING") && !strcmp(base_app_state_label("odd"), "odd"));
    puts("PASS base_app_state_valid and base_app_state_label share one table, translated");
}

static void test_unicode(void)
{
    CHECK(base_unicode_char_cells('A') == 1 && base_unicode_char_cells(0xE9) == 1 && base_unicode_char_cells(0x2500) == 1);
    CHECK(base_unicode_char_cells(0x0301) == 0 && base_unicode_char_cells(0x200D) == 0 && base_unicode_char_cells(0xAD) == 0);
    CHECK(base_unicode_char_cells(0x4E2D) == 2 && base_unicode_char_cells(0xFF0C) == 2 && base_unicode_char_cells(0x1F642) == 2);
    CHECK(base_unicode_is_wide(0x231A) && base_unicode_is_wide(0x2614) && !base_unicode_is_wide(0xFF66));
    CHECK(!base_unicode_is_wide(0x3099) && base_unicode_char_cells(0x3099) == 0); /* combining kana mark */
    char b[4];
    uint32_t cps[] = { 0x24, 0xA2, 0x20AC, 0x1F600, 0x10FFFF };
    for (size_t i = 0; i < sizeof cps / sizeof *cps; i++) {
        int n = base_utf8_encode(cps[i], b);
        const unsigned char *p = (const unsigned char *)b;
        CHECK(n == (int)i + 1 || (i == 4 && n == 4));
        CHECK(base_utf8_decode(&p, p + n) == cps[i] && p == (const unsigned char *)b + n);
    }
    CHECK(base_utf8_encode(0x110000, b) == 1 && b[0] == '?' && base_utf8_encode(0, b) == 1 && b[0] == '\0');
    const unsigned char bad[] = { 0xE4, 0xB8, 'x', 0xFF, 0xC3, 0x28 };
    const unsigned char *p = bad, *end = bad + sizeof bad;
    CHECK(base_utf8_decode(&p, end) == '?' && p == bad + 1);  /* cut by 'x': one byte */
    CHECK(base_utf8_decode(&p, end) == '?' && p == bad + 2);
    CHECK(base_utf8_decode(&p, end) == 'x');
    CHECK(base_utf8_decode(&p, end) == '?' && p == bad + 4);  /* not a lead byte */
    CHECK(base_utf8_decode(&p, end) == '?' && p == bad + 5);  /* bad continuation */
    const unsigned char cut[] = { 0xF0, 0x9F };
    p = cut;
    CHECK(base_utf8_decode(&p, cut + 2) == '?' && p == cut + 1);
    CHECK(ui_cells("A\xe4\xb8\xad" "e\xcc\x81") == 4 && ui_cells("\xe4\xb8") == 2);
    puts("PASS base_unicode_char_cells/is_wide (UCD), base_utf8_encode/decode, ui_cells");
}

static void test_conf_buf(void)
{
    struct conf_buf b = { 0 };
    CHECK(conf_buf_add(&b, "x", 0) == 0 && b.data == NULL && b.len == 0);
    for (int i = 0; i < 300; i++) CHECK(conf_buf_add(&b, "ab", 2) == 0);
    CHECK(b.len == 600 && b.cap >= 601 && b.data[600] == '\0' && !memcmp(b.data + 598, "ab", 2));
    b.len = SIZE_MAX - 1;
    errno = 0;
    CHECK(conf_buf_add(&b, "ab", 2) == -1 && errno == EOVERFLOW);
    free(b.data);
    puts("PASS conf_buf_add: grows, keeps a NUL, empty adds nothing, overflow refused");
}

static void test_write_atomic(const char *dir)
{
    char path[512], lock[520], got[16];
    snprintf(path, sizeof path, "%s/state.bin", dir);
    snprintf(lock, sizeof lock, "%s.lock", path);
    static const char bin[] = { 'a', '\0', 'b', '\0', (char)0xff };
    struct stat st;
    CHECK(conf_write_atomic(path, bin, sizeof bin, 0600) == 0);
    CHECK(stat(path, &st) == 0 && st.st_size == (off_t)sizeof bin && (st.st_mode & 0777) == 0600);
    CHECK(stat(lock, &st) == 0 && (st.st_mode & 0777) == 0600);
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && read(fd, got, sizeof got) == (ssize_t)sizeof bin && !memcmp(got, bin, sizeof bin));
    close(fd);
    CHECK(chmod(path, 0640) == 0 && conf_write_atomic(path, "xy", 2, 0600) == 0);
    CHECK(stat(path, &st) == 0 && st.st_size == 2 && (st.st_mode & 0777) == 0640); /* its mode kept */
    CHECK(conf_write_atomic(path, NULL, 0, 0600) == 0 && stat(path, &st) == 0 && st.st_size == 0);
    errno = 0;
    CHECK(conf_write_atomic(path, NULL, 3, 0600) == -1 && errno == EINVAL);
    CHECK(conf_write_atomic("relative/state", "x", 1, 0600) == -1 && errno == EINVAL);
    CHECK(conf_write_atomic(dir, "x", 1, 0600) == -1); /* not a regular file */
    puts("PASS conf_write_atomic: binary bytes, the shared lock, create mode, mode kept, refusals");
}

static void test_events(const char *dir)
{
    char path[512];
    snprintf(path, sizeof path, "%s/cg.events", dir);
    FILE *f = fopen(path, "w");
    CHECK(f && fputs("populated 1\nfrozen 0\n", f) >= 0 && fclose(f) == 0);
    CHECK(cgroup_populated(path) == 1);
    f = fopen(path, "w");
    CHECK(f && fputs("populated 0\n", f) >= 0 && fclose(f) == 0);
    CHECK(cgroup_populated(path) == 0 && cgroup_populated("/nonexistent/cgroup.events") == 0 && !cgroup_populated(NULL));
    puts("PASS cgroup_populated");

    int u = open_uevent_socket();
    if (u >= 0) {
        int type = 0;
        socklen_t len = sizeof type;
        CHECK(getsockopt(u, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_DGRAM);
        CHECK((fcntl(u, F_GETFD) & FD_CLOEXEC) && (fcntl(u, F_GETFL) & O_NONBLOCK));
        int lost = 1;
        CHECK(base_drain_uevents(u, "block", &lost) >= 0 && lost == 0);
        close(u);
        puts("PASS open_uevent_socket: netlink, non-blocking, close-on-exec");
    } else {
        printf("SKIP open_uevent_socket: %s (no netlink uevent socket here)\n", strerror(errno));
    }

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, sv) == 0);
    static const char block[] = "add@/devices/x/block/sdb\0ACTION=add\0SUBSYSTEM=block\0DEVNAME=sdb";
    static const char power[] = "change@/devices/x/power_supply/BAT0\0ACTION=change\0SUBSYSTEM=power_supply";
    CHECK(send(sv[1], power, sizeof power, 0) == (ssize_t)sizeof power);
    int lost = 1;
    CHECK(base_drain_uevents(sv[0], "block", &lost) == 0 && lost == 0);
    CHECK(send(sv[1], power, sizeof power, 0) > 0 && send(sv[1], block, sizeof block, 0) > 0);
    CHECK(base_drain_uevents(sv[0], "block", &lost) == 1);
    CHECK(base_drain_uevents(sv[0], "block", NULL) == 0); /* drained */
    CHECK(send(sv[1], block, sizeof block, 0) > 0);
    CHECK(base_drain_uevents(sv[0], "power_supply", NULL) == 0);
    CHECK(base_drain_uevents(-1, "block", NULL) == -1);
    close(sv[1]);
    close(sv[0]);
    puts("PASS base_drain_uevents: SUBSYSTEM= matched exactly, the queue drained");

    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(in >= 0 && inotify_add_watch(in, dir, IN_CLOSE_WRITE | IN_MOVED_TO) >= 0);
    CHECK(base_inotify_name_changed(in, "rc.conf") == 0);
    snprintf(path, sizeof path, "%s/other", dir);
    f = fopen(path, "w"); CHECK(f && fclose(f) == 0);
    CHECK(base_inotify_name_changed(in, "rc.conf") == 0);
    snprintf(path, sizeof path, "%s/rc.conf", dir);
    f = fopen(path, "w"); CHECK(f && fclose(f) == 0);
    CHECK(base_inotify_name_changed(in, "rc.conf") == 1 && base_inotify_name_changed(in, "rc.conf") == 0);
    const char *names[] = { "rc.conf", "second" };
    snprintf(path, sizeof path, "%s/second", dir);
    f = fopen(path, "w"); CHECK(f && fclose(f) == 0);
    CHECK(base_inotify_names_changed(in, names, 2) == 1);
    CHECK(base_inotify_names_changed(in, names, 2) == 0);
    CHECK(unlink(path) == 0);
    close(in);
    puts("PASS inotify name matching: exact single or multiple names, then drained");
}

static void test_bound_cgroup(const char *root)
{
    char old[512], moved[512], path[600], text[64];
    snprintf(old, sizeof old, "%s/group", root);
    snprintf(moved, sizeof moved, "%s/moved", root);
    CHECK(mkdir(old, 0700) == 0);
    snprintf(path, sizeof path, "%s/cgroup.freeze", old);
    FILE *f = fopen(path, "w");
    CHECK(f && fputs("0\n", f) >= 0 && fclose(f) == 0);
    int dir = open(old, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dir >= 0 && rename(old, moved) == 0 && mkdir(old, 0700) == 0);
    CHECK(cgroup_set_frozen(dir, 1, 0) == 0);
    CHECK(access(path, F_OK) < 0);
    snprintf(path, sizeof path, "%s/cgroup.freeze", moved);
    CHECK(base_read_line(path, text, sizeof text) == 1 && !strcmp(text, "1"));
    snprintf(path, sizeof path, "%s/cgroup.events", moved);
    f = fopen(path, "w");
    CHECK(f && fputs("populated 1\n", f) >= 0 && fclose(f) == 0);
    CHECK(cgroup_wait_event(dir, "frozen", 0, 0) < 0 && errno == ETIMEDOUT);
    CHECK(cgroup_set_frozen(dir, 0, 0) == 0);
    close(dir);
    puts("PASS cgroup transition writes stay bound to the renamed group and unknown is not confirmed thawed");
}

static void count_inotify(const struct inotify_event *event, void *arg)
{
    unsigned *counts = arg;
    if (event->mask & IN_IGNORED) counts[1]++;
    else if (event->mask & IN_CLOSE_WRITE) counts[0]++;
}

static void test_inotify_budget(const char *dir)
{
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd = inotify_add_watch(fd, dir, IN_CLOSE_WRITE);
    CHECK(fd >= 0 && wd >= 0);
    for (unsigned i = 0; i < 140; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/event-%u", dir, i);
        FILE *f = fopen(path, "w");
        CHECK(f && fclose(f) == 0);
    }
    CHECK(inotify_rm_watch(fd, wd) == 0);
    unsigned counts[2] = { 0 };
    CHECK(base_inotify_drain(fd, 1, count_inotify, counts) == 1);
    CHECK(counts[0] > 0 && counts[0] < 140 && counts[1] == 0);
    CHECK(base_inotify_drain(fd, 8, count_inotify, counts) == 1);
    CHECK(counts[0] == 140 && counts[1] == 1);
    CHECK(base_inotify_drain(fd, 8, count_inotify, counts) == 0);

    /* max_reads == 0 drains every queued batch until EAGAIN in a single call. */
    wd = inotify_add_watch(fd, dir, IN_CLOSE_WRITE);
    CHECK(wd >= 0);
    for (unsigned i = 0; i < 140; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/unbounded-%u", dir, i);
        FILE *f = fopen(path, "w");
        CHECK(f && fclose(f) == 0);
    }
    CHECK(inotify_rm_watch(fd, wd) == 0);
    counts[0] = counts[1] = 0;
    CHECK(base_inotify_drain(fd, 0, count_inotify, counts) == 1);
    CHECK(counts[0] == 140 && counts[1] == 1);
    CHECK(base_inotify_drain(fd, 0, count_inotify, counts) == 0);
    close(fd);
    puts("PASS inotify drain: bounded budget leaves pending events, 0 drains to EAGAIN");
}

static void test_listen(const char *dir)
{
    char path[512];
    snprintf(path, sizeof path, "%s/sock", dir);
    int fd = base_unix_listen(path, SOCK_SEQPACKET, 0600);
    struct stat st;
    CHECK(fd >= 0 && stat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    CHECK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    int again = base_unix_listen(path, SOCK_STREAM, 0666); /* the old one removed */
    CHECK(again >= 0 && stat(path, &st) == 0 && (st.st_mode & 0777) == 0666);
    close(fd);
    close(again);
    char longp[200];
    memset(longp, 'a', sizeof longp - 1);
    longp[0] = '/';
    longp[sizeof longp - 1] = '\0';
    errno = 0;
    CHECK(base_unix_listen(longp, SOCK_STREAM, 0600) == -1 && errno == ENAMETOOLONG);
    snprintf(path, sizeof path, "%s/missing/sock", dir);
    CHECK(base_unix_listen(path, SOCK_STREAM, 0600) == -1 && errno == ENOENT);
    puts("PASS base_unix_listen: mode, close-on-exec, replaces, never cuts a long path");
}

static int titles(int i, void *arg) { (void)arg; return i == 0 || i == 5; }

static void test_ui(void)
{
    char out[64];
    CHECK(!strcmp(base_path_name("/dir/name"), "name"));
    CHECK(!strcmp(base_path_name("name"), "name"));
    CHECK(!*base_path_name("/dir/") && !*base_path_name("/") && !*base_path_name(""));
    ui_fit(out, sizeof out, "short", 10, 0); CHECK(!strcmp(out, "short"));
    ui_fit(out, sizeof out, "short", 8, 1); CHECK(!strcmp(out, "short   "));
    ui_fit(out, sizeof out, "a longer name", 6, 0); CHECK(!strcmp(out, "a lon\xe2\x80\xa6"));
    ui_fit(out, sizeof out, "\xe4\xb8\xad\xe6\x96\x87\xe5\xad\x97", 4, 1); /* never half a wide character */
    CHECK(!strcmp(out, "\xe4\xb8\xad\xe2\x80\xa6 "));
    ui_fit(out, sizeof out, "abc", 0, 1); CHECK(!out[0]);
    ui_fit(out, 6, "abcdefgh", 10, 0); CHECK(strlen(out) < 6);
    puts("PASS ui_fit: cut with an ellipsis on a character, padded when asked");

    char t[16] = "ab";
    struct ui_edit_spec spec = { .flags = UI_EDIT_RANGE | UI_EDIT_READLINE | UI_EDIT_PASTE | UI_EDIT_PRIMARY_PASTE,
                                 .notice = refusal_notice };
    struct ui_edit e;
    ui_edit_init(&e, &spec, t, sizeof t, NULL);
    CHECK(edit_key(&e, 'c', 0) == 1 && !strcmp(t, "abc") && e.caret == 3);
    CHECK(edit_key(&e, K_TEXT, 0) == 1 && !strcmp(t, "abc中") && e.caret == 6);
    CHECK(edit_key(&e, K_LEFT, 0) == 1 && e.caret == 3);
    CHECK(edit_key(&e, K_DEL, 0) == 1 && !strcmp(t, "abc"));
    CHECK(edit_key(&e, '\b', 0) == 1 && !strcmp(t, "ab") && e.caret == 2);
    CHECK(edit_key(&e, K_BOL, 0) == 1 && e.caret == 0);
    CHECK(edit_key(&e, 11, KEYS_CTRL) == 1 && !t[0]); /* Ctrl+K */
    ui_edit_reset(&e, "/usr/lib x");
    e.anchor = e.caret = 8;
    spec.flags |= UI_EDIT_PATH_WORD;
    CHECK(edit_key(&e, 23, KEYS_CTRL) == 1 && !strcmp(t, "/usr/ x"));
    spec.flags &= ~UI_EDIT_PATH_WORD;
    CHECK(edit_key(&e, 23, KEYS_CTRL) == 1 && !strcmp(t, " x") && e.caret == 0);
    ui_edit_reset(&e, "secret");
    CHECK(edit_key(&e, K_ACT_SELECT_ALL, 0) == 1 && e.anchor == 0 && e.caret == 6);
    spec.flags |= UI_EDIT_PASSWORD;
    CHECK(edit_key(&e, 3, KEYS_CTRL) == 1 && refused == 1 && !copies);
    spec.flags &= ~UI_EDIT_PASSWORD;
    CHECK(edit_key(&e, 24, KEYS_CTRL) == 1 && copies == 1 && !strcmp(copied, "secret") && !t[0] && e.anchor == e.caret);
    snprintf(clip[0], sizeof clip[0], "a\"b\nc");
    spec.flags |= UI_EDIT_NO_QUOTE;
    CHECK(edit_key(&e, 22, KEYS_CTRL) == 1 && !strcmp(t, "abc"));
    CHECK(edit_key(&e, '"', 0) == 0 && !strcmp(t, "abc"));
    snprintf(clip[1], sizeof clip[1], "P");
    e.area = (struct ui_rect){ 0, 0, 8, 1 };
    mouse = (struct pointer_event){ .button = BTN_MIDDLE, .pressed = 1, .col = 3 };
    CHECK(edit_key(&e, K_POINTER, 0) == 1 && !strcmp(t, "abcP"));
    CHECK(edit_key(&e, K_ACT_SELECT_ALL, 0) == 1 && e.anchor == 0 && e.caret == 4);
    CHECK(edit_key(&e, 'z', 0) == 1 && !strcmp(t, "z") && e.anchor == e.caret);
    CHECK(edit_key(&e, K_F1, 0) == 0);
    ui_edit_reset(&e, "123456789012345");
    CHECK(edit_key(&e, 'x', 0) == 0 && strlen(t) == 15); /* full */
    puts("PASS ui_edit: characters, words, selection, cut, password refusal and pastes");

    snprintf(clip[0], sizeof clip[0], "xyz");
    char small[4] = "";
    ui_edit_init(&e, &spec, small, sizeof small, NULL);
    CHECK(edit_key(&e, 22, KEYS_CTRL) == 1);
    CHECK(!strcmp(small, "xyz") && e.caret == 3);

    int scroll = 0;
    ui_scroll_to_entry(6, 20, 5, &scroll, titles, NULL); CHECK(scroll == 2);
    ui_scroll_to_entry(6, 20, 5, &scroll, titles, NULL); CHECK(scroll == 2);
    scroll = 10;
    ui_scroll_to_entry(6, 20, 5, &scroll, titles, NULL); CHECK(scroll == 5); /* its title (5) too */
    ui_scroll_to_entry(-1, 3, 5, &scroll, NULL, NULL); CHECK(scroll == 0);
    scroll = 40;
    ui_scroll_to_entry(-1, 20, 5, &scroll, NULL, NULL); CHECK(scroll == 15);
    puts("PASS ui_scroll_to_entry: in view with its title, clamped");
}

static void test_ui_edit(void)
{
    struct ui_edit_spec spec = { .flags = UI_EDIT_RANGE | UI_EDIT_READLINE, .max_chars = 3 };
    char text[32] = "a中";
    struct ui_edit e;
    ui_edit_init(&e, &spec, text, sizeof text, NULL);
    CHECK(edit_key(&e, K_LEFT, KEYS_SHIFT) && e.caret == 1 && e.anchor == 4);
    CHECK(edit_key(&e, 'x', 0) && !strcmp(text, "ax"));
    CHECK(edit_key(&e, K_TEXT, 0) && !strcmp(text, "ax中"));
    CHECK(!edit_key(&e, 'z', 0) && !strcmp(text, "ax中"));
    CHECK(edit_key(&e, 1, KEYS_CTRL) && e.caret == 0);
    CHECK(edit_key(&e, 5, KEYS_CTRL) && e.caret == strlen(text));
    CHECK(edit_key(&e, 23, KEYS_CTRL) && !text[0]);
    spec.flags |= UI_EDIT_SHIFT_ENTER;
    CHECK(!edit_key(&e, '\n', 0) && edit_key(&e, '\n', KEYS_SHIFT) && !strcmp(text, "\n"));
    spec.flags |= UI_EDIT_PASSWORD | UI_EDIT_PRIMARY_PASTE;
    spec.max_chars = 0;
    ui_edit_reset(&e, "secret");
    CHECK(edit_key(&e, 1, KEYS_CTRL));
    /* Ctrl+A is readline Home here; Shift+Home extends from the other end. */
    CHECK(edit_key(&e, K_EOL, 0) && edit_key(&e, K_BOL, KEYS_SHIFT));
    strcpy(copied, "unchanged");
    CHECK(edit_key(&e, 3, KEYS_CTRL) && edit_key(&e, 24, KEYS_CTRL));
    CHECK(!strcmp(copied, "unchanged") && !strcmp(text, "secret"));
    e.area = (struct ui_rect){ 0, 0, 10, 1 };
    mouse = (struct pointer_event){ .button = BTN_MIDDLE, .pressed = 1, .col = 3 };
    CHECK(!edit_key(&e, K_POINTER, 0) && !strcmp(text, "secret"));
    spec.flags |= UI_EDIT_SECRET_LINE;
    e.reveal = 1;
    CHECK(edit_key(&e, 1, KEYS_CTRL) && e.anchor == 0 && e.caret == strlen(text));
    CHECK(edit_key(&e, 3, KEYS_CTRL) && !strcmp(copied, "unchanged"));
    CHECK(edit_key(&e, 21, 0) && !text[0] && e.reveal);
    ui_edit_wipe(&e);
    CHECK(!e.reveal);
    for (size_t i = 0; i < sizeof text; i++) CHECK(text[i] == 0);
    spec.flags = UI_EDIT_NO_QUOTE | UI_EDIT_PASTE;
    snprintf(clip[0], sizeof clip[0], "a\"b\nc");
    CHECK(!edit_key(&e, '"', 0) && !text[0]);
    CHECK(edit_key(&e, 22, KEYS_CTRL) && !strcmp(text, "abc"));
    puts("PASS ui_edit: UTF-8 range, character limit, readline, password refusal and wipe");
}

static ui_row_id test_list_id(int item, void *arg)
{
    return ((const ui_row_id *)arg)[item];
}

static int test_list_heading(int item, void *arg)
{
    return test_list_id(item, arg) == 0;
}

static void test_ui_list(void)
{
    ui_row_id rows[] = { 0, 11, 22, 0, 33 };
    struct ui_list l = { .area = { 0, 0, 10, 2 }, .count = 5, .selected = 2,
                         .flags = UI_LIST_WRAP | UI_LIST_KEEP_HEADING,
                         .arg = rows, .id = test_list_id, .heading_of = test_list_heading };
    ui_list_visible(&l, NULL, NULL);
    CHECK(l.selected_id == 22);
    rows[1] = 22;
    rows[2] = 11;
    ui_list_visible(&l, NULL, NULL);
    CHECK(l.selected == 1 && l.top == 0);
    struct ui_input in = { .key = K_UP };
    CHECK(ui_list_step(&l, &in) && l.selected == 4 && l.top == 3);
    const struct pointer_event wheel = { .wheel = 1 };
    in = (struct ui_input){ .key = K_POINTER, .pointer_kind = UI_POINTER_SCROLL, .pointer.event = &wheel };
    CHECK(ui_list_step(&l, &in) && l.selected == 1);
    CHECK(ui_list_item_rect(&l, 0).rows == 1 && ui_list_item_rect(&l, 1).row == 1);
    struct ui_list grid = { .area = { 2, 3, 8, 2 }, .layout = UI_LIST_ROW_GRID, .columns = 2,
                            .count = 3, .selected = 1 };
    in = (struct ui_input){ .key = K_LEFT };
    CHECK(ui_list_step(&grid, &in) && grid.selected == 0);
    in.key = K_DOWN;
    CHECK(ui_list_step(&grid, &in) && grid.selected == 2);
    struct ui_rect rect = ui_list_item_rect(&grid, 2);
    CHECK(rect.col == 2 && rect.row == 4 && rect.cols == 4 && rect.rows == 1);
    puts("PASS ui_list: stable ID, group heading, wheel/wrap and row grid");
}

static unsigned test_command_state(int id, void *arg)
{
    (void)id;
    return *(const unsigned *)arg;
}

static int test_command_invoke(int id, void *arg)
{
    (void)arg;
    return id;
}

static void test_ui_commands(void)
{
    unsigned status = 0;
    const struct ui_command_set child = {0};
    const struct ui_chord chord = { 'x', KEYS_ALT };
    const struct ui_command cmds[] = {
        { .id = 9, .action = ACT_SAVE, .state = test_command_state },
        { .id = 10, .chords = &chord, .nchords = 1, .submenu = &child },
    };
    struct ui_command_set set = { cmds, sizeof cmds / sizeof cmds[0], test_command_invoke, &status };
    CHECK(ui_command_match(&set, 19, KEYS_CTRL, 1) == &cmds[0]);
    CHECK(ui_command_invoke(&set, 9) == 9);
    status = UI_CMD_DISABLED;
    CHECK(!ui_command_match(&set, 19, KEYS_CTRL, 1) && !ui_command_invoke(&set, 9));
    CHECK(ui_command_match(&set, 'x', KEYS_ALT, 1) == &cmds[1] && !ui_command_invoke(&set, 10));
    CHECK(!ui_command_match(&set, 'x', KEYS_ALT | KEYS_SHIFT, 1));
    size_t next;
    CHECK(ui_wrap_cut("a中 b", 3, 100, &next) == 4 && next == 5);
    CHECK(ui_wrap_cut("中a", 1, 100, &next) == 0 && next == 3);
    CHECK(ui_wrap_cut("a\nb", 9, 100, &next) == 1 && next == 2);
    char label[32];
    CHECK(ui_label_mnemonic("&Save && close", label, sizeof label) == 's' && !strcmp(label, "Save & close"));
    puts("PASS ui_command and labels: shared action, exact chord, disabled/submenu, UTF-8 wrapping and mnemonic");
}

static void test_log_record(const char *record, void *arg)
{
    (void)record;
    (*(int *)arg)++;
}

static void test_ui_log(const char *root)
{
    int records = 0;
    struct ui_log log;
    struct ui_log_spec spec = { .flags = UI_LOG_CR_REPLACE, .max_lines = 2,
                                .tail_bytes = 8, .on_record = test_log_record };
    CHECK(ui_log_init(&log, &spec, &records) == 0);
    CHECK(ui_log_feed(&log, "a\r", 2) == 1 && ui_log_feed(&log, "b\n", 2) == 1);
    CHECK(records == 1 && !strcmp(ui_log_text(&log, 0), "b\n"));
    ui_log_dispose(&log);
    spec.flags = UI_LOG_CR_RECORD;
    CHECK(ui_log_init(&log, &spec, &records) == 0);
    CHECK(ui_log_feed(&log, "a\rb\r\nc\n", 7) == 1 && records == 4);
    CHECK(!strcmp(ui_log_text(&log, 0), "b\nc\n"));
    char path[512];
    snprintf(path, sizeof path, "%s/ui-log", root);
    int fd = open(path, O_CREAT | O_RDWR | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, "first\nlast\n", 11) == 11);
    CHECK(ui_log_tail_fd(&log, fd) == 1 && !strcmp(ui_log_text(&log, 0), "last\n"));
    CHECK(ui_log_tail_fd(&log, fd) == 0 && lseek(fd, 0, SEEK_CUR) == 11);
    CHECK(ui_log_tail_fd(&log, -1) == -1 && ui_log_tail_fd(&log, fd) == 0);
    CHECK(write(fd, "new\n", 4) == 4 && ui_log_tail_fd(&log, fd) == 1);
    CHECK(!strcmp(ui_log_text(&log, 0), "new\n"));
    CHECK(close(fd) == 0);
    ui_log_dispose(&log);
    spec.flags = UI_LOG_SANITIZE | UI_LOG_KEEP_RAW_COPY;
    CHECK(ui_log_init(&log, &spec, &records) == 0);
    CHECK(ui_log_feed(&log, "a\033b\n\033c", 6) == 1);
    CHECK(!strcmp(ui_log_text(&log, 0), "ab\nc"));
    CHECK(!strcmp(ui_log_text(&log, 1), "a\033b\n\033c"));
    ui_log_dispose(&log);

    /* Non-blocking FIFO refusal (must never block waiting for a writer) and
     * ui_app_sync_log_pane notice clearing without clobbering caller notices. */
    char fifo[512];
    snprintf(fifo, sizeof fifo, "%s/ui-fifo", root);
    CHECK(mkfifo(fifo, 0600) == 0);
    spec.flags = 0;
    spec.on_record = NULL;
    CHECK(ui_log_init(&log, &spec, NULL) == 0);
    errno = 0;
    CHECK(ui_log_tail_path(&log, fifo) == -1 && errno == EINVAL);

    struct ui_pane pane = { .area = { 0, 0, 40, 4 } };
    struct ui_notice notice = { 0 };
    struct ui_app app = { .pane = &pane, .notice_buf = &notice };
    ui_app_sync_log_pane(&app, &log, fifo, "Log");
    CHECK(notice.text[0] && strstr(notice.text, "Cannot read") && app.dirty);
    app.dirty = 0;
    ui_app_sync_log_pane(&app, &log, path, "Log");
    CHECK(!notice.text[0] && app.dirty);
    app.dirty = 0;
    ui_app_sync_log_pane(&app, &log, fifo, "Log");
    CHECK(notice.text[0] && strstr(notice.text, "Cannot read"));
    ui_notice_set(&notice, THEME_ACCENT_TEXT, "Caller notice");
    app.dirty = 0;
    ui_app_sync_log_pane(&app, &log, fifo, "Log");
    CHECK(!strcmp(notice.text, "Caller notice"));
    ui_app_sync_log_pane(&app, &log, path, "Log");
    CHECK(!strcmp(notice.text, "Caller notice"));
    ui_log_dispose(&log);
    puts("PASS ui_log: CR modes, eviction, truncation, stat cache, FIFO nonblock and sync_log_pane notice");
}

static int one_modal_key(void *arg)
{
    int *key = arg, next = *key;
    *key = 27; /* fall back to Cancel if the test key is not consumed */
    return next;
}

struct seq_keys {
    const int *keys;
    int pos, count;
};

static int seq_modal_key(void *arg)
{
    struct seq_keys *s = arg;
    return s->pos < s->count ? s->keys[s->pos++] : 27;
}

static int accept_no_bang(const struct ui_field *fld, const char *val, void *arg)
{
    (void)fld;
    (*(int *)arg)++;
    return val && val[0] && !strchr(val, '!');
}

static void test_ui_form_fields(void)
{
    int key = '\n', quit = 0;
    const struct ui_yes_spec yes = { .title = "Confirm?", .modal = { .wait = one_modal_key },
                                     .arg = &key, .quit_flag = &quit };
    kept_closes = 0;
    CHECK(ui_ask_yes_run(&yes) == 0 && !quit && kept_closes == 1); /* asked about a close: that is its answer */
    key = 'Y'; CHECK(ui_ask_yes_run(&yes) == 1 && !quit);
    key = 'n'; CHECK(ui_ask_yes_run(&yes) == 0 && !quit);
    key = K_CLOSE; CHECK(ui_ask_yes_run(&yes) == UI_FORM_QUIT && quit);
    puts("PASS yes/no dialog: Enter and No decline, uppercase Yes accepts, quit propagates");
    static const char *const items[] = { "Alpha", "Beta", "Gamma" };
    const int wrap_keys[] = { K_UP, '\n' };
    struct seq_keys seq = { wrap_keys, 0, 2 };
    struct ui_pick pick = {
        .compact_overlay = 1, .wrap = 1, .click_selected = 1,
        .bounds = { 2, 3, 30, 3 }, .arg = &seq, .modal = { .wait = seq_modal_key },
    };
    CHECK(ui_pick_strings(&pick, "Pick", items, 3, 0) == 2);
    const int click_keys[] = { K_POINTER, 27 };
    seq = (struct seq_keys){ click_keys, 0, 2 };
    mouse = (struct pointer_event){ .col = 4, .row = 4, .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    CHECK(ui_pick_strings(&pick, "Pick", items, 3, 0) == 0);
    pick.click_selected = 0;
    seq = (struct seq_keys){ click_keys, 0, 2 };
    CHECK(ui_pick_strings(&pick, "Pick", items, 3, 0) == -1);
    puts("PASS ui_pick: compact_overlay on 3 rows, wrap and click_selected");
    struct draft { int count; char name[16]; } draft = { .count = 2, .name = "item" };
    const struct ui_field_spec spec[] = {
        { .id = 7, .group = 1, .kind = UI_FIELD_INT, .offset = offsetof(struct draft, count),
          .size = sizeof draft.count, .min = 1, .max = 5, .step = 2, .label = "Count" },
        { .id = 9, .kind = UI_FIELD_TEXT, .modes = 2, .offset = offsetof(struct draft, name),
          .size = sizeof draft.name, .label = "Name", .flags = UI_FIELD_READONLY },
    };
    struct ui_field fields[2];
    CHECK(ui_form_emit_fields(fields, 2, spec, 2, &draft, 1, NULL) == 1 && fields[0].ival == &draft.count);
    CHECK(ui_form_emit_fields(fields, 2, spec, 2, &draft, 2, NULL) == 2 && fields[1].text == draft.name);
    CHECK(fields[0].id == 7 && fields[0].spec->group == 1 && fields[1].readonly);
    CHECK(ui_field_step(&fields[0], UI_FIELD_ADJUST_RIGHT, NULL, NULL) == 1 && draft.count == 4);
    CHECK(ui_field_step(&fields[0], UI_FIELD_ADJUST_RIGHT, NULL, NULL) == 1 && draft.count == 5);

    /* UI_FIELD_TEXT with ops->accept stages the edit and preserves prior text on rejection. */
    static const struct ui_field_ops name_ops = { .accept = accept_no_bang };
    int accept_calls = 0;
    const struct ui_field_spec text_spec = {
        .id = 11, .kind = UI_FIELD_TEXT, .ops = &name_ops,
        .offset = offsetof(struct draft, name), .size = sizeof draft.name, .label = "Name",
    };
    struct ui_field tf;
    CHECK(ui_form_emit_fields(&tf, 1, &text_spec, 1, &draft, 0, &accept_calls) == 1);
    const int bad_keys[] = { '!', '\n' };
    seq = (struct seq_keys){ bad_keys, 0, 2 };
    struct ui_prompt pr = { .modal = { .wait = seq_modal_key }, .arg = &seq };
    CHECK(ui_field_step(&tf, UI_FIELD_ENTER, NULL, &pr) == 1 && accept_calls == 1 && !strcmp(draft.name, "item"));
    const int good_keys[] = { '2', '\n' };
    seq = (struct seq_keys){ good_keys, 0, 2 };
    CHECK(ui_field_step(&tf, UI_FIELD_ENTER, NULL, &pr) == 1 && accept_calls == 2 && !strcmp(draft.name, "item2"));
#ifdef CONFIG_JSONC
    /* jobj_parse_object accepts trailing whitespace/newlines and rejects trailing garbage. */
    struct json_object *jo = jobj_parse_object("{\"a\":1}\r\n  ");
    CHECK(jo != NULL && jobj_int64(jo, "a", 0) == 1);
    json_object_put(jo);
    CHECK(jobj_parse_object("{\"a\":1} extra\n") == NULL);
#endif
    puts("PASS ui_form_emit_fields: mode, offset, stable ID, readonly, accept validator and jobj_parse_object");
}

static int check_preset(const char *name, const char *path, void *arg)
{
    static const char *const expected[] = { "a", "a-b", "z" };
    unsigned *i = arg;
    CHECK(*i < sizeof expected / sizeof *expected && strcmp(name, expected[(*i)++]) == 0);
    char value[16] = "";
    struct conf_field field = { "command", value, sizeof value, 0 };
    CHECK(conf_read_fields(path, &field, 1) == 0 && field.found && !strcmp(value, "run"));
    return 0;
}

static void test_presets(const char *root)
{
    static const char *const files[] = { "z.conf", "a-b.conf", "a.conf", "window-x.conf", "a..b.conf" };
    char dir[512], path[600];
    snprintf(dir, sizeof dir, "%s/presets", root);
    CHECK(mkdir(dir, 0700) == 0);
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        FILE *f = fopen(path, "w");
        CHECK(f && fputs("command=run\n", f) >= 0 && fclose(f) == 0);
    }
    snprintf(path, sizeof path, "%s/phantom.conf", dir);
    CHECK(mkdir(path, 0700) == 0);
    unsigned n = 0;
    CHECK(base_presets_each(dir, check_preset, &n) == 0 && n == 3);
    puts("PASS preset discovery: sorted stems, valid names and regular files only");
    snprintf(path, sizeof path, "%s/a.conf", dir);
    FILE *f = fopen(path, "w");
    CHECK(f && fputs("host=1\nhost=yes\nnetwork=1\nown_tor_port=9150\ndirectories=\n", f) >= 0 && fclose(f) == 0);
    struct base_container_conf conf = { .host = 1, .camera = 1, .directories = "/original", .package = "keep" };
    CHECK(base_container_conf_read(path, &conf) == 0 && !conf.host && conf.camera && conf.network);
    CHECK(conf.directories_found && !conf.directories[0] && !strcmp(conf.tor_port, "9150") && !strcmp(conf.package, "keep"));
    snprintf(path, sizeof path, "%s/z.conf", dir);
    CHECK(base_container_conf_read(path, &conf) == 0 && !conf.directories_found && !strcmp(conf.command, "run") && conf.network);
    /* A browser's list of features is longer than most values: none of it is cut. */
    char longest[CONTAINER_ARGUMENTS];
    memset(longest, 'x', sizeof longest - 1);
    longest[sizeof longest - 1] = '\0';
    snprintf(path, sizeof path, "%s/long.conf", dir);
    f = fopen(path, "w");
    CHECK(f && fprintf(f, "arguments=\"%s\"\n", longest) > 0 && fclose(f) == 0);
    CHECK(base_container_conf_read(path, &conf) == 0 && !strcmp(conf.arguments, longest));
    CHECK(unlink(path) == 0);
    puts("PASS container configuration: last literal boolean wins, explicit empty clears, missing keys inherit, long arguments whole");
}

struct line_collect {
    char items[4][16];
    int count;
};

static int collect_line(const char *line, size_t len, void *arg)
{
    struct line_collect *c = arg;
    CHECK(c->count < 4 && len < sizeof c->items[0]);
    memcpy(c->items[c->count], line, len);
    c->items[c->count][len] = '\0';
    c->count++;
    return 0;
}

static int count_mount_visit(const struct base_mount_entry *e, void *arg)
{
    (void)e;
    (*(int *)arg)++;
    return 0;
}

static void test_sys_supersets(const char *root)
{
    uint64_t seed = UINT64_C(14695981039346656037);
    uint64_t h1 = base_fnv1a(seed, "abcd", 4);
    uint64_t h2 = base_fnv1a(base_fnv1a(seed, "ab", 2), "cd", 2);
    CHECK(h1 == h2 && h1 != seed);

    char lbuf[32];
    struct line_collect lc = { 0 };
    struct base_lines ls = { .buf = lbuf, .cap = sizeof lbuf,
                             .flags = BASE_LINES_LF | BASE_LINES_CR | BASE_LINES_EOF,
                             .line = collect_line, .arg = &lc };
    CHECK(base_lines_feed(&ls, "a\r\nb\rc", 6) == 0 && base_lines_finish(&ls) == 0);
    CHECK(lc.count == 3 && !strcmp(lc.items[0], "a") && !strcmp(lc.items[1], "b") && !strcmp(lc.items[2], "c"));

    char missing[512];
    snprintf(missing, sizeof missing, "%s/does-not-exist", root);
    const struct base_watch_spec bad_ws[2] = { { root, IN_CREATE }, { missing, IN_CREATE } };
    CHECK(base_inotify_open(bad_ws, 2, NULL) < 0);
    const struct base_watch_spec good_ws = { root, IN_CREATE };
    int wd = -1, ifd = base_inotify_open(&good_ws, 1, &wd);
    CHECK(ifd >= 0 && wd >= 0);
    close(ifd);

    int sv[2], pfd[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
    CHECK(pipe(pfd) == 0);
    struct iovec siov[2] = { { (void *)"he", 2 }, { (void *)"llo", 3 } };
    const struct base_packet_spec sspec = { .max_bytes = 16, .max_fds = 1, .flags = BP_NONBLOCK | BP_STRICT_CMSG };
    CHECK(base_packet_sendv(sv[0], siov, 2, &pfd[0], 1, &sspec) == 0);
    char rbuf[16] = "";
    int rfd = -1;
    struct iovec riov = { rbuf, sizeof rbuf - 1 };
    struct base_packet_result res = { 0 };
    ssize_t rn = base_packet_recvv(sv[1], &riov, 1, &rfd, &sspec, &res);
    CHECK(rn == 5 && !memcmp(rbuf, "hello", 5) && res.nfds == 1 && rfd >= 0);
    close(rfd);
    close(pfd[0]);
    close(pfd[1]);

    char proc_root[512], pid_dir[560], fpath[600];
    snprintf(proc_root, sizeof proc_root, "%s/proc", root);
    snprintf(pid_dir, sizeof pid_dir, "%s/%ld", proc_root, (long)getpid());
    CHECK(mkdir(proc_root, 0700) == 0 && mkdir(pid_dir, 0700) == 0);
    snprintf(fpath, sizeof fpath, "%s/cgroup", pid_dir);
    FILE *f = fopen(fpath, "w");
    CHECK(f && fputs("0::/app_firefox/sub\n", f) >= 0 && fclose(f) == 0);
    snprintf(fpath, sizeof fpath, "%s/comm", pid_dir);
    f = fopen(fpath, "w");
    CHECK(f && fputs("firefox\r\n", f) >= 0 && fclose(f) == 0);
    const struct base_unix_policy pol = { .proc_root = proc_root, .flags = BASE_UNIX_ALLOW_NO_PIDFD };
    struct base_unix_peer peer;
    CHECK(base_unix_peer(sv[1], &pol, &peer) == 0);
    CHECK(peer.id.pid == getpid() && !strcmp(peer.cgroup, "/app_firefox/sub") && !strcmp(peer.comm, "firefox"));
    char owner[64];
    CHECK(base_cgroup_peer_name(peer.cgroup, "/app_", owner, sizeof owner) == 1 && !strcmp(owner, "firefox"));
    CHECK(base_cgroup_peer_kind(peer.cgroup) == BASE_PEER_CONTAINER);
    CHECK(base_cgroup_peer_kind("/app_window-files-1") == BASE_PEER_WINDOW);
    CHECK(base_cgroup_peer_kind("/init.scope") == BASE_PEER_HOST);
    CHECK(base_native_find("files") != NULL && base_native_window_name("window-files-1") == 1);
    base_unix_peer_close(&peer);
    close(sv[0]);
    close(sv[1]);

    snprintf(fpath, sizeof fpath, "%s/mountinfo", root);
    f = fopen(fpath, "w");
    CHECK(f && fputs("1 0 8:1 / / rw - ext4 /dev/sda1 rw\n"
                     "2 1 8:2 / /mnt/usb rw - vfat /dev/sdb1 rw\n"
                     "3 1 0:42 / /mnt/ssh rw - fuse.sshfs remote:/ rw\n"
                     "4 1 0:43 /path\\040root /mnt/net\\040share rw shared:1 - nfs4 server:/ rw\n"
                     "5 1 0:44 / /mnt/pseudo rw - bpf bpf rw\n"
                     "6 1 0:45 / /mnt/auto rw - autofs systemd-1 rw\n"
                     "7 1 0:46 / /home/user/Documents\rx rw - fuse.any any rw\n", f) >= 0 && fclose(f) == 0);
    struct base_mounts *ms = base_mount_load(fpath);
    CHECK(ms != NULL);
    int mcount = 0;
    CHECK(base_mount_each(ms, count_mount_visit, &mcount) == 0 && mcount == 7);
    struct base_mount_entry me;
    CHECK(base_mount_query(ms, "/mnt/usb/doc.txt", &me) == 1 && !strcmp(me.mountpoint, "/mnt/usb") &&
          base_mount_kind(&me) == BASE_MOUNT_LOCAL);
    CHECK(base_mount_query(ms, "/mnt/ssh/dir", &me) == 1 && !strcmp(me.mountpoint, "/mnt/ssh") &&
          base_mount_kind(&me) == BASE_MOUNT_FUSE);
    CHECK(base_mount_query(ms, "/mnt/net share/dir", &me) == 1 && !strcmp(me.root, "/path root") &&
          base_mount_kind(&me) == BASE_MOUNT_NETWORK);
    CHECK(base_mount_query(ms, "/mnt/pseudo", &me) == 1 && base_mount_kind(&me) == BASE_MOUNT_PSEUDO);
    CHECK(base_mount_query(ms, "/mnt/auto", &me) == 1 && base_mount_kind(&me) == BASE_MOUNT_AUTOMOUNT);
    /* The kernel leaves a carriage return in a name as it is: it is no end of the folder's name. */
    CHECK(base_mount_query(ms, "/home/user/Documents/a", &me) == 1 && !strcmp(me.mountpoint, "/"));
    CHECK(base_mount_query(ms, "/home/user/Documents\rx/a", &me) == 1 && !strcmp(me.fstype, "fuse.any"));
    base_mount_free(ms);

#ifdef CONFIG_PNG
    snprintf(fpath, sizeof fpath, "%s/out.png", root);
    f = fopen(fpath, "wb");
    const uint32_t px[4] = { 0x00ff0000u, 0x0000ff00u, 0x000000ffu, 0x00ffffffu };
    CHECK(f && base_png_write_rgb(f, px, 2, 2, 2, -1) == 0 && fclose(f) == 0);
    unsigned char sig[8];
    f = fopen(fpath, "rb");
    CHECK(f && fread(sig, 1, 8, f) == 8 && fclose(f) == 0);
    CHECK(!memcmp(sig, "\x89PNG\r\n\x1a\n", 8));
#endif

    snprintf(fpath, sizeof fpath, "%s/rc.xml.in", root);
    f = fopen(fpath, "w");
    CHECK(f && fputs("<keybind key=\"TERMINAL-KEY\"/>\n"
                     "<pointerSpeed>0.0</pointerSpeed>\n"
                     "<tap>no</tap>\n"
                     "<clickMethod></clickMethod>\n"
                     "<mapToOutput></mapToOutput>\n", f) >= 0 && fclose(f) == 0);
    char *xml = NULL;
    size_t xlen = 0;
    const struct labwc_render_spec lspec = {
        .template_path = fpath, .terminal = "Ctrl+Alt+t", .full = 1,
        .pointer_speed_tenths = -5, .clicks = LABWC_CLICK_POINTING, .touch_output = "eDP-1",
    };
    CHECK(labwc_render(&lspec, &xml, &xlen) == 0 && xml && xlen > 0);
    CHECK(strstr(xml, "<pointerSpeed>-0.5</pointerSpeed>") && strstr(xml, "<clickMethod>none</clickMethod>") &&
          strstr(xml, "<mapToOutput>eDP-1</mapToOutput>"));
    free(xml);

    char out[32] = "";
    char *const argv[] = { "/bin/echo", "hello", NULL };
    struct base_child_spec cspec = { .argv = argv, .flags = BASE_CHILD_DEFAULT_NULL,
                                     .out = { .buf = out, .cap = sizeof out } };
    CHECK(base_child_run(&cspec) == 0 && !strcmp(out, "hello\n"));
    puts("PASS sys supersets: fnv1a, lines, inotify, packet/peer, mounts, png, labwc_render, child_run");
}

static void test_ui_scrollbar(void)
{
    /* Content fits: max == 0, thumb fills track, drag_begin stays inactive. */
    struct ui_scrollbar_geom g = ui_scrollbar_layout(40, 200, 100, 100, 0, 24);
    CHECK(g.track_start == 40 && g.track_len == 200 && g.max == 0 &&
          g.thumb_start == 40 && g.thumb_len == 200);
    struct ui_scrollbar_drag d = { .active = 1, .offset = 7 };
    CHECK(ui_scrollbar_pos_at(&g, 120, 0) == 0);
    CHECK(ui_scrollbar_drag_begin(&d, &g, 120, 50) == 0 && !d.active);
    CHECK(ui_scrollbar_drag_move(&d, &g, 160) == 0);

    /* Degenerate track/visible inputs also report max == 0 safely. */
    struct ui_scrollbar_geom empty = ui_scrollbar_layout(10, 0, 50, 200, 0, 16);
    CHECK(empty.track_len == 0 && empty.max == 0 && empty.thumb_len == 0);

    /* Standard proportional thumb and endpoints. */
    g = ui_scrollbar_layout(100, 400, 200, 1000, 0, 20);
    CHECK(g.max == 800 && g.thumb_len == 80 && g.thumb_start == 100);
    struct ui_scrollbar_geom g_mid = ui_scrollbar_layout(100, 400, 200, 1000, 400, 20);
    CHECK(g_mid.thumb_len == 80 && g_mid.thumb_start == 260);
    struct ui_scrollbar_geom g_end = ui_scrollbar_layout(100, 400, 200, 1000, 9999, 20);
    CHECK(g_end.thumb_len == 80 && g_end.thumb_start == 420);

    /* Grabbing inside thumb preserves grab offset and current pos; move tracks linearly. */
    int p = ui_scrollbar_drag_begin(&d, &g_mid, 280, 400);
    CHECK(d.active == 1 && d.offset == 20 && p == 400);
    CHECK(ui_scrollbar_drag_move(&d, &g_mid, 280) == 400);
    CHECK(ui_scrollbar_drag_move(&d, &g_mid, 120) == 0);
    CHECK(ui_scrollbar_drag_move(&d, &g_mid, 440) == 800);
    CHECK(ui_scrollbar_drag_move(&d, &g_mid, 900) == 800); /* clamps past bottom */
    CHECK(ui_scrollbar_drag_move(&d, &g_mid, -50) == 0);   /* clamps above top */

    /* Clicking track outside thumb jumps and centers thumb on pointer. */
    p = ui_scrollbar_drag_begin(&d, &g, 300, 0); /* track_start=100, thumb_len=80, travel=320 */
    CHECK(d.active == 1 && d.offset == 40 && p == 400);
    CHECK(ui_scrollbar_drag_move(&d, &g, 460) == 800);

    /* min_thumb clamping for very long content. */
    struct ui_scrollbar_geom g_min = ui_scrollbar_layout(0, 200, 10, 100000, 50000, 28);
    CHECK(g_min.thumb_len == 28 && g_min.max == 99990);
    CHECK(g_min.thumb_start >= 85 && g_min.thumb_start <= 87);
    CHECK(ui_scrollbar_pos_at(&g_min, 0, 0) == 0);
    CHECK(ui_scrollbar_pos_at(&g_min, 172, 0) == 99990);

    /* Large-value int64 overflow safety. */
    int big_tot = 1000000000;
    int big_vis = 1000000;
    int big_max = big_tot - big_vis;
    struct ui_scrollbar_geom g_big = ui_scrollbar_layout(50, 1000, big_vis, big_tot, big_max / 2, 30);
    CHECK(g_big.max == big_max && g_big.thumb_len == 30);
    CHECK(g_big.thumb_start == 50 + (1000 - 30) / 2);
    CHECK(ui_scrollbar_pos_at(&g_big, 50 + 970, 0) == big_max);
    CHECK(ui_scrollbar_pos_at(&g_big, 50 + 485, 0) >= big_max / 2 - 2000000 &&
          ui_scrollbar_pos_at(&g_big, 50 + 485, 0) <= big_max / 2 + 2000000);
    puts("PASS ui_scrollbar: layout, pos_at, thumb/track drag, min_thumb and int64 overflow safety");
}

static void test_sticky_dir(const char *root)
{
    char dir[512], linkp[512], regp[512];
    struct stat st;

    snprintf(dir, sizeof dir, "%s/x11-unix", root);
    CHECK(base_sticky_dir(dir) == 0);
    CHECK(lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 01777);

    CHECK(chmod(dir, 0755) == 0);
    CHECK(base_sticky_dir(dir) == 0);
    CHECK(lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 01777);

    snprintf(linkp, sizeof linkp, "%s/x11-link", root);
    CHECK(symlink(dir, linkp) == 0);
    CHECK(base_sticky_dir(linkp) < 0);

    snprintf(regp, sizeof regp, "%s/x11-file", root);
    int fd = open(regp, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && close(fd) == 0);
    CHECK(base_sticky_dir(regp) < 0);
    puts("PASS base_sticky_dir: creates 01777, repairs 0755, rejects symlinks and files");
}

static void put_file(const char *name, const char *text)
{
    int fd = open(name, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    CHECK(fd >= 0 && base_write_all(fd, text, strlen(text), 0) == 0 && close(fd) == 0);
}

static int has_text(const char *name, const char *text)
{
    char buf[64];
    return base_read_text(name, buf, sizeof buf) == (ssize_t)strlen(text) && !strcmp(buf, text);
}

static int save_text(struct base_save *s, const char *text)
{
    int fd = base_save_open(s, 0666);
    return fd < 0 || base_write_all(fd, text, strlen(text), 0) < 0 ? -1 : base_save_commit(s);
}

/* A drive without exclusive renames, without links too, or one where another program takes the name first. */
static int no_exclusive_rename, no_links;
static const char *taken_first;
int __real_renameat2(int, const char *, int, const char *, unsigned);
int __wrap_renameat2(int fromdir, const char *from, int todir, const char *to, unsigned flags);
int __wrap_renameat2(int fromdir, const char *from, int todir, const char *to, unsigned flags)
{
    if (taken_first) put_file(taken_first, "theirs");
    if (no_exclusive_rename && flags) { errno = EINVAL; return -1; }
    return __real_renameat2(fromdir, from, todir, to, flags);
}
int __real_linkat(int, const char *, int, const char *, int);
int __wrap_linkat(int fromdir, const char *from, int todir, const char *to, int flags);
int __wrap_linkat(int fromdir, const char *from, int todir, const char *to, int flags)
{
    if (no_links) { errno = EPERM; return -1; }
    return __real_linkat(fromdir, from, todir, to, flags);
}

/* The present directory has only these names: nothing hidden is left behind. */
static int entries(void)
{
    int n = 0;
    DIR *d = opendir(".");
    CHECK(d);
    for (struct dirent *e; (e = readdir(d));) n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
    closedir(d);
    return n;
}

static void test_save(const char *root)
{
    char dir[512];
    struct base_save s;
    struct stat st;
    int back = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC), as_root = geteuid() == 0;
    snprintf(dir, sizeof dir, "%s/save", root);
    /* As root the steps are the user's: relative names, for the fixture's parents are root's. */
    CHECK(back >= 0 && mkdir(dir, 0755) == 0 && (!as_root || chown(dir, 1000, 1000) == 0) && chdir(dir) == 0);
    mode_t mask = umask(027);

    CHECK(base_save_pin(&s, "new") == 0 && !s.exists && save_text(&s, "one") == 0);
    base_save_close(&s);
    base_save_close(&s);
    CHECK(has_text("new", "one") && stat("new", &st) == 0 && (st.st_mode & 07777) == 0640 && entries() == 1);
    CHECK(!as_root || st.st_uid == 1000);

    CHECK(chmod("new", 04604) == 0 && base_save_pin(&s, "new") == 0 && s.exists && save_text(&s, "two") == 0);
    CHECK(stat("new", &st) == 0 && s.old.st_ino == st.st_ino && s.old.st_ctim.tv_nsec == st.st_ctim.tv_nsec);
    base_save_close(&s);
    CHECK(has_text("new", "two") && (st.st_mode & 07777) == 0604 && entries() == 1);

    /* Given up, or the program of another person was quicker: what is there stays. */
    CHECK(base_save_pin(&s, "new") == 0 && base_save_open(&s, 0666) >= 0 && entries() == 2);
    base_save_close(&s);
    CHECK(has_text("new", "two") && entries() == 1);
    CHECK(base_save_pin(&s, "other") == 0 && !s.exists);
    put_file("other", "theirs");
    CHECK(save_text(&s, "ours") < 0 && errno == EEXIST);
    base_save_close(&s);
    CHECK(has_text("other", "theirs") && entries() == 2);
    CHECK(!as_root || chown("other", 1000, 1000) == 0);
    CHECK(base_save_pin(&s, "other") == 0 && s.exists);
    put_file("other", "changed");
    CHECK(save_text(&s, "ours") < 0 && errno == ESTALE);
    base_save_close(&s);
    CHECK(has_text("other", "changed") && entries() == 2);
    /* One that has gone meanwhile is no obstacle. */
    CHECK(base_save_pin(&s, "other") == 0 && s.exists && unlink("other") == 0 && save_text(&s, "again") == 0);
    base_save_close(&s);
    CHECK(has_text("other", "again") && entries() == 2);

    /* A name that appears between the last look and the step that takes it is never replaced. */
    for (int drive = 0; drive < 3; drive++) {
        no_exclusive_rename = drive > 0;
        no_links = drive > 1;
        CHECK(base_save_pin(&s, "drive") == 0 && !s.exists && save_text(&s, "whole") == 0);
        base_save_close(&s);
        CHECK(has_text("drive", "whole") && stat("drive", &st) == 0 && st.st_nlink == 1 && (st.st_mode & 0777) == 0640);
        CHECK(entries() == 3 && unlink("drive") == 0);
        taken_first = "drive";
        CHECK(base_save_pin(&s, "drive") == 0 && save_text(&s, "ours") < 0 && errno == EEXIST);
        taken_first = NULL;
        base_save_close(&s);
        CHECK(has_text("drive", "theirs") && entries() == 3 && unlink("drive") == 0);
    }
    no_exclusive_rename = no_links = 0;
    /* The access list goes with the file: the group bits of its mode are only the list's mask. */
    const struct { uint32_t version; struct { uint16_t tag, perm; uint32_t id; } entry[5]; } acl =
        { 2, { { 1, 6, ~0u }, { 2, 4, 12345 }, { 4, 0, ~0u }, { 16, 4, ~0u }, { 32, 0, ~0u } } };
    char kept[sizeof acl + 8];
    if (setxattr("other", "system.posix_acl_access", &acl, sizeof acl, 0) == 0) {
        CHECK(base_save_pin(&s, "other") == 0 && save_text(&s, "listed") == 0);
        base_save_close(&s);
        CHECK(getxattr("other", "system.posix_acl_access", kept, sizeof kept) == (ssize_t)sizeof acl &&
              !memcmp(kept, &acl, sizeof acl) && has_text("other", "listed"));
        /* One that a file saved into this directory would have, but the file replaced has not. */
        CHECK(removexattr("other", "system.posix_acl_access") == 0 && chmod("other", 0640) == 0 &&
              setxattr(".", "system.posix_acl_default", &acl, sizeof acl, 0) == 0);
        CHECK(base_save_pin(&s, "other") == 0 && save_text(&s, "plain") == 0);
        base_save_close(&s);
        CHECK(getxattr("other", "system.posix_acl_access", kept, sizeof kept) < 0 && errno == ENODATA &&
              stat("other", &st) == 0 && (st.st_mode & 07777) == 0640 && removexattr(".", "system.posix_acl_default") == 0);
    } else printf("SKIP base_save: the access list (this file system has none: %s)\n", strerror(errno));

    /* In a directory that takes no new file, theirs is written in place, shorter or longer. */
    CHECK(mkdir("shut", 0755) == 0);
    put_file("shut/file", "the old text");
    CHECK((!as_root || (chown("shut", 1000, 1000) == 0 && chown("shut/file", 1000, 1000) == 0)) && chmod("shut", 0555) == 0);
    for (int i = 0; i < 2; i++) {
        const char *text = i ? "a text longer than the old one" : "short";
        struct stat old;
        CHECK(stat("shut/file", &old) == 0 && base_save_pin(&s, "shut/file") == 0 && save_text(&s, text) == 0);
        base_save_close(&s);
        CHECK(has_text("shut/file", text) && stat("shut/file", &st) == 0 && st.st_ino == old.st_ino &&
              st.st_mode == old.st_mode);
    }
    CHECK(base_save_pin(&s, "shut/file") == 0 && base_save_open(&s, 0666) >= 0);
    put_file("shut/file", "theirs");
    CHECK(base_save_commit(&s) < 0 && errno == ESTALE && has_text("shut/file", "theirs"));
    base_save_close(&s);
    CHECK(base_save_pin(&s, "shut/none") == 0 && base_save_open(&s, 0666) < 0 && errno == EACCES);
    base_save_close(&s);
    CHECK(chmod("shut", 0755) == 0);

    CHECK(symlink("new", "link") == 0 && base_save_pin(&s, "link") < 0 && errno == ELOOP && s.dir < 0);
    CHECK(mkfifo("fifo", 0666) == 0 && base_save_pin(&s, "fifo") < 0 && errno == EINVAL);
    CHECK(mkdir("folder", 0755) == 0 && base_save_pin(&s, "folder") < 0 && errno == EISDIR);
    CHECK(base_save_pin(&s, "none/file") < 0 && errno == ENOENT);
    CHECK(base_save_pin(&s, "folder/") < 0 && errno == EINVAL && base_save_pin(&s, "..") < 0 && errno == EINVAL);
    CHECK(chmod("new", 0444) == 0 && base_save_pin(&s, "new") < 0 && errno == EACCES && has_text("new", "two"));

    umask(mask);
    CHECK(fchdir(back) == 0 && close(back) == 0);
    puts("PASS base_save: whole or not at all, the pinned file only, no name taken meanwhile replaced on any drive, links, FIFOs and read-only files refused, nothing left behind");
}

static void test_child_dispose(void)
{
    char *const argv[] = { "sleep", "1000", NULL };
    const struct base_child_spec spec = { .path = "/usr/bin/sleep", .argv = argv,
                                          .flags = BASE_CHILD_SESSION | BASE_CHILD_DEFAULT_NULL };
    struct base_child c;
    CHECK(base_child_start(&c, &spec) == 0 && c.pid > 0);
    pid_t pid = c.pid;
    base_child_dispose(&c);
    CHECK(c.pid == 0 && c.phase == BC_DONE);
    base_child_dispose(&c);
    /* Reaped by its thread or, when this is quicker, here: ended either way. */
    int status = 0;
    pid_t done = waitpid(pid, &status, 0);
    CHECK((done == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) || (done < 0 && errno == ECHILD));
    puts("PASS base_child_dispose: the child is killed and reaped, the program does not wait");
}

int main(int argc, char **argv)
{
    if (argc != 2 || mkdir(argv[1], 0700) != 0) {
        fprintf(stderr, "usage: test-base-helpers NEW_DIRECTORY\n");
        return 2;
    }
    test_text();
    test_grow_append();
    test_names();
    test_unicode();
    test_conf_buf();
    test_write_atomic(argv[1]);
    test_sticky_dir(argv[1]);
    test_save(argv[1]);
    test_child_dispose();
    test_events(argv[1]);
    test_inotify_budget(argv[1]);
    test_presets(argv[1]);
    test_bound_cgroup(argv[1]);
    test_listen(argv[1]);
    test_ui();
    test_ui_edit();
    test_ui_list();
    test_ui_commands();
    test_ui_log(argv[1]);
    test_ui_form_fields();
    test_ui_scrollbar();
    test_sys_supersets(argv[1]);
    puts("ALL PASSED");
    return 0;
}
