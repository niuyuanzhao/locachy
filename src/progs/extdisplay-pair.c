/* extdisplay-pair.c: pairing by an 8-digit code (extdisplay-pair.h). */
#include <arpa/inet.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <botan/ffi.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>

#include "config.h"
#include "extdisplay-pair.h"
#include "json-helpers.h"

#define REPLY_BYTES (EXTDISPLAY_PAIR_SHARE_BYTES + EXTDISPLAY_PAIR_CONFIRM_BYTES)
#define CONTEXT_BYTES (sizeof EXTDISPLAY_PAIR_LABEL - 1 + EXTDISPLAY_BROKER_NONCE_BYTES)

static const char lower_hex[] = "0123456789abcdef";
static botan_spake2p_params_t params;
static botan_rng_t rng;

const char *extdisplay_pair_init(void)
{
    size_t share = 0, confirm = 0;
    if (params && rng) return NULL;
    /* Argon2id's 4 lanes would start Botan's process-wide worker pool (2-16
     * threads, read once from this variable). Every user of this file forks
     * (the broker its pump, under the pump's address-space limit), so the
     * lanes run on the calling thread unless the environment says otherwise. */
    if (setenv("BOTAN_THREAD_POOL_SIZE", "none", 0) < 0) return "cannot configure Botan's thread pool";
    if (botan_ffi_supports_api(EXTDISPLAY_PAIR_BOTAN_API) != 0)
        return "the installed Botan library lacks the 3.13 FFI (SPAKE2+)";
    if (!params && botan_spake2p_params_init(&params, EXTDISPLAY_PAIR_SUITE) != 0) {
        params = NULL;
        return "Botan cannot set up SPAKE2+ " EXTDISPLAY_PAIR_SUITE;
    }
    if (botan_spake2p_params_share_size(params, &share) != 0 || share != EXTDISPLAY_PAIR_SHARE_BYTES ||
        botan_spake2p_params_confirmation_size(params, &confirm) != 0 || confirm != EXTDISPLAY_PAIR_CONFIRM_BYTES) {
        botan_spake2p_params_destroy(params);
        params = NULL;
        return "Botan's SPAKE2+ message sizes differ from the pairing protocol's";
    }
    if (botan_rng_init(&rng, "system") != 0) {
        rng = NULL;
        return "Botan cannot use the system random number generator";
    }
    return NULL;
}

int extdisplay_pair_code(char code[EXTDISPLAY_PAIR_DIGITS + 1])
{
    uint32_t limit = 1;
    for (int i = 0; i < EXTDISPLAY_PAIR_DIGITS; i++) limit *= 10;
    /* arc4random_uniform rejects the biased tail of getrandom's output. */
    snprintf(code, EXTDISPLAY_PAIR_DIGITS + 1, "%0*u", EXTDISPLAY_PAIR_DIGITS, (unsigned)arc4random_uniform(limit));
    return 0;
}

int extdisplay_pair_code_parse(const char *text, char code[EXTDISPLAY_PAIR_DIGITS + 1])
{
    size_t n = 0;
    for (; text && *text; text++) {
        if (*text == ' ') continue;
        if (*text < '0' || *text > '9' || n == EXTDISPLAY_PAIR_DIGITS) break;
        code[n++] = *text;
    }
    code[n] = 0;
    if (text && !*text && n == EXTDISPLAY_PAIR_DIGITS) return 0;
    OPENSSL_cleanse(code, EXTDISPLAY_PAIR_DIGITS + 1);
    return -1;
}

/* Botan hands every variable-length output to a view callback. */
struct view { unsigned char *data; size_t size, len; };

static int take(botan_view_ctx ctx, const uint8_t *data, size_t len)
{
    struct view *v = ctx;
    if (len > v->size) return BOTAN_FFI_ERROR_INSUFFICIENT_BUFFER_SPACE;
    memcpy(v->data, data, len);
    v->len = len;
    return BOTAN_FFI_SUCCESS;
}

