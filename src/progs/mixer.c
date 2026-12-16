/*
 * mixer: native PipeWire audio mixer for LOCachy.
 * Outputs, Inputs, Playback, Recording, and Profiles backed by ui_app_run()
 * and the shared base/audio.c PipeWire client: route-aware cubic volume/mute,
 * default sink/source, stream routing, device profiles, L->R speaker test,
 * and live peak metering.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"
#include "base.h"
#include "file-io.h"
#include "tty-backend.h"
#include "ui-app.h"

#define FG          theme_rgb(THEME_FG, 0xD0D0D0)
#define BG          theme_rgb(THEME_BG, 0x101820)
#define ACCENT      theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT   theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM         theme_rgb(THEME_DIM, 0x9BAAB8)
#define ERROR       theme_rgb(THEME_ERROR, 0xFF9090)
#define WARN        theme_rgb(THEME_WARNING, 0xFFD17A)
#define OK          theme_rgb(THEME_SUCCESS, 0x81D697)
#define BAR_BG      theme_rgb(THEME_SURFACE, 0x1C2836)
#define SEL_BG      theme_rgb(THEME_SELECTION, 0x203448)

#define HIT_MUTE    UI_APP_HIT_USER
#define HIT_BAR     (UI_APP_HIT_USER + 256)

enum mixer_tab { TAB_OUTPUTS = 0, TAB_INPUTS, TAB_PLAYBACK, TAB_RECORDING, TAB_PROFILES, NTABS };
enum mixer_button { BTN_ACTIVATE, BTN_MUTE, BTN_TEST, BTN_RECONNECT, BTN_HELP };

struct mixer_cols {
    int badge_x, badge_w, name_x, name_w, target_x, target_w, vol_x, vol_w, bar_x, bar_w, stat_x, stat_w;
};

static const enum audio_node_kind tab_kinds[NTABS] = {
    [TAB_OUTPUTS] = AUDIO_NODE_SINK,
    [TAB_INPUTS] = AUDIO_NODE_SOURCE,
    [TAB_PLAYBACK] = AUDIO_NODE_PLAYBACK,
    [TAB_RECORDING] = AUDIO_NODE_RECORDING,
    [TAB_PROFILES] = AUDIO_NODE_NONE,
};

static struct audio_state au;

static enum mixer_tab cur_tab = TAB_OUTPUTS;
static int tab_items[AUDIO_MAX_NODES], tab_count, tab_sel[NTABS], tab_top[NTABS];
static uint32_t tab_sel_id[NTABS];

static int mon_is_mic_test, mic_test_active;
static uint32_t mon_node_id, mic_test_id;
static int64_t mic_test_until_ms, last_tick_ms;

static int drag_row = -1;
static struct ui_notice notice;
static struct pollfd pw_pfd;
static struct ui_app mixer_app;

static const struct ui_help_line mixer_keys[] = {
    { "Tab, Shift+Tab, 1-5", N_("Switch section: Outputs, Inputs, Playback, Recording, Profiles") },
    { "Up, Down, PgUp, PgDn", N_("Select device, stream, or profile") },
    { "Left, Right, -, +", N_("Adjust volume by 5% (Shift: 1%); on Profiles: cycle profile") },
    { "m, Space", N_("Toggle mute on selected output, input, or stream") },
    { "Enter", N_("Set default output/input, pick stream route, or pick device profile") },
    { "t", N_("Outputs: test Left/Right speakers; Inputs: live microphone level check") },
    { "r, F5", N_("Reconnect to audio service or refresh") },
    { "Esc", N_("Stop active speaker test or microphone check") },
    { NULL, NULL },
};

/* --- State, tests, and user actions --- */

static const struct audio_node *selected_node(void)
{
    int row = tab_sel[cur_tab];
    return cur_tab != TAB_PROFILES && row >= 0 && row < tab_count ? &au.nodes[tab_items[row]] : NULL;
}

enum audio_stop {
    STOP_SPEAKER = 1, STOP_MIC = 2, STOP_TESTS = STOP_SPEAKER | STOP_MIC,
    SPEAKER_FINISHED = 4, MIC_FINISHED = 8, STOP_MONITOR = 16,
};

