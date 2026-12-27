#ifndef LOCACHY_OSK_H
#define LOCACHY_OSK_H

#include <stddef.h>
#include <stdint.h>

#include "ime-menu.h"

/*
 * Shared three-state on-screen keyboard (base/osk.c), used by both the
 * shared compositor's bar (progs/bar.c, Wayland zwlr_layer_shell_v1 +
 * zwp_virtual_keyboard_v1 + Rime) and direct KMS programs (base/screen.c,
 * including the lock screen). Pure C99/POSIX, glibc and static musl clean.
 *
 * Visibility states:
 *   OSK_HIDDEN (0px) -> OSK_BAR (1-row accessory bar) <-> OSK_FULL (bar + keys).
 *
 * Modifiers (Ctrl, Shift, Alt, Super):
 *   Three-state sticky (off -> armed/one-shot -> locked -> off), plus true
 *   multi-touch physical hold (holding a modifier with one finger while
 *   tapping keys with another works without toggling sticky state).
 */

enum osk_policy {
    OSK_POLICY_OFF = 0,
    OSK_POLICY_MANUAL,
    OSK_POLICY_TABLET,
    OSK_POLICY_ON,
};

enum osk_vis {
    OSK_HIDDEN = 0,
    OSK_BAR,
    OSK_FULL,
};

enum osk_layer {
    OSK_LAYER_ALPHA = 0,
    OSK_LAYER_SYM,
    OSK_LAYER_SYM2,
    OSK_LAYER_FN,
};

enum osk_mod {
    OSK_MOD_CTRL = 0,
    OSK_MOD_SHIFT,
    OSK_MOD_ALT,
    OSK_MOD_SUPER,
    OSK_MOD_COUNT,
};

enum osk_mod_state {
    OSK_MOD_OFF = 0,
    OSK_MOD_ARMED,  /* one-shot: consumed after next key (or hold-repeat ends) */
    OSK_MOD_LOCKED, /* stays active until tapped again */
};

enum osk_ev_kind {
    OSK_EV_KEY = 1,
    OSK_EV_TEXT,
    OSK_EV_ACTION,
};

enum osk_action {
    OSK_ACT_NONE = 0,
    OSK_ACT_IME_TOGGLE,
    OSK_ACT_CANDIDATE,   /* arg = candidate's global index in Rime's candidate list (ime_select) */
    OSK_ACT_VOL_DOWN,
    OSK_ACT_VOL_MUTE,
    OSK_ACT_VOL_UP,
    OSK_ACT_MIC_MUTE,
    OSK_ACT_BRI_DOWN,
    OSK_ACT_BRI_UP,
    OSK_ACT_HOME,
    OSK_ACT_LOCK,
    OSK_ACT_DOCK_TOGGLE,
    OSK_ACT_VIS_CHANGED, /* arg = new enum osk_vis */
};

struct osk_event {
    enum osk_ev_kind kind;
    uint16_t code;          /* Linux evdev KEY_* code for Wayland virtual keyboard */
    int key;                /* LOCachy K_* or ASCII code for direct KMS keys_inject */
    unsigned mods;          /* KEYS_SHIFT | KEYS_CTRL | KEYS_ALT | KEYS_META */
    char text[8];           /* UTF-8 payload for OSK_EV_TEXT */
    enum osk_action action; /* for OSK_EV_ACTION */
    int arg;
    uint8_t repeat;         /* 1 when emitted by hold-repeat timer */
};

#define OSK_SLOTS_MAX  8
#define OSK_CAND_WIN   64
#define OSK_CAND_CHUNK 24
#define OSK_CANDS_MAX  IME_MENU_MAX
#define OSK_STRIP_MAX  24

typedef int (*osk_cand_fetch_fn)(int start, char (*out)[48], int max, int *more, void *arg);

struct osk_slot {
    int active;
    int id;
    int start_x, start_y;
    int cur_x, cur_y;
    int region;       /* 0 = none, 1 = cand, 2 = strip, 3 = pinned, 4 = main */
    int key_idx;      /* index inside region, -1 if disarmed */
    int scrolling;    /* 1 while horizontally dragging row 0 */
    int armed;        /* 1 while finger stayed within tap slop */
    int fired;        /* 1 once hold-repeat has already emitted */
    int mod_used;     /* 1 if another key fired while this finger held a modifier */
    int mod_idx;      /* 0..3 if holding a modifier key, else -1 */
    long long next_ms; /* next repeat deadline, 0 if not repeating */
    struct osk_event repeat_ev;
};

struct osk {
    enum osk_vis vis;
    enum osk_layer layer;
    int dock;             /* 1 = exclusive_zone (shrink windows), 0 = float overlay */
    int text_active;      /* last text-input-v3 active state */
    int dismissed_cycle;  /* user collapsed/hid during current text_active cycle */
    int opened_by_auto;   /* current visibility came from auto-popup */
    uint8_t mod_state[OSK_MOD_COUNT];
    uint8_t mod_held[OSK_MOD_COUNT];

