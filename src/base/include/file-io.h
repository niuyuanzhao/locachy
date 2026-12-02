/* Small file-reading, sealed memfd and /proc/self/mountinfo helpers (base/file-io.c). */
#ifndef LOCACHY_FILE_IO_H
#define LOCACHY_FILE_IO_H

#include <stddef.h>
#include <sys/types.h>

/* Read the first line of path into out (trailing CR/LF stripped, NUL-terminated).
 * Returns byte length (>= 0) on success, or -1 if path cannot be opened or read
 * (out is set to "" when size > 0). */
int base_read_line(const char *path, char *out, size_t size);

/* Read a signed base-10 integer from the first line of path (whitespace trimmed).
 * Returns 0 on success, or -1 on read/parse error. */
int base_read_ll(const char *path, long long *out);

/* Read up to max raw bytes from path into buf. Returns bytes read (>= 0) or -1. */
ssize_t base_read_bytes(const char *path, void *buf, size_t max);

/* Read up to size - 1 bytes from path into out, always NUL-terminated.
 * Returns bytes read (>= 0) or -1 (out set to "" when size > 0). */
ssize_t base_read_text(const char *path, char *out, size_t size);

/* Create a close-on-exec sealed memfd of size bytes. If data != NULL, writes
 * size bytes from data and seals F_SEAL_WRITE too; otherwise ftruncates to size
 * and seals shrink/grow/seal. Returns fd (>= 0) or -1 with errno. */
int base_memfd_sealed(const char *name, size_t size, const void *data);

/* One parsed row of /proc/self/mountinfo (octal escapes in root/mountpoint/source
 * decoded). Passed to base_mountinfo_each callbacks. */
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

/* Walk path (or /proc/self/mountinfo when path is NULL/empty). Calls fn(entry, arg)
 * for each valid line until fn returns nonzero (stops early and returns that nonzero
 * value). Returns 0 after scanning all lines, or -1 (fail-closed) if opening fails. */
int base_mountinfo_each_path(const char *path,
                             int (*fn)(const struct base_mount_entry *e, void *arg),
                             void *arg);
int base_mountinfo_each(int (*fn)(const struct base_mount_entry *e, void *arg), void *arg);

#endif
