/* Small file-reading, sealed memfd and /proc/self/mountinfo helpers (file-io.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <linux/openat2.h>
#include <sys/fsuid.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "base.h"
#include "file-io.h"

#ifndef SYS_openat2
#define SYS_openat2 437 /* include/uapi/asm-generic/unistd.h */
#endif

int base_user(uid_t uid, struct base_user *out)
{
    if (!out) { errno = EINVAL; return -1; }
    errno = 0;
    struct passwd *pw = getpwuid(uid);
    if (!pw) { if (!errno) errno = ENOENT; return -1; }
    const char *name = pw->pw_name ? pw->pw_name : "", *home = pw->pw_dir ? pw->pw_dir : "";
    if (strlen(name) >= sizeof out->name || strlen(home) >= sizeof out->home) { errno = ENAMETOOLONG; return -1; }
    *out = (struct base_user){ .uid = pw->pw_uid, .gid = pw->pw_gid };
    strcpy(out->name, name);
    strcpy(out->home, home);
    return 0;
}

int base_signalfd_open(const int *sigs, size_t n, int nonblock, sigset_t *oldmask)
{
    if (!sigs || !n) { errno = EINVAL; return -1; }
    sigset_t set, previous;
    sigemptyset(&set);
    for (size_t i = 0; i < n; i++) if (sigaddset(&set, sigs[i]) < 0) return -1;
    if (sigprocmask(SIG_BLOCK, &set, &previous) < 0) return -1;
    int fd = signalfd(-1, &set, SFD_CLOEXEC | (nonblock ? SFD_NONBLOCK : 0));
    if (fd >= 0) {
        if (oldmask) *oldmask = previous;
    } else {
        int saved = errno;
        sigprocmask(SIG_SETMASK, &previous, NULL);
        errno = saved;
    }
    return fd;
}

int base_signalfd_drain(int fd, void (*cb)(int sig, void *), void *arg)
{
    int count = 0;
    for (;;) {
        struct signalfd_siginfo info[8];
        ssize_t n = read(fd, info, sizeof info);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno == EAGAIN ? count : -1;
        if (!n || (size_t)n % sizeof *info) { errno = EIO; return -1; }
        for (size_t i = 0; i < (size_t)n / sizeof *info; i++) {
            if (cb) cb((int)info[i].ssi_signo, arg);
            if (count < INT_MAX) count++;
        }
    }
}

int base_as_user(int on)
{
    static _Thread_local uid_t old_uid;
    static _Thread_local gid_t old_gid;
    static _Thread_local int active;
    uid_t uid = old_uid;
    gid_t gid = old_gid;
    if (!!on == active) { errno = EINVAL; return -1; }
    if (on) {
        struct base_user user;
        if (base_user(1000, &user) < 0) return -1;
        if (!user.uid || !user.gid) { errno = EPERM; return -1; }
        uid = user.uid; gid = user.gid;
        old_uid = (uid_t)setfsuid((uid_t)-1);
        old_gid = (gid_t)setfsgid((gid_t)-1);
        setfsgid(gid);
        setfsuid(uid);
    } else {
        setfsuid(uid);
        setfsgid(gid);
    }
    if ((uid_t)setfsuid((uid_t)-1) != uid || (gid_t)setfsgid((gid_t)-1) != gid) {
        if (on) {
            setfsuid(old_uid);
            setfsgid(old_gid);
            if ((uid_t)setfsuid((uid_t)-1) != old_uid || (gid_t)setfsgid((gid_t)-1) != old_gid) _exit(127);
        }
        errno = EPERM;
        return -1;
    }
    active = !!on;
    return 0;
}

int base_user_enter(void)
{
    return geteuid() != 0 ? 0 : base_as_user(1) < 0 ? -1 : 1;
}

int base_user_leave(int entered, int result)
{
    int error = errno;
    if (entered && base_as_user(0) < 0) _exit(127);
    errno = error;
    return result;
}

int base_user_open(const char *path, int flags, mode_t mode)
{
    int entered = base_user_enter();
    return entered < 0 ? -1 : base_user_leave(entered, open(path, flags, mode));
}

