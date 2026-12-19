/* Extended-display pairing by an 8-digit code: SPAKE2+ (RFC 9383, Botan's C
 * FFI), the sealed boxes after it (HKDF-SHA256, ChaCha20-Poly1305 on OpenSSL)
 * and the credential it hands over (tools/EXTDISPLAY.md). One implementation
 * for the broker (code, registration record), the pump (verifier), the Linux
 * sender (prover) and the tests.
 *
 * Wire, on a LAN listener only: the first byte of a connection is 0x00 (a
 * u32 big-endian length, then compact JSON of at most EXTDISPLAY_PAIR_FRAME_MAX
 * bytes; lowercase hex):
 *   S->R {"type":"pair","n":NONCE,"share":SHAREP}
 *   R->S {"type":"pair-verify","share":SHAREV,"confirm":CONFIRMV}
 *        or {"type":"pair-refused","reason":"closed|stale|busy"}, then close
 *   S->R {"type":"pair-confirm","confirm":CONFIRMP,"box":BOX({"name":N})}
 *   R->S {"type":"pair-done","box":BOX({"result":"paired",CREDENTIAL}
 *        or {"result":"declined"})}, then close
 * A box is hex(ciphertext || tag) under the sender's (c2s) or receiver's (s2c)
 * key, with the frame's type as associated data. The credential fields
 * (host, peer, psk, name) are also those of the held-phase {"type":"remembered"}. */
#ifndef LOCACHY_EXTDISPLAY_PAIR_H
#define LOCACHY_EXTDISPLAY_PAIR_H

#include <stddef.h>
#include <sys/types.h>

#include "extdisplay-broker-protocol.h"

#define EXTDISPLAY_PAIR_DIGITS 8
#define EXTDISPLAY_PAIR_SECONDS 120 /* a window is open this long */
#define EXTDISPLAY_PAIR_ATTEMPTS 5  /* wrong codes per window */
#define EXTDISPLAY_PAIR_RECORD_MAX 160

#define EXTDISPLAY_PAIR_SUITE "P256-SHA256"
#define EXTDISPLAY_PAIR_LABEL "locachy-extdisplay-pair-v1"
#define EXTDISPLAY_PAIR_BOTAN_API 20260811u /* Botan 3.13, the first FFI with SPAKE2+ */
#define EXTDISPLAY_PAIR_SHARE_BYTES 65      /* an uncompressed P-256 point */
#define EXTDISPLAY_PAIR_CONFIRM_BYTES 32    /* HMAC-SHA256 */
#define EXTDISPLAY_PAIR_SECRET_MAX 128      /* w0 || w1 */
#define EXTDISPLAY_PAIR_KEY_BYTES 32        /* a box key */
#define EXTDISPLAY_PAIR_TAG_BYTES 16        /* Poly1305 */
#define EXTDISPLAY_PAIR_BOX_MAX 384         /* box plaintext */
#define EXTDISPLAY_PAIR_FRAME_MAX 1024      /* JSON bytes after the length */
#define EXTDISPLAY_PAIR_FRAME_BYTE 0x00     /* a pairing connection's first byte; TLS's is 0x16 */
#define EXTDISPLAY_PAIR_ID_MIN 16           /* host and peer IDs: 16..32 lowercase hex */
#define EXTDISPLAY_PAIR_ID_MAX 32
#define EXTDISPLAY_PAIR_TXT "pair=1"        /* the LAN TXT item while a window is open */

/* NULL when Botan's SPAKE2+ is usable (checked once, before any sandbox),
 * else the reason. Every other operation calls it first; it also keeps
 * Botan's Argon2id on the calling thread (BOTAN_THREAD_POOL_SIZE=none unless
 * the environment sets it), since every user of this file forks. */
const char *extdisplay_pair_init(void);

/* A new code: 8 decimal digits, uniform from the OS RNG. 0 ok. */
int extdisplay_pair_code(char code[EXTDISPLAY_PAIR_DIGITS + 1]);
/* A typed code, with or without spaces, into the 8 digits. 0 ok. */
int extdisplay_pair_code_parse(const char *text, char code[EXTDISPLAY_PAIR_DIGITS + 1]);
/* The prover secret (Argon2id 64 MiB/3/4 inside Botan; salt = the offer
 * nonce). Returns its length, or -1. Password-equivalent: cleanse it. */
