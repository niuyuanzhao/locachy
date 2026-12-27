/* Seat window routing and the private bar link, without a compositor or
 * process 1: a stand-in window-control socket and socketpairs. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* The stand-in control socket functions take test_ names so the base
 * library's control-io.o linked beside them keeps its own. */
#define control_send test_control_send
#define control_send_fields test_control_send_fields
#define control_recv test_control_recv
#define control_fields test_control_fields
#define main seat_main
#include "../progs/seat.c"
#undef main
#include <assert.h>

void say(const char *fmt, ...) { (void)fmt; }
double uptime(void) { return 0; }

/* What reached the fake process 1, fields joined by '|'. Bar messages
 * travel on the real private socketpair with the control packet framing. */
static char forwarded[2048];
static const int fake_ctl = INT_MAX;
int control_send(int sock, const char *msg, size_t len, const int *fds, int nfds)
{
    (void)fds;
    assert(nfds == 0);
    return send(sock, msg, len, MSG_NOSIGNAL) < 0 ? -1 : 0;
}
int control_send_fields(int sock, const char *const *fields)
{
    if (sock == bar_keys) {
        char msg[64];
        size_t len = 0;
        for (; *fields; fields++) {
            size_t n = strlen(*fields) + 1;
            assert(len + n <= sizeof msg);
            memcpy(msg + len, *fields, n);
            len += n;
        }
        return control_send(sock, msg, len - 1, NULL, 0);
    }
    assert(sock == fake_ctl);
    forwarded[0] = '\0';
    for (int i = 0; fields[i]; i++) {
        size_t n = strlen(forwarded);
        snprintf(forwarded + n, sizeof forwarded - n, "%s%s", i ? "|" : "", fields[i]);
    }
    return 0;
}

/* The bar's link, as base/control.c reads it (no descriptors here). */
int control_recv(int sock, char *msg, size_t size, int *fds, int *nfds)
{
    (void)fds;
    *nfds = 0;
    ssize_t n = recv(sock, msg, size - 1, MSG_DONTWAIT);
    if (n >= 0) msg[n] = '\0';
    return (int)n;
}
int control_fields(char *msg, int len, char **fields, int max)
{
    int n = 0;
    for (int i = 0; i < len && n < max; i += (int)strlen(msg + i) + 1) fields[n++] = msg + i;
    return n;
}

static void forward(int pair[2], const char *msg, size_t len, const char *expect)
{
    forwarded[0] = '\0';
    assert(send(pair[1], msg, len, 0) == (ssize_t)len);
    window_forward(pair[0], fake_ctl);
    assert(strcmp(forwarded, expect) == 0);
}

/* The client against a stand-in labwc-control socket: what it sent, and its
 * status for the answer given. */
static int run_client(const char *dir, int (*fn)(int, char **), int argc, char **argv,
                      const char *answer, char *got, size_t size)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    assert(snprintf(address.sun_path, sizeof address.sun_path, "%s/locachy-control.sock", dir) <
           (int)sizeof address.sun_path);
    unlink(address.sun_path);
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof address) == 0 &&
           listen(listener, 1) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(listener);
        _exit(fn(argc, argv));
    }
    got[0] = '\0';
    struct pollfd p = { .fd = listener, .events = POLLIN };
    if (poll(&p, 1, 2000) > 0) {
        int c = accept(listener, NULL, NULL);
        ssize_t n = recv(c, got, size - 1, 0);
        got[n > 0 ? n : 0] = '\0';
        assert(send(c, answer, strlen(answer), 0) == (ssize_t)strlen(answer));
        close(c);
    }
    close(listener);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    return WEXITSTATUS(status);
}

static int window_client_wrap(int argc, char **argv) { return seat_client(SEAT_CLIENT_WINDOW, argc, argv); }

static int client(const char *dir, int argc, char **argv, const char *answer, char *got, size_t size)
{
    return run_client(dir, window_client_wrap, argc, argv, answer, got, size);
}

static int open_client_wrap(int argc, char **argv) { return seat_client(SEAT_CLIENT_OPEN, argc, argv); }
static int stop_client_wrap(int argc, char **argv) { return seat_client(SEAT_CLIENT_STOP, argc, argv); }

static void wait_command(const char *packet, size_t len)
{
    char msg[64];
    assert(len < sizeof msg);
    memcpy(msg, packet, len);
    msg[len] = '\0';
    forwarded[0] = '\0';
    seat_control_message(fake_ctl, msg, (int)len, NULL, 0);
}