static void stop_audio(unsigned actions)
{
    if (actions & STOP_SPEAKER) audio_test_end(&au);
    if (actions & (STOP_SPEAKER | SPEAKER_FINISHED)) {
        if (au.test_err[0]) {
            ui_notice_set(&notice, THEME_ERROR, _("Speaker test failed: %s"), au.test_err);
            au.test_err[0] = '\0';
        } else if (actions & SPEAKER_FINISHED) ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("Speaker test finished."));
    }
    int mic_was_active = mic_test_active;
    if (actions & STOP_MIC) {
        mic_test_active = 0;
        mic_test_id = 0;
        mic_test_until_ms = 0;
    }
    if ((actions & STOP_MONITOR) || ((actions & STOP_MIC) && mon_is_mic_test)) {
        audio_stream_stop(&au, 1);
        mon_node_id = 0;
        mon_is_mic_test = 0;
    }
    if (mic_was_active && (actions & MIC_FINISHED)) ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("Microphone check stopped."));
}

static void sync_monitor(void)
{
    const struct audio_node *n = au.connected ? selected_node() : NULL;
    if (!au.connected) mic_test_active = 0;
    if (mic_test_active && (cur_tab != TAB_INPUTS || !n || n->id != mic_test_id || base_monotonic_ms() >= mic_test_until_ms))
        stop_audio(STOP_MIC | MIC_FINISHED);

    int mic = mic_test_active;
    if (n && (mic || (n->state == AUDIO_STATE_RUNNING && n->name[0]))) {
        if (mon_node_id == n->id && mon_is_mic_test == mic) return;
        if (audio_stream_start(&au, 1, n->id, n->name, !mic && n->kind == AUDIO_NODE_SINK, !mic) == 0) {
            mon_node_id = n->id;
            mon_is_mic_test = mic;
        } else if (mic) {
            mic_test_active = 0;
            ui_notice_set(&notice, THEME_ERROR, _("Cannot start microphone check on %s."), n->label);
        }
    } else if (mon_node_id) stop_audio(STOP_MONITOR);
}

static int pick_audio_option(struct ui_app *app, int dir)
{
    enum { MAX_OPTIONS = AUDIO_MAX_NODES + 1 > AUDIO_MAX_PROFILES ? AUDIO_MAX_NODES + 1 : AUDIO_MAX_PROFILES };
    const char *items[MAX_OPTIONS + 1], *targets[MAX_OPTIONS], *current = _(" (current)");
    char labels[MAX_OPTIONS][224];
    int row = tab_sel[cur_tab], count, ch = -1;
    if (row < 0 || row >= tab_count) return UI_APP_REDRAW;
    const struct audio_device *d = cur_tab == TAB_PROFILES ? &au.devices[tab_items[row]] : NULL;
    const struct audio_node *s = d ? NULL : &au.nodes[tab_items[row]];
    if (d) {
        count = d->nprofiles;
        if (count <= 0) {
            if (!dir) ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("No profiles reported for this device."));
            return UI_APP_REDRAW;
        }
        if (dir && count == 1) return UI_APP_REDRAW;
        int active = -1, any = 0;
        for (int i = 0; i < count; i++) {
            const struct audio_profile *p = &d->profiles[i];
            int is_active = p->index == d->active_profile, available = p->available != 1;
            if (is_active) active = i;
            any |= available;
            if (!dir) {
                snprintf(labels[i], sizeof labels[i], "%s%s%s", p->desc,
                         is_active ? current : "", available ? "" : _(" [unavailable]"));
                items[i] = labels[i];
            }
        }
        if (dir) {
            ch = active < 0 ? 0 : active;
            for (int i = 0; i < count; i++) {
                ch = (ch + (dir < 0 ? count - 1 : 1)) % count;
                if (!any || d->profiles[ch].available != 1) break;
            }
            if (ch == active) return UI_APP_REDRAW;
        }
    } else {
        if (dir || (s->kind != AUDIO_NODE_PLAYBACK && s->kind != AUDIO_NODE_RECORDING)) return UI_APP_REDRAW;
        enum audio_node_kind want = s->kind == AUDIO_NODE_PLAYBACK ? AUDIO_NODE_SINK : AUDIO_NODE_SOURCE;
        const struct audio_node *cur = audio_resolve_stream_target(&au, s, NULL, 0);
        int overridden = audio_meta_target_get(&au, s->id)[0] != '\0';
        snprintf(labels[0], sizeof labels[0], "%s%s", _("Default (automatic)"), overridden ? "" : current);
        items[0] = labels[0];
        targets[0] = NULL;
        count = 1;
        for (int i = 0; i < au.nnodes && count <= AUDIO_MAX_NODES; i++) {
            const struct audio_node *n = &au.nodes[i];
            if (n->kind != want) continue;
            char label[192];
            audio_format_label(&au, n, label, sizeof label);
            snprintf(labels[count], sizeof labels[count], "%s%s", label,
                     overridden && cur && cur->id == n->id ? current : "");
            items[count] = labels[count];
            targets[count++] = n->name;
        }
    }
    if (!dir) {
        items[count] = NULL;
        ch = ui_menu(app->layout.body.col + 4, app->layout.body.row + row - app->list_top, items);
        if (ch == UI_MENU_QUIT) return UI_APP_QUIT;
    }
    if (ch < 0 || ch >= count) return UI_APP_REDRAW;
    if (d) {
        const struct audio_profile *p = &d->profiles[ch];
        if (audio_set_profile(&au, d->id, p->index) < 0) ui_notice_set(&notice, THEME_ERROR, _("Could not set profile on %s."), d->label);
        else ui_notice_set(&notice, THEME_ACCENT_TEXT, _("Profile for %s set to %s."), d->label, p->desc);
    } else {
        if (audio_set_route(&au, s->id, targets[ch]) < 0) ui_notice_set(&notice, THEME_ERROR, _("Could not route %s."), s->label);
        else ui_notice_set(&notice, THEME_ACCENT_TEXT, _("Routed %s to %s."), s->label, labels[ch]);
    }
    return UI_APP_REDRAW;
}

