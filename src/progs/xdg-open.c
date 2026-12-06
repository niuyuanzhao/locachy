/*
 * xdg-open [--with CONTAINER] TARGET (/usr/local/bin/xdg-open in every
 * container): hand a path or URL to the host, which opens it in the
 * container chosen for its type (the user's default, or the one the user
 * picks), or in CONTAINER. Paths mean the same file everywhere only in the
 * shared folders of the home; folders open in home's file manager.
 * Exit status as xdg-utils: 1 usage, 2 no such file, 3 no host to ask,
 * 4 the host could not open it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
#include "session.h"

int main(int argc, char **argv)
{
    const char *with = NULL, *target;
    char path[PATH_MAX], why[512];

    if (argc == 4 && strcmp(argv[1], "--with") == 0) {
        with = argv[2];
        target = argv[3];
    } else if (argc == 2 && argv[1][0] != '-') {
        target = argv[1];
    } else {
        fprintf(stderr, "usage: xdg-open [--with CONTAINER] FILE|URL\n");
        return 1;
    }
    if (!url_has_scheme(target)) {
        if (realpath(target, path) == NULL) {
            perror(target);
            return 2;
        }
        target = path;
    }

    const char *sock = access(BASE_OPEN_CONTAINER_SOCKET, F_OK) == 0
                       ? BASE_OPEN_CONTAINER_SOCKET : BASE_OPEN_HOST_SOCKET;
    /* The user may be choosing the program: wait for that. */
    int rc = base_open_request(sock, with, target, 5 * 60 * 1000, why, sizeof why);
    if (rc == 0) return 0;
    if (rc == -3) {
        fprintf(stderr, "xdg-open: too long\n");
        return 1;
    }
    if (rc == -1) {
        fprintf(stderr, "xdg-open: the host is not listening (%s)\n", BASE_OPEN_CONTAINER_SOCKET);
        return 3;
    }
    fprintf(stderr, "xdg-open: %s\n", errno == EPROTO ? why : "no answer from the host");
    return 4;
}
