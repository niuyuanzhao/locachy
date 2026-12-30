/*
 * extdisplay's end of the broker's control socket (tools/EXTDISPLAY.md): a SOCK_SEQPACKET
 * channel of ASCII lines, one per message, at most EXTDISPLAY_SETUP_LINE bytes.
 *
 * The private records are described in extdisplay-broker-protocol.h.
 * Everything the broker sends is checked; anything else is a broken channel.
 */
#ifndef LOCACHY_EXTDISPLAY_SETUP_H
#define LOCACHY_EXTDISPLAY_SETUP_H
#include <sys/types.h>
#ifndef EXTDISPLAY_BROKER_NO_OPENSSL
#define EXTDISPLAY_BROKER_NO_OPENSSL /* only the control line's constants */
#endif
#include "extdisplay-broker-protocol.h"
#include "extdisplay-pair.h" /* the code's digits, window and attempts; peer ID bounds */

#define EXTDISPLAY_SETUP_LINE EXTDISPLAY_BROKER_LINE_MAX
#define EXTDISPLAY_SETUP_IFACES EXTDISPLAY_BROKER_SCAN_MAX
#define EXTDISPLAY_SETUP_NAME 16   /* an interface name with its NUL */
#define EXTDISPLAY_SETUP_HOSTS EXTDISPLAY_BROKER_MAX_PEERS /* paired hosts' names kept */
#define EXTDISPLAY_SETUP_PEER_ID (EXTDISPLAY_PAIR_ID_MAX + 1)
#define EXTDISPLAY_SETUP_SESSION "session"
#define EXTDISPLAY_SETUP_GRACE_SECONDS 10
#define EXTDISPLAY_CHOOSE_SECONDS_DEFAULT 3
#define EXTDISPLAY_CHOOSE_SECONDS_MAX 30

enum extdisplay_setup_command {
    EXTDISPLAY_SETUP_SNAPSHOT,
    EXTDISPLAY_SETUP_PAIR,
    EXTDISPLAY_SETUP_CANCEL,
    EXTDISPLAY_SETUP_RELEASE,
    EXTDISPLAY_SETUP_CHOOSE,
    EXTDISPLAY_SETUP_DROP,
    EXTDISPLAY_SETUP_LAN_START,
    EXTDISPLAY_SETUP_LAN_STOP,
    /* A new host: paired by code over the network ("pair open|cancel|accept|decline"),
     * or an unpaired cable guest remembered ("remember [accept|decline] SLOT"). */
    EXTDISPLAY_SETUP_PAIR_OPEN,
    EXTDISPLAY_SETUP_PAIR_CANCEL,
    EXTDISPLAY_SETUP_PAIR_ACCEPT,
    EXTDISPLAY_SETUP_PAIR_DECLINE,
    EXTDISPLAY_SETUP_REMEMBER,
    EXTDISPLAY_SETUP_REMEMBER_ACCEPT,
    EXTDISPLAY_SETUP_REMEMBER_DECLINE,
    /* This computer's picture on a paired computer (a view): take viewers or
     * not ("send on|off"), only that and no display session here ("send now",
     * said once, first), and end one view ("viewer-drop SLOT"). */
    EXTDISPLAY_SETUP_SEND_ON,
    EXTDISPLAY_SETUP_SEND_OFF,
    EXTDISPLAY_SETUP_SEND_NOW,
    EXTDISPLAY_SETUP_VIEWER_DROP,
};

enum extdisplay_setup_state {
    EXTDISPLAY_SETUP_IDLE,       /* nothing asked */
    EXTDISPLAY_SETUP_SCANNING,   /* scan sent, iface lines coming */
    EXTDISPLAY_SETUP_LIST,       /* candidates known */
    EXTDISPLAY_SETUP_PAIRING,    /* pair sent, ready coming */
    EXTDISPLAY_SETUP_READY,      /* the cable endpoint is ready */
    EXTDISPLAY_SETUP_CANCELLING, /* cancel sent */
    EXTDISPLAY_SETUP_RELEASING,  /* release sent */
    EXTDISPLAY_SETUP_RELEASED,   /* the broker has gone */
    EXTDISPLAY_SETUP_BROKEN,     /* protocol error or EOF */
};

