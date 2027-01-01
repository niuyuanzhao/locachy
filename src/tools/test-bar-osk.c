/* Unit tests for bar.c OSK policy/dock loading, surface height & exclusive zone,
 * input-method-v2 3-state transitions, shared Control Center geometry/actions,
 * and 2-row tablet/narrow top bar without a live compositor. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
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
static int fake_overview_calls = 0, fake_shot_calls = 0;
static int fake_roundtrip_calls, fake_roundtrip_fail;
static uint32_t fake_key_code, fake_key_mods, fake_depressed;
static int fake_key_presses, fake_key_releases, fake_text_keymaps, fake_layout_keymaps;
static int fake_sig_last = 0;
static int fake_set_size_calls = 0;
static int fake_set_excl_calls = 0;
static int32_t fake_last_excl = -999;
static int fake_commit_calls = 0;
static int64_t fake_mono_ms = 1000;
static int fake_tablet_capable = 1, fake_tablet_on = 0;
static char fake_rc_set_key[64], fake_rc_set_val[64];
static int fake_rc_set_calls = 0;
static char fake_iio_dir[256] = "/nonexistent";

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
static int64_t test_monotonic_ms(void) { return fake_mono_ms; }

#define BAR_TEST_NO_INIT_SIGNAL 1
#define BAR_SEAT_SPAWN test_seat_spawn
#define BAR_OVERVIEW_SPAWN test_overview_spawn
static void test_shot_spawn(void);
#define BAR_SHOT_SPAWN test_shot_spawn
#define CC_IIO_DIR fake_iio_dir
#define kill test_kill
#define base_audio_get test_audio_get
#define base_audio_set test_audio_set
#define base_audio_key test_audio_key
#define base_audio_sinks test_audio_sinks
#define base_audio_set_default test_audio_set_default
#define base_audio_feedback test_audio_feedback
#define base_audio_fd test_audio_fd
#define base_audio_poll_step test_audio_poll_step
#define base_audio_set_persistent test_audio_set_persistent
#define base_status_poll_prepare test_status_poll_prepare
#define base_status_poll_dispatch test_status_poll_dispatch
#define base_brightness_get test_brightness_get
#define base_brightness_set test_brightness_set
#define base_brightness_key test_brightness_key
#define base_bt_powered test_bt_powered
#define base_bt_set_power test_bt_set_power
#define base_bt_paired test_bt_paired
#define base_bt_connect test_bt_connect
#define base_tablet_state test_tablet_state
#define panel_set_osk_state test_panel_set_osk_state
#define rc_read test_rc_read
#define rc_read_fields test_rc_read_fields
#define rc_has test_rc_has
#define rc_set test_rc_set
#define say test_say
#define uptime test_uptime
#define text_px test_text_px
#define panel_font test_panel_font
#define panel_fonts_reload test_panel_fonts_reload
#define panel_font_size test_panel_font_size
#define panel_fill test_panel_fill
#define panel_button test_panel_button
#define panel_text test_panel_text
#define panel_text_width test_panel_text_width
#define panel_text_cut test_panel_text_cut
#define panel_text_fit test_panel_text_fit
#define panel_snapshot_take test_panel_snapshot_take
#define panel_snapshot_draw test_panel_snapshot_draw
#define panel_containers test_panel_containers
#define panel_containers_invalidate test_panel_containers_invalidate
#define cc_item_count test_cc_item_count
#define cc_item_def test_cc_item_def
#define cc_items_parse test_cc_items_parse
#define cc_items_format test_cc_items_format
#define cc_init test_cc_init
#define cc_refresh test_cc_refresh
#define cc_slider_pct test_cc_slider_pct
#define cc_layout_size test_cc_layout_size
#define cc_paint test_cc_paint
#define cc_pointer test_cc_pointer
#define main bar_main

/* Include Wayland and file-io headers before intercepting mutators/clock used in bar.c. */
#include <wayland-client.h>
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "file-io.h"
#include "wl-layer.h"
static int test_roundtrip(struct wl_display *d);
static void test_layer_close(struct wl_layer_output *o);
static void test_vkbd_keymap(struct zwp_virtual_keyboard_v1 *k, uint32_t format, int32_t fd, uint32_t size);
static void test_vkbd_key(struct zwp_virtual_keyboard_v1 *k, uint32_t time, uint32_t code, uint32_t state);
static void test_vkbd_modifiers(struct zwp_virtual_keyboard_v1 *k, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp);
static int test_display_flush(struct wl_display *d) { (void)d; return 0; }
#define wl_display_roundtrip test_roundtrip
#define wl_display_flush test_display_flush
#define wl_layer_surface_close test_layer_close
#define zwp_virtual_keyboard_v1_keymap test_vkbd_keymap
#define zwp_virtual_keyboard_v1_key test_vkbd_key
#define zwp_virtual_keyboard_v1_modifiers test_vkbd_modifiers
static void test_layer_set_size(struct zwlr_layer_surface_v1 *l, uint32_t w, uint32_t h)
{
    (void)l; (void)w; (void)h;
    fake_set_size_calls++;
}
static void test_layer_set_excl(struct zwlr_layer_surface_v1 *l, int32_t zone)
{
    (void)l;
    fake_set_excl_calls++;
    fake_last_excl = zone;
}
static void test_surface_commit(struct wl_surface *s)
{
    (void)s;
    fake_commit_calls++;
}
static void test_layer_surface_resize(struct wl_layer_output *o, uint32_t w, uint32_t h, int32_t exclusive)
{
    if (!o || !o->surf || !o->layer) return;
    int resized = w != o->requested_w || h != o->requested_h;
    if (resized) {
        o->requested_w = w;
        o->requested_h = h;
        test_layer_set_size(o->layer, w, h);
    }
    if (exclusive >= 0 && exclusive != o->requested_exclusive) {
        o->requested_exclusive = exclusive;
        test_layer_set_excl(o->layer, exclusive);
    }
    if (resized) test_surface_commit(o->surf);
}
#define wl_layer_surface_resize test_layer_surface_resize
#define zwlr_layer_surface_v1_set_size test_layer_set_size
#define zwlr_layer_surface_v1_set_exclusive_zone test_layer_set_excl
#define wl_surface_commit test_surface_commit
#define base_monotonic_ms test_monotonic_ms
static int test_layer_frame_begin(struct wl_shm_frame *, struct wl_layer_output *, struct wl_shm_buf *,
                                  size_t, int, int, uint32_t, unsigned, const char *);
#define wl_layer_frame_begin test_layer_frame_begin

static const char *const *fixture_rc;
/* Load the shared configuration reader with the same fixture as the bar. */
#include "../base/osk.c"

#include "../base/control-center-items.c"
#include "../base/control-center.c"
#include "../progs/bar.c"
#undef wl_layer_surface_resize
#undef zwlr_layer_surface_v1_set_size
#undef zwlr_layer_surface_v1_set_exclusive_zone
#undef wl_surface_commit
#undef base_monotonic_ms
#undef main
#undef kill
#include "i18n-stub.h"

static void test_shot_spawn(void)
{
    assert(visible_modal == MODAL_NONE && osk.vis == OSK_HIDDEN);
    assert(!quick_ovl.l.surf && !osk_ovl.l.surf && fake_roundtrip_calls > 0);
    fake_shot_calls++;
}

