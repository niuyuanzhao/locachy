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
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"

uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
void screen_cursor(int shape) { (void)shape; }
void key_close_kept(void) {}
int keys_modifiers(void) { return 0; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* What the helpers call elsewhere in the base, as doubles. */
void say(const char *fmt, ...) { (void)fmt; }
const char *base_tr(const char *msgid) { return strcmp(msgid, "running") == 0 ? "RUNNING" : msgid; }
int screen_char_cells(uint32_t cp) { return base_unicode_char_cells(cp); }
int screen_cols(void) { return 80; }
int screen_rows(void) { return 25; }
void screen_fill(int c, int r, int w, int h, uint32_t rgb) { (void)c; (void)r; (void)w; (void)h; (void)rgb; }
void screen_text(int c, int r, const char *s, uint32_t fg, uint32_t bg) { (void)c; (void)r; (void)s; (void)fg; (void)bg; }
void screen_flush(void) {}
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
    snprintf(copied, sizeof copied, "%.*s", (int)size, (const char *)text);
    return 0;
}
static void copy_hook(const char *text, int cut)
{
    (void)cut;
    if (!text) { refused++; return; }
    copies++;
    snprintf(copied, sizeof copied, "%s", text);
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
    close(in);
    puts("PASS base_inotify_name_changed: only its name, then drained");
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

static int titles(int i) { return i == 0 || i == 5; }

static void test_ui(void)
{
    char out[64];
    ui_fit(out, sizeof out, "short", 10, 0); CHECK(!strcmp(out, "short"));
    ui_fit(out, sizeof out, "short", 8, 1); CHECK(!strcmp(out, "short   "));
    ui_fit(out, sizeof out, "a longer name", 6, 0); CHECK(!strcmp(out, "a lon\xe2\x80\xa6"));
    ui_fit(out, sizeof out, "\xe4\xb8\xad\xe6\x96\x87\xe5\xad\x97", 4, 1); /* never half a wide character */
    CHECK(!strcmp(out, "\xe4\xb8\xad\xe2\x80\xa6 "));
    ui_fit(out, sizeof out, "abc", 0, 1); CHECK(!out[0]);
    ui_fit(out, 6, "abcdefgh", 10, 0); CHECK(strlen(out) < 6);
    puts("PASS ui_fit: cut with an ellipsis on a character, padded when asked");

    char t[16] = "ab";
    size_t pos = 2;
    int all = 0;
    CHECK(ui_line_edit_key('c', 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && !strcmp(t, "abc") && pos == 3);
    CHECK(ui_line_edit_key(K_TEXT, 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && !strcmp(t, "abc\xe4\xb8\xad") && pos == 6);
    CHECK(ui_line_edit_key(K_LEFT, 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && pos == 3);
    CHECK(ui_line_edit_key(K_DEL, 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && !strcmp(t, "abc"));
    CHECK(ui_line_edit_key('\b', 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && !strcmp(t, "ab") && pos == 2);
    CHECK(ui_line_edit_key(K_BOL, 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && pos == 0);
    CHECK(ui_line_edit_key(11, KEYS_CTRL, t, sizeof t, &pos, &all, 0, NULL) == 1 && !t[0]); /* Ctrl+K */
    snprintf(t, sizeof t, "/usr/lib x"); pos = 8;
    CHECK(ui_line_edit_key(23, KEYS_CTRL, t, sizeof t, &pos, &all, UI_LINE_SLASH_WORD, NULL) == 1 && !strcmp(t, "/usr/ x"));
    pos = 5;
    CHECK(ui_line_edit_key(23, KEYS_CTRL, t, sizeof t, &pos, &all, 0, NULL) == 1 && !strcmp(t, " x") && pos == 0);
    snprintf(t, sizeof t, "secret");
    pos = 6;
    CHECK(ui_line_edit_key(1, KEYS_CTRL, t, sizeof t, &pos, &all, 0, NULL) == 1 && all == 1);
    CHECK(ui_line_edit_key(3, KEYS_CTRL, t, sizeof t, &pos, &all, UI_LINE_HIDDEN, copy_hook) == 1 && refused == 1 && !copies);
    CHECK(ui_line_edit_key(24, KEYS_CTRL, t, sizeof t, &pos, &all, 0, copy_hook) == 1 && copies == 1 &&
          !strcmp(copied, "secret") && !t[0] && !all);
    snprintf(clip[0], sizeof clip[0], "a\"b\nc");
    CHECK(ui_line_edit_key(22, KEYS_CTRL, t, sizeof t, &pos, &all, UI_LINE_NO_QUOTE, NULL) == 1 && !strcmp(t, "abc"));
    CHECK(ui_line_edit_key('"', 0, t, sizeof t, &pos, &all, UI_LINE_NO_QUOTE, NULL) == 0 && !strcmp(t, "abc"));
    snprintf(clip[1], sizeof clip[1], "P");
    mouse = (struct pointer_event){ .button = BTN_MIDDLE, .pressed = 1 };
    CHECK(ui_line_edit_key(K_POINTER, 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && !strcmp(t, "abcP"));
    CHECK(ui_line_edit_key(1, KEYS_CTRL, t, sizeof t, &pos, &all, 0, NULL) == 1 && all);
    CHECK(ui_line_edit_key('z', 0, t, sizeof t, &pos, &all, 0, NULL) == 1 && !strcmp(t, "z") && !all);
    CHECK(ui_line_edit_key(K_F1, 0, t, sizeof t, &pos, &all, 0, NULL) == 0);
    snprintf(t, sizeof t, "123456789012345"); pos = 15;
    CHECK(ui_line_edit_key('x', 0, t, sizeof t, &pos, &all, 0, NULL) == 0 && strlen(t) == 15); /* full */
    puts("PASS ui_line_edit_key: characters, words, selection, copy/cut hook and password refusal, pastes");

    snprintf(clip[0], sizeof clip[0], "xyz");
    char small[4] = "";
    pos = 0;
    ui_paste_line(small, sizeof small, &pos, 0, NULL);
    CHECK(!strcmp(small, "xyz") && pos == 3);
    puts("PASS ui_paste_line: control characters and forbidden ones dropped, bounded");

    int scroll = 0;
    ui_scroll_to_entry(6, 20, 5, &scroll, titles); CHECK(scroll == 2);
    ui_scroll_to_entry(6, 20, 5, &scroll, titles); CHECK(scroll == 2);
    scroll = 10;
    ui_scroll_to_entry(6, 20, 5, &scroll, titles); CHECK(scroll == 5); /* its title (5) too */
    ui_scroll_to_entry(-1, 3, 5, &scroll, NULL); CHECK(scroll == 0);
    scroll = 40;
    ui_scroll_to_entry(-1, 20, 5, &scroll, NULL); CHECK(scroll == 15);
    puts("PASS ui_scroll_to_entry: in view with its title, clamped");
}

int main(int argc, char **argv)
{
    if (argc != 2 || mkdir(argv[1], 0700) != 0) {
        fprintf(stderr, "usage: test-base-helpers NEW_DIRECTORY\n");
        return 2;
    }
    test_text();
    test_names();
    test_unicode();
    test_conf_buf();
    test_write_atomic(argv[1]);
    test_events(argv[1]);
    test_listen(argv[1]);
    test_ui();
    puts("ALL PASSED");
    return 0;
}