static void expect_packet(int fd, const char *packet, size_t len)
{
    char msg[64];
    ssize_t got = recv(fd, msg, sizeof msg, MSG_DONTWAIT);
    if (!len) assert(got < 0 && errno == EAGAIN);
    else assert(got == (ssize_t)len && memcmp(msg, packet, len) == 0);
}

static void desktop_report(int fd, const char *packet, size_t len, const char *expect)
{
    assert(send(fd, packet, len, 0) == (ssize_t)len);
    forwarded[0] = '\0';
    bar_reports(fake_ctl);
    assert(strcmp(forwarded, expect) == 0);
}

static void desktop_bridge(void)
{
    static const char visible[] = "desktop-wait\0" "18446744073709551615", hide[] = "desktop-wait\0" "0";
    static const char overflow[] = "desktop-wait\0" "18446744073709551616", fresh[] = "desktop-wait\0" "42";
    static const char query[] = "desktop-wait?", close_max[] = "desktop-close\0" "18446744073709551615";
    static const char stale[] = "desktop-close\0" "42", extra[] = "desktop-close\0" "18446744073709551615\0extra";
    int bp[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, bp) == 0);
    bar_keys = bp[0];
    seat_phase = SEAT_ACTIVE;
    wait_command(visible, sizeof visible - 1);
    expect_packet(bp[1], visible, sizeof visible - 1);
    wait_command(overflow, sizeof overflow - 1);
    expect_packet(bp[1], NULL, 0);
    desktop_report(bp[1], query, sizeof query - 1, "");
    expect_packet(bp[1], visible, sizeof visible - 1);
    desktop_report(bp[1], stale, sizeof stale - 1, "");
    desktop_report(bp[1], extra, sizeof extra - 1, "");
    desktop_report(bp[1], close_max, sizeof close_max - 1, "desktop-close|18446744073709551615");

    seat_set_phase(fake_ctl, SEAT_RELEASED);
    expect_packet(bp[1], hide, sizeof hide - 1);
    desktop_report(bp[1], query, sizeof query - 1, "");
    desktop_report(bp[1], close_max, sizeof close_max - 1, "");
    expect_packet(bp[1], NULL, 0);
    seat_set_phase(fake_ctl, SEAT_ACTIVE);
    expect_packet(bp[1], NULL, 0);
    desktop_report(bp[1], close_max, sizeof close_max - 1, "");
    seat_set_phase(fake_ctl, SEAT_RELEASED);
    wait_command(fresh, sizeof fresh - 1); /* stale while released */
    assert(desktop_wait_generation == 0);
    seat_set_phase(fake_ctl, SEAT_TAKING);
    wait_command(fresh, sizeof fresh - 1); /* fresh wait queued before DRM master's reply */
    expect_packet(bp[1], NULL, 0);
    desktop_report(bp[1], query, sizeof query - 1, "");
    desktop_report(bp[1], stale, sizeof stale - 1, "");
    expect_packet(bp[1], NULL, 0);
    seat_set_phase(fake_ctl, SEAT_ACTIVE);
    expect_packet(bp[1], fresh, sizeof fresh - 1);
    wait_command(hide, sizeof hide - 1);
    expect_packet(bp[1], hide, sizeof hide - 1);
    desktop_report(bp[1], stale, sizeof stale - 1, "");
    puts("PASS private desktop wait validates uint64, replays after exec, and gates close across handover");

    close(bp[1]); /* before capture: report loss now, and on every later nonzero wait */
    bar_reports(fake_ctl);
    assert(bar_keys == -1 && strcmp(forwarded, "desktop-wait-lost") == 0);
    wait_command(fresh, sizeof fresh - 1);
    assert(desktop_wait_generation == 0 && strcmp(forwarded, "desktop-wait-lost") == 0);
    wait_command(hide, sizeof hide - 1);
    assert(forwarded[0] == '\0');
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, bp) == 0);
    bar_keys = bp[0];
    close(bp[1]); /* peer closed before polling: publishing must still detect failure */
    wait_command(fresh, sizeof fresh - 1);
    assert(bar_keys == -1 && desktop_wait_generation == 0 && strcmp(forwarded, "desktop-wait-lost") == 0);
    puts("PASS private desktop wait reports closed or unavailable bar without restarting it");
}

/* Process 1's container states ("apps" and home's rows) as the seat gets
 * them: fds is a descriptor sent with them, or -1. */
