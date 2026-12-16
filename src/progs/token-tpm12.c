/*
 * token-tpm12.c (/usr/lib/cryptsetup/libcryptsetup-token-locachy-tpm12.so):
 * LUKS2 external token plugin (CRYPTSETUP_TOKEN_1.0) for TPM 1.2 hardware-bound
 * disk keys.
 *
 * Performs TCG TPM 1.2 OIAP + TPM_Unseal (0x00000018) directly over the TPM
 * that sealed: /dev/ and the token's tpm_device (locachy-tpm records it), or,
 * for a token without one, the first /sys/class/tpm/tpm* (by name, as
 * locachy-tpm lists them) whose tpm_version_major is 1. Uses OpenSSL libcrypto
 * (already linked by cryptsetup) for SHA-1 and HMAC-SHA1. Activate with:
 *   cryptsetup open --type luks --token-only <device> <name>
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <libcryptsetup.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "config.h"
#include "file-io.h"
#include "json-helpers.h"

#ifndef TPM12_SYSFS
#define TPM12_SYSFS "/sys/class/tpm"
#endif
#ifndef TPM12_DEV
#define TPM12_DEV "/dev"
#endif
#define TPM12_NAME_MAX 16

/* A TPM node's name as the kernel gives it: tpm and digits. */
static int tpm12_name_valid(const char *name)
{
    size_t n = name ? strlen(name) : 0;
    if (n < 4 || n > TPM12_NAME_MAX || strncmp(name, "tpm", 3) != 0) return 0;
    for (size_t i = 3; i < n; i++) {
        if (name[i] < '0' || name[i] > '9') return 0;
    }
    return 1;
}

/* The node to unseal with, into path: TPM12_DEV/recorded (the token's
 * tpm_device), or with none recorded the first TPM sysfs lists by name whose
 * tpm_version_major is 1. -EINVAL: recorded is not a TPM node's name (never
 * replaced by another TPM); -ENODEV: no TPM 1.2. */
static int tpm12_device(const char *recorded, char *path, size_t size)
{
    char best[TPM12_NAME_MAX + 1] = "";
    if (recorded) {
        if (!tpm12_name_valid(recorded)) return -EINVAL;
        memcpy(best, recorded, strlen(recorded) + 1);
    } else {
        DIR *d = opendir(TPM12_SYSFS);
        if (!d) return -ENODEV;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!tpm12_name_valid(e->d_name) || (best[0] && strcmp(e->d_name, best) >= 0)) continue;
            char version[16];
            if (base_read_attr(TPM12_SYSFS, e->d_name, "tpm_version_major", version, sizeof version) < 0)
                continue;
            version[strcspn(version, " \t")] = '\0';
            if (!strcmp(version, "1")) strcpy(best, e->d_name);
        }
        closedir(d);
        if (!best[0]) return -ENODEV;
    }
    snprintf(path, size, "%s/%s", TPM12_DEV, best);
    return 0;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    uint32_t b = htonl(v);
    memcpy(p, &b, 4);
}

static uint32_t get_be32(const uint8_t *p)
{
    uint32_t b;
    memcpy(&b, p, 4);
    return ntohl(b);
}

static int tpm12_tx(int fd, const uint8_t *req, size_t req_len, uint8_t *resp, size_t max_resp,
                    uint32_t *rc_out, size_t *body_len)
{
    if (write(fd, req, req_len) != (ssize_t)req_len) return -EIO;
    ssize_t n = read(fd, resp, max_resp);
    if (n < 10) return -EIO;
    uint32_t total = get_be32(resp + 2);
    uint32_t rc = get_be32(resp + 6);
    if (total < 10 || (size_t)n < total) return -EIO;
    *rc_out = rc;
    *body_len = total - 10;
    return 0;
}

