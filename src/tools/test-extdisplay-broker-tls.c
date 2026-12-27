/* Test harness for the broker's pairing code and cable TLS profile
 * (progs/extdisplay-broker-tls.c), on loopback; no namespace, no root.
 *   test-extdisplay-broker-tls code
 *       code encoding cases, then the pump, pairing and view cases, PASS/FAIL lines
 *   test-extdisplay-broker-tls pump
 *       in-process TLS pump cases (partial encrypted record does not spin),
 *       PASS/FAIL lines
 *   test-extdisplay-broker-tls pair
 *       the real pump's pairing frames (progs/extdisplay-pair.c) on a LAN
 *       listener bound to lo, one 127.0.0.N source per case, plus the
 *       held-phase remember exchange and a live peers update, PASS/FAIL lines
 *   test-extdisplay-broker-tls view
 *       a paired viewer through the real pump: accepted, held and refused, pictures of
 *       EXTDISPLAY_WIRE_MAX to a reader that stops, a display session beside it,
 *       the end after a whole picture, an engine that ends before its viewer
 *       has read everything, PASS/FAIL lines
 *   test-extdisplay-broker-tls serve PORT KEY_HEX COUNT
 *       COUNT connections on [::1]:PORT through the broker's own server
 *       context and handshake. Prints HANDSHAKE ok|refused and PROFILE ... */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "../progs/extdisplay-broker.h"
#include "../progs/extdisplay-broker-protocol.h"
#include "../progs/extdisplay-pair.h"
#include "../progs/extdisplay-protocol.h"
#include "config.h"
#include "exec.h"
#include "file-io.h"
#include "json-helpers.h"
#include "peers.h"
#include "session.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int failures;

static void check_in(const char *group, int ok, const char *what)
{
    printf("%s: %s: %s\n", ok ? "PASS" : "FAIL", group, what);
    if (!ok) failures++;
}

static void check(int ok, const char *what)
{
    check_in("code", ok, what);
}

static int decodes(const char *text)
{
    unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES];
    return extdisplay_broker_code_decode(text, strlen(text), key) == 0;
}

/* Copies text with each '-' replaced by sep, letters lowercased when lower
 * is set: the spellings a person may type. */
static void variant(const char *text, const char *sep, int lower, char *out)
{
    size_t n = 0;
    for (const char *p = text; *p; p++) {
        if (*p == '-') {
            strcpy(out + n, sep);
            n += strlen(sep);
        } else {
            out[n++] = lower && *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
        }
    }
    out[n] = 0;
}

static int pump_partial_record_test(void);
static int pump_pairing_test(void);
static int pump_view_test(void);

static void identity_tests(void)
{
    struct extdisplay_broker_key keys = { .peer_count = 3 };
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES], tag[EXTDISPLAY_BROKER_TAG_BYTES];
    char id[EXTDISPLAY_BROKER_IDENTITY_LEN + 1], hex[EXTDISPLAY_BROKER_TAG_HEX_LEN + 1], kind;
    for (size_t i = 0; i < sizeof nonce; i++) nonce[i] = (unsigned char)(i + 16);
    for (size_t i = 0; i < sizeof keys.peers[1]; i++) keys.peers[1][i] = (unsigned char)i;
    memset(keys.peers[2], 0xff, sizeof keys.peers[2]);
    if (extdisplay_broker_identity(keys.peers[1], nonce, EXTDISPLAY_BROKER_IDENTITY_DISPLAY, id) < 0 ||
        extdisplay_broker_tag(keys.peers[1], nonce, tag) < 0) {
        check_in("identity", 0, "OpenSSL derives the paired identity and tag");
        return;
    }
    base_hex_encode(tag, sizeof tag, hex);
    check_in("identity", !strcmp(id, "p101112131415161718191a1b1c1d1e1f5abd374d5ddcb333f76a5a57920f17a8"),
             "paired identity matches independent HMAC-SHA256 vector");
    check_in("identity", !strcmp(hex, "f12564a4b7175747"), "DNS-SD tag matches independent HMAC-SHA256 vector");
    check_in("identity", extdisplay_broker_match_identity(&keys, id, &kind) == 1 && kind == EXTDISPLAY_BROKER_IDENTITY_DISPLAY,
             "paired key returns its load index and the display kind");
    id[0] = EXTDISPLAY_BROKER_IDENTITY_VIEW;
    check_in("identity", extdisplay_broker_match_identity(&keys, id, &kind) == 1 && kind == EXTDISPLAY_BROKER_IDENTITY_VIEW,
             "the same identity with v asks for a view");
    id[0] = 'w';
    check_in("identity", extdisplay_broker_match_identity(&keys, id, &kind) == EXTDISPLAY_BROKER_NO_MATCH && !kind,
             "an identity of another kind refused");
    id[0] = EXTDISPLAY_BROKER_IDENTITY_DISPLAY;
    id[sizeof id - 2] = '9';
    check_in("identity", extdisplay_broker_match_identity(&keys, id, &kind) == EXTDISPLAY_BROKER_NO_MATCH, "wrong HMAC refused");
    id[sizeof id - 2] = 'Z';
    check_in("identity", extdisplay_broker_match_identity(&keys, id, &kind) == EXTDISPLAY_BROKER_NO_MATCH, "non-hex refused");
    id[sizeof id - 2] = 0;
    check_in("identity", extdisplay_broker_match_identity(&keys, id, &kind) == EXTDISPLAY_BROKER_NO_MATCH, "short identity refused");
    check_in("identity", extdisplay_broker_match_identity(&keys, EXTDISPLAY_BROKER_SESSION_IDENTITY, &kind) ==
             EXTDISPLAY_BROKER_NO_MATCH, "session identity refused without enabled key");
    keys.set = 1;
    check_in("identity", extdisplay_broker_match_identity(&keys, EXTDISPLAY_BROKER_SESSION_IDENTITY, &kind) ==
             EXTDISPLAY_BROKER_SESSION, "session identity selects enabled session key");
}

