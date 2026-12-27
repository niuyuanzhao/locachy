/* What keys mean: one table for every program (base.h, KEYS.md). The key
 * is keys.c's value and mods the modifiers it reports beside it: Ctrl with
 * a letter comes as the control character (letter & 0x1F, with or without
 * Shift), Ctrl with a digit as K_CTRL_0 + n, the function keys as K_F1 + n.
 * Super combinations are the desktop's and AltGr types, so neither is an
 * action here. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "base.h"
#include "osk.h"

/* The keysyms named as xkbcommon names them: its header where it is
 * installed, else (the static musl build) the same X11 protocol values. */
#if defined(__has_include) && __has_include(<xkbcommon/xkbcommon-keysyms.h>)
#include <xkbcommon/xkbcommon-keysyms.h>
#else
#define XKB_KEY_BackSpace        0xff08
#define XKB_KEY_Tab              0xff09
#define XKB_KEY_Return           0xff0d
#define XKB_KEY_Escape           0xff1b
#define XKB_KEY_Home             0xff50
#define XKB_KEY_Left             0xff51
#define XKB_KEY_Up               0xff52
#define XKB_KEY_Right            0xff53
#define XKB_KEY_Down             0xff54
#define XKB_KEY_Prior            0xff55
#define XKB_KEY_Next             0xff56
#define XKB_KEY_End              0xff57
#define XKB_KEY_Insert           0xff63
#define XKB_KEY_Mode_switch      0xff7e
#define XKB_KEY_Num_Lock         0xff7f
#define XKB_KEY_KP_Enter         0xff8d
#define XKB_KEY_KP_Home          0xff95
#define XKB_KEY_KP_Left          0xff96
#define XKB_KEY_KP_Up            0xff97
#define XKB_KEY_KP_Right         0xff98
#define XKB_KEY_KP_Down          0xff99
#define XKB_KEY_KP_Prior         0xff9a
#define XKB_KEY_KP_Next          0xff9b
#define XKB_KEY_KP_End           0xff9c
#define XKB_KEY_KP_Insert        0xff9e
#define XKB_KEY_KP_Delete        0xff9f
#define XKB_KEY_KP_0             0xffb0
#define XKB_KEY_KP_9             0xffb9
#define XKB_KEY_F1               0xffbe
#define XKB_KEY_F12              0xffc9
#define XKB_KEY_Shift_L          0xffe1
#define XKB_KEY_Shift_R          0xffe2
#define XKB_KEY_Control_L        0xffe3
#define XKB_KEY_Control_R        0xffe4
#define XKB_KEY_Caps_Lock        0xffe5
#define XKB_KEY_Shift_Lock       0xffe6
#define XKB_KEY_Meta_L           0xffe7
#define XKB_KEY_Meta_R           0xffe8
#define XKB_KEY_Alt_L            0xffe9
#define XKB_KEY_Alt_R            0xffea
#define XKB_KEY_Super_L          0xffeb
#define XKB_KEY_Super_R          0xffec
#define XKB_KEY_Hyper_L          0xffed
#define XKB_KEY_Hyper_R          0xffee
#define XKB_KEY_Delete           0xffff
#define XKB_KEY_ISO_Lock         0xfe01
#define XKB_KEY_ISO_Level3_Shift 0xfe03
#define XKB_KEY_ISO_Level5_Shift 0xfe11
#define XKB_KEY_ISO_Level5_Lock  0xfe13
#define XKB_KEY_ISO_Left_Tab     0xfe20
#endif

#define CTRL_OF(c) ((c) & 0x1F)

/* evdev's digit row (linux/input-event-codes.h): KEY_1 2 .. KEY_9 10, KEY_0 11. */
#define EVDEV_KEY_1 2
#define EVDEV_KEY_0 11

/* The layout osk.c and a keyboard without a key table (keys.c) type. */
const char keys_us_chars[2][KEYS_US_CHARS + 1] = {
    "\0\0331234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ",
    "\0\033!@#$%^&*()_+\b\tQWERTYUIOP{}\n\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ",
};

int key_action_is_system(int key)
{
    switch (key) {
    case K_ACT_HOME: case K_ACT_LOCK: case K_ACT_SEARCH: case K_ACT_TABLET:
    case K_VOL_UP: case K_VOL_DOWN: case K_VOL_MUTE: case K_MIC_MUTE:
    case K_BRI_UP: case K_BRI_DOWN:
        return 1;
    }
    return 0;
}

