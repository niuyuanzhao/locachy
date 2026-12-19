/* extdisplay-broker: the privileged half of the extended display (tools/EXTDISPLAY.md).
 *
 * extdisplay starts it as "extdisplay-broker --control-fd N" with one end of a
 * SOCK_SEQPACKET pair and nothing else. On "pair NAME INDEX ADDRESS" it leases that
 * Thunderbolt/USB4 network interface: it records the lease in a root-only
 * file under /run, moves the interface out of locachy-net (where NetworkManager
 * has the network) into a fresh network namespace with only its IPv6
 * link-local address, and forks the pump (extdisplay-broker-pump.c), which listens
 * there, completes the TLS 1.2 PSK handshake unprivileged and moves bytes to
 * a plaintext AF_UNIX stream. That stream's other end goes to extdisplay in the
 * "paired" message. On release, carrier loss, a lease that fails while it is
 * prepared, or control EOF the interface goes back to locachy-net if it is
 * still the leased device; NetworkManager then applies its configured policy.
 * When an attempt ends (cancel, timeout, a failed handshake, a closed
 * session) while the cable keeps carrier, the lease is kept for the next
 * attempt until one of those. The broker never drives NetworkManager.
 *
 * Nothing but the broker process holds the session namespace: no bind mount,
 * no name, and the pump dies with the broker. If the broker dies without a
 * clean end, the namespace collapses; the kernel then moves a hardware device
 * (thunderbolt-net has no link ops) to the initial namespace, and
 * link/90-locachy-network.rules runs network-client, which moves it back into
 * locachy-net. Virtual devices are destroyed with the namespace instead. The
 * record stays until the device is back in locachy-net. */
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
#include "exec.h"
#include "extdisplay-broker.h"
#include "extdisplay-discovery.h"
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

enum attempt_state { IDLE, WAIT_CARRIER, WAIT_ADDRESS, DISCOVERY, STARTING, ATTEMPT, SESSION };

static int control = -1, home_ns = -1, nl_home = -1, home_monitor = -1, lock_fd = -1, log_fd = 2;
static int subscribed, shared_netns_mode, paired_only_mode;
static char host_id[EXTDISPLAY_BROKER_HOST_ID_MAX];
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
    int paired_only; /* decided once per attempt in start_attempt */
    int link_bouncing, carrier_kicks;
    int sess_ns, nl_sess, nl_mon, sess_ifindex;
    struct in6_addr linklocal;
    pid_t pump;
    int status, front;
    struct extdisplay_discovery discovery;
    char code[EXTDISPLAY_BROKER_CODE_TEXT]; /* only until the listener reports ready */
    char hosts[EXTDISPLAY_BROKER_MAX_PEERS][EXTDISPLAY_BROKER_HOST_NAME]; /* the paired hosts' names */
    int host_count;
    long long deadline;
} L = { .sess_ns = -1, .nl_sess = -1, .nl_mon = -1, .status = -1, .front = -1,
        .pump = -1, .discovery = { .pid = -1, .status = -1 } };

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

static int __attribute__((format(printf, 2, 3))) send_line(int fd, const char *format, ...)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 1];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    return base_packet_send(control, line, strlen(line), &fd, fd >= 0, 0);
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

/* The device ifindex in the namespace of nl still has the leased address.
 * Netlink only: sysfs shows the namespace that mounted it, not this one. */
static void stop_attempt(void)
{
    extdisplay_discovery_stop(&L.discovery);
    OPENSSL_cleanse(L.code, sizeof L.code);
    if (L.pump > 0) {
        /* A running session first gets to send close_notify and close its
         * TCP connection (the pump watches the status socket); 500 ms. */
        if (L.state == SESSION && L.status >= 0 && shutdown(L.status, SHUT_WR) == 0) {
            const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 500 };
            int left;
            struct pollfd p = { L.status, POLLIN, 0 };
            char discard[256];
            while ((left = base_deadline_left_ms(&deadline)) > 0 && poll(&p, 1, left) > 0 &&
                   recv(L.status, discard, sizeof discard, MSG_DONTWAIT) > 0) { }
        }
        kill(L.pump, SIGKILL);
        (void)base_child_wait(L.pump, 0, 0, NULL);
    }
    L.pump = -1;
    if (L.status >= 0) close(L.status);
    if (L.front >= 0) close(L.front);
    L.status = L.front = -1;
    L.state = IDLE;
    L.link_bouncing = L.carrier_kicks = 0;
    L.deadline = 0;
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
    L = (struct lease){ .sess_ns = -1, .nl_sess = -1, .nl_mon = -1, .status = -1, .front = -1,
                        .pump = -1, .discovery = { .pid = -1, .status = -1 } };
    /* Returning our own device is not a new user connection. Drain those
     * events before storing the baseline so cancellation cannot auto-loop. */
    if (home_monitor >= 0) (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
    previous_count = candidates(previous);
    if (error) send_line(-1, EXTDISPLAY_BROKER_ERROR "%s", error);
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
    send_line(-1, "ended %s", reason);
}