static void peer_directory_test(void)
{
    char root[] = "/tmp/locachy-peer-watch-XXXXXX";
    if (!mkdtemp(root)) { check(0, "create peer directory fixture"); return; }
    static const char id[] = "0011223344556677", file[] = "0011223344556677.json";
    static const char record[] = "{\"version\":1,\"peer_id\":\"0011223344556677\",\"name\":\"Host\","
        "\"scopes\":[\"extdisplay\"],\"extdisplay_identity\":\"locachy-peer-0011223344556677\","
        "\"extdisplay_psk_hex\":\"00000000000000000000000000000000\"}";
    const unsigned char key[BASE_PEER_PSK_SIZE] = {0};
    int parent = base_peer_open(AT_FDCWD, root, 1), records = -1, watch = -1;
    int dir = parent < 0 ? -1 : base_peer_mkdir(parent, "peers");
    int fd = dir < 0 ? -1 : openat(dir, file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    int ready = fd >= 0 && base_write_all(fd, record, sizeof record - 1, 0) == 0;
    base_close(fd);
    if (ready) ready = base_peer_watch_update(dir, &records, &watch) == 1;
    else base_close(dir);
    dir = ready && renameat(parent, "peers", parent, "old") == 0 ? base_peer_mkdir(parent, "peers") : -1;
    check(dir >= 0, "watch a verified directory, then replace its path");
    if (dir >= 0) {
        check(base_peer_verify_record(records, id, BASE_PEER_PSK, key, sizeof key, NULL) == 0 &&
              base_peer_verify_record(dir, id, BASE_PEER_PSK, key, sizeof key, NULL) < 0,
              "verification reads the pinned inode rather than a replacement path");
        check(base_peer_watch_update(dir, &records, &watch) == 1 &&
              base_peer_verify_record(records, id, BASE_PEER_PSK, key, sizeof key, NULL) < 0,
              "rebinding switches both the watch and the records read");
    }
    base_close(watch);
    base_close(records);
    base_close(parent);
    check(base_remove_tree(root) == 0, "remove peer directory fixture");
}

static int code_tests(void)
{
    peer_directory_test();
    unsigned char key[EXTDISPLAY_BROKER_KEY_BYTES], back[EXTDISPLAY_BROKER_KEY_BYTES];
    char text[EXTDISPLAY_BROKER_CODE_TEXT];
    int round = 1, shape = 1;
    for (int i = 0; i < 10000; i++) {
        if (getrandom(key, sizeof key, 0) != sizeof key) return 1;
        if (extdisplay_broker_code_encode(key, text, sizeof text) < 0 ||
            extdisplay_broker_code_decode(text, strlen(text), back) < 0 || memcmp(key, back, sizeof key) != 0) {
            round = 0;
        }
        /* 26 symbols in groups of 4, uppercase, final symbol's low 2 bits 0. */
        static const char b32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
        const char *last = strlen(text) == 32 ? strchr(b32, text[31]) : NULL;
        if (!last || text[4] != '-' || text[29] != '-' || (last - b32) % 4 != 0) shape = 0;
    }
    check(round, "10000 random keys encode and decode back");
    check(shape, "printed as 26 uppercase symbols in '-' groups of 4, last symbol canonical");
    memset(key, 0, sizeof key);
    check(extdisplay_broker_code_encode(key, text, sizeof text) == 0 && !strcmp(text, "AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AA"),
          "all-zero key vector");
    memset(key, 0xff, sizeof key);
    check(extdisplay_broker_code_encode(key, text, sizeof text) == 0 && !strcmp(text, "7777-7777-7777-7777-7777-7777-74"),
          "all-ones key vector");
    check(extdisplay_broker_code_encode(key, text, EXTDISPLAY_BROKER_CODE_TEXT - 1) < 0, "short output buffer refused");
    {
        unsigned char ones[EXTDISPLAY_BROKER_KEY_BYTES], back[EXTDISPLAY_BROKER_KEY_BYTES];
        char spelled[EXTDISPLAY_BROKER_CODE_TEXT + 8];
        int ok = 1;
        memset(ones, 0xff, sizeof ones);
        extdisplay_broker_code_encode(ones, text, sizeof text);
        variant(text, "-", 1, spelled); /* lowercase */
        ok &= extdisplay_broker_code_decode(spelled, strlen(spelled), back) == 0 && memcmp(back, ones, sizeof ones) == 0;
        variant(text, " ", 0, spelled); /* spaces for dashes */
        ok &= extdisplay_broker_code_decode(spelled, strlen(spelled), back) == 0 && memcmp(back, ones, sizeof ones) == 0;
        variant(text, "", 0, spelled); /* no separators */
        ok &= extdisplay_broker_code_decode(spelled, strlen(spelled), back) == 0 && memcmp(back, ones, sizeof ones) == 0;
        check(ok, "lowercase, spaces for dashes and no separators are accepted");
        variant(text, "\t", 1, spelled);
        check(!decodes(spelled) && !decodes("AAAAAAAAAAAAAAAAAAAAAAAAAA\r\n"),
              "tabs, CR and LF are refused by the Linux sender");
    }
    check(!decodes("7777-7777-7777-7777-7777-7777-75") && !decodes("7777-7777-7777-7777-7777-7777-77") &&
              !decodes("AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AB"),
          "non-canonical final symbol (low bits set) refused");
    check(!decodes("AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-A") && !decodes("AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AAA") &&
              !decodes(""),
          "25, 27 and 0 symbols refused");
    check(!decodes("AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-A1") && !decodes("AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-A0") &&
              !decodes("AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-A8") && !decodes("AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AA=") &&
              !decodes("AAAA_AAAA-AAAA-AAAA-AAAA-AAAA-AA"),
          "characters outside base32 and padding refused");
    memset(back, 0xff, sizeof back);
    check(extdisplay_broker_code_decode("AAAAAAAAAAAAA\0AAAAAAAAAAAAA", 27, back) < 0 &&
          !memcmp(back, key, sizeof back), "embedded NUL refused without modifying the key");
    if (extdisplay_broker_tls_init() < 0) check_in("identity", 0, "OpenSSL initializes");
    else identity_tests();
    (void)pump_partial_record_test();
    (void)pump_pairing_test();
    (void)pump_view_test();
    printf("code: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ? -1 : 0;
}

static unsigned int psk_client(SSL *ssl, const char *hint, char *identity, unsigned int max_id,
                               unsigned char *psk, unsigned int max_psk)
{
    const struct extdisplay_broker_key *key = SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl));
    size_t id_len = strlen(EXTDISPLAY_BROKER_SESSION_IDENTITY);
    (void)hint;
    if (!key || !key->set || max_id <= id_len || max_psk < EXTDISPLAY_BROKER_KEY_BYTES) return 0;
    memcpy(identity, EXTDISPLAY_BROKER_SESSION_IDENTITY, id_len + 1);
    memcpy(psk, key->key, EXTDISPLAY_BROKER_KEY_BYTES);
    return EXTDISPLAY_BROKER_KEY_BYTES;
}

static SSL_CTX *client_tls_context(struct extdisplay_broker_key *key)
{
    SSL_CTX *ctx = extdisplay_broker_tls_context(NULL, psk_client);
    if (ctx && !SSL_CTX_set_app_data(ctx, key)) { SSL_CTX_free(ctx); return NULL; }
    return ctx;
}

static int write_all_fd(int fd, const unsigned char *buf, size_t len, long long deadline_ms)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            long long left = deadline_ms - base_monotonic_ms();
            struct pollfd p = { fd, POLLOUT, 0 };
            if (left <= 0 || poll(&p, 1, (int)left) <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static int read_exact_fd(int fd, unsigned char *buf, size_t len, long long deadline_ms)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            long long left = deadline_ms - base_monotonic_ms();
            struct pollfd p = { fd, POLLIN, 0 };
            if (left <= 0 || poll(&p, 1, (int)left) <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static int flush_wbio(BIO *wbio, int fd, long long deadline_ms)
{
    unsigned char buf[4096];
    int n;
    while ((n = BIO_read(wbio, buf, (int)sizeof buf)) > 0) {
        if (write_all_fd(fd, buf, (size_t)n, deadline_ms) < 0) return -1;
    }
    return 0;
}

static int feed_rbio_once(BIO *rbio, int fd, long long deadline_ms)
{
    unsigned char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n > 0) return BIO_write(rbio, buf, (int)n) == (int)n ? 0 : -1;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            long long left = deadline_ms - base_monotonic_ms();
            struct pollfd p = { fd, POLLIN, 0 };
            if (left <= 0 || poll(&p, 1, (int)left) <= 0) return -1;
            continue;
        }
        return -1;
    }
}

static int client_handshake_bio(SSL *ssl, BIO *rbio, BIO *wbio, int fd, long long deadline_ms)
{
    SSL_set_connect_state(ssl);
    for (;;) {
        int r = SSL_do_handshake(ssl);
        if (flush_wbio(wbio, fd, deadline_ms) < 0) return -1;
        if (r == 1) return 0;
        int e = SSL_get_error(ssl, r);
        if (e == SSL_ERROR_WANT_READ) {
            if (feed_rbio_once(rbio, fd, deadline_ms) < 0) return -1;
            continue;
        }
        if (e == SSL_ERROR_WANT_WRITE) continue;
        return -1;
    }
}

struct pump_result {
    int rc;
    long long cpu_ms;
};

static long long rusage_cpu_ms(const struct rusage *a, const struct rusage *b)
{
    long long ua = (long long)a->ru_utime.tv_sec * 1000 + a->ru_utime.tv_usec / 1000 +
                   (long long)a->ru_stime.tv_sec * 1000 + a->ru_stime.tv_usec / 1000;
    long long ub = (long long)b->ru_utime.tv_sec * 1000 + b->ru_utime.tv_usec / 1000 +
                   (long long)b->ru_stime.tv_sec * 1000 + b->ru_stime.tv_usec / 1000;
    return ub - ua;
}

static int loopback_listener(unsigned port)
{
    const struct sockaddr_in6 addr = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT,
                                      .sin6_port = htons((unsigned short)port) };
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &(int){ 1 }, sizeof(int)) < 0 ||
        bind(fd, (const struct sockaddr *)&addr, sizeof addr) < 0 || listen(fd, 4) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* activate SLOT with a new stream: this end, nonblocking, or -1. */
static int stream_to(int status, int slot)
{
    int pair[2];
    char line[32];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) < 0) return -1;
    int n = snprintf(line, sizeof line, "activate %d", slot);
    int sent = base_packet_send(status, line, (size_t)n, &pair[1], 1, 0);
    close(pair[1]);
    if (sent == 0) return pair[0];
    close(pair[0]);
    return -1;
}

/* Drive the real pump through its status socket. This test broker waits on
 * loopback status only; the session socket is created just as in production. */
static int activate(int status, int *slot)
{
    char buf[128];
    ssize_t n = recv(status, buf, sizeof buf - 1, 0);
    if (n <= 0) return -1;
    buf[n] = 0;
    int index, listener;
    char extra;
    if (sscanf(buf, "auth %d %d %d%c", slot, &index, &listener, &extra) != 3 ||
        *slot < 0 || *slot >= EXTDISPLAY_BROKER_SLOTS ||
        index != EXTDISPLAY_BROKER_SESSION || listener != 0) return -1;
    int plain = stream_to(status, *slot);
    int expected = snprintf(buf, sizeof buf, "active %d", *slot);
    char got[128];
    if (plain < 0 || (recv(status, got, sizeof got, 0) == expected && !memcmp(got, buf, (size_t)expected))) return plain;
    close(plain);
    return -1;
}

/* Hold half a TLS record briefly, verify the pump sleeps, then finish the
 * record and verify delivery and orderly close through the real lobby. */
