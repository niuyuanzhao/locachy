/*
 * This computer's screen on paired computers: one engine per view (its
 * descriptors, what it tells, its end; progs/extdisplay-setup.c), the option on
 * the setup screen, beside the lobby, and the panel of "extdisplay --send"
 * (progs/extdisplay.c). The engine is this program itself (--stream 3 --viewer
 * NAME --control 4), the broker a socket pair, the screen a list of lines. Linux
 * only. Run by tools/test-extdisplay.sh.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#define EXTDISPLAY_SEND_PROGRAM "/proc/self/exe"

/* The screen and process 1, as the frontend sees them. */
#define screen_text test_screen_text
#define screen_fill test_screen_fill
#define screen_fill_px test_screen_fill_px
#define screen_bar test_screen_bar
#define screen_flush test_screen_flush
#define screen_rows test_screen_rows
#define screen_cols test_screen_cols
#define screen_pixels test_screen_pixels
#define screen_scale test_screen_scale
#define screen_output_count test_screen_output_count
#define screen_mode_millihz test_screen_mode_millihz
#define textsel_frame test_textsel_frame
#define textsel_put test_textsel_put
#define textsel_put_fit test_textsel_put_fit
#define textsel_draw test_textsel_draw
#define ui_button test_ui_button
#define ui_button_colored test_ui_button_colored
#define base_session_hold test_session_hold
#define keys_fds test_keys_fds
#include "../progs/extdisplay-setup.c"
#include "../progs/extdisplay-update.c"
#define main extdisplay_main
#include "../progs/extdisplay.c"
#undef main

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define HOST_A "0123456789abcdef"
#define HOST_B "fedcba9876543210"

static int screen_height = 40, screen_width = 120;
static char shown[8192]; /* every line drawn since the last look */
static int outside;      /* some of them were not whole on the screen */
void test_screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    (void)fg; (void)bg;
    size_t used = strlen(shown);
    snprintf(shown + used, sizeof shown - used, "%s\n", s);
    outside |= row < 1 || row >= screen_height || col + ui_cells(s) > screen_width;
}
void test_textsel_put(int col, int row, const char *s, uint32_t fg, uint32_t bg) { test_screen_text(col, row, s, fg, bg); }
void test_textsel_put_fit(int col, int row, const char *s, int width, int pad, uint32_t fg, uint32_t bg)
{
    (void)pad;
    test_screen_text(col, row, s, fg, bg);
    outside |= ui_cells(s) > width;
}
void test_screen_fill(int col, int row, int cols, int rows, uint32_t rgb) { (void)col; (void)row; (void)cols; (void)rows; (void)rgb; }
void test_screen_fill_px(int x, int y, int w, int h, uint32_t rgb) { (void)x; (void)y; (void)w; (void)h; (void)rgb; }
static const char *bar_title;
void test_screen_bar(const char *title, const char *ime) { bar_title = title; (void)ime; }
void test_screen_flush(void) {}
int test_screen_rows(void) { return screen_height; }
int test_screen_cols(void) { return screen_width; }
void test_screen_pixels(int *w, int *h) { *w = 2560; *h = 1600; }
double test_screen_scale(void) { return 2; }
static int outputs = 1; /* 0: another program has the screens */
int test_screen_output_count(void) { return outputs; }
static int millihz;
int test_screen_mode_millihz(void) { return millihz; }
void test_textsel_frame(void) {}
void test_textsel_draw(uint32_t fg, uint32_t bg) { (void)fg; (void)bg; }
int test_ui_button_colored(int col, int row, const char *label, int id, uint32_t fg, uint32_t bg)
{
    int n = ui_cells(label) + 2;
    if (col + n > screen_width) { outside = 1; return col; }
    char buf[512];
    snprintf(buf, sizeof buf, "[%s]", label);
    test_screen_text(col, row, buf, fg, bg);
    ui_hit(col, row, n, 1, id);
    return col + n + 1;
}
int test_ui_button(int col, int row, const char *label, int id)
{
    return test_ui_button_colored(col, row, label, id, FG, PANEL);
}
static int held = -1;
int test_session_hold(enum base_hold hold) { held = (int)hold; return 0; }
static int keyboards = 1; /* 0: they are in the view */
int test_keys_fds(int *fds, int max) { (void)fds; return keyboards < max ? keyboards : max; }

static int also(const char *text) { return strstr(shown, text) != NULL; } /* in the last picture */
static int drawn(const char *text)
{
    shown[0] = '\0';
    outside = 0;
    setup_draw(1);
    return also(text);
}

static const char *request(int s)
{
    static char buf[600];
    ssize_t n = recv(s, buf, sizeof buf - 1, MSG_DONTWAIT);
    buf[n < 0 ? 0 : n] = '\0';
    return buf;
}

static int readable(int fd, int ms)
{
    struct pollfd p = { fd, POLLIN, 0 };
    return poll(&p, 1, ms) == 1;
}

