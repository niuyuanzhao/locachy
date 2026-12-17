/* Rootless Linux integration test: real TLS 1.3 between two daemon processes,
 * with Unix packet sockets in place of the hidraw and UHID kernel endpoints. */
#include "base.h"
#include "periph.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/uhid.h>
#include <openssl/pem.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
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
static char raw_path[PATH_CAP], uhid_path[PATH_CAP], hid_fixture[PATH_CAP], dev_path[PATH_CAP];
static const char a_id[] = "a000000000000001", b_id[] = "b000000000000001";
static const uint8_t descriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, /* Generic Desktop gamepad */
    0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x01,
    0x09, 0x30, 0x81, 0x02, /* X input, one byte */
    0x09, 0x31, 0x91, 0x02, /* Y output, one byte */
    0x09, 0x32, 0xb1, 0x02, /* Z feature, one byte, no Report ID item */
    0xc0
};
/* Well-formed descriptors that hid-input would map to KEY_POWER, and to
 * BTN_LEFT..BTN_MIDDLE with REL_X/REL_Y. */
static const uint8_t power_key[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x01, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x09, 0x81, 0x81, 0x02, 0x75, 0x06, 0x95, 0x01,
    0x81, 0x03, 0xc0,
};
static const uint8_t pointer[] = {
    0x05, 0x01, 0x09, 0x00, 0xa1, 0x01, 0x05, 0x09, 0x19, 0x11, 0x29, 0x13, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x75, 0x05, 0x95, 0x01, 0x81, 0x03, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0,
};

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

