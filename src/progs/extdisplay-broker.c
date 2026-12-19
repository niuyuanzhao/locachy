/* extdisplay-broker: the privileged half of the extended display (tools/EXTDISPLAY.md).
 *
 * extdisplay starts it as "extdisplay-broker --control-fd N" with one end of a
 * SOCK_SEQPACKET pair and nothing else. On "pair NAME INDEX ADDRESS" it leases that
 * Thunderbolt/USB4 network interface: it records the lease in a root-only
 * file under /run, moves the interface out of locachy-net (where NetworkManager
 * has the network) into a fresh network namespace with only its IPv6
 * link-local address. It can also listen on eligible LAN interfaces in
 * locachy-net while the setting and firewall allow it. It sends the bound
 * listeners to one isolated, unprivileged TLS pump, which relays the chosen
 * connection to extdisplay in the "paired" message. On release, carrier loss,
 * a lease that fails while it is
 * prepared, or control EOF the interface goes back to locachy-net if it is
 * still the leased device; NetworkManager then applies its configured policy.
 * Individual connections can leave while the lobby and its advertisement
 * stay up. When an attempt ends with carrier, the lease is kept for the next
 * attempt until one of those. The broker never drives NetworkManager.
 *
 * On "pair open" it opens a LAN pairing window: an 8-digit code for the
 * frontend, the SPAKE2+ registration record for the pump, pair=1 in the LAN
 * advertisement. A host the person accepts, by code or (cable session guests)
 * by "remember", is saved through locachy-pair; the pump then gets the grown
 * peer table and the LAN offer a new nonce and tags.
 *
 * Nothing but the broker process holds the session namespace: no bind mount,
 * no name, and the pump dies with the broker. If the broker dies without a
 * clean end, the namespace collapses; the kernel then moves a hardware device
 * (thunderbolt-net has no link ops) to the initial namespace, and
 * link/90-locachy-network.rules runs network-client, which moves it back into
 * locachy-net. Virtual devices are destroyed with the namespace instead. The
 * record stays until the device is back in locachy-net. */
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <linux/rtnetlink.h>
#include <net/if_arp.h>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include "base.h"
#include "config.h"
#include "exec.h"
#include "extdisplay-broker.h"
#include "extdisplay-discovery.h"
#include "extdisplay-pair.h"
#include "extdisplay-protocol.h"
#include "file-io.h"
#include "json-helpers.h"
#include "internal.h"
#include "sandbox.h"
#include "session.h"

/* While waiting for thunderbolt-net carrier (IFF_LOWER_UP), Linux's tbnet
 * stops sending TBIP_LOGIN after a remote logout, a DMA/HopID setup failure,
 * or 60 failed attempts until the interface is bounced DOWN -> UP
 * (tbnet_stop -> tbnet_open). Re-kick periodically with bounded backoff. */
#ifdef EXTDISPLAY_BROKER_TEST_CARRIER_KICK_MS
#define BROKER_CARRIER_KICK_MS EXTDISPLAY_BROKER_TEST_CARRIER_KICK_MS
#else
#define BROKER_CARRIER_KICK_MS 10000LL
#endif
#ifdef EXTDISPLAY_BROKER_TEST_CARRIER_BOUNCE_MS
#define BROKER_CARRIER_BOUNCE_MS EXTDISPLAY_BROKER_TEST_CARRIER_BOUNCE_MS
#else
#define BROKER_CARRIER_BOUNCE_MS 500LL
#endif
/* Each bounce makes the Mac see a fresh ThunderboltIP login, which can take the
 * shared port from another healthy peer; a peer that stays silent gets this
 * many bounces per lease and is then left alone. */
#define BROKER_CARRIER_MAX_KICKS 3

enum attempt_state { IDLE, WAIT_CARRIER, WAIT_ADDRESS, DISCOVERY, STARTING, READY };
enum lan_state { LAN_OFF, LAN_WAITING, LAN_REFUSED, LAN_FAILED, LAN_STARTING, LAN_LISTENING };
enum lobby_phase { UNOCCUPIED, HELD, ACTIVATING, ACTIVE, RETIRING };
enum remember_step { NOT_ASKED, ASKED, NAMED }; /* a cable session guest's remember */
struct lobby_slot {
    enum lobby_phase state;
    int peer, listener, announced, requested;
    enum remember_step remember;
    char guest[EXTDISPLAY_BROKER_HOST_NAME]; /* the name it gave to remember */
};

#ifdef EXTDISPLAY_BROKER_TEST_REFRESH_MS
#define LAN_REFRESH_MS EXTDISPLAY_BROKER_TEST_REFRESH_MS
#else
#define LAN_REFRESH_MS 20000LL
#endif
#define LAN_READY_MS 10000LL
#define LAN_TIMEOUT_S 60
#define NFT_MS 5000
#define PAIR_SAVE_MS 20000 /* locachy-pair add; its first run also makes the host certificate */

static int control = -1, home_ns = -1, nl_home = -1, home_monitor = -1, lock_fd = -1, log_fd = 2;
static int subscribed, shared_netns_mode, paired_only_mode;
static void broker_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static uid_t pump_uid;
static gid_t pump_gid;
static char boot_id[64];

/* Runtime-PM hold on Thunderbolt/USB4 host controllers while extdisplay-broker
 * is open: some controllers (notably Alpine Ridge JHL6540 in runtime D3) miss
 * host-to-host replugs while suspended. Open before the read-only /sys
 * mount and restore "auto" on exit. */
#define TB_PM_MAX 16
static int tb_pm_fds[TB_PM_MAX];
static int tb_pm_count;

static void tb_pm_release(void)
{
    while (tb_pm_count > 0) {
        int fd = tb_pm_fds[--tb_pm_count];
        if (lseek(fd, 0, SEEK_SET) != 0 || write(fd, "auto\n", 5) != 5)
            broker_log("cannot restore Thunderbolt runtime PM to auto");
        close(fd);
    }
}

/* need_config: the PCI functions that have a config space; else the bus's
 * host routers ("N-0"). */
static void tb_pm_scan(const char *dir_path, int need_config)
{
    DIR *dir = opendir(dir_path);
    if (!dir) return;
    for (struct dirent *e; tb_pm_count < TB_PM_MAX && (e = readdir(dir));) {
        char path[PATH_MAX];
        const char *p = e->d_name;
        if (need_config) {
            if (e->d_name[0] == '.') continue;
            int cn = snprintf(path, sizeof path, "%s/%s/config", dir_path, e->d_name);
            if (cn <= 0 || (size_t)cn >= sizeof path || access(path, F_OK) != 0) continue;
        } else {
            while (*p >= '0' && *p <= '9') p++;
            if (p == e->d_name || strcmp(p, "-0") != 0) continue;
        }
        int npath = snprintf(path, sizeof path, "%s/%s/power/control", dir_path, e->d_name);
        if (npath < 0 || (size_t)npath >= sizeof path) continue;
        int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        char buf[16];
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n > 0) {
            buf[n] = '\0';
            while (n > 0 && strchr("\r\n ", buf[n - 1])) buf[--n] = '\0';
        }
        if (n <= 0 || strcmp(buf, "auto") != 0 || lseek(fd, 0, SEEK_SET) != 0 || write(fd, "on\n", 3) != 3) {
            close(fd);
            continue;
        }
#ifdef EXTDISPLAY_BROKER_TEST_DRIVER
        (void)ftruncate(fd, 3);
#endif
        tb_pm_fds[tb_pm_count++] = fd;
    }
    closedir(dir);
}

static struct lease {
    enum attempt_state state;
    char name[IFNAMSIZ];
    int ifindex;
    struct identity id;
    int recorded, moved, shared;
    int code_accepted;
    int link_bouncing, carrier_kicks;
    int sess_ns, nl_sess, nl_mon, sess_ifindex;
    struct in6_addr linklocal;
    int listener; /* fd + 1, zero when closed */
    unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES];
    struct extdisplay_discovery discovery;
    struct extdisplay_discovery_offer offer;
    long long deadline;
} L = { .sess_ns = -1, .nl_sess = -1, .nl_mon = -1, .discovery = { .pid = -1, .status = -1 } };

struct lan_listener { struct extdisplay_endpoint link; int fd; }; /* fd + 1 */
static struct lan_source {
    int wanted, monitor, watch, offered, reported, rotating;
    enum lan_state state;
    struct lan_listener ifaces[EXTDISPLAY_BROKER_LAN_MAX]; /* ID is array index + 1 */
    struct extdisplay_discovery discovery;
    struct extdisplay_discovery_offer offer;
    long long ready_due, refresh_due;
    char failure[360]; /* why the last LAN start failed */
} N = { .monitor = -1, .watch = -1, .discovery = { .pid = -1, .status = -1 } };

static struct lobby {
    pid_t pump;
    int status, front; /* front: pending until the pump confirms activation */
    int showing;      /* one plus the active slot, 0 when no host is shown */
    unsigned acked, removed, ignore_ack[BROKER_LISTENERS];
    int lan_hosts;
    struct lobby_slot slots[EXTDISPLAY_BROKER_SLOTS];
    struct extdisplay_broker_key peers;
    struct { char id[33], name[EXTDISPLAY_BROKER_HOST_NAME]; } hosts[EXTDISPLAY_BROKER_MAX_PEERS];
    long long idle_due;
} P = { .pump = -1, .status = -1, .front = -1 };

/* The LAN pairing window, open while due is set. The code goes only to the
 * frontend; the pump gets the registration record for the offer nonce. */
static struct pairing {
    long long due;
    char code[EXTDISPLAY_PAIR_DIGITS + 1];
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES]; /* the record's */
    unsigned char record[EXTDISPLAY_PAIR_RECORD_MAX];
    int record_len, wrong;
    int waiting; /* one plus the slot whose sender waits for the person */
    pid_t pump;  /* the pump that holds the record */
    char guest[EXTDISPLAY_BROKER_HOST_NAME];
} W;

static int update_held(void);
static void pump_failed(const char *reason);
static int pair_close(const char *line, int republish);
static int pair_offer(void);
static int pairing_reply(const char *word, int slot, const char *arg);

static void broker_log(const char *format, ...)
{
    char line[600];
    va_list args;
    int n = snprintf(line, sizeof line, "%sextdisplay-broker: ", log_fd == 2 ? "" : "<6>");
    va_start(args, format);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, format, args);
    va_end(args);
    strcat(line, "\n");
    (void)!write(log_fd, line, strlen(line));
}

static int __attribute__((format(printf, 3, 4))) packet_line(int sock, int fd, const char *format, ...)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 1];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof line) { errno = EMSGSIZE; return -1; }
    /* Blocking as before: the pump never blocks on its status socket. */
    int rc = base_packet_send(sock, line, (size_t)n, &fd, fd >= 0, 0);
    OPENSSL_cleanse(line, sizeof line);
    return rc;
}

/* The lease record, one root-only file per device under /run (gone at boot):
 * written before the device leaves locachy-net, removed once it is back there
 * or never left. A record that outlives its broker means the lease did not
 * end cleanly; that device is not leased again until it is back in
 * locachy-net. Nothing here drives NetworkManager. */
/* The record file of the device with this address, colons dropped. */
static int record_path(const char *address, char *out, size_t size)
{
    int k = snprintf(out, size, "%s/lease-", BROKER_STATE_DIR);
    size_t n;
    if (k <= 0 || (size_t)k >= size) return -1;
    n = (size_t)k;
    for (const char *p = address; *p; p++) {
        if (*p == ':') continue;
        if (n + 2 >= size) return -1;
        out[n++] = *p;
    }
    out[n] = 0;
    return 0;
}

/* Compare the permanent (or current) hardware address, not the sysfs path:
 * a replug can return through a different port or dock. */
static int same_device(const struct link_info *info, const char *address)
{
    char seen[3 * HWADDR_MAX];
    return format_hwaddr(info, seen, sizeof seen) == 0 && !strcmp(seen, address);
}

/* Records of earlier leases, at start, scan and pair: one of an earlier boot
 * is dropped, and so is one whose device is back in locachy-net; the others
 * stay and are reported. Leftover temporary files are dropped. */