/* The engine: says whether it was started as one, then lives as long as its
 * stream; the viewer "Brief" is one whose engine ends at once and says why,
 * "Broken" one whose engine fails and says nothing, "Quiet" one whose engine tells nothing, and "Office" one whose engine tells what it sends: two
 * seconds of 60 pictures, then a screen on which nothing changes. */
static int engine(char **argv)
{
    struct stat null_device, stdio;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const int quiet = !strcmp(argv[4], "Quiet");
    int ok = !strcmp(argv[2], "3") && !strcmp(argv[3], "--viewer") && base_socket_is(3, AF_UNIX, SOCK_STREAM) &&
             !strcmp(argv[5], "--control") && !strcmp(argv[6], "4") && base_socket_is(4, AF_UNIX, SOCK_SEQPACKET) &&
             runtime && !strcmp(runtime, "/fixture/run") && stat("/dev/null", &null_device) == 0;
    for (int fd = 0; fd < 3; fd++) ok &= fstat(fd, &stdio) == 0 && stdio.st_rdev == null_device.st_rdev;
    for (int fd = 5; fd < 256; fd++) ok &= fcntl(fd, F_GETFD) == -1;
    char line[128], byte;
    int n = snprintf(line, sizeof line, "%s %s", ok ? "ok" : "bad", argv[4]);
    if (write(3, line, (size_t)n) != n) return 2;
    if (!strcmp(argv[4], "Brief")) return base_packet_send(4, "state stopped", 13, NULL, 0, 0) < 0 ? 4 : 3;
    if (!strcmp(argv[4], "Broken")) return 1;
    if (quiet) close(4);
    static const char *const first[] = { "stats 2560 1440 2000 60 hevc VA-API 0 0 -1 0 5120 2880", "state shown" };
    for (int i = 0; i < 2 && !strcmp(argv[4], "Office"); i++)
        if (base_packet_send(4, first[i], strlen(first[i]), NULL, 0, 0) < 0) return 4;
    struct pollfd p[] = { { 3, POLLIN, 0 }, { quiet ? -1 : 4, POLLIN, 0 } };
    for (int asked = 0; poll(p, 2, -1) > 0;) {
        if (p[0].revents && read(3, &byte, 1) <= 0) return 0;
        if (!p[1].revents) continue;
        if (recv(4, line, sizeof line, 0) != 5 || memcmp(line, "stats", 5)) return 5;
        if (asked < 2) asked++;
        n = snprintf(line, sizeof line, "stats 2560 1440 2000 60 hevc VA-API %d %d 23 1", 60 * asked, 2500 * asked);
        if (base_packet_send(4, line, (size_t)n, NULL, 0, 0) < 0) return 6;
    }
    return 7;
}

/* What the engines say is taken until there are n of them left. */
static int left(struct extdisplay_views *v, int n)
{
    for (;;) {
        int running = 0;
        for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++) running += v->engines[i].pid > 0;
        if (running == n) return 1;
        if (!readable(v->fd, 10000)) return 0;
        extdisplay_views_service(v, 1);
    }
}

/* The computer that sees this one's picture now; NULL: none. */
static int seen_by(struct extdisplay_views *v, const char *name)
{
    const struct extdisplay_engine *e = extdisplay_views_current(v);
    return e ? name && !strcmp(e->name, name) : !name;
}

/* A viewer line as the broker sends it, for the slot; the test's end of its stream. */
static int viewer_line(int control, int slot, const char *name)
{
    char line[200];
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) return -1;
    snprintf(line, sizeof line, "viewer %d lan " HOST_A " %s", slot, name);
    int sent = base_packet_send(control, line, strlen(line), &pair[1], 1, 0);
    close(pair[1]);
    if (sent == 0) return pair[0];
    close(pair[0]);
    return -1;
}

static int says(int stream, const char *text)
{
    char got[128];
    ssize_t n = read(stream, got, sizeof got - 1);
    got[n < 0 ? 0 : n] = '\0';
    return !strcmp(got, text);
}

