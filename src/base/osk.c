/*
 * Shared three-state on-screen keyboard engine (osk.h):
 *   OSK_HIDDEN (0px) -> OSK_BAR (1-row scrollable accessory strip) <-> OSK_FULL (+ 4-row keys)
 * plus optional Rime candidate strip when composing. Pure C99/POSIX with no
 * Wayland, XKB, GLib, FreeType or libinput dependencies; compiled into both
 * liblocachy.a (glibc) and liblocachy-musl.a (static musl).
 */
#include <ctype.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "osk.h"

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

/* Layer 1: OSK_LAYER_SYM */
static const struct osk_key sym_r0[] = {
    { "1", K_CHAR, 0, 100, KEY_1, '1', 0 }, { "2", K_CHAR, 0, 100, KEY_2, '2', 0 },
    { "3", K_CHAR, 0, 100, KEY_3, '3', 0 }, { "4", K_CHAR, 0, 100, KEY_4, '4', 0 },
    { "5", K_CHAR, 0, 100, KEY_5, '5', 0 }, { "6", K_CHAR, 0, 100, KEY_6, '6', 0 },
    { "7", K_CHAR, 0, 100, KEY_7, '7', 0 }, { "8", K_CHAR, 0, 100, KEY_8, '8', 0 },
    { "9", K_CHAR, 0, 100, KEY_9, '9', 0 }, { "0", K_CHAR, 0, 100, KEY_0, '0', 0 },
};
static const struct osk_key sym_r1[] = {
    { "-",  K_CHAR, 0, 100, KEY_MINUS,      '-',  0 },
    { "/",  K_CHAR, 0, 100, KEY_SLASH,      '/',  0 },
    { "\\", K_CHAR, 0, 100, KEY_BACKSLASH,  '\\', 0 },
    { "|",  K_CHAR, 0, 100, KEY_BACKSLASH,  '|',  0 },
    { "~",  K_CHAR, 0, 100, KEY_GRAVE,      '~',  0 },
    { "`",  K_CHAR, 0, 100, KEY_GRAVE,      '`',  0 },
    { "[",  K_CHAR, 0, 100, KEY_LEFTBRACE,  '[',  0 },
    { "]",  K_CHAR, 0, 100, KEY_RIGHTBRACE, ']',  0 },
    { "{",  K_CHAR, 0, 100, KEY_LEFTBRACE,  '{',  0 },
    { "}",  K_CHAR, 0, 100, KEY_RIGHTBRACE, '}',  0 },
};
static const struct osk_key sym_r2[] = {
    { "_",  K_CHAR, 0, 100, KEY_MINUS,      '_',  0 },
    { "(",  K_CHAR, 0, 100, KEY_9,          '(',  0 },
    { ")",  K_CHAR, 0, 100, KEY_0,          ')',  0 },
    { "<",  K_CHAR, 0, 100, KEY_COMMA,      '<',  0 },
    { ">",  K_CHAR, 0, 100, KEY_DOT,        '>',  0 },
    { "=",  K_CHAR, 0, 100, KEY_EQUAL,      '=',  0 },
    { "+",  K_CHAR, 0, 100, KEY_EQUAL,      '+',  0 },
    { ":",  K_CHAR, 0, 100, KEY_SEMICOLON,  ':',  0 },
    { ";",  K_CHAR, 0, 100, KEY_SEMICOLON,  ';',  0 },
    { "\"", K_CHAR, 0, 100, KEY_APOSTROPHE, '"',  0 },
};
static const struct osk_key sym_r3[] = {
    { "ABC",   K_LAYER, 0,            150, 0,              0,    OSK_LAYER_ALPHA },
    { "#+",    K_LAYER, 0,            120, 0,              0,    OSK_LAYER_SYM2  },
    { "'",     K_CHAR,  0,            100, KEY_APOSTROPHE, '\'', 0 },
    { "$",     K_CHAR,  0,            100, KEY_4,          '$',  0 },
    { "Space", K_SPEC,  KFLAG_REPEAT, 280, KEY_SPACE,      ' ',  0 },
    { "Bksp",  K_SPEC,  KFLAG_REPEAT, 125, KEY_BACKSPACE,  '\b', 0 },
    { "Enter", K_SPEC,  0,            125, KEY_ENTER,      '\n', 0 },
};