static void stale_check(void)
{
    DIR *dir = opendir(BROKER_STATE_DIR);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir));) {
        int temp = !strncmp(entry->d_name, ".lease-", 7) && strstr(entry->d_name, ".tmp.");
        if (!temp && strncmp(entry->d_name, "lease-", 6) != 0) continue;
        char path[PATH_MAX], boot[64], name[IFNAMSIZ], address[3 * HWADDR_MAX], device[512];
        if (base_path_join(path, sizeof path, BROKER_STATE_DIR, entry->d_name) < 0) continue;
        const char *suffix = strchr(entry->d_name, '.');
        if (temp || (suffix && (!strcmp(suffix, ".new") || !strcmp(suffix, ".lock")))) { unlink(path); continue; }
        int ifindex, version;
        FILE *f = fopen(path, "re");
        int fields = f ? fscanf(f, "extdisplay-broker-lease %d\nboot %63s\nname %15s\nifindex %d\naddress %95s\ndevice %511s",
                                &version, boot, name, &ifindex, address, device) : 0;
        if (f) fclose(f);
        if (fields != 6 || version != 1 || !valid_ifname(name)) broker_log("removing an unreadable lease record");
        else if (!strcmp(boot, boot_id)) {
            struct link_info links[64];
            int found = ifindex > 0 && nl_links(nl_home, ifindex, links, 1) > 0 && same_device(links, address);
            int n = found ? 0 : nl_links(nl_home, 0, links, 64);
            for (int i = 0; i < n && !found; i++) {
                struct link_info seen;
                found = links[i].type != ARPHRD_LOOPBACK && same_device(&links[i], address) &&
                        nl_links(nl_home, links[i].ifindex, &seen, 1) > 0 && same_device(&seen, address);
            }
            broker_log("lease of %s did not end cleanly; its device is %sback in locachy-net%s",
                       name, found ? "" : "not ", found ? "" : " yet");
            if (!found) continue;
        }
        unlink(path);
    }
    closedir(dir);
    int dfd = open(BROKER_STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) { fsync(dfd); close(dfd); }
}

static unsigned lan_mask(void)
{
    unsigned mask = 0;
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++) if (N.ifaces[i].fd) mask |= 1u << (i + 1);
    return mask;
}

static void pump_stop(void)
{
    if (P.pump > 0) {
        /* Allow TLS close_notify without depending on an unresponsive peer. */
        if (P.status >= 0 && shutdown(P.status, SHUT_WR) == 0) {
            const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 500 };
            int left;
            struct pollfd p = { P.status, POLLIN, 0 };
            char discard[256];
            while ((left = base_deadline_left_ms(&deadline)) > 0 && poll(&p, 1, left) > 0 &&
                   recv(P.status, discard, sizeof discard, MSG_DONTWAIT) > 0) { }
        }
        kill(P.pump, SIGKILL);
        (void)base_child_wait(P.pump, 0, 0, NULL);
    }
    if (P.status >= 0) close(P.status);
    if (P.front >= 0) close(P.front);
    OPENSSL_cleanse(&P.peers, sizeof P.peers);
    P = (struct lobby){ .pump = -1, .status = -1, .front = -1 };
}

static void lobby_idle_update(void)
{
    if (P.pump <= 0) return;
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
        enum lobby_phase state = P.slots[i].state;
        if (state == HELD || state == ACTIVATING || state == ACTIVE) { P.idle_due = 0; return; }
    }
    if (!P.idle_due) P.idle_due = base_monotonic_ms() + 1000LL * EXTDISPLAY_BROKER_ATTEMPT_SECONDS;
}

/* Retire before publishing source state; a crossed active acknowledgement
 * or terminal reply must not publish a second outcome for the slot. */
static int retire_slot(int i, const char *reason, int report)
{
    struct lobby_slot *slot = &P.slots[i];
    enum lobby_phase state = slot->state;
    if (state != HELD && state != ACTIVATING && state != ACTIVE) return 0;
    slot->state = RETIRING;
    if (state == ACTIVATING && P.front >= 0) { close(P.front); P.front = -1; }
    if (state == ACTIVE) P.showing = 0;
    if (!report || !slot->announced) return 0;
    return state == ACTIVE ? packet_line(control, -1, "session-ended %d %s", i, reason)
                           : packet_line(control, -1, "candidate-gone %d", i);
}

static int remove_listener(int id, int *fd, int report)
{
    if (!*fd) return 0;
    int rc = P.status >= 0 ? packet_line(P.status, -1, "unlisten %d", id) : 0;
    if (P.status >= 0 && !(P.acked & (1u << id))) P.ignore_ack[id]++;
    P.acked &= ~(1u << id);
    P.removed |= 1u << id;
    int old_showing = P.showing;
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if (P.slots[i].listener == id && retire_slot(i, "peer-closed", report) < 0) rc = -1;
    close(*fd - 1);
    *fd = 0;
    if (report && P.status >= 0 && old_showing != P.showing && update_held() < 0) rc = -1;
    lobby_idle_update();
    return rc;
}

static void stop_attempt(void)
{
    extdisplay_discovery_stop(&L.discovery);
    OPENSSL_cleanse(L.offer.code, sizeof L.offer.code);
    OPENSSL_cleanse(L.key, sizeof L.key);
    L.code_accepted = 0;
    int rc = remove_listener(0, &L.listener, N.reported);
    if (!N.reported) P.lan_hosts = 0;
    if (!lan_mask()) pump_stop();
    L.state = IDLE;
    L.link_bouncing = L.carrier_kicks = 0;
    L.deadline = 0;
    if (rc < 0 && P.status >= 0) pump_failed("cannot remove the cable listener from the pump");
}

/* Back to the namespace it came from, by the original name or, when another
 * device took that name meanwhile, by its pattern (as network-client does).
 * NetworkManager gets it back only if it is still the recorded device. */
struct candidate {
    char name[IFNAMSIZ];
    int ifindex, carrier;
    struct identity id;
};
static struct candidate previous[EXTDISPLAY_BROKER_SCAN_MAX];
static int previous_count, candidates_notified;

static int candidates(struct candidate *out);

static void lease_release(const char *error)
{
    int returned = 0;
    int restore_shared_up = L.shared && L.link_bouncing;
    stop_attempt();
    if (L.nl_mon >= 0) close(L.nl_mon);
    if (L.shared) {
        /* Shared-link mode left the device in locachy-net: never move or close
         * home_ns / nl_home, only detach our lease handle. If we were mid-bounce
         * during WAIT_CARRIER recovery, leave the link administratively UP. */
        if (restore_shared_up && L.nl_sess >= 0) (void)nl_link_set(L.nl_sess, L.sess_ifindex, 1);
        L.nl_sess = -1;
        L.sess_ns = -1;
        returned = 1;
    } else if (L.moved && L.nl_sess >= 0) {
        struct link_info sess_info;
        int found = nl_links(L.nl_sess, L.sess_ifindex, &sess_info, 1);
        if (found < 0 && errno == ENODEV) {
            /* The interface was torn down while leased. */
            broker_log("%s vanished during the lease", L.name);
            returned = 1;
        } else if (found <= 0 || !same_device(&sess_info, L.id.address)) {
            /* Never move a device that is not the one leased. */
            broker_log("not returning %s: it is not the leased device any more", L.name);
        } else {
            int e = nl_link_move(L.nl_sess, L.sess_ifindex, home_ns, NULL);
            if (e == -EEXIST) {
                /* A device took the name meanwhile: the pattern gives a free one. */
                char pattern[IFNAMSIZ];
                size_t n = strlen(L.name);
                while (n > 0 && L.name[n - 1] >= '0' && L.name[n - 1] <= '9') n--;
                if (n > IFNAMSIZ - 3) n = IFNAMSIZ - 3;
                snprintf(pattern, sizeof pattern, "%.*s%%d", (int)n, L.name);
                e = nl_link_move(L.nl_sess, L.sess_ifindex, home_ns, pattern);
            }
            if (e == 0) {
                returned = 1;
            } else if (e == -ENODEV) {
                broker_log("%s vanished during the lease", L.name);
                returned = 1; /* nothing is left to return */
            } else {
                broker_log("cannot return %s (%s); it stays in its session namespace", L.name, strerror(-e));
            }
        }
    }
    if (!L.shared) {
        if (L.nl_sess >= 0) close(L.nl_sess);
        if (L.sess_ns >= 0) close(L.sess_ns); /* last reference ends the namespace */
    }
    /* The record goes when the device is back in locachy-net, or never left.
     * Otherwise it stays, and the device cannot be leased again until it is. */
    char path[PATH_MAX];
    if (L.recorded && (returned || !L.moved) && record_path(L.id.address, path, sizeof path) == 0 && unlink(path) == 0) {
        int dfd = open(BROKER_STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) { fsync(dfd); close(dfd); }
    }
    L = (struct lease){ .sess_ns = -1, .nl_sess = -1, .nl_mon = -1, .discovery = { .pid = -1, .status = -1 } };
    /* Returning our own device is not a new user connection. Drain those
     * events before storing the baseline so cancellation cannot auto-loop. */
    if (home_monitor >= 0) (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
    previous_count = candidates(previous);
    if (error) packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "%s", error);
}

/* One attempt's end. A moved device whose cable still has carrier stays
 * leased in its session namespace while the broker runs (the frontend pairs
 * again over the same lease without handing the link to NetworkManager and
 * back); release, carrier loss and the broker's exit return it. */
static void end_attempt(const char *reason)
{
    struct link_info info;
    if (strcmp(reason, "released") && strcmp(reason, "carrier-lost") && L.moved && L.nl_sess >= 0 &&
        nl_links(L.nl_sess, L.sess_ifindex, &info, 1) > 0 && (info.flags & IFF_LOWER_UP) && same_device(&info, L.id.address))
        stop_attempt();
    else lease_release(NULL);
    packet_line(control, -1, "ended %s", reason);
}

static int is_private_dir(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077);
}

static struct json_object *read_private_json(const char *path)
{
    char buf[16384];
    struct stat st;
    struct json_object *obj = NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return NULL;
    if (fstat(fd, &st) == 0 && st.st_uid == geteuid() && !(st.st_mode & 077)) {
        ssize_t r = base_read_regular_fd(fd, buf, sizeof buf);
        if (r > 0) obj = jobj_parse_strict(buf, (size_t)r, 8, 0);
    }
    OPENSSL_cleanse(buf, sizeof buf);
    close(fd);
    return obj;
}

/* A host name as the peer store keeps it (SAFE_NAME_RE): 1-64 printable
 * ASCII, sent at the end of a control line. */
static int host_name_ok(const char *name)
{
    size_t n = name ? strlen(name) : 0;
    for (size_t i = 0; i < n; i++)
        if (name[i] < 0x20 || name[i] > 0x7e) return 0;
    return n > 0 && n < EXTDISPLAY_BROKER_HOST_NAME;
}

/* Load persistent extdisplay peer PSKs and names from BROKER_PEERS_DIR. Peers
 * already loaded keep their index; new ones are appended (the pump's table
 * only grows while it runs). */
static void load_peers(void)
{
    if (is_private_dir(BROKER_PEERS_DIR)) {
        char ppath[PATH_MAX];
        snprintf(ppath, sizeof ppath, "%s/peers", BROKER_PEERS_DIR);
        DIR *dir = is_private_dir(ppath) ? opendir(ppath) : NULL;
        struct dirent *entry;
        while (dir && (entry = readdir(dir)) && P.peers.peer_count < EXTDISPLAY_BROKER_MAX_PEERS) {
            size_t len = strlen(entry->d_name);
            char fpath[PATH_MAX];
            if (entry->d_name[0] == '.' || len < 6 || strcmp(entry->d_name + len - 5, ".json") != 0 ||
                (size_t)snprintf(fpath, sizeof fpath, "%s/%s", ppath, entry->d_name) >= sizeof fpath)
                continue;
            struct json_object *rec = read_private_json(fpath);
            if (!rec) continue;
            /* Validate per locachy_peers.py _validate_peer_record. */
            static const char *const scopes_known[] = { "extdisplay", "compute", "hid", "camera" };
            unsigned char *psk_key = P.peers.peers[P.peers.peer_count];
            struct json_object *scopes = jobj_arr(rec, "scopes");
            const char *peer_id = jobj_str_strict(rec, "peer_id"), *ident = jobj_str_strict(rec, "extdisplay_identity");
            const char *psk_hex = jobj_str_strict(rec, "extdisplay_psk_hex"), *name = jobj_str_strict(rec, "name");
            char want[EXTDISPLAY_BROKER_PEER_ID_MAX];
            size_t id_len = peer_id ? strspn(peer_id, "0123456789abcdef") : 0;
            int ok_rec = id_len >= 16 && id_len <= 32 && !peer_id[id_len] && jobj_int_range(rec, "version", 1, 1, NULL) == 0 &&
                         ident && psk_hex && scopes && json_object_array_length(scopes) > 0 && host_name_ok(name);
            for (int k = 0; ok_rec && k < P.peers.peer_count; k++)
                if (!strcmp(P.hosts[k].id, peer_id)) ok_rec = 0;
            int has_ext = 0;
            for (size_t i = 0; ok_rec && i < json_object_array_length(scopes); i++) {
                const char *sv = jobj_str_strict(json_object_array_get_idx(scopes, i), NULL);
                if (!sv) { ok_rec = 0; break; }
                int known = 0;
                for (size_t k = 0; k < sizeof scopes_known / sizeof scopes_known[0]; k++)
                    if (!strcmp(sv, scopes_known[k])) known = 1;
                if (!known) ok_rec = 0;
                if (!strcmp(sv, "extdisplay")) has_ext = 1;
            }
            if (ok_rec && has_ext &&
                snprintf(want, sizeof want, "locachy-peer-%s", peer_id) < (int)sizeof want &&
                strcmp(ident, want) == 0 &&
                strspn(psk_hex, "0123456789abcdef") == 2 * EXTDISPLAY_BROKER_KEY_BYTES &&
                base_hex_decode(psk_hex, psk_key, EXTDISPLAY_BROKER_KEY_BYTES) == 0) {
                memcpy(P.hosts[P.peers.peer_count].name, name, strlen(name) + 1);
                memcpy(P.hosts[P.peers.peer_count].id, peer_id, id_len + 1);
                P.peers.peer_count++;
            }
            struct json_object *psk = jobj_get(rec, "extdisplay_psk_hex");
            if (psk && json_object_is_type(psk, json_type_string))
                OPENSSL_cleanse((void *)json_object_get_string(psk), (size_t)json_object_get_string_len(psk));
            json_object_put(rec);
        }
        if (dir) closedir(dir);
    }
}