static void engines(void)
{
    struct extdisplay_setup s;
    struct extdisplay_views v;
    int sv[2];
    char unused;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
    extdisplay_setup_init(&s, sv[0]);
    extdisplay_views_init(&v);
    s.send = EXTDISPLAY_SEND_TAKING;
    s.lan_listening = 1;
    CHECK(v.fd >= 0 && seen_by(&v, NULL));

    int host = viewer_line(sv[1], 3, "Lab \"Mac\"");
    CHECK(host >= 0 && extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_VIEWER);
    CHECK(extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER) == 0 && s.stream == -1);
    CHECK(says(host, "ok Lab \"Mac\""));
    CHECK(seen_by(&v, "Lab \"Mac\""));

    /* The same computer opens a newer view before the old one's end is reported. */
    int newer = viewer_line(sv[1], 4, "Lab");
    CHECK(newer >= 0 && extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_VIEWER &&
          extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER) == 0 && says(newer, "ok Lab"));
    CHECK(extdisplay_setup_line(&s, "viewer-ended 3 replaced", NULL, 0) == EXTDISPLAY_SETUP_EV_VIEWER_ENDED &&
          extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER_ENDED) == 0);
    CHECK(seen_by(&v, "Lab"));
    CHECK(!readable(v.fd, 0)); /* the old engine runs until its stream ends */
    close(host);
    CHECK(left(&v, 1) && !readable(v.fd, 0) && seen_by(&v, "Lab"));
    CHECK(waitpid(-1, NULL, WNOHANG) == 0); /* the other one is the only child left */

    /* An engine that ends by itself: its view's end report comes after. */
    int brief = viewer_line(sv[1], 5, "Brief");
    CHECK(brief >= 0 && extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_VIEWER &&
          extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER) == 0 && says(brief, "ok Brief"));
    CHECK(left(&v, 1));
    CHECK(recv(brief, &unused, 1, MSG_DONTWAIT) == 0); /* the stream was the engine's alone */
    CHECK(v.why && strstr(v.why, "shared desktop"));
    CHECK(extdisplay_setup_line(&s, "viewer-ended 5 error", NULL, 0) == EXTDISPLAY_SETUP_EV_VIEWER_ENDED &&
          extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER_ENDED) == 0);
    close(brief);
    CHECK(seen_by(&v, "Lab"));
    /* One that failed without a word. */
    int failed = viewer_line(sv[1], 5, "Broken");
    CHECK(failed >= 0 && extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_VIEWER &&
          extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER) == 0 && says(failed, "ok Broken") && !v.why);
    CHECK(left(&v, 1) && v.why == extdisplay_setup_reason_text("error", 3));
    CHECK(extdisplay_setup_line(&s, "viewer-ended 5 peer-closed", NULL, 0) == EXTDISPLAY_SETUP_EV_VIEWER_ENDED &&
          extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER_ENDED) == 0);
    close(failed);

    /* An engine that cannot run ends its view, with the broker told. */
    struct extdisplay_engine kept[EXTDISPLAY_BROKER_SLOTS];
    memcpy(kept, v.engines, sizeof kept);
    for (int i = 0; i < EXTDISPLAY_BROKER_SLOTS; i++)
        if (v.engines[i].pid <= 0) v.engines[i] = (struct extdisplay_engine){ .pid = 1, .pidfd = -1, .slot = -1 };
    int refused = viewer_line(sv[1], 6, "Office");
    CHECK(refused >= 0 && extdisplay_setup_read(&s) == EXTDISPLAY_SETUP_EV_VIEWER &&
          extdisplay_views_on_event(&v, &s, EXTDISPLAY_SETUP_EV_VIEWER) == -1);
    CHECK(!strcmp(request(sv[1]), "viewer-drop 6") && recv(refused, &unused, 1, MSG_DONTWAIT) == 0);
    close(refused);
    memcpy(v.engines, kept, sizeof kept);

    /* At the end every engine is waited for, and nobody is named any more. */
    close(newer);
    extdisplay_views_close(&v);
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    CHECK(v.fd == -1 && seen_by(&v, NULL));
    close(sv[0]);
    close(sv[1]);
}

/* The option on the setup screen, to the broker and to process 1, and a view
 * beside the lobby. */