static void start(struct host *h)
{
    pid_t parent = getpid();
    h->pid = fork();
    check(h->pid >= 0, "fork periphd");
    if (h->pid) return;
    setup_process(parent);
    if (setenv("LOCACHY_PERIPH_PEERS_DIR", h->root, 1) || setenv("LOCACHY_PERIPH_SOCK_PATH", h->sock, 1) ||
        setenv("LOCACHY_PERIPH_STATE_PATH", h->state, 1) || setenv("LOCACHY_PERIPH_PID_PATH", h->pidfile, 1) ||
        setenv("LOCACHY_PERIPH_META_DIR", h->root, 1) || setenv("LOCACHY_PERIPH_RC_PATH", h->rc, 1) ||
        setenv("LOCACHY_PERIPH_DEV_ROOT", dev_path, 1) || setenv("LOCACHY_PERIPH_SYSFS_HIDRAW", dev_path, 1) ||
        setenv("LOCACHY_PERIPH_TEST_LISTEN", "127.0.0.1:0", 1) ||
        setenv("LOCACHY_PERIPH_TEST_MOCK_HID", h == &a ? hid_fixture : "", 1) ||
        setenv("LOCACHY_PERIPH_TEST_MOCK_CAM", h == &a ? "1" : "0", 1) ||
        setenv("LOCACHY_PERIPH_TEST_PING_MS", "1000", 1) ||
        setenv("LOCACHY_PERIPH_UHID_PATH", uhid_path, 1)) _exit(126);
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

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "Usage: %s PATH-TO-PERIPHD\n", argv[0]); return 2; }
    program = argv[1];
    umask(077);
    check(atexit(cleanup) == 0 && mkdtemp(root) != NULL, "create temporary fixture root");
    working_dir = 1;
    fixture(&a, "a");
    fixture(&b, "b");
    path(raw_path, root, "hidraw.sock");
    path(uhid_path, root, "uhid.sock");
    path(hid_fixture, root, "hid.json");
    path(dev_path, root, "empty");
    check(mkdir(dev_path, 0700) == 0, "isolate device scans from hardware");
    char desc[sizeof descriptor * 2 + 1], text[4096];
    hex(desc, descriptor, sizeof descriptor);
    snprintf(text, sizeof text, "{\"id\":\"hid-test\",\"name\":\"Test Controller\",\"path\":\"%s\","
             "\"vid\":4660,\"pid\":43981,\"bustype\":3,\"version\":258,\"country\":0,"
             "\"rdesc\":\"%s\"}\n", raw_path, desc);
    char valid_hid[sizeof text];
    snprintf(valid_hid, sizeof valid_hid, "%s", text);
    write_text(hid_fixture, valid_hid);
    int raw_listener = base_unix_listen(raw_path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    int uhid_listener = base_unix_listen(uhid_path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    check(raw_listener >= 0 && uhid_listener >= 0, "listen on mock devices");

    record(&a, b_id, b.fingerprint, "\"extdisplay\"", 0);
    record(&b, a_id, a.fingerprint, "\"hid\",\"camera\"", 1);
    start(&a);
    start(&b);
    int port = await_port(&a);
    check(port > 0 && await_port(&b) > 0, "both rootless TLS listeners publish their ephemeral ports");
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
    char power_hex[sizeof power_key * 2 + 1], pointer_hex[sizeof pointer * 2 + 1];
    hex(power_hex, power_key, sizeof power_key);
    hex(pointer_hex, pointer, sizeof pointer);
    const char *const bad_descs[] = { "", "050", "05010905A101C0", power_hex, pointer_hex };
    for (size_t i = 0; i < COUNT(bad_descs); i++) {
        snprintf(text, sizeof text, "{\"id\":\"hid-test\",\"name\":\"Test Controller\",\"path\":\"%s\","
                 "\"vid\":4660,\"pid\":43981,\"bustype\":3,\"version\":258,\"country\":0,"
                 "\"rdesc\":\"%s\"}\n", raw_path, bad_descs[i]);
        write_text(hid_fixture, text);
        expect_cli(&a, (const char *const[]){ "list", NULL }, text, sizeof text, 0, "list with invalid HID metadata");
        check(!strstr(text, "hid\t") && strstr(text, "camera\t"),
              "HID requires nonempty even lowercase descriptor hex whose fields map only to controller events");
    }
    write_text(hid_fixture, valid_hid);
    expect_cli(&b, list, text, sizeof text, 0, "paired peer with extdisplay scope can request list");
    check(!*text, "extdisplay scope exposes neither HID nor camera");
    expect_cli(&b, hid, text, sizeof text, 1, "extdisplay scope cannot attach HID");
    check(strstr(text, "not authorized") != NULL, "HID scope refusal is explicit");
    expect_cli(&b, cam, text, sizeof text, 1, "extdisplay scope cannot attach camera");
    check(strstr(text, "not authorized") != NULL, "camera scope refusal is explicit");
    puts("PASS TLS 1.3 mTLS and peripheral scope filtering");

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

    expect_cli(&b, hid, text, sizeof text, 0, "attach authorized controller");
    int raw = accept_device(raw_listener), uhid = accept_device(uhid_listener);
    struct uhid_event ev;
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_CREATE2");
    check(ev.type == UHID_CREATE2 && ev.u.create2.vendor == 0 && ev.u.create2.product == 0 &&
          ev.u.create2.version == 0 && ev.u.create2.bus == BUS_VIRTUAL &&
          !strcmp((const char *)ev.u.create2.name, "LOCachy shared controller") && ev.u.create2.rd_size == sizeof descriptor &&
          !memcmp(ev.u.create2.rd_data, descriptor, sizeof descriptor),
          "UHID_CREATE2 keeps the exact descriptor under a neutral identity (no vendor driver, quirk or hwdb match)");
    ev = (struct uhid_event){ .type = UHID_START };
    send_packet(uhid, &ev, sizeof ev, "start mock UHID device");
    const uint8_t input[] = { 0x52 };
    send_packet(raw, input, sizeof input, "mock hidraw input");
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_INPUT2");
    check(ev.type == UHID_INPUT2 && ev.u.input2.size == sizeof input &&
          !memcmp(ev.u.input2.data, input, sizeof input), "input report crosses TLS unmodified");
    ev = (struct uhid_event){ .type = UHID_OUTPUT, .u.output = { .data = { 0, 0x87 }, .size = 2, .rtype = UHID_OUTPUT_REPORT } };
    send_packet(uhid, &ev, sizeof ev, "mock UHID output");
    uint8_t output[2];
    recv_packet(raw, output, sizeof output, "receive hidraw output");
    check(!memcmp(output, ev.u.output.data, sizeof output), "output report crosses TLS unmodified");
    ev = (struct uhid_event){ .type = UHID_GET_REPORT, .u.get_report = { .id = UINT32_C(0xf1234567), .rnum = 0, .rtype = UHID_FEATURE_REPORT } };
    send_packet(uhid, &ev, sizeof ev, "request HID report number zero");
    uint8_t req[3];
    recv_packet(raw, req, sizeof req, "receive hidraw GET_REPORT");
    check(req[0] == 0xfe && req[1] == PERIPH_HID_RT_FEATURE && req[2] == 0, "GET_REPORT request retains report ID zero");
    const uint8_t report[] = { 0, 0x37 };
    send_packet(raw, report, sizeof report, "reply to hidraw GET_REPORT");
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_GET_REPORT_REPLY");
    check(ev.type == UHID_GET_REPORT_REPLY && ev.u.get_report_reply.id == UINT32_C(0xf1234567) && !ev.u.get_report_reply.err &&
          ev.u.get_report_reply.size == sizeof report && !memcmp(ev.u.get_report_reply.data, report, sizeof report),
          "GET_REPORT reply preserves the leading zero byte and request ID");
    check(await_text(a.state, "state=\"active\"\nexports_hid=\"1\"") &&
          await_text(b.state, "imports_hid=\"1\""), "both daemon state files record live HID");
    expect_cli(&b, (const char *const[]){ "sessions", NULL }, text, sizeof text, 0, "enumerate the attached session");
    check(strstr(text, "\timport\thid\thid-test\tHost A\t") != NULL, "session identifies HID direction, device and peer");
    puts("PASS HID descriptor, bidirectional reports, report-ID-zero request/reply, and live state");

    /* A stopped exporter keeps its TCP connection open but answers nothing;
     * the importer must not keep the controller with its last report. */
    check(kill(a.pid, SIGSTOP) == 0, "stop the exporter without closing its connection");
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_DESTROY after missed keepalives");
    check(ev.type == UHID_DESTROY, "importer destroys the controller of a silent peer");
    expect_eof(uhid, "silent peer closes mock UHID");
    check(await_text(b.state, "state=\"idle\""), "importer is idle after the silent peer");
    check(kill(a.pid, SIGCONT) == 0, "resume the exporter");
    expect_eof(raw, "resumed exporter closes the export the importer ended");
    check(await_text(a.state, "state=\"idle\""), "exporter is idle after the importer ended the session");
    expect_cli(&b, hid, text, sizeof text, 0, "attach the controller again after keepalive loss");
    raw = accept_device(raw_listener);
    uhid = accept_device(uhid_listener);
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_CREATE2 after keepalive loss");
    check(ev.type == UHID_CREATE2, "reattach after keepalive loss creates a new virtual controller");
    puts("PASS keepalive loss ends the session and destroys the imported controller");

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
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_DESTROY on emergency stop");
    check(ev.type == UHID_DESTROY, "emergency stop destroys the virtual controller");
    expect_eof(uhid, "emergency stop closes mock UHID");
    expect_eof(raw, "emergency stop closes exported HID on the peer");
    absent(meta, "emergency stop unlinks live camera sidecar");
    check(await_text(a.state, "state=\"idle\"") && await_text(b.state, "state=\"idle\""), "emergency stop leaves both peers idle");

    expect_cli(&b, hid, text, sizeof text, 0, "export may be reattached after emergency stop");
    raw = accept_device(raw_listener);
    uhid = accept_device(uhid_listener);
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_CREATE2 after reattach");
    check(ev.type == UHID_CREATE2, "reattach creates a new virtual controller");
    policy(&a, 0, 1);
    check(kill(a.pid, SIGHUP) == 0, "reload exporter after disabling HID");
    recv_packet(uhid, &ev, sizeof ev, "receive UHID_DESTROY on policy reload");
    check(ev.type == UHID_DESTROY, "revoking export policy destroys the peer virtual controller");
    expect_eof(uhid, "policy reload closes mock UHID");
    expect_eof(raw, "policy reload closes exported HID");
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
    close(raw_listener);
    close(uhid_listener);
    check(base_remove_tree(root) == 0, "remove complete test fixture tree");
    working_dir = 0;
    puts("PASS graceful daemon shutdown, child reaping and runtime cleanup");
    return 0;
}
