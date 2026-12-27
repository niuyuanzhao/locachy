/* Kernel event sources (base.h): the kobject uevent netlink socket shared by
 * drives, battery-history, modload and init, and bounded inotify record drains. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <linux/netlink.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "daemon-helpers.h"
#include "exec.h"
#include "internal.h"
#include "file-io.h"

int base_inotify_open(const struct base_watch_spec *spec, size_t n, int *wds)
{
    if (!spec && n) { errno = EINVAL; return -1; }
    if (wds) for (size_t i = 0; i < n; i++) wds[i] = -1;
    int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd < 0) return -1;
    for (size_t i = 0; i < n; i++) {
        int wd = inotify_add_watch(fd, spec[i].path, spec[i].mask);
        if (wd < 0) {
            base_close(fd);
            if (wds) while (i) wds[--i] = -1;
            return -1;
        }
        if (wds) wds[i] = wd;
    }
    return fd;
}

int base_uevent_open(unsigned groups, int type, int rcvbuf, int receive_credentials)
{
    int fd = socket(AF_NETLINK, type, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    int one = 1;
    const struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = groups };
    if (receive_credentials && setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof one) < 0) goto fail;
    if (rcvbuf > 0 && setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof rcvbuf) < 0)
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    if (bind(fd, (const struct sockaddr *)&sa, sizeof sa) == 0) return fd;
fail:
    base_close(fd);
    return -1;
}

int open_uevent_socket_groups(unsigned int groups)
{
    return base_uevent_open(groups, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 256 * 1024, 0);
}

int open_uevent_socket(void)
{
    return open_uevent_socket_groups(1u);
}

static const char *next_field(const char *field, const char *end)
{
    const char *nul = memchr(field, '\0', (size_t)(end - field));
    return nul ? nul + 1 : end;
}

int base_uevent_drain(int fd, base_uevent_visit visit, void *arg, int *overflow)
{
    char buf[8192];
    if (overflow) *overflow = 0;
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOBUFS) { if (overflow) *overflow = 1; continue; }
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -1;
        }
        if (n == 0) { errno = EPROTO; return -1; }
        if ((size_t)n > sizeof buf) { if (overflow) *overflow = 1; continue; }
        const char *end = buf + n, *first = next_field(buf, end), *start = buf;
        int udev = n >= 8 && !memcmp(buf, "libudev", 8);
        if (udev) {
            start = buf + 8;
            /* libudev's actual properties_offset is native-endian. Also
             * accept the property-only form used by simpler senders. */
            if (n >= 40 && !memcmp(buf + 8, "\xfe\xed\xca\xfe", 4)) {
                uint32_t off;
                memcpy(&off, buf + 16, sizeof off);
                if (off < 24 || off >= (size_t)n) continue;
                start = buf + off;
            }
        } else if (memchr(buf, '@', (size_t)(first - buf))) {
            if (first == end && end[-1]) continue;
            start = first;
        }
        const char *header = !udev && start != buf ? buf : NULL;
        if (!visit) continue;
        for (const char *p = start, *next; p < end; p = next) {
            next = next_field(p, end);
            if (next == end && end[-1]) break;
            visit(header, udev, p, arg);
        }
        visit(header, udev, NULL, arg); /* finish it */
    }
}

struct subsystem_match { const char *name; int seen; };

static void match_subsystem(const char *header, int udev, const char *field, void *arg)
{
    (void)header;
    (void)udev;
    struct subsystem_match *m = arg;
    if (field && !strncmp(field, "SUBSYSTEM=", 10) && !strcmp(field + 10, m->name)) m->seen = 1;
}

int base_drain_uevents(int fd, const char *subsystem, int *overflow)
{
    if (overflow) *overflow = 0;
    if (!subsystem || strlen(subsystem) >= 54) { errno = EINVAL; return -1; }
    struct subsystem_match m = { .name = subsystem };
    return base_uevent_drain(fd, match_subsystem, &m, overflow) < 0 ? -1 : m.seen;
}

