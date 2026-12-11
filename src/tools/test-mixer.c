/*
 * Regression tests for mixer (src/progs/mixer.c):
 *   Part 1: Pure cubic volume math, channel scaling, and L->R stereo test synthesizer.
 *   Part 2: Hermetic ui_app TUI, keyboard/pointer interaction, badges, routing,
 *           profiles, key contract, reconnect, and zero-wakeup assertions over fake ops.
 *   Part 3: Live private PipeWire daemon integration test using real pw_ops.
 *
 *   test-mixer [FIXTURE_DIR]
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define main mixer_main
#include "../progs/mixer.c"
#include "i18n-stub.h"
#undef main

/* --- Screen, keyboard, pointer, clipboard, and TTY stubs --- */

#define COLS 120
#define ROWS 32

struct test_cell {
    char utf8[8];
    uint32_t fg, bg;
};

static struct test_cell grid[ROWS][COLS], shown[ROWS][COLS];
static const int *script;
static int step, mods;
static struct pointer_event mouse;

#define KEY(k, m) (-1000000 - ((m) << 16) - (k))
#define CTRL_Q KEY('q' & 0x1F, KEYS_CTRL)

uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
void screen_cursor(int shape) { (void)shape; }
void key_close_kept(void) {}
const char *keys_text(void) { return NULL; }
int clipboard_get(int primary, int *fd, size_t *size) { (void)primary; (void)fd; (void)size; return -1; }
int clipboard_set(int primary, const void *text, size_t size) { (void)primary; (void)text; (void)size; return -1; }
const char *clipboard_error(int status) { (void)status; return "unavailable"; }
void tty_backend_maybe_sudo(int argc, char **argv) { (void)argc; (void)argv; }
void say(const char *fmt, ...) { (void)fmt; }
int screen_open(const char *font) { (void)font; return 1; }
int keys_open(void) { return 1; }
int screen_cols(void) { return COLS; }
int screen_rows(void) { return ROWS; }
int screen_char_cells(uint32_t cp) { return base_unicode_char_cells(cp); }
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
const struct pointer_event *pointer_last(void) { return &mouse; }
int keys_modifiers(void) { return mods; }

void screen_fill(int col, int row, int cols, int rows, uint32_t rgb)
{
    for (int r = row; r < row + rows && r < ROWS; r++) {
        if (r < 0) continue;
        for (int c = col; c < col + cols && c < COLS; c++) {
            if (c < 0) continue;
            grid[r][c].utf8[0] = ' ';
            grid[r][c].utf8[1] = '\0';
            grid[r][c].fg = 0;
            grid[r][c].bg = rgb;
        }
    }
}

void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    if (row < 0 || row >= ROWS || !s) return;
    const unsigned char *p = (const unsigned char *)s;
    const unsigned char *end = p + strlen(s);
    int x = col;
    while (p < end && x < COLS) {
        const unsigned char *start = p;
        uint32_t cp = base_utf8_decode(&p, end);
        size_t len = (size_t)(p - start);
        int w = screen_char_cells(cp);
        if (w <= 0) w = 1;
        if (x >= 0) {
            if (len >= sizeof grid[row][x].utf8) len = sizeof grid[row][x].utf8 - 1;
            memcpy(grid[row][x].utf8, start, len);
            grid[row][x].utf8[len] = '\0';
            grid[row][x].fg = fg;
            grid[row][x].bg = bg;
            for (int k = 1; k < w && x + k < COLS; k++) {
                grid[row][x + k].utf8[0] = '\0';
                grid[row][x + k].fg = fg;
                grid[row][x + k].bg = bg;
            }
        }
        x += w;
    }
}

void screen_flush(void)
{
    memcpy(shown, grid, sizeof grid);
}

int key_poll_timeout(int fd, int timeout)
{
    (void)fd;
    (void)timeout;
    mods = 0;
    if (!script) {
        mods = KEYS_CTRL;
        return 'q' & 0x1F;
    }
    int k = script[step];
    if (k == 0) {
        mods = KEYS_CTRL;
        return 'q' & 0x1F;
    }
    step++;
    if (k == -1) return 0;
    if (k <= -1000000) {
        k = -1000000 - k;
        mods = k >> 16;
        return k & 0xFFFF;
    }
    return k;
}

int key_get(void) { return key_poll_timeout(-1, -1); }

int key_poll_many(struct pollfd *extra, size_t count, int timeout)
{
    for (size_t i = 0; i < count; i++) extra[i].revents = 0;
    return key_poll_timeout(-1, timeout);
}

/* --- Screen inspection and cleanup helpers --- */

static pid_t live_pw_pid = -1;
static char live_pw_tmp[64];

static void dump_pw_log(void)
{
    if (!live_pw_tmp[0]) return;
    char logpath[160];
    snprintf(logpath, sizeof logpath, "%s/pw.log", live_pw_tmp);
    FILE *f = fopen(logpath, "r");
    if (!f) return;
    fprintf(stderr, "--- pipewire log (%s) ---\n", logpath);
    char buf[512];
    size_t nr;
    while ((nr = fread(buf, 1, sizeof buf, f)) > 0) {
        if (fwrite(buf, 1, nr, stderr) != nr) break;
    }
    fprintf(stderr, "\n--- end pipewire log ---\n");
    fclose(f);
}