static const char *pump_start(void)
{
    if (P.pump > 0) return NULL;
    int status[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, status) < 0)
        return "cannot create the pump control channel";
    load_peers();
    struct pump_args a = { .status = status[1], .uid = pump_uid, .gid = pump_gid, .parent = getpid(), .key = P.peers };
    P.pump = fork();
    if (P.pump == 0) pump_main(&a);
    OPENSSL_cleanse(&a, sizeof a);
    close(status[1]);
    if (P.pump < 0) {
        close(status[0]);
        pump_stop();
        return "cannot start the TLS pump";
    }
    P.status = status[0];
    lobby_idle_update();
    return NULL;
}

/* Source offers share the peer set; each has its own nonce and instance. With
 * keep (the peers changed) the instance stays and the nonce and tags are new. */
static int offer_generate(struct extdisplay_discovery_offer *offer, int keep)
{
    unsigned char instance[sizeof offer->instance];
    memcpy(instance, offer->instance, sizeof instance);
    *offer = (struct extdisplay_discovery_offer){ .count = P.peers.peer_count };
    if (keep) memcpy(offer->instance, instance, sizeof instance);
    if (RAND_bytes(offer->nonce, sizeof offer->nonce) != 1 ||
        (!keep && RAND_bytes(offer->instance, sizeof offer->instance) != 1))
        return -1;
    /* Inside-out Fisher–Yates: insert each tag into a random slot. */
    for (unsigned i = 0; i < offer->count; i++) {
        unsigned j = arc4random_uniform(i + 1);
        if (j != i) memcpy(offer->tags[i], offer->tags[j], EXTDISPLAY_BROKER_TAG_BYTES);
        if (extdisplay_broker_tag(P.peers.peers[i], offer->nonce, offer->tags[j]) < 0) return -1;
    }
    return 0;
}

static int install_listener(int id, int fd, int ifindex)
{
    char key[2 * EXTDISPLAY_BROKER_KEY_BYTES + 2] = "";
    if (!id && L.code_accepted) {
        key[0] = ' ';
        base_hex_encode(L.key, sizeof L.key, key + 1);
    }
    int rc = packet_line(P.status, fd - 1, "listen %d %s %d%s", id, id ? "lan" : "cable", ifindex, key);
    OPENSSL_cleanse(key, sizeof key);
    return rc;
}

static void __attribute__((noreturn)) exit_stranded(void)
{
    broker_log("cannot return to the home namespace");
    _exit(1); /* Dying returns the cable and closes the listeners. */
}

static const struct { const char *progress; long long ms; const char *expiry; } phases[] = {
    [WAIT_CARRIER] = { "carrier", 0, NULL },
    [WAIT_ADDRESS] = { "address", 10000, EXTDISPLAY_BROKER_RETRY "the cable has carrier but no usable IPv6 link-local address" },
    [STARTING]     = { "listener", 5000, EXTDISPLAY_BROKER_RETRY "the TLS listener did not become ready" },
    [DISCOVERY]    = { "discovery", 10000, EXTDISPLAY_BROKER_RETRY "cable discovery did not become ready" },
    [READY]      = { NULL, 0, NULL }, /* the lobby owns the idle deadline */
};

static const char *slot_name(int slot)
{
    int peer = P.slots[slot].peer;
    return peer >= 0 ? P.hosts[peer].name : "";
}

/* One host's links, best first, each with its candidate LINK. */
enum link_rank { RANK_CABLE, RANK_WIRED, RANK_WIRELESS };
static const char *const rank_links[] = { [RANK_CABLE] = "cable", [RANK_WIRED] = "lan", [RANK_WIRELESS] = "wlan" };

/* The listener of a live slot is installed (removing it retires its slots),
 * and a LAN interface whose wireless mark changes gets a new listener. */
static enum link_rank listener_rank(int id)
{
    return !id ? RANK_CABLE : N.ifaces[id - 1].link.wireless ? RANK_WIRELESS : RANK_WIRED;
}

static int hold_slot(int slot)
{
    return packet_line(P.status, -1, "hold %d %s", slot, P.showing ? slot_name(P.showing - 1) : "");
}

static int announce_slot(int id)
{
    struct lobby_slot *slot = &P.slots[id];
    if (slot->state != HELD || slot->announced ||
        (slot->listener ? N.state != LAN_LISTENING : L.state != READY)) return 0;
    int peer = slot->peer;
    int rc = peer == EXTDISPLAY_BROKER_SESSION ? packet_line(control, -1, "candidate %d cable session", id)
        : packet_line(control, -1, "candidate %d %s %s %s", id, rank_links[listener_rank(slot->listener)],
                      P.hosts[peer].id, slot_name(id));
    if (rc < 0) return -1;
    slot->announced = 1;
    return slot->requested ? packet_line(control, -1, "candidate-request %d", id) : 0;
}

static int announce_pending(void)
{
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) if (announce_slot(i) < 0) return -1;
    return 0;
}

static int announce_hosts(void)
{
    for (int i = 0; i < P.peers.peer_count; i++)
        if (packet_line(control, -1, "host peer %s", P.hosts[i].name) < 0) return -1;
    return 0;
}

static int update_held(void)
{
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if (P.slots[i].state == HELD && hold_slot(i) < 0) return -1;
    return 0;
}

static int enter_phase(enum attempt_state phase)
{
    if (phase == READY && L.state == DISCOVERY) {
        char address[INET6_ADDRSTRLEN];
        if (announce_hosts() < 0 || (L.code_accepted && packet_line(control, -1, "host code") < 0) ||
            !inet_ntop(AF_INET6, &L.linklocal, address, sizeof address) ||
            packet_line(control, -1, "ready %s %s %d", L.name, address, EXTDISPLAY_BROKER_PORT) < 0) return -1;
    }
    L.state = phase;
    L.deadline = phases[phase].ms ? base_monotonic_ms() + phases[phase].ms : 0;
    if (phases[phase].progress) packet_line(control, -1, "preparing %s %s", L.name, phases[phase].progress);
    return phase == READY ? announce_pending() : 0;
}

/* A netlink event can advance preparation; expiry can also run one half of
 * a carrier bounce. Always recheck identity before changing the link. */
static const char *prepare_link(int expired)
{
    struct link_info info;
    int carrier = L.state == WAIT_CARRIER, kicked = 0, other = 0;
    if (!expired && carrier && L.link_bouncing) return NULL;
    if (expired && !carrier) return phases[L.state].expiry;
    for (;;) {
        if (nl_links(L.nl_sess, L.sess_ifindex, &info, 1) <= 0 || !same_device(&info, L.id.address))
            return EXTDISPLAY_BROKER_RETRY "the cable interface disappeared";
        if (!expired || (!L.link_bouncing && (info.flags & IFF_LOWER_UP))) break;
        int up = L.link_bouncing;
        L.link_bouncing = 0;
        if (!up) broker_log("bouncing %s to restart ThunderboltIP login (attempt %d)", L.name, L.carrier_kicks + 1);
        if (nl_link_set(L.nl_sess, L.sess_ifindex, up) < 0)
            return up ? "cannot bring the interface up" : "cannot reset the interface";
        (void)nl_drain_events(L.nl_mon, L.sess_ifindex, NL_EV_LINK | NL_EV_ADDRESS);
        L.link_bouncing = !up;
        if (!up) {
            L.deadline = base_monotonic_ms() + BROKER_CARRIER_BOUNCE_MS;
            return NULL;
        }
        L.carrier_kicks++;
        kicked = 1;
        expired = 0; /* check the link again after bringing it up */
    }
    if (!(info.flags & IFF_LOWER_UP)) {
        if (kicked) L.deadline = L.carrier_kicks < BROKER_CARRIER_MAX_KICKS ? base_monotonic_ms() + BROKER_CARRIER_KICK_MS : 0;
        return carrier ? NULL : EXTDISPLAY_BROKER_RETRY "the cable link went down while preparing";
    }
    if (carrier) enter_phase(WAIT_ADDRESS);
    int found = nl_linklocal(L.nl_sess, L.sess_ifindex, &L.linklocal, &other);
    if (found < 0) return EXTDISPLAY_BROKER_RETRY "cannot read the interface addresses";
    if (!L.shared && (other || nl_default_route(L.nl_sess) != 0))
        return "the session namespace is not link-local only";
    if (!found) return NULL;
    const char *error = pump_start();
    if (error) return error;
    L.code_accepted = !paired_only_mode || !P.peers.peer_count;
    if (offer_generate(&L.offer, 0) < 0 || (L.code_accepted &&
        (RAND_priv_bytes(L.key, sizeof L.key) != 1 ||
         extdisplay_broker_code_encode(L.key, L.offer.code, sizeof L.offer.code) < 0)))
        return "cannot generate cable discovery or the session code";
    struct extdisplay_endpoint link = { .ifindex = L.sess_ifindex, .address = L.linklocal };
    int stranded, fd = listener_open(L.shared ? -1 : L.sess_ns, home_ns, &link, &stranded);
    if (stranded) exit_stranded();
    if (fd < 0) {
        broker_log("cannot open the cable listener: %s", strerror(errno));
        return "cannot listen on the cable's IPv6 link-local address";
    }
    L.listener = fd + 1;
    if (install_listener(0, L.listener, L.sess_ifindex) < 0) {
        pump_failed("cannot pass the cable listener to the pump");
        return NULL;
    }
    enter_phase(STARTING);
    return NULL;
}

/* Read the address and carrier from one link snapshot. The parent path
 * remains part of the identity used to return a moved interface. */
static int read_link_identity(int nl, const char *name, int ifindex, struct identity *id, int *carrier)
{
    struct link_info info;
    char path[PATH_MAX], real[PATH_MAX];
    memset(id, 0, sizeof *id);
    if (ifindex <= 0 || !valid_ifname(name) || nl_links(nl, ifindex, &info, 1) != 1 || strcmp(info.name, name)) return -1;
    if (format_hwaddr(&info, id->address, sizeof id->address) < 0) return -1;
    snprintf(path, sizeof path, "/sys/class/net/%s/device", name);
    if (!realpath(path, real)) strcpy(id->device, "-");
    else if (strlen(real) < sizeof id->device) strcpy(id->device, real);
    else return -1;
    if (carrier) *carrier = (info.flags & (IFF_UP | IFF_LOWER_UP)) == (IFF_UP | IFF_LOWER_UP);
    return 0;
}

/* Run only in the selected session namespace: before moving a link into a
 * fresh namespace (iface == NULL), or on the single link after selection.
 * A shared namespace must never receive the all/default settings. */
