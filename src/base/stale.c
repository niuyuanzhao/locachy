/* Running processes still on replaced or deleted files, and the kernel waiting
 * to be booted (include/stale.h). As in needrestart, only executable mappings
 * count (code, not data such as font, icon or MIME caches that are rewritten
 * on every such package change). The file mapped and the file at its path now
 * are compared with the same stat call (the mapping through PID/map_files),
 * because the device /proc/PID/maps shows is the superblock's and stat's may
 * differ from it (a btrfs subvolume's: fs/btrfs/inode.c btrfs_getattr).
 * A script holds no mapping (an interpreter may close it once read): it is
 * found by its "#!" among the arguments, and it and the files it loads are
 * compared by change time with the start of the process. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "file-io.h"
#include "stale.h"

#ifndef SYS_openat2
#define SYS_openat2 437 /* include/uapi/asm-generic/unistd.h */
#endif
#ifndef FUSE_SUPER_MAGIC
#define FUSE_SUPER_MAGIC 0x65735546 /* include/uapi/linux/magic.h */
#endif

/* Bytes of a script, or of a file it loads, searched for the names it loads. */
enum { TEXT_MAX = 256 * 1024 };

typedef int (*stale_each)(void *ctx, pid_t pid, const char *cgroup, const char *path);

/* The length of path without the " (deleted)" the kernel appends to a file
 * that has lost its name (fs/d_path.c). */
static size_t deleted_suffix(const char *path, size_t len, int *deleted)
{
    static const char suffix[] = " (deleted)";
    size_t k = sizeof suffix - 1;
    *deleted = len > k && !memcmp(path + len - k, suffix, k);
    return *deleted ? len - k : len;
}

int base_maps_parse(const char *line, struct base_map *out)
{
    int at = -1;
    if (!line || !out) { errno = EINVAL; return -1; }
    *out = (struct base_map){ .path = "" };
    /* fs/proc/task_mmu.c show_vma_header_prefix: start-end perms offset major:minor inode, then the path. */
    if (sscanf(line, "%lx-%lx %4s %*s %x:%x %llu %n", &out->start, &out->end, out->perms, &out->major,
               &out->minor, &out->inode, &at) != 6 || at < 0 || strlen(out->perms) != 4) {
        errno = EINVAL;
        return -1;
    }
    out->path = line + at;
    out->path_len = deleted_suffix(out->path, strcspn(out->path, "\r\n"), &out->deleted);
    return 0;
}

/* 1 on a file system that never holds installed package files (in-memory
 * file systems such as memfd, /dev/shm and SysV segments, and FUSE mounts such
 * as document portals or cloud drives). */
static int in_memory(int fd)
{
    static const unsigned long kinds[] = {
        TMPFS_MAGIC, RAMFS_MAGIC, HUGETLBFS_MAGIC, SECRETMEM_MAGIC, FUSE_SUPER_MAGIC,
    };
    struct statfs fs;
    if (fstatfs(fd, &fs) < 0)
        return errno == EACCES || errno == EPERM || errno == ENOTCONN || errno == ESTALE ? 1 : -1;
    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++)
        if ((unsigned long)fs.f_type == kinds[i]) return 1;
    return 0;
}

/* path inside root, as the process resolves it: absolute symbolic links and
 * ".." stay in root. Callers pass O_PATH where a device or FIFO may be. */
static int open_in_root(int root, const char *path, int flags)
{
    struct open_how how = { .flags = (unsigned)(flags | O_CLOEXEC), .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };
    long fd = -1;
    /* EAGAIN: a rename raced the lookup (openat2(2)); look it up again. */
    for (int tries = 0; tries < 3 && fd < 0; tries++) {
        fd = syscall(SYS_openat2, root, path, &how, sizeof how);
        if (fd < 0 && errno != EAGAIN && errno != EINTR) break;
    }
    return fd < 0 ? -1 : (int)fd;
}

