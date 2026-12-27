/*
 * Save a regular file whole or not at all: the content goes to a hidden file
 * beside it, is synced, and takes the name in one step (but see save_as_new
 * for a new name on a drive that has none). The directory is
 * pinned by a descriptor from the first look to the rename, and the file there
 * is compared again right before it: no rename compares by itself. Who may
 * write the directory can replace the saved file as well as the hidden one.
 * A file the user may write in a directory they may not is written in place,
 * from content that is complete by then (as Qt's QSaveFile and Kate do).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "base.h"
#include "file-io.h"
#include "save.h"

/* The regular file under the pinned name: 1 there, 0 none, -1 with errno. */
static int save_look(const struct base_save *s, struct stat *st)
{
    if (fstatat(s->dir, s->name, st, AT_SYMLINK_NOFOLLOW) < 0) return errno == ENOENT ? 0 : -1;
    if (S_ISREG(st->st_mode)) return 1; /* a device or FIFO is never opened */
    errno = S_ISDIR(st->st_mode) ? EISDIR : S_ISLNK(st->st_mode) ? ELOOP : EINVAL;
    return -1;
}

static int save_pin(struct base_save *s, const char *path)
{
    char parent[PATH_MAX];
    const char *name = base_path_name(path);
    size_t n = strlen(name);
    if (!n || !strcmp(name, ".") || !strcmp(name, "..")) { errno = EINVAL; return -1; }
    if (n >= sizeof s->name) { errno = ENAMETOOLONG; return -1; }
    if (base_path_parent(path, parent, sizeof parent) < 0) return -1;
    memcpy(s->name, name, n + 1);
    s->dir = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    /* One that may be written but not listed: it cannot be synced either. */
    if (s->dir < 0 && errno == EACCES) s->dir = open(parent, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (s->dir < 0 || (s->exists = save_look(s, &s->old)) < 0) return -1;
    if (!s->exists) return 0;
    /* A rename asks the directory only; a read-only file stays as it is. */
    int fd = openat(s->dir, s->name, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    int r = fstat(fd, &st);
    base_close(fd);
    if (r == 0 && !base_stat_matches(&s->old, &st, BASE_STAT_CONTENT)) { errno = ESTALE; r = -1; }
    return r;
}

/* The content of in, from its start, into out; synced. */
static int save_copy(int in, int out)
{
    char buf[65536];
    ssize_t n = lseek(in, 0, SEEK_SET) < 0 ? -1 : 1;
    while (n > 0 && (n = base_read_bytes_fd(in, buf, sizeof buf)) > 0)
        if (base_write_all(out, buf, (size_t)n, 0) < 0) n = -1;
    return n < 0 ? -1 : fsync(out);
}

static int save_open(struct base_save *s, mode_t mode)
{
    s->fd = base_temp_open(s->dir, ".save-", s->temp, sizeof s->temp, O_RDWR, s->exists ? 0600 : mode);
    if (s->fd < 0 && s->exists && errno == EACCES) s->fd = open("/var/tmp", O_RDWR | O_TMPFILE | O_EXCL | O_CLOEXEC, 0600);
    return s->fd;
}

/* The staged content into a file made here under the pinned name. */
static int save_copy_new(struct base_save *s)
{
    struct stat st;
    int r = -1;
    int in = openat(s->dir, s->temp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int out = in < 0 || fstat(in, &st) < 0 ? -1 :
              openat(s->dir, s->name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, st.st_mode & 0777);
    if (out >= 0) {
        r = save_copy(in, out);
        int error = errno;
        if (r < 0) unlinkat(s->dir, s->name, 0); /* before its close, so that a cloud drive does not upload it */
        if (close(out) < 0 && !r) { r = -1; error = errno; unlinkat(s->dir, s->name, 0); }
        errno = error;
    }
    base_close(in);
    return r;
}

/* In place, its owner, mode and access list as they are. The room for it is
 * taken first: a full drive leaves the old content whole. */
static int save_in_place(struct base_save *s)
{
    struct stat st, new;
    int out = openat(s->dir, s->name, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    int r = out < 0 || fstat(out, &st) < 0 || fstat(s->fd, &new) < 0 ? -1 : 0;
    if (!r && !base_stat_matches(&s->old, &st, BASE_STAT_CONTENT)) { errno = ESTALE; r = -1; }
    if (!r && new.st_size > st.st_size && fallocate(out, FALLOC_FL_KEEP_SIZE, 0, new.st_size) < 0 &&
        errno != EOPNOTSUPP && errno != ENOSYS) r = -1;
    if (!r && (r = save_copy(s->fd, out)) == 0) r = ftruncate(out, new.st_size) < 0 ? -1 : fsync(out);
    base_close(out);
    return r;
}

/* A name that must be new is taken in one step, by a rename that refuses a
 * taken name or, on a drive without it (NFS), by a link. A drive with neither
 * (FAT over FUSE, a cloud mount) gets the content written into a file made
 * there exclusively: another program may see it incomplete for that time, but
 * no file of theirs is ever replaced. */
static int save_as_new(struct base_save *s)
{
    if (renameat2(s->dir, s->temp, s->dir, s->name, RENAME_NOREPLACE) == 0) return 0;
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOSYS) return -1;
    if (linkat(s->dir, s->temp, s->dir, s->name, 0) < 0 &&
        ((errno != EPERM && errno != EINVAL && errno != EOPNOTSUPP && errno != ENOSYS) || save_copy_new(s) < 0)) return -1;
    unlinkat(s->dir, s->temp, 0);
    return 0;
}

/* The mode and the access list of the file replaced, whose mode alone would let
 * in more: the list brings the mode with it, in one step. */
static int save_mode(struct base_save *s)
{
    static const char attr[] = "system.posix_acl_access";
    char path[64], acl[4096];
    int old = openat(s->dir, s->name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (old < 0 && errno != ENOENT) return -1;
    snprintf(path, sizeof path, "/proc/self/fd/%d", old);
    ssize_t n = getxattr(path, attr, acl, sizeof acl);
    if (n < 0) n = errno == ENODATA || errno == EOPNOTSUPP || errno == ENOENT ? 0 : -1;
    base_close(old);
    if (n) return n < 0 ? -1 : fsetxattr(s->fd, attr, acl, (size_t)n, 0);
    /* None: nor the one that the hidden file has from the directory's default. */
    if (fremovexattr(s->fd, attr) < 0 && errno != ENODATA && errno != EOPNOTSUPP) return -1;
    return fchmod(s->fd, s->old.st_mode & 0777);
}

static int save_commit(struct base_save *s)
{
    if (!s->temp[0]) {
        if (save_in_place(s) < 0) return -1;
        if (save_look(s, &s->old) != 1) s->old = (struct stat){ 0 };
        return 0;
    }
    if (s->exists) {
        /* Its owner and group as far as the user may give them (else it is
         * the user's, as any file they write); never its set-id bits. */
        if (fchown(s->fd, s->old.st_uid, s->old.st_gid) < 0 && fchown(s->fd, (uid_t)-1, s->old.st_gid) < 0) {}
        if (save_mode(s) < 0) return -1;
    }
    if (fsync(s->fd) < 0) return -1;
    int fd = s->fd;
    s->fd = -1;
    if (close(fd) < 0) return -1;
    struct stat now;
    int there = save_look(s, &now);
    if (there < 0) return -1;
    if (there && !s->exists) { errno = EEXIST; return -1; }
    if (there && !base_stat_matches(&s->old, &now, BASE_STAT_CONTENT)) { errno = ESTALE; return -1; }
    if ((there ? renameat(s->dir, s->temp, s->dir, s->name) : save_as_new(s)) < 0) return -1;
    s->temp[0] = '\0';
    if (save_look(s, &s->old) != 1) s->old = (struct stat){ 0 };
    /* The file is saved. A drive that cannot sync a directory is not an error. */
    if (fsync(s->dir) < 0 && errno != EINVAL && errno != EBADF && errno != ENOSYS && errno != EOPNOTSUPP)
        say("save: %s is saved, but its directory could not be synced: %s", s->name, strerror(errno));
    return 0;
}

int base_save_pin(struct base_save *s, const char *path)
{
    *s = (struct base_save){ .dir = -1, .fd = -1 };
    int entered = base_user_enter();
    if (entered < 0) return -1;
    int r = base_user_leave(entered, save_pin(s, path));
    if (r < 0) base_save_close(s);
    return r;
}

int base_save_open(struct base_save *s, mode_t mode)
{
    int entered = base_user_enter();
    return entered < 0 ? -1 : base_user_leave(entered, save_open(s, mode));
}

int base_save_commit(struct base_save *s)
{
    int entered = base_user_enter();
    return entered < 0 ? -1 : base_user_leave(entered, save_commit(s));
}

void base_save_close(struct base_save *s)
{
    int error = errno;
    if (s->temp[0]) { /* before its close, so that a cloud drive does not upload it */
        int entered = base_user_enter();
        if (entered >= 0) base_user_leave(entered, unlinkat(s->dir, s->temp, 0));
        s->temp[0] = '\0';
    }
    base_close(s->fd);
    base_close(s->dir);
    s->fd = s->dir = -1;
    errno = error;
}
