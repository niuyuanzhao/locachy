/*
 * seat: bridge between LOCachy's process 1 switcher and Wayland compositors
 * (cage, labwc) using the seatd protocol (libseat backend).
 *
 * It links base.h so process 1 treats it as a normal payload (frozen on
 * Super+Esc, memory pushed to swap, restored on switch back). It runs a
 * private seatd server on $SEATD_SOCK, has udevd (udev-client) describe the
 * input and display devices for libinput, launches the compositor, and
 * coordinates DRM master and seat transitions.
 *
 * With labwc, the shared compositor, it also starts its host clients:
 * labwc-control (the containers' display locachy-0, window control, screens),
 * locachy-bar (status bar, input method) and swaybg (the wallpaper). Process 1 is told
 * "display-ready" once both wayland-0 and locachy-0 are there, and the shared
 * Xwayland's display (XWAYLAND.md) or its time is up. Its gestures
 * (/usr/local/lib/locachy/gestures) run while it is on the screen.
 */
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base.h"
#include "internal.h"

#define CLIENT_EVENT(opcode) (opcode)
#define SERVER_EVENT(opcode) ((opcode) + (1 << 15))

#define CLIENT_OPEN_SEAT      CLIENT_EVENT(1)
#define CLIENT_CLOSE_SEAT     CLIENT_EVENT(2)
#define CLIENT_OPEN_DEVICE    CLIENT_EVENT(3)
#define CLIENT_CLOSE_DEVICE   CLIENT_EVENT(4)
#define CLIENT_DISABLE_SEAT   CLIENT_EVENT(5)
#define CLIENT_PING           CLIENT_EVENT(7)

#define SERVER_SEAT_OPENED      SERVER_EVENT(1)
#define SERVER_SEAT_CLOSED      SERVER_EVENT(2)
#define SERVER_DEVICE_OPENED    SERVER_EVENT(3)
#define SERVER_DEVICE_CLOSED    SERVER_EVENT(4)
#define SERVER_DISABLE_SEAT     SERVER_EVENT(5)
#define SERVER_ENABLE_SEAT      SERVER_EVENT(6)
#define SERVER_PONG             SERVER_EVENT(7)
#define SERVER_SEAT_DISABLED    SERVER_EVENT(9)
#define SERVER_ERROR            SERVER_EVENT(0x7FFF)

struct proto_header {
    uint16_t opcode;
    uint16_t size;
} __attribute__((packed));

struct proto_server_device_opened {
    int device_id;
} __attribute__((packed));

struct proto_server_error {
    int error_code;
} __attribute__((packed));

struct seat_dev {
    int id;
    int fd;
    char path[128];
    int is_drm;
};

static struct seat_dev devs[64];
static int ndevs, next_dev_id = 1;
static int active_seat = 1;
static int disable_ack_received;
static char seat_display_card[64];

static void seat_load_display_card(void)
{
    seat_display_card[0] = '\0';
    const char *env = getenv("LOCACHY_DRM_CARD");
    if (env && *env) {
        snprintf(seat_display_card, sizeof seat_display_card, "%s", env);
        return;
    }
    rc_get("display_card", seat_display_card, sizeof seat_display_card);
}

static int seat_drm_allowed(const char *path)
{
    if (!seat_display_card[0] || strcmp(seat_display_card, "auto") == 0) {
        return 1;
    }
    if (screen_card_matches(path, seat_display_card)) {
        return 1;
    }
    /* Block non-matching DRM cards only when at least one matching card exists
     * on the system, so a stale display_card setting cannot leave a black screen. */
    char matched[64];
    if (screen_select_card_path(seat_display_card, matched, sizeof matched) == 0 &&
        access(matched, F_OK) == 0) {
        return 0;
    }
    return 1;
}

/* The input and display devices described by udevd (udev-client) before the
 * compositor looks for them: libinput takes only the devices udevd has
 * described. Then the pointer settings of rc.conf. */
static void describe_devices(void)
{
    for (int i = 0; i < 100 && access("/run/udev/control", F_OK) != 0; i++) {
        usleep(100000);
    }
    if (access("/run/udev/control", F_OK) != 0) {
        say("seat: no udevd (service_udev): the compositor will find no keyboard or pointer");
    } else if (access("/run/udev/locachy-settled", F_OK) == 0) {
        /* udev-client already completed full coldplug trigger+settle at boot;
         * wait only for any in-flight queue items instead of re-triggering. */
        if (system("timeout 5 /usr/bin/udevadm settle") != 0) {
            say("seat: udevadm settle failed");
        }
    } else if (system("timeout 30 /usr/bin/udevadm trigger --action=add --subsystem-match=input "
                      "--subsystem-match=drm --settle") != 0) {
        say("seat: udevadm trigger failed");
    }
    /* init already ran settings --apply at boot; skip duplicating it when the
     * generated labwc config is already in place. */
    if (access(LABWC_RC, R_OK) != 0) {
        pid_t pid = fork();
        if (pid == 0) {
            execl("/usr/local/bin/settings", "settings", "--apply", (char *)NULL);
            _exit(127);
        }
        if (pid < 0) {
            say("seat: cannot run settings --apply: %s", strerror(errno));
        } else {
            int st = 0;
            pid_t r;
            do {
                r = waitpid(pid, &st, 0);
            } while (r < 0 && errno == EINTR);
            if (r != pid) {
                say("seat: waitpid for settings --apply failed: %s", strerror(errno));
            } else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                if (WIFEXITED(st)) {
                    say("seat: settings --apply failed (exit %d)", WEXITSTATUS(st));
                } else {
                    say("seat: settings --apply terminated by signal %d", WTERMSIG(st));
                }
            }
        }
    }
}

static int send_fd(int sock, uint16_t opcode, const void *data, size_t len, int fd)
{
    struct proto_header hdr = { .opcode = opcode, .size = (uint16_t)len };
    struct iovec iov[2] = {
        { .iov_base = &hdr, .iov_len = sizeof hdr },
        { .iov_base = (void *)data, .iov_len = len }
    };
    char cmsg_buf[CMSG_SPACE(sizeof(int))] = { 0 };
    struct msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = len > 0 ? 2 : 1,
    };
    if (fd >= 0) {
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof cmsg_buf;
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
    }
    return sendmsg(sock, &msg, MSG_NOSIGNAL) > 0 ? 0 : -1;
}

static int send_msg(int sock, uint16_t opcode, const void *data, size_t len)
{
    return send_fd(sock, opcode, data, len, -1);
}

static void send_err(int sock, int err)
{
    struct proto_server_error e = { .error_code = err };
    send_msg(sock, SERVER_ERROR, &e, sizeof e);
}

static void seat_control_message(int ctl, char *msg, int len, int *fds, int n, int taking);

/* DRM master from process 1, within 400 ms; other messages (e.g. "keys" or
 * a fresh "desktop-wait") may precede the reply. */
static int request_master(int ctl)
{
    if (ctl < 0) return 0;
    if (control_send(ctl, "master", 6, NULL, 0) < 0) return -1;
    double deadline = uptime() + 0.4;
    for (int left; (left = (int)((deadline - uptime()) * 1000)) > 0;) {
        struct pollfd p = { .fd = ctl, .events = POLLIN };
        if (poll(&p, 1, left) <= 0 || !(p.revents & POLLIN)) break;
        char msg[CONTROL_MAX];
        int fds[CONTROL_MAX_FDS], nfds = 0;
        int len = control_recv(ctl, msg, sizeof msg, fds, &nfds);
        if (len == 8 && strcmp(msg, "mastered") == 0) {
            for (int i = 0; i < nfds; i++) close(fds[i]);
            return 0;
        }
        if (len <= 0) {
            for (int i = 0; i < nfds; i++) close(fds[i]);
            break;
        }
        seat_control_message(ctl, msg, len, fds, nfds, 1);
    }
    say("seat: process 1 did not hand over DRM master");
    return -1;
}

