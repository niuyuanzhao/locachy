/* Local access to the host clipboard. No compositor or application is
 * contacted by the caller: even with the display frozen, text is in RAM. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "base.h"
#include "clipboard.h"
#include "internal.h"
#include "include/session.h"
#include "include/wayland-data.h"
#include "include/tty-backend.h"

/* UTF-8 by name first; UTF8_STRING and TEXT are the X11 targets Xwayland
 * maps (UTF8_STRING is UTF-8, TEXT the owner's choice: ours is UTF-8). The
 * order is the preference for reading and the order of our own offers. */
const char *const clipboard_text_mimes[] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", NULL };

int clipboard_text_mime_rank(const char *mime)
{
    for (int i = 0; mime && clipboard_text_mimes[i]; i++) {
        if (strcasecmp(mime, clipboard_text_mimes[i]) == 0) return i;
    }
    return -1;
}

/* A program drawn in a Wayland window uses that window's standard data
 * device; everything else (and binaries without it) the host service. */
static int wayland_selection(void)
{
    return wl_data_active && wl_data_active() && wl_data_clipboard_get && wl_data_clipboard_set &&
           wl_data_clipboard_clear;
}

int clipboard_request(struct clipboard_message *message, int *fd, int timeout_ms)
{
    const char *path = getenv("LOCACHY_CLIPBOARD_SOCKET");
    if (!path) path = CLIPBOARD_SOCKET;
    if (path[0] != '/' || strlen(path) >= sizeof ((struct sockaddr_un *)0)->sun_path) {
        errno = EINVAL;
        return CLIPBOARD_FAILED;
    }
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    int sock = base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, &deadline);
    if (sock < 0) return CLIPBOARD_FAILED;
    const struct iovec iov = { message, sizeof *message };
    int sending = fd && *fd >= 0;
    struct base_packet_spec spec = { .max_bytes = sizeof *message, .max_fds = sending,
                                     .deadline = &deadline, .flags = BP_STRICT_CMSG };
    int sent = base_packet_sendv(sock, &iov, 1, fd, sending, &spec);
    /* The original one-FD control buffer could also hold one FD in its
     * alignment padding. Keep the first and close any such extra FD. */
    int fds[(CMSG_SPACE(sizeof(int)) - CMSG_LEN(0)) / sizeof(int)];
    spec.max_fds = sizeof fds / sizeof fds[0];
    struct base_packet_result packet = { 0 };
    ssize_t n = sent < 0 ? -1 : base_packet_recvv(sock, &iov, 1, fds, &spec, &packet);
    close(sock);
    if (n < 0) {
        if (errno == EMSGSIZE) errno = EPROTO;
        return CLIPBOARD_FAILED;
    }
    int received = packet.nfds ? fds[0] : -1;
    for (size_t i = 1; i < packet.nfds; i++) close(fds[i]);
    if (n != sizeof *message || message->version != CLIPBOARD_VERSION || message->status > CLIPBOARD_FAILED) {
        if (received >= 0) close(received);
        if (fd && n == sizeof *message && message->version == CLIPBOARD_VERSION) *fd = -1;
        errno = EPROTO;
        return CLIPBOARD_FAILED;
    }
    if (fd) *fd = received;
    else if (received >= 0) close(received);
    return (int)message->status;
}

/* mime and operation name one type: for the window's data device, for the host service. */
static int get_as(const char *mime, uint32_t operation, int primary, int *fd, size_t *size)
{
    if (wayland_selection()) return wl_data_clipboard_get(primary, mime, fd, size);
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = operation,
        .selection = primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR };
    *fd = -1;
    int status = clipboard_request(&m, fd, CLIPBOARD_TIMEOUT_MS);
    if (status == CLIPBOARD_OK && (*fd < 0 || m.length > SIZE_MAX)) {
        if (*fd >= 0) close(*fd);
        *fd = -1;
        return CLIPBOARD_FAILED;
    }
    *size = status == CLIPBOARD_OK ? (size_t)m.length : 0;
    return status;
}

int clipboard_get(int primary, int *fd, size_t *size)
{
    return get_as(clipboard_text_mimes[0], CLIPBOARD_GET, primary, fd, size);
}

int clipboard_get_png(int *fd, size_t *size)
{
    return get_as("image/png", CLIPBOARD_GET_PNG, 0, fd, size);
}