static int test_roundtrip(struct wl_display *d)
{
    assert(d == display);
    if (!text_vkbd) assert(!quick_ovl.l.surf && !osk_ovl.l.surf);
    fake_roundtrip_calls++;
    if (fake_roundtrip_fail) { errno = EPIPE; return -1; }
    return 0;
}

static void test_layer_close(struct wl_layer_output *o)
{
    o->surf = NULL;
    o->configured = 0;
}

static void test_vkbd_keymap(struct zwp_virtual_keyboard_v1 *k, uint32_t format, int32_t fd, uint32_t size)
{
    assert(format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && fd >= 0 && size);
    if (k == text_vkbd) {
        char map[8192];
        assert(size <= sizeof map && pread(fd, map, size, 0) == (ssize_t)size);
        assert(map[size - 1] == '\0' && strstr(map, "U4E2D"));
        fake_text_keymaps++;
    } else {
        assert(k == layouts[0].vkbd && fd == layouts[0].keymap_fd);
        fake_layout_keymaps++;
    }
}

static void test_vkbd_key(struct zwp_virtual_keyboard_v1 *k, uint32_t time, uint32_t code, uint32_t state)
{
    (void)time;
    if (k == text_vkbd) assert(fake_text_keymaps && code == KEY_1 && !fake_depressed);
    else assert(k == layouts[0].vkbd && layouts[0].keymap_sent);
    if (code == KEY_SYSRQ) {
        assert(osk.vis == OSK_HIDDEN && !osk_ovl.l.surf && fake_roundtrip_calls > 0);
    } else {
        assert(osk.vis == OSK_FULL);
    }
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        fake_key_code = code;
        fake_key_mods = fake_depressed;
        fake_key_presses++;
    } else {
        assert(code == fake_key_code && state == WL_KEYBOARD_KEY_STATE_RELEASED);
        fake_key_releases++;
    }
}

static void test_vkbd_modifiers(struct zwp_virtual_keyboard_v1 *k, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp)
{
    (void)k; (void)lat; (void)lck; (void)grp;
    fake_depressed = dep;
}

#undef wl_layer_frame_begin
static int fail_frame, frame_attempts;
static uint32_t *capture_frame;
static int test_layer_frame_begin(struct wl_shm_frame *frame, struct wl_layer_output *layer, struct wl_shm_buf *pool,
                                  size_t n, int w, int h, uint32_t format, unsigned flags, const char *label)
{
    if (capture_frame) {
        *frame = (struct wl_shm_frame){ .px = capture_frame, .size = (size_t)w * h * sizeof *capture_frame };
        return 0;
    }
    if (!fail_frame) return wl_layer_frame_begin(frame, layer, pool, n, w, h, format, flags, label);
    assert(flags & WL_SHM_FRAME_FALLBACK_ONESHOT);
    frame_attempts++;
    errno = ENOMEM;
    return -1;
}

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
int base_audio_sinks(struct base_audio_sink *out, int max)
{
    (void)out; (void)max;
    return 0;
}
int base_audio_set_default(const char *name)
{
    (void)name;
    return -1;
}
void base_audio_feedback(void) {}
int base_audio_fd(void) { return -1; }
int base_audio_poll_step(void) { return 0; }
void base_audio_set_persistent(int on) { (void)on; }
int base_status_poll_prepare(struct pollfd *fds, int max, int *timeout_ms)
{
    (void)fds; (void)max;
    if (timeout_ms) *timeout_ms = -1;
    return 0;
}
int base_status_poll_dispatch(const struct pollfd *fds, int n, int polled, int check_status)
{
    (void)fds; (void)n; (void)polled; (void)check_status;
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
int base_tablet_state(const char *path, int *capable, int *on)
{
    (void)path;
    if (capable) *capable = fake_tablet_capable;
    if (on) *on = fake_tablet_on;
    return 0;
}

void say(const char *fmt, ...) { (void)fmt; }
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    for (const char *const *p = fixture_rc; p && *p; p += 2) fn(p[0], p[1], arg);
    return 0;
}
int rc_read_fields(struct conf_field *fields, size_t count)
{
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
    for (const char *const *p = fixture_rc; p && *p; p += 2) {
        for (size_t i = 0; i < count; i++) {
            if (strcmp(p[0], fields[i].name) != 0) continue;
            if (fields[i].size == CONF_FIELD_BOOL) *(int *)fields[i].out = strcmp(p[1], "1") == 0;
            else if (fields[i].size > 0) snprintf((char *)fields[i].out, fields[i].size, "%s", p[1]);
            fields[i].found = 1;
        }
    }
    return 0;
}
int rc_has(const char *key)
{
    for (const char *const *p = fixture_rc; p && *p; p += 2)
        if (!strcmp(p[0], key)) return p[1][0] != '\0';
    return 0;
}
int rc_set(const char *name, const char *value)
{
    snprintf(fake_rc_set_key, sizeof fake_rc_set_key, "%s", name ? name : "");
    snprintf(fake_rc_set_val, sizeof fake_rc_set_val, "%s", value ? value : "");
    fake_rc_set_calls++;
    return 0;
}
double uptime(void) { return 10.0; }
int text_px(double scale) { return (int)(18.0 * scale + 0.5); }
static int fake_font_dummy;
const struct panel_font *panel_font(int height, int bold)
{
    (void)height; (void)bold;
    return (const struct panel_font *)&fake_font_dummy;
}
int panel_fonts_reload(void) { return 0; }
void panel_font_size(const struct panel_font *font, int *w, int *h) { (void)font; *w = 9; *h = 18; }
#undef panel_fill
void test_panel_fill(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh, uint32_t color)
{
    if (capture_frame) {
        int x0 = base_clamp(x, 0, w), x1 = base_clamp(x + bw, 0, w);
        int y0 = base_clamp(y, 0, h), y1 = base_clamp(y + bh, 0, h);
        for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) px[yy * stride + xx] = color;
    }
}
void panel_button(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh,
                  const char *text, int inset, const struct panel_font *font,
                  uint32_t fg, uint32_t bg, uint32_t border)
{
    (void)text; (void)inset; (void)font; (void)fg; (void)border;
    test_panel_fill(px, w, h, stride, x, y, bw, bh, bg);
}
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

static const struct cc_hit *find_cc_hit(enum cc_hit_kind kind, int index)
{
    for (int i = 0; i < bar_cc.nhits; i++) {
        if (bar_cc.hits[i].kind == kind && bar_cc.hits[i].index == index)
            return &bar_cc.hits[i];
    }
    return NULL;
}

static void click_cc_hit(const struct cc_hit *h)
{
    assert(h != NULL);
    quick_input(CC_POINTER_PRESS, (double)(h->x0 + h->x1) / 2.0, (double)(h->y0 + h->y1) / 2.0);
}

