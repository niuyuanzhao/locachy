/* Local operator control and paired TLS transport for peripheral adapters. */
#include "file-io.h"
#include "net-util.h"
#include "peers.h"
#include "internal.h"
#include "json-helpers.h"
#include "tls.h"
#include "periph-internal.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <limits.h>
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
#include <sys/inotify.h>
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
_Static_assert(BASE_PEER_HID == 1u << HID && BASE_PEER_CAMERA == 1u << CAMERA, "device kind and scope bits must agree");

/* One attachment per connection. The exporting endpoint assigns the wire
 * slot; the local slot belongs to this daemon, including its metadata file. */
struct peer {
    struct base_tls_io net;
    int ctl, outgoing, adapter_fd;
    enum phase phase;
    struct base_peer_record record;
    uint8_t pin[32];
    struct base_tx_queue tx;
    size_t rx_used;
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
    union {
        struct hid_session *hid;
        struct periph_cam_session *cam;
    };
};

static struct daemon {
    const char *store, *sock, *state, *pid, *meta, *sysfs, *dev, *test, *mock_hid;
    const struct periph_cam_dev *mock_cam;
    char port_path[PATH_MAX];
    unsigned share;
    uint16_t port;
    uid_t primary_uid;
    uint64_t next_generation;
    int64_t refusal_logged;
    int stop, reload, dirty, ping_ms;
    int control, sig, route, store_dir, store_watch, peers_watch, records, listeners[LISTENER_MAX];
    SSL_CTX *server;
    struct peer peers[PEER_MAX];
} d;

static const struct { unsigned char length, name[sizeof LOCACHY_PERIPH_ALPN]; } alpn = {
    sizeof LOCACHY_PERIPH_ALPN - 1, LOCACHY_PERIPH_ALPN
};
enum { MOCK_CAM_WIDTH = 64, MOCK_CAM_HEIGHT = 48, MOCK_CAM_BYTES = MOCK_CAM_WIDTH * MOCK_CAM_HEIGHT * 2 };
static const struct periph_cam_dev mock_camera = {
    .id = "cam-test", .name = "Test Camera", .nmodes = 1,
    .modes = { { PERIPH_CAM_FMT_YUYV, MOCK_CAM_WIDTH, MOCK_CAM_HEIGHT, 30 } },
};

static const char *env_default(const char *name, const char *fallback)
{
    const char *s = getenv(name);
    return s && *s ? s : fallback;
}

static const char *const kind_names[] = { [HID] = "hid", [CAMERA] = "camera" };

enum ctl_op { CTL_STATUS, CTL_LIST, CTL_SESSIONS, CTL_STOP_ALL, CTL_DETACH, CTL_REMOTE_LIST, CTL_ATTACH };
static const char *const ctl_ops[] = {
    [CTL_STATUS] = "status", [CTL_LIST] = "list", [CTL_SESSIONS] = "sessions", [CTL_STOP_ALL] = "stop-all",
    [CTL_DETACH] = "detach", [CTL_REMOTE_LIST] = "remote-list", [CTL_ATTACH] = "attach",
};