enum extdisplay_lobby_state { LOBBY_CLOSED, LOBBY_WAITING, LOBBY_PAIRED };
enum extdisplay_wait_action { EXTDISPLAY_WAIT_RUN, EXTDISPLAY_WAIT_PAUSE, EXTDISPLAY_WAIT_REFUSAL, EXTDISPLAY_WAIT_RESUME };

enum extdisplay_lan_state {
    EXTDISPLAY_LAN_OFF, EXTDISPLAY_LAN_STARTING, EXTDISPLAY_LAN_WAITING,
    EXTDISPLAY_LAN_LISTENING, EXTDISPLAY_LAN_REFUSED, EXTDISPLAY_LAN_FAILED,
    EXTDISPLAY_LAN_STOPPING,
};

enum extdisplay_setup_event {
    EXTDISPLAY_SETUP_EV_NONE,    /* nothing (yet), or a line that changes nothing shown */
    EXTDISPLAY_SETUP_EV_LIST,    /* the scan is complete */
    EXTDISPLAY_SETUP_EV_CHANGED, /* subscribed candidates changed; rescan when idle */
    EXTDISPLAY_SETUP_EV_PROGRESS,/* carrier/address/discovery preparation changed, or waiting */
    EXTDISPLAY_SETUP_EV_READY,   /* the cable endpoint is ready */
    EXTDISPLAY_SETUP_EV_LAN,     /* LAN status changed; may close the lobby */
    EXTDISPLAY_SETUP_EV_SCAN_ERROR, /* the snapshot was refused: error[] */
    EXTDISPLAY_SETUP_EV_ERROR,   /* the pair was refused: error[] */
    EXTDISPLAY_SETUP_EV_CANDIDATE,  /* a held host arrived at candidate_slot */
    EXTDISPLAY_SETUP_EV_CANDIDATES, /* a held host requested or left */
    EXTDISPLAY_SETUP_EV_PAIRED,  /* stream is the plaintext stream, now the caller's; after "send now" a view's */
    EXTDISPLAY_SETUP_EV_SESSION_ENDED, /* session_reason[] and ended_host */
    EXTDISPLAY_SETUP_EV_ENDED,   /* cable reason[], or the broker released the channel */
    EXTDISPLAY_SETUP_EV_TRUST,   /* the pairing window or the remembering of a guest changed: trust */
    EXTDISPLAY_SETUP_EV_UPDATER, /* authenticated update stream now owned by the caller */
    EXTDISPLAY_SETUP_EV_UPDATER_ENDED,
    EXTDISPLAY_SETUP_EV_UPDATER_FLUSHED, /* reloading frame has left the TLS pump */
    EXTDISPLAY_SETUP_EV_VIEWER,  /* viewer at viewer_slot opened a view: stream is its plaintext stream, now the caller's */
    EXTDISPLAY_SETUP_EV_VIEWER_ENDED, /* the view at viewer_slot is over: session_reason[] */
    EXTDISPLAY_SETUP_EV_BROKEN,  /* the channel is unusable */
};

/* Trusting a new host is the person's decision, one at a time: pairing by a
 * code over the network (EXTDISPLAY_PAIR_*), or remembering an unpaired cable
 * guest. */
enum extdisplay_trust_kind { TRUST_NONE, TRUST_CODE, TRUST_CABLE };
enum extdisplay_trust_state {
    TRUST_IDLE,     /* nothing open; outcome says how the last one ended */
    TRUST_ASKING,   /* pair open or remember SLOT sent: the code or the host's name is coming */
    TRUST_OPEN,     /* the code is shown until a host types it (code only) */
    TRUST_CONFIRM,  /* a host is named: the person accepts or refuses it */
    TRUST_SAVING,   /* accept sent: saved or failed is coming */
    TRUST_REFUSING, /* pair decline sent: the window closes (code only) */
    TRUST_STOPPING, /* pair cancel sent: the window closes (code only) */
};
enum extdisplay_trust_outcome { TRUST_NO_OUTCOME, TRUST_SAVED, TRUST_CLOSED, TRUST_FAILED, TRUST_DECLINED };
struct extdisplay_trust {
    enum extdisplay_trust_kind kind;
    enum extdisplay_trust_state state;
    enum extdisplay_trust_outcome outcome;
    int slot;           /* the cable guest of this or the last remember; else -1 */
    int show;           /* the guest is still to be shown after the decision (extdisplay_auto_step) */
    int unanswered;     /* refused before it named itself: its name or failure may still cross */
    int seconds, wrong; /* the code's window as the broker gave it, and the wrong codes so far */
    double deadline;    /* monotonic end of the window; extdisplay_auto_on_event sets it */
    char code[EXTDISPLAY_PAIR_DIGITS + 1];
    char name[EXTDISPLAY_BROKER_HOST_NAME]; /* the host asking, then the name it was saved under */
    char reason[16];    /* TRUST_CLOSED: the broker's reason (extdisplay_setup_reason_text, 2) */
    char text[EXTDISPLAY_SETUP_LINE + 1]; /* TRUST_FAILED: the broker's reason */
};

