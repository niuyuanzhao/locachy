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
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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
enum mixer_btn { BTN_DEFAULT = 1, BTN_MUTE, BTN_TEST, BTN_ROUTE, BTN_PROFILE, BTN_RECONNECT, BTN_HELP };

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

static int drag_row = -1, quit_asked, notice_role = THEME_ACCENT_TEXT;
static char notice[320];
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

__attribute__((format(printf, 2, 3)))
static void say_notice(int role, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice, sizeof notice, fmt, ap);
    va_end(ap);
    notice_role = role;
}

static void rebuild_tab(void)
{
    tab_count = 0;
    if (cur_tab == TAB_PROFILES) {
        for (int i = 0; i < au.ndevices && tab_count < AUDIO_MAX_NODES; i++) tab_items[tab_count++] = i;
    } else {
        for (int i = 0; i < au.nnodes && tab_count < AUDIO_MAX_NODES; i++)
            if (au.nodes[i].kind == tab_kinds[cur_tab]) tab_items[tab_count++] = i;
    }
    int matched = -1;
    for (int i = 0; tab_sel_id[cur_tab] && i < tab_count; i++) {
        uint32_t id = cur_tab == TAB_PROFILES ? au.devices[tab_items[i]].id : au.nodes[tab_items[i]].id;
        if (id == tab_sel_id[cur_tab]) { matched = i; break; }
    }
    tab_sel[cur_tab] = matched >= 0 ? matched : base_clamp(tab_sel[cur_tab], 0, tab_count > 0 ? tab_count - 1 : 0);
    tab_sel_id[cur_tab] = tab_count > 0 ?
        (cur_tab == TAB_PROFILES ? au.devices[tab_items[tab_sel[cur_tab]]].id : au.nodes[tab_items[tab_sel[cur_tab]]].id) : 0;
    if (drag_row >= tab_count) drag_row = -1;
}

static struct audio_node *selected_node(void)
{
    return (cur_tab != TAB_PROFILES && tab_count > 0 && tab_sel[cur_tab] >= 0 && tab_sel[cur_tab] < tab_count)
           ? &au.nodes[tab_items[tab_sel[cur_tab]]] : NULL;
}

static void stop_tests(int sound, int mic, int show_done)
{
    if (sound) {
        int was = audio_test_end(&au);
        if (au.test_err[0]) {
            say_notice(THEME_ERROR, _("Speaker test failed: %s"), au.test_err);
            au.test_err[0] = '\0';
        } else if (was && show_done) {
            say_notice(THEME_ACCENT_TEXT, "%s", _("Speaker test finished."));
        }
    }
    if (mic) {
        int was = mic_test_active;
        mic_test_active = 0;
        mic_test_id = 0;
        mic_test_until_ms = 0;
        if (mon_is_mic_test) {
            audio_stream_stop(&au, 1);
            mon_node_id = 0;
            mon_is_mic_test = 0;
        }
        if (was && show_done) say_notice(THEME_ACCENT_TEXT, "%s", _("Microphone check stopped."));
    }
}

static void sync_monitor(void)
{
    if (!au.connected) {
        if (mon_node_id) { audio_stream_stop(&au, 1); mon_node_id = 0; mon_is_mic_test = 0; }
        mic_test_active = 0;
        return;
    }
    struct audio_node *n = selected_node();
    if (mic_test_active) {
        if (cur_tab != TAB_INPUTS || !n || n->id != mic_test_id || base_monotonic_ms() >= mic_test_until_ms) {
            stop_tests(0, 1, 1);
        } else {
            if (mon_node_id != n->id || !mon_is_mic_test) {
                if (audio_stream_start(&au, 1, n->id, n->name, 0, 0) == 0) {
                    mon_node_id = n->id;
                    mon_is_mic_test = 1;
                } else {
                    mic_test_active = 0;
                    say_notice(THEME_ERROR, _("Cannot start microphone check on %s."), n->label);
                }
            }
            return;
        }
    }
    if (n && n->state == AUDIO_STATE_RUNNING && n->name[0]) {
        if ((mon_node_id != n->id || mon_is_mic_test) &&
            audio_stream_start(&au, 1, n->id, n->name, n->kind == AUDIO_NODE_SINK ? 1 : 0, 1) == 0) {
            mon_node_id = n->id;
            mon_is_mic_test = 0;
        }
    } else if (mon_node_id) {
        audio_stream_stop(&au, 1);
        mon_node_id = 0;
        mon_is_mic_test = 0;
    }
}