static int set_lease_sysctls(const char *iface)
{
    enum { ALL = 1, DEFAULT = 2, IFACE = 4 };
    enum { REDIRECTS4, FORWARD, RA, AUTOCONF, REDIRECTS6, SOLICITATIONS, TEMPADDR };
    static const struct { const char *family, *key; unsigned scope; } sysctls[] = {
        [REDIRECTS4]    = { "ipv4", "accept_redirects", ALL | DEFAULT },
        [FORWARD]       = { "ipv6", "forwarding", ALL | DEFAULT | IFACE },
        [RA]            = { "ipv6", "accept_ra", ALL | DEFAULT | IFACE },
        [AUTOCONF]      = { "ipv6", "autoconf", ALL | DEFAULT | IFACE },
        [REDIRECTS6]    = { "ipv6", "accept_redirects", ALL | DEFAULT | IFACE },
        [SOLICITATIONS] = { "ipv6", "router_solicitations", DEFAULT },
        [TEMPADDR]      = { "ipv6", "use_tempaddr", DEFAULT },
    };
    static const unsigned iface_order[] = { RA, AUTOCONF, FORWARD, REDIRECTS6 };
    const struct { const char *name; unsigned bit; } scopes[] = {
        { "all", ALL }, { "default", DEFAULT }, { iface, IFACE },
    };
    int ok = 1;
    size_t first_scope = iface ? 2 : 0, end_scope = iface ? 3 : 2;
    size_t count = iface ? sizeof iface_order / sizeof iface_order[0] : sizeof sysctls / sizeof sysctls[0];
    for (size_t i = 0; i < count; i++) {
        size_t row = iface ? iface_order[i] : i;
        for (size_t j = first_scope; j < end_scope; j++) {
            if (!(sysctls[row].scope & scopes[j].bit)) continue;
            char path[PATH_MAX];
            snprintf(path, sizeof path, "/proc/sys/net/%s/conf/%s/%s",
                     sysctls[row].family, scopes[j].name, sysctls[row].key);
            if (base_write_file(AT_FDCWD, path, "0") < 0) {
                if (!iface) { broker_log("cannot set %s", path); return 0; }
                ok = 0;
            }
        }
    }
    return ok;
}

static int compare_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int candidates(struct candidate *out)
{
    char names[EXTDISPLAY_BROKER_SCAN_MAX][IFNAMSIZ], *sorted[EXTDISPLAY_BROKER_SCAN_MAX], driver[64];
    int count = 0, used = 0;
    DIR *dir = opendir("/sys/class/net");
    memset(out, 0, sizeof previous);
    if (out == previous) candidates_notified = 0;
    for (struct dirent *e; dir && count < EXTDISPLAY_BROKER_SCAN_MAX && (e = readdir(dir));) {
        if (e->d_name[0] == '.' || sysfs_driver(e->d_name, driver, sizeof driver) < 0 || strcmp(driver, BROKER_DRIVER)) continue;
        sorted[count] = strcpy(names[count], e->d_name); /* sysfs_driver validated the name */
        count++;
    }
    if (dir) closedir(dir);
    qsort(sorted, (size_t)count, sizeof sorted[0], compare_names);
    for (int i = 0; i < count; i++) {
        struct candidate c = { 0 };
        c.ifindex = sysfs_ifindex(sorted[i]);
        if (c.ifindex < 1 || read_link_identity(nl_home, sorted[i], c.ifindex, &c.id, &c.carrier) < 0) continue;
        strcpy(c.name, sorted[i]);
        out[used++] = c;
    }
    if (L.moved && L.nl_sess >= 0 && used < EXTDISPLAY_BROKER_SCAN_MAX) {
        struct link_info info;
        if (nl_links(L.nl_sess, L.sess_ifindex, &info, 1) > 0 && same_device(&info, L.id.address)) {
            struct candidate *c = &out[used++];
            strcpy(c->name, L.name);
            c->ifindex = L.ifindex;
            c->carrier = (info.flags & IFF_LOWER_UP) != 0;
            c->id = L.id;
        }
    }
    return used;
}

/* Commands and terminal replies all carry a single slot digit. An optional
 * trailing field starts at exactly one space and may itself contain spaces. */
static int lobby_id(const char *text, const char **arg)
{
    if (*text < '0' || *text >= '0' + EXTDISPLAY_BROKER_SLOTS || (text[1] && text[1] != ' ')) return -1;
    *arg = text[1] ? text + 2 : NULL;
    return *text - '0';
}

static int choose_slot(int slot)
{
    if (P.slots[slot].state != HELD || !P.slots[slot].announced || P.front >= 0) return 0;
    int plain[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, plain) < 0) return -1;
    P.front = plain[0];
    int rc = 0;
    if (P.showing) {
        int old = P.showing - 1;
        rc = packet_line(P.status, -1, "drop %d replaced %s", old, slot_name(slot));
        if (rc == 0) rc = retire_slot(old, "replaced", 1);
    }
    if (rc == 0) rc = packet_line(P.status, plain[1], "activate %d", slot);
    close(plain[1]);
    if (rc == 0) P.slots[slot].state = ACTIVATING;
    return rc;
}

static int pump_reply(char *line)
{
    char *id = strchr(line, ' ');
    if (!id) return -1;
    *id++ = 0;
    const char *arg = NULL;
    int i = lobby_id(id, &arg);
    if (i < 0) return -1;
    if (!strncmp(line, "pair-", 5) || !strcmp(line, "remember-name")) return pairing_reply(line, i, arg);
    struct lobby_slot *slot = &P.slots[i];
    enum lobby_phase state = slot->state;
    if (!strcmp(line, "auth") && arg && state == UNOCCUPIED) {
        char *end;
        long peer = strtol(arg, &end, 10);
        const char *rest = NULL;
        if (end == arg || *end != ' ') return -1;
        int listener = lobby_id(end + 1, &rest);
        if (listener < 0 || listener >= BROKER_LISTENERS || rest) return -1;
        unsigned bit = 1u << listener;
        if (peer == EXTDISPLAY_BROKER_SESSION ? listener != 0 : peer < 0 || peer >= P.peers.peer_count) return -1;
        if (!(P.acked & bit)) return P.removed & bit ? 0 : -1; /* crossed unlisten */
        if (peer == EXTDISPLAY_BROKER_SESSION && !L.code_accepted) return -1;
        *slot = (struct lobby_slot){ .state = HELD, .peer = (int)peer, .listener = listener };
        /* The same paired host on several links is one host, on its best link:
         * a new slot on a worse link than one it has is dropped; on a better
         * link, its held slots on worse links go first. An activating or
         * active one stays: the frontend's choice moves the session. */
        enum link_rank rank = listener_rank(listener);
        for (int other = 0; peer >= 0 && other < EXTDISPLAY_BROKER_SLOTS; other++) {
            const struct lobby_slot *old = &P.slots[other];
            if (i == other || old->peer != peer || old->state < HELD || old->state >= RETIRING) continue;
            enum link_rank held = listener_rank(old->listener);
            if (rank > held) {
                if (packet_line(P.status, -1, "drop %d released", i) < 0) return -1;
                return retire_slot(i, "released", 0);
            }
            if (rank < held && old->state == HELD) {
                if (packet_line(P.status, -1, "drop %d released", other) < 0 ||
                    retire_slot(other, "released", 1) < 0) return -1;
            }
        }
        lobby_idle_update();
        if (hold_slot(i) < 0) return -1;
        return announce_slot(i);
    }
    if (!strcmp(line, "request") && !arg) {
        if (state == HELD && slot->announced) return packet_line(control, -1, "candidate-request %d", i);
        if (state == HELD) slot->requested = 1;
        return 0; /* can cross choose or unlisten */
    }
    if (!strcmp(line, "active") && !arg) {
        if (state == RETIRING) return 0;
        if (state != ACTIVATING || P.front < 0 || packet_line(control, P.front, "paired") < 0) return -1;
        close(P.front);
        P.front = -1;
        slot->state = ACTIVE;
        P.showing = i + 1;
        return update_held();
    }
    if (!arg || (strcmp(line, "gone") && strcmp(line, "closed"))) return -1;
    broker_log("pump slot %d %s: %s", i, line, arg);
    int old_showing = P.showing;
    if (retire_slot(i, !strcmp(arg, "peer-closed") ? "peer-closed" : "error", 1) < 0) return -1;
    *slot = (struct lobby_slot){ 0 };
    lobby_idle_update();
    if (packet_line(P.status, -1, "forget %d", i) < 0) return -1;
    return (old_showing != P.showing || state == ACTIVATING) ? update_held() : 0;
}

/* A helper (nft, locachy-pair) in the broker's already validated locachy-net
 * namespace. On failure why is its last stderr text, made one printable line,
 * or the reason it did not run or finish. */
static int run_tool(char *const argv[], const char *input, size_t input_len, char *out, size_t out_size,
                    int timeout_ms, char *why, size_t size)
{
    char err[256];
    int rc = base_run_io(argv, input, input_len, out, out_size, err, sizeof err, timeout_ms, BASE_RUN_ERR_TAIL);
    if (rc == 0) return 0;
    int timed_out = rc < 0 && errno == ETIMEDOUT;
    if (err[0]) {
        for (char *c = err; *c; c++) if ((unsigned char)*c < 32 || (unsigned char)*c > 126) *c = ' ';
        size_t n = strlen(err);
        while (n && err[n - 1] == ' ') err[--n] = 0;
    }
    const char *tool = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    if (err[0] && !timed_out) snprintf(why, size, "%s", err);
    else if (timed_out) snprintf(why, size, "%s did not finish within %d s", tool, timeout_ms / 1000);
    else if (rc < 0) snprintf(why, size, "cannot run %s: %s", tool, strerror(errno));
    else snprintf(why, size, "%s exited with status %d", tool, rc);
    return -1;
}

static int lan_firewall(int open, char *why, size_t size)
{
    static const char *const sets[] = { "extdisplay_lan_tcp", "extdisplay_lan_udp" };
    char *batch = NULL;
    size_t length = 0;
    FILE *rules = open_memstream(&batch, &length);
    if (!rules) { snprintf(why, size, "%s", strerror(errno)); return -1; }
    int ok = 1;
    for (unsigned i = 0; i < sizeof sets / sizeof *sets; i++)
        fprintf(rules, "flush set inet locachy-filter %s\n", sets[i]);
    for (unsigned i = 0; open && ok && i < sizeof sets / sizeof *sets; i++) {
        const char *sep = "";
        fprintf(rules, "add element inet locachy-filter %s { ", sets[i]);
        for (int j = 0; j < EXTDISPLAY_BROKER_LAN_MAX; j++) {
            if (!N.ifaces[j].fd) continue;
            const struct extdisplay_endpoint *link = &N.ifaces[j].link;
            char addr[INET6_ADDRSTRLEN];
            if (!valid_ifname(link->name) || !inet_ntop(AF_INET6, &link->address, addr, sizeof addr)) { ok = 0; break; }
            fprintf(rules, "%s\"%s\" . ", sep, link->name);
            if (!i) fprintf(rules, "%s . ", addr);
            fprintf(rules, "%d timeout %ds", i ? EXTDISPLAY_DISCOVERY_PORT : EXTDISPLAY_BROKER_PORT, LAN_TIMEOUT_S);
            sep = ", ";
        }
        fputs(" }\n", rules);
    }
    if (ferror(rules)) ok = 0;
    if (fclose(rules) != 0) ok = 0;
    char *argv[] = { "/usr/bin/nft", "-f", "-", NULL };
    if (!ok) snprintf(why, size, "cannot format the interface set");
    int rc = ok ? run_tool(argv, batch, length, NULL, 0, NFT_MS, why, size) : -1;
    free(batch);
    return rc;
}

static void lan_flush(void)
{
    char why[280];
    if (lan_firewall(0, why, sizeof why) < 0) broker_log("cannot flush the LAN firewall: %s", why);
}

static int tor_runtime(char *why, size_t size)
{
    char tables[4096];
    char *argv[] = { "/usr/bin/nft", "list", "tables", "inet", NULL };
    if (run_tool(argv, NULL, 0, tables, sizeof tables, NFT_MS, why, size) < 0) return -1;
    for (const char *p = tables; *p;) {
        const char *end = strchr(p, '\n');
        if (!end) { snprintf(why, size, "incomplete nft table list"); return -1; }
        static const char table[] = "table inet locachy-tor";
        if ((size_t)(end - p) == sizeof table - 1 && !memcmp(p, table, sizeof table - 1)) return 1;
        p = end + 1;
    }
    if (strlen(tables) < sizeof tables - 1) return 0;
    snprintf(why, size, "incomplete nft table list");
    return -1;
}

