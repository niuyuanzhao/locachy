/*
 * Shared three-state on-screen keyboard engine (osk.h):
 *   OSK_HIDDEN (0px) -> OSK_BAR (1-row scrollable accessory strip) <-> OSK_FULL (+ 4-row keys)
 * plus optional Rime candidate strip when composing. Pure C99/POSIX with no
 * Wayland, XKB, GLib, FreeType or libinput dependencies; compiled into both
 * liblocachy.a (glibc) and liblocachy-musl.a (static musl).
 */
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "base.h"
#include "osk.h"
#include "panel.h"

#define OSK_REPEAT_DELAY_MS    450
#define OSK_REPEAT_INTERVAL_MS 80
#define OSK_SLOP_LOGICAL_PX    12
#define OSK_GAP_LOGICAL_PX     4
#define OSK_PAD_LOGICAL_PX     4
#define OSK_PIN_BTN_LOGICAL_PX 44

enum osk_region {
    OSK_REG_NONE      = 0,
    OSK_REG_CAND      = 1,
    OSK_REG_STRIP     = 2,
    OSK_REG_PINNED    = 3,
    OSK_REG_MAIN      = 4,
    OSK_REG_STRIP_NAV = 5,
};

enum osk_ktype {
    K_CHAR = 0,
    K_SPEC,
    K_MOD,
    K_LAYER,
    K_ACT,
    K_IME,
    K_DOCK,
};

#define KFLAG_REPEAT 1u

struct osk_key {
    const char *label;
    uint8_t type;
    uint8_t flags;
    uint16_t weight; /* logical min px in strip; hundredths of 1u in main rows */
    uint16_t code;   /* Linux evdev KEY_* */
    int16_t key;     /* LOCachy K_* or ASCII */
    int16_t arg;     /* osk_mod, osk_layer (-1 = toggle FN), or osk_action */
};

struct osk_row {
    const struct osk_key *keys;
    int count;
    int indent; /* hundredths of 1u on each side */
};

/* Scrollable top accessory strip (always shown in OSK_BAR and OSK_FULL). */
static const struct osk_key strip_keys[] = {
    { "Ctrl",  K_MOD,   0,            48, 0,            0,      OSK_MOD_CTRL  },
    { "Shift", K_MOD,   0,            52, 0,            0,      OSK_MOD_SHIFT },
    { "Alt",   K_MOD,   0,            44, 0,            0,      OSK_MOD_ALT   },
    { "Super", K_MOD,   0,            52, 0,            0,      OSK_MOD_SUPER },
    { "Esc",   K_SPEC,  0,            44, KEY_ESC,      27,     0 },
    { "Tab",   K_SPEC,  0,            44, KEY_TAB,      '\t',   0 },
    { "Ret",   K_SPEC,  0,            44, KEY_ENTER,    '\n',   0 },
    { "<-",    K_SPEC,  KFLAG_REPEAT, 44, KEY_LEFT,     K_LEFT, 0 },
    { "v",     K_SPEC,  KFLAG_REPEAT, 44, KEY_DOWN,     K_DOWN, 0 },
    { "^",     K_SPEC,  KFLAG_REPEAT, 44, KEY_UP,       K_UP,   0 },
    { "->",    K_SPEC,  KFLAG_REPEAT, 44, KEY_RIGHT,    K_RIGHT,0 },
    { "Del",   K_SPEC,  KFLAG_REPEAT, 44, KEY_DELETE,   K_DEL,  0 },
    { "Fn",    K_LAYER, 0,            44, 0,            0,      -1 },
    { "Home",  K_SPEC,  0,            48, KEY_HOME,     K_BOL,  0 },
    { "End",   K_SPEC,  0,            44, KEY_END,      K_EOL,  0 },
    { "PgUp",  K_SPEC,  0,            48, KEY_PAGEUP,   K_PGUP, 0 },
    { "PgDn",  K_SPEC,  0,            48, KEY_PAGEDOWN, K_PGDN, 0 },
    { "IME",   K_IME,   0,            48, 0,            0,      OSK_ACT_IME_TOGGLE },
    { "Dock",  K_DOCK,  0,            52, 0,            0,      OSK_ACT_DOCK_TOGGLE },
};
#define STRIP_COUNT ((int)(sizeof strip_keys / sizeof strip_keys[0]))

/* Layer 0: OSK_LAYER_ALPHA */
static const struct osk_key alpha_r0[] = {
    { "q", K_CHAR, 0, 100, KEY_Q, 'q', 0 }, { "w", K_CHAR, 0, 100, KEY_W, 'w', 0 },
    { "e", K_CHAR, 0, 100, KEY_E, 'e', 0 }, { "r", K_CHAR, 0, 100, KEY_R, 'r', 0 },
    { "t", K_CHAR, 0, 100, KEY_T, 't', 0 }, { "y", K_CHAR, 0, 100, KEY_Y, 'y', 0 },
    { "u", K_CHAR, 0, 100, KEY_U, 'u', 0 }, { "i", K_CHAR, 0, 100, KEY_I, 'i', 0 },
    { "o", K_CHAR, 0, 100, KEY_O, 'o', 0 }, { "p", K_CHAR, 0, 100, KEY_P, 'p', 0 },
};
static const struct osk_key alpha_r1[] = {
    { "a", K_CHAR, 0, 100, KEY_A, 'a', 0 }, { "s", K_CHAR, 0, 100, KEY_S, 's', 0 },
    { "d", K_CHAR, 0, 100, KEY_D, 'd', 0 }, { "f", K_CHAR, 0, 100, KEY_F, 'f', 0 },
    { "g", K_CHAR, 0, 100, KEY_G, 'g', 0 }, { "h", K_CHAR, 0, 100, KEY_H, 'h', 0 },
    { "j", K_CHAR, 0, 100, KEY_J, 'j', 0 }, { "k", K_CHAR, 0, 100, KEY_K, 'k', 0 },
    { "l", K_CHAR, 0, 100, KEY_L, 'l', 0 },
};
static const struct osk_key alpha_r2[] = {
    { "Shift", K_MOD,  0,            150, 0,             0,    OSK_MOD_SHIFT },
    { "z",     K_CHAR, 0,            100, KEY_Z,         'z',  0 },
    { "x",     K_CHAR, 0,            100, KEY_X,         'x',  0 },
    { "c",     K_CHAR, 0,            100, KEY_C,         'c',  0 },
    { "v",     K_CHAR, 0,            100, KEY_V,         'v',  0 },
    { "b",     K_CHAR, 0,            100, KEY_B,         'b',  0 },
    { "n",     K_CHAR, 0,            100, KEY_N,         'n',  0 },
    { "m",     K_CHAR, 0,            100, KEY_M,         'm',  0 },
    { "Bksp",  K_SPEC, KFLAG_REPEAT, 150, KEY_BACKSPACE, '\b', 0 },
};
static const struct osk_key alpha_r3[] = {
    { "123",   K_LAYER, 0,            150, 0,         0,    OSK_LAYER_SYM },
    { "IME",   K_IME,   0,            120, 0,         0,    OSK_ACT_IME_TOGGLE },
    { ",",     K_CHAR,  0,            100, KEY_COMMA, ',',  0 },
    { "Space", K_SPEC,  KFLAG_REPEAT, 360, KEY_SPACE, ' ',  0 },
    { ".",     K_CHAR,  0,            100, KEY_DOT,   '.',  0 },
    { "Enter", K_SPEC,  0,            170, KEY_ENTER, '\n', 0 },
};

/* Layer 1: OSK_LAYER_SYM, as the first symbol layer of Gboard and AOSP's
 * keyboard: digits, then the punctuation people type most (! ? @ ...). */
static const struct osk_key sym_r0[] = {
    { "1", K_CHAR, 0, 100, KEY_1, '1', 0 }, { "2", K_CHAR, 0, 100, KEY_2, '2', 0 },
    { "3", K_CHAR, 0, 100, KEY_3, '3', 0 }, { "4", K_CHAR, 0, 100, KEY_4, '4', 0 },
    { "5", K_CHAR, 0, 100, KEY_5, '5', 0 }, { "6", K_CHAR, 0, 100, KEY_6, '6', 0 },
    { "7", K_CHAR, 0, 100, KEY_7, '7', 0 }, { "8", K_CHAR, 0, 100, KEY_8, '8', 0 },
    { "9", K_CHAR, 0, 100, KEY_9, '9', 0 }, { "0", K_CHAR, 0, 100, KEY_0, '0', 0 },
};
static const struct osk_key sym_r1[] = {
    { "@", K_CHAR, 0, 100, KEY_2,     '@', 0 }, { "#", K_CHAR, 0, 100, KEY_3,     '#', 0 },
    { "$", K_CHAR, 0, 100, KEY_4,     '$', 0 }, { "_", K_CHAR, 0, 100, KEY_MINUS, '_', 0 },
    { "&", K_CHAR, 0, 100, KEY_7,     '&', 0 }, { "-", K_CHAR, 0, 100, KEY_MINUS, '-', 0 },
    { "+", K_CHAR, 0, 100, KEY_EQUAL, '+', 0 }, { "(", K_CHAR, 0, 100, KEY_9,     '(', 0 },
    { ")", K_CHAR, 0, 100, KEY_0,     ')', 0 }, { "/", K_CHAR, 0, 100, KEY_SLASH, '/', 0 },
};
static const struct osk_key sym_r2[] = {
    { "#+", K_LAYER, 0, 150, 0, 0, OSK_LAYER_SYM2 },
    { "*",  K_CHAR, 0, 100, KEY_8,          '*', 0 }, { "\"", K_CHAR, 0, 100, KEY_APOSTROPHE, '"',  0 },
    { "'",  K_CHAR, 0, 100, KEY_APOSTROPHE, '\'', 0 }, { ":",  K_CHAR, 0, 100, KEY_SEMICOLON,  ':',  0 },
    { ";",  K_CHAR, 0, 100, KEY_SEMICOLON,  ';', 0 }, { "!",  K_CHAR, 0, 100, KEY_1,          '!',  0 },
    { "?",  K_CHAR, 0, 100, KEY_SLASH,      '?', 0 },
    { "Bksp", K_SPEC, KFLAG_REPEAT, 150, KEY_BACKSPACE, '\b', 0 },
};
static const struct osk_key sym_r3[] = {
    { "ABC",   K_LAYER, 0,            150, 0,         0,    OSK_LAYER_ALPHA },
    { "IME",   K_IME,   0,            120, 0,         0,    OSK_ACT_IME_TOGGLE },
    { ",",     K_CHAR,  0,            100, KEY_COMMA, ',',  0 },
    { "Space", K_SPEC,  KFLAG_REPEAT, 360, KEY_SPACE, ' ',  0 },
    { ".",     K_CHAR,  0,            100, KEY_DOT,   '.',  0 },
    { "Enter", K_SPEC,  0,            170, KEY_ENTER, '\n', 0 },
};

