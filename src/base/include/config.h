/* Shared configuration transactions; C, Python and the shell client use the
 * same path.lock and flock protocol. See rc.c and link/locachy_config.py. */
#ifndef LOCACHY_CONFIG_H
#define LOCACHY_CONFIG_H

#include <stddef.h>
#include <sys/types.h>

struct conf_change {
    const char *name;
    const char *value; /* NULL removes every occurrence of name */
};

/* A growable byte buffer for building a replacement in a conf_transform
 * callback. data is NUL-terminated after each append and NULL while empty. */
struct conf_buf {
    char *data;
    size_t len, cap;
};
/* Append n bytes (n 0: nothing done). 0, or -1 with errno (ENOMEM, EOVERFLOW). */
int conf_buf_add(struct conf_buf *b, const char *s, size_t n);

/* Paths are absolute. The existing parent is canonicalized; the last component
 * must not be a symlink. path.lock is a stable, private regular file, never
 * unlinked, even on failure. Locks cover the complete read/modify/publish cycle.
 * Lock order: a caller's domain lock, then the configuration lock. Callbacks
 * must not reacquire this lock, take domain locks, wait for jobs or prompt.
 *
 * Existing mode/uid/gid are preserved; new files are 0644, owned by the caller.
 * Publication uses a unique same-directory temporary, file fsync, rename and
 * directory fsync. A failure before rename preserves the old file. A directory
 * fsync failure after rename reports failure, but the new complete file may
 * already be published: retry/re-read, never assume a rollback.
 *
 * These are cooperating-writer locks, not protection against arbitrary writes.
 * Changed file identity/metadata at commit is refused with ESTALE. */

/* A callback sees all original bytes (NUL-terminated for convenience; length
 * excludes the terminator), and whether the file existed. Return 0 with a
 * malloc-owned replacement/length (the transaction frees it), 1 for unchanged,
 * or -1 with errno. An empty replacement may be NULL. Never return an alias of
 * original. conf_transaction returns 0 on commit/unchanged, -1 on failure. */
typedef int (*conf_transform)(const char *original, size_t length, int exists,
                              char **replacement, size_t *replacement_length, void *arg);
int conf_transaction(const char *path, conf_transform transform, void *arg);

/* Replace the whole file at path with length bytes of data, any bytes (NUL
 * included: binary state), under the same path.lock and the same durable
 * publish as conf_transaction. An existing file keeps its mode and owner; a
 * new one gets create_mode. 0, or -1 with errno; the old file stays on a
 * failure before the rename. */
int conf_write_atomic(const char *path, const void *data, size_t length, mode_t create_mode);

/* Batch NAME="VALUE" updates, preserving unrelated lines/comments and order.
 * Names are nonempty ASCII letters/digits/underscore. Values contain no quote,
 * CR or LF. Duplicate names in a batch are refused; duplicate lines in the old
 * file become one. A missing final newline is repaired before appending. A
 * batch of removals on an absent file creates nothing. */
int conf_update(const char *path, const struct conf_change *changes, size_t count);
int rc_update(const struct conf_change *changes, size_t count);
/* Those rules as a function of bytes: original (length; exists: whether the
 * file is there) with the changes applied. 0 with *replacement malloc-owned
 * (may be NULL when empty) and *replacement_length; 1 when nothing would be
 * written (an absent file, removals only); -1 with errno (EINVAL, ENOMEM). */
int conf_changes_apply(const char *original, size_t length, int exists, const struct conf_change *changes,
                       size_t count, char **replacement, size_t *replacement_length);

/* Optimistic versions: expected == NULL means the file must not exist; a
 * non-NULL expected (even length zero) must match all bytes of an existing
 * file. A mismatch returns -1/ESTALE without writing. */
int conf_compare_update(const char *path, const char *expected, size_t expected_length,
                        const struct conf_change *changes, size_t count);
int conf_compare_exchange(const char *path, const char *expected, size_t expected_length,
                          const char *replacement, size_t replacement_length);

#endif