static enum lan_state lan_policy(char *why, size_t size)
{
    char tor[CONF_LINE_MAX] = "";
    int enabled = 0;
    struct conf_field fields[] = {
        { "extdisplay_lan", &enabled, CONF_FIELD_BOOL, 0 }, { "service_tor", tor, sizeof tor, 0 },
    };
#if defined(EXTDISPLAY_BROKER_TEST_RC_CONF) || defined(EXTDISPLAY_BROKER_TEST_DRIVER)
    int rc = conf_read_fields(BROKER_RC_CONF, fields, sizeof fields / sizeof *fields);
#else
    int rc = rc_read_fields(fields, sizeof fields / sizeof *fields);
#endif
    if (rc < 0) { snprintf(why, size, "cannot read the network settings: %s", strerror(errno)); return LAN_FAILED; }
    if (!enabled) return LAN_OFF;
    if (tor[0]) return LAN_REFUSED;
    char nft_why[280];
    int runtime = tor_runtime(nft_why, sizeof nft_why);
    if (runtime > 0) return LAN_REFUSED;
    if (runtime < 0) { snprintf(why, size, "cannot check full-system Tor: %s", nft_why); return LAN_FAILED; }
    return LAN_STARTING;
}

/* force: 1 always reports, 0 reports a change, -1 is silent final cleanup. */
static void lan_finish(enum lan_state state, const char *why, int force)
{
    /* Preserve a cable lobby, but leave removals implicit if the last visible
     * source ends. A restart in progress can still own announced LAN slots.
     * Every teardown ends a pairing window (its listener and nonce go). */
    pair_close(force >= 0 ? "closed lan-off" : NULL, 0);
    extdisplay_discovery_stop(&N.discovery);
    if (lan_mask() || N.state == LAN_STARTING || N.state == LAN_LISTENING || !N.wanted) lan_flush();
    int failed = 0;
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++)
        if (remove_listener(i + 1, &N.ifaces[i].fd, force >= 0 && L.state == READY) < 0) failed = 1;
    if (!L.listener) pump_stop();
    else if (L.state != READY) P.lan_hosts = 0;
    N.ready_due = N.refresh_due = 0;
    N.offered = N.reported = N.rotating = 0;
    if (force >= 0 && (force || N.state != state || state == LAN_FAILED)) {
        const char *line = state == LAN_OFF ? "lan off" : state == LAN_WAITING ? "lan waiting" : "lan refused tor";
        if (state == LAN_FAILED) {
            broker_log("LAN: %s", why);
            packet_line(control, -1, "lan failed %s", why);
        } else packet_line(control, -1, "%s", line);
    }
    if (state == LAN_FAILED) snprintf(N.failure, sizeof N.failure, "%s", why);
    N.state = state;
    if (failed && force >= 0 && P.status >= 0) pump_failed("cannot remove a LAN listener from the pump");
}

static void pump_failed(const char *reason)
{
    broker_log("pump: %s", reason);
    if (P.status >= 0) close(P.status);
    P.status = -1;
    if (lan_mask() || N.state == LAN_STARTING) lan_finish(LAN_FAILED, reason, 1);
    if (L.listener) end_attempt("error");
    pump_stop();
}

static int lan_endpoints(struct extdisplay_endpoint *out)
{
    int count = 0;
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++) {
        if (!N.ifaces[i].fd) continue;
        const struct extdisplay_endpoint *link = &N.ifaces[i].link;
        int j = count++;
        while (j && out[j - 1].ifindex > link->ifindex) { out[j] = out[j - 1]; j--; }
        out[j] = *link;
    }
    return count;
}

static void lan_open_advertiser(void)
{
    unsigned mask = lan_mask();
    if (N.state != LAN_STARTING || N.discovery.status >= 0 || !mask || (P.acked & mask) != mask) return;
    char why[360], detail[280];
    enum lan_state policy = lan_policy(why, sizeof why);
    if (policy != LAN_STARTING) { lan_finish(policy, why, 1); return; }
    if (lan_firewall(1, detail, sizeof detail) < 0) {
        snprintf(why, sizeof why, "cannot open the firewall: %s", detail);
        lan_finish(LAN_FAILED, why, 1);
        return;
    }
    struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX];
    int count = lan_endpoints(links);
    assert(!N.offer.code[0]);
    if (pair_offer() < 0) {
        pump_failed("cannot pass the pairing record to the pump");
        return;
    }
    if (extdisplay_discovery_start(&N.discovery, home_ns, links, (size_t)count, &N.offer) < 0) {
        snprintf(why, sizeof why, "cannot start LAN discovery: %s", strerror(errno));
        lan_finish(LAN_FAILED, why, 1);
        return;
    }
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
}

static void lan_reconcile(int force, int refresh)
{
    if (!N.wanted) return;
    char why[360], detail[280];
    if (N.monitor < 0) N.monitor = nl_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
    if (N.watch < 0) {
        char parent[sizeof BROKER_RC_CONF];
        N.watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (N.watch >= 0 && (base_path_parent(BROKER_RC_CONF, parent, sizeof parent) < 0 ||
            inotify_add_watch(N.watch, parent, IN_CLOSE_WRITE | IN_MOVED_TO) < 0)) {
            int saved = errno;
            close(N.watch);
            N.watch = -1;
            errno = saved;
        }
    }
    if (N.monitor < 0 || N.watch < 0) {
        snprintf(why, sizeof why, "cannot watch LAN interfaces or configuration: %s", strerror(errno));
        lan_finish(LAN_FAILED, why, force);
        return;
    }
    enum lan_state policy = lan_policy(why, sizeof why);
    if (policy != LAN_STARTING) { lan_finish(policy, why, force); return; }
    struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX];
    int count = nl_lan_links(nl_home, links, broker_log);
    if (count < 0) {
        snprintf(why, sizeof why, "cannot read local interfaces and addresses: %s", strerror(errno));
        lan_finish(LAN_FAILED, why, 1);
        return;
    }
    if (!count) { lan_finish(LAN_WAITING, NULL, force); return; }
    unsigned keep = 0, matched = 0, previous = lan_mask();
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++) {
        const struct lan_listener *old = &N.ifaces[i];
        if (!old->fd) continue;
        for (int j = 0; j < count; j++) {
            if (old->link.ifindex != links[j].ifindex || strcmp(old->link.name, links[j].name) ||
                memcmp(&old->link.address, &links[j].address, sizeof links[j].address) ||
                old->link.wireless != links[j].wireless) continue;
            keep |= 1u << (i + 1);
            matched |= 1u << j;
        }
    }
    if (keep == previous && matched == (1u << count) - 1) {
        if (refresh) {
            if (N.discovery.status >= 0 && lan_firewall(1, detail, sizeof detail) < 0) {
                snprintf(why, sizeof why, "cannot open the firewall: %s", detail);
                lan_finish(LAN_FAILED, why, 1);
                return;
            }
            N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
        }
        return;
    }
    extdisplay_discovery_stop(&N.discovery);
    if (previous && lan_firewall(0, detail, sizeof detail) < 0) {
        snprintf(why, sizeof why, "cannot update the firewall: %s", detail);
        lan_finish(LAN_FAILED, why, 1);
        return;
    }
    N.state = LAN_STARTING;
    N.rotating = 0; /* an interface change must report the new list */
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++) {
        if (!(keep & (1u << (i + 1))) && remove_listener(i + 1, &N.ifaces[i].fd, L.state == READY || N.reported) < 0) {
            pump_failed("cannot update the pump's LAN listeners");
            return;
        }
    }
    const char *error = pump_start();
    if (error || (!N.offered && offer_generate(&N.offer, 0) < 0)) {
        lan_finish(LAN_FAILED, error ? error : "cannot generate the LAN discovery offer", 1);
        return;
    }
    N.offered = 1;
    for (int j = 0, i = 0; j < count; j++) {
        if (matched & (1u << j)) continue;
        while (N.ifaces[i].fd) i++;
        int stranded, fd = listener_open(-1, home_ns, &links[j], &stranded);
        if (stranded) exit_stranded();
        if (fd < 0) {
            snprintf(why, sizeof why, "cannot listen on %s: %s", links[j].name, strerror(errno));
            lan_finish(LAN_FAILED, why, 1);
            return;
        }
        N.ifaces[i] = (struct lan_listener){ .link = links[j], .fd = fd + 1 };
        if (install_listener(i + 1, fd + 1, links[j].ifindex) < 0) {
            pump_failed("cannot pass a LAN listener to the pump");
            return;
        }
    }
    lan_open_advertiser(); /* removal-only changes may already be acknowledged */
}

static void lan_watch_event(void)
{
    union { struct inotify_event aligned; char bytes[4096]; } buf;
    const char *slash = strrchr(BROKER_RC_CONF, '/');
    const char *filename = slash ? slash + 1 : BROKER_RC_CONF;
    int change = 0, lost = 0;
    for (;;) {
        ssize_t n = read(N.watch, buf.bytes, sizeof buf.bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) { lost = 1; break; }
        for (size_t at = 0; at < (size_t)n;) {
            const struct inotify_event *e = (const void *)(buf.bytes + at);
            at += sizeof *e + e->len;
            if ((e->mask & IN_Q_OVERFLOW) || (e->len && !strcmp(e->name, filename))) change = 1;
            if (e->mask & IN_IGNORED) lost = 1;
        }
    }
    if (lost) { close(N.watch); N.watch = -1; }
    if (change || lost) lan_reconcile(0, 0);
}

static void lan_stop(int report)
{
    N.wanted = 0;
    if (N.watch >= 0) close(N.watch);
    if (N.monitor >= 0) close(N.monitor);
    N.watch = N.monitor = -1;
    lan_finish(LAN_OFF, NULL, report ? 1 : -1);
}

static void lobby_expired(void)
{
    if (L.listener) end_attempt("timeout");
    if (N.state != LAN_LISTENING || W.due) {
        /* The advertisement still has its own readiness deadline, and an
         * open pairing window keeps its nonce and pump: no rotation. */
        if (P.pump > 0) P.idle_due = base_monotonic_ms() + 1000LL * EXTDISPLAY_BROKER_ATTEMPT_SECONDS;
        return;
    }
    extdisplay_discovery_stop(&N.discovery);
    char why[360], detail[280];
    if (lan_firewall(0, detail, sizeof detail) < 0) {
        snprintf(why, sizeof why, "cannot rotate the firewall: %s", detail);
        lan_finish(LAN_FAILED, why, 1);
        return;
    }
    pump_stop();
    N.state = LAN_STARTING;
    N.rotating = 1;
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
    enum lan_state policy = lan_policy(why, sizeof why);
    if (policy != LAN_STARTING) { lan_finish(policy, why, 1); return; }
    const char *error = pump_start();
    if (error || offer_generate(&N.offer, 0) < 0) {
        lan_finish(LAN_FAILED, error ? error : "cannot rotate the LAN discovery offer", 1);
        return;
    }
    P.lan_hosts = 1; /* suppress repeated host lines on a silent rotation */
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++) {
        if (N.ifaces[i].fd && install_listener(i + 1, N.ifaces[i].fd, N.ifaces[i].link.ifindex) < 0) {
            pump_failed("cannot restore a LAN listener to the new pump");
            return;
        }
    }
}

static void lan_discovery_event(void)
{
    int state = extdisplay_discovery_status(&N.discovery);
    if (state < 0) { lan_finish(LAN_FAILED, "LAN discovery could not publish or stopped", 1); return; }
    if (!state || N.state != LAN_STARTING) return;
    N.state = LAN_LISTENING;
    N.ready_due = 0;
    if (!N.rotating) {
        struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX];
        int count = lan_endpoints(links);
        char names[EXTDISPLAY_BROKER_LAN_MAX * IFNAMSIZ + 1] = "";
        for (int i = 0; i < count; i++) { strcat(names, " "); strcat(names, links[i].name); }
        if ((!P.lan_hosts && announce_hosts() < 0) || packet_line(control, -1, "lan listening%s", names) < 0) {
            pump_failed("cannot announce LAN readiness");
            return;
        }
        P.lan_hosts = N.reported = 1;
    }
    N.rotating = 0;
    if (announce_pending() < 0) pump_failed("cannot announce the LAN candidates");
}

/* Publish the LAN offer again on the same listeners and pump (a pairing
 * window opened or closed, or the peers changed): as with rotation, the
 * frontend sees nothing, and the instance stays. */
static void lan_republish(void)
{
    if (N.state != LAN_LISTENING && N.state != LAN_STARTING) return;
    if (N.state == LAN_LISTENING) N.rotating = 1;
    extdisplay_discovery_stop(&N.discovery);
    N.state = LAN_STARTING;
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    lan_open_advertiser();
}