static void toggle_test_action(void)
{
    if (!au.connected) { say_notice(THEME_ERROR, "%s", _("Audio service is not connected.")); return; }
    struct audio_node *n = selected_node();
    if (cur_tab == TAB_OUTPUTS) {
        if (au.test.stage != AUDIO_TEST_IDLE) {
            stop_tests(1, 0, 0);
            say_notice(THEME_ACCENT_TEXT, "%s", _("Speaker test stopped."));
            return;
        }
        if (!n) { say_notice(THEME_ERROR, "%s", _("No output device selected.")); return; }
        stop_tests(0, 1, 0);
        char lbl[160];
        audio_format_label(&au, n, lbl, sizeof lbl);
        if (audio_test_begin(&au, n->id, n->name, lbl) < 0)
            say_notice(THEME_ERROR, _("Cannot start speaker test on %s."), lbl);
    } else if (cur_tab == TAB_INPUTS) {
        if (mic_test_active) { stop_tests(0, 1, 1); return; }
        if (!n) { say_notice(THEME_ERROR, "%s", _("No input device selected.")); return; }
        stop_tests(1, 0, 0);
        mic_test_active = 1;
        mic_test_id = n->id;
        mic_test_until_ms = base_monotonic_ms() + 10000;
        sync_monitor();
    } else {
        say_notice(THEME_ACCENT_TEXT, "%s", _("Switch to Outputs to test speakers or Inputs to check a microphone."));
    }
}

static void apply_node_prop(struct audio_node *n, int set_mute, int val)
{
    if (!n) return;
    int v = set_mute ? !audio_node_is_muted(&au, n) : base_clamp(val, 0, AUDIO_VOL_MAX);
    if (audio_set_prop(&au, n->id, set_mute, v) < 0)
        say_notice(THEME_ERROR, set_mute ? _("Could not change mute for %s.") : _("Could not change volume for %s."), n->label);
}

static void set_selected_default(void)
{
    struct audio_node *n = selected_node();
    if (!n || (n->kind != AUDIO_NODE_SINK && n->kind != AUDIO_NODE_SOURCE)) return;
    if (audio_set_default(&au, n->kind, n->name) < 0) {
        say_notice(THEME_ERROR, _("Could not set default %s."), n->kind == AUDIO_NODE_SINK ? _("output") : _("input"));
        return;
    }
    char lbl[192];
    audio_format_label(&au, n, lbl, sizeof lbl);
    say_notice(THEME_ACCENT_TEXT, n->kind == AUDIO_NODE_SINK ? _("Default output set to %s.") : _("Default input set to %s."), lbl);
}

static void pick_route(struct ui_app *app)
{
    struct audio_node *s = selected_node();
    if (!s || (s->kind != AUDIO_NODE_PLAYBACK && s->kind != AUDIO_NODE_RECORDING)) return;
    enum audio_node_kind want = s->kind == AUDIO_NODE_PLAYBACK ? AUDIO_NODE_SINK : AUDIO_NODE_SOURCE;
    const struct audio_node *cur = audio_resolve_stream_target(&au, s, NULL, 0);
    const char *ov = audio_meta_target_get(&au, s->id);
    const char *items[AUDIO_MAX_NODES + 2];
    char labels[AUDIO_MAX_NODES + 1][224];
    int target_idx[AUDIO_MAX_NODES], n = 0;
    snprintf(labels[0], sizeof labels[0], "%s%s", _("Default (automatic)"), !ov[0] ? _(" (current)") : "");
    items[n++] = labels[0];
    for (int i = 0; i < au.nnodes && n < AUDIO_MAX_NODES + 1; i++)
        if (au.nodes[i].kind == want) {
            char nl[192];
            audio_format_label(&au, &au.nodes[i], nl, sizeof nl);
            int is_cur = ov[0] && cur && cur->id == au.nodes[i].id;
            snprintf(labels[n], sizeof labels[n], "%s%s", nl, is_cur ? _(" (current)") : "");
            target_idx[n - 1] = i;
            items[n] = labels[n];
            n++;
        }
    items[n] = NULL;
    int ch = ui_menu(app->layout.body.col + 4, app->layout.body.row + tab_sel[cur_tab] - app->list_top, items);
    if (ch == UI_MENU_QUIT) { quit_asked = 1; return; }
    if (ch < 0) return;
    const char *target = ch == 0 ? NULL : au.nodes[target_idx[ch - 1]].name;
    if (audio_set_route(&au, s->id, target) < 0) say_notice(THEME_ERROR, _("Could not route %s."), s->label);
    else say_notice(THEME_ACCENT_TEXT, _("Routed %s to %s."), s->label, labels[ch]);
}