/* Layer 2: OSK_LAYER_SYM2: the rest of ASCII, the shifted digit row first as
 * on a hardware keyboard; the bottom row is the first symbol layer's. */
static const struct osk_key sym2_r0[] = {
    { "!", K_CHAR, 0, 100, KEY_1, '!', 0 }, { "@", K_CHAR, 0, 100, KEY_2, '@', 0 },
    { "#", K_CHAR, 0, 100, KEY_3, '#', 0 }, { "$", K_CHAR, 0, 100, KEY_4, '$', 0 },
    { "%", K_CHAR, 0, 100, KEY_5, '%', 0 }, { "^", K_CHAR, 0, 100, KEY_6, '^', 0 },
    { "&", K_CHAR, 0, 100, KEY_7, '&', 0 }, { "*", K_CHAR, 0, 100, KEY_8, '*', 0 },
    { "(", K_CHAR, 0, 100, KEY_9, '(', 0 }, { ")", K_CHAR, 0, 100, KEY_0, ')', 0 },
};
static const struct osk_key sym2_r1[] = {
    { "`", K_CHAR, 0, 100, KEY_GRAVE,      '`', 0 }, { "~", K_CHAR, 0, 100, KEY_GRAVE,      '~', 0 },
    { "-", K_CHAR, 0, 100, KEY_MINUS,      '-', 0 }, { "_", K_CHAR, 0, 100, KEY_MINUS,      '_', 0 },
    { "=", K_CHAR, 0, 100, KEY_EQUAL,      '=', 0 }, { "+", K_CHAR, 0, 100, KEY_EQUAL,      '+', 0 },
    { "[", K_CHAR, 0, 100, KEY_LEFTBRACE,  '[', 0 }, { "]", K_CHAR, 0, 100, KEY_RIGHTBRACE, ']', 0 },
    { "{", K_CHAR, 0, 100, KEY_LEFTBRACE,  '{', 0 }, { "}", K_CHAR, 0, 100, KEY_RIGHTBRACE, '}', 0 },
};
static const struct osk_key sym2_r2[] = {
    { "123", K_LAYER, 0, 150, 0, 0, OSK_LAYER_SYM },
    { "\\", K_CHAR, 0, 100, KEY_BACKSLASH,  '\\', 0 }, { "|",  K_CHAR, 0, 100, KEY_BACKSLASH,  '|', 0 },
    { "<",  K_CHAR, 0, 100, KEY_COMMA,      '<',  0 }, { ">",  K_CHAR, 0, 100, KEY_DOT,        '>', 0 },
    { "'",  K_CHAR, 0, 100, KEY_APOSTROPHE, '\'', 0 }, { "\"", K_CHAR, 0, 100, KEY_APOSTROPHE, '"', 0 },
    { "?",  K_CHAR, 0, 100, KEY_SLASH,      '?',  0 },
    { "Bksp", K_SPEC, KFLAG_REPEAT, 150, KEY_BACKSPACE, '\b', 0 },
};

/* Layer 3: OSK_LAYER_FN */
static const struct osk_key fn_r0[] = {
    { "F1", K_SPEC, 0, 100, KEY_F1, K_F1 + 0, 0 }, { "F2", K_SPEC, 0, 100, KEY_F2, K_F1 + 1, 0 },
    { "F3", K_SPEC, 0, 100, KEY_F3, K_F1 + 2, 0 }, { "F4", K_SPEC, 0, 100, KEY_F4, K_F1 + 3, 0 },
    { "F5", K_SPEC, 0, 100, KEY_F5, K_F1 + 4, 0 }, { "F6", K_SPEC, 0, 100, KEY_F6, K_F1 + 5, 0 },
};
static const struct osk_key fn_r1[] = {
    { "F7",  K_SPEC, 0, 100, KEY_F7,  K_F1 + 6,  0 }, { "F8",  K_SPEC, 0, 100, KEY_F8,  K_F1 + 7,  0 },
    { "F9",  K_SPEC, 0, 100, KEY_F9,  K_F1 + 8,  0 }, { "F10", K_SPEC, 0, 100, KEY_F10, K_F1 + 9,  0 },
    { "F11", K_SPEC, 0, 100, KEY_F11, K_F1 + 10, 0 }, { "F12", K_SPEC, 0, 100, KEY_F12, K_F1 + 11, 0 },
};
static const struct osk_key fn_r2[] = {
    { "Vol-", K_ACT, 0, 100, 0, 0, OSK_ACT_VOL_DOWN },
    { "Mute", K_ACT, 0, 100, 0, 0, OSK_ACT_VOL_MUTE },
    { "Vol+", K_ACT, 0, 100, 0, 0, OSK_ACT_VOL_UP   },
    { "Mic",  K_ACT, 0, 100, 0, 0, OSK_ACT_MIC_MUTE },
    { "Bri-", K_ACT, 0, 100, 0, 0, OSK_ACT_BRI_DOWN },
    { "Bri+", K_ACT, 0, 100, 0, 0, OSK_ACT_BRI_UP   },
    { "Main", K_ACT, 0, 100, 0, 0, OSK_ACT_HOME     },
    { "Lock", K_ACT, 0, 100, 0, 0, OSK_ACT_LOCK     },
};
static const struct osk_key fn_r3[] = {
    { "ABC",   K_LAYER, 0,            100, 0,            0,      OSK_LAYER_ALPHA },
    { "Ins",   K_SPEC,  0,            100, KEY_INSERT,   K_INS,  0 },
    { "Del",   K_SPEC,  KFLAG_REPEAT, 100, KEY_DELETE,   K_DEL,  0 },
    { "Home",  K_SPEC,  0,            100, KEY_HOME,     K_BOL,  0 },
    { "End",   K_SPEC,  0,            100, KEY_END,      K_EOL,  0 },
    { "PgUp",  K_SPEC,  0,            100, KEY_PAGEUP,   K_PGUP, 0 },
    { "PgDn",  K_SPEC,  0,            100, KEY_PAGEDOWN, K_PGDN, 0 },
    { "PrtSc", K_SPEC,  0,            100, KEY_SYSRQ,    0,      0 },
};

#define ROW_DEF(arr, ind) { (arr), (int)(sizeof(arr) / sizeof((arr)[0])), (ind) }
static const struct osk_row layers[4][4] = {
    [OSK_LAYER_ALPHA] = { ROW_DEF(alpha_r0, 0), ROW_DEF(alpha_r1, 50), ROW_DEF(alpha_r2, 0), ROW_DEF(alpha_r3, 0) },
    [OSK_LAYER_SYM]   = { ROW_DEF(sym_r0, 0),   ROW_DEF(sym_r1, 0),    ROW_DEF(sym_r2, 0),   ROW_DEF(sym_r3, 0)   },
    [OSK_LAYER_SYM2]  = { ROW_DEF(sym2_r0, 0),  ROW_DEF(sym2_r1, 0),   ROW_DEF(sym2_r2, 0),  ROW_DEF(sym_r3, 0)   },
    [OSK_LAYER_FN]    = { ROW_DEF(fn_r0, 0),    ROW_DEF(fn_r1, 0),     ROW_DEF(fn_r2, 0),    ROW_DEF(fn_r3, 0)    },
};

static const char *const policy_names[] = {
    [OSK_POLICY_OFF]    = "off",
    [OSK_POLICY_MANUAL] = "manual",
    [OSK_POLICY_TABLET] = "tablet",
    [OSK_POLICY_ON]     = "on",
};

static int px_scale(int logical, int scale120)
{
    int sc = scale120 > 0 ? scale120 : 120;
    int v = (logical * sc + 60) / 120;
    return logical > 0 && v < 1 ? 1 : v;
}

static unsigned osk_effective_mods(const struct osk *osk)
{
    static const unsigned bits[OSK_MOD_COUNT] = { KEYS_CTRL, KEYS_SHIFT, KEYS_ALT, KEYS_META };
    unsigned m = 0;
    for (int i = 0; i < OSK_MOD_COUNT; i++) {
        if (osk->mod_state[i] || osk->mod_held[i]) m |= bits[i];
    }
    return m;
}

static void osk_consume_armed(struct osk *osk)
{
    for (int i = 0; i < OSK_MOD_COUNT; i++) {
        if (osk->mod_state[i] == OSK_MOD_ARMED) {
            osk->mod_state[i] = OSK_MOD_OFF;
            osk->dirty = 1;
        }
    }
}

static const struct panel_font *osk_pick_font(int row_h, int pct, int bold)
{
    int fh = row_h * pct / 100;
    return panel_font(fh < 12 ? 12 : fh, bold);
}