int base_inotify_drain(int fd, unsigned max_reads,
                       void (*visit)(const struct inotify_event *, void *), void *arg)
{
    union { struct inotify_event alignment; char bytes[4096]; } events;
    int changed = 0;
    /* A zero budget drains a nonblocking fd to EAGAIN. */
    for (unsigned i = 0; !max_reads || i < max_reads; i++) {
        ssize_t n = read(fd, events.bytes, sizeof events.bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) { if (!n) errno = EIO; return -1; }
        for (size_t off = 0; off < (size_t)n;) {
            size_t left = (size_t)n - off;
            const struct inotify_event *ev = (const void *)(events.bytes + off);
            if (left < sizeof *ev || ev->len > left - sizeof *ev ||
                ev->len % _Alignof(struct inotify_event) || (ev->len && !memchr(ev->name, 0, ev->len))) {
                errno = EIO;
                return -1;
            }
            if (visit) visit(ev, arg);
            off += sizeof *ev + ev->len;
        }
        changed = 1;
    }
    return changed;
}

struct inotify_match { const char *const *names; size_t count; int changed; };

static void match_event(const struct inotify_event *ev, void *arg)
{
    struct inotify_match *m = arg;
    if (ev->mask & (IN_Q_OVERFLOW | IN_IGNORED)) m->changed = 1;
    for (size_t i = 0; ev->len && !m->changed && i < m->count; i++)
        if (m->names[i] && !strcmp(ev->name, m->names[i])) m->changed = 1;
}

int base_inotify_names_changed(int fd, const char *const *names, size_t count)
{
    struct inotify_match m = { names, count, 0 };
    return base_inotify_drain(fd, 8, match_event, &m) < 0 || m.changed;
}

int base_inotify_name_changed(int fd, const char *name)
{
    return base_inotify_names_changed(fd, &name, 1);
}

int base_udev_wait_and_trigger(const struct base_child_spec *trigger, int timeout_ms, int settle_ms)
{
    if (!trigger || !trigger->argv || !trigger->argv[0] || timeout_ms <= 0 || settle_ms < 0) { errno = EINVAL; return -1; }
    if (access(trigger->argv[0], X_OK) < 0) return -1;
    /* Subscribe to the parent too: udev-client may not have made its directory
     * yet. Re-evaluate on changes to the service configuration or socket. */
    const unsigned entries = IN_CREATE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM;
    char confdir[4096];
    if (base_path_parent(RC_CONF, confdir, sizeof confdir) < 0) return -1;
    struct pollfd changes = { .events = POLLIN };
    for (;;) {
        const struct base_watch_spec run = { "/run", entries };
        changes.fd = base_inotify_open(&run, 1, NULL);
        if (changes.fd < 0) return -1;
        int conf = inotify_add_watch(changes.fd, confdir, entries | IN_CLOSE_WRITE);
        int conf_error = conf < 0 ? errno : 0;
        int wd = inotify_add_watch(changes.fd, "/run/udev", entries | IN_DELETE_SELF | IN_MOVE_SELF);
        int error = wd < 0 ? errno : 0;
        int ready = access("/run/udev/control", F_OK) == 0;
        if (!ready && !rc_has("service_udev")) error = ENODEV;
        else if (!ready && conf_error) error = conf_error;
        else if (!ready && (!error || error == ENOENT)) {
            /* If the directory appeared between add_watch and the probe, arm
             * its own watch now. Otherwise the parent watch will wake us. */
            if (wd >= 0 || access("/run/udev", F_OK) != 0) {
                int result = poll(&changes, 1, -1);
                error = result < 0 ? errno : (changes.revents & POLLIN) ? 0 : EIO;
            } else error = 0;
        }
        base_close(changes.fd);
        if (ready) break;
        if (error && error != EINTR) { errno = error; return -1; }
    }
    char *const settle[] = { "/usr/bin/udevadm", "settle", NULL };
    struct base_child_spec command = *trigger;
    if (settle_ms && access("/run/udev/locachy-settled", F_OK) == 0) {
        command.argv = settle;
        timeout_ms = settle_ms;
    }
    /* Bound the udevadm command itself, not the order of startup. */
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + timeout_ms };
    command.deadline = &deadline;
    return base_child_run(&command);
}