static int pump_partial_record_test(void)
{
    struct extdisplay_broker_key key = { .set = 1 };
    int listener = -1, tcp = -1, plain = -1, status[2] = { -1, -1 }, report[2] = { -1, -1 };
    SSL_CTX *cli_ctx = NULL;
    SSL *cli = NULL;
    BIO *rbio = NULL, *wbio = NULL;
    pid_t child = -1;
    int got_res = 0, ok_no_spin = 0, ok_payload = 0, ok_clean = 0, slot = -1;
    struct sockaddr_in6 peer;
    socklen_t peer_size = sizeof peer;

    for (int i = 0; i < EXTDISPLAY_BROKER_KEY_BYTES; i++) key.key[i] = (unsigned char)(0x10 + i);
    signal(SIGPIPE, SIG_IGN);
    if (extdisplay_broker_tls_init() < 0 || !(cli_ctx = client_tls_context(&key)) || (listener = loopback_listener(0)) < 0 ||
        set_nonblocking(listener) < 0 ||
        getsockname(listener, (struct sockaddr *)&peer, &peer_size) < 0 ||
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, status) < 0 ||
        setsockopt(status[0], SOL_SOCKET, SO_RCVTIMEO, &(struct timeval){ .tv_sec = 5 }, sizeof(struct timeval)) < 0 ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, report) < 0) goto fail;
    child = fork();
    if (child < 0) goto fail;
    if (child == 0) {
        struct rusage before, after;
        const struct base_fd_map map[] = { { status[1], 3 }, { report[1], 20 } };
        if (base_child_prepare_fds(map, sizeof map / sizeof *map, 3) < 0) _exit(1);
        getrusage(RUSAGE_SELF, &before);
        struct extdisplay_broker_key empty = { 0 };
        int rc = extdisplay_broker_pump_test(&empty, 3);
        getrusage(RUSAGE_SELF, &after);
        struct pump_result res = { rc, rusage_cpu_ms(&before, &after) };
        (void)!write(20, &res, sizeof res);
        _exit(0);
    }
    char command[sizeof "listen 0 cable 0 " + 2 * EXTDISPLAY_BROKER_KEY_BYTES] = "listen 0 cable 0 ";
    base_hex_encode(key.key, sizeof key.key, command + sizeof "listen 0 cable 0 " - 1);
    static const char listening[] = "listening 0";
    char reply[sizeof listening];
    if (base_packet_send(status[0], command, strlen(command), &listener, 1, 0) < 0 ||
        recv(status[0], reply, sizeof reply, MSG_TRUNC) != sizeof listening - 1 ||
        memcmp(reply, listening, sizeof listening - 1)) goto fail;
    close(listener);
    close(status[1]);
    close(report[1]);
    listener = status[1] = report[1] = -1;
    tcp = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (tcp < 0 || connect(tcp, (const struct sockaddr *)&peer, peer_size) < 0 || set_nonblocking(tcp) < 0 ||
        set_nonblocking(report[0]) < 0) goto fail;
    cli = SSL_new(cli_ctx);
    rbio = BIO_new(BIO_s_mem());
    wbio = BIO_new(BIO_s_mem());
    if (!cli || !rbio || !wbio) goto fail;
    SSL_set_bio(cli, rbio, wbio);
    rbio = BIO_up_ref(rbio) ? rbio : NULL;
    wbio = BIO_up_ref(wbio) ? wbio : NULL;
    if (!rbio || !wbio) goto fail;

    long long deadline = base_monotonic_ms() + 5000;
    if (client_handshake_bio(cli, rbio, wbio, tcp, deadline) < 0 || (plain = activate(status[0], &slot)) < 0) goto fail;
    unsigned char msg[256], rec[1024], got[256];
    for (size_t i = 0; i < sizeof msg; i++) msg[i] = (unsigned char)((i * 37 + 11) & 0xff);
    if (SSL_write(cli, msg, (int)sizeof msg) != (int)sizeof msg) goto fail;
    int rec_len = BIO_read(wbio, rec, (int)sizeof rec);
    if (rec_len <= 32) goto fail;
    size_t first_half = (size_t)(rec_len / 2);
    if (write_all_fd(tcp, rec, first_half, deadline) < 0) goto fail;
    nanosleep(&(struct timespec){ 0, 200 * 1000 * 1000L }, NULL);
    unsigned char probe_byte;
    int no_early_data = read(plain, &probe_byte, 1) < 0 && errno == EAGAIN;
    if (write_all_fd(tcp, rec + first_half, (size_t)rec_len - first_half, deadline) < 0) goto fail;
    ok_payload = read_exact_fd(plain, got, sizeof got, deadline) == 0 && no_early_data && !memcmp(got, msg, sizeof got);

    (void)SSL_shutdown(cli);
    if (flush_wbio(wbio, tcp, deadline) < 0) goto fail;
    if (shutdown(tcp, SHUT_WR) < 0) goto fail;
    char want[64], closed[128];
    int len = snprintf(want, sizeof want, "closed %d peer-closed", slot);
    ok_clean = recv(status[0], closed, sizeof closed, 0) == len && !memcmp(closed, want, (size_t)len);
    if (shutdown(status[0], SHUT_WR) < 0) goto fail;
    struct pump_result res;
    if (read_exact_fd(report[0], (unsigned char *)&res, sizeof res, deadline) == 0) {
        got_res = 1;
        ok_no_spin = res.rc == 0 && res.cpu_ms >= 0 && res.cpu_ms < 80;
    }
fail:
    if (child > 0) {
        if (!got_res) kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) { }
    }
    SSL_free(cli);
    BIO_free(rbio);
    BIO_free(wbio);
    SSL_CTX_free(cli_ctx);
    const int opened[] = { listener, tcp, plain, status[0], status[1], report[0], report[1] };
    for (size_t i = 0; i < sizeof opened / sizeof *opened; i++) if (opened[i] >= 0) close(opened[i]);
    check_in("pump", ok_no_spin, "partial encrypted TLS record sleeps in poll without CPU spin");
    check_in("pump", ok_payload, "partial encrypted TLS record delivers intact plaintext once completed");
    check_in("pump", ok_clean, "partial encrypted TLS record closes cleanly with peer-closed detail");
    return ok_no_spin && ok_payload && ok_clean ? 0 : 1;
}

/* Pairing through the real pump. The LAN listener is a dual-stack socket
 * bound to lo; every case dials from its own 127.0.0.N, so the per-source
 * limit only sees the cases meant for it. */
static int lan_listener(unsigned *port, int *ifindex)
{
    struct sockaddr_in6 addr = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_ANY_INIT };
    socklen_t size = sizeof addr;
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    *ifindex = (int)if_nametoindex("lo");
    if (fd < 0 || *ifindex <= 0 || setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &(int){ 0 }, sizeof(int)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX, ifindex, sizeof *ifindex) < 0 ||
        bind(fd, (const struct sockaddr *)&addr, sizeof addr) < 0 || listen(fd, 8) < 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &size) < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    *port = ntohs(addr.sin6_port);
    return fd;
}

static int dial_from(unsigned port, unsigned source)
{
    const struct sockaddr_in from = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000000u | source) };
    const struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((unsigned short)port),
                                    .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &(struct timeval){ .tv_sec = 5 }, sizeof(struct timeval)) < 0 ||
        bind(fd, (const struct sockaddr *)&from, sizeof from) < 0 || connect(fd, (const struct sockaddr *)&to, sizeof to) < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

static int frame_put(int fd, const char *json)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX + 1];
    ssize_t n = extdisplay_pair_frame(frame, sizeof frame, "%s", json);
    return n > 0 && write_all_fd(fd, frame, (size_t)n, base_monotonic_ms() + 5000) == 0 ? 0 : -1;
}

/* The next cleartext frame, or NULL; *eof when the pump closed between frames. */
static struct json_object *frame_take_plain(int fd, int *eof)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX];
    uint32_t length = 0;
    ssize_t n = recv(fd, frame, sizeof length, MSG_WAITALL);
    *eof = n == 0 || (n < 0 && errno == ECONNRESET);
    if (n != (ssize_t)sizeof length) return NULL;
    memcpy(&length, frame, sizeof length);
    length = ntohl(length);
    if (!length || length > EXTDISPLAY_PAIR_FRAME_MAX || recv(fd, frame + sizeof length, length, MSG_WAITALL) != (ssize_t)length)
        return NULL;
    return extdisplay_pair_parse(frame + sizeof length, length, NULL, 0);
}

/* The next status line must be VERB SLOT[ REST]: the slot (REST copied), or -1. */
static int heard(int status, const char *verb, char *rest, size_t size)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 1];
    size_t len = strlen(verb);
    ssize_t n = recv(status, line, sizeof line - 1, 0);
    line[n > 0 ? n : 0] = '\0';
    if (strncmp(line, verb, len) || line[len] != ' ' || line[len + 1] < '0' || line[len + 1] >= '0' + EXTDISPLAY_BROKER_SLOTS ||
        (line[len + 2] && line[len + 2] != ' ')) {
        fprintf(stderr, "pair: the pump said \"%s\", not %s\n", line, verb);
        return -1;
    }
    if (rest) snprintf(rest, size, "%s", line[len + 2] ? line + len + 3 : "");
    return line[len + 1] - '0';
}

/* One command line. It returns once the pump has read the line (nothing left
 * in this end's send queue): the pump applies a command before its next poll,
 * so a connection dialed afterwards cannot overtake it. */
static int __attribute__((format(printf, 2, 3))) tell(int status, const char *format, ...)
{
    char line[EXTDISPLAY_BROKER_LINE_MAX + 1];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof line || base_packet_send(status, line, (size_t)n, NULL, 0, 0) < 0) return -1;
    for (long long until = base_monotonic_ms() + 5000; base_monotonic_ms() < until;) {
        int queued;
        if (ioctl(status, SIOCOUTQ, &queued) < 0) return -1;
        if (!queued) return 0;
        nanosleep(&(struct timespec){ 0, 1000 * 1000L }, NULL);
    }
    return -1;
}