static enum panel_icon osk_key_icon(const struct osk *osk, const struct osk_key *k, int region)
{
    if (k->type == K_MOD && k->arg == OSK_MOD_SHIFT && region == OSK_REG_MAIN) {
        int st = osk->mod_state[OSK_MOD_SHIFT];
        if (st == OSK_MOD_LOCKED) return PANEL_ICON_SHIFT_LOCK;
        if (st == OSK_MOD_ARMED || osk->mod_held[OSK_MOD_SHIFT] > 0) return PANEL_ICON_SHIFT_FILL;
        return PANEL_ICON_SHIFT;
    }
    if (k->type != K_SPEC) return PANEL_ICON_NONE;
    switch (k->code) {
    case KEY_LEFT:      return PANEL_ICON_LEFT;
    case KEY_RIGHT:     return PANEL_ICON_RIGHT;
    case KEY_UP:        return PANEL_ICON_UP;
    case KEY_DOWN:      return PANEL_ICON_DOWN;
    case KEY_ENTER:     return PANEL_ICON_RETURN;
    case KEY_BACKSPACE: return PANEL_ICON_BACKSPACE;
    case KEY_TAB:       return PANEL_ICON_TAB;
    default:            return PANEL_ICON_NONE;
    }
}

static const char *osk_key_label(const struct osk *osk, const struct osk_key *k, char tmp[4])
{
    if (k->type == K_IME) return osk->ime_label[0] ? osk->ime_label : "RAW";
    if (k->type == K_DOCK) return osk->dock ? _("Dock") : _("Float");
    if (k->type == K_CHAR && k->key >= 'a' && k->key <= 'z' && (osk_effective_mods(osk) & KEYS_SHIFT)) {
        tmp[0] = (char)(k->key - 'a' + 'A');
        tmp[1] = '\0';
        return tmp;
    }
    if (k->type == K_ACT && (k->arg == OSK_ACT_HOME || k->arg == OSK_ACT_LOCK))
        return _(k->label);
    return k->label;
}

static int osk_measure_text(const char *s, const struct panel_font *f, int fallback_cw)
{
    return (!s || !s[0]) ? 0 : f ? panel_text_width(s, f) : base_utf8_cells(s, BASE_UTF8_TOLERANT) * fallback_cw;
}

static int osk_strip_key_h(const struct osk *osk)
{
    if (!osk || osk->row_h <= 0) return 0;
    if (osk->strip_sb_h <= 0) return osk->row_h;
    int kh = osk->row_h - osk->strip_sb_h - px_scale(2, osk->scale120);
    return kh > 1 ? kh : 1;
}

static int osk_row0_max_scroll(const struct osk *osk, int cand)
{
    int vp_w = cand ? (osk->cand_vp_x1 - osk->cand_vp_x0) : (osk->strip_vp_x1 - osk->strip_vp_x0);
    int cw = cand ? osk->cand_content_w : osk->strip_content_w;
    return cw > vp_w ? cw - vp_w : 0;
}

static int osk_set_scroll(struct osk *osk, int value, int from_pointer)
{
    int max = osk_row0_max_scroll(osk, 0);
    if (!max) return 0;
    if (from_pointer) {
        int width = osk->strip_vp_x1 - osk->strip_vp_x0;
        if (width <= 0) return 0;
        value = (int)((int64_t)(value - osk->strip_vp_x0) * max / width);
    }
    value = base_clamp(value, 0, max);
    if (value == osk->strip_scroll) return 0;
    osk->strip_scroll = value;
    osk->dirty = 1;
    return 1;
}

static void osk_cand_measure(struct osk *osk)
{
    memset(osk->cand_x0, 0, sizeof osk->cand_x0);
    memset(osk->cand_x1, 0, sizeof osk->cand_x1);
    if (osk->cand_h <= 0 || osk->cand_n <= 0) {
        osk->cand_content_w = 0;
        return;
    }
    int gap = px_scale(OSK_GAP_LOGICAL_PX, osk->scale120);
    int pad_x = px_scale(14, osk->scale120);
    int min_w = px_scale(36, osk->scale120);
    const struct panel_font *f = osk_pick_font(osk->cand_h, 55, 0);
    int fw = 0, fh = 0;
    panel_font_size(f, &fw, &fh);
    int cw = fw > 0 ? fw : base_clamp(osk->cand_h / 3, 6, 14);
    int cx = 0;
    for (int i = 0; i < osk->cand_n && i < OSK_CAND_WIN; i++) {
        int bw = osk_measure_text(osk->cand_text[i], f, cw) + pad_x;
        if (bw < min_w) bw = min_w;
        osk->cand_x0[i] = cx;
        osk->cand_x1[i] = cx + bw;
        cx += bw + gap;
    }
    osk->cand_content_w = cx > gap ? cx - gap : 0;
}

/* Keep at least one viewport of preloaded candidates ahead (and behind when
 * cand_base > 0) by sliding the inline OSK_CAND_WIN window without moving any
 * visible candidate on screen. */
static void osk_cand_preload(struct osk *osk)
{
    if (!osk || !osk->cand_fetch || osk->cand_h <= 0) return;
    int vp_w = osk->cand_vp_x1 - osk->cand_vp_x0;
    if (vp_w <= 0) return;

    for (int tries = 0; tries < 8 && osk->cand_more &&
                        osk->cand_content_w - (osk->cand_scroll + vp_w) < vp_w; tries++) {
        int eff_scroll = osk->cand_scroll > 0 ? osk->cand_scroll : 0;
        int max_drop_l = 0;
        while (max_drop_l + 1 < osk->cand_n && osk->cand_x0[max_drop_l + 1] <= eff_scroll)
            max_drop_l++;
        int want = (OSK_CAND_WIN - osk->cand_n) + max_drop_l;
        if (want > OSK_CAND_CHUNK) want = OSK_CAND_CHUNK;
        if (want <= 0) break;

        char tmp[OSK_CAND_CHUNK][48];
        int more = 0;
        int got = osk->cand_fetch(osk->cand_base + osk->cand_n, tmp, want, &more, osk->cand_fetch_arg);
        if (got > want) got = want;
        if (got <= 0) { osk->cand_more = 0; break; }
        osk->cand_more = more ? 1 : 0;

        int drop = osk->cand_n + got - OSK_CAND_WIN;
        if (drop > 0) {
            int shift = osk->cand_x0[drop];
            memmove(osk->cand_text, osk->cand_text + drop,
                    (size_t)(osk->cand_n - drop) * sizeof osk->cand_text[0]);
            osk->cand_base += drop;
            osk->cand_n -= drop;
            osk->cand_scroll -= shift;
            for (int i = 0; i < OSK_SLOTS_MAX; i++) {
                struct osk_slot *s = &osk->slots[i];
                if (s->active && s->region == OSK_REG_CAND && s->key_idx >= 0)
                    s->key_idx = s->key_idx >= drop ? s->key_idx - drop : -1;
            }
        }
        memcpy(osk->cand_text + osk->cand_n, tmp, (size_t)got * sizeof osk->cand_text[0]);
        osk->cand_n += got;
        osk_cand_measure(osk);
    }

    for (int tries = 0; tries < 8 && osk->cand_base > 0 && osk->cand_scroll < vp_w; tries++) {
        int right_vis = (osk->cand_scroll > 0 ? osk->cand_scroll : 0) + vp_w;
        int max_drop_r = 0;
        while (max_drop_r < osk->cand_n && osk->cand_x0[osk->cand_n - 1 - max_drop_r] >= right_vis)
            max_drop_r++;
        int want = (OSK_CAND_WIN - osk->cand_n) + max_drop_r;
        if (want > osk->cand_base) want = osk->cand_base;
        if (want > OSK_CAND_CHUNK) want = OSK_CAND_CHUNK;
        if (want <= 0) break;

        char tmp[OSK_CAND_CHUNK][48];
        int dummy = 0, new_base = osk->cand_base - want;
        int got = osk->cand_fetch(new_base, tmp, want, &dummy, osk->cand_fetch_arg);
        if (got != want) break;

        int drop_r = osk->cand_n + got - OSK_CAND_WIN;
        if (drop_r > 0) {
            osk->cand_n -= drop_r;
            osk->cand_more = 1;
        }
        memmove(osk->cand_text + got, osk->cand_text, (size_t)osk->cand_n * sizeof osk->cand_text[0]);
        memcpy(osk->cand_text, tmp, (size_t)got * sizeof osk->cand_text[0]);
        osk->cand_base = new_base;
        osk->cand_n += got;
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            struct osk_slot *s = &osk->slots[i];
            if (s->active && s->region == OSK_REG_CAND && s->key_idx >= 0)
                s->key_idx = s->key_idx + got < osk->cand_n ? s->key_idx + got : -1;
        }
        osk_cand_measure(osk);
        osk->cand_scroll += osk->cand_x0[got];
    }
}

static int osk_cand_scroll_by(struct osk *osk, int delta)
{
    if (!osk || osk->cand_h <= 0 || osk->cand_n <= 0 || delta == 0) return 0;
    int old_base = osk->cand_base, old_scroll = osk->cand_scroll;
    osk->cand_scroll += delta;
    osk_cand_preload(osk);
    int max = osk_row0_max_scroll(osk, 1);
    osk->cand_scroll = base_clamp(osk->cand_scroll, 0, max);
    if (osk->cand_base == old_base && osk->cand_scroll == old_scroll) return 0;
    osk->dirty = 1;
    return 1;
}

