/*
 * Duress password verifier and cryptographic wipe (duress.h).
 *
 * Self-contained SHA-256 + HMAC-SHA256 + PBKDF2-HMAC-SHA256 (600,000 rounds,
 * 16-byte random salt, 32-byte tag, constant-time compare) with no external
 * library dependencies, so process 1 (musl static in initramfs), lock,
 * settings and PAM modules share the exact same implementation.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "config.h"
#include "duress.h"
#include "file-io.h"

#define DURESS_ITERATIONS 600000u
#define DURESS_SALT_BYTES 16
#define DURESS_TAG_BYTES  32
/* SHA-256 and PBKDF2-HMAC-SHA256 (FIPS 180-4, RFC 8018). */
struct sha256_ctx {
    uint32_t state[8];
    uint64_t count;
    uint8_t buf[64];
};

static uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_block(uint32_t st[8], const uint8_t blk[64])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
    explicit_bzero(w, sizeof w);
}

static void sha256_init(struct sha256_ctx *c)
{
    c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
    c->count = 0;
}

static void sha256_update(struct sha256_ctx *c, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t idx = (size_t)(c->count & 63u);
    c->count += len;
    if (idx) {
        size_t take = 64 - idx < len ? 64 - idx : len;
        memcpy(c->buf + idx, p, take);
        if (idx + take < 64) return;
        sha256_block(c->state, c->buf);
        p += take;
        len -= take;
    }
    while (len >= 64) {
        sha256_block(c->state, p);
        p += 64;
        len -= 64;
    }
    if (len) memcpy(c->buf, p, len);
}

static void sha256_final(struct sha256_ctx *c, uint8_t out[32])
{
    uint64_t bits = c->count * 8;
    uint8_t pad = 0x80, zero = 0, len_be[8];
    sha256_update(c, &pad, 1);
    while ((c->count & 63u) != 56) sha256_update(c, &zero, 1);
    for (int i = 0; i < 8; i++) len_be[i] = (uint8_t)(bits >> ((7 - i) * 8));
    sha256_update(c, len_be, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->state[i];
    }
    explicit_bzero(c, sizeof *c);
}

int base_sha256_stream(int in_fd, int out_fd, long long limit, long long *bytes, char hex[65])
{
    if (in_fd < 0 || limit < 0 || !bytes || !hex) { errno = EINVAL; return -1; }
    *bytes = 0;
    struct sha256_ctx ctx;
    sha256_init(&ctx);
    uint8_t buf[65536], digest[32];
    for (;;) {
        ssize_t n = read(in_fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) break;
        if (n > 0 && n > limit - *bytes) { errno = EFBIG; n = -1; }
        if (n < 0 || (out_fd >= 0 && base_write_all(out_fd, buf, (size_t)n, 0) < 0)) {
            explicit_bzero(&ctx, sizeof ctx);
            return -1;
        }
        sha256_update(&ctx, buf, (size_t)n);
        *bytes += n;
    }
    sha256_final(&ctx, digest);
    base_hex_encode(digest, sizeof digest, hex);
    return 0;
}

static void pbkdf2_sha256(const char *pass, size_t pass_len, const uint8_t *salt, size_t salt_len,
                          uint32_t rounds, uint8_t out[32])
{
    uint8_t key[64] = { 0 }, ipad[64], opad[64], u[32] = { 0 }, t[32] = { 0 };
    static const uint8_t blk[4] = { 0, 0, 0, 1 };
    struct sha256_ctx ictx, octx, c;
    if (pass_len > 64) {
        sha256_init(&c);
        sha256_update(&c, pass, pass_len);
        sha256_final(&c, key);
    } else {
        memcpy(key, pass, pass_len);
    }
    for (int i = 0; i < 64; i++) {
        ipad[i] = key[i] ^ 0x36u;
        opad[i] = key[i] ^ 0x5cu;
    }
    sha256_init(&ictx);
    sha256_update(&ictx, ipad, 64);
    sha256_init(&octx);
    sha256_update(&octx, opad, 64);

    for (uint32_t r = 0; r < rounds; r++) {
        c = ictx;
        sha256_update(&c, r ? u : salt, r ? sizeof u : salt_len);
        if (!r) sha256_update(&c, blk, sizeof blk);
        sha256_final(&c, u);
        c = octx;
        sha256_update(&c, u, 32);
        sha256_final(&c, u);
        for (int j = 0; j < 32; j++) t[j] ^= u[j];
    }
    memcpy(out, t, 32);
    explicit_bzero(key, sizeof key);
    explicit_bzero(ipad, sizeof ipad);
    explicit_bzero(opad, sizeof opad);
    explicit_bzero(u, sizeof u);
    explicit_bzero(t, sizeof t);
    explicit_bzero(&ictx, sizeof ictx);
    explicit_bzero(&octx, sizeof octx);
}