static void change_profile(struct ui_app *app, int dir)
{
    if (cur_tab != TAB_PROFILES || tab_count <= 0 || tab_sel[cur_tab] < 0 || tab_sel[cur_tab] >= tab_count) return;
    struct audio_device *d = &au.devices[tab_items[tab_sel[cur_tab]]];
    if (d->nprofiles <= 0) { if (!dir) say_notice(THEME_ACCENT_TEXT, "%s", _("No profiles reported for this device.")); return; }
    int ch = -1;
    if (dir == 0) {
        const char *items[AUDIO_MAX_PROFILES + 1];
        char labels[AUDIO_MAX_PROFILES][208];
        for (int i = 0; i < d->nprofiles; i++) {
            const struct audio_profile *p = &d->profiles[i];
            snprintf(labels[i], sizeof labels[i], "%s%s%s", p->desc,
                     p->index == d->active_profile ? _(" (current)") : "", p->available == 1 ? _(" [unavailable]") : "");
            items[i] = labels[i];
        }
        items[d->nprofiles] = NULL;
        ch = ui_menu(app->layout.body.col + 4, app->layout.body.row + tab_sel[cur_tab] - app->list_top, items);
        if (ch == UI_MENU_QUIT) { quit_asked = 1; return; }
    } else if (d->nprofiles > 1) {
        int cur = -1, any = 0;
        for (int i = 0; i < d->nprofiles; i++) {
            if (d->profiles[i].index == d->active_profile) cur = i;
            if (d->profiles[i].available != 1) any = 1;
        }
        int next = cur < 0 ? 0 : cur;
        for (int s = 0; s < d->nprofiles; s++) {
            next = (next + (dir < 0 ? d->nprofiles - 1 : 1)) % d->nprofiles;
            if (!any || d->profiles[next].available != 1) break;
        }
        if (next != cur) ch = next;
    }
    if (ch < 0 || ch >= d->nprofiles) return;
    const struct audio_profile *p = &d->profiles[ch];
    if (audio_set_profile(&au, d->id, p->index) < 0) say_notice(THEME_ERROR, _("Could not set profile on %s."), d->label);
    else say_notice(THEME_ACCENT_TEXT, _("Profile for %s set to %s."), d->label, p->desc);
}