static void osk_layout_update(struct osk *osk)
{
    if (!osk) return;
    memset(osk->cand_x0, 0, sizeof osk->cand_x0);
    memset(osk->cand_x1, 0, sizeof osk->cand_x1);
    memset(osk->strip_x0, 0, sizeof osk->strip_x0);
    memset(osk->strip_x1, 0, sizeof osk->strip_x1);
    osk->pin_x0[0] = osk->pin_x0[1] = osk->pin_x1[0] = osk->pin_x1[1] = 0;
    if (osk->vis == OSK_HIDDEN || osk->width <= 0 || osk->height <= 0) {
        osk->row_h = 0;
        osk->cand_h = 0;
        osk->pinned_w = 0;
        osk->strip_content_w = 0;
        osk->strip_vp_x0 = osk->strip_vp_x1 = 0;
        osk->strip_nav_w = 0;
        osk->strip_sb_h = 0;
        osk->strip_scroll = 0;
        osk->cand_scroll = 0;
        osk->cand_content_w = 0;
        osk->cand_vp_x0 = osk->cand_vp_x1 = 0;
        osk->cand_pre_x0 = osk->cand_pre_x1 = 0;
        return;
    }

    int pad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120);
    int gap = px_scale(OSK_GAP_LOGICAL_PX, osk->scale120);
    int has_cand = osk->cand_n > 0 || osk->cand_preedit[0]; /* composing: the candidate bar */
    int n_rows = (osk->vis == OSK_FULL) ? 5 : 1;

    if (2 * pad + n_rows * gap >= osk->height) {
        pad = 0;
        gap = 1;
    }
    /* Row 0 hosts the accessory strip normally and swaps in-place to the Rime
     * candidate bar while composing so total OSK height and main key positions
     * never jump when candidates appear or disappear. */
    int avail = osk->height - 2 * pad - (n_rows - 1) * gap;
    if (avail < n_rows) avail = n_rows;
    osk->row_h = avail / n_rows;
    osk->cand_h = has_cand ? osk->row_h : 0;

    /* Measure pinned right-side buttons and strip keys from actual label widths. */
    const struct panel_font *sf = osk_pick_font(osk->row_h, 42, 0);
    int sfw = 0, sfh = 0;
    panel_font_size(sf, &sfw, &sfh);
    int scw = sfw > 0 ? sfw : base_clamp(osk->row_h / 4, 6, 16);
    int pad_x = px_scale(14, osk->scale120);

    int pin_min = px_scale(OSK_PIN_BTN_LOGICAL_PX, osk->scale120);
    int pw[2] = { pin_min, pin_min };
    osk->pinned_w = pw[0] + pw[1] + 3 * gap + pad;
    if (osk->pinned_w > osk->width) {
        osk->pinned_w = osk->width;
        int inner = osk->pinned_w - 3 * gap - pad;
        pw[0] = pw[1] = inner > 1 ? inner / 2 : (osk->pinned_w / 2 > 0 ? osk->pinned_w / 2 : 1);
    }
    int strip_end = osk->width - osk->pinned_w;
    osk->pin_x0[0] = strip_end + gap;
    osk->pin_x1[0] = base_clamp(osk->pin_x0[0] + pw[0], osk->pin_x0[0], osk->width);
    osk->pin_x0[1] = osk->pin_x1[0] + gap;
    osk->pin_x1[1] = base_clamp(osk->pin_x0[1] + pw[1], osk->pin_x0[1], osk->width);

    int cx = 0;
    for (int i = 0; i < STRIP_COUNT && i < OSK_STRIP_MAX; i++) {
        int min_w = px_scale(strip_keys[i].weight, osk->scale120);
        int bw = min_w;
        if (osk_key_icon(osk, &strip_keys[i], OSK_REG_STRIP) == PANEL_ICON_NONE) {
            char tmp[4];
            const char *lab = osk_key_label(osk, &strip_keys[i], tmp);
            int tw = osk_measure_text(lab, sf, scw) + pad_x;
            if (tw > bw) bw = tw;
        }
        osk->strip_x0[i] = cx;
        osk->strip_x1[i] = cx + bw;
        cx += bw + gap;
    }
    osk->strip_content_w = cx > gap ? cx - gap : 0;

    int strip_avail = strip_end > pad + gap ? strip_end - pad - gap : 0;
    int nav_w = px_scale(30, osk->scale120);
    int sb_h = osk->row_h >= px_scale(20, osk->scale120) ? px_scale(4, osk->scale120) : 0;
    if (osk->strip_content_w > strip_avail && strip_avail >= 2 * (nav_w + gap) + px_scale(48, osk->scale120)) {
        osk->strip_nav_w = nav_w;
        osk->strip_vp_x0 = pad + nav_w + gap;
        osk->strip_vp_x1 = strip_end - gap - nav_w - gap;
        osk->strip_sb_h = sb_h;
    } else {
        osk->strip_nav_w = 0;
        osk->strip_vp_x0 = pad;
        osk->strip_vp_x1 = strip_end > pad + gap ? strip_end - gap : pad;
        osk->strip_sb_h = (osk->strip_content_w > osk->strip_vp_x1 - osk->strip_vp_x0) ? sb_h : 0;
    }

    int max_scroll = osk_row0_max_scroll(osk, 0);
    osk->strip_scroll = base_clamp(osk->strip_scroll, 0, max_scroll);

    if (!has_cand) {
        osk->cand_scroll = 0;
        osk->cand_content_w = 0;
        osk->cand_vp_x0 = osk->cand_vp_x1 = 0;
        osk->cand_pre_x0 = osk->cand_pre_x1 = 0;
        return;
    }

    const struct panel_font *f = osk_pick_font(osk->cand_h, 55, 0);
    int fw = 0, fh = 0;
    panel_font_size(f, &fw, &fh);
    int cw = fw > 0 ? fw : base_clamp(osk->cand_h / 3, 6, 14);
    int n = osk->cand_n, right = strip_end > gap ? strip_end - gap : pad;

    /* Preedit stays right-aligned beside the pinned controls so candidates
     * remain anchored at pad on the left regardless of typed input length. */
    osk->cand_vp_x0 = pad;
    osk->cand_pre_x0 = osk->cand_pre_x1 = right;
    if (osk->cand_preedit[0] && right > pad) {
        if (n == 0) {
            osk->cand_pre_x0 = pad;
            osk->cand_vp_x1 = pad;
        } else {
            int pre_w = osk_measure_text(osk->cand_preedit, f, cw) + 2 * gap, max_pw = (right - pad) / 3;
            int pw = pre_w > max_pw ? max_pw : pre_w;
            osk->cand_pre_x0 = right - pw;
            osk->cand_vp_x1 = osk->cand_pre_x0 > pad + gap ? osk->cand_pre_x0 - gap : pad;
        }
    } else {
        osk->cand_vp_x1 = right > pad ? right : pad;
    }

    if (n == 0) {
        osk->cand_content_w = 0;
        osk->cand_scroll = 0;
        return;
    }

    osk_cand_measure(osk);
    osk_cand_preload(osk);
    int cand_max = osk_row0_max_scroll(osk, 1);
    osk->cand_scroll = base_clamp(osk->cand_scroll, 0, cand_max);
}

static void osk_rect(const struct osk *osk, int region, int key_idx,
                     int *x0, int *y0, int *x1, int *y1)
{
    int pad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120);
    int gap = px_scale(OSK_GAP_LOGICAL_PX, osk->scale120);
    int top = pad, height = osk->row_h;
    switch (region) {
    case OSK_REG_STRIP: {
        int offset = osk->strip_vp_x0 - osk->strip_scroll;
        *x0 = offset + osk->strip_x0[key_idx];
        *x1 = offset + osk->strip_x1[key_idx];
        height = osk_strip_key_h(osk);
        break;
    }
    case OSK_REG_STRIP_NAV:
        *x0 = key_idx == 0 ? pad : osk->strip_vp_x1 + gap;
        *x1 = *x0 + osk->strip_nav_w;
        height = osk_strip_key_h(osk);
        break;
    case OSK_REG_PINNED:
        *x0 = osk->pin_x0[key_idx];
        *x1 = osk->pin_x1[key_idx];
        break;
    case OSK_REG_CAND:
        if (key_idx >= 0 && key_idx < osk->cand_n && osk->cand_x1[key_idx] > osk->cand_x0[key_idx]) {
            int offset = osk->cand_vp_x0 - osk->cand_scroll;
            *x0 = offset + osk->cand_x0[key_idx];
            *x1 = offset + osk->cand_x1[key_idx];
        } else {
            *x0 = *x1 = 0;
        }
        height = osk->cand_h;
        break;
    default: {
        int row = key_idx >> 4;
        int col = key_idx & 0xF;
        const struct osk_row *r = &layers[osk->layer][row];
        int total = 2 * r->indent;
        int before = r->indent;
        for (int i = 0; i < r->count; i++) {
            if (i < col) before += r->keys[i].weight;
            total += r->keys[i].weight;
        }
        int inner_w = osk->width - 2 * pad;
        if (inner_w < 1) inner_w = 1;
        int after = before + r->keys[col].weight;
        int lx0 = pad + (before * inner_w) / total + (col > 0 ? gap / 2 : 0);
        int lx1 = pad + (after * inner_w) / total - (col + 1 < r->count ? (gap - gap / 2) : 0);
        if (lx1 < lx0) lx1 = lx0;

        *x0 = lx0;
        *x1 = lx1;
        top += (row + 1) * (osk->row_h + gap);
        break;
    }
    }
    if (y0) *y0 = top;
    if (y1) *y1 = top + height;
}

static const struct osk_key *osk_key_for(const struct osk *osk, int region, int key_idx)
{
    if (region == OSK_REG_STRIP)
        return (key_idx >= 0 && key_idx < STRIP_COUNT) ? &strip_keys[key_idx] : NULL;
    if (region == OSK_REG_MAIN) {
        int r = key_idx >> 4;
        int c = key_idx & 0xF;
        if (r >= 0 && r < 4 && c >= 0 && c < layers[osk->layer][r].count)
            return &layers[osk->layer][r].keys[c];
    }
    return NULL;
}