static int set_as(const char *mime, uint32_t operation, int primary, const void *text, size_t size,
                  uint64_t *revision)
{
    if (wayland_selection()) {
        int result = wl_data_clipboard_set(primary, mime, text, size);
        if (result == CLIPBOARD_OK && revision && wl_data_clipboard_revision)
            *revision = wl_data_clipboard_revision() * 2 + 1;
        return result;
    }
    if (size && !text) { errno = EFAULT; return CLIPBOARD_FAILED; }
    int data = base_memfd_sealed(operation == CLIPBOARD_SET_FILES ? "clipboard-files" : "clipboard-data",
                                 size, size ? text : "");
    if (data < 0) return CLIPBOARD_FAILED;
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = operation,
        .selection = primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR, .length = size };
    int fd = data;
    int result = clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS);
    if (fd >= 0 && fd != data) close(fd);
    close(data);
    if (result == CLIPBOARD_OK && revision) *revision = m.generation * 2 + 2;
    return result;
}

int clipboard_set(int primary, const void *text, size_t size)
{
    if (primary || !tty_backend_active || !tty_backend_active() || !tty_backend_clipboard_set)
        return set_as(clipboard_text_mimes[0], CLIPBOARD_SET, primary, text, size, NULL);
    /* Only the regular selection goes to the person's terminal clipboard
     * (OSC 52 "c"). Always also set the host selection for in-program paste. */
    int sent = tty_backend_clipboard_set((const char *)text, size);
    int host = set_as(clipboard_text_mimes[0], CLIPBOARD_SET, 0, text, size, NULL);
    if (sent < 0) return CLIPBOARD_FAILED;
    if (sent > 0) return host == CLIPBOARD_OK ? CLIPBOARD_TRUNCATED : CLIPBOARD_FAILED;
    return host == CLIPBOARD_OK ? CLIPBOARD_OK : CLIPBOARD_TERMINAL_ONLY;
}

int clipboard_set_png(const void *png, size_t size)
{
    return set_as("image/png", CLIPBOARD_SET_PNG, 0, png, size, NULL);
}

static char *encode_file_list(const char *const *paths, size_t count, const char *header, size_t *size)
{
    *size = 0;
    if (!paths || !count) return NULL;
    char *data = NULL;
    size_t len = 0;
    FILE *out = open_memstream(&data, &len);
    if (!out) return NULL;
    int ok = !header || fputs(header, out) >= 0;
    size_t total = 0; /* Enforce the URI-list limit even for GNOME's shorter LF form. */
    for (size_t i = 0; i < count && ok; i++) {
        char encoded[3 * PATH_MAX];
        ok = paths[i] && paths[i][0] == '/' &&
             base_percent_path_encode(paths[i], encoded, sizeof encoded) == 0;
        if (!ok) break;
        size_t line = sizeof "file://\r\n" - 1 + strlen(encoded);
        ok = line <= CLIPBOARD_DEFAULT_LIMIT - total && fprintf(out, "file://%s%s\n", encoded, header ? "" : "\r") >= 0;
        total += line;
    }
    if (fclose(out) < 0 || !ok || len > CLIPBOARD_DEFAULT_LIMIT) { free(data); return NULL; }
    *size = len;
    return data;
}

char *clipboard_uri_list(const char *const *paths, size_t count, size_t *size)
{
    return encode_file_list(paths, count, NULL, size);
}

/* Walk one format without duplicating decoding or line validation. For output,
 * keep the original encoded URI spelling and use RFC 2483 CRLF separators. */
static int file_list_walk(const char *data, size_t size, int gnome, int *cut,
                          char ***paths, size_t *count, FILE *uris)
{
    if (!size || size > CLIPBOARD_DEFAULT_LIMIT || memchr(data, '\0', size)) return -1;
    size_t off = 0;
    if (gnome) {
        *cut = size >= 4 && !memcmp(data, "cut\n", 4);
        if (*cut) off = 4;
        else if (size >= 5 && !memcmp(data, "copy\n", 5)) off = 5;
        else return -1;
    }
    int cap = 0;
    size_t n = 0, written = 0;
    while (off < size) {
        const char *line = data + off, *lf = memchr(line, '\n', size - off);
        size_t len = lf ? (size_t)(lf - line) : size - off;
        off += len + (lf != NULL);
        if (len && line[len - 1] == '\r') len--;
        if (!len || *line == '#') continue;
        if (len < 8 || strncasecmp(line, "file://", 7)) return -1;
        /* Accept local paths and localhost, never a remote authority. */
        const char *part = line + 7;
        size_t span = len - 7;
        if (span >= 10 && !strncasecmp(part, "localhost/", 10)) { part += 9; span -= 9; }
        char encoded[3 * PATH_MAX], path[PATH_MAX];
        if (part[0] != '/' || span >= sizeof encoded) return -1;
        for (size_t i = 0; i < span; i++) {
            unsigned char c = (unsigned char)part[i];
            if (c <= ' ' || c == 127 || c == '#' || c == '?') return -1;
            if (c == '%') {
                if (span - i < 3 || base_hex_nibble(part[i + 1]) < 0 || base_hex_nibble(part[i + 2]) < 0) return -1;
                i += 2;
            }
        }
        memcpy(encoded, part, span);
        encoded[span] = '\0';
        if (base_percent_path_decode(encoded, path, sizeof path) != 0) return -1;
        if (uris) {
            if (len + 2 > CLIPBOARD_DEFAULT_LIMIT - written ||
                fwrite(line, 1, len, uris) != len || fputs("\r\n", uris) < 0) return -1;
            written += len + 2;
        }
        if (paths) {
            if (!base_grow(paths, &cap, n + 1, sizeof **paths) || !((*paths)[n] = strdup(path))) return -1;
            *count = n + 1;
        }
        n++;
    }
    return n ? 0 : -1;
}

