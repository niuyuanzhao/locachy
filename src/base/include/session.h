/* App-owned session policy. The descriptor is created by process 1, never
 * opened by pathname or passed to a network worker. Calls fail closed without
 * it. Poll base_session_fd alongside input; a change requires input-cancel. */
#ifndef LOCACHY_SESSION_H
#define LOCACHY_SESSION_H

#include <stddef.h>
#include <sys/types.h>
#include <sys/uio.h>
#include "file-io.h"

int base_session_fd(void);
/* 1: policy changed (cancel input), 0: unchanged, -1: owner channel gone. */
int base_session_service(void);
int base_session_input_allowed(void);
/* Call only after all remote keys/buttons and queued input have been cleared. */
int base_session_input_cancelled(void);
/* Idempotent, owned by this app generation; not inherited by children. */
int base_sleep_inhibit(int enabled);
/* A link to another computer (extdisplay): while it is held, process 1 takes
 * the screen away but does not freeze this program, so the link stays up;
 * remote input still follows the policy. LINK: what the screen shows is the
 * other computer's, so the local keys for home, the lock and a switch wait.
 * BACKGROUND: they work, the program only goes on behind. A report, not a
 * request: no answer is awaited.
 * While this computer is shown on another one (base_display_hold) such a
 * program keeps a screen here and the rest of the session is in the view: home
 * from here leads there, with the keyboard and the mouse, and the home key at
 * home there leads back. */
enum base_hold { BASE_HOLD_NONE, BASE_HOLD_LINK, BASE_HOLD_BACKGROUND };
int base_session_hold(enum base_hold hold);
/* Authoritative Caps Lock sync for a negotiated link (extdisplay): desired
 * 0/1 sets Caps Lock without touching Num Lock; -1 queries availability and
 * current Caps Lock state (0/1), or -1 when unavailable/refused. */
int base_session_caps(int desired);

/* Local packet transport. The sender retains its FDs. On successful receive,
 * the caller owns the returned close-on-exec FDs; truncation or excess FDs
 * reject the whole message and close every received FD. Payload is raw bytes.
 * flags is zero or MSG_DONTWAIT. */
int base_packet_send(int fd, const void *buf, size_t len, const int *fds, size_t count, int flags);
/* Format one nonempty packet of at most 512 bytes, without adding a newline.
 * Use send_fd = -1 for no FD; flags as in base_packet_send. */