int base_user_stat(const char *path, struct stat *st, int nofollow)
{
    int entered = base_user_enter();
    return entered < 0 ? -1 : base_user_leave(entered, fstatat(AT_FDCWD, path, st, nofollow ? AT_SYMLINK_NOFOLLOW : 0));
}

int base_user_unlink(const char *path)
{
    int entered = base_user_enter();
    return entered < 0 ? -1 : base_user_leave(entered, unlink(path));
}

void base_close(int fd)
{
    int saved = errno;
    if (fd >= 0) close(fd);
    errno = saved;
}

int base_dmi_meaningful(const char *s)
{
    static const char *const junk[] = {
        "To be filled by O.E.M.", "Default string", "System Product Name", "System Version",
        "Not Applicable", "None", "Unspecified", "Not Specified", "Unknown", "INVALID", "0123456789"
    };
    if (!s || !*s) return 0;
    for (size_t i = 0; i < sizeof junk / sizeof *junk; i++) if (!strcasecmp(s, junk[i])) return 0;
    return 1;
}

int base_write_file(int dirfd, const char *path, const char *val)
{
    if (!path || !val || !*val) { errno = EINVAL; return -1; }
    int fd = openat(dirfd, path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    size_t len = strlen(val);
    ssize_t n;
    do { n = write(fd, val, len); } while (n < 0 && errno == EINTR);
    int error = n < 0 ? errno : (size_t)n != len ? EIO : 0;
    if (close(fd) < 0 && !error) error = errno;
    if (error) { errno = error; return -1; }
    return 0;
}

static int lines_valid(const struct base_lines *s)
{
    if (s && s->buf && s->cap && s->len < s->cap && s->line &&
        (s->flags & (BASE_LINES_DROP | BASE_LINES_KEEP_PREFIX)) != (BASE_LINES_DROP | BASE_LINES_KEEP_PREFIX))
        return 1;
    errno = EINVAL;
    return 0;
}

static int lines_emit(struct base_lines *s)
{
    size_t n = s->len;
    int drop = s->overflow && (s->flags & BASE_LINES_DROP);
    s->buf[n] = '\0';
    s->len = 0;
    s->overflow = 0;
    return drop ? 0 : s->line(s->buf, n, s->arg);
}

int base_lines_feed(struct base_lines *s, const void *buf, size_t n)
{
    if (!lines_valid(s)) return -1;
    if (!buf && n) { errno = EINVAL; return -1; }
    const unsigned char *p = buf;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        int crlf = s->after_cr && c == '\n' && (s->flags & BASE_LINES_LF);
        s->after_cr = c == '\r' && (s->flags & BASE_LINES_CR);
        if (crlf) continue;
        if (s->after_cr || (c == '\n' && (s->flags & BASE_LINES_LF))) {
            int rc = lines_emit(s);
            if (rc) return rc;
        } else if (s->len < s->cap - 1) s->buf[s->len++] = (char)c;
        else if (s->flags & (BASE_LINES_DROP | BASE_LINES_KEEP_PREFIX)) s->overflow = 1;
        else { errno = EMSGSIZE; return -1; }
    }
    return 0;
}

int base_lines_finish(struct base_lines *s)
{
    if (!lines_valid(s)) return -1;
    s->after_cr = 0;
    if ((s->flags & BASE_LINES_EOF) && (s->len || s->overflow)) return lines_emit(s);
    s->len = 0;
    s->overflow = 0;
    return 0;
}

static int read_first_line(const char *path, char *out, size_t size, int attr)
{
    if (!out || size == 0) { errno = EINVAL; return -1; }
    out[0] = '\0';
    if (!path || !path[0]) { errno = EINVAL; return -1; }
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    if (!fgets(out, (int)(size > INT_MAX ? INT_MAX : size), f)) {
        int saved = ferror(f) ? errno : ENODATA;
        fclose(f);
        out[0] = '\0';
        errno = saved;
        return -1;
    }
    fclose(f);
    if (attr) {
        out[strcspn(out, "\r\n")] = '\0';
        size_t leading = strspn(out, " \t");
        if (leading) memmove(out, out + leading, strlen(out + leading) + 1);
    }
    size_t n = strlen(out);
    const char *trailing = attr ? " \t" : "\r\n";
    while (n > 0 && strchr(trailing, out[n - 1])) out[--n] = '\0';
    return (int)n;
}

