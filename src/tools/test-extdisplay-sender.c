/* Rootless loopback regression: run the actual sender and broker TLS profile. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/err.h>

#include "exec.h"
#include "extdisplay-broker-protocol.h"
#include "extdisplay-protocol.h"
#include "file-io.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

enum scenario { CODE, PEER, WRONG };
static const char peer_id[] = "0011223344556677";
static const char identity[] = "locachy-peer-0011223344556677";
static const char key_hex[] = "0001020304f5e6d7c8b9aa9b8c7d6e5f";
static const char *const scenarios[] = {
    [CODE] = "Base32 pairing, H.264, input, pong, forced IDR and clean closing",
    [PEER] = "persistent peer JSON PSK identity and two Annex-B frames",
    [WRONG] = "wrong PSK rejected by the TLS handshake",
};

struct server {
    enum scenario scenario;
    int listener;
    struct extdisplay_broker_key key;
    struct base_deadline deadline;
    struct extdisplay_parser parser;
    unsigned frames;
    int welcome, config, sent_inputs, pong, idr, sent_closing, closed;
    const char *failure;
};

static int fail(struct server *s, const char *message)
{
    if (!s->failure) s->failure = message;
    return -1;
}

static int wait_event(const struct base_deadline *deadline, int fd, short events)
{
    for (;;) {
        int ms = base_deadline_left_ms(deadline);
        if (ms <= 0) return -1;
        struct pollfd p = { fd, events, 0 };
        int r = poll(&p, 1, ms);
        if (r < 0 && errno == EINTR) continue;
        return r > 0 && !(p.revents & POLLNVAL) ? 0 : -1;
    }
}

static int tls_io(struct server *s, SSL *ssl, int writing, void *buffer, size_t len, size_t *got)
{
    for (;;) {
        ERR_clear_error();
        int r = writing ? SSL_write_ex(ssl, buffer, len, got) : SSL_read_ex(ssl, buffer, len, got);
        if (r == 1) return 0;
        int e = SSL_get_error(ssl, r);
        short event = e == SSL_ERROR_WANT_READ ? POLLIN : e == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
        if (!event || wait_event(&s->deadline, SSL_get_fd(ssl), event) < 0)
            return fail(s, writing ? "TLS frame send failed/timed out" : "TLS frame receive failed/timed out");
    }
}

/* Send several controls in one TLS write, without relying on TCP packet boundaries. */
static int controls(struct server *s, SSL *ssl, const char *const *messages, size_t n)
{
    unsigned char buffer[2048];
    size_t used = 0;
    for (size_t i = 0; i < n; i++) {
        size_t len = strlen(messages[i]);
        if (sizeof buffer - used < len + 4) return fail(s, "test control batch overflow");
        uint32_t prefix = htonl((uint32_t)len);
        memcpy(buffer + used, &prefix, 4);
        memcpy(buffer + used + 4, messages[i], len);
        used += len + 4;
    }
    for (size_t off = 0; off < used;) {
        size_t got;
        if (tls_io(s, ssl, 1, buffer + off, used - off, &got) < 0) return -1;
        off += got;
    }
    return 0;
}

static int send_inputs(struct server *s, SSL *ssl)
{
    char pointer[96], touch[256], key[160], cancel[64];
    struct extdisplay_touch_point point = { 0, EXTDISPLAY_TOUCH_DOWN, 0.25, 0.75, 10, 20 };
    if (extdisplay_pointer_json(pointer, sizeof pointer, 0.5, 0.5) < 0 ||
        extdisplay_touch_frame_json(touch, sizeof touch, &point, 1) < 0 ||
        extdisplay_key_json(key, sizeof key, 1, 30, 97, 0, 0, 1) < 0 ||
        extdisplay_cancel_json(cancel, sizeof cancel) < 0) return fail(s, "cannot format test input");
    const char *const batch[] = { "{\"type\":\"kf\"}", pointer, touch, key, cancel, "{\"type\":\"ping\",\"t\":42}" };
    return controls(s, ssl, batch, COUNT(batch));
}