/* Layer 2: OSK_LAYER_SYM2 */
static const struct osk_key sym2_r0[] = {
    { "!", K_CHAR, 0, 100, KEY_1,         '!', 0 },
    { "@", K_CHAR, 0, 100, KEY_2,         '@', 0 },
    { "#", K_CHAR, 0, 100, KEY_3,         '#', 0 },
    { "%", K_CHAR, 0, 100, KEY_5,         '%', 0 },
    { "^", K_CHAR, 0, 100, KEY_6,         '^', 0 },
    { "&", K_CHAR, 0, 100, KEY_7,         '&', 0 },
    { "*", K_CHAR, 0, 100, KEY_8,         '*', 0 },
    { "?", K_CHAR, 0, 100, KEY_SLASH,     '?', 0 },
    { "|", K_CHAR, 0, 100, KEY_BACKSLASH, '|', 0 },
    { "~", K_CHAR, 0, 100, KEY_GRAVE,     '~', 0 },
};
static const struct osk_key sym2_r1[] = {
    { "`",  K_CHAR, 0, 100, KEY_GRAVE,      '`',  0 },
    { "\\", K_CHAR, 0, 100, KEY_BACKSLASH,  '\\', 0 },
    { "/",  K_CHAR, 0, 100, KEY_SLASH,      '/',  0 },
    { "_",  K_CHAR, 0, 100, KEY_MINUS,      '_',  0 },
    { "-",  K_CHAR, 0, 100, KEY_MINUS,      '-',  0 },
    { "+",  K_CHAR, 0, 100, KEY_EQUAL,      '+',  0 },
    { "=",  K_CHAR, 0, 100, KEY_EQUAL,      '=',  0 },
    { ":",  K_CHAR, 0, 100, KEY_SEMICOLON,  ':',  0 },
    { ";",  K_CHAR, 0, 100, KEY_SEMICOLON,  ';',  0 },
    { "'",  K_CHAR, 0, 100, KEY_APOSTROPHE, '\'', 0 },
};
static const struct osk_key sym2_r2[] = {
    { "[", K_CHAR, 0, 100, KEY_LEFTBRACE,  '[', 0 },
    { "]", K_CHAR, 0, 100, KEY_RIGHTBRACE, ']', 0 },
    { "{", K_CHAR, 0, 100, KEY_LEFTBRACE,  '{', 0 },
    { "}", K_CHAR, 0, 100, KEY_RIGHTBRACE, '}', 0 },
    { "(", K_CHAR, 0, 100, KEY_9,          '(', 0 },
    { ")", K_CHAR, 0, 100, KEY_0,          ')', 0 },
    { "<", K_CHAR, 0, 100, KEY_COMMA,      '<', 0 },
    { ">", K_CHAR, 0, 100, KEY_DOT,        '>', 0 },
    { ",", K_CHAR, 0, 100, KEY_COMMA,      ',', 0 },
    { ".", K_CHAR, 0, 100, KEY_DOT,        '.', 0 },
};
static const struct osk_key sym2_r3[] = {
    { "ABC",   K_LAYER, 0,            150, 0,              0,    OSK_LAYER_ALPHA },
    { "123",   K_LAYER, 0,            150, 0,              0,    OSK_LAYER_SYM   },
    { "\"",    K_CHAR,  0,            100, KEY_APOSTROPHE, '"',  0 },
    { "Space", K_SPEC,  KFLAG_REPEAT, 350, KEY_SPACE,      ' ',  0 },
    { "Bksp",  K_SPEC,  KFLAG_REPEAT, 125, KEY_BACKSPACE,  '\b', 0 },
    { "Enter", K_SPEC,  0,            125, KEY_ENTER,      '\n', 0 },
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
    [OSK_LAYER_SYM2]  = { ROW_DEF(sym2_r0, 0),  ROW_DEF(sym2_r1, 0),   ROW_DEF(sym2_r2, 0),  ROW_DEF(sym2_r3, 0)  },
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
    if (!s || !s[0]) return 0;
    return f ? panel_text_width(s, f) : base_utf8_cells(s, BASE_UTF8_TOLERANT) * fallback_cw;
}

static int osk_strip_key_h(const struct osk *osk)
{
    if (!osk || osk->row_h <= 0) return 0;
    if (osk->strip_sb_h <= 0) return osk->row_h;
    int kh = osk->row_h - osk->strip_sb_h - px_scale(2, osk->scale120);
    return kh > 1 ? kh : 1;
}

