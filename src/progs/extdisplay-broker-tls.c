/* extdisplay-broker-tls.c: the parts of the extended-display broker that need no
 * namespace (extdisplay-broker-protocol.h): the session code, TLS profile
 * and nonblocking handshake on OpenSSL.
 * Shared by the broker, sender and tests. */
#include <errno.h>
#include <poll.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>

#include "config.h"
#include "extdisplay-broker-protocol.h"
#include "file-io.h"

static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

int extdisplay_broker_code_encode(const unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES], char *text, size_t size)
{
    if (!key || !text || size < EXTDISPLAY_BROKER_CODE_TEXT) return -1;
    /* Read a five-bit window, zero-padding the last two bits. */
    unsigned word;
    for (unsigned i = 0; i < EXTDISPLAY_BROKER_CODE_SYMBOLS; i++) {
        unsigned bit = 5 * i, byte = bit / 8;
        word = (unsigned)key[byte] << 8;
        if (byte + 1 < EXTDISPLAY_BROKER_KEY_BYTES) word |= key[byte + 1];
        if (i && !(i % EXTDISPLAY_BROKER_CODE_GROUP)) *text++ = '-';
        *text++ = alphabet[(word >> (11 - bit % 8)) & 31];
    }
    *text = 0;
    OPENSSL_cleanse(&word, sizeof word);
    return 0;
}

int extdisplay_broker_tls_init(void) { return OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, NULL) == 1 ? 0 : -1; }

static int hmac_nonce(const unsigned char *key, const unsigned char *nonce, const char *label,
                      unsigned char *out, size_t out_len)
{
    unsigned char message[sizeof EXTDISPLAY_BROKER_IDENTITY_LABEL - 1 + EXTDISPLAY_BROKER_NONCE_BYTES];
    unsigned char digest[SHA256_DIGEST_LENGTH];
    size_t len = strlen(label);
    memcpy(message, label, len);
    memcpy(message + len, nonce, EXTDISPLAY_BROKER_NONCE_BYTES);
    int ok = EVP_Q_mac(NULL, "HMAC", NULL, "SHA256", NULL, key, EXTDISPLAY_BROKER_KEY_BYTES,
                       message, len + EXTDISPLAY_BROKER_NONCE_BYTES, digest, sizeof digest, NULL) != NULL;
    if (ok) memcpy(out, digest, out_len);
    OPENSSL_cleanse(digest, sizeof digest);
    return ok ? 0 : -1;
}

int extdisplay_broker_identity(const unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES],
                               const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                               char out[EXTDISPLAY_BROKER_IDENTITY_LEN + 1])
{
    unsigned char mac[EXTDISPLAY_BROKER_NONCE_BYTES];
    if (hmac_nonce(psk, nonce, EXTDISPLAY_BROKER_IDENTITY_LABEL, mac, sizeof mac) < 0) return -1;
    out[0] = 'p';
    base_hex_encode(nonce, EXTDISPLAY_BROKER_NONCE_BYTES, out + 1);
    base_hex_encode(mac, sizeof mac, out + 1 + 2 * EXTDISPLAY_BROKER_NONCE_BYTES);
    return 0;
}

int extdisplay_broker_tag(const unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES],
                          const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                          unsigned char out[EXTDISPLAY_BROKER_TAG_BYTES])
{
    return hmac_nonce(psk, nonce, EXTDISPLAY_BROKER_TAG_LABEL, out, EXTDISPLAY_BROKER_TAG_BYTES);
}

int extdisplay_broker_match_identity(const struct extdisplay_broker_key *key, const char *identity)
{
    if (!key || !identity) return EXTDISPLAY_BROKER_NO_MATCH;
    if (key->set && !strcmp(identity, EXTDISPLAY_BROKER_SESSION_IDENTITY)) return EXTDISPLAY_BROKER_SESSION;
    if (*identity != 'p' || strlen(identity) != EXTDISPLAY_BROKER_IDENTITY_LEN ||
        strspn(identity + 1, "0123456789abcdef") != EXTDISPLAY_BROKER_IDENTITY_LEN - 1 || key->peer_count < 0 ||
        key->peer_count > EXTDISPLAY_BROKER_MAX_PEERS) return EXTDISPLAY_BROKER_NO_MATCH;
    unsigned char decoded[2 * EXTDISPLAY_BROKER_NONCE_BYTES], mac[EXTDISPLAY_BROKER_NONCE_BYTES];
    if (base_hex_decode(identity + 1, decoded, sizeof decoded) < 0) return EXTDISPLAY_BROKER_NO_MATCH;
    /* Visit every peer and select the first match without branching on it. */
    int peer = EXTDISPLAY_BROKER_NO_MATCH;
    for (int i = key->peer_count; i-- > 0;) {
        if (hmac_nonce(key->peers[i], decoded, EXTDISPLAY_BROKER_IDENTITY_LABEL, mac, sizeof mac) < 0)
            return EXTDISPLAY_BROKER_NO_MATCH;
        int mask = -(CRYPTO_memcmp(decoded + EXTDISPLAY_BROKER_NONCE_BYTES, mac, sizeof mac) == 0);
        peer = (peer & ~mask) | (i & mask);
    }
    return peer;
}