static void frontend(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
    extdisplay_setup_init(&setup, sv[0]);
    extdisplay_auto_init(&auto_state);
    extdisplay_views_init(&sending.views);
    setup.lan_listening = 1;
    setup.lobby = LOBBY_WAITING;

    sending.option = 1;
    sending.installed = 0; /* without its program there is no option */
    send_follow();
    CHECK(!drawn("paired computers") && !*request(sv[1]) && held == -1);
    sending.option = 0;
    sending.installed = 1;
    send_follow();
    link_hold(0);
    CHECK(!*request(sv[1]) && held == BASE_HOLD_NONE); /* off: frozen in the background like any program */
    CHECK(drawn("S: allow paired computers to show this screen (off)"));
    sending.option = 1;
    send_follow();
    CHECK(!strcmp(request(sv[1]), "send on") && held == BASE_HOLD_BACKGROUND);
    /* Allowed is not sent: no engine runs until a computer opens a view. */
    CHECK(drawn("S: allow paired computers to show this screen (on)"));
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    CHECK(quit_action(ACT_QUIT, 'q' & 31, 0) == ACT_QUIT && !quit_viewer);
    send_follow();
    CHECK(!*request(sv[1])); /* said once */

    int host = viewer_line(sv[1], 2, "Lab");
    struct pollfd q = { setup.fd, POLLIN, 0 };
    CHECK(host >= 0 && poll(&q, 1, 0) == 1 && drain_broker(q, 0) == BROKER_REDRAW);
    CHECK(says(host, "ok Lab") && drawn("Shown on Lab   S: end it and allow no more") && setup.lobby == LOBBY_WAITING);
    CHECK(quit_action(ACT_QUIT, 'q' & 31, 0) == ACT_NONE && quit_viewer &&
          drawn("Lab shows this computer's screen. Quitting ends that."));
    CHECK(quit_action(ACT_NONE, 'y', 1) == ACT_QUIT && !quit_viewer);
    CHECK(quit_action(ACT_QUIT, 'q' & 31, 0) == ACT_NONE && quit_viewer);
    /* In a session the views go on; no session is opened or ended by them. */
    setup.lobby = LOBBY_PAIRED;
    setup.active_slot = 0;
    link_hold(1);
    CHECK(held == BASE_HOLD_LINK);
    CHECK(base_packet_send(sv[1], "viewer-ended 2 peer-closed", 26, NULL, 0, 0) == 0);
    q.revents = POLLIN;
    CHECK(drain_broker(q, 1) == BROKER_REDRAW && setup.lobby == LOBBY_PAIRED && !notice.state &&
          seen_by(&sending.views, NULL));
    CHECK(quit_action(ACT_NONE, 0, 1) == ACT_QUIT && !quit_viewer);
    close(host);
    CHECK(readable(sending.views.fd, 10000));
    struct pollfd p[SEND_FDS] = { { sending.views.fd, POLLIN, 0 }, { sending.rc, POLLIN, 0 }, { updater.fd, POLLIN, 0 } };
    CHECK(poll(p, SEND_FDS, 0) == 1 && p[SEND_ENGINES].revents && send_events(p) == 1);
    link_hold(0);
    CHECK(held == BASE_HOLD_BACKGROUND);
    link_hold(1);
    sending.option = 0;
    send_follow();
    CHECK(!strcmp(request(sv[1]), "send off") && held == BASE_HOLD_LINK);
    link_hold(0);
    CHECK(held == BASE_HOLD_NONE && drawn("(off)"));
    extdisplay_views_close(&sending.views);
    close(sv[0]);
    close(sv[1]);
}

/* Back from home, the turn that brings the screens starts the countdown. */
static void back_from_home(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
    extdisplay_setup_init(&setup, sv[0]);
    extdisplay_auto_init(&auto_state);
    setup.lobby = LOBBY_WAITING;
    setup.lan_listening = 1;
    outputs = 0;
    setup.candidates[1] = (struct extdisplay_candidate){ .link = EXTDISPLAY_LINK_LAN, .peer_id = HOST_A, .name = "Lab", .seen_at = 1 };
    CHECK(!turn_end(100) && auto_state.countdown.slot == -1 && idle_ms(100) == -1);
    outputs = 1;
    CHECK(turn_end(200) && auto_state.countdown.slot == 1 && auto_state.countdown.deadline == 200 + auto_state.choose_seconds);
    CHECK(idle_ms(200) >= 0 && !*request(sv[1]));
    close(sv[0]);
    close(sv[1]);
}

/* The broker's lines there are, taken in as the main loop does; one more first. */
static int broker_says(int control, const char *line)
{
    if (line && base_packet_send(control, line, strlen(line), NULL, 0, 0) < 0) return -1;
    return drain_broker((struct pollfd){ setup.fd, POLLIN, POLLIN }, 0);
}

/* The next answer of the engine there is now, taken at the time now. */
static int answered(double now)
{
    struct extdisplay_engine *e = extdisplay_views_current(&sending.views);
    extdisplay_views_ask(&sending.views);
    while (e && e->asked && readable(sending.views.fd, 10000)) extdisplay_views_service(&sending.views, now);
    return e && !e->asked;
}