/* The registration record for the current LAN nonce (Argon2id: this blocks
 * for a moment, as the design accepts). No pump holds the new record yet. */
static const char *pair_record(void)
{
    int n = extdisplay_pair_record(W.code, N.offer.nonce, W.record, sizeof W.record);
    if (n <= 0 || (size_t)n > sizeof W.record) return "cannot compute the pairing record";
    W.record_len = n;
    memcpy(W.nonce, N.offer.nonce, sizeof W.nonce);
    W.pump = 0;
    return NULL;
}

static int pair_code_line(void)
{
    long long left = W.due - base_monotonic_ms();
    return packet_line(control, -1, "pair code %s %lld", W.code, left > 0 ? (left + 999) / 1000 : 0);
}

/* End the window: the pump drops the record and its pairing slots, and with
 * republish the offer goes out again without pair=1. line is the frontend's
 * "closed REASON" or "failed TEXT", NULL for none. -1: the pump was not told. */
static int pair_close(const char *line, int republish)
{
    if (!W.due) return 0;
    int told = W.pump > 0 && W.pump == P.pump && P.status >= 0;
    OPENSSL_cleanse(&W, sizeof W);
    W = (struct pairing){ 0 };
    int rc = told ? packet_line(P.status, -1, "pair-close") : 0;
    if (line) packet_line(control, -1, "pair %s", line);
    if (republish) lan_republish();
    return rc;
}

static void pair_stop(const char *line)
{
    if (pair_close(line, 1) < 0) pump_failed("cannot close the pairing window in the pump");
}

/* Just before the LAN offer is published: with an open window, the pump
 * holds the record for this nonce (computed again if the nonce changed) and
 * the offer carries pair=1 and the receiver's name. -1: the pump cannot be told. */
static int pair_offer(void)
{
    N.offer.pair = 0;
    memset(N.offer.name, 0, sizeof N.offer.name);
    if (!W.due) return 0;
    char name[EXTDISPLAY_HOST_NAME_MAX], line[96];
    const char *error = !extdisplay_host_name(name, sizeof name) ? "this receiver has no host name"
        : memcmp(W.nonce, N.offer.nonce, sizeof W.nonce) ? pair_record() : NULL;
    if (error) {
        snprintf(line, sizeof line, "failed %s", error);
        return pair_close(line, 0);
    }
    if (W.pump != P.pump) {
        char nonce[2 * sizeof W.nonce + 1], record[2 * sizeof W.record + 1];
        base_hex_encode(W.nonce, sizeof W.nonce, nonce);
        base_hex_encode(W.record, (size_t)W.record_len, record);
        int rc = packet_line(P.status, -1, "pair-open %s %s", nonce, record);
        OPENSSL_cleanse(record, sizeof record);
        if (rc < 0) return -1;
        W.pump = P.pump;
    }
    N.offer.pair = 1;
    memcpy(N.offer.name, name, strlen(name) + 1);
    return 0;
}

static void pair_open(void)
{
    if (W.due) { pair_code_line(); return; } /* the window already open */
    static const char *const lan_text[] = {
        [LAN_OFF] = "extended display over the network is off",
        [LAN_WAITING] = "no local network with IPv6 is available",
        [LAN_REFUSED] = "full-system Tor is on",
        [LAN_STARTING] = "the network listener is still starting",
    };
    /* A silent republish or rotation is still listening for the frontend. */
    if (N.state != LAN_LISTENING && !(N.state == LAN_STARTING && N.rotating)) {
        const char *text = N.state == LAN_FAILED ? N.failure : lan_text[N.state];
        packet_line(control, -1, "pair failed not listening on the local network: %s", text);
        return;
    }
    char name[EXTDISPLAY_HOST_NAME_MAX];
    const char *error = !extdisplay_host_name(name, sizeof name) ? "this receiver has no host name"
        : extdisplay_pair_code(W.code) < 0 ? "cannot generate a pairing code" : pair_record();
    if (error) {
        OPENSSL_cleanse(&W, sizeof W);
        W = (struct pairing){ 0 };
        packet_line(control, -1, "pair failed %s", error);
        return;
    }
    W.due = base_monotonic_ms() + 1000LL * BROKER_PAIR_SECONDS;
    pair_code_line();
    lan_republish(); /* pair_offer gives the pump the record before TXT says pair=1 */
}

struct saved_peer {
    char host[33], peer[33], name[EXTDISPLAY_BROKER_HOST_NAME];
    unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES];
};

/* The one save path for pairing and remember: locachy-pair stores a new
 * extdisplay peer under a fresh random peer id and PSK, the PSK only on its
 * stdin. Its JSON gives host_id and the name as stored. On failure why is
 * locachy-pair's own message. */
static int peer_save(const char *name, struct saved_peer *s, char *why, size_t size)
{
    unsigned char id[16];
    char psk[2 * EXTDISPLAY_BROKER_KEY_BYTES + 2], label[sizeof "--name=" + EXTDISPLAY_BROKER_HOST_NAME], out[16384];
    *s = (struct saved_peer){ 0 };
    if (RAND_priv_bytes(s->psk, sizeof s->psk) != 1 || RAND_bytes(id, sizeof id) != 1) {
        snprintf(why, size, "cannot generate a key for the host");
        return -1;
    }
    base_hex_encode(id, sizeof id, s->peer);
    base_hex_encode(s->psk, sizeof s->psk, psk);
    strcat(psk, "\n");
    snprintf(label, sizeof label, "--name=%s", name); /* "=": a name may start with '-' */
    char *argv[] = { BROKER_PAIR_TOOL, "--dir", BROKER_PEERS_DIR, "add", label, "--scope", "extdisplay",
                     "--no-client-cert", "--peer-id", s->peer, "--psk-stdin", "--yes", "--json", NULL };
    int rc = run_tool(argv, psk, strlen(psk), out, sizeof out, PAIR_SAVE_MS, why, size);
    OPENSSL_cleanse(psk, sizeof psk);
    struct json_object *obj = rc == 0 ? jobj_parse_strict(out, strlen(out), 8, 0) : NULL;
    OPENSSL_cleanse(out, sizeof out);
    const char *host = jobj_str_strict(obj, "host_id"), *peer = jobj_str_strict(obj, "peer_id");
    const char *stored = jobj_str_strict(obj, "name");
    size_t n = host ? strspn(host, "0123456789abcdef") : 0;
    int ok = obj && n >= 16 && n <= 32 && !host[n] && peer && !strcmp(peer, s->peer) && host_name_ok(stored);
    if (ok) {
        memcpy(s->host, host, n + 1);
        memcpy(s->name, stored, strlen(stored) + 1);
    }
    static const char *const secrets[] = { "extdisplay_psk_hex", "extdisplay_code", "extdisplay_uri", "token" };
    for (size_t i = 0; obj && i < sizeof secrets / sizeof *secrets; i++) {
        struct json_object *value = jobj_get(obj, secrets[i]);
        if (value && json_object_is_type(value, json_type_string))
            OPENSSL_cleanse((void *)json_object_get_string(value), (size_t)json_object_get_string_len(value));
    }
    if (obj) json_object_put(obj);
    if (rc == 0 && !ok) snprintf(why, size, "locachy-pair gave no readable result for the saved host");
    if (!ok) OPENSSL_cleanse(s->psk, sizeof s->psk);
    return ok ? 0 : -1;
}

/* After a save: the pump learns the appended peers, and the LAN offer gets a
 * new nonce and tag set (and no pair=1) on the same instance. */
static void peers_changed(void)
{
    int before = P.peers.peer_count;
    load_peers();
    if (P.peers.peer_count == before) {
        broker_log("the saved host is not loaded: at most %d paired hosts are used", EXTDISPLAY_BROKER_MAX_PEERS);
    } else if (P.status >= 0) {
        int fd = base_memfd_sealed("extdisplay-peers", (size_t)P.peers.peer_count * EXTDISPLAY_BROKER_KEY_BYTES,
                                   P.peers.peers);
        int rc = fd < 0 ? -1 : packet_line(P.status, fd, "peers");
        if (fd >= 0) close(fd);
        if (rc < 0) { pump_failed("cannot pass the paired hosts to the pump"); return; }
    }
    if (!N.offered) return;
    if (offer_generate(&N.offer, 1) < 0) {
        lan_finish(LAN_FAILED, "cannot renew the LAN discovery offer", 1);
        return;
    }
    lan_republish();
}

/* Save a guest that asked to be paired (pair accept) or remembered (remember
 * accept), then hand its credential to the pump with "WORD SLOT HOSTID PEERID
 * PSKHEX NAME". 0: saved and sent; -1: not saved, why; -2: saved, but the
 * pump cannot be told (why). */
static int save_and_send(const char *word, int slot, const char *guest, struct saved_peer *s, char *why, size_t size)
{
    char self[EXTDISPLAY_HOST_NAME_MAX], psk[2 * EXTDISPLAY_BROKER_KEY_BYTES + 1];
    if (!extdisplay_host_name(self, sizeof self)) {
        snprintf(why, size, "this receiver has no host name");
        return -1;
    }
    if (peer_save(guest, s, why, size) < 0) return -1;
    base_hex_encode(s->psk, sizeof s->psk, psk);
    int rc = packet_line(P.status, -1, "%s %d %s %s %s %s", word, slot, s->host, s->peer, psk, self);
    OPENSSL_cleanse(psk, sizeof psk);
    OPENSSL_cleanse(s->psk, sizeof s->psk);
    if (rc < 0) {
        snprintf(why, size, "cannot pass the saved host to the pump");
        return -2;
    }
    return 0;
}

static void pair_answer(int accept)
{
    if (!W.due) return; /* crossed the end of the window */
    int slot = W.waiting - 1;
    if (!accept) {
        if (slot >= 0 && packet_line(P.status, -1, "pair-decline %d", slot) < 0) {
            pump_failed("cannot pass the refusal to the pump");
            return;
        }
        pair_stop("closed declined");
        return;
    }
    if (slot < 0) return; /* crossed the sender leaving */
    struct saved_peer s = { 0 };
    char why[300], line[320];
    int rc = save_and_send("pair-done", slot, W.guest, &s, why, sizeof why);
    if (rc == 0 && pair_close(NULL, 0) == 0) {
        packet_line(control, -1, "pair saved %s %s", s.peer, s.name);
        peers_changed();
        return;
    }
    if (rc == -1) {
        snprintf(line, sizeof line, "failed %s", why);
        pair_stop(line);
        return;
    }
    if (!rc) snprintf(why, sizeof why, "cannot close the pairing window in the pump");
    packet_line(control, -1, "pair failed %s", why);
    (void)pair_close(NULL, 0);
    pump_failed(why);
}

/* remember SLOT | remember accept SLOT | remember decline SLOT */
static void remember_command(const char *text)
{
    int accept = !strncmp(text, "accept ", 7), decline = !strncmp(text, "decline ", 8);
    const char *arg = NULL;
    int id = lobby_id(text + (accept ? 7 : decline ? 8 : 0), &arg);
    if (id < 0 || arg) { packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "invalid remember command"); return; }
    struct lobby_slot *slot = &P.slots[id];
    if (slot->state != HELD || !slot->announced) return; /* it left or was chosen meanwhile */
    if (!accept && !decline) {
        if (slot->listener || slot->peer != EXTDISPLAY_BROKER_SESSION)
            packet_line(control, -1, "remember failed %d only a new host on the cable can be remembered", id);
        else if (slot->remember == NOT_ASKED) {
            if (packet_line(P.status, -1, "remember %d", id) < 0) pump_failed("cannot ask the host to be remembered");
            else slot->remember = ASKED;
        }
        return;
    }
    int named = slot->remember == NAMED;
    char guest[EXTDISPLAY_BROKER_HOST_NAME];
    memcpy(guest, slot->guest, sizeof guest);
    slot->remember = NOT_ASKED;
    memset(slot->guest, 0, sizeof slot->guest);
    if (decline || !named) return;
    struct saved_peer s = { 0 };
    char why[300];
    int rc = save_and_send("remembered", id, guest, &s, why, sizeof why);
    if (rc < 0) packet_line(control, -1, "remember failed %d %s", id, why);
    if (rc == -2) pump_failed(why);
    else if (!rc) {
        packet_line(control, -1, "remember saved %d %s %s", id, s.peer, s.name);
        peers_changed();
    }
}

/* Pairing and remember lines from the pump (extdisplay-broker.h). Lines that
 * cross the end of the window or the slot's release are ignored. */
