/* Generic UI widgets shared by framebuffer and window programs. */
#ifndef LOCACHY_UI_FORM_H
#define LOCACHY_UI_FORM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "base.h"

/* Returned by modal UI loops when the window closes (K_CLOSE, kept) or Ctrl+Q. */
#define UI_FORM_QUIT (-2)

/* Zero-initialize; owns captured strings until matching repeat or clear.
 * Callers clear on their own reset events and recheck eligibility before execute.
 * Returns 1 to execute, 0 to arm, -1 on invalid id/allocation failure (check == 1). */
struct ui_repeat { char *id, *snap; int action; };
int ui_confirm_repeat(struct ui_repeat *st, int action, const char *id, const char *snap);
void ui_repeat_clear(struct ui_repeat *st);

struct ui_help_spec { const char *title; const struct ui_help_line *lines; };
struct ui_notice { char text[512]; int role; };
void ui_notice_set(struct ui_notice *n, int role, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
typedef void (*ui_pane_put_fn)(int col, int row, const char *s, uint32_t fg, uint32_t bg);
void ui_put_fit(int col, int row, const char *s, int width, int pad, uint32_t fg, uint32_t bg);
/* Source-including renderers retain a substituted screen_text sink. */
static inline void ui_draw_fit(int col, int row, const char *s, int width, int pad, uint32_t fg, uint32_t bg)
{
#ifdef screen_text
    if (!s || width <= 0) return;
    char fit[512];
    ui_fit(fit, sizeof fit, s, width, pad);
    screen_text(col, row, fit, fg, bg);
#else
    ui_put_fit(col, row, s, width, pad, fg, bg);
#endif
}

struct ui_rect { int col, row, cols, rows; };
enum ui_pointer_kind {
    UI_POINTER_NONE, UI_POINTER_CANCEL, UI_POINTER_MOTION, UI_POINTER_PRESS,
    UI_POINTER_RELEASE, UI_POINTER_CLICK, UI_POINTER_DOUBLE, UI_POINTER_SCROLL,
};
struct ui_pointer {
    const struct pointer_event *event; /* borrowed until the next input read */
    int hit, action;
};
/* For keys, sets the ordinary key_action. For K_POINTER, resolves the current
 * output's hit. Events on another output return UI_POINTER_NONE with event set.
 * UI_POINTER_CLICK/DOUBLE are left presses over a registered hit. */
enum ui_pointer_kind ui_pointer_event(int key, int mods, struct ui_pointer *out);

struct ui_input {
    int key, mods, action;
    enum ui_pointer_kind pointer_kind;
    struct ui_pointer pointer;
};
struct ui_input ui_input_decode(int key, int mods, int list);

/* Clear old hits wholly inside a repainted region on the selected output. */
void ui_hits_clear_rect(struct ui_rect);
/* Return bytes to display; advance past the line break or wrap whitespace. */
size_t ui_wrap_cut(const char *text, int cols, size_t max_bytes, size_t *advance);
/* Strip mnemonic marks (&& is literal); return the first marked ASCII key. */
int ui_label_mnemonic(const char *label, char *out, size_t size);

struct ui_edit_spec {
    unsigned flags;
    size_t max_bytes, max_chars; /* zero = no extra limit; size includes the NUL */
    int (*allow)(uint32_t cp, void *);
    /* Nonzero consumes input; returned strings are borrowed for this step. */
    int (*ime)(const struct ui_input *, const char **commit, const char **notice, void *);
    void (*notice)(int clip_status, const char *msg, void *);
};
struct ui_edit {
    const struct ui_edit_spec *spec;
    char *text;
    size_t size, anchor, caret, view;
    struct ui_rect area;
    int dragging;
    void *arg;
    int reveal; /* show password glyphs without enabling copy or IME */
};
/* Borrow the buffer (already containing initial text) and spec. Offsets are bytes. */
void ui_edit_init(struct ui_edit *, const struct ui_edit_spec *, char *text, size_t size, void *arg);
void ui_edit_reset(struct ui_edit *, const char *text);
/* Replace anchor..caret, accepting only complete allowed characters that fit. */
int ui_edit_replace(struct ui_edit *, const char *text);
int ui_edit_step(struct ui_edit *, const struct ui_input *);
void ui_edit_draw(struct ui_edit *, struct ui_rect, uint32_t fg, uint32_t bg,
                  uint32_t selected_fg, uint32_t selected_bg);
void ui_edit_wipe(struct ui_edit *);

typedef uint64_t ui_row_id; /* 0 = no stable ID */
enum ui_list_layout { UI_LIST_ROWS, UI_LIST_ROW_GRID };
enum ui_list_flags {
    UI_LIST_WRAP = 1u << 0, UI_LIST_KEEP_HEADING = 1u << 2,
    UI_LIST_WHEEL_SCROLL = 1u << 3,
};
struct ui_list {
    struct ui_rect area;
    enum ui_list_layout layout;
    unsigned flags;
    int count, selected, top; /* top is a physical row */
    int columns, row_height, wheel_rows, page_rows, hit_base;
    int (*height)(int item, void *);
    int (*heading_of)(int item, void *);
    ui_row_id (*id)(int item, void *);
    void (*draw)(int item, struct ui_rect, int selected, void *);
    void *arg;
    ui_row_id selected_id;
};
/* A key/click/wheel is handled even when it cannot move. Call visible after refresh. */
int ui_list_step(struct ui_list *, const struct ui_input *);
void ui_list_draw(struct ui_list *);
void ui_list_visible(struct ui_list *, int *first, int *last); /* [first,last), -1 if empty */
struct ui_rect ui_list_item_rect(const struct ui_list *, int item); /* clipped to area */

enum ui_command_projection { UI_CMD_MENU = 1, UI_CMD_TOOLBAR = 4, UI_CMD_HELP = 8 };
enum ui_command_state {
    UI_CMD_HIDDEN = 1, UI_CMD_DISABLED = 2, UI_CMD_CHECKED = 4, UI_CMD_RADIO = 8,
    UI_CMD_SUBMENU = 16,
};
struct ui_chord { int key, mods; };
struct ui_command_set;
struct ui_command {
    int id, action; /* domain ID; optional ACT_* binding from key-action.c */
    unsigned projections;
    const char *name, *shortcut, *description;
    const struct ui_chord *chords;
    size_t nchords;
    unsigned (*state)(int id, void *);
    const char *(*label)(int id, void *);
    const struct ui_command_set *submenu;
};
struct ui_command_set {
    const struct ui_command *commands;
    size_t count;
    int (*invoke)(int id, void *);
    void *arg;
};
const struct ui_command *ui_command_match(const struct ui_command_set *, int key, int mods, int list);
/* Zero if unavailable; otherwise returns the invocation callback's result. */
int ui_command_invoke(const struct ui_command_set *, int id);
int ui_command_menu(const struct ui_command_set *, int col, int row);
int ui_command_draw(const struct ui_command_set *, unsigned projection, struct ui_rect, int hit_base);
int ui_command_help(const struct ui_command_set *, const char *title);

enum ui_log_flags {
    UI_LOG_CR_REPLACE = 1, UI_LOG_CR_RECORD = 2, UI_LOG_FOLLOW_IF_AT_END = 4,
    UI_LOG_SANITIZE = 16, UI_LOG_KEEP_RAW_COPY = 32,
};
struct ui_log_spec {
    size_t tail_bytes, max_lines, max_line;
    unsigned flags;
    void (*on_record)(const char *record, void *);
    uint32_t (*color)(const char *line, void *);
};
struct ui_log {
    struct ui_log_spec spec;
    void *arg;
    char *lines, *raw, *pending, *display_pending, *joined;
    size_t first, count, used, top, view_rows;
    uintmax_t dev, ino;
    intmax_t file_size, mtime_sec, mtime_ns;
    int cached, cr;
};
/* Feed and fd operations return -1 on failure, 0 unchanged, 1 changed.
 * Descriptors are borrowed. tail uses pread up to tail_bytes
 * plus one boundary byte. */
int ui_log_init(struct ui_log *, const struct ui_log_spec *, void *arg);
void ui_log_reset(struct ui_log *);
int ui_log_tail_fd(struct ui_log *, int fd);
/* A missing path (or NULL/empty path) clears the log. Other errors return -1. */
int ui_log_tail_path(struct ui_log *l, const char *path);
int ui_log_feed(struct ui_log *, const char *bytes, size_t size);
const char *ui_log_text(struct ui_log *, int raw); /* borrowed until next read or update */
const char *ui_log_line(const struct ui_log *, size_t index, uint32_t *color);
void ui_log_dispose(struct ui_log *);

enum ui_kv_kind { UI_KV_VALUE, UI_KV_HEADING, UI_KV_NOTE };
struct ui_kv_row {
    const char *key, *value;
    int key_width, indent, right_pad;
    enum ui_kv_kind kind;
};
void ui_kv_draw(const struct ui_kv_row *row, struct ui_rect area, uint32_t fg,
                uint32_t bg, ui_pane_put_fn put);

enum { UI_PANE_WHEEL_OUTSIDE = 2 };
enum ui_pane_result { UI_PANE_IGNORED, UI_PANE_REDRAW, UI_PANE_BACK, UI_PANE_QUIT };
/* Caller owns the source and redraws other controls. Set put to capture text
 * for selection; NULL draws directly to the screen. */
struct ui_pane {
    struct ui_rect area;
    int top, nlines, hit; /* unique hit ID; -1 for no hit */
    unsigned flags;
    uint32_t fg, bg;
    struct ui_kv_row (*line)(int index, char *buf, size_t size, void *arg);
    void *arg;
    ui_pane_put_fn put;
    /* Optional fit-and-capture for plain rows; receives the full source text. */
    void (*put_fit)(int col, int row, const char *text, int width, int pad, uint32_t fg, uint32_t bg);
};
void ui_pane_draw(struct ui_pane *pane);
enum ui_pane_result ui_pane_key(struct ui_pane *pane, int key, int mods);

/* Hooks run with the caller's arg. Zero-initialize for blocking input. A custom
 * wait returns a normal key or 0 on a wakeup. */
struct ui_app;
struct ui_modal {
    int (*wait)(void *arg);
    void (*underlay)(void *arg); /* optional repaint before drawing the widget */
    int *quit_flag; /* set on quit; a nested modal setting it also exits this modal */
    struct ui_app *parent; /* fallback help and quit policy */
};

/* --- Single-line modal text prompt --- */
/* Shows a modal prompt screen (with bar_title when non-NULL) editing buf[size].
 * Returns 1 on Enter (confirmed), 0 on Esc/Cancel, UI_FORM_QUIT on Ctrl+Q/K_CLOSE. */
struct ui_prompt {
    const char *bar_title;   /* NULL: draw overlay box at bottom instead of clearing screen */
    const char *title;       /* heading/question */
    const char *hint;        /* optional dim helper line (NULL = none) */
    unsigned line_flags;     /* UI_LINE_* flags for the default editor */
    int select_all;          /* 1: initial text starts selected */
    void (*on_help)(void *arg);
    void *arg;
    struct ui_modal modal;
    const char *footer;     /* NULL = default hint */
    int (*validate)(const char *draft, void *arg); /* nonzero accepts Enter */
    const struct ui_edit_spec *edit;
    const char *subtitle; /* optional extra line before hint */
    int reveal_f2;        /* F2 reveals/hides password text; copy stays disabled */
    const char *notice;   /* optional live notice below the editor */
    int *quit_flag;       /* optional: set to 1 on UI_FORM_QUIT */
    int (*on_quit)(void *); /* optional: return 0 to keep the prompt open */
};

int ui_prompt_ask(const struct ui_prompt *base, const char *title, char *buf, size_t size,
                  unsigned extra_flags);

/* --- Modal button dialog / confirm --- */
enum ui_ask_flags { UI_ASK_OUTSIDE_CANCEL = 2, UI_ASK_CENTER = 4,
                    UI_ASK_MNEMONIC = 8 };
struct ui_buttons {
    const char *bar_title, *title, *text;
    const char *const *buttons;
    int n, def, cancel;
    void (*on_help)(void *arg);
    void *arg;
    struct ui_modal modal;
    const char *footer; /* NULL = default hint */
    /* NULL: legacy letter shortcuts and Enter/Space. Otherwise, only exact
     * typed keys (case-sensitive, no Ctrl/Alt/Super) and pointer buttons
     * choose; 0 disables a shortcut. */
    const int *keys; /* n entries */
    /* With keys: an explicit yes/no question. Its letters match in either
     * case and Enter answers def (No): only the Yes key or button confirms. */
    int yes_no;
    unsigned flags;
    int width;
};
int ui_ask_buttons_run(const struct ui_buttons *dialog);

struct ui_yes_spec {
    const char *bar_title, *title, *text, *footer;
    const char *yes_label, *no_label; /* NULL uses localized Y: yes / N: no */
    void (*on_help)(void *arg);
    void *arg;
    struct ui_modal modal;
    int *quit_flag; /* optional: set on UI_FORM_QUIT */
};
/* Only the Yes button or Y confirms. Returns 1 yes, 0 no, UI_FORM_QUIT quit. */
int ui_ask_yes_run(const struct ui_yes_spec *s);

/* --- Generic scrollable list picker (plain or live-filtered) --- */
enum ui_pick_flags {
    UI_PICK_WRAP_ARROWS = 1u << 0, /* other navigation clamps */
    UI_PICK_TAB_DOWN = 1u << 1,   /* both Tab and Shift+Tab advance */
    UI_PICK_BARE_OVERLAY = 1u << 2, /* the list occupies the whole overlay */
    UI_PICK_LIMIT_POINTER = 1u << 3, /* outside press cancels, outside wheel ignored */
};
struct ui_pick {
    const char *bar_title;
    const char *title;
    const char *subtitle;    /* optional dim line */
    const char *empty;       /* shown when 0 items match */
    const char *footer;      /* NULL = default hint */
    int count;               /* fixed item count (used when count_fn is NULL) */
    int (*count_fn)(void *arg); /* optional dynamic item count (re-queried each frame) */
    int initial;             /* initial item index, or -1 */
    int filterable;          /* 1: live substring filter input; 0: plain list */
    int show_back;           /* 1: draw Back button on bottom row */
    const char *(*label)(int i, char *buf, size_t size, void *arg);
    int (*match)(int i, const char *filter, void *arg);   /* NULL: str_find_ci(label, filter) */
    void (*on_help)(void *arg);
    /* Optional custom key handler. Return: 0 unhandled, 1 handled (redraw),
     * 2 handled & reload/rebuild list, -1 cancel, UI_FORM_QUIT quit. */
    int (*on_key)(int key, int mods, int sel_item, void *arg);
    void *arg;
    struct ui_modal modal;
    const int *current; /* index to mark independently of focus, or NULL */
    /* Optional group label; a heading is inserted when consecutive labels
     * differ. Returned strings must remain valid throughout drawing. */
    const char *(*group)(int item, void *arg);
    /* NULL draws the standard row/heading. item == -1 for a heading. */
    void (*draw_row)(int item, const char *label, int selected, int current,
                     struct ui_rect area, void *arg);
    int single_click; /* activate on first press instead of double click */
    int click_selected; /* activate when left-clicking the already-selected row */
    int wrap; /* wrap Up/Down movement between first and last rows */
    int compact_overlay; /* compact overlay chrome: 1-row title, tight list, 1-row footer */
    struct ui_rect bounds; /* non-zero cols/rows selects an overlay; negative values are right/bottom margins */
    struct ui_edit *query; /* optional caller-owned editor; implies filterable */
    ui_row_id (*id)(int item, void *arg);
    int (*on_event)(const struct ui_input *, int item, void *arg); /* on_key return contract, includes wake */
    unsigned flags; /* ui_pick_flags */
    int wheel_rows; /* positive lines per notch; 0 uses the list default */
    const char *const *strings; /* fixed labels, taking precedence over label */
    size_t string_stride; /* nonzero: strings is a flat array of fixed-size char rows */
};
/* Returns 1 with *chosen set on selection, 0 on cancel, UI_FORM_QUIT on Quit/Close. */
int ui_pick_run(const struct ui_pick *p, int *chosen);
/* Fixed items, preserving base's callbacks and arg other than count_fn/label.
 * Returns the zero-based index, -1 on cancel, or UI_FORM_QUIT on Quit/Close. */
int ui_pick_strings(const struct ui_pick *base, const char *title,
                    const char *const *items, int n, int initial);

/* --- Generic interactive form engine --- */
enum ui_field_kind {
    UI_FIELD_TEXT,      /* Enter opens a prompt editing text[text_size] */
    UI_FIELD_TOGGLE,    /* Left/Right/Enter/Space flips *ival (0/1) */
    UI_FIELD_INT,       /* Left/Right steps *ival by step in [min, max]; Enter types value */
    UI_FIELD_CHOICE,    /* Left/Right/Enter cycles *ival in [0, nchoices - 1] */
    UI_FIELD_ACTION,    /* Enter/Left/Right invokes on_act(idx, key, dir, arg) */
    UI_FIELD_STATIC,    /* read-only info line */
    UI_FIELD_SUBMIT,    /* [ Save ... ] action row calling on_submit(arg) */
};

enum ui_field_event {
    UI_FIELD_ENTER, UI_FIELD_ADJUST_LEFT, UI_FIELD_ADJUST_RIGHT, UI_FIELD_DELETE,
    UI_FIELD_SAVE, UI_FIELD_CANCEL,
};
enum ui_field_flags { UI_FIELD_READONLY = 1 };
struct ui_field;
struct ui_field_ops {
    int (*format)(const struct ui_field *, char *, size_t, void *);
    /* Return 0 to use the default, 1 handled, 2 save, -1 cancel, UI_FORM_QUIT quit. */
    int (*step)(struct ui_field *, enum ui_field_event, const struct ui_input *, void *);
    /* Optional text-edit validator; return 0 to reject and preserve the previous text. */
    int (*accept)(const struct ui_field *, const char *value, void *);
};
struct ui_field_spec {
    int id, group;
    enum ui_field_kind kind;
    unsigned modes, flags; /* zero modes = all; otherwise any bit in common */
    size_t offset, size; /* byte offset in draft; size of text or int field */
    const char *label, *hint, *prompt;
    const char *const *options;
    int noptions, min, max, step;
    const struct ui_edit_spec *edit;
    const struct ui_field_ops *ops;
    unsigned text_flags;
};

struct ui_field {
    const char *label;
    enum ui_field_kind kind;
    char *text;
    size_t text_size;
    unsigned text_flags;
    int *ival;
    int min, max, step;
    const char *const *choices;
    int nchoices;
    const char *unit;
    const char *empty_hint;
    const char *on_label;
    const char *off_label;
    int readonly;
    /* Optional custom formatter: writes full row text into buf[size]; returns a
     * theme_role (or 0 for default FG). */
    int (*format)(int idx, char *buf, size_t size, void *arg);
    /* Optional custom handler on Enter/Left/Right/key:
     * return 0 unhandled, 1 handled, 2 submit & close (return 1), -1 cancel (return 0). */
    int (*on_act)(int idx, int key, int dir, void *arg);
    int id; /* zero = position-based focus; nonzero unique, survives rebuild */
    const struct ui_field_spec *spec;
    void *spec_arg;
};
size_t ui_form_emit_fields(struct ui_field *out, size_t cap, const struct ui_field_spec *,
                           size_t count, void *draft, unsigned mode, void *arg);
int ui_field_step(struct ui_field *, enum ui_field_event, const struct ui_input *,
                  const struct ui_prompt *prompt);

struct ui_form {
    const char *bar_title;
    const char *info[3];     /* optional lines in header banner (NULL entries skipped) */
    const char *footer;      /* NULL = default hint */
    int label_width;         /* label column width in cells (0 = default 22) */
    int initial_sel;
    int show_back;
    char *notice;            /* optional caller notice buffer shown above footer */
    /* Either static fields[nfields] OR dynamic rebuild(out, max, arg) returning count: */
    struct ui_field *fields;
    int nfields;
    int (*rebuild)(struct ui_field *out, int max, void *arg);
    int (*on_submit)(void *arg); /* return 1 to accept and close, 0 to stay */
    /* Optional extra key handler (e.g. 'd', 'm', 'r', Delete):
     * return 0 unhandled, 1 handled, 2 submit & close (return 1), -1 cancel, UI_FORM_QUIT quit. */
    int (*on_key)(int key, int mods, int sel, void *arg);
    void (*on_help)(void *arg);
    void *arg;
    struct ui_modal modal;
    /* Stable ID (0 if no ID); original key (including Space/K_POINTER).
     * Same return contract as on_key; runs before the field default. */
    int (*on_action)(int id, int key, int mods, int dir, void *arg);
    int (*validate)(void *arg); /* nonzero allows submit; 0 stays with caller notice */
    int tab_nav; /* Tab/Shift+Tab move focus instead of going to on_key */
};

#define UI_FORM_MAX_FIELDS 128

/* Runs the interactive form. Returns 1 if saved/submitted, 0 on cancel, UI_FORM_QUIT on Quit/Close. */
int ui_form_run(const struct ui_form *f);

/* --- Scrollable, copyable text viewer (uses textsel) --- */
/* Full-screen viewer for multi-line text with copy_text (optional, Ctrl+C / Copy button).
 * Returns 0 on Esc/Back, UI_FORM_QUIT on Quit/Close. */
int ui_text_view(const char *bar_title, const char *title, const char *text,
                 const char *copy_text, void (*on_help)(void *arg), void *arg);

/* --- Unit-agnostic scrollbar geometry and drag state (ui.c) --- */
struct ui_scrollbar_geom {
    int track_start, track_len;
    int thumb_start, thumb_len;
    int max; /* max scroll offset (0 when content fits) */
};
struct ui_scrollbar_drag {
    int active;
    int offset; /* pointer coord - thumb_start captured at drag start */
};
struct ui_scrollbar_geom ui_scrollbar_layout(int track_start, int track_len,
                                             int visible, int total, int pos, int min_thumb);
int ui_scrollbar_pos_at(const struct ui_scrollbar_geom *g, int coord, int offset);
int ui_scrollbar_drag_begin(struct ui_scrollbar_drag *d, const struct ui_scrollbar_geom *g,
                            int coord, int pos);
int ui_scrollbar_drag_move(const struct ui_scrollbar_drag *d, const struct ui_scrollbar_geom *g,
                           int coord);

/* --- Interactive AUR dependency provider picker (ui-form.c) --- */
/* Shared by installer and packages. focus_idx >= 0 jumps straight into options
 * for list->items[focus_idx]; focus_idx < 0 opens options directly when
 * list->count == 1 or a selectable overview list when list->count > 1.
 * save(cap, pkg, err, err_size, arg) persists one choice (0 on success).
 * Returns 1 chosen/all resolved, 0 cancelled, -1 save error, UI_FORM_QUIT quit. */
struct ui_aur_prov_pick {
    const char *bar_title;
    struct aur_prov_list *list;
    int focus_idx;
    int (*save)(const char *cap, const char *pkg, char *err, size_t err_size, void *arg);
    void (*refresh)(void *arg);
    void (*on_help)(void *arg);
    void *arg;
    struct ui_modal modal;
};
/* Selectable pause banner, with caller-specific copy and resume instructions.
 * A positive key_width selects the key list; otherwise providers are shown. */
struct ui_aur_pause {
    const struct aur_key *keys;
    int nkeys;
    const struct aur_prov_list *providers;
    const char *heading, *intro, *after, *ready, *more;
    const char *command;
    int selected, hit_base, key_width, reserve;
    int elaborate_keys;
};
/* A zero-height area measures; a report stream serializes the key banner. */
int ui_aur_pause_draw(const struct ui_aur_pause *pause, struct ui_rect area, uint32_t bg, FILE *report);
/* Return an owned provider command or a copy of the active key command/fallback. */
char *ui_aur_pause_copy_text(const struct aur_prov_list *providers, const char *tool,
                            const char *key_command, const char *fallback);

/* Zero initialize; reusable until reset, which also releases the key list. */
struct ui_aur_pause_state {
    struct aur_key *keys;
    int nkeys, key_cap, key_error;
    struct aur_prov_list providers;
};
enum { UI_AUR_PAUSE_KEYS = 1, UI_AUR_PAUSE_PROVIDERS = 2 };
void ui_aur_pause_reset(struct ui_aur_pause_state *state);
int ui_aur_pause_feed_line(struct ui_aur_pause_state *state, const char *line, unsigned want);
int ui_aur_pause_scan_file(struct ui_aur_pause_state *state, const char *path, const char *providers_path, unsigned want);
int ui_aur_pause_pick_providers_notice(const struct ui_aur_prov_pick *spec, struct ui_notice *notice, const char *saved);

#endif