/* --- Layout & rendering --- */

static struct mixer_cols calc_cols(enum mixer_tab t, int total_cols)
{
    struct mixer_cols c = {0};
    if (t == TAB_PROFILES) {
        int cw = total_cols >= 56 ? 15 : 0, avail = total_cols - 4 - (cw ? cw + 1 : 0);
        c.name_x = 3; c.name_w = base_clamp((avail > 12 ? avail : 12) * 42 / 100, 12, 36);
        c.target_x = c.name_x + c.name_w + 2;
        c.target_w = total_cols - c.target_x - (cw ? cw + 1 : 1);
        if (c.target_w < 8) c.target_w = 8;
        c.stat_x = total_cols - cw - 1; c.stat_w = cw;
        return c;
    }
    int sw = total_cols >= 48 ? 6 : 0, bw = total_cols >= 54 ? base_clamp((total_cols - 38) / 3, 10, 24) : 0;
    int vw = 7, right = vw + (bw ? bw + 2 : 0) + (sw ? sw + 2 : 0) + 1;
    if (t == TAB_OUTPUTS || t == TAB_INPUTS) {
        int dl = ui_cells(_("[DEFAULT]"));
        c.badge_x = 3; c.badge_w = dl > 9 ? dl : 9;
        c.name_x = c.badge_x + c.badge_w + 1;
        c.name_w = total_cols - c.name_x - right - 1;
    } else {
        int left = total_cols - 4 - right;
        if (left < 14) left = 14;
        c.name_x = 3;
        c.target_w = left >= 26 ? base_clamp(left * 42 / 100, 12, 34) : 0;
        c.name_w = left - (c.target_w ? c.target_w + 2 : 0);
        c.target_x = c.name_x + c.name_w + 2;
    }
    if (c.name_w < 8) c.name_w = 8;
    int rx = total_cols - right;
    c.vol_x = rx; c.vol_w = vw;
    if (bw) { c.bar_x = rx + vw + 1; c.bar_w = bw; }
    if (sw) { c.stat_x = bw ? c.bar_x + bw + 2 : rx + vw + 1; c.stat_w = sw; }
    return c;
}

static const char *tab_label_cb(int i, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size; (void)arg;
    static const char *const names[NTABS] = { N_("Outputs"), N_("Inputs"), N_("Playback"), N_("Recording"), N_("Profiles") };
    return i >= 0 && i < NTABS ? _(names[i]) : "";
}