/* Why a path lookup or read on one process/argument does not abort the scan:
 * 1: nothing at that path in the process's root; 2: inaccessible (for example
 * a user-private FUSE mount such as the document portal, which refuses even
 * root with EACCES, or a restricted proc/userns entry); 0: a real error. */
static int path_skip(int error)
{
    if (error == ENOENT || error == ENOTDIR || error == ELOOP) return 1;
    if (error == EACCES || error == EPERM || error == ENOTCONN || error == ESTALE) return 2;
    return 0;
}

/* Up to size - 1 bytes of dir/name, or with name NULL of the regular file dir
 * (O_PATH) refers to, NUL-terminated: the count, or -1. */
static ssize_t read_some(int dir, const char *name, char *buf, size_t size)
{
    int fd = name ? openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOCTTY) : base_memfd_open_ro(dir, 0);
    if (fd < 0) return -1;
    ssize_t n = base_read_bytes_fd(fd, buf, size - 1);
    int error = errno;
    close(fd);
    errno = error;
    if (n >= 0) buf[n] = '\0';
    return n;
}

/* dir/name line by line to line (a line longer than buf is left out), until
 * it returns nonzero: that value, 0 at the end, or -1. */
static int each_line(int dir, const char *name, char *buf, size_t cap,
                     int (*line)(const char *, size_t, void *), void *arg)
{
    char chunk[4096];
    struct base_lines lines = { .buf = buf, .cap = cap, .line = line, .arg = arg,
                                .flags = BASE_LINES_LF | BASE_LINES_EOF | BASE_LINES_DROP };
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC), rc;
    if (fd < 0) return -1;
    for (;;) {
        ssize_t n = base_read_bytes_fd(fd, chunk, sizeof chunk);
        if (n <= 0) { rc = n < 0 ? -1 : base_lines_finish(&lines); break; }
        if ((rc = base_lines_feed(&lines, chunk, (size_t)n)) != 0) break;
    }
    int error = errno;
    close(fd);
    errno = error;
    return rc;
}

/* Compare files pinned by O_PATH descriptors. Open for reading only after
 * checking their type, identity and size. */
static int equal_files(int had, int now, const struct stat *was, const struct stat *is)
{
    if (!S_ISREG(was->st_mode) || !S_ISREG(is->st_mode)) return 0;
    if (was->st_dev == is->st_dev && was->st_ino == is->st_ino) return 1;
    if (was->st_size != is->st_size) return 0;
    int a = base_memfd_open_ro(had, 0), b = a < 0 ? -1 : base_memfd_open_ro(now, 0), rc = -1;
    if (b >= 0) for (;;) {
        char x[8192], y[8192];
        ssize_t n = base_read_bytes_fd(a, x, sizeof x);
        ssize_t m = n < 0 ? -1 : base_read_bytes_fd(b, y, sizeof y);
        rc = n < 0 || m < 0 ? -1 : n == m && memcmp(x, y, (size_t)n) == 0;
        if (rc != 1 || n < (ssize_t)sizeof x) break;
    }
    int error = errno;
    if (b >= 0) close(b);
    if (a >= 0) close(a);
    errno = error;
    return rc;
}

int base_files_equal(const char *a, const char *b)
{
    int had = open(a, O_PATH | O_CLOEXEC), now = had < 0 ? -1 : open(b, O_PATH | O_CLOEXEC);
    struct stat was, is;
    int rc = now < 0 || fstat(had, &was) < 0 || fstat(now, &is) < 0 ? -1 : equal_files(had, now, &was, &is);
    int error = errno;
    if (now >= 0) close(now);
    if (had >= 0) close(had);
    errno = error;
    return rc;
}

/* had (O_PATH) is a file a process has; path is where it has it, in root. 1
 * when the file was replaced or removed there (content: only a replacement with
 * other content counts), 0 when not or when the file is not a regular file on
 * disk, -1 on error. */
