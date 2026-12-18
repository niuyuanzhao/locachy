/* Local operator control and paired TLS transport for peripheral adapters. */
#include "base.h"
#include "json-helpers.h"
#include "periph-internal.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define PEER_MAX 24
#define OUTGOING_RESERVE 8 /* slots incoming connections never take */
#define SETUP_MAX 8        /* incoming connections not yet authenticated */
#define SETUP_PER_SOURCE 2 /* of those, from one address */
#define LISTENER_MAX 16
#define CTL_MAX 16
#define SETUP_MS 5000
#define PING_MS 5000
#define PING_MISSES 3 /* ping intervals without any pong before a live session is closed */
#define TX_LIMIT (2u * (PERIPH_FRAME_MAX + PERIPH_WIRE_HEADER))
#define HI_WATER PERIPH_CONTROL_MAX
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

enum kind { NONE, HID, CAMERA };
enum phase { CONNECT, HANDSHAKE, HELLO, REQUEST, STREAM };
enum scope { SCOPE_HID = 1u << HID, SCOPE_CAM = 1u << CAMERA };

struct peer_record {
    char id[33], name[PERIPH_NAME_MAX];
    uint8_t pin[32];
    unsigned scopes;
};

struct tx {
    struct tx *next;
    size_t len, off;
    uint8_t data[];
};

/* One attachment per connection. The exporting endpoint assigns the wire
 * slot; the local slot belongs to this daemon, including its metadata file. */
struct peer {
    int fd, ctl, outgoing, adapter_fd;
    enum phase phase;
    short read_wait, write_wait;
    SSL *ssl;
    struct peer_record record;
    struct tx *head, *tail;
    size_t queued, rx_used;
    uint8_t header[PERIPH_WIRE_HEADER], *rx;
    struct periph_frame_hdr frame;
    int64_t deadline, write_deadline, next_ping, ping_ns, mock_next;
    uint64_t generation;
    uint32_t clock_unc_us, mock_seq;
    unsigned missed_pongs;
    uint8_t source[20]; /* incoming: IPv6 (or v4-mapped) address and scope */
    enum kind kind;
    uint16_t slot, wire_slot;
    char dev_id[PERIPH_ID_MAX];
    struct periph_cam_mode mode;
    struct periph_hid_export *hid_export;
    struct periph_hid_import *hid_import;
    struct periph_cam_export *cam_export;
    struct periph_cam_import *cam_import;
};

static struct daemon {
    const char *store, *sock, *state, *pid, *meta, *sysfs, *dev, *test, *mock_hid;
    char port_path[PATH_MAX];
    unsigned share;
    uint16_t port;
    uid_t primary_uid;
    uint64_t next_generation;
    int64_t refusal_logged;
    int mock_cam, stop, reload, dirty, ping_ms;
    int control, sig, route, listeners[LISTENER_MAX];
    SSL_CTX *server;
    struct peer peers[PEER_MAX];
} d;

static const char alpn[] = LOCACHY_PERIPH_ALPN;
static const char lowercase_hex[] = "0123456789abcdef";
static const struct periph_cam_mode mock_mode = { PERIPH_CAM_FMT_YUYV, 64, 48, 30 };

static const char *env_default(const char *name, const char *fallback)
{
    const char *s = getenv(name);
    return s && *s ? s : fallback;
}

static const char *const kind_names[] = { [HID] = "hid", [CAMERA] = "camera" };

static enum kind parse_kind(const char *s)
{
    if (s) for (enum kind k = HID; k <= CAMERA; k++) if (!strcmp(s, kind_names[k])) return k;
    return NONE;
}

static int decimal(const char *s, unsigned min, unsigned max)
{
    if (!s || !*s || s[strspn(s, "0123456789")]) return -1;
    errno = 0;
    unsigned long n = strtoul(s, NULL, 10);
    return errno || n < min || n > max ? -1 : (int)n;
}

static int text_ok(const char *s, size_t cap)
{
    size_t len = s ? strnlen(s, cap) : 0;
    if (!len || len == cap || !base_utf8_valid(s, len)) return 0;
    for (; *s; s++) if ((unsigned char)*s < 32 || *s == 127) return 0;
    return 1;
}

static int dev_id_ok(const char *s)
{
    return s && *s && strlen(s) < PERIPH_ID_MAX &&
        !s[strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.:")];
}

static int64_t realtime_ns(void)
{
    struct timespec ts;
    return clock_gettime(CLOCK_REALTIME, &ts) ? 0 : (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int live(const struct peer *p) { return p->fd >= 0 && p->phase == STREAM; }

static void status_text(char *out, size_t size, int file)
{
    unsigned n[2][2] = {{0}}, total = 0;
    const char *peer = "";
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
        const struct peer *p = &d.peers[i];
        if (!live(p)) continue;
        n[p->outgoing][p->kind == CAMERA]++;
        total++;
        peer = p->record.name;
    }
    char summary[48] = "";
    if (total == 1) {
        base_copy_z(summary, sizeof summary, peer);
        for (size_t i = 0; summary[i]; i++) if (summary[i] == '"' || summary[i] == '\\') summary[i] = ' ';
        if (!base_utf8_valid(summary, strlen(summary))) snprintf(summary, sizeof summary, "1 peer");
    } else if (total) snprintf(summary, sizeof summary, "%u sessions", total);
    if (file)
        snprintf(out, size, "state=\"%s\"\nexports_hid=\"%u\"\nexports_cam=\"%u\"\nimports_hid=\"%u\"\nimports_cam=\"%u\"\nsummary=\"%s\"\n",
                 total ? "active" : "idle", n[0][0], n[0][1], n[1][0], n[1][1], summary);
    else if (total)
        snprintf(out, size, "active exports_hid=%u exports_cam=%u imports_hid=%u imports_cam=%u summary=%s\n",
                 n[0][0], n[0][1], n[1][0], n[1][1], summary);
    else snprintf(out, size, "idle\n");
}

static void update_state(void)
{
    if (!d.dirty) return;
    char text[256];
    status_text(text, sizeof text, 1);
    if (conf_write_atomic(d.state, text, strlen(text), 0644) < 0) fprintf(stderr, "periphd: cannot publish %s: %s\n", d.state, strerror(errno));
    d.dirty = 0;
}

static void ctl_reply(int fd, const char *text)
{
    if (fd < 0) return;
    int error = !strncmp(text, "error ", 6);
    size_t len = strlen(text);
    const struct iovec payload[] = { { (void *)"ok\n", 3 }, { (void *)text, len } };
    const struct base_packet_spec spec = { .max_bytes = 3 + len, .flags = BP_NONBLOCK };
    if (base_packet_sendv(fd, payload + error, ARRAY_LEN(payload) - (size_t)error, NULL, 0, &spec) < 0 &&
        errno != EPIPE && errno != ECONNRESET) fprintf(stderr, "periphd: control reply: %s\n", strerror(errno));
    close(fd);
}

static void peer_close(struct peer *p, const char *reason)
{
    if (p->fd < 0) return;
    if (live(p)) {
        d.dirty = 1;
        if (reason) fprintf(stderr, "periphd: slot %u (%s): %s\n", p->slot, p->record.id, reason);
    }
    periph_hid_export_close(p->hid_export);
    periph_hid_import_close(p->hid_import);
    periph_cam_export_close(p->cam_export);
    periph_cam_import_close(p->cam_import);
    if (p->ctl >= 0) {
        char msg[256];
        snprintf(msg, sizeof msg, "error %s\n", reason ? reason : "Peer disconnected before replying");
        ctl_reply(p->ctl, msg);
    }
    if (p->ssl && SSL_is_init_finished(p->ssl)) { ERR_clear_error(); (void)SSL_shutdown(p->ssl); }
    SSL_free(p->ssl);
    close(p->fd);
    for (struct tx *m = p->head, *next; m; m = next) { next = m->next; free(m); }
    free(p->rx);
    *p = (struct peer){ .fd = -1, .ctl = -1 };
}

/* Outgoing when from is NULL. An incoming connection is unauthenticated
 * until pin_peer() accepts its certificate: bound those per source address
 * and in total, and leave OUTGOING_RESERVE slots to the sessions the operator
 * starts, so connections that never finish TLS cannot hold every slot. */
static struct peer *peer_new(int fd, SSL_CTX *ctx, const struct sockaddr_storage *from)
{
    int outgoing = !from;
    uint8_t source[sizeof d.peers[0].source] = {0};
    const char *refused = NULL;
    if (from) {
        if (from->ss_family == AF_INET6) {
            const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)from;
            memcpy(source, &v6->sin6_addr, sizeof v6->sin6_addr);
            memcpy(source + sizeof v6->sin6_addr, &v6->sin6_scope_id, sizeof v6->sin6_scope_id);
        } else if (from->ss_family == AF_INET) {
            source[10] = source[11] = 0xff;
            memcpy(source + 12, &((const struct sockaddr_in *)from)->sin_addr, 4);
        }
        unsigned incoming = 0, setups = 0, same = 0;
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
            const struct peer *p = &d.peers[i];
            if (p->fd < 0 || p->outgoing) continue;
            incoming++;
            if (p->phase > HANDSHAKE) continue;
            setups++;
            same += !memcmp(p->source, source, sizeof source);
        }
        refused = incoming >= PEER_MAX - OUTGOING_RESERVE ? "incoming session limit reached" :
            setups >= SETUP_MAX ? "too many connections are still in the TLS handshake" :
            same >= SETUP_PER_SOURCE ? "too many handshakes from one address" : NULL;
    }
    for (size_t i = 0; !refused && i < ARRAY_LEN(d.peers); i++) {
        struct peer *p = &d.peers[i];
        if (p->fd >= 0) continue;
        *p = (struct peer){ .fd = fd, .ctl = -1, .adapter_fd = -1, .outgoing = outgoing, .slot = (uint16_t)(i + 1),
                            .phase = HANDSHAKE, .deadline = base_monotonic_ms() + SETUP_MS,
                            .read_wait = outgoing ? POLLOUT : POLLIN, .write_wait = POLLOUT,
                            .clock_unc_us = UINT32_MAX, .generation = ++d.next_generation };
        memcpy(p->source, source, sizeof source);
        p->ssl = SSL_new(ctx);
        if (!p->ssl || !SSL_set_fd(p->ssl, fd)) { peer_close(p, NULL); return NULL; }
        if (outgoing) SSL_set_connect_state(p->ssl);
        else SSL_set_accept_state(p->ssl);
        return p;
    }
    close(fd);
    int64_t now = base_monotonic_ms();
    if (from && now >= d.refusal_logged) {
        d.refusal_logged = now + SETUP_MS; /* A flood must not flood the log. */
        fprintf(stderr, "periphd: refusing incoming peer connections: %s\n", refused ? refused : "no free session slot");
    }
    return NULL;
}