char *clipboard_gnome_to_uris(const char *data, size_t size, size_t *out_size)
{
    char *uris = NULL;
    *out_size = 0;
    FILE *out = open_memstream(&uris, out_size);
    if (!out) return NULL;
    int cut, ok = file_list_walk(data, size, 1, &cut, NULL, NULL, out) == 0;
    if (fclose(out) < 0 || !ok) { free(uris); *out_size = 0; return NULL; }
    return uris;
}

int clipboard_set_files_tracked(const char *const *paths, size_t count, int cut, uint64_t *revision)
{
    if (revision) *revision = 0;
    size_t size;
    char *data = encode_file_list(paths, count, cut ? "cut\n" : "copy\n", &size);
    if (!data) return CLIPBOARD_FAILED;
    int result = set_as(CLIPBOARD_MIME_GNOME, CLIPBOARD_SET_FILES, 0, data, size, revision);
    free(data);
    return result;
}

int clipboard_get_files_tracked(char ***paths, size_t *count, int *cut, uint64_t *revision)
{
    if (revision) *revision = 0;
    *paths = NULL;
    *count = 0;
    *cut = 0;
    int status, fd = -1, gnome;
    size_t size = 0;
    if (wayland_selection()) {
        gnome = 1;
        status = wl_data_clipboard_get(0, CLIPBOARD_MIME_GNOME, &fd, &size);
        if (status == CLIPBOARD_NO_TEXT) {
            gnome = 0;
            status = wl_data_clipboard_get(0, CLIPBOARD_MIME_URI, &fd, &size);
        }
        if (revision && wl_data_clipboard_revision) *revision = wl_data_clipboard_revision() * 2 + 1;
    } else {
        struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_GET_FILES };
        status = clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS);
        if (status != CLIPBOARD_FAILED && revision) *revision = m.generation * 2 + 2;
        if (m.length <= CLIPBOARD_DEFAULT_LIMIT) size = (size_t)m.length;
        gnome = m.selection == CLIPBOARD_FILE_GNOME;
    }
    if (status == CLIPBOARD_OK) {
        const char *data = base_memfd_map_sealed(fd, size, F_SEAL_WRITE, 0);
        if (!data || file_list_walk(data, size, gnome, cut, paths, count, NULL) < 0) {
            for (size_t i = 0; i < *count; i++) free((*paths)[i]);
            free(*paths);
            *paths = NULL;
            *count = 0;
            *cut = 0;
            status = CLIPBOARD_FAILED;
        }
        if (data) munmap((void *)data, size);
    }
    if (fd >= 0) close(fd);
    return status;
}

uint64_t clipboard_files_revision(void)
{
    if (wayland_selection()) return wl_data_clipboard_revision ? wl_data_clipboard_revision() * 2 + 1 : 0;
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_HAS_FILES };
    int status = clipboard_request(&m, NULL, CLIPBOARD_TIMEOUT_MS);
    return status == CLIPBOARD_OK || status == CLIPBOARD_EMPTY || status == CLIPBOARD_NO_TEXT ||
           status == CLIPBOARD_BUSY ? m.generation * 2 + 2 : 0;
}

int clipboard_has_files(void)
{
    if (wayland_selection()) return wl_data_clipboard_has_files && wl_data_clipboard_has_files();
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_HAS_FILES };
    return clipboard_request(&m, NULL, CLIPBOARD_TIMEOUT_MS) == CLIPBOARD_OK;
}

int clipboard_clear(int primary)
{
    if (wayland_selection()) return wl_data_clipboard_clear(primary);
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_CLEAR,
        .selection = primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR };
    return clipboard_request(&m, NULL, CLIPBOARD_TIMEOUT_MS);
}

