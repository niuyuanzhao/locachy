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
 *
 * Told "background" instead of its first "take", it starts the compositor
 * behind whatever has the screens (SEAT_STARTING): wlroots creates its DRM
 * backend only in an active session, so the seat is enabled for that alone,
 * gives the cards without DRM master and no input device, and is disabled as
 * for a release once the compositor's event loop runs.
 *
 * Told "input" (SEAT_INPUT), a released labwc gets the input devices alone: it is
 * in front in a view, on an output of its own that another computer shows,
 * while another program has this computer's screens. The seat is enabled, the
 * cards have no DRM master (labwc then shows nothing on their screens:
 * locachy_vout_master), and touch screens and their pens stay with the program
 * one touches there. Told "input-viewer" (SEAT_VIEWER), it gets the keyboard of
 * the person at that other computer (BASE_VIEW_INPUT_ID) and none of this one's
 * devices, which are elsewhere. Both end with a "release" too, also from one to
 * the other: what is held then is let go, and is pressed anew.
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
#include <sys/pidfd.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base.h"
#include "daemon-helpers.h"
#include "exec.h"
#include "config.h"
#include "file-io.h"
#include "labwc-config.h"
#include "session.h"
#include "internal.h"

/* libseat's seatd wire opcodes; the high bit marks server events. */
enum {
    CLIENT_OPEN_SEAT = 1, CLIENT_CLOSE_SEAT, CLIENT_OPEN_DEVICE, CLIENT_CLOSE_DEVICE, CLIENT_DISABLE_SEAT,
    CLIENT_PING = 7,
    SERVER_SEAT_OPENED = 0x8001, SERVER_SEAT_CLOSED, SERVER_DEVICE_OPENED, SERVER_DEVICE_CLOSED,
    SERVER_DISABLE_SEAT, SERVER_ENABLE_SEAT, SERVER_PONG, SERVER_SEAT_DISABLED = 0x8009,
    SERVER_ERROR = 0xFFFF,
};

struct proto_header {
    uint16_t opcode;
    uint16_t size;
} __attribute__((packed));

struct seat_dev {
    int id;
    int fd;
    char path[128];
    int is_drm;
};

static struct seat_dev devs[64];
static int ndevs, next_dev_id = 1;
static enum seat_phase { SEAT_RELEASED, SEAT_STARTING, SEAT_TAKING, SEAT_ACTIVE, SEAT_INPUT, SEAT_VIEWER } seat_phase;
/* A disable sent to libseat, until it answers. libseat runs its queue newest first. */
static int disabling;
static int is_labwc;
static char seat_display_card[64];
#define SEAT_MAX_PAYLOAD 512
#define SEAT_RX_STALL_S 0.5
static struct client_rx {
    uint8_t buf[sizeof(struct proto_header) + SEAT_MAX_PAYLOAD];
    size_t have;
    double partial_since;
} client_rx;

static void client_rx_reset(void)
{
    client_rx.have = 0;
    client_rx.partial_since = 0;
}

static int seat_peer_allowed(int fd, int labwc, pid_t comp_pid)
{
    if (labwc) {
        struct base_unix_peer peer;
        int ok = base_unix_host_peer(fd, 0, NULL, &peer) != BASE_PEER_UNKNOWN;
        if (!ok) say("seat: refusing seat client pid %d uid %u", (int)peer.id.pid, (unsigned)peer.id.uid);
        base_unix_peer_close(&peer);
        return ok;
    }
    struct ucred cred;
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0 || len != sizeof cred || cred.pid <= 0) {
        say("seat: cannot verify seat client credentials: %m");
        return 0;
    }
    uid_t allowed_uid = geteuid();
    if (allowed_uid == 0) {
        struct base_user user;
        if (base_user(1000, &user) == 0 && user.uid > 0 && cred.uid == user.uid) allowed_uid = user.uid;
    }
    if (cred.uid != allowed_uid) {
        say("seat: refusing exclusive seat client pid %d uid %u", (int)cred.pid, (unsigned)cred.uid);
        return 0;
    }
    if (comp_pid <= 0) return 0;
    if (cred.pid == comp_pid) return 1;
    struct base_unix_peer peer = { .pidfd = -1 }; /* not asked for without the compositor's group */
    const struct base_unix_policy policy = { .uids = &allowed_uid, .nuids = 1, .flags = BASE_UNIX_ALLOW_NO_PIDFD };
    char cg_path[64], comp_cg[512];
    snprintf(cg_path, sizeof cg_path, "/proc/%ld/cgroup", (long)comp_pid);
    ssize_t gn = base_read_text(cg_path, comp_cg, sizeof comp_cg);
    size_t glen = gn > 0 && strncmp(comp_cg, "0::/", 4) == 0 ? strcspn(comp_cg, "\r\n") : 0;
    if (glen > 3) comp_cg[glen] = '\0';
    int ok = glen > 3 && base_unix_peer(fd, &policy, &peer) == 0 &&
             base_path_has_prefix(peer.cgroup, comp_cg + 3);
    if (!ok) say("seat: refusing exclusive seat client pid %d outside session cgroup", (int)cred.pid);
    base_unix_peer_close(&peer);
    return ok;
}

/* The input and display devices described by udevd (udev-client) before the
 * compositor looks for them, and the pointer settings of rc.conf. */
static void seat_socket_path(int labwc, pid_t pid, char *out, size_t size)
{
    if (labwc) snprintf(out, size, "/run/user/0/seatd.sock");
    else snprintf(out, size, "/run/locachy/seat-%ld.sock", (long)pid);
}

static int send_fd(int sock, uint16_t opcode, const void *data, size_t len, int fd)
{
    struct proto_header hdr = { .opcode = opcode, .size = (uint16_t)len };
    struct iovec iov[2] = { { &hdr, sizeof hdr }, { (void *)data, len } };
    const struct base_packet_spec spec = { .max_bytes = sizeof hdr + len, .max_fds = fd >= 0 };
    return base_packet_sendv(sock, iov, len > 0 ? 2 : 1, &fd, fd >= 0, &spec) == 0 ? 0 : -1;
}

static void seat_set_phase(int ctl, enum seat_phase phase);
static void seat_control_message(int ctl, char *msg, int len, int *fds, int n);

enum seat_ctl_event { CTL_END, CTL_OTHER, CTL_MASTERED, CTL_TAKE, CTL_INPUT, CTL_VIEWER, CTL_RELEASE, CTL_WAKE_SCREEN, CTL_BACKGROUND };
static enum seat_ctl_event take_waiting = CTL_OTHER; /* CTL_TAKE, CTL_INPUT or CTL_VIEWER: to be done; else nothing is */

/* The bridge owns the descriptors of any received message. */
static enum seat_ctl_event seat_ctl_recv(int ctl, int ending)
{
    char msg[CONTROL_MAX];
    int fds[CONTROL_MAX_FDS], nfds = 0;
    int len = control_recv(ctl, msg, sizeof msg, fds, &nfds);
    if (len <= 0) return CTL_END; /* control_recv gives no descriptor then */
    if (ending) {
        for (int i = 0; i < nfds; i++) close(fds[i]);
        return CTL_OTHER;
    }
    seat_control_message(ctl, msg, len, fds, nfds);
    static const struct { const char *text; enum seat_ctl_event event; int exact, no_fds; } routes[] = {
        { "mastered", CTL_MASTERED, 1, 0 }, { "take", CTL_TAKE, 0, 0 }, { "release", CTL_RELEASE, 0, 0 },
        { "wake-screen", CTL_WAKE_SCREEN, 1, 1 }, { "background", CTL_BACKGROUND, 1, 1 }, { "input", CTL_INPUT, 1, 1 },
        { "input-viewer", CTL_VIEWER, 1, 1 },
    };
    for (size_t i = 0; i < sizeof routes / sizeof *routes; i++)
        if ((!routes[i].exact || (size_t)len == strlen(routes[i].text)) && (!routes[i].no_fds || !nfds) &&
            !strcmp(msg, routes[i].text)) return routes[i].event;
    return CTL_OTHER;
}