/* Open each private store component relative to the already verified parent.
 * NONBLOCK keeps an unexpected FIFO from blocking before fstat rejects it. */
static int store_open(int parent, const char *name, int dir)
{
    int fd = openat(parent, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (dir ? O_DIRECTORY : 0));
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) == 0 && (dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) &&
        (geteuid() != 0 || (st.st_uid == 0 && !(st.st_mode & 077)))) return fd;
    close(fd);
    errno = EACCES;
    return -1;
}

static struct json_object *read_object(int dir, const char *name)
{
    int fd = store_open(dir, name, 0);
    if (fd < 0) return NULL;
    char text[PERIPH_CONTROL_MAX + 1];
    ssize_t n = base_read_regular_fd(fd, text, sizeof text);
    close(fd);
    return n > 0 && !memchr(text, '\0', (size_t)n) ? jobj_parse_object(text) : NULL;
}

static int record_read(int dir, const char *file, const char *id, int client, struct peer_record *r)
{
    struct json_object *j = read_object(dir, file);
    if (!j) return -1;
    const char *peer = jobj_str_strict(j, "peer_id"), *name = jobj_str_strict(j, "name");
    /* Outgoing sessions pin the certificate the peer serves as a host. */
    const char *fp = jobj_str_strict(j, client ? "host_cert_sha256" : "client_cert_sha256");
    struct json_object *scopes = jobj_arr(j, "scopes");
    size_t peer_len = peer ? strspn(peer, lowercase_hex) : 0;
    int rc = -1;
    *r = (struct peer_record){0};
    if (jobj_int_range(j, "version", 1, 1, NULL) < 0 || peer_len < 16 || peer_len > 32 || peer[peer_len] ||
        strcmp(peer, id) || !text_ok(name, sizeof r->name) || !fp || strspn(fp, lowercase_hex) != 2 * sizeof r->pin ||
        base_hex_decode(fp, r->pin, sizeof r->pin) < 0 || !scopes || !json_object_array_length(scopes)) goto done;
    for (size_t i = 0; i < json_object_array_length(scopes); i++) {
        const char *s = jobj_str_strict(json_object_array_get_idx(scopes, i), NULL);
        if (!text_ok(s, 64)) goto done;
        enum kind kind = parse_kind(s);
        if (kind) r->scopes |= 1u << kind;
    }
    base_copy_z(r->id, sizeof r->id, peer);
    base_copy_z(r->name, sizeof r->name, name);
    rc = 0;
done:
    json_object_put(j);
    return rc;
}

static int chain_ok(int ok, X509_STORE_CTX *ctx) { (void)ok; (void)ctx; return 1; }
static int no_passphrase(char *buf, int size, int writing, void *arg) { (void)buf; (void)size; (void)writing; (void)arg; return 0; }

static int select_alpn(SSL *ssl, const unsigned char **out, unsigned char *len,
                       const unsigned char *wire, unsigned int n, void *arg)
{
    (void)ssl; (void)arg;
    while (n) {
        unsigned int k = *wire++;
        if (k >= n) break;
        if (k == sizeof alpn - 1 && !memcmp(wire, alpn, k)) { *out = wire; *len = (unsigned char)k; return SSL_TLSEXT_ERR_OK; }
        wire += k;
        n -= k + 1;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

static SSL_CTX *tls_context(int dir, int server, int bundle)
{
    ERR_clear_error();
    const char *files[] = { bundle ? "client-cert.pem" : "host-cert.pem", bundle ? "client-key.pem" : "host-key.pem" };
    BIO *bio[ARRAY_LEN(files)] = {0};
    for (size_t i = 0; i < ARRAY_LEN(files); i++) {
        int fd = store_open(dir, files[i], 0);
        if (fd >= 0 && !(bio[i] = BIO_new_fd(fd, BIO_CLOSE))) close(fd);
    }
    X509 *cert = bio[0] ? PEM_read_bio_X509(bio[0], NULL, NULL, NULL) : NULL;
    EVP_PKEY *key = bio[1] ? PEM_read_bio_PrivateKey(bio[1], NULL, no_passphrase, NULL) : NULL;
    SSL_CTX *ctx = cert && key ? SSL_CTX_new(TLS_method()) : NULL;
    if (ctx && (!SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) || !SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) ||
                !SSL_CTX_set_num_tickets(ctx, 0) || !SSL_CTX_use_certificate(ctx, cert) ||
                !SSL_CTX_use_PrivateKey(ctx, key) || !SSL_CTX_check_private_key(ctx))) { SSL_CTX_free(ctx); ctx = NULL; }
    for (size_t i = 0; i < ARRAY_LEN(bio); i++) BIO_free(bio[i]);
    X509_free(cert);
    EVP_PKEY_free(key);
    if (!ctx) return NULL;
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, chain_ok);
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (server) SSL_CTX_set_alpn_select_cb(ctx, select_alpn, NULL);
    else {
        unsigned char wire[sizeof alpn] = { sizeof alpn - 1 };
        memcpy(wire + 1, alpn, sizeof alpn - 1);
        if (SSL_CTX_set_alpn_protos(ctx, wire, sizeof wire)) { SSL_CTX_free(ctx); return NULL; }
    }
    return ctx;
}

static int pin_peer(struct peer *p)
{
    const unsigned char *selected;
    unsigned int n;
    SSL_get0_alpn_selected(p->ssl, &selected, &n);
    X509 *cert = SSL_get0_peer_certificate(p->ssl);
    if (!cert || n != sizeof alpn - 1 || memcmp(selected, alpn, n) || SSL_session_reused(p->ssl)) return -1;
    uint8_t pin[EVP_MAX_MD_SIZE];
    if (!X509_digest(cert, EVP_sha256(), pin, &n) || n != sizeof p->record.pin) return -1;
    if (p->outgoing) return CRYPTO_memcmp(pin, p->record.pin, n) ? -1 : 0;
    int root = store_open(AT_FDCWD, d.store, 1);
    int fd = root < 0 ? -1 : store_open(root, "peers", 1);
    if (root >= 0) close(root);
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    if (!dir) { if (fd >= 0) close(fd); return -1; }
    int found = 0;
    for (struct dirent *e; (e = readdir(dir));) {
        size_t len = strlen(e->d_name);
        char id[33];
        if (len < 5 || len - 5 >= sizeof id || strcmp(e->d_name + len - 5, ".json")) continue;
        memcpy(id, e->d_name, len - 5);
        id[len - 5] = '\0';
        struct peer_record r;
        if (record_read(fd, e->d_name, id, 0, &r) < 0 || CRYPTO_memcmp(pin, r.pin, sizeof r.pin)) continue;
        if (found) { found = 0; break; } /* Ambiguous identity is not trusted. */
        p->record = r;
        found = 1;
    }
    closedir(dir);
    return found ? 0 : -1;
}

static int queue(void *ctx, uint8_t type, const void *payload, uint32_t len)
{
    struct peer *p = ctx;
    size_t n = PERIPH_WIRE_HEADER + (size_t)len;
    if (len > PERIPH_FRAME_MAX || n > TX_LIMIT - p->queued) { errno = ENOBUFS; return -1; }
    struct tx *m = malloc(sizeof *m + n);
    if (!m) return -1;
    *m = (struct tx){ .len = n };
    periph_wire_put_hdr(m->data, type, len);
    memcpy(m->data + PERIPH_WIRE_HEADER, payload, len);
    if (p->tail) p->tail->next = m;
    else { p->head = m; p->write_deadline = base_monotonic_ms() + SETUP_MS; }
    p->tail = m;
    p->queued += n;
    return 0;
}

static int send_json(struct peer *p, struct json_object *j)
{
    size_t len;
    const char *s = json_object_to_json_string_length(j, JSON_C_TO_STRING_PLAIN, &len);
    int rc = !s || len > PERIPH_CONTROL_MAX ? -1 : queue(p, PERIPH_MSG_JSON, s, (uint32_t)len);
    json_object_put(j);
    return rc;
}

