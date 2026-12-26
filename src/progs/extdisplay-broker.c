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
/* WAITING, ASKING and VIEWING are a view's: held until the frontend chooses it,
 * until the pump has written viewing, and from then on, when the frontend has
 * its stream. */
enum lobby_phase { UNOCCUPIED, HELD, ACTIVATING, ACTIVE, WAITING, ASKING, VIEWING, RETIRING };
/* A cable session guest's remember, which a connection answers once. */
enum remember_step { NOT_ASKED, ASKED, NAMED, ANSWERED };
struct lobby_slot {
    enum lobby_phase state;
    int peer, listener, announced, requested;
    enum remember_step remember;
    char guest[EXTDISPLAY_BROKER_HOST_NAME]; /* the name it gave to remember */
};

#define LAN_READY_MS 10000LL
#define LAN_TIMEOUT_S 60
#define NFT_MS 5000
#define PAIR_SAVE_MS 20000 /* locachy-pair add; its first run also makes the host certificate */

static int control = -1, home_ns = -1, nl_home = -1, home_monitor = -1, lock_fd = -1, log_fd = 2;
static int subscribed, shared_netns_mode, paired_only_mode;
static enum { SEND_OFF, SEND_ON, SEND_NOW } sending; /* the frontend's send off, on or now */
static unsigned char opening[EXTDISPLAY_DISCOVERY_INSTANCE_BYTES]; /* the instance of every offer with send now */
static int peers_watch = -1;     /* the paired hosts' records, from the first view on */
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
    int status, front, view_front; /* the fronts: pending until the pump confirms activation */
    int showing;      /* one plus the active slot, 0 when no host is shown */
    int view;         /* one plus the slot of the one open view, ASKING or VIEWING */
    int view_relayed; /* one plus the view's slot in the pump; the next view waits until it is gone */
    unsigned acked, removed, ignore_ack[BROKER_LISTENERS];
    int lan_hosts;
    struct lobby_slot slots[EXTDISPLAY_BROKER_SLOTS];
    struct extdisplay_broker_key peers;
    struct paired_host { char id[33], name[EXTDISPLAY_BROKER_HOST_NAME]; } hosts[EXTDISPLAY_BROKER_MAX_PEERS];
    long long idle_due;
} P = { .pump = -1, .status = -1, .front = -1, .view_front = -1 };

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

static int send_holds(int only, enum lobby_phase held);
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