static void test_osk_policy_and_geometry(void)
{
    /* Default config: tablet policy, dock=1. */
    fixture_rc = NULL;
    osk_init(&osk, 1);
    osk_config_reload();
    assert(osk_policy == OSK_POLICY_TABLET && osk.dock == 1);
    assert(osk.vis == OSK_HIDDEN && fake_osk_panel_state == OSK_HIDDEN);

    int lh = -1, excl = -1;
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh, &excl);
    assert(lh == 0 && excl == 0);

    /* Docked OSK_BAR and OSK_FULL have exclusive_zone == logical_h. */
    osk_toggle_focus(0);
    assert(osk.vis == OSK_FULL && fake_osk_panel_state == OSK_FULL);
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh, &excl);
    assert(lh > 0 && excl == lh);

    /* Fractional scale 1.5x (180/120): logical height scales cleanly and stays docked. */
    int lh150 = 0, excl150 = 0;
    osk_logical_geometry(&osk, 1280, 720, 180, &lh150, &excl150);
    assert(lh150 > 0 && lh150 < 720 && excl150 == lh150);

    /* Floating mode (osk_dock="0") and custom osk_height: logical_h grows, exclusive_zone == 0. */
    static const char *const rc_float[] = { "osk", "on", "osk_dock", "0", "osk_height", "64", NULL };
    fixture_rc = rc_float;
    osk_config_reload();
    assert(osk_policy == OSK_POLICY_ON && osk.dock == 0 && osk.row_px == 64);
    int lh_tall = 0;
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh_tall, &excl);
    assert(lh_tall > lh && excl == 0);

    /* Showing Rime candidates never changes logical_h or exclusive_zone. */
    struct ime_menu ni = { .preedit = "ni", .cand = { "你", "泥" }, .n = 2, .last_page = 1 };
    osk_set_ime(&osk, "CN", &ni);
    int lh_cand = 0, excl_cand = -1;
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh_cand, &excl_cand);
    assert(lh_cand == lh_tall && excl_cand == excl);
    osk_set_ime(&osk, "RAW", NULL);

    /* Policy "off" hides an open OSK on reload. */
    static const char *const rc_off[] = { "osk", "off", "osk_dock", "1", NULL };
    fixture_rc = rc_off;
    osk_config_reload();
    assert(osk_policy == OSK_POLICY_OFF && osk.vis == OSK_HIDDEN && fake_osk_panel_state == OSK_HIDDEN);
    assert(osk.row_px == OSK_ROW_HEIGHT_DEF);
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh, &excl);
    assert(lh == 0 && excl == 0);

    puts("PASS OSK rc policy/dock/height reload and invariant logical height / exclusive_zone");
}

static void im_step(const char *name, uint32_t purpose)
{
    const struct wl_message msg = { .name = name };
    union wl_argument args[2] = { { 0 }, { .u = purpose } };
    im_event(NULL, NULL, 0, &msg, args);
}