static int parse_verifier(uint32_t *rounds, uint8_t salt[DURESS_SALT_BYTES], uint8_t tag[DURESS_TAG_BYTES])
{
    int fd = open(DURESS_FILE, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    char line[256] = "";
    ssize_t n = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? read(fd, line, sizeof line - 1) : -1;
    close(fd);
    if (n <= 0) return -1;
    line[n] = '\0';
    line[strcspn(line, "\r\n")] = '\0';
    unsigned long r = 0;
    char s_hex[DURESS_SALT_BYTES * 2 + 2] = "", t_hex[DURESS_TAG_BYTES * 2 + 2] = "";
    int end = 0;
    if (sscanf(line, "v1:%lu:%33[^:]:%65s%n", &r, s_hex, t_hex, &end) != 3 || line[end] != '\0' ||
        r < 10000u || r > 5000000u ||
        base_hex_decode(s_hex, salt, DURESS_SALT_BYTES) < 0 ||
        base_hex_decode(t_hex, tag, DURESS_TAG_BYTES) < 0) {
        return -1;
    }
    *rounds = (uint32_t)r;
    return 0;
}

int duress_configured(void)
{
    uint32_t rounds;
    uint8_t salt[DURESS_SALT_BYTES], tag[DURESS_TAG_BYTES];
    int ok = parse_verifier(&rounds, salt, tag) == 0;
    explicit_bzero(salt, sizeof salt);
    explicit_bzero(tag, sizeof tag);
    return ok;
}

static int fill_random(void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t r = getrandom(p, len, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        p += (size_t)r;
        len -= (size_t)r;
    }
    return 0;
}

int duress_set(const char *secret)
{
    size_t len = secret ? strlen(secret) : 0;
    if (len < DURESS_MIN_LENGTH) { errno = EINVAL; return -1; }
    char dir[512];
    if (base_path_parent(DURESS_FILE, dir, sizeof dir) < 0 ||
        (mkdir(dir, 0755) < 0 && errno != EEXIST)) return -1;
    struct stat st;
    if (lstat(DURESS_FILE, &st) == 0) {
        if (!S_ISREG(st.st_mode) || (st.st_mode & 0777) != 0600) { errno = EPERM; return -1; }
    } else if (errno != ENOENT) return -1;
    uint8_t salt[DURESS_SALT_BYTES], tag[DURESS_TAG_BYTES];
    if (fill_random(salt, sizeof salt) < 0) return -1;
    pbkdf2_sha256(secret, len, salt, sizeof salt, DURESS_ITERATIONS, tag);
    char text[32 + 2 * (DURESS_SALT_BYTES + DURESS_TAG_BYTES)];
    int n = snprintf(text, sizeof text, "v1:%u:", DURESS_ITERATIONS);
    base_hex_encode(salt, sizeof salt, text + n);
    n += 2 * sizeof salt;
    text[n++] = ':';
    base_hex_encode(tag, sizeof tag, text + n);
    n += 2 * sizeof tag;
    text[n++] = '\n';
    int result = conf_write_atomic(DURESS_FILE, text, (size_t)n, 0600);
    explicit_bzero(text, sizeof text);
    explicit_bzero(salt, sizeof salt);
    explicit_bzero(tag, sizeof tag);
    return result;
}

int duress_clear(void)
{
    if (unlink(DURESS_FILE) < 0 && errno != ENOENT) return -1;
    return 0;
}

int duress_matches(const char *secret)
{
    if (!secret || !secret[0]) return 0;
    uint32_t rounds = 0;
    uint8_t salt[DURESS_SALT_BYTES], expected[DURESS_TAG_BYTES], got[DURESS_TAG_BYTES];
    if (parse_verifier(&rounds, salt, expected) < 0) return 0;
    pbkdf2_sha256(secret, strlen(secret), salt, sizeof salt, rounds, got);
    unsigned diff = 0;
    for (size_t i = 0; i < DURESS_TAG_BYTES; i++) diff |= expected[i] ^ got[i];
    explicit_bzero(salt, sizeof salt);
    explicit_bzero(expected, sizeof expected);
    explicit_bzero(got, sizeof got);
    return diff == 0;
}

/* ---- LUKS2 partitions and their destruction ---- */

int luks2_identity(const char *dev, char label[49], char uuid[41])
{
    uint8_t hdr[208]; /* through the UUID in cryptsetup lib/luks2/luks2.h */
    size_t bytes = uuid ? sizeof hdr : 72;
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n;
    do n = pread(fd, hdr, bytes, 0); while (n < 0 && errno == EINTR);
    base_close(fd);
    if (n < 0) return -1;
    if (n != (ssize_t)bytes || memcmp(hdr, "LUKS\xba\xbe", 6) || hdr[6] != 0 || hdr[7] != 2) {
        errno = EINVAL;
        return -1;
    }
    memcpy(label, hdr + 24, 48);
    label[48] = '\0';
    if (uuid) { memcpy(uuid, hdr + 168, 40); uuid[40] = '\0'; }
    return 0;
}

static uint64_t read_be64(const uint8_t b[8])
{
    return ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) | ((uint64_t)b[2] << 40) | ((uint64_t)b[3] << 32) |
           ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) | ((uint64_t)b[6] << 8) | (uint64_t)b[7];
}

