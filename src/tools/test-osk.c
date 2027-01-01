/* Unit tests for base/osk.c: policy parsing, three-state visibility and
 * auto-popup lifecycle, three-state sticky modifiers and multi-touch chords,
 * accessory strip scroll vs tap, main key slop cancel, hold-repeat timing,
 * all four layers, Rime candidate strip parsing/hits, and OOB-safe drawing.
 * Pure headless C test linking liblocachy.a (no display or input hardware). */
#include <assert.h>
#include <linux/input-event-codes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define osk_init test_osk_init
#define osk_set_dock test_osk_set_dock
#define osk_set_row_height test_osk_set_row_height
#define osk_set_visibility test_osk_set_visibility
#define osk_set_ime_fetch test_osk_set_ime_fetch
#define osk_set_ime test_osk_set_ime
#define osk_text_input test_osk_text_input
#define osk_nav test_osk_nav
#define osk_scroll_strip test_osk_scroll_strip
#define osk_height test_osk_height
#define osk_set_size test_osk_set_size
#define osk_touch test_osk_touch
#define osk_tick test_osk_tick
#define osk_next_deadline_ms test_osk_next_deadline_ms
#define osk_draw test_osk_draw
#define osk_load_rc test_osk_load_rc
#define osk_has_slot test_osk_has_slot
#define osk_action_to_syskey test_osk_action_to_syskey
#include "base.h"
#include "../base/osk.c"
#include "panel.h"

#define MAX_EVENTS 64

struct ev_log {
    struct osk_event ev[MAX_EVENTS];
    int n;
};

static void record_ev(const struct osk_event *ev, void *arg)
{
    struct ev_log *log = arg;
    assert(log->n < MAX_EVENTS);
    log->ev[log->n++] = *ev;
}

static int scale_px(int logical, int sc)
{
    int v = (logical * sc + 60) / 120;
    return logical > 0 && v < 1 ? 1 : v;
}

static int strip_center_y(const struct osk *osk)
{
    int pad = scale_px(4, osk->scale120);
    int key_h = osk->strip_sb_h > 0 ? osk->row_h - osk->strip_sb_h - scale_px(2, osk->scale120) : osk->row_h;
    return pad + key_h / 2;
}

static int strip_key_x(const struct osk *osk, int idx)
{
    return osk->strip_vp_x0 + (osk->strip_x0[idx] + osk->strip_x1[idx]) / 2 - osk->strip_scroll;
}

static int pinned_key_x(const struct osk *osk, int idx)
{
    return (osk->pin_x0[idx] + osk->pin_x1[idx]) / 2;
}

static int main_row_y(const struct osk *osk, int row)
{
    int pad = scale_px(4, osk->scale120);
    int gap = scale_px(4, osk->scale120);
    int main_y = pad + osk->row_h + gap;
    return main_y + row * (osk->row_h + gap) + osk->row_h / 2;
}

static int main_key_x(const struct osk *osk, int indent, const int *weights, int count, int col)
{
    int pad = scale_px(4, osk->scale120);
    int inner_w = osk->width - 2 * pad;
    int total = 2 * indent, before = indent;
    for (int i = 0; i < count; i++) {
        if (i < col) before += weights[i];
        total += weights[i];
    }
    int x0 = pad + (before * inner_w) / total;
    int x1 = pad + ((before + weights[col]) * inner_w) / total;
    return (x0 + x1) / 2;
}

static void tap(struct osk *osk, int slot, int x, int y, long long t, struct ev_log *log)
{
    assert(osk_touch(osk, OSK_TOUCH_DOWN, slot, x, y, t, record_ev, log) == 1);
    assert(osk_touch(osk, OSK_TOUCH_UP, slot, 0, 0, t + 40, record_ev, log) == 1);
}

static void setup_full(struct osk *osk, int w, int h, int sc)
{
    osk_init(osk, 1);
    assert(osk_set_visibility(osk, OSK_VIS_EXPAND) == 1);
    int kh = osk_height(osk, w, h, sc);
    assert(kh > 0);
    osk_set_size(osk, w, kh, sc);
}

static void test_policy_parse(void)
{
    assert(osk_policy_parse("off") == OSK_POLICY_OFF);
    assert(osk_policy_parse("OFF") == OSK_POLICY_OFF);
    assert(osk_policy_parse("manual") == OSK_POLICY_MANUAL);
    assert(osk_policy_parse("tablet") == OSK_POLICY_TABLET);
    assert(osk_policy_parse("on") == OSK_POLICY_ON);
    assert(osk_policy_parse("ON") == OSK_POLICY_ON);
    assert(osk_policy_parse(NULL) == OSK_POLICY_TABLET);
    assert(osk_policy_parse("") == OSK_POLICY_TABLET);
    assert(osk_policy_parse("bogus") == OSK_POLICY_TABLET);
    puts("PASS osk policy parsing and defaults");
}

