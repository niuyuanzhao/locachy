/* Rootless Linux integration test: real TLS 1.3 between two daemon processes,
 * with Unix packet sockets in place of the evdev and uinput kernel endpoints. */
#include "base.h"
#include "../progs/periph-internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/if_tun.h>
#include <linux/uinput.h>
#include <net/if.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define LIMIT_MS 7000
#define PATH_CAP 96
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

struct host {
    char root[PATH_CAP], sock[PATH_CAP], state[PATH_CAP], pidfile[PATH_CAP], port[PATH_CAP], rc[PATH_CAP];
    char peers[PATH_CAP], fingerprint[65];
    pid_t pid;
};

static struct host a, b;
static char root[] = "/tmp/periphd-test.XXXXXX";
static int working_dir;
static const char *program;
static char pad_path[PATH_CAP], motion_path[PATH_CAP], uinput_path[PATH_CAP], hid_fixture[PATH_CAP], dev_path[PATH_CAP];
static const char a_id[] = "a000000000000001", b_id[] = "b000000000000001";
/* A pad with four buttons, a stick axis, a hat and four rumble effects, and
 * its motion sensors, as evdev reports them. */
static const char pad_keys[] = "304,305,307,308,316";
static const char pad_axes[] =
    "{\"code\":0,\"value\":0,\"min\":-32768,\"max\":32767,\"fuzz\":16,\"flat\":128,\"res\":0},"
    "{\"code\":16,\"value\":0,\"min\":-1,\"max\":1,\"fuzz\":0,\"flat\":0,\"res\":0}";
static const char motion_axes[] =
    "{\"code\":0,\"value\":0,\"min\":-32768,\"max\":32767,\"fuzz\":0,\"flat\":0,\"res\":8192},"
    "{\"code\":3,\"value\":0,\"min\":-2097152,\"max\":2097152,\"fuzz\":0,\"flat\":0,\"res\":1024}";

/* The test fixture: the pad's keys, axes, accel flag and rumble count, and
 * the motion part's keys and flag, so each refusal case changes one field. */
static void controller(char *out, size_t cap, const char *keys, const char *axes, const char *accel,
                       int rumble, const char *motion_keys, const char *motion_accel)
{
    snprintf(out, cap, "{\"id\":\"hid-test\",\"bustype\":3,\"vid\":4660,\"pid\":43981,\"version\":258,\"parts\":["
             "{\"name\":\"Test Controller\",\"path\":\"%s\",\"keys\":[%s],\"axes\":[%s],\"accel\":%s,"
             "\"timestamp\":false,\"rumble\":%d},"
             "{\"name\":\"Test Controller Motion Sensors\",\"path\":\"%s\",\"keys\":[%s],\"axes\":[%s],"
             "\"accel\":%s,\"timestamp\":true,\"rumble\":0}]}\n",
             pad_path, keys, axes, accel, rumble, motion_path, motion_keys, motion_axes, motion_accel);
}

static void terminate(pid_t *pid)
{
    if (*pid <= 0) return;
    kill(*pid, SIGKILL);
    while (waitpid(*pid, NULL, 0) < 0 && errno == EINTR) {}
    *pid = 0;
}

static void cleanup(void)
{
    terminate(&a.pid);
    terminate(&b.pid);
    if (working_dir && base_remove_tree(root) < 0) {
        fprintf(stderr, "FAIL remove fixture tree: %s\n", strerror(errno));
        _Exit(1);
    }
}

static void check(int condition, const char *reason)
{
    if (condition) return;
    fprintf(stderr, "FAIL %s\n", reason);
    exit(1);
}

static void path(char out[PATH_CAP], const char *dir, const char *file)
{
    check(base_path_join(out, PATH_CAP, dir, file) == 0, "fixture path fits");
}

static void write_text(const char *name, const char *s)
{
    char temp[PATH_CAP];
    int n = snprintf(temp, sizeof temp, "%s.tmp", name);
    check(n > 0 && (size_t)n < sizeof temp, "temporary fixture path fits");
    int fd = open(temp, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
    check(fd >= 0 && !base_write_all(fd, s, strlen(s), 0) && !close(fd) && !rename(temp, name), "publish fixture atomically");
}

static void hex(char *out, const uint8_t *in, size_t n)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[in[i] >> 4];
        out[2 * i + 1] = digits[in[i] & 15];
    }
    out[2 * n] = '\0';
}

static void write_identity(struct host *h, const char *name)
{
    EVP_PKEY *key = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "prime256v1");
    X509 *cert = X509_new();
    check(key && cert && X509_set_version(cert, 2) && ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) &&
          X509_gmtime_adj(X509_getm_notBefore(cert), -60) && X509_gmtime_adj(X509_getm_notAfter(cert), 3600) &&
          X509_set_pubkey(cert, key), "create P-256 identity");
    X509_NAME *subject = X509_NAME_new();
    check(subject && X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, (const unsigned char *)name,
          -1, -1, 0) && X509_set_subject_name(cert, subject) && X509_set_issuer_name(cert, subject) &&
          X509_sign(cert, key, EVP_sha256()) > 0, "self-sign identity");
    X509_NAME_free(subject);
    uint8_t digest[32];
    unsigned int len;
    check(X509_digest(cert, EVP_sha256(), digest, &len) && len == sizeof digest, "fingerprint certificate DER");
    hex(h->fingerprint, digest, len);
    char p[PATH_CAP];
    path(p, h->root, "host-cert.pem");
    FILE *f = fopen(p, "wx");
    check(f && PEM_write_X509(f, cert) && !fclose(f), "write cert fixture");
    path(p, h->root, "host-key.pem");
    f = fopen(p, "wx");
    check(f && PEM_write_PrivateKey(f, key, NULL, NULL, 0, NULL, NULL) && !fclose(f), "write key fixture");
    X509_free(cert);
    EVP_PKEY_free(key);
}

static void policy(const struct host *h, int hid, int cam)
{
    char text[96];
    snprintf(text, sizeof text, "periph_share_hid=\"%s\"\nperiph_share_camera=\"%d\"\n", hid ? "controllers" : "off", cam);
    write_text(h->rc, text);
}