static int refuse(struct peer *p, const char *reason)
{
    char msg[256];
    int n = snprintf(msg, sizeof msg, "{\"type\":\"error\",\"reason\":\"%s\"}", reason);
    return n <= 0 || (size_t)n >= sizeof msg || queue(p, PERIPH_MSG_JSON, msg, (uint32_t)n) ? -1 : 0;
}

static int get_mode(struct json_object *j, struct periph_cam_mode *mode, int require_fmt)
{
    int64_t w, h, fps, fmt = 0;
    if (jobj_int_range(j, "w", 1, UINT16_MAX, &w) || jobj_int_range(j, "h", 1, UINT16_MAX, &h) ||
        jobj_int_range(j, "fps", 1, UINT16_MAX, &fps) ||
        (require_fmt && jobj_int_range(j, "fmt", PERIPH_CAM_FMT_MJPEG, PERIPH_CAM_FMT_HEVC, &fmt))) return -1;
    *mode = (struct periph_cam_mode){ .fmt = (uint8_t)fmt, .width = (uint16_t)w,
                                      .height = (uint16_t)h, .fps = (uint16_t)fps };
    return 0;
}

static void put_mode(struct json_object *j, const struct periph_cam_mode *m)
{
    json_object_object_add(j, "w", json_object_new_int64(m->width));
    json_object_object_add(j, "h", json_object_new_int64(m->height));
    json_object_object_add(j, "fps", json_object_new_int64(m->fps));
    if (m->fmt) json_object_object_add(j, "fmt", json_object_new_int64(m->fmt));
}

static const char *const hid_numbers[] = { "bustype", "vid", "pid", "version" };
static const char *const axis_fields[] = { "value", "min", "max", "fuzz", "flat", "res" };
static const char *const part_flags[] = { "accel", "timestamp" };

static int json_code(struct json_object *c, unsigned type, unsigned count, unsigned *out)
{
    int64_t code = json_object_is_type(c, json_type_int) ? json_object_get_int64(c) : -1;
    if (code < 0 || code >= count || !periph_pad_allowed(type, (unsigned)code)) return -1;
    *out = (unsigned)code;
    return 0;
}

/* A controller description from a peer, or with "path"s from the test
 * fixture. It names each part's buttons, axes, motion sensor flags and rumble
 * effects; one code periph_pad_allowed refuses rejects it, and the
 * description alone decides what the uinput devices can send. */
static int get_hid(struct json_object *j, struct periph_hid_dev *h, int with_paths)
{
    struct json_object *parts = jobj_arr(j, "parts");
    size_t n = parts ? json_object_array_length(parts) : 0;
    uint16_t *ids[] = { &h->bustype, &h->vid, &h->pid, &h->version };
    int64_t v;
    if (!n || n > PERIPH_PAD_PARTS) return -1;
    for (size_t i = 0; i < ARRAY_LEN(ids); i++) {
        if (jobj_int_range(j, hid_numbers[i], 0, UINT16_MAX, &v)) return -1;
        *ids[i] = (uint16_t)v;
    }
    for (size_t i = 0; i < n; i++) {
        struct periph_pad_part *p = &h->part[i];
        struct json_object *o = json_object_array_get_idx(parts, i), *keys = jobj_arr(o, "keys"), *axes = jobj_arr(o, "axes");
        const char *name = jobj_str_strict(o, "name"), *path = with_paths ? jobj_str_strict(o, "path") : "";
        size_t nkeys = keys ? json_object_array_length(keys) : 0, naxes = axes ? json_object_array_length(axes) : 0;
        if (!text_ok(name, sizeof p->name) || !keys || !axes || nkeys > KEY_CNT || naxes > ABS_CNT ||
            (with_paths && (!text_ok(path, sizeof p->path) || path[0] != '/')) ||
            jobj_int_range(o, "rumble", 0, PERIPH_PAD_EFFECTS, &v)) return -1;
        p->effects = (unsigned)v;
        base_copy_z(p->name, sizeof p->name, name);
        base_copy_z(p->path, sizeof p->path, path);
        int *flags[] = { &p->accel, &p->timestamp };
        for (size_t k = 0; k < ARRAY_LEN(flags); k++) {
            struct json_object *b = jobj_get(o, part_flags[k]);
            if (!json_object_is_type(b, json_type_boolean)) return -1;
            *flags[k] = json_object_get_boolean(b);
        }
        for (size_t k = 0; k < nkeys; k++) {
            unsigned code;
            if (json_code(json_object_array_get_idx(keys, k), EV_KEY, KEY_CNT, &code)) return -1;
            p->keys[code / PERIPH_LONG_BITS] |= 1UL << (code % PERIPH_LONG_BITS);
        }
        for (size_t k = 0; k < naxes; k++) {
            struct json_object *a = json_object_array_get_idx(axes, k);
            unsigned code;
            if (json_code(jobj_get(a, "code"), EV_ABS, ABS_CNT, &code)) return -1;
            int32_t *fields[] = { &p->absinfo[code].value, &p->absinfo[code].minimum, &p->absinfo[code].maximum,
                                  &p->absinfo[code].fuzz, &p->absinfo[code].flat, &p->absinfo[code].resolution };
            for (size_t f = 0; f < ARRAY_LEN(fields); f++) {
                if (jobj_int_range(a, axis_fields[f], INT32_MIN, INT32_MAX, &v)) return -1;
                *fields[f] = (int32_t)v;
            }
            p->abs[code / PERIPH_LONG_BITS] |= 1UL << (code % PERIPH_LONG_BITS);
        }
    }
    h->nparts = (unsigned)n;
    return periph_hid_dev_valid(h) ? 0 : -1;
}

static void put_hid(struct json_object *res, const struct periph_hid_dev *h)
{
    const uint16_t ids[] = { h->bustype, h->vid, h->pid, h->version };
    struct json_object *parts = json_object_new_array();
    for (size_t i = 0; i < ARRAY_LEN(ids); i++) json_object_object_add(res, hid_numbers[i], json_object_new_int64(ids[i]));
    for (unsigned i = 0; i < h->nparts; i++) {
        const struct periph_pad_part *p = &h->part[i];
        struct json_object *o = json_object_new_object(), *keys = json_object_new_array(), *axes = json_object_new_array();
        const int flags[] = { p->accel, p->timestamp };
        json_object_object_add(o, "name", json_object_new_string(p->name));
        for (unsigned code = 0; code < KEY_CNT; code++)
            if (p->keys[code / PERIPH_LONG_BITS] >> (code % PERIPH_LONG_BITS) & 1)
                json_object_array_add(keys, json_object_new_int64(code));
        for (unsigned code = 0; code < ABS_CNT; code++) {
            if (!(p->abs[code / PERIPH_LONG_BITS] >> (code % PERIPH_LONG_BITS) & 1)) continue;
            const struct input_absinfo *a = &p->absinfo[code];
            const int32_t values[] = { a->value, a->minimum, a->maximum, a->fuzz, a->flat, a->resolution };
            struct json_object *axis = json_object_new_object();
            json_object_object_add(axis, "code", json_object_new_int64(code));
            for (size_t f = 0; f < ARRAY_LEN(values); f++)
                json_object_object_add(axis, axis_fields[f], json_object_new_int64(values[f]));
            json_object_array_add(axes, axis);
        }
        json_object_object_add(o, "keys", keys);
        json_object_object_add(o, "axes", axes);
        for (size_t k = 0; k < ARRAY_LEN(flags); k++)
            json_object_object_add(o, part_flags[k], json_object_new_boolean(flags[k]));
        json_object_object_add(o, "rumble", json_object_new_int64(p->effects));
        json_object_array_add(parts, o);
    }
    json_object_object_add(res, "parts", parts);
}

static int scan_hid(struct periph_hid_dev out[PERIPH_MAX_DEVS])
{
    if (!d.mock_hid) return periph_hid_scan(d.sysfs, d.dev, out, PERIPH_MAX_DEVS);
    struct json_object *j = read_object(AT_FDCWD, d.mock_hid);
    out[0] = (struct periph_hid_dev){0};
    const char *id = jobj_str_strict(j, "id");
    int valid = dev_id_ok(id) && !get_hid(j, out, 1);
    if (valid) base_copy_z(out[0].id, sizeof out[0].id, id);
    else fprintf(stderr, "periphd: invalid mock controller fixture %s\n", d.mock_hid);
    json_object_put(j);
    return valid ? 1 : -1;
}

static int scan_cam(struct periph_cam_dev out[PERIPH_MAX_DEVS])
{
    if (!d.mock_cam) return periph_cam_scan(d.dev, out, PERIPH_MAX_DEVS);
    out[0] = (struct periph_cam_dev){ .id = "cam-test", .name = "Test Camera", .modes = { mock_mode }, .nmodes = 1 };
    return 1;
}