/* Lowercase hex of exactly min..max characters, as the peer store writes
 * every identifier and key (link/locachy_peers.py: PEER_ID_RE, HOST_ID_RE,
 * HEX32_RE). */
static int lower_hex(const char *s, size_t min, size_t max)
{
    size_t n = strlen(s);
    if (n < min || n > max) return 0;
    return strspn(s, "0123456789abcdef") == n;
}

/* A string member without a hidden NUL; NULL when absent or not a string. */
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
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077) &&
        st.st_size > 0 && st.st_size < (off_t)sizeof buf) {
        ssize_t r = read(fd, buf, (size_t)st.st_size);
        if (r > 0) obj = jobj_parse_strict(buf, (size_t)r, 8, 0);
    }
    OPENSSL_cleanse(buf, sizeof buf);
    close(fd);
    return obj;
}

static const struct { const char *progress; long long ms; const char *expiry; } phases[] = {
    [WAIT_CARRIER] = { "carrier", 0, NULL },
    [WAIT_ADDRESS] = { "address", 10000, EXTDISPLAY_BROKER_RETRY "the cable has carrier but no usable IPv6 link-local address" },
    [STARTING]     = { "listener", 5000, EXTDISPLAY_BROKER_RETRY "the TLS listener did not become ready" },
    [DISCOVERY]    = { "discovery", 10000, EXTDISPLAY_BROKER_RETRY "cable discovery did not become ready" },
    [ATTEMPT]      = { NULL, EXTDISPLAY_BROKER_ATTEMPT_SECONDS * 1000LL + 2000, NULL }, /* pump grace */
    [SESSION]      = { NULL, 0, NULL },
};