static void test_visibility_and_autopopup(void)
{
    struct osk osk;
    osk_init(&osk, 1);
    assert(osk.vis == OSK_HIDDEN);
    assert(osk_height(&osk, 1280, 800, 120) == 0);

    /* Policy TABLET with tablet_on=0 does not auto-pop */
    assert(osk_text_input(&osk, 1, OSK_POLICY_TABLET, 0) == 0);
    assert(osk.vis == OSK_HIDDEN);
    assert(osk_text_input(&osk, 0, OSK_POLICY_TABLET, 0) == 0);

    /* Policy TABLET with tablet_on=1 auto-pops to FULL */
    assert(osk_text_input(&osk, 1, OSK_POLICY_TABLET, 1) == 1);
    assert(osk.vis == OSK_FULL && osk.opened_by_auto == 1);

    /* Collapse -> BAR sets dismissed_cycle; repeated active=1 must NOT re-pop */
    assert(osk_set_visibility(&osk, OSK_VIS_COLLAPSE) == 1);
    assert(osk.vis == OSK_BAR && osk.dismissed_cycle == 1);
    assert(osk_text_input(&osk, 1, OSK_POLICY_TABLET, 1) == 0);
    assert(osk.vis == OSK_BAR);

    /* Deactivate clears cycle and hides auto-opened BAR */
    assert(osk_text_input(&osk, 0, OSK_POLICY_TABLET, 1) == 1);
    assert(osk.vis == OSK_HIDDEN && osk.dismissed_cycle == 0 && osk.opened_by_auto == 0);

    /* Next activate auto-pops again */
    assert(osk_text_input(&osk, 1, OSK_POLICY_TABLET, 1) == 1);
    assert(osk.vis == OSK_FULL && osk.opened_by_auto == 1);

    /* Hide sets dismissed_cycle; repeated active=1 stays hidden */
    assert(osk_set_visibility(&osk, OSK_VIS_HIDE) == 1);
    assert(osk.vis == OSK_HIDDEN && osk.dismissed_cycle == 1);
    assert(osk_text_input(&osk, 1, OSK_POLICY_TABLET, 1) == 0);
    assert(osk.vis == OSK_HIDDEN);
    assert(osk_text_input(&osk, 0, OSK_POLICY_TABLET, 1) == 0);

    /* Manual expand/toggle stays open across deactivate */
    assert(osk_set_visibility(&osk, OSK_VIS_TOGGLE) == 1);
    assert(osk.vis == OSK_FULL && osk.opened_by_auto == 0);
    assert(osk_text_input(&osk, 1, OSK_POLICY_ON, 0) == 0);
    assert(osk_text_input(&osk, 0, OSK_POLICY_ON, 0) == 0);
    assert(osk.vis == OSK_FULL);

    /* Policy OFF hides any visible OSK */
    assert(osk_text_input(&osk, 1, OSK_POLICY_OFF, 1) == 1);
    assert(osk.vis == OSK_HIDDEN);

    /* Pinned buttons: collapse in FULL -> BAR, expand in BAR -> FULL, X -> HIDDEN */
    setup_full(&osk, 1280, 800, 120);
    struct ev_log log = {0};
    tap(&osk, 1, pinned_key_x(&osk, 0), strip_center_y(&osk), 100, &log);
    assert(osk.vis == OSK_BAR);
    assert(log.n == 1 && log.ev[0].kind == OSK_EV_ACTION && log.ev[0].action == OSK_ACT_VIS_CHANGED && log.ev[0].arg == OSK_BAR);
    int bar_h = osk_height(&osk, 1280, 800, 120);
    osk_set_size(&osk, 1280, bar_h, 120);
    tap(&osk, 1, pinned_key_x(&osk, 0), strip_center_y(&osk), 200, &log);
    assert(osk.vis == OSK_FULL);
    assert(log.n == 2 && log.ev[1].action == OSK_ACT_VIS_CHANGED && log.ev[1].arg == OSK_FULL);
    osk_set_size(&osk, 1280, osk_height(&osk, 1280, 800, 120), 120);
    tap(&osk, 1, pinned_key_x(&osk, 1), strip_center_y(&osk), 300, &log);
    assert(osk.vis == OSK_HIDDEN);
    assert(log.n == 3 && log.ev[2].action == OSK_ACT_VIS_CHANGED && log.ev[2].arg == OSK_HIDDEN);
    puts("PASS osk three-state visibility, auto-popup cycle, and pinned buttons");
}

static void test_sticky_and_multitouch_mods(void)
{
    struct osk osk;
    setup_full(&osk, 1280, 800, 120);
    struct ev_log log = {0};

    static const int r1_w[9] = { 100, 100, 100, 100, 100, 100, 100, 100, 100 };
    static const int r2_w[9] = { 150, 100, 100, 100, 100, 100, 100, 100, 150 };
    int ax = main_key_x(&osk, 50, r1_w, 9, 0), ay = main_row_y(&osk, 1); /* 'a' */
    int cx = main_key_x(&osk, 0, r2_w, 9, 3),  cy = main_row_y(&osk, 2); /* 'c' */
    int sx = main_key_x(&osk, 0, r2_w, 9, 0),  sy = main_row_y(&osk, 2); /* Shift */
    int ctrl_x = strip_key_x(&osk, 0), strip_y = strip_center_y(&osk);
    int left_x = strip_key_x(&osk, 7); /* <- repeatable */

    /* Sticky Shift: Off -> Armed -> consumed by 'a' -> Off */
    tap(&osk, 1, sx, sy, 100, &log);
    assert(osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_ARMED && log.n == 0);
    tap(&osk, 1, ax, ay, 200, &log);
    assert(osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_OFF);
    assert(log.n == 1 && log.ev[0].kind == OSK_EV_KEY && log.ev[0].code == KEY_A &&
           log.ev[0].key == 'A' && log.ev[0].mods == KEYS_SHIFT);

    /* Sticky Shift: Off -> Armed -> Locked; stays Locked across keys, 3rd tap -> Off */
    tap(&osk, 1, sx, sy, 300, &log);
    tap(&osk, 1, sx, sy, 360, &log);
    assert(osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_LOCKED);
    tap(&osk, 1, ax, ay, 420, &log);
    tap(&osk, 1, ax, ay, 480, &log);
    assert(osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_LOCKED);
    assert(log.n == 3 && log.ev[1].key == 'A' && log.ev[2].key == 'A');
    tap(&osk, 1, sx, sy, 540, &log);
    assert(osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_OFF);

    /* Armed modifier preserved across hold-repeat ticks, cleared on release */
    log.n = 0;
    tap(&osk, 1, sx, sy, 600, &log);
    assert(osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_ARMED);
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 2, left_x, strip_y, 700, record_ev, &log) == 1);
    assert(osk_tick(&osk, 1150, record_ev, &log) == 1);
    assert(osk_tick(&osk, 1230, record_ev, &log) == 1);
    assert(log.n == 2 && log.ev[0].code == KEY_LEFT && log.ev[0].mods == KEYS_SHIFT && log.ev[0].repeat == 1);
    assert(log.ev[1].code == KEY_LEFT && log.ev[1].mods == KEYS_SHIFT && log.ev[1].repeat == 1);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 2, 0, 0, 1250, record_ev, &log) == 1);
    assert(osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_OFF);
    assert(log.n == 2); /* no extra tap emitted on release after hold-repeat */

    /* Multi-touch chord: hold Shift (slot 1) + tap 'a' (slot 2) -> 'A', no sticky toggle */
    log.n = 0;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, sx, sy, 2000, record_ev, &log) == 1);
    assert(osk.mod_held[OSK_MOD_SHIFT] == 1 && osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_OFF);
    tap(&osk, 2, ax, ay, 2020, &log);
    assert(log.n == 1 && log.ev[0].key == 'A' && log.ev[0].mods == KEYS_SHIFT);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 2100, record_ev, &log) == 1);
    assert(osk.mod_held[OSK_MOD_SHIFT] == 0 && osk.mod_state[OSK_MOD_SHIFT] == OSK_MOD_OFF);

    /* Ctrl+C chord -> key == 3 */
    log.n = 0;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, ctrl_x, strip_y, 2200, record_ev, &log) == 1);
    tap(&osk, 2, cx, cy, 2220, &log);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 2280, record_ev, &log) == 1);
    assert(log.n == 1 && log.ev[0].kind == OSK_EV_KEY && log.ev[0].code == KEY_C &&
           log.ev[0].key == 3 && log.ev[0].mods == KEYS_CTRL);
    assert(osk.mod_state[OSK_MOD_CTRL] == OSK_MOD_OFF);

    /* Cancel the pointer slot only: the two held touch modifiers still apply. */
    log.n = 0;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 0, ctrl_x, strip_y, 2300, record_ev, &log) == 1);
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, sx, sy, 2310, record_ev, &log) == 1);
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, -100, cx, cy, 2320, record_ev, &log) == 1);
    assert(osk_touch(&osk, OSK_TOUCH_CANCEL, -100, 0, 0, 2330, record_ev, &log) == 1);
    assert(osk_touch(&osk, OSK_TOUCH_UP, -100, 0, 0, 2340, record_ev, &log) == 0);
    assert(osk.mod_held[OSK_MOD_CTRL] == 1 && osk.mod_held[OSK_MOD_SHIFT] == 1 && log.n == 0);
    tap(&osk, 2, cx, cy, 2350, &log);
    assert(log.n == 1 && log.ev[0].kind == OSK_EV_KEY && log.ev[0].code == KEY_C &&
           log.ev[0].key == 3 && log.ev[0].mods == (KEYS_CTRL | KEYS_SHIFT));
    assert(osk_touch(&osk, OSK_TOUCH_CANCEL, 0, 0, 0, 2400, record_ev, &log) == 1);
    assert(!osk.mod_held[OSK_MOD_CTRL] && !osk.mod_held[OSK_MOD_SHIFT]);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 0, 0, 0, 2410, record_ev, &log) == 0);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 2420, record_ev, &log) == 0 && log.n == 1);
    puts("PASS osk sticky modifiers, armed repeat consumption, multi-touch chords, and slot cancellation");
}