static void do_reconnect(void)
{
    stop_tests(1, 1, 0);
    if (mon_node_id) { audio_stream_stop(&au, 1); mon_node_id = 0; mon_is_mic_test = 0; }
    if (audio_connect(&au) == 0) {
        (void)audio_iterate(&au);
        say_notice(THEME_ACCENT_TEXT, "%s", _("Connected to audio service."));
    } else {
        say_notice(THEME_ERROR, _("Audio service unavailable: %s"), au.conn_err[0] ? au.conn_err : _("not running"));
    }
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
    char line[384], fit[384];
    screen_fill(area.col, area.row, area.cols, 1, BAR_BG);
    if (!au.connected) {
        if (au.conn_err[0]) snprintf(line, sizeof line, _(" Audio service unavailable (%s) — press r to reconnect"), au.conn_err);
        else snprintf(line, sizeof line, "%s", _(" Audio service unavailable — press r to reconnect"));
        ui_fit(fit, sizeof fit, line, area.cols, 0);
        screen_text(area.col, area.row, fit, ERROR, BAR_BG);
    } else {
        const struct audio_node *ds = audio_find_by_ref(&au, audio_default_name(&au, AUDIO_NODE_SINK), AUDIO_NODE_SINK);
        const struct audio_node *di = audio_find_by_ref(&au, audio_default_name(&au, AUDIO_NODE_SOURCE), AUDIO_NODE_SOURCE);
        char slbl[160], ilbl[160], svol[24] = "", ivol[24] = "";
        if (ds) {
            audio_format_label(&au, ds, slbl, sizeof slbl);
            if (audio_node_is_muted(&au, ds)) snprintf(svol, sizeof svol, " %s", _("[MUTE]"));
            else snprintf(svol, sizeof svol, " [%d%%]", audio_node_volume_pct(&au, ds));
        } else base_copy_z(slbl, sizeof slbl, _("none"));
        if (di) {
            audio_format_label(&au, di, ilbl, sizeof ilbl);
            if (audio_node_is_muted(&au, di)) snprintf(ivol, sizeof ivol, " %s", _("[MUTE]"));
            else snprintf(ivol, sizeof ivol, " [%d%%]", audio_node_volume_pct(&au, di));
        } else base_copy_z(ilbl, sizeof ilbl, _("none"));
        snprintf(line, sizeof line, _(" Default out: %s%s   Default in: %s%s"), slbl, svol, ilbl, ivol);
        ui_fit(fit, sizeof fit, line, area.cols, 0);
        screen_text(area.col, area.row, fit, ACCENT_TEXT, BAR_BG);
    }
    if (area.rows > 1) {
        int r1 = area.row + 1;
        screen_fill(area.col, r1, area.cols, 1, BG);
        struct mixer_cols c = calc_cols(cur_tab, area.cols);
        static const char *const hdrs[NTABS] = { N_("Output Device"), N_("Input Device"), N_("Playback Stream"), N_("Recording Stream"), N_("Device") };
        ui_fit(fit, sizeof fit, _(hdrs[cur_tab]), c.name_w, 0);
        screen_text(area.col + c.name_x, r1, fit, DIM, BG);
        if (c.target_w) {
            ui_fit(fit, sizeof fit, cur_tab == TAB_PROFILES ? _("Active Profile") : cur_tab == TAB_PLAYBACK ? _("Output") : _("Input"), c.target_w, 0);
            screen_text(area.col + c.target_x, r1, fit, DIM, BG);
        }
        if (cur_tab != TAB_PROFILES) screen_text(area.col + c.vol_x, r1, _("Volume"), DIM, BG);
        if (c.stat_w) screen_text(area.col + c.stat_x, r1, cur_tab == TAB_PROFILES ? _("Profiles") : _("Level"), DIM, BG);
    }
    if (tab_count == 0 && mixer_app.layout.body.rows > 0) {
        static const char *const empties[NTABS] = {
            N_("No output devices found."), N_("No input devices found."),
            N_("No active playback streams."), N_("No active recording streams."), N_("No audio devices found."),
        };
        ui_fit(fit, sizeof fit, !au.connected ? _("Audio service is not connected. Press r to reconnect.") : _(empties[cur_tab]),
               area.cols > 4 ? area.cols - 4 : 1, 0);
        screen_text(area.col + 2, mixer_app.layout.body.row + (mixer_app.layout.body.rows > 1 ? 1 : 0), fit, au.connected ? DIM : ERROR, BG);
    }
}