static int enter_phase(enum attempt_state phase)
{
    if (phase == ATTEMPT && L.state == DISCOVERY) {
        char address[INET6_ADDRSTRLEN];
        for (int i = 0; i < L.host_count; i++)
            if (send_line(-1, "host peer %s", L.hosts[i]) < 0) return -1;
        if ((!L.paired_only && send_line(-1, "host code") < 0) ||
            !inet_ntop(AF_INET6, &L.linklocal, address, sizeof address) ||
            send_line(-1, "ready %s %s %d", L.name, address, EXTDISPLAY_BROKER_PORT) < 0) return -1;
    }
    L.state = phase;
    L.deadline = phases[phase].ms ? base_monotonic_ms() + phases[phase].ms : 0;
    if (phases[phase].progress) send_line(-1, "preparing %s %s", L.name, phases[phase].progress);
    return 0;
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
    struct pump_args a;
    memset(&a, 0, sizeof a);
    int plain[2] = { -1, -1 }, status[2] = { -1, -1 };
    const char *error = "cannot create the stream";
    /* Load host_id and persistent extdisplay peer PSKs and names from BROKER_PEERS_DIR. */
    host_id[0] = 0;
    L.host_count = 0;
    if (is_private_dir(BROKER_PEERS_DIR)) {
        char ppath[PATH_MAX];
        snprintf(ppath, sizeof ppath, "%s/host.json", BROKER_PEERS_DIR);
        struct json_object *host = read_private_json(ppath);
        if (host) {
            const char *hid = jobj_str_strict(host, "host_id");
            if (hid && lower_hex(hid, 16, EXTDISPLAY_BROKER_HOST_ID_MAX - 1)) memcpy(host_id, hid, strlen(hid) + 1);
            else broker_log("host.json has no valid host_id; discovery omits it");
            json_object_put(host);
        }
        snprintf(ppath, sizeof ppath, "%s/peers", BROKER_PEERS_DIR);
        DIR *dir = is_private_dir(ppath) ? opendir(ppath) : NULL;
        struct dirent *entry;
        while (dir && (entry = readdir(dir)) && a.key.peer_count < EXTDISPLAY_BROKER_MAX_PEERS) {
            size_t len = strlen(entry->d_name);
            char fpath[PATH_MAX];
            if (entry->d_name[0] == '.' || len < 6 || strcmp(entry->d_name + len - 5, ".json") != 0 ||
                (size_t)snprintf(fpath, sizeof fpath, "%s/%s", ppath, entry->d_name) >= sizeof fpath)
                continue;
            struct json_object *rec = read_private_json(fpath);
            if (!rec) continue;
            /* Validate per locachy_peers.py _validate_peer_record. */
            static const char *const scopes_known[] = { "extdisplay", "compute", "hid", "camera" };
            struct extdisplay_broker_peer_key *pk = &a.key.peers[a.key.peer_count];
            struct json_object *scopes = jobj_arr(rec, "scopes");
            const char *peer_id = jobj_str_strict(rec, "peer_id"), *ident = jobj_str_strict(rec, "extdisplay_identity");
            const char *psk_hex = jobj_str_strict(rec, "extdisplay_psk_hex"), *name = jobj_str_strict(rec, "name");
            char want[EXTDISPLAY_BROKER_PEER_ID_MAX];
            size_t name_len = name ? strlen(name) : 0;
            int ok_rec = jobj_int_range(rec, "version", 1, 1, NULL) == 0 && peer_id && lower_hex(peer_id, 16, 32) &&
                         ident && psk_hex && scopes && json_object_array_length(scopes) > 0 &&
                         name_len > 0 && name_len < EXTDISPLAY_BROKER_HOST_NAME;
            for (size_t i = 0; ok_rec && i < name_len; i++)
                if (name[i] < 0x20 || name[i] > 0x7e) ok_rec = 0; /* SAFE_NAME_RE, sent on a control line */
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
                lower_hex(psk_hex, 2 * sizeof pk->key, 2 * sizeof pk->key) &&
                OPENSSL_hexstr2buf_ex(pk->key, sizeof pk->key, NULL, psk_hex, '\0') == 1) {
                memcpy(pk->identity, want, strlen(want) + 1);
                memcpy(L.hosts[L.host_count++], name, name_len + 1);
                a.key.peer_count++;
            }
            struct json_object *psk = jobj_get(rec, "extdisplay_psk_hex");
            if (psk && json_object_is_type(psk, json_type_string))
                OPENSSL_cleanse((void *)json_object_get_string(psk), (size_t)json_object_get_string_len(psk));
            json_object_put(rec);
        }
        if (dir) closedir(dir);
    }
    if (RAND_priv_bytes(a.key.key, sizeof a.key.key) != 1) {
        OPENSSL_cleanse(&a, sizeof a);
        return "no random bytes";
    }
    /* When paired-only mode is active and at least one persistent extdisplay
     * peer is configured, disable the ephemeral cleartext-code identity. */
    a.key.set = (paired_only_mode && a.key.peer_count > 0) ? 0 : 1;
    L.paired_only = !a.key.set;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, plain) < 0 ||
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, status) < 0) goto out;
    a.netns = L.sess_ns;
    a.ifindex = L.sess_ifindex;
    a.linklocal = L.linklocal;
    a.plain = plain[1];
    a.status = status[1];
    a.uid = pump_uid;
    a.gid = pump_gid;
    a.parent = getpid();
    a.deadline_ms = base_monotonic_ms() + EXTDISPLAY_BROKER_ATTEMPT_SECONDS * 1000LL;
    L.pump = fork();
    if (L.pump == 0) {
        for (int i = 0; i < tb_pm_count; i++) close(tb_pm_fds[i]);
        pump_main(&a);
    }
    if (L.pump < 0) error = "cannot start the pump";
    else if (a.key.set && extdisplay_broker_code_encode(a.key.key, L.code, sizeof L.code) < 0)
        error = "cannot format the pairing";
    else {
        L.front = plain[0];
        L.status = status[0];
        plain[0] = status[0] = -1;
        enter_phase(STARTING);
        error = NULL;
    }