static void test_strip_scroll_and_slop_cancel(void)
{
    struct osk osk;
    /* Narrow portrait width so accessory strip overflows with < / > arrows and scrollbar */
    setup_full(&osk, 480, 800, 120);
    assert(osk.strip_content_w > osk.strip_vp_x1 - osk.strip_vp_x0);
    assert(osk.strip_nav_w > 0 && osk.strip_sb_h > 0);
    /* Every strip button gets non-degenerate width sized for its full label */
    for (int i = 0; i < 19; i++) {
        assert(osk.strip_x1[i] - osk.strip_x0[i] >= scale_px(44, osk.scale120));
    }

    struct ev_log log = {0};
    int pad = scale_px(4, osk.scale120);
    int gap = scale_px(4, osk.scale120);
    int sy = strip_center_y(&osk);
    int x0 = strip_key_x(&osk, 2); /* Alt, inside viewport */

    /* Horizontal drag > slop on strip cancels tap and moves strip_scroll */
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, x0, sy, 100, record_ev, &log) == 1);
    assert(osk_touch(&osk, OSK_TOUCH_MOVE, 1, x0 - 40, sy, 120, record_ev, &log) == 1);
    assert(osk.strip_scroll > 0);
    int scrolled = osk.strip_scroll;
    assert(osk_touch(&osk, OSK_TOUCH_MOVE, 1, x0 - 70, sy, 140, record_ev, &log) == 1);
    assert(osk.strip_scroll > scrolled);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 160, record_ev, &log) == 1);
    assert(log.n == 0);

    /* Tapping '>' and '<' scroll arrows steps strip_scroll cleanly */
    int before_nav = osk.strip_scroll;
    tap(&osk, 1, osk.strip_vp_x1 + gap + osk.strip_nav_w / 2, sy, 180, &log);
    assert(osk.strip_scroll > before_nav && log.n == 0);
    int after_right = osk.strip_scroll;
    tap(&osk, 1, pad + osk.strip_nav_w / 2, sy, 220, &log);
    assert(osk.strip_scroll < after_right && log.n == 0);

    /* Scrollbar track tap and osk_scroll_strip() update strip_scroll */
    int sb_y = pad + osk.row_h - osk.strip_sb_h / 2;
    tap(&osk, 1, osk.strip_vp_x1 - 2, sb_y, 260, &log);
    assert(osk.strip_scroll > 0);
    assert(osk_scroll_strip(&osk, -60) == 1);
    assert(osk_scroll_strip(&osk, -100000) == 1 && osk.strip_scroll == 0);

    /* Main key slide-off (> slop) cancels tap */
    static const int r0_w[10] = { 100, 100, 100, 100, 100, 100, 100, 100, 100, 100 };
    int qx = main_key_x(&osk, 0, r0_w, 10, 0), qy = main_row_y(&osk, 0);
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 2, qx, qy, 300, record_ev, &log) == 1);
    assert(osk_touch(&osk, OSK_TOUCH_MOVE, 2, qx + 30, qy, 320, record_ev, &log) == 1);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 2, 0, 0, 340, record_ev, &log) == 1);
    assert(log.n == 0);
    puts("PASS osk accessory strip scroll arrows, scrollbar track, wheel scroll, and main key cancel");
}