/* DRM master from process 1, within 1.5 s; other messages (e.g. "keys" or
 * a fresh "desktop-wait") may precede the reply. */
static int request_master(int ctl)
{
    seat_set_phase(ctl, SEAT_TAKING);
    if (ctl < 0) return 0;
    if (control_send(ctl, "master", 6, NULL, 0) < 0) return -1;
    double deadline = uptime() + 1.5;
    for (int left; (left = (int)((deadline - uptime()) * 1000)) > 0;) {
        struct pollfd p = { .fd = ctl, .events = POLLIN };
        if (poll(&p, 1, left) <= 0 || !(p.revents & POLLIN)) break;
        enum seat_ctl_event event = seat_ctl_recv(ctl, 0);
        if (event == CTL_MASTERED) return 0;
        if (event == CTL_END) break;
    }
    say("seat: process 1 did not hand over DRM master");
    return -1;
}

static int drm_masters(int acquire)
{
    double deadline = uptime() + 0.10;
    unsigned long request = acquire ? DRM_IOCTL_SET_MASTER : DRM_IOCTL_DROP_MASTER;
    for (int i = 0; i < ndevs; i++) {
        if (!devs[i].is_drm) continue;
        while (ioctl(devs[i].fd, request, 0) < 0) {
            if (acquire) {
                say("seat: cannot acquire DRM master on %s: %m", devs[i].path);
                drm_masters(0);
                return -1;
            }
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

static void close_all_devices(void)
{
    drm_masters(0);
    for (int i = 0; i < ndevs; i++) close(devs[i].fd);
    ndevs = 0;
}



/* An input device that the compositor does not get now: errno's reason, or 0.
 * Of those for the person at another computer (base.h, BASE_VIEW_INPUT_ID) the
 * shared display gets the keyboard, which alone repeats; what points there comes
 * by its own protocols, to the view's output. An exclusive session is in no view.
 * A touch screen is touched where it shows another program, during SEAT_INPUT. */
static int device_refused(int fd)
{
    static const struct input_id viewer = BASE_VIEW_INPUT_ID;
    struct input_id id;
    if (ioctl(fd, EVIOCGID, &id) == 0 && id.bustype == viewer.bustype && id.vendor == viewer.vendor &&
        id.product == viewer.product) {
        unsigned long types = 0;
        return is_labwc && ioctl(fd, EVIOCGBIT(0, sizeof types), &types) >= 0 && base_input_bit(&types, EV_REP) ? 0 : EACCES;
    }
    if (seat_phase == SEAT_VIEWER) return EACCES;
    unsigned long props[INPUT_PROP_CNT / (8 * sizeof(long)) + 1] = { 0 };
    return seat_phase == SEAT_INPUT && ioctl(fd, EVIOCGPROP(sizeof props), props) >= 0 &&
           base_input_bit(props, INPUT_PROP_DIRECT) ? EACCES : 0;
}

/* Non-blocking incremental frame reader and dispatcher: returns 0 to keep connection, -1 to drop. */
static int handle_client_msg(int cfd)
{
    /* Bound work per poll. An incomplete frame stays armed until the next
     * readable event or its protocol stall deadline. */
    for (unsigned work = 0; work < 16;) {
        struct proto_header hdr;
        size_t need = sizeof hdr;
        if (client_rx.have >= sizeof hdr) {
            memcpy(&hdr, client_rx.buf, sizeof hdr);
            if (hdr.size > SEAT_MAX_PAYLOAD) {
                int error = EPROTO;
                send_fd(cfd, SERVER_ERROR, &error, sizeof error, -1);
                say("seat: disconnecting seat client after oversized frame (%u bytes)", (unsigned)hdr.size);
                return -1;
            }
            need += hdr.size;
            if (client_rx.have == need) {
                const uint8_t *payload = client_rx.buf + sizeof hdr;
                int error = 0, enabled = (seat_phase >= SEAT_ACTIVE) || seat_phase == SEAT_STARTING;
                switch (hdr.opcode) {
    case CLIENT_OPEN_SEAT: {
        static const char seat_name[] = "seat0";
        uint16_t slen = sizeof seat_name;
        char resp[2 + sizeof seat_name];
        memcpy(resp, &slen, 2);
        memcpy(resp + 2, seat_name, slen);
        send_fd(cfd, SERVER_SEAT_OPENED, resp, sizeof resp, -1);
        if (enabled) send_fd(cfd, SERVER_ENABLE_SEAT, NULL, 0, -1);
        break;
    }
    case CLIENT_OPEN_DEVICE: {
        uint16_t plen;
        if (hdr.size < sizeof plen || ndevs == 64) { error = EINVAL; break; }
        memcpy(&plen, payload, sizeof plen);
        if (plen == 0 || plen > hdr.size - sizeof plen || plen >= 128) { error = EINVAL; break; }
        if (!enabled) {
            /* An enable from before the disable can run last. */
            if (seat_phase == SEAT_RELEASED) if (cfd >= 0 && !disabling) disabling = send_fd(cfd, SERVER_DISABLE_SEAT, NULL, 0, -1) == 0;
            error = EPERM;
            break;
        }
        char asked[128], path[PATH_MAX];
        snprintf(asked, sizeof asked, "%.*s", (int)plen, (const char *)payload + 2);
        if (!realpath(asked, path)) { error = errno; break; }
        if (strncmp(path, "/dev/dri/", 9) && strncmp(path, "/dev/input/event", 16)) { error = ENOENT; break; }
        int is_drm = strstr(path, "/dri/card") != NULL, starting = seat_phase == SEAT_STARTING;
        if (starting && !is_drm) { error = EPERM; break; } /* what is typed now is not for it */
        char matched[64];
        if (is_drm && seat_display_card[0] && strcmp(seat_display_card, "auto") != 0 &&
            !screen_card_matches(path, seat_display_card) &&
            screen_select_card_path(seat_display_card, matched, sizeof matched) == 0 && access(matched, F_OK) == 0) {
            say("seat: skipping %s (display_card=%s)", path, seat_display_card);
            error = EACCES;
            break;
        }
        int dev_fd = open(path, O_RDWR | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (dev_fd >= 0 && (fstat(dev_fd, &st) < 0 || !S_ISCHR(st.st_mode))) { close(dev_fd); dev_fd = -1; errno = ENOENT; }
        if (dev_fd < 0) { error = errno; break; }
        if (!is_drm && (error = device_refused(dev_fd))) { close(dev_fd); break; }
        if (is_drm && seat_phase != SEAT_ACTIVE)
            ioctl(dev_fd, DRM_IOCTL_DROP_MASTER, 0); /* the first to open a card without a master is made it */
        else if (is_drm && ioctl(dev_fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
            error = errno;
            close(dev_fd);
            break;
        }
        int id = next_dev_id++;
        devs[ndevs] = (struct seat_dev){ .id = id, .fd = dev_fd, .is_drm = is_drm };
        snprintf(devs[ndevs++].path, sizeof devs[0].path, "%.127s", path);
        send_fd(cfd, SERVER_DEVICE_OPENED, &id, sizeof id, dev_fd);
        if (starting) if (cfd >= 0 && !disabling) disabling = send_fd(cfd, SERVER_DISABLE_SEAT, NULL, 0, -1) == 0; /* read in its event loop, with all backends there */
        break;
    }
    case CLIENT_CLOSE_DEVICE: {
        int id;
        if (hdr.size != sizeof id) { error = EINVAL; break; }
        memcpy(&id, payload, sizeof id);
        for (int i = 0; i < ndevs; i++) {
            if (devs[i].id == id) {
                if (devs[i].is_drm) ioctl(devs[i].fd, DRM_IOCTL_DROP_MASTER, 0);
                close(devs[i].fd);
                devs[i] = devs[--ndevs];
                break;
            }
        }
        send_fd(cfd, SERVER_DEVICE_CLOSED, NULL, 0, -1);
        break;
    }
    case CLIENT_DISABLE_SEAT:
        disabling = 0;
        if (seat_phase == SEAT_STARTING) seat_phase = SEAT_RELEASED;
        send_fd(cfd, SERVER_SEAT_DISABLED, NULL, 0, -1);
        break;
    case CLIENT_PING: send_fd(cfd, SERVER_PONG, NULL, 0, -1); break;
    case CLIENT_CLOSE_SEAT: send_fd(cfd, SERVER_SEAT_CLOSED, NULL, 0, -1); break;
    default: error = EINVAL; break;
    }
                if (error) send_fd(cfd, SERVER_ERROR, &error, sizeof error, -1);
                client_rx_reset();
                work++;
                continue;
            }
        }
        ssize_t n = recv(cfd, client_rx.buf + client_rx.have, need - client_rx.have, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) { work++; continue; }
        if (n <= 0) return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        client_rx.have += (size_t)n;
        if (!client_rx.partial_since) client_rx.partial_since = uptime();
        /* A completed stage must be processed before yielding: its last
         * bytes may have drained the socket. */
        if (client_rx.have < need) work++;
    }
    return 0;
}

/* The keyboards process 1 lends with the seat ("take", "keys"), passed on to
 * locachy-bar, which reads no input device of its own: what process 1
 * revokes when it takes the seat back (EVIOCREVOKE) it revokes in the bar
 * too, as it does for every program it lends them to. seat keeps a copy of
 * each, to give a bar started later, and the locks (Caps and Num Lock)
 * process 1 gave with them (-1: none given), passed on as it gave them. */
#define MAX_KEYBOARDS 12
static int keyboards[MAX_KEYBOARDS], nkeyboards, bar_keys = -1, lent_locks = -1;
static int window_requests = -1;

/* Process 1 owns the wait panel's lifetime. The seat caches its visible
 * generation on the private keyboard link (also across a bar self-exec). */
static uint64_t desktop_wait_generation;

static int desktop_generation(const char *text, uint64_t *generation)
{
    if (!*text || text[strspn(text, "0123456789")]) return 0;
    errno = 0;
    unsigned long long n = strtoull(text, NULL, 10);
    if (errno) return 0;
    *generation = n;
    return 1;
}

static void bar_link_drop(int ctl, int lost)
{
    if (lost) say("seat: locachy-bar's link is unavailable");
    if (bar_keys >= 0) close(bar_keys);
    bar_keys = -1;
    int report = lost || desktop_wait_generation;
    desktop_wait_generation = 0;
    if (ctl >= 0 && report) control_send_fields(ctl, (const char *const[]){ "desktop-wait-lost", NULL });
}

static void bar_send(int ctl, const char *msg, size_t len, const int *fds, int nfds, int log_packet)
{
    if (bar_keys < 0 || !len || control_send(bar_keys, msg, len, fds, nfds) >= 0) return;
    if (log_packet) say("seat: cannot pass %s to locachy-bar: %s", msg, strerror(errno));
    bar_link_drop(ctl, 1);
}

static void bar_wait_publish(int ctl)
{
    if (bar_keys < 0) { bar_link_drop(ctl, 0); return; }
    char msg[sizeof "desktop-wait" + 24];
    int len = snprintf(msg, sizeof msg, "desktop-wait%c%llu", 0, (unsigned long long)desktop_wait_generation);
    bar_send(ctl, msg, (size_t)len, NULL, 0, 0);
}

static void seat_set_phase(int ctl, enum seat_phase phase)
{
    seat_phase = phase;
    if (phase == SEAT_TAKING || !desktop_wait_generation) return;
    if (phase == SEAT_RELEASED) desktop_wait_generation = 0;
    bar_wait_publish(ctl);
}

static void seat_notify(const char *msg)
{
    if (window_requests >= 0 && base_packet_send(window_requests, msg, strlen(msg), NULL, 0, MSG_DONTWAIT) < 0) {
        say("seat: could not notify labwc-control (%s): %m", msg);
        shutdown(window_requests, SHUT_RDWR);
    }
}

/* Process 1's container states for the bar's launcher: "apps" and the rows
 * home reads with "apps?" (apps_list), pushed whenever one changes. The
 * last one is kept for a bar that asks again ("apps?": after it starts or
 * runs a new build in place); 0: none received yet. */
static char bar_apps[CONTROL_MAX];
static int bar_apps_len;

static int bar_locks_seen; /* a "locks" from the bar was read (its answer to a release) */

/* The bar reports locks (its grab may hide them from process 1), activity,
 * wait-panel actions, and tablet mode and Keep awake requests. A query after
 * self-exec only replays a panel that still belongs to the active seat; the
 * container states are replayed whether the seat is active or not. */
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
            if (is_labwc && seat_phase == SEAT_ACTIVE) seat_notify("bar-activity");
            else if (ctl >= 0 && (seat_phase >= SEAT_ACTIVE)) control_send(ctl, "input-activity", 14, NULL, 0);
            continue;
        }
        if (n == 1 && strcmp(fields[0], "released") == 0) {
            bar_locks_seen = 1;
            continue;
        }
        if (len == sizeof "desktop-wait?" - 1 && strcmp(fields[0], "desktop-wait?") == 0) {
            if ((seat_phase >= SEAT_ACTIVE) && desktop_wait_generation) bar_wait_publish(ctl);
            continue;
        }
        if (len == sizeof "apps?" - 1 && strcmp(fields[0], "apps?") == 0) {
            bar_send(ctl, bar_apps, (size_t)bar_apps_len, NULL, 0, 1);
            continue;
        }
        if (n == 2 && strcmp(fields[0], "desktop-close") == 0) {
            uint64_t generation;
            if (ctl >= 0 && (seat_phase >= SEAT_ACTIVE) && desktop_wait_generation &&
                desktop_generation(fields[1], &generation) && generation == desktop_wait_generation) {
                char number[24];
                snprintf(number, sizeof number, "%llu", (unsigned long long)generation);
                control_send_fields(ctl, (const char *const[]){ "desktop-close", number, NULL });
            }
            continue;
        }
        if (n != 2) continue;
        if (!strcmp(fields[0], "locks")) {
            long locks = strtol(fields[1], &end, 10);
            if (locks < 0 || locks > (KEYS_LOCK_CAPS | KEYS_LOCK_NUM) || *end) continue;
            bar_locks_seen = 1;
        } else if ((strcmp(fields[0], "tablet") && strcmp(fields[0], "keep-awake")) ||
                   (strcmp(fields[1], "on") && strcmp(fields[1], "off") && strcmp(fields[1], "toggle"))) continue;
        if (ctl >= 0) control_send_fields(ctl, (const char *const[]){ fields[0], fields[1], NULL });
    }
    if (bar_keys >= 0 && (len == 0 || (len < 0 && errno != EAGAIN && errno != EINTR))) bar_link_drop(ctl, 1);
}

static void keyboards_lent(int ctl, const int *fds, int n)
{
    if (n >= 0) {
        for (int i = 0; i < nkeyboards; i++) close(keyboards[i]);
        nkeyboards = 0;
        for (int i = 0; i < n; i++) {
            if (is_labwc && nkeyboards < MAX_KEYBOARDS) keyboards[nkeyboards++] = fds[i];
            else close(fds[i]);
        }
        if (!is_labwc) return;
    }
    char msg[16] = "keys";
    int len = lent_locks >= 0 ? snprintf(msg, sizeof msg, "keys%c%d", 0, lent_locks) : 4;
    bar_send(ctl, msg, (size_t)len, keyboards, nkeyboards, 1);
}

/* A "take"'s keyboards (after the unused screen lease) and a "keys"'s
 * belong to the bar. All other messages must have no descriptors. */
static void seat_control_message(int ctl, char *msg, int len, int *fds, int n)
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
        bar_send(ctl, bar_apps, (size_t)bar_apps_len, NULL, 0, 1);
        return;
    }
    if (n || len >= CONTROL_MAX - 1 || msg[len - 1] == '\0') return;
    char *fields[3];
    if (control_fields(msg, len, fields, 3) != 2) return;
    if (strcmp(fields[0], "caps") == 0) {
        if (strcmp(fields[1], "0") != 0 && strcmp(fields[1], "1") != 0) return;
        lent_locks = (lent_locks & KEYS_LOCK_NUM) | (fields[1][0] == '1' ? KEYS_LOCK_CAPS : 0);
        bar_send(ctl, msg, (size_t)len, NULL, 0, 0);
        return;
    }
    uint64_t generation;
    if (strcmp(fields[0], "desktop-wait") || !desktop_generation(fields[1], &generation)) return;
    if (generation && bar_keys >= 0 && seat_phase == SEAT_RELEASED) return;
    desktop_wait_generation = generation;
    if (seat_phase != SEAT_TAKING || !generation || bar_keys < 0) bar_wait_publish(ctl);
}

