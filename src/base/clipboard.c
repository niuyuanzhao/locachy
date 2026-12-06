/* Local access to the host clipboard. No compositor or application is
 * contacted by the caller: even with the display frozen, text is in RAM. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "clipboard.h"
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
    struct base_packet_spec spec = { .max_bytes = sizeof *message, .max_fds = *fd >= 0,
                                     .deadline = &deadline, .flags = BP_STRICT_CMSG };
    int sent = base_packet_sendv(sock, &iov, 1, fd, *fd >= 0, &spec);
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
        if (n == sizeof *message && message->version == CLIPBOARD_VERSION) *fd = -1;
        errno = EPROTO;
        return CLIPBOARD_FAILED;
    }
    *fd = received;
    return (int)message->status;
}

static int get_as(uint32_t operation, int primary, int *fd, size_t *size)
{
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
    if (wayland_selection()) {
        return wl_data_clipboard_get(primary, clipboard_text_mimes[0], fd, size);
    }
    return get_as(CLIPBOARD_GET, primary, fd, size);
}

int clipboard_get_png(int *fd, size_t *size)
{
    if (wayland_selection()) {
        return wl_data_clipboard_get(0, "image/png", fd, size);
    }
    return get_as(CLIPBOARD_GET_PNG, 0, fd, size);
}

static int set_as(uint32_t operation, int primary, const void *text, size_t size)
{
    if (size && !text) { errno = EFAULT; return CLIPBOARD_FAILED; }
    int data = base_memfd_sealed("clipboard-data", size, size ? text : "");
    if (data < 0) return CLIPBOARD_FAILED;
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = operation,
        .selection = primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR, .length = size };
    int fd = data;
    int result = clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS);
    if (fd >= 0 && fd != data) close(fd);
    close(data);
    return result;
}

int clipboard_set(int primary, const void *text, size_t size)
{
    if (tty_backend_active && tty_backend_active() && tty_backend_clipboard_set) {
        /* A mouse selection stays here: the terminal's clipboard is the
         * person's real one (OSC 52 "c"), not a primary selection. */
        if (primary) return set_as(CLIPBOARD_SET, 1, text, size);
        /* The terminal, then the host service that in-program paste reads.
         * The host is always set; a failure of either is reported. */
        int sent = tty_backend_clipboard_set((const char *)text, size);
        int host = set_as(CLIPBOARD_SET, 0, text, size);
        if (sent < 0) return CLIPBOARD_FAILED;
        if (sent > 0) return host == CLIPBOARD_OK ? CLIPBOARD_TRUNCATED : CLIPBOARD_FAILED;
        return host == CLIPBOARD_OK ? CLIPBOARD_OK : CLIPBOARD_TERMINAL_ONLY;
    }
    if (wayland_selection()) {
        return wl_data_clipboard_set(primary, clipboard_text_mimes[0], text, size);
    }
    return set_as(CLIPBOARD_SET, primary, text, size);
}

int clipboard_set_png(const void *png, size_t size)
{
    if (wayland_selection()) {
        return wl_data_clipboard_set(0, "image/png", png, size);
    }
    return set_as(CLIPBOARD_SET_PNG, 0, png, size);
}

int clipboard_clear(int primary)
{
    if (wayland_selection()) {
        return wl_data_clipboard_clear(primary);
    }
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_CLEAR,
        .selection = primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR };
    int fd = -1;
    int result = clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS);
    if (fd >= 0) close(fd);
    return result;
}

int clipboard_sync(uint64_t *generation)
{
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_SYNC };
    int fd = -1;
    int result = clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS);
    if (fd >= 0) close(fd);
    *generation = m.generation;
    return result;
}

int clipboard_check(uint64_t generation)
{
    struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_CHECK,
        .generation = generation };
    int fd = -1;
    int result = clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS);
    if (fd >= 0) close(fd);
    return result;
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
    int received = -1;
    result = clipboard_request(&m, &received, left < CLIPBOARD_TIMEOUT_MS ? left : CLIPBOARD_TIMEOUT_MS);
    if (received >= 0) close(received);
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
        int none = -1;
        clipboard_request(&r, &none, CLIPBOARD_TIMEOUT_MS);
        if (none >= 0) close(none);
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