int key_action_is_bound(int key)
{
    return key_action_is_system(key) || key == K_CTRL_SPACE || key == K_ACT_IME_CN || key == K_ACT_IME_RAW ||
           key == K_ACT_IME_WIDTH;
}

int keys_sym_to_key(uint32_t sym, int code, int mods)
{
    int ctrl = mods & KEYS_CTRL, alt = mods & KEYS_ALT, shift = mods & KEYS_SHIFT;
    switch (sym) {
    case XKB_KEY_Escape: return 27;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: return '\n';
    case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: return '\t';
    case XKB_KEY_BackSpace: return '\b';
    case XKB_KEY_Up: case XKB_KEY_KP_Up: return K_UP;
    case XKB_KEY_Down: case XKB_KEY_KP_Down: return K_DOWN;
    case XKB_KEY_Left: case XKB_KEY_KP_Left: return K_LEFT;
    case XKB_KEY_Right: case XKB_KEY_KP_Right: return K_RIGHT;
    case XKB_KEY_Prior: case XKB_KEY_KP_Prior: return K_PGUP;
    case XKB_KEY_Next: case XKB_KEY_KP_Next: return K_PGDN;
    case XKB_KEY_Home: case XKB_KEY_KP_Home: return K_BOL;
    case XKB_KEY_End: case XKB_KEY_KP_End: return K_EOL;
    case XKB_KEY_Delete: case XKB_KEY_KP_Delete: return K_DEL;
    case XKB_KEY_Insert: case XKB_KEY_KP_Insert: return K_INS;
    }
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) return K_F1 + (int)(sym - XKB_KEY_F1);
    if (ctrl && !alt && !shift) {
        if (code >= EVDEV_KEY_1 && code <= EVDEV_KEY_0) return K_CTRL_0 + (code == EVDEV_KEY_0 ? 0 : code - 1);
        if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9) return K_CTRL_0 + (int)(sym - XKB_KEY_KP_0);
        if (!code && sym >= '0' && sym <= '9') return K_CTRL_0 + (int)(sym - '0');
    }
    /* Latin-1 keysyms are their characters; the others' are 0x01000000 + code point. */
    uint32_t c = sym < 0x100 ? sym : (sym & 0xFF000000u) == 0x01000000u ? sym & 0xFFFFFFu : 0;
    if (ctrl && (((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || (c >= '[' && c <= '_'))) return (int)CTRL_OF(c);
    return 0;
}

int keys_sym_modifier(uint32_t sym)
{
    switch (sym) {
    case XKB_KEY_Shift_L: case XKB_KEY_Shift_R: return KEYS_SHIFT;
    case XKB_KEY_Control_L: case XKB_KEY_Control_R: return KEYS_CTRL;
    /* xkeyboard-config's symbols/pc: modifier_map Mod1 { Alt_L, Alt_R,
     * Meta_L, Meta_R }: Meta is Alt's modifier, not Super's (Mod4). */
    case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: case XKB_KEY_Meta_L: case XKB_KEY_Meta_R: return KEYS_ALT;
    /* Super on Mod4; Hyper has no map of its own in pc (the hyper options
     * put it on Mod4 or Mod3): taken as Super's, as the desktop binds it. */
    case XKB_KEY_Super_L: case XKB_KEY_Super_R: case XKB_KEY_Hyper_L: case XKB_KEY_Hyper_R: return KEYS_META;
    case XKB_KEY_ISO_Level3_Shift: case XKB_KEY_ISO_Level5_Shift: case XKB_KEY_Mode_switch: return KEYS_ALTGR;
    case XKB_KEY_Caps_Lock: case XKB_KEY_Shift_Lock: return KEYS_CAPS;
    }
    return 0;
}

int key_action(int key, int mods)
{
    int ctrl = mods & KEYS_CTRL, alt = mods & KEYS_ALT, shift = mods & KEYS_SHIFT;
    if (key == K_CLOSE) {
        return ACT_QUIT; /* the window's close asks what Ctrl+Q asks */
    }
    if (key == K_ACT_COPY) {
        return ACT_COPY; /* a button for Ctrl+C */
    }
    if (key == K_ACT_SELECT_ALL) {
        return ACT_SELECT_ALL; /* a button for Ctrl+A */
    }
    if (mods & (KEYS_META | KEYS_ALTGR)) {
        return ACT_NONE;
    }
    if (key == 27 && !alt) {
        return ACT_CANCEL; /* Esc; Ctrl+[ has the same code */
    }
    if (alt && !ctrl) {
        switch (key) {
        case K_LEFT: return ACT_BACK;
        case K_RIGHT: return ACT_FORWARD;
        case K_UP: return ACT_UP;
        case '\n': return ACT_PROPERTIES;
        case '.': return ACT_HIDDEN;
        case K_F1 + 3: return ACT_QUIT; /* Alt+F4 */
        }
        return ACT_NONE;
    }
    if (ctrl && !alt) {
        switch (key) {
        case CTRL_OF('a'): return shift ? ACT_DESELECT : ACT_SELECT_ALL;
        case CTRL_OF('c'): return ACT_COPY;
        case CTRL_OF('f'): return shift ? ACT_FIND_IN_FILES : ACT_FIND;
        case CTRL_OF('n'): return shift ? ACT_NEW_FOLDER : ACT_NEW;
        case CTRL_OF('o'): return shift ? ACT_NONE : ACT_OPEN;
        case CTRL_OF('q'): return ACT_QUIT;
        case CTRL_OF('s'): return shift ? ACT_SAVE_AS : ACT_SAVE;
        case CTRL_OF('t'): return shift ? ACT_REOPEN_TAB : ACT_NEW_TAB;
        case CTRL_OF('v'): return ACT_PASTE;
        case CTRL_OF('w'): return shift ? ACT_NONE : ACT_CLOSE_TAB;
        case CTRL_OF('x'): return shift ? ACT_NONE : ACT_CUT;
        case CTRL_OF('z'): return shift ? ACT_REDO : ACT_UNDO;
        case K_PGDN: return ACT_NEXT_TAB;
        case K_PGUP: return ACT_PREV_TAB;
        case '\t': return shift ? ACT_PREV_TAB : ACT_NEXT_TAB; /* Ctrl+I has Tab's code too */
        case K_INS: return shift ? ACT_NONE : ACT_COPY;
        case '=':
        case '+': return ACT_ZOOM_IN;
        case '-': return ACT_ZOOM_OUT;
        case K_CTRL_0: return ACT_ZOOM_RESET;
        }
        return ACT_NONE;
    }
    if (ctrl || alt) {
        return ACT_NONE; /* Ctrl+Alt: the desktop's and the programs' own */
    }
    switch (key) {
    case K_F1: return shift ? ACT_NONE : ACT_HELP;
    case K_F1 + 1: return shift ? ACT_NONE : ACT_RENAME;
    case K_F1 + 2: return shift ? ACT_FIND_PREV : ACT_FIND_NEXT;
    case K_F1 + 4: return shift ? ACT_NONE : ACT_RELOAD;
    case K_F1 + 9: return shift ? ACT_CONTEXT_MENU : ACT_NONE; /* F10 alone is the main menu's, not an action */
    case '\t': return shift ? ACT_PREV_FIELD : ACT_NEXT_FIELD;
    case K_DEL: return shift ? ACT_DELETE_PERMANENT : ACT_DELETE;
    case K_INS: return shift ? ACT_PASTE : ACT_NONE;
    }
    return ACT_NONE;
}

int key_list_action(int key, int mods)
{
    int act = key_action(key, mods);
    if (act == ACT_NONE && key == 'q' && !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR))) {
        act = ACT_CANCEL; /* in a list, q is Esc: never quit */
    }
    return act;
}