/* End must reach every child; preserve other signal blocks inherited at entry. */
static sigset_t child_unblock;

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
    int pidfd = pidfd_open(pid, 0);
    double deadline = uptime() + 0.05;
    int reaped = 0;
    for (;;) {
        if (!reaped && waitpid(pid, NULL, WNOHANG) == pid) reaped = 1;
        if (kill(-pid, 0) < 0 && errno == ESRCH) break;
        double left = deadline - uptime();
        if (left <= 0) break;
        int ms = (int)(left * 1000) + 1;
        /* Wait for the leader's exit event, or check the remaining group when
         * the leader has already exited or pidfds are unavailable. */
        struct pollfd leader = { .fd = reaped ? -1 : pidfd, .events = POLLIN };
        poll(&leader, 1, leader.fd < 0 && ms > 2 ? 2 : ms);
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
            if (on) say("seat: the previous gestures helper is still ending");
            return;
        }
        gestures_stopping = -1;
    }
    if (gestures_pid > 0) {
        if (!stop_group(gestures_pid)) gestures_stopping = gestures_pid;
        gestures_pid = -1;
    }
    if (!on || gestures_stopping > 0 || access(GESTURES, X_OK) != 0) return;
    char *const argv[] = { GESTURES, NULL };
    struct base_child_setup s = { .fd = { -1, -1, -1 }, .flags = BASE_CHILD_SESSION,
                                  .unblock = &child_unblock, .env_name = "WAYLAND_DISPLAY", .env_value = "wayland-0" };
    gestures_pid = base_child_spawn(GESTURES, argv, &s);
}