static int check_frame(void *data, const unsigned char *payload, size_t len)
{
    struct server *s = data;
    struct extdisplay_control c;
    if (extdisplay_control_parse(payload, len, &c) < 0) return fail(s, "invalid framed sender payload");
    if (s->closed) return fail(s, "sender sent a payload after closing");
    if (!s->welcome) {
        if (c.type != EXTDISPLAY_MSG_WELCOME || c.input_caps != EXTDISPLAY_INPUT_TOUCH)
            return fail(s, "expected extended welcome with core input and touch only");
        s->welcome = 1;
    } else if (!s->config) {
        if (c.type != EXTDISPLAY_MSG_CONFIG || c.codec != EXTDISPLAY_CODEC_H264 ||
            c.width != 320 || c.height != 240 || c.fps != 30)
            return fail(s, "expected H.264 streamConfig at 320x240/30");
        s->config = 1;
    } else if (c.type == EXTDISPLAY_MSG_VIDEO) {
        if (c.video_offset || extdisplay_annex_b(payload, len) < 0) return fail(s, "video lacks four-byte Annex-B start codes");
        unsigned nals = 0;
        for (size_t i = 0; i + 4 < len; i++) if (!memcmp(payload + i, "\0\0\0\1", 4))
            nals |= 1u << (payload[i + 4] & 31);
        const unsigned idr = 1u << 5, headers = (1u << 7) | (1u << 8);
        if (!(nals & ((1u << 1) | idr))) return fail(s, "video frame has no H.264 slice");
        s->frames++;
        if (s->frames == 1 && (nals & (idr | headers)) != (idr | headers))
            return fail(s, "initial H.264 frame is not an IDR with SPS/PPS");
        if (s->frames == 2 && (nals & idr)) return fail(s, "second H.264 frame unexpectedly contains an IDR before kf");
        if (s->sent_inputs && (nals & idr)) {
            if ((nals & headers) != headers) return fail(s, "requested IDR has no SPS/PPS");
            s->idr = 1;
        }
    } else if (c.type == EXTDISPLAY_MSG_PONG) {
        if (!s->sent_inputs || c.timestamp != 42 || s->pong) return fail(s, "wrong pong response");
        s->pong = 1;
    } else if (c.type == EXTDISPLAY_MSG_CLOSING) s->closed = 1;
    else return fail(s, "unexpected sender control");
    return 0;
}

static int exchange(struct server *s, SSL *ssl)
{
    /* videoCaps uses the broker receiver's real object schema. */
    const char *const hello[] = { "{\"type\":\"hello\",\"pv\":3,\"locachy\":1,\"device\":\"LOCachy\",\"extendedOnly\":true,"
        "\"pixelsWide\":320,\"pixelsHigh\":240,\"scale\":1.0,\"displayMaxFrameRate\":30,"
        "\"videoCaps\":[{\"codec\":\"h264\",\"maxWidth\":4096,\"maxHeight\":4096,\"maxFrameRate\":60}],"
        "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\",\"touch\",\"capsLock\",\"tablet\"]}" };
    if (controls(s, ssl, hello, COUNT(hello)) < 0) return -1;
    while (!s->closed) {
        unsigned char buffer[16384];
        size_t got;
        if (tls_io(s, ssl, 0, buffer, sizeof buffer, &got) < 0 ||
            extdisplay_parser_feed(&s->parser, buffer, got, check_frame, s) < 0) return fail(s, "invalid sender framing");
        if (s->scenario != CODE) continue;
        if (!s->sent_inputs && s->frames >= 2) {
            if (send_inputs(s, ssl) < 0) return -1;
            s->sent_inputs = 1;
        }
        if (s->pong && s->idr && !s->sent_closing) {
            const char *const closing[] = { "{\"type\":\"closing\"}" };
            if (s->closed || controls(s, ssl, closing, COUNT(closing)) < 0) return fail(s, "sender closed before receiver closing");
            s->sent_closing = 1;
        }
    }
    if (extdisplay_parser_eof(&s->parser) || !s->welcome || !s->config ||
        (s->scenario == PEER && s->frames != 2) ||
        (s->scenario == CODE && (!s->pong || !s->idr || !s->sent_closing || s->frames < 3 || s->frames > 6)))
        return fail(s, "round-trip ended before all checks completed");
    return 0;
}

static void *serve(void *arg)
{
    struct server *s = arg;
    SSL_CTX *ctx = extdisplay_broker_tls_context(&s->key);
    SSL *ssl = ctx ? SSL_new(ctx) : NULL;
    int fd = -1;
    if (!ssl) fail(s, "cannot initialize broker TLS context");
    else if (wait_event(&s->deadline, s->listener, POLLIN) < 0 ||
             (fd = accept4(s->listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) < 0) fail(s, "sender did not connect");
    else {
        int accepted = extdisplay_broker_tls_accept(ssl, fd, s->deadline.at_ms);
        if (s->scenario == WRONG) {
            int bad_mac = 0;
            for (unsigned long err; (err = ERR_get_error()) != 0;)
                if (ERR_GET_REASON(err) == SSL_R_DECRYPTION_FAILED_OR_BAD_RECORD_MAC) bad_mac = 1;
            if (accepted == 0 || !bad_mac)
                fail(s, "expected bad-record-MAC rejection, not a timeout or unrelated failure");
        } else if (accepted < 0) fail(s, "broker rejected sender TLS profile or PSK");
        else if (exchange(s, ssl) == 0) (void)SSL_shutdown(ssl);
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    if (fd >= 0) close(fd);
    extdisplay_parser_clear(&s->parser);
    return NULL;
}

static int listen_loopback(char *endpoint, size_t size)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr = { .s_addr = htonl(INADDR_LOOPBACK) } };
    socklen_t n = sizeof addr;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&addr, n) < 0 || listen(fd, 1) < 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &n) < 0) {
        close(fd);
        return -1;
    }
    snprintf(endpoint, size, "127.0.0.1:%u", (unsigned)ntohs(addr.sin_port));
    return fd;
}