static void cleanup_live_pw(void)
{
    if (live_pw_pid > 0) {
        kill(live_pw_pid, SIGTERM);
        int st = 0, reaped = 0;
        for (int i = 0; i < 100; i++) {
            pid_t w = waitpid(live_pw_pid, &st, WNOHANG);
            if (w == live_pw_pid || (w < 0 && errno == ECHILD)) { reaped = 1; break; }
            usleep(10000);
        }
        if (!reaped) {
            kill(live_pw_pid, SIGKILL);
            (void)waitpid(live_pw_pid, &st, 0);
        }
        live_pw_pid = -1;
    }
    if (live_pw_tmp[0]) {
        (void)base_remove_tree(live_pw_tmp);
        live_pw_tmp[0] = '\0';
    }
}

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL test-mixer:%d: %s\n", __LINE__, #expr); \
        dump_pw_log(); \
        cleanup_live_pw(); \
        _exit(1); \
    } \
} while (0)

static void row_text(int row, char *out, size_t size)
{
    size_t pos = 0;
    if (!size) return;
    if (row < 0 || row >= ROWS) { out[0] = '\0'; return; }
    for (int c = 0; c < COLS && pos + 1 < size; c++) {
        const char *u = shown[row][c].utf8;
        size_t len = u[0] ? strlen(u) : 0;
        if (pos + len >= size) break;
        if (len) { memcpy(out + pos, u, len); pos += len; }
    }
    out[pos] = '\0';
}

static int shown_row_contains(int row, const char *needle)
{
    char line[COLS * 4 + 1];
    row_text(row, line, sizeof line);
    return strstr(line, needle) != NULL;
}

static int shown_contains(const char *needle)
{
    for (int r = 0; r < ROWS; r++) {
        if (shown_row_contains(r, needle)) return 1;
    }
    return 0;
}

static int find_hit_span(int row, int hit_id, int *col0, int *col1)
{
    int first = -1, last = -1;
    for (int c = 0; c < COLS; c++) {
        if (ui_hit_at(c, row) == hit_id) {
            if (first < 0) first = c;
            last = c;
        }
    }
    if (first < 0) return 0;
    *col0 = first;
    *col1 = last;
    return 1;
}

/* --- Part 1: Pure cubic volume math & L->R stereo synthesizer --- */

static void test_part1_math_and_synth(void)
{
    static const int pcts[] = { 0, 1, 10, 25, 50, 75, 100, 125, 150 };
    for (size_t i = 0; i < sizeof pcts / sizeof pcts[0]; i++) {
        float lin = pct_to_linear(pcts[i]);
        CHECK(linear_to_pct(lin) == pcts[i]);
    }
    CHECK(linear_to_pct(-1.0f) == 0);
    CHECK(linear_to_pct(10.0f) == 150);
    CHECK(pct_to_linear(-10) == 0.0f);
    CHECK(pct_to_linear(200) == pct_to_linear(150));

    float stereo[2] = { 0.5f, 0.25f };
    scale_channel_vols(stereo, 2, 1.0f);
    CHECK(fabsf(stereo[0] - 1.0f) < 1e-6f);
    CHECK(fabsf(stereo[1] - 0.5f) < 1e-6f);

    float muted[2] = { 0.0f, 0.0f };
    scale_channel_vols(muted, 2, 0.5f);
    CHECK(fabsf(muted[0] - 0.5f) < 1e-6f);
    CHECK(fabsf(muted[1] - 0.5f) < 1e-6f);

    struct mixer_test t = { .stage = TEST_LEFT, .sample_rate = 48000u };
    float buf[512 * 2];
    float left_peak = 0.0f, right_peak = 0.0f;
    int saw_left = 0, saw_gap = 0, saw_right = 0, ret = 1;

    for (int chunk = 0; chunk < 200; chunk++) {
        uint64_t base = t.frames_done;
        ret = mixer_test_fill_frames(&t, buf, 512);
        for (uint32_t i = 0; i < 512; i++) {
            uint64_t pos = base + i;
            float fl = buf[2 * i], fr = buf[2 * i + 1];
            if (pos == 0) CHECK(fabsf(fl) < 1e-5f);
            if (pos < 26400u) {
                CHECK(fr == 0.0f);
                if (fabsf(fl) > left_peak) left_peak = fabsf(fl);
            } else if (pos < 33600u) {
                CHECK(fl == 0.0f && fr == 0.0f);
            } else if (pos < 60000u) {
                CHECK(fl == 0.0f);
                if (fabsf(fr) > right_peak) right_peak = fabsf(fr);
            } else {
                CHECK(fl == 0.0f && fr == 0.0f);
            }
        }
        if (base + 512u <= 26400u) { CHECK(t.stage == TEST_LEFT && ret == 1); saw_left = 1; }
        else if (base >= 26400u && base + 512u <= 33600u) { CHECK(t.stage == TEST_GAP && ret == 1); saw_gap = 1; }
        else if (base >= 33600u && base + 512u < 60000u) { CHECK(t.stage == TEST_RIGHT && ret == 1); saw_right = 1; }
        if (ret == 0) break;
    }

    CHECK(ret == 0 && t.stage == TEST_IDLE && t.frames_done == 60000u);
    CHECK(saw_left && saw_gap && saw_right);
    CHECK(left_peak >= 0.20f && left_peak <= 0.23f);
    CHECK(right_peak >= 0.20f && right_peak <= 0.23f);
    puts("PASS mixer: cubic volume round-trip, channel scaling, and L->R stereo synthesizer");
}

/* --- Part 2: Fake PipeWire backend & hermetic ui_app tests --- */