#define X11_RECORD "/run/user/0/locachy-x11-display"
#define XWAYLAND "/usr/bin/Xwayland"
#define X11_WAIT 10
#define BAR_SOCKET "/run/user/0/locachy-bar.sock"
#define BAR_WAIT 4
#define CONTROL_PROGRAM "/usr/local/lib/locachy/labwc-control"
#define CONTROL_SOCKET_NAME "locachy-control.sock"
#define CONTROL_SOCKET "/run/user/0/" CONTROL_SOCKET_NAME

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
    if (bg_pid > 0 && strcmp(path, bg_path) == 0) return;
    if (bg_pid > 0) { kill(bg_pid, SIGTERM); base_child_wait(bg_pid, 0, 0, NULL); bg_pid = -1; }
    if (!path[0]) return;
    if (access(path, R_OK) != 0) { say("seat: wallpaper %s: %m", path); return; }
    bg_pid = base_child_spawn("/usr/bin/swaybg", (char *const[]){ "swaybg", "-m", "fill", "-i", path, NULL },
        &(struct base_child_setup){ .fd = { -1, -1, -1 }, .unblock = &child_unblock,
                                    .env_name = "WAYLAND_DISPLAY", .env_value = "wayland-0" });
    if (bg_pid < 0) say("seat: cannot start swaybg: %m");
    else {
        base_copy_z(bg_path, sizeof bg_path, path);
        say("seat: wallpaper %s", path);
    }
}

/* From locachy-bar and labwc-control: collect one batch, since repeated
 * requests coalesce and only the last delivered switch direction is used. */
struct seat_signals { int home, lock, tablet, move, child, term; };

static void seat_signal_collect(int sig, void *arg)
{
    struct seat_signals *s = arg;
    /* The old handlers could not receive a signal blocked at entry. */
    if (sig != SIGCHLD && sigismember(&child_unblock, sig) != 1) return;
    const struct { int sig, *slot, value; } events[] = {
        { SIGCHLD, &s->child, 1 }, { SIGTERM, &s->term, 1 },
        { SIGUSR1, &s->home, 1 }, { SIGUSR2, &s->lock, 1 },
        { SIGRTMIN + 2, &s->tablet, 1 }, { SIGRTMIN, &s->move, 1 }, { SIGRTMIN + 1, &s->move, -1 },
    };
    for (size_t i = 0; i < sizeof events / sizeof *events; i++)
        if (events[i].sig == sig) { *events[i].slot = events[i].value; break; }
}

/* The path check that authorizes launch remains in process 1. A live display
 * link is only requested from home, never through the compositor. */
static int window_request_valid(const char *program, const char *target)
{
    const struct base_native_program *p = base_native_find(program);
    return p && !(p->flags & BASE_NATIVE_DIRECT_ONLY) && base_native_validate(p, target, 0);
}

/* locachy-seat --window PROGRAM [TARGET], as the top bar runs it: through
 * labwc-control's socket to the running seat, which passes it on to process
 * 1. The window's start shows in home and in the log; this only says whether
 * the request was taken. */
enum seat_client_action { SEAT_CLIENT_WINDOW, SEAT_CLIENT_OPEN, SEAT_CLIENT_STOP };

static int seat_client(enum seat_client_action action, int argc, char **argv)
{
    char request[16 + 64 + BASE_NATIVE_TARGET_MAX];
    int n;
    if (action == SEAT_CLIENT_WINDOW) {
        const char *target = argc > 1 ? argv[1] : "";
        if (argc < 1 || argc > 2 || !window_request_valid(argv[0], target)) {
            fprintf(stderr, "usage: locachy-seat --window view|edit|archive [FILE] | files [FOLDER] | "
                            "settings [network|power|devices|date-time|hardware|control-center] | packages | firmware | "
                            "mixer | bluetooth | network | monitor | term\n");
            return 2;
        }
        n = snprintf(request, sizeof request, target[0] ? "window %s %s" : "window %s", argv[0], target);
    } else {
        int stop = action == SEAT_CLIENT_STOP;
        int own_tor = !stop && argc == 2 && !strcmp(argv[0], "--own-tor");
        const char *name = own_tor ? argv[1] : argc == 1 ? argv[0] : "";
        if (!base_valid_app_name(name, 0)) {
            fprintf(stderr, "%s\n", stop ? "usage: locachy-seat --stop CONTAINER" :
                    "usage: locachy-seat --open [--own-tor] CONTAINER");
            return 2;
        }
        n = snprintf(request, sizeof request, "%s %s", stop ? "stop" : own_tor ? "open-own-tor" : "open", name);
    }
    char path[sizeof ((struct sockaddr_un *)0)->sun_path], reply[160];
    if (base_runtime_socket(CONTROL_SOCKET_NAME, path, sizeof path) < 0 &&
        (errno == ENAMETOOLONG || base_path_join(path, sizeof path, "/run/user/0", CONTROL_SOCKET_NAME) < 0)) {
        fprintf(stderr, "locachy-seat: cannot find the window control socket: %s\n", strerror(errno));
        return 1;
    }
    int got = base_unix_exchange(path, request, (size_t)n, reply, sizeof reply, 1000);
    if (got <= 0) {
        fprintf(stderr, "locachy-seat: no answer from the window control: %s\n", got < 0 ? strerror(errno) : "empty reply");
        return 1;
    }
    if (got >= 2 && strncmp(reply, "ok", 2) == 0) return 0;
    fprintf(stderr, "locachy-seat: %s\n", reply);
    return 1;
}