int extdisplay_pair_secret(const char *code, const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                           unsigned char *secret, size_t size)
{
    struct view out = { secret, size, 0 };
    if (extdisplay_pair_init() || !code || strlen(code) != EXTDISPLAY_PAIR_DIGITS ||
        strspn(code, "0123456789") != EXTDISPLAY_PAIR_DIGITS) return -1;
    /* Empty prover and verifier identities. */
    return botan_spake2p_derive_secret(params, code, NULL, 0, NULL, 0, nonce, EXTDISPLAY_BROKER_NONCE_BYTES,
                                       &out, take) == 0 && out.len ? (int)out.len : -1;
}

int extdisplay_pair_record(const char *code, const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                           unsigned char *record, size_t size)
{
    unsigned char secret[EXTDISPLAY_PAIR_SECRET_MAX];
    struct view out = { record, size, 0 };
    int n = extdisplay_pair_secret(code, nonce, secret, sizeof secret);
    int ok = n > 0 && botan_spake2p_registration_record(params, rng, secret, (size_t)n, &out, take) == 0 && out.len;
    OPENSSL_cleanse(secret, sizeof secret);
    return ok ? (int)out.len : -1;
}

/* Context: the label, then the nonce of the offer that carried pair=1. */
static void session_begin(struct extdisplay_pair_session *s, int prover, const unsigned char *nonce,
                          unsigned char context[CONTEXT_BYTES])
{
    *s = (struct extdisplay_pair_session){ .prover = prover };
    memcpy(s->nonce, nonce, sizeof s->nonce);
    memcpy(context, EXTDISPLAY_PAIR_LABEL, sizeof EXTDISPLAY_PAIR_LABEL - 1);
    memcpy(context + sizeof EXTDISPLAY_PAIR_LABEL - 1, nonce, EXTDISPLAY_BROKER_NONCE_BYTES);
}

int extdisplay_pair_start(struct extdisplay_pair_session *s, int prover, const unsigned char *key, size_t key_len,
                          const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES],
                          const unsigned char share[EXTDISPLAY_PAIR_SHARE_BYTES], unsigned char *message)
{
    unsigned char context[CONTEXT_BYTES];
    size_t want = prover ? EXTDISPLAY_PAIR_SHARE_BYTES : REPLY_BYTES;
    struct view out = { message, want, 0 };
    int r = -1;
    session_begin(s, prover, nonce, context);
    if (extdisplay_pair_init()) return -1;
    if (prover) {
        botan_spake2p_prover_t p = NULL;
        if (botan_spake2p_prover_init(&p, params, key, key_len, NULL, 0, NULL, 0, context, sizeof context) != 0) return -1;
        s->spake = p;
        r = botan_spake2p_prover_generate_message(p, rng, &out, take);
    } else if (share) {
        botan_spake2p_verifier_t v = NULL;
        if (botan_spake2p_verifier_init(&v, params, key, key_len, NULL, 0, NULL, 0, context, sizeof context) != 0) return -1;
        s->spake = v;
        r = botan_spake2p_verifier_process_message(v, rng, share, EXTDISPLAY_PAIR_SHARE_BYTES, &out, take);
    }
    return r == 0 && out.len == want ? 0 : -1;
}