static int fake_pfd[2] = { -1, -1 };
static int fake_connect_fail;
static int fake_connect_calls, fake_disconnect_calls, fake_iterate_calls;
static int fake_set_prop_calls, fake_set_default_calls, fake_set_route_calls, fake_set_profile_calls;
static int fake_test_start_calls, fake_test_stop_calls;
static int fake_monitor_start_calls, fake_monitor_stop_calls;
static uint32_t last_prop_node, last_route_stream, last_profile_dev, last_test_sink_id, last_mon_node_id;
static int last_prop_is_mute, last_prop_val, last_mon_capture_sink, last_mon_passive;
static enum mixer_node_kind last_def_kind;
static int32_t last_profile_idx;
static char last_def_name[128], last_route_target[128], last_test_sink_name[128];

static void reset_fake_counters(void)
{
    fake_connect_calls = fake_disconnect_calls = fake_iterate_calls = 0;
    fake_set_prop_calls = fake_set_default_calls = fake_set_route_calls = fake_set_profile_calls = 0;
    fake_test_start_calls = fake_test_stop_calls = 0;
    fake_monitor_start_calls = fake_monitor_stop_calls = 0;
    last_prop_node = last_route_stream = last_profile_dev = last_test_sink_id = last_mon_node_id = 0;
    last_prop_is_mute = last_prop_val = last_mon_capture_sink = last_mon_passive = 0;
    last_def_kind = NODE_NONE;
    last_profile_idx = -1;
    last_def_name[0] = last_route_target[0] = last_test_sink_name[0] = '\0';
}

static void populate_fake_graph(void)
{
    memset(nodes, 0, sizeof nodes);
    memset(devices, 0, sizeof devices);
    memset(links, 0, sizeof links);
    memset(meta_targets, 0, sizeof meta_targets);
    nnodes = ndevices = nlinks = nmeta_targets = 0;
    def_audio_sink[0] = def_cfg_sink[0] = def_audio_source[0] = def_cfg_source[0] = '\0';

    struct mixer_device *d = &devices[ndevices++];
    *d = (struct mixer_device){ .id = 10, .active_profile = 0, .nprofiles = 3, .nroutes = 1 };
    base_copy_z(d->name, sizeof d->name, "alsa_card.pci");
    base_copy_z(d->label, sizeof d->label, "Built-in Audio");
    d->profiles[0] = (struct mixer_profile){ .index = 0, .priority = 100, .available = 2 };
    base_copy_z(d->profiles[0].name, sizeof d->profiles[0].name, "output:analog-stereo+input:analog-stereo");
    base_copy_z(d->profiles[0].desc, sizeof d->profiles[0].desc, "Analog Stereo Duplex");
    d->profiles[1] = (struct mixer_profile){ .index = 1, .priority = 50, .available = 2 };
    base_copy_z(d->profiles[1].name, sizeof d->profiles[1].name, "output:hdmi-stereo");
    base_copy_z(d->profiles[1].desc, sizeof d->profiles[1].desc, "HDMI Stereo");
    d->profiles[2] = (struct mixer_profile){ .index = 2, .priority = 10, .available = 1 };
    base_copy_z(d->profiles[2].name, sizeof d->profiles[2].name, "output:unavail");
    base_copy_z(d->profiles[2].desc, sizeof d->profiles[2].desc, "Unavailable Profile");

    float v75 = pct_to_linear(75);
    d->routes[0] = (struct mixer_route){
        .index = 0, .device = 0, .direction = MIXER_DIR_OUTPUT,
        .has_props = 1, .muted = 0, .n_channels = 2,
        .ch_vols = { v75, v75 }, .volume = v75,
    };
    base_copy_z(d->routes[0].desc, sizeof d->routes[0].desc, "Headphones");

    struct mixer_node *n;
    n = &nodes[nnodes++];
    *n = (struct mixer_node){
        .id = 101, .serial = 101, .device_id = 10, .card_profile_device = 0,
        .kind = NODE_SINK, .state = STATE_IDLE, .volume = 1.0f,
    };
    base_copy_z(n->name, sizeof n->name, "builtin-speakers");
    base_copy_z(n->label, sizeof n->label, "Built-in Speakers");

    float v50 = pct_to_linear(50);
    n = &nodes[nnodes++];
    *n = (struct mixer_node){
        .id = 102, .serial = 102, .card_profile_device = -1,
        .kind = NODE_SINK, .state = STATE_SUSPENDED, .has_props = 1,
        .n_channels = 2, .ch_vols = { v50, v50 }, .volume = v50,
    };
    base_copy_z(n->name, sizeof n->name, "usb-headphones");
    base_copy_z(n->label, sizeof n->label, "USB Headphones");

    float v60 = pct_to_linear(60);
    n = &nodes[nnodes++];
    *n = (struct mixer_node){
        .id = 201, .serial = 201, .card_profile_device = -1,
        .kind = NODE_SOURCE, .state = STATE_IDLE, .has_props = 1,
        .n_channels = 1, .ch_vols = { v60 }, .volume = v60,
    };
    base_copy_z(n->name, sizeof n->name, "builtin-mic");
    base_copy_z(n->label, sizeof n->label, "Built-in Mic");

    float v80 = pct_to_linear(80);
    n = &nodes[nnodes++];
    *n = (struct mixer_node){
        .id = 202, .serial = 202, .card_profile_device = -1,
        .kind = NODE_SOURCE, .state = STATE_SUSPENDED, .has_props = 1,
        .n_channels = 1, .ch_vols = { v80 }, .volume = v80,
    };
    base_copy_z(n->name, sizeof n->name, "usb-mic");
    base_copy_z(n->label, sizeof n->label, "USB Mic");

    float v100 = pct_to_linear(100);
    n = &nodes[nnodes++];
    *n = (struct mixer_node){
        .id = 301, .serial = 301, .card_profile_device = -1,
        .kind = NODE_PLAYBACK, .state = STATE_RUNNING, .has_props = 1,
        .n_channels = 2, .ch_vols = { v100, v100 }, .volume = v100,
    };
    base_copy_z(n->name, sizeof n->name, "music-stream");
    base_copy_z(n->label, sizeof n->label, "Music Player");

    float v90 = pct_to_linear(90);
    n = &nodes[nnodes++];
    *n = (struct mixer_node){
        .id = 401, .serial = 401, .card_profile_device = -1,
        .kind = NODE_RECORDING, .state = STATE_IDLE, .has_props = 1,
        .n_channels = 1, .ch_vols = { v90 }, .volume = v90,
    };
    base_copy_z(n->name, sizeof n->name, "voice-rec");
    base_copy_z(n->label, sizeof n->label, "Voice Recorder");

    links[nlinks++] = (struct mixer_link){ .id = 501, .out_node = 301, .in_node = 101 };
    links[nlinks++] = (struct mixer_link){ .id = 502, .out_node = 201, .in_node = 401 };

    base_copy_z(def_audio_sink, sizeof def_audio_sink, "builtin-speakers");
    base_copy_z(def_audio_source, sizeof def_audio_source, "builtin-mic");
}