static void test_input_method_transitions(void)
{
    static const char *const rc_tablet[] = { "osk", "tablet", "osk_dock", "1", NULL };
    fixture_rc = rc_tablet;
    osk_init(&osk, 1);
    osk_config_reload();

    /* Laptop mode (tablet off): text-input activate does not pop up OSK. */
    bar_tablet_on = 0;
    im_step("activate", 0);
    im_step("content_type", 0);
    im_step("done", 0);
    assert(osk.vis == OSK_HIDDEN && !im_password);

    /* Tablet mode: activate -> OSK_FULL; password/PIN purpose flags im_password. */
    bar_tablet_on = 1;
    im_step("activate", 0);
    im_step("content_type", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD);
    im_step("done", 0);
    assert(osk.vis == OSK_FULL && im_password == 1 && fake_osk_panel_state == OSK_FULL);

    /* PIN purpose also sets im_password; normal clears it. */
    im_step("activate", 0);
    im_step("content_type", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN);
    im_step("done", 0);
    assert(im_password == 1);
    im_step("activate", 0);
    im_step("content_type", 0);
    im_step("done", 0);
    assert(im_password == 0);

    /* Collapse to OSK_BAR (1-row accessory bar), then test debounced auto-hide:
     * 1) Transient deactivate followed by activate within 200ms keeps OSK open.
     * 2) Staying inactive past 200ms hides OSK via osk_hide_tick(). */
    assert(osk_set_visibility(&osk, OSK_VIS_COLLAPSE) == 1 && osk.vis == OSK_BAR);
    osk_sync_surface();
    assert(fake_osk_panel_state == OSK_BAR);
    int lh_bar = 0, excl_bar = 0;
    osk_logical_geometry(&osk, 1920, 1080, 120, &lh_bar, &excl_bar);
    assert(lh_bar > 0 && excl_bar == lh_bar);

    fake_mono_ms = 5000;
    im_step("deactivate", 0);
    im_step("done", 0);
    assert(osk.vis == OSK_BAR && osk_hide_due == 5000.0 + OSK_HIDE_DEBOUNCE_MS);
    osk_hide_tick(5100.0);
    assert(osk.vis == OSK_BAR && osk_hide_due >= 0);
    im_step("activate", 0);
    im_step("content_type", 0);
    im_step("done", 0);
    assert(osk_hide_due < 0 && osk.vis == OSK_BAR);
    osk_hide_tick(6000.0);
    assert(osk.vis == OSK_BAR);

    fake_mono_ms = 7000;
    im_step("deactivate", 0);
    im_step("done", 0);
    assert(osk.vis == OSK_BAR && osk_hide_due == 7000.0 + OSK_HIDE_DEBOUNCE_MS);
    osk_hide_tick(7199.0);
    assert(osk.vis == OSK_BAR);
    osk_hide_tick(7200.0);
    assert(osk_hide_due < 0 && osk.vis == OSK_HIDDEN && fake_osk_panel_state == OSK_HIDDEN);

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
    assert(cc_slider_pct(100, 100, 300) == 0);
    assert(cc_slider_pct(50, 100, 300) == 0);
    assert(cc_slider_pct(200, 100, 300) == 50);
    assert(cc_slider_pct(300, 100, 300) == 100);
    assert(cc_slider_pct(400, 100, 300) == 100);
    assert(cc_slider_pct(150, 100, 300) == 25);
    assert(cc_slider_pct(100, 100, 100) == 0);

    /* Create a fixture IIO accelerometer directory so CC_HIT_TOGGLE_ROTATE appears. */
    char iio_tmp[] = "/tmp/test-bar-cc-iio-XXXXXX";
    assert(mkdtemp(iio_tmp) != NULL);
    char dev_dir[320], accel_file[360];
    snprintf(dev_dir, sizeof dev_dir, "%s/iio:device0", iio_tmp);
    assert(mkdir(dev_dir, 0755) == 0);
    snprintf(accel_file, sizeof accel_file, "%s/in_accel_x_raw", dev_dir);
    FILE *af = fopen(accel_file, "w");
    assert(af && fputs("0\n", af) >= 0 && fclose(af) == 0);
    snprintf(fake_iio_dir, sizeof fake_iio_dir, "%s", iio_tmp);

    /* Populate Control Center state with internal_input + accel + tablet + BT. */
    static const char *const rc_full[] = {
        "osk", "tablet",
        "auto_rotate", "on",
        "tablet_disable_input", "off",
        "internal_input", "0011:0001:0001",
        NULL,
    };
    fixture_rc = rc_full;
    fake_tablet_capable = 1;
    fake_tablet_on = 0;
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
    fake_rc_set_calls = 0;
    fixture_bt_count = 2;

    cc_init(&bar_cc);
    bar_cc_inited = 1;
    visible_modal = MODAL_QUICK;
    status_changed();
    visible_modal = MODAL_NONE;
    assert(bar_cc.have_vol && bar_cc.vol_pct == 40 && !bar_cc.vol_muted);
    assert(bar_cc.have_bri && bar_cc.bri_pct == 70);
    assert(bar_cc.has_accel && bar_cc.rotate_on == 1);
    assert(bar_cc.has_internal_input && bar_cc.input_enabled == 1);
    assert(bar_cc.tablet_capable == 1 && bar_cc.tablet_on == 0);
    assert(bar_cc.bt_pwr == 1 && bar_cc.bt_count == 2);

    int w120 = 0, h120 = 0;
    cc_layout_size(&bar_cc, 120, 1280, 900, &w120, &h120);
    assert(w120 == CC_LOGICAL_W && h120 > 240);
    cc_paint(&bar_cc, NULL, w120, h120, w120, 0, 0, w120, h120, 120);
    assert(bar_cc.vol_track_x1 > bar_cc.vol_track_x0);
    assert(bar_cc.bri_track_x1 > bar_cc.bri_track_x0);

    const struct cc_hit *edit_btn = find_cc_hit(CC_HIT_EDIT, 0);
    const struct cc_hit *close_btn = find_cc_hit(CC_HIT_CLOSE, 0);
    const struct cc_hit *vslider = find_cc_hit(CC_HIT_VOL_SLIDER, 0);
    const struct cc_hit *bslider = find_cc_hit(CC_HIT_BRI_SLIDER, 0);
    const struct cc_hit *vmute = find_cc_hit(CC_HIT_VOL_MUTE, 0);
    const struct cc_hit *rot_tog = find_cc_hit(CC_HIT_TOGGLE_ROTATE, 0);
    const struct cc_hit *inp_tog = find_cc_hit(CC_HIT_TOGGLE_INPUT, 0);
    const struct cc_hit *tab_tog = find_cc_hit(CC_HIT_TOGGLE_TABLET, 0);
    const struct cc_hit *osk_tog = find_cc_hit(CC_HIT_TOGGLE_OSK, 0);
    const struct cc_hit *bt_tog = find_cc_hit(CC_HIT_TOGGLE_BT, 0);
    const struct cc_hit *bt0 = find_cc_hit(CC_HIT_BT_DEVICE, 0);
    const struct cc_hit *bt1 = find_cc_hit(CC_HIT_BT_DEVICE, 1);
    const struct cc_hit *lock_act = find_cc_hit(CC_HIT_ACT_LOCK, 0);
    const struct cc_hit *home_act = find_cc_hit(CC_HIT_ACT_HOME, 0);
    const struct cc_hit *overview = find_cc_hit(CC_HIT_TOOL_OVERVIEW, 0);
    const struct cc_hit *shot = find_cc_hit(CC_HIT_ACT_SCREENSHOT, 0);
    const struct cc_hit *mixer = find_cc_hit(CC_HIT_TOOL_MIXER, 0);
    const struct cc_hit *bt_tool = find_cc_hit(CC_HIT_TOOL_BT, 0);
    const struct cc_hit *net_tool = find_cc_hit(CC_HIT_TOOL_NET, 0);
    const struct cc_hit *settings = find_cc_hit(CC_HIT_TOOL_SETTINGS, 0);
    assert(edit_btn && close_btn && vslider && bslider && vmute);
    assert(rot_tog && inp_tog && tab_tog && osk_tog && bt_tog && bt0 && bt1);
    assert(lock_act && home_act && overview && shot && mixer && bt_tool && net_tool && settings);

    /* All hitboxes stay inside Control Center bounds and have positive area. */
    for (int i = 0; i < bar_cc.nhits; i++) {
        const struct cc_hit *h = &bar_cc.hits[i];
        assert(h->x0 >= 0 && h->x1 <= w120 && h->x0 < h->x1);
        assert(h->y0 >= 0 && h->y1 <= h120 && h->y0 < h->y1);
    }

    /* Simulate press + drag + release on volume and brightness sliders. */
    visible_modal = MODAL_QUICK;
    quick_ovl.l.viewport = NULL;
    quick_ovl.scale120 = 120;
    int vmid_x = (bar_cc.vol_track_x0 + bar_cc.vol_track_x1) / 2;
    int vmid_y = (vslider->y0 + vslider->y1) / 2;
    quick_input(CC_POINTER_PRESS, (double)vmid_x, (double)vmid_y);
    assert(bar_cc.drag_kind == CC_HIT_VOL_SLIDER && fake_audio_pct == 50 && fake_audio_set_calls == 1);
    quick_input(CC_POINTER_DRAG, (double)bar_cc.vol_track_x1, (double)vmid_y);
    assert(fake_audio_pct == 100 && fake_audio_set_calls == 2);
    quick_input(CC_POINTER_RELEASE, (double)bar_cc.vol_track_x0, (double)vmid_y);
    assert(bar_cc.drag_kind == CC_HIT_NONE && fake_audio_pct == 0);

    int bmid_x = (bar_cc.bri_track_x0 + bar_cc.bri_track_x1) / 2;
    int bmid_y = (bslider->y0 + bslider->y1) / 2;
    quick_input(CC_POINTER_PRESS, (double)bmid_x, (double)bmid_y);
    assert(bar_cc.drag_kind == CC_HIT_BRI_SLIDER && fake_bri_cur == 50 && fake_bri_set_calls == 1);
    quick_input(CC_POINTER_RELEASE, (double)bar_cc.bri_track_x1, (double)bmid_y);
    assert(bar_cc.drag_kind == CC_HIT_NONE && fake_bri_cur == 100);

    /* Rotate, Kbd/Pad, and Tablet toggles stay inside Control Center without closing it. */
    fake_rc_set_calls = 0;
    click_cc_hit(rot_tog);
    assert(visible_modal == MODAL_QUICK && fake_rc_set_calls == 1 &&
           strcmp(fake_rc_set_key, "auto_rotate") == 0 && strcmp(fake_rc_set_val, "off") == 0 &&
           bar_cc.rotate_on == 0);
    click_cc_hit(inp_tog);
    assert(visible_modal == MODAL_QUICK && fake_rc_set_calls == 2 &&
           strcmp(fake_rc_set_key, "tablet_disable_input") == 0 && strcmp(fake_rc_set_val, "on") == 0 &&
           bar_cc.input_enabled == 0);
    keys_link = -1;
    click_cc_hit(tab_tog);
    assert(visible_modal == MODAL_QUICK && bar_cc.tablet_on == 0);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    keys_link = sv[0];
    click_cc_hit(tab_tog);
    assert(visible_modal == MODAL_QUICK && bar_cc.tablet_on == 1);
    char msg[64];
    int fds[CONTROL_MAX_FDS], nfds = 0;
    int n = control_recv(sv[1], msg, sizeof msg, fds, &nfds);
    assert(n > 0 && nfds == 0 && strcmp(msg, "tablet") == 0);
    keys_link = -1;
    close(sv[0]);
    close(sv[1]);

    /* Bluetooth power toggle and paired device disconnect/connect. */
    click_cc_hit(bt_tog);
    assert(fake_bt_power_calls == 1 && fake_bt_pwr == 0 && bar_cc.bt_pwr == 0);
    click_cc_hit(bt0);
    assert(fake_bt_connect_calls == 1 && fake_bt_last_connect == 0 &&
           strcmp(fake_bt_last_path, fixture_bt_devs[0].path) == 0);
    click_cc_hit(bt1);
    assert(fake_bt_connect_calls == 2 && fake_bt_last_connect == 1 &&
           strcmp(fake_bt_last_path, fixture_bt_devs[1].path) == 0);

    /* Mute, OSK, Close, Edit, Lock, Home, Overview, and Mixer buttons work as expected. */
    click_cc_hit(vmute);
    assert(fake_audio_key_last == K_VOL_MUTE && fake_audio_muted == 1);

    osk.vis = OSK_HIDDEN;
    click_cc_hit(osk_tog);
    assert(visible_modal != MODAL_QUICK && osk.vis == OSK_FULL);
    osk.vis = OSK_HIDDEN;

    visible_modal = MODAL_QUICK;
    bar_cc.sink_open = 1;
    click_cc_hit(close_btn);
    assert(visible_modal != MODAL_QUICK && !bar_cc.sink_open);

    visible_modal = MODAL_QUICK;
    fake_win_calls = 0;
    click_cc_hit(edit_btn);
    assert(visible_modal != MODAL_QUICK && fake_win_calls == 1 &&
           strcmp(fake_win_prog, "settings") == 0 && strcmp(fake_win_target, "control-center") == 0);

    visible_modal = MODAL_QUICK;
    click_cc_hit(lock_act);
    assert(visible_modal != MODAL_QUICK && fake_sig_last == SIGUSR2);
    visible_modal = MODAL_QUICK;
    click_cc_hit(home_act);
    assert(visible_modal != MODAL_QUICK && fake_sig_last == SIGUSR1);
    visible_modal = MODAL_QUICK;
    fake_overview_calls = 0;
    click_cc_hit(overview);
    assert(visible_modal != MODAL_QUICK && fake_overview_calls == 1);

    visible_modal = MODAL_QUICK;
    int display_token, quick_token, osk_token;
    display = (struct wl_display *)&display_token;
    quick_ovl.l.surf = (struct wl_surface *)&quick_token;
    osk_ovl.l.surf = (struct wl_surface *)&osk_token;
    osk_set_visibility(&osk, OSK_VIS_EXPAND);
    osk_hide_due = 500;
    fake_roundtrip_calls = 0;
    click_cc_hit(shot);
    assert(fake_shot_calls == 1 && fake_roundtrip_calls == 1);
    assert(osk_hide_due < 0 && fake_osk_panel_state == OSK_HIDDEN);
    visible_modal = MODAL_QUICK;
    fake_roundtrip_fail = 1;
    click_cc_hit(shot);
    assert(fake_shot_calls == 1 && fake_roundtrip_calls == 2);
    fake_roundtrip_fail = 0;
    display = NULL;
    puts("PASS Control Center Screenshot closes both surfaces before synchronization and launch");

    visible_modal = MODAL_QUICK;
    fake_win_calls = 0;
    click_cc_hit(mixer); /* what the volume block opens: the mixer where it is installed */
    const char *vol_prog, *vol_page;
    assert(base_native_for_block(PANEL_BLOCK_VOLUME, &vol_prog, &vol_page));
    assert(visible_modal != MODAL_QUICK && fake_win_calls == 1 && strcmp(fake_win_prog, vol_prog) == 0);
    assert(vol_page ? strcmp(fake_win_target, vol_page) == 0 : fake_win_target[0] == '\0');

    /* The tablet-mode top bar's Rotate block runs the Control Center's
     * toggle without opening it: from auto it locks; from lock, turned on in
     * tablet mode, rotation follows tablet mode (auto_rotate="tablet"). */
    bar_tablet_on = 1;
    struct bar rot_bar = { 0 };
    rot_bar.l.w = 1920;
    rot_bar.l.h = 36;
    rot_bar.l.scale120 = 120;
    rot_bar.nstatus = 1;
    rot_bar.status[0] = (struct panel_hit){ .x0 = 800, .x1 = 860, .id = PANEL_BLOCK_ROTATE };
    fake_rc_set_calls = 0;
    bar_click(&rot_bar, 820.0, 12.0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal != MODAL_QUICK && fake_rc_set_calls == 1 &&
           strcmp(fake_rc_set_key, "auto_rotate") == 0 && strcmp(fake_rc_set_val, "off") == 0);
    static const char *const rc_locked[] = { "osk", "tablet", "auto_rotate", "off", NULL };
    fixture_rc = rc_locked;
    bar_click(&rot_bar, 820.0, 12.0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal != MODAL_QUICK && fake_rc_set_calls == 2 &&
           strcmp(fake_rc_set_key, "auto_rotate") == 0 && strcmp(fake_rc_set_val, "tablet") == 0);
    bar_tablet_on = 0;
    fixture_rc = rc_full;

    /* control_center_items filtering hides unconfigured controls while keeping Edit/Close. */
    static const char *const rc_filtered[] = {
        "control_center_items", "volume rotate settings",
        "auto_rotate", "on",
        "internal_input", "0011:0001:0001",
        NULL,
    };
    fixture_rc = rc_filtered;
    visible_modal = MODAL_QUICK;
    status_changed();
    visible_modal = MODAL_NONE;
    cc_layout_size(&bar_cc, 120, 1280, 900, &w120, &h120);
    cc_paint(&bar_cc, NULL, w120, h120, w120, 0, 0, w120, h120, 120);
    assert(find_cc_hit(CC_HIT_EDIT, 0) && find_cc_hit(CC_HIT_CLOSE, 0));
    assert(find_cc_hit(CC_HIT_VOL_SLIDER, 0) && find_cc_hit(CC_HIT_TOGGLE_ROTATE, 0) &&
           find_cc_hit(CC_HIT_TOOL_SETTINGS, 0));
    assert(!find_cc_hit(CC_HIT_BRI_SLIDER, 0) && !find_cc_hit(CC_HIT_TOGGLE_INPUT, 0) &&
           !find_cc_hit(CC_HIT_TOGGLE_TABLET, 0) && !find_cc_hit(CC_HIT_TOGGLE_BT, 0) &&
           !find_cc_hit(CC_HIT_BT_DEVICE, 0) && !find_cc_hit(CC_HIT_TOOL_MIXER, 0));

    fixture_rc = NULL;
    snprintf(fake_iio_dir, sizeof fake_iio_dir, "/nonexistent");
    unlink(accel_file);
    rmdir(dev_dir);
    rmdir(iio_tmp);

    puts("PASS Control Center layout, slider drag math, Rotate/Kbd-Pad/Tablet/BT/OSK/Edit/Close actions, top-bar Rotate block, and control_center_items filtering");
}