static struct json_object *devices(unsigned scopes)
{
    struct json_object *a = json_object_new_array();
    if (scopes & SCOPE_HID) {
        struct periph_hid_dev hid[PERIPH_MAX_DEVS];
        for (int i = 0, n = scan_hid(hid); i < n; i++) {
            struct json_object *j = json_object_new_object();
            json_object_object_add(j, "kind", json_object_new_string(kind_names[HID]));
            json_object_object_add(j, "id", json_object_new_string(hid[i].id));
            json_object_object_add(j, "name", json_object_new_string(hid[i].part[0].name));
            json_object_array_add(a, j);
        }
    }
    if (scopes & SCOPE_CAM) {
        struct periph_cam_dev cam[PERIPH_MAX_DEVS];
        for (int i = 0, n = scan_cam(cam); i < n; i++) {
            struct json_object *j = json_object_new_object(), *modes = json_object_new_array();
            json_object_object_add(j, "kind", json_object_new_string(kind_names[CAMERA]));
            json_object_object_add(j, "id", json_object_new_string(cam[i].id));
            json_object_object_add(j, "name", json_object_new_string(text_ok(cam[i].name, PERIPH_NAME_MAX) ? cam[i].name : cam[i].id));
            for (int k = 0; k < cam[i].nmodes; k++) {
                struct json_object *m = json_object_new_object();
                put_mode(m, &cam[i].modes[k]);
                json_object_array_add(modes, m);
            }
            json_object_object_add(j, "modes", modes);
            json_object_array_add(a, j);
        }
    }
    return a;
}

static int format_devices(struct json_object *a, char *out, size_t cap)
{
    size_t used = 0;
    out[0] = '\0';
    if (!a || json_object_array_length(a) > 2 * PERIPH_MAX_DEVS) return -1;
    for (size_t i = 0; i < json_object_array_length(a); i++) {
        struct json_object *j = json_object_array_get_idx(a, i);
        const char *id = jobj_str_strict(j, "id"), *name = jobj_str_strict(j, "name");
        enum kind kind = parse_kind(jobj_str_strict(j, "kind"));
        if (!kind || !dev_id_ok(id) || !text_ok(name, PERIPH_NAME_MAX)) return -1;
        struct periph_cam_mode mode;
        struct json_object *modes = jobj_arr(j, "modes");
        if (kind == CAMERA && (!modes || get_mode(json_object_array_get_idx(modes, 0), &mode, 1))) return -1;
        int n = kind == HID ? snprintf(out + used, cap - used, "%s\t%s\t%s\n", kind_names[kind], id, name) :
            snprintf(out + used, cap - used, "%s\t%s\t%s\t%ux%u@%u\n", kind_names[kind], id, name,
                     mode.width, mode.height, mode.fps);
        if (n < 0 || (size_t)n >= cap - used) return -1;
        used += (size_t)n;
    }
    return 0;
}

static void start_stream(struct peer *p)
{
    p->phase = STREAM;
    p->next_ping = base_monotonic_ms();
    d.dirty = 1;
    update_state();
}

static int control_frame(struct peer *p, struct json_object *j)
{
    const char *type = jobj_str_strict(j, "type");
    if (!type) return -1;
    if (p->phase == HELLO) {
        if (strcmp(type, "hello") || jobj_int_range(j, "v", 2, 2, NULL) || !jobj_arr(j, "caps")) return -1;
        p->phase = REQUEST;
        if (!p->outgoing) return 0;
        if (p->kind == NONE) return queue(p, PERIPH_MSG_JSON, "{\"type\":\"list\"}", 15);
        char req[192];
        int rn = p->mode.width ? snprintf(req, sizeof req,
                     "{\"type\":\"attach\",\"kind\":\"%s\",\"dev_id\":\"%s\",\"w\":%u,\"h\":%u,\"fps\":%u}",
                     kind_names[p->kind], p->dev_id, p->mode.width, p->mode.height, p->mode.fps) :
                 snprintf(req, sizeof req, "{\"type\":\"attach\",\"kind\":\"%s\",\"dev_id\":\"%s\"}",
                     kind_names[p->kind], p->dev_id);
        return rn <= 0 || (size_t)rn >= sizeof req || queue(p, PERIPH_MSG_JSON, req, (uint32_t)rn) ? -1 : 0;
    }
    if (!strcmp(type, "ping")) {
        int64_t send, received = realtime_ns();
        if (jobj_int_range(j, "t_send_ns", 1, INT64_MAX, &send)) return -1;
        char pong[128];
        int pn = snprintf(pong, sizeof pong, "{\"type\":\"pong\",\"t_send_ns\":%" PRId64 ",\"t_recv_ns\":%" PRId64 ",\"t_reply_ns\":%" PRId64 "}",
                          send, received, realtime_ns());
        return pn <= 0 || queue(p, PERIPH_MSG_JSON, pong, (uint32_t)pn) ? -1 : 0;
    }
    if (!strcmp(type, "pong")) {
        int64_t send, recv, reply, now = realtime_ns();
        if (jobj_int_range(j, "t_send_ns", 1, now, &send) || jobj_int_range(j, "t_recv_ns", 1, INT64_MAX, &recv) ||
            jobj_int_range(j, "t_reply_ns", recv, INT64_MAX, &reply)) return -1;
        if (send == p->ping_ns) {
            int64_t rtt = now - send - (reply - recv);
            if (rtt >= 0 && rtt / 2000 <= UINT32_MAX) p->clock_unc_us = (uint32_t)(rtt / 2000);
            p->ping_ns = 0;
        }
        p->missed_pongs = 0; /* Any answer shows the peer is still processing. */
        return 0;
    }
    if (!strcmp(type, "detach") && live(p)) return 1;
    if (!p->outgoing) {
        if (!strcmp(type, "list")) {
            struct json_object *res = json_object_new_object();
            json_object_object_add(res, "type", json_object_new_string("devices"));
            json_object_object_add(res, "devices", devices(d.share & p->record.scopes));
            return send_json(p, res);
        }
        if (strcmp(type, "attach")) return refuse(p, "Unknown peripheral request");
        if (p->phase == STREAM) return refuse(p, "Connection already has an attachment");
        enum kind kind = parse_kind(jobj_str_strict(j, "kind"));
        const char *id = jobj_str_strict(j, "dev_id");
        if (!kind || !dev_id_ok(id)) return refuse(p, "Invalid device request");
        if (!(d.share & p->record.scopes & (1u << kind)))
            return refuse(p, "Device class is not authorized by local policy and peer scope");
        struct json_object *res = json_object_new_object();
        json_object_object_add(res, "type", json_object_new_string("attached"));
        const char *error = "Device unavailable";
        int rc = -1;
        if (kind == HID) {
            struct periph_hid_dev hid[PERIPH_MAX_DEVS];
            for (int i = 0, n = scan_hid(hid); i < n; i++) {
                if (strcmp(hid[i].id, id)) continue;
                if (!(p->hid_export = periph_hid_export_open(&hid[i], p->slot, &p->adapter_fd, queue, p))) {
                    if (errno == EBUSY) error = "Device is held by another program";
                    break;
                }
                put_hid(res, &hid[i]);
                rc = 0;
                break;
            }
        } else {
            struct periph_cam_dev cam[PERIPH_MAX_DEVS];
            struct periph_cam_mode want = {0};
            if ((jobj_get(j, "w") || jobj_get(j, "h") || jobj_get(j, "fps")) && get_mode(j, &want, 0))
                error = "Invalid camera mode";
            else for (int i = 0, n = scan_cam(cam); i < n && rc; i++) {
                if (strcmp(cam[i].id, id)) continue;
                for (int k = 0; k < cam[i].nmodes; k++) {
                    const struct periph_cam_mode *m = &cam[i].modes[k];
                    if (want.width && (want.width != m->width || want.height != m->height || want.fps != m->fps)) continue;
                    if (!d.mock_cam && !(p->cam_export = periph_cam_export_open(
                            &cam[i], m, p->slot, &p->adapter_fd, queue, p))) continue;
                    put_mode(res, m);
                    rc = 0;
                    break;
                }
            }
        }
        if (rc < 0) { json_object_put(res); return refuse(p, error); }
        json_object_object_add(res, "slot", json_object_new_int64(p->slot));
        json_object_object_add(res, "kind", json_object_new_string(kind_names[kind]));
        json_object_object_add(res, "dev_id", json_object_new_string(id));
        if (send_json(p, res)) return -1;
        p->wire_slot = p->slot;
        p->kind = kind;
        base_copy_z(p->dev_id, sizeof p->dev_id, id);
        start_stream(p);
        return 0;
    }
    if (p->phase != REQUEST) return -1;
    char reply[PERIPH_CONTROL_MAX];
    if (!strcmp(type, "error")) {
        const char *reason = jobj_str_strict(j, "reason");
        snprintf(reply, sizeof reply, "error %s\n", text_ok(reason, 200) ? reason : "Peer refused the request");
    } else if (p->kind == NONE && !strcmp(type, "devices")) {
        if (format_devices(jobj_arr(j, "devices"), reply, sizeof reply)) return -1;
    } else if (p->kind != NONE && !strcmp(type, "attached")) {
        int64_t slot;
        const char *id = jobj_str_strict(j, "dev_id");
        if (!id || strcmp(id, p->dev_id) || parse_kind(jobj_str_strict(j, "kind")) != p->kind ||
            jobj_int_range(j, "slot", 1, UINT16_MAX, &slot)) return -1;
        p->wire_slot = (uint16_t)slot;
        if (p->kind == HID) {
            struct periph_hid_dev meta = {0};
            if (get_hid(j, &meta, 0) || !(p->hid_import = periph_hid_import_open(&meta, p->wire_slot, &p->adapter_fd, queue, p)))
                return -1;
        } else {
            struct periph_cam_mode mode;
            if (get_mode(j, &mode, 1) || (p->mode.width && (mode.width != p->mode.width ||
                mode.height != p->mode.height || mode.fps != p->mode.fps)) ||
                !(p->cam_import = periph_cam_import_open(p->record.name, p->dev_id, &mode, p->slot, d.meta)))
                return -1;
        }
        snprintf(reply, sizeof reply, "%u\n", p->slot);
        start_stream(p);
    } else return -1;
    ctl_reply(p->ctl, reply);
    p->ctl = -1;
    return p->phase == STREAM ? 0 : 1;
}

