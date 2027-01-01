/* Shared full-screen / window TUI application shell (base/ui-app.c).
 * Owns layout geometry (sidebar/tabs, header, scrollable list or custom body,
 * optional split ui_pane, notice + clickable footer), focus cycling, pointer
 * routing, standard key_list_action handling, resize/K_SHOWN and poll loop.
 * Pane text selection is opt-in, and can also capture text in custom regions. */
#ifndef LOCACHY_UI_APP_H
#define LOCACHY_UI_APP_H

#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#include "ui-form.h"

enum ui_app_focus { UI_FOCUS_SIDEBAR = 0, UI_FOCUS_LIST = 1, UI_FOCUS_PANE = 2 };

enum ui_app_event {
    UI_APP_EV_KEY = 1,      /* unhandled key (key, mods) */
    UI_APP_EV_POINTER,      /* unhandled pointer event (ptr) */
    UI_APP_EV_SIDEBAR,      /* sidebar selection changed (index = sidebar_sel) */
    UI_APP_EV_TAB,          /* tab changed (index = tab_sel) */
    UI_APP_EV_SELECT,       /* list selection changed (index = list_sel) */
    UI_APP_EV_ACTIVATE,     /* Enter or double-click on list_sel (key, mods) */
    UI_APP_EV_BUTTON,       /* footer button clicked (index = button id) */
    UI_APP_EV_CANCEL,       /* Esc/q before default focus unwind */
    UI_APP_EV_BACK,         /* Esc/q at top focus level */
    UI_APP_EV_SHOWN,        /* K_SHOWN (screen regained or resized) */
};

enum ui_app_result {
    UI_APP_CONT = 0,
    UI_APP_REDRAW = 1,
    UI_APP_EXIT = 2,
    UI_APP_PASS = UI_APP_CONT,
    UI_APP_TAKEN = 3,
    UI_APP_ROW_DIRTY = 4, /* repaint old/new selection and notice, if frame can be retained */
    UI_APP_BACK = 5,
    UI_APP_QUIT = UI_FORM_QUIT,
};
enum ui_wake_reason { UI_WAKE_TIMEOUT, UI_WAKE_FD, UI_WAKE_SIGNAL };

/* Extended outputs are painted with the input output last; flushes once. */
void screen_draw_outputs(int input_output, void (*paint)(int output, int is_input, void *), void *arg);

/* Reserved base hit IDs; callers drawing custom hits should use >= UI_APP_HIT_USER. */
#define UI_APP_HIT_SIDEBAR 10000
#define UI_APP_HIT_TAB     20000
#define UI_APP_HIT_LIST    30000
#define UI_APP_HIT_PANE    40000
#define UI_APP_HIT_BUTTON  50000
#define UI_APP_HIT_USER    60000

struct ui_app_button {
    int id;
    const char *label;
    int accent;
};

/* One fitted header line. NULL text skips the row. */
struct ui_app_header_line {
    const char *text;
    uint32_t fg, bg;
    int left, right, fill;
};

struct ui_app_layout {
    int cols, rows;
    struct ui_rect sidebar, tabs, header, body, pane_bar, pane, notice, footer;
};

struct ui_app {
    const char *bar_title;

    /* Optional left sidebar (hidden when cols < sidebar_width + 26). */
    int sidebar_width, sidebar_count, sidebar_sel, sidebar_top;
    const char *(*sidebar_label)(int i, char *buf, size_t size, void *arg);
    int (*sidebar_is_title)(int i, void *arg);

    /* Optional top tab bar (used when sidebar_count == 0 && tab_count > 0). */
    int tab_count, tab_sel;
    const char *(*tab_label)(int i, char *buf, size_t size, void *arg);

    /* Optional header lines above body (0..3). */
    int header_rows;
    void (*draw_header)(struct ui_rect area, void *arg);
    const struct ui_app_header_line *header_lines; /* header_rows entries, painted before draw_header */

    /* Main list (used when draw_body == NULL) OR custom body renderer. */
    int list_count, list_sel, list_top;
    int single_click_activate;
    int wheel_moves_sel;
    int (*list_is_title)(int i, void *arg);
    void (*draw_row)(int i, struct ui_rect area, int selected, int focused, void *arg);
    void (*draw_body)(struct ui_rect area, int focused, void *arg);

    /* Optional split bottom pane (drawn via ui_pane_draw when pane && pane_visible). */
    struct ui_pane *pane;
    int pane_visible;
    int pane_min_rows;      /* default 5 */
    int pane_pct;           /* share of body rows in percent (default 40) */
    const char *pane_title; /* 1-row heading above pane */

    /* Notice + footer bar. */
    const char *notice;     /* optional status line above footer (drawn if non-empty) */
    int notice_role;        /* enum theme_role (0 = THEME_ACCENT_TEXT) */
    const struct ui_app_button *buttons;
    int nbuttons;
    const char *footer;     /* optional trailing hint text */

    /* Focus & loop policy. */
    enum ui_app_focus focus;
    int esc_exits;          /* 1: Esc/q at top level exits returning 0 */
    int timeout_ms;         /* poll timeout (-1 = block) */
    struct pollfd *extra_fds;
    size_t nextra_fds;