static void osk_build_event(struct osk *osk, const struct osk_key *k, struct osk_event *ev)
{
    memset(ev, 0, sizeof *ev);
    if (k->type == K_CHAR || k->type == K_SPEC) {
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            if (osk->slots[i].active && osk->slots[i].mod_idx >= 0) osk->slots[i].mod_used = 1;
        }
    }
    unsigned mods = osk_effective_mods(osk);

    switch (k->type) {
    case K_CHAR: {
        int ch = k->key;
        if (ch >= 'a' && ch <= 'z') {
            ev->kind = OSK_EV_KEY;
            ev->code = k->code;
            ev->mods = mods;
            if (mods & KEYS_CTRL) ev->key = ch - 'a' + 1;
            else if (mods & KEYS_SHIFT) ev->key = ch - 'a' + 'A';
            else ev->key = ch;
        } else if (mods & (KEYS_CTRL | KEYS_ALT | KEYS_META)) {
            ev->kind = OSK_EV_KEY;
            ev->code = k->code;
            ev->mods = mods;
            if ((mods & KEYS_CTRL) && !(mods & (KEYS_ALT | KEYS_SHIFT)) && ch >= '0' && ch <= '9') {
                ev->key = K_CTRL_0 + (ch - '0');
            } else if ((mods & KEYS_CTRL) && ch >= '[' && ch <= '_') {
                ev->key = ch & 0x1F;
            } else {
                ev->key = ch;
            }
        } else {
            ev->kind = OSK_EV_TEXT;
            ev->code = k->code;
            ev->key = (unsigned char)ch;
            ev->text[0] = (char)ch;
            ev->text[1] = '\0';
        }
        break;
    }
    case K_SPEC:
        ev->kind = OSK_EV_KEY;
        ev->code = k->code;
        ev->key = k->key;
        ev->mods = mods;
        break;
    case K_ACT:
    case K_IME:
        ev->kind = OSK_EV_ACTION;
        ev->action = (enum osk_action)k->arg;
        break;
    case K_DOCK:
        osk->dock = !osk->dock;
        osk_layout_update(osk);
        ev->kind = OSK_EV_ACTION;
        ev->action = OSK_ACT_DOCK_TOGGLE;
        ev->arg = osk->dock;
        break;
    default:
        break;
    }
}

enum osk_policy osk_policy_parse(const char *s)
{
    for (size_t i = 0; s && i < sizeof policy_names / sizeof *policy_names; i++)
        if (!strcasecmp(s, policy_names[i])) return (enum osk_policy)i;
    return OSK_POLICY_TABLET;
}

static int osk_set_vis(struct osk *osk, enum osk_vis vis, int dismissed, int auto_val)
{
    if (!osk || osk->vis == vis) return 0;
    osk->vis = vis;
    osk->dismissed_cycle = dismissed;
    if (auto_val >= 0) osk->opened_by_auto = auto_val;
    osk_touch(osk, OSK_TOUCH_CANCEL, 0, 0, 0, 0, NULL, NULL);
    if (vis == OSK_HIDDEN) {
        osk->nav_active = 0;
        memset(osk->mod_held, 0, sizeof osk->mod_held);
    }
    osk->dirty = 1;
    osk_layout_update(osk);
    return 1;
}

void osk_init(struct osk *osk, int dock)
{
    if (!osk) return;
    memset(osk, 0, sizeof *osk);
    osk->vis = OSK_HIDDEN;
    osk->layer = OSK_LAYER_ALPHA;
    osk->dock = dock ? 1 : 0;
    osk->scale120 = 120;
    osk->row_px = OSK_ROW_HEIGHT_DEF;
    osk->cand_highlighted = -1;
    base_copy_z(osk->ime_label, sizeof osk->ime_label, "RAW");
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        osk->slots[i].key_idx = -1;
        osk->slots[i].mod_idx = -1;
    }
}

void osk_set_dock(struct osk *osk, int dock)
{
    if (!osk) return;
    int d = dock ? 1 : 0;
    if (osk->dock != d) {
        osk->dock = d;
        osk->dirty = 1;
        osk_layout_update(osk);
    }
}

void osk_set_row_height(struct osk *osk, int row_px)
{
    if (!osk) return;
    int h = row_px > 0 ? base_clamp(row_px, OSK_ROW_HEIGHT_MIN, OSK_ROW_HEIGHT_MAX) : OSK_ROW_HEIGHT_DEF;
    if (osk->row_px != h) {
        osk->row_px = h;
        osk->dirty = 1;
        osk_layout_update(osk);
    }
}

int osk_text_input(struct osk *osk, int active, enum osk_policy policy, int tablet_on)
{
    if (!osk) return 0;
    active = active ? 1 : 0;
    if (policy == OSK_POLICY_OFF) {
        osk->text_active = active;
        if (!active) {
            osk->dismissed_cycle = 0;
            osk->opened_by_auto = 0;
        }
        return osk_set_vis(osk, OSK_HIDDEN, osk->dismissed_cycle, 0);
    }

    int auto_ok = (policy == OSK_POLICY_ON) || (policy == OSK_POLICY_TABLET && tablet_on);
    if (osk->text_active != active) {
        osk->text_active = active;
        osk->dismissed_cycle = 0;
    }
    if (active && auto_ok && !osk->dismissed_cycle && osk->vis == OSK_HIDDEN)
        return osk_set_vis(osk, OSK_FULL, 0, 1);
    if ((!active || !auto_ok) && osk->opened_by_auto)
        return osk_set_vis(osk, OSK_HIDDEN, osk->dismissed_cycle, 0);
    return 0;
}

int osk_set_visibility(struct osk *osk, enum osk_vis_cmd cmd)
{
    if (!osk) return 0;
    if (cmd == OSK_VIS_TOGGLE) cmd = osk->vis == OSK_HIDDEN ? OSK_VIS_EXPAND : OSK_VIS_HIDE;
    return osk_set_vis(osk, cmd == OSK_VIS_COLLAPSE ? OSK_BAR : cmd == OSK_VIS_EXPAND ? OSK_FULL : OSK_HIDDEN,
                       cmd != OSK_VIS_EXPAND, cmd == OSK_VIS_COLLAPSE ? -1 : 0);
}

static void release_slot_mod(struct osk *osk, struct osk_slot *s);

void osk_set_ime_fetch(struct osk *osk, osk_cand_fetch_fn fetch, void *arg)
{
    if (!osk) return;
    osk->cand_fetch = fetch;
    osk->cand_fetch_arg = arg;
}

void osk_set_ime(struct osk *osk, const char *mode_label, const struct ime_menu *menu)
{
    if (!osk) return;
    struct ime_menu m = { .highlighted = -1, .last_page = 1 };
    if (menu) m = *menu;
    m.n = base_clamp(m.n, 0, OSK_CANDS_MAX);
    char label[sizeof osk->ime_label];
    base_copy_z(label, sizeof label, (mode_label && mode_label[0]) ? mode_label : osk->ime_label);

    int active = m.n > 0 || m.preedit[0];
    int page_sz = m.page_size > 0 ? m.page_size : (m.n > 0 ? m.n : 20);
    int global_hi = (active && m.highlighted >= 0) ? m.page * page_sz + m.highlighted : -1;
    int cand_changed = strcmp(osk->cand_preedit, m.preedit) != 0 ||
                       ((osk->cand_n > 0) != (m.n > 0)) ||
                       (m.page == 0 && m.n > 0 && osk->cand_base == 0 && osk->cand_n > 0 &&
                        strcmp(osk->cand_text[0], m.cand[0]) != 0);
    if (!osk->cand_fetch && !cand_changed && m.n == osk->cand_n) {
        for (int i = 0; i < m.n; i++)
            if (strcmp(osk->cand_text[i], m.cand[i]) != 0) { cand_changed = 1; break; }
    } else if (!osk->cand_fetch && m.n != osk->cand_n) {
        cand_changed = 1;
    }
    if (!cand_changed && osk->cand_highlighted == global_hi && !strcmp(osk->ime_label, label)) return;

    base_copy_z(osk->ime_label, sizeof osk->ime_label, label);
    base_copy_z(osk->cand_preedit, sizeof osk->cand_preedit, m.preedit);
    osk->cand_highlighted = global_hi;
    if (cand_changed) {
        /* Cancel active row-0 slots when candidates swap with the accessory strip or change input. */
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            struct osk_slot *s = &osk->slots[i];
            if (!s->active) continue;
            if (s->region == OSK_REG_STRIP || s->region == OSK_REG_STRIP_NAV || s->region == OSK_REG_CAND) {
                release_slot_mod(osk, s);
                *s = (struct osk_slot){ .key_idx = -1, .mod_idx = -1 };
            }
        }
        osk->cand_base = 0;
        osk->cand_n = 0;
        osk->cand_more = 0;
        osk->cand_scroll = 0;
        if (m.n > 0) {
            if (osk->cand_fetch) {
                int more = 0;
                int got = osk->cand_fetch(0, osk->cand_text, OSK_CAND_CHUNK, &more, osk->cand_fetch_arg);
                osk->cand_n = base_clamp(got, 0, OSK_CAND_WIN);
                osk->cand_more = got > 0 && more ? 1 : 0;
            } else {
                osk->cand_n = m.n;
                for (int i = 0; i < m.n; i++) base_copy_z(osk->cand_text[i], sizeof osk->cand_text[0], m.cand[i]);
            }
        }
    } else if (global_hi >= 0 && osk->cand_fetch &&
               (global_hi < osk->cand_base || global_hi >= osk->cand_base + osk->cand_n)) {
        int nb = global_hi > OSK_CAND_CHUNK / 2 ? global_hi - OSK_CAND_CHUNK / 2 : 0;
        int more = 0;
        int got = osk->cand_fetch(nb, osk->cand_text, OSK_CAND_CHUNK * 2, &more, osk->cand_fetch_arg);
        if (got > 0) {
            osk->cand_base = nb;
            osk->cand_n = base_clamp(got, 0, OSK_CAND_WIN);
            osk->cand_more = more ? 1 : 0;
            osk->cand_scroll = 0;
        }
    }
    osk->dirty = 1;
    osk_layout_update(osk);
    if (global_hi >= osk->cand_base && global_hi < osk->cand_base + osk->cand_n) {
        int vp_w = osk->cand_vp_x1 - osk->cand_vp_x0, hi = global_hi - osk->cand_base;
        if (osk->cand_x0[hi] < osk->cand_scroll)
            osk_cand_scroll_by(osk, osk->cand_x0[hi] - osk->cand_scroll);
        else if (vp_w > 0 && osk->cand_x1[hi] > osk->cand_scroll + vp_w)
            osk_cand_scroll_by(osk, osk->cand_x1[hi] - (osk->cand_scroll + vp_w));
    }
}

