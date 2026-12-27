#ifndef LOCACHY_CONTROL_CENTER_H
#define LOCACHY_CONTROL_CENTER_H

#include <stddef.h>
#include <stdint.h>

#include "base.h"

/*
 * Shared enterable, exitable, user-configurable Control Center (base/control-center.c).
 * Used identically by both the shared Wayland top bar (progs/bar.c) and direct KMS
 * framebuffer programs (base/screen.c, excluded on the lock screen).
 *
 * Configuration key in /etc/locachy/rc.conf:
 *   control_center_items="volume brightness rotate input tablet osk bt awake lock home overview screenshot mixer net settings"
 *   (unset/empty -> CC_ITEMS_DEFAULT; "none" -> 0)
 */
/* Keep awake, process 1's: the file is there while the display stays on and
 * unlocked however long nobody types (until turned off or the next boot). A
 * program asks for a change with the control message "keep-awake"
 * "on"|"off"|"toggle", as for tablet mode (base.h). */
#ifndef KEEP_AWAKE_STATE
#define KEEP_AWAKE_STATE "/run/locachy/keep-awake"
#endif

#define CC_LOGICAL_W 400
#define CC_BT_MAX    4
#define CC_AUDIO_MAX 8
#define CC_HITS_MAX  48

enum cc_item_bit {
    CC_ITEM_VOLUME     = 1u << 0,
    CC_ITEM_BRIGHTNESS = 1u << 1,
    CC_ITEM_ROTATE     = 1u << 2,
    CC_ITEM_INPUT      = 1u << 3,
    CC_ITEM_TABLET     = 1u << 4,
    CC_ITEM_OSK        = 1u << 5,
    CC_ITEM_BT         = 1u << 6,
    CC_ITEM_LOCK       = 1u << 7,
    CC_ITEM_HOME       = 1u << 8,
    CC_ITEM_OVERVIEW   = 1u << 9,
    CC_ITEM_MIXER      = 1u << 10,
    CC_ITEM_NET        = 1u << 11,
    CC_ITEM_SETTINGS   = 1u << 12,
    CC_ITEM_AWAKE      = 1u << 13,
    CC_ITEM_SCREENSHOT = 1u << 14,
};

#define CC_ITEMS_DEFAULT 0x7FFFu

struct cc_item_def {
    uint32_t bit;
    const char *token; /* token stored in rc.conf control_center_items */
    const char *label; /* N_() label shown in Settings -> Control Center */
    const char *desc;  /* N_() short description for Settings form */
};

enum cc_hit_kind {
    CC_HIT_NONE = 0,
    CC_HIT_EDIT,
    CC_HIT_CLOSE,
    CC_HIT_VOL_MUTE,
    CC_HIT_VOL_MINUS,
    CC_HIT_VOL_SLIDER,
    CC_HIT_VOL_PLUS,
    CC_HIT_AUDIO_TOGGLE,
    CC_HIT_AUDIO_SINK,
    CC_HIT_BRI_MINUS,
    CC_HIT_BRI_SLIDER,
    CC_HIT_BRI_PLUS,
    CC_HIT_TOGGLE_ROTATE,
    CC_HIT_TOGGLE_INPUT,
    CC_HIT_TOGGLE_TABLET,
    CC_HIT_TOGGLE_OSK,
    CC_HIT_TOGGLE_BT,
    CC_HIT_TOGGLE_AWAKE,
    CC_HIT_BT_DEVICE,
    CC_HIT_ACT_LOCK,
    CC_HIT_ACT_HOME,
    CC_HIT_TOOL_OVERVIEW,
    CC_HIT_ACT_SCREENSHOT,
    CC_HIT_TOOL_MIXER,
    CC_HIT_TOOL_BT,
    CC_HIT_TOOL_NET,
    CC_HIT_TOOL_SETTINGS,
};

