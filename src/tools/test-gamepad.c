/* Generic evdev navigation and on-screen keyboard focus, without input hardware. */
#include <assert.h>
#include <limits.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>

#include "base.h"
#include "osk.h"

static int event(struct gamepad_state *g, unsigned short type, unsigned short code, int value, long long now)
{
    return gamepad_event(g, &(struct input_event){ .type = type, .code = code, .value = value }, now);
}

static void match_bits(void)
{
    const unsigned width = CHAR_BIT * sizeof(unsigned long);
    unsigned long bits[KEY_MAX / (CHAR_BIT * sizeof(unsigned long)) + 1] = { 0 };
    bits[BTN_LEFT / width] |= 1UL << (BTN_LEFT % width);
    assert(!gamepad_match_bits(bits, NULL));
    bits[BTN_SOUTH / width] |= 1UL << (BTN_SOUTH % width);
    assert(gamepad_match_bits(bits, NULL));
    bits[KEY_A / width] |= 1UL << (KEY_A % width);
    assert(!gamepad_match_bits(bits, NULL));
    assert(!gamepad_match_bits(NULL, NULL));
    puts("PASS gamepad capability match excludes keyboards and plain mice");
    /* The pad's buttons and axes navigate; a volume, home or record key on the
     * same node stays an ordinary key, bound like any keyboard's. */
    static const struct { unsigned short type, code; int owned; } events[] = {
        { EV_ABS, ABS_X, 1 }, { EV_ABS, ABS_HAT0Y, 1 }, { EV_KEY, BTN_SOUTH, 1 }, { EV_KEY, BTN_MODE, 1 },
        { EV_KEY, BTN_DPAD_UP, 1 }, { EV_KEY, BTN_TRIGGER_HAPPY1, 1 }, { EV_KEY, KEY_VOLUMEUP, 0 },
        { EV_KEY, KEY_MUTE, 0 }, { EV_KEY, KEY_RECORD, 0 }, { EV_KEY, KEY_HOMEPAGE, 0 }, { EV_SYN, SYN_REPORT, 0 },
        { EV_MSC, MSC_SCAN, 0 },
    };
    for (size_t i = 0; i < sizeof events / sizeof *events; i++)
        assert(gamepad_owns(&(struct input_event){ .type = events[i].type, .code = events[i].code }) == events[i].owned);
    puts("PASS gamepad owns its axes and BTN_* buttons, not the KEY_* keys on the same node");
}

static void buttons(void)
{
    static const struct { unsigned short button; int key; } directions[] = {
        { BTN_DPAD_UP, K_UP }, { BTN_DPAD_DOWN, K_DOWN },
        { BTN_DPAD_LEFT, K_LEFT }, { BTN_DPAD_RIGHT, K_RIGHT },
    }, actions[] = {
        { BTN_SOUTH, '\n' }, { BTN_EAST, 27 }, { BTN_WEST, K_ACT_OSK }, { BTN_NORTH, '\t' },
        { BTN_TL, K_PGUP }, { BTN_TR, K_PGDN }, { BTN_SELECT, K_F1 },
        { BTN_START, K_ACT_CC }, { BTN_MODE, K_ACT_HOME },
    };
    struct gamepad_state g = { 0 };
    assert(event(&g, EV_KEY, BTN_SOUTH, 1, 30) == 0);
    assert(gamepad_tick(NULL, 30) == 0 && gamepad_next_ms(NULL, 30) == -1);
    g.active = 1;
    assert(gamepad_event(&g, NULL, 30) == 0);
    assert(gamepad_next_ms(&g, 30) == -1);
    for (size_t i = 0; i < sizeof directions / sizeof *directions; i++) {
        unsigned short b = directions[i].button;
        int k = directions[i].key;
        assert(event(&g, EV_KEY, b, 1, 100) == k);
        assert(gamepad_next_ms(&g, 100) == 400);
        assert(event(&g, EV_KEY, b, 2, 300) == 0);
        assert(gamepad_tick(&g, 499) == 0 && gamepad_next_ms(&g, 499) == 1);
        assert(gamepad_next_ms(&g, 500) == 0 && gamepad_tick(&g, 500) == k);
        assert(gamepad_next_ms(&g, 500) == 110);
        assert(gamepad_tick(&g, 609) == 0 && gamepad_tick(&g, 610) == k);
        assert(event(&g, EV_KEY, b, 0, 611) == 0);
        assert(gamepad_next_ms(&g, 611) == -1 && gamepad_tick(&g, 800) == 0);
    }
    assert(event(&g, EV_KEY, BTN_DPAD_LEFT, 1, 900) == K_LEFT);
    assert(event(&g, EV_KEY, BTN_DPAD_UP, 1, 910) == K_UP);
    assert(event(&g, EV_KEY, BTN_DPAD_LEFT, 0, 920) == 0);
    assert(gamepad_tick(&g, 1310) == K_UP);
    gamepad_reset(&g);
    assert(gamepad_next_ms(&g, 1310) == -1 && g.active);
    puts("PASS D-pad press, release, and 400/110 ms repeat");
    for (size_t i = 0; i < sizeof actions / sizeof *actions; i++) {
        unsigned short b = actions[i].button;
        assert(event(&g, EV_KEY, b, 1, 1400) == actions[i].key);
        assert(event(&g, EV_KEY, b, 2, 1450) == 0);
        assert(event(&g, EV_KEY, b, 0, 1500) == 0);
        assert(gamepad_next_ms(&g, 1500) == -1);
    }
    puts("PASS face, shoulder, and system button mappings");
}