static short tls_wait(SSL *ssl, int rc)
{
    int error = SSL_get_error(ssl, rc);
    return error == SSL_ERROR_WANT_READ ? POLLIN : error == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
}

static void service_tls(struct peer *p, short events)
{
    const char *reason;
    if (p->phase <= HANDSHAKE) {
        if (p->phase == CONNECT) {
            int error;
            socklen_t len = sizeof error;
            if (getsockopt(p->fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0 || error) { reason = "Cannot connect to paired peer"; goto fail; }
            p->phase = HANDSHAKE;
        }
        ERR_clear_error();
        int rc = SSL_do_handshake(p->ssl);
        if (rc != 1) {
            if ((p->read_wait = tls_wait(p->ssl, rc))) return;
            reason = "TLS 1.3 handshake failed";
            goto fail;
        }
        if (pin_peer(p)) { reason = "Peer certificate or ALPN did not match the paired identity"; goto fail; }
        p->phase = HELLO;
        p->read_wait = POLLIN;
        static const char hello[] = "{\"type\":\"hello\",\"v\":2,\"caps\":[\"hid\",\"camera\"]}";
        if (!queue(p, PERIPH_MSG_JSON, hello, sizeof hello - 1)) return;
        reason = "Cannot queue protocol hello";
        goto fail;
    }
    if (events & (POLLERR | POLLNVAL)) { peer_close(p, "TLS transport write failed"); return; }
    if (p->head && p->read_wait != POLLOUT && (events & (p->write_wait | POLLHUP))) {
        while (p->head) {
            struct tx *m = p->head;
            size_t n;
            ERR_clear_error();
            int rc = SSL_write_ex(p->ssl, m->data + m->off, m->len - m->off, &n);
            if (rc != 1) {
                if ((p->write_wait = tls_wait(p->ssl, rc))) break;
                peer_close(p, "TLS transport write failed");
                return;
            }
            p->write_wait = POLLOUT;
            p->write_deadline = base_monotonic_ms() + SETUP_MS;
            if ((m->off += n) != m->len) continue;
            p->queued -= m->len;
            if (!(p->head = m->next)) p->tail = NULL;
            free(m);
        }
    }
    if (p->write_wait != POLLIN && ((events & (p->read_wait | POLLHUP)) || SSL_pending(p->ssl))) {
        /* Limit work per wake; other peers and stop-all must remain responsive. */
        int rc = 0;
        for (int i = 0; i < 32 && p->queued < HI_WATER; i++) {
            uint8_t *dst = p->rx ? p->rx : p->header;
            size_t target = p->rx ? p->frame.len : PERIPH_WIRE_HEADER, n;
            ERR_clear_error();
            int rd = SSL_read_ex(p->ssl, dst + p->rx_used, target - p->rx_used, &n);
            if (rd != 1) {
                p->read_wait = tls_wait(p->ssl, rd);
                rc = p->read_wait ? 0 : 1;
                break;
            }
            p->read_wait = POLLIN;
            if ((p->rx_used += n) != target) continue;
            p->rx_used = 0;
            if (!p->rx) {
                if (periph_wire_get_hdr(p->header, &p->frame) ||
                    (p->frame.type != PERIPH_MSG_JSON && (!live(p) ||
                     (p->frame.type == PERIPH_MSG_CAM_FRAME ? !p->cam_import :
                      p->frame.len > PERIPH_PAD_EVENTS_MAX_LEN))) ||
                    !(p->rx = malloc(p->frame.len))) { rc = -1; break; }
            } else {
                if (p->frame.type == PERIPH_MSG_JSON) {
                    struct json_object *j = jobj_parse_strict((const char *)p->rx, p->frame.len, 16, 1);
                    rc = json_object_is_type(j, json_type_object) ? control_frame(p, j) : -1;
                    json_object_put(j);
                } else {
                    uint8_t *buf = p->rx, type = p->frame.type;
                    uint32_t len = p->frame.len;
                    rc = -1;
                    if (len >= 2 && periph_get_be(buf, 2) == p->wire_slot) {
                        if (p->hid_export) rc = periph_hid_export_on_msg(p->hid_export, type, buf, len);
                        else if (p->hid_import) rc = periph_hid_import_on_msg(p->hid_import, type, buf, len);
                        else if (p->cam_import && type == PERIPH_MSG_CAM_FRAME) {
                            /* The camera sidecar uses a local slot, not the remote index. */
                            periph_put_be(buf, 2, p->slot);
                            rc = periph_cam_import_on_frame(p->cam_import, buf, len);
                        }
                    }
                }
                free(p->rx);
                p->rx = NULL;
                if (rc) break;
            }
        }
        if (rc) peer_close(p, rc < 0 ? "Invalid peripheral frame or local adapter failure" : NULL);
    }
    if (p->fd >= 0 && (events & POLLHUP)) peer_close(p, NULL);
    return;
fail:;
    unsigned long code = ERR_peek_last_error();
    char detail[160];
    if (code) ERR_error_string_n(code, detail, sizeof detail);
    fprintf(stderr, "periphd: %s%s%s\n", reason, code ? ": " : "", code ? detail : "");
    peer_close(p, reason);
}

static void tick(struct peer *p, const struct pollfd *adapter, int64_t now)
{
    int adapter_ready = live(p) && adapter->fd >= 0 && adapter->fd == p->adapter_fd &&
        adapter->revents && p->queued < HI_WATER;
    if (adapter_ready) {
        int rc = p->hid_export ? periph_hid_export_poll(p->hid_export) :
                 p->hid_import ? periph_hid_import_poll(p->hid_import) :
                 periph_cam_export_poll(p->cam_export, p->clock_unc_us);
        if (rc < 0 || (adapter->revents & (POLLERR | POLLHUP | POLLNVAL))) { peer_close(p, "Local peripheral disconnected"); return; }
    }
    if ((!live(p) && now >= p->deadline) || (p->head && now >= p->write_deadline)) { peer_close(p, "Peer timed out"); return; }
    if (!live(p)) return;
    if (now >= p->next_ping) {
        /* TCP alone notices a vanished peer only after minutes, while an
         * imported controller would keep its last buttons held. Closing
         * removes the uinput device, which releases them. */
        if (p->ping_ns && ++p->missed_pongs >= PING_MISSES) {
            peer_close(p, "Peer stopped answering keepalive pings");
            return;
        }
        p->ping_ns = realtime_ns();
        p->next_ping = now + d.ping_ms;
        char ping[64];
        int pn = snprintf(ping, sizeof ping, "{\"type\":\"ping\",\"t_send_ns\":%" PRId64 "}", p->ping_ns);
        if (pn <= 0 || queue(p, PERIPH_MSG_JSON, ping, (uint32_t)pn)) { peer_close(p, "Peer transmit queue is full"); return; }
    }
    if (d.mock_cam && !p->outgoing && p->kind == CAMERA && p->queued < HI_WATER && now >= p->mock_next) {
        p->mock_next = now + 1000 / mock_mode.fps;
        enum { PIXELS = 64 * 48 * 2 };
        uint8_t frame[PERIPH_CAM_FRAME_HDR_LEN + PIXELS];
        struct periph_cam_frame_hdr h = {
            .slot = p->wire_slot, .seq = ++p->mock_seq, .capture_ns_utc = realtime_ns(),
            .clock_unc_us = p->clock_unc_us, .width = mock_mode.width, .height = mock_mode.height,
            .fmt = mock_mode.fmt, .flags = PERIPH_CAM_FLAG_KEYFRAME, .data_len = PIXELS
        };
        periph_cam_hdr_pack(frame, &h);
        memset(frame + PERIPH_CAM_FRAME_HDR_LEN, 128, PIXELS);
        if (queue(p, PERIPH_MSG_CAM_FRAME, frame, sizeof frame)) peer_close(p, "Cannot send mock camera frame");
    }
}

static int endpoint(const char *s, unsigned min_port, int flags, struct addrinfo **out)
{
    const char *colon = strrchr(s, ':');
    char host[NI_MAXHOST];
    if (!colon || decimal(colon + 1, min_port, UINT16_MAX) < 0 || colon == s) return EAI_SERVICE;
    size_t len = (size_t)(colon - s);
    if (*s == '[') {
        if (len < 3 || colon[-1] != ']') return EAI_NONAME;
        s++;
        len -= 2;
    } else if (memchr(s, ':', len)) return EAI_NONAME;
    if (len >= sizeof host) return EAI_NONAME;
    memcpy(host, s, len);
    host[len] = '\0';
    const struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
        .ai_flags = AI_NUMERICSERV | flags };
    return getaddrinfo(host, colon + 1, &hints, out);
}

static int bind_address(const struct sockaddr *addr, socklen_t len, const char *ifname)
{
    int fd = socket(addr->sa_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP), one = 1;
    if (fd < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
        (ifname && setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifname, (socklen_t)strlen(ifname) + 1) < 0) ||
        (addr->sa_family == AF_INET6 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) < 0) ||
        bind(fd, addr, len) < 0 || listen(fd, PEER_MAX) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