static int destroy_header(const char *dev)
{
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        say("duress: cannot open %s for wiping: %s", dev, strerror(errno));
        return -1;
    }
    uint8_t bin[16];
    uint64_t hdr_size = 16384u;
    if (pread(fd, bin, sizeof bin, 0) == (ssize_t)sizeof bin &&
        memcmp(bin, "LUKS\xba\xbe", 6) == 0 && bin[6] == 0 && bin[7] == 2) {
        uint64_t h = read_be64(bin + 8);
        if (h >= 16384u && h <= 4u * 1024u * 1024u) hdr_size = h;
    }
    size_t json_len = hdr_size > 4096u ? (size_t)(hdr_size - 4096u) : 12288u;
    if (json_len > 4u * 1024u * 1024u - 4096u) json_len = 4u * 1024u * 1024u - 4096u;
    static char fallback_json[12288];
    char *heap_json = json_len + 1 > sizeof fallback_json ? malloc(json_len + 1) : NULL;
    char *json = heap_json ? heap_json : fallback_json;
    size_t cap = heap_json ? json_len : sizeof fallback_json - 1;
    uint64_t size = 0, end = 16u * 1024u * 1024u;
    if (hdr_size * 2 > end) end = hdr_size * 2;
    ssize_t n = pread(fd, json, cap, 4096);
    if (n > 0) {
        json[n] = '\0';
        const char *seg = strstr(json, "\"segments\""), *at = seg ? strstr(seg, "\"offset\":\"") : NULL;
        if (at) {
            unsigned long long v = strtoull(at + 10, NULL, 10);
            if (v > end && v <= 1024ull * 1024u * 1024u) end = v;
        }
    }
    free(heap_json);
    struct stat st;
    if (ioctl(fd, BLKGETSIZE64, &size) < 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) size = (uint64_t)st.st_size;
    if (size && end > size) end = size;
    uint64_t range[2] = { 0, end };
    (void)ioctl(fd, BLKDISCARD, range);
    static uint8_t buf[65536];
    int err = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (uint64_t off = 0; off < end; off += sizeof buf) {
            size_t chunk = (size_t)(end - off < sizeof buf ? end - off : sizeof buf);
            if (pass == 0) {
                if (fill_random(buf, chunk) < 0) memset(buf, 0xA5, chunk);
            } else memset(buf, 0, chunk);
            size_t written = 0;
            while (written < chunk) {
                ssize_t r = pwrite(fd, buf + written, chunk - written, (off_t)(off + written));
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) { if (!err) err = r < 0 ? errno : EIO; break; }
                written += (size_t)r;
            }
            /* One bad block does not save the key slots behind it. */
        }
        int rc;
        do rc = fdatasync(fd); while (rc < 0 && errno == EINTR);
        if (rc < 0 && !err) err = errno;
    }
    explicit_bzero(buf, sizeof buf);
    (void)ioctl(fd, BLKFLSBUF, 0);
    if (close(fd) < 0 && !err) err = errno;
    if (err) {
        say("duress: could not finish wiping %s: %s", dev, strerror(err));
        errno = err;
    }
    return err ? -1 : 0;
}