static int drop_all_devices(void)
{
    double deadline = uptime() + 0.10;
    for (int i = 0; i < ndevs; i++) {
        if (!devs[i].is_drm) continue;
        while (ioctl(devs[i].fd, DRM_IOCTL_DROP_MASTER, 0) < 0) {
            if (errno == EINVAL || errno == EACCES) break; /* already not master */
            if (uptime() >= deadline) {
                say("seat: cannot drop DRM master on %s: %m", devs[i].path);
                return -1;
            }
            usleep(1000);
        }
    }
    return 0;
}

/* Before the compositor is told to disable its seat, as seatd's
 * seat_disable_client deactivates the devices first: every input device is
 * revoked (EVIOCREVOKE, which also cuts the compositor's copies), so that a
 * compositor that hangs or ignores the request reads no key typed elsewhere.
 * A revoked device stays listed until the compositor closes it; it opens
 * the device again when it is enabled (an evdev device is never reactivated). */
static void revoke_input_devices(void)
{
    for (int i = 0; i < ndevs; i++) {
        if (!devs[i].is_drm && ioctl(devs[i].fd, EVIOCREVOKE, NULL) < 0 && errno != ENODEV) {
            say("seat: cannot revoke %s: %m", devs[i].path);
        }
    }
}

static int acquire_drm_masters(void)
{
    for (int i = 0; i < ndevs; i++) {
        if (devs[i].is_drm && ioctl(devs[i].fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
            say("seat: cannot acquire DRM master on %s: %m", devs[i].path);
            drop_all_devices();
            return -1;
        }
    }
    return 0;
}

static void handle_client_msg(int cfd)
{
    struct proto_header hdr;
    ssize_t n = recv(cfd, &hdr, sizeof hdr, MSG_DONTWAIT);
    if (n <= 0) {
        return;
    }
    uint8_t payload[512];
    if (hdr.size > sizeof payload) {
        return;
    }
    if (n != sizeof hdr || hdr.size > sizeof payload) {
        send_err(cfd, EPROTO);
        return;
    }
    if (hdr.size > 0 && recv(cfd, payload, hdr.size, MSG_WAITALL) != hdr.size) {
        send_err(cfd, EPROTO);
        return;
    }

    switch (hdr.opcode) {
    case CLIENT_OPEN_SEAT: {
        const char *seat_name = "seat0";
        uint16_t slen = (uint16_t)(strlen(seat_name) + 1);
        char resp[64];
        memcpy(resp, &slen, 2);
        memcpy(resp + 2, seat_name, slen);
        send_msg(cfd, SERVER_SEAT_OPENED, resp, 2 + slen);
        if (active_seat) {
            send_msg(cfd, SERVER_ENABLE_SEAT, NULL, 0);
        }
        break;
    }
    case CLIENT_OPEN_DEVICE: {
        uint16_t plen;
        if (hdr.size < sizeof plen || ndevs == 64) {
            send_err(cfd, EINVAL);
            break;
        }
        memcpy(&plen, payload, sizeof plen);
        if (plen == 0 || plen > hdr.size - sizeof plen || plen >= 128) {
            send_err(cfd, EINVAL);
            break;
        }
        /* As seatd's seat_open_device: none while the seat is disabled
         * (EPERM), and only an input or display device, its path resolved
         * (realpath) and opened without following a link. */
        if (!active_seat) {
            send_err(cfd, EPERM);
            break;
        }
        char asked[128], path[PATH_MAX];
        snprintf(asked, sizeof asked, "%.*s", (int)plen, (char *)payload + 2);
        if (realpath(asked, path) == NULL) {
            send_err(cfd, errno);
            break;
        }
        if (strncmp(path, "/dev/dri/", 9) != 0 && strncmp(path, "/dev/input/event", 16) != 0) {
            send_err(cfd, ENOENT);
            break;
        }
        int is_drm = (strstr(path, "/dri/card") != NULL);
        if (is_drm && !seat_drm_allowed(path)) {
            say("seat: skipping %s (display_card=%s)", path, seat_display_card);
            send_err(cfd, EACCES);
            break;
        }
        int dev_fd = open(path, O_RDWR | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (dev_fd >= 0 && (fstat(dev_fd, &st) < 0 || !S_ISCHR(st.st_mode))) {
            close(dev_fd);
            dev_fd = -1;
            errno = ENOENT;
        }
        if (dev_fd < 0) {
            send_err(cfd, errno);
        } else {
            if (is_drm && active_seat && ioctl(dev_fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
                int error = errno;
                close(dev_fd);
                send_err(cfd, error);
                break;
            }
            int id = next_dev_id++;
            if (ndevs < 64) {
                devs[ndevs].id = id;
                devs[ndevs].fd = dev_fd;
                snprintf(devs[ndevs].path, sizeof devs[ndevs].path, "%.127s", path);
                devs[ndevs].is_drm = is_drm;
                ndevs++;
            }
            struct proto_server_device_opened resp = { .device_id = id };
            send_fd(cfd, SERVER_DEVICE_OPENED, &resp, sizeof resp, dev_fd);
        }
        break;
    }
    case CLIENT_CLOSE_DEVICE: {
        int id;
        if (hdr.size != sizeof id) {
            send_err(cfd, EINVAL);
            break;
        }
        memcpy(&id, payload, sizeof id);
        for (int i = 0; i < ndevs; i++) {
            if (devs[i].id == id) {
                if (devs[i].is_drm) {
                    ioctl(devs[i].fd, DRM_IOCTL_DROP_MASTER, 0);
                }
                close(devs[i].fd);
                devs[i] = devs[--ndevs];
                break;
            }
        }
        send_msg(cfd, SERVER_DEVICE_CLOSED, NULL, 0);
        break;
    }
    case CLIENT_DISABLE_SEAT: {
        disable_ack_received = 1;
        send_msg(cfd, SERVER_SEAT_DISABLED, NULL, 0);
        break;
    }
    case CLIENT_PING: {
        send_msg(cfd, SERVER_PONG, NULL, 0);
        break;
    }
    case CLIENT_CLOSE_SEAT: {
        send_msg(cfd, SERVER_SEAT_CLOSED, NULL, 0);
        break;
    }
    default:
        send_err(cfd, EINVAL);
        break;
    }
}

/* A host client, given the display and its private seat link, if any. */
static pid_t start_client(const char *path, int fd, const char *env)
{
    if (access(path, X_OK) != 0) {
        say("seat: %s is not installed", path);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setenv("WAYLAND_DISPLAY", "wayland-0", 1);
        if (fd >= 0) {
            char number[16];
            fcntl(fd, F_SETFD, 0); /* kept across exec */
            snprintf(number, sizeof number, "%d", fd);
            setenv(env, number, 1);
        }
        execl(path, path, (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* The keyboards process 1 lends with the seat ("take", "keys"), passed on to
 * locachy-bar, which reads no input device of its own: what process 1
 * revokes when it takes the seat back (EVIOCREVOKE) it revokes in the bar
 * too, as it does for every program it lends them to. seat keeps a copy of
 * each, to give a bar started later, and the locks (Caps and Num Lock)
 * process 1 gave with them (-1: none given), passed on as it gave them. */
#define MAX_KEYBOARDS 8
static int keyboards[MAX_KEYBOARDS], nkeyboards, bar_keys = -1, lent_locks = -1;
static int is_labwc, window_requests = -1;

/* Process 1 owns the wait panel's lifetime. The seat caches its visible
 * generation on the private keyboard link (also across a bar self-exec). */
static uint64_t desktop_wait_generation;

static int desktop_generation(const char *text, uint64_t *generation)
{
    uint64_t value = 0;
    if (!*text) return 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return 0;
        unsigned int digit = (unsigned int)(*text - '0');
        if (value > (UINT64_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    *generation = value;
    return 1;
}

static void desktop_wait_lost(int ctl)
{
    if (ctl >= 0) {
        int sent;
        do {
            sent = control_send_fields(ctl, (const char *const[]){ "desktop-wait-lost", NULL });
        } while (sent < 0 && errno == EINTR);
    }
}

static void bar_link_lost(int ctl)
{
    say("seat: locachy-bar's link is unavailable");
    if (bar_keys >= 0) close(bar_keys);
    bar_keys = -1;
    desktop_wait_generation = 0;
    desktop_wait_lost(ctl);
}

static int desktop_generation_send(int fd, const char *verb, uint64_t generation)
{
    char number[24];
    snprintf(number, sizeof number, "%llu", (unsigned long long)generation);
    const char *const fields[] = { verb, number, NULL };
    int sent;
    do {
        sent = control_send_fields(fd, fields);
    } while (sent < 0 && errno == EINTR);
    return sent;
}

static void desktop_wait_publish(int ctl)
{
    uint64_t generation = desktop_wait_generation;
    if (bar_keys < 0) {
        /* Process 1 may have missed the loss before it captured the desktop. */
        if (generation) desktop_wait_lost(ctl);
        desktop_wait_generation = 0;
    } else if (desktop_generation_send(bar_keys, "desktop-wait", generation) < 0) {
        bar_link_lost(ctl);
    }
}

static void desktop_wait_replay(int ctl)
{
    if (active_seat && desktop_wait_generation) desktop_wait_publish(ctl);
}

static void seat_activate(int ctl)
{
    active_seat = 1;
    desktop_wait_replay(ctl); /* only a new wait received during this take */
}

static void seat_release(int ctl)
{
    active_seat = 0;
    if (desktop_wait_generation) {
        desktop_wait_generation = 0;
        desktop_wait_publish(ctl);
    }
}

static void seat_notify(int requests, const char *msg)
{
    if (requests >= 0 && send(requests, msg, strlen(msg), MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
        say("seat: could not notify labwc-control (%s): %m", msg);
        shutdown(requests, SHUT_RDWR); /* the helper stops watching idleness */
    }
}

static void send_keyboards(int ctl)
{
    char msg[16] = "keys";
    int len = lent_locks >= 0 ? snprintf(msg, sizeof msg, "keys%c%d", 0, lent_locks) : 4;
    if (bar_keys >= 0 && control_send(bar_keys, msg, (size_t)len, keyboards, nkeyboards) < 0) {
        say("seat: cannot pass the keyboards to locachy-bar: %s", strerror(errno));
        bar_link_lost(ctl);
    }
}

/* Process 1's container states for the bar's launcher: "apps" and the rows
 * home reads with "apps?" (apps_list), pushed whenever one changes. The
 * last one is kept for a bar that asks again ("apps?": after it starts or
 * runs a new build in place); 0: none received yet. */
static char bar_apps[CONTROL_MAX];
static int bar_apps_len;

static void bar_apps_send(int ctl)
{
    if (bar_keys >= 0 && bar_apps_len > 0 &&
        control_send(bar_keys, bar_apps, (size_t)bar_apps_len, NULL, 0) < 0) {
        bar_link_lost(ctl);
    }
}

static int bar_locks_seen; /* a "locks" from the bar was read (its answer to a release) */

/* The bar reports locks (its grab may hide them from process 1), activity,
 * and wait-panel actions. A query after self-exec only replays a panel that
 * still belongs to the active seat; the container states are replayed
 * whether the seat is active or not. */
static void bar_reports(int ctl)
{
    char msg[64];
    int fds[CONTROL_MAX_FDS], nfds = 0, len = -1;
    while (bar_keys >= 0 && (len = control_recv(bar_keys, msg, sizeof msg, fds, &nfds)) > 0) {
        for (int i = 0; i < nfds; i++) close(fds[i]);
        if (nfds || len >= (int)sizeof msg - 1 || msg[len - 1] == '\0') continue;
        char *end = msg, *fields[3];
        int n = control_fields(msg, len, fields, 3);
        if (n == 1 && strcmp(fields[0], "activity") == 0) {
            if (is_labwc && active_seat) seat_notify(window_requests, "bar-activity");
            continue;
        }
        if (n == 1 && strcmp(fields[0], "released") == 0) {
            bar_locks_seen = 1;
            continue;
        }
        if (len == sizeof "desktop-wait?" - 1 && strcmp(fields[0], "desktop-wait?") == 0) {
            desktop_wait_replay(ctl);
            continue;
        }
        if (len == sizeof "apps?" - 1 && strcmp(fields[0], "apps?") == 0) {
            bar_apps_send(ctl);
            continue;
        }
        if (n == 2 && strcmp(fields[0], "desktop-close") == 0) {
            uint64_t generation;
            if (ctl >= 0 && active_seat && desktop_wait_generation &&
                desktop_generation(fields[1], &generation) && generation == desktop_wait_generation) {
                desktop_generation_send(ctl, "desktop-close", generation);
            }
            continue;
        }
        long locks = n == 2 && strcmp(fields[0], "locks") == 0 ? strtol(fields[1], &end, 10) : -1;
        if (locks < 0 || locks > (KEYS_LOCK_CAPS | KEYS_LOCK_NUM) || *end) continue;
        bar_locks_seen = 1;
        if (ctl >= 0) {
            const char *const report[] = { "locks", fields[1], NULL };
            control_send_fields(ctl, report);
        }
    }
    if (bar_keys >= 0 && (len == 0 || (len < 0 && errno != EAGAIN && errno != EINTR))) bar_link_lost(ctl);
}

static void keyboards_lent(int ctl, const int *fds, int n)
{
    for (int i = 0; i < nkeyboards; i++) close(keyboards[i]);
    nkeyboards = 0;
    for (int i = 0; i < n; i++) {
        if (nkeyboards < MAX_KEYBOARDS) keyboards[nkeyboards++] = fds[i];
        else close(fds[i]);
    }
    send_keyboards(ctl);
}

/* A "take"'s keyboards (after the unused screen lease) and a "keys"'s
 * belong to the bar. All other messages must have no descriptors. */
static void seat_control_message(int ctl, char *msg, int len, int *fds, int n, int taking)
{
    int take = strcmp(msg, "take") == 0;
    if ((take && n >= 1) || strcmp(msg, "keys") == 0) {
        if (len > 5) lent_locks = atoi(msg + 5);
        if (take) close(fds[0]);
        keyboards_lent(ctl, fds + take, n - take);
        return;
    }
    for (int i = 0; i < n; i++) close(fds[i]);
    if (len >= (int)sizeof "apps" && memcmp(msg, "apps", sizeof "apps") == 0) {
        /* Its rows may be empty (no containers): "apps" and its NUL only.
         * Passed on whole, or not at all. */
        if (n || len >= CONTROL_MAX - 1 || strlen(msg + sizeof "apps") != (size_t)len - sizeof "apps") return;
        memcpy(bar_apps, msg, (size_t)len);
        bar_apps_len = len;
        bar_apps_send(ctl);
        return;
    }
    if (n || len >= CONTROL_MAX - 1 || msg[len - 1] == '\0') return;
    if (strcmp(msg, "caps") == 0) {
        char *fields[3];
        if (control_fields(msg, len, fields, 3) != 2 ||
            (strcmp(fields[1], "0") != 0 && strcmp(fields[1], "1") != 0)) return;
        int on = fields[1][0] == '1';
        lent_locks = (lent_locks & KEYS_LOCK_NUM) | (on ? KEYS_LOCK_CAPS : 0);
        if (bar_keys >= 0) {
            const char *const fwd[] = { "caps", fields[1], NULL };
            if (control_send_fields(bar_keys, fwd) < 0) bar_link_lost(ctl);
        }
        return;
    }
    if (strcmp(msg, "desktop-wait") != 0) return;

    char *fields[3];
    uint64_t generation;
    if (control_fields(msg, len, fields, 3) != 2 || !desktop_generation(fields[1], &generation)) return;
    if (generation && bar_keys >= 0 && !active_seat && !taking) return;
    desktop_wait_generation = generation;
    /* A fresh generation can arrive before "mastered". Hold it until the
     * seat has finished taking over; release already discarded the old one. */
    if (!taking || !generation || bar_keys < 0) desktop_wait_publish(ctl);
}

/* The gestures (libinput-gestures, lisgd: link/gestures), in a process
 * group of their own: started (on 1) when the shared display is on the
 * screen, ended when it goes, so that no swipe meant for a direct program
 * reaches them. */
#define GESTURES "/usr/local/lib/locachy/gestures"
static pid_t gestures_pid = -1, gestures_stopping = -1;

/* A helper's graceful shutdown must not consume process 1's 500 ms seat
 * handover deadline. In particular pyudev can still be in a one-second poll
 * after SIGTERM, with gesture children to reap after it. End the entire
 * group within a small budget, before another program receives input. */
static int stop_group(pid_t pid)
{
    if (pid <= 0) return 1;
    /* Do not signal a parent group if the child has not completed setsid
     * yet. Signalling this child alone is safe in that startup window. */
    if (getpgid(pid) != pid) {
        kill(pid, SIGKILL);
        return waitpid(pid, NULL, WNOHANG) == pid;
    }
    kill(-pid, SIGTERM);
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pidfd >= 0) fcntl(pidfd, F_SETFD, FD_CLOEXEC);
    double deadline = uptime() + 0.05;
    int reaped = 0;
    for (;;) {
        if (!reaped && waitpid(pid, NULL, WNOHANG) == pid) reaped = 1;
        if (kill(-pid, 0) < 0 && errno == ESRCH) break;
        double left = deadline - uptime();
        if (left <= 0) break;
        int ms = (int)(left * 1000) + 1;
        if (pidfd >= 0 && !reaped) {
            /* Readable when the leader exits: wake then, not on a timer. */
            struct pollfd leader = { .fd = pidfd, .events = POLLIN };
            poll(&leader, 1, ms);
        } else {
            /* Group members remain (the leader is reaped, so its pidfd is always
             * readable): a short poll as the fallback, never a busy spin. */
            poll(NULL, 0, ms < 2 ? ms : 2);
        }
    }
    if (pidfd >= 0) close(pidfd);
    /* A leader may have exited before its children. Do not let those input
     * readers outlive the seat release merely because waitpid found it. */
    kill(-pid, SIGKILL);
    if (!reaped) reaped = waitpid(pid, NULL, WNOHANG) == pid;
    return reaped;
}

static void gestures(int on)
{
    if (gestures_stopping > 0) {
        if (waitpid(gestures_stopping, NULL, WNOHANG) == 0) {
            /* No new reader while the previous group is still ending. */
            if (on) say("seat: the previous gestures helper is still ending");
            return;
        }
        gestures_stopping = -1;
    }
    if (gestures_pid > 0) {
        if (!stop_group(gestures_pid)) gestures_stopping = gestures_pid;
        gestures_pid = -1;
    }
    if (!on || gestures_stopping > 0 || access(GESTURES, X_OK) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        setenv("WAYLAND_DISPLAY", "wayland-0", 1);
        execl(GESTURES, GESTURES, (char *)NULL);
        _exit(127);
    }
    gestures_pid = pid;
}

/* labwc's Xwayland: its xinitrc (link/labwc-xinitrc) writes the display the
 * containers get, empty when X11 is unavailable. display-ready waits for it
 * (when Xwayland is installed) up to X11_WAIT seconds, so that the first
 * program started on it finds X11 there; Wayland comes without it. */
#define X11_RECORD "/run/user/0/locachy-x11-display"
#define XWAYLAND "/usr/bin/Xwayland"
#define X11_WAIT 10

/* The wallpaper, rc.conf's wallpaper (settings, or w in files): swaybg
 * with it, once wayland-0 is there, and started again when it has changed or
 * swaybg has exited. It is changed while the shared display is frozen, so it
 * is looked at when the seat comes back. */
static pid_t bg_pid = -1;
static char bg_path[512];

static void wallpaper(void)
{
    char path[sizeof bg_path] = "";
    int status;
    rc_get("wallpaper", path, sizeof path);
    if (bg_pid > 0 && waitpid(bg_pid, &status, WNOHANG) == bg_pid) {
        say("seat: swaybg exited with status %d; starting it again",
            WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
        bg_pid = -1;
    }
    if (bg_pid > 0 && strcmp(path, bg_path) == 0) {
        return;
    }
    if (bg_pid > 0) {
        kill(bg_pid, SIGTERM);
        waitpid(bg_pid, NULL, 0);
        bg_pid = -1;
    }
    memcpy(bg_path, path, sizeof bg_path);
    if (!path[0]) {
        return;
    }
    if (access(path, R_OK) != 0) {
        say("seat: wallpaper %s: %m", path);
        return;
    }
    bg_pid = fork();
    if (bg_pid == 0) {
        setenv("WAYLAND_DISPLAY", "wayland-0", 1);
        execl("/usr/bin/swaybg", "swaybg", "-m", "fill", "-i", path, (char *)NULL);
        _exit(127);
    }
    say("seat: wallpaper %s", path);
}

/* From locachy-bar, which holds the keyboard in the input method's modes so
 * that process 1 does not see the keys: SIGUSR1 key_home, SIGUSR2 key_lock.
 * From labwc-control's touchpad swipes, SIGRTMIN the next task, SIGRTMIN + 1
 * the previous. Passed on to process 1. */
static volatile sig_atomic_t want_home, want_lock, want_switch;
/* The signals wake the loop through a pipe (poll waits without a timeout:
 * a signal between its flag's check and poll would otherwise wait until
 * the next event). */
static int wake_pipe[2] = { -1, -1 };

static void wake(void)
{
    int saved = errno;
    if (wake_pipe[1] >= 0 && write(wake_pipe[1], "", 1) < 0) {
    }
    errno = saved;
}

static void on_sigswitch(int sig)
{
    want_switch = sig == SIGRTMIN ? 1 : -1;
    wake();
}

static void on_sigusr1(int sig)
{
    (void)sig;
    want_home = 1;
    wake();
}

static void on_sigusr2(int sig)
{
    (void)sig;
    want_lock = 1;
    wake();
}

/* Window requests: a host program as a managed window on the shared display
 * (process 1's apps_window_open checks them again, with the files). Only
 * these programs; a page for settings, a file for view, a folder for files
 * (none: the home) and nothing for the mixer. */
#define WINDOW_TARGET_MAX 1024
static int window_request_valid(const char *program, const char *target)
{
    static const char *const pages[] = { "network", "power", "devices", "date-time", "hardware" };
    size_t len = strlen(target);
    if (len >= WINDOW_TARGET_MAX) {
        return 0;
    }
    for (const char *c = target; *c; c++) {
        if ((unsigned char)*c < 32 || *c == 127) {
            return 0;
        }
    }
    if (strcmp(program, "settings") == 0) {
        for (size_t i = 0; len && i < sizeof pages / sizeof *pages; i++) {
            if (strcmp(target, pages[i]) == 0) return 1;
        }
        return !len;
    }
    if (strcmp(program, "view") == 0 || strcmp(program, "edit") == 0 ||
        strcmp(program, "archive") == 0 || strcmp(program, "files") == 0) {
        return !len || target[0] == '/';
    }
    return (strcmp(program, "packages") == 0 || strcmp(program, "firmware") == 0 ||
            strcmp(program, "mixer") == 0 || strcmp(program, "bluetooth") == 0 ||
            strcmp(program, "network") == 0 || strcmp(program, "term") == 0 ||
            strcmp(program, "search") == 0) && !len;
}

static int control_client(const char *request, int n)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    char reply[160];
    snprintf(address.sun_path, sizeof address.sun_path, "%s/locachy-control.sock",
             runtime && runtime[0] == '/' ? runtime : "/run/user/0");
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof address) < 0 ||
        send(fd, request, (size_t)n, MSG_NOSIGNAL) != n) {
        fprintf(stderr, "locachy-seat: the shared display's window control is not running\n");
        if (fd >= 0) close(fd);
        return 1;
    }
    struct pollfd wait = { .fd = fd, .events = POLLIN };
    ssize_t got = poll(&wait, 1, 1000) > 0 ? recv(fd, reply, sizeof reply - 1, 0) : -1;
    close(fd);
    if (got <= 0) {
        fprintf(stderr, "locachy-seat: no answer from the window control\n");
        return 1;
    }
    reply[got] = '\0';
    if (got < 2 || reply[0] != 'o' || reply[1] != 'k') {
        fprintf(stderr, "locachy-seat: %s\n", reply);
        return 1;
    }
    return 0;
}

/* locachy-seat --window PROGRAM [TARGET], as the top bar runs it: through
 * labwc-control's socket to the running seat, which passes it on to process
 * 1. The window's start shows in home and in the log; this only says whether
 * the request was taken. */
static int window_client(int argc, char **argv)
{
    const char *program = argc > 0 ? argv[0] : "", *target = argc > 1 ? argv[1] : "";
    char request[16 + 64 + WINDOW_TARGET_MAX];
    if (argc < 1 || argc > 2 || !window_request_valid(program, target)) {
        fprintf(stderr, "usage: locachy-seat --window view|edit|archive [FILE] | files [FOLDER] | "
                        "settings [network|power|devices|date-time|hardware] | packages | firmware | "
                        "mixer | bluetooth | network | term\n");
        return 2;
    }
    int n = snprintf(request, sizeof request, target[0] ? "window %s %s" : "window %s", program, target);
    return control_client(request, n);
}

static int open_client(int argc, char **argv)
{
    int own_tor = argc == 2 && strcmp(argv[0], "--own-tor") == 0;
    const char *name = own_tor ? argv[1] : (argc == 1 ? argv[0] : "");
    char request[32 + 64];
    if (!base_valid_app_name(name, 0)) {
        fprintf(stderr, "usage: locachy-seat --open [--own-tor] CONTAINER\n");
        return 2;
    }
    int n = snprintf(request, sizeof request, "%s %s", own_tor ? "open-own-tor" : "open", name);
    return control_client(request, n);
}

/* The idle messages are only accepted from the helper's private socket.
 * Keep the last reported state to clear it if the helper disconnects. */
static int idle_blanked;

/* Drain queued datagrams in a bounded non-blocking loop (-1: peer closed/error). */
static int window_forward(int requests, int ctl)
{
    for (int count = 0; count < 64; count++) {
        char msg[16 + 64 + WINDOW_TARGET_MAX + 1], *fields[4];
        ssize_t len = recv(requests, msg, sizeof msg - 1, MSG_DONTWAIT | MSG_TRUNC);
        if (len <= 0) return len < 0 && (errno == EAGAIN || errno == EINTR) ? 0 : -1;
        if ((size_t)len >= sizeof msg) continue;
        msg[len] = '\0';
        if ((size_t)len == strlen(msg)) {
            if (strcmp(msg, "idle-blanked") == 0 || strcmp(msg, "idle-lock") == 0) {
                if (!active_seat) continue;
                if (strcmp(msg, "idle-blanked") == 0) idle_blanked = 1;
            } else if (strcmp(msg, "idle-unblanked") == 0) {
                if (!idle_blanked) continue;
                idle_blanked = 0;
            } else if (strcmp(msg, "idle-power-lost") == 0) {
                if (!active_seat && !idle_blanked) continue;
                idle_blanked = 0;
            } else {
                continue;
            }
            if (ctl >= 0) control_send_fields(ctl, (const char *const[]){ msg, NULL });
            continue;
        }
        int n = 0;
        for (ssize_t i = 0; i < len && n < 4; i += (ssize_t)strlen(msg + i) + 1) {
            fields[n++] = msg + i;
        }
        int ok = (n >= 2 && n <= 3 && strcmp(fields[0], "window") == 0 &&
                  window_request_valid(fields[1], n == 3 ? fields[2] : "")) ||
                 (n == 3 && strcmp(fields[0], "app") == 0 &&
                  (strcmp(fields[1], "open") == 0 || strcmp(fields[1], "open-own-tor") == 0) &&
                  base_valid_app_name(fields[2], 0));
        if (!ok) {
            say("seat: a malformed window request refused");
            continue;
        }
        fields[n] = NULL;
        if (ctl >= 0) {
            control_send_fields(ctl, (const char *const *)fields);
        }
    }
    return 0;
}

/* Without the configuration settings --apply writes (the apply failed), labwc
 * would read the template's HOME-KEY, LOCK-KEY, SEARCH-KEY and TERMINAL-KEY
 * placeholders and drop those bindings: Super+Esc would reach a window as a
 * plain Esc. This writes the template with rc.conf's keys instead (over the
 * machine profile's; keys_default where neither has one), each key of a
 * value on a line of its own, in labwc's spelling (keys_to_labwc). The input
 * method keys stay the bar's, as settings leaves them. Runs in the child
 * before labwc starts. */
static const struct {
    const char *placeholder, *rc_key;
} fallback_keys[] = {
    { "HOME-KEY", "key_home" }, { "LOCK-KEY", "key_lock" },
    { "SEARCH-KEY", "key_search" }, { "TERMINAL-KEY", "key_terminal" },
};
#define NFALLBACK_KEYS (sizeof fallback_keys / sizeof fallback_keys[0])

static void on_fallback_key(const char *name, const char *value, void *arg)
{
    char (*values)[256] = arg;
    for (size_t i = 0; i < NFALLBACK_KEYS; i++) {
        if (strcmp(name, fallback_keys[i].rc_key) == 0) snprintf(values[i], sizeof values[i], "%s", value);
    }
}

/* The line once for each key of value, the placeholder replaced by it. */
static void emit_keybinds(FILE *out, const char *line, const char *placeholder, const char *rc_key, const char *value)
{
    const char *at = strstr(line, placeholder);
    char keys[256], *save = NULL;
    snprintf(keys, sizeof keys, "%s", value);
    for (char *p = keys; *p; p++) {
        if (*p == ',') *p = ' ';
    }
    for (char *tok = strtok_r(keys, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
        char key[96];
        if (keys_to_labwc(tok, key, sizeof key) < 0) {
            say("seat: %s: \"%s\" is not a key; not bound in the fallback labwc configuration", rc_key, tok);
            continue;
        }
        fwrite(line, 1, (size_t)(at - line), out);
        fputs(key, out);
        fputs(at + strlen(placeholder), out);
    }
}

static const char *labwc_fallback_from(const char *template_path, const char *out_path)
{
    char values[NFALLBACK_KEYS][256], tmp_path[256], line[2048];
    for (size_t i = 0; i < NFALLBACK_KEYS; i++) {
        snprintf(values[i], sizeof values[i], "%s", keys_default(fallback_keys[i].rc_key));
    }
    rc_read(on_fallback_key, values);
    if (snprintf(tmp_path, sizeof tmp_path, "%s.tmp", out_path) >= (int)sizeof tmp_path) return template_path;
    FILE *in = fopen(template_path, "re");
    if (!in) {
        say("seat: cannot read %s: %s", template_path, strerror(errno));
        return template_path;
    }
    FILE *out = fopen(tmp_path, "we");
    if (!out) {
        say("seat: cannot write %s: %s; labwc reads the template", tmp_path, strerror(errno));
        fclose(in);
        return template_path;
    }
    while (fgets(line, sizeof line, in)) {
        if (strstr(line, "IME-KEY")) continue;
        size_t i = 0;
        char quoted[64];
        for (; i < NFALLBACK_KEYS; i++) {
            snprintf(quoted, sizeof quoted, "key=\"%s\"", fallback_keys[i].placeholder);
            if (strstr(line, quoted)) break;
        }
        if (i < NFALLBACK_KEYS) {
            emit_keybinds(out, line, fallback_keys[i].placeholder, fallback_keys[i].rc_key, values[i]);
        } else {
            fputs(line, out);
        }
    }
    fclose(in);
    if (fclose(out) != 0 || rename(tmp_path, out_path) != 0) {
        say("seat: cannot write %s: %s; labwc reads the template", out_path, strerror(errno));
        unlink(tmp_path);
        return template_path;
    }
    return out_path;
}

static const char *labwc_fallback_rc(void)
{
    return labwc_fallback_from("/etc/locachy/labwc/rc.xml", "/run/locachy/labwc-rc.fallback.xml");
}

static pid_t start_compositor(char **argv, const char *sock_path, const char *drm_devices)
{
    pid_t pid = fork();
    if (pid != 0) return pid;

    /* Use the same key table as the direct programs, or the rc.conf layout. */
    static const char *const xkb[][2] = { { "layout", "XKB_DEFAULT_LAYOUT" }, { "model", "XKB_DEFAULT_MODEL" },
                                          { "variant", "XKB_DEFAULT_VARIANT" }, { "options", "XKB_DEFAULT_OPTIONS" } };
    if (keys_layout_name("layout")) {
        for (size_t i = 0; i < sizeof xkb / sizeof xkb[0]; i++) {
            const char *value = keys_layout_name(xkb[i][0]);
            if (value) setenv(xkb[i][1], value, 1);
        }
    } else {
        char kmap[32];
        if (rc_get("keymap", kmap, sizeof kmap) && kmap[0]) setenv("XKB_DEFAULT_LAYOUT", kmap, 1);
    }
    setenv("LIBSEAT_BACKEND", "seatd", 1);
    setenv("SEATD_SOCK", sock_path, 1);
    if (drm_devices[0]) setenv("WLR_DRM_DEVICES", drm_devices, 1);
    if (is_labwc) {
        /* Its Xwayland's display is labwc's to choose (DISPLAY), none other. */
        unsetenv("DISPLAY");
        unsetenv("XAUTHORITY");
        const char *rc = access(LABWC_RC, R_OK) == 0 ? LABWC_RC : labwc_fallback_rc();
        execl(argv[0], argv[0], "-C", "/etc/locachy/labwc", "-c", rc, (char *)NULL);
    } else {
        execvp(argv[0], argv);
    }
    dprintf(2, "seat: cannot run %s: %s\n", argv[0], strerror(errno));
    _exit(127);
}

static void start_labwc_clients(int ctl, pid_t *bar_pid, pid_t *control_pid)
{
    int pair[2] = { -1, -1 }, requests[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) < 0) {
        say("seat: no keyboard socket for locachy-bar: %s", strerror(errno));
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, requests) < 0) {
        say("seat: no window request socket for labwc-control: %s", strerror(errno));
    }
    *control_pid = start_client("/usr/local/lib/locachy/labwc-control", requests[1], "LOCACHY_SEAT_REQUESTS");
    if (requests[1] >= 0) close(requests[1]);
    window_requests = requests[0];
    *bar_pid = start_client("/usr/local/bin/locachy-bar", pair[1], "LOCACHY_BAR_KEYS");
    if (pair[1] >= 0) close(pair[1]);
    bar_keys = pair[0];
    if (*bar_pid < 0 || bar_keys < 0) bar_link_lost(ctl);
    send_keyboards(ctl); /* those of the first take */
    desktop_wait_replay(ctl);
}

static int compositor_pidfd(pid_t pid)
{
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: seat COMMAND [ARG...]\n");
        return 2;
    }
    if (strcmp(argv[1], "--window") == 0) {
        return window_client(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "--open") == 0) {
        return open_client(argc - 2, argv + 2);
    }
    if (pipe2(wake_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        say("seat: no wake pipe: %s", strerror(errno));
    }
    signal(SIGUSR1, on_sigusr1);
    signal(SIGUSR2, on_sigusr2);
    signal(SIGRTMIN, on_sigswitch);
    signal(SIGRTMIN + 1, on_sigswitch);

    int ctl = control_fd();
    if (ctl >= 0) {
        while (ctl >= 0) {
            char msg[CONTROL_MAX];
            int fds[CONTROL_MAX_FDS], nfds = 0;
            int len = control_recv(ctl, msg, sizeof msg, fds, &nfds);
            if (len <= 0) {
                for (int i = 0; i < nfds; i++) close(fds[i]);
                return 1;
            }
            seat_control_message(ctl, msg, len, fds, nfds, 0);
            if (strcmp(msg, "take") == 0) {
                if (request_master(ctl) < 0) return 1;
                break;
            }
        }
    }

    describe_devices();
    seat_load_display_card();
    char selected_drm[128] = "";
    int hybrid = 0;
    is_labwc = strcmp(argv[1], "/usr/bin/labwc") == 0;
    if (seat_display_card[0] && strcmp(seat_display_card, "auto") != 0) {
        if (screen_select_card_path(seat_display_card, selected_drm, sizeof selected_drm) == 0 &&
            access(selected_drm, F_OK) == 0) {
            say("seat: display_card=%s selected %s", seat_display_card, selected_drm);
        } else {
            say("seat: display_card=%s matched no DRM card; falling back to auto", seat_display_card);
            selected_drm[0] = '\0';
        }
    } else if (is_labwc && !getenv("WLR_DRM_DEVICES") && !getenv("WLR_RENDER_DRM_DEVICE") && !getenv("WLR_BACKENDS")) {
        struct screen_hybrid_route route;
        if (screen_hybrid_route(&route)) {
            /* wlroots 0.20: first usable backend becomes primary and its
             * device is the renderer default. Keep both KMS devices, never
             * filter the seat and never force an independent render node. */
            snprintf(selected_drm, sizeof selected_drm, "%s:%s", route.panel_card, route.offload_card);
            hybrid = 1;
            say("seat: hybrid DRM order %s", selected_drm);
        }
    }

    /* In the runtime directory process 1 made (XDG_RUNTIME_DIR). */
    const char *sock_path = "/run/user/0/seatd.sock";
    unlink(sock_path);

    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (lfd < 0) {
        say("seat: cannot create %s socket: %s", sock_path, strerror(errno));
        return 1;
    }
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    snprintf(un.sun_path, sizeof un.sun_path, "%s", sock_path);
    if (bind(lfd, (struct sockaddr *)&un, sizeof un) < 0) {
        say("seat: cannot bind %s: %s", sock_path, strerror(errno));
        close(lfd);
        return 1;
    }
    if (chmod(sock_path, 0600) < 0) {
        say("seat: cannot chmod %s: %s", sock_path, strerror(errno));
        unlink(sock_path);
        close(lfd);
        return 1;
    }
    if (listen(lfd, 1) < 0) {
        say("seat: cannot listen on %s: %s", sock_path, strerror(errno));
        unlink(sock_path);
        close(lfd);
        return 1;
    }

    if (is_labwc) {
        /* Left over when the last session was killed: never offer them. */
        unlink("/run/user/0/locachy-0");
        unlink("/run/user/0/locachy-control.sock");
        unlink("/run/user/0/locachy-bar.sock");
        unlink(X11_RECORD);
    }

    pid_t comp_pid = start_compositor(argv + 1, sock_path, selected_drm);
    if (comp_pid < 0) {
        say("seat: cannot start %s: %m", argv[1]);
        close(lfd);
        unlink(sock_path);
        return 1;
    }

    int display_ready_sent = 0, clients_started = 0;
    double display_started = uptime();
    pid_t bar_pid = -1, control_pid = -1;
    window_requests = -1; /* private link to labwc-control */
    if (is_labwc && !hybrid) {
        start_labwc_clients(ctl, &bar_pid, &control_pid);
        clients_started = 1;
    }

    int cfd = -1;
    say("seat: started %s (pid %d), seatd socket %s", argv[1], (int)comp_pid, sock_path);
    /* The compositor's end wakes the loop (pidfd_open(2): readable once it
     * has exited); so do the files display-ready waits for, appearing in
     * the runtime directory (inotify(7)), until it is sent. */
    int comp_fd = compositor_pidfd(comp_pid);
    int ready_fd = -1;
    if (is_labwc) {
        ready_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (ready_fd >= 0 && inotify_add_watch(ready_fd, "/run/user/0", IN_CREATE | IN_MOVED_TO) < 0) {
            close(ready_fd);
            ready_fd = -1;
        }
    }

    for (;;) {
        if (is_labwc && !clients_started && access("/run/user/0/wayland-0", F_OK) == 0) {
            start_labwc_clients(ctl, &bar_pid, &control_pid);
            clients_started = 1;
        }
        if (is_labwc && !display_ready_sent && ctl >= 0 &&
            access("/run/user/0/wayland-0", F_OK) == 0 &&
            access("/run/user/0/locachy-0", F_OK) == 0 &&
            (access(X11_RECORD, F_OK) == 0 || access(XWAYLAND, X_OK) != 0 ||
             uptime() - display_started > X11_WAIT)) {
            if (access(X11_RECORD, F_OK) != 0 && access(XWAYLAND, X_OK) == 0) {
                say("seat: Xwayland did not start within %d s: X11 programs cannot open windows", X11_WAIT);
            }
            display_ready_sent = 1;
            control_send(ctl, "display-ready", 13, NULL, 0);
            wallpaper(); /* swaybg needs wayland-0: it does not wait for it */
            gestures(1);
            if (ready_fd >= 0) {
                close(ready_fd);
                ready_fd = -1;
            }
        }
        if (is_labwc && !display_ready_sent && uptime() - display_started > 15) {
            say("seat: labwc startup timed out");
            kill(comp_pid, SIGTERM);
            break;
        }
        if (want_home || want_lock) {
            bar_reports(ctl); /* the locks the bar sent before it asked */
        }
        if (want_home) {
            want_home = 0;
            if (ctl >= 0) {
                control_send(ctl, "home", 4, NULL, 0);
            }
        }
        if (want_lock) {
            want_lock = 0;
            if (ctl >= 0) {
                control_send(ctl, "lock", 4, NULL, 0);
            }
        }
        if (want_switch) {
            static const char *const next[] = { "switch", "next", NULL }, *const prev[] = { "switch", "prev", NULL };
            int forward = want_switch > 0;
            want_switch = 0;
            if (ctl >= 0) {
                control_send_fields(ctl, forward ? next : prev);
            }
        }
        struct pollfd p[9];
        int n = 0;
        int lfd_i = n; p[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        int cfd_i = -1;
        if (cfd >= 0) {
            cfd_i = n;
            p[n++] = (struct pollfd){ .fd = cfd, .events = POLLIN };
        }
        int ctl_i = -1;
        if (ctl >= 0) {
            ctl_i = n;
            p[n++] = (struct pollfd){ .fd = ctl, .events = POLLIN };
        }
        p[n++] = (struct pollfd){ .fd = wake_pipe[0], .events = POLLIN }; /* -1: ignored */
        p[n++] = (struct pollfd){ .fd = comp_fd, .events = POLLIN };
        p[n++] = (struct pollfd){ .fd = ready_fd, .events = POLLIN };
        int requests_i = n;
        p[n++] = (struct pollfd){ .fd = window_requests, .events = POLLIN }; /* -1: ignored */
        int reports_i = n;
        p[n++] = (struct pollfd){ .fd = bar_keys, .events = POLLIN }; /* -1: ignored */
        /* Waiting for display-ready: until X11_WAIT (the files can come
         * before it) or the startup's end; else no timeout. Without a
         * pidfd or an inotify watch, once a second as a fallback. */
        int timeout = -1;
        if (is_labwc && !display_ready_sent) {
            double elapsed = uptime() - display_started;
            int x11_pending = elapsed < X11_WAIT && access(X11_RECORD, F_OK) != 0 && access(XWAYLAND, X_OK) == 0;
            double left = (x11_pending ? X11_WAIT : 15) - elapsed;
            timeout = ready_fd < 0 ? 1000 : left > 0 ? (int)(left * 1000) + 10 : 10;
        }
        if (comp_fd < 0 && (timeout < 0 || timeout > 1000)) timeout = 1000;

        int r = poll(p, (nfds_t)n, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        char drain[256];
        while (wake_pipe[0] >= 0 && read(wake_pipe[0], drain, sizeof drain) > 0) {
        }
        while (ready_fd >= 0 && read(ready_fd, drain, sizeof drain) > 0) {
        }
        /* Let any queued control message (in particular hide or release)
         * invalidate the generation before processing the bar's actions. */
        if ((ctl_i < 0 || !(p[ctl_i].revents & (POLLIN | POLLHUP))) &&
            (p[reports_i].revents & (POLLIN | POLLHUP | POLLERR))) {
            bar_reports(ctl);
        }
        if (p[requests_i].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (window_forward(window_requests, ctl) < 0 || !(p[requests_i].revents & POLLIN)) {
                if (idle_blanked) {
                    idle_blanked = 0;
                    if (ctl >= 0) control_send_fields(ctl, (const char *const[]){ "idle-power-lost", NULL });
                }
                close(window_requests); /* labwc-control has ended */
                window_requests = -1;
            }
        }

        if (ctl_i >= 0 && (p[ctl_i].revents & (POLLIN | POLLHUP))) {
            char msg[CONTROL_MAX];
            int fds[CONTROL_MAX_FDS], nfds = 0;
            int len = control_recv(ctl, msg, sizeof msg, fds, &nfds);
            if (len <= 0) {
                for (int i = 0; i < nfds; i++) close(fds[i]);
                break;
            }
            seat_control_message(ctl, msg, len, fds, nfds, 0);
            if (strcmp(msg, "take") == 0) {
                if (request_master(ctl) < 0 || acquire_drm_masters() < 0) {
                    say("seat: refusing to enable a compositor without DRM master");
                    kill(comp_pid, SIGTERM);
                    break;
                }
                if (cfd >= 0) {
                    send_msg(cfd, SERVER_ENABLE_SEAT, NULL, 0);
                }
                if (is_labwc) seat_notify(window_requests, "seat-take");
                if (bar_pid > 0) {
                    kill(bar_pid, SIGUSR1);
                }
                seat_activate(ctl);
                if (is_labwc) {
                    wallpaper();
                    gestures(display_ready_sent);
                }
            } else if (strcmp(msg, "release") == 0) {
                double release_started = uptime();
                seat_release(ctl);
                gestures(0);
                double gestures_stopped = uptime();
                bar_reports(ctl); /* what the bar sent before the release */
                if (bar_pid > 0) {
                    bar_locks_seen = 0;
                    kill(bar_pid, SIGUSR2);
                    /* Its answer to the release is its locks: read as they come,
                     * at most 15 ms, and not after an unconditional delay. */
                    double answer_until = uptime() + 0.015;
                    while (bar_keys >= 0 && !bar_locks_seen) {
                        double left = answer_until - uptime();
                        if (left <= 0) break;
                        struct pollfd bar_answer = { .fd = bar_keys, .events = POLLIN };
                        if (poll(&bar_answer, 1, (int)(left * 1000) + 1) <= 0) break;
                        bar_reports(ctl);
                    }
                }
                bar_reports(ctl); /* its last locks, before "released" */
                keyboards_lent(ctl, NULL, 0); /* process 1 revokes them after "released" */
                if (is_labwc) seat_notify(window_requests, "seat-release");
                disable_ack_received = 0;
                revoke_input_devices();
                if (cfd >= 0) {
                    send_msg(cfd, SERVER_DISABLE_SEAT, NULL, 0);
                    double deadline = uptime() + 0.25;
                    while (!disable_ack_received && uptime() < deadline) {
                        struct pollfd cp = { .fd = cfd, .events = POLLIN };
                        if (poll(&cp, 1, 10) > 0 && (cp.revents & POLLIN)) {
                            handle_client_msg(cfd);
                        }
                    }
                    if (!disable_ack_received) {
                        say("seat: compositor did not disable its devices; ending it before handover");
                        kill(comp_pid, SIGTERM);
                        break;
                    }
                }
                if (drop_all_devices() < 0) {
                    say("seat: DRM master release failed; ending compositor before retry");
                    kill(comp_pid, SIGTERM);
                    break;
                }
                control_send(ctl, "released", 8, NULL, 0);
                if (uptime() - release_started > 0.10) {
                    say("seat: released in %.0f ms (gestures %.0f ms)",
                        (uptime() - release_started) * 1000, (gestures_stopped - release_started) * 1000);
                }
            } else if (len == 11 && nfds == 0 && strcmp(msg, "wake-screen") == 0 && is_labwc && active_seat) {
                seat_notify(window_requests, "wake-screen");
            }
        }

        if (p[lfd_i].revents & POLLIN) {
            /* The compositor's connection; another while it lasts is not
             * given the seat (seatd keeps one client active, never two). */
            int new_cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            if (new_cfd >= 0 && cfd >= 0) {
                say("seat: a second seat client refused");
                close(new_cfd);
            } else if (new_cfd >= 0) {
                cfd = new_cfd;
            }
        }

        if (cfd_i >= 0 && (p[cfd_i].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (p[cfd_i].revents & POLLIN) {
                handle_client_msg(cfd);
            }
            if (p[cfd_i].revents & (POLLHUP | POLLERR)) {
                close(cfd);
                cfd = -1;
            }
        }

        int st = 0;
        pid_t died = waitpid(comp_pid, &st, WNOHANG);
        if (died > 0) {
            st = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            say("seat: %s (pid %d) exited with status %d", argv[1], (int)died, st);
            /* Backend/renderer/allocator creation can fail even with valid
             * device paths. Retry once with discovery before publishing the
             * display or giving any clients a connection to the first one. */
            if (hybrid && st != 0 && !clients_started && active_seat) {
                hybrid = 0;
                if (cfd >= 0) close(cfd);
                cfd = -1;
                for (int i = 0; i < ndevs; i++) close(devs[i].fd);
                ndevs = 0;
                if (comp_fd >= 0) close(comp_fd);
                comp_fd = -1;
                unlink("/run/user/0/wayland-0");
                unlink("/run/user/0/wayland-0.lock");
                say("seat: hybrid startup failed; retrying with wlroots discovery");
                comp_pid = start_compositor(argv + 1, sock_path, "");
                if (comp_pid > 0) {
                    comp_fd = compositor_pidfd(comp_pid);
                    display_started = uptime();
                    continue;
                }
                say("seat: cannot retry %s: %m", argv[1]);
            }
            break;
        }
    }

    if (bar_pid > 0) {
        kill(bar_pid, SIGTERM);
    }
    if (control_pid > 0) {
        kill(control_pid, SIGTERM);
    }
    if (bg_pid > 0) {
        kill(bg_pid, SIGTERM);
    }
    gestures(0);
    if (is_labwc) {
        if (idle_blanked && ctl >= 0) {
            idle_blanked = 0;
            control_send_fields(ctl, (const char *const[]){ "idle-power-lost", NULL });
        }
        unlink("/run/user/0/wayland-0");
        unlink("/run/user/0/wayland-0.lock");
        unlink("/run/user/0/locachy-0");
        unlink("/run/user/0/locachy-control.sock");
        unlink("/run/user/0/locachy-bar.sock");
        unlink(X11_RECORD);
    }
    drop_all_devices();
    if (cfd >= 0) close(cfd);
    if (window_requests >= 0) close(window_requests);
    close(lfd);
    unlink(sock_path);
    for (int i = 0; i < ndevs; i++) {
        close(devs[i].fd);
    }
    return 0;
}
