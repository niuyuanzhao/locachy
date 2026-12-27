/* Pointer handover on the real control parser: one FD per packet with the
 * path libinput opens it by, never counted as a keyboard, and all copies
 * closed on release. Synthetic pipe
 * descriptors only; no physical device or process 1 is contacted. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* The handover's receivers are this test's stand-ins: control.c calls these
 * names, and the library's own pointer, keys and screen code stays apart. */
#define pointer_resume test_pointer_resume
#define pointer_take test_pointer_take
#define pointer_release test_pointer_release
#define pointer_retry test_pointer_retry
#define pointer_remove test_pointer_remove
#define keys_update test_keys_update
#define keys_take test_keys_take
#define keys_release test_keys_release
#define screen_take test_screen_take
#define screen_take_view test_screen_take_view
#define screen_release test_screen_release
#include "../base/control.c"
#include <assert.h>
#include <errno.h>

static int taken_pointer = -1, keyboard_fd = -1, resumes, released, takes, unusable, views;
void pointer_resume(void) { resumes++; }
int pointer_take(int fd, const char *path)
{ assert(taken_pointer == -1 && strcmp(path, "/dev/input/event5") == 0); taken_pointer = fd; return 0; }
void pointer_release(void) { if (taken_pointer >= 0) close(taken_pointer); taken_pointer = -1; released++; }
void pointer_retry(void) {}
void pointer_remove(const char *path) { (void)path; abort(); }
void keys_update(const int *fds, int count) { (void)fds; (void)count; abort(); }
void keys_take(const int *fds, int count) { assert(count == 1); if (keyboard_fd >= 0) close(keyboard_fd); keyboard_fd = fds[0]; }
void keys_release(void) { close(keyboard_fd); keyboard_fd = -1; }
int screen_take(int fd) { close(fd); takes++; return !unusable || unusable-- == 0; }
int screen_take_view(const char *name, int memfd, int eventfd, uint32_t w, uint32_t h, double scale)
{
    assert(strcmp(name, "view") == 0 && w == 1280 && h == 720 && scale == 1.5 && memfd != eventfd);
    assert(close(memfd) == 0 && close(eventfd) == 0);
    views++;
    return 1;
}
void screen_release(void) { released++; }

int main(void)
{
    int pair[2], data[2], fds[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
    assert(pipe(data) == 0);
    char ctl_text[16]; /* process 1 hands the descriptor over this way */
    snprintf(ctl_text, sizeof ctl_text, "%d", pair[0]);
    assert(setenv("LOCACHY_CONTROL", ctl_text, 1) == 0);
    fds[0] = data[0]; fds[1] = data[1];
    assert(control_send(pair[1], "take", 4, fds, 2) == 0);
    assert(control_service(NULL, 0, NULL) == 1 && takes == 1 && resumes == 1 && keyboard_fd >= 0);
    assert(control_send(pair[1], "pointer\0/dev/input/event5", 25, &data[0], 1) == 0);
    assert(control_service(NULL, 0, NULL) == 1 && taken_pointer >= 0 && taken_pointer != keyboard_fd);
    int old_pointer = taken_pointer, old_keyboard = keyboard_fd;
    assert(control_send(pair[1], "release", 7, NULL, 0) == 0);
    assert(control_service(NULL, 0, NULL) == 1 && released == 2);
    assert(fcntl(old_pointer, F_GETFD) < 0 && errno == EBADF);
    assert(fcntl(old_keyboard, F_GETFD) < 0 && errno == EBADF);
    char message[32]; int n;
    assert(control_recv(pair[1], message, sizeof message, fds, &n) == 8 && n == 0 && strcmp(message, "released") == 0);
    /* A view's screen instead of a lease: its two descriptors, then the keyboards as "take" has them. */
    static const char view[] = "take-view\0" "1280\0" "720\0" "1500\0" "view";
    const int given[3] = { data[0], data[1], data[0] };
    control_shown();
    assert(control_send(pair[1], view, sizeof view - 1, given, 3) == 0);
    assert(control_service(NULL, 0, NULL) == 1 && views == 1 && takes == 1 && resumes == 2);
    assert(keyboard_fd >= 0 && control_shown() == 1);
    keys_release();
    puts("PASS a view's screen comes with its size, scale and name, the keyboards after its two descriptors");
    /* A program that starts while its first lease is taken back before it came to use it: it waits for the next. */
    control_shown();
    takes = 0;
    unusable = 2;
    for (int i = 0; i < 3; i++) assert(control_send(pair[1], "take", 4, data, 2) == 0);
    control_wait_take();
    assert(takes == 3 && !unusable && control_shown() == 1 && !control_shown());
    keys_release();
    puts("PASS a take that shows nothing is no take: a starting program waits for the next, a running one is not told to draw");
    close(data[0]); close(data[1]); close(pair[0]); close(pair[1]);
    puts("PASS screen/keyboard and optional pointer packets remain separate, release closes all frontend input");
    puts("ALL PASSED");
    return 0;
}