static void axes(void)
{
    struct gamepad_state g = { .active = 1, .hat_dpad = 1,
        .ax = { .min = -100, .max = 100 }, .ay = { .min = 0, .max = 200, .flat = 40 } };
    assert(event(&g, EV_ABS, ABS_HAT0X, -1, 100) == K_LEFT);
    assert(event(&g, EV_ABS, ABS_HAT0X, -1, 110) == 0);
    assert(gamepad_next_ms(&g, 110) == 390);
    assert(event(&g, EV_ABS, ABS_HAT0X, 1, 120) == K_RIGHT);
    assert(event(&g, EV_ABS, ABS_HAT0Y, -1, 130) == K_UP);
    assert(event(&g, EV_ABS, ABS_HAT0X, 0, 140) == 0);
    assert(gamepad_tick(&g, 530) == K_UP);
    assert(event(&g, EV_ABS, ABS_HAT0Y, 1, 540) == K_DOWN);
    assert(event(&g, EV_ABS, ABS_HAT0Y, 0, 550) == 0);
    assert(gamepad_next_ms(&g, 550) == -1);
    g.hat_dpad = 0;
    assert(event(&g, EV_ABS, ABS_HAT0X, -32768, 600) == 0);
    assert(event(&g, EV_ABS, ABS_HAT0Y, 32767, 600) == 0);
    assert(gamepad_next_ms(&g, 600) == -1);
    puts("PASS discrete hats navigate and analog touchpad hats are ignored");

    assert(event(&g, EV_ABS, ABS_X, 34, 700) == 0);
    assert(event(&g, EV_ABS, ABS_X, 35, 710) == 0);
    assert(event(&g, EV_ABS, ABS_X, 36, 720) == K_RIGHT);
    assert(event(&g, EV_ABS, ABS_X, 95, 730) == 0);
    assert(event(&g, EV_ABS, ABS_X, 21, 740) == 0);
    assert(event(&g, EV_ABS, ABS_X, 20, 750) == 0);
    assert(gamepad_tick(&g, 1120) == K_RIGHT);
    assert(event(&g, EV_ABS, ABS_X, 19, 1121) == 0);
    assert(gamepad_next_ms(&g, 1121) == -1);
    assert(event(&g, EV_ABS, ABS_X, -80, 1122) == K_LEFT);
    assert(event(&g, EV_ABS, ABS_X, 80, 1123) == K_RIGHT);
    assert(event(&g, EV_ABS, ABS_Y, 140, 1124) == 0);
    assert(event(&g, EV_ABS, ABS_Y, 141, 1125) == K_DOWN);
    assert(event(&g, EV_ABS, ABS_Y, 59, 1126) == K_UP);
    assert(event(&g, EV_ABS, ABS_Y, 61, 1127) == 0);
    assert(gamepad_next_ms(&g, 1127) == -1);
    gamepad_reset(&g);
    assert(g.ax.dir == 0 && g.ay.dir == 0);
    puts("PASS left-stick center, deadzone, hysteresis, direction change, and axis flat");
}

struct keyboard_events { struct osk_event last; int count; };

static void collect(const struct osk_event *ev, void *arg)
{
    struct keyboard_events *out = arg;
    out->last = *ev;
    out->count++;
}