static enum kind parse_kind(const char *s)
{
    int i = base_text_index(kind_names + HID, 0, CAMERA - HID + 1, s);
    return i < 0 ? NONE : (enum kind)(HID + i);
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

static void publish_state(char *out, size_t size)
{
    int file = !out;
    char text[256];
    if (file) {
        if (!d.dirty) return;
        out = text;
        size = sizeof text;
    }
    unsigned n[2][2] = {{0}}, total = 0;
    const char *peer = "";
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
        const struct peer *p = &d.peers[i];
        if (p->net.fd < 0 || p->phase != STREAM) continue;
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
    if (file) {
        snprintf(out, size, "state=\"%s\"\nexports_hid=\"%u\"\nexports_cam=\"%u\"\nimports_hid=\"%u\"\nimports_cam=\"%u\"\nsummary=\"%s\"\n",
                 total ? "active" : "idle", n[0][0], n[0][1], n[1][0], n[1][1], summary);
        if (conf_write_atomic(d.state, out, strlen(out), 0644) < 0)
            fprintf(stderr, "periphd: cannot publish %s: %s\n", d.state, strerror(errno));
        d.dirty = 0;
    } else if (total)
        snprintf(out, size, "active exports_hid=%u exports_cam=%u imports_hid=%u imports_cam=%u summary=%s\n",
                 n[0][0], n[0][1], n[1][0], n[1][1], summary);
    else snprintf(out, size, "idle\n");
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
    if (p->net.fd < 0) return;
    if (p->phase == STREAM) {
        d.dirty = 1;
        if (reason) fprintf(stderr, "periphd: slot %u (%s): %s\n", p->slot, p->record.id, reason);
    }
    if (p->kind == HID) periph_hid_close(p->hid);
    else if (p->kind == CAMERA) periph_cam_close(p->cam);
    if (p->ctl >= 0) {
        char msg[256];
        snprintf(msg, sizeof msg, "error %s\n", reason ? reason : "Peer disconnected before replying");
        ctl_reply(p->ctl, msg);
    }
    if (p->net.ssl && SSL_is_init_finished(p->net.ssl)) { ERR_clear_error(); (void)SSL_shutdown(p->net.ssl); }
    SSL_free(p->net.ssl);
    close(p->net.fd);
    base_tx_clear(&p->tx);
    free(p->rx);
    *p = (struct peer){ .net.fd = -1, .ctl = -1 };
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
            if (p->net.fd < 0 || p->outgoing) continue;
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
        if (p->net.fd >= 0) continue;
        *p = (struct peer){ .net = { .fd = fd, .read_wait = outgoing ? POLLOUT : POLLIN },
                            .ctl = -1, .adapter_fd = -1, .outgoing = outgoing, .slot = (uint16_t)(i + 1),
                            .phase = HANDSHAKE, .deadline = base_monotonic_ms() + SETUP_MS,
                            .clock_unc_us = UINT32_MAX, .generation = ++d.next_generation };
        memcpy(p->source, source, sizeof source);
        p->net.ssl = SSL_new(ctx);
        if (!p->net.ssl || !SSL_set_fd(p->net.ssl, fd)) { peer_close(p, NULL); return NULL; }
        if (outgoing) SSL_set_connect_state(p->net.ssl);
        else SSL_set_accept_state(p->net.ssl);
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

static int chain_ok(int ok, X509_STORE_CTX *ctx) { (void)ok; (void)ctx; return 1; }
static int no_passphrase(char *buf, int size, int writing, void *arg) { (void)buf; (void)size; (void)writing; (void)arg; return 0; }

static SSL_CTX *tls_context(int dir, int server, int bundle)
{
    ERR_clear_error();
    const char *files[] = { bundle ? "client-cert.pem" : "host-cert.pem", bundle ? "client-key.pem" : "host-key.pem" };
    BIO *bio[ARRAY_LEN(files)] = {0};
    for (size_t i = 0; i < ARRAY_LEN(files); i++) {
        int fd = base_peer_open(dir, files[i], 0);
        if (fd >= 0 && !(bio[i] = BIO_new_fd(fd, BIO_CLOSE))) close(fd);
    }
    X509 *cert = bio[0] ? PEM_read_bio_X509(bio[0], NULL, NULL, NULL) : NULL;
    EVP_PKEY *key = bio[1] ? PEM_read_bio_PrivateKey(bio[1], NULL, no_passphrase, NULL) : NULL;
    SSL_CTX *ctx = NULL;
    if (cert && key) {
        /* Keep the server's ALPN callback behavior; pin_peer rejects absent ALPN. */
        const unsigned char *wire = server ? NULL : (const unsigned char *)&alpn;
        ctx = base_tls_ctx_new(server, TLS1_3_VERSION, TLS1_3_VERSION, wire, wire ? 1u + alpn.length : 0);
    }
    if (ctx && (!SSL_CTX_use_certificate(ctx, cert) || !SSL_CTX_use_PrivateKey(ctx, key) ||
                !SSL_CTX_check_private_key(ctx))) { SSL_CTX_free(ctx); ctx = NULL; }
    for (size_t i = 0; i < ARRAY_LEN(bio); i++) BIO_free(bio[i]);
    X509_free(cert);
    EVP_PKEY_free(key);
    if (!ctx) return NULL;
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, chain_ok);
    SSL_CTX_set_mode(ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (server) SSL_CTX_set_alpn_select_cb(ctx, base_tls_alpn_select, (void *)&alpn);
    return ctx;
}

static int pin_peer(struct peer *p)
{
    const unsigned char *selected;
    unsigned int n;
    SSL_get0_alpn_selected(p->net.ssl, &selected, &n);
    X509 *cert = SSL_get0_peer_certificate(p->net.ssl);
    if (!cert || n != alpn.length || memcmp(selected, alpn.name, n) || SSL_session_reused(p->net.ssl)) return -1;
    uint8_t pin[EVP_MAX_MD_SIZE];
    if (!X509_digest(cert, EVP_sha256(), pin, &n) || n != sizeof p->pin) return -1;
    if (p->outgoing) return CRYPTO_memcmp(pin, p->pin, n) ? -1 : 0;
    if (d.records < 0) return -1;
    int fd = openat(d.records, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    if (!dir) { if (fd >= 0) close(fd); return -1; }
    int found = 0;
    for (struct dirent *e; (e = readdir(dir));) {
        char id[BASE_PEER_ID_SIZE];
        if (base_peer_file_id(e->d_name, id) < 0) continue;
        struct base_peer_record r;
        uint8_t expected[sizeof p->pin];
        if (base_peer_record_read(fd, e->d_name, id, BASE_PEER_CLIENT_PIN, &r, expected, sizeof expected) < 0 ||
            CRYPTO_memcmp(pin, expected, sizeof expected)) continue;
        if (found) { found = 0; break; } /* Ambiguous identity is not trusted. */
        p->record = r;
        memcpy(p->pin, pin, sizeof p->pin);
        found = 1;
    }
    closedir(dir);
    return found ? 0 : -1;
}

static int queue(void *ctx, uint8_t type, const void *payload, uint32_t len)
{
    struct peer *p = ctx;
    size_t n = PERIPH_WIRE_HEADER + (size_t)len;
    if (len > PERIPH_FRAME_MAX || n > TX_LIMIT - p->tx.bytes) { errno = ENOBUFS; return -1; }
    uint8_t header[PERIPH_WIRE_HEADER];
    periph_wire_put_hdr(header, type, len);
    if (base_tx_push(&p->tx, header, sizeof header, payload, len, 0) < 0) return -1;
    if (p->tx.count == 1) p->write_deadline = base_monotonic_ms() + SETUP_MS;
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

enum mode_io { MODE_REQUEST, MODE_REPLY, MODE_WRITE };

static int mode_io(struct json_object *j, struct periph_cam_mode *mode, enum mode_io op)
{
    static const char *const keys[] = { "w", "h", "fps", "fmt" };
    uint16_t values[ARRAY_LEN(keys)] = {0};
    if (op == MODE_WRITE) {
        const uint16_t fields[] = { mode->width, mode->height, mode->fps, mode->fmt };
        for (size_t i = 0; i < ARRAY_LEN(keys) - !mode->fmt; i++)
            json_object_object_add(j, keys[i], json_object_new_int(fields[i]));
        return 0;
    }
    if (op == MODE_REQUEST && !jobj_get(j, keys[0]) && !jobj_get(j, keys[1]) && !jobj_get(j, keys[2])) {
        *mode = (struct periph_cam_mode){0};
        return 0;
    }
    for (size_t i = 0; i < ARRAY_LEN(keys) - (op == MODE_REQUEST); i++) {
        int64_t v;
        int format = i == 3;
        if (jobj_int_range(j, keys[i], format ? PERIPH_CAM_FMT_MJPEG : 1,
                          format ? PERIPH_CAM_FMT_HEVC : UINT16_MAX, &v)) return -1;
        values[i] = (uint16_t)v;
    }
    *mode = (struct periph_cam_mode){ (uint8_t)values[3], values[0], values[1], values[2] };
    return 0;
}

static const char *const hid_numbers[] = { "bustype", "vid", "pid", "version" };
static const char *const axis_fields[] = { "value", "min", "max", "fuzz", "flat", "res" };
static const char *const part_flags[] = { "accel", "timestamp" };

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
        const struct json_field flags[] = {
            { part_flags[0], JSON_F_BOOL, &p->accel, 0, JSON_F_REQUIRED },
            { part_flags[1], JSON_F_BOOL, &p->timestamp, 0, JSON_F_REQUIRED },
        };
        if (jobj_decode_fields(o, flags, ARRAY_LEN(flags))) return -1;
        const struct { struct json_object *list; size_t len; unsigned type, count; unsigned long *bits; } caps[] = {
            { keys, nkeys, EV_KEY, KEY_CNT, p->keys }, { axes, naxes, EV_ABS, ABS_CNT, p->abs },
        };
        for (size_t t = 0; t < ARRAY_LEN(caps); t++) {
            for (size_t k = 0; k < caps[t].len; k++) {
                struct json_object *entry = json_object_array_get_idx(caps[t].list, k);
                int axis = caps[t].type == EV_ABS;
                struct json_object *num = axis ? jobj_get(entry, "code") : entry;
                int64_t code = json_object_is_type(num, json_type_int) ? json_object_get_int64(num) : -1;
                if (code < 0 || code >= caps[t].count || !periph_pad_allowed(caps[t].type, (unsigned)code)) return -1;
                caps[t].bits[code / PERIPH_LONG_BITS] |= 1UL << (code % PERIPH_LONG_BITS);
                if (!axis) continue;
                struct input_absinfo *a = &p->absinfo[code];
                int32_t *fields[] = { &a->value, &a->minimum, &a->maximum, &a->fuzz, &a->flat, &a->resolution };
                for (size_t f = 0; f < ARRAY_LEN(fields); f++) {
                    if (jobj_int_range(entry, axis_fields[f], INT32_MIN, INT32_MAX, &v)) return -1;
                    *fields[f] = (int32_t)v;
                }
            }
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
            if (base_input_bit(p->keys, code)) json_object_array_add(keys, json_object_new_int64(code));
        for (unsigned code = 0; code < ABS_CNT; code++) {
            if (!base_input_bit(p->abs, code)) continue;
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

union device_list { struct periph_hid_dev hid[PERIPH_MAX_DEVS]; struct periph_cam_dev cam[PERIPH_MAX_DEVS]; };

static int scan_devices(enum kind kind, union device_list *devices)
{
    if (kind != HID) return periph_cam_scan(d.dev, d.mock_cam, devices->cam, PERIPH_MAX_DEVS);
    struct periph_hid_dev *out = devices->hid;
    if (!d.mock_hid) return periph_hid_scan(d.sysfs, d.dev, out, PERIPH_MAX_DEVS);
    char text[PERIPH_CONTROL_MAX + 1];
    int fd = base_peer_open(AT_FDCWD, d.mock_hid, 0);
    ssize_t n = fd >= 0 ? base_read_regular_fd(fd, text, sizeof text) : -1;
    base_close(fd);
    struct json_object *j = n > 0 && !memchr(text, '\0', (size_t)n) ? jobj_parse_object(text) : NULL;
    out[0] = (struct periph_hid_dev){0};
    const char *id = jobj_str_strict(j, "id");
    int valid = dev_id_ok(id) && !get_hid(j, out, 1);
    if (valid) base_copy_z(out[0].id, sizeof out[0].id, id);
    else fprintf(stderr, "periphd: invalid mock controller fixture %s\n", d.mock_hid);
    json_object_put(j);
    return valid ? 1 : -1;
}

static struct json_object *devices(unsigned scopes)
{
    struct json_object *a = json_object_new_array();
    for (enum kind kind = HID; kind <= CAMERA; kind++) {
        if (!(scopes & (1u << kind))) continue;
        union device_list found;
        int n = scan_devices(kind, &found);
        for (int i = 0; i < n; i++) {
            struct json_object *j = json_object_new_object();
            const char *id = kind == HID ? found.hid[i].id : found.cam[i].id;
            const char *name = kind == HID ? found.hid[i].part[0].name : found.cam[i].name;
            json_object_object_add(j, "kind", json_object_new_string(kind_names[kind]));
            json_object_object_add(j, "id", json_object_new_string(id));
            json_object_object_add(j, "name", json_object_new_string(kind == HID || text_ok(name, PERIPH_NAME_MAX) ? name : id));
            if (kind == CAMERA) {
                struct json_object *modes = json_object_new_array();
                for (int k = 0; k < found.cam[i].nmodes; k++) {
                    struct json_object *m = json_object_new_object();
                    mode_io(m, &found.cam[i].modes[k], MODE_WRITE);
                    json_object_array_add(modes, m);
                }
                json_object_object_add(j, "modes", modes);
            }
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
        if (kind == CAMERA && (!modes || mode_io(json_object_array_get_idx(modes, 0), &mode, MODE_REPLY))) return -1;
        int n = kind == HID ? snprintf(out + used, cap - used, "%s\t%s\t%s\n", kind_names[kind], id, name) :
            snprintf(out + used, cap - used, "%s\t%s\t%s\t%ux%u@%u\n", kind_names[kind], id, name,
                     mode.width, mode.height, mode.fps);
        if (n < 0 || (size_t)n >= cap - used) return -1;
        used += (size_t)n;
    }
    return 0;
}

static int matches_mode(const struct periph_cam_mode *want, const struct periph_cam_mode *mode)
{
    return !want->width || (want->width == mode->width && want->height == mode->height && want->fps == mode->fps);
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
        struct json_object *req = json_object_new_object();
        json_object_object_add(req, "type", json_object_new_string("attach"));
        json_object_object_add(req, "kind", json_object_new_string(kind_names[p->kind]));
        json_object_object_add(req, "dev_id", json_object_new_string(p->dev_id));
        if (p->mode.width) mode_io(req, &p->mode, MODE_WRITE);
        return send_json(p, req);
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
    if (!strcmp(type, "detach") && p->phase == STREAM) return 1;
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
        struct periph_cam_mode want = {0};
        if (kind == CAMERA && mode_io(j, &want, MODE_REQUEST))
            return refuse(p, "Invalid camera mode");
        p->kind = kind; /* Tag the adapter before any path can close it. */
        struct json_object *res = json_object_new_object();
        json_object_object_add(res, "type", json_object_new_string("attached"));
        const char *error = "Device unavailable";
        union device_list found;
        for (int i = 0, n = scan_devices(kind, &found); i < n && error; i++) {
            if (strcmp(kind == HID ? found.hid[i].id : found.cam[i].id, id)) continue;
            if (kind == HID) {
                p->hid = periph_hid_open(&found.hid[i], PERIPH_HID_EXPORT, p->slot, &p->adapter_fd, queue, p);
                if (p->hid) {
                    put_hid(res, &found.hid[i]);
                    error = NULL;
                } else if (errno == EBUSY) error = "Device is held by another program";
                break;
            }
            for (int k = 0; k < found.cam[i].nmodes; k++) {
                struct periph_cam_mode *m = &found.cam[i].modes[k];
                if (!matches_mode(&want, m) ||
                    (!d.mock_cam && !(p->cam = periph_cam_export_open(
                        &found.cam[i], m, p->slot, &p->adapter_fd, queue, p)))) continue;
                mode_io(res, m, MODE_WRITE);
                error = NULL;
                break;
            }
        }
        if (error) { json_object_put(res); return refuse(p, error); }
        json_object_object_add(res, "slot", json_object_new_int64(p->slot));
        json_object_object_add(res, "kind", json_object_new_string(kind_names[kind]));
        json_object_object_add(res, "dev_id", json_object_new_string(id));
        if (send_json(p, res)) return -1;
        p->wire_slot = p->slot;
        base_copy_z(p->dev_id, sizeof p->dev_id, id);
        goto attached;
    }
    if (p->phase != REQUEST) return -1;
    char reply[PERIPH_CONTROL_MAX];
    if (p->kind != NONE && !strcmp(type, "attached")) {
        int64_t slot;
        const char *id = jobj_str_strict(j, "dev_id");
        if (!id || strcmp(id, p->dev_id) || parse_kind(jobj_str_strict(j, "kind")) != p->kind ||
            jobj_int_range(j, "slot", 1, UINT16_MAX, &slot)) return -1;
        p->wire_slot = (uint16_t)slot;
        if (p->kind == HID) {
            struct periph_hid_dev meta = {0};
            if (get_hid(j, &meta, 0) ||
                !(p->hid = periph_hid_open(&meta, PERIPH_HID_IMPORT, p->wire_slot, &p->adapter_fd, queue, p)))
                return -1;
        } else {
            struct periph_cam_mode mode;
            if (mode_io(j, &mode, MODE_REPLY) ||
                !matches_mode(&p->mode, &mode) ||
                !(p->cam = periph_cam_import_open(p->record.name, p->dev_id, &mode, p->slot, d.meta)))
                return -1;
        }
        goto attached;
    }
    if (!strcmp(type, "error")) {
        const char *reason = jobj_str_strict(j, "reason");
        snprintf(reply, sizeof reply, "error %s\n", text_ok(reason, 200) ? reason : "Peer refused the request");
    } else if (p->kind == NONE && !strcmp(type, "devices")) {
        if (format_devices(jobj_arr(j, "devices"), reply, sizeof reply)) return -1;
    } else return -1;
    goto answer;

attached:
    p->phase = STREAM;
    p->next_ping = base_monotonic_ms();
    d.dirty = 1;
    publish_state(NULL, 0);
    if (!p->outgoing) return 0;
    snprintf(reply, sizeof reply, "%u\n", p->slot);
answer:
    ctl_reply(p->ctl, reply);
    p->ctl = -1;
    return p->phase != STREAM;
}

static void service_tls(struct peer *p, short events)
{
    const char *reason;
    if (p->phase <= HANDSHAKE) {
        if (p->phase == CONNECT) {
            int error;
            socklen_t len = sizeof error;
            if (getsockopt(p->net.fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0 || error) { reason = "Cannot connect to paired peer"; goto fail; }
            p->phase = HANDSHAKE;
        }
        int rc = base_tls_handshake_step(p->net.ssl, !p->outgoing, &p->net.read_wait, NULL);
        if (rc == BASE_IO_AGAIN) return;
        if (rc != BASE_IO_OK) {
            reason = "TLS 1.3 handshake failed";
            goto fail;
        }
        if (pin_peer(p)) { reason = "Peer certificate or ALPN did not match the paired identity"; goto fail; }
        p->phase = HELLO;
        static const char hello[] = "{\"type\":\"hello\",\"v\":2,\"caps\":[\"hid\",\"camera\"]}";
        if (!queue(p, PERIPH_MSG_JSON, hello, sizeof hello - 1)) return;
        reason = "Cannot queue protocol hello";
        goto fail;
    }
    if (events & (POLLERR | POLLNVAL)) { peer_close(p, "TLS transport write failed"); return; }
    if (p->tx.head && p->net.read_wait != POLLOUT &&
        (events & ((p->net.write_wait ? p->net.write_wait : POLLOUT) | POLLHUP))) {
        size_t pending = p->tx.bytes - p->tx.head->off;
        if (base_tx_drain(&p->tx, &p->net, NULL, NULL) < 0) {
            peer_close(p, "TLS transport write failed");
            return;
        }
        if (p->tx.head && p->tx.bytes - p->tx.head->off < pending)
            p->write_deadline = base_monotonic_ms() + SETUP_MS;
    }
    if (p->net.write_wait != POLLIN && ((events & ((p->net.read_wait ? p->net.read_wait : POLLIN) | POLLHUP)) ||
                           (p->net.read_wait != POLLOUT && SSL_pending(p->net.ssl)))) {
        /* Limit work per wake; other peers and stop-all must remain responsive. */
        int rc = 0;
        for (int i = 0; i < 32 && p->tx.bytes < HI_WATER; i++) {
            uint8_t *dst = p->rx ? p->rx : p->header;
            size_t target = p->rx ? p->frame.len : PERIPH_WIRE_HEADER;
            ssize_t n = base_tls_io_rw(&p->net, dst + p->rx_used, target - p->rx_used, 0);
            if (n <= 0) {
                rc = n == BASE_IO_EOF || n == BASE_IO_LOST ? 1 : n < 0 ? -1 : 0;
                break;
            }
            if ((p->rx_used += (size_t)n) != target) continue;
            p->rx_used = 0;
            if (!p->rx) {
                if (periph_wire_get_hdr(p->header, &p->frame) ||
                    (p->frame.type != PERIPH_MSG_JSON && (p->phase != STREAM ||
                     (p->frame.type == PERIPH_MSG_CAM_FRAME ? !(p->outgoing && p->kind == CAMERA && p->cam) :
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
                        if (p->kind == HID && p->hid) rc = periph_hid_on_msg(p->hid, type, buf, len);
                        else if (type == PERIPH_MSG_CAM_FRAME) {
                            /* The camera sidecar uses a local slot, not the remote index. */
                            periph_put_be(buf, 2, p->slot);
                            rc = periph_cam_import_on_frame(p->cam, buf, len);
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
    if (p->net.fd >= 0 && (events & POLLHUP)) peer_close(p, NULL);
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
    if (p->phase == STREAM && adapter->fd >= 0 && adapter->fd == p->adapter_fd && adapter->revents &&
        p->tx.bytes < HI_WATER) {
        int rc = p->kind == HID ? periph_hid_poll(p->hid) : periph_cam_export_poll(p->cam, p->clock_unc_us);
        if (rc < 0 || (adapter->revents & (POLLERR | POLLHUP | POLLNVAL))) { peer_close(p, "Local peripheral disconnected"); return; }
    }
    if ((p->phase != STREAM && now >= p->deadline) || (p->tx.head && now >= p->write_deadline)) { peer_close(p, "Peer timed out"); return; }
    if (p->phase != STREAM) return;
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
    if (d.mock_cam && !p->outgoing && p->kind == CAMERA && p->tx.bytes < HI_WATER && now >= p->mock_next) {
        const struct periph_cam_mode *mode = &d.mock_cam->modes[0];
        p->mock_next = now + 1000 / mode->fps;
        uint8_t frame[PERIPH_CAM_FRAME_HDR_LEN + MOCK_CAM_BYTES];
        struct periph_cam_frame_hdr h = {
            .slot = p->wire_slot, .seq = ++p->mock_seq, .capture_ns_utc = realtime_ns(),
            .clock_unc_us = p->clock_unc_us, .width = mode->width, .height = mode->height,
            .fmt = mode->fmt, .flags = PERIPH_CAM_FLAG_KEYFRAME, .data_len = MOCK_CAM_BYTES
        };
        periph_cam_hdr_pack(frame, &h);
        memset(frame + PERIPH_CAM_FRAME_HDR_LEN, 128, MOCK_CAM_BYTES);
        if (queue(p, PERIPH_MSG_CAM_FRAME, frame, sizeof frame)) peer_close(p, "Cannot send mock camera frame");
    }
}

static int eligible(const struct ifaddrs *a, int *tail)
{
    if (!a->ifa_addr || !(a->ifa_flags & IFF_UP)) return 0;
    *tail = !strcmp(a->ifa_name, "tailscale0");
    if (*tail) {
        char flags[32], *end;
        if (base_read_attr("/sys/class/net", a->ifa_name, "tun_flags", flags, sizeof flags) < 0) return 0;
        unsigned long v = strtoul(flags, &end, 0);
        return !*end && (v & 3) == 1; /* IFF_TUN, not TAP. */
    }
    char driver[NAME_MAX + 1];
    return a->ifa_addr->sa_family == AF_INET6 &&
           base_net_sysfs_driver(a->ifa_name, driver, sizeof driver) == 0 && !strcmp(driver, "thunderbolt-net");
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

static void listeners_refresh(int enabled)
{
    for (size_t i = 0; i < ARRAY_LEN(d.listeners); i++) {
        if (d.listeners[i] >= 0) close(d.listeners[i]);
        d.listeners[i] = -1;
    }
    if (!enabled || d.peers_watch < 0) {
        if (d.test && unlink(d.port_path) < 0 && errno != ENOENT)
            fprintf(stderr, "periphd: cannot remove test port file: %s\n", strerror(errno));
        return;
    }
    if (d.test) {
        struct addrinfo *a;
        int error = base_net_resolve(d.test, 0, AI_NUMERICHOST, &a);
        if (error) { fprintf(stderr, "periphd: invalid test listen address: %s\n", gai_strerror(error)); return; }
        struct sockaddr_in *v4 = (struct sockaddr_in *)a->ai_addr;
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)a->ai_addr;
        int loopback = address_class(a->ai_addr) == ADDRESS_LOOPBACK;
        int fd = loopback ? base_net_listen(a->ai_addr, a->ai_addrlen, 0, PEER_MAX) : -1;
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
        /* Its address, IPv4 or IPv6 by address_class(), completed in place. */
        struct sockaddr_in *v4 = (struct sockaddr_in *)a->ifa_addr;
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)a->ifa_addr;
        int ipv4 = a->ifa_addr->sa_family == AF_INET;
        *(ipv4 ? &v4->sin_port : &v6->sin6_port) = htons(d.port);
        unsigned index = if_nametoindex(a->ifa_name);
        if (!index) continue;
        if (!ipv4 && !tail) v6->sin6_scope_id = index;
        int fd = base_net_listen(a->ifa_addr, ipv4 ? sizeof *v4 : sizeof *v6, (int)index, PEER_MAX);
        if (fd >= 0) d.listeners[i++] = fd;
        else fprintf(stderr, "periphd: cannot bind %s on port %u: %s\n", a->ifa_name, d.port, strerror(errno));
    }
    freeifaddrs(ifs);
}

enum peer_recheck { CHECK_RECORDS, CHECK_POLICY, WATCH_LOST };

static void verify_active_peers(enum peer_recheck event)
{
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
        struct peer *p = &d.peers[i];
        if (p->net.fd < 0 || p->outgoing) continue;
        unsigned required = p->phase == STREAM ? 1u << p->kind : 0;
        struct base_peer_record now;
        if (event == WATCH_LOST) peer_close(p, "Pairing record watch was lost");
        else if (event == CHECK_POLICY && required && !(d.share & required))
            peer_close(p, "Local sharing was disabled");
        else if (p->phase > HANDSHAKE) {
            if (base_peer_verify_record(d.records, p->record.id, BASE_PEER_CLIENT_PIN, p->pin, sizeof p->pin, &now) < 0 ||
                (required && !(d.share & now.scopes & required))) peer_close(p, "Peer pairing or scope was revoked");
            else p->record.scopes = now.scopes;
        }
    }
    publish_state(NULL, 0);
}

static int open_peers_watch(void)
{
    /* Subscribe to the parent before looking for its records directory. A
     * replacement can then wake us even if this first check finds no records. */
    int parent = base_peer_watch_update(base_peer_open(AT_FDCWD, d.store, 1), &d.store_dir, &d.store_watch);
    int dir = parent < 0 ? -1 : base_peer_open(d.store_dir, "peers", 1);
    int rc = base_peer_watch_update(dir, &d.records, &d.peers_watch);
    if (rc < 0)
        fprintf(stderr, "periphd: cannot watch pairing records; incoming sharing disabled (restore the records or reload): %s\n", strerror(errno));
    return rc;
}

struct peers_events { const char *name; int changed, lost; };

static void peers_watch_event(const struct inotify_event *e, void *arg)
{
    struct peers_events *events = arg;
    events->lost |= base_inotify_watch_lost(e, events->name, &events->changed);
}

static void peers_changed(const struct pollfd *store, const struct pollfd *records)
{
    struct { const struct pollfd *polled; int *fd; struct peers_events event; } watch[] = {
        { store, &d.store_watch, { .name = "peers" } }, { records, &d.peers_watch, {0} },
    };
    int reopen = 0;
    for (size_t i = 0; i < ARRAY_LEN(watch); i++) {
        const struct pollfd *p = watch[i].polled;
        struct peers_events *event = &watch[i].event;
        if (!p->revents) continue;
        if ((p->revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            base_inotify_drain(*watch[i].fd, 0, peers_watch_event, event) < 0) event->lost = 1;
        if (event->lost) { base_close(*watch[i].fd); *watch[i].fd = -1; }
        reopen |= event->lost || (i == 0 && event->changed);
    }
    int was_watching = d.records >= 0, rc = reopen ? open_peers_watch() : 0;
    int lost = rc != 0 && was_watching;
    if (lost) fprintf(stderr, "periphd: pairing records changed or watch was lost; closing incoming peer sessions\n");
    verify_active_peers(lost ? WATCH_LOST : CHECK_RECORDS);
    if (rc < 0 || (!was_watching && rc > 0)) listeners_refresh(d.server != NULL);
}

static void reload(void)
{
    uint16_t old_port = d.port;
    int was_listening = d.server != NULL && d.peers_watch >= 0;
    char hid[24] = "", cam[24] = "", port[24] = "";
    const char *path = d.test ? env_default("LOCACHY_PERIPH_RC_PATH", NULL) : NULL;
    struct conf_field fields[] = { { "periph_share_hid", hid, sizeof hid, 0 },
        { "periph_share_camera", cam, sizeof cam, 0 }, { "periph_port", port, sizeof port, 0 } };
    int result = path ? conf_read_fields(path, fields, ARRAY_LEN(fields)) : rc_read_fields(fields, ARRAY_LEN(fields));
    if (result < 0) {
        fprintf(stderr, "periphd: cannot read %s; exports disabled: %s\n", path ? path : RC_CONF, strerror(errno));
        hid[0] = cam[0] = port[0] = '\0';
    }
    d.share = (!strcmp(hid, "controllers") ? BASE_PEER_HID : 0u) | (!strcmp(cam, "1") ? BASE_PEER_CAMERA : 0u);
    int parsed = (int)base_parse_uint(port, 1, UINT16_MAX, 0);
    if (*port && parsed < 0) fprintf(stderr, "periphd: invalid periph_port; using %u\n", LOCACHY_PERIPH_DEFAULT_PORT);
    d.port = (uint16_t)(parsed > 0 ? parsed : LOCACHY_PERIPH_DEFAULT_PORT);
    open_peers_watch();
    verify_active_peers(CHECK_POLICY);
    int root = base_peer_open(AT_FDCWD, d.store, 1);
    SSL_CTX *ctx = root < 0 ? NULL : tls_context(root, 1, 0);
    if (root >= 0) close(root);
    SSL_CTX_free(d.server);
    d.server = ctx;
    if (!ctx) fprintf(stderr, "periphd: cannot load private host certificate and key from %s; network listener disabled (pair a host and reload)\n", d.store);
    if (!d.test || !was_listening || !ctx || old_port != d.port) listeners_refresh(ctx != NULL);
}

static int admit_operator(const struct base_peer_id *id, const char *path, void *arg)
{
    (void)id; (void)arg;
    return base_cgroup_peer_kind(path) == BASE_PEER_HOST &&
           !strstr(path, "locachy-compute") &&
           !strstr(path, "service_tailnet_ssh") && !strstr(path, "tailnet-ssh");
}

/* remote-list PEER ENDPOINT, or attach PEER ENDPOINT KIND DEVICE [WIDTH HEIGHT
 * FPS]: NULL once a session to that peer owns the control connection fd,
 * else why not. */
static const char *connect_peer(int fd, int n, char *const v[])
{
    int list = !strcmp(v[0], "remote-list");
    enum kind kind = !list && n >= 4 ? parse_kind(v[3]) : NONE;
    struct periph_cam_mode mode = {0};
    if ((list ? n != 3 : n != 5 && n != 8) || !base_peer_id_valid(v[1])) return "Invalid peer request";
    if (!list && (!kind || !dev_id_ok(v[4]))) return "Invalid device";
    if (n == 8) {
        int w = (int)base_parse_uint(v[5], 1, UINT16_MAX, 0), h = (int)base_parse_uint(v[6], 1, UINT16_MAX, 0), fps = (int)base_parse_uint(v[7], 1, UINT16_MAX, 0);
        if (kind != CAMERA || w < 0 || h < 0 || fps < 0) return "Invalid camera mode";
        mode = (struct periph_cam_mode){ .width = (uint16_t)w, .height = (uint16_t)h, .fps = (uint16_t)fps };
    }
    struct addrinfo *a;
    if (base_net_resolve(v[2], 1, AI_NUMERICHOST, &a)) return "Expected a numeric host:port endpoint";
    struct base_peer_record r = {0};
    uint8_t pin[sizeof d.peers[0].pin];
    SSL_CTX *ctx = NULL;
    int root = base_peer_open(AT_FDCWD, d.store, 1);
    if (root >= 0) {
        int client = base_peer_open(root, "client", 1), err = errno;
        int bundle = client < 0 ? -1 : base_peer_open(client, v[1], 1);
        if (client >= 0) { err = errno; close(client); }
        if (bundle >= 0) {
            if (!base_peer_record_read(bundle, "peer.json", v[1], BASE_PEER_HOST_PIN, &r, pin, sizeof pin)) ctx = tls_context(bundle, 0, 1);
            close(bundle);
        } else if (err == ENOENT) {
            char file[sizeof r.id + 5];
            snprintf(file, sizeof file, "%s.json", v[1]);
            int dir = base_peer_open(root, "peers", 1);
            if (dir >= 0) {
                if (!base_peer_record_read(dir, file, v[1], BASE_PEER_HOST_PIN, &r, pin, sizeof pin)) ctx = tls_context(root, 0, 0);
                close(dir);
            }
        }
        close(root);
    }
    if (!ctx) {
        freeaddrinfo(a);
        return "No valid client identity and certificate pin for this paired peer; "
               "save its pairing token with locachy-pair export-client";
    }
    int sfd = socket(a->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP);
    enum address_class cls = address_class(a->ai_addr);
    unsigned int zone = cls == ADDRESS_LINK ? ((const struct sockaddr_in6 *)a->ai_addr)->sin6_scope_id : 0;
    int allowed = sfd >= 0 && d.test && cls == ADDRESS_LOOPBACK;
    struct ifaddrs *ifs = NULL;
    if (sfd >= 0 && !d.test && (zone || cls == ADDRESS_TUNNEL) && getifaddrs(&ifs) < 0) ifs = NULL;
    for (const struct ifaddrs *it = ifs; it && !allowed; it = it->ifa_next) {
        int tail;
        if (!it->ifa_addr || it->ifa_addr->sa_family != a->ai_family || !eligible(it, &tail)) continue;
        if (zone ? tail || if_nametoindex(it->ifa_name) != zone : !tail) continue;
        allowed = setsockopt(sfd, SOL_SOCKET, SO_BINDTODEVICE, it->ifa_name, (socklen_t)strlen(it->ifa_name) + 1) == 0;
    }
    if (ifs) freeifaddrs(ifs);
    int connected = allowed && connect(sfd, a->ai_addr, a->ai_addrlen) == 0;
    int reachable = connected || (allowed && errno == EINPROGRESS);
    freeaddrinfo(a);
    if (!reachable && sfd >= 0) close(sfd);
    struct peer *p = reachable ? peer_new(sfd, ctx, NULL) : NULL;
    SSL_CTX_free(ctx);
    if (!allowed) return "No permitted Tailscale or Thunderbolt route to peer";
    if (!reachable) return "Cannot connect to paired peer";
    if (!p) return "Cannot create TLS session (connection limit or TLS setup failure)";
    if (!connected) p->phase = CONNECT;
    p->ctl = fd;
    p->record = r;
    memcpy(p->pin, pin, sizeof pin);
    p->kind = kind;
    p->mode = mode;
    if (!list) base_copy_z(p->dev_id, sizeof p->dev_id, v[4]);
    return NULL;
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
    int op = n > 0 ? base_text_index(ctl_ops, 0, ARRAY_LEN(ctl_ops), v[0]) : -1;
    if (n == 1 && op == CTL_STATUS) {
        publish_state(reply, sizeof reply);
        error = NULL;
    } else if (n == 1 && op == CTL_LIST) {
        struct json_object *a = devices(BASE_PEER_HID | BASE_PEER_CAMERA);
        error = format_devices(a, reply, sizeof reply) ? "Cannot list local devices" : NULL;
        json_object_put(a);
    } else if (n == 1 && op == CTL_SESSIONS) {
        size_t used = 0;
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
            const struct peer *p = &d.peers[i];
            if (p->net.fd < 0 || p->phase != STREAM) continue;
            int w = snprintf(reply + used, sizeof reply - used, "%u\t%s\t%s\t%s\t%s\t%" PRIu32 "\n",
                p->slot, p->outgoing ? "import" : "export", kind_names[p->kind], p->dev_id, p->record.name, p->clock_unc_us);
            if (w < 0 || (size_t)w >= sizeof reply - used) { ctl_reply(fd, "error Session list is too large\n"); return 0; }
            used += (size_t)w;
        }
        error = NULL;
    } else if (n == 1 && op == CTL_STOP_ALL) {
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) peer_close(&d.peers[i], "Stopped by the host operator");
        publish_state(NULL, 0);
        error = NULL;
    } else if (n == 2 && op == CTL_DETACH) {
        int slot = (int)base_parse_uint(v[1], 1, PEER_MAX, 0);
        error = "No active session in that slot";
        struct peer *p = slot > 0 ? &d.peers[slot - 1] : NULL;
        if (p && p->net.fd >= 0 && p->phase == STREAM) {
            peer_close(p, "Detached by the host operator");
            publish_state(NULL, 0);
            error = NULL;
        }
    } else if (op == CTL_REMOTE_LIST || op == CTL_ATTACH) {
        error = connect_peer(fd, n, v);
        if (!error) return 0; /* The live TLS operation now owns fd. */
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
    int op = base_text_index(ctl_ops, 0, ARRAY_LEN(ctl_ops), v[0]);
    if (argc >= 3 && (op == CTL_ATTACH || op == CTL_REMOTE_LIST)) {
        struct addrinfo *a;
        int rc = base_net_resolve(v[2], 1, 0, &a);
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
    if (argc >= 2 && !strcmp(argv[1], "--ctl")) return cli(argc - 2, argv + 2);
    if (!strcmp(base_path_name(argv[0]), "locachy-periph")) return cli(argc - 1, argv + 1);
    const struct { const char **out, *name, *fallback; } env[] = {
        { &d.store, "LOCACHY_PERIPH_PEERS_DIR", "/etc/locachy/peers" },
        { &d.sock, "LOCACHY_PERIPH_SOCK_PATH", LOCACHY_PERIPH_SOCK },
        { &d.state, "LOCACHY_PERIPH_STATE_PATH", LOCACHY_PERIPH_STATE },
        { &d.pid, "LOCACHY_PERIPH_PID_PATH", LOCACHY_PERIPH_PID },
        { &d.meta, "LOCACHY_PERIPH_META_DIR", "/run/locachy" },
        { &d.sysfs, "LOCACHY_PERIPH_SYSFS_INPUT", NULL }, { &d.dev, "LOCACHY_PERIPH_DEV_ROOT", NULL },
        { &d.test, "LOCACHY_PERIPH_TEST_LISTEN", NULL },
    };
    for (size_t i = 0; i < ARRAY_LEN(env); i++) *env[i].out = env_default(env[i].name, env[i].fallback);
    d.mock_hid = d.test ? env_default("LOCACHY_PERIPH_TEST_MOCK_HID", NULL) : NULL;
    if (d.test && !strcmp(env_default("LOCACHY_PERIPH_TEST_MOCK_CAM", "0"), "1")) d.mock_cam = &mock_camera;
    /* A shorter keepalive lets the loopback test observe a silent peer. */
    d.ping_ms = d.test ? (int)base_parse_uint(env_default("LOCACHY_PERIPH_TEST_PING_MS", ""), 100, PING_MS, 0) : PING_MS;
    if (d.ping_ms < 0) d.ping_ms = PING_MS;
    d.primary_uid = d.test && geteuid() ? geteuid() : 1000;
    d.sig = d.route = d.control = d.store_dir = d.store_watch = d.peers_watch = d.records = -1;
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) d.peers[i].net.fd = -1;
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
    if (!d.test && (d.route = base_net_route_open(RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR)) < 0)
        fprintf(stderr, "periphd: cannot watch interface changes; reload after a link change: %s\n", strerror(errno));
    d.dirty = 1;
    reload();
    struct { int fd; int64_t deadline; } cmd[CTL_MAX];
    for (size_t i = 0; i < ARRAY_LEN(cmd); i++) cmd[i].fd = -1;
    result = 0;
    while (!d.stop) {
        enum { SIGNAL, CONTROL, ROUTE, STORE_WATCH, PEERS_WATCH, LISTENER, CMD = LISTENER + LISTENER_MAX, TCP = CMD + CTL_MAX,
               ADAPTER = TCP + PEER_MAX, PENDING = ADAPTER + PEER_MAX, COUNT = PENDING + PEER_MAX };
        struct pollfd f[COUNT];
        uint64_t generations[PEER_MAX] = {0};
        int tls_pending[PEER_MAX] = {0};
        for (size_t i = 0; i < ARRAY_LEN(f); i++) f[i] = (struct pollfd){ .fd = -1 };
        f[SIGNAL] = (struct pollfd){ d.sig, POLLIN, 0 };
        f[ROUTE] = (struct pollfd){ d.route, POLLIN, 0 };
        f[STORE_WATCH] = (struct pollfd){ d.store_watch, POLLIN, 0 };
        f[PEERS_WATCH] = (struct pollfd){ d.peers_watch, POLLIN, 0 };
        for (size_t i = 0; i < ARRAY_LEN(d.listeners); i++) f[LISTENER + i] = (struct pollfd){ d.listeners[i], POLLIN, 0 };
        int free_cmd = 0;
        int64_t wake = INT64_MAX;
        for (size_t i = 0; i < ARRAY_LEN(cmd); i++) if (cmd[i].fd >= 0) {
            f[CMD + i] = (struct pollfd){ cmd[i].fd, POLLIN, 0 };
            if (cmd[i].deadline < wake) wake = cmd[i].deadline;
        } else free_cmd = 1;
        /* With every slot waiting, new connections stay in the backlog rather
         * than waking the loop; a slot frees within SETUP_MS. */
        f[CONTROL] = (struct pollfd){ free_cmd ? d.control : -1, POLLIN, 0 };
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
            struct peer *p = &d.peers[i];
            if (p->net.fd < 0) continue;
            generations[i] = p->generation;
            short ev = p->phase <= HANDSHAKE ? p->net.read_wait :
                base_tls_io_poll(&p->net, p->tx.bytes < HI_WATER, p->tx.head != NULL, &tls_pending[i]);
            f[TCP + i] = (struct pollfd){ p->net.fd, ev, 0 };
            f[PENDING + i] = (struct pollfd){ p->ctl, POLLIN, 0 };
            if (tls_pending[i]) wake = 0;
            if (p->tx.head && p->write_deadline < wake) wake = p->write_deadline;
            int64_t at = p->phase == STREAM ? p->next_ping : p->deadline;
            if (at < wake) wake = at;
            if (p->phase == STREAM && p->tx.bytes < HI_WATER) {
                f[ADAPTER + i] = (struct pollfd){ p->adapter_fd, POLLIN, 0 };
                if (d.mock_cam && !p->outgoing && p->kind == CAMERA && p->mock_next < wake) wake = p->mock_next;
            }
        }
        const struct base_deadline deadline = { .clock = CLOCK_MONOTONIC, .at_ms = wake };
        int timeout = wake <= 0 ? 0 : base_deadline_left_ms(wake == INT64_MAX ? NULL : &deadline);
        if (timeout < 0 && wake != INT64_MAX) {
            fprintf(stderr, "periphd: cannot read the poll clock: %s\n", strerror(errno));
            result = 1;
            break;
        }
        int rc = poll(f, ARRAY_LEN(f), timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "periphd: poll: %s\n", strerror(errno));
            result = 1;
            break;
        }
        int64_t now = base_monotonic_ms();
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
        int watched = f[STORE_WATCH].revents || f[PEERS_WATCH].revents, reloaded = d.reload;
        if (watched) peers_changed(&f[STORE_WATCH], &f[PEERS_WATCH]);
        if (reloaded) { reload(); d.reload = 0; }
        if (watched) continue; /* Watches may have replaced listener fds; rebuild the poll set. */
        if (!reloaded && (f[ROUTE].revents & POLLIN)) {
            char buf[8192];
            for (int i = 0; i < 16 && recv(d.route, buf, sizeof buf, MSG_DONTWAIT) >= 0; i++) {}
            listeners_refresh(d.server != NULL);
        } else if (!reloaded) for (size_t i = 0; i < ARRAY_LEN(d.listeners); i++) if (f[LISTENER + i].revents & POLLIN) {
            struct sockaddr_storage from = {0};
            socklen_t from_len = sizeof from;
            int lfd = accept4(d.listeners[i], (struct sockaddr *)&from, &from_len, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (lfd >= 0) (void)peer_new(lfd, d.server, &from);
        }
        for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) {
            struct peer *p = &d.peers[i];
            if (p->net.fd < 0 || generations[i] != p->generation) continue;
            if (p->ctl >= 0 && f[PENDING + i].fd == p->ctl && f[PENDING + i].revents) {
                peer_close(p, "Local client disconnected");
                continue;
            }
            if (f[TCP + i].fd == p->net.fd && (f[TCP + i].revents || tls_pending[i]))
                service_tls(p, f[TCP + i].revents);
            if (p->net.fd >= 0) tick(p, &f[ADAPTER + i], now);
        }
        publish_state(NULL, 0);
    }
    for (size_t i = 0; i < ARRAY_LEN(cmd); i++) if (cmd[i].fd >= 0) close(cmd[i].fd);
done:
    for (size_t i = 0; i < ARRAY_LEN(d.peers); i++) peer_close(&d.peers[i], "Peripheral daemon is stopping");
    publish_state(NULL, 0);
    listeners_refresh(0);
    SSL_CTX_free(d.server);
    base_close(d.peers_watch);
    base_close(d.records);
    base_close(d.store_watch);
    base_close(d.store_dir);
    if (d.route >= 0) close(d.route);
    if (d.control >= 0) { close(d.control); unlink(d.sock); }
    if (d.test) unlink(d.port_path);
    unlink(d.pid);
    close(fd);
    close(d.sig);
    return result;
}
