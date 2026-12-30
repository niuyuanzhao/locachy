/* Extended-display control lines, TLS profile v2 and DNS-SD values.
 * The broker, sender and loopback tests share extdisplay-broker-tls.c. */
#ifndef LOCACHY_EXTDISPLAY_BROKER_PROTOCOL_H
#define LOCACHY_EXTDISPLAY_BROKER_PROTOCOL_H

#include <stddef.h>
#include <stdlib.h>

/* Same-version frontend → broker, one ASCII line per SOCK_SEQPACKET:
 *   snapshot (subscribes), pair NAME INDEX ADDRESS, choose SLOT,
 *   drop SLOT released, cancel (cable only), release, lan start, lan start wired
 *   (without the option extdisplay_lan, which then adds the wireless
 *   interfaces, live), lan stop;
 *   send off (default), send on (paired hosts may also view this computer's
 *   screen: the first that asks has it), send now (this computer shows its
 *   screen and no other: hosts that ask to view it are the candidates, and
 *   choose opens one; a host that offers a picture is held but no candidate,
 *   and a cable session guest can only be remembered: choose does nothing, and
 *   one that is declined or not saved is released), viewer-drop SLOT;
 *   pair open, pair cancel, pair accept, pair decline (the LAN pairing window);
 *   remember SLOT, remember accept SLOT, remember decline SLOT (a cable guest
 *   that authenticated with the session code).
 * Broker → frontend:
 *   waiting (once, before any other line: another broker has not ended yet; the
 *   commands are read when it has);
 *   iface NAME DRIVER CARRIER INDEX ADDRESS (zero or more), end, changed;
 *   preparing NAME STEP, host peer HOSTNAME, host code, ready NAME LINKLOCAL PORT;
 *   lan off, lan waiting, lan listening IFNAME[ IFNAME…], lan refused tor,
 *   lan failed TEXT;
 *   candidate SLOT LINK PEERID NAME, where LINK is cable, lan (a wired LAN
 *   interface) or wlan (a wireless one), or candidate SLOT cable session; the
 *   links rank in that order, and one paired host is one candidate on its
 *   best link (its held slot on a worse link goes first with candidate-gone);
 *   candidate-request SLOT, candidate-gone SLOT, paired (one SCM_RIGHTS stream),
 *   session-ended SLOT peer-closed|released|replaced|error;
 *   viewer SLOT LINK PEERID NAME (one SCM_RIGHTS stream: a paired host is told
 *   viewing and waits for this computer's screen; one at a time, also beside a
 *   session; from here on its slot is no candidate, if it was one),
 *   viewer-ended SLOT peer-closed|released|replaced|off|unpaired|error (once per
 *   viewer: replaced by a newer view of the same host or by the one chosen, off
 *   by send off, unpaired when its pairing is gone);
 *   updater SLOT LINK PEERID NAME (one SCM_RIGHTS stream), updater-ended SLOT REASON,
 *   updater-flushed SLOT (the reloading control frame left the TLS pump);
 *   ended REASON (cable only), error TEXT, error retry TEXT;
 *   pair code DIGITS SECONDS (the window is open: its 8 digits and the whole
 *   seconds left; sent again when a sender waiting for the person leaves),
 *   pair wrong N (1 to 4), pair name NAME (a sender typed the code: accept or
 *   decline), pair saved PEERID NAME, pair closed timeout|cancelled|declined|
 *   limit|lan-off, pair failed TEXT (each of the last three ends the window);
 *   remember name SLOT NAME, remember saved SLOT PEERID NAME,
 *   remember failed SLOT TEXT.
 * Names at the end of a line may contain spaces. Pairing commands that cross
 * the end of a window or of their slot are ignored, like choose and viewer-drop. */
#define EXTDISPLAY_BROKER_LINE_MAX 512
#define EXTDISPLAY_BROKER_SCAN_MAX 16
#define EXTDISPLAY_BROKER_SLOTS 16
#define EXTDISPLAY_BROKER_LAN_MAX 4

enum extdisplay_channel { CH_DISPLAY, CH_VIEW, CH_UPDATE, CH_COUNT };