/* A slot that ends before pair-done: pair-wrong first when it was a guess,
 * then pair-gone REASON, answered with forget. */
static int gone(int status, int wrong, const char *reason)
{
    char rest[EXTDISPLAY_BROKER_LINE_MAX];
    int slot = wrong ? heard(status, "pair-wrong", NULL, 0) : -2;
    int again = slot != -1 ? heard(status, "pair-gone", rest, sizeof rest) : -1;
    return again >= 0 && (!wrong || again == slot) && (!reason || !strcmp(rest, reason)) &&
           tell(status, "forget %d", again) == 0 ? 0 : -1;
}

/* Message 1 from 127.0.0.source with this secret under nonce. */
static int pair_dial(struct extdisplay_pair_session *s, unsigned port, unsigned source, const unsigned char *secret,
                     size_t secret_len, const unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES])
{
    unsigned char share[EXTDISPLAY_PAIR_SHARE_BYTES];
    char text[EXTDISPLAY_PAIR_FRAME_MAX], nonce_hex[2 * EXTDISPLAY_BROKER_NONCE_BYTES + 1], share_hex[2 * sizeof share + 1];
    if (extdisplay_pair_start(s, 1, secret, secret_len, nonce, NULL, share) < 0) return -1;
    int fd = dial_from(port, source);
    base_hex_encode(nonce, EXTDISPLAY_BROKER_NONCE_BYTES, nonce_hex);
    base_hex_encode(share, sizeof share, share_hex);
    snprintf(text, sizeof text, "{\"type\":\"pair\",\"n\":\"%s\",\"share\":\"%s\"}", nonce_hex, share_hex);
    if (fd >= 0 && frame_put(fd, text) < 0) { close(fd); fd = -1; }
    return fd;
}

/* Message 2: 0 with confirmP, 1 for a wrong code (BAD_MAC on confirmV), -1
 * otherwise; a refusal's reason goes to refused. */
static int pair_reply(struct extdisplay_pair_session *s, int fd, unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES],
                      char *refused, size_t size)
{
    unsigned char reply[EXTDISPLAY_PAIR_SHARE_BYTES + EXTDISPLAY_PAIR_CONFIRM_BYTES];
    int eof, r = -1;
    struct json_object *o = frame_take_plain(fd, &eof);
    const char *type = jobj_str_strict(o, "type"), *reason = jobj_str_strict(o, "reason");
    snprintf(refused, size, "%s", type && !strcmp(type, "pair-refused") && reason ? reason : "");
    if (type && !strcmp(type, "pair-verify") && extdisplay_pair_hex(o, "share", reply, EXTDISPLAY_PAIR_SHARE_BYTES) == 0 &&
        extdisplay_pair_hex(o, "confirm", reply + EXTDISPLAY_PAIR_SHARE_BYTES, EXTDISPLAY_PAIR_CONFIRM_BYTES) == 0)
        r = extdisplay_pair_finish(s, reply, confirm);
    json_object_put(o);
    return r;
}

/* Message 3: confirmP and the sealed name. */
static int pair_name(struct extdisplay_pair_session *s, int fd, const unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES],
                     const char *name)
{
    char text[EXTDISPLAY_PAIR_FRAME_MAX + 1], plain[EXTDISPLAY_PAIR_BOX_MAX], quoted[2 * EXTDISPLAY_BROKER_HOST_NAME + 2];
    char confirm_hex[2 * EXTDISPLAY_PAIR_CONFIRM_BYTES + 1], box[2 * (EXTDISPLAY_PAIR_BOX_MAX + EXTDISPLAY_PAIR_TAG_BYTES) + 1];
    base_hex_encode(confirm, EXTDISPLAY_PAIR_CONFIRM_BYTES, confirm_hex);
    if (extdisplay_pair_quote(name, quoted, sizeof quoted) < 0) return -1;
    snprintf(plain, sizeof plain, "{\"name\":%s}", quoted);
    if (extdisplay_pair_box(s, 1, "pair-confirm", plain, box, sizeof box) < 0) return -1;
    snprintf(text, sizeof text, "{\"type\":\"pair-confirm\",\"confirm\":\"%s\",\"box\":\"%s\"}", confirm_hex, box);
    return frame_put(fd, text);
}

/* Message 4: the opened pair-done box, owned, or NULL. */
static struct json_object *pair_result(struct extdisplay_pair_session *s, int fd)
{
    char plain[EXTDISPLAY_PAIR_BOX_MAX + 1];
    int eof;
    struct json_object *o = frame_take_plain(fd, &eof), *box = NULL;
    const char *type = jobj_str_strict(o, "type");
    int n = type && !strcmp(type, "pair-done") ? extdisplay_pair_box(s, 0, "pair-done", jobj_str_strict(o, "box"), plain, sizeof plain) : -1;
    if (n > 0) box = jobj_parse_strict(plain, (size_t)n, 2, 1);
    json_object_put(o);
    return box;
}

/* A held-phase TLS client: the session code or a paired identity. */
struct tls_peer { char identity[EXTDISPLAY_BROKER_IDENTITY_LEN + 1]; unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES]; };

static unsigned int psk_as(SSL *ssl, const char *hint, char *identity, unsigned int max_id,
                           unsigned char *psk, unsigned int max_psk)
{
    const struct tls_peer *peer = SSL_get_app_data(ssl);
    size_t len = strlen(peer->identity);
    (void)hint;
    if (max_id <= len || max_psk < sizeof peer->psk) return 0;
    memcpy(identity, peer->identity, len + 1);
    memcpy(psk, peer->psk, sizeof peer->psk);
    return sizeof peer->psk;
}

static SSL *tls_dial(SSL_CTX *ctx, unsigned port, struct tls_peer *peer)
{
    const struct sockaddr_in6 to = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT,
                                     .sin6_port = htons((unsigned short)port) };
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    SSL *ssl = fd >= 0 ? SSL_new(ctx) : NULL;
    if (ssl && setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &(struct timeval){ .tv_sec = 5 }, sizeof(struct timeval)) == 0 &&
        connect(fd, (const struct sockaddr *)&to, sizeof to) == 0 && SSL_set_fd(ssl, fd) && SSL_set_app_data(ssl, peer) &&
        SSL_connect(ssl) == 1) return ssl;
    SSL_free(ssl);
    if (fd >= 0) close(fd);
    return NULL;
}

static void tls_close(SSL *ssl)
{
    if (!ssl) return;
    int fd = SSL_get_fd(ssl);
    SSL_free(ssl);
    close(fd);
}

static int tls_put(SSL *ssl, const char *json)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX + 1];
    ssize_t n = extdisplay_pair_frame(frame, sizeof frame, "%s", json);
    return n > 0 && SSL_write(ssl, frame, (int)n) == (int)n ? 0 : -1;
}

static struct json_object *tls_take(SSL *ssl)
{
    unsigned char frame[sizeof(uint32_t) + EXTDISPLAY_PAIR_FRAME_MAX];
    size_t got = 0, want = sizeof(uint32_t);
    while (got < want) {
        int n = SSL_read(ssl, frame + got, (int)(want - got));
        if (n <= 0) return NULL;
        if ((got += (size_t)n) == sizeof(uint32_t) && want == sizeof(uint32_t)) {
            uint32_t length;
            memcpy(&length, frame, sizeof length);
            length = ntohl(length);
            if (!length || length > EXTDISPLAY_PAIR_FRAME_MAX) return NULL;
            want += length;
        }
    }
    return extdisplay_pair_parse(frame + sizeof(uint32_t), want - sizeof(uint32_t), NULL, 0);
}

static int credential_is(struct json_object *o, const char *lead_key, const char *lead,
                         const struct extdisplay_pair_credential *want)
{
    struct extdisplay_pair_credential got;
    const char *value = jobj_str_strict(o, lead_key);
    return value && !strcmp(value, lead) && extdisplay_pair_credential_parse(o, &got) == 0 && !memcmp(&got, want, sizeof got);
}

static void credential_parse_tests(const struct extdisplay_pair_credential *want)
{
    static const char *const invalid_names[] = { "null", "42", "\"Receiver\\u0000Suffix\"" };
    for (size_t i = 0; i < sizeof invalid_names / sizeof *invalid_names; i++) {
        char text[256];
        int n = snprintf(text, sizeof text, "{\"result\":\"paired\",\"host\":\"%s\",\"peer\":\"%s\",\"psk\":\"%s\",\"name\":%s}",
                         want->host, want->peer, want->psk, invalid_names[i]);
        struct json_object *o = n > 0 && (size_t)n < sizeof text ? jobj_parse_strict(text, (size_t)n, 2, 1) : NULL;
        struct extdisplay_pair_credential got;
        const struct extdisplay_pair_credential empty = { 0 };
        memset(&got, 0xff, sizeof got);
        int rejected = o && extdisplay_pair_credential_parse(o, &got) < 0;
        struct json_object *psk = jobj_get(o, "psk");
        const char *secret = psk ? json_object_get_string(psk) : NULL;
        check_in("pair", rejected && !memcmp(&got, &empty, sizeof got) && secret &&
                 !memcmp(secret, empty.psk, strlen(want->psk)), "invalid credential name refused and secrets cleared");
        json_object_put(o);
    }
}