int extdisplay_pair_secret(const char *code, const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                           unsigned char *secret, size_t size);
/* The verifier's registration record (w0 || L) for code under nonce.
 * Returns its length, or -1. */
int extdisplay_pair_record(const char *code, const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                           unsigned char *record, size_t size);

/* One side of one exchange. Call extdisplay_pair_end in every case. */
struct extdisplay_pair_session {
    void *spake; /* the Botan prover or verifier */
    int prover, confirmed;
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES];
    unsigned char keys[2][EXTDISPLAY_PAIR_KEY_BYTES]; /* c2s, s2c once confirmed */
};
/* First step of either side. Prover: key is its secret, share is unused, and
 * message receives shareP (EXTDISPLAY_PAIR_SHARE_BYTES). Verifier: key is the
 * registration record, share is the received shareP, and message receives
 * shareV || confirmV (SHARE + CONFIRM bytes). 0 ok, -1 refused or failed. */
int extdisplay_pair_start(struct extdisplay_pair_session *s, int prover, const unsigned char *key, size_t key_len,
                          const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                          const unsigned char share[EXTDISPLAY_PAIR_SHARE_BYTES], unsigned char *message);
/* Verifier: confirmP in. 0 confirmed (box keys set), 1 wrong code, -1 failed. */
int extdisplay_pair_verifier_finish(struct extdisplay_pair_session *v,
                                    const unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES]);
/* Prover: shareV || confirmV in, confirmP out. 0 confirmed, 1 wrong code, -1 failed. */
int extdisplay_pair_prover_finish(struct extdisplay_pair_session *p,
                                  const unsigned char reply[EXTDISPLAY_PAIR_SHARE_BYTES + EXTDISPLAY_PAIR_CONFIRM_BYTES],
                                  unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES]);
void extdisplay_pair_end(struct extdisplay_pair_session *s);
/* Seal plain (JSON) with this side's key, associated data type, into hex.
 * Returns the hex length or -1. */
int extdisplay_pair_seal(const struct extdisplay_pair_session *s, const char *type, const char *plain,
                         char *hex, size_t size);
/* Open the peer's box into plain (NUL-terminated). Returns its length or -1. */
int extdisplay_pair_open(const struct extdisplay_pair_session *s, const char *type, const char *hex,
                         char *plain, size_t size);

struct json_object;
/* A strict JSON object with a string "type" (equal to type unless NULL) and
 * exactly members members (any number when 0). Owned, or NULL. */
struct json_object *extdisplay_pair_parse(const void *payload, size_t len, const char *type, int members);
/* obj[key] as exactly len bytes of lowercase hex. 0 ok. */
int extdisplay_pair_hex(struct json_object *obj, const char *key, unsigned char *out, size_t len);
/* text as a JSON string literal. 0 ok. */
int extdisplay_pair_quote(const char *text, char *out, size_t size);
/* 1 when name is min..64 printable ASCII characters. */
int extdisplay_pair_name_valid(const char *name, size_t min);
/* A u32 big-endian length, then the formatted JSON. size includes the
 * length; returns the frame's whole length or -1. */
ssize_t extdisplay_pair_frame(void *out, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));

/* What pairing or remembering hands to a sender. */
struct extdisplay_pair_credential {
    char host[EXTDISPLAY_PAIR_ID_MAX + 1], peer[EXTDISPLAY_PAIR_ID_MAX + 1];
    char psk[2 * EXTDISPLAY_BROKER_KEY_BYTES + 1], name[EXTDISPLAY_BROKER_HOST_NAME];
};
/* "HOSTID PEERID PSKHEX NAME" (a broker line's arguments). 0 ok. */
int extdisplay_pair_credential_line(const char *text, struct extdisplay_pair_credential *c);
/* {LEAD,"host":..,"peer":..,"psk":..,"name":..}; lead is one JSON member,
 * e.g. "\"type\":\"remembered\"". Returns the length or -1. */
int extdisplay_pair_credential_json(const char *lead, const struct extdisplay_pair_credential *c, char *out, size_t size);
/* The four fields of such an object, which has exactly them and its lead
 * member; the PSK is cleansed in obj. 0 ok. */
int extdisplay_pair_credential_parse(struct json_object *obj, struct extdisplay_pair_credential *c);

#endif