static int osk_strip_max_scroll(const struct osk *osk)
{
    int vp_w = osk->strip_vp_x1 - osk->strip_vp_x0;
    return osk->strip_content_w > vp_w ? osk->strip_content_w - vp_w : 0;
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
        return;
    }

    int pad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120);
    int gap = px_scale(OSK_GAP_LOGICAL_PX, osk->scale120);
    int has_cand = osk->ncands > 0;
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
    if (osk->row_h < 1) osk->row_h = 1;
    osk->cand_h = has_cand ? osk->row_h : 0;

    /* Measure pinned right-side buttons and strip keys from actual label widths. */
    const struct panel_font *sf = osk_pick_font(osk->row_h, 42, 0);
    int sfw = 0, sfh = 0;
    panel_font_size(sf, &sfw, &sfh);
    int scw = sfw > 0 ? sfw : base_clamp(osk->row_h / 4, 6, 16);
    int pad_x = px_scale(14, osk->scale120);

    const char *pin_lab[2] = { osk->vis == OSK_FULL ? "v" : _("Kbd"), "X" };
    int pin_min = px_scale(OSK_PIN_BTN_LOGICAL_PX, osk->scale120);
    int pw[2];
    for (int i = 0; i < 2; i++) {
        int tw = osk_measure_text(pin_lab[i], sf, scw) + pad_x;
        pw[i] = tw > pin_min ? tw : pin_min;
    }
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
        char tmp[4];
        const char *lab = osk_key_label(osk, &strip_keys[i], tmp);
        int min_w = px_scale(strip_keys[i].weight, osk->scale120);
        int tw = osk_measure_text(lab, sf, scw) + pad_x;
        int bw = tw > min_w ? tw : min_w;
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

    int max_scroll = osk_strip_max_scroll(osk);
    osk->strip_scroll = base_clamp(osk->strip_scroll, 0, max_scroll);

    if (!has_cand || osk->cand_h <= 0) return;

    int cpad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120);
    int cgap = px_scale(OSK_GAP_LOGICAL_PX, osk->scale120);
    int cnav_w = px_scale(32, osk->scale120);
    const struct panel_font *f = osk_pick_font(osk->cand_h, 55, 0);
    int fw = 0, fh = 0;
    panel_font_size(f, &fw, &fh);
    int cw = fw > 0 ? fw : base_clamp(osk->cand_h / 3, 6, 14);

    int x = cpad;
    int right = strip_end > cgap ? strip_end - cgap : cpad;
    const int nav_has[2] = { osk->cand_has_next, osk->cand_has_prev };
    const int nav_idx[2] = { OSK_CANDS_MAX + 1, OSK_CANDS_MAX };
    for (int i = 0; i < 2; i++) {
        if (nav_has[i] && right - cnav_w > x) {
            osk->cand_x1[nav_idx[i]] = right;
            osk->cand_x0[nav_idx[i]] = right - cnav_w;
            right -= cnav_w + cgap;
        }
    }
    if (osk->preedit[0] && right > x) {
        int pre_w = (f ? panel_text_width(osk->preedit, f)
                       : base_utf8_cells(osk->preedit, BASE_UTF8_TOLERANT) * cw) + 2 * cgap;
        int max_pw = (right - x) / 3;
        if (pre_w > max_pw) pre_w = max_pw;
        x += pre_w + cgap;
    }
    int min_w = px_scale(36, osk->scale120);
    for (int i = 0; i < osk->ncands; i++) {
        char label[OSK_CAND_LEN + 8];
        snprintf(label, sizeof label, "%d.%s", i + 1, osk->cands[i]);
        int bw = (f ? panel_text_width(label, f)
                    : base_utf8_cells(label, BASE_UTF8_TOLERANT) * cw) + pad_x;
        if (bw < min_w) bw = min_w;
        if (x + bw > right) {
            if (right - x >= px_scale(28, osk->scale120)) bw = right - x;
            else break;
        }
        osk->cand_x0[i] = x;
        osk->cand_x1[i] = x + bw;
        x += bw + cgap;
    }
}

static void osk_rect(const struct osk *osk, int region, int key_idx,
                     int *x0, int *y0, int *x1, int *y1)
{
    int pad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120);
    int gap = px_scale(OSK_GAP_LOGICAL_PX, osk->scale120);
    int strip_y = pad;

    if (region == OSK_REG_STRIP) {
        *x0 = osk->strip_vp_x0 + osk->strip_x0[key_idx] - osk->strip_scroll;
        *x1 = osk->strip_vp_x0 + osk->strip_x1[key_idx] - osk->strip_scroll;
        if (y0) *y0 = strip_y;
        if (y1) *y1 = strip_y + osk_strip_key_h(osk);
        return;
    }
    if (region == OSK_REG_STRIP_NAV) {
        if (key_idx == 0) {
            *x0 = pad;
            *x1 = pad + osk->strip_nav_w;
        } else {
            *x0 = osk->strip_vp_x1 + gap;
            *x1 = *x0 + osk->strip_nav_w;
        }
        if (y0) *y0 = strip_y;
        if (y1) *y1 = strip_y + osk_strip_key_h(osk);
        return;
    }
    if (region == OSK_REG_PINNED) {
        *x0 = osk->pin_x0[key_idx];
        *x1 = osk->pin_x1[key_idx];
        if (y0) *y0 = strip_y;
        if (y1) *y1 = strip_y + osk->row_h;
        return;
    }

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
    int ry0 = strip_y + osk->row_h + gap + row * (osk->row_h + gap);
    if (y0) *y0 = ry0;
    if (y1) *y1 = ry0 + osk->row_h;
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
    if (!s || !s[0]) return OSK_POLICY_TABLET;
    for (size_t i = 0; i < sizeof policy_names / sizeof policy_names[0]; i++) {
        const char *a = s, *b = policy_names[i];
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
        if (*a == *b) return (enum osk_policy)i;
    }
    return OSK_POLICY_TABLET;
}

const char *osk_policy_name(enum osk_policy p)
{
    return (unsigned)p < sizeof policy_names / sizeof policy_names[0] ? policy_names[p] : "tablet";
}