enum cc_action {
    CC_ACT_NONE = 0,
    CC_ACT_CLOSE,
    CC_ACT_CHANGED,
    CC_ACT_RELOAD_INIT,
    CC_ACT_TABLET_TOGGLE,
    CC_ACT_AWAKE_TOGGLE,
    CC_ACT_OSK_TOGGLE,
    CC_ACT_LOCK,
    CC_ACT_HOME,
    CC_ACT_OVERVIEW,
    CC_ACT_SCREENSHOT,
    CC_ACT_TOOL_MIXER,
    CC_ACT_TOOL_BT,
    CC_ACT_TOOL_NET,
    CC_ACT_TOOL_SETTINGS,
    CC_ACT_TOOL_EDIT,
};

/* Resolve a native tool, or return zero; toggle returns 1 only when sent. */
int cc_action_native(enum cc_action act, const char **program, const char **page);
struct cc_state;
int cc_toggle_control(struct cc_state *cc, enum cc_action act, int ctl_fd);

struct cc_hit {
    int x0, y0, x1, y1; /* panel-local buffer pixels */
    enum cc_hit_kind kind;
    int index;
};

struct cc_host {
    int can_lock;      /* 1: show Lock action when enabled */
    int can_home;      /* 1: show Home action when enabled */
    int can_overview;  /* 1: Wayland desktop with Overview */
    int can_screenshot; /* 1: screenshots supported in this context */
    int can_tools;     /* 1: can launch Mixer/BT/Net/Settings/Edit */
    int osk_open;      /* 1: OSK currently visible */
    int osk_available; /* 1: OSK policy != "off" or currently open */
    void (*on_action)(enum cc_action act, void *arg);
    void *arg;
};

struct cc_state {
    uint32_t items_mask;
    struct cc_host host;
    int have_vol, vol_pct, vol_muted;
    char vol_sink_label[128];
    struct base_audio_sink audio_sinks[CC_AUDIO_MAX];
    int sink_count, sink_open;
    int have_bri, bri_pct;
    int has_accel, rotate_on;
    int has_internal_input, input_enabled;
    int tablet_capable, tablet_on;
    int awake_on; /* KEEP_AWAKE_STATE */
    int bt_pwr; /* -1 unavailable, 0 off, 1 on */
    struct base_bt_device bt_devs[CC_BT_MAX];
    int bt_count;
    struct cc_hit hits[CC_HITS_MAX];
    int nhits;
    int vol_track_x0, vol_track_x1;
    int bri_track_x0, bri_track_x1;
    enum cc_hit_kind drag_kind; /* CC_HIT_VOL_SLIDER or CC_HIT_BRI_SLIDER */
    int hover_idx;
};

/* Item catalog shared with Settings -> Control Center (single source of truth). */
int cc_item_count(void);
const struct cc_item_def *cc_item_def(int index);
uint32_t cc_items_parse(const char *value);
void cc_items_format(uint32_t mask, char *out, size_t size);

/* Lifecycle, data refresh, geometry and rendering. */
void cc_init(struct cc_state *cc);
void cc_refresh(struct cc_state *cc, const struct cc_host *host);
/* Automatic rotation: 1 when an accelerometer exists; *on, whether auto_rotate
 * turns the screen now. toggle turns it the other way first (0 if that write
 * fails): on in tablet mode writes "tablet", elsewhere "on"; off writes "off". */
int cc_rotation(int tablet_on, int *on, int toggle);
int cc_slider_pct(int px, int x0, int x1);
void cc_layout_size(const struct cc_state *cc, uint32_t s120, int max_w_px, int max_h_px,
                    int *out_w_px, int *out_h_px);
/* Paint panel at buffer offset (ox, oy) sized (panel_w, panel_h). Pass px=NULL to
 * populate hits and slider tracks without drawing pixels. Returns the height the
 * content takes (cc_layout_size measures with it). */
int cc_paint(struct cc_state *cc, uint32_t *px, int buf_w, int buf_h, int stride,
             int ox, int oy, int panel_w, int panel_h, uint32_t s120);

/* Panel-local pixel input handling. Return 1 if visual state changed. */
enum cc_pointer_ev { CC_POINTER_HOVER, CC_POINTER_PRESS, CC_POINTER_DRAG, CC_POINTER_RELEASE, CC_POINTER_CANCEL };
int cc_pointer(struct cc_state *cc, enum cc_pointer_ev ev, int px, int py);

#endif