/* The LOCachy LUKS2 partitions: their count. The device paths of the first
 * max go into paths; with destroy, each one's header and key slots go. */
static int each_luks(char paths[][160], int max, int destroy)
{
    DIR *d = opendir(DURESS_SYS_BLOCK);
    struct dirent *e;
    int found = 0;
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char dev[160], label[49];
        snprintf(dev, sizeof dev, "%s/%.64s", DURESS_DEV_DIR, e->d_name);
        if (luks2_identity(dev, label, NULL) < 0 ||
            (strcmp(label, "locachy-crypt") && strcmp(label, "locachy-swap-crypt"))) continue;
        /* Count the match even if wiping failed: continue wiping other devices
         * and the boot keys. destroy_header reports the failed device. */
        if (destroy) (void)destroy_header(dev);
        if (paths && found < max) snprintf(paths[found], sizeof *paths, "%s", dev);
        found++;
    }
    if (d) closedir(d);
    return found;
}

int duress_has_luks(void)
{
    return each_luks(NULL, 0, 0) > 0;
}

int duress_luks_paths(char paths[][160], int max)
{
    int found = each_luks(paths, max, 0);
    return found < max ? found : max;
}

static void shred_file(const char *path)
{
    int fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 65536) {
        uint8_t zero[4096] = { 0 };
        for (off_t off = 0; off < st.st_size; off += (off_t)sizeof zero) {
            size_t n = (size_t)(st.st_size - off < (off_t)sizeof zero ? st.st_size - off : (off_t)sizeof zero);
            if (pwrite(fd, zero, n, off) < 0) break;
        }
        (void)fsync(fd); /* unlinked below either way */
    }
    if (fd >= 0) close(fd);
    unlink(path);
}

#ifndef DURESS_TPM_PENDING_DIR
#define DURESS_TPM_PENDING_DIR "/var/lib/locachy/tpm-pending"
#endif

static void shred_dir(const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0')))
            continue;
        char path[512];
        int n = snprintf(path, sizeof path, "%s/%s", dir_path, e->d_name);
        if (n > 0 && (size_t)n < sizeof path) shred_file(path);
    }
    closedir(d);
    (void)rmdir(dir_path);
}

void duress_wipe(void)
{
    sigset_t all;
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, NULL);
    /* The headers first: the keyslots hold the passphrase and the TPM's
     * sealed key, so with them gone nothing else matters. The TPM is left
     * alone (a clear would also cost any other system's sealed keys). */
    if (each_luks(NULL, 0, 1) == 0) {
        sigprocmask(SIG_UNBLOCK, &all, NULL);
        return;
    }
    static const char *const keys[] = { DURESS_FILE, DURESS_KEY_PCR, DURESS_KEY_PK, DURESS_KEY_KEK, DURESS_KEY_DB };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        shred_file(keys[i]);
    }
    shred_dir(DURESS_TPM_PENDING_DIR);
    sync();
#ifndef DURESS_TEST_NO_POWEROFF
    reboot(RB_POWER_OFF);
    reboot(RB_HALT_SYSTEM);
    for (;;) pause();
#endif
}