static int osk_set_vis(struct osk *osk, enum osk_vis vis, int dismissed, int auto_val)
{
    if (!osk || osk->vis == vis) return 0;
    osk->vis = vis;
    osk->dismissed_cycle = dismissed;
    if (auto_val >= 0) osk->opened_by_auto = auto_val;
    osk_touch_cancel(osk);
    if (vis == OSK_HIDDEN) memset(osk->mod_held, 0, sizeof osk->mod_held);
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

int osk_collapse(struct osk *osk) { return osk_set_vis(osk, OSK_BAR, 1, -1); }
int osk_expand(struct osk *osk) { return osk_set_vis(osk, OSK_FULL, 0, 0); }
int osk_hide(struct osk *osk) { return osk_set_vis(osk, OSK_HIDDEN, 1, 0); }
int osk_toggle(struct osk *osk) { return !osk ? 0 : osk->vis == OSK_HIDDEN ? osk_expand(osk) : osk_hide(osk); }

static void release_slot_mod(struct osk *osk, struct osk_slot *s);

void osk_set_ime(struct osk *osk, const char *mode_label, const char *preedit,
                 const char *const *cands, int ncands, int has_prev, int has_next)
{
    if (!osk) return;
    char ml_buf[sizeof osk->ime_label];
    char pe_buf[sizeof osk->preedit];
    char c_buf[OSK_CANDS_MAX][OSK_CAND_LEN];
    base_copy_z(ml_buf, sizeof ml_buf, (mode_label && mode_label[0]) ? mode_label : osk->ime_label);
    base_copy_z(pe_buf, sizeof pe_buf, preedit ? preedit : "");
    ncands = base_clamp(ncands, 0, OSK_CANDS_MAX);
    int hp = has_prev ? 1 : 0, hn = has_next ? 1 : 0;
    for (int i = 0; i < OSK_CANDS_MAX; i++) {
        base_copy_z(c_buf[i], sizeof c_buf[i],
                    (i < ncands && cands && cands[i]) ? cands[i] : "");
    }
    int same = strcmp(osk->ime_label, ml_buf) == 0 && strcmp(osk->preedit, pe_buf) == 0 &&
               osk->ncands == ncands && osk->cand_has_prev == hp && osk->cand_has_next == hn;
    for (int i = 0; same && i < ncands; i++) {
        if (strcmp(osk->cands[i], c_buf[i]) != 0) same = 0;
    }
    if (same) return;
    int cand_changed = osk->ncands != ncands || osk->cand_has_prev != hp || osk->cand_has_next != hn ||
                       strcmp(osk->preedit, pe_buf) != 0;
    for (int i = 0; !cand_changed && i < ncands; i++) {
        if (strcmp(osk->cands[i], c_buf[i]) != 0) cand_changed = 1;
    }
    base_copy_z(osk->ime_label, sizeof osk->ime_label, ml_buf);
    base_copy_z(osk->preedit, sizeof osk->preedit, pe_buf);
    for (int i = 0; i < OSK_CANDS_MAX; i++) {
        base_copy_z(osk->cands[i], sizeof osk->cands[i], c_buf[i]);
    }
    osk->ncands = ncands;
    osk->cand_has_prev = hp;
    osk->cand_has_next = hn;
    if (cand_changed) {
        /* Cancel active row-0 slots when candidates swap with the accessory strip or change pages. */
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            struct osk_slot *s = &osk->slots[i];
            if (!s->active) continue;
            if (s->region == OSK_REG_STRIP || s->region == OSK_REG_STRIP_NAV || s->region == OSK_REG_CAND) {
                release_slot_mod(osk, s);
                memset(s, 0, sizeof *s);
                s->key_idx = -1;
                s->mod_idx = -1;
            }
        }
    }
    osk->dirty = 1;
    osk_layout_update(osk);
}