/* "extdisplay --send": waiting, the view that runs, its end, and another host. */
static void panel(void)
{
    static const struct { int rows, cols; } screens[] = { { 22, 71 }, { 53, 66 }, { 44, 142 } }; /* small, tall, wide */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
    way = &ways[1];
    notice = (struct session_notice){0};
    extdisplay_setup_init(&setup, sv[0]);
    extdisplay_auto_init(&auto_state);
    extdisplay_views_init(&sending.views);
    setup.lan_wired = auto_state.paired_only = 1;
    send_follow();
    CHECK(!strcmp(request(sv[1]), "send now") && held == BASE_HOLD_BACKGROUND);
    CHECK(quit_action(ACT_QUIT, 'q' & 31, 0) == ACT_QUIT && !quit_viewer);
    CHECK(extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_LAN_START, -1) == 0 && !strcmp(request(sv[1]), "lan start wired"));

    /* Waiting: for the other mode, for a network, for a computer; no word of the option. */
    CHECK(broker_says(sv[1], "waiting") == BROKER_REDRAW && drawn("Status: Waiting until the other mode has ended here"));
    CHECK(broker_says(sv[1], "lan waiting") == BROKER_REDRAW && drawn("No wired network yet.") && !also("other mode"));
    CHECK(!strcmp(bar_title, "Send screen") && !also("S: allow") &&
          also("Connect a paired computer by Thunderbolt/USB4 or network cable."));
    setup.lobby = LOBBY_WAITING;
    CHECK(drawn("No computer is paired yet.  P: pair one by code"));
    setup.lobby = LOBBY_CLOSED;
    CHECK(broker_says(sv[1], "host peer Office") == 0 && broker_says(sv[1], "host peer Old") == 0 &&
          broker_says(sv[1], "lan listening eth0") == BROKER_REDRAW);
    CHECK(drawn("This screen goes to a paired computer as soon as one is there.") &&
          also("Waiting for one of Office, Old to connect automatically..."));

    /* The one that comes is chosen, and its view begins: nothing is known of it yet. */
    CHECK(broker_says(sv[1], "candidate 1 lan " HOST_A " Office") == BROKER_REDRAW &&
          drawn("Choose a computer to show this screen on."));
    CHECK(extdisplay_auto_step(&auto_state, &setup, setup.candidates[1].seen_at + auto_state.choose_seconds) == 1 &&
          !strcmp(request(sv[1]), "choose 1"));
    int host = viewer_line(sv[1], 1, "Office");
    CHECK(host >= 0 && broker_says(sv[1], NULL) == BROKER_REDRAW);
    CHECK(says(host, "ok Office") && viewing() && setup.stream == -1 && selected_host == 1);
    CHECK(drawn("Office shows this computer's screen.") && also("wired network") && also("not known yet") &&
          !also("a second") && !also("Mb/s") && !also("%"));

    /* What the engine tells: at once what was agreed, rates from the second answer on. */
    struct extdisplay_engine *e = extdisplay_views_current(&sending.views);
    sending.ask_at = 1e9; /* this test asks for itself */
    CHECK(!turn_end(uptime()) && held == BASE_HOLD_BACKGROUND);
    while (e && !e->stats.known && readable(sending.views.fd, 10000)) extdisplay_views_service(&sending.views, 100);
    CHECK(quit_action(ACT_QUIT, 'q' & 31, 0) == ACT_NONE && quit_viewer);
    CHECK(!turn_end(uptime()) && held == BASE_HOLD_BACKGROUND);
    /* A physical Q release has no translated key but wakes the question's main loop. */
    base_raw_enable(BASE_RAW_SHARED);
    base_raw_emit(1, KEY_Q, 'q', KEYS_CTRL, 0, 1, 1);
    CHECK(!raw_input(NULL));
    base_raw_emit(1, KEY_Q, 'q', KEYS_CTRL, 0, 0, 1);
    int raw_key = key_poll_many(NULL, 0, 0);
    CHECK(raw_key == K_RAW_KEY && !raw_input(NULL) && !base_raw_pending());
    CHECK(quit_action(key_action(raw_key, 0), raw_key, 1) == ACT_NONE && quit_viewer);
    base_raw_enable(BASE_RAW_OFF);
    CHECK(quit_action(key_action('q' & 31, KEYS_CTRL), 'q' & 31, 0) == ACT_NONE && quit_viewer);
    CHECK(quit_action(key_action('q', 0), 'q', 1) == ACT_NONE && quit_viewer); /* q is Esc only in lists */
    CHECK(quit_action(ACT_NONE, 'Y', 0) == ACT_NONE && quit_viewer);
    const int stay[] = { 'n', 'N', 27, '\n' };
    for (size_t i = 0; i < sizeof stay / sizeof stay[0]; i++) {
        CHECK(quit_action(key_action(stay[i], 0), stay[i], 1) == ACT_NONE && !quit_viewer);
        CHECK(quit_action(ACT_QUIT, 'q' & 31, 0) == ACT_NONE && quit_viewer);
    }
    for (size_t i = 0; i < sizeof screens / sizeof screens[0]; i++) {
        screen_height = screens[i].rows;
        screen_width = screens[i].cols;
        CHECK(drawn("Stop sending and quit?") && also("Office shows this computer's screen. Quitting ends that.") &&
              also("[Y: yes]") && also("[N: no]") && !outside);
    }
    const char *long_name = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    snprintf(setup.candidates[1].name, sizeof setup.candidates[1].name, "%s", long_name);
    screen_height = 22;
    screen_width = 71;
    CHECK(drawn(long_name) && also("shows this computer's screen. Quitting ends that.") &&
          also("[Y: yes]") && also("[N: no]") && !outside);
    snprintf(setup.candidates[1].name, sizeof setup.candidates[1].name, "Office");
    screen_height = 40;
    screen_width = 120;
    CHECK(quit_action(ACT_NONE, 'Y', 1) == ACT_QUIT && !quit_viewer);
    CHECK(drawn("2560 x 1440 at 200% (5120 x 2880 is more than this computer encodes)") && also("HEVC, VA-API") && also("not known yet (at most 60 a second)") &&
          !also("Mb/s") && !also(" ms"));
    CHECK(answered(101) && drawn("not known yet (at most 60 a second)") && !also("Mb/s") && !also(" ms") && !also("5120"));
    CHECK(answered(102) && drawn("60 a second (at most 60)") && also("20.0 Mb/s") && also("23 ms"));
    CHECK(answered(103) && drawn("0 a second (at most 60)") && also("0.0 Mb/s") && also("no change on the screen") && !also("23 ms"));
    CHECK(answered(200) && drawn("not known yet (at most 60 a second)")); /* nobody looked for a while */

    /* Under it who is there and who is not, whole on each kind of screen. */
    CHECK(broker_says(sv[1], "candidate 2 lan " HOST_B " Quiet") == BROKER_REDRAW);
    for (size_t i = 0; i < sizeof screens / sizeof screens[0]; i++) {
        screen_height = screens[i].rows;
        screen_width = screens[i].cols;
        CHECK(drawn("> Office  network · shows this screen") && also("  Quiet  network") && also("Old  not connected") &&
              also("Delay") && also("Also listening on the local network.") && also("[Ctrl+Q: quit]") && !outside);
    }
    CHECK(also("The keyboard and mouse work here.") && also("[Enter: to that screen]"));
    keyboards = 0;
    CHECK(drawn("The keyboard and mouse work there.") && also("Super+Esc at home there: back to this panel") &&
          also("[P: pair]") && also("[Ctrl+Q: quit]") && !also("Enter: to"));
    keyboards = 1;
    if (e) e->locked = 1;
    CHECK(drawn("Office waits for this screen: this computer is locked."));
    setup.trust = (struct extdisplay_trust){ .kind = TRUST_CODE, .state = TRUST_CONFIRM, .slot = -1, .name = "Lab" };
    CHECK(drawn("Pair with Lab? Enter: pair   Esc: refuse") && also("[Enter: pair]") && also("[Esc: refuse]") && !also("Delay"));
    setup.trust = (struct extdisplay_trust){ .slot = -1 };

    /* The picture goes to another one, whose engine tells nothing: the view is there all the same. */
    selected_host = 2;
    CHECK(drawn("> Quiet  network") && also("[Enter: show it there]"));
    CHECK(extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_CHOOSE, 2) == 0 && !strcmp(request(sv[1]), "choose 2"));
    CHECK(broker_says(sv[1], "viewer-ended 1 replaced") == BROKER_REDRAW && !viewing() && held == BASE_HOLD_BACKGROUND);
    CHECK(drawn("Disconnected: The picture went to another computer."));
    int other = viewer_line(sv[1], 2, "Quiet");
    CHECK(other >= 0 && broker_says(sv[1], NULL) == BROKER_REDRAW && says(other, "ok Quiet"));
    sending.ask_at = 1e9;
    CHECK(!turn_end(uptime()) && held == BASE_HOLD_BACKGROUND);
    close(host);
    CHECK(left(&sending.views, 1) && seen_by(&sending.views, "Quiet"));
    e = extdisplay_views_current(&sending.views);
    while (e && e->control >= 0 && readable(sending.views.fd, 10000)) extdisplay_views_service(&sending.views, 300);
    CHECK(!readable(sending.views.fd, 0) && drawn("Quiet shows this computer's screen.") && also("not known yet") &&
          !also("Disconnected"));

    /* It ends: why, and the mode waits for the next if there was no quit pending. */
    CHECK(quit_action(ACT_QUIT, 'q' & 31, 0) == ACT_NONE && quit_viewer);
    CHECK(broker_says(sv[1], "viewer-ended 2 peer-closed") == BROKER_REDRAW);
    CHECK(quit_action(ACT_NONE, 0, 1) == ACT_QUIT && !quit_viewer);
    CHECK(drawn("Disconnected: The other computer closed the window or disconnected.") && setup.lobby == LOBBY_WAITING &&
          also("Waiting for one of Office, Old to connect automatically...") && held == BASE_HOLD_BACKGROUND);
    close(other);
    CHECK(left(&sending.views, 0));

    /* An engine that failed is not the other computer's doing, also when the broker's word comes first. */
    CHECK(broker_says(sv[1], "candidate 4 lan " HOST_A " Broken") == BROKER_REDRAW &&
          extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_CHOOSE, 4) == 0 && !strcmp(request(sv[1]), "choose 4"));
    int broken_view = viewer_line(sv[1], 4, "Broken");
    CHECK(broken_view >= 0 && broker_says(sv[1], NULL) == BROKER_REDRAW && says(broken_view, "ok Broken"));
    CHECK(broker_says(sv[1], "viewer-ended 4 peer-closed") == BROKER_REDRAW && drawn("The other computer closed the window"));
    while (sending.views.engines[0].pid > 0) {
        struct pollfd p[SEND_FDS] = { { sending.views.fd, POLLIN, 0 }, { sending.rc, POLLIN, 0 }, { updater.fd, POLLIN, 0 } };
        if (poll(p, SEND_FDS, 10000) != 1 || !send_events(p)) break;
    }
    CHECK(!sending.views.engines[0].pid && drawn("The connection ended, or the program that sends the picture stopped."));
    close(broken_view);

    /* A new host on the cable can only be remembered. */
    setup.cable_ready = 1;
    CHECK(broker_says(sv[1], "candidate 3 cable session") == BROKER_REDRAW &&
          drawn("> New host  cable · not paired yet") && also("R: remember it to show this screen there"));
    CHECK(extdisplay_auto_step(&auto_state, &setup, uptime() + 100) == 0 && !*request(sv[1]));

    extdisplay_views_close(&sending.views);
    free(auto_state.excluded);
    auto_state.excluded = NULL;
    way = ways;
    screen_height = 40;
    screen_width = 120;
    close(sv[0]);
    close(sv[1]);
}