int osk_height(const struct osk *osk, int screen_w, int screen_h, int scale120)
{
    (void)screen_w;
    if (!osk || osk->vis == OSK_HIDDEN) return 0;
    int pad = px_scale(OSK_PAD_LOGICAL_PX, scale120);
    int gap = px_scale(OSK_GAP_LOGICAL_PX, scale120);
    int base_px = osk->row_px > 0 ? base_clamp(osk->row_px, OSK_ROW_HEIGHT_MIN, OSK_ROW_HEIGHT_MAX)
                                  : OSK_ROW_HEIGHT_DEF;
    int n_rows = (osk->vis == OSK_FULL) ? 5 : 1;
    int bar_px = base_clamp(base_px - 4, OSK_ROW_HEIGHT_MIN, OSK_ROW_HEIGHT_MAX);
    int row_h = px_scale(osk->vis == OSK_FULL ? base_px : bar_px, scale120);
    int overhead = 2 * pad + (n_rows - 1) * gap;

    if (screen_h > 0) {
        int max_h = (osk->vis == OSK_FULL) ? (screen_h * 65 / 100) : (screen_h * 25 / 100);
        if (overhead + n_rows * row_h > max_h && max_h > overhead) {
            row_h = (max_h - overhead) / n_rows;
            int min_row = px_scale(24, scale120);
            if (row_h < min_row) row_h = min_row;
        }
    }
    return overhead + n_rows * row_h;
}

void osk_set_size(struct osk *osk, int width, int height, int scale120)
{
    if (!osk) return;
    int w = width > 0 ? width : 0;
    int h = height > 0 ? height : 0;
    int sc = scale120 > 0 ? scale120 : 120;
    if (osk->width != w || osk->height != h || osk->scale120 != sc) {
        osk->width = w;
        osk->height = h;
        osk->scale120 = sc;
        osk->dirty = 1;
    }
    osk_layout_update(osk);
}

static void release_slot_mod(struct osk *osk, struct osk_slot *s)
{
    if (s->mod_idx >= 0 && s->mod_idx < OSK_MOD_COUNT) {
        if (osk->mod_held[s->mod_idx] > 0) osk->mod_held[s->mod_idx]--;
    }
    s->mod_idx = -1;
}

static void osk_set_vis_emit(struct osk *osk, int vis_changed, osk_emit_fn emit, void *arg)
{
    if (vis_changed && emit)
        emit(&(struct osk_event){ .kind = OSK_EV_ACTION, .action = OSK_ACT_VIS_CHANGED, .arg = (int)osk->vis }, arg);
}

static void osk_activate(struct osk *osk, int region, int key_idx, osk_emit_fn emit, void *arg)
{
    int vis_changed = 0;
    if (region == OSK_REG_CAND) {
        if (key_idx >= 0 && key_idx < osk->cand_n && emit)
            emit(&(struct osk_event){ .kind = OSK_EV_ACTION, .action = OSK_ACT_CANDIDATE,
                                      .arg = osk->cand_base + key_idx }, arg);
    } else if (region == OSK_REG_STRIP_NAV) {
        if (key_idx == 0 || key_idx == 1) {
            int vp_w = osk->strip_vp_x1 - osk->strip_vp_x0;
            int step = vp_w / 2;
            int min_step = px_scale(120, osk->scale120);
            if (step < min_step) step = min_step;
            osk_scroll_strip(osk, key_idx == 0 ? -step : step);
        }
    } else if (region == OSK_REG_PINNED) {
        if (key_idx == 0) vis_changed = osk_set_visibility(osk, osk->vis == OSK_FULL ? OSK_VIS_COLLAPSE : OSK_VIS_EXPAND);
        else if (key_idx == 1) vis_changed = osk_set_visibility(osk, OSK_VIS_HIDE);
    } else {
        const struct osk_key *k = osk_key_for(osk, region, key_idx);
        if (k && k->type == K_MOD && k->arg >= 0 && k->arg < OSK_MOD_COUNT) {
            osk->mod_state[k->arg] = (uint8_t)((osk->mod_state[k->arg] + 1) % 3);
        } else if (k && k->type == K_LAYER) {
            if (k->arg < 0) {
                if (osk->vis == OSK_BAR) {
                    osk->layer = OSK_LAYER_FN;
                    vis_changed = osk_set_visibility(osk, OSK_VIS_EXPAND);
                } else {
                    osk->layer = (osk->layer == OSK_LAYER_FN) ? OSK_LAYER_ALPHA : OSK_LAYER_FN;
                }
            } else {
                osk->layer = (enum osk_layer)k->arg;
            }
        } else if (k) {
            struct osk_event ev;
            osk_build_event(osk, k, &ev);
            if (k->type == K_CHAR || k->type == K_SPEC) osk_consume_armed(osk);
            if (emit && ev.kind != 0) emit(&ev, arg);
        }
    }
    osk_set_vis_emit(osk, vis_changed, emit, arg);
}

int osk_touch(struct osk *osk, enum osk_touch_ev phase, int id, int x, int y, long long now_ms,
              osk_emit_fn emit, void *arg)
{
    if (!osk || (osk->vis == OSK_HIDDEN && (phase == OSK_TOUCH_DOWN || phase == OSK_TOUCH_MOVE))) return 0;
    struct osk_slot *slot = NULL, *free_slot = NULL;
    struct osk_slot ended = {0};
    int any = 0, fired = 0;
    int all = phase == OSK_TOUCH_CANCEL && id == 0;
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        struct osk_slot *s = &osk->slots[i];
        if (s->active && (all || (s->id == id && (phase == OSK_TOUCH_CANCEL || phase == OSK_TOUCH_UP)))) {
            ended = *s;
            any = 1;
            fired |= s->fired;
            release_slot_mod(osk, s);
            *s = (struct osk_slot){ .key_idx = -1, .mod_idx = -1 };
            if (!all) break;
        } else if (s->active && s->id == id) {
            slot = s;
            break;
        } else if (!s->active && !free_slot) free_slot = s;
    }
    if (phase == OSK_TOUCH_DOWN) {
        struct osk_slot *s = slot ? slot : free_slot;
        int changed = osk->nav_active;
        osk->nav_active = 0;
        if (changed) osk->dirty = 1;
        if (osk->row_h <= 0 && osk->width > 0 && osk->height > 0) osk_layout_update(osk);
        if (!s || osk->row_h <= 0 || x < 0 || x >= osk->width || y < 0 || y >= osk->height) return changed;
        if (s->active) release_slot_mod(osk, s);
        int pad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120), region = OSK_REG_NONE, key_idx = -1;
        if (y >= pad && y < pad + osk->row_h) {
            int strip_end = osk->width - osk->pinned_w, count = 0;
            int cand = osk->cand_h > 0;
            int key_h = cand ? osk->cand_h : osk_strip_key_h(osk);
            int vp0 = cand ? osk->cand_vp_x0 : osk->strip_vp_x0;
            int vp1 = cand ? osk->cand_vp_x1 : osk->strip_vp_x1;
            int in_view = x >= vp0 && x < vp1;
            if (x >= strip_end) { region = OSK_REG_PINNED; count = 2; }
            else if (!cand && !in_view && osk->strip_nav_w > 0 && y < pad + key_h) { region = OSK_REG_STRIP_NAV; count = 2; }
            else if (in_view) {
                if (!cand && osk->strip_sb_h > 0 && osk_row0_max_scroll(osk, 0) > 0 && y >= pad + key_h) {
                    osk_set_scroll(osk, x, 1);
                    region = OSK_REG_STRIP_NAV; key_idx = 2;
                } else {
                    region = cand ? OSK_REG_CAND : OSK_REG_STRIP;
                    count = cand ? osk->cand_n : STRIP_COUNT;
                }
            }
            for (int i = 0; i < count; i++) {
                int bx0, bx1;
                osk_rect(osk, region, i, &bx0, NULL, &bx1, NULL);
                if (x >= bx0 && x < bx1) { key_idx = i; break; }
            }
        } else if (osk->vis == OSK_FULL) {
            for (int r = 0; r < 4 && key_idx < 0; r++)
                for (int c = 0; c < layers[osk->layer][r].count; c++) {
                    int bx0, by0, bx1, by1;
                    osk_rect(osk, OSK_REG_MAIN, (r << 4) | c, &bx0, &by0, &bx1, &by1);
                    if (y >= by0 && y < by1 && x >= bx0 && x < bx1) { region = OSK_REG_MAIN; key_idx = (r << 4) | c; break; }
                }
        }
        if (key_idx < 0 && region != OSK_REG_STRIP && region != OSK_REG_CAND) return changed;
        *s = (struct osk_slot){ .active = 1, .id = id, .start_x = x, .cur_x = x, .start_y = y,
                                .region = region, .key_idx = key_idx, .armed = key_idx >= 0, .mod_idx = -1 };
        if (s->armed) {
            const struct osk_key *k = osk_key_for(osk, region, key_idx);
            if (k && k->type == K_MOD && k->arg >= 0 && k->arg < OSK_MOD_COUNT) {
                s->mod_idx = k->arg;
                osk->mod_held[k->arg]++;
            } else if (k && (k->flags & KFLAG_REPEAT)) {
                s->next_ms = (now_ms < 0 ? 0 : now_ms) + OSK_REPEAT_DELAY_MS;
            }
        }
        osk->dirty = 1;
        return 1;
    }
    if (phase == OSK_TOUCH_MOVE) {
        if (!slot) return 0;
        int dx_prev = x - slot->cur_x, dx_tot = x - slot->start_x, dy_tot = y - slot->start_y;
        slot->cur_x = x;
        int slop = px_scale(OSK_SLOP_LOGICAL_PX, osk->scale120);
        if (slot->region == OSK_REG_STRIP_NAV && slot->key_idx == 2) return osk_set_scroll(osk, x, 1);
        if ((slot->region == OSK_REG_STRIP || slot->region == OSK_REG_CAND) &&
            (slot->scrolling || abs(dx_tot) > slop)) {
            int cand = slot->region == OSK_REG_CAND;
            int entered = !slot->scrolling, delta = entered ? -dx_tot : -dx_prev;
            if (entered) {
                slot->scrolling = 1; slot->armed = 0; slot->key_idx = -1; slot->next_ms = 0;
                release_slot_mod(osk, slot);
                osk->dirty = 1;
            }
            int moved = cand ? osk_cand_scroll_by(osk, delta)
                             : osk_set_scroll(osk, osk->strip_scroll + delta, 0);
            return moved || entered;
        }
        if (slot->armed && (abs(dx_tot) > slop || abs(dy_tot) > slop)) {
            slot->armed = 0; slot->next_ms = 0;
            release_slot_mod(osk, slot);
            osk->dirty = 1;
            return 1;
        }
        return 0;
    }
    if (!any) return 0;
    /* Release the capture before activation: changing visibility may rebuild
     * the keyboard synchronously in the Dock callback. */
    if (fired) osk_consume_armed(osk);
    else if (phase == OSK_TOUCH_UP && ended.armed && ended.key_idx >= 0 && (ended.mod_idx < 0 || !ended.mod_used))
        osk_activate(osk, ended.region, ended.key_idx, emit, arg);
    osk->dirty = 1;
    return 1;
}