/* HKDF-SHA256(ikm = K_shared, salt = nonce, info = label + direction, L = 32). */
static int box_key(const unsigned char *shared, size_t len, const unsigned char *nonce, const char *direction,
                   unsigned char key[EXTDISPLAY_PAIR_KEY_BYTES])
{
    char info[sizeof EXTDISPLAY_PAIR_LABEL + 4];
    snprintf(info, sizeof info, "%s %s", EXTDISPLAY_PAIR_LABEL, direction);
    EVP_KDF *kdf = EVP_KDF_fetch(NULL, "HKDF", NULL);
    EVP_KDF_CTX *ctx = kdf ? EVP_KDF_CTX_new(kdf) : NULL;
    EVP_KDF_free(kdf);
    const OSSL_PARAM settings[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, (char *)"SHA256", 0),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, (void *)shared, len),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, (void *)nonce, EXTDISPLAY_BROKER_NONCE_BYTES),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, info, strlen(info)),
        OSSL_PARAM_construct_end(),
    };
    int ok = ctx && EVP_KDF_derive(ctx, key, EXTDISPLAY_PAIR_KEY_BYTES, settings) == 1;
    EVP_KDF_CTX_free(ctx);
    return ok ? 0 : -1;
}

/* After a key confirmation: BAD_MAC is a wrong code; then the box keys. */
static int confirmed(struct extdisplay_pair_session *s, int result)
{
    unsigned char shared[64];
    struct view out = { shared, sizeof shared, 0 };
    if (result == BOTAN_FFI_ERROR_BAD_MAC) return 1;
    int ok = result == 0 &&
             (s->prover ? botan_spake2p_prover_shared_secret(s->spake, &out, take)
                        : botan_spake2p_verifier_shared_secret(s->spake, &out, take)) == 0 && out.len &&
             box_key(shared, out.len, s->nonce, "c2s", s->keys[0]) == 0 &&
             box_key(shared, out.len, s->nonce, "s2c", s->keys[1]) == 0;
    OPENSSL_cleanse(shared, sizeof shared);
    s->confirmed = ok;
    return ok ? 0 : -1;
}

int extdisplay_pair_verifier_finish(struct extdisplay_pair_session *v,
                                    const unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES])
{
    if (!v->spake || v->prover || v->confirmed) return -1;
    return confirmed(v, botan_spake2p_verifier_verify_confirmation(v->spake, confirm, EXTDISPLAY_PAIR_CONFIRM_BYTES));
}

int extdisplay_pair_prover_finish(struct extdisplay_pair_session *p, const unsigned char reply[REPLY_BYTES],
                                  unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES])
{
    struct view out = { confirm, EXTDISPLAY_PAIR_CONFIRM_BYTES, 0 };
    if (!p->spake || !p->prover || p->confirmed) return -1;
    int r = botan_spake2p_prover_process_message(p->spake, rng, reply, REPLY_BYTES, &out, take);
    return confirmed(p, r == 0 && out.len != EXTDISPLAY_PAIR_CONFIRM_BYTES ? BOTAN_FFI_ERROR_INVALID_INPUT : r);
}

void extdisplay_pair_end(struct extdisplay_pair_session *s)
{
    if (s->spake) (void)(s->prover ? botan_spake2p_prover_destroy(s->spake) : botan_spake2p_verifier_destroy(s->spake));
    OPENSSL_cleanse(s, sizeof *s);
}

/* ChaCha20-Poly1305 (RFC 8439) with an all-zero nonce: each key seals exactly
 * one message. Sealing appends the tag; opening takes it from the end. */
static int aead(int seal, const unsigned char key[EXTDISPLAY_PAIR_KEY_BYTES], const char *aad,
                const unsigned char *in, size_t len, unsigned char *out)
{
    static const unsigned char nonce[12];
    size_t text = seal ? len : len - EXTDISPLAY_PAIR_TAG_BYTES;
    int n = 0, last = 0;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int ok = c && EVP_CipherInit_ex2(c, EVP_chacha20_poly1305(), key, nonce, seal, NULL) == 1 &&
             EVP_CipherUpdate(c, NULL, &n, (const unsigned char *)aad, (int)strlen(aad)) == 1 &&
             EVP_CipherUpdate(c, out, &n, in, (int)text) == 1 &&
             (seal || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, EXTDISPLAY_PAIR_TAG_BYTES, (void *)(in + text)) == 1) &&
             EVP_CipherFinal_ex(c, out + n, &last) == 1 &&
             (!seal || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_GET_TAG, EXTDISPLAY_PAIR_TAG_BYTES, out + text) == 1);
    EVP_CIPHER_CTX_free(c);
    return ok ? 0 : -1;
}