struct extdisplay_iface {
    char name[EXTDISPLAY_SETUP_NAME], driver[33];
    int carrier; /* 1 up, 0 down */
    int ifindex; /* bind the choice to its kernel identity */
    char address[96]; /* permanent hardware address */
};

/* After NONE in rank order, best first: the broker's LINK cable, lan (a wired
 * network interface) and wlan (a wireless one). */
enum extdisplay_link { EXTDISPLAY_LINK_NONE, EXTDISPLAY_LINK_CABLE, EXTDISPLAY_LINK_LAN, EXTDISPLAY_LINK_WLAN };

struct extdisplay_candidate {
    enum extdisplay_link link;
    char peer_id[EXTDISPLAY_SETUP_PEER_ID], name[EXTDISPLAY_BROKER_HOST_NAME];
    double seen_at; /* monotonic seconds; set by extdisplay_auto_on_event */
    int requested;
};

struct extdisplay_setup {
    int fd;
    enum extdisplay_setup_state state;
    enum extdisplay_lobby_state lobby;
    enum extdisplay_lan_state lan;
    int cable_ready, lan_listening; /* broker readiness can cross a local stop request */
    char lan_ifaces[EXTDISPLAY_BROKER_LAN_MAX * (EXTDISPLAY_SETUP_NAME + 1)]; /* joined for F2 */
    char lan_error[EXTDISPLAY_SETUP_LINE + 1];
    struct extdisplay_iface ifaces[EXTDISPLAY_SETUP_IFACES];
    int count, scanned, changed;
    int scanning_on_release; /* snapshot replies crossing release */
    int scan_error; /* clear this diagnostic when a later snapshot succeeds */
    int waiting;    /* the broker has read nothing yet: another one of this computer is still ending */
    char progress[16]; /* carrier, address, discovery or listener */
    char pairing[EXTDISPLAY_SETUP_NAME];  /* the interface asked for */
    char linklocal[65], port[8]; /* diagnostics for this attempt */
    /* Who may connect in this attempt: the first paired hosts' names, how many
     * the broker named, and whether a new host may pair with the code. */
    char hosts[EXTDISPLAY_SETUP_HOSTS][EXTDISPLAY_BROKER_HOST_NAME];
    int host_count, host_code;
    struct extdisplay_candidate candidates[EXTDISPLAY_BROKER_SLOTS];
    int active_slot, pending_slot, candidate_slot, ended_slot;
    enum extdisplay_wait_action wait; /* local control of whether choices may start */
    int dropping;        /* active host releasing */
    int implicit_end;     /* this source update also ended the active slot */
    int late_release;     /* the session of ended_slot ended as peer-closed: its worker's release may still cross */
    int handoff;          /* the latest session end was the same host moving (own_move) */
    int lan_requested;    /* accept asynchronous LAN reports after any LAN command */
    int lan_wired;        /* set by the frontend: every "lan start" is "lan start wired" (wired networks also without extdisplay_lan) */
    struct extdisplay_candidate ended_host; /* identity retained for late worker release */
    struct extdisplay_trust trust;
    char reason[24], session_reason[24], error[EXTDISPLAY_SETUP_LINE + 1];
    int error_retry;               /* error[] came with the broker's retry class */
    int stream;                    /* EXTDISPLAY_SETUP_EV_PAIRED, EV_VIEWER: its descriptor */
    /* The views: whether viewers are taken, the slots with one open (a bit
     * each), and the one the last viewer event is about. They are apart from the
     * lobby, but after "send now" they are what its hosts are chosen for. */
    enum { EXTDISPLAY_SEND_UNASKED, EXTDISPLAY_SEND_STOPPED, EXTDISPLAY_SEND_TAKING, EXTDISPLAY_SEND_NOW } send;
    unsigned views;
    int viewer_slot;
    struct extdisplay_candidate viewer;
    int updater_slot; /* slot for the last updater event */
};

