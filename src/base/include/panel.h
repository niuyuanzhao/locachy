#ifndef LOCACHY_PANEL_H
#define LOCACHY_PANEL_H

#include "base.h"

/* Convert a non-negative logical size to pixels (120 = 1×). */
int base_scale120(int logical, uint32_t s120);

void panel_outline(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh, int t, uint32_t color);

void panel_button(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh,
                  const char *label, int inset, const struct panel_font *f,
                  uint32_t fg, uint32_t bg, uint32_t border);

enum panel_icon {
    PANEL_ICON_NONE = 0,
    PANEL_ICON_LEFT,
    PANEL_ICON_RIGHT,
    PANEL_ICON_UP,
    PANEL_ICON_DOWN,
    PANEL_ICON_RETURN,
    PANEL_ICON_BACKSPACE,
    PANEL_ICON_SHIFT,
    PANEL_ICON_SHIFT_FILL,
    PANEL_ICON_SHIFT_LOCK,
    PANEL_ICON_TAB,
    PANEL_ICON_CHEVRON_LEFT,
    PANEL_ICON_CHEVRON_RIGHT,
    PANEL_ICON_CHEVRON_DOWN,
    PANEL_ICON_CLOSE,
    PANEL_ICON_KEYBOARD,
};

void panel_icon_button(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh,
                       enum panel_icon icon, uint32_t fg, uint32_t bg, uint32_t border);
void panel_icon(uint32_t *px, int w, int h, int stride, int x0, int y0, int bw, int bh,
                enum panel_icon icon, uint32_t fg);

#define PANEL_HITS_MAX 16

struct panel_snapshot {
    struct status_fields status_fields;
    char title[96], sub[96], ime[96], compact[200];
    struct { uint32_t bg, fg, dim, border; } palette;
    int have_status;
    int tablet_capable, tablet_on;
    int osk_capable, osk_state; /* 0 = off, 1 = bar, 2 = full */
    int rotate_capable, rotate_on; /* tablet mode with an accelerometer: the rotation shortcut */
    int can_home, can_close;    /* tablet mode top-bar Home / Close buttons */
    int can_cc, cc_open;        /* Control Center trigger button visibility & active state */
    int awake_on;               /* Keep awake is on: the Control Center button says so */
    int can_notes, notes_open;  /* Notification Center button visibility & active state */
    int notes_unread, notes_dnd, notes_critical;
    int locked;                 /* lock screen mode: redact sensitive live fields */
};

struct panel_layout {
    int mid_x0, mid_x1, nhits;
    struct panel_hit hits[PANEL_HITS_MAX];
};

/* Sample once and reuse for each surface. compact_only selects the legacy
 * single-line status instead of the status fields. */
void panel_snapshot_take(struct panel_snapshot *snapshot, const char *title, const char *sub,
                         const char *ime, int compact_only);
void panel_snapshot_draw(const struct panel_snapshot *snapshot, uint32_t *px, int w, int h, int stride,
                         int reserve, struct panel_layout *layout);
void panel_set_osk_state(int state);
void panel_set_locked(int locked);
void screen_set_locked(int on);
int screen_is_locked(void);

#endif
