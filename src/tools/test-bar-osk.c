/* Unit tests for bar.c OSK policy/dock loading, surface height & exclusive zone,
 * input-method-v2 3-state transitions, and quick-control slider/button geometry
 * without a live compositor. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fake_audio_pct = 50, fake_audio_muted = 0, fake_audio_set_calls = 0;
static int fake_bri_cur = 60, fake_bri_max = 100, fake_bri_set_calls = 0;
static int fake_bt_pwr = 1, fake_bt_power_calls = 0, fake_bt_connect_calls = 0;
static char fake_bt_last_path[128];
static int fake_bt_last_connect = -1;
static int fake_osk_panel_state = -1;
static int fake_audio_key_last = 0;
static char fake_win_prog[64], fake_win_target[128];
static int fake_win_calls = 0;
static int fake_overview_calls = 0;
static int fake_sig_last = 0;

static int test_kill(pid_t pid, int sig) { (void)pid; fake_sig_last = sig; return 0; }
static void test_overview_spawn(void) { fake_overview_calls++; }
static void test_seat_spawn(char *const argv[])
{
    if (argv[1] && strcmp(argv[1], "--window") == 0) {
        fake_win_calls++;
        snprintf(fake_win_prog, sizeof fake_win_prog, "%s", argv[2] ? argv[2] : "");
        snprintf(fake_win_target, sizeof fake_win_target, "%s", argv[3] ? argv[3] : "");
    }
}

#define BAR_SEAT_SPAWN test_seat_spawn
#define BAR_OVERVIEW_SPAWN test_overview_spawn
#define kill test_kill
#define base_audio_get test_audio_get
#define base_audio_set test_audio_set
#define base_audio_key test_audio_key
#define base_brightness_get test_brightness_get
#define base_brightness_set test_brightness_set
#define base_brightness_key test_brightness_key
#define base_bt_powered test_bt_powered
#define base_bt_set_power test_bt_set_power
#define base_bt_paired test_bt_paired
#define base_bt_connect test_bt_connect
#define panel_set_osk_state test_panel_set_osk_state
#define rc_read test_rc_read
#define rc_has test_rc_has
#define say test_say
#define uptime test_uptime
#define text_px test_text_px
#define panel_font test_panel_font
#define panel_fonts_reload test_panel_fonts_reload
#define panel_font_size test_panel_font_size
#define panel_fill test_panel_fill
#define panel_text test_panel_text
#define panel_text_width test_panel_text_width
#define panel_text_cut test_panel_text_cut
#define panel_text_fit test_panel_text_fit
#define panel_snapshot_take test_panel_snapshot_take
#define panel_snapshot_draw test_panel_snapshot_draw
#define panel_containers test_panel_containers
#define panel_containers_invalidate test_panel_containers_invalidate
#define main bar_main

static const char *const *fixture_rc;

#include "../progs/bar.c"
#undef main
#undef kill
#include "i18n-stub.h"

int base_audio_get(int *pct, int *muted)
{
    if (pct) *pct = fake_audio_pct;
    if (muted) *muted = fake_audio_muted;
    return 0;
}
int base_audio_set(int pct, int unmute)
{
    fake_audio_pct = pct;
    if (unmute) fake_audio_muted = 0;
    fake_audio_set_calls++;
    return 0;
}
int base_audio_key(int key, char *toast, size_t size)
{
    fake_audio_key_last = key;
    if (key == K_VOL_MUTE) fake_audio_muted = !fake_audio_muted;
    if (toast && size) snprintf(toast, size, "Vol %d%%", fake_audio_pct);
    return 0;
}
int base_brightness_get(int *cur, int *max_val)
{
    if (cur) *cur = fake_bri_cur;
    if (max_val) *max_val = fake_bri_max;
    return 0;
}
int base_brightness_set(int target, int max_ref)
{
    fake_bri_cur = max_ref > 0 ? (target * fake_bri_max + max_ref / 2) / max_ref : target;
    fake_bri_set_calls++;
    return 0;
}
int base_brightness_key(int key, char *toast, size_t size)
{
    (void)key;
    if (toast && size) snprintf(toast, size, "Bri %d%%", fake_bri_cur);
    return 0;
}
int base_bt_powered(void) { return fake_bt_pwr; }
int base_bt_set_power(int on)
{
    fake_bt_pwr = on ? 1 : 0;
    fake_bt_power_calls++;
    return 0;
}
void panel_set_osk_state(int state) { fake_osk_panel_state = state; }

static struct base_bt_device fixture_bt_devs[2] = {
    { .path = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_01", .name = "Headphones", .connected = 1 },
    { .path = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_02", .name = "Speaker", .connected = 0 },
};
static int fixture_bt_count = 2;

int base_bt_paired(struct base_bt_device *out, int max)
{
    int n = fixture_bt_count < max ? fixture_bt_count : max;
    for (int i = 0; i < n; i++) out[i] = fixture_bt_devs[i];
    return n;
}
int base_bt_connect(const char *path, int connect)
{
    snprintf(fake_bt_last_path, sizeof fake_bt_last_path, "%s", path ? path : "");
    fake_bt_last_connect = connect;
    fake_bt_connect_calls++;
    return 0;
}

void say(const char *fmt, ...) { (void)fmt; }
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    for (const char *const *p = fixture_rc; p && *p; p += 2) fn(p[0], p[1], arg);
    return 0;
}
int rc_has(const char *key)
{
    for (const char *const *p = fixture_rc; p && *p; p += 2)
        if (!strcmp(p[0], key)) return p[1][0] != '\0';
    return 0;
}
double uptime(void) { return 10.0; }
int text_px(double scale) { return (int)(18.0 * scale + 0.5); }
const struct panel_font *panel_font(int height, int bold) { (void)height; (void)bold; return NULL; }
int panel_fonts_reload(void) { return 0; }
void panel_font_size(const struct panel_font *font, int *w, int *h) { (void)font; *w = 9; *h = 18; }
void panel_fill(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh, uint32_t color)
{ (void)px; (void)w; (void)h; (void)stride; (void)x; (void)y; (void)bw; (void)bh; (void)color; }
void panel_text(uint32_t *px, int w, int h, int stride, int x, int y, const char *text,
                uint32_t fg, uint32_t bg, const struct panel_font *font)
{ (void)px; (void)w; (void)h; (void)stride; (void)x; (void)y; (void)text; (void)fg; (void)bg; (void)font; }
int panel_text_width(const char *text, const struct panel_font *font) { (void)font; return (int)strlen(text) * 9; }
size_t panel_text_cut(const char *text, int width, const struct panel_font *font)
{ (void)font; size_t n = (size_t)(width > 0 ? width / 9 : 0); return strlen(text) < n ? strlen(text) : n; }
void panel_text_fit(char *out, size_t size, const char *text, int width, const struct panel_font *font)
{ (void)width; (void)font; snprintf(out, size, "%.*s", (int)(size ? size - 1 : 0), text); }
void test_panel_snapshot_take(struct panel_snapshot *s, const char *title, const char *sub, const char *ime, int compact)
{ (void)title; (void)sub; (void)ime; (void)compact; *s = (struct panel_snapshot){ 0 }; }
void test_panel_snapshot_draw(const struct panel_snapshot *s, uint32_t *px, int w, int h, int stride,
                              int reserve, struct panel_layout *l)
{ (void)s; (void)px; (void)w; (void)h; (void)stride; (void)reserve; *l = (struct panel_layout){ 0 }; }
int panel_containers(const char *name, unsigned long long *ram) { (void)name; *ram = 0; return 0; }
void panel_containers_invalidate(void) {}

static const struct quick_hit *find_quick_hit(enum quick_hit_kind kind, int index)
{
    for (int i = 0; i < quick_st.nhits; i++) {
        if (quick_st.hits[i].kind == kind && quick_st.hits[i].index == index)
            return &quick_st.hits[i];
    }
    return NULL;
}

static void test_osk_policy_and_geometry(void)
{
    /* Default config: tablet policy, dock=1. */
    fixture_rc = NULL;
    osk_inited = 0;
    osk_config_reload();
    assert(osk_policy == OSK_POLICY_TABLET && osk_dock_pref == 1 && osk.dock == 1);
    assert(osk.vis == OSK_HIDDEN && fake_osk_panel_state == OSK_HIDDEN);

    int lh = -1, excl = -1;
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh, &excl);
    assert(lh == 0 && excl == 0);

    /* Docked OSK_BAR and OSK_FULL have exclusive_zone == logical_h. */
    osk_bar_toggle();
    assert(osk.vis == OSK_FULL && fake_osk_panel_state == OSK_FULL);
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh, &excl);
    assert(lh > 0 && excl == lh);

    /* Fractional scale 1.5x (180/120): logical height scales cleanly and stays docked. */
    int lh150 = 0, excl150 = 0;
    osk_logical_geometry(&osk, 1280, 720, 180, &lh150, &excl150);
    assert(lh150 > 0 && lh150 < 720 && excl150 == lh150);

    /* Floating mode (osk_dock="0"): logical_h > 0, exclusive_zone == 0. */
    static const char *const rc_float[] = { "osk", "on", "osk_dock", "0", NULL };
    fixture_rc = rc_float;
    osk_config_reload();
    assert(osk_policy == OSK_POLICY_ON && osk_dock_pref == 0 && osk.dock == 0);
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh, &excl);
    assert(lh > 0 && excl == 0);

    /* Policy "off" hides an open OSK on reload. */
    static const char *const rc_off[] = { "osk", "off", "osk_dock", "1", NULL };
    fixture_rc = rc_off;
    osk_config_reload();
    assert(osk_policy == OSK_POLICY_OFF && osk.vis == OSK_HIDDEN && fake_osk_panel_state == OSK_HIDDEN);
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh, &excl);
    assert(lh == 0 && excl == 0);

    puts("PASS OSK rc policy/dock reload and logical height / exclusive_zone (docked, float, hidden, scaled)");
}