    /* Callbacks (all optional). */
    int (*on_tick)(struct ui_app *app, void *arg);
    int (*on_event)(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                    const struct ui_pointer *ptr, void *arg);
    void (*on_help)(void *arg);
    int (*on_quit)(void *arg); /* return 1 to quit, 0 to stay; NULL = quit immediately */
    void *arg;

    /* Computed each frame; readable by callbacks. */
    struct ui_app_layout layout;
    int dirty;

    /* Opt-in policies. frame is the entire canvas. on_frame prepares the
     * normal layout, or paints the entire frame when custom_frame owns it. */
    int min_body_cols, content_top, reserve_notice, sidebar_single_pane;
    int retain_frame, esc_back, multi_output, custom_frame;
    struct ui_rect frame;
    int frame_output, frame_is_input; /* valid during on_frame and row draws */
    uint64_t frame_gen; /* bump when non-row canvas content changes */
    int (*on_wake)(struct ui_app *, enum ui_wake_reason, const struct pollfd *, size_t, void *);
    int (*on_input)(struct ui_app *, const struct ui_input *, void *);
    void (*on_frame)(struct ui_app *, int cols, int rows, void *);

    /* Internal retained frame snapshot. */
    struct ui_app_layout painted;
    uint64_t painted_gen;
    int painted_top, painted_sel, painted_count, painted_output;
    enum ui_app_focus painted_focus;

    /* Optional shared widgets and frame hooks. */
    struct ui_help_spec help; /* fallback when on_help is unset */
    struct ui_notice *notice_buf; /* overrides notice and notice_role */
    struct ui_notice log_notice; /* last log-tail error written to notice_buf */
    const char *empty_msg;
    int empty_role; /* 0 = THEME_DIM */
    void (*on_sync)(struct ui_app *app, void *arg); /* before paint and before polling */
    void (*post_paint)(struct ui_app *app, void *arg); /* per output, before flush */
    int raw_pointer; /* emit pointer events before on_input or default hit routing */
    const char *const *tab_labels; /* tab_count untranslated labels when tab_label is unset */
    int translate_buttons; /* labels are msgids; a K_F1 button opens configured help */
    int auto_help_btn; /* append an accented F1 button when help is configured */
    int pane_textsel; /* capture and select text from the pane and optional custom regions */
    int *pane_select_all; /* opt into Ctrl+A; the optional copy source receives its value */
    const char *pane_no_selection, *pane_all_selected, *pane_copy_fallback;
    int pane_select_hit; /* additional selectable hit ID (0 = none) */
    int pane_select_body, pane_select_footer;
    /* Returns owned fallback/all text; may set notice itself if no text is available. */
    char *(*pane_copy_source)(int all, void *arg);
    int pane_quiet_pointer_copy;
    int button_back; /* nonzero footer id that returns UI_APP_BACK */
    /* Prepare a pinned region and the remaining viewport, including its top and count. */
    struct ui_rect (*pane_prepare)(struct ui_app *, struct ui_rect, void *);
};

/* Draw up to area.rows fitted lines, filling each background when requested. */
void ui_app_draw_header(struct ui_rect area, const struct ui_app_header_line *lines, int n);
/* Set the list count and viewport; return the clamped selected index (0 if empty). */
int ui_app_set_list(struct ui_app *app, int count, int selected, int top);
/* Compute layout rectangles for (cols, rows) without drawing. */
void ui_app_layout_calc(struct ui_app *app, int cols, int rows);
/* Draw one full frame and flush the screen. */
void ui_app_draw(struct ui_app *app);
/* Open configured help. Return ACT_QUIT on a quit request; ACT_HELP after
 * any other dismissal, or ACT_NONE when no help was configured. */
int ui_app_help(const struct ui_app *app);
/* Repaint the active output behind a modal. The modal flushes the result. */
void ui_app_underlay(void *app);
/* Format a log row; pass the ui_log as the pane's arg. */
struct ui_kv_row ui_app_log_pane_line(int i, char *buf, size_t size, void *arg);
/* Tail into app->pane, updating its title and scroll state. Keeps a custom
 * pane line callback and arg. Errors other than a racing writer go to
 * notice_buf when set. The caller owns the log and title. */
void ui_app_sync_log_pane(struct ui_app *app, struct ui_log *l, const char *path, const char *title);
/* UI_APP_PASS if the event is not a selection/copy operation. */
int ui_app_pane_input(struct ui_app *app, const struct ui_input *in);
/* Copy the selection, or an optional caller-provided fallback/all source. */
int ui_app_copy_pane(struct ui_app *app);
int ui_app_clear_pane_selection(struct ui_app *app);
/* Process one key/pointer event (useful for unit tests driving without a loop). */
int ui_app_step(struct ui_app *app, int key, int mods);
/* Run until exit (0), opt-in back (UI_APP_BACK), or quit (UI_FORM_QUIT).
 * on_wake runs for wait notifications, including ready fds with a key queued;
 * on_tick still runs first on every pass. */
int ui_app_run(struct ui_app *app);

#endif