static void test_osk_pointer_leave_and_shortcuts(void)
{
    osk_init(&osk, 1);
    osk_set_visibility(&osk, OSK_VIS_EXPAND);
    osk_set_size(&osk, 1280, osk_height(&osk, 1280, 800, 120), 120);
    int surface_token;
    pointer_surface = osk_ovl.l.surf = (struct wl_surface *)&surface_token;
    int ctrl_x = osk.strip_vp_x0 + (osk.strip_x0[0] + osk.strip_x1[0]) / 2;
    int shift_x = osk.strip_vp_x0 + (osk.strip_x0[1] + osk.strip_x1[1]) / 2;
    int y = 4 + osk.row_h / 2;
    assert(osk_input_step(OSK_DOWN, 1, 0, ctrl_x, y));
    assert(osk_input_step(OSK_DOWN, 0, 0, shift_x, y));
    assert(osk.mod_held[OSK_MOD_CTRL] == 1 && osk.mod_held[OSK_MOD_SHIFT] == 1);
    pointer_clear(osk_ovl.l.surf);
    assert(!osk_has_slot(&osk, OSK_POINTER_SLOT) && osk_has_slot(&osk, 0));
    assert(osk.mod_held[OSK_MOD_CTRL] == 1 && !osk.mod_held[OSK_MOD_SHIFT]);
    touch_clear();
    assert(!osk_has_slot(&osk, 0) && !osk.mod_held[OSK_MOD_CTRL]);

    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(ctx);
    struct xkb_rule_names names = { .layout = "us" };
    struct xkb_keymap *map = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    assert(map);
    struct xkb_state *state = xkb_state_new(map);
    assert(state);
    xkb_mod_index_t ctrl = xkb_keymap_mod_get_index(map, XKB_MOD_NAME_CTRL);
    xkb_mod_index_t shift = xkb_keymap_mod_get_index(map, XKB_MOD_NAME_SHIFT);
    xkb_mod_index_t super = xkb_keymap_mod_get_index(map, XKB_MOD_NAME_LOGO);
    assert(ctrl < 32 && shift < 32 && super < 32);
    char *layout_text = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
    assert(layout_text);
    size_t layout_len = strlen(layout_text) + 1;
    int fd = base_memfd_sealed("test-osk-layout", layout_len, layout_text);
    free(layout_text);
    assert(fd >= 0);
    int vkbd_token, text_token, display_token;
    assert(nlayouts == 0);
    nlayouts = 1;
    active_layout = 0;
    layouts[0] = (struct layout){ .map = map, .st = state, .keymap_fd = fd, .keymap_len = layout_len,
                                  .vkbd = (struct zwp_virtual_keyboard_v1 *)&vkbd_token };
    display = (struct wl_display *)&display_token;
    fake_roundtrip_calls = fake_key_presses = fake_key_releases = 0;
    struct osk_event ev = { .kind = OSK_EV_KEY, .code = KEY_C, .key = 3, .mods = KEYS_CTRL };
    osk_emit_cb(&ev, NULL);
    assert(fake_key_mods == (1u << ctrl));
    ev.mods |= KEYS_SHIFT;
    osk_emit_cb(&ev, NULL);
    assert(fake_key_mods == ((1u << ctrl) | (1u << shift)));
    assert(fake_key_code == KEY_C && fake_key_presses == 2 && fake_key_releases == 2);
    assert(!fake_depressed && !fake_roundtrip_calls && osk.vis == OSK_FULL);
    assert(fake_layout_keymaps == 1 && layouts[0].keymap_sent);

    ev = (struct osk_event){ .kind = OSK_EV_KEY, .code = KEY_V, .key = 22, .mods = KEYS_CTRL };
    osk_emit_cb(&ev, NULL);
    assert(fake_key_code == KEY_V && fake_key_mods == (1u << ctrl) && !fake_depressed);

    text_vkbd = (struct zwp_virtual_keyboard_v1 *)&text_token;
    osk_emit_cb(&(struct osk_event){ .kind = OSK_EV_TEXT, .text = "中" }, NULL);
    assert(fake_text_keymaps == 1 && fake_roundtrip_calls == 1 && fake_layout_keymaps == 2);
    assert(layouts[0].keymap_sent && fake_key_code == KEY_1 && !fake_key_mods);
    osk_emit_cb(&ev, NULL);
    assert(fake_key_code == KEY_V && fake_key_mods == (1u << ctrl) && !fake_depressed);
    assert(layouts[0].keymap_sent && fake_layout_keymaps == 2);
    assert(fake_key_presses == 5 && fake_key_releases == 5);
    text_vkbd = NULL;
    fake_roundtrip_calls = 0;

    static const unsigned int print_mods[] = { 0, KEYS_SHIFT, KEYS_META };
    const uint32_t wire_mods[] = { 0, 1u << shift, 1u << super };
    for (size_t i = 0; i < sizeof print_mods / sizeof *print_mods; i++) {
        osk_set_visibility(&osk, OSK_VIS_EXPAND);
        osk_ovl.l.surf = (struct wl_surface *)&surface_token;
        osk_hide_due = 500;
        ev = (struct osk_event){ .kind = OSK_EV_KEY, .code = KEY_SYSRQ, .mods = print_mods[i] };
        osk_emit_cb(&ev, NULL);
        assert(fake_key_code == KEY_SYSRQ && fake_key_mods == wire_mods[i] && !fake_depressed);
        assert(osk_hide_due < 0 && fake_osk_panel_state == OSK_HIDDEN);
        assert(fake_roundtrip_calls == (int)i + 1);
    }
    assert(fake_key_presses == 8 && fake_key_releases == 8);
    display = NULL;
    nlayouts = 0;
    layouts[0] = (struct layout){ 0 };
    close(fd);
    xkb_state_unref(state);
    xkb_keymap_unref(map);
    xkb_context_unref(ctx);
    puts("PASS Wayland OSK retains touch on pointer leave, sends Ctrl+C and Ctrl+V after UTF-8, and unmaps before PrtSc");
}