static int replaced(int root, int had, const char *path, int deleted, int content)
{
    struct stat was, is;
    int skip = fstat(had, &was) < 0 ? (path_skip(errno) ? 1 : -1) : S_ISREG(was.st_mode) ? in_memory(had) : 1;
    if (skip) return skip < 0 ? -1 : 0;
    int unlinked = deleted || was.st_nlink == 0;
    int now = open_in_root(root, path, O_PATH), rc;
    /* Nothing there: removed if the file lost its name; else the path is not
     * one in this root (a chroot inside the process's mount namespace). An
     * inaccessible path (e.g. a private FUSE mount) is left alone. */
    if (now < 0) {
        int s = path_skip(errno);
        return s == 1 ? unlinked : s ? 0 : -1;
    }
    if (fstat(now, &is) < 0) rc = path_skip(errno) ? 0 : -1;
    else if (is.st_dev == was.st_dev && is.st_ino == was.st_ino) rc = unlinked; /* still the nameless file */
    else if (!content) rc = 1;
    else if ((rc = equal_files(had, now, &was, &is)) >= 0) rc = !rc;
    else if (path_skip(errno) == 2) rc = 0;
    int error = errno;
    close(now);
    errno = error;
    return rc;
}

struct clock_ticks { long long btime; long hz; }; /* boot time (epoch seconds), clock ticks per second */

struct pid_scan {
    int dir, root;                 /* PROC_ROOT/PID and the process's root, O_PATH */
    const struct clock_ticks *clock;
    char exe[PATH_MAX + 16];       /* its program's path, "" when unknown */
    char path[PATH_MAX + 16];      /* the file being checked, then the first stale path */
};

/* One maps line: 1 stale (path set), 0 not, -1 on error. */
static int map_line(const char *line, size_t len, void *arg)
{
    struct pid_scan *p = arg;
    struct base_map m;
    char name[64];
    (void)len;
    if (base_maps_parse(line, &m) < 0) return -1;
    if (m.perms[2] != 'x' || !m.inode || !m.path_len || m.path[0] != '/' || m.path_len >= sizeof p->path)
        return 0;
    memcpy(p->path, m.path, m.path_len);
    p->path[m.path_len] = '\0';
    if (!strcmp(p->path, p->exe)) return 0; /* the program: its content decides */
    /* fs/proc/base.c dname_to_vma_addr: no leading zeros, unlike maps. */
    snprintf(name, sizeof name, "map_files/%lx-%lx", m.start, m.end);
    int had = openat(p->dir, name, O_PATH | O_CLOEXEC);
    if (had < 0) return path_skip(errno) ? 0 : -1; /* the area is gone or restricted */
    int rc = replaced(p->root, had, p->path, m.deleted, 0), error = errno;
    close(had);
    errno = error;
    return rc;
}

static int later(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec > b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec > b->tv_nsec);
}

int base_proc_stat(int dir, const char *path, struct base_proc_stat *out)
{
    char text[1024];
    if (read_some(dir, path, text, sizeof text) < 0) return -1;
    const char *f = strrchr(text, ')'); /* comm may contain spaces and parentheses */
    if (!f || sscanf(f + 1, " %*c %d %*d %d", &out->parent, &out->session) != 2) {
        errno = EPROTO;
        return -1;
    }
    /* Some callers only need the IDs. A missing or malformed field 22
     * leaves those usable but not the start time. */
    for (int k = 0; f && k < 20; k++) f = strchr(f + 1, ' ');
    char *end = NULL;
    errno = 0;
    out->ticks = f ? strtoull(f + 1, &end, 10) : 0;
    out->have_ticks = f && !errno && end != f + 1;
    return 0;
}

/* In the script's directory dir: the first regular file other than the script
 * (skip) that changed after start and that text loads (name less extension). With text
 * NULL, the first that changed. With scratch (TEXT_MAX + 1 bytes), each file
 * text loads that did not change is read into it and searched the same way,
 * one level. 1 (its name in out), 0 none, -1 on error. */