static int pairing_reply(const char *word, int i, const char *arg)
{
    if (!strcmp(word, "remember-name")) {
        struct lobby_slot *slot = &P.slots[i];
        if (arg && *arg && !host_name_ok(arg)) return -1;
        if (slot->state != HELD || slot->remember != ASKED) return 0; /* crossed its release, choice or decline */
        if (!arg || !*arg) {
            slot->remember = NOT_ASKED;
            return packet_line(control, -1, "remember failed %d the host cannot store a pairing", i);
        }
        slot->remember = NAMED;
        memcpy(slot->guest, arg, strlen(arg) + 1);
        return packet_line(control, -1, "remember name %d %s", i, arg);
    }
    if (!strcmp(word, "pair-gone") && arg) {
        broker_log("pump pairing slot %d gone: %s", i, arg);
        if (W.due && W.waiting == i + 1) {
            W.waiting = 0;
            memset(W.guest, 0, sizeof W.guest);
            if (pair_code_line() < 0) return -1; /* the frontend shows the code again */
        }
        return packet_line(P.status, -1, "forget %d", i);
    }
    if (!strcmp(word, "pair-wrong") && !arg) {
        if (!W.due) return 0;
        if (++W.wrong < EXTDISPLAY_PAIR_ATTEMPTS) return packet_line(control, -1, "pair wrong %d", W.wrong);
        pair_stop("closed limit");
        return 0;
    }
    if (!strcmp(word, "pair-name") && host_name_ok(arg)) {
        if (!W.due) return 0;
        if (W.waiting) return -1; /* the pump lets one sender wait at a time */
        W.waiting = i + 1;
        memcpy(W.guest, arg, strlen(arg) + 1);
        return packet_line(control, -1, "pair name %s", arg);
    }
    return -1;
}

static int lease_control(void)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 2];
    ssize_t n = recv(control, line, sizeof line - 1, MSG_TRUNC);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    if (n <= 0) return -1;
    if ((size_t)n > EXTDISPLAY_BROKER_LINE_MAX) return (void)packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "line too long"), 0;
    line[n] = 0;
    if (n > 0 && line[n - 1] == '\n') line[--n] = 0;
    for (ssize_t i = 0; i < n; i++)
        if (line[i] < 0x20 || line[i] > 0x7e)
            return (void)packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "not a printable line"), 0;
    if (!strcmp(line, "snapshot")) {
        if (L.state != IDLE) packet_line(control, -1, EXTDISPLAY_BROKER_ERROR EXTDISPLAY_BROKER_RETRY "busy");
        else {
            subscribed = 1;
            stale_check();
            (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
            previous_count = candidates(previous);
            for (int i = 0; i < previous_count; i++) {
                struct candidate *c = &previous[i];
                packet_line(control, -1, "iface %.15s %.63s %s %d %.95s", c->name, BROKER_DRIVER,
                          c->carrier ? "up" : "down", c->ifindex, c->id.address);
            }
            packet_line(control, -1, "end");
        }
    } else if (!strcmp(line, "pair open")) {
        pair_open();
    } else if (!strcmp(line, "pair cancel")) {
        pair_stop("closed cancelled");
    } else if (!strcmp(line, "pair accept") || !strcmp(line, "pair decline")) {
        pair_answer(line[5] == 'a');
    } else if (!strncmp(line, "remember ", 9)) {
        remember_command(line + 9);
    } else if (!strncmp(line, "pair ", 5)) {
        char name[IFNAMSIZ], address[3 * HWADDR_MAX], index[16], extra, *end;
        if (L.state != IDLE) packet_line(control, -1, EXTDISPLAY_BROKER_ERROR EXTDISPLAY_BROKER_RETRY "busy");
        else if (!subscribed || sscanf(line + 5, "%15s %15s %95s %c", name, index, address, &extra) != 3)
            lease_release("invalid pair request");
        else {
            long value = strtol(index, &end, 10);
            const char *error = NULL;
            if (index[0] < '1' || index[0] > '9' || *end || value < 1 || value > INT_MAX)
                error = "invalid pair identity";
            else {
                int expected_index = (int)value;
                char driver[64], path[PATH_MAX];
                struct link_info info, links[8];
                int was_up_no_carrier = 0;
                if (L.moved && L.nl_sess >= 0) {
                    if (!strcmp(name, L.name) && L.ifindex == expected_index && !strcmp(L.id.address, address) &&
                        nl_links(L.nl_sess, L.sess_ifindex, &info, 1) > 0 && same_device(&info, L.id.address)) goto wait_carrier;
                    lease_release(NULL);
                }
                if (!valid_ifname(name) || sysfs_driver(name, driver, sizeof driver) < 0 || strcmp(driver, BROKER_DRIVER) != 0)
                    error = "not a Thunderbolt/USB4 network interface";
                else {
                    memcpy(L.name, name, strlen(name) + 1); /* valid_ifname: below IFNAMSIZ */
                    if ((L.ifindex = sysfs_ifindex(name)) < 0 || read_link_identity(nl_home, name, L.ifindex, &L.id, NULL) < 0)
                        error = "cannot identify the interface";
                    else if (L.ifindex != expected_index || strcmp(L.id.address, address))
                        error = "the selected interface changed; choose it again";
                    else {
                        stale_check();
                        if (record_path(L.id.address, path, sizeof path) == 0 && access(path, F_OK) == 0)
                            error = EXTDISPLAY_BROKER_RETRY "the previous lease of this device did not end cleanly; it is not back in locachy-net yet";
                        else if (shared_netns_mode) {
                            /* Shared-link mode (Thunderbolt decoupling): leave the thunderbolt-net
                             * interface in locachy-net so service_compute and other host-to-host
                             * links continue using it concurrently. The TLS pump still binds
                             * strictly to fe80::%ifindex + SO_BINDTOIFINDEX inside its sandbox. */
                            L.shared = 1;
                            L.sess_ns = home_ns;
                            L.nl_sess = nl_home;
                            L.sess_ifindex = L.ifindex;
                            L.nl_mon = nl_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
                            if (L.nl_mon < 0) error = "cannot monitor the link";
                            else was_up_no_carrier = nl_links(L.nl_sess, L.sess_ifindex, &links[0], 1) > 0 &&
                                                     (links[0].flags & IFF_UP) && !(links[0].flags & IFF_LOWER_UP);
                        } else {
                            /* Write the lease record atomically before moving the device out of locachy-net. */
                            char text[1024], record_lock[PATH_MAX + sizeof ".lock"];
                            int rn = snprintf(text, sizeof text, "extdisplay-broker-lease 1\nboot %s\nname %s\nifindex %d\naddress %s\ndevice %s\n",
                                              boot_id, L.name, L.ifindex, L.id.address, L.id.device);
                            if (rn <= 0 || (size_t)rn >= sizeof text || record_path(L.id.address, path, sizeof path) < 0)
                                error = "cannot record the lease";
                            else {
                                int rc = conf_write_atomic(path, text, (size_t)rn, 0600);
                                snprintf(record_lock, sizeof record_lock, "%s.lock", path);
                                if (unlink(record_lock) < 0 && errno != ENOENT) broker_log("cannot remove the lease record lock");
                                L.recorded = rc == 0 || access(path, F_OK) == 0;
                                if (rc < 0) error = "cannot record the lease";
                                else if (unshare(CLONE_NEWNET) < 0) error = "cannot create the session namespace";
                                else {
                                    L.sess_ns = open("/proc/thread-self/ns/net", O_RDONLY | O_CLOEXEC);
                                    L.nl_sess = nl_open(0);
                                    L.nl_mon = nl_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
                                    int ok = L.sess_ns >= 0 && L.nl_sess >= 0 && L.nl_mon >= 0;
                                    if (ok && base_write_file(AT_FDCWD, "/proc/sys/net/ipv4/ip_forward", "0") < 0) {
                                        broker_log("cannot set /proc/sys/net/ipv4/ip_forward");
                                        ok = 0;
                                    }
                                    if (ok) ok = set_lease_sysctls(NULL);
                                    if (setns(home_ns, CLONE_NEWNET) < 0) exit_stranded();
                                    if (!ok) error = "cannot create the session namespace";
                                    else if (nl_link_move(nl_home, L.ifindex, L.sess_ns, NULL) < 0) error = "cannot move the interface";
                                    else {
                                        L.moved = 1;
                                        int nl_n = nl_links(L.nl_sess, 0, links, 8);
                                        for (int i = 0; i < nl_n; i++) {
                                            if (links[i].type == ARPHRD_LOOPBACK) continue;
                                            if (L.sess_ifindex || !same_device(&links[i], L.id.address)) {
                                                error = "the interface changed while moving";
                                                break;
                                            }
                                            L.sess_ifindex = links[i].ifindex;
                                        }
                                        if (!error && !L.sess_ifindex) error = "the interface changed while moving";
                                    }
                                }
                            }
                        }
                        if (!error) {
                            if (setns(L.sess_ns, CLONE_NEWNET) < 0) error = "cannot set the interface's IPv6 settings";
                            else {
                                int ok = set_lease_sysctls(L.name);
                                if (setns(home_ns, CLONE_NEWNET) < 0) exit_stranded();
                                if (!ok) error = "cannot set the interface's IPv6 settings";
                                else if (nl_link_set(L.nl_sess, L.sess_ifindex, 1) < 0) error = "cannot bring the interface up";
                            }
                        }
                    }
                }
                if (!error) {
wait_carrier:
                    (void)nl_drain_events(L.nl_mon, L.sess_ifindex, NL_EV_LINK | NL_EV_ADDRESS);
                    L.link_bouncing = L.carrier_kicks = 0;
                    enter_phase(WAIT_CARRIER);
                    error = prepare_link(0);
                    if (!error && L.state == WAIT_CARRIER)
                        L.deadline = base_monotonic_ms() + (was_up_no_carrier ? BROKER_CARRIER_BOUNCE_MS : BROKER_CARRIER_KICK_MS);
                }
            }
            if (error) lease_release(error);
        }
    } else if (!strncmp(line, "choose ", 7) || !strncmp(line, "drop ", 5)) {
        int choose = *line == 'c';
        const char *arg = NULL;
        int id = lobby_id(line + (choose ? 7 : 5), &arg);
        if (id < 0 || (choose ? arg != NULL : !arg || strcmp(arg, "released")))
            packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "invalid lobby command");
        else if (choose) {
            if (choose_slot(id) < 0) {
                broker_log("cannot activate slot %d: %s", id, strerror(errno));
                pump_failed("cannot activate the chosen slot");
            }
        } else if (P.slots[id].state == ACTIVE) {
            if (packet_line(P.status, -1, "drop %d released", id) < 0 ||
                retire_slot(id, "released", 1) < 0 || update_held() < 0)
                pump_failed("cannot release the active slot");
            lobby_idle_update();
        }
    } else if (!strcmp(line, "lan start")) {
        N.wanted = 1;
        lan_reconcile(1, 0);
    } else if (!strcmp(line, "lan stop")) {
        lan_stop(1);
    } else if (!strcmp(line, "cancel")) {
        /* Exactly one "ended" per attempt: a cancel that crosses an end the
         * broker already sent (or an error answer to pair) gets nothing. */
        if (L.state != IDLE) end_attempt("cancelled");
    } else if (!strcmp(line, "release")) {
        return -2;
    } else {
        packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "unknown command");
    }
    return 0;
}

static int check_carrier_lost(int allow_transient)
{
    int lost = nl_drain_events(L.nl_mon, L.sess_ifindex, NL_EV_CARRIER_LOST);
    struct link_info info;
    if (!lost || (lost > 0 && !allow_transient)) return lost;
    unsigned up = IFF_UP | IFF_LOWER_UP;
    if (nl_links(L.nl_sess, L.sess_ifindex, &info, 1) <= 0 || (info.flags & up) != up) return 1;
    if (lost > 0) broker_log("transient carrier event on %s ignored (link is up)", L.name);
    return 0;
}

static void __attribute__((noreturn)) startup_fail(const char *text)
{
    broker_log("%s", text);
    packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "%s", text);
    exit(1);
}

