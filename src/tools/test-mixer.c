/*
 * Regression tests for mixer (src/progs/mixer.c) and base/audio.c:
 *   Part 1: Pure cubic volume math, channel scaling, and the L->R stereo test synthesizer.
 *   Part 2: Hermetic ui_app TUI, keyboard/pointer interaction, badges, routing,
 *           profiles, key contract, reconnect, and zero-wakeup assertions over fake ops.
 *   Part 3: Live private PipeWire daemon integration test using the real PipeWire backend,
 *           and (CONFIG_CANBERRA) the libcanberra volume feedback sound through
 *           pipewire-pulse and WirePlumber on that daemon.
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

#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>

#ifdef CONFIG_CANBERRA
#include <pthread.h>
#include <stdatomic.h>
#endif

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
    if (poll(extra, (nfds_t)count, 0) < 0) abort();
    return key_poll_timeout(-1, timeout);
}

/* --- Screen inspection and cleanup helpers --- */

/* The private audio stack of Part 3 in start order: pipewire, then (CONFIG_CANBERRA)
 * wireplumber and pipewire-pulse; each child's output is its log in live_pw_tmp. */
static struct { pid_t pid; const char *log; } live_children[3];
static int nlive_children;
static char live_pw_tmp[64];

static void dump_pw_log(void)
{
    if (!live_pw_tmp[0]) return;
    for (int k = 0; k < nlive_children; k++) {
        char logpath[160];
        snprintf(logpath, sizeof logpath, "%s/%s", live_pw_tmp, live_children[k].log);
        FILE *f = fopen(logpath, "r");
        if (!f) continue;
        fprintf(stderr, "--- %s ---\n", logpath);
        char buf[512];
        size_t nr;
        while ((nr = fread(buf, 1, sizeof buf, f)) > 0) {
            if (fwrite(buf, 1, nr, stderr) != nr) break;
        }
        fprintf(stderr, "\n--- end %s ---\n", live_children[k].log);
        fclose(f);
    }
}

static void cleanup_live_pw(void)
{
    /* Clients first, the daemon last. */
    while (nlive_children > 0) {
        pid_t pid = live_children[--nlive_children].pid;
        kill(pid, SIGTERM);
        int st = 0, reaped = 0;
        for (int i = 0; i < 100; i++) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) { reaped = 1; break; }
            usleep(10000);
        }
        if (!reaped) {
            kill(pid, SIGKILL);
            (void)waitpid(pid, &st, 0);
        }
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
        float lin = audio_pct_to_linear(pcts[i]);
        CHECK(audio_linear_to_pct(lin) == pcts[i]);
    }
    CHECK(audio_linear_to_pct(-1.0f) == 0);
    CHECK(audio_linear_to_pct(10.0f) == 150);
    CHECK(audio_pct_to_linear(-10) == 0.0f);
    CHECK(audio_pct_to_linear(200) == audio_pct_to_linear(150));

    float stereo[2] = { 0.5f, 0.25f };
    audio_scale_channels(stereo, 2, 1.0f);
    CHECK(fabsf(stereo[0] - 1.0f) < 1e-6f);
    CHECK(fabsf(stereo[1] - 0.5f) < 1e-6f);

    float muted[2] = { 0.0f, 0.0f };
    audio_scale_channels(muted, 2, 0.5f);
    CHECK(fabsf(muted[0] - 0.5f) < 1e-6f);
    CHECK(fabsf(muted[1] - 0.5f) < 1e-6f);

    struct audio_test t = { .stage = AUDIO_TEST_LEFT, .sample_rate = 48000u };
    float buf[512 * 2];
    float left_peak = 0.0f, right_peak = 0.0f;
    int saw_left = 0, saw_gap = 0, saw_right = 0, ret = 1;

    for (int chunk = 0; chunk < 200; chunk++) {
        uint64_t base = t.frames_done;
        ret = audio_test_fill_frames(&t, buf, 512);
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
        if (base + 512u <= 26400u) { CHECK(t.stage == AUDIO_TEST_LEFT && ret == 1); saw_left = 1; }
        else if (base >= 26400u && base + 512u <= 33600u) { CHECK(t.stage == AUDIO_TEST_GAP && ret == 1); saw_gap = 1; }
        else if (base >= 33600u && base + 512u < 60000u) { CHECK(t.stage == AUDIO_TEST_RIGHT && ret == 1); saw_right = 1; }
        if (ret == 0) break;
    }

    CHECK(ret == 0 && t.stage == AUDIO_TEST_IDLE && t.frames_done == 60000u);
    CHECK(saw_left && saw_gap && saw_right);
    CHECK(left_peak >= 0.20f && left_peak <= 0.23f);
    CHECK(right_peak >= 0.20f && right_peak <= 0.23f);

    /* audio_format_label(): WirePlumber names a card's nodes "<card> <profile>"
     * (alsa.lua buildNodeDescription), so every output of one card starts alike.
     * Such a node is named port first: "<active port> (<card>)", or without a port
     * "<rest of its name> (<card>)". A node of no card keeps its name, and one named
     * just the card gets "(<port>)" added. */
    static struct audio_state ls;
    ls.devices[0] = (struct audio_device){ .id = 10, .nroutes = 3 };
    base_copy_z(ls.devices[0].label, sizeof ls.devices[0].label, "Built-in Audio");
    ls.devices[0].routes[0] = (struct audio_route){ .index = 0, .device = 0, .direction = AUDIO_DIR_OUTPUT, .available = 2 };
    base_copy_z(ls.devices[0].routes[0].desc, sizeof ls.devices[0].routes[0].desc, "Speaker");
    ls.devices[0].routes[1] = (struct audio_route){ .index = 1, .device = 1, .direction = AUDIO_DIR_OUTPUT, .available = 1 };
    base_copy_z(ls.devices[0].routes[1].desc, sizeof ls.devices[0].routes[1].desc, "HDMI / DisplayPort 1 Output");
    ls.devices[0].routes[2] = (struct audio_route){ .index = 2, .device = 4, .direction = AUDIO_DIR_INPUT, .available = 2 };
    base_copy_z(ls.devices[0].routes[2].desc, sizeof ls.devices[0].routes[2].desc, "Digital Microphone");
    ls.devices[1] = (struct audio_device){ .id = 20 };
    base_copy_z(ls.devices[1].label, sizeof ls.devices[1].label, "USB DAC");
    ls.ndevices = 2;
    static const struct { uint32_t dev; int32_t cpd; enum audio_node_kind kind; const char *label, *want; } lc[] = {
        { 10, 0, AUDIO_NODE_SINK, "Built-in Audio Speaker + Headphones", "Speaker (Built-in Audio)" },
        { 10, 1, AUDIO_NODE_SINK, "Built-in Audio HDMI / DisplayPort 1 Output", "HDMI / DisplayPort 1 Output (Built-in Audio)" },
        { 10, 2, AUDIO_NODE_SINK, "Built-in Audio HDMI / DisplayPort 2 Output", "HDMI / DisplayPort 2 Output (Built-in Audio)" },
        { 10, 4, AUDIO_NODE_SOURCE, "Built-in Audio Digital Microphone", "Digital Microphone (Built-in Audio)" },
        { 20, -1, AUDIO_NODE_SINK, "USB DAC Analog Stereo", "Analog Stereo (USB DAC)" },
        { 0, -1, AUDIO_NODE_SINK, "Null Output", "Null Output" },
        { 10, 0, AUDIO_NODE_SINK, "Built-in Audio", "Built-in Audio (Speaker)" },
    };
    char lbuf[160];
    for (size_t i = 0; i < sizeof lc / sizeof lc[0]; i++) {
        ls.nodes[0] = (struct audio_node){ .id = 1, .device_id = lc[i].dev, .card_profile_device = lc[i].cpd,
                                           .kind = lc[i].kind };
        base_copy_z(ls.nodes[0].label, sizeof ls.nodes[0].label, lc[i].label);
        ls.nnodes = 1;
        audio_format_label(&ls, &ls.nodes[0], lbuf, sizeof lbuf);
        if (strcmp(lbuf, lc[i].want) != 0) fprintf(stderr, "label %zu: got \"%s\"\n", i, lbuf);
        CHECK(strcmp(lbuf, lc[i].want) == 0);
    }

    puts("PASS mixer: cubic volume round-trip, channel scaling, L->R stereo synthesizer, and port-first device names");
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
static enum audio_node_kind last_def_kind;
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
    last_def_kind = AUDIO_NODE_NONE;
    last_profile_idx = -1;
    last_def_name[0] = last_route_target[0] = last_test_sink_name[0] = '\0';
}