int extdisplay_pair_seal(const struct extdisplay_pair_session *s, const char *type, const char *plain,
                         char *hex, size_t size)
{
    unsigned char box[EXTDISPLAY_PAIR_BOX_MAX + EXTDISPLAY_PAIR_TAG_BYTES];
    size_t len = strlen(plain), total = len + EXTDISPLAY_PAIR_TAG_BYTES;
    /* The sender seals c2s, the receiver s2c. */
    if (!s->confirmed || !len || len > EXTDISPLAY_PAIR_BOX_MAX || size <= 2 * total ||
        aead(1, s->keys[!s->prover], type, (const unsigned char *)plain, len, box) < 0) return -1;
    base_hex_encode(box, total, hex);
    return (int)(2 * total);
}

int extdisplay_pair_open(const struct extdisplay_pair_session *s, const char *type, const char *hex,
                         char *plain, size_t size)
{
    unsigned char box[EXTDISPLAY_PAIR_BOX_MAX + EXTDISPLAY_PAIR_TAG_BYTES];
    size_t n = hex ? strlen(hex) : 0, total = n / 2;
    if (!s->confirmed || n % 2 || total <= EXTDISPLAY_PAIR_TAG_BYTES || total > sizeof box ||
        total - EXTDISPLAY_PAIR_TAG_BYTES >= size || strspn(hex, lower_hex) != n ||
        base_hex_decode(hex, box, total) < 0 ||
        aead(0, s->keys[s->prover], type, box, total, (unsigned char *)plain) < 0) return -1;
    size_t len = total - EXTDISPLAY_PAIR_TAG_BYTES;
    plain[len] = 0;
    if (memchr(plain, 0, len)) {
        OPENSSL_cleanse(plain, len);
        return -1;
    }
    return (int)len;
}

struct json_object *extdisplay_pair_parse(const void *payload, size_t len, const char *type, int members)
{
    struct json_object *o = payload && len && !memchr(payload, 0, len) ? jobj_parse_strict(payload, len, 4, 1) : NULL;
    const char *t = jobj_str_strict(o, "type");
    if (t && (!type || !strcmp(t, type)) && (!members || json_object_object_length(o) == members)) return o;
    json_object_put(o);
    return NULL;
}

int extdisplay_pair_hex(struct json_object *obj, const char *key, unsigned char *out, size_t len)
{
    const char *hex = jobj_str_strict(obj, key);
    return hex && strlen(hex) == 2 * len && strspn(hex, lower_hex) == 2 * len && base_hex_decode(hex, out, len) == 0
           ? 0 : -1;
}

int extdisplay_pair_quote(const char *text, char *out, size_t size)
{
    struct json_object *s = json_object_new_string(text);
    const char *quoted = s ? json_object_to_json_string_ext(s, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE) : NULL;
    int ok = quoted && strlen(quoted) < size;
    if (ok) strcpy(out, quoted);
    json_object_put(s);
    return ok ? 0 : -1;
}

int extdisplay_pair_name_valid(const char *name, size_t min)
{
    size_t n = name ? strlen(name) : 0;
    if (n < min || n >= EXTDISPLAY_BROKER_HOST_NAME) return 0;
    for (size_t i = 0; i < n; i++)
        if (name[i] < 0x20 || name[i] > 0x7e) return 0;
    return 1;
}

ssize_t extdisplay_pair_frame(void *out, size_t size, const char *format, ...)
{
    unsigned char *frame = out;
    va_list ap;
    if (size <= sizeof(uint32_t)) return -1;
    va_start(ap, format);
    int n = vsnprintf((char *)frame + sizeof(uint32_t), size - sizeof(uint32_t), format, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= size - sizeof(uint32_t)) return -1;
    const uint32_t length = htonl((uint32_t)n);
    memcpy(frame, &length, sizeof length);
    return (ssize_t)(sizeof length + (size_t)n);
}

