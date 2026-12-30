/* Shared configuration transactions; C, Python and the shell client use the
 * same path.lock and flock protocol. See rc.c and link/locachy_config.py. */
#ifndef LOCACHY_CONFIG_H
#define LOCACHY_CONFIG_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Look up a NUL-terminated name field in a fixed-capacity array. Creation
 * appends a zeroed item; names must fit without truncation. */
void *base_named_slot(void *items, int *count, int max, size_t stride,
                      size_t name_off, size_t name_sz, const char *name, int create, int *created);
/* Write 2 * len lowercase ASCII hex digits and a terminating NUL. */
void base_hex_encode(const uint8_t *data, size_t len, char *hex);
/* Decode exactly 2 * len ASCII hex digits. 0 on success, -1 on malformed
 * input (which may leave a partial result). */
int base_hex_decode(const char *hex, uint8_t *out, size_t len);
/* Decode exactly 2 * len lowercase ASCII hex digits. */
int base_hex_decode_lower(const char *hex, uint8_t *out, size_t len);

/* Visit selectable program IDs and commands in layered rc order. */
int base_programs_each(void (*visit)(const char *name, const char *value, void *arg), void *arg);

/* Find the first internal connector in bytewise order. 1 on success, or 0
 * when none is connected or the destination is too small. */
int monitor_internal_connected(const char *sysfs, char *out, size_t size);

struct conf_change {
    const char *name;
    const char *value; /* NULL removes every occurrence of name */
};

/* Nonempty ASCII letters, digits and underscore. */
int conf_valid_key(const char *name);
/* Split the mutable text after '=' into its value and optional comment.
 * Return the unquoted NUL-terminated value, or NULL for invalid syntax. */
char *conf_assignment_value(char *value);

/* Visit valid NAME.conf entries that stat as regular files, in bytewise
 * name order. Missing directory is empty; nonzero visitor result stops. */
int base_presets_each(const char *dir, int (*visit)(const char *, const char *, void *), void *arg);

/* Maximum configuration line buffer size, including the NUL. */
enum { CONF_LINE_MAX = 1024 };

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
/* As above for unquoted KEY=VALUE, with trailing spaces and tabs removed. */
int conf_kv_read_fields(const char *path, struct conf_field *fields, size_t count);
/* Apply the same grammar to a caller-verified snapshot, without reopening
 * it. Reject embedded NUL, invalid UTF-8 and lines over the stream limit. */
int conf_read_fields_text(const char *text, size_t length, struct conf_field *fields, size_t count);

#define CONTAINER_ARGUMENTS 1001 /* with its NUL; their line fits CONF_LINE_MAX. locachy_apps.py refuses longer ones */
struct base_container_conf {
    char package[128], extras[481], optional[481], command[256], arguments[CONTAINER_ARGUMENTS], directories[481];
    char desktop[256], vm_kind[32], vm_name[64], tor_port[8], preset[400];
    int network, camera, microphone, screencast, host, x11, vm, tor, own_tor, directories_found;
};
/* Overlay present keys onto initialized out; directories_found is per-read.
 * A missing microphone key means enabled (compatibility with old configs).
 * command and own_tor_port are not used when they do not fit their buffers.
 * Returns 0 on success, -1 on read failure. */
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
 * Changed file identity/metadata at commit is refused with ESTALE.
 * An oversized input snapshot or replacement fails with EFBIG. */

/* A callback sees all original bytes (NUL-terminated for convenience; length
 * excludes the terminator), and whether the file existed. Return 0 with a
 * malloc-owned replacement/length (the transaction frees it), 1 for unchanged,
 * or -1 with errno. An empty replacement may be NULL. Never return an alias of
 * original. conf_transaction returns 0 on commit/unchanged, -1 on failure. */
typedef int (*conf_transform)(const char *original, size_t length, int exists,
                              char **replacement, size_t *replacement_length, void *arg);
/* Maximum bytes in the file read and replacement written by a transaction. */
enum { CONF_TRANSACTION_LIMIT = 16 * 1024 * 1024 };
int conf_transaction(const char *path, conf_transform transform, void *arg);
/* conf_transform for replacing the whole file with the NUL-terminated string
 * passed as arg. Identical bytes leave the existing file untouched. */
int conf_replace_text(const char *old, size_t length, int exists, char **replacement, size_t *size, void *arg);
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

struct aur_prov_list;
/* Format the manual choice for the first unresolved capability, or CAPABILITY
 * if there is none. The tool is a trusted caller-supplied command prefix. */
void aur_prov_command(const struct aur_prov_list *list, const char *tool, char *out, size_t size);

struct aur_key {
    char name[64], fpr[65];
    char origin[600]; /* caller-supplied source description */
    int trusted;      /* caller-verified trust state */
};
/* Append a validated, unique recipe/fingerprint pair (uppercase fingerprint).
 * The caller owns keys and initializes keys/count/capacity to NULL/0/0.
 * Returns 1 on append, 0 for unrelated/invalid/duplicate lines, -1 on error. */
int aur_key_feed(struct aur_key **keys, int *count, int *capacity, const char *line);
/* Refresh trust flags in place from the builder's untrusted-keys file.
 * Missing, unreadable or malformed data leaves every key untrusted.
 * Return 1 if any flag changed, 0 otherwise. Does not import any key. */
int aur_keys_refresh_untrusted(struct aur_key *keys, int count, const char *path);
/* Format only: unique, untrusted fingerprints from aur_key_feed, sorted if
 * requested, otherwise in input order. The tool is a trusted caller-supplied
 * command prefix. Return 1 with a malloc-owned command, 0 if no keys remain,
 * or -1 on error; *command is NULL unless successful. */
int aur_key_command(const struct aur_key *keys, int count, const char *tool, int sorted, char **command);

#endif