int clipboard_sync(uint64_t *generation)
{
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_SYNC };
    int result = clipboard_request(&m, NULL, CLIPBOARD_TIMEOUT_MS);
    *generation = m.generation;
    return result;
}

int clipboard_published_wayland(void)
{
    uint64_t generation;
    int status = clipboard_sync(&generation);
    if (status != CLIPBOARD_OK) return status;
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_STATUS };
    status = clipboard_request(&m, NULL, CLIPBOARD_TIMEOUT_MS);
    if (status != CLIPBOARD_OK) return status;
    if (m.length != 1) return CLIPBOARD_FAILED;
    return m.generation == generation ? CLIPBOARD_OK : CLIPBOARD_BUSY;
}

int clipboard_check(uint64_t generation)
{
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_CHECK,
        .generation = generation };
    return clipboard_request(&m, NULL, CLIPBOARD_TIMEOUT_MS);
}

static int guard_message(int socket, const char *text, int directory, const char *expected,
                         const struct base_deadline *deadline)
{
    if (base_deadline_left_ms(deadline) <= 0) { errno = ETIMEDOUT; return -1; }
    char reply[16];
    ssize_t n = base_packet_exchange(socket, text, strlen(text), directory,
                                     reply, sizeof reply, NULL, deadline, BP_STRICT_CMSG);
    return n == (ssize_t)strlen(expected) && memcmp(reply, expected, (size_t)n) == 0 ? 0 : -1;
}

int clipboard_freeze(const char *cgroup)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *path = getenv("LOCACHY_CLIPBOARD_GUARD_SOCKET");
    char address_path[sizeof ((struct sockaddr_un *)0)->sun_path];
    if (!path) {
        if (!runtime || snprintf(address_path, sizeof address_path, "%s/locachy-clipboard-guard.sock", runtime) >= (int)sizeof address_path) return CLIPBOARD_FAILED;
        path = address_path;
    }
    if (path[0] != '/') return CLIPBOARD_FAILED;
    int dir = open(cgroup, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return CLIPBOARD_FAILED;
    int result = CLIPBOARD_FAILED;
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5500 };
    int socket_fd = base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, &deadline);
    if (socket_fd < 0 || guard_message(socket_fd, "begin", dir, "ready", &deadline) < 0) goto done;
    int left = base_deadline_left_ms(&deadline);
    if (left <= 0) goto done;
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_SYNC };
    result = clipboard_request(&m, NULL, left < CLIPBOARD_TIMEOUT_MS ? left : CLIPBOARD_TIMEOUT_MS);
    if (result != CLIPBOARD_OK) goto done;
    result = CLIPBOARD_FAILED;
    /* The compositor writes freeze only while the gate transaction exists;
     * an expired/disconnected transaction cannot perform the side effect. */
    if (guard_message(socket_fd, "commit", -1, "committed", &deadline) == 0) {
        result = CLIPBOARD_OK;
        /* Frozen. A copy that came between the capture and the freezer write
         * (one the gate does not see, as an X11 copy through Xwayland), or a
         * transfer the freeze cut short, gives way to the host's copy of the
         * capture. The freeze stands whatever the answer (an older service
         * does not know RESTORE). */
        struct clipboard_message r = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_RESTORE,
            .generation = m.generation };
        int restored = clipboard_request(&r, NULL, CLIPBOARD_TIMEOUT_MS);
        if (restored != CLIPBOARD_OK)
            say("clipboard: post-freeze restore failed: %s", clipboard_error(restored));
    }
done:
    if (socket_fd >= 0) close(socket_fd);
    close(dir);
    return result;
}

#ifndef N_
#define N_(s) (s)
#endif

const char *clipboard_error(int status)
{
    switch (status) {
    case CLIPBOARD_OK: return "ok";
    case CLIPBOARD_EMPTY: return N_("clipboard is empty");
    case CLIPBOARD_NO_TEXT: return N_("clipboard has no text");
    case CLIPBOARD_BUSY: return N_("clipboard transfer is not complete");
    /* Partial copies: shown on their own (or after "Partly copied: "), never
     * after "Not copied: ". */
    case CLIPBOARD_TRUNCATED:
        return N_("the terminal clipboard got only the beginning; the text is too long for the terminal");
    case CLIPBOARD_TERMINAL_ONLY:
        return N_("the terminal clipboard has it, but paste inside this program does not: the clipboard service did not take it");
    default: return N_("clipboard service unavailable or transfer failed");
    }
}