static int fake_connect(void)
{
    fake_connect_calls++;
    conn_err[0] = '\0';
    if (fake_connect_fail) {
        nnodes = ndevices = nlinks = nmeta_targets = connected = 0;
        base_copy_z(conn_err, sizeof conn_err, "mock daemon down");
        return -1;
    }
    populate_fake_graph();
    connected = 1;
    graph_dirty = 1;
    return 0;
}

static void fake_disconnect(void)
{
    fake_disconnect_calls++;
    connected = 0;
    nnodes = ndevices = nlinks = nmeta_targets = 0;
    mon_node_id = 0;
    mon_is_mic_test = 0;
    def_audio_sink[0] = def_cfg_sink[0] = def_audio_source[0] = def_cfg_source[0] = '\0';
}

static int fake_poll_fd(void) { return connected ? fake_pfd[0] : -1; }
static void fake_iterate(void) { fake_iterate_calls++; }

static int fake_set_prop(uint32_t node_id, int is_mute, int val)
{
    fake_set_prop_calls++;
    last_prop_node = node_id;
    last_prop_is_mute = is_mute;
    last_prop_val = val;
    return 0;
}

static int fake_set_default(enum mixer_node_kind kind, const char *node_name)
{
    fake_set_default_calls++;
    last_def_kind = kind;
    base_copy_z(last_def_name, sizeof last_def_name, node_name ? node_name : "");
    if (kind == NODE_SINK) {
        base_copy_z(def_audio_sink, sizeof def_audio_sink, node_name ? node_name : "");
        base_copy_z(def_cfg_sink, sizeof def_cfg_sink, node_name ? node_name : "");
    } else if (kind == NODE_SOURCE) {
        base_copy_z(def_audio_source, sizeof def_audio_source, node_name ? node_name : "");
        base_copy_z(def_cfg_source, sizeof def_cfg_source, node_name ? node_name : "");
    }
    return 0;
}

static int fake_set_route(uint32_t stream_id, const char *target)
{
    fake_set_route_calls++;
    last_route_stream = stream_id;
    base_copy_z(last_route_target, sizeof last_route_target, target ? target : "");
    return 0;
}

static int fake_set_profile(uint32_t dev_id, int32_t profile_idx)
{
    fake_set_profile_calls++;
    last_profile_dev = dev_id;
    last_profile_idx = profile_idx;
    return 0;
}

static int fake_stream_start(int is_monitor, uint32_t node_id, const char *node_name, int capture_sink, int passive)
{
    if (is_monitor) {
        (void)node_name;
        fake_monitor_start_calls++;
        last_mon_node_id = node_id;
        last_mon_capture_sink = capture_sink;
        last_mon_passive = passive;
    } else {
        fake_test_start_calls++;
        last_test_sink_id = node_id;
        base_copy_z(last_test_sink_name, sizeof last_test_sink_name, node_name ? node_name : "");
    }
    return 0;
}

static void fake_stream_stop(int is_monitor)
{
    if (is_monitor) fake_monitor_stop_calls++;
    else fake_test_stop_calls++;
}

static const struct mixer_ops fake_ops = {
    fake_connect, fake_disconnect, fake_poll_fd, fake_iterate,
    fake_set_prop, fake_set_default, fake_set_route, fake_set_profile,
    fake_stream_start, fake_stream_stop,
};

static void reset_ui_state(void)
{
    cur_tab = TAB_OUTPUTS;
    memset(tab_sel, 0, sizeof tab_sel);
    memset(tab_top, 0, sizeof tab_top);
    memset(tab_sel_id, 0, sizeof tab_sel_id);
    test_state = (struct mixer_test){0};
    test_done_pending = mon_is_mic_test = mic_test_active = 0;
    mon_node_id = mic_test_id = 0;
    test_started_ms = mic_test_until_ms = last_tick_ms = 0;
    mon_peak = 0.0f;
    test_err[0] = '\0';
    drag_row = -1;
    quit_asked = 0;
    notice[0] = '\0';
    notice_role = THEME_ACCENT_TEXT;
    conn_err[0] = '\0';
    mixer_app = (struct ui_app){
        .bar_title = _("mixer"), .tab_count = NTABS, .tab_label = tab_label_cb,
        .header_rows = 2, .draw_header = draw_header_cb, .draw_row = draw_row_cb,
        .wheel_moves_sel = 1, .focus = UI_FOCUS_LIST, .timeout_ms = -1,
        .on_tick = mixer_on_tick, .on_wake = mixer_on_wake, .on_input = mixer_on_input,
        .on_event = mixer_on_event, .on_help = help_cb, .on_quit = mixer_quit,
    };
}