static void test_hold_repeat(void)
{
    struct osk osk;
    setup_full(&osk, 1280, 800, 120);
    struct ev_log log = {0};

    static const int r2_w[9] = { 150, 100, 100, 100, 100, 100, 100, 100, 150 };
    static const int r3_w[6] = { 150, 120, 100, 360, 100, 170 };
    int bksp_x = main_key_x(&osk, 0, r2_w, 9, 8), bksp_y = main_row_y(&osk, 2);
    int spc_x  = main_key_x(&osk, 0, r3_w, 6, 3), spc_y  = main_row_y(&osk, 3);
    int ent_x  = main_key_x(&osk, 0, r3_w, 6, 5), ent_y  = main_row_y(&osk, 3);
    int sy = strip_center_y(&osk);

    /* Idle deadline is -1 (zero idle wakeups) */
    assert(osk_next_deadline_ms(&osk, 1000) == -1);

    /* Backspace repeats at 450ms then every 80ms */
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, bksp_x, bksp_y, 1000, record_ev, &log) == 1);
    assert(osk_next_deadline_ms(&osk, 1000) == 450);
    assert(osk_tick(&osk, 1449, record_ev, &log) == 0 && log.n == 0);
    assert(osk_tick(&osk, 1450, record_ev, &log) == 1 && log.n == 1);
    assert(log.ev[0].code == KEY_BACKSPACE && log.ev[0].key == '\b' && log.ev[0].repeat == 1);
    assert(osk_next_deadline_ms(&osk, 1450) == 80);
    assert(osk_tick(&osk, 1530, record_ev, &log) == 1 && log.n == 2);
    assert(osk_tick(&osk, 1610, record_ev, &log) == 1 && log.n == 3);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 1620, record_ev, &log) == 1);
    assert(log.n == 3 && osk_next_deadline_ms(&osk, 1620) == -1);

    /* Space and Del also repeat */
    log.n = 0;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, spc_x, spc_y, 2000, record_ev, &log) == 1);
    assert(osk_tick(&osk, 2450, record_ev, &log) == 1 && log.n == 1 && log.ev[0].code == KEY_SPACE);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 2460, record_ev, &log) == 1);

    log.n = 0;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, strip_key_x(&osk, 11), sy, 3000, record_ev, &log) == 1);
    assert(osk_tick(&osk, 3450, record_ev, &log) == 1 && log.n == 1 && log.ev[0].code == KEY_DELETE);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 3460, record_ev, &log) == 1);

    /* Enter, Esc, Tab, Ctrl NEVER repeat */
    const int non_rep[4][2] = {
        { ent_x, ent_y },
        { strip_key_x(&osk, 4), sy }, /* Esc */
        { strip_key_x(&osk, 5), sy }, /* Tab */
        { strip_key_x(&osk, 0), sy }, /* Ctrl */
    };
    for (int i = 0; i < 4; i++) {
        log.n = 0;
        assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, non_rep[i][0], non_rep[i][1], 4000, record_ev, &log) == 1);
        assert(osk_next_deadline_ms(&osk, 4000) == -1);
        assert(osk_tick(&osk, 5000, record_ev, &log) == 0 && log.n == 0);
        assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 5010, record_ev, &log) == 1);
        if (i == 3) osk.mod_state[OSK_MOD_CTRL] = OSK_MOD_OFF;
    }
    puts("PASS osk hold-repeat fires at 450ms + 80ms only for repeatable keys");
}