/* The idle messages are only accepted from the helper's private socket.
 * Keep the last reported state to clear it if the helper disconnects. */
static int idle_blanked;

static void window_link_drop(int ctl)
{
    base_close(window_requests);
    window_requests = -1;
    if (!idle_blanked) return;
    idle_blanked = 0;
    if (ctl >= 0) control_send_fields(ctl, (const char *const[]){ "idle-power-lost", NULL });
}

/* Drain queued datagrams in a bounded non-blocking loop (-1: peer closed/error). */
static int window_forward(int requests, int ctl)
{
    enum { WHEN_ACTIVE = 1, WHEN_BLANKED = 2, KEEP_BLANKED = -1 };
    static const struct { const char *name; int when, blanked; } idle[] = {
        { "idle-blanked", WHEN_ACTIVE, 1 }, { "idle-lock", WHEN_ACTIVE, KEEP_BLANKED },
        { "idle-unblanked", WHEN_BLANKED, 0 }, { "idle-power-lost", WHEN_ACTIVE | WHEN_BLANKED, 0 },
    };
    for (int count = 0; count < 64; count++) {
        char msg[16 + 64 + BASE_NATIVE_TARGET_MAX + 1], *fields[4];
        ssize_t len = recv(requests, msg, sizeof msg - 1, MSG_DONTWAIT | MSG_TRUNC);
        if (len <= 0) return len < 0 && (errno == EAGAIN || errno == EINTR) ? 0 : -1;
        if ((size_t)len >= sizeof msg) continue;
        msg[len] = '\0';
        if ((size_t)len == strlen(msg)) {
            int when = (seat_phase == SEAT_ACTIVE ? WHEN_ACTIVE : 0) | (idle_blanked ? WHEN_BLANKED : 0);
            for (size_t i = 0; i < sizeof idle / sizeof *idle; i++) {
                if (!(idle[i].when & when) || strcmp(msg, idle[i].name)) continue;
                if (idle[i].blanked != KEEP_BLANKED) idle_blanked = idle[i].blanked;
                if (ctl >= 0) control_send_fields(ctl, (const char *const[]){ msg, NULL });
                break;
            }
            continue;
        }
        int n = base_packet_fields(msg, (size_t)len, fields, 4);
        int ok = (n >= 2 && n <= 3 && strcmp(fields[0], "window") == 0 &&
                  window_request_valid(fields[1], n == 3 ? fields[2] : "")) ||
                 (n == 3 && strcmp(fields[0], "app") == 0 &&
                  (strcmp(fields[1], "open") == 0 || strcmp(fields[1], "open-own-tor") == 0 ||
                   strcmp(fields[1], "stop") == 0) &&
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

static void fallback_bad_key(const char *rc_key, const char *key, void *arg)
{
    (void)arg;
    say("seat: %s: \"%s\" is not a key; not bound in the fallback labwc configuration", rc_key, key);
}

/* Keep the compositor hotkeys and pointer click/scroll policy even if settings
 * --apply failed. The input method bindings belong to the bar, so leave IME
 * unset here. */
static const char *labwc_fallback_from(const char *template_path, const char *out_path)
{
    char *xml;
    size_t len;
    if (labwc_render_from_rc(template_path, &xml, &len, fallback_bad_key, NULL) < 0) {
        say("seat: cannot render %s: %s; labwc reads the template", template_path, strerror(errno));
        return template_path;
    }
    int rc = conf_write_atomic(out_path, xml, len, 0644);
    if (rc < 0) say("seat: cannot write %s: %s; labwc reads the template", out_path, strerror(errno));
    free(xml);
    return rc == 0 ? out_path : template_path;
}

struct compositor_start { char **argv; const char *socket, *drm_devices; };

static int compositor_exec(void *arg)
{
    const struct compositor_start *start = arg;
    char **argv = start->argv;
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
    setenv("SEATD_SOCK", start->socket, 1);
    if (start->drm_devices[0]) setenv("WLR_DRM_DEVICES", start->drm_devices, 1);
    if (seat_phase == SEAT_STARTING) setenv("WLR_LIBINPUT_NO_DEVICES", "1", 1); /* they come with the first take */
    if (is_labwc) {
        /* Its Xwayland's display is labwc's to choose (DISPLAY), none other. */
        unsetenv("DISPLAY");
        unsetenv("XAUTHORITY");
        const char *rc = access(LABWC_RC, R_OK) == 0 ? LABWC_RC :
            labwc_fallback_from("/etc/locachy/labwc/rc.xml", LABWC_FALLBACK_RC);
        execl(argv[0], argv[0], "-C", "/etc/locachy/labwc", "-c", rc, (char *)NULL);
    } else {
        execvp(argv[0], argv);
    }
    dprintf(2, "seat: cannot run %s: %s\n", argv[0], strerror(errno));
    return 127;
}

static pid_t start_linked_client(const char *path, const char *env, int *link, const sigset_t *unblock, int require_link)
{
    if (access(path, X_OK) != 0) { say("seat: cannot run %s: %m", path); return -1; }
    int pair[2] = { -1, -1 };
    char number[16];
    struct base_child_setup setup = { .fd = { -1, -1, -1 }, .unblock = unblock };
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) < 0 ||
        fcntl(pair[1], F_SETFD, 0) < 0) {
        say("seat: cannot pass a private socket to %s: %m", path);
        base_close(pair[0]); base_close(pair[1]);
        if (require_link) return -1;
        pair[0] = pair[1] = -1;
    } else {
        snprintf(number, sizeof number, "%d", pair[1]);
        setup.env_name = env;
        setup.env_value = number;
    }
    pid_t pid = base_child_spawn(path, (char *const[]){ (char *)path, NULL }, &setup);
    if (pid < 0) {
        say("seat: cannot start %s: %m", path);
        base_close(pair[0]);
    } else *link = pair[0];
    base_close(pair[1]);
    return pid;
}

struct window_control { const char *socket; pid_t pid; int pidfd, ready; };
static const struct base_watch_spec display_watch = { "/run/user/0", IN_CREATE | IN_MOVED_TO };

static void start_window_control(struct window_control *control, int *ready_fd)
{
    control->ready = 0;
    /* A killed client's socket must not count for the replacement. */
    if (unlink(control->socket) < 0 && errno != ENOENT) {
        say("seat: cannot clear %s before starting window control: %m", control->socket);
        return;
    }
    if (*ready_fd < 0) *ready_fd = base_inotify_open(&display_watch, 1, NULL);
    if (*ready_fd < 0) say("seat: cannot watch the display sockets: %m");
    control->pid = start_linked_client(CONTROL_PROGRAM, "LOCACHY_SEAT_REQUESTS", &window_requests, &child_unblock, 1);
    if (control->pid < 0) return;
    control->pidfd = pidfd_open(control->pid, 0);
    if (control->pidfd < 0) say("seat: cannot watch labwc-control by pidfd: %m; using SIGCHLD");
    if (seat_phase != SEAT_ACTIVE) seat_notify("seat-release");
}

static void window_control_step(int ctl, struct window_control *control, int *ready_fd, int ended, int restart)
{
    if (control->pid <= 0) return;
    int status;
    pid_t pid = 0;
    if (ended) {
        do pid = waitpid(control->pid, &status, WNOHANG); while (pid < 0 && errno == EINTR);
        if (pid < 0) say("seat: cannot reap labwc-control (pid %d): %m", (int)control->pid);
    }
    /* The socket is published after the container display is set up. */
    if (pid >= 0 && !control->ready) control->ready = access(control->socket, F_OK) == 0;
    if (!pid) return;
    int restart_ready = pid > 0 && restart && control->ready;
    const char *note = restart_ready ? "; restarting" : control->ready ? "" :
        " without observed socket readiness; not restarting";
    if (pid > 0) say("seat: labwc-control (pid %d) exited with status %d%s", (int)pid,
                     WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), note);
    window_link_drop(ctl);
    base_close(control->pidfd);
    control->pid = control->pidfd = -1;
    if (restart_ready) start_window_control(control, ready_fd);
}