static void apps_command(const char *packet, size_t len, int fd)
{
    static char msg[CONTROL_MAX];
    int fds[1] = { fd };
    assert(len < sizeof msg);
    memcpy(msg, packet, len);
    msg[len] = '\0';
    forwarded[0] = '\0';
    seat_control_message(fake_ctl, msg, (int)len, fds, fd >= 0);
}

static void apps_bridge(void)
{
    static const char rows[] = "apps\0edge\topening\t0\t0\t\nwechat\tfailed\t0\t0\tapplication exited\n";
    static const char stopping[] = "apps\0edge\tstopping\t0\t0\t\n", empty[] = "apps";
    static const char inner[] = "apps\0edge\0opening", query[] = "apps?";
    int bp[2], pipe_fds[2];
    bar_keys = -1;
    bar_apps_len = 0;
    apps_command(rows, sizeof rows - 1, -1); /* before the bar has a link: kept */
    assert(bar_apps_len == (int)sizeof rows - 1 && forwarded[0] == '\0');
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, bp) == 0);
    bar_keys = bp[0];
    seat_phase = SEAT_ACTIVE;
    desktop_report(bp[1], query, sizeof query - 1, "");
    expect_packet(bp[1], rows, sizeof rows - 1);
    apps_command(stopping, sizeof stopping - 1, -1);
    expect_packet(bp[1], stopping, sizeof stopping - 1);
    seat_set_phase(fake_ctl, SEAT_RELEASED);
    desktop_report(bp[1], query, sizeof query - 1, "");
    expect_packet(bp[1], stopping, sizeof stopping - 1); /* not the seat's: replayed while released */
    seat_set_phase(fake_ctl, SEAT_ACTIVE);
    expect_packet(bp[1], NULL, 0);
    apps_command(empty, sizeof empty, -1); /* no containers: "apps" and its NUL */
    expect_packet(bp[1], empty, sizeof empty);
    puts("PASS process 1's container states reach the bar at once and are replayed whenever it asks");

    apps_command(inner, sizeof inner - 1, -1);
    expect_packet(bp[1], NULL, 0);
    assert(pipe(pipe_fds) == 0);
    apps_command(rows, sizeof rows - 1, pipe_fds[0]);
    expect_packet(bp[1], NULL, 0);
    assert(fcntl(pipe_fds[0], F_GETFD) < 0); /* closed by the seat */
    close(pipe_fds[1]);
    static char huge[CONTROL_MAX];
    memcpy(huge, "apps", sizeof "apps");
    memset(huge + sizeof "apps", 'a', CONTROL_MAX - 1 - sizeof "apps");
    apps_command(huge, CONTROL_MAX - 1, -1);
    expect_packet(bp[1], NULL, 0);
    desktop_report(bp[1], query, sizeof query - 1, "");
    expect_packet(bp[1], empty, sizeof empty); /* still the last valid one */
    puts("PASS container states with an inner NUL, a descriptor or too long are not passed on");

    close(bp[1]);
    apps_command(rows, sizeof rows - 1, -1);
    assert(bar_keys == -1 && strcmp(forwarded, "desktop-wait-lost") == 0);
    puts("PASS container states to a closed bar report the bar lost");
}