    int width, height, scale120;
    int row_px;           /* preferred key row height in logical px (OSK_ROW_HEIGHT_MIN..MAX) */
    int strip_scroll;     /* horizontal scroll offset in buffer px for accessory strip */
    int strip_content_w;  /* total scrollable strip width in buffer px */
    int strip_vp_x0, strip_vp_x1; /* visible strip viewport [x0, x1) in buffer px */
    int strip_nav_w;      /* > 0 when overflowing: < and > scroll arrow button width */
    int strip_sb_h;       /* > 0 when overflowing: horizontal scrollbar lane height */
    int strip_x0[OSK_STRIP_MAX], strip_x1[OSK_STRIP_MAX]; /* content-space x before scroll */
    int pinned_w;         /* pinned right-side buttons width in buffer px */
    int pin_x0[2], pin_x1[2]; /* pinned right-side button rects [x0, x1) */
    int row_h;            /* one row height in buffer px */
    int cand_h;           /* candidate bar height (equals row_h while composing, else 0) */

    char ime_label[16];
    char cand_preedit[96]; /* active composition text, right-aligned beside pinned controls */
    char cand_text[OSK_CAND_WIN][48]; /* sliding window starting at global index cand_base */
    int cand_base, cand_n, cand_more; /* global start index, loaded count, 1 if more follow */
    int cand_highlighted; /* global highlighted candidate index, or -1 */
    int cand_scroll;      /* horizontal scroll offset in buffer px within loaded window */
    int cand_content_w;   /* pixel width of loaded candidate window */
    int cand_vp_x0, cand_vp_x1; /* visible candidate viewport [x0, x1) in buffer px */
    int cand_pre_x0, cand_pre_x1; /* right-aligned preedit box [x0, x1) in buffer px */
    int cand_x0[OSK_CAND_WIN], cand_x1[OSK_CAND_WIN]; /* content-space x before scroll */
    osk_cand_fetch_fn cand_fetch;
    void *cand_fetch_arg;

    struct osk_slot slots[OSK_SLOTS_MAX];
    int nav_active;       /* 1 when navigated by keyboard/gamepad focus highlight */
    int nav_row, nav_col; /* highlighted key row (0..3) and col in current layer */
    int dirty;
};

typedef void (*osk_emit_fn)(const struct osk_event *ev, void *arg);

/* Reload layered preferences into an initialized OSK; returns rc_read_fields' status. */
int osk_load_rc(struct osk *osk, enum osk_policy *policy_out);
int osk_has_slot(const struct osk *osk, int32_t id);
int osk_action_to_syskey(enum osk_action act); /* K_* audio/brightness key, or zero */
enum osk_policy osk_policy_parse(const char *s);
/* What each evdev code's key types on a US keyboard, alone and with Shift
 * (key-action.c), independent of the hardware keyboard's keymap. */
#define KEYS_US_CHARS 58
extern const char keys_us_chars[2][KEYS_US_CHARS + 1];

#define OSK_ROW_HEIGHT_MIN  28
#define OSK_ROW_HEIGHT_MAX  88
#define OSK_ROW_HEIGHT_DEF  48
#define OSK_ROW_HEIGHT_STEP 4

void osk_init(struct osk *osk, int dock);
void osk_set_dock(struct osk *osk, int dock);
void osk_set_row_height(struct osk *osk, int row_px);

/* Auto-popup lifecycle: returns 1 if visibility changed. */
int osk_text_input(struct osk *osk, int active, enum osk_policy policy, int tablet_on);
enum osk_vis_cmd { OSK_VIS_COLLAPSE, OSK_VIS_EXPAND, OSK_VIS_HIDE, OSK_VIS_TOGGLE };
int osk_set_visibility(struct osk *osk, enum osk_vis_cmd cmd);

/* IME label and Rime candidate strip updates + lazy incremental candidate provider. */
void osk_set_ime_fetch(struct osk *osk, osk_cand_fetch_fn fetch, void *arg);
void osk_set_ime(struct osk *osk, const char *mode_label, const struct ime_menu *menu);

/* Preferred height in buffer/physical pixels for a screen of (screen_w, screen_h)
 * at scale120 (120 = 1.0x). Returns 0 when OSK_HIDDEN. */
int osk_height(const struct osk *osk, int screen_w, int screen_h, int scale120);
void osk_set_size(struct osk *osk, int width, int height, int scale120);

/* Multi-touch and pointer input in OSK-local pixel coordinates [0..width, 0..height).
 * Return 1 when visual state changed (redraw needed). */
enum osk_touch_ev { OSK_TOUCH_DOWN, OSK_TOUCH_MOVE, OSK_TOUCH_UP, OSK_TOUCH_CANCEL };
int osk_touch(struct osk *osk, enum osk_touch_ev ev, int slot_id, int x, int y,
              long long now_ms, osk_emit_fn emit, void *arg);
int osk_scroll_strip(struct osk *osk, int delta_px);
/* Keyboard / gamepad 2D focus navigation when OSK_FULL is open: returns 1 if consumed. */
int osk_nav(struct osk *osk, int key, osk_emit_fn emit, void *arg);

/* Hold-repeat timer: returns 1 if anything was emitted or visual changed. */
int osk_tick(struct osk *osk, long long now_ms, osk_emit_fn emit, void *arg);
/* Milliseconds until next repeat deadline, or -1 when idle (0 idle wakeups). */
int osk_next_deadline_ms(const struct osk *osk, long long now_ms);

/* Draw OSK into an ARGB32 buffer px of (w, stride) starting at row y_offset. */
void osk_draw(struct osk *osk, uint32_t *px, int w, int h, int stride, int y_offset);

#endif