static int pump_pairing_test(void)
{
    static const char code[] = "12345678", other_code[] = "87654321";
    static const struct extdisplay_pair_credential credential = {
        "00112233445566778899aabbccddeeff", "a1b2c3d4e5f60718293a4b5c6d7e8f90", "8899aabbccddeeff0011223344556677",
        "Receiver \"A\"" };
    credential_parse_tests(&credential);
    unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES], stale[EXTDISPLAY_BROKER_NONCE_BYTES];
    unsigned char record[EXTDISPLAY_PAIR_RECORD_MAX], right[EXTDISPLAY_PAIR_SECRET_MAX], wrong[EXTDISPLAY_PAIR_SECRET_MAX];
    unsigned char confirm[EXTDISPLAY_PAIR_CONFIRM_BYTES], cable_key[EXTDISPLAY_BROKER_KEY_BYTES], peer_key[EXTDISPLAY_BROKER_KEY_BYTES];
    char line[2 * EXTDISPLAY_PAIR_RECORD_MAX + 64], hex[2 * EXTDISPLAY_PAIR_RECORD_MAX + 1], refused[16];
    char rest[EXTDISPLAY_BROKER_LINE_MAX], nonce_hex[2 * EXTDISPLAY_BROKER_NONCE_BYTES + 1];
    struct extdisplay_pair_session a = { 0 }, b = { 0 };
    int status[2] = { -1, -1 }, lan = -1, cable = -1, ifindex = 0, fd = -1, other = -1, eof = 0, slot = -1, ok = 0;
    unsigned lan_port = 0;
    SSL_CTX *ctx = NULL;
    SSL *ssl = NULL;
    pid_t child = -1;
    struct sockaddr_in6 cable_addr;
    socklen_t cable_size = sizeof cable_addr;

    for (size_t i = 0; i < sizeof nonce; i++) nonce[i] = (unsigned char)(0x40 + i), stale[i] = (unsigned char)(0x80 + i);
    for (size_t i = 0; i < sizeof cable_key; i++) cable_key[i] = (unsigned char)(0x10 + i), peer_key[i] = (unsigned char)(0xa0 + i);
    const char *why = extdisplay_pair_init();
    int record_len = why ? -1 : extdisplay_pair_record(code, nonce, record, sizeof record);
    int right_len = extdisplay_pair_secret(code, nonce, right, sizeof right);
    int wrong_len = extdisplay_pair_secret(other_code, nonce, wrong, sizeof wrong);
    check_in("pair", record_len > 0 && right_len > 0 && wrong_len > 0, why ? why : "Botan derives a registration record and secrets");
    if (record_len <= 0 || right_len <= 0 || wrong_len <= 0) return 1;
    signal(SIGPIPE, SIG_IGN);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, status) < 0 ||
        setsockopt(status[0], SOL_SOCKET, SO_RCVTIMEO, &(struct timeval){ .tv_sec = 5 }, sizeof(struct timeval)) < 0 ||
        (lan = lan_listener(&lan_port, &ifindex)) < 0 || (cable = loopback_listener(0)) < 0 ||
        getsockname(cable, (struct sockaddr *)&cable_addr, &cable_size) < 0 ||
        !(ctx = extdisplay_broker_tls_context(NULL, psk_as))) {
        check_in("pair", 0, "set up the pump, a LAN listener on lo and a cable listener");
        goto done;
    }
    if ((child = fork()) == 0) {
        const struct base_fd_map map[] = { { status[1], 3 } };
        struct extdisplay_broker_key empty = { 0 };
        if (base_child_prepare_fds(map, sizeof map / sizeof *map, 3) < 0) _exit(1);
        _exit(extdisplay_broker_pump_test(&empty, 3) < 0 ? 1 : 0);
    }
    close(status[1]);
    status[1] = -1;
    base_hex_encode(cable_key, sizeof cable_key, hex);
    char reply[32];
    ok = child > 0;
    if (ok) {
        snprintf(line, sizeof line, "listen 1 lan %d", ifindex);
        ok = base_packet_send(status[0], line, strlen(line), &lan, 1, 0) == 0 &&
             recv(status[0], reply, sizeof reply, 0) == 11 && !memcmp(reply, "listening 1", 11);
        snprintf(line, sizeof line, "listen 0 cable 0 %s", hex);
        ok = ok && base_packet_send(status[0], line, strlen(line), &cable, 1, 0) == 0 &&
             recv(status[0], reply, sizeof reply, 0) == 11 && !memcmp(reply, "listening 0", 11);
        base_hex_encode(nonce, sizeof nonce, nonce_hex);
        base_hex_encode(record, (size_t)record_len, hex);
        ok = ok && tell(status[0], "pair-open %s %s", nonce_hex, hex) == 0;
    }
    check_in("pair", ok, "the pump takes a LAN listener, the cable listener and pair-open");
    if (!ok) goto done;

    /* The right code: pair-name, then the person's pair-done is sealed for the sender. */
    fd = pair_dial(&a, lan_port, 2, right, (size_t)right_len, nonce);
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) == 0 && pair_name(&a, fd, confirm, "Test Host") == 0 &&
         (slot = heard(status[0], "pair-name", rest, sizeof rest)) >= 0 && !strcmp(rest, "Test Host") &&
         tell(status[0], "pair-done %d %s %s %s %s", slot, credential.host, credential.peer, credential.psk, credential.name) == 0;
    struct json_object *box = ok ? pair_result(&a, fd) : NULL;
    ok = credential_is(box, "result", "paired", &credential) && !frame_take_plain(fd, &eof) && eof;
    json_object_put(box);
    check_in("pair", ok, "the right code: pair-name, then pair-done carries the sealed credential and the slot closes");
    extdisplay_pair_end(&a);
    if (fd >= 0) close(fd);

    /* A second pairer while one waits for the person: busy; then a decline. */
    fd = pair_dial(&a, lan_port, 3, right, (size_t)right_len, nonce);
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) == 0 && pair_name(&a, fd, confirm, "Host A") == 0 &&
         (slot = heard(status[0], "pair-name", rest, sizeof rest)) >= 0 && !strcmp(rest, "Host A");
    other = ok ? pair_dial(&b, lan_port, 4, right, (size_t)right_len, nonce) : -1;
    ok = ok && other >= 0 && pair_reply(&b, other, confirm, refused, sizeof refused) < 0 && !strcmp(refused, "busy") &&
         gone(status[0], 0, "busy") == 0 && tell(status[0], "pair-decline %d", slot) == 0;
    box = ok ? pair_result(&a, fd) : NULL;
    ok = jobj_str_strict(box, "result") && !strcmp(jobj_str_strict(box, "result"), "declined") && json_object_object_length(box) == 1;
    json_object_put(box);
    check_in("pair", ok, "a second pairer is refused busy while one waits; pair-decline seals declined");
    extdisplay_pair_end(&a);
    extdisplay_pair_end(&b);
    if (fd >= 0) close(fd);
    if (other >= 0) close(other);
    fd = other = -1;

    /* A share for another offer nonce. */
    fd = pair_dial(&a, lan_port, 5, right, (size_t)right_len, stale);
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) < 0 && !strcmp(refused, "stale") &&
         gone(status[0], 0, "stale") == 0;
    check_in("pair", ok, "a share for another offer nonce is refused stale");
    extdisplay_pair_end(&a);
    if (fd >= 0) close(fd);

    /* Wrong codes, all from 127.0.0.6: the prover sees BAD_MAC on confirmV and
     * leaves; a right prover that leaves after pair-verify; a bad confirmP. */
    fd = pair_dial(&a, lan_port, 6, wrong, (size_t)wrong_len, nonce);
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) == 1;
    if (fd >= 0) close(fd);
    ok = ok && gone(status[0], 1, NULL) == 0;
    extdisplay_pair_end(&a);
    check_in("pair", ok, "a wrong code: the prover closes after pair-verify; pair-wrong, then pair-gone");
    fd = pair_dial(&a, lan_port, 6, right, (size_t)right_len, nonce);
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) == 0;
    if (fd >= 0) close(fd);
    ok = ok && gone(status[0], 1, NULL) == 0;
    extdisplay_pair_end(&a);
    check_in("pair", ok, "a prover that leaves after pair-verify counts one wrong code");
    fd = pair_dial(&a, lan_port, 6, right, (size_t)right_len, nonce);
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) == 0;
    confirm[0] ^= 1;
    ok = ok && pair_name(&a, fd, confirm, "Test Host") == 0 && !frame_take_plain(fd, &eof) && eof && gone(status[0], 1, NULL) == 0;
    extdisplay_pair_end(&a);
    if (fd >= 0) close(fd);
    check_in("pair", ok, "a bad confirmP closes without a frame: pair-wrong, then pair-gone");
    ok = 1;
    for (int i = 0; i < 2 && ok; i++) {
        fd = pair_dial(&a, lan_port, 6, wrong, (size_t)wrong_len, nonce);
        ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) == 1;
        if (fd >= 0) close(fd);
        ok = ok && gone(status[0], 1, NULL) == 0;
        extdisplay_pair_end(&a);
    }
    fd = ok ? pair_dial(&a, lan_port, 6, right, (size_t)right_len, nonce) : -1;
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) < 0 && !strcmp(refused, "closed") &&
         gone(status[0], 0, "closed") == 0;
    extdisplay_pair_end(&a);
    if (fd >= 0) close(fd);
    check_in("pair", ok, "five wrong codes from one address do not block it, and then the pump refuses closed");

    /* A new window after the spent one; pair-close ends a pairing that waits
     * for confirmP without counting a wrong code. */
    ok = tell(status[0], "pair-close") == 0 && tell(status[0], "pair-open %s %s", nonce_hex, hex) == 0;
    fd = ok ? pair_dial(&a, lan_port, 7, right, (size_t)right_len, nonce) : -1;
    ok = fd >= 0 && pair_reply(&a, fd, confirm, refused, sizeof refused) == 0 && tell(status[0], "pair-close") == 0 &&
         !frame_take_plain(fd, &eof) && eof;
    extdisplay_pair_end(&a);
    if (fd >= 0) close(fd);
    fd = -1;
    ok = ok && gone(status[0], 0, "closed") == 0;
    check_in("pair", ok, "pair-close ends a pairing that waits for confirmP as closed, not as a wrong code");

    /* No window: a pairing frame fails like a handshake. */
    ok = (fd = dial_from(lan_port, 12)) >= 0 &&
         write_all_fd(fd, (const unsigned char *)"\0\0\0\100", 4, base_monotonic_ms() + 5000) == 0 &&
         !frame_take_plain(fd, &eof) && eof && (slot = heard(status[0], "gone", rest, sizeof rest)) >= 0 &&
         !strcmp(rest, "pairing frame while no pairing window is open") && tell(status[0], "forget %d", slot) == 0;
    if (fd >= 0) close(fd);
    fd = -1;
    check_in("pair", ok, "after pair-close a pairing frame is closed as a failed handshake");

    /* Junk counts against its source: an oversized frame, a malformed one and
     * a byte that is neither TLS nor pairing, then the fourth connection from
     * 127.0.0.13 is closed at accept (before any byte is read). */
    static const struct { const char *bytes; size_t len; const char *verb, *reason; } junk[] = {
        { "\0\0\x08\0", 4, "pair-gone", "invalid pairing frame length" },
        { "\0\0\0\x18{\"type\":\"pair\",\"n\":\"zz\"}", 28, "pair-gone", "invalid pairing frame" },
        { "GET / HTTP/1.0\r\n\r\n", 18, "gone", "not a TLS or pairing connection" },
    };
    ok = tell(status[0], "pair-open %s %s", nonce_hex, hex) == 0;
    for (size_t i = 0; ok && i < sizeof junk / sizeof *junk; i++) {
        fd = dial_from(lan_port, 13);
        ok = fd >= 0 && write_all_fd(fd, (const unsigned char *)junk[i].bytes, junk[i].len, base_monotonic_ms() + 5000) == 0 &&
             !frame_take_plain(fd, &eof) && eof && (slot = heard(status[0], junk[i].verb, rest, sizeof rest)) >= 0 &&
             !strcmp(rest, junk[i].reason) && tell(status[0], "forget %d", slot) == 0;
        if (fd >= 0) close(fd);
    }
    if (ok) {
        unsigned char byte;
        long long before = base_monotonic_ms();
        fd = dial_from(lan_port, 13);
        ssize_t n = fd >= 0 ? recv(fd, &byte, 1, 0) : -1;
        ok = fd >= 0 && (n == 0 || (n < 0 && errno == ECONNRESET)) && base_monotonic_ms() - before < 2000;
        if (fd >= 0) close(fd);
    }
    fd = -1;
    check_in("pair", ok, "oversized, malformed and non-TLS first frames count against the source: the fourth is closed at accept");

    /* Remember: a held cable guest of the session code names itself and
     * receives remembered; a second remember-name closes it. */
    struct tls_peer guest = { EXTDISPLAY_BROKER_SESSION_IDENTITY, { 0 } };
    memcpy(guest.psk, cable_key, sizeof guest.psk);
    ssl = tls_dial(ctx, ntohs(cable_addr.sin6_port), &guest);
    ok = ssl && (slot = heard(status[0], "auth", rest, sizeof rest)) >= 0 && !strcmp(rest, "-2 0") && tell(status[0], "hold %d ", slot) == 0;
    struct json_object *o = ok ? tls_take(ssl) : NULL;
    ok = ok && jobj_str_strict(o, "showing") && !strcmp(jobj_str_strict(o, "type"), "held") && tell(status[0], "remember %d", slot) == 0;
    json_object_put(o);
    o = ok ? tls_take(ssl) : NULL;
    ok = ok && !strcmp(jobj_str_strict(o, "type"), "remember") && json_object_object_length(o) == 1 &&
         tls_put(ssl, "{\"type\":\"remember-name\",\"name\":\"Guest\"}") == 0 &&
         heard(status[0], "remember-name", rest, sizeof rest) == slot && !strcmp(rest, "Guest") &&
         tell(status[0], "remembered %d %s %s %s %s", slot, credential.host, credential.peer, credential.psk, credential.name) == 0;
    json_object_put(o);
    o = ok ? tls_take(ssl) : NULL;
    ok = ok && credential_is(o, "type", "remembered", &credential) &&
         tls_put(ssl, "{\"type\":\"remember-name\",\"name\":\"Again\"}") == 0 &&
         heard(status[0], "gone", rest, sizeof rest) == slot && !strcmp(rest, "invalid lobby frame length") &&
         tell(status[0], "forget %d", slot) == 0;
    json_object_put(o);
    tls_close(ssl);
    ssl = NULL;
    check_in("pair", ok, "remember: remember-name reaches the broker, remembered reaches the guest; a second answer closes it");

    /* peers: the table grows live (a paired identity authenticates), and a
     * table that drops an index is a protocol error that ends the pump. */
    struct tls_peer paired_peer = { "", { 0 } };
    unsigned char id_nonce[EXTDISPLAY_BROKER_NONCE_BYTES] = { 1 };
    int table = base_memfd_sealed("extdisplay-peers", sizeof peer_key, peer_key);
    memcpy(paired_peer.psk, peer_key, sizeof peer_key);
    ok = table >= 0 && extdisplay_broker_identity(peer_key, id_nonce, EXTDISPLAY_BROKER_IDENTITY_DISPLAY, paired_peer.identity) == 0 &&
         base_packet_send(status[0], "peers", 5, &table, 1, 0) == 0 &&
         (ssl = tls_dial(ctx, ntohs(cable_addr.sin6_port), &paired_peer)) &&
         (slot = heard(status[0], "auth", rest, sizeof rest)) >= 0 && !strcmp(rest, "0 0") &&
         tell(status[0], "drop %d released", slot) == 0 && heard(status[0], "gone", rest, sizeof rest) == slot &&
         !strcmp(rest, "released") && tell(status[0], "forget %d", slot) == 0;
    if (table >= 0) close(table);
    tls_close(ssl);
    ssl = NULL;
    table = base_memfd_sealed("extdisplay-peers", 0, "");
    ok = ok && table >= 0 && base_packet_send(status[0], "peers", 5, &table, 1, 0) == 0 &&
         recv(status[0], line, sizeof line, 0) == 0;
    if (table >= 0) close(table);
    check_in("pair", ok, "peers grows the PSK table live; a table that drops a peer ends the pump");