int osk_nav(struct osk *osk, int key, osk_emit_fn emit, void *arg)
{
    if (!osk || osk->vis != OSK_FULL) return 0;
    if (!osk->nav_active) {
        if (key != K_UP && key != K_DOWN && key != K_LEFT && key != K_RIGHT) return 0;
        osk->nav_active = 1;
        osk->nav_row = 1;
        osk->nav_col = 4;
        osk->dirty = 1;
        return 1;
    }

    int *row = &osk->nav_row, *col = &osk->nav_col;
    int count = layers[osk->layer][*row].count;
    switch (key) {
    case K_UP: case K_DOWN:
        *row = base_clamp(*row + (key == K_UP ? -1 : 1), 0, 3);
        break;
    case K_LEFT: case K_RIGHT:
        *col = (*col + count + (key == K_LEFT ? -1 : 1)) % count;
        break;
    case '\t': osk->layer = (enum osk_layer)((osk->layer + 1) % (OSK_LAYER_FN + 1)); break;
    case 27: case K_ACT_OSK:
        osk_set_vis_emit(osk, osk_set_visibility(osk, OSK_VIS_HIDE), emit, arg);
        return 1;
    case '\n': osk_activate(osk, OSK_REG_MAIN, (*row << 4) | *col, emit, arg); break;
    default: return 0;
    }
    *col = base_clamp(*col, 0, layers[osk->layer][*row].count - 1);
    osk->dirty = 1;
    return 1;
}

int osk_scroll_strip(struct osk *osk, int delta_px)
{
    if (!osk || osk->vis == OSK_HIDDEN || delta_px == 0) return 0;
    if (osk->row_h <= 0 && osk->width > 0 && osk->height > 0) osk_layout_update(osk);
    if (osk->cand_h > 0) return osk_cand_scroll_by(osk, delta_px);
    return osk_set_scroll(osk, osk->strip_scroll + delta_px, 0);
}

int osk_tick(struct osk *osk, long long now_ms, osk_emit_fn emit, void *arg)
{
    if (!osk || osk->vis == OSK_HIDDEN) return 0;
    int changed = 0;
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        struct osk_slot *s = &osk->slots[i];
        if (!s->active || !s->armed || s->next_ms <= 0 || now_ms < s->next_ms) continue;
        const struct osk_key *k = osk_key_for(osk, s->region, s->key_idx);
        if (!k || !(k->flags & KFLAG_REPEAT)) {
            s->next_ms = 0;
            continue;
        }
        if (!s->fired) {
            osk_build_event(osk, k, &s->repeat_ev);
            s->repeat_ev.repeat = 1;
            s->fired = 1;
        }
        if (emit) emit(&s->repeat_ev, arg);
        s->next_ms += OSK_REPEAT_INTERVAL_MS;
        if (s->next_ms <= now_ms) s->next_ms = now_ms + OSK_REPEAT_INTERVAL_MS;
        changed = 1;
        osk->dirty = 1;
    }
    return changed;
}

int osk_next_deadline_ms(const struct osk *osk, long long now_ms)
{
    if (!osk || osk->vis == OSK_HIDDEN) return -1;
    long long earliest = -1;
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        const struct osk_slot *s = &osk->slots[i];
        if (!s->active || !s->armed || s->next_ms <= 0) continue;
        if (earliest < 0 || s->next_ms < earliest) earliest = s->next_ms;
    }
    if (earliest < 0) return -1;
    long long d = earliest - now_ms;
    if (d <= 0) return 0;
    return d > INT_MAX ? INT_MAX : (int)d;
}

static int slot_pressing(const struct osk *osk, int region, int key_idx)
{
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        const struct osk_slot *s = &osk->slots[i];
        if (s->active && s->armed && s->region == region && s->key_idx == key_idx) return 1;
    }
    return 0;
}

struct osk_palette {
    uint32_t bg, surface, key, key_alt, border, fg, dim, sel, accent, on_accent;
};

static void draw_keycap(uint32_t *px, int w, int h, int stride,
                        int x0, int y0, int bw, int bh, const char *label, enum panel_icon icon,
                        uint32_t bg, uint32_t fg, uint32_t border, int border_px,
                        int locked, uint32_t lock_frame, const struct panel_font *f)
{
    if (bw <= 0 || bh <= 0) return;
    panel_fill(px, w, h, stride, x0, y0, bw, bh, bg);
    const struct { int inset, t; uint32_t col; } frames[2] = {
        { 0, border_px, border },
        { 1, 2, lock_frame },
    };
    int nf = (locked && bw > 6 && bh > 8) ? 2 : 1;
    for (int i = 0; i < nf; i++) {
        int fx = x0 + frames[i].inset, fy = y0 + frames[i].inset;
        int fbw = bw - 2 * frames[i].inset, fbh = bh - 2 * frames[i].inset;
        int t = frames[i].t;
        if (2 * t > fbw) t = fbw / 2;
        if (2 * t > fbh) t = fbh / 2;
        if (t <= 0) continue;
        panel_outline(px, w, h, stride, fx, fy, fbw, fbh, t, frames[i].col);
    }
    if (nf == 2) panel_fill(px, w, h, stride, x0 + 4, y0 + bh - 5, bw - 8, 3, lock_frame);
    if (icon != PANEL_ICON_NONE) {
        panel_icon(px, w, h, stride, x0, y0, bw, bh, icon, fg);
    } else if (f && label && label[0]) {
        int fh;
        panel_font_size(f, &(int){0}, &fh);
        char fitted[64]; /* a candidate (struct ime_menu) and the ellipsis */
        panel_text_fit(fitted, sizeof fitted, label, bw > 6 ? bw - 6 : bw, f);
        int tw = panel_text_width(fitted, f);
        panel_text(px, w, h, stride, x0 + (bw - tw) / 2, y0 + (bh - fh) / 2, fitted, fg, bg, f);
    }
}

static void draw_osk_key(const struct osk *osk, uint32_t *dst, int clip_w, int draw_h, int stride,
                         int region, int key_idx, int x0, int y0, int bw, int bh,
                         const struct osk_key *k, const struct osk_palette *pal,
                         const struct panel_font *f)
{
    char tmp[4];
    const char *lab = osk_key_label(osk, k, tmp);
    enum panel_icon icon = osk_key_icon(osk, k, region);

    int pressed = slot_pressing(osk, region, key_idx);
    int locked = 0;
    uint32_t kbg = (k->type == K_CHAR) ? pal->key : pal->key_alt;
    uint32_t kfg = pal->fg;
    if (k->type == K_MOD && k->arg >= 0 && k->arg < OSK_MOD_COUNT) {
        int st = osk->mod_state[k->arg];
        if (st == OSK_MOD_LOCKED || st == OSK_MOD_ARMED) {
            kbg = pal->accent; kfg = pal->on_accent;
            locked = (st == OSK_MOD_LOCKED);
        } else if (pressed || osk->mod_held[k->arg] > 0) {
            kbg = pal->sel;
            if (icon == PANEL_ICON_SHIFT) icon = PANEL_ICON_SHIFT_FILL;
        } else {
            kbg = pal->key;
        }
    } else if (pressed) {
        kbg = pal->sel;
    } else if (k->type == K_LAYER && k->arg < 0 && osk->layer == OSK_LAYER_FN) {
        kbg = pal->accent; kfg = pal->on_accent;
    }
    int focused = osk->nav_active && osk->vis == OSK_FULL && region == OSK_REG_MAIN &&
                  key_idx == ((osk->nav_row << 4) | osk->nav_col);
    if (focused && kbg != pal->accent) kbg = pal->sel;
    draw_keycap(dst, clip_w, draw_h, stride, x0, y0, bw, bh, lab, icon, kbg, kfg,
                focused ? pal->accent : pal->border, focused ? 2 : 1, locked, pal->fg, f);
}