static void test_layers(void)
{
    struct osk osk;
    setup_full(&osk, 1280, 800, 120);
    struct ev_log log = {0};

    static const int alpha_r3[6] = { 150, 120, 100, 360, 100, 170 };
    static const int eq10[10]    = { 100, 100, 100, 100, 100, 100, 100, 100, 100, 100 };
    static const int sym_r2[9]   = { 150, 100, 100, 100, 100, 100, 100, 100, 150 };
    static const int eq6[6]      = { 100, 100, 100, 100, 100, 100 };
    static const int eq8[8]      = { 100, 100, 100, 100, 100, 100, 100, 100 };

    /* Switch ALPHA -> SYM via '123' */
    tap(&osk, 1, main_key_x(&osk, 0, alpha_r3, 6, 0), main_row_y(&osk, 3), 100, &log);
    assert(osk.layer == OSK_LAYER_SYM && log.n == 0);

    /* The first symbol layer has the common punctuation, as Gboard's and
     * AOSP's: '!' (row 2 col 6), '?' (row 2 col 7) and '@' (row 1 col 0) ->
     * OSK_EV_TEXT; the bottom row is the letters' with ABC for 123. */
    tap(&osk, 1, main_key_x(&osk, 0, sym_r2, 9, 6), main_row_y(&osk, 2), 200, &log);
    tap(&osk, 1, main_key_x(&osk, 0, sym_r2, 9, 7), main_row_y(&osk, 2), 230, &log);
    tap(&osk, 1, main_key_x(&osk, 0, eq10, 10, 0), main_row_y(&osk, 1), 260, &log);
    tap(&osk, 1, main_key_x(&osk, 0, alpha_r3, 6, 2), main_row_y(&osk, 3), 280, &log);
    assert(log.n == 4);
    assert(log.ev[0].kind == OSK_EV_TEXT && strcmp(log.ev[0].text, "!") == 0 && log.ev[0].key == '!');
    assert(log.ev[1].kind == OSK_EV_TEXT && strcmp(log.ev[1].text, "?") == 0 && log.ev[1].key == '?');
    assert(log.ev[2].kind == OSK_EV_TEXT && strcmp(log.ev[2].text, "@") == 0);
    assert(log.ev[3].kind == OSK_EV_TEXT && strcmp(log.ev[3].text, ",") == 0);

    /* Ctrl+0 on SYM -> OSK_EV_KEY with K_CTRL_0 */
    log.n = 0;
    tap(&osk, 1, strip_key_x(&osk, 0), strip_center_y(&osk), 300, &log); /* arm Ctrl */
    tap(&osk, 1, main_key_x(&osk, 0, eq10, 10, 9), main_row_y(&osk, 0), 360, &log); /* '0' */
    assert(log.n == 1 && log.ev[0].kind == OSK_EV_KEY && log.ev[0].code == KEY_0 &&
           log.ev[0].key == K_CTRL_0 && log.ev[0].mods == KEYS_CTRL);

    /* Switch SYM -> SYM2 via '#+' (row 2 col 0): the shifted digit row,
     * '%' (row 0 col 4), and '|' (row 2 col 2); '123' (row 2 col 0) goes back. */
    log.n = 0;
    tap(&osk, 1, main_key_x(&osk, 0, sym_r2, 9, 0), main_row_y(&osk, 2), 420, &log);
    assert(osk.layer == OSK_LAYER_SYM2);
    tap(&osk, 1, main_key_x(&osk, 0, eq10, 10, 4), main_row_y(&osk, 0), 480, &log);
    tap(&osk, 1, main_key_x(&osk, 0, sym_r2, 9, 2), main_row_y(&osk, 2), 500, &log);
    assert(log.n == 2 && log.ev[0].kind == OSK_EV_TEXT && strcmp(log.ev[0].text, "%") == 0 &&
           log.ev[1].kind == OSK_EV_TEXT && strcmp(log.ev[1].text, "|") == 0);
    tap(&osk, 1, main_key_x(&osk, 0, sym_r2, 9, 0), main_row_y(&osk, 2), 510, &log);
    assert(osk.layer == OSK_LAYER_SYM && log.n == 2);
    tap(&osk, 1, main_key_x(&osk, 0, sym_r2, 9, 0), main_row_y(&osk, 2), 520, &log);
    assert(osk.layer == OSK_LAYER_SYM2);

    /* Switch -> FN via strip 'Fn' (index 12) */
    log.n = 0;
    tap(&osk, 1, strip_key_x(&osk, 12), strip_center_y(&osk), 540, &log);
    assert(osk.layer == OSK_LAYER_FN);

    /* Test F1..F6 (row 0) and F7..F12 (row 1) */
    for (int i = 0; i < 6; i++) {
        tap(&osk, 1, main_key_x(&osk, 0, eq6, 6, i), main_row_y(&osk, 0), 600 + i * 50, &log);
    }
    for (int i = 0; i < 6; i++) {
        tap(&osk, 1, main_key_x(&osk, 0, eq6, 6, i), main_row_y(&osk, 1), 900 + i * 50, &log);
    }
    assert(log.n == 12);
    static const uint16_t fcodes[12] = {
        KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
        KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    };
    for (int i = 0; i < 12; i++) {
        assert(log.ev[i].kind == OSK_EV_KEY && log.ev[i].code == fcodes[i] && log.ev[i].key == K_F1 + i);
    }

    /* Test FN row 2 actions: Vol-, Bri+, Main (Home), Lock */
    log.n = 0;
    tap(&osk, 1, main_key_x(&osk, 0, eq8, 8, 0), main_row_y(&osk, 2), 1600, &log); /* Vol- */
    tap(&osk, 1, main_key_x(&osk, 0, eq8, 8, 5), main_row_y(&osk, 2), 1660, &log); /* Bri+ */
    tap(&osk, 1, main_key_x(&osk, 0, eq8, 8, 6), main_row_y(&osk, 2), 1720, &log); /* Home */
    tap(&osk, 1, main_key_x(&osk, 0, eq8, 8, 7), main_row_y(&osk, 2), 1780, &log); /* Lock */
    assert(log.n == 4);
    assert(log.ev[0].kind == OSK_EV_ACTION && log.ev[0].action == OSK_ACT_VOL_DOWN);
    assert(log.ev[1].kind == OSK_EV_ACTION && log.ev[1].action == OSK_ACT_BRI_UP);
    assert(log.ev[2].kind == OSK_EV_ACTION && log.ev[2].action == OSK_ACT_HOME);
    assert(log.ev[3].kind == OSK_EV_ACTION && log.ev[3].action == OSK_ACT_LOCK);

    tap(&osk, 1, main_key_x(&osk, 0, eq8, 8, 7), main_row_y(&osk, 3), 1840, &log); /* PrtSc */
    assert(log.n == 5 && log.ev[4].kind == OSK_EV_KEY && log.ev[4].code == KEY_SYSRQ &&
           log.ev[4].key == 0 && log.ev[4].mods == 0);
    puts("PASS osk all four layers emit expected keycodes, PrtSc, UTF-8 symbols, and system actions");
}

/* A menu as base/ime.c ime_get_menu gives it. */
static struct ime_menu menu_of(const char *preedit, int page, int last_page, int n, const char *const *cands)
{
    struct ime_menu m = { .n = n, .page = page, .last_page = last_page };
    snprintf(m.preedit, sizeof m.preedit, "%s", preedit);
    for (int i = 0; i < n; i++) snprintf(m.cand[i], sizeof m.cand[i], "%s", cands[i]);
    return m;
}

static int cand_item_x(const struct osk *osk, int idx)
{
    return osk->cand_vp_x0 + (osk->cand_x0[idx] + osk->cand_x1[idx]) / 2 - osk->cand_scroll;
}

static int cand_center_y(const struct osk *osk)
{
    return scale_px(4, osk->scale120) + osk->cand_h / 2;
}

struct fake_cand_src {
    int total;
    int calls;
    const char *prefix;
};

static int fake_fetch_cands(int start, char (*out)[48], int max, int *more, void *arg)
{
    struct fake_cand_src *src = arg;
    src->calls++;
    if (more) *more = 0;
    if (start < 0 || start >= src->total || max <= 0) return 0;
    int n = src->total - start;
    if (n > max) n = max;
    for (int i = 0; i < n; i++)
        snprintf(out[i], sizeof out[0], "%s%02d", src->prefix, start + i);
    if (more && start + n < src->total) *more = 1;
    return n;
}