static void fixture(struct host *h, const char *name)
{
    path(h->root, root, name);
    check(mkdir(h->root, 0700) == 0, "create private host store");
    path(h->peers, h->root, "peers");
    check(mkdir(h->peers, 0700) == 0, "create private peer records directory");
    path(h->sock, h->root, "periph.sock");
    path(h->state, h->root, "periph-state");
    path(h->pidfile, h->root, "periphd.pid");
    path(h->port, h->root, "periphd.port");
    path(h->rc, h->root, "rc.conf");
    write_identity(h, name);
    policy(h, h == &a, h == &a);
}

static void record(const struct host *h, const char *id, const char *fingerprint, const char *scopes, int client)
{
    char p[PATH_CAP], name[32], json[384];
    snprintf(name, sizeof name, "%s.json", id);
    path(p, h->peers, name);
    snprintf(json, sizeof json, "{\"version\":1,\"peer_id\":\"%s\",\"name\":\"Host %c\",\"%s_cert_sha256\":\"%s\",\"scopes\":[%s]}\n",
             id, h == &a ? 'B' : 'A', client ? "host" : "client", fingerprint, scopes);
    write_text(p, json);
}

static void setup_process(pid_t parent)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) _exit(126);
}

/* On loopback, or with its real choice of interfaces (on_loopback 0). */
static void start(struct host *h, int on_loopback)
{
    pid_t parent = getpid();
    h->pid = fork();
    check(h->pid >= 0, "fork periphd");
    if (h->pid) return;
    setup_process(parent);
    if (setenv("LOCACHY_PERIPH_PEERS_DIR", h->root, 1) || setenv("LOCACHY_PERIPH_SOCK_PATH", h->sock, 1) ||
        setenv("LOCACHY_PERIPH_STATE_PATH", h->state, 1) || setenv("LOCACHY_PERIPH_PID_PATH", h->pidfile, 1) ||
        setenv("LOCACHY_PERIPH_META_DIR", h->root, 1) || setenv("LOCACHY_PERIPH_RC_PATH", h->rc, 1) ||
        setenv("LOCACHY_PERIPH_DEV_ROOT", dev_path, 1) || setenv("LOCACHY_PERIPH_SYSFS_INPUT", dev_path, 1) ||
        (on_loopback ? setenv("LOCACHY_PERIPH_TEST_LISTEN", "127.0.0.1:0", 1) : unsetenv("LOCACHY_PERIPH_TEST_LISTEN")) ||
        setenv("LOCACHY_PERIPH_TEST_MOCK_HID", h == &a ? hid_fixture : "", 1) ||
        setenv("LOCACHY_PERIPH_TEST_MOCK_CAM", h == &a ? "1" : "0", 1) ||
        setenv("LOCACHY_PERIPH_TEST_PING_MS", "1000", 1) ||
        setenv("LOCACHY_PERIPH_UINPUT_PATH", uinput_path, 1)) _exit(126);
    execl(program, "periphd", (char *)NULL);
    _exit(127);
}

static int wait_event(int fd, int64_t end)
{
    struct pollfd p = { fd, POLLIN, 0 };
    int rc;
    do {
        int64_t ms = end - base_monotonic_ms();
        if (ms <= 0) return 0;
        rc = poll(&p, 1, (int)ms);
    } while (rc < 0 && errno == EINTR);
    return rc > 0;
}