static void stop_children(pid_t comp_pid, pid_t bar_pid, pid_t control_pid)
{
    const pid_t children[] = { comp_pid, bar_pid, control_pid, bg_pid };
    for (size_t i = 0; i < sizeof children / sizeof *children; i++)
        if (children[i] > 0) kill(children[i], SIGTERM);
    gestures(0);
}

/* Before the compositor is told to disable its seat, as seatd's
 * seat_disable_client deactivates the devices first: every input device is
 * revoked (EVIOCREVOKE, which also cuts the compositor's copies), so that a
 * compositor that hangs or ignores the request reads no key typed elsewhere. */
static int release_devices(int ctl, int cfd, enum seat_phase had)
{
    for (int i = 0; i < ndevs; i++) {
        if (!devs[i].is_drm && ioctl(devs[i].fd, EVIOCREVOKE, NULL) < 0 && errno != ENODEV) {
            say("seat: cannot revoke %s; ending compositor before handover: %m", devs[i].path);
            return -1;
        }
    }
    if (cfd >= 0 && had >= SEAT_ACTIVE) if (cfd >= 0 && !disabling) disabling = send_fd(cfd, SERVER_DISABLE_SEAT, NULL, 0, -1) == 0;
    /* Input alone has no DRM master to wait for. The next take waits for the answer. */
    if (had < SEAT_INPUT) {
        if (had == SEAT_ACTIVE && cfd >= 0) {
            double deadline = uptime() + (is_labwc ? 0.25 : 0.35);
            while (disabling) {
                struct pollfd cp = { .fd = cfd, .events = POLLIN };
                int left = (int)((deadline - uptime()) * 1000);
                if (left <= 0) break;
                if (poll(&cp, 1, left) < 0 && errno == EINTR) continue;
                if (!(cp.revents & POLLIN)) break;
                if (handle_client_msg(cfd) < 0) break;
            }
            if (disabling) {
                say("seat: compositor did not disable its devices; ending it before handover");
                return -1;
            }
        }
        if (drm_masters(0) < 0) {
            say("seat: DRM master release failed; ending compositor before retry");
            return -1;
        }
    }
    control_send(ctl, "released", 8, NULL, 0);
    return 0;
}

/* The "take", "input" or "input-viewer" that waits, once the compositor has answered what it was
 * told last. shown: its clients are there (gestures). -1: it cannot have the screens. */