void osk_set_ime_overlay(struct osk *osk, const char *mode_label, const char *row1, const char *row2)
{
    if (!osk) return;
    if ((!row1 || !row1[0]) && (!row2 || !row2[0])) {
        osk_set_ime(osk, mode_label, "", NULL, 0, 0, 0);
        return;
    }

    char preedit[sizeof osk->preedit] = "";
    char cbuf[OSK_CANDS_MAX][OSK_CAND_LEN];
    const char *cptrs[OSK_CANDS_MAX];
    int nc = 0, has_prev = 0, has_next = 0;
    const char *cand_src = "";
    const char *pre_s = "";
    size_t pre_len = 0;

    const char *sep = row1 ? strstr(row1, " | ") : NULL;
    if (sep) {
        /* base/ime.c ime_get_overlay format: "[CN p.1] preedit | [1.cand] 2.cand ..." */
        const char *rb = row1[0] == '[' ? memchr(row1, ']', (size_t)(sep - row1)) : NULL;
        if (rb) {
            const char *pp = strstr(row1, "p.");
            if (pp && pp < rb && atoi(pp + 2) > 1) has_prev = 1;
            pre_s = rb + 1;
            pre_len = (size_t)(sep - pre_s);
        } else {
            pre_s = row1;
            pre_len = (size_t)(sep - row1);
        }
        cand_src = sep + 3;
        if (row2 && row2[0]) has_next = 1;
    } else {
        /* Two-row format: row1 = preedit, row2 = "< 1.cand 2.cand >" */
        pre_s = row1 ? row1 : "";
        pre_len = strlen(pre_s);
        cand_src = row2 ? row2 : "";
    }
    while (pre_len > 0 && (*pre_s == ' ' || *pre_s == '\t')) { pre_s++; pre_len--; }
    while (pre_len > 0 && (pre_s[pre_len - 1] == ' ' || pre_s[pre_len - 1] == '\t')) pre_len--;
    if (pre_len >= sizeof preedit) pre_len = sizeof preedit - 1;
    memcpy(preedit, pre_s, pre_len);
    preedit[pre_len] = '\0';

    const char *p = cand_src;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *start = p, *end;
        if (*p == '[') {
            start = p + 1;
            end = strchr(start, ']');
            p = end ? end + 1 : (end = start + strlen(start));
        } else {
            while (*p && *p != ' ' && *p != '\t') p++;
            end = p;
        }
        size_t len = (size_t)(end - start);
        while (len > 0 && (*start == ' ' || *start == '\t')) { start++; len--; }
        while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) len--;
        if (len == 0) continue;
        if ((len == 1 || (len == 2 && start[1] == start[0])) && (start[0] == '<' || start[0] == '>')) {
            if (start[0] == '<') has_prev = 1;
            else has_next = 1;
            continue;
        }
        if (start[0] == '^' && len > 1) { start++; len--; }
        if (len >= 2 && start[0] >= '0' && start[0] <= '9' && start[1] == '.') {
            start += 2;
            len -= 2;
        }
        while (len > 0 && (*start == ' ' || *start == '\t')) { start++; len--; }
        if (len > 0 && nc < OSK_CANDS_MAX) {
            if (len >= sizeof cbuf[nc]) len = sizeof cbuf[nc] - 1;
            memcpy(cbuf[nc], start, len);
            cbuf[nc][len] = '\0';
            cptrs[nc] = cbuf[nc];
            nc++;
        }
    }
    osk_set_ime(osk, mode_label, preedit, cptrs, nc, has_prev, has_next);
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

static struct osk_slot *find_slot(struct osk *osk, int slot_id)
{
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        if (osk->slots[i].active && osk->slots[i].id == slot_id) return &osk->slots[i];
    }
    return NULL;
}

static void release_slot_mod(struct osk *osk, struct osk_slot *s)
{
    if (s->mod_idx >= 0 && s->mod_idx < OSK_MOD_COUNT) {
        if (osk->mod_held[s->mod_idx] > 0) osk->mod_held[s->mod_idx]--;
    }
    s->mod_idx = -1;
}