static void draw_header_cb(struct ui_rect area, void *arg)
{
    (void)arg;
    char line[384];
    screen_fill(area.col, area.row, area.cols, 1, BAR_BG);
    if (!au.connected) {
        if (au.conn_err[0]) snprintf(line, sizeof line, _(" Audio service unavailable (%s) — press r to reconnect"), au.conn_err);
        else snprintf(line, sizeof line, "%s", _(" Audio service unavailable — press r to reconnect"));
    } else {
        char labels[2][160], volumes[2][24] = {0};
        for (int i = 0; i < 2; i++) {
            enum audio_node_kind kind = tab_kinds[TAB_OUTPUTS + i];
            const struct audio_node *n = audio_find_by_ref(&au, audio_default_name(&au, kind), kind);
            if (!n) {
                base_copy_z(labels[i], sizeof labels[i], _("none"));
                continue;
            }
            audio_format_label(&au, n, labels[i], sizeof labels[i]);
            if (audio_node_is_muted(&au, n)) snprintf(volumes[i], sizeof volumes[i], " %s", _("[MUTE]"));
            else snprintf(volumes[i], sizeof volumes[i], " [%d%%]", audio_node_volume_pct(&au, n));
        }
        snprintf(line, sizeof line, _(" Default out: %s%s   Default in: %s%s"), labels[0], volumes[0], labels[1], volumes[1]);
    }
    ui_put_fit(area.col, area.row, line, area.cols, 0, au.connected ? ACCENT_TEXT : ERROR, BAR_BG);
    if (area.rows <= 1) return;
    int r1 = area.row + 1;
    screen_fill(area.col, r1, area.cols, 1, BG);
    struct mixer_cols c = calc_cols(cur_tab, area.cols);
    static const char *const hdrs[NTABS] = { N_("Output Device"), N_("Input Device"), N_("Playback Stream"), N_("Recording Stream"), N_("Device") };
    ui_put_fit(area.col + c.name_x, r1, _(hdrs[cur_tab]), c.name_w, 0, DIM, BG);
    if (c.target_w)
        ui_put_fit(area.col + c.target_x, r1, cur_tab == TAB_PROFILES ? _("Active Profile") : cur_tab == TAB_PLAYBACK ? _("Output") : _("Input"), c.target_w, 0, DIM, BG);
    if (cur_tab != TAB_PROFILES) screen_text(area.col + c.vol_x, r1, _("Volume"), DIM, BG);
    if (c.stat_w) screen_text(area.col + c.stat_x, r1, cur_tab == TAB_PROFILES ? _("Profiles") : _("Level"), DIM, BG);
}

static void draw_row_cb(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused; (void)arg;
    if (i < 0 || i >= tab_count) return;
    uint32_t row_bg = selected ? SEL_BG : BG;
    screen_fill(area.col, area.row, area.cols, 1, row_bg);
    if (selected) screen_text(area.col + 1, area.row, "\xe2\x96\xb8", ACCENT_TEXT, row_bg);
    struct mixer_cols c = calc_cols(cur_tab, area.cols);
    char txt[256];
    const struct audio_device *d = cur_tab == TAB_PROFILES ? &au.devices[tab_items[i]] : NULL;
    const struct audio_node *n = d ? NULL : &au.nodes[tab_items[i]];
    if (n) {
        const char *def = c.badge_w ? audio_default_name(&au, n->kind) : "";
        if (def[0] && strcmp(n->name, def) == 0)
            ui_put_fit(area.col + c.badge_x, area.row, _("[DEFAULT]"), c.badge_w, 0, ON_ACCENT, ACCENT);
        audio_format_label(&au, n, txt, sizeof txt);
    }
    ui_put_fit(area.col + c.name_x, area.row, d ? d->label : txt, c.name_w, 0, FG, row_bg);
    if (c.target_w) {
        char target[192] = "";
        if (d) {
            const char *desc = _("Off / unknown");
            for (int k = 0; k < d->nprofiles; k++) if (d->profiles[k].index == d->active_profile) { desc = d->profiles[k].desc; break; }
            snprintf(txt, sizeof txt, "[%s]", desc);
        } else {
            const struct audio_node *peer = audio_resolve_stream_target(&au, n, target, sizeof target);
            if (peer) audio_format_label(&au, peer, target, sizeof target);
            snprintf(txt, sizeof txt, "\xe2\x86\x92 %s", target[0] ? target : _("Default"));
        }
        ui_put_fit(area.col + c.target_x, area.row, txt, c.target_w, 0, d ? ACCENT_TEXT : DIM, row_bg);
    }
    if (d) {
        if (c.stat_w) {
            snprintf(txt, sizeof txt, _("(%d profiles)"), d->nprofiles);
            ui_put_fit(area.col + c.stat_x, area.row, txt, c.stat_w, 0, DIM, row_bg);
        }
        return;
    }

    int vis_row = i - mixer_app.list_top;
    int muted = audio_node_is_muted(&au, n), pct = audio_node_volume_pct(&au, n);
    if (!muted) snprintf(txt, sizeof txt, "[%3d%%]", pct);
    ui_put_fit(area.col + c.vol_x, area.row, muted ? _("[MUTE]") : txt, c.vol_w, 0,
               muted ? ERROR : pct > 100 ? WARN : FG, row_bg);
    ui_hit(area.col + c.vol_x, area.row, c.vol_w, 1, HIT_MUTE + vis_row);

    if (c.bar_w > 0) {
        int filled = base_clamp((pct * c.bar_w + AUDIO_VOL_MAX / 2) / AUDIO_VOL_MAX, 0, c.bar_w);
        int notch = c.bar_w >= 12 ? (100 * c.bar_w) / AUDIO_VOL_MAX : -1;
        for (int k = 0; k < c.bar_w; k++) {
            const char *g = k == notch ? "\xe2\x94\x82" : k < filled ? "\xe2\x94\x81" : "\xe2\x94\x80";
            uint32_t fg = muted ? DIM : k == notch ? (k < filled ? WARN : DIM) :
                          k < filled ? (notch > 0 && k >= notch ? WARN : ACCENT_TEXT) : DIM;
            screen_text(area.col + c.bar_x + k, area.row, g, fg, row_bg);
        }
        ui_hit(area.col + c.bar_x, area.row, c.bar_w, 1, HIT_BAR + vis_row);
    }

    if (c.stat_w > 0) {
        float pk = (au.test.stage != AUDIO_TEST_IDLE && au.test.target_id == n->id)
                   ? (au.test.stage == AUDIO_TEST_GAP ? 0.05f : 0.72f) : n->peak;
        if (pk > 0.01f) {
            static const char *const bars[5] = { "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x88" };
            int cells = c.stat_w > 5 ? 5 : c.stat_w, lit = base_clamp((int)lround((double)pk * (double)cells), 1, cells);
            for (int k = 0; k < cells; k++)
                screen_text(area.col + c.stat_x + k, area.row, k < lit ? bars[k] : "\xc2\xb7",
                            k >= lit ? DIM : k >= 4 ? ERROR : k >= 3 ? WARN : OK, row_bg);
        } else if (n->state != AUDIO_STATE_SUSPENDED) {
            int running = n->state == AUDIO_STATE_RUNNING;
            ui_put_fit(area.col + c.stat_x, area.row, running ? _("Active") : _("Idle"), c.stat_w, 0, running ? OK : DIM, row_bg);
        }
    }
}