__attribute__((format(printf, 3, 4))) static int packet_line(int sock, int fd, const char *format, ...)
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
    if (P.view_front >= 0) close(P.view_front);
    OPENSSL_cleanse(&P.peers, sizeof P.peers);
    P = (struct lobby){ .pump = -1, .status = -1, .front = -1, .view_front = -1 };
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
    if (state == ASKING || state == VIEWING) {
        P.view = 0;
        if (P.view_front >= 0) { close(P.view_front); P.view_front = -1; }
    }
    if (state == VIEWING) {
        /* Said whatever report is: the frontend has an engine at the stream. */
        packet_line(control, -1, "viewer-ended %d %s", i, reason);
        return P.status >= 0 ? send_holds(-1, WAITING) : 0;
    }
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
    if (report && P.status >= 0 && old_showing != P.showing && send_holds(-1, HELD) < 0) rc = -1;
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
        returned = 1;
    } else if (L.moved && L.nl_sess >= 0) {
        struct link_info info;
        int found = nl_links(L.nl_sess, L.sess_ifindex, &info, 1), e = found < 0 && errno == ENODEV ? -ENODEV : 1;
        /* Never move a device that is not the one leased. */
        if (found > 0 && same_device(&info, L.id.address)) {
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

/* One paired host's record (validated per locachy_peers.py _validate_peer_record):
 * 0 when it is there, valid and may use the extended display, else -1. */
static int read_peer(const char *file, struct paired_host *host, unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES])
{
    static const char *const known_scopes[] = { "extdisplay", "compute", "hid", "camera" };
    char path[PATH_MAX], want[EXTDISPLAY_BROKER_PEER_ID_MAX];
    if (base_path_join(path, sizeof path, BROKER_RECORDS_DIR, file) < 0) return -1;
    struct json_object *rec = read_private_json(path);
    if (!rec) return -1;
    int has_ext = 0;
    struct json_object *scopes = jobj_arr(rec, "scopes");
    const char *peer_id = jobj_str_strict(rec, "peer_id"), *ident = jobj_str_strict(rec, "extdisplay_identity");
    const char *psk_hex = jobj_str_strict(rec, "extdisplay_psk_hex"), *name = jobj_str_strict(rec, "name");
    size_t id_len = peer_id ? strspn(peer_id, "0123456789abcdef") : 0;
    int ok = id_len >= 16 && id_len <= 32 && !peer_id[id_len] && jobj_int_range(rec, "version", 1, 1, NULL) == 0 &&
             ident && psk_hex && scopes && json_object_array_length(scopes) > 0 && extdisplay_pair_name_valid(name, 1);
    for (size_t i = 0; ok && i < json_object_array_length(scopes); i++) {
        const char *scope = jobj_str_strict(json_object_array_get_idx(scopes, i), NULL);
        size_t k = 0;
        while (scope && k < sizeof known_scopes / sizeof known_scopes[0] && strcmp(scope, known_scopes[k])) k++;
        ok = scope && k < sizeof known_scopes / sizeof known_scopes[0];
        has_ext |= !k;
    }
    ok = ok && has_ext && snprintf(want, sizeof want, "locachy-peer-%s", peer_id) < (int)sizeof want &&
         strcmp(ident, want) == 0 && strspn(psk_hex, "0123456789abcdef") == 2 * EXTDISPLAY_BROKER_KEY_BYTES &&
         base_hex_decode(psk_hex, psk, EXTDISPLAY_BROKER_KEY_BYTES) == 0;
    if (ok) {
        memcpy(host->name, name, strlen(name) + 1);
        memcpy(host->id, peer_id, id_len + 1);
    }
    struct json_object *secret = jobj_get(rec, "extdisplay_psk_hex");
    if (secret && json_object_is_type(secret, json_type_string))
        OPENSSL_cleanse((void *)json_object_get_string(secret), (size_t)json_object_get_string_len(secret));
    json_object_put(rec);
    return ok ? 0 : -1;
}

/* Load persistent extdisplay peer PSKs and names from BROKER_PEERS_DIR. Peers
 * already loaded keep their index; new ones are appended (the pump's table
 * only grows while it runs). */
static void load_peers(void)
{
    DIR *dir = is_private_dir(BROKER_PEERS_DIR) && is_private_dir(BROKER_RECORDS_DIR) ? opendir(BROKER_RECORDS_DIR) : NULL;
    for (struct dirent *entry; dir && P.peers.peer_count < EXTDISPLAY_BROKER_MAX_PEERS && (entry = readdir(dir));) {
        size_t len = strlen(entry->d_name);
        int at = P.peers.peer_count, known = 0;
        if (entry->d_name[0] == '.' || len < 6 || strcmp(entry->d_name + len - 5, ".json") != 0 ||
            read_peer(entry->d_name, &P.hosts[at], P.peers.peers[at]) < 0) continue;
        for (int k = 0; k < at; k++) known |= !strcmp(P.hosts[k].id, P.hosts[at].id);
        if (!known) P.peers.peer_count++;
    }
    if (dir) closedir(dir);
}

/* Whether a loaded host is still paired. Its key stays in the pump's table, but
 * a view shows this computer's screen: one opens only while the records are
 * watched, and ends when its host is forgotten. */
static int still_paired(int peer)
{
    if (peers_watch < 0 &&
        (peers_watch = base_inotify_open(&(struct base_watch_spec){ BROKER_RECORDS_DIR,
             IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF }, 1, NULL)) < 0) {
        broker_log("cannot watch the paired hosts: %s", strerror(errno));
        return 0;
    }
    struct paired_host now;
    unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES];
    char file[sizeof now.id + sizeof ".json"];
    snprintf(file, sizeof file, "%s.json", P.hosts[peer].id);
    int same = read_peer(file, &now, psk) == 0 && !strcmp(now.id, P.hosts[peer].id) &&
               !CRYPTO_memcmp(psk, P.peers.peers[peer], sizeof psk);
    OPENSSL_cleanse(psk, sizeof psk);
    return same;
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

/* TXT o as it should be now. */
static const char *offer_does(void)
{
    return sending == SEND_NOW ? EXTDISPLAY_DISCOVERY_DOES_NOW : sending ? EXTDISPLAY_DISCOVERY_DOES_BOTH : "";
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
    int rc = packet_line(P.status, fd - 1, "listen %d %s %d%s", id, id ? "lan" : "cable", ifindex, key);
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
    *front = plain[0];
    int rc = packet_line(P.status, plain[1], "activate %d", slot);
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
        if ((only >= 0 && id != only) || (slot->listener ? N.state != LAN_LISTENING : L.state != READY)) continue;
        if (slot->state == ASKING && !P.view_relayed) {
            P.view_relayed = id + 1;
            if (stream_open(id, &P.view_front) < 0) return -1;
        }
        int peer = slot->peer, offers = slot->state == HELD && (sending != SEND_NOW || peer == EXTDISPLAY_BROKER_SESSION);
        if ((!offers && slot->state != WAITING) || slot->announced) continue;
        int rc = peer == EXTDISPLAY_BROKER_SESSION ? packet_line(control, -1, "candidate %d cable session", id)
            : packet_line(control, -1, "candidate %d %s %s %s", id, rank_links[listener_rank(slot->listener)],
                          P.hosts[peer].id, P.hosts[peer].name);
        if (rc < 0) return -1;
        slot->announced = 1;
        if (slot->requested && packet_line(control, -1, "candidate-request %d", id) < 0) return -1;
    }
    return 0;
}