int base_read_line(const char *path, char *out, size_t size)
{
    return read_first_line(path, out, size, 0);
}

int base_read_attr(const char *root, const char *sub, const char *attr, char *out, size_t size)
{
    char path[PATH_MAX];
    if (!root || !attr || !out || size == 0) { errno = EINVAL; return -1; }
    int n = sub ? snprintf(path, sizeof path, "%s/%s/%s", root, sub, attr)
                : snprintf(path, sizeof path, "%s%s%s", root, *root ? "/" : "", attr);
    if (n < 0 || (size_t)n >= sizeof path) { out[0] = '\0'; errno = ENAMETOOLONG; return -1; }
    return read_first_line(path, out, size, 1) < 0 ? -1 : 0;
}

int base_dir_any_attr(const char *root, const char *attr)
{
    DIR *d = opendir(root);
    if (!d) return 0;
    int found = 0;
    for (struct dirent *e; !found && (e = readdir(d)) != NULL;) {
        char path[PATH_MAX];
        int n = snprintf(path, sizeof path, "%s/%s/%s", root, e->d_name, attr);
        found = e->d_name[0] != '.' && n > 0 && (size_t)n < sizeof path && access(path, R_OK) == 0;
    }
    closedir(d);
    return found;
}

static int parse_decimal(const char *p, long long *out)
{
    char *end;
    errno = 0;
    long long v = strtoll(p, &end, 10);
    if (errno) return -1;
    if (end == p || end[strspn(end, " \t")]) { errno = EINVAL; return -1; }
    *out = v;
    return 0;
}

int base_read_ll(const char *path, long long *out)
{
    char buf[64];
    return !out || base_read_line(path, buf, sizeof buf) < 0 ? -1 : parse_decimal(buf, out);
}

int base_pidfile_running(const char *pidfile, const char *comm)
{
    long long pid;
    if (!comm || !*comm || base_read_ll(pidfile, &pid) < 0 || pid <= 0 || pid > INT_MAX) return 0;
    char path[64], name[64];
    snprintf(path, sizeof path, "/proc/%lld/comm", pid);
    ssize_t n = base_read_text(path, name, sizeof name);
    if (n <= 0 || name[n - 1] != '\n') return 0;
    name[n - 1] = '\0';
    return !strcmp(name, comm);
}

int base_utf8_valid(const void *buf, size_t len)
{
    if (!len) return 1;
    if (!buf) return 0;
    const unsigned char *p = buf, *end = p + len;
    while (p < end) {
        const unsigned char *start = p;
        /* A strict decoding error consumes one byte; valid U+FFFD takes three. */
        if (base_utf8_next(&p, end, BASE_UTF8_STRICT) == 0xFFFD && p - start == 1) return 0;
    }
    return 1;
}

int base_read_attr_ll(const char *root, const char *sub, const char *attr, long long *out)
{
    char buf[64];
    return !out || base_read_attr(root, sub, attr, buf, sizeof buf) < 0 ? -1 : parse_decimal(buf, out);
}

ssize_t base_read_bytes_fd(int fd, void *buf, size_t max)
{
    if ((!buf && max) || max > SSIZE_MAX) { errno = EINVAL; return -1; }
    size_t total = 0;
    unsigned char *dst = buf;
    while (total < max) {
        ssize_t r = read(fd, dst + total, max - total);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        if (r == 0) break;
        total += (size_t)r;
    }
    return (ssize_t)total;
}