static void remember_row(int row)
{
    tab_sel[cur_tab] = row;
    if (row >= 0 && row < tab_count) {
        int i = tab_items[row];
        tab_sel_id[cur_tab] = cur_tab == TAB_PROFILES ? au.devices[i].id : au.nodes[i].id;
    }
}

static void sync_app(struct ui_app *app, void *arg)
{
    (void)arg;
    if (app->tab_sel == (int)cur_tab && app->list_top >= 0) tab_top[cur_tab] = app->list_top;
    int profiles = cur_tab == TAB_PROFILES, matched = -1;
    uint32_t wanted = tab_sel_id[cur_tab];
    tab_count = 0;
    for (int i = 0, count = profiles ? au.ndevices : au.nnodes; i < count && tab_count < AUDIO_MAX_NODES; i++) {
        if (!profiles && au.nodes[i].kind != tab_kinds[cur_tab]) continue;
        if (matched < 0 && wanted && wanted == (profiles ? au.devices[i].id : au.nodes[i].id)) matched = tab_count;
        tab_items[tab_count++] = i;
    }
    tab_sel_id[cur_tab] = 0;
    remember_row(matched >= 0 ? matched : base_clamp(tab_sel[cur_tab], 0, tab_count > 0 ? tab_count - 1 : 0));
    if (drag_row >= tab_count) drag_row = -1;
    sync_monitor();

    if (au.test.stage != AUDIO_TEST_IDLE) {
        static const char *const stages[] = {
            [AUDIO_TEST_LEFT] = N_("Testing Left channel on %s  [L \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88] [R \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7]%s"),
            [AUDIO_TEST_RIGHT] = N_("Testing Right channel on %s  [L \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7] [R \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88]%s"),
            [AUDIO_TEST_GAP] = N_("Testing speakers on %s  [L \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7] [R \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7]%s"),
        };
        const struct audio_node *n = audio_find_node(&au, au.test.target_id);
        const char *warn = n && audio_node_is_muted(&au, n) ? _(" (muted — press m)") :
                           n && audio_node_volume_pct(&au, n) == 0 ? _(" (0% — press Right)") : "";
        enum audio_test_stage stage = au.test.stage;
        if (stage < AUDIO_TEST_LEFT || stage > AUDIO_TEST_RIGHT) stage = AUDIO_TEST_GAP;
        ui_notice_set(&notice, THEME_ACCENT_TEXT, _(stages[stage]), au.test.target_label, warn);
    } else if (mic_test_active) {
        const struct audio_node *n = audio_find_node(&au, mic_test_id);
        int lit = base_clamp((int)lround((double)(n ? n->peak : 0.0f) * 10.0), 0, 10);
        char meter[31];
        size_t pos = 0;
        for (int i = 0; i < 10; i++) {
            int len = i < lit ? 3 : 2;
            memcpy(meter + pos, i < lit ? "\xe2\x96\x88" : "\xc2\xb7", len);
            pos += len;
        }
        meter[pos] = '\0';
        ui_notice_set(&notice, THEME_SUCCESS, _("Listening to %s  [%s]  (press t or Esc to stop)"), n ? n->label : _("microphone"), meter);
    }

    static const char *const empties[NTABS] = {
        N_("No output devices found."), N_("No input devices found."),
        N_("No active playback streams."), N_("No active recording streams."), N_("No audio devices found."),
    };
    app->tab_sel = cur_tab; app->list_count = tab_count;
    app->list_sel = tab_sel[cur_tab]; app->list_top = tab_top[cur_tab];
    app->empty_msg = au.connected ? _(empties[cur_tab]) : _("Audio service is not connected. Press r to reconnect.");
    app->empty_role = au.connected ? THEME_DIM : THEME_ERROR;
    int fd = audio_poll_fd(&au);
    if (fd >= 0) { pw_pfd = (struct pollfd){ .fd = fd, .events = POLLIN }; app->extra_fds = &pw_pfd; app->nextra_fds = 1; }
    else { app->extra_fds = NULL; app->nextra_fds = 0; }
    app->timeout_ms = au.test.stage != AUDIO_TEST_IDLE || mic_test_active ? 50 : -1;
    for (int i = 0; app->timeout_ms < 0 && i < au.nnodes; i++)
        if (au.nodes[i].peak > 0.0f) app->timeout_ms = 50;

    static struct ui_app_button btns[4];
    int nb = 0;
    if (!au.connected) btns[nb++] = (struct ui_app_button){ BTN_RECONNECT, _("r: reconnect"), 1 };
    else {
        btns[nb++] = (struct ui_app_button){ BTN_ACTIVATE, cur_tab <= TAB_INPUTS ? _("Enter: default") :
            profiles ? _("Enter: profile") : _("Enter: route"), 1 };
        if (!profiles) btns[nb++] = (struct ui_app_button){ BTN_MUTE, _("m: mute"), 1 };
        if (cur_tab <= TAB_INPUTS) btns[nb++] = (struct ui_app_button){ BTN_TEST, cur_tab == TAB_OUTPUTS
            ? (au.test.stage != AUDIO_TEST_IDLE ? _("t: stop test") : _("t: test L/R"))
            : (mic_test_active ? _("t: stop check") : _("t: mic check")), 1 };
    }
    btns[nb++] = (struct ui_app_button){ BTN_HELP, _("F1: help"), 1 };
    app->buttons = btns; app->nbuttons = nb;
    app->footer = cur_tab == TAB_PROFILES ? _("Tab: section  Left/Right: profile  Ctrl+Q: quit")
                                          : _("Tab: section  Left/Right: volume  Ctrl+Q: quit");
}