static void test_part2_hermetic_ui(void)
{
    CHECK(pipe(fake_pfd) == 0);
    ops = &fake_ops;
    fake_connect_fail = 0;
    reset_fake_counters();
    reset_ui_state();

    CHECK(ops->connect() == 0);
    sync_app(&mixer_app);
    ui_app_draw(&mixer_app);

    /* 1. Idle zero wakeups */
    CHECK(mixer_app.timeout_ms == -1);
    CHECK(mixer_app.nextra_fds == 1);
    CHECK(mixer_app.extra_fds == &pw_pfd && pw_pfd.fd == fake_pfd[0]);

    /* 2. Default badge & summary header */
    int hdr = mixer_app.layout.header.row;
    int r0 = mixer_app.layout.body.row;
    int r1 = r0 + 1;
    CHECK(shown_row_contains(hdr, "Default out: Built-in Speakers (Headphones) [75%]"));
    CHECK(shown_row_contains(hdr, "Default in: Built-in Mic [60%]"));
    CHECK(shown_row_contains(r0, "[DEFAULT]"));
    CHECK(shown_row_contains(r0, "Built-in Speakers (Headphones)"));
    CHECK(shown_row_contains(r0, "[ 75%]"));
    CHECK(shown[r0][3].fg == ON_ACCENT && shown[r0][3].bg == ACCENT);
    CHECK(!shown_row_contains(r1, "[DEFAULT]"));
    CHECK(shown_row_contains(r1, "USB Headphones"));
    CHECK(shown_row_contains(r1, "[ 50%]"));

    /* 3. Cursor != default; Enter moves default sink */
    CHECK(ui_app_step(&mixer_app, K_DOWN, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(tab_sel[TAB_OUTPUTS] == 1);
    CHECK(shown_row_contains(r0, "[DEFAULT]") && !shown_row_contains(r1, "[DEFAULT]"));
    CHECK(shown_row_contains(r1, "\xe2\x96\xb8") && !shown_row_contains(r0, "\xe2\x96\xb8"));

    CHECK(ui_app_step(&mixer_app, '\n', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_set_default_calls == 1);
    CHECK(last_def_kind == NODE_SINK && strcmp(last_def_name, "usb-headphones") == 0);
    CHECK(!shown_row_contains(r0, "[DEFAULT]") && shown_row_contains(r1, "[DEFAULT]"));
    CHECK(shown_row_contains(hdr, "Default out: USB Headphones [50%]"));
    puts("PASS mixer: idle zero-wakeup, default badge separation, summary header, and default sink switch");

    /* 4. Volume & mute via keyboard */
    CHECK(ui_app_step(&mixer_app, K_RIGHT, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_node == 102 && last_prop_is_mute == 0 && last_prop_val == 55);
    CHECK(node_volume_pct(find_node(102)) == 55 && shown_row_contains(r1, "[ 55%]"));

    CHECK(ui_app_step(&mixer_app, K_RIGHT, KEYS_SHIFT) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_val == 56 && node_volume_pct(find_node(102)) == 56 && shown_row_contains(r1, "[ 56%]"));

    CHECK(ui_app_step(&mixer_app, K_LEFT, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_val == 51 && node_volume_pct(find_node(102)) == 51 && shown_row_contains(r1, "[ 51%]"));

    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_is_mute == 1 && last_prop_val == 1);
    CHECK(node_is_muted(find_node(102)) == 1 && shown_row_contains(r1, "[MUTE]"));

    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_is_mute == 1 && last_prop_val == 0);
    CHECK(node_is_muted(find_node(102)) == 0 && shown_row_contains(r1, "[ 51%]"));

    /* 5. Pointer mute click & bar press/drag/release */
    int mute_c0 = -1, mute_c1 = -1, bar_c0 = -1, bar_c1 = -1;
    CHECK(find_hit_span(r1, HIT_MUTE + 1, &mute_c0, &mute_c1));
    CHECK(find_hit_span(r1, HIT_BAR + 1, &bar_c0, &bar_c1) && bar_c1 > bar_c0);
    CHECK(shown[r1][mute_c0].fg == FG);

    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 1, .clicks = 1, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(node_is_muted(find_node(102)) == 1 && shown_row_contains(r1, "[MUTE]"));
    CHECK(shown[r1][mute_c0].fg == ERROR);
    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 0, .buttons = 0 };
    (void)ui_app_step(&mixer_app, K_POINTER, 0);

    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 1, .clicks = 1, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(node_is_muted(find_node(102)) == 0);
    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 0, .buttons = 0 };
    (void)ui_app_step(&mixer_app, K_POINTER, 0);

    mouse = (struct pointer_event){ .col = bar_c0, .row = r1, .button = BTN_LEFT, .pressed = 1, .clicks = 1, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(drag_row == 1 && node_volume_pct(find_node(102)) == 0);

    mouse = (struct pointer_event){ .col = bar_c1, .row = r1, .button = 0, .pressed = 0, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(drag_row == 1 && node_volume_pct(find_node(102)) == 150);

    int bar_mid = (bar_c0 + bar_c1) / 2;
    mouse = (struct pointer_event){ .col = bar_mid, .row = r1, .button = 0, .pressed = 0, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    int mid_pct = node_volume_pct(find_node(102));
    CHECK(mid_pct >= 65 && mid_pct <= 85);

    mouse = (struct pointer_event){ .col = bar_mid, .row = r1, .button = BTN_LEFT, .pressed = 0, .buttons = 0 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    CHECK(drag_row == -1);

    mouse = (struct pointer_event){ .col = bar_c0, .row = r1, .button = 0, .pressed = 0, .buttons = 0 };
    (void)ui_app_step(&mixer_app, K_POINTER, 0);
    CHECK(node_volume_pct(find_node(102)) == mid_pct);
    puts("PASS mixer: keyboard volume/mute steps and pointer bar drag/mute click");

    /* 6. L->R speaker test on Outputs (unmuted, stage advance, Esc stops, muted warning) */
    CHECK(ui_app_step(&mixer_app, 't', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_test_start_calls == 1 && last_test_sink_id == 102 && strcmp(last_test_sink_name, "usb-headphones") == 0);
    CHECK(test_state.stage == TEST_LEFT && mixer_app.timeout_ms == 50);
    CHECK(shown_contains("Testing Left channel") && !shown_contains("(muted"));

    test_state.stage = TEST_RIGHT;
    test_state.frames_done = 40000u;
    CHECK(mixer_on_tick(&mixer_app, NULL) == UI_APP_CONT);
    ui_app_draw(&mixer_app);
    CHECK(shown_contains("Testing Right channel"));

    int stop_before = fake_test_stop_calls;
    CHECK(ui_app_step(&mixer_app, 27, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_test_stop_calls > stop_before && test_state.stage == TEST_IDLE && mixer_app.timeout_ms == -1);

    /* Testing a muted sink displays "(muted" warning in notice */
    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    CHECK(node_is_muted(find_node(102)) == 1);
    CHECK(ui_app_step(&mixer_app, 't', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(shown_contains("Testing Left channel") && shown_contains("(muted"));
    CHECK(ui_app_step(&mixer_app, 27, 0) == UI_APP_REDRAW);
    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    puts("PASS mixer: L->R speaker test stages, muted warning, and Esc cancel without quit");

    /* 7. Inputs tab, default input, and live mic check */
    CHECK(ui_app_step(&mixer_app, '2', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(cur_tab == TAB_INPUTS);
    CHECK(shown_row_contains(r0, "[DEFAULT]") && shown_row_contains(r0, "Built-in Mic"));
    CHECK(!shown_row_contains(r1, "[DEFAULT]") && shown_row_contains(r1, "USB Mic"));

    CHECK(ui_app_step(&mixer_app, K_DOWN, 0) == UI_APP_REDRAW);
    CHECK(ui_app_step(&mixer_app, '\n', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_def_kind == NODE_SOURCE && strcmp(last_def_name, "usb-mic") == 0);
    CHECK(shown_row_contains(r1, "[DEFAULT]") && shown_row_contains(hdr, "Default in: USB Mic [80%]"));

    int mon_before = fake_monitor_start_calls;
    CHECK(ui_app_step(&mixer_app, 't', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(mic_test_active == 1 && fake_monitor_start_calls == mon_before + 1);
    CHECK(last_mon_node_id == 202 && last_mon_capture_sink == 0 && last_mon_passive == 0);
    CHECK(mixer_app.timeout_ms == 50 && shown_contains("Listening to"));

    int mon_stop_before = fake_monitor_stop_calls;
    CHECK(ui_app_step(&mixer_app, 27, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(mic_test_active == 0 && fake_monitor_stop_calls > mon_stop_before && mixer_app.timeout_ms == -1);
    puts("PASS mixer: Inputs tab default selection and live microphone level check");

    /* 8. Playback tab & order-independent metadata target */
    CHECK(ui_app_step(&mixer_app, '3', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(cur_tab == TAB_PLAYBACK);
    CHECK(shown_row_contains(r0, "Music Player"));
    CHECK(shown_row_contains(r0, "\xe2\x86\x92 Built-in Speakers"));

    /* Metadata arrives before node 302 exists */
    set_meta_target(302, "usb-headphones");
    struct mixer_node *late = &nodes[nnodes++];
    *late = (struct mixer_node){
        .id = 302, .serial = 302, .card_profile_device = -1,
        .kind = NODE_PLAYBACK, .state = STATE_IDLE, .has_props = 1,
        .n_channels = 2, .ch_vols = { 1.0f, 1.0f }, .volume = 1.0f,
    };
    base_copy_z(late->name, sizeof late->name, "browser-stream");
    base_copy_z(late->label, sizeof late->label, "Browser Audio");
    sync_app(&mixer_app);
    ui_app_draw(&mixer_app);
    CHECK(resolve_stream_target(find_node(302), NULL, 0) == find_node(102));
    CHECK(shown_row_contains(r1, "Browser Audio") && shown_row_contains(r1, "\xe2\x86\x92 USB Headphones"));
    puts("PASS mixer: Playback routing display and order-independent metadata target");

    /* 9. Profiles tab skips unavailable profiles */
    CHECK(ui_app_step(&mixer_app, '5', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(cur_tab == TAB_PROFILES);
    CHECK(shown_row_contains(r0, "Built-in Audio") && shown_row_contains(r0, "[Analog Stereo Duplex]"));

    CHECK(ui_app_step(&mixer_app, K_RIGHT, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_set_profile_calls == 1 && last_profile_dev == 10 && last_profile_idx == 1);
    CHECK(shown_row_contains(r0, "[HDMI Stereo]"));

    /* Next K_RIGHT must skip unavailable profile 2 and wrap to 0 */
    CHECK(ui_app_step(&mixer_app, K_RIGHT, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_set_profile_calls == 2 && last_profile_dev == 10 && last_profile_idx == 0);
    CHECK(shown_row_contains(r0, "[Analog Stereo Duplex]"));

    /* K_LEFT from 0 must skip unavailable profile 2 and land on 1 */
    CHECK(ui_app_step(&mixer_app, K_LEFT, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_set_profile_calls == 3 && last_profile_dev == 10 && last_profile_idx == 1);
    CHECK(shown_row_contains(r0, "[HDMI Stereo]"));
    puts("PASS mixer: Profiles tab cycles available profiles and skips unavailable ones");

    /* 10. Key contract: q and Esc never quit; Ctrl+Q quits and stops test/monitor */
    CHECK(ui_app_step(&mixer_app, '1', 0) == UI_APP_REDRAW);
    CHECK(ui_app_step(&mixer_app, 'q', 0) == UI_APP_CONT);
    CHECK(ui_app_step(&mixer_app, 27, 0) == UI_APP_CONT);

    CHECK(ui_app_step(&mixer_app, 't', 0) == UI_APP_REDRAW);
    int ts_before = fake_test_stop_calls, ms_before = fake_monitor_stop_calls;
    CHECK(ui_app_step(&mixer_app, 'q' & 0x1F, KEYS_CTRL) == UI_APP_QUIT);
    CHECK(fake_test_stop_calls > ts_before && fake_monitor_stop_calls > ms_before);
    CHECK(test_state.stage == TEST_IDLE);

    /* Full scripted mixer_main() run with Ctrl+Q */
    reset_fake_counters();
    reset_ui_state();
    static char *mixer_argv[] = { "mixer", NULL };
    script = (const int[]){ K_DOWN, '\n', K_RIGHT, 'q', 27, CTRL_Q, 0 };
    step = 0;
    CHECK(mixer_main(1, mixer_argv) == 0 && step == 6);
    CHECK(fake_connect_calls == 1 && fake_disconnect_calls == 1);
    CHECK(last_def_kind == NODE_SINK && strcmp(last_def_name, "usb-headphones") == 0);
    CHECK(last_prop_node == 102 && last_prop_val == 55);
    puts("PASS mixer: key contract (q/Esc stay, Ctrl+Q quits and cleans up) and full mixer_main run");

    /* 11. Disconnected state and 'r' reconnect */
    reset_fake_counters();
    reset_ui_state();
    fake_connect_fail = 1;
    CHECK(ops->connect() < 0);
    sync_app(&mixer_app);
    ui_app_draw(&mixer_app);
    CHECK(!connected && mixer_app.nextra_fds == 0 && mixer_app.timeout_ms == -1);
    CHECK(shown_row_contains(mixer_app.layout.header.row, "Audio service unavailable"));

    fake_connect_fail = 0;
    int conn_before = fake_connect_calls;
    CHECK(ui_app_step(&mixer_app, 'r', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_connect_calls == conn_before + 1 && connected);
    CHECK(shown_row_contains(mixer_app.layout.header.row, "Default out: Built-in Speakers"));
    CHECK(shown_contains("Connected to audio service."));
    puts("PASS mixer: disconnected banner and 'r' reconnect recovery");

    ops->disconnect();
    close(fake_pfd[0]);
    close(fake_pfd[1]);
    fake_pfd[0] = fake_pfd[1] = -1;
}

/* --- Part 3: Live private PipeWire daemon integration test (real pw_ops) --- */

static int pw_pump_until(int timeout_ms, int (*pred)(void))
{
    int64_t deadline = base_monotonic_ms() + timeout_ms;
    for (;;) {
        pw_iterate();
        if (pred && pred()) return 1;
        int64_t left = deadline - base_monotonic_ms();
        if (left <= 0) return 0;
        int fd = pw_poll_fd();
        if (fd < 0) return 0;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int wait_ms = left > 50 ? 50 : (int)left;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0 && errno != EINTR) return 0;
    }
}

static int pred_initial_graph_ready(void)
{
    const struct mixer_node *sa = find_node_by_ref("test-sink-a", NODE_SINK);
    const struct mixer_node *sb = find_node_by_ref("test-sink-b", NODE_SINK);
    const struct mixer_node *src = find_node_by_ref("test-source-a", NODE_SOURCE);
    return sa && sb && src && sb->has_props &&
           strcmp(effective_default_name(NODE_SINK), "test-sink-a") == 0 &&
           strcmp(effective_default_name(NODE_SOURCE), "test-source-a") == 0;
}

static int pred_default_sink_b(void)
{
    return strcmp(def_cfg_sink, "test-sink-b") == 0;
}

static int pred_sink_b_vol60_muted(void)
{
    const struct mixer_node *sb = find_node_by_ref("test-sink-b", NODE_SINK);
    return sb && node_volume_pct(sb) == 60 && node_is_muted(sb) == 1;
}

static void test_part3_live_pipewire(void)
{
    if (access("/usr/bin/pipewire", X_OK) != 0) {
        puts("SKIP mixer: /usr/bin/pipewire not installed; live PipeWire daemon test skipped");
        return;
    }

    char tmpl[] = "/tmp/pwmix.XXXXXX";
    CHECK(mkdtemp(tmpl) != NULL);
    base_copy_z(live_pw_tmp, sizeof live_pw_tmp, tmpl);

    char run_dir[128], cfg_dir[160], conf_path[192], sock_path[160], log_path[160];
    snprintf(run_dir, sizeof run_dir, "%s/run", live_pw_tmp);
    snprintf(cfg_dir, sizeof cfg_dir, "%s/cfg/pipewire/pipewire.conf.d", live_pw_tmp);
    snprintf(conf_path, sizeof conf_path, "%s/90-test.conf", cfg_dir);
    snprintf(sock_path, sizeof sock_path, "%s/pipewire-0", run_dir);
    snprintf(log_path, sizeof log_path, "%s/pw.log", live_pw_tmp);
    CHECK(strlen(sock_path) < 60);
    CHECK(mkdir(run_dir, 0700) == 0);
    CHECK(base_mkdir_p(cfg_dir, 0755) == 0);

    static const char pw_conf[] =
        "context.objects = [\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = \"test-sink-a\"\n"
        "      node.description = \"Test Speakers\" media.class = \"Audio/Sink\" audio.position = [ FL FR ] } }\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = \"test-sink-b\"\n"
        "      node.description = \"Test Headphones\" media.class = \"Audio/Sink\" audio.position = [ FL FR ] } }\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = \"test-source-a\"\n"
        "      node.description = \"Test Microphone\" media.class = \"Audio/Source/Virtual\" audio.position = [ FL FR ] } }\n"
        "  { factory = metadata args = { metadata.name = default metadata.values = [\n"
        "      { key = default.audio.sink   value = { name = test-sink-a } }\n"
        "      { key = default.audio.source value = { name = test-source-a } }\n"
        "    ] } }\n"
        "]\n";
    FILE *cf = fopen(conf_path, "w");
    CHECK(cf != NULL);
    CHECK(fwrite(pw_conf, 1, sizeof pw_conf - 1, cf) == sizeof pw_conf - 1);
    CHECK(fclose(cf) == 0);

    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDONLY);
        int logfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (devnull >= 0) {
            if (dup2(devnull, STDIN_FILENO) < 0) _exit(126);
            if (devnull > 2) close(devnull);
        }
        if (logfd < 0 || dup2(logfd, STDOUT_FILENO) < 0 || dup2(logfd, STDERR_FILENO) < 0) _exit(126);
        if (logfd > 2) close(logfd);

        char env_pw[160], env_cfg[160], env_xdg[160], env_home[160];
        snprintf(env_pw, sizeof env_pw, "PIPEWIRE_RUNTIME_DIR=%s", run_dir);
        snprintf(env_cfg, sizeof env_cfg, "XDG_CONFIG_HOME=%s/cfg", live_pw_tmp);
        snprintf(env_xdg, sizeof env_xdg, "XDG_RUNTIME_DIR=%s", run_dir);
        snprintf(env_home, sizeof env_home, "HOME=%s", live_pw_tmp);
        char *pw_argv[] = { "/usr/bin/pipewire", NULL };
        char *pw_envp[] = { env_pw, env_cfg, env_xdg, env_home, "LANG=C", "PATH=/usr/bin:/bin", NULL };
        execve("/usr/bin/pipewire", pw_argv, pw_envp);
        _exit(127);
    }
    live_pw_pid = pid;

    int64_t wait_end = base_monotonic_ms() + 5000;
    int sock_ready = 0;
    while (base_monotonic_ms() < wait_end) {
        if (access(sock_path, F_OK) == 0) { sock_ready = 1; break; }
        int st = 0;
        CHECK(waitpid(live_pw_pid, &st, WNOHANG) == 0);
        usleep(20000);
    }
    CHECK(sock_ready);

    CHECK(setenv("PIPEWIRE_RUNTIME_DIR", run_dir, 1) == 0);
    CHECK(setenv("XDG_RUNTIME_DIR", run_dir, 1) == 0);
    unsetenv("PIPEWIRE_REMOTE");
    ops = &pw_ops;
    CHECK(pw_connect() == 0);

    CHECK(pw_pump_until(3000, pred_initial_graph_ready));

    const struct mixer_node *sink_b = find_node_by_ref("test-sink-b", NODE_SINK);
    CHECK(sink_b != NULL);
    uint32_t sink_b_id = sink_b->id;

    CHECK(pw_set_default(NODE_SINK, "test-sink-b") == 0);
    CHECK(pw_pump_until(3000, pred_default_sink_b));

    CHECK(pw_set_prop(sink_b_id, 0, 60) == 0);
    CHECK(pw_set_prop(sink_b_id, 1, 1) == 0);
    CHECK(pw_pump_until(3000, pred_sink_b_vol60_muted));

    test_state = (struct mixer_test){ .stage = TEST_LEFT, .target_id = sink_b_id, .sample_rate = 48000u };
    CHECK(pw_stream_start(0, sink_b_id, "test-sink-b", 0, 0) == 0);
    CHECK(pw_test_stream != NULL);
    (void)pw_pump_until(150, NULL);
    pw_stream_stop(0);
    CHECK(pw_test_stream == NULL);
    CHECK(pw_poll_fd() >= 0);

    pw_disconnect();
    CHECK(pw_poll_fd() < 0 && !connected);
    if (pw_inited) { pw_deinit(); pw_inited = 0; }

    cleanup_live_pw();
    puts("PASS mixer: live PipeWire daemon graph sync, default sink, cubic volume/mute, and pw_stream test");
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup_live_pw);
    if (argc >= 2 && argv[1][0]) CHECK(base_mkdir_p(argv[1], 0755) == 0);

    test_part1_math_and_synth();
    test_part2_hermetic_ui();
    test_part3_live_pipewire();

    puts("PASS test-mixer: all suites passed");
    return 0;
}