static int eligible(const struct ifaddrs *a, int *tail)
{
    if (!a->ifa_addr || !(a->ifa_flags & IFF_UP)) return 0;
    *tail = !strcmp(a->ifa_name, "tailscale0");
    if (*tail) {
        char flags[32], *end;
        if (base_read_attr("/sys/class/net", a->ifa_name, "tun_flags", flags, sizeof flags) <= 0) return 0;
        unsigned long v = strtoul(flags, &end, 0);
        return !*end && (v & 3) == 1; /* IFF_TUN, not TAP. */
    }
    char path[PATH_MAX], driver[PATH_MAX];
    if (a->ifa_addr->sa_family != AF_INET6) return 0;
    int n = snprintf(path, sizeof path, "/sys/class/net/%s/device/driver", a->ifa_name);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    ssize_t size = readlink(path, driver, sizeof driver - 1);
    if (size <= 0 || (size_t)size == sizeof driver - 1) return 0;
    driver[size] = '\0';
    const char *base = strrchr(driver, '/');
    return !strcmp(base ? base + 1 : driver, "thunderbolt-net");
}

enum address_class { ADDRESS_DENIED, ADDRESS_LOOPBACK, ADDRESS_LINK, ADDRESS_TUNNEL };

static enum address_class address_class(const struct sockaddr *addr)
{
    if (addr->sa_family == AF_INET) {
        uint32_t ip = ntohl(((const struct sockaddr_in *)addr)->sin_addr.s_addr);
        if (ip >> 24 == 127) return ADDRESS_LOOPBACK;
        if (ip && ip >> 16 != 0xa9fe && ip < 0xe0000000u) return ADDRESS_TUNNEL;
    } else if (addr->sa_family == AF_INET6) {
        const struct in6_addr *ip = &((const struct sockaddr_in6 *)addr)->sin6_addr;
        if (IN6_IS_ADDR_LOOPBACK(ip)) return ADDRESS_LOOPBACK;
        if (IN6_IS_ADDR_LINKLOCAL(ip)) return ADDRESS_LINK;
        if (!IN6_IS_ADDR_UNSPECIFIED(ip) && !IN6_IS_ADDR_MULTICAST(ip) && !IN6_IS_ADDR_V4MAPPED(ip))
            return ADDRESS_TUNNEL;
    }
    return ADDRESS_DENIED;
}

static void listeners_reset(void)
{
    for (size_t i = 0; i < ARRAY_LEN(d.listeners); i++) {
        if (d.listeners[i] >= 0) close(d.listeners[i]);
        d.listeners[i] = -1;
    }
}

static void listeners_open(void)
{
    listeners_reset();
    if (!d.server) return;
    if (d.test) {
        struct addrinfo *a;
        int error = endpoint(d.test, 0, AI_NUMERICHOST, &a);
        if (error) { fprintf(stderr, "periphd: invalid test listen address: %s\n", gai_strerror(error)); return; }
        struct sockaddr_in *v4 = (struct sockaddr_in *)a->ai_addr;
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)a->ai_addr;
        int loopback = address_class(a->ai_addr) == ADDRESS_LOOPBACK;
        int fd = loopback ? bind_address(a->ai_addr, a->ai_addrlen, NULL) : -1;
        if (fd < 0 || getsockname(fd, a->ai_addr, &a->ai_addrlen) < 0) {
            fprintf(stderr, "periphd: cannot bind test listener %s: %s\n", d.test,
                    loopback ? strerror(errno) : "expected a loopback address");
            if (fd >= 0) close(fd);
        } else {
            char port[16];
            snprintf(port, sizeof port, "%u\n", ntohs(a->ai_family == AF_INET ? v4->sin_port : v6->sin6_port));
            if (conf_write_atomic(d.port_path, port, strlen(port), 0644) < 0) {
                fprintf(stderr, "periphd: cannot publish test port: %s\n", strerror(errno));
                close(fd);
            } else d.listeners[0] = fd;
        }
        freeaddrinfo(a);
        return;
    }
    struct ifaddrs *ifs;
    if (getifaddrs(&ifs) < 0) { fprintf(stderr, "periphd: getifaddrs: %s\n", strerror(errno)); return; }
    size_t i = 0;
    for (const struct ifaddrs *a = ifs; a && i < ARRAY_LEN(d.listeners); a = a->ifa_next) {
        int tail;
        if (!eligible(a, &tail)) continue;
        if (address_class(a->ifa_addr) != (tail ? ADDRESS_TUNNEL : ADDRESS_LINK)) continue;
        struct sockaddr_storage ss = {0};
        socklen_t len;
        if (a->ifa_addr->sa_family == AF_INET) {
            struct sockaddr_in *v = (struct sockaddr_in *)&ss;
            *v = *(struct sockaddr_in *)a->ifa_addr;
            v->sin_port = htons(d.port);
            len = sizeof *v;
        } else if (a->ifa_addr->sa_family == AF_INET6) {
            struct sockaddr_in6 *v = (struct sockaddr_in6 *)&ss;
            *v = *(struct sockaddr_in6 *)a->ifa_addr;
            v->sin6_port = htons(d.port);
            if (!tail && !(v->sin6_scope_id = if_nametoindex(a->ifa_name))) continue;
            len = sizeof *v;
        } else continue;
        int fd = bind_address((struct sockaddr *)&ss, len, a->ifa_name);
        if (fd >= 0) d.listeners[i++] = fd;
        else fprintf(stderr, "periphd: cannot bind %s on port %u: %s\n", a->ifa_name, d.port, strerror(errno));
    }
    freeifaddrs(ifs);
}

static void reload(void)
{
    uint16_t old_port = d.port;
    int had_server = d.server != NULL;
    char hid[24] = "", cam[24] = "", port[24] = "";
    const char *path = d.test ? env_default("LOCACHY_PERIPH_RC_PATH", NULL) : NULL;
    struct conf_field fields[] = { { "periph_share_hid", hid, sizeof hid, 0 },
        { "periph_share_camera", cam, sizeof cam, 0 }, { "periph_port", port, sizeof port, 0 } };
    int result = path ? conf_read_fields(path, fields, ARRAY_LEN(fields)) : rc_read_fields(fields, ARRAY_LEN(fields));
    if (result < 0) {
        fprintf(stderr, "periphd: cannot read %s; exports disabled: %s\n", path ? path : RC_CONF, strerror(errno));
        hid[0] = cam[0] = port[0] = '\0';
    }
    d.share = (!strcmp(hid, "controllers") ? SCOPE_HID : 0u) | (!strcmp(cam, "1") ? SCOPE_CAM : 0u);
    int parsed = decimal(port, 1, UINT16_MAX);
    if (*port && parsed < 0) fprintf(stderr, "periphd: invalid periph_port; using %u\n", LOCACHY_PERIPH_DEFAULT_PORT);
    d.port = (uint16_t)(parsed > 0 ? parsed : LOCACHY_PERIPH_DEFAULT_PORT);
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
        struct peer *p = &d.peers[i];
        if (live(p) && !p->outgoing && !(d.share & (1u << p->kind)))
            peer_close(p, "Local sharing was disabled");
    }
    int root = store_open(AT_FDCWD, d.store, 1);
    SSL_CTX *ctx = root < 0 ? NULL : tls_context(root, 1, 0);
    if (root >= 0) close(root);
    SSL_CTX_free(d.server);
    d.server = ctx;
    if (!ctx) fprintf(stderr, "periphd: cannot load private host certificate and key from %s; network listener disabled (pair a host and reload)\n", d.store);
    if (!d.test || !had_server || !ctx || old_port != d.port) listeners_open();
    update_state();
}

static int admit_operator(const struct base_peer_id *id, const char *path, void *arg)
{
    (void)id; (void)arg;
    return !strstr(path, "app_") && !strstr(path, "locachy-compute") &&
           !strstr(path, "service_tailnet_ssh") && !strstr(path, "tailnet-ssh");
}

/* Called as soon as a connection is accepted, so a local process that is not
 * the operator is refused at once and never holds a request slot. Returns 1
 * if an admitted connection has not sent its request yet; otherwise the
 * connection is answered and closed (or handed to a peer session). */
