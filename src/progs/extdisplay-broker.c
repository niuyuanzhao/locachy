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
 * connection to extdisplay in the "paired" message. After "send on" a paired
 * host may also ask for the other direction, to view this computer's screen;
 * that connection goes to the frontend in the "viewer" message. After "send
 * now" there is only that direction, and the frontend chooses the viewer. On
 * release, carrier loss, a lease that fails while it is prepared, or control
 * EOF the interface goes back to locachy-net if it is still the leased device;
 * NetworkManager then applies its configured policy.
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
 * record stays until the device is back in locachy-net.
 *
 * One broker runs at a time (lock_wait): the next one starts when the last has
 * put everything back. */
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
#include "net-util.h"
#include "peers.h"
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

/* Compile-time configuration, with no runtime override. A test build
 * (EXTDISPLAY_BROKER_TEST_DRIVER) uses fixtures instead of host paths. */
#ifdef EXTDISPLAY_BROKER_TEST_DRIVER
#define BROKER_HOME_NETNS EXTDISPLAY_BROKER_TEST_HOME_NETNS
#define BROKER_STATE_DIR EXTDISPLAY_BROKER_TEST_STATE_DIR
#define BROKER_PEERS_DIR EXTDISPLAY_BROKER_TEST_PEERS_DIR
#define BROKER_RC_CONF EXTDISPLAY_BROKER_TEST_RC_CONF
#ifdef EXTDISPLAY_BROKER_TEST_PAIR_TOOL
#define BROKER_PAIR_TOOL EXTDISPLAY_BROKER_TEST_PAIR_TOOL
#define BROKER_TB_PCI_DIR EXTDISPLAY_BROKER_TEST_TB_PCI_DIR
#define BROKER_TB_BUS_DIR EXTDISPLAY_BROKER_TEST_TB_BUS_DIR
#else
#define BROKER_PAIR_TOOL "/nonexistent/locachy-test-pair"
#define BROKER_TB_PCI_DIR "/nonexistent/locachy-test-tb-pci"
#define BROKER_TB_BUS_DIR "/nonexistent/locachy-test-tb-bus"
#endif
#else
/* Where NetworkManager has the network (link/network-client). Required: the
 * broker refuses to start without it, never using the host's namespace. */
#define BROKER_HOME_NETNS "/run/netns/locachy-net"
#define BROKER_STATE_DIR "/run/locachy/extdisplay-broker"
#define BROKER_PEERS_DIR "/etc/locachy/peers"
#define BROKER_RC_CONF "/etc/locachy/rc.conf"
/* The one save path for pairing and remember (link/locachy-pair). */
#define BROKER_PAIR_TOOL "/usr/local/bin/locachy-pair"
#define BROKER_TB_PCI_DIR "/sys/bus/pci/drivers/thunderbolt"
#define BROKER_TB_BUS_DIR "/sys/bus/thunderbolt/devices"
#endif

/* While waiting for thunderbolt-net carrier (IFF_LOWER_UP), Linux's tbnet
 * stops sending TBIP_LOGIN after a remote logout, a DMA/HopID setup failure,
 * or 60 failed attempts until the interface is bounced DOWN -> UP
 * (tbnet_stop -> tbnet_open). Re-kick periodically with bounded backoff.
 * The broker's own test shortens these and a pairing window (extdisplay-pair.h)
 * together. */
#ifdef EXTDISPLAY_BROKER_TEST_CARRIER_KICK_MS
#define BROKER_CARRIER_KICK_MS EXTDISPLAY_BROKER_TEST_CARRIER_KICK_MS
#define BROKER_CARRIER_BOUNCE_MS EXTDISPLAY_BROKER_TEST_CARRIER_BOUNCE_MS
#define LAN_REFRESH_MS EXTDISPLAY_BROKER_TEST_REFRESH_MS
#define BROKER_PAIR_SECONDS EXTDISPLAY_BROKER_TEST_PAIR_SECONDS
#else
#define BROKER_CARRIER_KICK_MS 10000LL
#define BROKER_CARRIER_BOUNCE_MS 500LL
#define LAN_REFRESH_MS 20000LL
#define BROKER_PAIR_SECONDS EXTDISPLAY_PAIR_SECONDS
#endif
/* Each bounce makes the Mac see a fresh ThunderboltIP login, which can take the
 * shared port from another healthy peer; a peer that stays silent gets this
 * many bounces per lease and is then left alone. */
#define BROKER_CARRIER_MAX_KICKS 3

enum attempt_state { IDLE, WAIT_CARRIER, WAIT_ADDRESS, DISCOVERY, STARTING, READY };
/* Offer present from STARTING, list reported from RESTARTING, and pairing
 * openable from REPUBLISHING (including LISTENING). */
enum lan_state {
    LAN_OFF, LAN_WAITING, LAN_REFUSED, LAN_FAILED,
    LAN_STARTING,     /* first offer, not yet reported */
    LAN_RESTARTING,   /* already reported, publish the new interface list */
    LAN_REPUBLISHING, /* already reported, no new list */
    LAN_LISTENING,
};
/* Updates skip the held phase; view replacement waits for the prior stream to drain. */
enum lobby_phase { UNOCCUPIED, HELD, OPENING, ACTIVE, RETIRING };
/* A cable session guest's remember, which a connection answers once. */
enum remember_step { NOT_ASKED, ASKED, NAMED, ANSWERED };
struct lobby_slot {
    enum lobby_phase state;
    enum extdisplay_channel channel;
    int peer, listener, announced, requested;
    enum remember_step remember;
    char guest[EXTDISPLAY_BROKER_HOST_NAME]; /* the name it gave to remember */
};

/* Idle timeout: from listener start, or the last authenticated slot leaving. */
#ifdef EXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS
#define EXTDISPLAY_BROKER_ATTEMPT_SECONDS EXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS
#else
#define EXTDISPLAY_BROKER_ATTEMPT_SECONDS 300
#endif

#define LAN_READY_MS 10000LL
#define LAN_TIMEOUT_S 60
#define NFT_MS 5000
#define PAIR_SAVE_MS 20000 /* locachy-pair add; its first run also makes the host certificate */

static int control = -1, home_ns = -1, nl_home = -1, home_monitor = -1, lock_fd = -1, log_fd = 2;
static int subscribed, shared_netns_mode, paired_only_mode, remote_update_enabled;
static enum { SEND_OFF, SEND_ON, SEND_NOW } sending; /* the frontend's send off, on or now */
static unsigned char opening[EXTDISPLAY_DISCOVERY_INSTANCE_BYTES]; /* the instance of every offer with send now */
static int peers_watch = -1, peer_records = -1, peers_changed;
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
        char path[PATH_MAX], value[16];
        if (need_config) {
            if (e->d_name[0] == '.') continue;
            int cn = snprintf(path, sizeof path, "%s/%s/config", dir_path, e->d_name);
            if (cn <= 0 || (size_t)cn >= sizeof path || access(path, F_OK) != 0) continue;
        } else if (e->d_name[0] == '-' || strcmp(e->d_name + strspn(e->d_name, "0123456789"), "-0") != 0) continue;
        if (base_read_attr(dir_path, e->d_name, "power/control", value, sizeof value) < 0 ||
            strcmp(value, "auto") != 0) continue;
        int npath = snprintf(path, sizeof path, "%s/%s/power/control", dir_path, e->d_name);
        if (npath < 0 || (size_t)npath >= sizeof path) continue;
        int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        if (write(fd, "on\n", 3) != 3) {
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
    char address[3 * HWADDR_MAX];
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
enum lan_scope { LAN_NONE, LAN_WIRED, LAN_ALL };
static struct lan_source {
    enum lan_scope wanted; /* lan start wired: LAN_WIRED, whatever the option says */
    enum lan_scope scope;  /* what the settings made of it last */
    int monitor, watch;
    enum lan_state state;
    struct lan_listener ifaces[EXTDISPLAY_BROKER_LAN_MAX]; /* ID is array index + 1 */
    struct extdisplay_discovery discovery;
    struct extdisplay_discovery_offer offer;
    long long ready_due, refresh_due;
    char failure[360]; /* why the last LAN start failed */
} N = { .monitor = -1, .watch = -1, .discovery = { .pid = -1, .status = -1 } };

static struct lobby {
    pid_t pump;
    int status;
    struct lobby_channel {
        int active; /* slot + 1; includes a view that is opening */
        int front;  /* fd + 1, pending the pump's activation acknowledgement */
        int relayed; /* slot + 1 until the view's stream has closed in the pump */
    } channel[CH_COUNT];
    unsigned acked, removed, ignore_ack[BROKER_LISTENERS];
    int lan_hosts;
    struct lobby_slot slots[EXTDISPLAY_BROKER_SLOTS];
    struct extdisplay_broker_key peers;
    struct base_peer_record hosts[EXTDISPLAY_BROKER_MAX_PEERS];
    long long idle_due;
} P = { .pump = -1, .status = -1 };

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

static int send_holds(int only, enum extdisplay_channel kind);
static void pump_failed(const char *reason);
static int pair_close(const char *line, int republish);
static int pair_offer(void);
static int pairing_reply(const char *word, int slot, const char *arg);
static void lan_finish(enum lan_state state, const char *why, int force);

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
        char path[PATH_MAX], boot[64], name[IFNAMSIZ], address[3 * HWADDR_MAX];
        if (base_path_join(path, sizeof path, BROKER_STATE_DIR, entry->d_name) < 0) continue;
        const char *suffix = strchr(entry->d_name, '.');
        if (temp || (suffix && (!strcmp(suffix, ".new") || !strcmp(suffix, ".lock")))) { unlink(path); continue; }
        int ifindex, version;
        FILE *f = fopen(path, "re");
        int fields = f ? fscanf(f, "extdisplay-broker-lease %d\nboot %63s\nname %15s\nifindex %d\naddress %95s",
                                &version, boot, name, &ifindex, address) : 0;
        if (f) fclose(f);
        if (fields != 5 || version != 1 || !base_net_ifname_valid(name)) broker_log("removing an unreadable lease record");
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
    for (size_t k = 0; k < sizeof P.channel / sizeof *P.channel; k++) base_close(P.channel[k].front - 1);
    OPENSSL_cleanse(&P.peers, sizeof P.peers);
    P = (struct lobby){ .pump = -1, .status = -1 };
}

