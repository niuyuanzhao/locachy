/* Small file-reading, sealed memfd and /proc/self/mountinfo helpers (base/file-io.c). */
#ifndef LOCACHY_FILE_IO_H
#define LOCACHY_FILE_IO_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include <signal.h>

int64_t base_monotonic_ms(void);
double base_monotonic(void);
long long base_wall_period(int seconds, int *wait_ms);
/* Linux clock IDs are int; clockid_t need not be exposed in strict C11. */
struct base_deadline { int clock; int64_t at_ms; };
/* NULL means unbounded (-1); invalid clock returns -1 with errno. */
int base_deadline_left_ms(const struct base_deadline *d);
uint64_t base_fnv1a(uint64_t state, const void *buf, size_t n);

enum base_line_flags {
    BASE_LINES_LF = 1, BASE_LINES_CR = 2, BASE_LINES_EOF = 4,
    BASE_LINES_DROP = 8, BASE_LINES_KEEP_PREFIX = 16
};
/* Caller-owned buffer (including NUL), zero-initialize the stream state.
 * Default overlong policy is reject. CRLF is one delimiter with CR enabled. */
struct base_lines {
    char *buf;
    size_t cap, len;
    unsigned flags;
    int overflow, after_cr;
    int (*line)(const char *, size_t, void *);
    void *arg;
};
int base_lines_feed(struct base_lines *s, const void *buf, size_t n);
int base_lines_finish(struct base_lines *s);

struct base_watch_spec { const char *path; uint32_t mask; };
/* All requested watches or none; wds may be NULL. */
int base_inotify_open(const struct base_watch_spec *spec, size_t n, int *wds);

struct base_user { uid_t uid; gid_t gid; char name[256], home[4096]; };
/* Look up a fresh passwd entry and copy its identity. Returns 0 or -1. */
int base_user(uid_t uid, struct base_user *out);
#if defined(_GNU_SOURCE) || defined(_POSIX_C_SOURCE)
/* Block the given signals and open a CLOEXEC signalfd. Restore the mask on
 * failure; on success, optionally return the old mask to the caller. */
int base_signalfd_open(const int *sigs, size_t n, int nonblock, sigset_t *oldmask);
/* Nonblocking fd: drain to EAGAIN and return the number dispatched or -1.
 * cb may be NULL to count without dispatching. */
int base_signalfd_drain(int fd, void (*cb)(int sig, void *), void *arg);
#endif
/* Enter (on) the primary user's filesystem credentials or restore them (!on).
 * This scope is thread-local and not nestable. Returns 0 or -1. */
int base_as_user(int on);
/* Enter the primary user's filesystem credentials: 1 switched, 0 already
 * unprivileged, -1 on error. Call leave only after a successful enter. */
int base_user_enter(void);
/* Restore credentials (exit if this fails), preserving errno and result. */
int base_user_leave(int entered, int result);
struct stat;
/* Run the operation with the primary user's filesystem credentials when root.
 * Do not invoke from within base_as_user; exit if restoration fails. */
int base_user_open(const char *path, int flags, mode_t mode);
int base_user_stat(const char *path, struct stat *st, int nofollow);
int base_user_unlink(const char *path);

/* Nonempty SMBIOS value that is not a common firmware placeholder. */
int base_dmi_meaningful(const char *s);
/* Write one exact-length value to an existing file relative to dirfd (AT_FDCWD
 * for ordinary paths), without following a final symlink. */
int base_write_file(int dirfd, const char *path, const char *val);

/* Read the first line of path into out (trailing CR/LF stripped, NUL-terminated).
 * Returns byte length (>= 0) on success, or -1 if path cannot be opened or read
 * (out is set to "" when size > 0). */
int base_read_line(const char *path, char *out, size_t size);

/* Read a signed base-10 integer from the first line of path (whitespace trimmed).
 * Returns 0 on success, or -1 on read/parse error. */
int base_read_ll(const char *path, long long *out);
/* Whether pidfile names a process with this exact Linux comm; no signal sent. */
int base_pidfile_running(const char *pidfile, const char *comm);

/* Validate the full byte range (embedded NUL and U+FFFD are valid). */
int base_utf8_valid(const void *buf, size_t len);

/* Trim spaces/tabs and stop at the first CR/LF in root/[sub/]attr.
 * With an empty root and no subdirectory, attr is the complete path. */
int base_read_attr(const char *root, const char *sub, const char *attr, char *out, size_t size);
int base_read_attr_ll(const char *root, const char *sub, const char *attr, long long *out);
/* 1 when some entry of root (not a dot entry) has a readable root/ENTRY/attr
 * (an IIO accelerometer: attr in_accel_x_raw), else 0. */
int base_dir_any_attr(const char *root, const char *attr);

/* Read up to max bytes at fd's current offset, retrying interrupted reads. */
ssize_t base_read_bytes_fd(int fd, void *buf, size_t max);
/* Read a complete regular file at fd's current offset, with a spare NUL byte.
 * Caller keeps fd. Reject oversized files (EFBIG), even if they grow while read. */
ssize_t base_read_regular_fd(int fd, char *out, size_t size);
/* The same into a malloc-owned, NUL-terminated buffer: st is fd's, max bytes
 * at most. NULL with errno. */
char *base_read_regular_alloc(int fd, const struct stat *st, size_t max, size_t *length);