ssize_t base_read_regular_fd(int fd, char *out, size_t size)
{
    if (!out || !size || size - 1 > SSIZE_MAX) { errno = EINVAL; return -1; }
    out[0] = '\0';
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    if (!S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
    if (st.st_size < 0 || (uintmax_t)st.st_size >= size) { errno = EFBIG; return -1; }
    ssize_t n = base_read_bytes_fd(fd, out, size - 1);
    if (n == (ssize_t)(size - 1)) {
        char more;
        ssize_t extra = base_read_bytes_fd(fd, &more, 1);
        if (extra > 0) errno = EFBIG;
        if (extra != 0) n = -1;
    }
    out[n < 0 ? 0 : (size_t)n] = '\0';
    return n;
}

ssize_t base_read_bytes(const char *path, void *buf, size_t max)
{
    if (!path || !path[0]) { errno = EINVAL; return -1; }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = base_read_bytes_fd(fd, buf, max);
    base_close(fd);
    return n;
}

ssize_t base_read_text(const char *path, char *out, size_t size)
{
    if (!out || size == 0) return -1;
    out[0] = '\0';
    ssize_t n = base_read_bytes(path, out, size - 1);
    if (n < 0) return -1;
    out[n] = '\0';
    return n;
}

char *base_read_regular_alloc(int fd, const struct stat *st, size_t max, size_t *length)
{
    if (!S_ISREG(st->st_mode)) { errno = EINVAL; return NULL; }
    if (max >= SSIZE_MAX || st->st_size < 0 || (uintmax_t)st->st_size > max) { errno = EFBIG; return NULL; }
    size_t cap = st->st_size ? (size_t)st->st_size + 1 : max < 4095 ? max + 1 : 4096;
    size_t used = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        ssize_t n = base_read_bytes_fd(fd, buf + used, cap - used);
        if (n < 0) break;
        used += (size_t)n;
        if (used < cap) {
            buf[used] = '\0';
            *length = used;
            return buf;
        }
        if (used > max) { errno = EFBIG; break; }
        cap = cap > (max + 1) / 2 ? max + 1 : cap * 2;
        char *next = realloc(buf, cap);
        if (!next) break;
        buf = next;
    }
    free(buf);
    return NULL;
}

int base_stat_matches(const struct stat *a, const struct stat *b, unsigned fields)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           (!(fields & BASE_STAT_SIZE) || a->st_size == b->st_size) &&
           (!(fields & BASE_STAT_MTIME) ||
            (a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec)) &&
           (!(fields & BASE_STAT_CTIME) ||
            (a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec)) &&
           (!(fields & BASE_STAT_MODE_OWNER) ||
            (a->st_mode == b->st_mode && a->st_uid == b->st_uid && a->st_gid == b->st_gid));
}

int base_temp_open(int dirfd, const char *prefix, char *name, size_t size, int flags, mode_t mode)
{
    int fd = -1;
    for (unsigned tries = 0; tries < 100; tries++) {
        unsigned long long nonce;
        if (getentropy(&nonce, sizeof nonce) < 0) break;
        int n = snprintf(name, size, "%s%016llx", prefix, nonce);
        if (n < 0 || (size_t)n >= size) { errno = ENAMETOOLONG; break; }
        fd = openat(dirfd, name, flags | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
        if (fd >= 0) return fd;
        if (errno != EEXIST) break;
    }
    if (size) name[0] = '\0';
    return -1;
}

static int memfd_sized(const char *name, size_t size)
{
    if ((off_t)size < 0 || (uintmax_t)(off_t)size != size) { errno = EFBIG; return -1; }
    int fd = memfd_create(name ? name : "locachy", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0 || ftruncate(fd, (off_t)size) == 0) return fd;
    base_close(fd);
    return -1;
}

static int memfd_seal(int fd, int readonly)
{
    return fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL | (readonly ? F_SEAL_WRITE : 0));
}

