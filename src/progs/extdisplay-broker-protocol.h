/* The extended-display broker (extdisplay-broker, tools/EXTDISPLAY.md): its control lines
 * with the frontend, the frozen cable TLS profile, the pairing code and the
 * TLS pump. extdisplay-broker-tls.c implements everything below that does not touch
 * namespaces, so the tests can run it on loopback. */
#ifndef LOCACHY_EXTDISPLAY_BROKER_PROTOCOL_H
#define LOCACHY_EXTDISPLAY_BROKER_PROTOCOL_H

#include <stddef.h>

/* Same-version parent/child control: one ASCII line per SOCK_SEQPACKET.
 * Request: snapshot (subscribes on first use), pair NAME INDEX ADDRESS,
 * cancel, release. Snapshot reply: iface NAME DRIVER CARRIER INDEX ADDRESS
 * (zero or more), end. A changed notification calls for another snapshot.
 * Pair progress: preparing NAME STEP; then who may connect, before ready:
 * host peer HOSTNAME for each paired host (the rest of the line, its stored
 * name) and host code when a new host may pair with the advertised code;
 * ready NAME LINKLOCAL PORT before paired (one SCM_RIGHTS stream). Attempt
 * end: ended REASON. */
#define EXTDISPLAY_BROKER_LINE_MAX 512
#define EXTDISPLAY_BROKER_SCAN_MAX 16

/* A refusal is "error TEXT". Its class comes first: a refusal the frontend
 * may retry on its own (a lease still settling, a link not ready yet) is
 * "error retry TEXT"; every other refusal (identity, isolation, configuration)
 * is final and shown with its TEXT. The frontend decides on the class token,
 * never on the wording of TEXT. Broker code writes a retryable reason as
 * EXTDISPLAY_BROKER_RETRY "text". */
#define EXTDISPLAY_BROKER_ERROR "error "
#define EXTDISPLAY_BROKER_RETRY "retry "

/* The listener's TCP port inside the session namespace. The sender is run
 * with --port; this is the value the frontend shows next to the address. */
#define EXTDISPLAY_BROKER_PORT 27183

/* TLS 1.2, TLS_PSK_WITH_AES_128_GCM_SHA256 (0x00A8), identity and ALPN. */
#define EXTDISPLAY_BROKER_IDENTITY "locachy-extdisplay-v1"
#define EXTDISPLAY_BROKER_ALPN "locachy-extdisplay-v1"
#define EXTDISPLAY_BROKER_CIPHER "PSK-AES128-GCM-SHA256"
#define EXTDISPLAY_BROKER_CIPHER_ID 0x00A8

/* The pairing secret: 16 random bytes as RFC 4648 base32, 26 symbols (the
 * last carries 3 bits and two zero bits), uppercase, in groups of 4. */
#define EXTDISPLAY_BROKER_KEY_BYTES 16
#define EXTDISPLAY_BROKER_CODE_SYMBOLS 26
#define EXTDISPLAY_BROKER_CODE_GROUP 4
#define EXTDISPLAY_BROKER_CODE_TEXT 33 /* 26 symbols, 6 '-', NUL */

/* Long-term paired peers loaded from /etc/locachy/peers/peers/ JSON files. */
#define EXTDISPLAY_BROKER_MAX_PEERS 32
#define EXTDISPLAY_BROKER_PEER_ID_MAX 48 /* "locachy-peer-" + up to 32 hex + NUL */
#define EXTDISPLAY_BROKER_HOST_ID_MAX 33 /* up to 32 hex + NUL */
#define EXTDISPLAY_BROKER_HOST_NAME 65 /* a paired host's name: 1..64 printable ASCII + NUL */

/* Waiting for the sender: from the listener starting to a finished handshake. */
#ifdef EXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS
#define EXTDISPLAY_BROKER_ATTEMPT_SECONDS EXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS
#else
#define EXTDISPLAY_BROKER_ATTEMPT_SECONDS 300
#endif
/* One accepted connection must finish its handshake within this. */
#define EXTDISPLAY_BROKER_HANDSHAKE_SECONDS 20

/* Pump buffers, per direction. */
#define EXTDISPLAY_BROKER_PUMP_BUFFER (64 * 1024)

/* Encode the advertised code; 0 on success. The macOS sender decodes it. */
int extdisplay_broker_code_encode(const unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES], char *text, size_t size);

#ifndef EXTDISPLAY_BROKER_NO_OPENSSL
#include <openssl/ssl.h>

/* One persistent paired peer's PSK identity and 128-bit key. */
struct extdisplay_broker_peer_key {
    char identity[EXTDISPLAY_BROKER_PEER_ID_MAX];
    unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES];
};

/* The key of the current attempt (plus any long-term paired peers), held by
 * the server context (app data). Zero-initialized structs remain valid. */
struct extdisplay_broker_key {
    unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES];
    int set;
    struct extdisplay_broker_peer_key peers[EXTDISPLAY_BROKER_MAX_PEERS];
    int peer_count;
};

/* Library setup without the system openssl.cnf, so the profile is exactly
 * the one below whatever the distribution configures. */
int extdisplay_broker_tls_init(void);
/* A server context for exactly the cable profile; key stays owned by the
 * caller and must outlive the context. NULL on any failure. */
SSL_CTX *extdisplay_broker_tls_context(struct extdisplay_broker_key *key);
/* Server handshake on a connected non-blocking socket, bounded by the
 * monotonic deadline in milliseconds. 0 when the handshake finished and the
 * negotiated version, suite, ALPN and identity are the profile's. */
int extdisplay_broker_tls_accept(SSL *ssl, int fd, long long deadline_ms);
/* Bytes both ways between the TLS session and the plaintext stream until
 * either side ends, or stop (-1: none) becomes readable or hangs up, which
 * sends close_notify; bounded buffers. 0 on an orderly end.
 * When detail is non-NULL and detail_size > 0, records a short ASCII reason
 * describing why the pump ended. */
int extdisplay_broker_pump(SSL *ssl, int tcp, int plain, int stop, char *detail, size_t detail_size);
#endif

#endif