/* --- Event handlers --- */

static int mixer_quit(void *arg)
{
    (void)arg;
    stop_audio(STOP_TESTS | STOP_MONITOR);
    return 1;
}

static void connect_audio(int reconnect)
{
    if (reconnect) {
        stop_audio(STOP_TESTS | (mon_node_id ? STOP_MONITOR : 0));
        pw_pfd.revents = 0;
    }
    if (audio_connect(&au) < 0)
        ui_notice_set(&notice, THEME_ERROR, _("Audio service unavailable: %s"), au.conn_err[0] ? au.conn_err : _("not running"));
    else if (reconnect) {
        (void)audio_iterate(&au);
        ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("Connected to audio service."));
    }
}

static void set_node_prop(const struct audio_node *n, int mute, int value)
{
    if (n && audio_set_prop(&au, n->id, mute, mute ? !audio_node_is_muted(&au, n) : value) < 0)
        ui_notice_set(&notice, THEME_ERROR, mute ? _("Could not change mute for %s.") : _("Could not change volume for %s."), n->label);
}

static int mixer_on_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    (void)arg;
    if (in->key != K_POINTER || !in->pointer.event) return UI_APP_PASS;
    const struct pointer_event *e = in->pointer.event;
    enum ui_pointer_kind pk = in->pointer_kind;
    if (pk == UI_POINTER_CANCEL || pk == UI_POINTER_RELEASE) {
        if (drag_row >= 0) { drag_row = -1; return UI_APP_REDRAW; }
        return UI_APP_PASS;
    }
    if (pk == UI_POINTER_MOTION && drag_row >= 0) {
        if (!(e->buttons & 1)) { drag_row = -1; return UI_APP_PASS; }
    } else {
        if ((pk != UI_POINTER_CLICK && pk != UI_POINTER_DOUBLE && pk != UI_POINTER_PRESS) ||
            e->button != BTN_LEFT || cur_tab == TAB_PROFILES) return UI_APP_PASS;
        int hit = in->pointer.hit;
        if (hit < HIT_MUTE || hit >= HIT_BAR + 256) return UI_APP_PASS;
        int idx = app->list_top + (hit - (hit >= HIT_BAR ? HIT_BAR : HIT_MUTE));
        if (idx < 0 || idx >= tab_count) return UI_APP_PASS;
        app->list_sel = idx;
        remember_row(idx);
        if (hit < HIT_BAR) {
            set_node_prop(selected_node(), 1, 0);
            sync_app(app, NULL);
            return UI_APP_REDRAW;
        }
        drag_row = idx;
    }
    struct mixer_cols c = calc_cols(cur_tab, app->layout.body.cols);
    int span = c.bar_w - 1;
    if (span > 0) {
        int rel = base_clamp(e->col - (app->layout.body.col + c.bar_x), 0, span);
        set_node_prop(&au.nodes[tab_items[drag_row]], 0, (rel * AUDIO_VOL_MAX + span / 2) / span);
    }
    sync_app(app, NULL);
    return UI_APP_REDRAW;
}