static void test_overlay_stability_and_wait(void)
{
    int dummy_surf = 0, dummy_layer = 0;
    struct overlay ov = { 0 };
    ov.l.surf = (struct wl_surface *)&dummy_surf;
    ov.l.layer = (struct zwlr_layer_surface_v1 *)&dummy_layer;
    ov.l.requested_w = 0;
    ov.l.requested_h = 240;
    ov.l.w = 1280;
    ov.l.h = 240;
    ov.l.configured = 1;
    ov.l.requested_exclusive = 240;
    ov.mapped = 1;

    /* Same size and same exclusive zone: must NOT re-call set_exclusive_zone or set_size. */
    fake_set_size_calls = fake_set_excl_calls = fake_commit_calls = 0;
    int r = overlay_begin_px(&ov, NULL, 120, 0, 240, 240);
    assert(r == 0); /* no SHM global in test */
    assert(fake_set_size_calls == 0 && fake_set_excl_calls == 0 && fake_commit_calls == 0);
    assert(ov.l.configured == 1 && ov.l.requested_exclusive == 240);

    /* Same size, changed exclusive zone (dock -> float): updates exclusive zone once. */
    fake_set_excl_calls = 0;
    fake_last_excl = -999;
    overlay_begin_px(&ov, NULL, 120, 0, 240, 0);
    assert(fake_set_excl_calls == 1 && fake_last_excl == 0 && ov.l.requested_exclusive == 0);
    overlay_begin_px(&ov, NULL, 120, 0, 240, 0);
    assert(fake_set_excl_calls == 1);

    /* Size change: clears configured & mapped, calls set_size + commit, and updates excl only if changed. */
    fake_set_size_calls = fake_set_excl_calls = fake_commit_calls = 0;
    r = overlay_begin_px(&ov, NULL, 120, 0, 120, 120);
    assert(r == 0);
    assert(ov.l.configured == 0 && ov.mapped == 0 && ov.l.requested_h == 120);
    assert(fake_set_size_calls == 1 && fake_set_excl_calls == 1 && fake_last_excl == 120 && fake_commit_calls == 1);

    /* wait_ms() must NOT spin at 0 while osk_ovl awaits compositor configure:
     * a dirty but unconfigured OSK leaves the wait as it is without it. Other
     * deadlines (bars from earlier cases, the clock) are held out. */
    struct bar *saved_bars = bars;
    int output1, output2;
    struct bar second = { .output = (struct wl_output *)&output2 };
    struct bar first = { .output = (struct wl_output *)&output1, .next = &second };
    struct wl_output *target = NULL;
    bars = &first;
    pointer_bar = &second;
    overlay_prepare(&osk_ovl, &target, NULL, NULL);
    assert(target == second.output);
    pointer_bar = NULL;
    overlay_prepare(&osk_ovl, &target, NULL, NULL);
    assert(target == NULL); /* not the arbitrary first output: compositor picks */
    bars = NULL;
    bar_draw.dirty = launcher_ovl.dirty = question.dirty = quick_ovl.dirty = 0;
    toast_expire = -1;
    active = 0;
    osk.vis = OSK_FULL;
    osk_hide_due = -1;
    host_notes.generation = 1; /* avoid host_notes retry_at=0 immediate deadline */
    osk_ovl.l.surf = (struct wl_surface *)&dummy_surf;
    osk_ovl.l.configured = 0;
    osk.dirty = 1;
    /* Unconfigured: the dirty OSK adds no deadline of its own (no busy spin);
     * other deadlines (tray rescans) may still make it short, never the OSK. */
    int saved_watching = tray_watching, saved_changed = tray_changed;
    tray_watching = 1;
    tray_changed = 0;
    struct tray *saved_trays = trays;
    trays = NULL;
    int waiting = wait_ms();
    assert(waiting != 0);
    osk_ovl.l.configured = 1;
    assert(wait_ms() != 0); /* off the screen it is not drawn: no spin until the desktop returns */
    active = 1;
    assert(wait_ms() == 0);
    osk.vis = OSK_HIDDEN;
    assert(wait_ms() != 0); /* hiding leaves it dirty, with nothing to draw */
    osk.vis = OSK_FULL;
    tray_watching = saved_watching;
    tray_changed = saved_changed;
    trays = saved_trays;
    osk_ovl.l.surf = NULL;
    osk_ovl.l.configured = 0;
    osk.dirty = 0;
    host_notes.generation = 0;
    active = 1;
    bars = saved_bars;

    puts("PASS overlay_begin_px avoids redundant set_exclusive_zone, resets configured on resize, and wait_ms does not spin while unconfigured");
}