void extdisplay_setup_init(struct extdisplay_setup *s, int fd);
/* For PAIR, selected indexes the snapshot; for CHOOSE/DROP/REMEMBER it is a
 * slot (REMEMBER: an unpaired cable guest), for VIEWER_DROP a view's slot;
 * REMEMBER_ACCEPT/DECLINE answer for trust.slot. Returns -1 if the command is
 * not allowed in this state or was not sent. */
int extdisplay_setup_request(struct extdisplay_setup *s, enum extdisplay_setup_command command, int selected);
/* Index of the only candidate, or the only one with carrier, otherwise -1. */
int extdisplay_setup_automatic(const struct extdisplay_setup *s);
/* One message from the broker, if there is one (non-blocking). */
enum extdisplay_setup_event extdisplay_setup_read(struct extdisplay_setup *s);
/* The same for a line already received, with the descriptors it carried
 * (owned by the call: kept as the stream or closed). For tests. */
enum extdisplay_setup_event extdisplay_setup_line(struct extdisplay_setup *s, const char *line, const int *fds, int nfds);
/* Why something ended, untranslated (N_): kind 0 a cable attempt (with a
 * fallback), 1 a session, 2 a pairing window, 3 a view (NULL if unknown). */
const char *extdisplay_setup_reason_text(const char *reason, int kind);

/* Frontend auto-pair and hot-plug policy layered over extdisplay_setup. */
struct extdisplay_auto {
    int enabled;
    int suppressed;
    int selected;
    struct extdisplay_iface selection;
    struct extdisplay_iface suppressed_iface;
    int automatic_attempt, recovering, manual_pair;
    unsigned scan_retries, preparation_retries;
    double retry_at;
    int choose_seconds, countdown_stopped;
    int hidden; /* the frontend runs on without a screen: nobody is shown until it has one (extdisplay_auto_shown) */
    /* Set by the frontend, for views: a guest with the cable's session code is
     * never chosen, only remembered; and an exclusion counts only while another
     * host is chosen (a viewer cannot ask to take over). */
    int paired_only;
    char last[EXTDISPLAY_SETUP_PEER_ID]; /* paired_only: whose view was cut off, with none since: it goes on once the host is there again */
    char default_host[EXTDISPLAY_SETUP_PEER_ID];
    /* One set: released and replaced identities have identical eligibility. */
    char (*excluded)[EXTDISPLAY_SETUP_PEER_ID]; /* owned; free when the frontend exits */
    size_t n_excluded;
    double grace_until;
    struct extdisplay_choice {
        enum { EXTDISPLAY_CHOICE_NONE, EXTDISPLAY_CHOICE_COUNTDOWN, EXTDISPLAY_CHOICE_NOW } action;
        int slot;
        double deadline;
    } countdown;
};

void extdisplay_auto_init(struct extdisplay_auto *a);
/* Stop pending automatic work. If suppress is set, wait for the selected
 * link to change before auto-pairing it again. */
void extdisplay_auto_pause(struct extdisplay_auto *a, int suppress);
/* now is monotonic time in seconds. */
void extdisplay_auto_on_event(struct extdisplay_auto *a, struct extdisplay_setup *s,
                             enum extdisplay_setup_event ev, double now);
/* Pause both sources (Esc or local refusal), or resume LAN and rescan cable
 * unless a scan or cable attempt is already in progress. A pending LAN stop
 * must answer first. Only a final local refusal can resume on cable change. */
void extdisplay_auto_wait(struct extdisplay_auto *a, struct extdisplay_setup *s, enum extdisplay_wait_action action);
/* Pure lobby policy over held slots: a request, then a move to a better link
 * (the cable from nothing or from a network session, or the shown host's own new
 * connection on as good a link or a better one; for a view also its host when it
 * was cut off, which the cable of another waits for until grace_until), then the
 * default or sole host. An unpaired cable guest on an idle screen counts down so
 * it can be remembered. Pass -1 for no active slot; now is monotonic seconds. */
struct extdisplay_choice extdisplay_auto_choice(const struct extdisplay_auto *a,
                                               const struct extdisplay_candidate candidates[EXTDISPLAY_BROKER_SLOTS],
                                               int active_slot, double now);
/* Whether the frontend is on a screen now. Hosts that came meanwhile count
 * down from when it is back, so the person sees it. */