static int mixer_on_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                          const struct ui_pointer *ptr, void *arg)
{
    (void)ptr; (void)arg;
    remember_row(app->list_sel);
    tab_top[cur_tab] = app->list_top;
    const struct audio_node *n = selected_node();
    if (ev == UI_APP_EV_KEY) {
        int act = key_list_action(key, mods);
        ev = UI_APP_EV_TAB;
        if (act == ACT_NEXT_TAB || act == ACT_NEXT_FIELD || act == ACT_PREV_TAB || act == ACT_PREV_FIELD)
            index = (cur_tab + (act == ACT_NEXT_TAB || act == ACT_NEXT_FIELD ? 1 : NTABS - 1)) % NTABS;
        else if (act == ACT_RELOAD) { ev = UI_APP_EV_BUTTON; index = BTN_RECONNECT; }
        else if (mods & (KEYS_ALT | KEYS_META | KEYS_CTRL)) return UI_APP_CONT;
        else if (key >= '1' && key < '1' + NTABS) index = key - '1';
        else {
            ev = UI_APP_EV_BUTTON;
            if (key == 'r') index = BTN_RECONNECT;
            else if (key == 't') index = BTN_TEST;
            else if (key == 'm' || key == ' ') index = BTN_MUTE;
            else {
                int dir = key == K_LEFT || key == '-' || key == '_' ? -1 : key == K_RIGHT || key == '+' || key == '=' ? 1 : 0;
                if (!dir) return UI_APP_CONT;
                if (cur_tab == TAB_PROFILES) {
                    int r = pick_audio_option(app, dir);
                    if (r == UI_APP_QUIT) return UI_APP_QUIT;
                    sync_app(app, NULL);
                    return r;
                }
                set_node_prop(n, 0, audio_node_volume_pct(&au, n) + dir * ((mods & KEYS_SHIFT) ? 1 : 5));
                sync_app(app, NULL);
                return UI_APP_REDRAW;
            }
        }
    } else if (ev == UI_APP_EV_ACTIVATE) { ev = UI_APP_EV_BUTTON; index = BTN_ACTIVATE; }

    switch (ev) {
    case UI_APP_EV_SHOWN: (void)audio_iterate(&au); pw_pfd.revents = 0; break;
    case UI_APP_EV_SELECT: break;
    case UI_APP_EV_TAB:
        if (index >= 0 && index < NTABS && index != (int)cur_tab) {
            stop_audio(STOP_TESTS);
            drag_row = -1;
            cur_tab = index;
            app->list_top = tab_top[cur_tab];
        }
        break;
    case UI_APP_EV_CANCEL:
        if (au.test.stage == AUDIO_TEST_IDLE && !mic_test_active) return UI_APP_CONT;
        stop_audio(STOP_TESTS);
        ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("Stopped."));
        break;
    case UI_APP_EV_BUTTON:
        switch (index) {
        case BTN_ACTIVATE: {
            if (cur_tab > TAB_INPUTS) {
                int r = pick_audio_option(app, 0);
                if (r == UI_APP_QUIT) return UI_APP_QUIT;
                break;
            }
            if (!n) break;
            int output = n->kind == AUDIO_NODE_SINK;
            if (audio_set_default(&au, n->kind, n->name) < 0) {
                ui_notice_set(&notice, THEME_ERROR, _("Could not set default %s."), output ? _("output") : _("input"));
            } else {
                char label[192];
                audio_format_label(&au, n, label, sizeof label);
                ui_notice_set(&notice, THEME_ACCENT_TEXT, output ? _("Default output set to %s.") : _("Default input set to %s."), label);
            }
            break;
        }
        case BTN_TEST: {
            int output = cur_tab == TAB_OUTPUTS;
            if (!au.connected) ui_notice_set(&notice, THEME_ERROR, "%s", _("Audio service is not connected."));
            else if (!output && cur_tab != TAB_INPUTS)
                ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("Switch to Outputs to test speakers or Inputs to check a microphone."));
            else if (output ? au.test.stage != AUDIO_TEST_IDLE : mic_test_active) {
                stop_audio(output ? STOP_SPEAKER : STOP_MIC | MIC_FINISHED);
                if (output) ui_notice_set(&notice, THEME_ACCENT_TEXT, "%s", _("Speaker test stopped."));
            } else if (!n) ui_notice_set(&notice, THEME_ERROR, "%s", output ? _("No output device selected.") : _("No input device selected."));
            else if (output) {
                stop_audio(STOP_MIC);
                char label[160];
                audio_format_label(&au, n, label, sizeof label);
                if (audio_test_begin(&au, n->id, n->name, label) < 0)
                    ui_notice_set(&notice, THEME_ERROR, _("Cannot start speaker test on %s."), label);
            } else {
                stop_audio(STOP_SPEAKER);
                mic_test_active = 1;
                mic_test_id = n->id;
                mic_test_until_ms = base_monotonic_ms() + 10000;
            }
            break;
        }
        case BTN_MUTE: set_node_prop(n, 1, 0); break;
        case BTN_RECONNECT: connect_audio(1); break;
        case BTN_HELP: return ui_app_step(app, K_F1, 0);
        }
        break;
    default: return UI_APP_CONT;
    }
    sync_app(app, NULL);
    return UI_APP_REDRAW;
}