/* The hello tells the panel's own refresh rate, whole, and no more than older hosts take. */
static void refresh_rate(void)
{
    static const struct { int millihz; const char *fps; } rates[] = {
        { 59940, "\"displayMaxFrameRate\":60," }, { 143981, "\"displayMaxFrameRate\":120," },
        { 24000, "\"displayMaxFrameRate\":24," }, { 360000, "\"displayMaxFrameRate\":120," },
        { 0, "\"displayMaxFrameRate\":60," }, /* no mode known */
    };
    for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        int sv[2], inhibited = 0;
        double started = 0;
        CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
        struct session_state s = { .ipc = sv[0], .caps_remote_state = -1 };
        const struct extdisplay_ipc ready = { .magic = EXTDISPLAY_IPC_MAGIC, .op = EXTDISPLAY_IPC_READY, .width = 3 };
        struct extdisplay_ipc hello = {0};
        millihz = rates[i].millihz;
        CHECK(worker_message(&s, PRESENT, &ready, NULL, 0, &inhibited, &started) == 1);
        CHECK(recv(sv[1], &hello, sizeof hello, MSG_DONTWAIT) == (ssize_t)sizeof hello && hello.op == EXTDISPLAY_IPC_HELLO &&
              strstr(hello.text, rates[i].fps));
        close(sv[0]);
        close(sv[1]);
    }
}