int keys_sym_is_modifier(uint32_t sym)
{
    return (sym >= XKB_KEY_Shift_L && sym <= XKB_KEY_Hyper_R) ||
           (sym >= XKB_KEY_ISO_Lock && sym <= XKB_KEY_ISO_Level5_Lock) || sym == XKB_KEY_Mode_switch ||
           sym == XKB_KEY_Num_Lock;
}

/* rc.conf's keys: their defaults (keys_default; rc.conf is written with
 * them) and what keys.c binds them to (0: read by others: the shared
 * display's terminal key is labwc's, Chinese mode's width keys ime.c's and
 * the bar's). The input method's keys are a JIS keyboard's, by keysym name
 * (keyboards without them bind nothing): Henkan_Mode right of the space bar
 * Chinese, Muhenkan left of it direct input, Zenkaku_Hankaku left of 1 the
 * width of Chinese mode's punctuation. A machine's own keys come from its
 * profile (machines/NAME.conf), which rc.conf overrides. */
const struct keys_setting keys_settings[KEYS_SETTINGS_MAX] = {
    { "key_home", "Super+Esc Ctrl+Alt+Esc Ctrl+Alt+Super", K_ACT_HOME },
    { "key_lock", "Super+L", K_ACT_LOCK },
    { "key_search", "Super+Space", K_ACT_SEARCH },
    { "key_tablet", "", K_ACT_TABLET },
    { "key_ime", "Ctrl+Space", K_CTRL_SPACE },
    { "key_ime_cn", "Henkan_Mode", K_ACT_IME_CN },
    { "key_ime_raw", "Muhenkan", K_ACT_IME_RAW },
    { "key_ime_width", "Zenkaku_Hankaku", K_ACT_IME_WIDTH },
    { "key_volume_up", "XF86AudioRaiseVolume", K_VOL_UP },
    { "key_volume_down", "XF86AudioLowerVolume", K_VOL_DOWN },
    { "key_volume_mute", "XF86AudioMute", K_VOL_MUTE },
    { "key_mic_mute", "XF86AudioMicMute", K_MIC_MUTE },
    { "key_brightness_up", "XF86MonBrightnessUp", K_BRI_UP },
    { "key_brightness_down", "XF86MonBrightnessDown", K_BRI_DOWN },
    { "key_terminal", "Ctrl+Alt+T", 0 },
    { "key_ime_width_cn", "Ctrl+. Shift+Space", 0 },
    { NULL, NULL, 0 },
};