static void draw_row_cb(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused; (void)arg;
    if (i < 0 || i >= tab_count) return;
    uint32_t row_bg = selected ? SEL_BG : BG;
    screen_fill(area.col, area.row, area.cols, 1, row_bg);
    if (selected) screen_text(area.col + 1, area.row, "\xe2\x96\xb8", ACCENT_TEXT, row_bg);
    struct mixer_cols c = calc_cols(cur_tab, area.cols);
    char txt[256], fit[256];

    if (cur_tab == TAB_PROFILES) {
        const struct audio_device *d = &au.devices[tab_items[i]];
        ui_fit(fit, sizeof fit, d->label, c.name_w, 0);
        screen_text(area.col + c.name_x, area.row, fit, FG, row_bg);
        const char *pdesc = _("Off / unknown");
        for (int k = 0; k < d->nprofiles; k++) if (d->profiles[k].index == d->active_profile) { pdesc = d->profiles[k].desc; break; }
        snprintf(txt, sizeof txt, "[%s]", pdesc);
        ui_fit(fit, sizeof fit, txt, c.target_w, 0);
        screen_text(area.col + c.target_x, area.row, fit, ACCENT_TEXT, row_bg);
        if (c.stat_w) {
            snprintf(txt, sizeof txt, _("(%d profiles)"), d->nprofiles);
            ui_fit(fit, sizeof fit, txt, c.stat_w, 0);
            screen_text(area.col + c.stat_x, area.row, fit, DIM, row_bg);
        }
        return;
    }

    const struct audio_node *n = &au.nodes[tab_items[i]];
    int vis_row = i - mixer_app.list_top;
    if (c.badge_w) {
        const char *def = audio_default_name(&au, n->kind);
        if (def[0] && strcmp(n->name, def) == 0) {
            ui_fit(fit, sizeof fit, _("[DEFAULT]"), c.badge_w, 0);
            screen_text(area.col + c.badge_x, area.row, fit, ON_ACCENT, ACCENT);
        }
    }
    audio_format_label(&au, n, txt, sizeof txt);
    ui_fit(fit, sizeof fit, txt, c.name_w, 0);
    screen_text(area.col + c.name_x, area.row, fit, FG, row_bg);

    if (c.target_w) {
        char tgt[192] = "";
        const struct audio_node *peer = audio_resolve_stream_target(&au, n, tgt, sizeof tgt);
        if (peer) audio_format_label(&au, peer, tgt, sizeof tgt);
        snprintf(txt, sizeof txt, "\xe2\x86\x92 %s", tgt[0] ? tgt : _("Default"));
        ui_fit(fit, sizeof fit, txt, c.target_w, 0);
        screen_text(area.col + c.target_x, area.row, fit, DIM, row_bg);
    }

    int muted = audio_node_is_muted(&au, n), pct = audio_node_volume_pct(&au, n);
    if (muted) base_copy_z(txt, sizeof txt, _("[MUTE]")); else snprintf(txt, sizeof txt, "[%3d%%]", pct);
    ui_fit(fit, sizeof fit, txt, c.vol_w, 0);
    screen_text(area.col + c.vol_x, area.row, fit, muted ? ERROR : (pct > 100 ? WARN : FG), row_bg);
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
            ui_fit(fit, sizeof fit, n->state == AUDIO_STATE_RUNNING ? _("Active") : _("Idle"), c.stat_w, 0);
            screen_text(area.col + c.stat_x, area.row, fit, n->state == AUDIO_STATE_RUNNING ? OK : DIM, row_bg);
        }
    }
}

