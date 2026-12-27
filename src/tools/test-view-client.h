#ifndef LOCACHY_TEST_VIEW_CLIENT_H
#define LOCACHY_TEST_VIEW_CLIENT_H

#include <unistd.h>

#include "../progs/view-proto.h"

/* Send a request and wait for its reply, discarding replies to other requests. */
static inline int view_call_fd(int sock, struct view_request *r, struct view_reply *rep, int *fd, int send_fd)
{
    if (view_send(sock, r, send_fd) < 0) return -1;
    for (;;) {
        if (view_recv(sock, rep, fd) < 0) return -1;
        if (rep->serial == r->serial && rep->op == r->op) return 0;
        if (*fd >= 0) close(*fd);
        *fd = -1;
        if (rep->serial == r->serial) return -1;
    }
}

static inline int view_call(int sock, struct view_request *r, struct view_reply *rep, int *fd)
{
    return view_call_fd(sock, r, rep, fd, -1);
}

#endif