static void populate_fake_graph(struct audio_state *st)
{
    memset(st->nodes, 0, sizeof st->nodes);
    memset(st->devices, 0, sizeof st->devices);
    memset(st->links, 0, sizeof st->links);
    memset(st->meta_targets, 0, sizeof st->meta_targets);
    st->nnodes = st->ndevices = st->nlinks = st->nmeta_targets = 0;
    st->def_audio_sink[0] = st->def_cfg_sink[0] = st->def_audio_source[0] = st->def_cfg_source[0] = '\0';

    struct audio_device *d = &st->devices[st->ndevices++];
    *d = (struct audio_device){ .id = 10, .active_profile = 0, .nprofiles = 3, .nroutes = 1 };
    base_copy_z(d->name, sizeof d->name, "alsa_card.pci");
    base_copy_z(d->label, sizeof d->label, "Built-in Audio");
    d->profiles[0] = (struct audio_profile){ .index = 0, .priority = 100, .available = 2 };
    base_copy_z(d->profiles[0].name, sizeof d->profiles[0].name, "output:analog-stereo+input:analog-stereo");
    base_copy_z(d->profiles[0].desc, sizeof d->profiles[0].desc, "Analog Stereo Duplex");
    d->profiles[1] = (struct audio_profile){ .index = 1, .priority = 50, .available = 2 };
    base_copy_z(d->profiles[1].name, sizeof d->profiles[1].name, "output:hdmi-stereo");
    base_copy_z(d->profiles[1].desc, sizeof d->profiles[1].desc, "HDMI Stereo");
    d->profiles[2] = (struct audio_profile){ .index = 2, .priority = 10, .available = 1 };
    base_copy_z(d->profiles[2].name, sizeof d->profiles[2].name, "output:unavail");
    base_copy_z(d->profiles[2].desc, sizeof d->profiles[2].desc, "Unavailable Profile");

    float v75 = audio_pct_to_linear(75);
    d->routes[0] = (struct audio_route){
        .index = 0, .device = 0, .direction = AUDIO_DIR_OUTPUT,
        .has_props = 1, .muted = 0, .n_channels = 2,
        .ch_vols = { v75, v75 }, .volume = v75,
    };
    base_copy_z(d->routes[0].desc, sizeof d->routes[0].desc, "Headphones");

    struct audio_node *n;
    n = &st->nodes[st->nnodes++];
    *n = (struct audio_node){
        .id = 101, .serial = 101, .device_id = 10, .card_profile_device = 0,
        .kind = AUDIO_NODE_SINK, .state = AUDIO_STATE_IDLE, .volume = 1.0f,
    };
    base_copy_z(n->name, sizeof n->name, "builtin-speakers");
    base_copy_z(n->label, sizeof n->label, "Built-in Speakers");

    float v50 = audio_pct_to_linear(50);
    n = &st->nodes[st->nnodes++];
    *n = (struct audio_node){
        .id = 102, .serial = 102, .card_profile_device = -1,
        .kind = AUDIO_NODE_SINK, .state = AUDIO_STATE_SUSPENDED, .has_props = 1,
        .n_channels = 2, .ch_vols = { v50, v50 }, .volume = v50,
    };
    base_copy_z(n->name, sizeof n->name, "usb-headphones");
    base_copy_z(n->label, sizeof n->label, "USB Headphones");

    float v60 = audio_pct_to_linear(60);
    n = &st->nodes[st->nnodes++];
    *n = (struct audio_node){
        .id = 201, .serial = 201, .card_profile_device = -1,
        .kind = AUDIO_NODE_SOURCE, .state = AUDIO_STATE_IDLE, .has_props = 1,
        .n_channels = 1, .ch_vols = { v60 }, .volume = v60,
    };
    base_copy_z(n->name, sizeof n->name, "builtin-mic");
    base_copy_z(n->label, sizeof n->label, "Built-in Mic");

    float v80 = audio_pct_to_linear(80);
    n = &st->nodes[st->nnodes++];
    *n = (struct audio_node){
        .id = 202, .serial = 202, .card_profile_device = -1,
        .kind = AUDIO_NODE_SOURCE, .state = AUDIO_STATE_SUSPENDED, .has_props = 1,
        .n_channels = 1, .ch_vols = { v80 }, .volume = v80,
    };
    base_copy_z(n->name, sizeof n->name, "usb-mic");
    base_copy_z(n->label, sizeof n->label, "USB Mic");

    float v100 = audio_pct_to_linear(100);
    n = &st->nodes[st->nnodes++];
    *n = (struct audio_node){
        .id = 301, .serial = 301, .card_profile_device = -1,
        .kind = AUDIO_NODE_PLAYBACK, .state = AUDIO_STATE_RUNNING, .has_props = 1,
        .n_channels = 2, .ch_vols = { v100, v100 }, .volume = v100,
    };
    base_copy_z(n->name, sizeof n->name, "music-stream");
    base_copy_z(n->label, sizeof n->label, "Music Player");

    float v90 = audio_pct_to_linear(90);
    n = &st->nodes[st->nnodes++];
    *n = (struct audio_node){
        .id = 401, .serial = 401, .card_profile_device = -1,
        .kind = AUDIO_NODE_RECORDING, .state = AUDIO_STATE_IDLE, .has_props = 1,
        .n_channels = 1, .ch_vols = { v90 }, .volume = v90,
    };
    base_copy_z(n->name, sizeof n->name, "voice-rec");
    base_copy_z(n->label, sizeof n->label, "Voice Recorder");

    st->links[st->nlinks++] = (struct audio_link){ .id = 501, .out_node = 301, .in_node = 101 };
    st->links[st->nlinks++] = (struct audio_link){ .id = 502, .out_node = 201, .in_node = 401 };

    base_copy_z(st->def_audio_sink, sizeof st->def_audio_sink, "builtin-speakers");
    base_copy_z(st->def_audio_source, sizeof st->def_audio_source, "builtin-mic");
}