static void test_rime_candidates(void)
{
    struct osk osk;
    setup_full(&osk, 1280, 800, 120);
    struct ev_log log = {0};
    int base_h = osk_height(&osk, 1280, 800, 120);
    int base_row_h = osk.row_h;
    int base_q_y = main_row_y(&osk, 0);
    int pad = scale_px(4, osk.scale120);

    /* Right-aligned preedit keeps candidate X positions fixed as typed input grows. */
    static const char *const nihao[] = { "你好", "拟好", "泥嚎" };
    struct ime_menu p_short = menu_of("n", 0, 1, 3, nihao);
    struct ime_menu p_mid   = menu_of("ni'hao", 0, 1, 3, nihao);
    struct ime_menu p_long  = menu_of("zhong'hua'ren'min'gong'he'guo'wan'sui", 0, 1, 3, nihao);
    osk_set_ime(&osk, "CN", &p_short);
    int c0_x0 = osk.cand_vp_x0 + osk.cand_x0[0];
    int c1_x0 = osk.cand_vp_x0 + osk.cand_x0[1];
    assert(c0_x0 == pad && osk.cand_pre_x0 >= osk.cand_vp_x1 && osk.cand_pre_x1 <= osk.width - osk.pinned_w);
    int pre_w_short = osk.cand_pre_x1 - osk.cand_pre_x0;
    osk_set_ime(&osk, "CN", &p_mid);
    assert(osk.cand_vp_x0 + osk.cand_x0[0] == c0_x0 && osk.cand_vp_x0 + osk.cand_x0[1] == c1_x0);
    assert(osk.cand_pre_x1 - osk.cand_pre_x0 > pre_w_short);
    osk_set_ime(&osk, "CN", &p_long);
    assert(osk.cand_vp_x0 + osk.cand_x0[0] == c0_x0 && osk.cand_vp_x0 + osk.cand_x0[1] == c1_x0);
    assert(osk.cand_pre_x0 >= osk.cand_vp_x1 && osk.cand_pre_x1 <= osk.width - osk.pinned_w);

    /* Fallback without a fetch callback: uses menu->cand directly, height/row_h/main key Y invariant. */
    struct ime_menu m = menu_of("ni'hao", 0, 1, 3, nihao);
    osk_set_ime(&osk, "CN", &m);
    assert(osk_height(&osk, 1280, 800, 120) == base_h);
    assert(osk.row_h == base_row_h && main_row_y(&osk, 0) == base_q_y);
    assert(strcmp(osk.ime_label, "CN") == 0 && strcmp(osk.cand_preedit, "ni'hao") == 0 && osk.cand_n == 3);
    assert(strcmp(osk.cand_text[2], "泥嚎") == 0 && osk.cand_scroll == 0);
    assert(osk.cand_h == osk.row_h && osk.cand_vp_x0 + osk.cand_x0[0] == pad);

    /* Redundant identical IME update leaves dirty clear; wheel scroll when all fit leaves strip_scroll at 0. */
    osk.dirty = 0;
    osk_set_ime(&osk, "CN", &m);
    assert(osk.dirty == 0);
    assert(osk_scroll_strip(&osk, 40) == 0 && osk.strip_scroll == 0);

    /* Tap selects by global index; tapping inside right-side preedit selects nothing. */
    int cy = cand_center_y(&osk);
    tap(&osk, 1, cand_item_x(&osk, 1), cy, 100, &log);
    assert(log.n == 1 && log.ev[0].kind == OSK_EV_ACTION && log.ev[0].action == OSK_ACT_CANDIDATE && log.ev[0].arg == 1);
    log.n = 0;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, (osk.cand_pre_x0 + osk.cand_pre_x1) / 2, cy, 150, record_ev, &log) == 0);
    assert(log.n == 0);

    /* Pinned collapse/hide buttons remain clickable on row 0 while candidates are visible. */
    tap(&osk, 1, pinned_key_x(&osk, 0), cy, 200, &log);
    assert(osk.vis == OSK_BAR && log.n == 1 && log.ev[0].action == OSK_ACT_VIS_CHANGED);
    osk_set_visibility(&osk, OSK_VIS_EXPAND);
    osk_set_size(&osk, 1280, osk_height(&osk, 1280, 800, 120), 120);

    /* Free continuous drag with lazy incremental preloading over 100 candidates:
     * only the first chunks load up front, then dragging forward slides the
     * OSK_CAND_WIN window seamlessly without shifting any visible candidate on screen. */
    struct fake_cand_src src = { .total = 100, .calls = 0, .prefix = "候选" };
    osk_set_ime_fetch(&osk, fake_fetch_cands, &src);
    struct ime_menu big = menu_of("houxuan", 0, 0, 3, nihao);
    big.page_size = 20;
    osk_set_ime(&osk, "CN", &big);
    assert(osk.cand_base == 0 && osk.cand_n >= OSK_CAND_CHUNK && osk.cand_n < 100 && osk.cand_more == 1);
    assert(osk.cand_scroll == 0 && osk.cand_vp_x0 + osk.cand_x0[0] == pad);
    assert(src.calls <= 2); /* lazy: did not eagerly load all 100 */

    /* One continuous finger drag across 80+ candidates (no page walls, no lift). */
    log.n = 0;
    int vp_w = osk.cand_vp_x1 - osk.cand_vp_x0;
    int drag_x = osk.cand_vp_x0 + vp_w - 20;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, drag_x, cy, 300, record_ev, &log) == 1);
    int cur_x = drag_x, saw_slide = 0;
    for (int step = 0; step < 90 && osk.cand_base + osk.cand_n < 95; step++) {
        /* Track one visible candidate before this move to prove 0-pixel jump on window slide. */
        int anchor_g = -1, anchor_sx = 0;
        for (int i = 0; i < osk.cand_n; i++) {
            int sx = osk.cand_vp_x0 + osk.cand_x0[i] - osk.cand_scroll;
            if (sx >= osk.cand_vp_x0 && sx < osk.cand_vp_x1) { anchor_g = osk.cand_base + i; anchor_sx = sx; break; }
        }
        int prev_base = osk.cand_base;
        cur_x -= 70;
        assert(osk_touch(&osk, OSK_TOUCH_MOVE, 1, cur_x, cy, 310 + step * 10, record_ev, &log) == 1);
        assert(osk.cand_n <= OSK_CAND_WIN && log.n == 0);
        if (osk.cand_base > prev_base) {
            saw_slide = 1;
            int idx = anchor_g - osk.cand_base;
            assert(idx >= 0 && idx < osk.cand_n);
            int new_sx = osk.cand_vp_x0 + osk.cand_x0[idx] - osk.cand_scroll;
            assert(new_sx == anchor_sx - 70); /* exact 1:1 finger tracking across slide */
        }
    }
    assert(saw_slide && osk.cand_base > 0 && osk.cand_base + osk.cand_n >= 80);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 1500, record_ev, &log) == 1);
    assert(log.n == 0);

    /* Tap a visible candidate deep in the list: emits its true global Rime index. */
    int pick_i = -1;
    for (int i = 0; i < osk.cand_n; i++) {
        int sx0 = osk.cand_vp_x0 + osk.cand_x0[i] - osk.cand_scroll;
        int sx1 = osk.cand_vp_x0 + osk.cand_x1[i] - osk.cand_scroll;
        if (sx0 >= osk.cand_vp_x0 && sx1 <= osk.cand_vp_x1) { pick_i = i; break; }
    }
    assert(pick_i >= 0 && osk.cand_base + pick_i >= 40);
    tap(&osk, 1, cand_item_x(&osk, pick_i), cy, 1600, &log);
    assert(log.n == 1 && log.ev[0].action == OSK_ACT_CANDIDATE && log.ev[0].arg == osk.cand_base + pick_i);

    /* Continuous drag back right returns smoothly all the way to candidate 0 with exact tracking. */
    log.n = 0;
    assert(osk_touch(&osk, OSK_TOUCH_DOWN, 1, osk.cand_vp_x0 + 20, cy, 1700, record_ev, &log) == 1);
    cur_x = osk.cand_vp_x0 + 20;
    int saw_back_slide = 0;
    for (int step = 0; step < 120 && (osk.cand_base > 0 || osk.cand_scroll > 0); step++) {
        int anchor_g = -1, anchor_sx = 0;
        for (int i = 0; i < osk.cand_n; i++) {
            int sx = osk.cand_vp_x0 + osk.cand_x0[i] - osk.cand_scroll;
            if (sx >= osk.cand_vp_x0 && sx < osk.cand_vp_x1) { anchor_g = osk.cand_base + i; anchor_sx = sx; break; }
        }
        int prev_base = osk.cand_base;
        cur_x += 70;
        osk_touch(&osk, OSK_TOUCH_MOVE, 1, cur_x, cy, 1710 + step * 10, record_ev, &log);
        if (osk.cand_base < prev_base) {
            saw_back_slide = 1;
            int idx = anchor_g - osk.cand_base;
            assert(idx >= 0 && idx < osk.cand_n);
            int new_sx = osk.cand_vp_x0 + osk.cand_x0[idx] - osk.cand_scroll;
            if (osk.cand_scroll > 0) assert(new_sx == anchor_sx + 70);
        }
    }
    assert(saw_back_slide && osk.cand_base == 0 && osk.cand_scroll == 0 && strcmp(osk.cand_text[0], "候选00") == 0);
    assert(osk_touch(&osk, OSK_TOUCH_UP, 1, 0, 0, 3000, record_ev, &log) == 1);
    assert(log.n == 0);

    /* Wheel scroll preloads all the way to the final candidate (#99) and stops cleanly. */
    for (int step = 0; step < 30 && osk_scroll_strip(&osk, 400); step++) {}
    assert(osk.cand_more == 0 && osk.cand_base + osk.cand_n == 100 && osk.strip_scroll == 0);
    assert(strcmp(osk.cand_text[osk.cand_n - 1], "候选99") == 0);
    assert(osk_scroll_strip(&osk, 400) == 0);
    log.n = 0;
    tap(&osk, 1, cand_item_x(&osk, osk.cand_n - 1), cy, 3100, &log);
    assert(log.n == 1 && log.ev[0].action == OSK_ACT_CANDIDATE && log.ev[0].arg == 99);

    /* External keyboard highlight jump (page 1, idx 15 -> global 35) scrolls into view. */
    big.page = 1;
    big.highlighted = 15;
    osk_set_ime(&osk, "CN", &big);
    assert(osk.cand_highlighted == 35 && 35 >= osk.cand_base && 35 < osk.cand_base + osk.cand_n);
    int hi35 = 35 - osk.cand_base;
    assert(osk.cand_x0[hi35] >= osk.cand_scroll && osk.cand_x1[hi35] <= osk.cand_scroll + vp_w);

    /* New pinyin resets back to candidate 0. */
    struct ime_menu typed = menu_of("houxuanc", 0, 0, 3, nihao);
    osk_set_ime(&osk, "CN", &typed);
    assert(osk.cand_base == 0 && osk.cand_scroll == 0);

    /* A pinyin with no candidates still shows right-aligned preedit on the bar. */
    osk_set_ime_fetch(&osk, NULL, NULL);
    struct ime_menu none = menu_of("zzzz", 0, 1, 0, NULL);
    osk_set_ime(&osk, "CN", &none);
    assert(osk.cand_h == osk.row_h && osk.cand_pre_x0 == pad && osk.cand_pre_x1 > pad && osk.cand_content_w == 0);

    /* Nothing composed: the accessory strip again. */
    osk_set_ime(&osk, "RAW", NULL);
    assert(osk.cand_n == 0 && osk.cand_h == 0 && strcmp(osk.ime_label, "RAW") == 0);
    assert(osk_height(&osk, 1280, 800, 120) == base_h && osk.row_h == base_row_h);

    /* Configurable row height: smaller, taller, and clamped cleanly to [MIN, MAX]. */
    osk_set_row_height(&osk, 32);
    int small_h = osk_height(&osk, 1280, 800, 120);
    osk_set_row_height(&osk, 72);
    int tall_h = osk_height(&osk, 1280, 800, 120);
    assert(small_h > 0 && small_h < base_h && tall_h > base_h);
    osk_set_row_height(&osk, 5);
    assert(osk.row_px == OSK_ROW_HEIGHT_MIN);
    osk_set_row_height(&osk, 999);
    assert(osk.row_px == OSK_ROW_HEIGHT_MAX);
    puts("PASS osk Rime candidate strip (right-aligned preedit, free drag/wheel with seamless sliding-window preload) and row height");
}