/* Decimal identifier followed by an optional space and argument. */
static inline int lobby_id(const char *text, const char **arg)
{
    char *end;
    if (*text < '0' || *text > '9' || (*text == '0' && text[1] >= '0' && text[1] <= '9')) return -1;
    long id = strtol(text, &end, 10);
    if (id >= EXTDISPLAY_BROKER_SLOTS || (*end && *end != ' ')) return -1;
    *arg = *end ? end + 1 : NULL;
    return (int)id;
}


/* A refusal is "error TEXT". Its class comes first: a refusal the frontend
 * may retry on its own (a lease still settling, a link not ready yet) is
 * "error retry TEXT"; every other refusal (identity, isolation, configuration)
 * is final and shown with its TEXT. The frontend decides on the class token,
 * never on the wording of TEXT. Broker code writes a retryable reason as
 * EXTDISPLAY_BROKER_RETRY "text". */
#define EXTDISPLAY_BROKER_ERROR "error "
#define EXTDISPLAY_BROKER_RETRY "retry "

/* Link-local TCP listener and multicast DNS ports, on either link. */
#define EXTDISPLAY_BROKER_PORT 27183
#define EXTDISPLAY_DISCOVERY_PORT 5353
#define EXTDISPLAY_DISCOVERY_INSTANCE_BYTES 8

/* TLS 1.2 only: forward-secret PSK, no certificates or resumption. */
#define EXTDISPLAY_BROKER_ALPN "locachy-extdisplay-v2"
#define EXTDISPLAY_BROKER_CIPHER "ECDHE-PSK-CHACHA20-POLY1305"
#define EXTDISPLAY_BROKER_CIPHER_ID 0xCCAC
#define EXTDISPLAY_BROKER_GROUPS "X25519:P-256"
#define EXTDISPLAY_BROKER_SESSION_IDENTITY "locachy-session"
#define EXTDISPLAY_BROKER_IDENTITY_LABEL "locachy-extdisplay-identity"
/* The first character of a paired identity is what its connection is for: to
 * show the host's picture here, or to view this computer's screen. The receiver
 * knows it from the handshake, before it does anything with the connection. */
#define EXTDISPLAY_BROKER_IDENTITY_DISPLAY 'p'
#define EXTDISPLAY_BROKER_IDENTITY_VIEW 'v'
#define EXTDISPLAY_BROKER_IDENTITY_UPDATE 'u'
#define EXTDISPLAY_BROKER_TAG_LABEL "locachy-extdisplay-tag"
#define EXTDISPLAY_BROKER_NONCE_BYTES 16
#define EXTDISPLAY_BROKER_IDENTITY_LEN 65 /* p, v or u + 32 nonce hex + 32 HMAC hex */
#define EXTDISPLAY_BROKER_TAG_HEX_LEN 16
#define EXTDISPLAY_BROKER_TAG_BYTES (EXTDISPLAY_BROKER_TAG_HEX_LEN / 2)
#define EXTDISPLAY_DISCOVERY_SERVICE "_locachy-ext._tcp"
#define EXTDISPLAY_DISCOVERY_VERSION "pv=4"
/* LAN only: on a wireless interface's publication, absent on a wired one and
 * never on the cable. A sender ranks one receiver's endpoints cable, then
 * wired, then wireless. */
#define EXTDISPLAY_DISCOVERY_WIRELESS "w=1"
/* What the receiver does, in TXT o: display (d), send its screen (s), update (u).
 * Absent: display only. n: it wants to be shown now. */
#define EXTDISPLAY_DISCOVERY_DOES_BOTH "ds"
#define EXTDISPLAY_DISCOVERY_DOES_NOW "sn"
#define EXTDISPLAY_DISCOVERY_DOES "dsnu"
#define EXTDISPLAY_DISCOVERY_DOES_UPDATE "u"
#define EXTDISPLAY_DISCOVERY_TAGS_PER_KEY 15
#define EXTDISPLAY_DISCOVERY_TAG_KEYS 3