static int take_step(int ctl, int cfd, pid_t bar_pid, int shown)
{
    if (take_waiting == CTL_OTHER || disabling) return 0;
    int enabled = seat_phase == SEAT_STARTING; /* since it opened the seat, or is when it does */
    enum seat_phase phase = take_waiting == CTL_TAKE ? SEAT_ACTIVE : take_waiting == CTL_INPUT ? SEAT_INPUT : SEAT_VIEWER;
    int input = phase != SEAT_ACTIVE;
    take_waiting = CTL_OTHER;
    if (!input && (request_master(ctl) < 0 || drm_masters(1) < 0)) {
        say("seat: refusing to enable a compositor without DRM master");
        return -1;
    }
    if (cfd >= 0 && !enabled) send_fd(cfd, SERVER_ENABLE_SEAT, NULL, 0, -1);
    /* Without the screens labwc-control has none to time, and process 1 times them itself. */
    if (is_labwc && !input) seat_notify("seat-take");
    if (bar_pid > 0) kill(bar_pid, SIGUSR1);
    seat_set_phase(ctl, phase);
    if (is_labwc && !input) wallpaper();
    if (is_labwc) gestures(shown && phase != SEAT_VIEWER);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: seat COMMAND [ARG...]\n");
        return 2;
    }
    static const char *const flags[] = { [SEAT_CLIENT_WINDOW] = "--window", [SEAT_CLIENT_OPEN] = "--open",
                                        [SEAT_CLIENT_STOP] = "--stop" };
    for (size_t i = 0; i < sizeof flags / sizeof *flags; i++)
        if (!strcmp(argv[1], flags[i])) return seat_client((enum seat_client_action)i, argc - 2, argv + 2);
    is_labwc = strcmp(argv[1], "/usr/bin/labwc") == 0;
    /* Until there is a compositor to serve, SIGTERM can end us directly,
     * including while waiting on control, udevadm or settings. */
    sigset_t term, child_mask;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    if (sigprocmask(SIG_UNBLOCK, &term, &child_mask) < 0) {
        say("seat: cannot unblock SIGTERM: %m");
        return 1;
    }
    sigdelset(&child_mask, SIGTERM);

    int ctl = control_fd();
    enum seat_ctl_event event = CTL_TAKE;
    while (ctl >= 0) {
        event = seat_ctl_recv(ctl, 0);
        if (event == CTL_END || (event == CTL_TAKE && request_master(ctl) < 0)) return 1;
        if (event == CTL_TAKE || event == CTL_BACKGROUND) break;
    }
    seat_set_phase(ctl, event == CTL_TAKE ? SEAT_ACTIVE : SEAT_STARTING);

    char *trigger[] = { "/usr/bin/udevadm", "trigger", "--action=add", "--subsystem-match=input",
                        "--subsystem-match=drm", "--settle", NULL };
    int udev = base_udev_wait_and_trigger(&(struct base_child_spec){ .argv = trigger, .mask = &child_mask,
                                          .flags = BASE_CHILD_GROUP }, 30000, 5000);
    if (udev < 0) say("seat: cannot prepare udev devices: %s", errno == ENODEV ? "service_udev is disabled" : strerror(errno));
    else if (udev) say("seat: udevadm failed (status %d)", udev);
    if (is_labwc) {
        char tc[32] = "";
        if (access(LABWC_RC, R_OK) != 0 || (rc_get("touchpad_clicks", tc, sizeof tc) && !strcmp(tc, "pointing"))) {
            char *const apply_argv[] = { "settings", "--apply", NULL };
            int rc = base_child_run(&(struct base_child_spec){ .path = "/usr/local/bin/settings", .argv = apply_argv,
                                                               .mask = &child_mask });
            if (rc < 0) say("seat: cannot run settings --apply: %s", strerror(errno));
            else if (rc >= 128) say("seat: settings --apply terminated by signal %d", rc - 128);
            else if (rc != 0) say("seat: settings --apply failed (exit %d)", rc);
        }
    }
    const char *card_env = getenv("LOCACHY_DRM_CARD");
    if (card_env && *card_env) snprintf(seat_display_card, sizeof seat_display_card, "%s", card_env);
    else rc_get("display_card", seat_display_card, sizeof seat_display_card);
    char selected_drm[128] = "";
    int hybrid = 0;
    if (seat_display_card[0] && strcmp(seat_display_card, "auto") != 0) {
        if (screen_select_card_path(seat_display_card, selected_drm, sizeof selected_drm) == 0 &&
            access(selected_drm, F_OK) == 0) {
            say("seat: display_card=%s selected %s", seat_display_card, selected_drm);
        } else {
            say("seat: display_card=%s matched no DRM card; falling back to auto", seat_display_card);
            selected_drm[0] = '\0';
        }
    } else if (!getenv("WLR_DRM_DEVICES") && !getenv("WLR_RENDER_DRM_DEVICE") && !getenv("WLR_BACKENDS")) {
        struct screen_hybrid_route route;
        if (screen_hybrid_route(&route)) {
            snprintf(selected_drm, sizeof selected_drm, "%s:%s", route.panel_card, route.offload_card);
            if (is_labwc) hybrid = 1;
            say("seat: hybrid DRM order %s", selected_drm);
        }
    }

    char sock_path[108];
    seat_socket_path(is_labwc, getpid(), sock_path, sizeof sock_path);
    if (!is_labwc) mkdir("/run/locachy", 0755);
    int lfd = base_unix_listen(sock_path, SOCK_STREAM | SOCK_NONBLOCK, 0600);
    if (lfd < 0) {
        say("seat: cannot listen on %s: %s", sock_path, strerror(errno));
        return 1;
    }

    static const char *const labwc_files[] = {
        "/run/user/0/locachy-0", CONTROL_SOCKET, BAR_SOCKET,
        X11_RECORD, "/run/user/0/wayland-0", "/run/user/0/wayland-0.lock",
    };
    if (is_labwc) for (size_t i = 0; i < 4; i++) unlink(labwc_files[i]);
    if (base_sticky_dir("/tmp/.X11-unix") < 0)
        say("seat: cannot prepare /tmp/.X11-unix: %s", strerror(errno));

    const int signals[] = { SIGUSR1, SIGUSR2, SIGRTMIN, SIGRTMIN + 1, SIGRTMIN + 2, SIGCHLD, SIGTERM };
    int signal_fd = base_signalfd_open(signals, sizeof signals / sizeof *signals, 1, &child_mask);
    if (signal_fd < 0) {
        say("seat: cannot open the signal descriptor: %m");
        close(lfd); unlink(sock_path);
        return 1;
    }
    sigemptyset(&child_unblock);
    for (size_t i = 0; i < sizeof signals / sizeof *signals; i++)
        if (sigismember(&child_mask, signals[i]) == 0) sigaddset(&child_unblock, signals[i]);

    struct compositor_start start = { argv + 1, sock_path, selected_drm };
    const struct base_child_spec compositor = { .mask = &child_mask, .entry = compositor_exec, .entry_arg = &start };
    pid_t comp_pid = base_child_start_pid(&compositor);
    if (comp_pid < 0) {
        say("seat: cannot start %s: %m", argv[1]);
        close(signal_fd);
        close(lfd); unlink(sock_path);
        return 1;
    }

    enum { DISPLAY_OTHER, START_CLIENTS, WAIT_WAYLAND, CLIENTS_STARTED, DISPLAY_READY } startup =
        !is_labwc ? DISPLAY_OTHER : hybrid ? WAIT_WAYLAND : START_CLIENTS;
    int cfd = -1, comp_status = 0, ending = 0;
    double display_started = uptime(), display_up = 0;
    pid_t bar_pid = -1;
    struct window_control control = { .socket = CONTROL_SOCKET, .pid = -1, .pidfd = -1 };
    int ready_fd = is_labwc ? base_inotify_open(&display_watch, 1, NULL) : -1;
    say("seat: started %s (pid %d), seatd socket %s", argv[1], (int)comp_pid, sock_path);
    int comp_fd = pidfd_open(comp_pid, 0);
    enum { P_LFD, P_CFD, P_CTL, P_SIGNAL, P_COMP, P_READY, P_REQ, P_REP, P_WINDOW, P_COUNT };
    struct pollfd p[P_COUNT] = {0};

    for (;;) {
        struct seat_signals pending = {0};
        if (base_signalfd_drain(signal_fd, seat_signal_collect, &pending) < 0) {
            say("seat: cannot read the signal descriptor: %m");
            break;
        }
        short ctl_events = p[P_CTL].revents;
        event = ctl_events & (POLLHUP | POLLERR | POLLNVAL) ? CTL_END :
                ctl_events & POLLIN ? seat_ctl_recv(ctl, ending || pending.term) : CTL_OTHER;
        if (event == CTL_END) { close(ctl); ctl = -1; }
        if (!ending && (pending.term || event == CTL_END)) {
            /* Do not close a live ctl until exit: process 1 treats EOF as death.
             * Keep libseat connected while the compositor tears down. */
            ending = 1;
            stop_children(comp_pid, bar_pid, control.pid);
        }
        int timeout = -1;
        if (!ending && startup >= START_CLIENTS && startup < DISPLAY_READY) {
            double now = uptime(), elapsed = now - display_started;
            int wayland = access("/run/user/0/wayland-0", F_OK) == 0;
            if (wayland && !display_up) display_up = now;
            double up = display_up ? now - display_up : 0; /* its clients can start only then */
            if (startup == START_CLIENTS || (startup == WAIT_WAYLAND && wayland)) {
                if (setenv("WAYLAND_DISPLAY", "wayland-0", 1) < 0) {
                    say("seat: cannot set the clients' display: %m");
                    bar_link_drop(ctl, 1);
                    /* Startup readiness below still reports a timeout. */
                } else {
                    /* Started without the screens, the bar is not told of a release: it knows from here. */
                    if (seat_phase != SEAT_ACTIVE) setenv("LOCACHY_BAR_RELEASED", "1", 1);
                    else unsetenv("LOCACHY_BAR_RELEASED");
                    /* A take or release may come before its handlers are there: it unblocks the two itself then. */
                    sigset_t bar_unblock = child_unblock;
                    sigdelset(&bar_unblock, SIGUSR1);
                    sigdelset(&bar_unblock, SIGUSR2);
                    start_window_control(&control, &ready_fd);
                    bar_pid = start_linked_client("/usr/local/bin/locachy-bar", "LOCACHY_BAR_KEYS", &bar_keys, &bar_unblock, 0);
                    if (bar_pid < 0 || bar_keys < 0) bar_link_drop(ctl, 1);
                    keyboards_lent(ctl, NULL, -1); /* resend those of the first take */
                    if ((seat_phase >= SEAT_ACTIVE) && desktop_wait_generation) bar_wait_publish(ctl);
                }
                startup = CLIENTS_STARTED;
            }
            int x11 = access(X11_RECORD, F_OK) != 0 && access(XWAYLAND, X_OK) == 0;
            int bar = bar_pid > 0 && access(BAR_SOCKET, F_OK) != 0;
            if (wayland && ctl >= 0 && control.pid > 0 && access("/run/user/0/locachy-0", F_OK) == 0 &&
                access(control.socket, F_OK) == 0 && (!x11 || up > X11_WAIT) && (!bar || up > BAR_WAIT)) {
                control.ready = 1;
                if (x11) say("seat: Xwayland did not start within %d s: X11 programs cannot open windows", X11_WAIT);
                if (bar) say("seat: locachy-bar did not start within %d s: tray and notifications may be unavailable", BAR_WAIT);
                startup = DISPLAY_READY;
                control_send(ctl, "display-ready", 13, NULL, 0);
                wallpaper(); /* swaybg needs wayland-0: it does not wait for it */
                gestures((seat_phase >= SEAT_ACTIVE) && seat_phase != SEAT_VIEWER);
            } else if (elapsed > COMPOSITOR_WAIT) {
                say("seat: labwc startup timed out");
                break; /* process 1 has not started a stop deadline */
            } else {
                double left = wayland && bar && up <= BAR_WAIT ? BAR_WAIT - up : wayland && x11 && up <= X11_WAIT ? X11_WAIT - up :
                              COMPOSITOR_WAIT - elapsed;
                timeout = ready_fd < 0 ? 1000 : (int)(left * 1000) + 10;
            }
        }
        if (!ending) {
            if (pending.home || pending.lock || (!p[P_CTL].revents && p[P_REP].revents)) bar_reports(ctl);
            if (ctl >= 0) {
                const struct { int pending; const char *command, *arg; } requests[] = {
                    { pending.home, "home", NULL }, { pending.lock, "lock", NULL },
                    { pending.tablet, "tablet", "toggle" }, { pending.move, "switch", pending.move > 0 ? "next" : "prev" },
                };
                for (size_t i = 0; i < sizeof requests / sizeof *requests; i++) {
                    if (requests[i].pending)
                        control_send_fields(ctl, (const char *const[]){ requests[i].command, requests[i].arg, NULL });
                }
            }
            if (p[P_READY].revents && base_inotify_drain(ready_fd, 1, NULL, NULL) < 0) {
                say("seat: cannot read display socket events: %m");
                base_close(ready_fd);
                ready_fd = -1;
            }
            if (p[P_REQ].revents && (window_forward(window_requests, ctl) < 0 || !(p[P_REQ].revents & POLLIN)))
                window_link_drop(ctl);
            if (event >= CTL_TAKE && event <= CTL_VIEWER) take_waiting = event;
            else if (event == CTL_RELEASE) {
                double release_started = uptime();
                enum seat_phase had = seat_phase;
                take_waiting = CTL_OTHER;
                if (had != SEAT_STARTING) seat_set_phase(ctl, SEAT_RELEASED);
                gestures(0);
                double gestures_stopped = uptime();
                bar_reports(ctl);
                if (bar_pid > 0) {
                    bar_locks_seen = 0;
                    kill(bar_pid, SIGUSR2);
                    double answer_until = uptime() + 0.015;
                    while (bar_keys >= 0 && !bar_locks_seen) {
                        double left = answer_until - uptime();
                        struct pollfd bar_answer = { .fd = bar_keys, .events = POLLIN };
                        if (left <= 0 || poll(&bar_answer, 1, (int)(left * 1000) + 1) <= 0) break;
                        bar_reports(ctl);
                    }
                }
                bar_reports(ctl);
                keyboards_lent(ctl, NULL, 0);
                if (is_labwc) seat_notify("seat-release");
                if (release_devices(ctl, cfd, had) < 0) break; /* process 1 is waiting for the screens */
                if (uptime() - release_started > 0.10) {
                    say("seat: released in %.0f ms (gestures %.0f ms)",
                        (uptime() - release_started) * 1000, (gestures_stopped - release_started) * 1000);
                }
            } else if (event == CTL_WAKE_SCREEN && is_labwc && seat_phase == SEAT_ACTIVE) {
                seat_notify("wake-screen");
            }
        }

        if (p[P_LFD].revents & POLLIN) {
            int new_cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (new_cfd >= 0 && cfd >= 0) { say("seat: a second seat client refused"); close(new_cfd); }
            else if (new_cfd >= 0 && !seat_peer_allowed(new_cfd, is_labwc, comp_pid)) close(new_cfd);
            else if (new_cfd >= 0) { cfd = new_cfd; client_rx_reset(); }
        }
        short client_events = p[P_CFD].revents;
        int drop_client = cfd >= 0 &&
            (((client_events & POLLIN) && handle_client_msg(cfd) < 0) || (client_events & (POLLHUP | POLLERR)));
        if (cfd >= 0 && !drop_client && client_rx.have > 0 && client_rx.partial_since > 0) {
            double left = client_rx.partial_since + SEAT_RX_STALL_S - uptime();
            if (left <= 0) {
                say("seat: disconnecting stalled seat client");
                drop_client = 1;
            } else {
                int ms = (int)(left * 1000) + 1;
                if (timeout < 0 || ms < timeout) timeout = ms;
            }
        }
        if (drop_client) {
            close(cfd);
            cfd = -1;
            disabling = 0;
            client_rx_reset();
            close_all_devices();
        }
        if (!ending && take_step(ctl, cfd, bar_pid, startup == DISPLAY_READY) < 0) {
            /* A lost supervisor is not a handover failure with someone waiting. */
            struct pollfd link = { .fd = ctl };
            if (poll(&link, 1, 0) <= 0 || !(link.revents & (POLLHUP | POLLERR))) break;
            p[P_CTL].revents = link.revents;
            continue;
        }

        int st = 0;
        pid_t died;
        do died = waitpid(comp_pid, &st, WNOHANG); while (died < 0 && errno == EINTR);
        if (died) comp_pid = -1;
        if (died < 0) { say("seat: cannot reap %s: %m", argv[1]); break; }
        if (died > 0) {
            st = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            comp_status = st;
            say("seat: %s (pid %d) exited with status %d", argv[1], (int)died, st);
            if (!ending && hybrid && st != 0 && startup == WAIT_WAYLAND && seat_phase != SEAT_RELEASED) {
                hybrid = disabling = 0;
                if (cfd >= 0) { close(cfd); cfd = -1; client_rx_reset(); }
                close_all_devices();
                if (comp_fd >= 0) { close(comp_fd); comp_fd = -1; }
                unlink("/run/user/0/wayland-0");
                unlink("/run/user/0/wayland-0.lock");
                say("seat: hybrid startup failed; retrying with wlroots discovery");
                selected_drm[0] = '\0';
                comp_pid = base_child_start_pid(&compositor);
                if (comp_pid > 0) {
                    comp_fd = pidfd_open(comp_pid, 0);
                    display_started = uptime();
                    continue;
                }
                say("seat: cannot retry %s: %m", argv[1]);
            }
            break;
        }
        if (!ending) {
            window_control_step(ctl, &control, &ready_fd, p[P_WINDOW].revents || (control.pidfd < 0 && pending.child), 1);
            if (startup == DISPLAY_READY && ready_fd >= 0 && (control.ready || control.pid < 0)) {
                close(ready_fd);
                ready_fd = -1;
            }
        }
        const int fds[P_COUNT] = {
            lfd, cfd, ctl, signal_fd, comp_fd, ending ? -1 : ready_fd,
            ending ? -1 : window_requests, ending ? -1 : bar_keys, ending ? -1 : control.pidfd,
        };
        for (size_t i = 0; i < P_COUNT; i++) p[i] = (struct pollfd){ .fd = fds[i], .events = POLLIN };
        if (poll(p, P_COUNT, timeout) < 0 && errno != EINTR) {
            say("seat: cannot poll seat connections: %m");
            break;
        }
    }

    window_control_step(ending ? -1 : ctl, &control, &ready_fd, 1, 0);
    if (!ending) stop_children(comp_pid, bar_pid, control.pid);
    window_link_drop(ending ? -1 : ctl);
    if (is_labwc) for (size_t i = 0; i < sizeof labwc_files / sizeof *labwc_files; i++) unlink(labwc_files[i]);
    close_all_devices();
    base_close(cfd);
    base_close(control.pidfd);
    base_close(comp_fd);
    base_close(ready_fd);
    close(signal_fd);
    close(lfd); unlink(sock_path);
    return is_labwc ? 0 : comp_status;
}