static int fake_connect(struct audio_state *st)
{
    fake_connect_calls++;
    st->conn_err[0] = '\0';
    if (fake_connect_fail) {
        st->nnodes = st->ndevices = st->nlinks = st->nmeta_targets = st->connected = 0;
        base_copy_z(st->conn_err, sizeof st->conn_err, "mock daemon down");
        return -1;
    }
    populate_fake_graph(st);
    st->connected = 1;
    st->dirty = 1;
    st->sync_done = 1;
    return 0;
}

static void fake_disconnect(struct audio_state *st)
{
    fake_disconnect_calls++;
    st->connected = 0;
    st->nnodes = st->ndevices = st->nlinks = st->nmeta_targets = 0;
    st->sync_done = 0;
    mon_node_id = 0;
    mon_is_mic_test = 0;
    st->def_audio_sink[0] = st->def_cfg_sink[0] = st->def_audio_source[0] = st->def_cfg_source[0] = '\0';
}

static int fake_poll_fd(const struct audio_state *st) { return st->connected ? fake_pfd[0] : -1; }
static int fake_iterate(struct audio_state *st)
{
    fake_iterate_calls++;
    struct pollfd p = { .fd = fake_pfd[0], .events = POLLIN };
    if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) {
        char event;
        if (read(fake_pfd[0], &event, 1) == 1 && event == 's') {
            struct audio_node node = st->nodes[0];
            st->nodes[0] = st->nodes[1]; st->nodes[1] = node;
            st->dirty = 1;
        }
    }
    return 0;
}

static int fake_set_prop(struct audio_state *st, uint32_t node_id, int is_mute, int val)
{
    (void)st;
    fake_set_prop_calls++;
    last_prop_node = node_id;
    last_prop_is_mute = is_mute;
    last_prop_val = val;
    return 0;
}

static int fake_set_default(struct audio_state *st, enum audio_node_kind kind, const char *node_name)
{
    fake_set_default_calls++;
    last_def_kind = kind;
    base_copy_z(last_def_name, sizeof last_def_name, node_name ? node_name : "");
    if (kind == AUDIO_NODE_SINK) {
        base_copy_z(st->def_audio_sink, sizeof st->def_audio_sink, node_name ? node_name : "");
        base_copy_z(st->def_cfg_sink, sizeof st->def_cfg_sink, node_name ? node_name : "");
    } else if (kind == AUDIO_NODE_SOURCE) {
        base_copy_z(st->def_audio_source, sizeof st->def_audio_source, node_name ? node_name : "");
        base_copy_z(st->def_cfg_source, sizeof st->def_cfg_source, node_name ? node_name : "");
    }
    return 0;
}

static int fake_set_route(struct audio_state *st, uint32_t stream_id, const char *target)
{
    (void)st;
    fake_set_route_calls++;
    last_route_stream = stream_id;
    base_copy_z(last_route_target, sizeof last_route_target, target ? target : "");
    return 0;
}

static int fake_set_profile(struct audio_state *st, uint32_t dev_id, int32_t profile_idx)
{
    (void)st;
    fake_set_profile_calls++;
    last_profile_dev = dev_id;
    last_profile_idx = profile_idx;
    return 0;
}