static int tpm12_unseal(const char *dev, const uint8_t *stored, size_t stored_len, uint8_t *secret,
                        size_t max_secret, size_t *secret_len)
{
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -EAGAIN;

    /* Ensure TPM_Startup(CLEAR) was issued (0x26 = already started). */
    {
        const uint8_t sreq[] = { 0, 0xC1, 0, 0, 0, 12, 0, 0, 0, 0x99, 0, 1 };
        uint8_t sresp[64];
        uint32_t src = 0;
        size_t sblen = 0;
        tpm12_tx(fd, sreq, sizeof sreq, sresp, sizeof sresp, &src, &sblen);
    }

    uint32_t handles[2];
    uint8_t even[2][20], odd[2][20];
    int r;
    const uint8_t oiap[] = { 0, 0xC1, 0, 0, 0, 10, 0, 0, 0, 0x0A }; /* TPM_ORD_OIAP */
    uint8_t auth[128];
    for (size_t i = 0; i < 2; i++) {
        uint32_t code;
        size_t len;
        r = tpm12_tx(fd, oiap, sizeof oiap, auth, sizeof auth, &code, &len);
        if (r < 0 || code != 0 || len < 24) { close(fd); return r < 0 ? r : -EPERM; }
        handles[i] = get_be32(auth + 10);
        memcpy(even[i], auth + 14, 20);
    }
    if (RAND_bytes(odd[0], 20) != 1 || RAND_bytes(odd[1], 20) != 1) { close(fd); return -EIO; }

    /* inParamDigest = SHA1(ordinal=0x00000018 || inData=stored) */
    uint8_t ord_be[4], in_digest[20];
    put_be32(ord_be, 0x00000018);
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    if (!md) {
        close(fd);
        return -ENOMEM;
    }
    EVP_DigestInit_ex(md, EVP_sha1(), NULL);
    EVP_DigestUpdate(md, ord_be, 4);
    EVP_DigestUpdate(md, stored, stored_len);
    EVP_DigestFinal_ex(md, in_digest, NULL);
    EVP_MD_CTX_free(md);

    size_t req_len = 14 + stored_len + 2 * 45;
    uint8_t *req = malloc(req_len);
    if (!req) {
        close(fd);
        return -ENOMEM;
    }
    req[0] = 0; req[1] = 0xC3; /* TPM_TAG_RQU_AUTH2_COMMAND */
    put_be32(req + 2, (uint32_t)req_len);
    put_be32(req + 6, 0x00000018); /* TPM_ORD_Unseal */
    put_be32(req + 10, 0x40000000); /* TPM_KH_SRK */
    memcpy(req + 14, stored, stored_len);

    for (size_t i = 0; i < 2; i++) {
        uint8_t *trailer = req + 14 + stored_len + i * 45;
        put_be32(trailer, handles[i]);
        memcpy(trailer + 4, odd[i], 20);
        trailer[24] = 0x00;
        static const uint8_t zero_key[20];
        uint8_t msg[61];
        memcpy(msg, in_digest, 20);
        memcpy(msg + 20, even[i], 20);
        memcpy(msg + 40, odd[i], 20);
        msg[60] = 0; /* continueAuthSession = FALSE */
        if (!HMAC(EVP_sha1(), zero_key, sizeof zero_key, msg, sizeof msg, trailer + 25, NULL)) {
            free(req);
            close(fd);
            return -EIO;
        }
    }

    uint8_t resp[2048];
    uint32_t rc = 0;
    size_t blen = 0;
    r = tpm12_tx(fd, req, req_len, resp, sizeof resp, &rc, &blen);
    free(req);
    close(fd);
    if (r < 0) return r;
    if (rc != 0 || blen < 4 + 82) {
        explicit_bzero(resp, sizeof resp);
        return -EPERM;
    }
    uint32_t out_len = get_be32(resp + 10);
    if (out_len == 0 || out_len > max_secret || 4 + (size_t)out_len + 82 > blen) {
        explicit_bzero(resp, sizeof resp);
        return -EPERM;
    }
    memcpy(secret, resp + 14, out_len);
    *secret_len = out_len;
    explicit_bzero(resp, sizeof resp);
    return 0;
}

const char *cryptsetup_token_version(void)
{
    return "1.0";
}