static int run_case(char *binary, enum scenario kind, char *tmp)
{
    char code[EXTDISPLAY_BROKER_CODE_TEXT], address[32], log[4096];
    struct server s = { .scenario = kind };
    if (!OPENSSL_hexstr2buf_ex(s.key.key, sizeof s.key.key, NULL, key_hex, '\0')) return -1;
    if (kind == PEER) {
        s.key.peer_count = 1;
        strcpy(s.key.peers[0].identity, identity);
        memcpy(s.key.peers[0].key, s.key.key, sizeof s.key.key);
    } else {
        s.key.set = 1;
        unsigned char offer[EXTDISPLAY_BROKER_KEY_BYTES];
        memcpy(offer, s.key.key, sizeof offer);
        if (kind == WRONG) offer[0] ^= 1;
        if (extdisplay_broker_code_encode(offer, code, sizeof code) < 0) return -1;
        /* Exercise both separators without introducing a noncanonical final symbol. */
        code[4] = ' ';
    }
    s.listener = listen_loopback(address, sizeof address);
    if (s.listener < 0) { perror("listen on loopback"); return -1; }
    s.deadline = (struct base_deadline){ CLOCK_MONOTONIC, base_monotonic_ms() + 12000 };
    pthread_t thread;
    int e = pthread_create(&thread, NULL, serve, &s);
    if (e) { close(s.listener); fprintf(stderr, "pthread_create: %s\n", strerror(e)); return -1; }
    char *argv[] = { binary, address, "--sw", "--synthetic-frames", kind == CODE ? "6" : "2",
                     kind == PEER ? "--peer" : "--code", kind == PEER ? (char *)peer_id : code,
                     kind == PEER ? "--peers-dir" : NULL, tmp, NULL };
    int status = base_run_capture(argv, NULL, 0, log, sizeof log, 13000);
    pthread_join(thread, NULL);
    close(s.listener);
    if (!s.failure && (kind == WRONG ? (status < 1 || status >= 126 || !strstr(log, "TLS handshake")) : status != 0))
        s.failure = "unexpected sender exit status";
    if (!s.failure && kind == CODE && !strstr(log, "synthetic input: pointer=1 button=0 scroll=0 touch=1 key=1 cancel=1\n"))
        s.failure = "sender did not accept the expected input events";
    if (s.failure) {
        fprintf(stderr, "FAIL %s: %s (sender exit %d)\n%s", scenarios[kind], s.failure, status, log);
        return -1;
    }
    printf("PASS %s\n", scenarios[kind]);
    return 0;
}

static int peer_case(char *binary)
{
    char *tmpdir = getenv("TMPDIR");
    char tmp[PATH_MAX], dir[PATH_MAX], path[PATH_MAX], json[512];
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    if ((size_t)snprintf(tmp, sizeof tmp, "%s/extdisplay-sender.XXXXXX", tmpdir) >= sizeof tmp || !mkdtemp(tmp))
        return -1;
    char file[sizeof peer_id + sizeof ".json"];
    snprintf(file, sizeof file, "%s.json", peer_id);
    int rc = -1;
    if (base_path_join(dir, sizeof dir, tmp, "peers") == 0 && mkdir(dir, 0700) == 0 &&
        base_path_join(path, sizeof path, dir, file) == 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0) {
            int n = snprintf(json, sizeof json, "{\"extdisplay_identity\":\"%s\",\"extdisplay_psk_hex\":\"%s\","
                             "\"scopes\":[\"extdisplay\"]}\n", identity, key_hex);
            int wrote = base_write_all(fd, json, (size_t)n, 0);
            if (close(fd) == 0 && wrote == 0) rc = run_case(binary, PEER, tmp);
            unlink(path);
        }
        rmdir(dir);
    }
    rmdir(tmp);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "Usage: %s PATH-TO-LOCACHY-EXTDISPLAY-SEND\n", argv[0]); return 2; }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || extdisplay_broker_tls_init() < 0) {
        fputs("FAIL cannot initialize test TLS server\n", stderr);
        return 1;
    }
    int r = run_case(argv[1], CODE, NULL);
    if (peer_case(argv[1]) < 0) { fputs("FAIL persistent peer scenario\n", stderr); r = -1; }
    if (run_case(argv[1], WRONG, NULL) < 0) r = -1;
    return r < 0;
}