static void sync_app(struct ui_app *app)
{
    if (app->tab_sel == (int)cur_tab && app->list_top >= 0) tab_top[cur_tab] = app->list_top;
    rebuild_tab();
    sync_monitor();

    if (au.test.stage != AUDIO_TEST_IDLE) {
        const struct audio_node *n = audio_find_node(&au, au.test.target_id);
        int muted = n ? audio_node_is_muted(&au, n) : 0, pct = n ? audio_node_volume_pct(&au, n) : 100;
        const char *warn = muted ? _(" (muted — press m)") : pct == 0 ? _(" (0% — press Right)") : "";
        if (au.test.stage == AUDIO_TEST_LEFT)
            say_notice(THEME_ACCENT_TEXT, _("Testing Left channel on %s  [L \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88] [R \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7]%s"),
                       au.test.target_label, warn);
        else if (au.test.stage == AUDIO_TEST_RIGHT)
            say_notice(THEME_ACCENT_TEXT, _("Testing Right channel on %s  [L \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7] [R \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88]%s"),
                       au.test.target_label, warn);
        else
            say_notice(THEME_ACCENT_TEXT, _("Testing speakers on %s  [L \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7] [R \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7]%s"),
                       au.test.target_label, warn);
    } else if (mic_test_active) {
        const struct audio_node *n = audio_find_node(&au, mic_test_id);
        int lit = base_clamp((int)lround((double)(n ? n->peak : 0.0f) * 10.0), 0, 10);
        char meter[48]; size_t pos = 0;
        for (int i = 0; i < 10 && pos + 4 < sizeof meter; i++) {
            const char *g = i < lit ? "\xe2\x96\x88" : "\xc2\xb7";
            size_t gl = strlen(g); memcpy(meter + pos, g, gl); pos += gl;
        }
        meter[pos] = '\0';
        say_notice(THEME_SUCCESS, _("Listening to %s  [%s]  (press t or Esc to stop)"), n ? n->label : _("microphone"), meter);
    }

    app->tab_sel = (int)cur_tab; app->list_count = tab_count;
    app->list_sel = tab_sel[cur_tab]; app->list_top = tab_top[cur_tab];
    app->notice = notice; app->notice_role = notice_role;
    int fd = audio_poll_fd(&au);
    if (fd >= 0) { pw_pfd = (struct pollfd){ .fd = fd, .events = POLLIN }; app->extra_fds = &pw_pfd; app->nextra_fds = 1; }
    else { app->extra_fds = NULL; app->nextra_fds = 0; }
    int any_peak = 0;
    for (int i = 0; i < au.nnodes; i++) if (au.nodes[i].peak > 0.0f) { any_peak = 1; break; }
    app->timeout_ms = (au.test.stage != AUDIO_TEST_IDLE || mic_test_active || any_peak) ? 50 : -1;

    static struct ui_app_button btns[6];
    int nb = 0;
    if (!au.connected) {
        btns[nb++] = (struct ui_app_button){ BTN_RECONNECT, _("r: reconnect"), 1 };
    } else if (cur_tab == TAB_OUTPUTS || cur_tab == TAB_INPUTS) {
        btns[nb++] = (struct ui_app_button){ BTN_DEFAULT, _("Enter: default"), 1 };
        btns[nb++] = (struct ui_app_button){ BTN_MUTE, _("m: mute"), 1 };
        btns[nb++] = (struct ui_app_button){ BTN_TEST, cur_tab == TAB_OUTPUTS
            ? (au.test.stage != AUDIO_TEST_IDLE ? _("t: stop test") : _("t: test L/R"))
            : (mic_test_active ? _("t: stop check") : _("t: mic check")), 1 };
    } else if (cur_tab == TAB_PLAYBACK || cur_tab == TAB_RECORDING) {
        btns[nb++] = (struct ui_app_button){ BTN_ROUTE, _("Enter: route"), 1 };
        btns[nb++] = (struct ui_app_button){ BTN_MUTE, _("m: mute"), 1 };
    } else {
        btns[nb++] = (struct ui_app_button){ BTN_PROFILE, _("Enter: profile"), 1 };
    }
    btns[nb++] = (struct ui_app_button){ BTN_HELP, _("F1: help"), 1 };
    app->buttons = btns; app->nbuttons = nb;
    app->footer = cur_tab == TAB_PROFILES ? _("Tab: section  Left/Right: profile  Ctrl+Q: quit")
                                          : _("Tab: section  Left/Right: volume  Ctrl+Q: quit");
}

/* --- Event handlers --- */

static void help_cb(void *arg) { (void)arg; if (ui_help(_("Mixer keys"), mixer_keys) == ACT_QUIT) quit_asked = 1; }

static int mixer_quit(void *arg)
{
    (void)arg;
    stop_tests(1, 1, 0);
    audio_stream_stop(&au, 1);
    mon_node_id = 0;
    return 1;
}

static void switch_tab(enum mixer_tab next)
{
    if (next == cur_tab) return;
    tab_top[cur_tab] = mixer_app.list_top;
    stop_tests(1, 1, 0);
    drag_row = -1;
    cur_tab = next;
}