void extdisplay_auto_shown(struct extdisplay_auto *a, struct extdisplay_setup *s, int shown, double now);
/* Record a worker release, including one that races the broker's peer-closed.
 * Returns -1 if remembering the host or sending the drop fails. */
int extdisplay_auto_release(struct extdisplay_auto *a, struct extdisplay_setup *s, int slot);
/* Advances a rescan, automatic pair or lobby choice; no automatic choice while
 * the person decides about a new host, and a guest is shown once remembered or
 * refused (never with paired_only: it comes again as a paired host). Returns 1
 * if a command was attempted or the countdown changed, otherwise 0. */
int extdisplay_auto_step(struct extdisplay_auto *a, struct extdisplay_setup *s, double now);

/* The broker is a child of extdisplay: "extdisplay-broker --control-fd 3", with stdio on
 * /dev/null and nothing else open (the session owner's descriptor included).
 * Returns its pid and the caller's end of the control channel, or -1. */
#ifdef EXTDISPLAY_BROKER_TEST_PATH
#define EXTDISPLAY_BROKER_PATH EXTDISPLAY_BROKER_TEST_PATH /* tests only */
#else
#define EXTDISPLAY_BROKER_PATH "/usr/local/lib/locachy/extdisplay-broker"
#endif
#define EXTDISPLAY_BROKER_FD 3
pid_t extdisplay_setup_spawn_broker(const char *path, int *control);
/* For after the caller has closed its control end (the broker then releases
 * and exits; an engine, once its stream has ended): waits a bounded time, then
 * SIGTERM, then SIGKILL. */
void extdisplay_setup_reap_broker(pid_t pid);

/* This computer's screen on paired computers: one engine for each view one of
 * them has open, a child of the frontend that ends with the view's stream. */
#ifndef EXTDISPLAY_SEND_PROGRAM
#define EXTDISPLAY_SEND_PROGRAM "/usr/local/bin/locachy-extdisplay-send"
#endif
struct extdisplay_views {
    int fd; /* readable once an engine has said something or ended: extdisplay_views_service; -1: cannot run any */
    const char *why; /* the last engine's own reason for its end, or that it failed, untranslated (N_); NULL: neither */
    struct extdisplay_engine {
        pid_t pid;  /* 0: free */
        int pidfd;
        int control; /* this end of the engine's --control; -1: it tells no more */
        int slot;   /* its view; -1: over, the engine is still ending */
        char name[EXTDISPLAY_BROKER_HOST_NAME];
        int locked;  /* it says that the picture cannot be shown now */
        /* Its last stats line: what was agreed, and what was sent since the view
         * began. known: there is one. The rates are of the time between the last
         * two answers, -1 while there are none a second or so apart. */
        struct extdisplay_view_stats {
            int known;
            unsigned width, height, scale_milli, fps;
            char codec[16], backend[16];
            unsigned long long pictures, kbytes;
            int delay_ms; /* from taking the last picture to its frameShown; -1: none shown yet */
            int on_gpu;   /* the CPU did not touch the last picture */
            unsigned asked_width, asked_height; /* the window's, larger than the encoder takes; else 0 */
        } stats;
        double pictures_s, kbytes_s;
        int asked;   /* "stats" is not answered yet */
        struct { double at; unsigned long long pictures, kbytes; } answer; /* the last one: when, and its counts */
    } engines[EXTDISPLAY_BROKER_SLOTS];
};
void extdisplay_views_init(struct extdisplay_views *v);
/* A view opened or over (the viewer events, or the lobby's after "send now"):
 * an engine started, or no longer the view's. -1 when the engine cannot run
 * (errno; the view is ended then), else 0. */
int extdisplay_views_on_event(struct extdisplay_views *v, struct extdisplay_setup *s, enum extdisplay_setup_event ev);
/* What the engines have said, and those that have ended. */
void extdisplay_views_service(struct extdisplay_views *v, double now);
/* The engine of the view there is now; NULL: nobody sees this computer's picture. */
struct extdisplay_engine *extdisplay_views_current(struct extdisplay_views *v);
/* Ask that engine for its stats, unless it still owes an answer. */
void extdisplay_views_ask(struct extdisplay_views *v);
/* For after the broker has ended, and every stream with it. */
void extdisplay_views_close(struct extdisplay_views *v);
#endif