static int hex_id(const char *text, size_t min, size_t max)
{
    size_t n = strlen(text);
    return n >= min && n <= max && strspn(text, lower_hex) == n;
}

static int credential_valid(const struct extdisplay_pair_credential *c)
{
    return hex_id(c->host, EXTDISPLAY_PAIR_ID_MIN, EXTDISPLAY_PAIR_ID_MAX) &&
           hex_id(c->peer, EXTDISPLAY_PAIR_ID_MIN, EXTDISPLAY_PAIR_ID_MAX) &&
           hex_id(c->psk, 2 * EXTDISPLAY_BROKER_KEY_BYTES, 2 * EXTDISPLAY_BROKER_KEY_BYTES) &&
           extdisplay_pair_name_valid(c->name, 1);
}

int extdisplay_pair_credential_line(const char *text, struct extdisplay_pair_credential *c)
{
    struct { char *field; size_t size; } words[] = {
        { c->host, sizeof c->host }, { c->peer, sizeof c->peer }, { c->psk, sizeof c->psk }, { c->name, sizeof c->name },
    };
    *c = (struct extdisplay_pair_credential){ 0 };
    for (size_t i = 0; text && i < sizeof words / sizeof *words; i++) {
        /* The name, last, is the rest of the line. */
        size_t n = i + 1 < sizeof words / sizeof *words ? strcspn(text, " ") : strlen(text);
        if (n >= words[i].size || (i + 1 < sizeof words / sizeof *words && text[n] != ' ')) break;
        memcpy(words[i].field, text, n);
        text += n + (text[n] == ' ');
        if (i + 1 == sizeof words / sizeof *words && credential_valid(c)) return 0;
    }
    OPENSSL_cleanse(c, sizeof *c);
    return -1;
}

int extdisplay_pair_credential_json(const char *lead, const struct extdisplay_pair_credential *c, char *out, size_t size)
{
    char name[2 * EXTDISPLAY_BROKER_HOST_NAME + 2];
    if (!credential_valid(c) || extdisplay_pair_quote(c->name, name, sizeof name) < 0) return -1;
    int n = snprintf(out, size, "{%s,\"host\":\"%s\",\"peer\":\"%s\",\"psk\":\"%s\",\"name\":%s}",
                     lead, c->host, c->peer, c->psk, name);
    if (n > 0 && (size_t)n < size) return n;
    OPENSSL_cleanse(out, size);
    return -1;
}

int extdisplay_pair_credential_parse(struct json_object *obj, struct extdisplay_pair_credential *c)
{
    const struct { const char *key; char *field; size_t size; } fields[] = {
        { "host", c->host, sizeof c->host }, { "peer", c->peer, sizeof c->peer },
        { "psk", c->psk, sizeof c->psk }, { "name", c->name, sizeof c->name },
    };
    int ok = json_object_is_type(obj, json_type_object) &&
             json_object_object_length(obj) == 1 + (int)(sizeof fields / sizeof *fields);
    *c = (struct extdisplay_pair_credential){ 0 };
    for (size_t i = 0; i < sizeof fields / sizeof *fields; i++) {
        const char *value = jobj_str_strict(obj, fields[i].key);
        if (!value || strlen(value) >= fields[i].size) ok = 0;
        else strcpy(fields[i].field, value);
    }
    struct json_object *psk = jobj_get(obj, "psk");
    if (psk && json_object_is_type(psk, json_type_string))
        OPENSSL_cleanse((void *)json_object_get_string(psk), (size_t)json_object_get_string_len(psk));
    if (ok && credential_valid(c)) return 0;
    OPENSSL_cleanse(c, sizeof *c);
    return -1;
}