done:
    if (status[0] >= 0) shutdown(status[0], SHUT_WR);
    if (child > 0) {
        if (waitpid(child, NULL, WNOHANG) == 0) {
            nanosleep(&(struct timespec){ 0, 300 * 1000 * 1000L }, NULL);
            if (waitpid(child, NULL, WNOHANG) == 0) kill(child, SIGKILL);
        }
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) { }
    }
    tls_close(ssl);
    SSL_CTX_free(ctx);
    extdisplay_pair_end(&a);
    extdisplay_pair_end(&b);
    OPENSSL_cleanse(right, sizeof right);
    OPENSSL_cleanse(wrong, sizeof wrong);
    const int opened[] = { status[0], status[1], lan, cable, fd, other };
    for (size_t i = 0; i < sizeof opened / sizeof *opened; i++) if (opened[i] >= 0) close(opened[i]);
    return failures ? 1 : 0;
}

/* A paired connection of this kind, and the pump's line about it. Its small
 * receive buffer keeps what the kernel holds for a reader that stops short. */
static SSL *paired_dial(SSL_CTX *ctx, unsigned port, struct tls_peer *peer, char kind, int status, int *slot)
{
    static unsigned char nonce[EXTDISPLAY_BROKER_NONCE_BYTES];
    char rest[EXTDISPLAY_BROKER_LINE_MAX];
    nonce[0]++;
    if (extdisplay_broker_identity(peer->psk, nonce, kind, peer->identity) < 0) return NULL;
    SSL *ssl = tls_dial(ctx, port, peer);
    if (!ssl) return NULL;
    (void)setsockopt(SSL_get_fd(ssl), SOL_SOCKET, SO_RCVBUF, &(int){ 65536 }, sizeof(int));
    *slot = heard(status, kind == EXTDISPLAY_BROKER_IDENTITY_VIEW ? "view" : "auth", rest, sizeof rest);
    if (*slot >= 0 && rest[0] == (peer->psk[0] ? '1' : '0') && !strcmp(rest + 1, " 0")) return ssl;
    tls_close(ssl);
    return NULL;
}