/* OpenSSL's PSK callback takes a C string and can lose a NUL suffix. Read
 * the actual length from the TLS 1.2 ClientKeyExchange handshake message. */
static void handshake_message(int outgoing, int version, int type, const void *buf, size_t len, SSL *ssl, void *arg)
{
    struct extdisplay_broker_handshake *match = SSL_get_app_data(ssl);
    const unsigned char *p = buf;
    (void)version; (void)arg;
    if (match && !outgoing && type == SSL3_RT_HANDSHAKE && len >= SSL3_HM_HEADER_LENGTH + 2 &&
        p[0] == SSL3_MT_CLIENT_KEY_EXCHANGE) {
        p += SSL3_HM_HEADER_LENGTH;
        match->wire_len = ((size_t)p[0] << 8) | p[1];
    }
}

static unsigned int psk_server(SSL *ssl, const char *identity, unsigned char *psk, unsigned int max)
{
    struct extdisplay_broker_handshake *match = SSL_get_app_data(ssl);
    const struct extdisplay_broker_key *key = SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl));
    if (!match || !identity || strlen(identity) != match->wire_len || max < EXTDISPLAY_BROKER_KEY_BYTES ||
        (match->peer = extdisplay_broker_match_identity(key, identity)) == EXTDISPLAY_BROKER_NO_MATCH) return 0;
    memcpy(psk, match->peer == EXTDISPLAY_BROKER_SESSION ? key->key : key->peers[match->peer], EXTDISPLAY_BROKER_KEY_BYTES);
    return EXTDISPLAY_BROKER_KEY_BYTES;
}

/* A ClientHello without ALPN never reaches the select callback below. */
static int client_hello(SSL *ssl, int *alert, void *arg)
{
    (void)arg;
    if (!SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_application_layer_protocol_negotiation, NULL, NULL)) {
        *alert = SSL_AD_NO_APPLICATION_PROTOCOL;
        return SSL_CLIENT_HELLO_ERROR;
    }
    return SSL_CLIENT_HELLO_SUCCESS;
}

static const struct { unsigned char len, name[sizeof EXTDISPLAY_BROKER_ALPN]; } alpn = {
    sizeof EXTDISPLAY_BROKER_ALPN - 1, EXTDISPLAY_BROKER_ALPN
};

static int alpn_select(SSL *ssl, const unsigned char **out, unsigned char *outlen, const unsigned char *in,
                       unsigned int inlen, void *arg)
{
    unsigned char *selected;
    (void)ssl; (void)arg;
    if (SSL_select_next_proto(&selected, outlen, (const unsigned char *)&alpn, sizeof alpn - 1, in, inlen) !=
        OPENSSL_NPN_NEGOTIATED) return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}

SSL_CTX *extdisplay_broker_tls_context(struct extdisplay_broker_key *key, SSL_psk_client_cb_func callback)
{
    if (!!key == !!callback) return NULL;
    SSL_CTX *ctx = SSL_CTX_new(key ? TLS_server_method() : TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_security_level(ctx, 2); /* 128-bit security with either group. */
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    if (!SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) || !SSL_CTX_set_max_proto_version(ctx, TLS1_2_VERSION) ||
        !SSL_CTX_set_num_tickets(ctx, 0) || !SSL_CTX_set1_groups_list(ctx, EXTDISPLAY_BROKER_GROUPS) ||
        !SSL_CTX_set_ciphersuites(ctx, "") || !SSL_CTX_set_cipher_list(ctx, EXTDISPLAY_BROKER_CIPHER)) goto fail;
    STACK_OF(SSL_CIPHER) *ciphers = SSL_CTX_get_ciphers(ctx);
    if (!ciphers || sk_SSL_CIPHER_num(ciphers) != 1 ||
        SSL_CIPHER_get_protocol_id(sk_SSL_CIPHER_value(ciphers, 0)) != EXTDISPLAY_BROKER_CIPHER_ID) goto fail;
    if (key) {
        if (!SSL_CTX_set_app_data(ctx, key)) goto fail;
        SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE);
        SSL_CTX_set_psk_server_callback(ctx, psk_server);
        SSL_CTX_set_client_hello_cb(ctx, client_hello, NULL);
        SSL_CTX_set_alpn_select_cb(ctx, alpn_select, NULL);
    } else {
        if (SSL_CTX_set_alpn_protos(ctx, (const unsigned char *)&alpn, sizeof alpn - 1)) goto fail;
        SSL_CTX_set_psk_client_callback(ctx, callback);
    }
    return ctx;