static int mixer_on_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t nfds, void *arg)
{
    (void)fds; (void)nfds; (void)arg;
    int dirty = 0;
    if (why == UI_WAKE_FD) { pw_pfd.revents = 0; dirty = audio_iterate(&au); }
    else if (au.dirty) { au.dirty = 0; dirty = 1; }
    if (dirty) { sync_app(app, NULL); return UI_APP_REDRAW; }
    return UI_APP_CONT;
}

static int mixer_on_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    /* Apply ready graph changes after input, before the shell projects the next frame. */
    int dirty = pw_pfd.revents ? audio_iterate(&au) : au.dirty;
    pw_pfd.revents = au.dirty = 0;
    int64_t now = base_monotonic_ms(), dt = last_tick_ms ? now - last_tick_ms : 0;
    if (dt < 0) dt = 0;
    last_tick_ms = now;
    if (audio_test_tick(&au, now)) { stop_audio(SPEAKER_FINISHED); dirty = 1; }
    if (mic_test_active && now >= mic_test_until_ms) { stop_audio(STOP_MIC | MIC_FINISHED); dirty = 1; }
    if (mon_node_id && au.mon_peak > 0.0f) {
        struct audio_node *mn = audio_find_node(&au, mon_node_id);
        if (mn && au.mon_peak > mn->peak) { mn->peak = au.mon_peak; dirty = 1; }
        au.mon_peak = 0.0f;
    }
    float decay = (float)dt * 0.0018f;
    for (int i = 0; i < au.nnodes; i++)
        if (au.nodes[i].peak > 0.0f && decay > 0.0f) {
            au.nodes[i].peak -= decay;
            if (au.nodes[i].peak < 0.005f) au.nodes[i].peak = 0.0f;
            dirty = 1;
        }
    sync_app(app, NULL);
    if (dirty || au.test.stage != AUDIO_TEST_IDLE || mic_test_active) app->dirty = 1;
    return UI_APP_CONT;
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    if (!au.ops) audio_init(&au);
    last_tick_ms = base_monotonic_ms();
    screen_open(BASE_FONT); keys_open();
    connect_audio(0);
    mixer_app = (struct ui_app){
        .bar_title = _("mixer"), .tab_count = NTABS, .tab_label = tab_label_cb,
        .header_rows = 2, .draw_header = draw_header_cb, .draw_row = draw_row_cb,
        .wheel_moves_sel = 1, .focus = UI_FOCUS_LIST, .timeout_ms = -1,
        .on_wake = mixer_on_wake, .on_tick = mixer_on_tick, .on_input = mixer_on_input,
        .on_event = mixer_on_event, .on_quit = mixer_quit, .on_sync = sync_app,
        .help = { _("Mixer keys"), mixer_keys }, .notice_buf = &notice,
    };
    sync_app(&mixer_app, NULL);
    ui_app_run(&mixer_app);
    stop_audio(STOP_TESTS);
    audio_disconnect(&au);
    audio_deinit_global();
    return 0;
}