static void pump_event(void)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 1];
    ssize_t n = recv(P.status, line, sizeof line - 1, MSG_TRUNC | MSG_DONTWAIT);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (n <= 0 || (size_t)n >= sizeof line || memchr(line, 0, (size_t)n)) {
        pump_failed(n == 0 ? "the pump closed its control socket" : "cannot read a pump status line");
        return;
    }
    line[n] = 0;
    if (!strncmp(line, "listening ", 10)) {
        const char *arg = NULL;
        int id = lobby_id(line + 10, &arg);
        if (id < 0 || id >= BROKER_LISTENERS || arg) { pump_failed("invalid listener acknowledgement"); return; }
        if (P.ignore_ack[id]) { P.ignore_ack[id]--; return; }
        unsigned bit = 1u << id;
        if ((P.acked & bit) || !(id ? (lan_mask() & bit) != 0 : L.state == STARTING)) {
            pump_failed("unexpected listener acknowledgement");
            return;
        }
        P.acked |= bit;
        P.removed &= ~bit;
        if (id) lan_open_advertiser();
        else {
            /* The cable advertisement never carries w=1. */
            struct extdisplay_endpoint link = { .ifindex = L.sess_ifindex, .address = L.linklocal, .wireless = 0 };
            strcpy(link.name, L.name);
            int started = extdisplay_discovery_start(&L.discovery, L.sess_ns, &link, 1, &L.offer);
            OPENSSL_cleanse(L.offer.code, sizeof L.offer.code);
            if (started < 0) lease_release("cannot start cable discovery");
            else enter_phase(DISCOVERY);
        }
    } else if (!strncmp(line, "error ", 6)) pump_failed(line + 6);
#ifdef EXTDISPLAY_BROKER_TEST_PROBES
    else if (!strncmp(line, "probe ", 6)) broker_log("pump %s", line);
#endif
    else if (pump_reply(line) < 0) pump_failed("invalid lobby status from the pump");
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--print-port") == 0) {
        /* The listener's port, for the firewall (network-client): one definition. */
        printf("%d\n", EXTDISPLAY_BROKER_PORT);
        return fflush(stdout) == 0 ? 0 : 1;
    }
    if (argc == 3 && strcmp(argv[1], "--control-fd") == 0) {
        char *end;
        long fd = strtol(argv[2], &end, 10);
        if (!*end && end != argv[2] && fd >= 0 && fd <= INT_MAX &&
            base_socket_is((int)fd, AF_UNIX, SOCK_SEQPACKET)) {
            if (fd <= 2) {
                int moved = fcntl((int)fd, F_DUPFD_CLOEXEC, 3);
                if (moved >= 0) { close((int)fd); control = moved; }
            } else {
                control = (int)fd;
            }
        }
    }
    if (control < 0) {
        fprintf(stderr, "usage: extdisplay-broker --control-fd N (a SOCK_SEQPACKET socket from extdisplay)\n"
                        "       extdisplay-broker --print-port\n");
        return 2;
    }
    /* Only the control socket and the standard descriptors stay. */
    for (int i = 0; i <= 2; i++) {
        if (fcntl(i, F_GETFD) < 0 && open("/dev/null", O_RDWR) != i) return 2;
    }
    /* extdisplay gives /dev/null as stderr: log to the kernel log, as
     * network-client does. */
    struct stat err;
    if (fstat(2, &err) == 0 && S_ISCHR(err.st_mode) && major(err.st_rdev) == 1 && minor(err.st_rdev) == 3)
        log_fd = -1;
    syscall(SYS_close_range, 3, (unsigned)control - 1, 0);
    syscall(SYS_close_range, (unsigned)control + 1, ~0U, 0);
    fcntl(control, F_SETFD, FD_CLOEXEC);
    if (log_fd < 0 && (log_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC)) < 0) log_fd = 2;
    signal(SIGPIPE, SIG_IGN);
    const int handled[] = { SIGTERM, SIGINT, SIGHUP };
    int signals = base_signalfd_open(handled, sizeof handled / sizeof *handled, 1, NULL);
    if (signals < 0) startup_fail("cannot handle signals");
    if (geteuid() != 0) startup_fail("extdisplay-broker must run as root");
    if (base_sandbox_nobody(&pump_uid, &pump_gid) < 0) startup_fail("no unprivileged user for the pump");
    if (base_read_line("/proc/sys/kernel/random/boot_id", boot_id, sizeof boot_id) < 0)
        startup_fail("cannot read the boot id");
    {
        char parent[sizeof BROKER_STATE_DIR];
        if ((base_path_parent(BROKER_STATE_DIR, parent, sizeof parent) == 0 && strcmp(parent, "/") != 0 &&
             mkdir(parent, 0755) < 0 && errno != EEXIST) ||
            (mkdir(BROKER_STATE_DIR, 0700) < 0 && errno != EEXIST) || !is_private_dir(BROKER_STATE_DIR) ||
            (lock_fd = open(BROKER_STATE_DIR "/lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0 ||
            flock(lock_fd, LOCK_EX | LOCK_NB) != 0)
            startup_fail("another broker is running, or its state directory is unusable");
    }
    atexit(tb_pm_release);
    tb_pm_scan(BROKER_TB_PCI_DIR, 1);
    tb_pm_scan(BROKER_TB_BUS_DIR, 0);
    if (tb_pm_count > 0) broker_log("holding %d Thunderbolt runtime PM device(s) active", tb_pm_count);
    {
        char shared[8] = "", compute[8] = "";
        int paired = 0, compute_tb = 0;
        struct conf_field fields[] = {
            { "extdisplay_tb_shared", shared, sizeof shared, 0 },
            { "extdisplay_paired_only", &paired, CONF_FIELD_BOOL, 0 },
            { "service_compute", compute, sizeof compute, 0 },
            { "compute_bind_tb", &compute_tb, CONF_FIELD_BOOL, 0 },
        };
        size_t n = sizeof fields / sizeof fields[0];
#if defined(EXTDISPLAY_BROKER_TEST_RC_CONF) || defined(EXTDISPLAY_BROKER_TEST_DRIVER)
        int rc_ok = conf_read_fields(BROKER_RC_CONF, fields, n) >= 0;
#else
        int rc_ok = rc_read_fields(fields, n) >= 0;
#endif
        if (rc_ok) {
            paired_only_mode = paired;
            if (!strcmp(shared, "1")) shared_netns_mode = 1;
            else if (!strcmp(shared, "0")) shared_netns_mode = 0;
            else if (fields[2].found && compute_tb) shared_netns_mode = 1;
        }
    }
    /* Enter the home network namespace with its own read-only /sys mount. */
    home_ns = open(BROKER_HOME_NETNS, O_RDONLY | O_CLOEXEC);
    if (home_ns < 0 || unshare(CLONE_NEWNS) < 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0 ||
        setns(home_ns, CLONE_NEWNET) < 0 ||
        mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY, NULL) < 0)
        startup_fail("cannot enter the network namespace of the network");
    /* Subscribe before the first snapshot, using a separate socket from
     * synchronous netlink requests so those cannot consume our events. */
    lan_flush(); /* The state flock is held; remove any predecessor's elements. */
    if ((home_monitor = nl_open(RTMGRP_LINK)) < 0 || (nl_home = nl_open(0)) < 0) startup_fail("no rtnetlink");
    struct extdisplay_broker_key probe = { .set = 0 };
    SSL_CTX *ctx = extdisplay_broker_tls_init() == 0 ? extdisplay_broker_tls_context(&probe, NULL) : NULL;
    if (!ctx) startup_fail("OpenSSL cannot provide the extended-display TLS profile");
    SSL_CTX_free(ctx);
    stale_check();

    previous_count = candidates(previous);
    int released = 0;
    for (;;) {
        enum { CTL, SIGNALS, PUMP, CABLE_NET, HOME_NET, CABLE_DNS, LAN_NET, CONFIG, LAN_DNS, POLL_COUNT };
        struct pollfd p[POLL_COUNT] = {
            [CTL] = { control, POLLIN, 0 }, [SIGNALS] = { signals, POLLIN, 0 }, [PUMP] = { P.status, POLLIN, 0 },
            [CABLE_NET] = { L.nl_mon, POLLIN, 0 }, [HOME_NET] = { home_monitor, POLLIN, 0 },
            [CABLE_DNS] = { L.discovery.status, POLLIN, 0 }, [LAN_NET] = { N.monitor, POLLIN, 0 },
            [CONFIG] = { N.watch, POLLIN, 0 }, [LAN_DNS] = { N.discovery.status, POLLIN, 0 },
        };
        const long long dues[] = { L.deadline, P.idle_due, N.ready_due, N.refresh_due, W.due };
        long long due = 0;
        for (size_t i = 0; i < sizeof dues / sizeof *dues; i++)
            if (dues[i] && (!due || dues[i] < due)) due = dues[i];
        const struct base_deadline deadline = { CLOCK_MONOTONIC, due };
        int ready = poll(p, POLL_COUNT, base_deadline_left_ms(due ? &deadline : NULL));
        if (ready < 0) {
            if (errno == EINTR) continue;
            broker_log("poll failed: %s", strerror(errno));
            break;
        }
        /* A signal, or the end of the control socket: tear down both sources. */
        int pending = p[SIGNALS].revents & POLLIN ? base_signalfd_drain(signals, NULL, NULL) : 0;
        if (pending < 0) broker_log("cannot read signals: %s", strerror(errno));
        if (pending != 0 || (p[SIGNALS].revents & (POLLHUP | POLLERR | POLLNVAL))) break;
        if (p[CTL].revents) {
            int rc = lease_control();
            if (rc < 0) { released = rc == -2; break; }
            continue; /* the lease or LAN monitors may have changed */
        }
        if (p[HOME_NET].revents & (POLLIN | POLLERR)) {
            (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
            if (L.state == IDLE) {
                /* The candidates changed since the baseline: one "changed" per baseline. */
                struct candidate now[EXTDISPLAY_BROKER_SCAN_MAX];
                stale_check();
                int count = candidates(now);
                if ((count != previous_count || memcmp(now, previous, sizeof previous) != 0) &&
                    subscribed && !candidates_notified) {
                    packet_line(control, -1, "changed");
                    candidates_notified = 1;
                }
            }
        }
        /* Policy removals take precedence over a crossed pump acknowledgement. */
        if (p[CONFIG].revents) {
            lan_watch_event();
            continue;
        }
        if (p[LAN_NET].revents && nl_drain_events(N.monitor, 0, NL_EV_LINK | NL_EV_ADDRESS) != 0) {
            lan_reconcile(0, 0);
            continue;
        }
        pid_t polled_pump = P.pump;
        const char *prep_error = NULL;
        if (L.nl_mon >= 0 && p[CABLE_NET].fd == L.nl_mon && (p[CABLE_NET].revents & (POLLIN | POLLERR))) {
            if (L.state == WAIT_CARRIER || L.state == WAIT_ADDRESS) {
                if (nl_drain_events(L.nl_mon, L.sess_ifindex, NL_EV_LINK | NL_EV_ADDRESS) != 0)
                    prep_error = prepare_link(0);
            } else if (L.state != IDLE) {
                if (check_carrier_lost(P.showing && !P.slots[P.showing - 1].listener)) end_attempt("carrier-lost");
            } else if (check_carrier_lost(0) && L.moved && L.nl_sess >= 0) {
                lease_release(NULL);
                if (subscribed && !candidates_notified) {
                    packet_line(control, -1, "changed");
                    candidates_notified = 1;
                }
            }
        }
        if (!prep_error && L.discovery.status >= 0 && p[CABLE_DNS].fd == L.discovery.status &&
            (p[CABLE_DNS].revents & (POLLIN | POLLHUP | POLLERR))) {
            int state = extdisplay_discovery_status(&L.discovery);
            if (state < 0) {
                if (L.state == DISCOVERY) prep_error = EXTDISPLAY_BROKER_RETRY "cable discovery could not publish";
                else end_attempt("error");
            } else if (state > 0 && L.state == DISCOVERY) {
                if (enter_phase(READY) < 0) end_attempt("error");
            }
        }
        if (!prep_error && L.deadline && base_monotonic_ms() >= L.deadline) prep_error = prepare_link(1);
        if (prep_error) lease_release(prep_error);
        if (N.discovery.status >= 0 && p[LAN_DNS].fd == N.discovery.status && p[LAN_DNS].revents)
            lan_discovery_event();
        long long now = base_monotonic_ms();
        if (N.ready_due && now >= N.ready_due) lan_finish(LAN_FAILED, "LAN listener or discovery did not become ready", 1);
        else if (N.refresh_due && now >= N.refresh_due) lan_reconcile(0, 1);
        if (P.pump > 0 && P.pump == polled_pump && p[PUMP].revents) pump_event();
        if (W.due && now >= W.due) pair_stop("closed timeout");
        if (P.idle_due && now >= P.idle_due) lobby_expired();
    }
    lan_stop(0);
    if (released) end_attempt("released");
    else lease_release(NULL);
    return 0;
}