static int loads_changed(int dir, const char *skip, const struct timespec *start, const char *text, size_t len,
                         char *scratch, char *out, size_t size)
{
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC), rc = 0;
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    if (!d) {
        int error = errno;
        if (fd >= 0) close(fd);
        errno = error;
        return path_skip(error) ? 0 : -1;
    }
    while (!rc) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) { rc = errno ? -1 : 0; break; }
        if (!strcmp(e->d_name, skip)) continue;
        const char *dot = strrchr(e->d_name, '.');
        size_t stem = dot && dot != e->d_name ? (size_t)(dot - e->d_name) : strlen(e->d_name);
        if (text && !memmem(text, len, e->d_name, stem)) continue;
        struct stat st;
        int f = openat(dir, e->d_name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (f < 0 || fstat(f, &st) < 0) rc = path_skip(errno) ? 0 : -1;
        else if (!S_ISREG(st.st_mode)) rc = 0;
        else if (later(&st.st_ctim, start))
            rc = snprintf(out, size, "%s", e->d_name) < (int)size ? 1 : (errno = ENAMETOOLONG, -1);
        else if (text && scratch) {
            /* Text only: a program in the directory is run, not loaded (its
             * head has a NUL: an ELF header does). */
            ssize_t n = read_some(f, NULL, scratch, 513);
            if (n >= 0 && !memchr(scratch, '\0', (size_t)n)) n = read_some(f, NULL, scratch, TEXT_MAX + 1);
            rc = n < 0 ? (path_skip(errno) ? 0 : -1) : memchr(scratch, '\0', (size_t)n) ? 0 :
                 loads_changed(dir, skip, start, scratch, (size_t)n, NULL, out, size);
        }
        int saved = errno;
        if (f >= 0) close(f);
        errno = saved;
    }
    int error = errno;
    closedir(d);
    errno = error;
    return rc;
}

/* 1 when the process has path open and that file has lost its name (a shell
 * keeps its script open while it runs), 0 when not, -1 on error. */
static int holds_deleted(int dir, const char *path)
{
    char link[PATH_MAX + 16];
    int fds = openat(dir, "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC), rc = 0;
    DIR *d = fds < 0 ? NULL : fdopendir(fds);
    if (!d) {
        int error = errno;
        if (fds >= 0) close(fds);
        errno = error;
        return path_skip(error) ? 0 : -1;
    }
    size_t len = strlen(path);
    while (!rc) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) { rc = errno ? -1 : 0; break; }
        ssize_t n = readlinkat(fds, e->d_name, link, sizeof link);
        int deleted;
        rc = n > 0 && (size_t)n < sizeof link && deleted_suffix(link, (size_t)n, &deleted) == len && deleted &&
             !memcmp(link, path, len);
    }
    int error = errno;
    closedir(d);
    errno = error;
    return rc;
}

/* The script the process runs: the first argument after the program that
 * names, in the process's root, a regular file starting with "#!" (flags such
 * as -I may come before it). 1 when it changed after the process started or is
 * gone while the process still has it open, or when a file in its directory
 * that it loads changed (path set), 0 when not, -1 on error. */