static void lobby_idle_update(void)
{
    if (P.pump <= 0) return;
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if (P.slots[i].state >= HELD && P.slots[i].state < RETIRING) { P.idle_due = 0; return; }
    if (!P.idle_due) P.idle_due = base_monotonic_ms() + 1000LL * EXTDISPLAY_BROKER_ATTEMPT_SECONDS;
}

/* Retire before publishing source state; a crossed active acknowledgement
 * or terminal reply must not publish a second outcome for the slot. */
static int retire_slot(int i, const char *reason, int report)
{
    struct lobby_slot *slot = &P.slots[i];
    enum lobby_phase state = slot->state;
    if (state < HELD || state >= RETIRING) return 0;
    slot->state = RETIRING;
    enum extdisplay_channel kind = slot->channel;
    struct lobby_channel *c = &P.channel[kind];
    if (c->active == i + 1) c->active = 0;
    if (state == OPENING) { base_close(c->front - 1); c->front = 0; }
    if (state == ACTIVE && kind != CH_DISPLAY) {
        int rc = base_packet_printf(control, -1, 0, "%s-ended %d %s",
                                    kind == CH_VIEW ? "viewer" : "updater", i, reason);
        return rc < 0 || kind == CH_UPDATE || P.status < 0 ? rc : send_holds(-1, kind);
    }
    if (!report || !slot->announced) return 0;
    return state == ACTIVE ? base_packet_printf(control, -1, 0, "session-ended %d %s", i, reason)
                                 : base_packet_printf(control, -1, 0, "candidate-gone %d", i);
}

static int remove_listener(int id, int *fd, int report)
{
    if (!*fd) return 0;
    int rc = P.status >= 0 ? base_packet_printf(P.status, -1, 0, "unlisten %d", id) : 0;
    if (P.status >= 0 && !(P.acked & (1u << id))) P.ignore_ack[id]++;
    P.acked &= ~(1u << id);
    P.removed |= 1u << id;
    int old_showing = P.channel[CH_DISPLAY].active;
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if (P.slots[i].listener == id && retire_slot(i, "peer-closed", report) < 0) rc = -1;
    close(*fd - 1);
    *fd = 0;
    if (report && P.status >= 0 && old_showing != P.channel[CH_DISPLAY].active && send_holds(-1, CH_DISPLAY) < 0) rc = -1;
    lobby_idle_update();
    return rc;
}

static void stop_attempt(void)
{
    extdisplay_discovery_stop(&L.discovery);
    OPENSSL_cleanse(L.offer.code, sizeof L.offer.code);
    OPENSSL_cleanse(L.key, sizeof L.key);
    L.code_accepted = 0;
    int reported = N.state >= LAN_RESTARTING;
    int rc = remove_listener(0, &L.listener, reported);
    if (!reported) P.lan_hosts = 0;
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
    char address[3 * HWADDR_MAX];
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
        returned = 1;
    } else if (L.moved && L.nl_sess >= 0) {
        struct link_info info;
        int found = nl_links(L.nl_sess, L.sess_ifindex, &info, 1), e = found < 0 && errno == ENODEV ? -ENODEV : 1;
        /* Never move a device that is not the one leased. */
        if (found > 0 && same_device(&info, L.address)) {
            e = nl_link_move(L.nl_sess, L.sess_ifindex, home_ns, NULL);
            if (e == -EEXIST) {
                /* A device took the name meanwhile: the pattern gives a free one. */
                char pattern[IFNAMSIZ];
                size_t n = strlen(L.name);
                while (n > 0 && L.name[n - 1] >= '0' && L.name[n - 1] <= '9') n--;
                if (n > IFNAMSIZ - 3) n = IFNAMSIZ - 3;
                snprintf(pattern, sizeof pattern, "%.*s%%d", (int)n, L.name);
                e = nl_link_move(L.nl_sess, L.sess_ifindex, home_ns, pattern);
            }
        }
        returned = !e || e == -ENODEV; /* a device torn down while leased leaves nothing to return */
        if (e == -ENODEV) broker_log("%s vanished during the lease", L.name);
        else if (e > 0) broker_log("not returning %s: it is not the leased device any more", L.name);
        else if (e) broker_log("cannot return %s (%s); it stays in its session namespace", L.name, strerror(-e));
    }
    if (!L.shared) {
        if (L.nl_sess >= 0) close(L.nl_sess);
        if (L.sess_ns >= 0) close(L.sess_ns); /* last reference ends the namespace */
    }
    /* The record goes when the device is back in locachy-net, or never left.
     * Otherwise it stays, and the device cannot be leased again until it is. */
    char path[PATH_MAX];
    if (L.recorded && (returned || !L.moved) && record_path(L.address, path, sizeof path) == 0 && unlink(path) == 0) {
        int dfd = open(BROKER_STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) { fsync(dfd); close(dfd); }
    }
    L = (struct lease){ .sess_ns = -1, .nl_sess = -1, .nl_mon = -1, .discovery = { .pid = -1, .status = -1 } };
    /* Returning our own device is not a new user connection. Drain those
     * events before storing the baseline so cancellation cannot auto-loop. */
    if (home_monitor >= 0) (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
    previous_count = candidates(previous);
    if (error) base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "%s", error);
}

/* One attempt's end. A moved device whose cable still has carrier stays
 * leased in its session namespace while the broker runs (the frontend pairs
 * again over the same lease without handing the link to NetworkManager and
 * back); release, carrier loss and the broker's exit return it. */
static void end_attempt(const char *reason)
{
    struct link_info info;
    if (strcmp(reason, "released") && strcmp(reason, "carrier-lost") && L.moved && L.nl_sess >= 0 &&
        nl_links(L.nl_sess, L.sess_ifindex, &info, 1) > 0 && (info.flags & IFF_LOWER_UP) && same_device(&info, L.address))
        stop_attempt();
    else lease_release(NULL);
    base_packet_printf(control, -1, 0, "ended %s", reason);
}

static int watch_peer_records(void)
{
    int had_watch = peers_watch >= 0;
    int rc = base_peer_watch_update(base_peer_records_open(BROKER_PEERS_DIR), &peer_records, &peers_watch);
    if (rc > 0 || (rc < 0 && had_watch)) peers_changed = 1;
    if (rc < 0 && errno != ENOENT) broker_log("cannot watch the paired hosts: %s", strerror(errno));
    return rc;
}

/* Already loaded peers keep their index; new ones are appended (the pump's
 * table only grows while it runs). Read from the directory we actually watch. */
static void load_peers(void)
{
    if (watch_peer_records() < 0) return;
    int fd = openat(peer_records, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return; }
    for (struct dirent *entry; P.peers.peer_count < EXTDISPLAY_BROKER_MAX_PEERS && (entry = readdir(dir));) {
        int at = P.peers.peer_count;
        char id[BASE_PEER_ID_SIZE];
        if (base_peer_file_id(entry->d_name, id) < 0 || base_text_index(P.hosts, sizeof *P.hosts, at, id) >= 0) continue;
        if (base_peer_record_read(fd, entry->d_name, id, BASE_PEER_PSK, &P.hosts[at],
                                  P.peers.peers[at], sizeof P.peers.peers[at]) < 0) continue;
        P.peers.peer_count++;
    }
    closedir(dir);
}

/* Whether a loaded host is still paired with the same key and extdisplay scope.
 * Checked on every auth/view and whenever the peers directory changes. */