/* Whether both are the same file (device and inode) with these fields equal. */
enum base_stat_field {
    BASE_STAT_SIZE = 1, BASE_STAT_MTIME = 2, BASE_STAT_CTIME = 4, BASE_STAT_MODE_OWNER = 8,
    BASE_STAT_CONTENT = BASE_STAT_SIZE | BASE_STAT_MTIME | BASE_STAT_CTIME
};
int base_stat_matches(const struct stat *a, const struct stat *b, unsigned fields);
/* A new file of a name no one has, prefix and 16 hexadecimal digits, in name
 * ("" on failure); flags is its access mode. The descriptor, or -1. */
int base_temp_open(int dirfd, const char *prefix, char *name, size_t size, int flags, mode_t mode);

/* Read up to max raw bytes from path into buf. Returns bytes read (>= 0) or -1. */
ssize_t base_read_bytes(const char *path, void *buf, size_t max);

/* Read up to size - 1 bytes from path into out, always NUL-terminated.
 * Returns bytes read (>= 0) or -1 (out set to "" when size > 0). */
ssize_t base_read_text(const char *path, char *out, size_t size);

/* Create a close-on-exec sealed memfd of size bytes. If data != NULL, writes
 * size bytes from data and seals F_SEAL_WRITE too; otherwise ftruncates to size
 * and seals shrink/grow/seal. Returns fd (>= 0) or -1 with errno. */
int base_memfd_sealed(const char *name, size_t size, const void *data);
/* Create a sealable fd and a shared writable mapping, for a nonzero size. */
int base_memfd_create_mapped(const char *name, size_t size, void **map_out);
/* Unmap and seal a completely initialized fd. The caller retains fd even on
 * error and must not publish it unless this returns 0. */
int base_memfd_finish_sealed(int fd, void *map, size_t size);
/* Reopen at offset zero, read-only and close-on-exec. Caller retains fd.
 * Require exact size when nonzero. This does not check seals. */
int base_memfd_open_ro(int fd, size_t size);

/* Size must be exact unless BASE_MEMFD_AT_LEAST is set. Verify the seals
 * before checking the size. Mapping returns NULL on failure, never owns fd,
 * and always also requires the shrink/grow seals for a stable mapping. */
#define BASE_MEMFD_AT_LEAST 1u
int base_memfd_check(int fd, size_t bytes, unsigned int seals, unsigned int flags);
void *base_memfd_map_sealed(int fd, size_t bytes, unsigned int seals, unsigned int flags);

/* Lexical only: no symlink traversal, canonicalization or containment check.
 * Parent of a single relative component is "."; join adds one separator.
 * Writing helpers return 0 or -1 (including ENAMETOOLONG, no truncated path). */
/* Borrow the final component; a trailing slash (or empty input) yields "". */
const char *base_path_name(const char *path);
int base_path_parent(const char *path, char *out, size_t size);
int base_path_join(char *out, size_t size, const char *dir, const char *name);
int base_path_has_prefix(const char *path, const char *prefix);
int base_mkdir_p(const char *path, mode_t mode);
/* Ensure path is a non-symlink directory with 01777 mode (and root:root if root). */
int base_sticky_dir(const char *path);
/* openat2(2) with O_CLOEXEC and resolve (RESOLVE_*), again when a rename raced it. */
int base_openat2(int dirfd, const char *path, int flags, unsigned long long resolve);
/* Open path read-only without following any intermediate or leaf symlink,
 * rejecting "." and ".." components. Returns an O_CLOEXEC|O_NONBLOCK fd or -1. */
int base_open_regular_nofollow(const char *path);
/* Postorder removal without following symlinks below the supplied path. */
int base_remove_tree(const char *path);

/* One parsed row of /proc/self/mountinfo (octal escapes in root/mountpoint/source
 * decoded). Passed to mount visitors. */
struct base_mount_entry {
    int mount_id, parent_id;
    unsigned major, minor;
    char root[256];
    char mountpoint[512];
    char opts[256];
    char fstype[64];
    char source[512];
    char super_opts[256];
};

enum base_mount_kind {
    BASE_MOUNT_LOCAL, BASE_MOUNT_NETWORK, BASE_MOUNT_FUSE,
    BASE_MOUNT_PSEUDO, BASE_MOUNT_AUTOMOUNT
};
struct base_mounts;
typedef int (*base_mount_visit)(const struct base_mount_entry *, void *);
/* Load a point-in-time snapshot. Query an absolute, normalized path without
 * resolving it on disk: 1 matched, 0 absent, -1 invalid input. Last mount wins
 * for equal mountpoints. */
struct base_mounts *base_mount_load(const char *path);
int base_mount_query(const struct base_mounts *m, const char *path, struct base_mount_entry *out);
int base_mount_each(const struct base_mounts *m, base_mount_visit visit, void *arg);
enum base_mount_kind base_mount_kind(const struct base_mount_entry *e);
void base_mount_free(struct base_mounts *m);

/* Close fd (nothing when negative) and leave errno as it was. */
void base_close(int fd);
/* Write every byte, retrying EINTR and short writes; is_socket uses MSG_NOSIGNAL. */
int base_write_all(int fd, const void *data, size_t n, int is_socket);
/* As above; stop before the next write (including after EINTR) with ECANCELED. */
int base_write_all_cancel(int fd, const void *data, size_t n, int is_socket, const volatile sig_atomic_t *stop);

#endif