static int took(SSL *ssl, const char *type)
{
    struct json_object *o = tls_take(ssl);
    const char *got = jobj_str_strict(o, "type");
    int ok = got && !strcmp(got, type);
    json_object_put(o);
    return ok;
}

/* A viewer that is held hears who has the picture, or (NULL) nothing about that. */
static int told_held(SSL *ssl, const char *showing)
{
    struct json_object *o = tls_take(ssl);
    const char *type = jobj_str_strict(o, "type"), *name = jobj_str_strict(o, "showing");
    int ok = type && !strcmp(type, "held") && json_object_object_length(o) == (showing ? 2 : 1) &&
             (showing ? name && !strcmp(name, showing) : !name);
    json_object_put(o);
    return ok;
}

/* Nothing more comes: the pump closed, orderly or not. */
static int tls_ended(SSL *ssl)
{
    unsigned char byte;
    ERR_clear_error();
    int r = SSL_read(ssl, &byte, 1), e = SSL_get_error(ssl, r);
    return r <= 0 && e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE;
}

/* What the pump says when it is through with a slot. */
static int over(int status, int slot, const char *verb, const char *reason)
{
    char rest[EXTDISPLAY_BROKER_LINE_MAX];
    return heard(status, verb, rest, sizeof rest) == slot && !strcmp(rest, reason) && tell(status, "forget %d", slot) == 0;
}

/* The same picture again and again, from *sent on, until limit bytes are written
 * or the stream takes no more. -1: the stream failed. */
static int feed(int fd, const unsigned char *picture, size_t len, size_t *sent, size_t limit)
{
    while (*sent < limit) {
        size_t at = *sent % len, part = len - at < limit - *sent ? len - at : limit - *sent;
        ssize_t n = send(fd, picture + at, part, MSG_NOSIGNAL);
        if (n > 0) *sent += (size_t)n;
        else if (n < 0 && errno == EAGAIN) return 0;
        else if (n == 0 || errno != EINTR) return -1;
    }
    return 0;
}

static int pump_view_test(void)
{
    enum { PICTURE = sizeof(uint32_t) + EXTDISPLAY_WIRE_MAX, ENDLESS = 64 * PICTURE };
    static const char control[] = "{\"type\":\"frameShown\"}", hello[] = "{\"type\":\"hello\"}";
    struct extdisplay_broker_key key = { .peer_count = 2 };
    struct tls_peer viewer = { "", { 0 } }, other = { "", { 0 } };
    unsigned char *picture = malloc(PICTURE + 128), chunk[16384], got[sizeof(uint32_t) + sizeof control];
    int status[2] = { -1, -1 }, listener = -1, plain = -1, shown = -1, slot = -1, display = -1, ok = 0;
    struct sockaddr_in6 addr;
    socklen_t size = sizeof addr;
    SSL_CTX *ctx = NULL;
    SSL *view = NULL, *host = NULL, *ssl = NULL;
    pid_t child = -1;

    other.psk[0] = key.peers[1][0] = 0x5a; /* peer 0 is the all-zero key: paired_dial tells them by the first byte */
    signal(SIGPIPE, SIG_IGN);
    if (picture && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, status) == 0 &&
        setsockopt(status[0], SOL_SOCKET, SO_RCVTIMEO, &(struct timeval){ .tv_sec = 5 }, sizeof(struct timeval)) == 0 &&
        (listener = loopback_listener(0)) >= 0 && getsockname(listener, (struct sockaddr *)&addr, &size) == 0 &&
        (ctx = extdisplay_broker_tls_context(NULL, psk_as)) && (child = fork()) == 0) {
        const struct base_fd_map map[] = { { status[1], 3 } };
        if (base_child_prepare_fds(map, sizeof map / sizeof *map, 3) < 0) _exit(1);
        _exit(extdisplay_broker_pump_test(&key, 3) < 0 ? 1 : 0);
    }
    if (status[1] >= 0) close(status[1]);
    status[1] = -1;
    char reply[32];
    ok = child > 0 && base_packet_send(status[0], "listen 0 cable 0", 16, &listener, 1, 0) == 0 &&
         recv(status[0], reply, sizeof reply, 0) == 11 && !memcmp(reply, "listening 0", 11);
    check_in("view", ok, "the pump takes a listener and two paired peers");
    if (!ok) goto done;
    unsigned port = ntohs(addr.sin6_port);
    const uint32_t length = htonl(EXTDISPLAY_WIRE_MAX);
    memcpy(picture, &length, sizeof length);
    for (size_t i = sizeof length; i < PICTURE; i++) picture[i] = (unsigned char)(i * 31 + (i >> 11));

    /* A refusal, and a viewer that does not wait for the answer. */
    ok = (ssl = paired_dial(ctx, port, &viewer, EXTDISPLAY_BROKER_IDENTITY_VIEW, status[0], &slot)) &&
         tell(status[0], "drop %d refused off", slot) == 0 && took(ssl, "refused") && tls_ended(ssl) &&
         over(status[0], slot, "closed", "dropped");
    tls_close(ssl);
    check_in("view", ok, "v is reported as view PEER LISTENER; a refusal reaches the viewer, then the connection closes");
    ok = (ssl = paired_dial(ctx, port, &viewer, EXTDISPLAY_BROKER_IDENTITY_VIEW, status[0], &slot)) &&
         tls_put(ssl, hello) == 0 && tls_ended(ssl) && over(status[0], slot, "gone", "closed or spoke before viewing");
    tls_close(ssl);
    check_in("view", ok, "a viewer that speaks before viewing is closed without an answer");
    ok = (ssl = paired_dial(ctx, port, &viewer, EXTDISPLAY_BROKER_IDENTITY_VIEW, status[0], &slot)) &&
         tell(status[0], "hold %d ", slot) == 0 && told_held(ssl, NULL) &&
         tell(status[0], "hold %d Host \"B\"", slot) == 0 && told_held(ssl, "Host \"B\"") &&
         tell(status[0], "drop %d refused busy", slot) == 0 && took(ssl, "refused") && tls_ended(ssl) &&
         over(status[0], slot, "closed", "dropped");
    tls_close(ssl);
    check_in("view", ok, "a viewer can be held: it hears so, then who has the picture, and can still be refused");
    ok = (ssl = paired_dial(ctx, port, &viewer, EXTDISPLAY_BROKER_IDENTITY_VIEW, status[0], &slot)) &&
         tell(status[0], "hold %d ", slot) == 0 && told_held(ssl, NULL) && tls_put(ssl, hello) == 0 && tls_ended(ssl) &&
         over(status[0], slot, "gone", "spoke before viewing");
    tls_close(ssl);
    ssl = NULL;
    check_in("view", ok, "a held viewer that speaks before viewing is closed without an answer");

    ok = (view = paired_dial(ctx, port, &viewer, EXTDISPLAY_BROKER_IDENTITY_VIEW, status[0], &slot)) &&
         (plain = stream_to(status[0], slot)) >= 0 && heard(status[0], "active", NULL, 0) == slot && took(view, "viewing") &&
         tls_put(view, hello) == 0 && read_exact_fd(plain, got, sizeof(uint32_t) + sizeof hello - 1, base_monotonic_ms() + 5000) == 0 &&
         !memcmp(got + sizeof(uint32_t), hello, sizeof hello - 1);
    check_in("view", ok, "an accepted view: viewing goes out, then active is reported; the viewer's hello reaches the engine");

    /* The viewer stops reading: the engine is held back. A display session
     * beside it goes on in both directions meanwhile. */
    size_t sent = 0, read_back = 0;
    int stalled = 0;
    while (ok && !stalled && sent < ENDLESS) {
        struct pollfd p = { plain, POLLOUT, 0 };
        ok = feed(plain, picture, PICTURE, &sent, ENDLESS) == 0;
        stalled = ok && poll(&p, 1, 500) == 0;
    }
    check_in("view", ok && stalled, "a viewer that stops reading stops the engine: the pump holds no more than its buffer");
    int beside = ok && (host = paired_dial(ctx, port, &other, EXTDISPLAY_BROKER_IDENTITY_DISPLAY, status[0], &display)) &&
                 (shown = stream_to(status[0], display)) >= 0 && heard(status[0], "active", NULL, 0) == display;
    for (int i = 0; beside && i < 64; i++) {
        /* The host's picture bytes come through unframed; the worker's control frame goes back. */
        memset(chunk, i, sizeof chunk);
        beside = SSL_write(host, chunk, sizeof chunk) == (int)sizeof chunk;
        memset(chunk, 0xff, sizeof chunk);
        beside = beside && read_exact_fd(shown, chunk, sizeof chunk, base_monotonic_ms() + 5000) == 0 &&
                 chunk[0] == i && chunk[sizeof chunk - 1] == i;
        ssize_t n = extdisplay_pair_frame(chunk, sizeof chunk, "%s", control);
        beside = beside && n > 0 && write_all_fd(shown, chunk, (size_t)n, base_monotonic_ms() + 5000) == 0 && took(host, "frameShown");
    }
    check_in("view", beside, "a display session relays both ways while the view beside it is held back");

    /* It reads again, slowly: every byte arrives, and its own frames go through. */
    size_t limit = (sent + PICTURE - 1) / PICTURE * PICTURE;
    while (ok && read_back < limit) {
        int n = 0;
        ok = feed(plain, picture, PICTURE, &sent, limit) == 0 &&
             (read_back == sent || (n = SSL_read(view, chunk, sizeof chunk)) > 0);
        for (size_t at = 0, part; ok && at < (size_t)n; at += part, read_back += part) {
            size_t from = read_back % PICTURE;
            part = PICTURE - from < (size_t)n - at ? PICTURE - from : (size_t)n - at;
            ok = !memcmp(chunk + at, picture + from, part);
        }
    }
    check_in("view", ok && limit && read_back == limit, "pictures of the largest size arrive whole once the viewer reads again");
    ok = ok && tls_put(view, control) == 0 && read_exact_fd(plain, got, sizeof got - 1, base_monotonic_ms() + 5000) == 0 &&
         !memcmp(got + sizeof(uint32_t), control, sizeof control - 1);
    check_in("view", ok, "the viewer's control frames reach the engine");

    /* closing in the middle of a picture: its rest goes out, what the engine
     * sends after it does not, and the display session stays. */
    const size_t last = sizeof length + (1u << 20);
    const uint32_t last_length = htonl(1u << 20);
    memcpy(picture, &last_length, sizeof last_length);
    sent = 0;
    ok = ok && feed(plain, picture, last, &sent, last / 2) == 0 && SSL_read(view, chunk, 1) == 1 && chunk[0] == picture[0] &&
         tell(status[0], "drop %d closing", slot) == 0;
    for (read_back = 1; ok && read_back < last;) {
        int n = 0;
        size_t part = last - read_back < sizeof chunk ? last - read_back : sizeof chunk;
        /* The pump may close its end before it has all of the second picture. */
        ok = (feed(plain, picture, last, &sent, last + 1000) == 0 || sent >= last) &&
             (read_back >= sent || ((n = SSL_read(view, chunk, (int)part)) > 0 && !memcmp(chunk, picture + read_back, (size_t)n)));
        if (ok) read_back += (size_t)n;
    }
    ok = ok && took(view, "closing") && tls_ended(view) && over(status[0], slot, "closed", "dropped");
    ssize_t left = ok ? recv(plain, chunk, 1, MSG_DONTWAIT) : -1;
    ok = ok && (left == 0 || (left < 0 && errno == ECONNRESET));
    check_in("view", ok, "a view ends after the picture that has started, with closing");
    beside = beside && tls_put(host, control) == 0 && read_exact_fd(shown, got, sizeof got - 1, base_monotonic_ms() + 5000) == 0;
    check_in("view", beside, "the end of a view leaves the display session alone");
    tls_close(view);
    close(plain);
    plain = -1;

    /* The engine ends while its viewer is behind and still talks: what goes to
     * the engine is lost, what it said last is not. */
    ssize_t word = extdisplay_pair_frame(picture + PICTURE, 128, "%s", "{\"type\":\"unavailable\",\"reason\":\"stopped\"}");
    const size_t total = PICTURE + (size_t)(word > 0 ? word : 0);
    memcpy(picture, &length, sizeof length);
    sent = read_back = 0;
    ok = word > 0 && (view = paired_dial(ctx, port, &viewer, EXTDISPLAY_BROKER_IDENTITY_VIEW, status[0], &slot)) &&
         (plain = stream_to(status[0], slot)) >= 0 && heard(status[0], "active", NULL, 0) == slot && took(view, "viewing");
    while (ok && read_back < total) {
        size_t part = total - read_back < sizeof chunk ? total - read_back : sizeof chunk;
        if (plain >= 0 && feed(plain, picture, total, &sent, total) < 0) break;
        if (plain >= 0 && sent == total) {
            close(plain);
            plain = -1;
            ok = tls_put(view, control) == 0;
        }
        int n = SSL_read(view, chunk, (int)part);
        ok = ok && n > 0 && !memcmp(chunk, picture + read_back, (size_t)n);
        if (ok) read_back += (size_t)n;
    }
    ok = ok && read_back == total && tls_ended(view) && over(status[0], slot, "closed", "peer-closed");
    check_in("view", ok, "an engine's last message arrives although its viewer spoke after the engine ended");
    tls_close(view);
    if (plain >= 0) close(plain);
    plain = -1;

    /* The next view, held before, takes the place; a frame no control message can have ends it. */
    static const unsigned char oversized[] = { 0, 0, 0x80, 0 };
    ok = (view = paired_dial(ctx, port, &viewer, EXTDISPLAY_BROKER_IDENTITY_VIEW, status[0], &slot)) &&
         tell(status[0], "hold %d ", slot) == 0 && told_held(view, NULL) &&
         (plain = stream_to(status[0], slot)) >= 0 && heard(status[0], "active", NULL, 0) == slot && took(view, "viewing") &&
         SSL_write(view, oversized, sizeof oversized) == (int)sizeof oversized && tls_ended(view) &&
         over(status[0], slot, "closed", "invalid viewer frame length");
    check_in("view", ok, "a viewer's frame longer than a control message ends its view");
    tls_close(host);
    host = NULL;
    ok = beside && over(status[0], display, "closed", "peer-closed");
    check_in("view", ok, "the display session ends by itself");