static void set_bar_volume(struct ui_app *app, int row, int col)
{
    if (cur_tab == TAB_PROFILES || row < 0 || row >= tab_count) return;
    struct mixer_cols c = calc_cols(cur_tab, app->layout.body.cols);
    if (c.bar_w <= 1) return;
    int rel = base_clamp(col - (app->layout.body.col + c.bar_x), 0, c.bar_w - 1);
    apply_node_prop(&au.nodes[tab_items[row]], 0, (rel * AUDIO_VOL_MAX + (c.bar_w - 1) / 2) / (c.bar_w - 1));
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
        set_bar_volume(app, drag_row, e->col);
        sync_app(app);
        return UI_APP_REDRAW;
    }
    if ((pk == UI_POINTER_CLICK || pk == UI_POINTER_DOUBLE || pk == UI_POINTER_PRESS) && e->button == BTN_LEFT && cur_tab != TAB_PROFILES) {
        int hit = in->pointer.hit, is_bar = hit >= HIT_BAR && hit < HIT_BAR + 256, is_mute = hit >= HIT_MUTE && hit < HIT_MUTE + 256;
        if (is_bar || is_mute) {
            int idx = app->list_top + (hit - (is_bar ? HIT_BAR : HIT_MUTE));
            if (idx >= 0 && idx < tab_count) {
                tab_sel[cur_tab] = app->list_sel = idx;
                tab_sel_id[cur_tab] = au.nodes[tab_items[idx]].id;
                if (is_bar) { drag_row = idx; set_bar_volume(app, idx, e->col); }
                else apply_node_prop(&au.nodes[tab_items[idx]], 1, 0);
                sync_app(app); return UI_APP_REDRAW;
            }
        }
    }
    return UI_APP_PASS;
}

static int mixer_on_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                          const struct ui_pointer *ptr, void *arg)
{
    (void)ptr; (void)arg;
    tab_sel[cur_tab] = app->list_sel; tab_top[cur_tab] = app->list_top;
    if (tab_sel[cur_tab] >= 0 && tab_sel[cur_tab] < tab_count) {
        int idx = tab_items[tab_sel[cur_tab]];
        tab_sel_id[cur_tab] = cur_tab == TAB_PROFILES ? au.devices[idx].id : au.nodes[idx].id;
    }
    switch (ev) {
    case UI_APP_EV_SHOWN: (void)audio_iterate(&au); sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_TAB: if (index >= 0 && index < NTABS) switch_tab((enum mixer_tab)index); sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_SELECT:
        tab_sel[cur_tab] = index;
        if (index >= 0 && index < tab_count) {
            int idx = tab_items[index];
            tab_sel_id[cur_tab] = cur_tab == TAB_PROFILES ? au.devices[idx].id : au.nodes[idx].id;
        }
        sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_ACTIVATE:
        if (cur_tab == TAB_OUTPUTS || cur_tab == TAB_INPUTS) set_selected_default();
        else if (cur_tab == TAB_PLAYBACK || cur_tab == TAB_RECORDING) pick_route(app);
        else change_profile(app, 0);
        if (quit_asked) return UI_APP_QUIT;
        sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_BUTTON:
        if (index == BTN_DEFAULT) set_selected_default();
        else if (index == BTN_MUTE) apply_node_prop(selected_node(), 1, 0);
        else if (index == BTN_TEST) toggle_test_action();
        else if (index == BTN_ROUTE) pick_route(app);
        else if (index == BTN_PROFILE) change_profile(app, 0);
        else if (index == BTN_RECONNECT) do_reconnect();
        else if (index == BTN_HELP) help_cb(NULL);
        if (quit_asked) return UI_APP_QUIT;
        sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_CANCEL:
        if (au.test.stage != AUDIO_TEST_IDLE || mic_test_active) {
            stop_tests(1, 1, 0); say_notice(THEME_ACCENT_TEXT, "%s", _("Stopped."));
            sync_app(app); return UI_APP_REDRAW;
        }
        return UI_APP_CONT;
    case UI_APP_EV_KEY: {
        int act = key_list_action(key, mods), step = (mods & KEYS_SHIFT) ? 1 : 5;
        if (act == ACT_HELP) { help_cb(NULL); return quit_asked ? UI_APP_QUIT : UI_APP_REDRAW; }
        if (act == ACT_NEXT_TAB || act == ACT_NEXT_FIELD || act == ACT_PREV_TAB || act == ACT_PREV_FIELD)
            switch_tab((enum mixer_tab)((cur_tab + ((act == ACT_NEXT_TAB || act == ACT_NEXT_FIELD) ? 1 : NTABS - 1)) % NTABS));
        else if (act == ACT_RELOAD) do_reconnect();
        else if (mods & (KEYS_ALT | KEYS_META | KEYS_CTRL)) return UI_APP_CONT;
        else if (key >= '1' && key <= '5') switch_tab((enum mixer_tab)(key - '1'));
        else if (key == 'r') do_reconnect();
        else if (key == 't') toggle_test_action();
        else if (key == K_LEFT || key == '-' || key == '_') {
            if (cur_tab == TAB_PROFILES) change_profile(app, -1);
            else { struct audio_node *n = selected_node(); if (n) apply_node_prop(n, 0, audio_node_volume_pct(&au, n) - step); }
        } else if (key == K_RIGHT || key == '+' || key == '=') {
            if (cur_tab == TAB_PROFILES) change_profile(app, 1);
            else { struct audio_node *n = selected_node(); if (n) apply_node_prop(n, 0, audio_node_volume_pct(&au, n) + step); }
        } else if (key == 'm' || key == ' ') {
            if (cur_tab != TAB_PROFILES) apply_node_prop(selected_node(), 1, 0);
        } else return UI_APP_CONT;
        sync_app(app); return UI_APP_REDRAW;
    }
    default: return UI_APP_CONT;
    }
}