static int wait_child(pid_t *pid, int64_t end)
{
    int status;
    for (;;) {
        pid_t result = waitpid(*pid, &status, WNOHANG);
        if (result == *pid) {
            *pid = 0;
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (result < 0 && errno != EINTR) break;
        if (base_monotonic_ms() >= end) break;
        poll(NULL, 0, 10);
    }
    terminate(pid);
    return -1;
}

/* Capture both streams so refusal assertions check the actual CLI's reason.
 * An exec with the alias as argv[0] exercises the installed symlink entry. */
static int cli(const struct host *h, const char *const words[], char *out, size_t cap)
{
    int fds[2];
    check(pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0, "open CLI output pipe");
    pid_t parent = getpid(), pid = fork();
    check(pid >= 0, "fork peripheral CLI");
    if (!pid) {
        setup_process(parent);
        char *argv[12] = { h == &a ? "periphd" : "locachy-periph" };
        size_t k = 1;
        if (h == &a) argv[k++] = "--ctl";
        for (; *words && k + 1 < COUNT(argv); words++) argv[k++] = (char *)*words;
        if (*words || dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0 ||
            setenv("LOCACHY_PERIPH_SOCK_PATH", h->sock, 1)) _exit(126);
        execv(program, argv);
        _exit(127);
    }
    close(fds[1]);
    int64_t end = base_monotonic_ms() + LIMIT_MS;
    size_t used = 0;
    ssize_t n = -1;
    while (used + 1 < cap && wait_event(fds[0], end)) {
        n = read(fds[0], out + used, cap - used - 1);
        if (n == 0) break;
        if (n > 0) used += (size_t)n;
        else if (errno != EAGAIN && errno != EINTR) break;
    }
    close(fds[0]);
    out[used] = '\0';
    int status = wait_child(&pid, end);
    if (n != 0 || status < 0) fprintf(stderr, "CLI output before failure: %s\n", out);
    return n == 0 ? status : -1;
}

static void expect_cli(const struct host *h, const char *const words[], char *out, size_t cap,
                       int expected, const char *reason)
{
    int status = cli(h, words, out, cap);
    if (status != expected) fprintf(stderr, "CLI %s exited %d: %s\n", words[0], status, out);
    check(status == expected, reason);
}

static int await_text(const char *file, const char *line)
{
    int64_t end = base_monotonic_ms() + LIMIT_MS;
    do {
        char text[1024];
        if (base_read_text(file, text, sizeof text) >= 0 && strstr(text, line)) return 1;
        poll(NULL, 0, 10);
    } while (base_monotonic_ms() < end);
    return 0;
}

static int await_port(const struct host *h)
{
    int64_t end = base_monotonic_ms() + LIMIT_MS;
    do {
        long long n;
        if (!base_read_ll(h->port, &n) && n > 0 && n <= UINT16_MAX) return (int)n;
        poll(NULL, 0, 10);
    } while (base_monotonic_ms() < end);
    return -1;
}

static int accept_device(int listener)
{
    check(wait_event(listener, base_monotonic_ms() + LIMIT_MS), "adapter connects to test socket");
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    check(fd >= 0, "accept adapter connection");
    return fd;
}

static void recv_packet(int fd, void *buf, size_t size, const char *reason)
{
    check(wait_event(fd, base_monotonic_ms() + LIMIT_MS) &&
          base_packet_recv(fd, buf, size, NULL, 0, NULL, MSG_DONTWAIT) == (ssize_t)size, reason);
}

static void send_packet(int fd, const void *buf, size_t size, const char *reason)
{
    check(!base_packet_send(fd, buf, size, NULL, 0, MSG_DONTWAIT), reason);
}

static void expect_eof(int fd, const char *reason)
{
    uint8_t byte;
    check(wait_event(fd, base_monotonic_ms() + LIMIT_MS) && recv(fd, &byte, 1, MSG_DONTWAIT) == 0, reason);
    close(fd);
}

static int bit_set(const unsigned long *bits, unsigned n)
{
    return (bits[n / PERIPH_LONG_BITS] >> (n % PERIPH_LONG_BITS)) & 1;
}

static void send_events(int fd, const struct input_event *evs, size_t n, const char *reason)
{
    check(!base_packet_send(fd, evs, n * sizeof *evs, NULL, 0, MSG_DONTWAIT), reason);
}

/* The uinput endpoint receives each frame as events ending in SYN_REPORT. */
static void expect_events(int fd, const struct input_event *want, size_t n, const char *reason)
{
    struct input_event got[8];
    check(n < COUNT(got), reason);
    check(wait_event(fd, base_monotonic_ms() + LIMIT_MS) &&
          base_packet_recv(fd, got, sizeof got, NULL, 0, NULL, MSG_DONTWAIT) == (ssize_t)((n + 1) * sizeof *got), reason);
    for (size_t i = 0; i < n; i++)
        check(got[i].type == want[i].type && got[i].code == want[i].code && got[i].value == want[i].value, reason);
    check(got[n].type == EV_SYN && got[n].code == SYN_REPORT, reason);
}

/* The rumble request the exporter's test endpoint receives: 0xfe, then the message. */
static void expect_rumble(int fd, unsigned part, unsigned effect, unsigned op, unsigned strong, unsigned length,
                          int32_t count, const char *reason)
{
    uint8_t msg[1 + PERIPH_PAD_RUMBLE_LEN];
    recv_packet(fd, msg, sizeof msg, reason);
    check(msg[0] == 0xfe && msg[3] == part && msg[4] == effect && msg[5] == op &&
          periph_get_be(msg + 6, 2) == strong && periph_get_be(msg + 10, 2) == length &&
          (int32_t)periph_get_be(msg + 14, 4) == count, reason);
}

struct controller_links { int pad, motion, upad, umotion; };

/* Accept the exporter's two parts and the importer's two uinput devices,
 * checking what the importer would create. */
static struct controller_links attach_links(int pad_listener, int motion_listener, int uinput_listener)
{
    struct controller_links l = {
        accept_device(pad_listener), accept_device(motion_listener), accept_device(uinput_listener), -1,
    };
    struct periph_pad_part part;
    recv_packet(l.upad, &part, sizeof part, "receive the pad's uinput description");
    check(!strcmp(part.name, "Test Controller") && bit_set(part.keys, BTN_SOUTH) && bit_set(part.keys, BTN_MODE) &&
          !bit_set(part.keys, KEY_A) && bit_set(part.abs, ABS_X) && bit_set(part.abs, ABS_HAT0X) &&
          part.absinfo[ABS_X].minimum == -32768 && part.absinfo[ABS_X].flat == 128 && part.effects == 4 && !part.accel,
          "the pad's uinput device carries exactly its buttons, axes and rumble effects");
    l.umotion = accept_device(uinput_listener);
    recv_packet(l.umotion, &part, sizeof part, "receive the motion sensors' uinput description");
    check(!strcmp(part.name, "Test Controller Motion Sensors") && part.accel && part.timestamp && !part.effects &&
          bit_set(part.abs, ABS_RX) && part.absinfo[ABS_RX].resolution == 1024,
          "the motion sensors' uinput device is an accelerometer with sample times");
    return l;
}

static void expect_detached(struct controller_links *l, const char *why)
{
    expect_eof(l->upad, why);
    expect_eof(l->umotion, why);
    expect_eof(l->pad, why);
    expect_eof(l->motion, why);
}

static int number(const char *s, uint64_t *out)
{
    if (!*s || s[strspn(s, "0123456789")]) return 0;
    errno = 0;
    *out = strtoull(s, NULL, 10);
    return !errno;
}

static void await_camera(const char *file)
{
    int64_t end = base_monotonic_ms() + LIMIT_MS;
    uint64_t first_seq = 0, first_stamp = 0;
    do {
        char seq[24] = "", stamp[24] = "", unc[24] = "", w[8] = "", h[8] = "", fmt[12] = "", device[64] = "";
        struct conf_field fields[] = {
            { "seq", seq, sizeof seq, 0 }, { "capture_ns_utc", stamp, sizeof stamp, 0 },
            { "clock_unc_us", unc, sizeof unc, 0 }, { "width", w, sizeof w, 0 }, { "height", h, sizeof h, 0 },
            { "fmt", fmt, sizeof fmt, 0 }, { "camera_id", device, sizeof device, 0 },
        };
        if (!access(file, F_OK)) {
            uint64_t serial = 0, capture = 0, accuracy = 0;
            struct timespec now = {0};
            check(!clock_gettime(CLOCK_REALTIME, &now) && conf_read_fields(file, fields, COUNT(fields)) >= 0 &&
                  number(seq, &serial) && serial > 0 && number(stamp, &capture) &&
                  number(unc, &accuracy) && accuracy <= UINT32_MAX && !strcmp(w, "64") && !strcmp(h, "48") &&
                  !strcmp(fmt, "yuyv") && !strcmp(device, "cam-test"), "complete camera timestamp sidecar");
            uint64_t utc_ns = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
            check(capture + UINT64_C(10000000000) > utc_ns && capture < utc_ns + UINT64_C(1000000000),
                  "capture timestamp matches current UTC");
            if (!first_seq) { first_seq = serial; first_stamp = capture; }
            else if (serial > first_seq && capture > first_stamp && accuracy != UINT32_MAX) return;
        }
        poll(NULL, 0, 15);
    } while (base_monotonic_ms() < end);
    check(0, "camera stream successive frame timestamps and a measured clock uncertainty");
}

static void absent(const char *name, const char *reason)
{
    struct stat st;
    check(lstat(name, &st) < 0 && errno == ENOENT, reason);
}

/* User plus system CPU time of a process, in clock ticks (proc(5) fields 14, 15). */
static unsigned long long cpu_ticks(pid_t pid)
{
    char file[64], text[1024];
    unsigned long long user = 0, sys = 0;
    snprintf(file, sizeof file, "/proc/%ld/stat", (long)pid);
    const char *end = base_read_text(file, text, sizeof text) >= 0 ? strrchr(text, ')') : NULL;
    check(end && sscanf(end + 1, "%*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu", &user, &sys) == 2,
          "read daemon CPU time");
    return user + sys;
}

/* Idle local connections in all 16 request slots (periphd CTL_MAX) must
 * neither make the daemon spin on its listening socket nor lose a request
 * queued behind them. */
static void control_slots(const struct host *h)
{
    int idle[16], fd = -1;
    for (size_t i = 0; i < COUNT(idle); i++)
        check((idle[i] = base_unix_connect(h->sock, SOCK_SEQPACKET, NULL)) >= 0, "open idle control connection");
    poll(NULL, 0, 200);
    char req[64], reply[256];
    ssize_t len = base_packet_pack(req, sizeof req, (const char *const[]){ "status", NULL });
    check(len > 0 && (fd = base_unix_connect(h->sock, SOCK_SEQPACKET, NULL)) >= 0 &&
          !base_packet_send(fd, req, (size_t)len, NULL, 0, 0), "queue a request behind the full slots");
    unsigned long long before = cpu_ticks(h->pid);
    poll(NULL, 0, 1000);
    check((cpu_ticks(h->pid) - before) * 4 < (unsigned long long)sysconf(_SC_CLK_TCK),
          "daemon sleeps while every control slot is held");
    for (size_t i = 0; i < COUNT(idle); i++) close(idle[i]);
    check(wait_event(fd, base_monotonic_ms() + LIMIT_MS) &&
          base_packet_recv(fd, reply, sizeof reply, NULL, 0, NULL, MSG_DONTWAIT) > 3 && !memcmp(reply, "ok\n", 3),
          "queued request is served once a slot frees");
    close(fd);
}

/* A TCP connection to the TLS port from 127.0.0.2 that never starts TLS. */
static int silent_tcp(int port)
{
    const struct sockaddr_in from = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000002) };
    const struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                                    .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(fd >= 0 && !bind(fd, (const struct sockaddr *)&from, sizeof from) &&
          !connect(fd, (const struct sockaddr *)&to, sizeof to), "connect from 127.0.0.2 without TLS");
    return fd;
}

