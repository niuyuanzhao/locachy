/* Save a regular file whole or not at all (base/save.c). */
#ifndef LOCACHY_SAVE_H
#define LOCACHY_SAVE_H

#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>

struct base_save {
    int dir, fd;            /* fd: the new content, while it is open */
    int exists;             /* there was a file under that name when it was pinned */
    struct stat old;        /* and this was its state; once saved, the saved file's */
    char name[NAME_MAX + 1], temp[32]; /* temp: empty, once open, for a file written in place */
};

/* As root, each step runs with the primary user's filesystem credentials: do
 * not call these from within base_as_user. Each returns -1 with errno.
 *
 * Pin the directory of path and look at the file there, before asking whether
 * to overwrite it. Refused: anything but a regular file (a symbolic link
 * too: ELOOP; the caller resolves the ones it follows), and a file the user
 * may not write. */
int base_save_pin(struct base_save *s, const char *path);
/* Open the new content (read and write, empty) beside the pinned name; mode,
 * less the umask, is for a new file, an existing one keeps its own. The
 * descriptor belongs to s: write to it or to a duplicate, flush, then commit.
 * In a directory where the user may not create it, an existing file is written
 * in place by the commit. */
int base_save_open(struct base_save *s, mode_t mode);
/* Sync the content and put it under the pinned name, in one step but for a
 * file written in place: 0, saved.
 * EEXIST: a file has appeared there since it was pinned; ESTALE: the file
 * there is no longer the pinned one, or has changed. Neither is touched. A
 * pinned file that is gone by now is no obstacle. */
int base_save_commit(struct base_save *s);
/* After any successful pin, saved or not: remove what was not committed and
 * close. Keeps errno; again is harmless. A failed pin has done it. */
void base_save_close(struct base_save *s);

#endif