static int control(int fd)
{
    struct ucred cred;
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) || len != sizeof cred || cred.pid <= 0)
        goto denied;
    if (cred.uid) {
        const struct base_unix_policy policy = { .uids = &d.primary_uid, .nuids = 1,
            .flags = BASE_UNIX_ALLOW_NO_PIDFD, .admit = admit_operator };
        struct base_unix_peer peer;
        if (cred.uid != d.primary_uid || base_unix_peer(fd, &policy, &peer)) goto denied;
        base_unix_peer_close(&peer);
    }

    char req[2048], reply[PERIPH_CONTROL_MAX], *v[9];
    ssize_t size = base_packet_recv(fd, req, sizeof req - 1, NULL, 0, NULL, MSG_DONTWAIT);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
    int n = size > 0 ? base_packet_fields(req, (size_t)size, v, ARRAY_LEN(v)) : -1;
    const char *error = "Invalid control command";
    reply[0] = '\0';
    if (n == 1 && !strcmp(v[0], "status")) {
        status_text(reply, sizeof reply, 0);
        error = NULL;
    } else if (n == 1 && !strcmp(v[0], "list")) {
        struct json_object *a = devices(SCOPE_HID | SCOPE_CAM);
        error = format_devices(a, reply, sizeof reply) ? "Cannot list local devices" : NULL;
        json_object_put(a);
    } else if (n == 1 && !strcmp(v[0], "sessions")) {
        size_t used = 0;
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
            const struct peer *p = &d.peers[i];
            if (!live(p)) continue;
            int w = snprintf(reply + used, sizeof reply - used, "%u\t%s\t%s\t%s\t%s\t%" PRIu32 "\n",
                p->slot, p->outgoing ? "import" : "export", kind_names[p->kind], p->dev_id, p->record.name, p->clock_unc_us);
            if (w < 0 || (size_t)w >= sizeof reply - used) { ctl_reply(fd, "error Session list is too large\n"); return 0; }
            used += (size_t)w;
        }
        error = NULL;
    } else if (n == 1 && !strcmp(v[0], "stop-all")) {
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) peer_close(&d.peers[i], "Stopped by the host operator");
        update_state();
        error = NULL;
    } else if (n == 2 && !strcmp(v[0], "detach")) {
        int slot = decimal(v[1], 1, PEER_MAX);
        error = "No active session in that slot";
        if (slot > 0 && live(&d.peers[slot - 1])) {
            peer_close(&d.peers[slot - 1], "Detached by the host operator");
            update_state();
            error = NULL;
        }
    } else if (n > 0 && (!strcmp(v[0], "remote-list") || !strcmp(v[0], "attach"))) {
        int list = !strcmp(v[0], "remote-list");
        size_t peer_len = n >= 2 ? strspn(v[1], lowercase_hex) : 0;
        enum kind kind = !list && n >= 4 ? parse_kind(v[3]) : NONE;
        int w = 0, h = 0, fps = 0;
        struct periph_cam_mode mode = {0};
        struct addrinfo *a = NULL;
        struct peer_record r;
        SSL_CTX *ctx = NULL;
        if ((list ? n != 3 : n != 5 && n != 8) || peer_len < 16 || peer_len > 32 || v[1][peer_len])
            error = "Invalid peer request";
        else if (!list && (!kind || !dev_id_ok(v[4])))
            error = "Invalid device";
        else if (!list && n == 8 && (kind != CAMERA ||
                 (w = decimal(v[5], 1, UINT16_MAX)) < 0 || (h = decimal(v[6], 1, UINT16_MAX)) < 0 ||
                 (fps = decimal(v[7], 1, UINT16_MAX)) < 0))
            error = "Invalid camera mode";
        else if (endpoint(v[2], 1, AI_NUMERICHOST, &a))
            error = "Expected a numeric host:port endpoint";
        else {
            if (!list && n == 8) mode = (struct periph_cam_mode){ .width = (uint16_t)w, .height = (uint16_t)h, .fps = (uint16_t)fps };
            int root = store_open(AT_FDCWD, d.store, 1);
            if (root >= 0) {
                int client = store_open(root, "client", 1), err = errno;
                int bundle = client < 0 ? -1 : store_open(client, v[1], 1);
                if (client >= 0) { err = errno; close(client); }
                if (bundle >= 0) {
                    if (!record_read(bundle, "peer.json", v[1], 1, &r)) ctx = tls_context(bundle, 0, 1);
                    close(bundle);
                } else if (err == ENOENT) {
                    char file[sizeof r.id + 5];
                    snprintf(file, sizeof file, "%s.json", v[1]);
                    int dir = store_open(root, "peers", 1);
                    if (dir >= 0) {
                        if (!record_read(dir, file, v[1], 1, &r)) ctx = tls_context(root, 0, 0);
                        close(dir);
                    }
                }
                close(root);
            }
            if (!ctx) {
                freeaddrinfo(a);
                error = "No valid client identity and certificate pin for this paired peer; "
                        "save its pairing token with locachy-pair export-client";
            } else {
                int sfd = socket(a->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP);
                enum address_class cls = address_class(a->ai_addr);
                int allowed = sfd >= 0 && (d.test ? cls == ADDRESS_LOOPBACK : 0);
                if (sfd >= 0 && !d.test) {
                    unsigned int zone = cls == ADDRESS_LINK ? ((const struct sockaddr_in6 *)a->ai_addr)->sin6_scope_id : 0;
                    struct ifaddrs *ifs;
                    if ((zone || cls == ADDRESS_TUNNEL) && getifaddrs(&ifs) == 0) {
                        for (const struct ifaddrs *it = ifs; it; it = it->ifa_next) {
                            int tail;
                            if (!it->ifa_addr || it->ifa_addr->sa_family != a->ai_family || !eligible(it, &tail)) continue;
                            if (zone ? tail || if_nametoindex(it->ifa_name) != zone : !tail) continue;
                            if (setsockopt(sfd, SOL_SOCKET, SO_BINDTODEVICE, it->ifa_name, (socklen_t)strlen(it->ifa_name) + 1) == 0) {
                                allowed = 1;
                                break;
                            }
                        }
                        freeifaddrs(ifs);
                    }
                }
                int connected = allowed && connect(sfd, a->ai_addr, a->ai_addrlen) == 0;
                int connect_error = errno;
                freeaddrinfo(a);
                if (!allowed || (!connected && connect_error != EINPROGRESS)) {
                    if (sfd >= 0) close(sfd);
                    SSL_CTX_free(ctx);
                    error = allowed ? "Cannot connect to paired peer" : "No permitted Tailscale or Thunderbolt route to peer";
                } else {
                    struct peer *p = peer_new(sfd, ctx, NULL);
                    SSL_CTX_free(ctx);
                    if (!p) error = "Cannot create TLS session (connection limit or TLS setup failure)";
                    else {
                        if (!connected) p->phase = CONNECT;
                        p->ctl = fd;
                        p->record = r;
                        p->kind = kind;
                        p->mode = mode;
                        if (!list) base_copy_z(p->dev_id, sizeof p->dev_id, v[4]);
                        return 0; /* The live TLS operation now owns fd. */
                    }
                }
            }
        }
    }
    if (error) snprintf(reply, sizeof reply, "error %s\n", error);
    ctl_reply(fd, reply);
    return 0;
denied:
    ctl_reply(fd, "error Only root and the local host operator may control peripheral sharing\n");
    return 0;
}

static void signal_event(int sig, void *arg)
{
    (void)arg;
    if (sig == SIGHUP) d.reload = 1;
    else d.stop = 1;
}

static void wait_until(int *timeout, int64_t now, int64_t at)
{
    uint64_t left = at > now ? (uint64_t)at - (uint64_t)now : 0;
    if (left <= INT_MAX && (*timeout < 0 || left < (unsigned)*timeout)) *timeout = (int)left;
}

static int cli(int argc, const char **argv)
{
    const char *v[9] = {0};
    char req[2048], result[PERIPH_CONTROL_MAX + 3], address[NI_MAXHOST + 16];
    if (argc < 1 || argc > 8) {
        fprintf(stderr, "%s\n", _("Usage: locachy-periph status | list | sessions | remote-list PEER HOST:PORT | attach PEER HOST:PORT hid|camera DEVICE [WIDTH HEIGHT FPS] | detach SLOT | stop-all"));
        return 2;
    }
    for (int i = 0; i < argc; i++) v[i] = argv[i];
    /* Resolve only in the CLI: DNS must not delay emergency local control. */
    if (argc >= 3 && (!strcmp(v[0], "attach") || !strcmp(v[0], "remote-list"))) {
        struct addrinfo *a;
        int rc = endpoint(v[2], 1, 0, &a);
        if (rc) { fprintf(stderr, "locachy-periph: %s: %s\n", v[2], gai_strerror(rc)); return 1; }
        char host[NI_MAXHOST], port[NI_MAXSERV];
        rc = getnameinfo(a->ai_addr, a->ai_addrlen, host, sizeof host, port, sizeof port, NI_NUMERICHOST | NI_NUMERICSERV);
        int family = a->ai_family;
        freeaddrinfo(a);
        if (rc) { fprintf(stderr, "locachy-periph: %s\n", gai_strerror(rc)); return 1; }
        snprintf(address, sizeof address, family == AF_INET6 ? "[%s]:%.5s" : "%s:%.5s", host, port);
        v[2] = address;
    }
    ssize_t len = base_packet_pack(req, sizeof req, v);
    if (len < 0) { fprintf(stderr, "locachy-periph: %s\n", _("Control request is too long")); return 2; }
    int n = base_unix_exchange(env_default("LOCACHY_PERIPH_SOCK_PATH", LOCACHY_PERIPH_SOCK),
                               req, (size_t)len, result, sizeof result, SETUP_MS + 1000);
    if (n < 0) { fprintf(stderr, "locachy-periph: %s\n", strerror(errno)); return 1; }
    if (!strncmp(result, "error ", 6)) { fputs(result + 6, stderr); return 1; }
    if (strncmp(result, "ok\n", 3)) { fprintf(stderr, "%s\n", _("Peripheral daemon did not reply")); return 1; }
    return fputs(result + 3, stdout) == EOF;
}