fail:
    SSL_CTX_free(ctx);
    return NULL;
}

int extdisplay_broker_tls_check(SSL *ssl)
{
    const SSL_CIPHER *cipher = SSL_get_current_cipher(ssl);
    const unsigned char *selected = NULL;
    unsigned int len = 0;
    SSL_get0_alpn_selected(ssl, &selected, &len);
    return SSL_is_init_finished(ssl) && SSL_version(ssl) == TLS1_2_VERSION && cipher &&
           SSL_CIPHER_get_protocol_id(cipher) == EXTDISPLAY_BROKER_CIPHER_ID && !SSL_session_reused(ssl) &&
           !SSL_get0_peer_certificate(ssl) && len == sizeof EXTDISPLAY_BROKER_ALPN - 1 &&
           selected && !memcmp(selected, EXTDISPLAY_BROKER_ALPN, len) ? 0 : -1;
}

int extdisplay_broker_tls_begin(SSL *ssl, int fd, struct extdisplay_broker_handshake *match)
{
    *match = (struct extdisplay_broker_handshake){ .peer = EXTDISPLAY_BROKER_NO_MATCH };
    if (!SSL_set_fd(ssl, fd) || !SSL_set_app_data(ssl, match)) return -1;
    SSL_set_msg_callback(ssl, handshake_message);
    return 0;
}

int extdisplay_broker_tls_step(SSL *ssl, struct extdisplay_broker_handshake *match, const char **reason)
{
    ERR_clear_error();
    int r = SSL_accept(ssl);
    if (r != 1) {
        int e = SSL_get_error(ssl, r);
        if (e == SSL_ERROR_WANT_READ) return POLLIN;
        if (e == SSL_ERROR_WANT_WRITE) return POLLOUT;
        /* Error reason codes, not the queue's extra data (which could contain
         * the peer's PSK identity). */
        *reason = ERR_reason_error_string(ERR_peek_last_error());
        if (!*reason) *reason = "transport error during TLS handshake";
    } else if (match->peer == EXTDISPLAY_BROKER_NO_MATCH || extdisplay_broker_tls_check(ssl) < 0) {
        *reason = "TLS profile or authentication mismatch";
    } else {
        SSL_set_msg_callback(ssl, NULL);
        (void)SSL_set_app_data(ssl, NULL);
        return 0;
    }
    return -1;
}

int extdisplay_broker_tls_accept(SSL *ssl, int fd, long long deadline_ms, int *authenticated)
{
    struct extdisplay_broker_handshake match;
    void *saved = SSL_get_app_data(ssl);
    if (extdisplay_broker_tls_begin(ssl, fd, &match) < 0) return -1;
    const struct base_deadline deadline = { CLOCK_MONOTONIC, deadline_ms };
    const char *reason;
    int result = -1;
    for (;;) {
        int ev = extdisplay_broker_tls_step(ssl, &match, &reason), n;
        if (ev <= 0) {
            result = ev;
            if (ev == 0 && authenticated) *authenticated = match.peer;
            break;
        }
        struct pollfd p = { fd, (short)ev, 0 };
        do {
            int left = base_deadline_left_ms(deadline_ms < 0 ? NULL : &deadline);
            n = deadline_ms >= 0 && left <= 0 ? 0 : poll(&p, 1, left);
        } while (n < 0 && errno == EINTR);
        if (n <= 0 || (p.revents & POLLNVAL)) break;
    }
    SSL_set_msg_callback(ssl, NULL);
    (void)SSL_set_app_data(ssl, saved);
    return result;
}
