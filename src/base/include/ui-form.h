/* Generic UI widgets shared by framebuffer and window programs (base/ui-form.c):
 * toasts, single-line text prompts, button dialogs, filtered/plain list pickers,
 * interactive forms, and scrollable copyable text viewers. */
#ifndef LOCACHY_UI_FORM_H
#define LOCACHY_UI_FORM_H

#include <stddef.h>
#include <stdint.h>

#include "base.h"

/* Returned by modal UI loops when the window closes (K_CLOSE, kept) or Ctrl+Q. */
#define UI_FORM_QUIT (-2)

/* --- Status toast --- */
struct ui_toast {
    char text[256];
    double until;
};

void ui_toast_set(struct ui_toast *t, const char *msg, double seconds);
void ui_toast_clear(struct ui_toast *t);
int ui_toast_active(const struct ui_toast *t);
int ui_toast_timeout_ms(const struct ui_toast *t, int max_ms);
void ui_toast_draw(const struct ui_toast *t, int row);

/* --- Single-line modal text prompt --- */
/* Shows a modal prompt screen (with bar_title when non-NULL) editing buf[size].
 * Returns 1 on Enter (confirmed), 0 on Esc/Cancel, UI_FORM_QUIT on Ctrl+Q/K_CLOSE. */
struct ui_prompt {
    const char *bar_title;   /* NULL: draw overlay box at bottom instead of clearing screen */
    const char *title;       /* heading/question */
    const char *hint;        /* optional dim helper line (NULL = none) */
    unsigned line_flags;     /* UI_LINE_* flags passed to ui_line_edit_key */
    int select_all;          /* 1: initial text starts selected */
    void (*on_help)(void *arg);
    void *arg;
};

int ui_prompt_line(const struct ui_prompt *p, char *buf, size_t size);

/* --- Modal button dialog / confirm --- */
/* Shows title + text (newlines split into lines) + n buttons.
 * Returns chosen button index [0..n-1], -1 on Esc/Cancel, UI_FORM_QUIT on Quit/Close. */
int ui_ask_buttons(const char *bar_title, const char *title, const char *text,
                   const char *const *buttons, int n, int def, int cancel,
                   void (*on_help)(void *arg), void *arg);

/* Convenience yes/no confirmation. Returns 1 for yes, 0 for no/cancel, UI_FORM_QUIT on Quit. */
int ui_confirm(const char *bar_title, const char *title, const char *text,
               const char *yes_label, const char *no_label);

/* --- Generic scrollable list picker (plain or live-filtered) --- */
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
    int (*is_current)(int i, void *arg);                  /* optional "   (now)" marker */
    void (*on_help)(void *arg);
    /* Optional custom key handler. Return: 0 unhandled, 1 handled (redraw),
     * 2 handled & reload/rebuild list, -1 cancel, UI_FORM_QUIT quit. */
    int (*on_key)(int key, int mods, int sel_item, void *arg);
    void *arg;
};

/* Returns 1 with *chosen set on selection, 0 on cancel, UI_FORM_QUIT on Quit/Close. */
int ui_pick_run(const struct ui_pick *p, int *chosen);

/* --- Generic interactive form engine --- */
enum ui_field_kind {
    UI_FIELD_TEXT,      /* Enter edits text[text_size] via ui_prompt_line */
    UI_FIELD_TOGGLE,    /* Left/Right/Enter/Space flips *ival (0/1) */
    UI_FIELD_INT,       /* Left/Right steps *ival by step in [min, max]; Enter types value */
    UI_FIELD_CHOICE,    /* Left/Right/Enter cycles *ival in [0, nchoices - 1] */
    UI_FIELD_ACTION,    /* Enter/Left/Right invokes on_act(idx, key, dir, arg) */
    UI_FIELD_STATIC,    /* read-only info line */
    UI_FIELD_SUBMIT,    /* [ Save ... ] action row calling on_submit(arg) */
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
};

struct ui_form {
    const char *bar_title;
    const char *info[3];     /* optional lines in header banner (NULL entries skipped) */
    const char *footer;      /* NULL = default hint */
    int label_width;         /* label column width in cells (0 = default 22) */
    int initial_sel;
    int show_back;
    char *notice;            /* optional caller notice buffer shown above footer */
    size_t notice_size;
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
};

#define UI_FORM_MAX_FIELDS 128

/* Runs the interactive form. Returns 1 if saved/submitted, 0 on cancel, UI_FORM_QUIT on Quit/Close. */
int ui_form_run(const struct ui_form *f);

/* --- Scrollable, copyable text viewer (uses textsel) --- */
/* Full-screen viewer for multi-line text with copy_text (optional, Ctrl+C / Copy button).
 * Returns 0 on Esc/Back, UI_FORM_QUIT on Quit/Close. */
int ui_text_view(const char *bar_title, const char *title, const char *text,
                 const char *copy_text, void (*on_help)(void *arg), void *arg);

#endif