const char *keys_default(const char *rc_key)
{
    for (size_t i = 0; rc_key && keys_settings[i].key; i++) {
        if (strcmp(rc_key, keys_settings[i].key) == 0) return keys_settings[i].value;
    }
    return NULL;
}

/* Keysym names written shorter, and rc.conf's names from before keysym names. */
static const struct {
    const char *alias, *name;
} key_aliases[] = {
    { "Esc", "Escape" }, { "Enter", "Return" }, { "Space", "space" },
    { "VolumeUp", "XF86AudioRaiseVolume" }, { "VolumeDown", "XF86AudioLowerVolume" },
    { "Mute", "XF86AudioMute" }, { "VolumeMute", "XF86AudioMute" }, { "MicMute", "XF86AudioMicMute" },
    { "BrightnessUp", "XF86MonBrightnessUp" }, { "BrightnessDown", "XF86MonBrightnessDown" },
    { "Prog1", "XF86Launch1" },
};

/* A modifier's word (s, n bytes): KEYS_*, or 0 for none. */
static int modifier_word(const char *s, size_t n)
{
    static const struct {
        const char *word;
        int mod;
    } words[] = {
        { "Ctrl", KEYS_CTRL }, { "Control", KEYS_CTRL }, { "Alt", KEYS_ALT }, { "Shift", KEYS_SHIFT },
        { "Super", KEYS_META }, { "Meta", KEYS_META }, { "Win", KEYS_META },
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        if (strlen(words[i].word) == n && strncasecmp(s, words[i].word, n) == 0) return words[i].mod;
    }
    return 0;
}

/* A key's parts: its modifiers in the order written (each once), and the
 * key's own part (NULL for none). 0, or -1 with errno EINVAL. */
static int key_parts(const char *key, int order[4], int *norder, const char **part, size_t *part_len)
{
    *norder = 0;
    *part = NULL;
    *part_len = 0;
    if (!key || !*key || strpbrk(key, " \t\r\n,")) {
        errno = EINVAL;
        return -1;
    }
    for (const char *s = key;;) {
        const char *plus = strchr(s, '+');
        size_t n = plus ? (size_t)(plus - s) : strlen(s);
        int mod = n ? modifier_word(s, n) : 0;
        if (n == 0 || (!mod && *part)) {
            errno = EINVAL;
            return -1;
        }
        if (!mod) {
            *part = s;
            *part_len = n;
        } else {
            int seen = 0;
            for (int i = 0; i < *norder; i++) seen |= order[i] == mod;
            if (!seen) order[(*norder)++] = mod;
        }
        if (!plus) return 0;
        s = plus + 1;
    }
}