/* The pairing secret: 16 random bytes as RFC 4648 base32, 26 symbols (the
 * last carries 3 bits and two zero bits), uppercase, in groups of 4. */
#define EXTDISPLAY_BROKER_KEY_BYTES 16
#define EXTDISPLAY_BROKER_CODE_SYMBOLS 26
#define EXTDISPLAY_BROKER_CODE_GROUP 4
#define EXTDISPLAY_BROKER_CODE_TEXT 33 /* 26 symbols, 6 '-', NUL */

/* Long-term paired peers loaded from /etc/locachy/peers/peers/ JSON files. */
#define EXTDISPLAY_BROKER_MAX_PEERS 32
#define EXTDISPLAY_BROKER_HOST_NAME 65 /* a paired host's name: 1..64 printable ASCII + NUL */

/* Idle timeout: from listener start, or the last authenticated slot leaving. */
#ifdef EXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS
#define EXTDISPLAY_BROKER_ATTEMPT_SECONDS EXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS
#else
#define EXTDISPLAY_BROKER_ATTEMPT_SECONDS 300
#endif
/* One accepted connection must finish its handshake within this. */
#define EXTDISPLAY_BROKER_HANDSHAKE_SECONDS 20

/* Pump buffers, per direction. */
#define EXTDISPLAY_BROKER_PUMP_BUFFER (64 * 1024)

/* Encode/decode the advertised code; 0 on success (decode leaves key unchanged on failure). */
int extdisplay_broker_code_encode(const unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES], char *text, size_t size);
int extdisplay_broker_code_decode(const char *text, size_t length,
                                  unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES]);

#ifndef EXTDISPLAY_BROKER_NO_OPENSSL
#include <openssl/ssl.h>

/* The current session key (if set) and validated paired peers' PSKs.
 * Peer indices refer to load order, not discovery tag order. */
struct extdisplay_broker_key {
    unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES];
    int set;
    unsigned char peers[EXTDISPLAY_BROKER_MAX_PEERS][EXTDISPLAY_BROKER_KEY_BYTES];
    int peer_count;
};

enum { EXTDISPLAY_BROKER_NO_MATCH = -1, EXTDISPLAY_BROKER_SESSION = -2 };
/* Derive a NUL-terminated paired identity (kind: EXTDISPLAY_BROKER_IDENTITY_*)
 * or the binary tag for a nonce. Both return 0 on success, -1 on crypto failure. */
int extdisplay_broker_identity(const unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES],
                               const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES], char kind,
                               char out[EXTDISPLAY_BROKER_IDENTITY_LEN + 1]);
int extdisplay_broker_tag(const unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES],
                          const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                          unsigned char out[EXTDISPLAY_BROKER_TAG_BYTES]);
/* Return the matching peer index, SESSION for the enabled session key, or
 * NO_MATCH. A well-formed paired identity is compared against every peer; its
 * kind goes to *kind, which is 0 for any other. */
int extdisplay_broker_match_identity(const struct extdisplay_broker_key *key, const char *identity, char *kind);

/* Library setup without the system openssl.cnf. */
int extdisplay_broker_tls_init(void);
/* Pass exactly one of key (server, must outlive the context) or callback (client). */
SSL_CTX *extdisplay_broker_tls_context(struct extdisplay_broker_key *key, SSL_psk_client_cb_func callback);
/* Check the negotiated profile before any application I/O; 0 on success. */
int extdisplay_broker_tls_check(SSL *ssl);
/* Nonblocking server handshake. Initialize a fresh SSL on a nonblocking
 * fd, then step it with stable per-handshake storage until completion.
 * The step returns POLLIN/POLLOUT to retry, 0 when authenticated, -1 on
 * failure (with a reason that never contains data from the peer). */
struct extdisplay_broker_handshake { int peer; char kind; size_t wire_len; };
int extdisplay_broker_tls_begin(SSL *ssl, int fd, struct extdisplay_broker_handshake *handshake);
int extdisplay_broker_tls_step(SSL *ssl, struct extdisplay_broker_handshake *handshake, const char **reason);
#endif

#endif