int main(void)
{
    desktop_bridge();
    apps_bridge();
    int caps[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, caps) == 0);
    bar_keys = caps[0];
    lent_locks = KEYS_LOCK_NUM;
    wait_command("caps\0" "1", sizeof "caps\0" "1" - 1);
    expect_packet(caps[1], "caps\0" "1", sizeof "caps\0" "1" - 1);
    assert(lent_locks == (KEYS_LOCK_CAPS | KEYS_LOCK_NUM));
    wait_command("caps\0" "0\0extra", sizeof "caps\0" "0\0extra" - 1);
    expect_packet(caps[1], NULL, 0);
    assert(lent_locks == (KEYS_LOCK_CAPS | KEYS_LOCK_NUM));
    close(caps[1]);
    wait_command("caps\0" "0", sizeof "caps\0" "0" - 1);
    assert(lent_locks == KEYS_LOCK_NUM && bar_keys == -1 && strcmp(forwarded, "desktop-wait-lost") == 0);
    puts("PASS Caps Lock keeps its exact bar packet and reports a lost link");

    assert(window_request_valid("settings", ""));
    static const char *const pages[] = { "network", "power", "devices", "date-time", "hardware" };
    for (size_t i = 0; i < sizeof pages / sizeof *pages; i++) assert(window_request_valid("settings", pages[i]));
    assert(!window_request_valid("settings", "bogus"));
    assert(!window_request_valid("settings", "network\n"));
    assert(window_request_valid("view", "") && window_request_valid("view", "/home/u/a b.pdf"));
    assert(!window_request_valid("view", "a.pdf"));
    assert(!window_request_valid("view", "/a\tb"));
    assert(window_request_valid("files", "") && window_request_valid("files", "/home/u/My Files"));
    assert(!window_request_valid("files", "home/u"));
    assert(window_request_valid("mixer", "") && !window_request_valid("mixer", "/usr/bin/sh"));
    assert(window_request_valid("bluetooth", "") && !window_request_valid("bluetooth", "/usr/bin/sh"));
    assert(window_request_valid("network", "") && !window_request_valid("network", "wlan0"));
    assert(window_request_valid("term", "") && !window_request_valid("term", "/bin/sh"));
    assert(window_request_valid("edit", "") && window_request_valid("edit", "/home/u/new.txt"));
    assert(window_request_valid("archive", "") && window_request_valid("archive", "/home/u/bundle.tar.gz"));
    assert(window_request_valid("packages", "") && !window_request_valid("packages", "/x"));
    assert(window_request_valid("firmware", "") && !window_request_valid("firmware", "/x"));
    assert(!window_request_valid("shell", "") && !window_request_valid("sh", "") && !window_request_valid("", ""));
    assert(base_valid_app_name("edge", 0) && base_valid_app_name("tor-browser", 0) &&
           !base_valid_app_name("window-view-1", 0) && !base_valid_app_name("../edge", 0) &&
           !base_valid_app_name("", 0));
    char long_target[BASE_NATIVE_TARGET_MAX + 2];
    long_target[0] = '/';
    memset(long_target + 1, 'a', BASE_NATIVE_TARGET_MAX);
    long_target[BASE_NATIVE_TARGET_MAX + 1] = '\0';
    assert(!window_request_valid("view", long_target));
    puts("PASS window requests: four fixed programs, settings pages, absolute paths for view and files");

    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    forward(pair, "window\0settings\0network", 23, "window|settings|network");
    forward(pair, "window\0mixer", 12, "window|mixer");
    forward(pair, "window\0bluetooth", 16, "window|bluetooth");
    forward(pair, "window\0network", 14, "window|network");
    forward(pair, "window\0term", 11, "window|term");
    forward(pair, "window\0edit\0/home/u/a.txt", sizeof("window\0edit\0/home/u/a.txt"), "window|edit|/home/u/a.txt");
    forward(pair, "window\0archive\0/home/u/a.tar", sizeof("window\0archive\0/home/u/a.tar"), "window|archive|/home/u/a.tar");
    forward(pair, "window\0packages", sizeof("window\0packages"), "window|packages");
    forward(pair, "window\0firmware", sizeof("window\0firmware"), "window|firmware");
    forward(pair, "app\0open\0edge", 13, "app|open|edge");
    forward(pair, "app\0open-own-tor\0tor-browser", 28, "app|open-own-tor|tor-browser");
    forward(pair, "app\0stop\0winmaint", 17, "app|stop|winmaint");
    forward(pair, "app\0freeze\0edge", 15, "");
    forward(pair, "app\0open\0window-view-1", 22, "");
    forward(pair, "window\0view\0/home/u/a b.pdf", 27, "window|view|/home/u/a b.pdf");
    forward(pair, "window\0shell", 12, "");
    forward(pair, "window\0settings\0bogus", 21, "");
    forward(pair, "open\0view", 9, "");
    forward(pair, "window\0settings\0network\0x", 25, "");
    puts("PASS the seat passes on only valid window requests to process 1");

    seat_phase = SEAT_ACTIVE;
    idle_blanked = 0;
    forward(pair, "idle-lock", sizeof("idle-lock") - 1, "idle-lock");
    forward(pair, "idle-blanked", sizeof("idle-blanked") - 1, "idle-blanked");
    assert(idle_blanked);
    seat_phase = SEAT_RELEASED;
    forward(pair, "idle-lock", sizeof("idle-lock") - 1, "");
    forward(pair, "idle-power-lost", sizeof("idle-power-lost") - 1, "idle-power-lost");
    assert(!idle_blanked);
    forward(pair, "idle-power-lost", sizeof("idle-power-lost") - 1, "");
    forward(pair, "idle-blanked", sizeof("idle-blanked") - 1, "");
    assert(!idle_blanked);
    seat_phase = SEAT_ACTIVE;
    forward(pair, "idle-power-lost", sizeof("idle-power-lost") - 1, "idle-power-lost");
    forward(pair, "idle-unblanked", sizeof("idle-unblanked") - 1, "");
    assert(!idle_blanked);
    forward(pair, "idle-blanked", sizeof("idle-blanked") - 1, "idle-blanked");
    seat_phase = SEAT_TAKING;
    forward(pair, "idle-unblanked", sizeof("idle-unblanked") - 1, "idle-unblanked");
    assert(!idle_blanked);
    {
        int bp[2], rp[2];
        char got[32] = "";
        assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, bp) == 0);
        assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, rp) == 0);
        bar_keys = bp[0]; window_requests = rp[0]; is_labwc = 1; seat_phase = SEAT_ACTIVE;
        assert(send(bp[1], "activity", 8, 0) == 8);
        bar_reports(-1);
        assert(recv(rp[1], got, sizeof got - 1, MSG_DONTWAIT) == 12 && strcmp(got, "bar-activity") == 0);
        seat_phase = SEAT_RELEASED;
        assert(send(bp[1], "activity", 8, 0) == 8);
        bar_reports(-1);
        assert(recv(rp[1], got, sizeof got - 1, MSG_DONTWAIT) < 0);
        bar_keys = window_requests = -1; is_labwc = 0;
        close(bp[0]); close(bp[1]); close(rp[0]); close(rp[1]);
    }
    puts("PASS private seat lifecycle forwards distinct idle lock and display-power states");

    char dir[] = "/tmp/seat-window-XXXXXX", got[2048];
    assert(mkdtemp(dir));
    setenv("XDG_RUNTIME_DIR", dir, 1);
    char *settings[] = { "settings", "network" }, *mixer[] = { "mixer" }, *view[] = { "view", "/home/u/a b.pdf" }, *edit[] = { "edit" };
    assert(client(dir, 2, settings, "ok window requested", got, sizeof got) == 0);
    assert(strcmp(got, "window settings network") == 0);
    assert(client(dir, 1, mixer, "ok window requested", got, sizeof got) == 0);
    assert(strcmp(got, "window mixer") == 0);
    assert(client(dir, 1, edit, "ok window requested", got, sizeof got) == 0);
    assert(strcmp(got, "window edit") == 0);
    assert(client(dir, 2, view, "error the seat does not take window requests now", got, sizeof got) == 1);
    assert(strcmp(got, "window view /home/u/a b.pdf") == 0);
    char *shell[] = { "shell" }, *bad_page[] = { "settings", "bogus" };
    assert(seat_client(SEAT_CLIENT_WINDOW, 1, shell) == 2 && seat_client(SEAT_CLIENT_WINDOW, 2, bad_page) == 2 &&
           seat_client(SEAT_CLIENT_WINDOW, 0, shell) == 2);
    char *app_vm[] = { "winmaint" }, *app_bad[] = { "window-view-1" }, *app_tor[] = { "--own-tor", "winmaint" };
    assert(run_client(dir, open_client_wrap, 1, app_vm, "ok open requested", got, sizeof got) == 0);
    assert(strcmp(got, "open winmaint") == 0);
    assert(run_client(dir, stop_client_wrap, 1, app_vm, "ok stop requested", got, sizeof got) == 0);
    assert(strcmp(got, "stop winmaint") == 0);
    assert(run_client(dir, stop_client_wrap, 1, app_vm, "error no seat", got, sizeof got) == 1);
    assert(strcmp(got, "stop winmaint") == 0);
    assert(seat_client(SEAT_CLIENT_STOP, 1, app_bad) == 2 && seat_client(SEAT_CLIENT_STOP, 2, app_tor) == 2 &&
           seat_client(SEAT_CLIENT_STOP, 0, app_vm) == 2);
    char sock[300];
    snprintf(sock, sizeof sock, "%s/locachy-control.sock", dir);
    unlink(sock);
    assert(seat_client(SEAT_CLIENT_WINDOW, 2, settings) == 1); /* no window control: refused, not hung */
    rmdir(dir);
    puts("PASS locachy-seat --window, --open, and --stop send one bounded request and report the answer");
    return 0;
}