void osk_draw(struct osk *osk, uint32_t *px, int w, int h, int stride, int y_offset)
{
    if (!osk || !px || osk->vis == OSK_HIDDEN) return;
    if (w <= 0 || h <= 0 || stride < w || y_offset < 0 || y_offset >= h) return;

    int avail_h = h - y_offset;
    if (osk->width <= 0 || osk->height <= 0) {
        osk_set_size(osk, w, avail_h, osk->scale120);
    } else if (osk->row_h <= 0) {
        osk_layout_update(osk);
    }

    int draw_w = osk->width < w ? osk->width : w;
    int draw_h = osk->height < avail_h ? osk->height : avail_h;
    if (draw_w <= 0 || draw_h <= 0) return;

    uint32_t *dst = px + (size_t)y_offset * (size_t)stride;
    struct osk_palette pal = {
        .bg        = theme_argb(THEME_PANEL,     PANEL_BG),
        .surface   = theme_argb(THEME_SURFACE,   0xFF1C2836u),
        .key       = theme_argb(THEME_CONTROL,   0xFF304860u),
        .key_alt   = theme_argb(THEME_SURFACE,   0xFF243448u),
        .border    = theme_argb(THEME_BORDER,    0xFF50647Bu),
        .fg        = theme_argb(THEME_FG,        0xFFD0D0D0u),
        .dim       = theme_argb(THEME_DIM,       0xFF9BAAB8u),
        .sel       = theme_argb(THEME_SELECTION, 0xFF426488u),
        .accent    = theme_argb(THEME_ACCENT,    0xFF80C0FFu),
        .on_accent = theme_argb(THEME_ON_ACCENT, 0xFF101820u),
    };

    int pad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120);
    int gap = px_scale(OSK_GAP_LOGICAL_PX, osk->scale120);
    const struct panel_font *font = osk_pick_font(osk->row_h, 55, 0);
    const struct panel_font *font_b = osk_pick_font(osk->row_h, 55, 1);
    const struct panel_font *sfont = osk_pick_font(osk->row_h, 42, 0);
    const struct panel_font *sfont_b = osk_pick_font(osk->row_h, 42, 1);

    /* Background and top separator */
    panel_fill(dst, draw_w, draw_h, stride, 0, 0, draw_w, draw_h, pal.bg);
    panel_fill(dst, draw_w, draw_h, stride, 0, 0, draw_w, 1, pal.border);

    /* 1. Top row: Rime candidate bar (while composing) or scrollable accessory strip */
    int strip_y0 = pad;
    int strip_end = draw_w - osk->pinned_w;
    if (strip_end < 0) strip_end = 0;

    if (osk->cand_h > 0) {
        const struct panel_font *cf = osk_pick_font(osk->cand_h, 55, 0);
        int cfh = 0;
        panel_font_size(cf, &(int){0}, &cfh);
        if (strip_end > 0)
            panel_fill(dst, draw_w, draw_h, stride, 0, strip_y0, strip_end, osk->cand_h, pal.surface);
        int vp_x0 = osk->cand_vp_x0 < strip_end ? osk->cand_vp_x0 : strip_end;
        int vp_x1 = osk->cand_vp_x1 < strip_end ? osk->cand_vp_x1 : strip_end;
        for (int i = 0; i < osk->cand_n; i++) {
            if (osk->cand_x1[i] <= osk->cand_x0[i]) continue;
            int bx0, bx1;
            osk_rect(osk, OSK_REG_CAND, i, &bx0, NULL, &bx1, NULL);
            if (bx1 <= vp_x0 || bx0 >= vp_x1) continue;
            int pr = slot_pressing(osk, OSK_REG_CAND, i);
            int hi = osk->cand_highlighted >= 0 && osk->cand_base + i == osk->cand_highlighted;
            draw_keycap(dst, vp_x1, draw_h, stride, bx0, strip_y0, bx1 - bx0, osk->cand_h,
                        osk->cand_text[i], PANEL_ICON_NONE,
                        pr || hi ? pal.sel : pal.key, pal.fg,
                        pal.border, 1, 0, 0, cf);
        }
        /* Mask outside candidate viewport so scrolled candidates clip cleanly behind preedit. */
        if (vp_x0 > 0) panel_fill(dst, draw_w, draw_h, stride, 0, strip_y0, vp_x0, osk->cand_h, pal.surface);
        if (vp_x1 < strip_end)
            panel_fill(dst, draw_w, draw_h, stride, vp_x1, strip_y0, strip_end - vp_x1, osk->cand_h, pal.surface);

        int pre_x0 = osk->cand_pre_x0 < strip_end ? osk->cand_pre_x0 : strip_end;
        int pre_x1 = osk->cand_pre_x1 < strip_end ? osk->cand_pre_x1 : strip_end;
        if (osk->cand_n > 0 && pre_x0 > vp_x0 && pre_x0 < strip_end)
            panel_fill(dst, draw_w, draw_h, stride, pre_x0, strip_y0 + 4, 1, osk->cand_h - 8, pal.border);
        int pre_avail = pre_x1 - pre_x0 - 2 * gap;
        if (cf && osk->cand_preedit[0] && pre_avail > 0) {
            char pfit[sizeof osk->cand_preedit];
            const char *src = osk->cand_preedit;
            int pw = panel_text_width(src, cf);
            if (pw > pre_avail) {
                int ell_w = panel_text_width("..", cf);
                if (ell_w > 0 && ell_w < pre_avail) {
                    const uint8_t *p = (const uint8_t *)src, *end = p + strlen(src);
                    while (p < end && panel_text_width((const char *)p, cf) + ell_w > pre_avail)
                        (void)base_utf8_decode(&p, end);
                    snprintf(pfit, sizeof pfit, "..%s", (const char *)p);
                } else {
                    panel_text_fit(pfit, sizeof pfit, src, pre_avail, cf);
                }
                src = pfit;
                pw = panel_text_width(src, cf);
            }
            int tx = pre_x1 - gap - pw;
            if (tx < pre_x0 + gap) tx = pre_x0 + gap;
            panel_text(dst, pre_x1, draw_h, stride, tx, strip_y0 + (osk->cand_h - cfh) / 2,
                       src, pal.dim, pal.surface, cf);
        }
    } else {
        int vp_x0 = osk->strip_vp_x0 < draw_w ? osk->strip_vp_x0 : draw_w;
        int vp_x1 = osk->strip_vp_x1 < draw_w ? osk->strip_vp_x1 : draw_w;
        int key_h = osk_strip_key_h(osk);

        for (int i = 0; i < STRIP_COUNT; i++) {
            int bx0, bx1;
            osk_rect(osk, OSK_REG_STRIP, i, &bx0, NULL, &bx1, NULL);
            if (bx1 <= vp_x0 || bx0 >= vp_x1) continue;
            draw_osk_key(osk, dst, vp_x1, draw_h, stride, OSK_REG_STRIP, i,
                         bx0, strip_y0, bx1 - bx0, key_h, &strip_keys[i], &pal, sfont);
        }
        /* Mask left and right of strip viewport before painting nav arrows and pinned buttons */
        if (vp_x0 > 0) panel_fill(dst, draw_w, draw_h, stride, 0, strip_y0, vp_x0, osk->row_h, pal.bg);
        if (vp_x1 < strip_end) panel_fill(dst, draw_w, draw_h, stride, vp_x1, strip_y0, strip_end - vp_x1, osk->row_h, pal.bg);

        int max_scroll = osk_row0_max_scroll(osk, 0);
        if (osk->strip_nav_w > 0) {
            static const enum panel_icon nav_icon[2] = { PANEL_ICON_CHEVRON_LEFT, PANEL_ICON_CHEVRON_RIGHT };
            const int nav_on[2] = { osk->strip_scroll > 0, osk->strip_scroll < max_scroll };
            for (int i = 0; i < 2; i++) {
                int nx0, nx1;
                osk_rect(osk, OSK_REG_STRIP_NAV, i, &nx0, NULL, &nx1, NULL);
                int pr = slot_pressing(osk, OSK_REG_STRIP_NAV, i);
                draw_keycap(dst, draw_w, draw_h, stride, nx0, strip_y0, nx1 - nx0, key_h,
                            NULL, nav_icon[i], pr ? pal.sel : pal.key_alt, nav_on[i] ? pal.fg : pal.dim,
                            pal.border, 1, 0, 0, sfont_b ? sfont_b : sfont);
            }
        }
        /* Horizontal scrollbar track + proportional thumb when accessory strip overflows */
        int vp_w = vp_x1 - vp_x0;
        if (osk->strip_sb_h > 0 && max_scroll > 0 && vp_w > 4 && osk->strip_content_w > 0) {
            int sb_y = strip_y0 + osk->row_h - osk->strip_sb_h;
            panel_fill(dst, draw_w, draw_h, stride, vp_x0, sb_y, vp_w, osk->strip_sb_h, pal.surface);
            int min_thumb = px_scale(24, osk->scale120);
            int thumb_w = base_clamp((int)((int64_t)vp_w * vp_w / osk->strip_content_w),
                                     min_thumb < vp_w ? min_thumb : vp_w, vp_w);
            int thumb_x = vp_x0 + (int)((int64_t)(vp_w - thumb_w) * osk->strip_scroll / max_scroll);
            panel_fill(dst, draw_w, draw_h, stride, thumb_x, sb_y, thumb_w, osk->strip_sb_h, pal.accent);
        }
    }

    /* 3. Pinned right-side buttons (collapse/expand + hide) */
    panel_fill(dst, draw_w, draw_h, stride, strip_end, strip_y0, draw_w - strip_end, osk->row_h, pal.bg);
    if (strip_end > 0 && strip_end < draw_w)
        panel_fill(dst, draw_w, draw_h, stride, strip_end, strip_y0 + 2, 1, osk->row_h - 4, pal.border);
    const enum panel_icon pin_icons[2] = {
        osk->vis == OSK_FULL ? PANEL_ICON_CHEVRON_DOWN : PANEL_ICON_KEYBOARD,
        PANEL_ICON_CLOSE,
    };
    for (int i = 0; i < 2; i++) {
        int bx0, bx1;
        osk_rect(osk, OSK_REG_PINNED, i, &bx0, NULL, &bx1, NULL);
        int pr = slot_pressing(osk, OSK_REG_PINNED, i);
        draw_keycap(dst, draw_w, draw_h, stride, bx0, strip_y0, bx1 - bx0, osk->row_h,
                    NULL, pin_icons[i], pr ? pal.sel : pal.key_alt, pal.fg, pal.border, 1, 0, 0,
                    sfont_b ? sfont_b : sfont);
    }

    /* 4. Main 4-row keyboard */
    if (osk->vis == OSK_FULL) {
        for (int r = 0; r < 4; r++) {
            const struct osk_row *row = &layers[osk->layer][r];
            for (int c = 0; c < row->count; c++) {
                int bx0, by0, bx1, by1;
                osk_rect(osk, OSK_REG_MAIN, (r << 4) | c, &bx0, &by0, &bx1, &by1);
                const struct osk_key *k = &row->keys[c];
                draw_osk_key(osk, dst, draw_w, draw_h, stride, OSK_REG_MAIN, (r << 4) | c,
                             bx0, by0, bx1 - bx0, by1 - by0, k, &pal,
                             k->type == K_CHAR && font_b ? font_b : font);
            }
        }
    }

    osk->dirty = 0;
}