static int script_stale(struct pid_scan *p)
{
    char args[4096], head[3], dir[PATH_MAX], name[256];
    char text[TEXT_MAX + 1], scratch[TEXT_MAX + 1];
    ssize_t n = read_some(p->dir, "cmdline", args, sizeof args), len = 0;
    if (n < 0) return -1;
    struct stat st;
    struct timespec start;
    int fd = -1, rc = 0;
    const char *a = args + strlen(args) + 1;
    for (; a < args + n; a += strlen(a) + 1) {
        if (a[0] != '/') continue;
        if ((fd = open_in_root(p->root, a, O_PATH)) < 0) {
            int s = path_skip(errno);
            if (!s) return -1;
            /* Gone: a removed script only if the process still has it open. */
            if (s == 1 && (rc = holds_deleted(p->dir, a)) != 0) break;
            continue;
        }
        ssize_t got = fstat(fd, &st) < 0 ? -1 : S_ISREG(st.st_mode) ? read_some(fd, NULL, head, sizeof head) : 0;
        if (got == 2 && head[0] == '#' && head[1] == '!') break;
        int error = errno;
        close(fd);
        fd = -1;
        if (got < 0 && !path_skip(error)) { errno = error; return -1; }
    }
    if (rc || fd < 0) goto done;
    if ((rc = in_memory(fd)) != 0) { rc = rc < 0 ? -1 : 0; goto done; } /* not an installed file */
    struct base_proc_stat stat;
    if (base_proc_stat(p->dir, "stat", &stat) < 0) { rc = -1; goto done; }
    if (!stat.have_ticks) { errno = EPROTO; rc = -1; goto done; }
    unsigned long long hz = (unsigned long long)p->clock->hz;
    /* btime is in whole seconds; field 22 is counted in ticks. */
    start.tv_sec = (time_t)(p->clock->btime + (long long)(stat.ticks / hz));
    start.tv_nsec = (long)(stat.ticks % hz * 1000000000ULL / hz);
    if (later(&st.st_ctim, &start)) { rc = 1; goto done; }
    if ((len = read_some(fd, NULL, text, sizeof text)) < 0 || base_path_parent(a, dir, sizeof dir) < 0) {
        rc = len < 0 && path_skip(errno) ? 0 : -1;
        goto done;
    }
    int at = open_in_root(p->root, dir, O_PATH | O_DIRECTORY);
    if (at < 0) { rc = path_skip(errno) ? 0 : -1; goto done; }
    /* Nothing in the directory changed after the start: nothing to search. */
    const char *self = strrchr(a, '/') + 1;
    rc = loads_changed(at, self, &start, NULL, 0, NULL, name, sizeof name);
    if (rc == 1) rc = loads_changed(at, self, &start, text, (size_t)len, scratch, name, sizeof name);
    int error = errno;
    close(at);
    errno = error;
    if (rc == 1) {
        if (base_path_join(p->path, sizeof p->path, dir, name) < 0) rc = -1;
        a = NULL;
    }
done:;
    int saved = errno;
    if (fd >= 0) close(fd);
    errno = saved;
    if (rc == 1 && a) {
        if (strlen(a) >= sizeof p->path) { errno = ENAMETOOLONG; return -1; }
        strcpy(p->path, a);
    }
    return rc;
}

/* 1 when the process was reported, 0 when not (current, a kernel thread, or
 * it ended meanwhile), -1 on error. */
