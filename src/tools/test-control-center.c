/* Shared Control Center (base/control-center.c) unit tests:
 * rc.conf control_center_items parsing/formatting, hardware/config visibility,
 * volume/brightness sliders, KDE-style volume feedback (slider release and -/+),
 * audio output dropdown, decoupled Auto-Rotate and Built-in Input toggles
 * writing rc.conf atomically, the Keep awake toggle and its state file,
 * Bluetooth controls, header Edit/Close, narrow clamping, and empty ("none")
 * state. No compositor or hardware required. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "control-center.h"
#include "panel.h"

static char fx_root[256];
static char fx_rc[320];
static char fx_tablet[320];
static char fx_iio[320];
static char fx_awake[320];

#undef RC_CONF
#define RC_CONF fx_rc
#undef TABLET_STATE
#define TABLET_STATE fx_tablet
#undef KEEP_AWAKE_STATE
#define KEEP_AWAKE_STATE fx_awake
#undef CC_IIO_DIR
#define CC_IIO_DIR fx_iio

#include "../base/rc.c"
#include "../base/font.c"
#include "../base/psf.c"
#include "../base/text.c"
#include "../base/panel.c"
#include "../base/control-center-items.c"
#include "../base/control-center.c"
#include "i18n-stub.h"

static int fake_have_vol = 1, fake_vol = 45, fake_muted = 0;
static struct base_audio_sink fake_sinks[CC_AUDIO_MAX] = {
    { .id = 101, .name = "builtin-speakers", .label = "Built-in Speakers", .is_default = 1, .pct = 45, .muted = 0 },
    { .id = 102, .name = "usb-headphones",   .label = "USB Headphones",    .is_default = 0, .pct = 70, .muted = 0 },
};
static int fake_sink_count = 2;
static int fake_have_bri = 1, fake_bri = 60;
static int fake_bt_pwr = 1;
static int fake_bt_count = 1;
static struct base_bt_device fake_bt[CC_BT_MAX];
static int vol_set_calls, audio_def_calls, bri_set_calls, bt_pwr_calls, bt_conn_calls, feedback_calls;
static char last_default_sink[128];

int text_px(double scale) { return (int)(18.0 * scale + 0.5); }

int base_audio_get(int *pct, int *muted)
{
    if (!fake_have_vol) return -1;
    if (pct) *pct = fake_vol;
    if (muted) *muted = fake_muted;
    return 0;
}

int base_audio_set(int pct, int unmute)
{
    fake_vol = pct;
    if (unmute) fake_muted = 0;
    for (int i = 0; i < fake_sink_count; i++) {
        if (fake_sinks[i].is_default) {
            fake_sinks[i].pct = fake_vol;
            fake_sinks[i].muted = fake_muted;
        }
    }
    vol_set_calls++;
    return 0;
}

int base_audio_key(int action_key, char *toast, size_t size)
{
    (void)toast; (void)size;
    if (action_key == K_VOL_MUTE) {
        fake_muted = !fake_muted;
        for (int i = 0; i < fake_sink_count; i++) {
            if (fake_sinks[i].is_default) fake_sinks[i].muted = fake_muted;
        }
    }
    return 0;
}

int base_audio_sinks(struct base_audio_sink *out, int max)
{
    if (!fake_have_vol) return -1;
    int n = fake_sink_count < max ? fake_sink_count : max;
    for (int i = 0; i < n; i++) {
        if (fake_sinks[i].is_default) {
            fake_sinks[i].pct = fake_vol;
            fake_sinks[i].muted = fake_muted;
        }
        if (out) out[i] = fake_sinks[i];
    }
    return n;
}

int base_audio_set_default(const char *name)
{
    if (!name || !name[0]) return -1;
    int found = -1;
    for (int i = 0; i < fake_sink_count; i++) {
        if (strcmp(fake_sinks[i].name, name) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) return -1;
    for (int i = 0; i < fake_sink_count; i++) fake_sinks[i].is_default = (i == found);
    fake_vol = fake_sinks[found].pct;
    fake_muted = fake_sinks[found].muted;
    snprintf(last_default_sink, sizeof last_default_sink, "%s", name);
    audio_def_calls++;
    return 0;
}

void base_audio_feedback(void) { feedback_calls++; }

int base_brightness_get(int *cur, int *max_val)
{
    if (!fake_have_bri) return -1;
    if (cur) *cur = fake_bri;
    if (max_val) *max_val = 100;
    return 0;
}

int base_brightness_set(int target, int max_ref)
{
    fake_bri = max_ref > 0 ? target * 100 / max_ref : target;
    bri_set_calls++;
    return 0;
}

int base_bt_powered(void) { return fake_bt_pwr; }

int base_bt_set_power(int on)
{
    fake_bt_pwr = on ? 1 : 0;
    bt_pwr_calls++;
    return 0;
}

int base_bt_paired(struct base_bt_device *out, int max)
{
    int n = fake_bt_count < max ? fake_bt_count : max;
    for (int i = 0; i < n; i++) out[i] = fake_bt[i];
    return n;
}

int base_bt_connect(const char *path, int connect)
{
    (void)path;
    if (fake_bt_count > 0) fake_bt[0].connected = connect ? 1 : 0;
    bt_conn_calls++;
    return 0;
}

static uint8_t blank[256 * 4 * 64];
static uint32_t canvas[800 * 900];

static void memory_fonts(void)
{
    for (int k = 0; k < 2 * PSF_TERMINUS_SIZES; k++) {
        struct panel_font *f = &fonts[k];
        memset(f, 0, sizeof *f);
        f->loaded = 1;
        f->size = psf_terminus_px(k / 2);
        f->mag = 1;
        f->psf.w = (uint32_t)f->size / 2;
        f->psf.h = (uint32_t)f->size;
        f->psf.row_bytes = (f->psf.w + 7) / 8;
        f->psf.bytes = f->psf.row_bytes * f->psf.h;
        f->psf.count = 256;
        f->psf.glyphs = blank;
    }
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static const struct cc_hit *find_hit(const struct cc_state *cc, enum cc_hit_kind kind, int index)
{
    for (int i = 0; i < cc->nhits; i++) {
        if (cc->hits[i].kind == kind && cc->hits[i].index == index) return &cc->hits[i];
    }
    return NULL;
}

static enum cc_action last_actions[32];
static int nlast_actions;

static void record_action(enum cc_action act, void *arg)
{
    (void)arg;
    if (nlast_actions < 32) last_actions[nlast_actions++] = act;
}

static int had_action(enum cc_action act)
{
    for (int i = 0; i < nlast_actions; i++) if (last_actions[i] == act) return 1;
    return 0;
}

int main(void)
{
    memory_fonts();
    snprintf(fx_root, sizeof fx_root, "/tmp/test-cc-%d", (int)getpid());
    assert(mkdir(fx_root, 0700) == 0);
    snprintf(fx_rc, sizeof fx_rc, "%s/rc.conf", fx_root);
    snprintf(fx_tablet, sizeof fx_tablet, "%s/tablet", fx_root);
    snprintf(fx_iio, sizeof fx_iio, "%s/iio", fx_root);
    snprintf(fx_awake, sizeof fx_awake, "%s/keep-awake", fx_root);
    assert(mkdir(fx_iio, 0700) == 0);
    char accel_dir[360], accel_raw[400];
    snprintf(accel_dir, sizeof accel_dir, "%s/iio:device0", fx_iio);
    assert(mkdir(accel_dir, 0700) == 0);
    snprintf(accel_raw, sizeof accel_raw, "%s/in_accel_x_raw", accel_dir);
    write_file(accel_raw, "10\n");

    /* 1. Item catalog parse/format round-trip and "none"/empty defaults. */
    assert(cc_item_count() == 15);
    assert(cc_items_parse(NULL) == CC_ITEMS_DEFAULT);
    assert(cc_items_parse("") == CC_ITEMS_DEFAULT);
    assert(cc_items_parse("   ") == CC_ITEMS_DEFAULT);
    assert(cc_items_parse("none") == 0);
    assert(cc_items_parse("off") == 0);
    uint32_t sub = cc_items_parse("volume rotate input screenshot settings");
    assert(sub == (CC_ITEM_VOLUME | CC_ITEM_ROTATE | CC_ITEM_INPUT | CC_ITEM_SCREENSHOT | CC_ITEM_SETTINGS));
    char fmt[256];
    cc_items_format(sub, fmt, sizeof fmt);
    assert(strcmp(fmt, "volume rotate input screenshot settings") == 0);
    assert((CC_ITEMS_DEFAULT & CC_ITEM_SCREENSHOT) && cc_items_parse("screenshot") == CC_ITEM_SCREENSHOT);
    assert((CC_ITEMS_DEFAULT & CC_ITEM_AWAKE) && cc_items_parse("awake") == CC_ITEM_AWAKE);
    cc_items_format(CC_ITEM_AWAKE | CC_ITEM_LOCK, fmt, sizeof fmt);
    assert(strcmp(fmt, "awake lock") == 0);
    cc_items_format(0, fmt, sizeof fmt);
    assert(strcmp(fmt, "none") == 0);
    puts("PASS Control Center catalog parse/format and default/none semantics");

    /* 2. Full panel refresh, decoupled rotate & built-in input toggles, sliders, Edit/Close. */
    write_file(fx_tablet, "capable=\"1\"\ntablet=\"0\"\n");
    write_file(fx_rc,
               "auto_rotate=\"off\"\n"
               "tablet_disable_input=\"off\"\n"
               "internal_input=\"usb:258a:000c\"\n"
               "osk=\"tablet\"\n"
               "control_center_items=\"volume brightness rotate input tablet osk bt awake lock home overview screenshot mixer net settings\"\n");
    snprintf(fake_bt[0].path, sizeof fake_bt[0].path, "/org/bluez/hci0/dev_AA_BB");
    snprintf(fake_bt[0].name, sizeof fake_bt[0].name, "Headphones");
    fake_bt[0].connected = 0;

    struct cc_state cc;
    cc_init(&cc);
    struct cc_host host = {
        .can_lock = 1, .can_home = 1, .can_overview = 1, .can_screenshot = 1, .can_tools = 1,
        .osk_open = 0, .osk_available = 1, .on_action = record_action,
    };
    cc_refresh(&cc, &host);
    assert(cc.has_accel && !cc.rotate_on);
    assert(cc.has_internal_input && cc.input_enabled);
    assert(cc.tablet_capable && !cc.tablet_on);
    assert(cc.have_vol && cc.vol_pct == 45 && !cc.vol_muted);
    assert(cc.have_bri && cc.bri_pct == 60);
    assert(cc.bt_pwr == 1 && cc.bt_count == 1);

    int pw = 0, ph = 0;
    cc_layout_size(&cc, 120, 800, 900, &pw, &ph);
    assert(pw == CC_LOGICAL_W && ph > 250 && ph <= 900);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw, ph, 120);

    const struct cc_hit *h_edit = find_hit(&cc, CC_HIT_EDIT, 0);
    const struct cc_hit *h_close = find_hit(&cc, CC_HIT_CLOSE, 0);
    const struct cc_hit *h_rot = find_hit(&cc, CC_HIT_TOGGLE_ROTATE, 0);
    const struct cc_hit *h_inp = find_hit(&cc, CC_HIT_TOGGLE_INPUT, 0);
    const struct cc_hit *h_tab = find_hit(&cc, CC_HIT_TOGGLE_TABLET, 0);
    const struct cc_hit *h_vol = find_hit(&cc, CC_HIT_VOL_SLIDER, 0);
    const struct cc_hit *h_bri = find_hit(&cc, CC_HIT_BRI_SLIDER, 0);
    const struct cc_hit *h_bt0 = find_hit(&cc, CC_HIT_BT_DEVICE, 0);
    assert(h_edit && h_close && h_rot && h_inp && h_tab && h_vol && h_bri && h_bt0);
    assert(find_hit(&cc, CC_HIT_ACT_LOCK, 0) && find_hit(&cc, CC_HIT_ACT_HOME, 0));
    assert(find_hit(&cc, CC_HIT_TOOL_OVERVIEW, 0) && find_hit(&cc, CC_HIT_TOOL_SETTINGS, 0));

    /* All hitboxes stay strictly inside panel bounds. */
    for (int i = 0; i < cc.nhits; i++) {
        assert(cc.hits[i].x0 >= 0 && cc.hits[i].x1 <= pw && cc.hits[i].x0 < cc.hits[i].x1);
        assert(cc.hits[i].y0 >= 0 && cc.hits[i].y1 <= ph && cc.hits[i].y0 < cc.hits[i].y1);
    }

    /* Toggle Auto-Rotate ON -> persists auto_rotate="on" independently of tablet_on=0. */
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_rot->x0 + h_rot->x1) / 2, (h_rot->y0 + h_rot->y1) / 2) == 1);
    assert(cc.rotate_on == 1 && !cc.tablet_on && had_action(CC_ACT_CHANGED));
    char val[64] = "";
    assert(rc_get("auto_rotate", val, sizeof val) && strcmp(val, "on") == 0);
    /* Toggle Auto-Rotate OFF -> persists auto_rotate="off" (rotation lock). */
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_rot->x0 + h_rot->x1) / 2, (h_rot->y0 + h_rot->y1) / 2) == 1);
    assert(cc.rotate_on == 0 && rc_get("auto_rotate", val, sizeof val) && strcmp(val, "off") == 0);
    /* In tablet mode (where the top bar's rotation shortcut is), turning it on
     * writes auto_rotate="tablet", so the laptop posture keeps its screen
     * still; cc_rotation, the top bar's reader, follows tablet mode with it. */
    cc.tablet_on = 1;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_rot->x0 + h_rot->x1) / 2, (h_rot->y0 + h_rot->y1) / 2) == 1);
    assert(cc.rotate_on == 1 && rc_get("auto_rotate", val, sizeof val) && strcmp(val, "tablet") == 0);
    int rot_on = 0;
    assert(cc_rotation(1, &rot_on, 0) == 1 && rot_on == 1);
    assert(cc_rotation(0, &rot_on, 0) == 1 && rot_on == 0);
    /* The top bar's Rotate block calls the toggle directly. */
    assert(cc_rotation(1, &rot_on, 1) == 1 && rot_on == 0);
    assert(rc_get("auto_rotate", val, sizeof val) && strcmp(val, "off") == 0);
    assert(cc_rotation(1, &rot_on, 0) == 1 && rot_on == 0);
    cc.tablet_on = 0;
    puts("PASS rotation toggle: on/off in laptop mode, tablet/off in tablet mode; cc_rotation follows auto_rotate and tablet mode");

    /* Toggle Built-in Kbd/Pad OFF -> persists tablet_disable_input="on" and emits CC_ACT_RELOAD_INIT. */
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_inp->x0 + h_inp->x1) / 2, (h_inp->y0 + h_inp->y1) / 2) == 1);
    assert(cc.input_enabled == 0 && had_action(CC_ACT_RELOAD_INIT) && had_action(CC_ACT_CHANGED));
    assert(rc_get("tablet_disable_input", val, sizeof val) && strcmp(val, "on") == 0);
    /* Toggle Built-in Kbd/Pad ON -> persists tablet_disable_input="off". */
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_inp->x0 + h_inp->x1) / 2, (h_inp->y0 + h_inp->y1) / 2) == 1);
    assert(cc.input_enabled == 1 && rc_get("tablet_disable_input", val, sizeof val) && strcmp(val, "off") == 0);

    /* Tablet toggle emits only CC_ACT_TABLET_TOGGLE and waits for host confirmation (no optimistic flip). */
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_tab->x0 + h_tab->x1) / 2, (h_tab->y0 + h_tab->y1) / 2) == 1);
    assert(cc.tablet_on == 0 && nlast_actions == 1 && last_actions[0] == CC_ACT_TABLET_TOGGLE);

    /* Keep awake is process 1's: the button only asks for it, and is lit while the state file is there. */
    const struct cc_hit *h_awake = find_hit(&cc, CC_HIT_TOGGLE_AWAKE, 0);
    assert(h_awake && !cc.awake_on);
    size_t awake_px = (size_t)(40 + h_awake->y0 + 3) * 800 + (size_t)(20 + h_awake->x0 + 3);
    assert(canvas[awake_px] == theme_argb(THEME_CONTROL, 0xFF2A3C5Cu));
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_awake->x0 + h_awake->x1) / 2, (h_awake->y0 + h_awake->y1) / 2) == 1);
    assert(!cc.awake_on && nlast_actions == 1 && last_actions[0] == CC_ACT_AWAKE_TOGGLE);
    write_file(fx_awake, "");
    cc_refresh(&cc, &host);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw, ph, 120);
    assert(cc.awake_on && find_hit(&cc, CC_HIT_TOGGLE_AWAKE, 0) == h_awake);
    assert(canvas[awake_px] == theme_argb(THEME_ACCENT, 0xFF46669Au));
    assert(unlink(fx_awake) == 0);
    cc_refresh(&cc, &host);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw, ph, 120);
    assert(!cc.awake_on && canvas[awake_px] == theme_argb(THEME_CONTROL, 0xFF2A3C5Cu));
    puts("PASS Control Center Keep awake: in the default items, its button asks process 1 and is lit while the state file is there");

    /* Sliders drag smoothly and release cleanly. Volume feedback follows KDE plasma-pa:
     * one sound when the volume slider is let go (never while it is pressed or dragged),
     * one per -/+ step, none for Mute and none for the brightness slider. */
    vol_set_calls = 0;
    bri_set_calls = 0;
    feedback_calls = 0;
    int vmid = (cc.vol_track_x0 + cc.vol_track_x1) / 2;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, vmid, (h_vol->y0 + h_vol->y1) / 2) == 1 && fake_vol == 50 && vol_set_calls == 1);
    assert(feedback_calls == 0);
    assert(cc_pointer(&cc, CC_POINTER_DRAG, cc.vol_track_x1, (h_vol->y0 + h_vol->y1) / 2) == 1 && fake_vol == 100 && vol_set_calls == 2);
    assert(feedback_calls == 0);
    cc_pointer(&cc, CC_POINTER_RELEASE, 0, 0);
    assert(cc.drag_kind == CC_HIT_NONE && feedback_calls == 1);
    cc_pointer(&cc, CC_POINTER_RELEASE, 0, 0); /* a release with nothing grabbed plays nothing */
    assert(feedback_calls == 1);
    int bmid = (cc.bri_track_x0 + cc.bri_track_x1) / 2;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, bmid, (h_bri->y0 + h_bri->y1) / 2) == 1 && fake_bri == 50 && bri_set_calls == 1);
    assert(cc_pointer(&cc, CC_POINTER_DRAG, cc.bri_track_x1, (h_bri->y0 + h_bri->y1) / 2) == 1 && fake_bri == 100 && bri_set_calls == 2);
    cc_pointer(&cc, CC_POINTER_RELEASE, 0, 0);
    assert(cc.drag_kind == CC_HIT_NONE && feedback_calls == 1);

    const struct cc_hit *h_vminus = find_hit(&cc, CC_HIT_VOL_MINUS, 0);
    const struct cc_hit *h_vplus = find_hit(&cc, CC_HIT_VOL_PLUS, 0);
    const struct cc_hit *h_vmute = find_hit(&cc, CC_HIT_VOL_MUTE, 0);
    assert(h_vminus && h_vplus && h_vmute);
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_vminus->x0 + h_vminus->x1) / 2, (h_vminus->y0 + h_vminus->y1) / 2) == 1);
    assert(fake_vol == 95 && cc.vol_pct == 95 && feedback_calls == 2);
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_vplus->x0 + h_vplus->x1) / 2, (h_vplus->y0 + h_vplus->y1) / 2) == 1);
    assert(fake_vol == 100 && cc.vol_pct == 100 && feedback_calls == 3);
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_vmute->x0 + h_vmute->x1) / 2, (h_vmute->y0 + h_vmute->y1) / 2) == 1);
    assert(fake_muted == 1 && cc.vol_muted && feedback_calls == 3);
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_vmute->x0 + h_vmute->x1) / 2, (h_vmute->y0 + h_vmute->y1) / 2) == 1);
    assert(fake_muted == 0 && !cc.vol_muted && feedback_calls == 3);

    /* Bluetooth power toggle and paired device quick connect invoke callbacks. */
    const struct cc_hit *h_bt_pwr = find_hit(&cc, CC_HIT_TOGGLE_BT, 0);
    assert(h_bt_pwr);
    bt_pwr_calls = 0;
    bt_conn_calls = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_bt_pwr->x0 + h_bt_pwr->x1) / 2, (h_bt_pwr->y0 + h_bt_pwr->y1) / 2) == 1);
    assert(bt_pwr_calls == 1 && fake_bt_pwr == 0 && cc.bt_pwr == 0);
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_bt0->x0 + h_bt0->x1) / 2, (h_bt0->y0 + h_bt0->y1) / 2) == 1);
    assert(bt_conn_calls == 1 && fake_bt[0].connected == 1 && cc.bt_devs[0].connected == 1);

    /* Edit & Close header buttons emit exact actions. */
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_edit->x0 + h_edit->x1) / 2, (h_edit->y0 + h_edit->y1) / 2) == 1);
    assert(had_action(CC_ACT_TOOL_EDIT));
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_close->x0 + h_close->x1) / 2, (h_close->y0 + h_close->y1) / 2) == 1);
    assert(had_action(CC_ACT_CLOSE));
    puts("PASS Control Center decoupled Auto-Rotate, Built-in Kbd/Pad, sliders, volume feedback on slider release and -/+ (KDE-style), Bluetooth, and Edit/Close actions");

    /* 2b. Audio output dropdown: hidden with a single sink; with multiple sinks (tested up
     * to 5 sinks to cover CC_AUDIO_MAX > 4), starts collapsed behind CC_HIT_AUDIO_TOGGLE,
     * expands on click, switches default and collapses on sink pick, re-clicking the active
     * default still calls base_audio_set_default(), re-clicking toggle collapses without
     * switching, and dropping to 1 sink auto-collapses. */
    fake_vol = 45;
    fake_muted = 0;
    fake_sinks[0] = (struct base_audio_sink){
        .id = 101, .name = "builtin-speakers", .label = "Speaker (Built-in Audio)",
        .is_default = 1, .pct = 45, .muted = 0,
    };
    fake_sinks[1] = (struct base_audio_sink){
        .id = 102, .name = "usb-headphones", .label = "USB Headphones",
        .is_default = 0, .pct = 70, .muted = 0,
    };
    fake_sinks[2] = (struct base_audio_sink){
        .id = 103, .name = "hdmi-1", .label = "HDMI / DisplayPort 1 Output (Built-in Audio)",
        .is_default = 0, .pct = 50, .muted = 0,
    };
    fake_sinks[3] = (struct base_audio_sink){
        .id = 104, .name = "hdmi-2", .label = "HDMI / DisplayPort 2 Output (Built-in Audio)",
        .is_default = 0, .pct = 50, .muted = 0,
    };
    fake_sinks[4] = (struct base_audio_sink){
        .id = 105, .name = "bt-headset", .label = "Bluetooth Headset",
        .is_default = 0, .pct = 65, .muted = 0,
    };
    audio_def_calls = 0;
    feedback_calls = 0;
    last_default_sink[0] = '\0';

    /* Single-sink case: active output label and Mute stay; dropdown trigger and list hidden. */
    fake_sink_count = 1;
    cc_refresh(&cc, &host);
    assert(cc.sink_count == 1 && !cc.sink_open);
    assert(strcmp(cc.vol_sink_label, "Speaker (Built-in Audio)") == 0);
    cc_layout_size(&cc, 120, 800, 900, &pw, &ph);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw, ph, 120);
    assert(find_hit(&cc, CC_HIT_AUDIO_TOGGLE, 0) == NULL);
    assert(find_hit(&cc, CC_HIT_AUDIO_SINK, 0) == NULL);
    assert(find_hit(&cc, CC_HIT_VOL_MUTE, 0) != NULL);

    /* Multi-sink (5 sinks) case: starts collapsed with only CC_HIT_AUDIO_TOGGLE visible. */
    fake_sink_count = 5;
    cc_refresh(&cc, &host);
    assert(cc.sink_count == 5 && !cc.sink_open);
    int pw_closed = 0, ph_closed = 0;
    cc_layout_size(&cc, 120, 800, 900, &pw_closed, &ph_closed);
    assert(pw_closed == CC_LOGICAL_W && ph_closed > 250 && ph_closed <= 900);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw_closed, ph_closed, 120);
    const struct cc_hit *h_toggle = find_hit(&cc, CC_HIT_AUDIO_TOGGLE, 0);
    assert(h_toggle != NULL);
    assert(find_hit(&cc, CC_HIT_AUDIO_SINK, 0) == NULL);

    /* Clicking the dropdown toggle expands all 5 sinks inside panel bounds. */
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_toggle->x0 + h_toggle->x1) / 2, (h_toggle->y0 + h_toggle->y1) / 2) == 1);
    assert(cc.sink_open == 1 && had_action(CC_ACT_CHANGED));
    int pw_open = 0, ph_open = 0;
    cc_layout_size(&cc, 120, 800, 900, &pw_open, &ph_open);
    assert(pw_open == CC_LOGICAL_W && ph_open > ph_closed && ph_open <= 900);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw_open, ph_open, 120);
    for (int i = 0; i < 5; i++) {
        const struct cc_hit *hs = find_hit(&cc, CC_HIT_AUDIO_SINK, i);
        assert(hs && hs->x0 >= 0 && hs->x1 <= pw_open && hs->y0 >= 0 && hs->y1 <= ph_open);
    }

    /* Clicking sink 1 switches default output and collapses the dropdown. */
    const struct cc_hit *h_sink1 = find_hit(&cc, CC_HIT_AUDIO_SINK, 1);
    assert(h_sink1);
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_sink1->x0 + h_sink1->x1) / 2, (h_sink1->y0 + h_sink1->y1) / 2) == 1);
    assert(audio_def_calls == 1 && strcmp(last_default_sink, "usb-headphones") == 0);
    assert(cc.audio_sinks[0].is_default == 0 && cc.audio_sinks[1].is_default == 1);
    assert(strcmp(cc.vol_sink_label, "USB Headphones") == 0);
    assert(cc.vol_pct == 70 && !cc.sink_open && had_action(CC_ACT_CHANGED));
    cc_layout_size(&cc, 120, 800, 900, &pw, &ph);
    assert(ph == ph_closed);

    /* Re-opening and clicking the already-default output still calls base_audio_set_default()
     * (where the base layer plays the feedback on that output) and collapses again. */
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw, ph, 120);
    h_toggle = find_hit(&cc, CC_HIT_AUDIO_TOGGLE, 0);
    assert(h_toggle && cc_pointer(&cc, CC_POINTER_PRESS, (h_toggle->x0 + h_toggle->x1) / 2, (h_toggle->y0 + h_toggle->y1) / 2) == 1);
    assert(cc.sink_open == 1);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw_open, ph_open, 120);
    h_sink1 = find_hit(&cc, CC_HIT_AUDIO_SINK, 1);
    assert(h_sink1);
    nlast_actions = 0;
    last_default_sink[0] = '\0';
    assert(cc_pointer(&cc, CC_POINTER_PRESS, (h_sink1->x0 + h_sink1->x1) / 2, (h_sink1->y0 + h_sink1->y1) / 2) == 1);
    assert(audio_def_calls == 2 && strcmp(last_default_sink, "usb-headphones") == 0);
    assert(cc.audio_sinks[0].is_default == 0 && cc.audio_sinks[1].is_default == 1);
    assert(cc.vol_pct == 70 && !cc.vol_muted && !cc.sink_open && had_action(CC_ACT_CHANGED));
    assert(feedback_calls == 0);

    /* Re-opening and clicking toggle again collapses without switching default. */
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw_closed, ph_closed, 120);
    h_toggle = find_hit(&cc, CC_HIT_AUDIO_TOGGLE, 0);
    assert(h_toggle && cc_pointer(&cc, CC_POINTER_PRESS, (h_toggle->x0 + h_toggle->x1) / 2, (h_toggle->y0 + h_toggle->y1) / 2) == 1);
    assert(cc.sink_open == 1);
    cc_paint(&cc, canvas, 800, 900, 800, 20, 40, pw_open, ph_open, 120);
    h_toggle = find_hit(&cc, CC_HIT_AUDIO_TOGGLE, 0);
    assert(h_toggle && cc_pointer(&cc, CC_POINTER_PRESS, (h_toggle->x0 + h_toggle->x1) / 2, (h_toggle->y0 + h_toggle->y1) / 2) == 1);
    assert(!cc.sink_open && audio_def_calls == 2);

    /* Dropping to 1 sink while expanded automatically collapses the dropdown. */
    cc.sink_open = 1;
    fake_sink_count = 1;
    cc_refresh(&cc, &host);
    assert(cc.sink_count == 1 && !cc.sink_open);
    fake_sink_count = 5;
    cc_refresh(&cc, &host);
    puts("PASS Control Center audio output dropdown (collapsed by default, 5 sinks, expand/collapse, switch + auto-collapse, re-click set_default)");

    /* 3. Tightly clamped panel_h (with expanded dropdown): zero hitboxes below panel_h - pad
     * and zero pixels written outside [0, panel_h). */
    fake_bt_pwr = 1;
    cc_refresh(&cc, &host);
    cc.sink_open = 1;
    int full_w = 0, full_h = 0;
    cc_layout_size(&cc, 120, 800, 900, &full_w, &full_h);
    /* Pick a height that fits volume, brightness, and only the first row of the 2-row toggle grid. */
    int pad120 = cc_px(10, 120);
    int clamp_h = 250;
    assert(clamp_h < full_h);
    const uint32_t sentinel = 0xDEADBEEFu;
    for (size_t i = 0; i < sizeof canvas / sizeof canvas[0]; i++) canvas[i] = sentinel;
    int ox = 20, oy = 40;
    cc_paint(&cc, canvas, 800, 900, 800, ox, oy, full_w, clamp_h, 120);
    assert(cc.nhits > 0);
    for (int i = 0; i < cc.nhits; i++) {
        assert(cc.hits[i].x0 >= 0 && cc.hits[i].x1 <= full_w && cc.hits[i].x0 < cc.hits[i].x1);
        assert(cc.hits[i].y0 >= 0 && cc.hits[i].y1 <= clamp_h - pad120 && cc.hits[i].y0 < cc.hits[i].y1);
    }
    for (int r = 0; r < 900; r++) {
        for (int c = 0; c < 800; c++) {
            int inside = r >= oy && r < oy + clamp_h && c >= ox && c < ox + full_w;
            if (!inside) assert(canvas[(size_t)r * 800 + (size_t)c] == sentinel);
        }
    }
    puts("PASS Control Center clamped panel_h keeps all hitboxes inside panel_h - pad and writes no out-of-bounds pixels");

    /* Screenshot dispatch requires both the item and host capability. */
    write_file(fx_rc, "control_center_items=\"screenshot\"\n");
    cc_refresh(&cc, &host);
    cc_layout_size(&cc, 120, 800, 600, &pw, &ph);
    cc_paint(&cc, canvas, 800, 900, 800, 0, 0, pw, ph, 120);
    const struct cc_hit *h_shot = find_hit(&cc, CC_HIT_ACT_SCREENSHOT, 0);
    assert(h_shot);
    int shot_x = (h_shot->x0 + h_shot->x1) / 2, shot_y = (h_shot->y0 + h_shot->y1) / 2;
    nlast_actions = 0;
    assert(cc_pointer(&cc, CC_POINTER_PRESS, shot_x, shot_y) == 1);
    assert(nlast_actions == 1 && last_actions[0] == CC_ACT_SCREENSHOT);
    host.can_screenshot = 0;
    cc_refresh(&cc, &host);
    cc_paint(&cc, canvas, 800, 900, 800, 0, 0, pw, ph, 120);
    assert(!find_hit(&cc, CC_HIT_ACT_SCREENSHOT, 0));
    assert(cc_pointer(&cc, CC_POINTER_PRESS, shot_x, shot_y) == 0 && nlast_actions == 1);
    host.can_screenshot = 1;
    puts("PASS Control Center Screenshot dispatch and host capability");

    /* 4. Configurable subset & "none" hide disabled items while keeping Edit/Close reachable. */
    write_file(fx_rc, "control_center_items=\"rotate settings\"\n");
    cc_refresh(&cc, &host);
    cc_layout_size(&cc, 120, 320, 600, &pw, &ph);
    assert(pw == 320); /* narrow screen clamping */
    cc_paint(&cc, canvas, 800, 900, 800, 0, 0, pw, ph, 120);
    assert(find_hit(&cc, CC_HIT_EDIT, 0) && find_hit(&cc, CC_HIT_CLOSE, 0));
    assert(find_hit(&cc, CC_HIT_TOGGLE_ROTATE, 0) && find_hit(&cc, CC_HIT_TOOL_SETTINGS, 0));
    assert(!find_hit(&cc, CC_HIT_VOL_SLIDER, 0) && !find_hit(&cc, CC_HIT_BRI_SLIDER, 0));
    assert(!find_hit(&cc, CC_HIT_TOGGLE_TABLET, 0) && !find_hit(&cc, CC_HIT_TOGGLE_BT, 0));
    assert(!find_hit(&cc, CC_HIT_TOGGLE_AWAKE, 0) && !find_hit(&cc, CC_HIT_ACT_SCREENSHOT, 0));

    write_file(fx_rc, "control_center_items=\"none\"\n");
    cc_refresh(&cc, &host);
    assert(cc.items_mask == 0);
    cc_layout_size(&cc, 120, 800, 600, &pw, &ph);
    cc_paint(&cc, canvas, 800, 900, 800, 0, 0, pw, ph, 120);
    assert(find_hit(&cc, CC_HIT_EDIT, 0) && find_hit(&cc, CC_HIT_CLOSE, 0));
    assert(!find_hit(&cc, CC_HIT_TOGGLE_ROTATE, 0) && !find_hit(&cc, CC_HIT_TOOL_SETTINGS, 0));
    puts("PASS Control Center honors control_center_items subset, none, and narrow width clamp");

    unlink(accel_raw);
    rmdir(accel_dir);
    rmdir(fx_iio);
    unlink(fx_tablet);
    unlink(fx_rc);
    char lockf[340];
    snprintf(lockf, sizeof lockf, "%s.lock", fx_rc);
    unlink(lockf);
    rmdir(fx_root);
    return 0;
}