int osk_touch_down(struct osk *osk, int slot_id, int x, int y, long long now_ms,
                   osk_emit_fn emit, void *arg)
{
    (void)emit;
    (void)arg;
    if (!osk || osk->vis == OSK_HIDDEN) return 0;
    if (osk->row_h <= 0 && osk->width > 0 && osk->height > 0) osk_layout_update(osk);
    if (x < 0 || x >= osk->width || y < 0 || y >= osk->height) return 0;

    struct osk_slot *s = find_slot(osk, slot_id);
    if (s) {
        release_slot_mod(osk, s);
    } else {
        for (int i = 0; i < OSK_SLOTS_MAX; i++) {
            if (!osk->slots[i].active) { s = &osk->slots[i]; break; }
        }
    }
    if (!s || osk->row_h <= 0) return 0;

    int pad = px_scale(OSK_PAD_LOGICAL_PX, osk->scale120);
    int strip_y0 = pad;
    int region = OSK_REG_NONE, key_idx = -1, hit = 0;

    if (y >= strip_y0 && y < strip_y0 + osk->row_h) {
        int strip_end = osk->width - osk->pinned_w;
        int key_h = osk_strip_key_h(osk);
        if (x >= strip_end) {
            for (int i = 0; i < 2; i++) {
                int bx0, bx1;
                osk_rect(osk, OSK_REG_PINNED, i, &bx0, NULL, &bx1, NULL);
                if (x >= bx0 && x < bx1) { region = OSK_REG_PINNED; key_idx = i; hit = 1; break; }
            }
        } else if (osk->cand_h > 0 && osk->ncands > 0) {
            const int nav_has[2] = { osk->cand_has_prev, osk->cand_has_next };
            for (int i = 0; i < 2 && !hit; i++) {
                int idx = OSK_CANDS_MAX + i;
                if (nav_has[i] && x >= osk->cand_x0[idx] && x < osk->cand_x1[idx]) {
                    region = OSK_REG_CAND; key_idx = idx; hit = 1;
                }
            }
            for (int i = 0; i < osk->ncands && !hit; i++) {
                if (osk->cand_x1[i] > osk->cand_x0[i] && x >= osk->cand_x0[i] && x < osk->cand_x1[i]) {
                    region = OSK_REG_CAND; key_idx = i; hit = 1;
                }
            }
        } else if (osk->strip_nav_w > 0 && y < strip_y0 + key_h &&
                   (x < osk->strip_vp_x0 || x >= osk->strip_vp_x1)) {
            for (int i = 0; i < 2; i++) {
                int bx0, bx1;
                osk_rect(osk, OSK_REG_STRIP_NAV, i, &bx0, NULL, &bx1, NULL);
                if (x >= bx0 && x < bx1) { region = OSK_REG_STRIP_NAV; key_idx = i; hit = 1; break; }
            }
        } else if (x >= osk->strip_vp_x0 && x < osk->strip_vp_x1) {
            int max_scroll = osk_strip_max_scroll(osk);
            if (osk->strip_sb_h > 0 && max_scroll > 0 && y >= strip_y0 + key_h) {
                int vp_w = osk->strip_vp_x1 - osk->strip_vp_x0;
                int target = vp_w > 0 ? (int)((int64_t)(x - osk->strip_vp_x0) * max_scroll / vp_w) : 0;
                osk->strip_scroll = base_clamp(target, 0, max_scroll);
                region = OSK_REG_STRIP_NAV;
                key_idx = 2;
                hit = 1;
            } else {
                region = OSK_REG_STRIP;
                for (int i = 0; i < STRIP_COUNT; i++) {
                    int bx0, bx1;
                    osk_rect(osk, OSK_REG_STRIP, i, &bx0, NULL, &bx1, NULL);
                    if (bx1 <= osk->strip_vp_x0 || bx0 >= osk->strip_vp_x1) continue;
                    if (bx0 < osk->strip_vp_x0) bx0 = osk->strip_vp_x0;
                    if (bx1 > osk->strip_vp_x1) bx1 = osk->strip_vp_x1;
                    if (x >= bx0 && x < bx1) { key_idx = i; hit = 1; break; }
                }
            }
        }
    } else if (osk->vis == OSK_FULL) {
        for (int r = 0; r < 4 && !hit; r++) {
            for (int c = 0; c < layers[osk->layer][r].count; c++) {
                int bx0, by0, bx1, by1;
                osk_rect(osk, OSK_REG_MAIN, (r << 4) | c, &bx0, &by0, &bx1, &by1);
                if (y >= by0 && y < by1 && x >= bx0 && x < bx1) {
                    region = OSK_REG_MAIN; key_idx = (r << 4) | c; hit = 1; break;
                }
            }
        }
    }
    if (!hit && region != OSK_REG_STRIP) return 0;

    memset(s, 0, sizeof *s);
    s->active = 1;
    s->id = slot_id;
    s->start_x = s->cur_x = x;
    s->start_y = s->cur_y = y;
    s->region = region;
    s->key_idx = hit ? key_idx : -1;
    s->armed = hit ? 1 : 0;
    s->mod_idx = -1;

    if (hit) {
        const struct osk_key *k = osk_key_for(osk, region, key_idx);
        if (k && k->type == K_MOD && k->arg >= 0 && k->arg < OSK_MOD_COUNT) {
            s->mod_idx = k->arg;
            s->mod_used = 0;
            osk->mod_held[k->arg]++;
        } else if (k && (k->flags & KFLAG_REPEAT)) {
            s->next_ms = (now_ms < 0 ? 0 : now_ms) + OSK_REPEAT_DELAY_MS;
        }
    }
    osk->dirty = 1;
    return 1;
}

int osk_touch_move(struct osk *osk, int slot_id, int x, int y, long long now_ms,
                   osk_emit_fn emit, void *arg)
{
    (void)now_ms;
    (void)emit;
    (void)arg;
    if (!osk || osk->vis == OSK_HIDDEN) return 0;
    struct osk_slot *s = find_slot(osk, slot_id);
    if (!s) return 0;

    int dx_prev = x - s->cur_x;
    int dx_tot = x - s->start_x;
    int dy_tot = y - s->start_y;
    s->cur_x = x;
    s->cur_y = y;
    int slop = px_scale(OSK_SLOP_LOGICAL_PX, osk->scale120);

    if (s->region == OSK_REG_STRIP_NAV && s->key_idx == 2) {
        int vp_w = osk->strip_vp_x1 - osk->strip_vp_x0;
        int max_scroll = osk_strip_max_scroll(osk);
        if (vp_w > 0 && max_scroll > 0) {
            int next = base_clamp((int)((int64_t)(x - osk->strip_vp_x0) * max_scroll / vp_w), 0, max_scroll);
            if (next != osk->strip_scroll) {
                osk->strip_scroll = next;
                osk->dirty = 1;
                return 1;
            }
        }
        return 0;
    }

    if (s->region == OSK_REG_STRIP && (s->scrolling || abs(dx_tot) > slop)) {
        int entered = !s->scrolling;
        int delta = entered ? -dx_tot : -dx_prev;
        if (entered) {
            s->scrolling = 1;
            s->armed = 0;
            s->key_idx = -1;
            s->next_ms = 0;
            release_slot_mod(osk, s);
        }
        int max_scroll = osk_strip_max_scroll(osk);
        int next = base_clamp(osk->strip_scroll + delta, 0, max_scroll);
        int moved = next != osk->strip_scroll;
        osk->strip_scroll = next;
        if (entered || moved) {
            osk->dirty = 1;
            return 1;
        }
        return 0;
    }

    if (s->armed && (abs(dx_tot) > slop || abs(dy_tot) > slop)) {
        s->armed = 0;
        s->next_ms = 0;
        release_slot_mod(osk, s);
        osk->dirty = 1;
        return 1;
    }
    return 0;
}