done:
    if (status[0] >= 0) close(status[0]);
    if (child > 0) while (waitpid(child, NULL, 0) < 0 && errno == EINTR) { }
    tls_close(view);
    tls_close(host);
    SSL_CTX_free(ctx);
    free(picture);
    const int opened[] = { listener, plain, shown };
    for (size_t i = 0; i < sizeof opened / sizeof *opened; i++) if (opened[i] >= 0) close(opened[i]);
    return failures ? 1 : 0;
}

/* Keep independent OpenSSL negotiation assertions here; bidirectional
 * relay/close is exercised by the real pump regression and broker tests. */
static int serve(const char *port_text, const char *key_text, int count)
{
    struct extdisplay_broker_key key = { .set = 1, .peer_count = 1 };
    SSL_CTX *ctx;
    signal(SIGPIPE, SIG_IGN);
    int listener = loopback_listener((unsigned)atoi(port_text));
    if (listener < 0 || base_hex_decode(key_text, key.key, sizeof key.key) < 0 || extdisplay_broker_tls_init() < 0 ||
        !(ctx = extdisplay_broker_tls_context(&key, NULL))) {
        printf("SETUP failed\n");
        return 1;
    }
    memcpy(key.peers[0], key.key, sizeof key.key);
    printf("READY\n");
    fflush(stdout);
    for (int i = 0; i < count; i++) {
        struct pollfd ready = { listener, POLLIN, 0 };
        if (poll(&ready, 1, 15000) <= 0) return 1;
        int tcp = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
        SSL *ssl = SSL_new(ctx);
        if (tcp < 0 || !ssl) return 1;
        struct extdisplay_broker_handshake match;
        const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
        const char *reason;
        int r = extdisplay_broker_tls_begin(ssl, tcp, &match);
        if (r == 0) while ((r = extdisplay_broker_tls_step(ssl, &match, &reason)) > 0) {
            struct pollfd p = { tcp, (short)r, 0 };
            int n, left;
            do {
                left = base_deadline_left_ms(&deadline);
                n = left > 0 ? poll(&p, 1, left) : 0;
            } while (n < 0 && errno == EINTR);
            if (n <= 0 || (p.revents & POLLNVAL)) { r = -1; break; }
        }
        if (r < 0) {
            puts("HANDSHAKE refused");
        } else {
            const unsigned char *alpn;
            unsigned alpn_len;
            SSL_get0_alpn_selected(ssl, &alpn, &alpn_len);
            printf("HANDSHAKE ok\nPROFILE version=%s cipher=%s alpn=%.*s peer=%d reused=%d\n", SSL_get_version(ssl),
                   SSL_CIPHER_get_name(SSL_get_current_cipher(ssl)), (int)alpn_len, (const char *)alpn,
                   match.peer, SSL_session_reused(ssl));
        }
        fflush(stdout);
        SSL_free(ssl);
        close(tcp);
    }
    SSL_CTX_free(ctx);
    close(listener);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "code")) return code_tests();
    if (argc == 2 && !strcmp(argv[1], "pump")) return pump_partial_record_test();
    if (argc == 2 && !strcmp(argv[1], "pair")) return pump_pairing_test();
    if (argc == 2 && !strcmp(argv[1], "view")) return pump_view_test();
    if (argc == 5 && !strcmp(argv[1], "serve")) return serve(argv[2], argv[3], atoi(argv[4]));
    fprintf(stderr, "usage: test-extdisplay-broker-tls code | pump | pair | view | serve PORT KEY_HEX COUNT\n");
    return 2;
}