static int still_paired(int peer)
{
    if (peer < 0 || peer >= P.peers.peer_count) return 0;
    int watched = watch_peer_records();
    /* Subscribe before the authority check. If the path moved during watch
     * installation, leave a recheck queued without trusting its old fd. */
    struct base_peer_record fresh;
    int valid = watched >= 0 && (!watched || watch_peer_records() == 0) &&
        base_peer_verify_record(peer_records, P.hosts[peer].id, BASE_PEER_PSK,
                               P.peers.peers[peer], sizeof P.peers.peers[peer], &fresh) == 0;
    P.hosts[peer].scopes = valid ? fresh.scopes : 0;
    return valid;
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
 * keep (the peers changed) the instance stays and the nonce and tags are new.
 * With send now all have one instance, by which a viewer knows this opening of
 * the mode from the next. */
static int offer_generate(struct extdisplay_discovery_offer *offer, int keep)
{
    unsigned char instance[sizeof offer->instance];
    memcpy(instance, sending == SEND_NOW ? opening : offer->instance, sizeof instance);
    keep |= sending == SEND_NOW;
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

#define EXTDISPLAY_DISCOVERY_DOES_UPDATE "u"
/* TXT o as it should be now. Always include d when displaying alongside u so
 * senders never mistake o=u for a non-displaying receiver. */
static const char *offer_does(void)
{
    static const char *const modes[][2] = {
        [SEND_OFF] = { "", "d" EXTDISPLAY_DISCOVERY_DOES_UPDATE },
        [SEND_ON] = { EXTDISPLAY_DISCOVERY_DOES_BOTH, EXTDISPLAY_DISCOVERY_DOES_BOTH EXTDISPLAY_DISCOVERY_DOES_UPDATE },
        [SEND_NOW] = { EXTDISPLAY_DISCOVERY_DOES_NOW, EXTDISPLAY_DISCOVERY_DOES_NOW EXTDISPLAY_DISCOVERY_DOES_UPDATE },
    };
    return modes[sending][!!remote_update_enabled];
}

/* Publish the cable offer, or publish it again with the same instance, nonce and
 * code. The code is in it only while it is passed on. */
static int cable_advertise(void)
{
    /* The cable advertisement never carries w=1. */
    struct extdisplay_endpoint link = { .ifindex = L.sess_ifindex, .address = L.linklocal, .wireless = 0 };
    strcpy(link.name, L.name);
    extdisplay_discovery_stop(&L.discovery);
    strcpy(L.offer.does, offer_does());
    int rc = L.code_accepted ? extdisplay_broker_code_encode(L.key, L.offer.code, sizeof L.offer.code) : 0;
    if (rc == 0) rc = extdisplay_discovery_start(&L.discovery, L.sess_ns, &link, 1, &L.offer);
    OPENSSL_cleanse(L.offer.code, sizeof L.offer.code);
    return rc;
}

static int install_listener(int id, int fd, int ifindex)
{
    char key[2 * EXTDISPLAY_BROKER_KEY_BYTES + 2] = "";
    if (!id && L.code_accepted) {
        key[0] = ' ';
        base_hex_encode(L.key, sizeof L.key, key + 1);
    }
    int rc = base_packet_printf(P.status, fd - 1, 0, "listen %d %s %d%s", id, id ? "lan" : "cable", ifindex, key);
    OPENSSL_cleanse(key, sizeof key);
    return rc;
}

__attribute__((noreturn)) static void exit_stranded(void)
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

/* A new stream to the slot's peer: one end to the pump, the other in *front
 * until the pump says active. */
static int stream_open(int slot, int *front)
{
    int plain[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, plain) < 0) return -1;
    *front = plain[0] + 1;
    int rc = base_packet_printf(P.status, plain[1], 0, "activate %d", slot);
    close(plain[1]);
    return rc;
}

/* The slots whose source the frontend knows to be up: hosts that are held are
 * announced as candidates, and the view opens. With send now, of those that
 * offer a picture only the cable's guest is one, to be remembered. A negative
 * slot selects all in slot order. */
static int announce_slots(int only)
{
    for (int id = 0; id < EXTDISPLAY_BROKER_SLOTS; id++) {
        struct lobby_slot *slot = &P.slots[id];
        if ((only >= 0 && id != only) || (slot->listener ?
            (N.state != LAN_LISTENING && !(slot->channel == CH_UPDATE && N.state == LAN_REPUBLISHING)) :
            L.state != READY)) continue;
        enum extdisplay_channel kind = slot->channel;
        struct lobby_channel *c = &P.channel[kind];
        if (slot->state == OPENING && (kind == CH_UPDATE ? !c->front : kind == CH_VIEW && !c->relayed)) {
            if (kind == CH_VIEW) c->relayed = id + 1;
            if (stream_open(id, &c->front) < 0) return -1;
        }
        int peer = slot->peer;
        if (slot->state != HELD || slot->announced ||
            (kind == CH_DISPLAY && sending == SEND_NOW && peer != EXTDISPLAY_BROKER_SESSION)) continue;
        int rc = peer == EXTDISPLAY_BROKER_SESSION ? base_packet_printf(control, -1, 0, "candidate %d cable session", id)
            : base_packet_printf(control, -1, 0, "candidate %d %s %s %s", id, rank_links[listener_rank(slot->listener)],
                          P.hosts[peer].id, P.hosts[peer].name);
        if (rc < 0) return -1;
        slot->announced = 1;
        if (slot->requested && base_packet_printf(control, -1, 0, "candidate-request %d", id) < 0) return -1;
    }
    return 0;
}

static int announce_hosts(void)
{
    for (int i = 0; i < P.peers.peer_count; i++)
        if (base_packet_printf(control, -1, 0, "host peer %s", P.hosts[i].name) < 0) return -1;
    return 0;
}

/* Tell each held host which one has its channel now, if any. */
static int send_holds(int only, enum extdisplay_channel kind)
{
    int active = P.channel[kind].active;
    const char *name = active && P.slots[active - 1].state == ACTIVE ? slot_name(active - 1) : "";
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if ((only < 0 || i == only) && P.slots[i].channel == kind && P.slots[i].state == HELD &&
            base_packet_printf(P.status, -1, 0, "hold %d %s", i, name) < 0) return -1;
    return 0;
}

static int enter_phase(enum attempt_state phase)
{
    if (phase == READY && L.state == DISCOVERY) {
        char address[INET6_ADDRSTRLEN];
        if (announce_hosts() < 0 || (L.code_accepted && base_packet_printf(control, -1, 0, "host code") < 0) ||
            !inet_ntop(AF_INET6, &L.linklocal, address, sizeof address) ||
            base_packet_printf(control, -1, 0, "ready %s %s %d", L.name, address, EXTDISPLAY_BROKER_PORT) < 0) return -1;
    }
    L.state = phase;
    L.deadline = phases[phase].ms ? base_monotonic_ms() + phases[phase].ms : 0;
    if (phases[phase].progress) base_packet_printf(control, -1, 0, "preparing %s %s", L.name, phases[phase].progress);
    return phase == READY ? announce_slots(-1) : 0;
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
        if (nl_links(L.nl_sess, L.sess_ifindex, &info, 1) <= 0 || !same_device(&info, L.address))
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
    L.code_accepted = !paired_only_mode;
    if (offer_generate(&L.offer, 0) < 0 || (L.code_accepted && RAND_priv_bytes(L.key, sizeof L.key) != 1))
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

/* The cable interface of that name in locachy-net, its carrier and address from
 * one snapshot: 0, 1 when it is not one, -1 when it cannot be identified. */
static int cable_link(const char *name, struct candidate *c)
{
    const unsigned up = IFF_UP | IFF_LOWER_UP;
    struct link_info info;
    *c = (struct candidate){ .ifindex = broker_interface_index(name, 1) };
    if (!c->ifindex) return 1;
    if (c->ifindex < 1 || nl_links(nl_home, c->ifindex, &info, 1) != 1 || strcmp(info.name, name) ||
        format_hwaddr(&info, c->address, sizeof c->address) < 0) return -1;
    strcpy(c->name, name); /* base_net_ifname_valid: below IFNAMSIZ */
    c->carrier = (info.flags & up) == up;
    return 0;
}

/* Run only in the selected session namespace: before moving a link into a
 * fresh namespace (iface == NULL), or on the single link after selection.
 * A shared namespace must never receive the all/default settings. */
static int set_lease_sysctls(const char *iface)
{
    enum { ALL = 1, DEFAULT = 2, IFACE = 4 };
    static const struct { const char *family, *key; unsigned scope; } sysctls[] = {
        { "ipv4", "accept_redirects", ALL | DEFAULT },
        { "ipv6", "accept_ra", ALL | DEFAULT | IFACE },
        { "ipv6", "autoconf", ALL | DEFAULT | IFACE },
        { "ipv6", "forwarding", ALL | DEFAULT | IFACE },
        { "ipv6", "accept_redirects", ALL | DEFAULT | IFACE },
        { "ipv6", "router_solicitations", DEFAULT },
        { "ipv6", "use_tempaddr", DEFAULT },
    };
    const struct { const char *name; unsigned bit; } scopes[] = {
        { "all", ALL }, { "default", DEFAULT }, { iface, IFACE },
    };
    int ok = 1;
    for (size_t i = 0; i < sizeof sysctls / sizeof sysctls[0]; i++) {
        for (size_t j = iface ? 2 : 0; j < (iface ? 3u : 2u); j++) {
            if (!(sysctls[i].scope & scopes[j].bit)) continue;
            char path[PATH_MAX];
            snprintf(path, sizeof path, "/proc/sys/net/%s/conf/%s/%s", sysctls[i].family, scopes[j].name, sysctls[i].key);
            if (base_write_file(AT_FDCWD, path, "0") < 0) {
                if (!iface) { broker_log("cannot set %s", path); return 0; }
                ok = 0;
            }
        }
    }
    return ok;
}

static int candidates(struct candidate *out)
{
    int used = 0;
    DIR *dir = opendir("/sys/class/net");
    memset(out, 0, sizeof previous);
    if (out == previous) candidates_notified = 0;
    for (struct dirent *e; dir && used < EXTDISPLAY_BROKER_SCAN_MAX && (e = readdir(dir));) {
        struct candidate c;
        if (e->d_name[0] == '.' || cable_link(e->d_name, &c) != 0) continue;
        int i = used++;
        for (; i && strcmp(out[i - 1].name, c.name) > 0; i--) out[i] = out[i - 1];
        out[i] = c;
    }
    if (dir) closedir(dir);
    if (L.moved && L.nl_sess >= 0 && used < EXTDISPLAY_BROKER_SCAN_MAX) {
        struct link_info info;
        if (nl_links(L.nl_sess, L.sess_ifindex, &info, 1) > 0 && same_device(&info, L.address)) {
            struct candidate *c = &out[used++];
            strcpy(c->name, L.name);
            c->ifindex = L.ifindex;
            c->carrier = (info.flags & IFF_LOWER_UP) != 0;
            strcpy(c->address, L.address);
        }
    }
    return used;
}

/* Commands and terminal replies all carry a single slot digit. An optional
 * trailing field starts at exactly one space and may itself contain spaces. */
/* The pump either closes without a frame, lets a view finish its current
 * frame, or tells the display session which host replaced it. */
enum slot_drop { DROP_RELEASE, DROP_CLOSE, DROP_REPLACE };
static int drop_slot(int i, enum slot_drop how, const char *detail)
{
    enum lobby_phase state = P.slots[i].state;
    const char *wire = how == DROP_RELEASE ? "released" : how == DROP_CLOSE ? "closing" : "replaced";
    int rc = how == DROP_REPLACE ? base_packet_printf(P.status, -1, 0, "drop %d %s %s", i, wire, detail)
                                 : base_packet_printf(P.status, -1, 0, "drop %d %s", i, wire);
    if (rc < 0 || retire_slot(i, how == DROP_CLOSE ? detail : wire, 1) < 0) return -1;
    lobby_idle_update();
    return how == DROP_RELEASE && P.slots[i].channel == CH_DISPLAY && (state == OPENING || state == ACTIVE)
        ? send_holds(-1, CH_DISPLAY) : 0;
}

static int choose_slot(int slot, int automatic)
{
    struct lobby_slot *entry = &P.slots[slot];
    enum extdisplay_channel kind = entry->channel;
    struct lobby_channel *c = &P.channel[kind];
    if (entry->state != (kind == CH_UPDATE ? UNOCCUPIED : HELD) || (!automatic && !entry->announced) ||
        (kind == CH_DISPLAY && (c->front || sending == SEND_NOW))) return 0;
    entry->state = OPENING;
    if (c->active && drop_slot(c->active - 1, kind == CH_DISPLAY ? DROP_REPLACE : DROP_CLOSE,
                               kind == CH_DISPLAY ? slot_name(slot) : "replaced") < 0) return -1;
    if (kind == CH_DISPLAY) return stream_open(slot, &c->front);
    c->active = slot + 1;
    lobby_idle_update();
    return announce_slots(slot);
}

/* A held slot waits for the frontend's choice. The same paired
 * host asking for the same several times is one host, on its best link: a new
 * slot on a worse link than one it has is dropped; else its held slots go first,
 * also those on the same link, which the host has left for a better one of its
 * own. One that is open or opening stays: the frontend's choice moves the
 * session. */
static int hold_slot(int i)
{
    const struct lobby_slot *slot = &P.slots[i];
    enum extdisplay_channel kind = slot->channel;
    enum link_rank rank = listener_rank(slot->listener);
    for (int other = 0; slot->peer >= 0 && other < EXTDISPLAY_BROKER_SLOTS; other++) {
        const struct lobby_slot *old = &P.slots[other];
        if (i == other || old->peer != slot->peer || old->channel != kind || old->state < HELD || old->state > ACTIVE) continue;
        enum link_rank held = listener_rank(old->listener);
        if (rank > held) return drop_slot(i, DROP_RELEASE, NULL);
        if (old->state == slot->state && drop_slot(other, DROP_RELEASE, NULL) < 0) return -1;
    }
    lobby_idle_update();
    if (send_holds(i, kind) < 0) return -1;
    return announce_slots(i);
}

/* Views can wait to be chosen, while updates open immediately. Only an
 * update checks link rank before taking over from the same paired peer. */
static int stream_request(int i, int peer, int listener, enum extdisplay_channel kind)
{
    int view = kind == CH_VIEW, old = P.channel[kind].active - 1;
    /* A session code never gives the paired identity required by this path. */
    const char *refusal = (view ? sending == SEND_OFF : !remote_update_enabled) ? "refused off" :
        !still_paired(peer) ? (view ? "released" : "refused scope") :
        old >= 0 && (!view || sending == SEND_ON) &&
        (P.slots[old].peer != peer || (!view && listener_rank(listener) > listener_rank(P.slots[old].listener)))
        ? "refused busy" : NULL;
    P.slots[i] = (struct lobby_slot){ .state = refusal ? RETIRING : view ? HELD : UNOCCUPIED,
                                     .channel = kind, .peer = peer, .listener = listener };
    if (refusal) return base_packet_printf(P.status, -1, 0, "drop %d %s", i, refusal);
    return view && sending == SEND_NOW ? hold_slot(i) : choose_slot(i, 1);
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
    enum extdisplay_channel kind = slot->channel;
    int view = !strcmp(line, "view"), update = !strcmp(line, "update");
    if ((view || update || !strcmp(line, "auth")) && arg && state == UNOCCUPIED) {
        char *end;
        long peer = strtol(arg, &end, 10);
        const char *rest = NULL;
        if (end == arg || *end != ' ') return -1;
        int listener = lobby_id(end + 1, &rest);
        if (listener < 0 || listener >= BROKER_LISTENERS || rest) return -1;
        unsigned bit = 1u << listener;
        if (peer == EXTDISPLAY_BROKER_SESSION ? listener != 0 || view : peer < 0 || peer >= P.peers.peer_count) return -1;
        if (!(P.acked & bit)) return P.removed & bit ? 0 : -1; /* crossed unlisten */
        if (peer == EXTDISPLAY_BROKER_SESSION && !L.code_accepted) return -1;
        if (view || update) return stream_request(i, (int)peer, listener, view ? CH_VIEW : CH_UPDATE);
        if (peer != EXTDISPLAY_BROKER_SESSION && !still_paired((int)peer)) {
            *slot = (struct lobby_slot){ .state = RETIRING, .peer = (int)peer, .listener = listener };
            return base_packet_printf(P.status, -1, 0, "drop %d released", i);
        }
        *slot = (struct lobby_slot){ .state = HELD, .peer = (int)peer, .listener = listener };
        return hold_slot(i);
    }
    if (!strcmp(line, "request") && !arg) {
        if (state == HELD && kind == CH_DISPLAY) {
            if (slot->announced) return base_packet_printf(control, -1, 0, "candidate-request %d", i);
            slot->requested = 1;
        }
        return 0; /* can cross choose or unlisten */
    }
    if (!strcmp(line, "reloading") && !arg)
        return state == ACTIVE && kind == CH_UPDATE ? base_packet_printf(control, -1, 0, "updater-flushed %d", i) :
               state == RETIRING ? 0 : -1;
    if (!strcmp(line, "active") && !arg) {
        if (state == RETIRING) return 0;
        struct lobby_channel *c = &P.channel[kind];
        if (state != OPENING || !c->front) return -1;
        int rc = kind != CH_DISPLAY ?
            base_packet_printf(control, c->front - 1, 0, "%s %d %s %s %s",
                        kind == CH_VIEW ? "viewer" : "updater", i, rank_links[listener_rank(slot->listener)],
                        P.hosts[slot->peer].id, P.hosts[slot->peer].name) : base_packet_printf(control, c->front - 1, 0, "paired");
        if (rc < 0 && kind == CH_DISPLAY) return -1;
        close(c->front - 1);
        c->front = 0;
        slot->state = ACTIVE;
        c->active = i + 1;
        return rc < 0 || kind == CH_UPDATE ? rc : send_holds(-1, kind);
    }
    if (!arg || (strcmp(line, "gone") && strcmp(line, "closed"))) return -1;
    broker_log("pump slot %d %s: %s", i, line, arg);
    int old_showing = P.channel[CH_DISPLAY].active;
    if (retire_slot(i, !strcmp(arg, "peer-closed") ? "peer-closed" : "error", 1) < 0) return -1;
    *slot = (struct lobby_slot){ 0 };
    lobby_idle_update();
    if (base_packet_printf(P.status, -1, 0, "forget %d", i) < 0) return -1;
    if (P.channel[CH_VIEW].relayed == i + 1) {
        P.channel[CH_VIEW].relayed = 0;
        if (announce_slots(-1) < 0) return -1; /* the view that waited for it */
    }
    return (old_showing != P.channel[CH_DISPLAY].active || (state == OPENING && kind == CH_DISPLAY))
        ? send_holds(-1, CH_DISPLAY) : 0;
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
    for (char *c = err; *c; c++) if ((unsigned char)*c < 32 || (unsigned char)*c > 126) *c = ' ';
    size_t n = strlen(err);
    while (n && err[n - 1] == ' ') err[--n] = 0;
    const char *tool = base_path_name(argv[0]);
    if (err[0] && !timed_out) snprintf(why, size, "%s", err);
    else if (timed_out) snprintf(why, size, "%s did not finish within %d s", tool, timeout_ms / 1000);
    else if (rc < 0) snprintf(why, size, "cannot run %s: %s", tool, strerror(errno));
    else snprintf(why, size, "%s exited with status %d", tool, rc);
    return -1;
}

/* The LAN cannot listen: reported every time, whatever its state was. */
static void __attribute__((format(printf, 1, 2))) lan_failed(const char *format, ...)
{
    char why[360];
    va_list args;
    va_start(args, format);
    vsnprintf(why, sizeof why, format, args);
    va_end(args);
    lan_finish(LAN_FAILED, why, 1);
}

/* A failure ends the LAN source, said as "cannot TASK the firewall"; without a
 * task (a cleanup) it is only logged. */
static int lan_firewall(int open, const char *task)
{
    char error[280];
    static const char *const sets[] = { "extdisplay_lan_tcp", "extdisplay_lan_udp" };
    char *batch = NULL;
    size_t length = 0;
    FILE *rules = open_memstream(&batch, &length);
    int rc = -1;
    if (!rules) { snprintf(error, sizeof error, "%s", strerror(errno)); goto done; }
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
            if (!base_net_ifname_valid(link->name) || !inet_ntop(AF_INET6, &link->address, addr, sizeof addr)) { ok = 0; break; }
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
    if (!ok) snprintf(error, sizeof error, "cannot format the interface set");
    else rc = run_tool(argv, batch, length, NULL, 0, NFT_MS, error, sizeof error);
done:
    free(batch);
    if (rc < 0 && task) lan_failed("cannot %s the firewall: %s", task, error);
    else if (rc < 0) broker_log("cannot flush the LAN firewall: %s", error);
    return rc;
}

static int broker_read_fields(struct conf_field *fields, size_t count)
{
#ifdef EXTDISPLAY_BROKER_TEST_DRIVER
    return conf_read_fields(BROKER_RC_CONF, fields, count);
#else
    return rc_read_fields(fields, count);
#endif
}

/* The links the settings let the LAN listen on; with none it ends in the state
 * that says why not (force as in lan_finish). */
static enum lan_scope lan_allowed(int force)
{
    char tor[CONF_LINE_MAX] = "", why[280];
    int enabled = 0;
    struct conf_field fields[] = {
        { "extdisplay_lan", &enabled, CONF_FIELD_BOOL, 0 }, { "service_tor", tor, sizeof tor, 0 },
    };
    if (broker_read_fields(fields, sizeof fields / sizeof *fields) < 0) {
        lan_failed("cannot read the network settings: %s", strerror(errno));
        return LAN_NONE;
    }
    enum lan_scope scope = enabled ? LAN_ALL : N.wanted == LAN_WIRED ? LAN_WIRED : LAN_NONE;
    int runtime = !scope ? 0 : tor[0] ? 1 : 0;
    if (scope && !tor[0]) {
        char tables[4096];
        char *argv[] = { "/usr/bin/nft", "list", "tables", "inet", NULL };
        if (run_tool(argv, NULL, 0, tables, sizeof tables, NFT_MS, why, sizeof why) < 0) runtime = -1;
        else {
            for (const char *p = tables; *p;) {
                const char *end = strchr(p, '\n');
                if (!end) { snprintf(why, sizeof why, "incomplete nft table list"); runtime = -1; break; }
                static const char table[] = "table inet locachy-tor";
                if ((size_t)(end - p) == sizeof table - 1 && !memcmp(p, table, sizeof table - 1)) { runtime = 1; break; }
                p = end + 1;
            }
            if (!runtime && strlen(tables) >= sizeof tables - 1) {
                snprintf(why, sizeof why, "incomplete nft table list");
                runtime = -1;
            }
        }
    }
    if (!runtime && scope) return scope;
    if (runtime < 0) lan_failed("cannot check full-system Tor: %s", why);
    else lan_finish(scope ? LAN_REFUSED : LAN_OFF, NULL, force);
    return LAN_NONE;
}

/* force: 1 always reports, 0 reports a change, -1 is silent final cleanup. */
static void lan_finish(enum lan_state state, const char *why, int force)
{
    /* Preserve a cable lobby, but leave removals implicit if the last visible
     * source ends. A restart in progress can still own announced LAN slots.
     * Every teardown ends a pairing window (its listener and nonce go). */
    pair_close(force >= 0 ? "closed lan-off" : NULL, 0);
    extdisplay_discovery_stop(&N.discovery);
    if (lan_mask() || N.state >= LAN_STARTING || !N.wanted) (void)lan_firewall(0, NULL);
    int failed = 0;
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++)
        if (remove_listener(i + 1, &N.ifaces[i].fd, force >= 0 && L.state == READY) < 0) failed = 1;
    if (!L.listener) pump_stop();
    else if (L.state != READY) P.lan_hosts = 0;
    N.ready_due = N.refresh_due = 0;
    if (force >= 0 && (force || N.state != state || state == LAN_FAILED)) {
        const char *line = state == LAN_OFF ? "lan off" : state == LAN_WAITING ? "lan waiting" : "lan refused tor";
        if (state == LAN_FAILED) {
            broker_log("LAN: %s", why);
            base_packet_printf(control, -1, 0, "lan failed %s", why);
        } else base_packet_printf(control, -1, 0, "%s", line);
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
    if (lan_mask() || N.state >= LAN_STARTING) lan_finish(LAN_FAILED, reason, 1);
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
    if (N.state < LAN_STARTING || N.state >= LAN_LISTENING || N.discovery.status >= 0 ||
        !mask || (P.acked & mask) != mask) return;
    if (!lan_allowed(1) || lan_firewall(1, "open") < 0) return;
    struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX];
    int count = lan_endpoints(links);
    assert(!N.offer.code[0]);
    if (pair_offer() < 0) {
        pump_failed("cannot pass the pairing record to the pump");
        return;
    }
    strcpy(N.offer.does, offer_does());
    if (extdisplay_discovery_start(&N.discovery, home_ns, links, (size_t)count, &N.offer) < 0) {
        lan_failed("cannot start LAN discovery: %s", strerror(errno));
        return;
    }
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
}

static void lan_reconcile(int force, int refresh)
{
    if (!N.wanted) return;
    if (N.monitor < 0) N.monitor = base_net_route_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
    if (N.monitor < 0 || N.watch < 0) {
        lan_failed("cannot watch LAN interfaces or configuration: %s", strerror(errno));
        return;
    }
    if (!(N.scope = lan_allowed(force))) return;
    struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX];
    int count = nl_lan_links(nl_home, N.scope == LAN_ALL, links, broker_log);
    if (count < 0) {
        lan_failed("cannot read local interfaces and addresses: %s", strerror(errno));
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
        if (refresh && (N.discovery.status < 0 || lan_firewall(1, "open") == 0))
            N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
        return;
    }
    extdisplay_discovery_stop(&N.discovery);
    if (previous && lan_firewall(0, "update") < 0) return;
    int first_offer = N.state < LAN_STARTING;
    N.state = N.state >= LAN_RESTARTING ? LAN_RESTARTING : LAN_STARTING;
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
    for (int i = 0; i < EXTDISPLAY_BROKER_LAN_MAX; i++) {
        if (!(keep & (1u << (i + 1))) && remove_listener(i + 1, &N.ifaces[i].fd, L.state == READY || N.state == LAN_RESTARTING) < 0) {
            pump_failed("cannot update the pump's LAN listeners");
            return;
        }
    }
    const char *error = pump_start();
    if (error || (first_offer && offer_generate(&N.offer, 0) < 0)) {
        lan_finish(LAN_FAILED, error ? error : "cannot generate the LAN discovery offer", 1);
        return;
    }
    for (int j = 0, i = 0; j < count; j++) {
        if (matched & (1u << j)) continue;
        while (N.ifaces[i].fd) i++;
        int stranded, fd = listener_open(-1, home_ns, &links[j], &stranded);
        if (stranded) exit_stranded();
        if (fd < 0) {
            lan_failed("cannot listen on %s: %s", links[j].name, strerror(errno));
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

static void config_watch_open(void)
{
    char parent[sizeof BROKER_RC_CONF];
    if (base_path_parent(BROKER_RC_CONF, parent, sizeof parent) == 0)
        N.watch = base_inotify_open(&(struct base_watch_spec){ parent,
            IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF }, 1, NULL);
    if (N.watch < 0) broker_log("cannot watch the settings: %s", strerror(errno));
}

static void update_policy_read(void)
{
    int enabled = 0;
    struct conf_field field = { "extdisplay_remote_update", &enabled, CONF_FIELD_BOOL, 0 };
    /* No update while the authority cannot be watched. */
    remote_update_enabled = N.watch >= 0 && broker_read_fields(&field, 1) >= 0 && enabled;
}

enum config_watch { WATCH_UNCHANGED, WATCH_CHANGED, WATCH_LOST };

static void lan_config_event(const struct inotify_event *e, void *arg)
{
    enum config_watch *watch = arg;
    int changed = 0;
    if (base_inotify_watch_lost(e, base_path_name(BROKER_RC_CONF), &changed)) *watch = WATCH_LOST;
    else if (changed && *watch == WATCH_UNCHANGED) *watch = WATCH_CHANGED;
}

static void lan_stop(int report)
{
    N.wanted = LAN_NONE;
    base_close(N.monitor);
    N.monitor = -1;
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
    if (lan_firewall(0, "rotate") < 0) return;
    pump_stop();
    N.state = LAN_REPUBLISHING;
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    N.refresh_due = base_monotonic_ms() + LAN_REFRESH_MS;
    if (!lan_allowed(1)) return;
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
    if (!state || N.state < LAN_STARTING || N.state == LAN_LISTENING) return;
    N.ready_due = 0;
    if (N.state != LAN_REPUBLISHING) {
        struct extdisplay_endpoint links[EXTDISPLAY_BROKER_LAN_MAX];
        int count = lan_endpoints(links);
        char names[EXTDISPLAY_BROKER_LAN_MAX * IFNAMSIZ + 1] = "";
        for (int i = 0; i < count; i++) { strcat(names, " "); strcat(names, links[i].name); }
        if ((!P.lan_hosts && announce_hosts() < 0) || base_packet_printf(control, -1, 0, "lan listening%s", names) < 0) {
            pump_failed("cannot announce LAN readiness");
            return;
        }
        P.lan_hosts = 1;
    }
    N.state = LAN_LISTENING;
    if (announce_slots(-1) < 0) pump_failed("cannot announce the LAN candidates");
}

/* Republish on the current listeners/pump, optionally with fresh tags. */
enum source_kind { SOURCE_CABLE, SOURCE_LAN };
static void source_republish(enum source_kind source, int renew)
{
    int lan = source == SOURCE_LAN;
    if (lan ? N.state < LAN_STARTING : !L.listener) return;
    if (renew && offer_generate(lan ? &N.offer : &L.offer, 1) < 0) {
        if (lan) { lan_finish(LAN_FAILED, "cannot renew the LAN discovery offer", 1); return; }
    } else if (lan) {
        extdisplay_discovery_stop(&N.discovery);
        if (N.state == LAN_LISTENING) N.state = LAN_REPUBLISHING;
        N.ready_due = base_monotonic_ms() + LAN_READY_MS;
        lan_open_advertiser();
        return;
    } else if (L.discovery.status < 0 || cable_advertise() == 0) return;
    broker_log("cannot publish the cable offer again: %s", strerror(errno));
    end_attempt("error");
}

static void offers_refresh(int renew)
{
    if (renew || strcmp(L.offer.does, offer_does())) source_republish(SOURCE_CABLE, renew);
    if (renew || strcmp(N.offer.does, offer_does())) source_republish(SOURCE_LAN, renew);
}

/* send off|on|now: who may stay, then what the advertisements say. The open view
 * ends only with off. Without now no view waits: each is taken or refused as if
 * its host had just asked. With now a session that is shown ends, and the hosts
 * held for one stay so but are candidates no more. */
static void offer_change(int to)
{
    int now = to == SEND_NOW, failed = 0;
    if (now && sending != SEND_NOW) arc4random_buf(opening, sizeof opening);
    sending = to;
    if (!to && P.channel[CH_VIEW].active) failed = drop_slot(P.channel[CH_VIEW].active - 1, DROP_CLOSE, "off") < 0;
    for (int i = 0; !failed && i < EXTDISPLAY_BROKER_SLOTS; i++) {
        struct lobby_slot *slot = &P.slots[i];
        if (now && slot->channel == CH_DISPLAY && (slot->state == OPENING || slot->state == ACTIVE))
            failed = drop_slot(i, DROP_RELEASE, NULL) < 0;
        if (slot->state != HELD || slot->channel != (now ? CH_DISPLAY : CH_VIEW) ||
            (now && slot->peer == EXTDISPLAY_BROKER_SESSION)) continue;
        if (slot->announced) base_packet_printf(control, -1, 0, "candidate-gone %d", i);
        slot->announced = 0;
        if (!now) failed = stream_request(i, slot->peer, slot->listener, CH_VIEW) < 0;
    }
    if (failed || announce_slots(-1) < 0) pump_failed("cannot tell the pump who may stay");
    offers_refresh(now);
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
    return base_packet_printf(control, -1, 0, "pair code %s %lld", W.code, left > 0 ? (left + 999) / 1000 : 0);
}

/* End the window: the pump drops the record and its pairing slots, and with
 * republish the offer goes out again without pair=1. line is the frontend's
 * "closed REASON" or "failed TEXT", NULL for none. Without republish the caller
 * handles any pump failure. */
static int pair_close(const char *line, int republish)
{
    if (!W.due) return 0;
    int told = W.pump > 0 && W.pump == P.pump && P.status >= 0;
    OPENSSL_cleanse(&W, sizeof W); /* all zero: no window */
    int rc = told ? base_packet_printf(P.status, -1, 0, "pair-close") : 0;
    if (line) base_packet_printf(control, -1, 0, "pair %s", line);
    if (republish) {
        source_republish(SOURCE_LAN, 0);
        if (rc < 0) pump_failed("cannot close the pairing window in the pump");
    }
    return rc;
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
        int rc = base_packet_printf(P.status, -1, 0, "pair-open %s %s", nonce, record);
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
    };
    /* A silent republish or rotation is still listening for the frontend. */
    if (N.state < LAN_REPUBLISHING) {
        const char *text = N.state >= LAN_STARTING ? "the network listener is still starting"
            : N.state == LAN_FAILED ? N.failure
            : N.state == LAN_WAITING && N.scope == LAN_WIRED
            ? "no wired network with IPv6 is available, and wireless ones are not allowed" : lan_text[N.state];
        base_packet_printf(control, -1, 0, "pair failed not listening on the local network: %s", text);
        return;
    }
    char name[EXTDISPLAY_HOST_NAME_MAX];
    const char *error = !extdisplay_host_name(name, sizeof name) ? "this receiver has no host name"
        : extdisplay_pair_code(W.code) < 0 ? "cannot generate a pairing code" : pair_record();
    if (error) {
        OPENSSL_cleanse(&W, sizeof W);
        base_packet_printf(control, -1, 0, "pair failed %s", error);
        return;
    }
    W.due = base_monotonic_ms() + 1000LL * BROKER_PAIR_SECONDS;
    pair_code_line();
    source_republish(SOURCE_LAN, 0); /* pair_offer gives the pump the record before TXT says pair=1 */
}

/* The one save path for pairing and remember: locachy-pair stores a new
 * extdisplay peer under a fresh random peer id and PSK, the PSK only on its
 * stdin. Its JSON gives host_id and the name as stored. On failure why is
 * locachy-pair's own message. */
static int peer_save(const char *name, struct extdisplay_pair_credential *c, char *why, size_t size)
{
    unsigned char id[16], key[EXTDISPLAY_BROKER_KEY_BYTES];
    char psk[sizeof c->psk + 1], label[sizeof "--name=" + EXTDISPLAY_BROKER_HOST_NAME], out[16384];
    *c = (struct extdisplay_pair_credential){ 0 };
    if (RAND_priv_bytes(key, sizeof key) != 1 || RAND_bytes(id, sizeof id) != 1) {
        snprintf(why, size, "cannot generate a key for the host");
        return -1;
    }
    base_hex_encode(id, sizeof id, c->peer);
    base_hex_encode(key, sizeof key, c->psk);
    OPENSSL_cleanse(key, sizeof key);
    snprintf(psk, sizeof psk, "%s\n", c->psk);
    snprintf(label, sizeof label, "--name=%s", name); /* "=": a name may start with '-' */
    char *argv[] = { BROKER_PAIR_TOOL, "--dir", BROKER_PEERS_DIR, "add", label, "--scope", "extdisplay",
                     "--no-client-cert", "--peer-id", c->peer, "--psk-stdin", "--yes", "--json", NULL };
    int rc = run_tool(argv, psk, strlen(psk), out, sizeof out, PAIR_SAVE_MS, why, size);
    OPENSSL_cleanse(psk, sizeof psk);
    struct json_object *obj = rc == 0 ? jobj_parse_strict(out, strlen(out), 8, 0) : NULL;
    OPENSSL_cleanse(out, sizeof out);
    const char *host = jobj_str_strict(obj, "host_id"), *peer = jobj_str_strict(obj, "peer_id");
    const char *stored = jobj_str_strict(obj, "name");
    int ok = base_peer_id_valid(host) && peer && !strcmp(peer, c->peer) && extdisplay_pair_name_valid(stored, 1);
    if (ok) {
        strcpy(c->host, host);
        strcpy(c->name, stored);
    }
    static const char *const secrets[] = { "extdisplay_psk_hex", "extdisplay_code", "extdisplay_uri", "token" };
    jobj_cleanse_keys(obj, secrets, sizeof secrets / sizeof *secrets);
    json_object_put(obj);
    if (rc == 0 && !ok) snprintf(why, size, "locachy-pair gave no readable result for the saved host");
    if (!ok) OPENSSL_cleanse(c->psk, sizeof c->psk);
    return ok ? 0 : -1;
}

/* After a save the pump learns the appended peers, or -1. */
static int peers_pass(void)
{
    int before = P.peers.peer_count;
    load_peers();
    if (P.peers.peer_count == before) return 0;
    int fd = base_memfd_sealed("extdisplay-peers", (size_t)P.peers.peer_count * EXTDISPLAY_BROKER_KEY_BYTES, P.peers.peers);
    int rc = fd < 0 ? -1 : base_packet_printf(P.status, fd, 0, "peers");
    if (fd >= 0) close(fd);
    return rc;
}

/* Save and send one credential. The pump knows the host before the host has
 * its key: it may dial with it at once. Only a failure after a save takes down
 * the pump; a failed LAN save closes the pairing window and republishes. 1 when
 * the host was saved. */
static int save_and_send(int slot, const char *guest, int pairing)
{
    struct extdisplay_pair_credential c;
    char why[300], self[EXTDISPLAY_HOST_NAME_MAX];
    int saved = 0;
    if (!extdisplay_host_name(self, sizeof self))
        snprintf(why, sizeof why, "this receiver has no host name");
    else if (peer_save(guest, &c, why, sizeof why) == 0) {
        saved = 1;
        int rc = peers_pass();
        if (rc == 0) rc = base_packet_printf(P.status, -1, 0, "%s %d %s %s %s %s", pairing ? "pair-done" : "remembered",
                                      slot, c.host, c.peer, c.psk, self);
        OPENSSL_cleanse(c.psk, sizeof c.psk);
        if (rc < 0) snprintf(why, sizeof why, "cannot pass the saved host to the pump");
        else if (pairing && pair_close(NULL, 0) < 0)
            snprintf(why, sizeof why, "cannot close the pairing window in the pump");
        else {
            if (pairing) base_packet_printf(control, -1, 0, "pair saved %s %s", c.peer, c.name);
            else base_packet_printf(control, -1, 0, "remember saved %d %s %s", slot, c.peer, c.name);
            /* With views off, cable display hosts dial by code or remembered identity, not by tag. */
            if (sending != SEND_OFF) source_republish(SOURCE_CABLE, 1);
            source_republish(SOURCE_LAN, 1);
            return 1;
        }
    }
    if (pairing && !saved) {
        char line[320];
        snprintf(line, sizeof line, "failed %s", why);
        pair_close(line, 1);
    } else if (pairing) {
        base_packet_printf(control, -1, 0, "pair failed %s", why);
        pair_close(NULL, 0);
    } else base_packet_printf(control, -1, 0, "remember failed %d %s", slot, why);
    if (saved) pump_failed(why);
    return saved;
}

/* remember SLOT | remember accept SLOT | remember decline SLOT */
static void remember_command(const char *text)
{
    int accept = !strncmp(text, "accept ", 7), decline = !strncmp(text, "decline ", 8);
    const char *arg = NULL;
    int id = lobby_id(text + (accept ? 7 : decline ? 8 : 0), &arg);
    if (id < 0 || arg) { base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "invalid remember command"); return; }
    struct lobby_slot *slot = &P.slots[id];
    /* It left or was chosen meanwhile. */
    if (slot->state != HELD || slot->channel != CH_DISPLAY || !slot->announced) return;
    if (!accept && !decline) {
        if (slot->listener || slot->peer != EXTDISPLAY_BROKER_SESSION)
            base_packet_printf(control, -1, 0, "remember failed %d only a new host on the cable can be remembered", id);
        else if (slot->remember == ANSWERED)
            base_packet_printf(control, -1, 0, "remember failed %d it was asked already, and can be again once it reconnects", id);
        else if (slot->remember == NOT_ASKED) {
            if (base_packet_printf(P.status, -1, 0, "remember %d", id) < 0) pump_failed("cannot ask the host to be remembered");
            else slot->remember = ASKED;
        }
        return;
    }
    int named = slot->remember == NAMED;
    char guest[EXTDISPLAY_BROKER_HOST_NAME];
    memcpy(guest, slot->guest, sizeof guest);
    slot->remember = ANSWERED;
    memset(slot->guest, 0, sizeof slot->guest);
    int saved = !decline && named && save_and_send(id, guest, 0);
    /* With send now a guest is there for this alone: it dials again, to be asked again. */
    if (!saved && sending == SEND_NOW && drop_slot(id, DROP_RELEASE, NULL) < 0) pump_failed("cannot release the guest");
}

/* Pairing and remember lines from the pump (extdisplay-broker.h). Lines that
 * cross the end of the window or the slot's release are ignored. */
static int pairing_reply(const char *word, int i, const char *arg)
{
    if (!strcmp(word, "remember-name")) {
        struct lobby_slot *slot = &P.slots[i];
        if (arg && *arg && !extdisplay_pair_name_valid(arg, 1)) return -1;
        /* Crossed its release, choice or decline. */
        if (slot->state != HELD || slot->channel != CH_DISPLAY || slot->remember != ASKED) return 0;
        if (!arg || !*arg) {
            slot->remember = ANSWERED;
            return base_packet_printf(control, -1, 0, "remember failed %d the host cannot store a pairing", i);
        }
        slot->remember = NAMED;
        memcpy(slot->guest, arg, strlen(arg) + 1);
        return base_packet_printf(control, -1, 0, "remember name %d %s", i, arg);
    }
    if (!strcmp(word, "pair-gone") && arg) {
        broker_log("pump pairing slot %d gone: %s", i, arg);
        if (W.due && W.waiting == i + 1) {
            W.waiting = 0;
            memset(W.guest, 0, sizeof W.guest);
            if (pair_code_line() < 0) return -1; /* the frontend shows the code again */
        }
        return base_packet_printf(P.status, -1, 0, "forget %d", i);
    }
    if (!strcmp(word, "pair-wrong") && !arg) {
        if (!W.due) return 0;
        if (++W.wrong < EXTDISPLAY_PAIR_ATTEMPTS) return base_packet_printf(control, -1, 0, "pair wrong %d", W.wrong);
        pair_close("closed limit", 1);
        return 0;
    }
    if (!strcmp(word, "pair-name") && extdisplay_pair_name_valid(arg, 1)) {
        if (!W.due) return 0;
        if (W.waiting) return -1; /* the pump lets one sender wait at a time */
        W.waiting = i + 1;
        memcpy(W.guest, arg, strlen(arg) + 1);
        return base_packet_printf(control, -1, 0, "pair name %s", arg);
    }
    return -1;
}

/* pair NAME INDEX ADDRESS: lease that cable interface, or keep the lease it
 * already has, and wait for its carrier. NULL, or why the lease must end. */
static const char *pair_cable(const char *text)
{
    char name[IFNAMSIZ], address[3 * HWADDR_MAX], index[16], extra, path[PATH_MAX];
    if (!subscribed || sscanf(text, "%15s %15s %95s %c", name, index, address, &extra) != 3) return "invalid pair request";
    long long value = base_parse_uint(index, 1, INT_MAX, 1);
    if (value < 0) return "invalid pair identity";
    struct link_info info, links[8];
    int was_up_no_carrier = 0;
    if (L.moved && L.nl_sess >= 0 &&
        (strcmp(name, L.name) || L.ifindex != (int)value || strcmp(L.address, address) ||
         nl_links(L.nl_sess, L.sess_ifindex, &info, 1) <= 0 || !same_device(&info, L.address))) lease_release(NULL);
    if (!L.moved) {
        struct candidate found;
        int unknown = cable_link(name, &found);
        if (unknown) return unknown > 0 ? "not a Thunderbolt/USB4 network interface" : "cannot identify the interface";
        strcpy(L.name, found.name);
        strcpy(L.address, found.address);
        L.ifindex = found.ifindex;
        if (L.ifindex != (int)value || strcmp(L.address, address)) return "the selected interface changed; choose it again";
        stale_check();
        if (record_path(L.address, path, sizeof path) == 0 && access(path, F_OK) == 0)
            return EXTDISPLAY_BROKER_RETRY "the previous lease of this device did not end cleanly; it is not back in locachy-net yet";
        if (shared_netns_mode) {
            /* Shared-link mode (Thunderbolt decoupling): leave the thunderbolt-net
             * interface in locachy-net so service_compute and other host-to-host
             * links continue using it concurrently. The TLS pump still binds
             * strictly to fe80::%ifindex + SO_BINDTOIFINDEX inside its sandbox. */
            L.shared = 1;
            L.sess_ns = home_ns;
            L.nl_sess = nl_home;
            L.sess_ifindex = L.ifindex;
            L.nl_mon = base_net_route_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
            if (L.nl_mon < 0) return "cannot monitor the link";
            was_up_no_carrier = nl_links(L.nl_sess, L.sess_ifindex, &links[0], 1) > 0 &&
                                (links[0].flags & IFF_UP) && !(links[0].flags & IFF_LOWER_UP);
        } else {
            /* Write the lease record atomically before moving the device out of locachy-net. */
            char record[1024], record_lock[PATH_MAX + sizeof ".lock"];
            int n = snprintf(record, sizeof record, "extdisplay-broker-lease 1\nboot %s\nname %s\nifindex %d\naddress %s\n",
                             boot_id, L.name, L.ifindex, L.address);
            if (n <= 0 || (size_t)n >= sizeof record || record_path(L.address, path, sizeof path) < 0)
                return "cannot record the lease";
            int rc = conf_write_atomic(path, record, (size_t)n, 0600);
            snprintf(record_lock, sizeof record_lock, "%s.lock", path);
            if (unlink(record_lock) < 0 && errno != ENOENT) broker_log("cannot remove the lease record lock");
            L.recorded = rc == 0 || access(path, F_OK) == 0;
            if (rc < 0) return "cannot record the lease";
            if (unshare(CLONE_NEWNET) < 0) return "cannot create the session namespace";
            L.sess_ns = open("/proc/thread-self/ns/net", O_RDONLY | O_CLOEXEC);
            L.nl_sess = base_net_route_open(0);
            L.nl_mon = base_net_route_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
            int ok = L.sess_ns >= 0 && L.nl_sess >= 0 && L.nl_mon >= 0;
            if (ok && base_write_file(AT_FDCWD, "/proc/sys/net/ipv4/ip_forward", "0") < 0) {
                broker_log("cannot set /proc/sys/net/ipv4/ip_forward");
                ok = 0;
            }
            if (ok) ok = set_lease_sysctls(NULL);
            if (setns(home_ns, CLONE_NEWNET) < 0) exit_stranded();
            if (!ok) return "cannot create the session namespace";
            if (nl_link_move(nl_home, L.ifindex, L.sess_ns, NULL) < 0) return "cannot move the interface";
            L.moved = 1;
            int count = nl_links(L.nl_sess, 0, links, 8);
            for (int i = 0; i < count; i++) {
                if (links[i].type == ARPHRD_LOOPBACK) continue;
                if (L.sess_ifindex || !same_device(&links[i], L.address)) return "the interface changed while moving";
                L.sess_ifindex = links[i].ifindex;
            }
            if (!L.sess_ifindex) return "the interface changed while moving";
        }
        if (setns(L.sess_ns, CLONE_NEWNET) < 0) return "cannot set the interface's IPv6 settings";
        int ok = set_lease_sysctls(L.name);
        if (setns(home_ns, CLONE_NEWNET) < 0) exit_stranded();
        if (!ok) return "cannot set the interface's IPv6 settings";
        if (nl_link_set(L.nl_sess, L.sess_ifindex, 1) < 0) return "cannot bring the interface up";
    }
    (void)nl_drain_events(L.nl_mon, L.sess_ifindex, NL_EV_LINK | NL_EV_ADDRESS);
    L.link_bouncing = L.carrier_kicks = 0;
    enter_phase(WAIT_CARRIER);
    const char *error = prepare_link(0);
    if (!error && L.state == WAIT_CARRIER)
        L.deadline = base_monotonic_ms() + (was_up_no_carrier ? BROKER_CARRIER_BOUNCE_MS : BROKER_CARRIER_KICK_MS);
    return error;
}

static int lease_control(void)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 2];
    ssize_t n = recv(control, line, sizeof line - 1, MSG_TRUNC);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    if (n <= 0) return -1;
    if ((size_t)n > EXTDISPLAY_BROKER_LINE_MAX) return (void)base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "line too long"), 0;
    line[n] = 0;
    if (n > 0 && line[n - 1] == '\n') line[--n] = 0;
    for (ssize_t i = 0; i < n; i++)
        if (line[i] < 0x20 || line[i] > 0x7e)
            return (void)base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "not a printable line"), 0;
    if (!strcmp(line, "snapshot")) {
        if (L.state != IDLE) base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR EXTDISPLAY_BROKER_RETRY "busy");
        else {
            subscribed = 1;
            stale_check();
            (void)nl_drain_events(home_monitor, 0, NL_EV_LINK);
            previous_count = candidates(previous);
            for (int i = 0; i < previous_count; i++) {
                struct candidate *c = &previous[i];
                base_packet_printf(control, -1, 0, "iface %.15s %.63s %s %d %.95s", c->name, BROKER_DRIVER,
                          c->carrier ? "up" : "down", c->ifindex, c->address);
            }
            base_packet_printf(control, -1, 0, "end");
        }
    } else if (!strcmp(line, "pair open")) {
        pair_open();
    } else if (!strcmp(line, "pair cancel")) {
        pair_close("closed cancelled", 1);
    } else if (!strcmp(line, "pair accept") || !strcmp(line, "pair decline")) {
        if (W.due) {
            int slot = W.waiting - 1;
            if (line[5] != 'a') {
                if (slot >= 0 && base_packet_printf(P.status, -1, 0, "pair-decline %d", slot) < 0)
                    pump_failed("cannot pass the refusal to the pump");
                else pair_close("closed declined", 1);
            } else if (slot >= 0) save_and_send(slot, W.guest, 1);
        }
    } else if (!strncmp(line, "remember ", 9)) {
        remember_command(line + 9);
    } else if (!strncmp(line, "pair ", 5)) {
        const char *error = NULL;
        if (L.state != IDLE) base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR EXTDISPLAY_BROKER_RETRY "busy");
        else if ((error = pair_cable(line + 5))) lease_release(error);
    } else if (!strncmp(line, "choose ", 7) || !strncmp(line, "drop ", 5)) {
        int choose = *line == 'c';
        const char *arg = NULL;
        int id = lobby_id(line + (choose ? 7 : 5), &arg);
        if (id < 0 || (choose ? arg != NULL : !arg || strcmp(arg, "released")))
            base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "invalid lobby command");
        else if (choose) {
            if (choose_slot(id, 0) < 0) {
                broker_log("cannot activate slot %d: %s", id, strerror(errno));
                pump_failed("cannot activate the chosen slot");
            }
        } else if (P.slots[id].state == ACTIVE && P.slots[id].channel == CH_DISPLAY &&
                   drop_slot(id, DROP_RELEASE, NULL) < 0) pump_failed("cannot release the active slot");
    } else if (!strncmp(line, "viewer-drop ", 12)) {
        const char *arg = NULL;
        int id = lobby_id(line + 12, &arg);
        if (id < 0 || arg) base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "invalid lobby command");
        else if (P.slots[id].state == ACTIVE && P.slots[id].channel == CH_VIEW &&
                 drop_slot(id, DROP_CLOSE, "released") < 0) pump_failed("cannot end the view");
    } else if (!strncmp(line, "send ", 5)) {
        static const char *const modes[] = { [SEND_OFF] = "off", [SEND_ON] = "on", [SEND_NOW] = "now" };
        int mode = base_text_index(modes, 0, sizeof modes / sizeof *modes, line + 5);
        if (mode >= 0) offer_change(mode);
        else base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "unknown command");
    } else if (!strcmp(line, "lan start") || !strcmp(line, "lan start wired")) {
        N.wanted = line[strlen("lan start")] ? LAN_WIRED : LAN_ALL;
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
        base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "unknown command");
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