static void check_draw_surface(int w, int screen_h, int sc, int with_cands)
{
    struct osk osk;
    osk_init(&osk, 1);
    osk_set_visibility(&osk, OSK_VIS_EXPAND);
    static const char *const nihao[] = {
        "你好", "拟好", "泥嚎", "你哈", "逆号", "霓虹", "泥壕", "你好啊", "拟好吗", "泥豪",
    };
    struct ime_menu m = menu_of("zhong'hua'ren'min'gong'he'guo", 1, 0, 10, nihao);
    if (with_cands) osk_set_ime(&osk, "CN", &m);
    osk.mod_state[OSK_MOD_CTRL] = OSK_MOD_ARMED;
    osk.mod_state[OSK_MOD_SHIFT] = OSK_MOD_LOCKED;

    int kh = osk_height(&osk, w, screen_h, sc);
    assert(kh > 0);
    osk_set_size(&osk, w, kh, sc);
    if (with_cands) osk_scroll_strip(&osk, 40);

    const int guard_rows = 8, guard_cols = 16;
    const int stride = w + guard_cols;
    const int total_h = guard_rows + kh + guard_rows;
    const uint32_t canary = 0xDEADBEEFu;

    uint32_t *buf = malloc((size_t)stride * (size_t)total_h * sizeof *buf);
    assert(buf != NULL);
    for (int i = 0; i < stride * total_h; i++) buf[i] = canary;

    osk_draw(&osk, buf, w, guard_rows + kh, stride, guard_rows);

    /* Verify zero out-of-bounds writes in guard rows and guard columns */
    for (int y = 0; y < total_h; y++) {
        for (int x = 0; x < stride; x++) {
            uint32_t p = buf[(size_t)y * (size_t)stride + (size_t)x];
            if (y < guard_rows || y >= guard_rows + kh || x >= w) {
                assert(p == canary);
            }
        }
    }

    /* Verify visible pixels and multiple distinct colors inside OSK area */
    uint32_t colors[8];
    int ncolors = 0, non_canary = 0;
    for (int y = guard_rows; y < guard_rows + kh; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t p = buf[(size_t)y * (size_t)stride + (size_t)x];
            if (p != canary) non_canary++;
            int seen = 0;
            for (int c = 0; c < ncolors; c++) {
                if (colors[c] == p) { seen = 1; break; }
            }
            if (!seen && ncolors < 8) colors[ncolors++] = p;
        }
    }
    assert(non_canary == w * kh);
    assert(ncolors >= 4); /* bg, border, keycap, accent */
    free(buf);
}

