/* The host's current clipboard, independent of a Wayland session. The local
 * socket is root-only and is never mounted into a container. Payloads are
 * sealed memfds, not files on disk. Status is separate from an empty text. */
#ifndef LOCACHY_CLIPBOARD_H
#define LOCACHY_CLIPBOARD_H

#include <stddef.h>
#include <stdint.h>

#define CLIPBOARD_SOCKET "/run/locachy/clipboard.sock"
#define CLIPBOARD_VERSION 1
#define CLIPBOARD_TIMEOUT_MS 2500
/* The most bytes one selection holds, in the host service (its --limit
 * default) and in a window's own data device alike. */
#define CLIPBOARD_DEFAULT_LIMIT ((size_t)64 * 1024 * 1024)
#define CLIPBOARD_MIME_URI "text/uri-list"
#define CLIPBOARD_MIME_GNOME "x-special/gnome-copied-files"

/* The MIME types (and X11 targets, as Xwayland names them) that carry text,
 * best first, NULL-terminated: offered in this order, read by this order. */
extern const char *const clipboard_text_mimes[];
/* MIME's index in clipboard_text_mimes, or -1 when it is not a text type (or
 * NULL). Matched case-insensitively: RFC 2045 makes the type, subtype and
 * parameter name case-insensitive and RFC 2046 the charset value, so
 * "text/plain;charset=UTF-8" ranks 0. A caller that receives keeps the name
 * as the offerer spelled it: a source may compare names exactly. */
int clipboard_text_mime_rank(const char *mime);

enum { CLIPBOARD_REGULAR, CLIPBOARD_PRIMARY, CLIPBOARD_SELECTIONS };
/* RESTORE GENERATION: each selection changed since the sync that returned
 * GENERATION (or whose transfer is pending or failed) gets the copy the
 * service kept at that sync back, offered again as its own. */
enum { CLIPBOARD_GET, CLIPBOARD_SET, CLIPBOARD_CLEAR, CLIPBOARD_SYNC, CLIPBOARD_CHECK, CLIPBOARD_STATUS,
       CLIPBOARD_GET_PNG, CLIPBOARD_SET_PNG, CLIPBOARD_RESTORE,
       CLIPBOARD_SET_FILES, CLIPBOARD_GET_FILES, CLIPBOARD_HAS_FILES };
/* GET_FILES status OK carries a sealed fd and length; generation is the
 * regular selection revision. The reply selection field is this format. */
enum { CLIPBOARD_FILE_URIS, CLIPBOARD_FILE_GNOME };
/* TRUNCATED and TERMINAL_ONLY come only from clipboard_set over a terminal
 * (tty backend), never from the service: clipboard_request rejects a reply
 * above FAILED. Both are partial copies, not failures (clipboard_error). */
enum { CLIPBOARD_OK, CLIPBOARD_EMPTY, CLIPBOARD_NO_TEXT, CLIPBOARD_BUSY, CLIPBOARD_FAILED,
       CLIPBOARD_TRUNCATED, CLIPBOARD_TERMINAL_ONLY };

struct clipboard_message {
    uint32_t version, operation, selection, status;
    uint64_t generation, length;
};

/* All calls have a monotonic deadline; no Wayland dependency in the caller.
 * get: an owned fd on success, including zero bytes; status EMPTY/NO_TEXT
 * distinguishes no selection from a selection without text. */
int clipboard_get(int primary, int *fd, size_t *size);
/* set over a terminal (tty backend): the regular selection goes to the
 * terminal's clipboard (OSC 52) and always to the host service, which
 * in-program paste reads. FAILED: the terminal took nothing, or it got only
 * the beginning and the service failed too; TRUNCATED: the terminal got only
 * the beginning, the service all of it; TERMINAL_ONLY: the terminal got it
 * all, the service did not. The primary selection (a mouse selection) goes
 * to the host service only: the terminal's real clipboard is never
 * overwritten by it. */
int clipboard_set(int primary, const void *text, size_t size);
/* The same for an image (image/png) in the regular selection: a screenshot
 * to paste. get: status NO_TEXT when the selection has no image/png. */
int clipboard_get_png(int *fd, size_t *size);
int clipboard_set_png(const void *png, size_t size);
/* Paths returned by GET_FILES are absolute local file URIs decoded to owned
 * strings in an owned array. They have not been checked against the file
 * system. The advertised cut bit is not authority to move them. */
int clipboard_set_files(const char *const *paths, size_t count, int cut);
int clipboard_set_files_tracked(const char *const *paths, size_t count, int cut, uint64_t *revision);
int clipboard_get_files(char ***paths, size_t *count, int *cut);
int clipboard_get_files_tracked(char ***paths, size_t *count, int *cut, uint64_t *revision);
int clipboard_has_files(void);
/* Regular-selection revision: zero when unavailable; odd for native Wayland,
 * even for the host service. Independent of primary changes. */
uint64_t clipboard_files_revision(void);
/* Shared encoders for drag, IPC and the Wayland data device. Returned bytes
 * are owned; size excludes their terminating NUL. */
char *clipboard_uri_list(const char *const *paths, size_t count, size_t *size);
char *clipboard_gnome_to_uris(const char *data, size_t size, size_t *out_size);
/* Confirm the host manager is connected and has synced its current selection
 * to Wayland. Ordinary native Wayland sets confirm on their own connection. */
int clipboard_published_wayland(void);
int clipboard_clear(int primary);
/* Wait for offers observed by the manager. This is not a global ordering
 * barrier for requests queued on other Wayland client connections. */
int clipboard_sync(uint64_t *generation);
int clipboard_check(uint64_t generation);
/* Compositor-gated freeze: begin -> capture -> freeze -> commit, bounded.
 * On failure this cancels the transaction and leaves the cgroup unfrozen.
 * After the commit, the host's copy from the capture is put back if a copy
 * came in between or the freeze cut a transfer short (RESTORE). */
int clipboard_freeze(const char *cgroup);
/* NULL fd sends no descriptor and closes any descriptor received. */
int clipboard_request(struct clipboard_message *message, int *fd, int timeout_ms);
const char *clipboard_error(int status);

#endif