/* Find a registered hit target and deliver a touch/left click through the setup input path.
 * Returns the resolved key_action (ACT_QUIT when confirmed) or -1 if the hit is absent. */
static int tap_hit(int hit_id, int clicks)
{
    int col = -1, row = -1;
    for (int r = 0; r < screen_height && col < 0; r++)
        for (int c = 0; c < screen_width; c++)
            if (ui_hit_at(c, r) == hit_id) { col = c; row = r; break; }
    if (col < 0) return -1;
    struct pointer_event ev = { .col = col, .row = row, .button = BTN_LEFT, .pressed = 1, .clicks = clicks };
    int key = 0, mods = 0, pressed = 0;
    (void)setup_pointer(&ev, &key, &mods, &pressed);
    if (pressed && auto_state.countdown.slot >= 0) {
        selected_host = auto_state.countdown.slot;
        auto_state.countdown_stopped = 1;
        auto_state.countdown = (struct extdisplay_choice){ .slot = -1 };
    }
    int broken = setup.state == EXTDISPLAY_SETUP_BROKEN;
    int act = broken || quit_viewer ? key_action(key, mods) : key_list_action(key, mods);
    int plain = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR));
    int asking = quit_viewer != NULL;
    act = quit_action(act, key, plain);
    if (act != ACT_QUIT) (void)setup_handle_key(key, act, plain, broken, asking);
    return act;
}

/* Tablet / touch interaction without a keyboard: every action button, list tap,
 * pairing/remember confirmation, and quit confirmation works by touch alone. */