static void test_draw_bounds_and_scales(void)
{
    check_draw_surface(600, 1024, 120, 0);  /* portrait 1.0x */
    check_draw_surface(600, 1024, 180, 1);  /* portrait 1.5x + candidates */
    check_draw_surface(1280, 800, 120, 0);  /* landscape 1.0x */
    check_draw_surface(1280, 800, 180, 1);  /* landscape 1.5x + candidates */

    /* Degenerate tiny buffers must never crash or write OOB */
    struct osk osk;
    osk_init(&osk, 0);
    osk_set_visibility(&osk, OSK_VIS_EXPAND);
    uint32_t tiny[16];
    for (int i = 0; i < 16; i++) tiny[i] = 0xCAFEBABEu;
    osk_draw(&osk, tiny, 0, 0, 0, 0);
    osk_draw(&osk, tiny, 4, 4, 4, 4);
    for (int i = 0; i < 16; i++) assert(tiny[i] == 0xCAFEBABEu);
    osk_set_size(&osk, 4, 4, 120);
    osk_draw(&osk, tiny, 4, 4, 4, 0);
    puts("PASS osk draw renders visible keycaps on portrait/landscape at 1.0x and 1.5x with zero OOB");
}

static void test_panel_icons(void)
{
    const int w = 64, h = 48, pad = 4, stride = w + 2 * pad, total = (h + 2 * pad) * stride;
    const uint32_t bg = 0xFF203040u, fg = 0xFFFFFFFFu, canary = 0xDEADBEEFu;
    uint32_t buf[total];
    int center_lit[PANEL_ICON_KEYBOARD + 1] = {0};

    for (int ic = PANEL_ICON_LEFT; ic <= PANEL_ICON_KEYBOARD; ic++) {
        for (int i = 0; i < total; i++) buf[i] = canary;
        uint32_t *dst = buf + pad * stride + pad;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) dst[y * stride + x] = bg;
        panel_icon(dst, w, h, stride, 4, 4, w - 8, h - 8, (enum panel_icon)ic, fg);
        int lit = 0, full = 0;
        for (int y = 0; y < h + 2 * pad; y++) {
            for (int x = 0; x < stride; x++) {
                uint32_t p = buf[y * stride + x];
                if (y < pad || y >= pad + h || x < pad || x >= pad + w) {
                    assert(p == canary);
                } else if (p != bg) {
                    assert((p & 0xFF000000u) == 0xFF000000u);
                    lit++;
                    if (p == fg) full++;
                }
            }
        }
        assert(lit >= 20 && full >= 8);
        center_lit[ic] = dst[(h / 2) * stride + (w / 2)] == fg;
    }
    assert(!center_lit[PANEL_ICON_SHIFT]);
    assert(center_lit[PANEL_ICON_SHIFT_FILL] && center_lit[PANEL_ICON_SHIFT_LOCK]);
    puts("PASS panel_icon renders anti-aliased vector icons for all OSK/panel glyphs with zero OOB");
}

int main(void)
{
    test_policy_parse();
    test_visibility_and_autopopup();
    test_sticky_and_multitouch_mods();
    test_strip_scroll_and_slop_cancel();
    test_hold_repeat();
    test_layers();
    test_rime_candidates();
    test_draw_bounds_and_scales();
    test_panel_icons();
    puts("PASS osk engine");
    return 0;
}