static int fake_stream_start(struct audio_state *st, int is_monitor, uint32_t node_id,
                             const char *node_name, int capture_sink, int passive)
{
    (void)st;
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

static void fake_stream_stop(struct audio_state *st, int is_monitor)
{
    (void)st;
    if (is_monitor) fake_monitor_stop_calls++;
    else fake_test_stop_calls++;
}

static const struct audio_ops fake_ops = {
    fake_connect, fake_disconnect, fake_poll_fd, fake_iterate,
    fake_set_prop, fake_set_default, fake_set_route, fake_set_profile,
    fake_stream_start, fake_stream_stop,
};

static void reset_ui_state(void)
{
    const struct audio_ops *saved_ops = au.ops;
    audio_init(&au);
    au.ops = saved_ops;
    cur_tab = TAB_OUTPUTS;
    memset(tab_list, 0, sizeof tab_list);
    mon_is_mic_test = mic_test_active = 0;
    mon_node_id = mic_test_id = 0;
    mic_test_until_ms = last_tick_ms = 0;
    drag_id = 0;
    notice = (struct ui_notice){0};
    pw_pfd = (struct pollfd){0};
    mixer_app = (struct ui_app){
        .bar_title = _("mixer"), .tab_count = NTABS, .tab_labels = mixer_tab_labels, .auto_help_btn = 1,
        .header_rows = 2, .draw_header = draw_header_cb, .draw_row = draw_row_cb,
        .wheel_moves_sel = 1, .focus = UI_FOCUS_LIST, .timeout_ms = -1,
        .on_wake = mixer_on_wake, .on_tick = mixer_on_tick, .on_input = mixer_on_input,
        .on_event = mixer_on_event, .on_quit = mixer_quit, .on_sync = sync_app,
        .help = { _("Mixer keys"), mixer_keys }, .notice_buf = &notice,
    };
}

static void test_part2_hermetic_ui(void)
{
    CHECK(pipe(fake_pfd) == 0);
    audio_init(&au);
    au.ops = &fake_ops;
    fake_connect_fail = 0;
    reset_fake_counters();
    reset_ui_state();

    CHECK(audio_connect(&au) == 0);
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
    CHECK(tab_list[TAB_OUTPUTS].id == 102);
    CHECK(shown_row_contains(r0, "[DEFAULT]") && !shown_row_contains(r1, "[DEFAULT]"));
    CHECK(shown_row_contains(r1, "\xe2\x96\xb8") && !shown_row_contains(r0, "\xe2\x96\xb8"));

    CHECK(ui_app_step(&mixer_app, '\n', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_set_default_calls == 1);
    CHECK(last_def_kind == AUDIO_NODE_SINK && strcmp(last_def_name, "usb-headphones") == 0);
    CHECK(!shown_row_contains(r0, "[DEFAULT]") && shown_row_contains(r1, "[DEFAULT]"));
    CHECK(shown_row_contains(hdr, "Default out: USB Headphones [50%]"));
    puts("PASS mixer: idle zero-wakeup, default badge separation, summary header, and default sink switch");

    /* 4. Volume & mute via keyboard */
    CHECK(ui_app_step(&mixer_app, K_RIGHT, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_node == 102 && last_prop_is_mute == 0 && last_prop_val == 55);
    CHECK(audio_node_volume_pct(&au, audio_find_node(&au, 102)) == 55 && shown_row_contains(r1, "[ 55%]"));

    CHECK(ui_app_step(&mixer_app, K_RIGHT, KEYS_SHIFT) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_val == 56 && audio_node_volume_pct(&au, audio_find_node(&au, 102)) == 56 && shown_row_contains(r1, "[ 56%]"));

    CHECK(ui_app_step(&mixer_app, K_LEFT, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_val == 51 && audio_node_volume_pct(&au, audio_find_node(&au, 102)) == 51 && shown_row_contains(r1, "[ 51%]"));

    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_is_mute == 1 && last_prop_val == 1);
    CHECK(audio_node_is_muted(&au, audio_find_node(&au, 102)) == 1 && shown_row_contains(r1, "[MUTE]"));

    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_prop_is_mute == 1 && last_prop_val == 0);
    CHECK(audio_node_is_muted(&au, audio_find_node(&au, 102)) == 0 && shown_row_contains(r1, "[ 51%]"));

    /* 5. Pointer mute click & bar press/drag/release */
    int mute_c0 = -1, mute_c1 = -1, bar_c0 = -1, bar_c1 = -1;
    CHECK(find_hit_span(r1, HIT_MUTE + 1, &mute_c0, &mute_c1));
    CHECK(find_hit_span(r1, HIT_BAR + 1, &bar_c0, &bar_c1) && bar_c1 > bar_c0);
    CHECK(shown[r1][mute_c0].fg == FG);

    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 1, .clicks = 1, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(audio_node_is_muted(&au, audio_find_node(&au, 102)) == 1 && shown_row_contains(r1, "[MUTE]"));
    CHECK(shown[r1][mute_c0].fg == ERROR);
    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 0, .buttons = 0 };
    (void)ui_app_step(&mixer_app, K_POINTER, 0);

    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 1, .clicks = 1, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(audio_node_is_muted(&au, audio_find_node(&au, 102)) == 0);
    mouse = (struct pointer_event){ .col = mute_c0, .row = r1, .button = BTN_LEFT, .pressed = 0, .buttons = 0 };
    (void)ui_app_step(&mixer_app, K_POINTER, 0);

    mouse = (struct pointer_event){ .col = bar_c0, .row = r1, .button = BTN_LEFT, .pressed = 1, .clicks = 1, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(drag_id == 102 && audio_node_volume_pct(&au, audio_find_node(&au, 102)) == 0);

    mouse = (struct pointer_event){ .col = bar_c1, .row = r1, .button = 0, .pressed = 0, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(drag_id == 102 && audio_node_volume_pct(&au, audio_find_node(&au, 102)) == 150);

    CHECK(write(fake_pfd[1], "s", 1) == 1);
    CHECK(poll(&pw_pfd, 1, 0) == 1);
    CHECK(mixer_on_wake(&mixer_app, UI_WAKE_FD, &pw_pfd, 1, NULL) == UI_APP_REDRAW);
    CHECK(tab_list[TAB_OUTPUTS].row == 0 && drag_id == 102);

    int bar_mid = (bar_c0 + bar_c1) / 2;
    mouse = (struct pointer_event){ .col = bar_mid, .row = r1, .button = 0, .pressed = 0, .buttons = 1 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    int mid_pct = audio_node_volume_pct(&au, audio_find_node(&au, 102));
    CHECK(mid_pct >= 65 && mid_pct <= 85);

    mouse = (struct pointer_event){ .col = bar_mid, .row = r1, .button = BTN_LEFT, .pressed = 0, .buttons = 0 };
    CHECK(ui_app_step(&mixer_app, K_POINTER, 0) == UI_APP_REDRAW);
    CHECK(drag_id == 0);

    mouse = (struct pointer_event){ .col = bar_c0, .row = r1, .button = 0, .pressed = 0, .buttons = 0 };
    (void)ui_app_step(&mixer_app, K_POINTER, 0);
    CHECK(audio_node_volume_pct(&au, audio_find_node(&au, 102)) == mid_pct);
    /* Restore the fixture's graph order for the remaining checks. */
    CHECK(write(fake_pfd[1], "s", 1) == 1);
    CHECK(poll(&pw_pfd, 1, 0) == 1);
    CHECK(mixer_on_wake(&mixer_app, UI_WAKE_FD, &pw_pfd, 1, NULL) == UI_APP_REDRAW);
    puts("PASS mixer: keyboard volume/mute steps and pointer bar drag/mute click");

    /* 6. L->R speaker test on Outputs (unmuted, stage advance, Esc stops, muted warning) */
    CHECK(ui_app_step(&mixer_app, 't', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_test_start_calls == 1 && last_test_sink_id == 102 && strcmp(last_test_sink_name, "usb-headphones") == 0);
    CHECK(au.test.stage == AUDIO_TEST_LEFT && mixer_app.timeout_ms == 50);
    CHECK(shown_contains("Testing Left channel") && !shown_contains("(muted"));

    au.test.stage = AUDIO_TEST_RIGHT;
    au.test.frames_done = 40000u;
    CHECK(mixer_on_tick(&mixer_app, NULL) == UI_APP_CONT);
    ui_app_draw(&mixer_app);
    CHECK(shown_contains("Testing Right channel"));

    int stop_before = fake_test_stop_calls;
    CHECK(ui_app_step(&mixer_app, 27, 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_test_stop_calls > stop_before && au.test.stage == AUDIO_TEST_IDLE && mixer_app.timeout_ms == -1);

    /* Testing a muted sink displays "(muted" warning in notice */
    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    CHECK(audio_node_is_muted(&au, audio_find_node(&au, 102)) == 1);
    CHECK(ui_app_step(&mixer_app, 't', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(shown_contains("Testing Left channel") && shown_contains("(muted"));
    CHECK(ui_app_step(&mixer_app, 27, 0) == UI_APP_REDRAW);
    CHECK(ui_app_step(&mixer_app, 'm', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    puts("PASS mixer: L->R speaker test stages, muted warning, and Esc cancel without quit");

    /* 7. Inputs tab, default input, and live mic check */
    CHECK(ui_app_step(&mixer_app, '\t', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(cur_tab == TAB_INPUTS);
    CHECK(shown_row_contains(r0, "[DEFAULT]") && shown_row_contains(r0, "Built-in Mic"));
    CHECK(!shown_row_contains(r1, "[DEFAULT]") && shown_row_contains(r1, "USB Mic"));

    CHECK(ui_app_step(&mixer_app, K_DOWN, 0) == UI_APP_REDRAW);
    CHECK(ui_app_step(&mixer_app, '\n', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(last_def_kind == AUDIO_NODE_SOURCE && strcmp(last_def_name, "usb-mic") == 0);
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
    audio_meta_target_set(&au, 302, "usb-headphones");
    struct audio_node *late = &au.nodes[au.nnodes++];
    *late = (struct audio_node){
        .id = 302, .serial = 302, .card_profile_device = -1,
        .kind = AUDIO_NODE_PLAYBACK, .state = AUDIO_STATE_IDLE, .has_props = 1,
        .n_channels = 2, .ch_vols = { 1.0f, 1.0f }, .volume = 1.0f,
    };
    base_copy_z(late->name, sizeof late->name, "browser-stream");
    base_copy_z(late->label, sizeof late->label, "Browser Audio");
    ui_app_draw(&mixer_app);
    CHECK(audio_resolve_stream_target(&au, audio_find_node(&au, 302), NULL, 0) == audio_find_node(&au, 102));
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
    ui_app_draw(&mixer_app);
    CHECK(ui_app_step(&mixer_app, 'q', 0) == UI_APP_CONT);
    CHECK(ui_app_step(&mixer_app, 27, 0) == UI_APP_CONT);

    CHECK(ui_app_step(&mixer_app, 't', 0) == UI_APP_REDRAW);
    int ts_before = fake_test_stop_calls, ms_before = fake_monitor_stop_calls;
    CHECK(ui_app_step(&mixer_app, 'q' & 0x1F, KEYS_CTRL) == UI_APP_QUIT);
    CHECK(fake_test_stop_calls > ts_before && fake_monitor_stop_calls > ms_before);
    CHECK(au.test.stage == AUDIO_TEST_IDLE);

    /* Full scripted mixer_main() run with Ctrl+Q */
    reset_fake_counters();
    reset_ui_state();
    static char *mixer_argv[] = { "mixer", NULL };
    script = (const int[]){ K_DOWN, '\n', K_RIGHT, 'q', 27, CTRL_Q, 0 };
    step = 0;
    CHECK(mixer_main(1, mixer_argv) == 0 && step == 6);
    CHECK(fake_connect_calls == 1 && fake_disconnect_calls == 1);
    CHECK(last_def_kind == AUDIO_NODE_SINK && strcmp(last_def_name, "usb-headphones") == 0);
    CHECK(last_prop_node == 102 && last_prop_val == 55);
    puts("PASS mixer: key contract (q/Esc stay, Ctrl+Q quits and cleans up) and full mixer_main run");

    reset_fake_counters();
    reset_ui_state();
    CHECK(write(fake_pfd[1], "s", 1) == 1);
    script = (const int[]){ K_DOWN, K_RIGHT, CTRL_Q, 0 };
    step = 0;
    CHECK(mixer_main(1, mixer_argv) == 0 && step == 3);
    CHECK(fake_iterate_calls == 1 && last_prop_node == 101 && last_prop_val == 80);
    puts("PASS mixer: ready graph is consumed once before a key from the same poll");

    /* 11. Disconnected state and 'r' reconnect */
    reset_fake_counters();
    reset_ui_state();
    fake_connect_fail = 1;
    CHECK(audio_connect(&au) < 0);
    ui_app_draw(&mixer_app);
    CHECK(!au.connected && mixer_app.nextra_fds == 0 && mixer_app.timeout_ms == -1);
    CHECK(shown_row_contains(mixer_app.layout.header.row, "Audio service unavailable"));

    fake_connect_fail = 0;
    int conn_before = fake_connect_calls;
    CHECK(ui_app_step(&mixer_app, 'r', 0) == UI_APP_REDRAW);
    ui_app_draw(&mixer_app);
    CHECK(fake_connect_calls == conn_before + 1 && au.connected);
    CHECK(shown_row_contains(mixer_app.layout.header.row, "Default out: Built-in Speakers"));
    CHECK(shown_contains("Connected to audio service."));
    puts("PASS mixer: disconnected banner and 'r' reconnect recovery");

    audio_disconnect(&au);
    close(fake_pfd[0]);
    close(fake_pfd[1]);
    fake_pfd[0] = fake_pfd[1] = -1;
}

/* --- Part 3: Live private PipeWire daemon integration test (real PipeWire backend) --- */

static int pw_pump_until(int timeout_ms, int (*pred)(void))
{
    int64_t deadline = base_monotonic_ms() + timeout_ms;
    for (;;) {
        (void)audio_iterate(&au);
        if (pred && pred()) return 1;
        int64_t left = deadline - base_monotonic_ms();
        if (left <= 0) return 0;
        int fd = audio_poll_fd(&au);
        if (fd < 0) return 0;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int wait_ms = left > 50 ? 50 : (int)left;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0 && errno != EINTR) return 0;
    }
}

static int pred_initial_graph_ready(void)
{
    const struct audio_node *sa = audio_find_by_ref(&au, "test-sink-a", AUDIO_NODE_SINK);
    const struct audio_node *sb = audio_find_by_ref(&au, "test-sink-b", AUDIO_NODE_SINK);
    const struct audio_node *src = audio_find_by_ref(&au, "test-source-a", AUDIO_NODE_SOURCE);
    return sa && sb && src && sb->has_props &&
           strcmp(audio_default_name(&au, AUDIO_NODE_SINK), "test-sink-a") == 0 &&
           strcmp(audio_default_name(&au, AUDIO_NODE_SOURCE), "test-source-a") == 0;
}

static int pred_default_sink_b(void)
{
    return strcmp(au.def_cfg_sink, "test-sink-b") == 0;
}

static int pred_sink_b_vol60_muted(void)
{
    const struct audio_node *sb = audio_find_by_ref(&au, "test-sink-b", AUDIO_NODE_SINK);
    return sb && audio_node_volume_pct(&au, sb) == 60 && audio_node_is_muted(&au, sb) == 1;
}

static int pred_hotplug_sink(void)
{
    const struct audio_node *s = audio_find_by_ref(&au, "test-sink-hotplug", AUDIO_NODE_SINK);
    return s && s->has_props && s->n_channels == 2;
}

static int pred_hotplug_after_key(void)
{
    const struct audio_node *s = audio_find_by_ref(&au, "test-sink-hotplug", AUDIO_NODE_SINK);
    return s && audio_node_volume_pct(&au, s) == 42 && !audio_node_is_muted(&au, s);
}

/* Keep the status connection open but don't run its event loop while creating the
 * sink. The first working key must consume the new registry entry, subscribe to
 * Props, and use the server's saved level and mute state, not 100% and unmuted. */
static void test_part3_hotplug_key(void)
{
    audio_init(&au);
    CHECK(audio_connect(&au) == 0);
    CHECK(audio_sync_wait(&au, 3000) == 0);
    struct pw_core *core = audio_pw_core(&au);
    CHECK(core != NULL);

    /* Simulate the default report arriving before the node's registry event. The
     * first key must not land on test-sink-a while waiting for the new output. */
    CHECK(audio_set_current_sink(&au, "test-sink-hotplug") == 0);
    CHECK(audio_sync_wait(&au, 3000) == 0);
    CHECK(base_audio_key(K_VOL_DOWN, NULL, 0) < 0);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_FACTORY_NAME, "support.null-audio-sink", PW_KEY_MEDIA_CLASS, "Audio/Sink",
        PW_KEY_NODE_NAME, "test-sink-hotplug", "audio.position", "[ FL FR ]", NULL);
    CHECK(props != NULL);
    struct pw_proxy *proxy = pw_core_create_object(core, "adapter", PW_TYPE_INTERFACE_Node,
                                                   PW_VERSION_NODE, &props->dict, 0);
    pw_properties_free(props);
    CHECK(proxy != NULL);
    CHECK(pw_pump_until(3000, pred_hotplug_sink));
    /* Write through the owner proxy, not the observer's optimistic local cache. */
    uint8_t buf[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    float vol = audio_pct_to_linear(37), channels[] = { vol, vol };
    CHECK(pw_node_set_param((struct pw_node *)proxy, SPA_PARAM_Props, 0,
                            spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                SPA_PROP_channelVolumes, SPA_POD_Array(sizeof(float), SPA_TYPE_Float, 2, channels),
                                SPA_PROP_mute, SPA_POD_Bool(1))) >= 0);
    CHECK(audio_sync_wait(&au, 3000) == 0);
    const struct audio_node *s = audio_find_by_ref(&au, "test-sink-hotplug", AUDIO_NODE_SINK);
    CHECK(s && audio_node_volume_pct(&au, s) == 37 && audio_node_is_muted(&au, s));

    CHECK(base_audio_key(K_VOL_UP, NULL, 0) == 0);
    CHECK(pw_pump_until(3000, pred_hotplug_after_key));
    const struct audio_node *a = audio_find_by_ref(&au, "test-sink-a", AUDIO_NODE_SINK);
    CHECK(a && audio_node_volume_pct(&au, a) == 55 && !audio_node_is_muted(&au, a));
    CHECK(pred_sink_b_vol60_muted());

    CHECK(audio_set_current_sink(&au, "test-sink-a") == 0);
    pw_proxy_destroy(proxy);
    CHECK(audio_sync_wait(&au, 3000) == 0);
    audio_disconnect(&au);
    puts("PASS mixer: first volume key on hotplugged default uses its saved volume and mute without changing another sink");
}

/* The environment every private daemon starts with: PIPEWIRE_RUNTIME_DIR, XDG_CONFIG_HOME,
 * XDG_RUNTIME_DIR and HOME, all inside live_pw_tmp (filled by test_part3_live_pipewire). */
static char live_env[4][192];

/* Start ARGV (argv[0] an absolute path) with exactly ENVP, stdin from /dev/null and its
 * output in LOG under live_pw_tmp; cleanup_live_pw() stops it. Everything is prepared
 * before fork(), so the child calls only async-signal-safe functions. */
static pid_t spawn_live(char *const argv[], char *const envp[], const char *log)
{
    char log_path[192];
    snprintf(log_path, sizeof log_path, "%s/%s", live_pw_tmp, log);
    CHECK(nlive_children < (int)(sizeof live_children / sizeof live_children[0]));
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
        execve(argv[0], argv, envp);
        _exit(127);
    }
    live_children[nlive_children].pid = pid;
    live_children[nlive_children].log = log;
    nlive_children++;
    return pid;
}

/* Wait up to 5 s for the socket PATH of the child PID, which must keep running. */
static void wait_live_socket(const char *path, pid_t pid)
{
    int64_t wait_end = base_monotonic_ms() + 5000;
    int alive = 1;
    while (access(path, F_OK) != 0 && alive && base_monotonic_ms() < wait_end) {
        int st = 0;
        alive = waitpid(pid, &st, WNOHANG) == 0;
        usleep(20000);
    }
    if (access(path, F_OK) != 0)
        fprintf(stderr, "FAIL test-mixer: %s did not appear (%s)\n", path, alive ? "5 s timeout" : "its server exited");
    CHECK(access(path, F_OK) == 0);
}

/* Write TEXT as DIR/90-test.conf, a configuration fragment of the private stack. */
static void write_live_conf(const char *dir, const char *text)
{
    char path[224];
    snprintf(path, sizeof path, "%s/90-test.conf", dir);
    CHECK(base_mkdir_p(dir, 0755) == 0);
    FILE *cf = fopen(path, "w");
    CHECK(cf != NULL);
    CHECK(fputs(text, cf) >= 0);
    CHECK(fclose(cf) == 0);
}

#ifdef CONFIG_CANBERRA
static atomic_int canberra_done, canberra_ret;
static int canberra_seen;

static void *canberra_play(void *arg)
{
    (void)arg;
    atomic_store(&canberra_ret, audio_event_sound("audio-volume-change", "test-sink-a"));
    atomic_store(&canberra_done, 1);
    return NULL;
}

/* A playback stream linked to test-sink-a, the sink libcanberra was asked for. The
 * session default is test-sink-b (the configured default and the higher
 * priority.session), so a stream that ignored the device would not match. */
static int canberra_on_sink_a(void)
{
    for (int i = 0; i < au.nnodes; i++) {
        const struct audio_node *n = &au.nodes[i];
        if (n->kind != AUDIO_NODE_PLAYBACK) continue;
        const struct audio_node *t = audio_resolve_stream_target(&au, n, NULL, 0);
        if (t && strcmp(t->name, "test-sink-a") == 0) return 1;
    }
    return 0;
}

static int pred_canberra_linked_or_failed(void)
{
    if (canberra_on_sink_a()) canberra_seen = 1;
    return canberra_seen || (atomic_load(&canberra_done) && atomic_load(&canberra_ret) != 0);
}

static int pred_canberra_returned(void) { return atomic_load(&canberra_done); }
static int pred_canberra_finished(void) { return !canberra_on_sink_a(); }
static int pred_sink_a_present(void) { return audio_find_by_ref(&au, "test-sink-a", AUDIO_NODE_SINK) != NULL; }

/* audio_event_sound() through libcanberra's pulse driver, as KDE plasma-pa plays its
 * volume feedback, into pipewire-pulse on the private daemon. pipewire-pulse answers a
 * new playback stream only once the stream is linked (module-protocol-pulse/
 * pulse-server.c stream_param_changed: "otherwise reply when the link is created") and
 * only a session manager links, so WirePlumber runs too, with its device monitors off.
 * PULSE_SERVER already names PULSE_SOCK (set before the base_audio_* checks). */
static void test_part3_canberra(const char *pulse_dir, const char *pulse_sock)
{
    static const char sound[] = "/usr/share/sounds/freedesktop/stereo/audio-volume-change.oga";
    if (access("/usr/bin/pipewire-pulse", X_OK) != 0 || access("/usr/bin/wireplumber", X_OK) != 0) {
        puts("SKIP mixer: /usr/bin/pipewire-pulse or /usr/bin/wireplumber not installed; live libcanberra feedback test skipped");
        return;
    }
    if (access(sound, R_OK) != 0) {
        printf("SKIP mixer: %s not installed; live libcanberra feedback test skipped\n", sound);
        return;
    }

    char dir[192], env_pulse[192], env_state[192];
    snprintf(dir, sizeof dir, "%s/cfg/wireplumber/wireplumber.conf.d", live_pw_tmp);
    write_live_conf(dir,
                    "wireplumber.profiles = {\n"
                    "  main = {\n"
                    "    monitor.alsa = disabled\n"
                    "    monitor.alsa-midi = disabled\n"
                    "    monitor.bluez = disabled\n"
                    "    monitor.bluez-midi = disabled\n"
                    "    monitor.v4l2 = disabled\n"
                    "    monitor.libcamera = disabled\n"
                    "  }\n"
                    "}\n");
    /* Exactly the socket waited for below, whatever server.address /etc may add. */
    snprintf(dir, sizeof dir, "%s/cfg/pipewire/pipewire-pulse.conf.d", live_pw_tmp);
    write_live_conf(dir, "pulse.properties = { server.address = [ \"unix:native\" ] }\n");
    CHECK(mkdir(pulse_dir, 0700) == 0);
    snprintf(env_pulse, sizeof env_pulse, "PULSE_RUNTIME_PATH=%s", pulse_dir);
    snprintf(env_state, sizeof env_state, "XDG_STATE_HOME=%s/state", live_pw_tmp);

    char *wp_argv[] = { "/usr/bin/wireplumber", "-p", "main-systemwide", NULL };
    char *wp_envp[] = { live_env[0], live_env[1], live_env[2], live_env[3], "LANG=C", "PATH=/usr/bin:/bin",
                        env_state, "GIO_USE_VFS=local", NULL };
    pid_t wp = spawn_live(wp_argv, wp_envp, "wireplumber.log");
    char *pulse_argv[] = { "/usr/bin/pipewire-pulse", NULL };
    char *pulse_envp[] = { live_env[0], live_env[1], live_env[2], live_env[3], "LANG=C", "PATH=/usr/bin:/bin",
                           env_pulse, NULL };
    wait_live_socket(pulse_sock, spawn_live(pulse_argv, pulse_envp, "pipewire-pulse.log"));

    audio_init(&au);
    CHECK(audio_connect(&au) == 0);
    CHECK(audio_sync_wait(&au, 3000) == 0);
    CHECK(pw_pump_until(3000, pred_sink_a_present));
    int st = 0;
    CHECK(waitpid(wp, &st, WNOHANG) == 0);

    /* Play from a second thread and watch the graph meanwhile: libcanberra returns once
     * its stream is ready, which needs the link, so a stream nobody links blocks it. */
    atomic_store(&canberra_done, 0);
    atomic_store(&canberra_ret, -1);
    canberra_seen = 0;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, canberra_play, NULL) == 0);
    (void)pw_pump_until(5000, pred_canberra_linked_or_failed);
    int returned = pw_pump_until(5000, pred_canberra_returned);
    if (!returned) fputs("FAIL test-mixer: audio_event_sound() still blocked: its stream was never linked\n", stderr);
    CHECK(returned);
    CHECK(pthread_join(th, NULL) == 0);
    CHECK(atomic_load(&canberra_ret) == 0);
    CHECK(canberra_seen);
    /* The sound plays to its end: libcanberra drops its stream after the drain. */
    CHECK(pw_pump_until(3000, pred_canberra_finished));
    audio_event_sound_idle();
    audio_disconnect(&au);
    CHECK(audio_poll_fd(&au) < 0 && !au.connected);
    puts("PASS mixer: live libcanberra audio-volume-change on the chosen sink through pipewire-pulse (KDE plasma-pa mechanism)");
}
#endif

static void test_part3_live_pipewire(void)
{
    if (access("/usr/bin/pipewire", X_OK) != 0) {
        puts("SKIP mixer: /usr/bin/pipewire not installed; live PipeWire daemon test skipped");
        return;
    }

    char tmpl[] = "/tmp/pwmix.XXXXXX";
    CHECK(mkdtemp(tmpl) != NULL);
    base_copy_z(live_pw_tmp, sizeof live_pw_tmp, tmpl);

    char run_dir[128], cfg_dir[160], sock_path[160];
    snprintf(run_dir, sizeof run_dir, "%s/run", live_pw_tmp);
    snprintf(cfg_dir, sizeof cfg_dir, "%s/cfg/pipewire/pipewire.conf.d", live_pw_tmp);
    snprintf(sock_path, sizeof sock_path, "%s/pipewire-0", run_dir);
    CHECK(strlen(sock_path) < 60);
    CHECK(mkdir(run_dir, 0700) == 0);

    /* test-sink-b's priority.session only matters once WirePlumber runs (the libcanberra
     * check): it keeps the session default off test-sink-a there. */
    write_live_conf(cfg_dir,
        "context.objects = [\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = \"test-sink-a\"\n"
        "      node.description = \"Test Speakers\" media.class = \"Audio/Sink\" audio.position = [ FL FR ] } }\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = \"test-sink-b\"\n"
        "      node.description = \"Test Headphones\" media.class = \"Audio/Sink\" audio.position = [ FL FR ]\n"
        "      priority.session = 2000 } }\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = \"test-source-a\"\n"
        "      node.description = \"Test Microphone\" media.class = \"Audio/Source/Virtual\" audio.position = [ FL FR ] } }\n"
        "  { factory = metadata args = { metadata.name = default metadata.values = [\n"
        "      { key = default.audio.sink   value = { name = test-sink-a } }\n"
        "      { key = default.audio.source value = { name = test-source-a } }\n"
        "    ] } }\n"
        "]\n");

    snprintf(live_env[0], sizeof live_env[0], "PIPEWIRE_RUNTIME_DIR=%s", run_dir);
    snprintf(live_env[1], sizeof live_env[1], "XDG_CONFIG_HOME=%s/cfg", live_pw_tmp);
    snprintf(live_env[2], sizeof live_env[2], "XDG_RUNTIME_DIR=%s", run_dir);
    snprintf(live_env[3], sizeof live_env[3], "HOME=%s", live_pw_tmp);
    char *pw_argv[] = { "/usr/bin/pipewire", NULL };
    char *pw_envp[] = { live_env[0], live_env[1], live_env[2], live_env[3], "LANG=C", "PATH=/usr/bin:/bin", NULL };
    wait_live_socket(sock_path, spawn_live(pw_argv, pw_envp, "pw.log"));

    CHECK(setenv("PIPEWIRE_RUNTIME_DIR", run_dir, 1) == 0);
    CHECK(setenv("XDG_RUNTIME_DIR", run_dir, 1) == 0);
    unsetenv("PIPEWIRE_REMOTE");
#ifdef CONFIG_CANBERRA
    /* base_audio_set_default() below plays its feedback through libcanberra's pulse
     * driver. Name the private pipewire-pulse socket now, before it exists: that
     * feedback then fails at once instead of reaching a pulse server outside this test
     * (an explicit server means no default-socket search and no autospawn). The cookie
     * libpulse creates stays in the test directory. */
    char pulse_dir[160], pulse_sock[192], pulse_server[200], pulse_cookie[160];
    snprintf(pulse_dir, sizeof pulse_dir, "%s/pulse", run_dir);
    snprintf(pulse_sock, sizeof pulse_sock, "%s/native", pulse_dir);
    snprintf(pulse_server, sizeof pulse_server, "unix:%s", pulse_sock);
    snprintf(pulse_cookie, sizeof pulse_cookie, "%s/pulse-cookie", live_pw_tmp);
    CHECK(setenv("PULSE_SERVER", pulse_server, 1) == 0);
    CHECK(setenv("PULSE_COOKIE", pulse_cookie, 1) == 0);
#endif
    audio_init(&au);
    CHECK(audio_connect(&au) == 0);

    CHECK(audio_sync_wait(&au, 3000) == 0);
    CHECK(pw_pump_until(3000, pred_initial_graph_ready));

    const struct audio_node *sink_b = audio_find_by_ref(&au, "test-sink-b", AUDIO_NODE_SINK);
    CHECK(sink_b != NULL);
    uint32_t sink_b_id = sink_b->id;

    CHECK(audio_set_default(&au, AUDIO_NODE_SINK, "test-sink-b") == 0);
    CHECK(pw_pump_until(3000, pred_default_sink_b));

    CHECK(audio_set_prop(&au, sink_b_id, 0, 60) == 0);
    CHECK(audio_set_prop(&au, sink_b_id, 1, 1) == 0);
    CHECK(pw_pump_until(3000, pred_sink_b_vol60_muted));

    CHECK(audio_test_begin(&au, sink_b_id, "test-sink-b", "Test Headphones") == 0);
    CHECK(au.test.stage != AUDIO_TEST_IDLE);
    (void)pw_pump_until(150, NULL);
    CHECK(audio_test_end(&au) == 1);
    CHECK(au.test.stage == AUDIO_TEST_IDLE);
    CHECK(audio_poll_fd(&au) >= 0);

    audio_disconnect(&au);
    CHECK(audio_poll_fd(&au) < 0 && !au.connected);

    /* Also exercise the shared Control Center / status.c base_audio_* layer directly
     * against the same live PipeWire daemon: lazy open, sink enumeration, direct
     * set_volume/unmute without wpctl, default switch, and clean disconnect on close
     * (zero idle fd). No session manager runs here, so default.audio.sink stays
     * test-sink-a and base_audio_set() acts on it; test-sink-b keeps the 60% mute
     * set through the mixer engine above. */
    struct pollfd status_fds[66];
    int status_timeout;
    int idle_fds = base_status_poll_prepare(status_fds, 66, &status_timeout);
    base_audio_set_persistent(1);
    CHECK(base_status_poll_prepare(status_fds, 66, &status_timeout) == idle_fds + 1);
    struct base_audio_sink sinks[4];
    int ns = base_audio_sinks(sinks, 4);
    CHECK(ns == 2);
    CHECK(base_audio_set(55, 1) == 0);
    int pct = -1, muted = -1;
    int got = base_audio_get(&pct, &muted);
    if (got != 0 || pct != 55 || muted != 0) {
        ns = base_audio_sinks(sinks, 4);
        fprintf(stderr, "base_audio_get=%d pct=%d muted=%d; sinks:", got, pct, muted);
        for (int i = 0; i < ns; i++)
            fprintf(stderr, " %s%s=%d%s", sinks[i].is_default ? "*" : "", sinks[i].name, sinks[i].pct,
                    sinks[i].muted ? "M" : "");
        fputc('\n', stderr);
    }
    CHECK(got == 0 && pct == 55 && muted == 0);
    ns = base_audio_sinks(sinks, 4);
    CHECK(ns == 2);
    int seen_a = 0, seen_b = 0;
    for (int i = 0; i < ns; i++) {
        if (strcmp(sinks[i].name, "test-sink-a") == 0) {
            CHECK(sinks[i].pct == 55 && sinks[i].muted == 0);
            seen_a = 1;
        } else if (strcmp(sinks[i].name, "test-sink-b") == 0) {
            CHECK(sinks[i].pct == 60 && sinks[i].muted == 1);
            seen_b = 1;
        }
    }
    CHECK(seen_a && seen_b);
    CHECK(base_audio_set_default("test-sink-a") == 0);
    CHECK(base_status_poll_prepare(status_fds, 66, &status_timeout) == idle_fds + 1);
    CHECK(base_audio_set_default("test-sink-b") == 0);
    test_part3_hotplug_key();
    base_audio_set_persistent(0);
    CHECK(base_status_poll_prepare(status_fds, 66, &status_timeout) == idle_fds);
    puts("PASS mixer: live PipeWire daemon graph sync, default sink, cubic volume/mute, pw_stream test, and base_audio_* CC layer (lazy open, sinks, volume, default switch, zero idle fd)");

#ifdef CONFIG_CANBERRA
    test_part3_canberra(pulse_dir, pulse_sock);
#else
    puts("SKIP mixer: libcanberra not built (CONFIG_CANBERRA unset)");
#endif

    audio_deinit_global();
    cleanup_live_pw();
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
