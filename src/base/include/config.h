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

/* Nonempty ASCII letters, digits and underscore. */
int conf_valid_key(const char *name);

/* Visit valid NAME.conf entries that stat as regular files, in bytewise
 * name order. Missing directory is empty; nonzero visitor result stops. */
int base_presets_each(const char *dir, int (*visit)(const char *, const char *, void *), void *arg);

/* Use CONF_FIELD_BOOL as size with an int destination; only "1" is true. */
#define CONF_FIELD_BOOL ((size_t)-1)
struct conf_field {
    const char *name;
    void *out;
    size_t size;
    int found;
};
/* Read all fields in one pass (last occurrence wins). Reset found, leave
 * buffers untouched for missing keys, and NUL-terminate any value copied. */
int rc_read_fields(struct conf_field *fields, size_t count);
int conf_read_fields(const char *path, struct conf_field *fields, size_t count);
/* Apply the same grammar to a caller-verified snapshot, without reopening
 * it. Reject embedded NUL, invalid UTF-8 and lines over the stream limit. */
int conf_read_fields_text(const char *text, size_t length, struct conf_field *fields, size_t count);

struct base_container_conf {
    char package[128], extras[481], command[256], arguments[256], directories[481];
    char desktop[256], vm_kind[32], vm_name[64], tor_port[8], preset[400];
    int network, camera, host, x11, vm, tor, own_tor, directories_found;
};
/* Overlay present keys onto initialized out; directories_found is per-read.
 * tor_port reads own_tor_port. Returns 0 on success, -1 on read failure. */
int base_container_conf_read(const char *path, struct base_container_conf *out);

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
/* Same transaction; only the mode used when creating a file differs. */
int conf_transaction_mode(const char *path, mode_t mode, conf_transform transform, void *arg);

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
