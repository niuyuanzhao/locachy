/* Local clipboard API: a private daemon, no display, no user content. Also
 * the text MIME ranking and clipboard_set over a terminal, with a stand-in
 * tty backend in front of the real service. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "clipboard.h"
#include "file-io.h"

static void text_is(const char *text, size_t size, int primary)
{
    int fd;
    size_t got;
    assert(clipboard_get(primary, &fd, &got) == CLIPBOARD_OK && got == size && fd >= 0);
    assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    int required = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    int seals = fcntl(fd, F_GET_SEALS);
    assert(seals >= 0 && (seals & required) == required);
    char *buf = malloc(size + 1);
    assert(buf && pread(fd, buf, size, 0) == (ssize_t)size && memcmp(buf, text, size) == 0);
    close(fd); free(buf);
}

/* The terminal as clipboard.c sees it (tty-backend.h declares these weak):
 * whether it is active, and what tty_backend_clipboard_set answers by its
 * contract: 0 all sent, 1 cut to the terminal's limit, -1 no terminal. */
static int tty_on, tty_answer, tty_calls;
static char tty_got[64];
static size_t tty_len;
int tty_backend_active(void) { return tty_on; }
int tty_backend_clipboard_set(const char *text, size_t len)
{
    tty_calls++;
    tty_len = len;
    memcpy(tty_got, text, len < sizeof tty_got ? len : sizeof tty_got);
    return tty_answer;
}

static void ranks(void)
{
    static const char *const names[] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT" };
    for (int i = 0; i < 4; i++) {
        assert(clipboard_text_mimes[i] && strcmp(clipboard_text_mimes[i], names[i]) == 0 &&
               clipboard_text_mime_rank(names[i]) == i);
    }
    assert(clipboard_text_mimes[4] == NULL);
    assert(clipboard_text_mime_rank("text/plain;charset=UTF-8") == 0 &&
           clipboard_text_mime_rank("TEXT/PLAIN;CHARSET=UTF-8") == 0 &&
           clipboard_text_mime_rank("Text/Plain") == 2 && clipboard_text_mime_rank("utf8_string") == 1);
    assert(clipboard_text_mime_rank("text/plain;charset=iso-8859-1") == -1 &&
           clipboard_text_mime_rank("text/html") == -1 && clipboard_text_mime_rank("text/uri-list") == -1 &&
           clipboard_text_mime_rank("image/png") == -1 && clipboard_text_mime_rank("TEXTS") == -1 &&
           clipboard_text_mime_rank("") == -1 && clipboard_text_mime_rank(NULL) == -1);
    puts("PASS text MIME ranks: list order, charset and type matched case-insensitively, other types -1");
}

/* clipboard_set over a terminal, against the running service. */
static void terminal(const char *socket_path)
{
    tty_on = 1;
    tty_answer = 0;
    tty_calls = 0;
    assert(clipboard_set(0, "terminal copy", 13) == CLIPBOARD_OK);
    assert(tty_calls == 1 && tty_len == 13 && memcmp(tty_got, "terminal copy", 13) == 0);
    text_is("terminal copy", 13, 0);
    puts("PASS over a terminal the regular selection reaches the terminal (OSC 52) and the host service");

    assert(clipboard_set(1, "mouse selection", 15) == CLIPBOARD_OK && tty_calls == 1);
    text_is("mouse selection", 15, 1);
    text_is("terminal copy", 13, 0);
    puts("PASS over a terminal the primary selection is not sent to the terminal, only to the host service");

    tty_answer = 1;
    assert(clipboard_set(0, "long copy", 9) == CLIPBOARD_TRUNCATED && tty_calls == 2);
    text_is("long copy", 9, 0);
    puts("PASS a copy the terminal cut short is TRUNCATED; the host service has all of it");

    tty_answer = -1;
    assert(clipboard_set(0, "no terminal", 11) == CLIPBOARD_FAILED && tty_calls == 3);
    text_is("no terminal", 11, 0);
    puts("PASS a terminal write that fails is FAILED; the host service still takes the text");

    /* The service refuses more than its --limit: a real failure of it. */
    tty_answer = 0;
    char *large = calloc(1048577, 1);
    assert(large && clipboard_set(0, large, 1048577) == CLIPBOARD_TERMINAL_ONLY && tty_calls == 4);
    tty_answer = 1;
    assert(clipboard_set(0, large, 1048577) == CLIPBOARD_FAILED && tty_calls == 5);
    free(large);
    text_is("no terminal", 11, 0);
    assert(setenv("LOCACHY_CLIPBOARD_SOCKET", "/nonexistent/clipboard.sock", 1) == 0);
    tty_answer = 0;
    assert(clipboard_set(0, "no service", 10) == CLIPBOARD_TERMINAL_ONLY && tty_calls == 6);
    assert(clipboard_set(1, "no service", 10) == CLIPBOARD_FAILED && tty_calls == 6);
    assert(setenv("LOCACHY_CLIPBOARD_SOCKET", socket_path, 1) == 0);
    text_is("no terminal", 11, 0);
    puts("PASS a copy the terminal took but the host service did not is TERMINAL_ONLY; cut and refused is FAILED");

    const char *failed = clipboard_error(CLIPBOARD_FAILED), *cut = clipboard_error(CLIPBOARD_TRUNCATED),
               *only = clipboard_error(CLIPBOARD_TERMINAL_ONLY);
    assert(strcmp(cut, failed) != 0 && strcmp(only, failed) != 0 && strcmp(cut, only) != 0 &&
           strstr(cut, "terminal") && strstr(only, "terminal"));
    puts("PASS TRUNCATED and TERMINAL_ONLY have their own messages, apart from a failure");
    tty_on = 0;
}