out:
    OPENSSL_cleanse(&a, sizeof a);
    for (int i = 0; i < 2; i++) {
        if (plain[i] >= 0) close(plain[i]);
        if (status[i] >= 0) close(status[i]);
    }
    return error;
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

static int lease_control(void)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 2];
    ssize_t n = recv(control, line, sizeof line - 1, MSG_TRUNC);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    if (n <= 0) return -1;
    if ((size_t)n > EXTDISPLAY_BROKER_LINE_MAX) return (void)send_line(-1, EXTDISPLAY_BROKER_ERROR "line too long"), 0;
    line[n] = 0;
    if (n > 0 && line[n - 1] == '\n') line[--n] = 0;
    for (ssize_t i = 0; i < n; i++)
        if (line[i] < 0x20 || line[i] > 0x7e)
            return (void)send_line(-1, EXTDISPLAY_BROKER_ERROR "not a printable line"), 0;
    if (!strcmp(line, "snapshot")) {
        if (L.state != IDLE) send_line(-1, EXTDISPLAY_BROKER_ERROR EXTDISPLAY_BROKER_RETRY "busy");
        else {
            subscribed = 1;
            stale_check();
            (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
            previous_count = candidates(previous);
            for (int i = 0; i < previous_count; i++) {
                struct candidate *c = &previous[i];
                send_line(-1, "iface %.15s %.63s %s %d %.95s", c->name, BROKER_DRIVER,
                          c->carrier ? "up" : "down", c->ifindex, c->id.address);
            }
            send_line(-1, "end");
        }
    } else if (!strncmp(line, "pair ", 5)) {
        char name[IFNAMSIZ], address[3 * HWADDR_MAX], index[16], extra, *end;
        if (L.state != IDLE) send_line(-1, EXTDISPLAY_BROKER_ERROR EXTDISPLAY_BROKER_RETRY "busy");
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
                                    if (setns(home_ns, CLONE_NEWNET) < 0) goto stranded;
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
                                if (setns(home_ns, CLONE_NEWNET) < 0) goto stranded;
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
    } else if (!strcmp(line, "cancel")) {
        /* Exactly one "ended" per attempt: a cancel that crosses an end the
         * broker already sent (or an error answer to pair) gets nothing. */
        if (L.state != IDLE) end_attempt("cancelled");
    } else if (!strcmp(line, "release")) {
        end_attempt("released");
        tb_pm_release();
        exit(0);
    } else {
        send_line(-1, EXTDISPLAY_BROKER_ERROR "unknown command");
    }
    return 0;
stranded:
    broker_log("cannot return to the home namespace");
    _exit(1); /* Dying returns the device. */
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
    send_line(-1, EXTDISPLAY_BROKER_ERROR "%s", text);
    exit(1);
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
    if ((home_monitor = nl_open(RTMGRP_LINK)) < 0 || (nl_home = nl_open(0)) < 0) startup_fail("no rtnetlink");
    struct extdisplay_broker_key probe = { .set = 0 };
    SSL_CTX *ctx = extdisplay_broker_tls_init() == 0 ? extdisplay_broker_tls_context(&probe) : NULL;
    if (!ctx) startup_fail("OpenSSL cannot provide the cable TLS profile");
    SSL_CTX_free(ctx);
    stale_check();

    previous_count = candidates(previous);
    for (;;) {
        struct pollfd p[6] = { { control, POLLIN, 0 }, { signals, POLLIN, 0 }, { L.status, POLLIN, 0 },
                               { L.nl_mon, POLLIN, 0 }, { home_monitor, POLLIN, 0 }, { L.discovery.status, POLLIN, 0 } };
        int timeout = -1;
        if (L.deadline) {
            const struct base_deadline deadline = { CLOCK_MONOTONIC, L.deadline };
            int left = base_deadline_left_ms(&deadline);
            timeout = left < 0 ? 0 : left > 60000 ? 60000 : left;
        }
        int ready = poll(p, 6, timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            startup_fail("poll failed");
        }
        /* A signal, or the end of the control socket: the device goes back. */
        int pending = p[1].revents & POLLIN ? base_signalfd_drain(signals, NULL, NULL) : 0;
        int quit = pending != 0 || (p[1].revents & (POLLHUP | POLLERR | POLLNVAL));
        if (pending < 0) broker_log("cannot read signals: %s", strerror(errno));
        if (!quit && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (lease_control() == 0) continue; /* the lease may have changed */
            quit = 1;
        }
        if (quit) {
            lease_release(NULL);
            tb_pm_release();
            return 0;
        }
        int changed = 0;
        if (p[4].revents & (POLLIN | POLLERR)) {
            (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
            if (L.state == IDLE) {
                /* The candidates changed since the baseline: one "changed" per baseline. */
                struct candidate now[EXTDISPLAY_BROKER_SCAN_MAX];
                stale_check();
                int count = candidates(now);
                changed = count != previous_count || memcmp(now, previous, sizeof previous) != 0;
            }
        }
        if (L.status >= 0 && p[2].fd == L.status && (p[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            char line[256];
            ssize_t n = recv(L.status, line, sizeof line - 1, 0);
            if (n <= 0) {
                if (n == 0 || (errno != EINTR && errno != EAGAIN)) end_attempt("error");
            } else {
                line[n] = 0;
                int pairing = L.state == ATTEMPT || L.state == DISCOVERY;
                if (!strcmp(line, "listening") && L.state == STARTING) {
                    int started = extdisplay_discovery_start_ex(&L.discovery, L.sess_ns, L.sess_ifindex, L.name, &L.linklocal,
                                                                L.code, host_id[0] ? host_id : NULL, L.paired_only);
                    OPENSSL_cleanse(L.code, sizeof L.code);
                    if (started < 0) lease_release("cannot start cable discovery");
                    else enter_phase(DISCOVERY);
                } else if (pairing && !strcmp(line, "paired")) {
                    extdisplay_discovery_stop(&L.discovery);
                    if ((L.state == DISCOVERY && enter_phase(ATTEMPT) < 0) || L.front < 0 || send_line(L.front, "paired") < 0)
                        end_attempt("error");
                    else { close(L.front); L.front = -1; enter_phase(SESSION); }
                } else if (pairing && (!strcmp(line, "handshake-failed") || !strcmp(line, "timeout")))
                    end_attempt(line);
                else if (!strncmp(line, "closed", 6)) { broker_log("session %s", line); end_attempt("error"); }
                else if (!strncmp(line, "error ", 6)) { broker_log("pump: %s", line + 6); end_attempt("error"); }
#ifdef EXTDISPLAY_BROKER_TEST_PROBES
                else if (!strncmp(line, "probe ", 6)) broker_log("pump %s", line);
#endif
            }
        }
        const char *prep_error = NULL;
        if (L.nl_mon >= 0 && p[3].fd == L.nl_mon && (p[3].revents & (POLLIN | POLLERR))) {
            if (L.state == WAIT_CARRIER || L.state == WAIT_ADDRESS) {
                if (nl_drain_events(L.nl_mon, L.sess_ifindex, NL_EV_LINK | NL_EV_ADDRESS) != 0)
                    prep_error = prepare_link(0);
            } else if (L.state != IDLE) {
                if (check_carrier_lost(L.state == SESSION)) end_attempt("carrier-lost");
            } else if (check_carrier_lost(0) && L.moved && L.nl_sess >= 0) {
                lease_release(NULL);
                changed = 1;
            }
        }
        if (changed && subscribed && !candidates_notified) {
            send_line(-1, "changed");
            candidates_notified = 1;
        }
        if (!prep_error && L.discovery.status >= 0 && p[5].fd == L.discovery.status &&
            (p[5].revents & (POLLIN | POLLHUP | POLLERR))) {
            int state = extdisplay_discovery_status(&L.discovery);
            if (state < 0) {
                if (L.state == DISCOVERY) prep_error = EXTDISPLAY_BROKER_RETRY "cable discovery could not publish";
                else end_attempt("error");
            } else if (state > 0 && L.state == DISCOVERY) {
                if (enter_phase(ATTEMPT) < 0) end_attempt("error");
            }
        }
        if (!prep_error && L.deadline && base_monotonic_ms() >= L.deadline) {
            if (L.state == ATTEMPT) end_attempt("timeout");
            else prep_error = prepare_link(1);
        }
        if (prep_error) lease_release(prep_error);
    }
}