int base_memfd_sealed(const char *name, size_t size, const void *data)
{
    int fd = memfd_sized(name, size);
    if (fd < 0) return -1;
    if ((!data || !size || (base_write_all(fd, data, size, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0)) &&
        memfd_seal(fd, data != NULL) == 0) return fd;
    base_close(fd);
    return -1;
}

int base_memfd_create_mapped(const char *name, size_t size, void **map_out)
{
    if (!map_out) { errno = EINVAL; return -1; }
    *map_out = NULL;
    if (!size) { errno = EINVAL; return -1; }
    int fd = memfd_sized(name, size);
    if (fd < 0) return -1;
    void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { base_close(fd); return -1; }
    *map_out = map;
    return fd;
}

int base_memfd_finish_sealed(int fd, void *map, size_t size)
{
    return munmap(map, size) < 0 ? -1 : memfd_seal(fd, 1);
}

static int file_size_check(int fd, size_t bytes, int at_least)
{
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
        (at_least ? (uintmax_t)st.st_size < bytes : (uintmax_t)st.st_size != bytes)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

int base_memfd_open_ro(int fd, size_t size)
{
    if (fd < 0) { errno = EBADF; return -1; }
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    int ro = open(path, O_RDONLY | O_CLOEXEC);
    if (ro < 0 || !size || file_size_check(ro, size, 0) == 0) return ro;
    base_close(ro);
    return -1;
}

int base_memfd_check(int fd, size_t bytes, unsigned int seals, unsigned int flags)
{
    if (flags & ~BASE_MEMFD_AT_LEAST) { errno = EINVAL; return -1; }
    int have = fcntl(fd, F_GET_SEALS);
    if (have < 0) return -1;
    if (((unsigned int)have & seals) != seals) { errno = EPERM; return -1; }
    return file_size_check(fd, bytes, flags & BASE_MEMFD_AT_LEAST);
}

void *base_memfd_map_sealed(int fd, size_t bytes, unsigned int seals, unsigned int flags)
{
    if (!bytes) { errno = EINVAL; return NULL; }
    if (base_memfd_check(fd, bytes, seals | F_SEAL_SHRINK | F_SEAL_GROW, flags) < 0) return NULL;
    void *p = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

static size_t path_length(const char *path)
{
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    return n;
}

static int path_copy(char *out, size_t size, const char *path, size_t n)
{
    if (n >= size) { errno = ENAMETOOLONG; return -1; }
    memmove(out, path, n);
    out[n] = '\0';
    return 0;
}

const char *base_path_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

int base_path_parent(const char *path, char *out, size_t size)
{
    if (!path || !*path || !out) { errno = EINVAL; return -1; }
    size_t n = path_length(path);
    while (n && path[n - 1] != '/') n--;
    if (!n) return path_copy(out, size, ".", 1);
    while (n > 1 && path[n - 1] == '/') n--;
    return path_copy(out, size, path, n);
}

int base_path_join(char *out, size_t size, const char *dir, const char *name)
{
    if (!out || !dir || !*dir || !name) { errno = EINVAL; return -1; }
    size_t n = path_length(dir);
    if (*name) name += strspn(name, "/");
    size_t len = strlen(name), sep = n && dir[n - 1] != '/' && len;
    if (n >= size || sep + len >= size - n) { errno = ENAMETOOLONG; return -1; }
    memmove(out, dir, n);
    if (sep) out[n++] = '/';
    memmove(out + n, name, len + 1);
    return 0;
}

int base_path_has_prefix(const char *path, const char *prefix)
{
    if (!path || !prefix || !*prefix) return 0;
    size_t n = path_length(prefix);
    return strncmp(path, prefix, n) == 0 && (prefix[n - 1] == '/' || !path[n] || path[n] == '/');
}

int base_mkdir_p(const char *path, mode_t mode)
{
    if (!path || !*path) { errno = EINVAL; return -1; }
    char dir[PATH_MAX];
    if (path_copy(dir, sizeof dir, path, path_length(path)) < 0) return -1;
    for (char *p = dir + 1;; p++) {
        if (*p && *p != '/') continue;
        char sep = *p;
        *p = '\0';
        if (mkdir(dir, mode) < 0) {
            struct stat st;
            if (errno != EEXIST || stat(dir, &st) < 0) return -1;
            if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
        }
        if (!sep) return 0;
        *p = sep;
    }
}

int base_sticky_dir(const char *path)
{
    if (!path || !*path) { errno = EINVAL; return -1; }
    if (mkdir(path, 01777) < 0 && errno != EEXIST) return -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    int rc = fstat(fd, &st);
    int chowned = 0;
    if (rc == 0 && geteuid() == 0 && (st.st_uid != 0 || st.st_gid != 0)) {
        rc = fchown(fd, 0, 0);
        chowned = 1;
    }
    if (rc == 0 && (chowned || (st.st_mode & 07777) != 01777))
        rc = fchmod(fd, 01777);
    base_close(fd);
    return rc;
}

int base_openat2(int dirfd, const char *path, int flags, unsigned long long resolve)
{
    const struct open_how how = { .flags = (unsigned)(flags | O_CLOEXEC), .resolve = resolve };
    long fd = -1;
    /* EAGAIN: a rename raced the lookup (openat2(2)); look it up again. */
    for (int tries = 0; tries < 3 && fd < 0; tries++) {
        fd = syscall(SYS_openat2, dirfd, path, &how, sizeof how);
        if (fd < 0 && errno != EAGAIN && errno != EINTR) break;
    }
    return (int)fd;
}

int base_open_regular_nofollow(const char *path)
{
    if (!path || !*path) { errno = EINVAL; return -1; }
    /* Reject dot components even though the resolver would safely accept '.'. */
    const char *p = path;
    while (*(p += strspn(p, "/"))) {
        size_t len = strcspn(p, "/");
        if (len > NAME_MAX || (len == 1 && p[0] == '.') ||
            (len == 2 && p[0] == '.' && p[1] == '.')) { errno = EINVAL; return -1; }
        p += len;
    }
    if (p[-1] == '/') { errno = EISDIR; return -1; }
    return base_openat2(AT_FDCWD, path, O_RDONLY | O_NONBLOCK, RESOLVE_NO_SYMLINKS);
}

static int remove_tree_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st;
    (void)ftw;
    return flag == FTW_DP ? rmdir(path) : unlink(path);
}

int base_remove_tree(const char *path)
{
    if (!path || !*path) { errno = EINVAL; return -1; }
    char root[PATH_MAX];
    if (path_copy(root, sizeof root, path, path_length(path)) < 0) return -1;
    const char *name = base_path_name(root);
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) { errno = EINVAL; return -1; }
    return nftw(root, remove_tree_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static void mount_unescape(const char *src, size_t slen, char *dst, size_t dsize)
{
    size_t i = 0, o = 0;
    if (!dsize) return;
    while (i < slen && o + 1 < dsize) {
        if (src[i] == '\\' && i + 3 < slen &&
            src[i + 1] >= '0' && src[i + 1] <= '3' &&
            src[i + 2] >= '0' && src[i + 2] <= '7' &&
            src[i + 3] >= '0' && src[i + 3] <= '7') {
            unsigned v = (unsigned)((src[i + 1] - '0') * 64 + (src[i + 2] - '0') * 8 + (src[i + 3] - '0'));
            dst[o++] = (char)v;
            i += 4;
        } else {
            dst[o++] = src[i++];
        }
    }
    dst[o] = '\0';
}

struct base_mounts {
    struct base_mount_entry *entries;
    size_t count;
    int cap;
};

struct base_mounts *base_mount_load(const char *path)
{
    FILE *f = fopen(path && *path ? path : "/proc/self/mountinfo", "re");
    if (!f) return NULL;
    struct base_mounts *m = calloc(1, sizeof *m);
    char *line = NULL;
    size_t cap = 0;
    int ok = 0;
    /* What the kernel escapes in a name. A carriage return it does not: that belongs to the name. */
    static const char blank[] = " \t\n";
    if (!m) goto done;
    while (getline(&line, &cap, f) >= 0) {
        struct base_mount_entry e = { 0 };
        const char *fields[6] = { 0 };
        char *save;
        size_t n = 0;
        const char *p;
        for (p = strtok_r(line, blank, &save); p && n < 6; p = strtok_r(NULL, blank, &save))
            fields[n++] = p;
        if (n < 6 || sscanf(fields[2], "%u:%u", &e.major, &e.minor) != 2) continue;
        e.mount_id = (int)strtol(fields[0], NULL, 10);
        e.parent_id = (int)strtol(fields[1], NULL, 10);
        mount_unescape(fields[3], strlen(fields[3]), e.root, sizeof e.root);
        mount_unescape(fields[4], strlen(fields[4]), e.mountpoint, sizeof e.mountpoint);
        base_copy_z(e.opts, sizeof e.opts, fields[5]);
        /* Skip optional tagged fields up to the separator. */
        while (p && strcmp(p, "-")) p = strtok_r(NULL, blank, &save);
        const char *type = p ? strtok_r(NULL, blank, &save) : NULL;
        const char *source = type ? strtok_r(NULL, blank, &save) : NULL;
        if (!source) continue;
        base_copy_z(e.fstype, sizeof e.fstype, type);
        mount_unescape(source, strlen(source), e.source, sizeof e.source);
        const char *options = strtok_r(NULL, blank, &save);
        if (options) base_copy_z(e.super_opts, sizeof e.super_opts, options);
        if (!base_grow(&m->entries, &m->cap, m->count + 1, sizeof *m->entries)) goto done;
        m->entries[m->count++] = e;
    }
    ok = feof(f) && !ferror(f);
done: {
    int error = errno;
    free(line);
    fclose(f);
    if (!ok) { base_mount_free(m); m = NULL; }
    errno = error;
    return m;
}
}

int base_mount_query(const struct base_mounts *m, const char *path, struct base_mount_entry *out)
{
    if (!m || !path || *path != '/' || !out) { errno = EINVAL; return -1; }
    const struct base_mount_entry *best = NULL;
    size_t longest = 0;
    for (size_t i = 0; i < m->count; i++) {
        const struct base_mount_entry *e = &m->entries[i];
        size_t n = strlen(e->mountpoint);
        if (n >= longest && base_path_has_prefix(path, e->mountpoint)) { longest = n; best = e; }
    }
    if (!best) return 0;
    *out = *best;
    return 1;
}

int base_mount_each(const struct base_mounts *m, base_mount_visit visit, void *arg)
{
    if (!m || !visit) { errno = EINVAL; return -1; }
    for (size_t i = 0; i < m->count; i++) {
        int rc = visit(&m->entries[i], arg);
        if (rc) return rc;
    }
    return 0;
}

enum base_mount_kind base_mount_kind(const struct base_mount_entry *e)
{
    const char *type = e->fstype;
    if (!strcmp(type, "autofs")) return BASE_MOUNT_AUTOMOUNT;
    if (!strcmp(type, "fuse") || !strcmp(type, "fuseblk") || !strncmp(type, "fuse.", 5))
        return !strncmp(e->source, "/dev/", 5) ? BASE_MOUNT_LOCAL : BASE_MOUNT_FUSE;
    /* util-linux libmount/src/utils.c (mnt_fstype_is_{netfs,pseudofs}),
     * excluding FUSE handled above; retain sshfs/davfs from the legacy parser. */
    static const char *const net[] = { "cifs", "smb3", "smbfs", "afs", "ncpfs", "glusterfs", "ceph", "sshfs", "davfs" };
    static const char *const pseudo[] = {
        "anon_inodefs", "apparmorfs", "bdev", "binder", "binfmt_misc", "bpf", "cgroup", "cgroup2",
        "configfs", "cpuset", "debugfs", "devfs", "devpts", "devtmpfs", "dlmfs", "dmabuf", "drm",
        "efivarfs", "fusectl", "hugetlbfs", "ipathfs", "mqueue", "none", "nsfs", "overlay", "pidfs",
        "pipefs", "proc", "pstore", "ramfs", "resctrl", "rootfs", "rpc_pipefs", "securityfs", "selinuxfs",
        "smackfs", "sockfs", "spufs", "sysfs", "tmpfs", "tracefs", "usbfs", "vboxsf", "virtiofs",
    };
    if (!strncmp(type, "nfs", 3) || !strncmp(type, "9p", 2)) return BASE_MOUNT_NETWORK;
    for (size_t i = 0; i < sizeof net / sizeof *net; i++)
        if (!strcmp(type, net[i])) return BASE_MOUNT_NETWORK;
    for (size_t i = 0; i < sizeof pseudo / sizeof *pseudo; i++)
        if (!strcmp(type, pseudo[i])) return BASE_MOUNT_PSEUDO;
    return BASE_MOUNT_LOCAL;
}

void base_mount_free(struct base_mounts *m)
{
    if (!m) return;
    free(m->entries);
    free(m);
}

int base_write_all_cancel(int fd, const void *data, size_t n, int is_socket, const volatile sig_atomic_t *stop)
{
    const unsigned char *p = data;
    while (n) {
        if (stop && *stop) { errno = ECANCELED; return -1; }
        ssize_t w = is_socket ? send(fd, p, n, MSG_NOSIGNAL) : write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return -1;
        if (w == 0) { errno = EIO; return -1; }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int base_write_all(int fd, const void *data, size_t n, int is_socket)
{
    return base_write_all_cancel(fd, data, n, is_socket, NULL);
}