static void test_input_method_transitions(void)
{
    static const char *const rc_tablet[] = { "osk", "tablet", "osk_dock", "1", NULL };
    fixture_rc = rc_tablet;
    osk_inited = 0;
    osk_config_reload();

    /* Laptop mode (tablet off): text-input activate does not pop up OSK. */
    bar_tablet_on = 0;
    im_on_activate(NULL, NULL);
    im_on_content_type(NULL, NULL, 0, 0);
    im_on_done(NULL, NULL);
    assert(osk.vis == OSK_HIDDEN && !im_password);

    /* Tablet mode: activate -> OSK_FULL; password/PIN purpose flags im_password. */
    bar_tablet_on = 1;
    im_on_activate(NULL, NULL);
    im_on_content_type(NULL, NULL, 0, BAR_TEXT_PURPOSE_PASSWORD);
    im_on_done(NULL, NULL);
    assert(osk.vis == OSK_FULL && im_password == 1 && fake_osk_panel_state == OSK_FULL);

    /* PIN purpose also sets im_password; normal clears it. */
    im_on_activate(NULL, NULL);
    im_on_content_type(NULL, NULL, 0, BAR_TEXT_PURPOSE_PIN);
    im_on_done(NULL, NULL);
    assert(im_password == 1);
    im_on_activate(NULL, NULL);
    im_on_content_type(NULL, NULL, 0, 0);
    im_on_done(NULL, NULL);
    assert(im_password == 0);

    /* Collapse to OSK_BAR (1-row accessory bar), then deactivate -> OSK_HIDDEN. */
    assert(osk_collapse(&osk) == 1 && osk.vis == OSK_BAR);
    osk_sync_surface();
    assert(fake_osk_panel_state == OSK_BAR);
    int lh_bar = 0, excl_bar = 0;
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh_bar, &excl_bar);
    assert(lh_bar > 0 && excl_bar == lh_bar);

    im_on_deactivate(NULL, NULL);
    im_on_done(NULL, NULL);
    assert(osk.vis == OSK_HIDDEN && fake_osk_panel_state == OSK_HIDDEN);

    /* Clicking PANEL_BLOCK_OSK toggles OSK on and off and updates panel state. */
    struct bar fake_bar = { 0 };
    fake_bar.l.w = 1920;
    fake_bar.l.h = 36;
    fake_bar.l.scale120 = 120;
    fake_bar.nstatus = 2;
    fake_bar.status[0] = (struct panel_hit){ .x0 = 900, .x1 = 960, .id = PANEL_BLOCK_OSK };
    fake_bar.status[1] = (struct panel_hit){ .x0 = 120, .x1 = 190, .id = PANEL_BLOCK_HOME };
    bar_click(&fake_bar, 920.0, 12.0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(osk.vis == OSK_FULL && fake_osk_panel_state == OSK_FULL);

    /* Dock toggle event preserves new state (no double-flip). */
    assert(osk.dock == 1);
    struct osk_event dock_ev = { .kind = OSK_EV_ACTION, .action = OSK_ACT_DOCK_TOGGLE, .arg = 0 };
    osk.dock = 0;
    osk_emit_cb(&dock_ev, NULL);
    assert(osk.dock == 0);
    dock_ev.arg = 1;
    osk.dock = 1;
    osk_emit_cb(&dock_ev, NULL);
    assert(osk.dock == 1);

    bar_click(&fake_bar, 920.0, 12.0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(osk.vis == OSK_HIDDEN && fake_osk_panel_state == OSK_HIDDEN);

    /* Clicking PANEL_BLOCK_HOME signals seat to return to Home. */
    fake_sig_last = 0;
    bar_click(&fake_bar, 150.0, 12.0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(fake_sig_last == SIGUSR1);

    puts("PASS input-method-v2 activate/content_type/done/deactivate 3-state transitions, dock toggle, and bar Home/OSK hits");
}

static void test_quick_popover_geometry_and_sliders(void)
{
    /* Slider percentage math: boundaries, midpoint, degenerate range. */
    assert(quick_slider_pct(100, 100, 300) == 0);
    assert(quick_slider_pct(50, 100, 300) == 0);
    assert(quick_slider_pct(200, 100, 300) == 50);
    assert(quick_slider_pct(300, 100, 300) == 100);
    assert(quick_slider_pct(400, 100, 300) == 100);
    assert(quick_slider_pct(150, 100, 300) == 25);
    assert(quick_slider_pct(100, 100, 100) == 0);

    /* Populate quick popover state and compute hitboxes without a compositor. */
    bar_tablet_capable = 1;
    bar_tablet_on = 0;
    fake_audio_pct = 40;
    fake_audio_muted = 0;
    fake_audio_set_calls = 0;
    fake_bri_cur = 70;
    fake_bri_max = 100;
    fake_bri_set_calls = 0;
    fake_bt_pwr = 1;
    fake_bt_power_calls = 0;
    fake_bt_connect_calls = 0;
    fake_win_calls = 0;
    fixture_bt_count = 2;

    quick_refresh_data();
    assert(quick_st.have_vol && quick_st.vol_pct == 40 && !quick_st.vol_muted);
    assert(quick_st.have_bri && quick_st.bri_pct == 70);
    assert(quick_st.bt_pwr == 1 && quick_st.bt_count == 2);

    int h120 = quick_layout_height(120);
    assert(h120 > 200);
    quick_paint_body(NULL, QUICK_LOGICAL_W, h120, 120);
    assert(quick_st.vol_track_x1 > quick_st.vol_track_x0);
    assert(quick_st.bri_track_x1 > quick_st.bri_track_x0);

    const struct quick_hit *vslider = find_quick_hit(QH_VOL_SLIDER, 0);
    const struct quick_hit *bslider = find_quick_hit(QH_BRI_SLIDER, 0);
    const struct quick_hit *vmute = find_quick_hit(QH_VOL_MUTE, 0);
    const struct quick_hit *bt_tog = find_quick_hit(QH_TOGGLE_BT, 0);
    const struct quick_hit *bt0 = find_quick_hit(QH_BT_DEVICE, 0);
    const struct quick_hit *bt1 = find_quick_hit(QH_BT_DEVICE, 1);
    const struct quick_hit *overview = find_quick_hit(QH_TOOL_OVERVIEW, 0);
    const struct quick_hit *mixer = find_quick_hit(QH_TOOL_MIXER, 0);
    const struct quick_hit *settings = find_quick_hit(QH_TOOL_SETTINGS, 0);
    assert(vslider && bslider && vmute && bt_tog && bt0 && bt1 && overview && mixer && settings);
    assert(find_quick_hit(QH_TOGGLE_TABLET, 0) && find_quick_hit(QH_TOGGLE_KBD, 0));
    assert(find_quick_hit(QH_ACT_LOCK, 0) && find_quick_hit(QH_ACT_HOME, 0));
    assert(find_quick_hit(QH_TOOL_BT, 0) && find_quick_hit(QH_TOOL_NET, 0));

    /* All hitboxes stay inside popover bounds and have positive area. */
    for (int i = 0; i < quick_st.nhits; i++) {
        const struct quick_hit *h = &quick_st.hits[i];
        assert(h->x0 >= 0 && h->x1 <= QUICK_LOGICAL_W && h->x0 < h->x1);
        assert(h->y0 >= 0 && h->y1 <= h120 && h->y0 < h->y1);
    }

    /* Simulate press + drag + release on volume and brightness sliders. */
    quick_shown = 1;
    quick_ovl.l.viewport = NULL;
    quick_ovl.scale120 = 120;
    int vmid_x = (quick_st.vol_track_x0 + quick_st.vol_track_x1) / 2;
    int vmid_y = (vslider->y0 + vslider->y1) / 2;
    quick_press((double)vmid_x, (double)vmid_y, 1);
    assert(quick_st.drag_kind == QH_VOL_SLIDER && fake_audio_pct == 50 && fake_audio_set_calls == 1);
    quick_drag((double)quick_st.vol_track_x1, (double)vmid_y);
    assert(fake_audio_pct == 100 && fake_audio_set_calls == 2);
    quick_release((double)quick_st.vol_track_x0, (double)vmid_y);
    assert(quick_st.drag_kind == QH_NONE && fake_audio_pct == 0);

    int bmid_x = (quick_st.bri_track_x0 + quick_st.bri_track_x1) / 2;
    int bmid_y = (bslider->y0 + bslider->y1) / 2;
    quick_press((double)bmid_x, (double)bmid_y, 0);
    assert(quick_st.drag_kind == QH_BRI_SLIDER && fake_bri_cur == 50 && fake_bri_set_calls == 1);
    quick_release((double)quick_st.bri_track_x1, (double)bmid_y);
    assert(quick_st.drag_kind == QH_NONE && fake_bri_cur == 100);

    /* Bluetooth power toggle and paired device disconnect/connect. */
    quick_activate_hit(bt_tog);
    assert(fake_bt_power_calls == 1 && fake_bt_pwr == 0 && quick_st.bt_pwr == 0);
    quick_activate_hit(bt0);
    assert(fake_bt_connect_calls == 1 && fake_bt_last_connect == 0 &&
           strcmp(fake_bt_last_path, fixture_bt_devs[0].path) == 0);
    quick_activate_hit(bt1);
    assert(fake_bt_connect_calls == 2 && fake_bt_last_connect == 1 &&
           strcmp(fake_bt_last_path, fixture_bt_devs[1].path) == 0);

    /* Mute, Lock, Home, Overview, and Mixer buttons work as expected. */
    quick_activate_hit(vmute);
    assert(fake_audio_key_last == K_VOL_MUTE && fake_audio_muted == 1);
    quick_activate_hit(find_quick_hit(QH_ACT_LOCK, 0));
    assert(!quick_shown && fake_sig_last == SIGUSR2);
    quick_shown = 1;
    quick_activate_hit(find_quick_hit(QH_ACT_HOME, 0));
    assert(!quick_shown && fake_sig_last == SIGUSR1);
    quick_shown = 1;
    fake_overview_calls = 0;
    quick_activate_hit(overview);
    assert(!quick_shown && fake_overview_calls == 1);
    quick_shown = 1;
    quick_activate_hit(mixer);
    assert(!quick_shown && fake_win_calls == 1 && strcmp(fake_win_prog, "mixer") == 0);
    assert(fake_win_target[0] == '\0');

    puts("PASS quick control popover layout, slider drag math, BT actions, and tool launchers");
}

int main(void)
{
    test_osk_policy_and_geometry();
    test_input_method_transitions();
    test_quick_popover_geometry_and_sliders();
    return 0;
}