static int announce_hosts(void)
{
    for (int i = 0; i < P.peers.peer_count; i++)
        if (packet_line(control, -1, "host peer %s", P.hosts[i].name) < 0) return -1;
    return 0;
}

/* Tells the hosts that wait, HELD to be shown here or WAITING for this screen,
 * which one has that now, if any. */
static int send_holds(int only, enum lobby_phase held)
{
    int has = held == HELD ? P.showing : P.view && P.slots[P.view - 1].state == VIEWING ? P.view : 0;
    const char *name = has ? slot_name(has - 1) : "";
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if ((only < 0 || i == only) && P.slots[i].state == held &&
            packet_line(P.status, -1, "hold %d %s", i, name) < 0) return -1;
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
    char driver[64];
    int used = 0;
    DIR *dir = opendir("/sys/class/net");
    memset(out, 0, sizeof previous);
    if (out == previous) candidates_notified = 0;
    for (struct dirent *e; dir && used < EXTDISPLAY_BROKER_SCAN_MAX && (e = readdir(dir));) {
        struct candidate c = { 0 };
        if (e->d_name[0] == '.' || sysfs_driver(e->d_name, driver, sizeof driver) < 0 || strcmp(driver, BROKER_DRIVER) ||
            (c.ifindex = sysfs_ifindex(e->d_name)) < 1 ||
            read_link_identity(nl_home, e->d_name, c.ifindex, &c.id, &c.carrier) < 0) continue;
        strcpy(c.name, e->d_name); /* sysfs_driver validated the name */
        int i = used++;
        for (; i && strcmp(out[i - 1].name, c.name) > 0; i--) out[i] = out[i - 1];
        out[i] = c;
    }
    if (dir) closedir(dir);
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

/* The slot's connection closes without a frame. */
static int release_slot(int i)
{
    enum lobby_phase state = P.slots[i].state;
    if (packet_line(P.status, -1, "drop %d released", i) < 0 || retire_slot(i, "released", 1) < 0) return -1;
    lobby_idle_update();
    return state == ACTIVATING || state == ACTIVE ? send_holds(-1, HELD) : 0;
}

/* The broker ends a view, whether it is open yet or not: its peer gets closing,
 * after a started picture. */
static int end_view(int i, const char *reason)
{
    if (packet_line(P.status, -1, "drop %d closing", i) < 0 || retire_slot(i, reason, 1) < 0) return -1;
    lobby_idle_update();
    return 0;
}

/* There is one view: a waiting one that opens takes its place. */
static int open_view(int i)
{
    P.slots[i].state = ASKING;
    if (P.view && end_view(P.view - 1, "replaced") < 0) return -1;
    P.view = i + 1;
    lobby_idle_update();
    return announce_slots(i);
}

static int choose_slot(int slot)
{
    enum lobby_phase state = P.slots[slot].state;
    if (!P.slots[slot].announced) return 0;
    if (state == WAITING) return open_view(slot);
    if (state != HELD || P.front >= 0 || sending == SEND_NOW) return 0;
    if (P.showing) {
        int old = P.showing - 1;
        if (packet_line(P.status, -1, "drop %d replaced %s", old, slot_name(slot)) < 0 ||
            retire_slot(old, "replaced", 1) < 0) return -1;
    }
    P.slots[slot].state = ACTIVATING;
    return stream_open(slot, &P.front);
}

/* A new slot, HELD or WAITING, waits for the frontend's choice. The same paired
 * host asking for the same on several links is one host, on its best link: a new
 * slot on a worse link than one it has is dropped; on a better link, its held
 * slots on worse links go first. One that is open or opening stays: the
 * frontend's choice moves the session. */
static int hold_slot(int i)
{
    const struct lobby_slot *slot = &P.slots[i];
    int first = slot->state, last = first == WAITING ? VIEWING : ACTIVE;
    enum link_rank rank = listener_rank(slot->listener);
    for (int other = 0; slot->peer >= 0 && other < EXTDISPLAY_BROKER_SLOTS; other++) {
        const struct lobby_slot *old = &P.slots[other];
        if (i == other || old->peer != slot->peer || (int)old->state < first || (int)old->state > last) continue;
        enum link_rank held = listener_rank(old->listener);
        if (rank > held) return release_slot(i);
        if (rank < held && old->state == slot->state && release_slot(other) < 0) return -1;
    }
    lobby_idle_update();
    if (send_holds(i, slot->state) < 0) return -1;
    return announce_slots(i);
}

/* A paired host asks for this computer's screen. With send on it has it at once:
 * a newer view of the same host takes the open one's place, another host is
 * refused. With send now it waits to be chosen. */
static int view_request(int i, int peer, int listener)
{
    /* A forgotten host's connection closes without an answer, as its handshake
     * will fail once the pump starts again without its key. */
    const char *refusal = !sending ? "refused off" : !still_paired(peer) ? "released" :
                          sending == SEND_ON && P.view && P.slots[P.view - 1].peer != peer ? "refused busy" : NULL;
    P.slots[i] = (struct lobby_slot){ .state = refusal ? RETIRING : WAITING, .peer = peer, .listener = listener };
    if (refusal) return packet_line(P.status, -1, "drop %d %s", i, refusal);
    return sending == SEND_NOW ? hold_slot(i) : open_view(i);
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
    int view = !strcmp(line, "view");
    if ((view || !strcmp(line, "auth")) && arg && state == UNOCCUPIED) {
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
        if (view) return view_request(i, (int)peer, listener);
        *slot = (struct lobby_slot){ .state = HELD, .peer = (int)peer, .listener = listener };
        return hold_slot(i);
    }
    if (!strcmp(line, "request") && !arg) {
        if (state == HELD && slot->announced) return packet_line(control, -1, "candidate-request %d", i);
        if (state == HELD) slot->requested = 1;
        return 0; /* can cross choose or unlisten */
    }
    if (!strcmp(line, "active") && !arg) {
        if (state == RETIRING) return 0;
        if (state == ASKING && P.view_front >= 0) {
            int rc = packet_line(control, P.view_front, "viewer %d %s %s %s", i, rank_links[listener_rank(slot->listener)],
                                 P.hosts[slot->peer].id, P.hosts[slot->peer].name);
            close(P.view_front);
            P.view_front = -1;
            slot->state = VIEWING;
            return rc < 0 ? rc : send_holds(-1, WAITING);
        }
        if (state != ACTIVATING || P.front < 0 || packet_line(control, P.front, "paired") < 0) return -1;
        close(P.front);
        P.front = -1;
        slot->state = ACTIVE;
        P.showing = i + 1;
        return send_holds(-1, HELD);
    }
    if (!arg || (strcmp(line, "gone") && strcmp(line, "closed"))) return -1;
    broker_log("pump slot %d %s: %s", i, line, arg);
    int old_showing = P.showing;
    if (retire_slot(i, !strcmp(arg, "peer-closed") ? "peer-closed" : "error", 1) < 0) return -1;
    *slot = (struct lobby_slot){ 0 };
    lobby_idle_update();
    if (packet_line(P.status, -1, "forget %d", i) < 0) return -1;
    if (P.view_relayed == i + 1) {
        P.view_relayed = 0;
        if (announce_slots(-1) < 0) return -1; /* the view that waited for it */
    }
    return (old_showing != P.showing || state == ACTIVATING) ? send_holds(-1, HELD) : 0;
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
    if (!ok) snprintf(error, sizeof error, "cannot format the interface set");
    else rc = run_tool(argv, batch, length, NULL, 0, NFT_MS, error, sizeof error);
done:
    free(batch);
    if (rc < 0 && task) lan_failed("cannot %s the firewall: %s", task, error);
    else if (rc < 0) broker_log("cannot flush the LAN firewall: %s", error);
    return rc;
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
    int runtime = !scope ? 0 : tor[0] ? 1 : tor_runtime(why, sizeof why);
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
    if (N.monitor < 0) N.monitor = nl_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
    if (N.watch < 0) {
        char parent[sizeof BROKER_RC_CONF];
        if (base_path_parent(BROKER_RC_CONF, parent, sizeof parent) == 0)
            N.watch = base_inotify_open(&(struct base_watch_spec){ parent,
                IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF }, 1, NULL);
    }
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

enum config_watch { WATCH_UNCHANGED, WATCH_CHANGED, WATCH_LOST };

static void lan_config_event(const struct inotify_event *e, void *arg)
{
    enum config_watch *watch = arg;
    if (e->mask & (IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF | IN_Q_OVERFLOW))
        *watch = WATCH_LOST; /* overflow can hide a watch invalidation */
    else if (*watch == WATCH_UNCHANGED && e->len && !strcmp(e->name, base_path_name(BROKER_RC_CONF)))
        *watch = WATCH_CHANGED;
}

static void lan_stop(int report)
{
    N.wanted = LAN_NONE;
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
        if ((!P.lan_hosts && announce_hosts() < 0) || packet_line(control, -1, "lan listening%s", names) < 0) {
            pump_failed("cannot announce LAN readiness");
            return;
        }
        P.lan_hosts = 1;
    }
    N.state = LAN_LISTENING;
    if (announce_slots(-1) < 0) pump_failed("cannot announce the LAN candidates");
}

/* Publish the LAN offer again on the same listeners and pump (a pairing
 * window opened or closed), or renew it, with a new nonce and tags (the peers
 * changed, or send now begins): as with rotation, the frontend sees nothing. */
static void lan_republish(int renew)
{
    if (N.state < LAN_STARTING) return;
    if (renew && offer_generate(&N.offer, 1) < 0) {
        lan_finish(LAN_FAILED, "cannot renew the LAN discovery offer", 1);
        return;
    }
    extdisplay_discovery_stop(&N.discovery);
    if (N.state == LAN_LISTENING) N.state = LAN_REPUBLISHING;
    N.ready_due = base_monotonic_ms() + LAN_READY_MS;
    lan_open_advertiser();
}

/* The same for the cable's offer, once there is one. */
static void cable_republish(int renew)
{
    int rc = renew && L.listener ? offer_generate(&L.offer, 1) : 0;
    if (rc == 0 && L.discovery.status >= 0) rc = cable_advertise();
    if (rc == 0) return;
    broker_log("cannot publish the cable offer again: %s", strerror(errno));
    end_attempt("error");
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
    if (!to && P.view) failed = end_view(P.view - 1, "off") < 0;
    for (int i = 0; !failed && i < EXTDISPLAY_BROKER_SLOTS; i++) {
        struct lobby_slot *slot = &P.slots[i];
        if (now && (slot->state == ACTIVATING || slot->state == ACTIVE)) failed = release_slot(i) < 0;
        if (slot->state != (now ? HELD : WAITING) || (now && slot->peer == EXTDISPLAY_BROKER_SESSION)) continue;
        if (slot->announced) packet_line(control, -1, "candidate-gone %d", i);
        slot->announced = 0;
        if (!now) failed = view_request(i, slot->peer, slot->listener) < 0;
    }
    if (failed || announce_slots(-1) < 0) pump_failed("cannot tell the pump who may stay");
    if (strcmp(L.offer.does, offer_does())) cable_republish(now);
    if (strcmp(N.offer.does, offer_does())) lan_republish(now);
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
 * "closed REASON" or "failed TEXT", NULL for none. Without republish the caller
 * handles any pump failure. */
static int pair_close(const char *line, int republish)
{
    if (!W.due) return 0;
    int told = W.pump > 0 && W.pump == P.pump && P.status >= 0;
    OPENSSL_cleanse(&W, sizeof W); /* all zero: no window */
    int rc = told ? packet_line(P.status, -1, "pair-close") : 0;
    if (line) packet_line(control, -1, "pair %s", line);
    if (republish) {
        lan_republish(0);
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
    };
    /* A silent republish or rotation is still listening for the frontend. */
    if (N.state < LAN_REPUBLISHING) {
        const char *text = N.state >= LAN_STARTING ? "the network listener is still starting"
            : N.state == LAN_FAILED ? N.failure
            : N.state == LAN_WAITING && N.scope == LAN_WIRED
            ? "no wired network with IPv6 is available, and wireless ones are not allowed" : lan_text[N.state];
        packet_line(control, -1, "pair failed not listening on the local network: %s", text);
        return;
    }
    char name[EXTDISPLAY_HOST_NAME_MAX];
    const char *error = !extdisplay_host_name(name, sizeof name) ? "this receiver has no host name"
        : extdisplay_pair_code(W.code) < 0 ? "cannot generate a pairing code" : pair_record();
    if (error) {
        OPENSSL_cleanse(&W, sizeof W);
        packet_line(control, -1, "pair failed %s", error);
        return;
    }
    W.due = base_monotonic_ms() + 1000LL * BROKER_PAIR_SECONDS;
    pair_code_line();
    lan_republish(0); /* pair_offer gives the pump the record before TXT says pair=1 */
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
    int ok = obj && n >= 16 && n <= 32 && !host[n] && peer && !strcmp(peer, s->peer) && extdisplay_pair_name_valid(stored, 1);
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

/* After a save the pump learns the appended peers, or -1. */
static int peers_pass(void)
{
    int before = P.peers.peer_count;
    load_peers();
    if (P.peers.peer_count == before) {
        broker_log("the saved host is not loaded: at most %d paired hosts are used", EXTDISPLAY_BROKER_MAX_PEERS);
        return 0;
    }
    int fd = base_memfd_sealed("extdisplay-peers", (size_t)P.peers.peer_count * EXTDISPLAY_BROKER_KEY_BYTES, P.peers.peers);
    int rc = fd < 0 ? -1 : packet_line(P.status, fd, "peers");
    if (fd >= 0) close(fd);
    return rc;
}

/* Save and send one credential. The pump knows the host before the host has
 * its key: it may dial with it at once. Only a failure after a save takes down
 * the pump; a failed LAN save closes the pairing window and republishes. 1 when
 * the host was saved. */
static int save_and_send(int slot, const char *guest, int pairing)
{
    struct saved_peer s;
    char why[300], self[EXTDISPLAY_HOST_NAME_MAX], psk[2 * EXTDISPLAY_BROKER_KEY_BYTES + 1];
    int saved = 0;
    if (!extdisplay_host_name(self, sizeof self))
        snprintf(why, sizeof why, "this receiver has no host name");
    else if (peer_save(guest, &s, why, sizeof why) == 0) {
        saved = 1;
        base_hex_encode(s.psk, sizeof s.psk, psk);
        int rc = peers_pass();
        if (rc == 0) rc = packet_line(P.status, -1, "%s %d %s %s %s %s", pairing ? "pair-done" : "remembered",
                                      slot, s.host, s.peer, psk, self);
        OPENSSL_cleanse(psk, sizeof psk);
        OPENSSL_cleanse(s.psk, sizeof s.psk);
        if (rc < 0) snprintf(why, sizeof why, "cannot pass the saved host to the pump");
        else if (pairing && pair_close(NULL, 0) < 0)
            snprintf(why, sizeof why, "cannot close the pairing window in the pump");
        else {
            if (pairing) packet_line(control, -1, "pair saved %s %s", s.peer, s.name);
            else packet_line(control, -1, "remember saved %d %s %s", slot, s.peer, s.name);
            /* With views off, cable display hosts dial by code or remembered identity, not by tag. */
            if (sending != SEND_OFF) cable_republish(1);
            lan_republish(1);
            return 1;
        }
    }
    if (pairing && !saved) {
        char line[320];
        snprintf(line, sizeof line, "failed %s", why);
        pair_close(line, 1);
    } else if (pairing) {
        packet_line(control, -1, "pair failed %s", why);
        pair_close(NULL, 0);
    } else packet_line(control, -1, "remember failed %d %s", slot, why);
    if (saved) pump_failed(why);
    return saved;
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
        pair_close("closed declined", 1);
        return;
    }
    if (slot >= 0) save_and_send(slot, W.guest, 1); /* otherwise the sender left */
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
        else if (slot->remember == ANSWERED)
            packet_line(control, -1, "remember failed %d it was asked already, and can be again once it reconnects", id);
        else if (slot->remember == NOT_ASKED) {
            if (packet_line(P.status, -1, "remember %d", id) < 0) pump_failed("cannot ask the host to be remembered");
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
    if (!saved && sending == SEND_NOW && release_slot(id) < 0) pump_failed("cannot release the guest");
}

/* Pairing and remember lines from the pump (extdisplay-broker.h). Lines that
 * cross the end of the window or the slot's release are ignored. */
static int pairing_reply(const char *word, int i, const char *arg)
{
    if (!strcmp(word, "remember-name")) {
        struct lobby_slot *slot = &P.slots[i];
        if (arg && *arg && !extdisplay_pair_name_valid(arg, 1)) return -1;
        if (slot->state != HELD || slot->remember != ASKED) return 0; /* crossed its release, choice or decline */
        if (!arg || !*arg) {
            slot->remember = ANSWERED;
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
        pair_close("closed limit", 1);
        return 0;
    }
    if (!strcmp(word, "pair-name") && extdisplay_pair_name_valid(arg, 1)) {
        if (!W.due) return 0;
        if (W.waiting) return -1; /* the pump lets one sender wait at a time */
        W.waiting = i + 1;
        memcpy(W.guest, arg, strlen(arg) + 1);
        return packet_line(control, -1, "pair name %s", arg);
    }
    return -1;
}

/* pair NAME INDEX ADDRESS: lease that cable interface, or keep the lease it
 * already has, and wait for its carrier. NULL, or why the lease must end. */
static const char *pair_cable(const char *text)
{
    char name[IFNAMSIZ], address[3 * HWADDR_MAX], index[16], extra, *end, driver[64], path[PATH_MAX];
    if (!subscribed || sscanf(text, "%15s %15s %95s %c", name, index, address, &extra) != 3) return "invalid pair request";
    long value = strtol(index, &end, 10);
    if (index[0] < '1' || index[0] > '9' || *end || value < 1 || value > INT_MAX) return "invalid pair identity";
    struct link_info info, links[8];
    int was_up_no_carrier = 0;
    if (L.moved && L.nl_sess >= 0 &&
        (strcmp(name, L.name) || L.ifindex != (int)value || strcmp(L.id.address, address) ||
         nl_links(L.nl_sess, L.sess_ifindex, &info, 1) <= 0 || !same_device(&info, L.id.address))) lease_release(NULL);
    if (!L.moved) {
        if (!valid_ifname(name) || sysfs_driver(name, driver, sizeof driver) < 0 || strcmp(driver, BROKER_DRIVER) != 0)
            return "not a Thunderbolt/USB4 network interface";
        memcpy(L.name, name, strlen(name) + 1); /* valid_ifname: below IFNAMSIZ */
        if ((L.ifindex = sysfs_ifindex(name)) < 0 || read_link_identity(nl_home, name, L.ifindex, &L.id, NULL) < 0)
            return "cannot identify the interface";
        if (L.ifindex != (int)value || strcmp(L.id.address, address)) return "the selected interface changed; choose it again";
        stale_check();
        if (record_path(L.id.address, path, sizeof path) == 0 && access(path, F_OK) == 0)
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
            L.nl_mon = nl_open(RTMGRP_LINK | RTMGRP_IPV6_IFADDR);
            if (L.nl_mon < 0) return "cannot monitor the link";
            was_up_no_carrier = nl_links(L.nl_sess, L.sess_ifindex, &links[0], 1) > 0 &&
                                (links[0].flags & IFF_UP) && !(links[0].flags & IFF_LOWER_UP);
        } else {
            /* Write the lease record atomically before moving the device out of locachy-net. */
            char record[1024], record_lock[PATH_MAX + sizeof ".lock"];
            int n = snprintf(record, sizeof record, "extdisplay-broker-lease 1\nboot %s\nname %s\nifindex %d\naddress %s\ndevice %s\n",
                             boot_id, L.name, L.ifindex, L.id.address, L.id.device);
            if (n <= 0 || (size_t)n >= sizeof record || record_path(L.id.address, path, sizeof path) < 0)
                return "cannot record the lease";
            int rc = conf_write_atomic(path, record, (size_t)n, 0600);
            snprintf(record_lock, sizeof record_lock, "%s.lock", path);
            if (unlink(record_lock) < 0 && errno != ENOENT) broker_log("cannot remove the lease record lock");
            L.recorded = rc == 0 || access(path, F_OK) == 0;
            if (rc < 0) return "cannot record the lease";
            if (unshare(CLONE_NEWNET) < 0) return "cannot create the session namespace";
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
            if (!ok) return "cannot create the session namespace";
            if (nl_link_move(nl_home, L.ifindex, L.sess_ns, NULL) < 0) return "cannot move the interface";
            L.moved = 1;
            int count = nl_links(L.nl_sess, 0, links, 8);
            for (int i = 0; i < count; i++) {
                if (links[i].type == ARPHRD_LOOPBACK) continue;
                if (L.sess_ifindex || !same_device(&links[i], L.id.address)) return "the interface changed while moving";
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
        pair_close("closed cancelled", 1);
    } else if (!strcmp(line, "pair accept") || !strcmp(line, "pair decline")) {
        pair_answer(line[5] == 'a');
    } else if (!strncmp(line, "remember ", 9)) {
        remember_command(line + 9);
    } else if (!strncmp(line, "pair ", 5)) {
        const char *error = NULL;
        if (L.state != IDLE) packet_line(control, -1, EXTDISPLAY_BROKER_ERROR EXTDISPLAY_BROKER_RETRY "busy");
        else if ((error = pair_cable(line + 5))) lease_release(error);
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
        } else if (P.slots[id].state == ACTIVE && release_slot(id) < 0) pump_failed("cannot release the active slot");
    } else if (!strncmp(line, "viewer-drop ", 12)) {
        const char *arg = NULL;
        int id = lobby_id(line + 12, &arg);
        if (id < 0 || arg) packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "invalid lobby command");
        else if (P.slots[id].state == VIEWING && end_view(id, "released") < 0) pump_failed("cannot end the view");
    } else if (!strcmp(line, "send off")) {
        offer_change(SEND_OFF);
    } else if (!strcmp(line, "send on")) {
        offer_change(SEND_ON);
    } else if (!strcmp(line, "send now")) {
        offer_change(SEND_NOW);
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

__attribute__((noreturn)) static void startup_fail(const char *text)
{
    broker_log("%s", text);
    packet_line(control, -1, EXTDISPLAY_BROKER_ERROR "%s", text);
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
    packet_line(control, -1, "waiting");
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
        if ((base_path_parent(BROKER_STATE_DIR, parent, sizeof parent) == 0 && strcmp(parent, "/") != 0 &&
             mkdir(parent, 0755) < 0 && errno != EEXIST) ||
            (mkdir(BROKER_STATE_DIR, 0700) < 0 && errno != EEXIST) || !is_private_dir(BROKER_STATE_DIR) ||
            (lock_fd = open(BROKER_STATE_DIR "/lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
            startup_fail("the broker's state directory is unusable");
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
    if ((home_monitor = nl_open(RTMGRP_LINK)) < 0 || (nl_home = nl_open(0)) < 0) startup_fail("no rtnetlink");
    struct extdisplay_broker_key probe = { .set = 0 };
    SSL_CTX *ctx = extdisplay_broker_tls_init() == 0 ? extdisplay_broker_tls_context(&probe, NULL) : NULL;
    if (!ctx) startup_fail("OpenSSL cannot provide the extended-display TLS profile");
    SSL_CTX_free(ctx);
    stale_check();

    previous_count = candidates(previous);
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
            enum config_watch watch = WATCH_UNCHANGED;
            if (base_inotify_drain(N.watch, 0, lan_config_event, &watch) < 0) watch = WATCH_LOST;
            if (watch == WATCH_LOST) { close(N.watch); N.watch = -1; }
            if (watch != WATCH_UNCHANGED) lan_reconcile(0, 0);
            continue;
        }
        if (p[PEERS].revents) {
            enum config_watch watch = WATCH_UNCHANGED;
            if (base_inotify_drain(peers_watch, 0, lan_config_event, &watch) < 0) watch = WATCH_LOST;
            if (watch == WATCH_LOST) { close(peers_watch); peers_watch = -1; }
            for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
                if (P.slots[i].state >= WAITING && P.slots[i].state <= VIEWING && !still_paired(P.slots[i].peer) &&
                    end_view(i, "unpaired") < 0) pump_failed("cannot end the view");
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
                if (check_carrier_lost((P.showing && !P.slots[P.showing - 1].listener) ||
                                       (P.view && !P.slots[P.view - 1].listener))) end_attempt("carrier-lost");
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
        if (W.due && now >= W.due) pair_close("closed timeout", 1);
        if (P.idle_due && now >= P.idle_due) lobby_expired();
    }
    lan_stop(0);
    if (released) end_attempt("released");
    else lease_release(NULL);
    return 0;
}