static int mixer_on_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t nfds, void *arg)
{
    (void)fds; (void)nfds; (void)arg;
    int dirty = 0;
    if (why == UI_WAKE_FD) dirty = audio_iterate(&au);
    else if (au.dirty) { au.dirty = 0; dirty = 1; }
    if (dirty) { sync_app(app); return UI_APP_REDRAW; }
    return UI_APP_CONT;
}

static int mixer_on_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    if (quit_asked) return UI_APP_QUIT;
    int dirty = au.dirty; au.dirty = 0;
    int64_t now = base_monotonic_ms(), dt = last_tick_ms ? now - last_tick_ms : 0;
    if (dt < 0) dt = 0;
    last_tick_ms = now;
    if (audio_test_tick(&au, now)) {
        if (au.test_err[0]) {
            say_notice(THEME_ERROR, _("Speaker test failed: %s"), au.test_err);
            au.test_err[0] = '\0';
        } else {
            say_notice(THEME_ACCENT_TEXT, "%s", _("Speaker test finished."));
        }
        dirty = 1;
    }
    if (mic_test_active && now >= mic_test_until_ms) { stop_tests(0, 1, 1); dirty = 1; }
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
    if (au.test.stage != AUDIO_TEST_IDLE || mic_test_active) dirty = 1;
    sync_app(app);
    if (dirty) app->dirty = 1;
    return UI_APP_CONT;
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    if (!au.ops) audio_init(&au);
    quit_asked = 0; last_tick_ms = base_monotonic_ms();
    screen_open(BASE_FONT); keys_open();
    if (audio_connect(&au) < 0)
        say_notice(THEME_ERROR, _("Audio service unavailable: %s"), au.conn_err[0] ? au.conn_err : _("not running"));
    mixer_app = (struct ui_app){
        .bar_title = _("mixer"), .tab_count = NTABS, .tab_label = tab_label_cb,
        .header_rows = 2, .draw_header = draw_header_cb, .draw_row = draw_row_cb,
        .wheel_moves_sel = 1, .focus = UI_FOCUS_LIST, .timeout_ms = -1,
        .on_tick = mixer_on_tick, .on_wake = mixer_on_wake, .on_input = mixer_on_input,
        .on_event = mixer_on_event, .on_help = help_cb, .on_quit = mixer_quit,
    };
    sync_app(&mixer_app);
    ui_app_run(&mixer_app);
    stop_tests(1, 1, 0);
    audio_disconnect(&au);
    audio_deinit_global();
    return 0;
}