static int scan_pid(int proc, const char *name, pid_t pid, const struct clock_ticks *clock, stale_each each,
                    void *ctx)
{
    struct pid_scan p = { .root = -1, .clock = clock };
    char cgroup[PATH_MAX];
    int had = -1, rc = -1, deleted;
    p.dir = openat(proc, name, O_PATH | O_DIRECTORY | O_CLOEXEC);
    ssize_t n = p.dir < 0 ? -1 : readlinkat(p.dir, "exe", p.exe, sizeof p.exe);
    if (n < 0) goto out; /* ENOENT: a kernel thread, or it ended */
    p.exe[(size_t)n < sizeof p.exe ? (size_t)n : 0] = '\0'; /* too long to resolve: unknown */
    p.exe[deleted_suffix(p.exe, strlen(p.exe), &deleted)] = '\0';
    p.root = openat(p.dir, "root", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (p.root < 0) goto out;
    rc = 0;
    if (p.exe[0] == '/') {
        had = openat(p.dir, "exe", O_PATH | O_CLOEXEC);
        rc = had < 0 ? -1 : replaced(p.root, had, p.exe, deleted, 1);
    }
    if (rc == 1) memcpy(p.path, p.exe, strlen(p.exe) + 1);
    if (rc == 0) {
        char line[PATH_MAX + 128];
        rc = each_line(p.dir, "maps", line, sizeof line, map_line, &p);
    }
    if (rc == 0) rc = script_stale(&p);
    if (rc == 1) {
        /* Select the whole unified-hierarchy line; missing is unknown. */
        char text[PATH_MAX + 64];
        ssize_t nread = read_some(p.dir, "cgroup", text, sizeof text);
        if (nread < 0) { rc = -1; goto out; }
        cgroup[0] = '\0';
        for (const char *l = text; *l;) {
            const char *end = l + strcspn(l, "\n");
            if (!strncmp(l, "0::", 3)) {
                size_t len = (size_t)(end - l) - 3;
                if (len < sizeof cgroup && (*end || nread < (ssize_t)sizeof text - 1)) {
                    memcpy(cgroup, l + 3, len);
                    cgroup[len] = '\0';
                }
                break;
            }
            l = *end ? end + 1 : end;
        }
    }
    if (rc == 1 && each(ctx, pid, cgroup, p.path)) { errno = ECANCELED; rc = -1; }
out:;
    int error = errno;
    if (had >= 0) close(had);
    if (p.root >= 0) close(p.root);
    if (p.dir >= 0) close(p.dir);
    if (rc < 0 && (error == ENOENT || error == ESRCH || path_skip(error) == 2)) return 0;
    errno = error;
    return rc;
}

/* The "btime" line of PROC_ROOT/stat. */
static int btime_line(const char *line, size_t len, void *arg)
{
    char *end;
    (void)len;
    if (strncmp(line, "btime ", 6)) return 0;
    errno = 0;
    long long v = strtoll(line + 6, &end, 10);
    if (errno || end == line + 6 || v <= 0) { errno = EPROTO; return -1; }
    *(long long *)arg = v;
    return 1;
}

int stale_scan(const char *proc_root, stale_each each, void *ctx)
{
    if (!proc_root || !each) { errno = EINVAL; return -1; }
    DIR *proc = opendir(proc_root);
    if (!proc) return -1;
    struct clock_ticks clock = { 0, sysconf(_SC_CLK_TCK) };
    char line[256];
    int count = 0, rc = each_line(dirfd(proc), "stat", line, sizeof line, btime_line, &clock.btime);
    if (rc == 0 || clock.hz <= 0) { errno = EPROTO; rc = -1; }
    pid_t self = getpid();
    while (rc >= 0) {
        errno = 0;
        struct dirent *e = readdir(proc);
        if (!e) { rc = errno ? -1 : 0; break; }
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (e->d_name[0] < '1' || e->d_name[0] > '9' || *end || pid > INT_MAX || pid == self) continue;
        if ((rc = scan_pid(dirfd(proc), e->d_name, (pid_t)pid, &clock, each, ctx)) < 0) break;
        count += rc;
    }
    int error = errno;
    closedir(proc);
    errno = error;
    return rc < 0 ? -1 : count;
}

struct release { char *out; size_t size; int error; };

/* release= of the boot target file; the last one counts. */
static void take_release(const char *key, const char *value, void *arg)
{
    if (strcmp(key, "release")) return;
    struct release *r = arg;
    size_t len = strlen(value);
    r->error = !len ? ENODATA : len >= r->size ? ERANGE : 0;
    if (!r->error) memcpy(r->out, value, len + 1);
}

int base_target_release(const char *path, char *release, size_t size)
{
    if (!path || !release || !size) { errno = EINVAL; return -1; }
    struct release r = { release, size, ENODATA };
    if (conf_kv_read(path, take_release, &r) == 0) {
        if (!r.error) return 0;
        errno = r.error;
    }
    release[0] = '\0';
    return -1;
}

int stale_kernel(const char *target_file, char *installed, size_t size)
{
    struct utsname u;
    if (base_target_release(target_file, installed, size) < 0) return -1;
    if (uname(&u) == 0) return strcmp(installed, u.release) != 0;
    installed[0] = '\0';
    return -1;
}