static void expect_wrong_alpn(int port)
{
    static const unsigned char protocols[] = { 5, 'o', 't', 'h', 'e', 'r' };
    int fd = silent_tcp(port);
    struct timeval timeout = { .tv_sec = LIMIT_MS / 1000 };
    check(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) &&
          !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout), "bound the ALPN test handshake");
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    check(ctx && SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) &&
          SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) && !SSL_CTX_set_alpn_protos(ctx, protocols, sizeof protocols),
          "offer an unrelated ALPN in TLS 1.3");
    char identity[PATH_CAP];
    path(identity, b.root, "host-cert.pem");
    check(SSL_CTX_use_certificate_file(ctx, identity, SSL_FILETYPE_PEM) == 1, "load the already paired certificate");
    path(identity, b.root, "host-key.pem");
    check(SSL_CTX_use_PrivateKey_file(ctx, identity, SSL_FILETYPE_PEM) == 1, "load the paired fixture key");
    SSL *ssl = SSL_new(ctx);
    check(ssl && SSL_set_fd(ssl, fd), "bind the ALPN test socket to TLS");
    ERR_clear_error();
    int rc = SSL_connect(ssl);
    unsigned long error = ERR_peek_last_error();
    check(rc != 1 && ERR_GET_LIB(error) == ERR_LIB_SSL && ERR_GET_REASON(error) == SSL_R_TLSV1_ALERT_NO_APPLICATION_PROTOCOL,
          "a paired client offering no matching ALPN gets a fatal no-application-protocol alert");
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(fd);
    puts("PASS TLS rejects an unrelated ALPN even with a paired identity");
}

enum { NO_NAMESPACE = 77, TAILNET = 0x64401101 /* 100.64.17.1 */, OTHER_TUNNEL = 0x64401201 /* 100.64.18.1 */ };

/* Bring interface NAME up, with ADDRESS unless it is 0. */
static void interface_up(const char *name, uint32_t address)
{
    const struct sockaddr_in in = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(address) };
    struct ifreq r = {0};
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    base_copy_z(r.ifr_name, sizeof r.ifr_name, name);
    memcpy(&r.ifr_addr, &in, sizeof in);
    check(fd >= 0 && (!address || !ioctl(fd, SIOCSIFADDR, &r)), "give the test interface its address");
    r.ifr_flags = IFF_UP;
    check(!ioctl(fd, SIOCSIFFLAGS, &r), "bring the test interface up");
    close(fd);
}

/* A TUN or TAP interface; it exists until the returned descriptor is closed. */
static int tunnel(const char *name, short kind, uint32_t address)
{
    struct ifreq r = { .ifr_flags = (short)(kind | IFF_NO_PI) };
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    base_copy_z(r.ifr_name, sizeof r.ifr_name, name);
    check(fd >= 0 && !ioctl(fd, TUNSETIFF, &r), "create the test interface");
    interface_up(name, address);
    return fd;
}