int base_packet_printf(int fd, int send_fd, int flags, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
ssize_t base_packet_recv(int fd, void *buf, size_t len, int *fds, size_t capacity, size_t *count, int flags);
/* NUL-separated fields, without the final NUL on the wire. The split buffer
 * must include storage for the NUL at buf[len]. */
ssize_t base_packet_pack(char *buf, size_t size, const char *const fields[]);
int base_packet_fields(char *buf, size_t len, char **fields, int max);
int base_socket_is(int fd, int family, int type);

enum base_packet_flags { BP_NONBLOCK = 1, BP_STRICT_CMSG = 2, BP_CREDENTIALS = 4 };
struct base_packet_spec {
    size_t min_bytes, max_bytes, min_fds, max_fds;
    unsigned flags;
    const struct base_deadline *deadline;
};
struct base_peer_id { pid_t pid; uid_t uid; gid_t gid; };
struct base_packet_result { size_t nfds; int has_cred; struct base_peer_id cred; };
/* BP_NONBLOCK overrides the deadline (one nonblocking attempt). On receive,
 * BP_CREDENTIALS requires SCM_CREDENTIALS; enable SO_PASSCRED on the socket
 * before messages are queued. On send it attaches the sender's credentials. */
int base_packet_sendv(int fd, const struct iovec *iov, size_t niov, const int *fds,
                      size_t nfds, const struct base_packet_spec *s);
ssize_t base_packet_recvv(int fd, const struct iovec *iov, size_t niov, int *fds,
                          const struct base_packet_spec *s, struct base_packet_result *r);
int base_unix_connect(const char *path, int type, const struct base_deadline *d);
/* Sends exactly once; optional reply FD is set to -1 if none was passed. */
ssize_t base_packet_exchange(int fd, const void *req, size_t req_len, int send_fd,
                             void *reply, size_t reply_cap, int *recv_fd,
                             const struct base_deadline *d, unsigned flags);

enum base_unix_policy_flags { BASE_UNIX_ALLOW_NO_PIDFD = 1 };
struct base_unix_policy {
    const uid_t *uids;
    size_t nuids;
    const char *proc_root;
    unsigned flags;
    int (*admit)(const struct base_peer_id *, const char *cgroup, void *);
    void *arg;
};
struct base_unix_peer { struct base_peer_id id; int pidfd; char cgroup[512], comm[64]; };
/* Empty uid list imposes no UID restriction. admit must return >0 to allow.
 * The explicit fallback permits an unpinned (and potentially recycled) PID
 * only when the kernel does not implement SO_PEERPIDFD. */
int base_unix_peer(int fd, const struct base_unix_policy *p, struct base_unix_peer *out);
void base_unix_peer_close(struct base_unix_peer *p);
/* Extract the first owner component after a cgroup prefix, without the rest
 * of the subgroup path: 1 found, 0 absent, -1 invalid or buffer too small. */
int base_cgroup_peer_name(const char *cgroup, const char *prefix, char *out, size_t cap);

enum base_native_target { BASE_NATIVE_NONE, BASE_NATIVE_FILE, BASE_NATIVE_FOLDER, BASE_NATIVE_PAGE };
/* SEAT: a session with a compositor of its own, which has the whole seat as an
 * exclusive one (locachy-seat BINARY). Where that cannot be, in a view, process
 * 1 alone opens it as one window of the shared display (its argument says so):
 * it reports no first window, and is raised by window_id. */
enum base_native_flags { BASE_NATIVE_ALLOW_DIR = 1, BASE_NATIVE_ALLOW_NEW = 2,
                         BASE_NATIVE_DIRECT_ONLY = 4, BASE_NATIVE_HOLD_LINK = 8, BASE_NATIVE_SEAT = 16 };
#define BASE_NATIVE_TARGET_MAX 1024
struct base_native_program {
    const char *program, *title, *binary, *argument;
    int single;
    enum base_native_target target;
    int floating;
    unsigned flags;
    const char *window_id; /* its window's app id; NULL: the one process 1 gives it */
};
const struct base_native_program *base_native_find(const char *program);
/* check_fs is false for client-side lexical validation, true at launch. */
int base_native_validate(const struct base_native_program *p, const char *target, int check_fs);
int base_native_window_capable(const char *name);
int base_native_window_name(const char *name);
int base_native_binary_has_flags(const char *binary, unsigned flags);
enum base_cgroup_peer_kind { BASE_PEER_HOST, BASE_PEER_WINDOW, BASE_PEER_CONTAINER, BASE_PEER_UNKNOWN };
enum base_cgroup_peer_kind base_cgroup_peer_kind(const char *cgroup);

#define OPEN_NAME 64 /* container names, with the NUL */

#ifdef CONFIG_GIO
struct base_window_ref {
    const char *app_id, *title;
    const struct base_window_ref *parent;
};
int base_window_owner(const struct base_window_ref *window, char *out, size_t size);
void base_window_owner_invalidate(void);

struct base_open_candidate { char name[OPEN_NAME], label[256]; };
struct base_open_choice {
    struct base_open_candidate *items;
    size_t count;
    const char *preferred; /* rule or sole MIME candidate, owned by items */
    int rule, ask, all; /* rule: OPEN_*; all: listing all containers, not MIME matches */
};
/* max is the caller's display limit. all requests an expanded listing; an
 * empty MIME list also falls back to listing all containers. */
int base_open_choose(const char *type, size_t max, int all, struct base_open_choice *out);
void base_open_choice_clear(struct base_open_choice *out);
#endif

#define BASE_OPEN_HOST_SOCKET "/run/locachy/open/socket"
#define BASE_OPEN_CONTAINER_SOCKET "/run/locachy-open/socket"
/* One host-open request, with no retry on a possibly accepted request.
 * Returns 0 on ok, -1 for transport failure before sending, -2 for refusal
 * or no reply, and -3 for invalid request data; reports a reason in why. */
int base_open_request(const char *path, const char *with, const char *target,
                      int timeout_ms, char *why, size_t size);

#endif