int main(int argc, const char **argv)
{
    const char *name = strrchr(argv[0], '/');
    if (argc >= 2 && !strcmp(argv[1], "--ctl")) return cli(argc - 2, argv + 2);
    if (!strcmp(name ? name + 1 : argv[0], "locachy-periph")) return cli(argc - 1, argv + 1);
    static const char *const env_names[] = {
        "LOCACHY_PERIPH_PEERS_DIR", "LOCACHY_PERIPH_SOCK_PATH", "LOCACHY_PERIPH_STATE_PATH",
        "LOCACHY_PERIPH_PID_PATH", "LOCACHY_PERIPH_META_DIR", "LOCACHY_PERIPH_SYSFS_INPUT",
        "LOCACHY_PERIPH_DEV_ROOT", "LOCACHY_PERIPH_TEST_LISTEN",
    };
    static const char *const env_defs[] = {
        "/etc/locachy/peers", LOCACHY_PERIPH_SOCK, LOCACHY_PERIPH_STATE,
        LOCACHY_PERIPH_PID, "/run/locachy", NULL, NULL, NULL,
    };
    const char **env_dst[] = { &d.store, &d.sock, &d.state, &d.pid, &d.meta, &d.sysfs, &d.dev, &d.test };
    for (size_t i = 0; i < ARRAY_LEN(env_dst); i++) *env_dst[i] = env_default(env_names[i], env_defs[i]);
    d.mock_hid = d.test ? env_default("LOCACHY_PERIPH_TEST_MOCK_HID", NULL) : NULL;
    d.mock_cam = d.test && !strcmp(env_default("LOCACHY_PERIPH_TEST_MOCK_CAM", "0"), "1");
    /* A shorter keepalive lets the loopback test observe a silent peer. */
    d.ping_ms = d.test ? decimal(env_default("LOCACHY_PERIPH_TEST_PING_MS", ""), 100, PING_MS) : PING_MS;
    if (d.ping_ms < 0) d.ping_ms = PING_MS;
    d.primary_uid = d.test && geteuid() ? geteuid() : 1000;
    d.sig = d.route = d.control = -1;
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) d.peers[i].fd = -1;
    for (size_t i = 0; i < ARRAY_LEN(d.listeners); i++) d.listeners[i] = -1;
    char parent[PATH_MAX];
    if (d.test && (base_path_parent(d.state, parent, sizeof parent) ||
        base_path_join(d.port_path, sizeof d.port_path, parent, "periphd.port"))) {
        fprintf(stderr, "periphd: invalid test state path: %s\n", strerror(errno));
        return 1;
    }
    const int signals[] = { SIGTERM, SIGINT, SIGHUP };
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR ||
        (d.sig = base_signalfd_open(signals, ARRAY_LEN(signals), 1, NULL)) < 0) {
        fprintf(stderr, "periphd: cannot register signals: %s\n", strerror(errno));
        return 1;
    }
    int fd = open(d.pid, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || flock(fd, LOCK_EX | LOCK_NB) < 0) {
        fprintf(stderr, "periphd: cannot own PID file %s: %s\n", d.pid, strerror(errno));
        if (fd >= 0) close(fd);
        close(d.sig);
        return 1;
    }
    char pid[32];
    snprintf(pid, sizeof pid, "%ld\n", (long)getpid());
    int result = 1;
    if (fchmod(fd, 0644) < 0 || ftruncate(fd, 0) < 0 || base_write_all(fd, pid, strlen(pid), 0) < 0 ||
        (d.control = base_unix_listen(d.sock, SOCK_SEQPACKET | SOCK_NONBLOCK, 0666)) < 0) {
        fprintf(stderr, "periphd: cannot publish PID or control socket: %s\n", strerror(errno));
        goto done;
    }
    if (!d.test) {
        d.route = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
        const struct sockaddr_nl addr = { .nl_family = AF_NETLINK,
            .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR };
        if (d.route < 0 || bind(d.route, (const struct sockaddr *)&addr, sizeof addr) < 0) {
            fprintf(stderr, "periphd: cannot watch interface changes; reload after a link change: %s\n", strerror(errno));
            if (d.route >= 0) close(d.route);
            d.route = -1;
        }
    }
    d.dirty = 1;
    reload();
    struct { int fd; int64_t deadline; } cmd[CTL_MAX];
    for (size_t i = 0; i < ARRAY_LEN(cmd); i++) cmd[i].fd = -1;
    result = 0;
    while (!d.stop) {
        enum { SIGNAL, CONTROL, ROUTE, LISTENER, CMD = LISTENER + LISTENER_MAX, TCP = CMD + CTL_MAX,
               ADAPTER = TCP + PEER_MAX, PENDING = ADAPTER + PEER_MAX, COUNT = PENDING + PEER_MAX };
        struct pollfd f[COUNT];
        uint64_t generations[PEER_MAX] = {0};
        int tls_pending[PEER_MAX] = {0};
        for (size_t i = 0; i < ARRAY_LEN(f); i++) f[i] = (struct pollfd){ .fd = -1 };
        f[SIGNAL] = (struct pollfd){ d.sig, POLLIN, 0 };
        f[ROUTE] = (struct pollfd){ d.route, POLLIN, 0 };
        for (size_t i = 0; i < ARRAY_LEN(d.listeners); i++) f[LISTENER + i] = (struct pollfd){ d.listeners[i], POLLIN, 0 };
        int timeout = -1, free_cmd = 0;
        int64_t now = base_monotonic_ms();
        for (size_t i = 0; i < ARRAY_LEN(cmd); i++) if (cmd[i].fd >= 0) {
            f[CMD + i] = (struct pollfd){ cmd[i].fd, POLLIN, 0 };
            wait_until(&timeout, now, cmd[i].deadline);
        } else free_cmd = 1;
        /* With every slot waiting, new connections stay in the backlog rather
         * than waking the loop; a slot frees within SETUP_MS. */
        f[CONTROL] = (struct pollfd){ free_cmd ? d.control : -1, POLLIN, 0 };
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
            struct peer *p = &d.peers[i];
            if (p->fd < 0) continue;
            generations[i] = p->generation;
            short ev = p->phase <= HANDSHAKE ? p->read_wait : p->write_wait == POLLIN ? POLLIN :
                p->read_wait == POLLOUT ? POLLOUT : (p->queued < HI_WATER ? POLLIN : 0) | (p->head ? POLLOUT : 0);
            f[TCP + i] = (struct pollfd){ p->fd, ev, 0 };
            f[PENDING + i] = (struct pollfd){ p->ctl, POLLIN, 0 };
            tls_pending[i] = p->phase > HANDSHAKE && p->read_wait == POLLIN && p->write_wait != POLLIN &&
                             p->queued < HI_WATER && SSL_pending(p->ssl);
            if (tls_pending[i]) timeout = 0;
            if (p->head) wait_until(&timeout, now, p->write_deadline);
            if (!live(p)) { wait_until(&timeout, now, p->deadline); continue; }
            wait_until(&timeout, now, p->next_ping);
            if (p->queued < HI_WATER) {
                f[ADAPTER + i] = (struct pollfd){ p->adapter_fd, POLLIN, 0 };
                if (d.mock_cam && !p->outgoing && p->kind == CAMERA) wait_until(&timeout, now, p->mock_next);
            }
        }
        int rc = poll(f, ARRAY_LEN(f), timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "periphd: poll: %s\n", strerror(errno));
            result = 1;
            break;
        }
        now = base_monotonic_ms();
        if (f[SIGNAL].revents && base_signalfd_drain(d.sig, signal_event, NULL) < 0) { result = 1; break; }
        if (d.stop) break;
        for (size_t i = 0; i < ARRAY_LEN(cmd); i++) if (cmd[i].fd >= 0) {
            if (f[CMD + i].revents & POLLIN) { if (!control(cmd[i].fd)) cmd[i].fd = -1; }
            else if (f[CMD + i].revents || now >= cmd[i].deadline) { close(cmd[i].fd); cmd[i].fd = -1; }
        }
        /* Accept requests before servicing remote data; an already queued
         * emergency command takes effect before an adapter can send again. */
        if (f[CONTROL].revents & POLLIN) for (size_t i = 0; i < ARRAY_LEN(cmd); i++) {
            if (cmd[i].fd >= 0) continue;
            int cfd = accept4(d.control, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (cfd < 0) break;
            if (control(cfd)) { cmd[i].fd = cfd; cmd[i].deadline = now + SETUP_MS; }
        }
        if (d.reload) { reload(); d.reload = 0; }
        else if (f[ROUTE].revents & POLLIN) {
            char buf[8192];
            for (int i = 0; i < 16 && recv(d.route, buf, sizeof buf, MSG_DONTWAIT) >= 0; i++) {}
            listeners_open();
        } else for (size_t i = 0; i < ARRAY_LEN(d.listeners); i++) if (f[LISTENER + i].revents & POLLIN) {
            struct sockaddr_storage from = {0};
            socklen_t from_len = sizeof from;
            int lfd = accept4(d.listeners[i], (struct sockaddr *)&from, &from_len, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (lfd >= 0) (void)peer_new(lfd, d.server, &from);
        }
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
            struct peer *p = &d.peers[i];
            if (p->fd < 0 || generations[i] != p->generation) continue;
            if (p->ctl >= 0 && f[PENDING + i].fd == p->ctl && f[PENDING + i].revents) {
                peer_close(p, "Local client disconnected");
                continue;
            }
            if (f[TCP + i].fd == p->fd && (f[TCP + i].revents || tls_pending[i]))
                service_tls(p, f[TCP + i].revents);
            if (p->fd >= 0) tick(p, &f[ADAPTER + i], now);
        }
        update_state();
    }
    for (size_t i = 0; i < ARRAY_LEN(cmd); i++) if (cmd[i].fd >= 0) close(cmd[i].fd);
done:
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) peer_close(&d.peers[i], "Peripheral daemon is stopping");
    update_state();
    listeners_reset();
    SSL_CTX_free(d.server);
    if (d.route >= 0) close(d.route);
    if (d.control >= 0) { close(d.control); unlink(d.sock); }
    if (d.test) unlink(d.port_path);
    unlink(d.pid);
    close(fd);
    close(d.sig);
    return result;
}