static int refused(uint32_t address)
{
    const struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(LOCACHY_PERIPH_DEFAULT_PORT),
                                    .sin_addr.s_addr = htonl(address) };
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(fd >= 0, "open a TCP socket");
    int no = connect(fd, (const struct sockaddr *)&to, sizeof to) < 0 && errno == ECONNREFUSED;
    close(fd);
    return no;
}

/* In a network namespace of its own, on kernel TUN and TAP interfaces and their
 * sysfs attributes: periphd serves and dials through a TUN named tailscale0,
 * and neither through a TAP of that name nor through a TUN of another. */
static void tailscale_case(void)
{
    char map[2][32], text[4096];
    snprintf(map[0], sizeof map[0], "0 %u 1", (unsigned)geteuid());
    snprintf(map[1], sizeof map[1], "0 %u 1", (unsigned)getegid());
    int user = geteuid() != 0;
    if (unshare(CLONE_NEWNET | CLONE_NEWNS | (user ? CLONE_NEWUSER : 0)) < 0 ||
        (user && (base_write_file(AT_FDCWD, "/proc/self/setgroups", "deny") < 0 ||
                  base_write_file(AT_FDCWD, "/proc/self/uid_map", map[0]) < 0 ||
                  base_write_file(AT_FDCWD, "/proc/self/gid_map", map[1]) < 0)) ||
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0 ||
        mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0 ||
        access("/dev/net/tun", R_OK | W_OK) < 0) {
        printf("SKIP peripheral sharing over tailscale0: no network namespace with its own sysfs and /dev/net/tun here (%s)\n",
               strerror(errno));
        exit(NO_NAMESPACE);
    }
    fixture(&a, "tail-a");
    fixture(&b, "tail-b");
    record(&a, b_id, b.fingerprint, "\"hid\"", 0);
    record(&b, a_id, a.fingerprint, "\"hid\"", 1);
    /* B only uses devices: what export-client saves, and no host certificate, so it does not listen. */
    char client[PATH_CAP], bundle[PATH_CAP], peer[PATH_CAP], from[PATH_CAP], to[PATH_CAP];
    path(client, b.root, "client");
    path(bundle, client, a_id);
    snprintf(peer, sizeof peer, "peers/%s.json", a_id);
    check(!mkdir(client, 0700) && !mkdir(bundle, 0700), "create the client credential store");
    const char *const moved[][2] = { { "host-cert.pem", "client-cert.pem" }, { "host-key.pem", "client-key.pem" }, { peer, "peer.json" } };
    for (size_t i = 0; i < COUNT(moved); i++) {
        path(from, b.root, moved[i][0]);
        path(to, bundle, moved[i][1]);
        check(!rename(from, to), "store the client credentials");
    }
    /* This computer's own settings may name another port. */
    check(access(RC_CONF, F_OK) || !mount(a.rc, RC_CONF, NULL, MS_BIND, NULL), "use the fixture's settings");

    interface_up("lo", 0);
    int tap = tunnel("tailscale0", IFF_TAP, TAILNET);
    (void)tunnel("tunnel1", IFF_TUN, OTHER_TUNNEL); /* until this process ends */
    start(&a, 0);
    check(await_text(a.state, "state=\"idle\""), "the exporter has chosen its interfaces");
    check(refused(TAILNET), "a TAP named tailscale0 gets no listener");
    check(refused(OTHER_TUNNEL) && refused(INADDR_LOOPBACK), "a TUN of another name and loopback get no listener");

    close(tap);
    (void)tunnel("tailscale0", IFF_TUN, TAILNET);
    start(&b, 0);
    check(await_text(b.state, "state=\"idle\""), "the importer runs without a listener");
    char endpoint[32];
    snprintf(endpoint, sizeof endpoint, "100.64.17.1:%d", LOCACHY_PERIPH_DEFAULT_PORT);
    const char *const list[] = { "remote-list", a_id, endpoint, NULL };
    /* The exporter listens there from the link event on; each later one opens its listeners anew. */
    int64_t end = base_monotonic_ms() + LIMIT_MS;
    int status;
    while ((status = cli(&b, list, text, sizeof text)) > 0 && base_monotonic_ms() < end) poll(NULL, 0, 100);
    if (status) fprintf(stderr, "CLI remote-list exited %d: %s\n", status, text);
    check(!status, "a paired peer reaches the exporter through the TUN tailscale0");
    check(refused(OTHER_TUNNEL) && refused(INADDR_LOOPBACK), "the port stays closed outside tailscale0");
    puts("PASS a TUN named tailscale0 carries paired sharing; a TAP of that name, another TUN and loopback are refused");
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "Usage: %s PATH-TO-PERIPHD\n", argv[0]); return 2; }
    program = argv[1];
    umask(077);
    check(atexit(cleanup) == 0 && mkdtemp(root) != NULL, "create temporary fixture root");
    working_dir = 1;
    fixture(&a, "a");
    fixture(&b, "b");
    path(pad_path, root, "pad.sock");
    path(motion_path, root, "motion.sock");
    path(uinput_path, root, "uinput.sock");
    path(hid_fixture, root, "hid.json");
    path(dev_path, root, "empty");
    check(mkdir(dev_path, 0700) == 0, "isolate device scans from hardware");
    fflush(stdout);
    pid_t tailscale = fork();
    check(tailscale >= 0, "fork the tailscale0 case");
    if (!tailscale) {
        working_dir = 0; /* its daemons are its own to end, the fixture tree is not */
        tailscale_case();
        exit(0);
    }
    int result = wait_child(&tailscale, base_monotonic_ms() + 3 * LIMIT_MS);
    check(result == 0 || result == NO_NAMESPACE, "peripheral sharing over tailscale0");
    char text[4096], valid_hid[sizeof text];
    controller(valid_hid, sizeof valid_hid, pad_keys, pad_axes, "false", 4, "", "true");
    write_text(hid_fixture, valid_hid);
    int pad_listener = base_unix_listen(pad_path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    int motion_listener = base_unix_listen(motion_path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    int uinput_listener = base_unix_listen(uinput_path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    check(pad_listener >= 0 && motion_listener >= 0 && uinput_listener >= 0, "listen on mock devices");

    record(&a, b_id, b.fingerprint, "\"extdisplay\"", 0);
    record(&b, a_id, a.fingerprint, "\"hid\",\"camera\"", 1);
    char saved_peers[PATH_CAP];
    path(saved_peers, b.root, "saved-peers");
    check(rename(b.peers, saved_peers) == 0, "start importer without a pairing directory");
    start(&a, 1);
    start(&b, 1);
    check(await_text(b.state, "state=\"idle\""), "local control stays up without a revocation watch");
    expect_cli(&b, (const char *const[]){ "status", NULL }, text, sizeof text, 0, "local control works without a watch");
    absent(b.port, "a daemon with valid host identity does not listen without a revocation watch");
    check(rename(saved_peers, b.peers) == 0, "restore importer pairing records without reload");
    int port = await_port(&a);
    check(port > 0 && await_port(&b) > 0, "both rootless TLS listeners publish their ephemeral ports");
    puts("PASS incoming sharing is disabled at startup without a pairing watch");
    control_slots(&b);
    puts("PASS control requests wait without spinning while every request slot is held");
    char endpoint[32];
    snprintf(endpoint, sizeof endpoint, "127.0.0.1:%d", port);
    const char *const list[] = { "remote-list", a_id, endpoint, NULL };
    const char *const hid[] = { "attach", a_id, endpoint, "hid", "hid-test", NULL };
    const char *const cam[] = { "attach", a_id, endpoint, "camera", "cam-test", "64", "48", "30", NULL };
    const char *const stop[] = { "stop-all", NULL };
    expect_cli(&a, (const char *const[]){ "list", NULL }, text, sizeof text, 0, "local device list");
    check(strstr(text, "hid\thid-test\tTest Controller\n") && strstr(text, "camera\tcam-test\tTest Camera\t64x48@30\n"),
          "both local device classes are present");
    /* One refused field each: a letter key, a mouse button, a touch
     * button, a multitouch axis, a pad without gamepad buttons, a pad
     * marked as a motion sensor, too many rumble effects, an inverted
     * range, buttons on the motion part, a motion part without its flag. */
    static const char mt_axis[] = "{\"code\":53,\"value\":0,\"min\":0,\"max\":100,\"fuzz\":0,\"flat\":0,\"res\":0}";
    static const char inverted[] = "{\"code\":0,\"value\":0,\"min\":5,\"max\":1,\"fuzz\":0,\"flat\":0,\"res\":0}";
    const struct { const char *keys, *axes, *accel; int rumble; const char *motion_keys, *motion_accel; } bad[] = {
        { "304,30", pad_axes, "false", 4, "", "true" },
        { "304,272", pad_axes, "false", 4, "", "true" },
        { "304,330", pad_axes, "false", 4, "", "true" },
        { pad_keys, mt_axis, "false", 4, "", "true" },
        { "544,545", pad_axes, "false", 4, "", "true" },
        { pad_keys, pad_axes, "true", 4, "", "true" },
        { pad_keys, pad_axes, "false", 17, "", "true" },
        { pad_keys, inverted, "false", 4, "", "true" },
        { pad_keys, pad_axes, "false", 4, "304", "true" },
        { pad_keys, pad_axes, "false", 4, "", "false" },
    };
    for (size_t i = 0; i < COUNT(bad); i++) {
        controller(text, sizeof text, bad[i].keys, bad[i].axes, bad[i].accel, bad[i].rumble,
                   bad[i].motion_keys, bad[i].motion_accel);
        write_text(hid_fixture, text);
        expect_cli(&a, (const char *const[]){ "list", NULL }, text, sizeof text, 0, "list with a refused controller");
        check(!strstr(text, "hid\t") && strstr(text, "camera\t"),
              "a controller with any code outside the allowlist, or misplaced motion sensors, is not offered");
    }
    write_text(hid_fixture, valid_hid);
    puts("PASS controller allowlist refuses keyboard, pointer, touch and multitouch codes");
    expect_cli(&b, list, text, sizeof text, 0, "paired peer with extdisplay scope can request list");
    check(!*text, "extdisplay scope exposes neither HID nor camera");
    expect_cli(&b, hid, text, sizeof text, 1, "extdisplay scope cannot attach HID");
    check(strstr(text, "not authorized") != NULL, "HID scope refusal is explicit");
    expect_cli(&b, cam, text, sizeof text, 1, "extdisplay scope cannot attach camera");
    check(strstr(text, "not authorized") != NULL, "camera scope refusal is explicit");
    puts("PASS TLS 1.3 mTLS and peripheral scope filtering");
    expect_wrong_alpn(port);

    /* Change only the pin, keeping the other end's bundle and scopes valid.
     * A's record still exists but B's self-signed client cert is not paired. */
    record(&a, b_id, a.fingerprint, "\"hid\"", 0);
    expect_cli(&b, list, text, sizeof text, 1, "reject unpaired client certificate");
    check(strstr(text, "disconnected") || strstr(text, "TLS"), "untrusted client never receives an application reply");
    record(&a, b_id, b.fingerprint, "\"hid\"", 0);
    record(&b, a_id, b.fingerprint, "\"hid\",\"camera\"", 1);
    expect_cli(&b, list, text, sizeof text, 1, "reject incorrectly pinned server certificate");
    check(strstr(text, "certificate") != NULL, "server pin refusal is explicit");
    char uppercase[sizeof a.fingerprint];
    memcpy(uppercase, a.fingerprint, sizeof uppercase);
    uppercase[0] = 'A';
    record(&b, a_id, uppercase, "\"hid\",\"camera\"", 1);
    expect_cli(&b, list, text, sizeof text, 1, "reject uppercase fingerprint");
    check(strstr(text, "No valid client identity") != NULL, "uppercase pin is refused before the handshake");
    record(&b, a_id, a.fingerprint, "\"hid\",\"camera\"", 1);
    expect_cli(&b, list, text, sizeof text, 0, "fresh TLS handshake sees the changed HID scope");
    check(strstr(text, "hid\thid-test\t") && !strstr(text, "camera\t"), "updated scope exposes only HID");
    puts("PASS client and server pin rejection; trust records reread without restart");

    /* Two handshakes per source address may wait; a third is closed at once,
     * long before SETUP_MS, and other addresses still connect. */
    int silent[3];
    for (size_t i = 0; i < COUNT(silent); i++) silent[i] = silent_tcp(port);
    uint8_t byte;
    check(wait_event(silent[2], base_monotonic_ms() + 2000) && recv(silent[2], &byte, 1, MSG_DONTWAIT) == 0,
          "a third unauthenticated connection from one address is refused at once");
    expect_cli(&b, list, text, sizeof text, 0, "a paired peer connects while another address holds handshakes");
    for (size_t i = 0; i < COUNT(silent); i++) close(silent[i]);
    puts("PASS unauthenticated connections are limited per source address");

    /* The pad opens before the missing motion node. Failure must close it. */
    close(motion_listener);
    check(unlink(motion_path) == 0, "remove the motion-sensor socket before attachment");
    expect_cli(&b, hid, text, sizeof text, 1, "refuse a controller with a missing second endpoint");
    check(strstr(text, "Device unavailable") != NULL, "report the failed controller attachment");
    expect_eof(accept_device(pad_listener), "a failed attachment closes the part already opened");
    motion_listener = base_unix_listen(motion_path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    check(motion_listener >= 0, "restore the motion-sensor endpoint");
    puts("PASS incomplete HID attachment releases opened endpoints");

    expect_cli(&b, hid, text, sizeof text, 0, "attach authorized controller");
    struct controller_links l = attach_links(pad_listener, motion_listener, uinput_listener);
    /* The exporter passes declared events and drops the rest (MSC_SCAN, a
     * letter key, a mouse button); each part keeps its own frames. */
    const struct input_event pad_in[] = {
        { .type = EV_KEY, .code = BTN_SOUTH, .value = 1 }, { .type = EV_MSC, .code = MSC_SCAN, .value = 9 },
        { .type = EV_KEY, .code = KEY_A, .value = 1 }, { .type = EV_KEY, .code = BTN_LEFT, .value = 1 },
        { .type = EV_ABS, .code = ABS_X, .value = -1234 }, { .type = EV_SYN, .code = SYN_REPORT },
    };
    send_events(l.pad, pad_in, COUNT(pad_in), "send pad events");
    expect_events(l.upad, (const struct input_event[]){ pad_in[0], pad_in[4] }, 2,
                  "only the pad's declared button and axis reach its uinput device, then SYN_REPORT");
    const struct input_event motion_in[] = {
        { .type = EV_ABS, .code = ABS_RX, .value = 4096 }, { .type = EV_MSC, .code = MSC_TIMESTAMP, .value = 1000 },
        { .type = EV_SYN, .code = SYN_REPORT },
    };
    send_events(l.motion, motion_in, COUNT(motion_in), "send motion sensor events");
    expect_events(l.umotion, motion_in, 2, "motion samples and their timestamps reach the motion uinput device");
    /* A program stores, plays and erases a rumble effect on the imported
     * pad; uinput asks periphd, which answers and forwards each step. */
    struct input_event req = { .type = EV_UINPUT, .code = UI_FF_UPLOAD, .value = 7 };
    struct uinput_ff_upload up = { .request_id = 7, .effect = { .type = FF_RUMBLE, .id = 0, .replay = { .length = 500 },
                                   .u.rumble = { .strong_magnitude = 0x8000, .weak_magnitude = 0x4000 } } };
    send_events(l.upad, &req, 1, "uinput asks to store a rumble effect");
    send_packet(l.upad, &up, sizeof up, "send the stored effect");
    recv_packet(l.upad, &up, sizeof up, "receive the upload answer");
    check(up.request_id == 7 && up.retval == 0, "periphd accepts a rumble effect within the declared count");
    expect_rumble(l.pad, 0, 0, PERIPH_RUMBLE_SET, 0x8000, 500, 0, "the exporter receives the stored effect");
    req = (struct input_event){ .type = EV_FF, .code = 0, .value = 1 };
    send_events(l.upad, &req, 1, "a program plays the effect");
    expect_rumble(l.pad, 0, 0, PERIPH_RUMBLE_PLAY, 0, 0, 1, "the exporter plays the effect once");
    req = (struct input_event){ .type = EV_UINPUT, .code = UI_FF_UPLOAD, .value = 8 };
    up.request_id = 8;
    up.effect.id = 4;
    send_events(l.upad, &req, 1, "uinput asks to store an effect past the declared count");
    send_packet(l.upad, &up, sizeof up, "send the out-of-range effect");
    recv_packet(l.upad, &up, sizeof up, "receive the refusal");
    check(up.request_id == 8 && up.retval == -EINVAL, "an effect past the declared count is refused locally");
    req = (struct input_event){ .type = EV_UINPUT, .code = UI_FF_ERASE, .value = 9 };
    struct uinput_ff_erase er = { .request_id = 9, .effect_id = 0 };
    send_events(l.upad, &req, 1, "uinput asks to erase the effect");
    send_packet(l.upad, &er, sizeof er, "send the erased effect");
    recv_packet(l.upad, &er, sizeof er, "receive the erase answer");
    check(er.request_id == 9 && er.retval == 0, "periphd erases the effect");
    expect_rumble(l.pad, 0, 0, PERIPH_RUMBLE_ERASE, 0, 0, 0, "the exporter erases the effect");
    check(await_text(a.state, "state=\"active\"\nexports_hid=\"1\"") &&
          await_text(b.state, "imports_hid=\"1\""), "both daemon state files record the live controller");
    expect_cli(&b, (const char *const[]){ "sessions", NULL }, text, sizeof text, 0, "enumerate the attached session");
    check(strstr(text, "\timport\thid\thid-test\tHost A\t") != NULL, "session identifies the controller direction, device and peer");
    puts("PASS controller events, motion sensors, rumble requests and live state");

    /* A stopped exporter keeps its TCP connection open but answers nothing;
     * the importer must not keep the controller with its last buttons held. */
    check(kill(a.pid, SIGSTOP) == 0, "stop the exporter without closing its connection");
    expect_eof(l.upad, "the importer removes the pad of a silent peer");
    expect_eof(l.umotion, "the importer removes the motion sensors of a silent peer");
    check(await_text(b.state, "state=\"idle\""), "importer is idle after the silent peer");
    check(kill(a.pid, SIGCONT) == 0, "resume the exporter");
    expect_eof(l.pad, "resumed exporter releases the pad the importer stopped using");
    expect_eof(l.motion, "resumed exporter releases the motion sensors");
    check(await_text(a.state, "state=\"idle\""), "exporter is idle after the importer ended the session");
    expect_cli(&b, hid, text, sizeof text, 0, "attach the controller again after keepalive loss");
    l = attach_links(pad_listener, motion_listener, uinput_listener);
    puts("PASS keepalive loss ends the session and removes the imported controller");

    record(&a, b_id, b.fingerprint, "\"hid\",\"camera\"", 0);
    expect_cli(&b, cam, text, sizeof text, 0, "attach authorized camera with selected mode");
    unsigned slot;
    char tail;
    check(sscanf(text, "%u %c", &slot, &tail) == 1 && slot > 0 && slot <= UINT16_MAX, "CLI returns local camera slot");
    char meta[PATH_CAP], filename[40];
    snprintf(filename, sizeof filename, "periph-cam-%u.meta", slot);
    path(meta, b.root, filename);
    await_camera(meta);
    check(await_text(a.state, "exports_cam=\"1\"") && await_text(b.state, "imports_cam=\"1\""), "both daemon state files record live camera");
    puts("PASS TLS camera streaming, UTC capture, clock uncertainty and atomic timestamp sidecar");

    expect_cli(&b, stop, text, sizeof text, 0, "stop all active imports in one request");
    expect_detached(&l, "emergency stop removes the controller on both computers");
    absent(meta, "emergency stop unlinks live camera sidecar");
    check(await_text(a.state, "state=\"idle\"") && await_text(b.state, "state=\"idle\""), "emergency stop leaves both peers idle");

    expect_cli(&b, hid, text, sizeof text, 0, "export may be reattached after emergency stop");
    l = attach_links(pad_listener, motion_listener, uinput_listener);
    policy(&a, 0, 1);
    check(kill(a.pid, SIGHUP) == 0, "reload exporter after disabling HID");
    expect_detached(&l, "revoking export policy removes the controller on both computers");
    expect_cli(&b, hid, text, sizeof text, 1, "local policy refuses new HID despite granted scope");
    check(strstr(text, "not authorized") != NULL, "reload refusal identifies authorization");
    expect_cli(&b, list, text, sizeof text, 0, "query allowed devices after HID policy reload");
    check(!strstr(text, "hid\t") && strstr(text, "camera\t"), "reload disables only the selected class");
    puts("PASS emergency stop and live export policy revocation");

    expect_cli(&b, cam, text, sizeof text, 0, "attach camera for individual detach");
    check(sscanf(text, "%u %c", &slot, &tail) == 1 && slot > 0 && slot <= UINT16_MAX, "read camera detach slot");
    snprintf(filename, sizeof filename, "%u", slot);
    expect_cli(&b, (const char *const[]){ "detach", filename, NULL }, text, sizeof text, 0, "detach individual camera slot");
    check(await_text(a.state, "state=\"idle\"") && await_text(b.state, "state=\"idle\""), "detach leaves both peers idle");
    puts("PASS individual session detach");

    expect_cli(&b, cam, text, sizeof text, 0, "attach camera after HID policy reload");
    check(sscanf(text, "%u %c", &slot, &tail) == 1 && slot > 0 && slot <= UINT16_MAX, "read reattached camera slot");
    snprintf(filename, sizeof filename, "periph-cam-%u.meta", slot);
    path(meta, b.root, filename);
    await_camera(meta);
    path(saved_peers, a.root, "saved-peers");
    check(rename(a.peers, saved_peers) == 0, "move the watched pairing directory");
    check(await_text(a.state, "state=\"idle\"") && await_text(b.state, "state=\"idle\""),
          "watch loss ends the live export and its import");
    absent(meta, "watch loss removes the camera sidecar");
    absent(a.port, "watch loss withdraws the listener");
    expect_cli(&b, list, text, sizeof text, 1, "incoming connections refused without a revocation watch");
    check(rename(saved_peers, a.peers) == 0, "restore pairing records without reload");
    port = await_port(&a);
    check(port > 0, "only a restored watch brings back the listener");
    snprintf(endpoint, sizeof endpoint, "127.0.0.1:%d", port);
    puts("PASS pairing watch loss closes live exports; restoring records reopens sharing without reload");

    expect_cli(&b, cam, text, sizeof text, 0, "attach camera after the revocation watch returns");
    check(sscanf(text, "%u %c", &slot, &tail) == 1 && slot > 0 && slot <= UINT16_MAX, "read restored camera slot");
    snprintf(filename, sizeof filename, "periph-cam-%u.meta", slot);
    path(meta, b.root, filename);
    await_camera(meta);
    check(!kill(a.pid, SIGTERM) && wait_child(&a.pid, base_monotonic_ms() + LIMIT_MS) == 0, "exporter terminates cleanly");
    check(await_text(b.state, "state=\"idle\"") && await_text(a.state, "state=\"idle\""), "SIGTERM releases live sessions on both peers");
    absent(meta, "remote shutdown removes the camera sidecar");
    check(!kill(b.pid, SIGTERM) && wait_child(&b.pid, base_monotonic_ms() + LIMIT_MS) == 0, "importer terminates cleanly");
    const struct host *hosts[] = { &a, &b };
    for (size_t i = 0; i < COUNT(hosts); i++) {
        absent(hosts[i]->pidfile, "shutdown removes PID file");
        absent(hosts[i]->sock, "shutdown removes control socket");
        absent(hosts[i]->port, "shutdown removes test listener port file");
        char tmp[PATH_CAP];
        path(tmp, hosts[i]->root, "periph-state.tmp");
        absent(tmp, "no unfinished state publication");
    }
    close(pad_listener);
    close(motion_listener);
    close(uinput_listener);
    check(base_remove_tree(root) == 0, "remove complete test fixture tree");
    working_dir = 0;
    puts("PASS graceful daemon shutdown, child reaping and runtime cleanup");
    return 0;
}