static int token_parse_json(const char *json, char recorded[TPM12_NAME_MAX + 1],
                            uint8_t *blob, size_t cap, size_t *length)
{
    json_object *root = jobj_parse_object(json);
    if (!root) return -EINVAL;
    json_object *fields[4];
    static const struct { const char *key; enum json_type type; } spec[] = {
        { "type", json_type_string }, { "keyslots", json_type_array },
        { "blob", json_type_string }, { "tpm_device", json_type_string },
    };
    int result = -EINVAL;
    recorded[0] = '\0';
    for (size_t i = 0; i < sizeof spec / sizeof *spec; i++) {
        if (!json_object_object_get_ex(root, spec[i].key, &fields[i])) {
            if (i != 3) goto done;
            fields[i] = NULL;
        } else if (!json_object_is_type(fields[i], spec[i].type)) goto done;
    }
    if (json_object_get_string_len(fields[0]) != (int)sizeof "locachy-tpm12" - 1 ||
        strcmp(json_object_get_string(fields[0]), "locachy-tpm12")) goto done;
    if (fields[3]) {
        const char *name = json_object_get_string(fields[3]);
        if (!tpm12_name_valid(name) || strlen(name) != (size_t)json_object_get_string_len(fields[3])) goto done;
        strcpy(recorded, name);
    }
    json_object *jblob = fields[2];
    const char *hex = json_object_get_string(jblob);
    size_t n = (size_t)json_object_get_string_len(jblob);
    if (n >= 64 && !(n & 1) && n / 2 <= cap && base_hex_decode(hex, blob, n / 2) == 0) {
        *length = n / 2;
        result = 0;
    }
done:
    json_object_put(root);
    return result;
}

int cryptsetup_token_validate(struct crypt_device *cd, const char *json)
{
    (void)cd;
    char recorded[TPM12_NAME_MAX + 1];
    uint8_t blob[2048];
    size_t length;
    return token_parse_json(json, recorded, blob, sizeof blob, &length);
}

void cryptsetup_token_dump(struct crypt_device *cd, const char *json)
{
    json_object *root = jobj_parse_object(json);
    if (!root) return;
    json_object *jpcrs = NULL;
    char pcrs[64] = "";
    if (json_object_object_get_ex(root, "pcrs", &jpcrs) && json_object_is_type(jpcrs, json_type_array)) {
        size_t pos = 0, len = json_object_array_length(jpcrs);
        for (size_t i = 0; i < len && pos + 8 < sizeof pcrs; i++) {
            json_object *el = json_object_array_get_idx(jpcrs, i);
            int n = snprintf(pcrs + pos, sizeof pcrs - pos, "%s%d", i ? "+" : "", json_object_get_int(el));
            if (n > 0) pos += (size_t)n;
        }
    }
    crypt_log(cd, CRYPT_LOG_NORMAL, "\ttpm12-pcrs:   ");
    crypt_log(cd, CRYPT_LOG_NORMAL, pcrs[0] ? pcrs : "SRK");
    crypt_log(cd, CRYPT_LOG_NORMAL, "\n");
    json_object_put(root);
}

void cryptsetup_token_buffer_free(void *buffer, size_t buffer_len)
{
    if (buffer) {
        explicit_bzero(buffer, buffer_len);
        free(buffer);
    }
}

int cryptsetup_token_open(struct crypt_device *cd, int token, char **buffer, size_t *buffer_len, void *usrptr)
{
    (void)usrptr;
    if (!cd || !buffer || !buffer_len) return -EINVAL;

    const char *json = NULL;
    int r = crypt_token_json_get(cd, token, &json);
    if (r < 0 || !json) return r < 0 ? r : -EINVAL;

    uint8_t stored[2048];
    size_t stored_len;
    char recorded[TPM12_NAME_MAX + 1], dev[sizeof TPM12_DEV + TPM12_NAME_MAX + 2];
    r = token_parse_json(json, recorded, stored, sizeof stored, &stored_len);
    if (r < 0) return r;
    r = tpm12_device(recorded[0] ? recorded : NULL, dev, sizeof dev);
    if (r < 0) return r;

    uint8_t secret[128];
    size_t secret_len = 0;
    r = tpm12_unseal(dev, stored, stored_len, secret, sizeof secret, &secret_len);
    if (r < 0) {
        explicit_bzero(secret, sizeof secret);
        return r;
    }

    char *out = malloc(secret_len);
    if (!out) {
        explicit_bzero(secret, sizeof secret);
        return -ENOMEM;
    }
    memcpy(out, secret, secret_len);
    explicit_bzero(secret, sizeof secret);
    *buffer = out;
    *buffer_len = secret_len;
    return 0;
}