static void file_io(void)
{
    const char *paths[] = { "/tmp/a b 中.txt", "/tmp/line\nwith%#?" };
    const char uris[] = "file:///tmp/a%20b%20%E4%B8%AD.txt\r\nfile:///tmp/line%0Awith%25%23%3F\r\n";
    size_t size;
    char *encoded = clipboard_uri_list(paths, 2, &size);
    assert(encoded && size == sizeof uris - 1 && !memcmp(encoded, uris, size));
    free(encoded);
    for (int cut = 0; cut <= 1; cut++) {
        uint64_t revision = 0;
        assert(clipboard_set_files_tracked(paths, 2, cut, &revision) == CLIPBOARD_OK && revision);
        assert(clipboard_has_files() && clipboard_files_revision() == revision);
        struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_GET_FILES };
        int fd = -1;
        assert(clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS) == CLIPBOARD_OK && fd >= 0 &&
               m.selection == CLIPBOARD_FILE_GNOME);
        char gnome[256];
        assert(m.length < sizeof gnome && pread(fd, gnome, m.length, 0) == (ssize_t)m.length);
        assert((fcntl(fd, F_GET_SEALS) & F_SEAL_WRITE) && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
        close(fd);
        gnome[m.length] = '\0';
        assert(!strcmp(gnome, cut ? "cut\nfile:///tmp/a%20b%20%E4%B8%AD.txt\nfile:///tmp/line%0Awith%25%23%3F\n" :
                                  "copy\nfile:///tmp/a%20b%20%E4%B8%AD.txt\nfile:///tmp/line%0Awith%25%23%3F\n"));
        encoded = clipboard_gnome_to_uris(gnome, (size_t)m.length, &size);
        assert(encoded && size == sizeof uris - 1 && !memcmp(encoded, uris, size));
        free(encoded);
        char **got;
        size_t count;
        int got_cut;
        assert(clipboard_get_files_tracked(&got, &count, &got_cut, NULL) == CLIPBOARD_OK && count == 2 && got_cut == cut);
        for (size_t i = 0; i < count; i++) { assert(!strcmp(got[i], paths[i])); free(got[i]); }
        free(got);
    }
    uint64_t revision = clipboard_files_revision();
    assert(clipboard_set(1, "primary", 7) == CLIPBOARD_OK && clipboard_files_revision() == revision);
    const char *malformed[] = { "copy\nfile://remote/tmp/x\n", "cut\nfile:///tmp/%00x\n",
                                "copy\nfile:///tmp/%Q0\n", "remove\nfile:///tmp/x\n" };
    for (size_t i = 0; i < sizeof malformed / sizeof *malformed; i++) {
        struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_SET_FILES,
                                       .length = strlen(malformed[i]) };
        int data = base_memfd_sealed("malformed-files", m.length, malformed[i]);
        assert(data >= 0);
        int fd = data;
        assert(clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS) == CLIPBOARD_FAILED && fd == -1);
        close(data);
        assert(clipboard_files_revision() == revision && clipboard_has_files());
    }
    assert(clipboard_published_wayland() != CLIPBOARD_OK);
    int fd;
    assert(clipboard_get(0, &fd, &size) == CLIPBOARD_NO_TEXT && fd == -1);
    puts("PASS sealed file IPC stores exact URI and GNOME copy/cut formats, rejects malformed lists and never confirms offline publication");
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    ranks();
    char socket_path[512];
    snprintf(socket_path, sizeof socket_path, "%s/ipc.sock", argv[2]);
    assert(setenv("LOCACHY_CLIPBOARD_SOCKET", socket_path, 1) == 0);
    /* Keep this pathname within sockaddr_un even when the runner's output directory is deep. */
    char wayland_dir[] = "/tmp/locachy-clipboard-test.XXXXXX";
    assert(mkdtemp(wayland_dir));
    struct sockaddr_un wayland = { .sun_family = AF_UNIX };
    snprintf(wayland.sun_path, sizeof wayland.sun_path, "%s/display", wayland_dir);
    assert(unsetenv("XDG_RUNTIME_DIR") == 0);
    assert(setenv("WAYLAND_DISPLAY", wayland.sun_path, 1) == 0);
    pid_t pid = fork();
    if (!pid) { execl(argv[1], argv[1], "--limit", "1048576", (char *)NULL); _exit(127); }
    assert(pid > 0);
    struct stat st;
    for (int i = 0; i < 100 && stat(socket_path, &st) < 0; i++) usleep(10000);
    int ready = 0;
    for (int i = 0; i < 100; i++) {
        if (stat(socket_path, &st) == 0 && (st.st_mode & 0777) == 0600) { ready = 1; break; }
        usleep(10000);
    }
    assert(ready);
    int fd;
    size_t size;
    assert(clipboard_get(0, &fd, &size) == CLIPBOARD_EMPTY);
    const char text[] = "中文 🌍\n";
    assert(clipboard_set(0, text, sizeof text - 1) == CLIPBOARD_OK);
    text_is(text, sizeof text - 1, 0);
    /* Consecutive raw reads without lseek must each get an independent OFD at offset 0. */
    for (int pass = 0; pass < 2; pass++) {
        int rfd = -1;
        size_t rsize = 0;
        char rbuf[64] = { 0 };
        assert(clipboard_get(0, &rfd, &rsize) == CLIPBOARD_OK && rfd >= 0 && rsize == sizeof text - 1);
        assert(read(rfd, rbuf, sizeof rbuf) == (ssize_t)(sizeof text - 1) && !memcmp(rbuf, text, sizeof text - 1));
        close(rfd);
    }
    puts("PASS consecutive CLIPBOARD_GET calls receive independent read-only OFDs at offset 0");
    assert(clipboard_set(1, "primary", 7) == CLIPBOARD_OK);
    text_is(text, sizeof text - 1, 0);
    text_is("primary", 7, 1);
    assert(clipboard_set(0, "", 0) == CLIPBOARD_OK);
    text_is("", 0, 0);
    uint64_t token;
    assert(clipboard_sync(&token) == CLIPBOARD_OK && clipboard_check(token) == CLIPBOARD_OK);
    assert(clipboard_set(0, text, sizeof text - 1) == CLIPBOARD_OK);
    assert(clipboard_check(token) == CLIPBOARD_BUSY);
    struct clipboard_message restore = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_RESTORE,
                                         .generation = token };
    fd = -1;
    assert(clipboard_request(&restore, &fd, CLIPBOARD_TIMEOUT_MS) == CLIPBOARD_OK && fd == -1);
    text_is("", 0, 0);
    text_is("primary", 7, 1);
    assert(clipboard_request(&restore, &fd, CLIPBOARD_TIMEOUT_MS) == CLIPBOARD_FAILED && fd == -1);
    puts("PASS restore recovers the held snapshot once and leaves the other selection intact");
    assert(clipboard_set(0, text, sizeof text - 1) == CLIPBOARD_OK);
    assert(clipboard_clear(0) == CLIPBOARD_OK);
    assert(clipboard_get(0, &fd, &size) == CLIPBOARD_EMPTY);
    puts("PASS private root-only socket, UTF-8, empty text, clear, independent primary and generation check");
    char *large = calloc(1048577, 1);
    assert(large && clipboard_set(0, large, 1048577) == CLIPBOARD_FAILED);
    free(large);
    assert(clipboard_set(0, "recovered", 9) == CLIPBOARD_OK);
    text_is("recovered", 9, 0);
    puts("PASS oversized input is rejected without poisoning the local service");
    file_io();
    terminal(socket_path);

    /* Create the absolute Wayland endpoint after the service has gone offline. */
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&wayland, sizeof wayland) == 0 &&
           listen(listener, 1) == 0);
    struct pollfd watching = { .fd = listener, .events = POLLIN };
    assert(poll(&watching, 1, 3000) == 1 && (watching.revents & POLLIN));
    int peer = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    assert(peer >= 0);
    close(peer);
    close(listener);
    assert(unlink(wayland.sun_path) == 0 && rmdir(wayland_dir) == 0);
    text_is("no terminal", 11, 0);
    puts("PASS offline IPC survives a late absolute Wayland socket and disconnect");

    assert(kill(pid, SIGTERM) == 0);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(access(socket_path, F_OK) < 0);
    puts("ALL PASSED");
    return 0;
}