static void tablet_touch(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
    way = &ways[1];
    keyboards = 0;
    diagnostics = 0;
    quit_viewer = NULL;
    notice = (struct session_notice){0};
    extdisplay_setup_init(&setup, sv[0]);
    extdisplay_auto_init(&auto_state);
    extdisplay_views_init(&sending.views);
    setup.lan_wired = auto_state.paired_only = 1;
    sending.installed = 1;
    sending.on = 0;
    send_follow();
    CHECK(!strcmp(request(sv[1]), "send now"));
    CHECK(extdisplay_setup_request(&setup, EXTDISPLAY_SETUP_LAN_START, -1) == 0 && !strcmp(request(sv[1]), "lan start wired"));
    screen_height = 53;
    screen_width = 66; /* narrow portrait tablet */

    CHECK(broker_says(sv[1], "lan listening eth0") == BROKER_REDRAW);
    CHECK(broker_says(sv[1], "candidate 1 lan " HOST_A " Office") == BROKER_REDRAW);
    CHECK(broker_says(sv[1], "candidate 2 lan " HOST_B " Quiet") == BROKER_REDRAW);
    /* Start countdown toward slot 1, then tap slot 2: stops countdown without snapping back to slot 1. */
    auto_state.countdown = (struct extdisplay_choice){ .slot = 1, .deadline = 100 };
    selected_host = 1;
    CHECK(drawn("> Office") && !outside);
    CHECK(tap_hit(HIT_LIST + 1, 1) >= 0 && auto_state.countdown.slot == -1 && auto_state.countdown_stopped &&
          selected_host == 2 && !*request(sv[1]));
    /* Tapping the already-selected row connects immediately without requiring double-tap or keyboard. */
    CHECK(drawn("> Quiet") && !outside);
    CHECK(tap_hit(HIT_LIST + 1, 1) >= 0 && !strcmp(request(sv[1]), "choose 2"));

    /* Live view on a keyboardless tablet: buttons stay clickable, including Pair, Details, Quit, and Y/N. */
    int host = viewer_line(sv[1], 2, "Quiet");
    CHECK(host >= 0 && broker_says(sv[1], NULL) == BROKER_REDRAW && says(host, "ok Quiet") && viewing());
    CHECK(drawn("[P: pair]") && also("[F2: details]") && also("[Ctrl+Q: quit]") && !outside);
    CHECK(tap_hit(HIT_DETAILS, 1) >= 0 && diagnostics == 1);
    CHECK(drawn("[F2: details]") && tap_hit(HIT_DETAILS, 1) >= 0 && diagnostics == 0);
    CHECK(drawn("[P: pair]") && tap_hit(HIT_PAIR, 1) >= 0 && !strcmp(request(sv[1]), "pair open"));

    /* Pairing confirmation and refusal by tap. */
    setup.trust = (struct extdisplay_trust){ .kind = TRUST_CODE, .state = TRUST_CONFIRM, .slot = -1, .name = "Lab" };
    CHECK(drawn("[Enter: pair]") && also("[Esc: refuse]") && !outside);
    CHECK(tap_hit(HIT_ENTER, 1) >= 0 && !strcmp(request(sv[1]), "pair accept"));
    setup.trust = (struct extdisplay_trust){ .kind = TRUST_CODE, .state = TRUST_CONFIRM, .slot = -1, .name = "Lab" };
    CHECK(drawn("[Esc: refuse]") && tap_hit(HIT_ESC, 1) >= 0 && !strcmp(request(sv[1]), "pair decline"));
    setup.trust = (struct extdisplay_trust){ .slot = -1 };

    /* Quit confirmation by tap: Quit -> No stays, Quit -> Yes returns ACT_QUIT. */
    CHECK(drawn("[Ctrl+Q: quit]") && tap_hit(HIT_QUIT, 1) == ACT_NONE && quit_viewer != NULL);
    CHECK(drawn("[Y: yes]") && also("[N: no]") && !outside);
    CHECK(tap_hit(HIT_NO, 1) == ACT_NONE && quit_viewer == NULL);
    CHECK(drawn("[Ctrl+Q: quit]") && tap_hit(HIT_QUIT, 1) == ACT_NONE && quit_viewer != NULL);
    CHECK(drawn("[Y: yes]") && tap_hit(HIT_YES, 1) == ACT_QUIT && quit_viewer == NULL);

    /* Unpaired cable host in Send screen: tapping Remember and Confirm works without a keyboard. */
    CHECK(broker_says(sv[1], "viewer-ended 2 peer-closed") == BROKER_REDRAW);
    close(host);
    CHECK(left(&sending.views, 0));
    notice = (struct session_notice){0};
    setup.cable_ready = 1;
    CHECK(broker_says(sv[1], "candidate 3 cable session") == BROKER_REDRAW);
    selected_host = 3;
    CHECK(drawn("[R: remember]") && !outside);
    CHECK(tap_hit(HIT_REMEMBER, 1) >= 0 && !strcmp(request(sv[1]), "remember 3"));
    setup.trust = (struct extdisplay_trust){ .kind = TRUST_CABLE, .state = TRUST_CONFIRM, .slot = 3, .name = "Mac" };
    CHECK(drawn("[Enter: remember]") && also("[Esc: don't]") && !outside);
    CHECK(tap_hit(HIT_ENTER, 1) >= 0 && !strcmp(request(sv[1]), "remember accept 3"));
    setup.trust = (struct extdisplay_trust){ .slot = -1 };

    extdisplay_views_close(&sending.views);
    free(auto_state.excluded);
    auto_state.excluded = NULL;
    way = ways;
    keyboards = 1;
    screen_height = 40;
    screen_width = 120;
    close(sv[0]);
    close(sv[1]);
}

int main(int argc, char **argv)
{
    if (argc == 7 && !strcmp(argv[1], "--stream")) return engine(argv);
    setenv("XDG_RUNTIME_DIR", "/fixture/run", 1);
    unsetenv("LOCACHY_CONTROL");
    unsetenv("LOCACHY_SESSION_FD");
    signal(SIGPIPE, SIG_IGN);
    engines();
    frontend();
    back_from_home();
    panel();
    tablet_touch();
    refresh_rate();
    printf("%s: this screen on paired computers: engines, the setup screen's option, the panel of --send, tablet touch, the hello's refresh rate\n",
           failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