static void keyboard_nav(void)
{
    struct osk k;
    struct keyboard_events out = { 0 };
    osk_init(&k, 1);
    assert(!osk_nav(&k, K_RIGHT, collect, &out));
    assert(osk_set_visibility(&k, OSK_VIS_EXPAND));
    osk_set_size(&k, 900, osk_height(&k, 900, 600, 120), 120);
    assert(!osk_nav(&k, '\n', collect, &out));
    assert(osk_nav(&k, K_RIGHT, collect, &out));
    assert(k.nav_active && k.nav_row == 1 && k.nav_col == 4 && k.dirty);
    assert(!osk_nav(&k, 'x', collect, &out) && out.count == 0);
    assert(osk_nav(&k, K_RIGHT, collect, &out) && k.nav_col == 5);
    assert(osk_nav(&k, K_DOWN, collect, &out) && k.nav_row == 2);
    assert(osk_nav(&k, '\n', collect, &out));
    assert(out.count == 1 && out.last.kind == OSK_EV_KEY && out.last.code == KEY_B && out.last.key == 'b');
    assert(osk_nav(&k, K_DOWN, collect, &out) && k.nav_row == 3 && k.nav_col == 5);
    assert(osk_nav(&k, '\n', collect, &out));
    assert(out.count == 2 && out.last.kind == OSK_EV_KEY && out.last.code == KEY_ENTER && out.last.key == '\n');
    assert(osk_nav(&k, K_RIGHT, collect, &out) && k.nav_col == 0);
    assert(osk_nav(&k, '\n', collect, &out) && k.layer == OSK_LAYER_SYM && out.count == 2);
    assert(osk_nav(&k, K_UP, collect, &out) && k.nav_row == 2);
    assert(osk_nav(&k, K_UP, collect, &out) && k.nav_row == 1);
    assert(osk_nav(&k, '\n', collect, &out));
    assert(out.count == 3 && out.last.kind == OSK_EV_TEXT && out.last.code == KEY_2 &&
           out.last.key == '@' && strcmp(out.last.text, "@") == 0);
    assert(osk_nav(&k, '\t', collect, &out) && k.layer == OSK_LAYER_SYM2);
    assert(osk_nav(&k, K_LEFT, collect, &out) && k.nav_col == 9);
    assert(osk_nav(&k, '\t', collect, &out) && k.layer == OSK_LAYER_FN && k.nav_col == 5);
    assert(osk_nav(&k, '\t', collect, &out) && k.layer == OSK_LAYER_ALPHA);
    assert(osk_nav(&k, '\t', collect, &out) && k.layer == OSK_LAYER_SYM);
    assert(osk_nav(&k, 27, collect, &out));
    assert(out.count == 4 && out.last.kind == OSK_EV_ACTION && out.last.action == OSK_ACT_VIS_CHANGED &&
           out.last.arg == OSK_HIDDEN && k.vis == OSK_HIDDEN && !k.nav_active);
    assert(osk_set_visibility(&k, OSK_VIS_EXPAND) && osk_nav(&k, K_DOWN, collect, &out));
    assert(osk_touch(&k, OSK_TOUCH_DOWN, 1, k.pin_x0[0], k.row_h / 2, 1, collect, &out));
    assert(!k.nav_active && osk_touch(&k, OSK_TOUCH_CANCEL, 0, 0, 0, 0, NULL, NULL));
    assert(osk_nav(&k, K_DOWN, collect, &out) && k.nav_active);
    assert(osk_nav(&k, K_ACT_OSK, collect, &out));
    assert(out.count == 5 && out.last.action == OSK_ACT_VIS_CHANGED && k.vis == OSK_HIDDEN && !k.nav_active);
    puts("PASS OSK focus movement, key/text emission, layers, dismissal, and touch handoff");

    osk_init(&k, 0);
    out.count = 0;
    assert(osk_set_visibility(&k, OSK_VIS_EXPAND) && osk_nav(&k, K_DOWN, collect, &out));
    assert(osk_nav(&k, K_DOWN, collect, &out));
    for (int i = 0; i < 4; i++) assert(osk_nav(&k, K_LEFT, collect, &out));
    assert(k.nav_row == 2 && k.nav_col == 0);
    assert(osk_nav(&k, '\n', collect, &out) && k.mod_state[OSK_MOD_SHIFT] == OSK_MOD_ARMED && out.count == 0);
    assert(osk_nav(&k, K_RIGHT, collect, &out) && osk_nav(&k, '\n', collect, &out));
    assert(out.count == 1 && out.last.kind == OSK_EV_KEY && out.last.code == KEY_Z &&
           out.last.key == 'Z' && out.last.mods == KEYS_SHIFT && k.mod_state[OSK_MOD_SHIFT] == OSK_MOD_OFF);
    assert(osk_nav(&k, K_LEFT, collect, &out) && osk_nav(&k, K_LEFT, collect, &out));
    assert(osk_nav(&k, '\n', collect, &out));
    assert(out.count == 2 && out.last.kind == OSK_EV_KEY && out.last.code == KEY_BACKSPACE && out.last.key == '\b');
    assert(osk_nav(&k, K_DOWN, collect, &out) && k.nav_col == 5);
    assert(osk_nav(&k, K_LEFT, collect, &out) && osk_nav(&k, K_LEFT, collect, &out));
    assert(osk_nav(&k, '\n', collect, &out));
    assert(out.count == 3 && out.last.kind == OSK_EV_KEY && out.last.code == KEY_SPACE && out.last.key == ' ');
    puts("PASS OSK focus uses sticky modifiers, Backspace, and Space");
}

int main(void)
{
    match_bits();
    buttons();
    axes();
    keyboard_nav();
    return 0;
}