int osk_touch_up(struct osk *osk, int slot_id, long long now_ms, osk_emit_fn emit, void *arg)
{
    (void)now_ms;
    if (!osk) return 0;
    struct osk_slot *s = find_slot(osk, slot_id);
    if (!s) return 0;

    int region = s->region, key_idx = s->key_idx;
    int armed = s->armed, fired = s->fired;
    int mod_idx = s->mod_idx, mod_used = s->mod_used;

    memset(s, 0, sizeof *s);
    s->key_idx = -1;
    s->mod_idx = -1;

    if (mod_idx >= 0 && mod_idx < OSK_MOD_COUNT) {
        if (osk->mod_held[mod_idx] > 0) osk->mod_held[mod_idx]--;
        if (armed && !mod_used) {
            osk->mod_state[mod_idx] = (uint8_t)((osk->mod_state[mod_idx] + 1) % 3);
        }
    } else if (fired) {
        osk_consume_armed(osk);
    } else if (armed && key_idx >= 0) {
        int vis_changed = 0;
        if (region == OSK_REG_CAND) {
            struct osk_event ev = { .kind = OSK_EV_ACTION };
            if (key_idx == OSK_CANDS_MAX) ev.action = OSK_ACT_CAND_PREV;
            else if (key_idx == OSK_CANDS_MAX + 1) ev.action = OSK_ACT_CAND_NEXT;
            else if (key_idx < osk->ncands) { ev.action = OSK_ACT_CANDIDATE; ev.arg = key_idx; }
            if (ev.action != OSK_ACT_NONE && emit) emit(&ev, arg);
        } else if (region == OSK_REG_STRIP_NAV) {
            if (key_idx == 0 || key_idx == 1) {
                int vp_w = osk->strip_vp_x1 - osk->strip_vp_x0;
                int step = vp_w / 2;
                int min_step = px_scale(120, osk->scale120);
                if (step < min_step) step = min_step;
                osk_scroll_strip(osk, key_idx == 0 ? -step : step);
            }
        } else if (region == OSK_REG_PINNED) {
            if (key_idx == 0) vis_changed = (osk->vis == OSK_FULL) ? osk_collapse(osk) : osk_expand(osk);
            else if (key_idx == 1) vis_changed = osk_hide(osk);
        } else {
            const struct osk_key *k = osk_key_for(osk, region, key_idx);
            if (k && k->type == K_LAYER) {
                if (k->arg < 0) {
                    if (osk->vis == OSK_BAR) {
                        osk->layer = OSK_LAYER_FN;
                        vis_changed = osk_expand(osk);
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
        if (vis_changed && emit) {
            struct osk_event ev = {
                .kind = OSK_EV_ACTION,
                .action = OSK_ACT_VIS_CHANGED,
                .arg = (int)osk->vis,
            };
            emit(&ev, arg);
        }
    }

    osk->dirty = 1;
    return 1;
}

int osk_touch_cancel(struct osk *osk)
{
    if (!osk) return 0;
    int any = 0, had_fired = 0;
    for (int i = 0; i < OSK_SLOTS_MAX; i++) {
        struct osk_slot *s = &osk->slots[i];
        if (s->active) {
            any = 1;
            if (s->fired) had_fired = 1;
            release_slot_mod(osk, s);
        }
        memset(s, 0, sizeof *s);
        s->key_idx = -1;
        s->mod_idx = -1;
    }
    if (had_fired) osk_consume_armed(osk);
    if (any) osk->dirty = 1;
    return any;
}

int osk_scroll_strip(struct osk *osk, int delta_px)
{
    if (!osk || osk->vis == OSK_HIDDEN || delta_px == 0) return 0;
    if (osk->cand_h > 0 && osk->ncands > 0) return 0;
    if (osk->row_h <= 0 && osk->width > 0 && osk->height > 0) osk_layout_update(osk);
    int max_scroll = osk_strip_max_scroll(osk);
    if (max_scroll <= 0) return 0;
    int next = base_clamp(osk->strip_scroll + delta_px, 0, max_scroll);
    if (next == osk->strip_scroll) return 0;
    osk->strip_scroll = next;
    osk->dirty = 1;
    return 1;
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
                        int x0, int y0, int bw, int bh, const char *label,
                        uint32_t bg, uint32_t fg, uint32_t border,
                        int locked, uint32_t lock_frame, const struct panel_font *f)
{
    if (bw <= 0 || bh <= 0) return;
    panel_fill(px, w, h, stride, x0, y0, bw, bh, bg);
    const struct { int inset, t; uint32_t col; } frames[2] = {
        { 0, 1, border },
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
        panel_fill(px, w, h, stride, fx, fy, fbw, t, frames[i].col);
        panel_fill(px, w, h, stride, fx, fy + fbh - t, fbw, t, frames[i].col);
        panel_fill(px, w, h, stride, fx, fy, t, fbh, frames[i].col);
        panel_fill(px, w, h, stride, fx + fbw - t, fy, t, fbh, frames[i].col);
    }
    if (nf == 2) panel_fill(px, w, h, stride, x0 + 4, y0 + bh - 5, bw - 8, 3, lock_frame);
    if (f && label && label[0]) {
        int fw = 0, fh = 0;
        panel_font_size(f, &fw, &fh);
        char fitted[OSK_CAND_LEN + 8];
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
        } else {
            kbg = pal->key;
        }
    } else if (pressed) {
        kbg = pal->sel;
    } else if (k->type == K_LAYER && k->arg < 0 && osk->layer == OSK_LAYER_FN) {
        kbg = pal->accent; kfg = pal->on_accent;
    }
    draw_keycap(dst, clip_w, draw_h, stride, x0, y0, bw, bh, lab, kbg, kfg, pal->border, locked, pal->fg, f);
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

    if (osk->cand_h > 0 && osk->ncands > 0) {
        const struct panel_font *cf = osk_pick_font(osk->cand_h, 55, 0);
        int cfw = 0, cfh = 0;
        panel_font_size(cf, &cfw, &cfh);
        if (strip_end > 0)
            panel_fill(dst, draw_w, draw_h, stride, 0, strip_y0, strip_end, osk->cand_h, pal.surface);
        if (cf && osk->preedit[0]) {
            int max_pw = osk->cand_x0[0] > pad + gap ? osk->cand_x0[0] - pad - gap : strip_end / 3;
            char pfit[sizeof osk->preedit];
            panel_text_fit(pfit, sizeof pfit, osk->preedit, max_pw, cf);
            panel_text(dst, strip_end, draw_h, stride, pad, strip_y0 + (osk->cand_h - cfh) / 2,
                       pfit, pal.dim, pal.surface, cf);
        }
        for (int i = 0; i < osk->ncands; i++) {
            int cx0 = osk->cand_x0[i], cx1 = osk->cand_x1[i];
            if (cx1 <= cx0) continue;
            char clab[OSK_CAND_LEN + 8];
            snprintf(clab, sizeof clab, "%d.%s", i + 1, osk->cands[i]);
            int pr = slot_pressing(osk, OSK_REG_CAND, i);
            draw_keycap(dst, strip_end, draw_h, stride, cx0, strip_y0, cx1 - cx0, osk->cand_h,
                        clab, pr ? pal.sel : pal.key, pal.fg, pal.border, 0, 0, cf);
        }
        const int nav_has[2] = { osk->cand_has_prev, osk->cand_has_next };
        static const char *const nav_lab[2] = { "<", ">" };
        for (int i = 0; i < 2; i++) {
            int idx = OSK_CANDS_MAX + i;
            if (!nav_has[i] || osk->cand_x1[idx] <= osk->cand_x0[idx]) continue;
            int pr = slot_pressing(osk, OSK_REG_CAND, idx);
            draw_keycap(dst, strip_end, draw_h, stride, osk->cand_x0[idx], strip_y0,
                        osk->cand_x1[idx] - osk->cand_x0[idx], osk->cand_h,
                        nav_lab[i], pr ? pal.sel : pal.key_alt, pal.fg, pal.border, 0, 0, cf);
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

        int max_scroll = osk_strip_max_scroll(osk);
        if (osk->strip_nav_w > 0) {
            static const char *const nav_lab[2] = { "<", ">" };
            const int nav_on[2] = { osk->strip_scroll > 0, osk->strip_scroll < max_scroll };
            for (int i = 0; i < 2; i++) {
                int nx0, nx1;
                osk_rect(osk, OSK_REG_STRIP_NAV, i, &nx0, NULL, &nx1, NULL);
                int pr = slot_pressing(osk, OSK_REG_STRIP_NAV, i);
                draw_keycap(dst, draw_w, draw_h, stride, nx0, strip_y0, nx1 - nx0, key_h,
                            nav_lab[i], pr ? pal.sel : pal.key_alt, nav_on[i] ? pal.fg : pal.dim,
                            pal.border, 0, 0, sfont_b ? sfont_b : sfont);
            }
        }
        /* Horizontal scrollbar track + proportional thumb when overflowing */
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
    const char *pin_labels[2] = { osk->vis == OSK_FULL ? "v" : _("Kbd"), "X" };
    for (int i = 0; i < 2; i++) {
        int bx0, bx1;
        osk_rect(osk, OSK_REG_PINNED, i, &bx0, NULL, &bx1, NULL);
        int pr = slot_pressing(osk, OSK_REG_PINNED, i);
        draw_keycap(dst, draw_w, draw_h, stride, bx0, strip_y0, bx1 - bx0, osk->row_h,
                    pin_labels[i], pr ? pal.sel : pal.key_alt, pal.fg, pal.border, 0, 0,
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
