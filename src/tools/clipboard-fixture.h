/* The clipboard service as a fixture, for a test that links the real
 * base/clipboard.c: a socket at DIR/clipboard (LOCACHY_CLIPBOARD_SOCKET)
 * answered by a thread in clipboard.h's protocol. The text a set carries
 * lands in clipboard_fixture_text[selection]; every other request fails. */
#ifndef LOCACHY_CLIPBOARD_FIXTURE_H
#define LOCACHY_CLIPBOARD_FIXTURE_H

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "clipboard.h"

static char clipboard_fixture_text[CLIPBOARD_SELECTIONS][4096];

static void *clipboard_fixture_serve(void *arg)
{
    int listener = (int)(intptr_t)arg;
    for (;;) {
        int c = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) {
            if (errno == EINTR) continue;
            return NULL;
        }
        struct clipboard_message m;
        char space[CMSG_SPACE(sizeof(int))];
        struct iovec iov = { .iov_base = &m, .iov_len = sizeof m };
        struct msghdr h = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = space, .msg_controllen = sizeof space };
        int data = -1;
        ssize_t n = recvmsg(c, &h, MSG_CMSG_CLOEXEC);
        for (struct cmsghdr *x = n > 0 ? CMSG_FIRSTHDR(&h) : NULL; x; x = CMSG_NXTHDR(&h, x)) {
            if (x->cmsg_level == SOL_SOCKET && x->cmsg_type == SCM_RIGHTS) memcpy(&data, CMSG_DATA(x), sizeof data);
        }
        int ok = n == (ssize_t)sizeof m && m.version == CLIPBOARD_VERSION && m.operation == CLIPBOARD_SET &&
                 m.selection < CLIPBOARD_SELECTIONS && data >= 0;
        if (ok) {
            char *to = clipboard_fixture_text[m.selection];
            ssize_t got = pread(data, to, sizeof clipboard_fixture_text[0] - 1, 0);
            to[got > 0 ? got : 0] = '\0';
        }
        if (data >= 0) close(data);
        if (n == (ssize_t)sizeof m) {
            m.version = CLIPBOARD_VERSION;
            m.status = ok ? CLIPBOARD_OK : CLIPBOARD_FAILED;
            m.length = 0;
            (void)!send(c, &m, sizeof m, MSG_NOSIGNAL);
        }
        close(c);
    }
}

/* The service at dir/clipboard, from now on; LOCACHY_CLIPBOARD_SOCKET names it. */
static void clipboard_fixture_start(const char *dir)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int n = snprintf(a.sun_path, sizeof a.sun_path, "%s/clipboard", dir);
    assert(n > 0 && (size_t)n < sizeof a.sun_path);
    unlink(a.sun_path);
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&a, sizeof a) == 0 && listen(listener, 8) == 0);
    pthread_t t;
    assert(pthread_create(&t, NULL, clipboard_fixture_serve, (void *)(intptr_t)listener) == 0);
    assert(pthread_detach(t) == 0 && setenv("LOCACHY_CLIPBOARD_SOCKET", a.sun_path, 1) == 0);
}

#endif