int keys_parse(const char *key, struct keys_spec *out)
{
    int order[4], norder;
    const char *part;
    size_t n;
    memset(out, 0, sizeof *out);
    if (key_parts(key, order, &norder, &part, &n) < 0) return -1;
    for (int i = 0; i < norder; i++) out->mods |= order[i];
    if (!part) return 0;
    const unsigned char *p = (const unsigned char *)part, *end = p + n;
    uint32_t cp = base_utf8_decode(&p, end);
    if (p == end && (cp != '?' || *part == '?') && cp > 0x20 && cp != 0x7F && (cp < 0x80 || cp >= 0xA0)) {
        if (cp < 0x80) cp = (uint32_t)tolower((int)cp);
        out->ch = cp;
        out->sym = cp < 0x100 ? cp : 0x01000000u | cp; /* xkbcommon's keysyms of characters */
        return 0;
    }
    if (n >= sizeof out->name) {
        errno = EINVAL;
        return -1;
    }
    memcpy(out->name, part, n);
    out->name[n] = '\0';
    for (size_t i = 0; i < sizeof key_aliases / sizeof key_aliases[0]; i++) {
        if (strcasecmp(out->name, key_aliases[i].alias) == 0) {
            snprintf(out->name, sizeof out->name, "%s", key_aliases[i].name);
            break;
        }
    }
    if (strcasecmp(out->name, "space") == 0) {
        snprintf(out->name, sizeof out->name, "space");
        out->ch = ' ';
    }
    out->sym = out->ch == ' ' ? ' ' : keys_table_sym(out->name);
    return 0;
}

int keys_to_labwc(const char *key, char *out, size_t size)
{
    int order[4], norder;
    const char *part;
    size_t n;
    struct keys_spec spec;
    if (key_parts(key, order, &norder, &part, &n) < 0 || keys_parse(key, &spec) < 0) return -1;
    char prefix[16] = "", name[72];
    int prefixed = part ? norder : norder - 1; /* modifiers alone: the last one is the key */
    for (int i = 0; i < prefixed; i++) {
        strcat(prefix, order[i] == KEYS_CTRL ? "C-" : order[i] == KEYS_ALT ? "A-" : order[i] == KEYS_SHIFT ? "S-" : "W-");
    }
    if (!part) {
        int last = order[norder - 1];
        snprintf(name, sizeof name, "%s", last == KEYS_CTRL ? "Control_L" : last == KEYS_ALT ? "Alt_L" :
                                          last == KEYS_SHIFT ? "Shift_L" : "Super_L");
    } else if (spec.name[0]) {
        snprintf(name, sizeof name, "%s", spec.name);
    } else if (spec.ch < 0x80 && isalnum((int)spec.ch)) {
        snprintf(name, sizeof name, "%c", (char)spec.ch);
    } else {
        snprintf(name, sizeof name, "U%04X", (unsigned)spec.ch); /* xkbcommon's name of any character */
    }
    int w = snprintf(out, size, "%s%s", prefix, name);
    if (w < 0 || (size_t)w >= size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

struct keymap_scan { char (*out)[48]; int count, max; };
static _Thread_local struct keymap_scan *keymap_scan;

static int collect_keymap(const char *path, const struct stat *st, int kind, struct FTW *ftw)
{
    if (kind != FTW_F || !S_ISREG(st->st_mode)) return 0;
    const char *base = path + ftw->base;
    size_t len = strlen(base);
    if (len > 3 && !strcmp(base + len - 3, ".gz")) len -= 3;
    else if (len > 4 && !strcmp(base + len - 4, ".zst")) len -= 4;
    if (len <= 4 || memcmp(base + len - 4, ".map", 4)) return 0;
    len -= 4;
    char name[48];
    if (len >= sizeof name || strspn(base, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-,.") < len)
        return 0;
    memcpy(name, base, len);
    name[len] = '\0';
    struct keymap_scan *scan = keymap_scan;
    int i = 0, cmp = -1;
    while (i < scan->count && (cmp = strcmp(scan->out[i], name)) < 0) i++;
    if (cmp == 0) return 0;
    if (i < scan->count)
        memmove(scan->out + i + 1, scan->out + i, (size_t)(scan->count - i) * sizeof name);
    memcpy(scan->out[i], name, len + 1);
    return ++scan->count == scan->max;
}

int keys_list_keymaps(const char *dir, char out[][48], int max)
{
    if (max < 0 || (max > 0 && !out)) { errno = EINVAL; return -1; }
    if (!max) return 0;
    struct keymap_scan scan = { .out = out, .max = max };
    keymap_scan = &scan;
    int rc = nftw(dir ? dir : "/usr/share/kbd/keymaps", collect_keymap, 16, FTW_PHYS);
    keymap_scan = NULL;
    return rc < 0 ? -1 : scan.count;
}