__attribute__((noreturn)) static void startup_fail(const char *text)
{
    broker_log("%s", text);
    base_packet_printf(control, -1, 0, EXTDISPLAY_BROKER_ERROR "%s", text);
    exit(1);
}

/* flock cannot be polled for: a child sleeps in it, and its lock is this
 * process's, for the open file is the same. */
static int lock_take(void *arg)
{
    (void)arg;
    return flock(lock_fd, LOCK_EX) < 0;
}

/* The cable's lease, the port and the advertisement have one owner. 1 once this
 * broker is it; 0 when the frontend left or a signal came before the last
 * broker ended. */
static int lock_wait(int signals)
{
    if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) return 1;
    if (errno != EWOULDBLOCK) startup_fail("cannot lock the broker's state directory");
    base_packet_printf(control, -1, 0, "waiting");
    const struct base_child_sandbox owner = { .flags = BASE_SANDBOX_PDEATHSIG };
    pid_t child = base_child_start_pid(&(struct base_child_spec){ .entry = lock_take, .sandbox = &owner });
    int ended = child > 0 ? (int)syscall(SYS_pidfd_open, child, 0) : -1, status = -1;
    if (ended < 0) startup_fail("cannot wait for the last broker's end");
    struct pollfd p[] = { { ended, POLLIN, 0 }, { signals, POLLIN, 0 }, { control, 0, 0 } };
    while (poll(p, sizeof p / sizeof *p, -1) < 0 && errno == EINTR) { }
    if (!p[0].revents) kill(child, SIGKILL);
    (void)base_child_wait(child, 0, 0, &status);
    close(ended);
    if (p[0].revents && status) startup_fail("cannot wait for the last broker's end");
    return !status;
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
            if (cable_advertise() < 0) lease_release("cannot start cable discovery");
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
        if (base_path_parent(BROKER_STATE_DIR, parent, sizeof parent) == 0 && strcmp(parent, "/") != 0 &&
            mkdir(parent, 0755) < 0 && errno != EEXIST) startup_fail("the broker's state directory is unusable");
        int dir = base_peer_mkdir(AT_FDCWD, BROKER_STATE_DIR);
        if (dir < 0 || (lock_fd = openat(dir, "lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
            startup_fail("the broker's state directory is unusable");
        close(dir);
    }
    if (!lock_wait(signals)) return 0;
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
        if (broker_read_fields(fields, sizeof fields / sizeof *fields) >= 0) {
            paired_only_mode = paired;
            shared_netns_mode = !strcmp(shared, "1") || (strcmp(shared, "0") && fields[2].found && compute_tb);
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
    (void)lan_firewall(0, NULL); /* The state flock is held; remove a predecessor's elements. */
    if ((home_monitor = base_net_route_open(RTMGRP_LINK)) < 0 || (nl_home = base_net_route_open(0)) < 0) startup_fail("no rtnetlink");
    struct extdisplay_broker_key probe = { .set = 0 };
    SSL_CTX *ctx = extdisplay_broker_tls_init() == 0 ? extdisplay_broker_tls_context(&probe, NULL) : NULL;
    if (!ctx) startup_fail("OpenSSL cannot provide the extended-display TLS profile");
    SSL_CTX_free(ctx);
    stale_check();
    (void)watch_peer_records();
    config_watch_open();
    update_policy_read();

    int released = 0;
    for (;;) {
        enum { CTL, SIGNALS, PUMP, CABLE_NET, HOME_NET, CABLE_DNS, LAN_NET, CONFIG, LAN_DNS, PEERS, POLL_COUNT };
        struct pollfd p[POLL_COUNT] = {
            [CTL] = { control, POLLIN, 0 }, [SIGNALS] = { signals, POLLIN, 0 }, [PUMP] = { P.status, POLLIN, 0 },
            [CABLE_NET] = { L.nl_mon, POLLIN, 0 }, [HOME_NET] = { home_monitor, POLLIN, 0 },
            [CABLE_DNS] = { L.discovery.status, POLLIN, 0 }, [LAN_NET] = { N.monitor, POLLIN, 0 },
            [CONFIG] = { N.watch, POLLIN, 0 }, [LAN_DNS] = { N.discovery.status, POLLIN, 0 },
            [PEERS] = { peers_watch, POLLIN, 0 },
        };
        const long long dues[] = { L.deadline, P.idle_due, N.ready_due, N.refresh_due, W.due };
        long long due = 0;
        for (size_t i = 0; i < sizeof dues / sizeof *dues; i++)
            if (dues[i] && (!due || dues[i] < due)) due = dues[i];
        const struct base_deadline deadline = { CLOCK_MONOTONIC, due };
        int ready = poll(p, POLL_COUNT, peers_changed ? 0 : base_deadline_left_ms(due ? &deadline : NULL));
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
            if (L.state == IDLE) stale_check();
            if (L.state == IDLE && subscribed && !candidates_notified) {
                /* The candidates changed since the baseline: one "changed" per baseline. */
                struct candidate now[EXTDISPLAY_BROKER_SCAN_MAX];
                if (candidates(now) != previous_count || memcmp(now, previous, sizeof previous)) {
                    base_packet_printf(control, -1, 0, "changed");
                    candidates_notified = 1;
                }
            }
        }
        /* Policy removals take precedence over a crossed pump acknowledgement. */
        if (p[CONFIG].revents) {
            enum config_watch watch = WATCH_UNCHANGED;
            if (base_inotify_drain(N.watch, 0, lan_config_event, &watch) < 0) watch = WATCH_LOST;
            if (watch == WATCH_LOST) { close(N.watch); N.watch = -1; config_watch_open(); }
            if (watch != WATCH_UNCHANGED) {
                update_policy_read();
                int active = P.channel[CH_UPDATE].active;
                if (!remote_update_enabled && active && drop_slot(active - 1, DROP_CLOSE, "off") < 0)
                    pump_failed("cannot end the update connection");
                lan_reconcile(0, 0);
                offers_refresh(0);
            }
            continue;
        }
        if (peers_changed || p[PEERS].revents) {
            if (p[PEERS].revents) {
                enum config_watch watch = WATCH_UNCHANGED;
                if ((p[PEERS].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
                    base_inotify_drain(peers_watch, 0, lan_config_event, &watch) < 0) watch = WATCH_LOST;
                if (watch == WATCH_LOST) { close(peers_watch); peers_watch = -1; }
            }
            (void)watch_peer_records();
            peers_changed = 0;
            for (int i = 0; i < P.peers.peer_count; i++) (void)still_paired(i);
            int before = P.peers.peer_count;
            if (P.pump > 0 && peers_pass() < 0) { pump_failed("cannot update the pump's peer table"); continue; }
            for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) {
                enum lobby_phase st = P.slots[i].state;
                int peer = P.slots[i].peer;
                if (st < HELD || st >= RETIRING || peer == EXTDISPLAY_BROKER_SESSION) continue;
                enum extdisplay_channel channel = P.slots[i].channel;
                if (P.hosts[peer].scopes & BASE_PEER_EXTDISPLAY) continue;
                if (channel != CH_DISPLAY) {
                    if (drop_slot(i, DROP_CLOSE, "unpaired") < 0) { pump_failed("cannot end the revoked connection"); break; }
                } else {
                    if (drop_slot(i, DROP_RELEASE, NULL) < 0) { pump_failed("cannot end the revoked host's session"); break; }
                }
            }
            offers_refresh(before != P.peers.peer_count);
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
                int active_cable = 0;
                for (size_t i = 0; i < sizeof P.channel / sizeof *P.channel; i++)
                    if (P.channel[i].active && !P.slots[P.channel[i].active - 1].listener) active_cable = 1;
                if (check_carrier_lost(active_cable)) end_attempt("carrier-lost");
            } else if (check_carrier_lost(0) && L.moved && L.nl_sess >= 0) {
                lease_release(NULL);
                if (subscribed && !candidates_notified) {
                    base_packet_printf(control, -1, 0, "changed");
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
        if (W.due && now >= W.due) pair_close("closed timeout", 1);
        if (P.idle_due && now >= P.idle_due) lobby_expired();
    }
    lan_stop(0);
    if (released) end_attempt("released");
    else lease_release(NULL);
    base_close(N.watch);
    base_close(peers_watch);
    base_close(peer_records);
    return 0;
}