static void test_draw_windows_compact_switcher(void)
{
    struct window w1 = { 0 }, w2 = { 0 }, w3 = { 0 };
    snprintf(w1.tl.title, sizeof w1.tl.title, "Terminal");
    snprintf(w1.tl.app_id, sizeof w1.tl.app_id, "foot");
    w1.tl.activated = 1;
    w1.tl.next = &w2.tl;
    snprintf(w2.tl.title, sizeof w2.tl.title, "Browser");
    snprintf(w2.tl.app_id, sizeof w2.tl.app_id, "browser");
    w2.tl.next = &w3.tl;
    snprintf(w3.tl.title, sizeof w3.tl.title, "Notes");
    snprintf(w3.tl.app_id, sizeof w3.tl.app_id, "notes");
    win_list.first = &w1.tl;

    struct bar b = { 0 };
    b.l.w = 600;
    b.l.h = 36;
    b.l.scale120 = 120;

    struct taskbar_frame frame;
    taskbar_collect(&b, &frame);

    /* cw == 9 from test panel_font_size; compressed span where 3 windows cannot fit at
     * BUTTON_MIN (6*cw) and scroll mode cannot fit >= 10*cw (avail = 9*cw = 81px):
     * must emit one compact Overview switcher button instead of blank slivers. */
    b.nbuttons = 0;
    draw_windows(&b, &frame, NULL, 600, 36, 0, 36, 100, 100 + 11 * 9);
    assert(b.nbuttons == 1);
    assert(b.buttons[0].kind == BUTTON_OVERVIEW);
    assert(b.buttons[0].x1 > b.buttons[0].x0 && b.buttons[0].y0 == 0 && b.buttons[0].y1 == 36);

    /* Clicking the compact overview switcher invokes BAR_OVERVIEW_SPAWN(). */
    fake_overview_calls = 0;
    double mid_x = (b.buttons[0].x0 + b.buttons[0].x1) * 0.5;
    bar_click(&b, mid_x, 12.0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(fake_overview_calls == 1);

    /* Narrower span (avail = 5*cw): still emits compact overview switcher (>= 4*cw). */
    b.nbuttons = 0;
    draw_windows(&b, &frame, NULL, 600, 36, 0, 36, 100, 100 + 7 * 9);
    assert(b.nbuttons == 1 && b.buttons[0].kind == BUTTON_OVERVIEW);

    /* Scroll mode (avail = 12*cw >= 10*cw): buttons are >= BUTTON_MIN*cw - 2*pad wide, never tiny slivers. */
    b.nbuttons = 0;
    draw_windows(&b, &frame, NULL, 600, 36, 0, 36, 100, 100 + 14 * 9);
    assert(b.nbuttons == 3); /* 1 visible window button + 2 arrows */
    assert(b.buttons[0].kind == BUTTON_WINDOW && b.buttons[0].win != NULL);
    int pad = 36 / 18 + 1;
    assert(b.buttons[0].x1 - b.buttons[0].x0 == BUTTON_MIN * 9 - 2 * pad);

    struct window many[40] = { 0 };
    for (int i = 0; i < 39; i++) many[i].tl.next = &many[i + 1].tl;
    win_list.first = &many[0].tl;
    many[39].tl.activated = 1;
    taskbar_collect(&b, &frame);
    assert(frame.count == 40 && frame.focused == 39);
    b.nbuttons = 0;
    draw_windows(&b, &frame, NULL, 600, 36, 0, 36, 100, 100 + 14 * 9);
    assert(b.first == 39 && b.buttons[0].win == &many[39]);
    bar_click(&b, (b.buttons[1].x0 + b.buttons[1].x1) * 0.5, 12, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    b.nbuttons = 0;
    draw_windows(&b, &frame, NULL, 600, 36, 0, 36, 100, 100 + 14 * 9);
    assert(b.first == 38 && b.buttons[0].win == &many[38]);

    /* Allocation failure must leave the hit table for the committed frame intact. */
    bars = &b;
    b.l.configured = 1;
    b.l.surf = (struct wl_surface *)&b;
    layer_globals.shm = (struct wl_shm *)&b;
    int attempts = frame_attempts;
    fail_frame = 1;
    render_bars();
    fail_frame = 0;
    assert(frame_attempts == attempts + 1 && b.first == 38 && b.nbuttons == 3 && b.buttons[0].win == &many[38]);
    layer_globals.shm = NULL;
    b.l.surf = NULL;

    double win_x = (b.buttons[0].x0 + b.buttons[0].x1) * 0.5;
    bar_click(&b, win_x, 12, BTN_MIDDLE, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(middle_pressed_win == &many[38]);
    b.buttons[0].win = &many[37]; /* a different window was drawn at the coordinates */
    bar_click(&b, win_x, 12, BTN_MIDDLE, WL_POINTER_BUTTON_STATE_RELEASED);
    assert(!middle_pressed_win);
    bar_click(&b, win_x, 12, BTN_MIDDLE, WL_POINTER_BUTTON_STATE_PRESSED);
    bars = &b;
    forget_buttons(&many[37].tl);
    assert(!middle_pressed_win && !b.nbuttons && !b.last_hash_valid);
    bars = NULL;

    win_list.first = NULL;
    puts("PASS draw_windows avoids sub-minimum buttons, emits clickable compact overview switcher, and preserves scroll mode");
}

static void test_two_row_tablet_and_narrow_bar(void)
{
    int dummy_surf = 0, dummy_layer = 0;
    struct bar b = { 0 };
    b.l.surf = (struct wl_surface *)&dummy_surf;
    b.l.layer = (struct zwlr_layer_surface_v1 *)&dummy_layer;
    b.l.configured = 1;
    b.l.scale120 = 120;
    uint32_t h1 = bar_height(120, 1);

    /* Wide desktop (1920px, tablet off): 1-row bar. */
    bar_tablet_on = 0;
    b.l.w = 1920;
    b.l.h = h1;
    b.l.requested_h = h1;
    assert(bar_height(120, bar_rows(&b)) == h1);

    /* Narrow screen (< 900px, tablet off): switches to 2-row height and exclusive zone. */
    b.l.w = 720;
    assert(bar_height(120, bar_rows(&b)) == h1 * 2);
    fake_set_size_calls = fake_set_excl_calls = fake_commit_calls = 0;
    bar_sync_height(&b);
    assert(b.two_row == 0 && b.l.requested_h == h1 * 2);
    assert(fake_set_size_calls == 1 && fake_set_excl_calls == 1 &&
           fake_last_excl == (int32_t)(h1 * 2) && fake_commit_calls == 1);

    /* Tablet mode on wide screen (1920px): stays 2-row. */
    b.l.w = 1920;
    bar_tablet_on = 1;
    b.two_row = 1; /* rendered as 2-row once compositor configures and repaints */
    assert(bar_height(120, bar_rows(&b)) == h1 * 2);

    /* Leaving tablet mode on wide screen requests 1-row height without clobbering
     * rendered b.two_row before compositor reconfigure and repaint. */
    bar_tablet_on = 0;
    assert(bar_height(120, bar_rows(&b)) == h1);
    bar_sync_height(&b);
    assert(b.two_row == 1 && b.l.requested_h == h1 && fake_last_excl == (int32_t)h1);

    /* Two-row hit routing: Row 1 hits PANEL_BLOCK_CC; Row 2 ignores Row 1 status hits
     * at the same x and routes to Row 2 Overview/window buttons instead. */
    bar_tablet_on = 1;
    b.two_row = 1;
    b.row1_px = (int)h1;
    b.l.w = 720;
    b.l.h = h1 * 2;
    b.nstatus = 1;
    b.status[0] = (struct panel_hit){ .x0 = 640, .x1 = 710, .id = PANEL_BLOCK_CC };
    b.nbuttons = 1;
    b.buttons[0] = (struct bar_button){ .kind = BUTTON_OVERVIEW, .x0 = 620, .x1 = 710, .y0 = (int)h1, .y1 = (int)(h1 * 2) };

    visible_modal = MODAL_NONE;
    fake_overview_calls = 0;
    /* Click on Row 1 [Ctrl] opens Control Center and does not trigger Row 2 Overview. */
    bar_click(&b, 670.0, (double)h1 * 0.5, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal == MODAL_QUICK && fake_overview_calls == 0);

    /* Click on Row 2 at the same x closes Control Center and triggers Row 2 Overview. */
    bar_click(&b, 670.0, (double)h1 * 1.5, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal == MODAL_NONE && fake_overview_calls == 1);

    /* Click on Row 1 [Ctrl] again toggles it open, and clicking again toggles it closed. */
    bar_click(&b, 670.0, (double)h1 * 0.5, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal == MODAL_QUICK);
    bar_click(&b, 670.0, (double)h1 * 0.5, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal == MODAL_NONE);

    /* With the seat released it opens only while another computer shows the desktop (an EXTD- output). */
    active = 0;
    bars = &b;
    bar_click(&b, 670.0, (double)h1 * 0.5, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal == MODAL_NONE);
    snprintf(b.l.watch.snapshot.name, sizeof b.l.watch.snapshot.name, "EXTD-1");
    bar_click(&b, 670.0, (double)h1 * 0.5, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(visible_modal == MODAL_QUICK);
    modal_step(MODAL_CLOSE, (struct modal_payload){ .kind = MODAL_QUICK });
    assert(visible_modal == MODAL_NONE);
    bars = NULL;
    active = 1;

    bar_tablet_on = 0;
    puts("PASS 2-row tablet/narrow bar height/exclusive zone sync and Row 1 Ctrl vs Row 2 Overview click routing");
}

static void test_notification_viewport(void)
{
    enum { W = NOTE_CENTER_WIDTH_LOGICAL, H = 68, PAD = 10, TOP = 44 };
    uint32_t pixels[W * H];
    struct bar b = { .screen_w = 1280, .screen_h = H + (int)bar_height(120, 1) + 12 };
    const struct overlay saved = notes_center_ovl;
    bars = &b;
    active = 1;
    visible_modal = MODAL_NOTES;
    layer_globals.compositor = (struct wl_compositor *)&b;
    layer_globals.layer_shell = (struct zwlr_layer_shell_v1 *)&b;
    notes_center_ovl.l = (struct wl_layer_output){ .surf = (struct wl_surface *)&b,
        .w = W, .h = H, .requested_w = W, .requested_h = H, .configured = 1 };
    nnotes = 1;
    notes[0] = (struct note){ .summary = "Title", .body = "First\nSecond\nThird\nFourth",
        .nactions = 1, .actions = { { .label = "Open" } } };
    capture_frame = pixels;
    /* The card is taller than the entire viewport. A clipped portion must
     * draw at both ends, and its interactive pixels stay below the header. */
    for (int bottom = 0; bottom <= 1; bottom++) {
        notes_center_scroll = bottom ? INT_MAX : 0;
        render_notes(&notes_center_ovl);
        int found = 0;
        for (int i = 0; i < center_hits.count; i++) {
            const struct note_hit *hit = &center_hits.items[i];
            if (hit->note_idx != 0) continue;
            assert(hit->y0 >= TOP && hit->y1 <= H - PAD);
            found |= hit->kind == NOTE_HIT_CARD && hit->y0 == TOP && hit->y1 == H - PAD;
        }
        assert(found && pixels[(TOP + 2) * W + PAD + 2] != OVL_BG);
        assert(pixels[(TOP - 2) * W + W - PAD - 2] != WIN_ON);
        assert(pixels[TOP * W + W - PAD - 2] == WIN_ON);
        assert(pixels[(H - PAD - 1) * W + W - PAD - 2] == WIN_ON);
        assert(pixels[(H - PAD) * W + W - PAD - 2] == OVL_BG);
    }
    capture_frame = NULL;
    nnotes = notes_center_scroll = 0;
    notes_center_ovl = saved;
    visible_modal = MODAL_NONE;
    layer_globals.compositor = NULL;
    layer_globals.layer_shell = NULL;
    bars = NULL;
    puts("PASS notification viewport clips tall cards, hit targets and the short-track scrollbar");
}

int main(void)
{
    test_osk_policy_and_geometry();
    test_input_method_transitions();
    test_quick_popover_geometry_and_sliders();
    test_osk_pointer_leave_and_shortcuts();
    test_overlay_stability_and_wait();
    test_draw_windows_compact_switcher();
    test_two_row_tablet_and_narrow_bar();
    test_notification_viewport();
    int stale_keyboard;
    layouts[1].vkbd = (struct zwp_virtual_keyboard_v1 *)&stale_keyboard;
    nlayouts = 2;
    assert(!layouts[1].st && !forward_key(1, 0, KEY_A, 1) && !layouts[1].down[KEY_A]);
    puts("PASS a retained virtual keyboard with no XKB state is not forwarded to");
    return 0;
}
