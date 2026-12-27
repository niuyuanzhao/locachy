/* Generic UI widgets shared by framebuffer and window programs (ui-form.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "config.h"
#include "textsel.h"
#include "ui-app.h"
#include "wayland-backend.h"

#define HIT_BACK (-100)
#define HIT_COPY (-101)
#define HIT_BTN_BASE 10000

static uint32_t ui_c(enum theme_role r)
{
    static const uint32_t legacy[THEME_ROLE_COUNT] = {
        [THEME_BG] = 0x101820, [THEME_FG] = 0xD0D0D0, [THEME_DIM] = 0x8090A0,
        [THEME_PANEL] = 0x203048, [THEME_SELECTION] = 0x203448,
        [THEME_ACCENT] = 0x80C0FF, [THEME_ON_ACCENT] = 0x101820, [THEME_ACCENT_TEXT] = 0x80C0FF,
        [THEME_ERROR] = 0xFF9090, [THEME_WARNING] = 0xE0C060,
    };
    return (unsigned)r < THEME_ROLE_COUNT ? theme_rgb(r, legacy[r]) : legacy[THEME_FG];
}

void ui_repeat_clear(struct ui_repeat *st) { free(st->id); free(st->snap); *st = (struct ui_repeat){0}; }

int ui_confirm_repeat(struct ui_repeat *st, int action, const char *id, const char *snap)
{
    int same = id && st->id && action == st->action && strcmp(id, st->id) == 0 &&
               (snap && st->snap ? strcmp(snap, st->snap) == 0 : snap == st->snap);
    if (same || !id) { ui_repeat_clear(st); return same ? 1 : -1; }
    struct ui_repeat next = { strdup(id), snap ? strdup(snap) : NULL, action };
    int ok = next.id && (!snap || next.snap);
    ui_repeat_clear(st);
    if (!ok) { ui_repeat_clear(&next); return -1; }
    *st = next;
    return 0;
}

enum { MODAL_AGAIN = INT_MIN };
struct modal_ops {
    int (*frame)(void *st, const struct ui_input *in); /* NULL draws; otherwise process input */
    struct ui_modal modal;
    void *arg;
    void (*help)(void *arg);
    int (*quit)(void *arg);
    int list, see_idle, text_mode, cursor, cancel;
};

static int modal_help(const struct ui_modal *m, void (*help)(void *), void *arg)
{
    if (help) { help(arg); return MODAL_AGAIN; }
    struct ui_app *parent = m->parent;
    if (!parent || (!parent->on_help && !parent->help.lines)) return 0;
    if (parent->on_help) parent->on_help(parent->arg);
    else if (ui_help(_(parent->help.title), parent->help.lines) == ACT_QUIT &&
             (!parent->on_quit || parent->on_quit(parent->arg))) return UI_FORM_QUIT;
    return MODAL_AGAIN;
}

/* Nested widgets restore the caller's text input mode on return. */
static int modal_run(const struct modal_ops *ops, void *st)
{
    const struct ui_modal *m = &ops->modal;
    struct ui_app *parent = m->parent;
    int mode = ops->text_mode, previous = wl_backend_text_input_mode ? wl_backend_text_input_mode() : 0;
    if (mode >= 0 && wl_backend_text_input) wl_backend_text_input(mode != 0, mode == 2);
    int result = ops->cancel;
    screen_cursor(ops->cursor);
    for (;;) {
        if (m->quit_flag && *m->quit_flag) { result = UI_FORM_QUIT; break; }
        if (ops->frame(st, NULL) != MODAL_AGAIN) break;
        screen_flush();
        int key = m->wait ? m->wait(ops->arg) : key_get();
        if (m->quit_flag && *m->quit_flag) { result = UI_FORM_QUIT; break; }
        struct ui_input in = ui_input_decode(key, keys_modifiers(), ops->list);
        if (in.action == ACT_QUIT) {
            int (*quit)(void *) = ops->quit ? ops->quit : parent ? parent->on_quit : NULL;
            if (!quit || quit(ops->quit ? ops->arg : parent->arg)) { result = UI_FORM_QUIT; break; }
            if (key == K_CLOSE) key_close_kept();
            continue;
        }
        if (!ops->see_idle && (!key || key == K_REPAINT || key == K_SHOWN)) continue;
        int r = in.action == ACT_HELP && !ops->see_idle ? modal_help(m, ops->help, ops->arg) : 0;
        if (!r) r = ops->frame(st, &in);
        if (m->quit_flag && *m->quit_flag) { result = UI_FORM_QUIT; break; }
        if (r != MODAL_AGAIN) { result = r; break; }
    }
    if (mode >= 0 && wl_backend_text_input) wl_backend_text_input(previous != 0, previous == 2);
    if (ops->cursor != CURSOR_ARROW) screen_cursor(CURSOR_ARROW);
    if (result == UI_FORM_QUIT && m->quit_flag) *m->quit_flag = 1;
    return result;
}

static struct ui_rect modal_canvas(const struct ui_modal *m, void *arg, const char *bar, uint32_t bg, int clear)
{
    if (m && m->underlay) m->underlay(arg);
    struct ui_rect area = { 0, 0, screen_cols(), screen_rows() };
    if (clear) {
        screen_fill(0, 0, area.cols, area.rows, bg);
        if (bar) screen_bar(bar, NULL);
        ui_hits_clear();
    }
    return area;
}

/* --- Single-line modal text prompt --- */

struct prompt_state { const struct ui_prompt *prompt; struct ui_edit *edit; };

static int prompt_frame(void *st, const struct ui_input *input)
{
    const struct prompt_state *s = st;
    const struct ui_prompt *p = s->prompt;
    struct ui_edit *edit = s->edit;
    if (!input) {
        uint32_t bg = p->bar_title ? ui_c(THEME_BG) : ui_c(THEME_PANEL), dim = ui_c(THEME_DIM), at = ui_c(THEME_ACCENT_TEXT);
        struct ui_rect canvas = modal_canvas(&p->modal, p->arg, p->bar_title, bg, p->bar_title != NULL);
        int cols = canvas.cols, rows = canvas.rows, top = 3, box_h = rows, edit_rows = 1;
        int subtitles = !!p->subtitle + !!p->hint;
        if (edit->spec->flags & UI_EDIT_SHIFT_ENTER)
            edit_rows = rows > 10 ? (rows - 6) / 2 : 1;
        if (!p->bar_title) {
            box_h = 3 + subtitles + edit_rows + !!p->notice;
            top = rows > box_h ? rows - box_h : 0;
            screen_fill(0, top, cols, box_h, bg);
            ui_hits_clear();
        }
        if (p->title) screen_text(2, top, p->title, at, bg);
        if (p->subtitle) screen_text(2, top + 1, p->subtitle, dim, bg);
        if (p->hint) screen_text(2, top + 1 + !!p->subtitle, p->hint, dim, bg);
        int edit_row = top + 2 + (p->bar_title ? subtitles : !!(p->subtitle && p->hint));
        int avail = cols > 6 ? cols - 6 : 1;
        screen_fill(2, edit_row, avail + 2, edit_rows, ui_c(THEME_SELECTION));
        ui_edit_draw(edit, (struct ui_rect){ 3, edit_row, avail, edit_rows }, ui_c(THEME_FG), ui_c(THEME_SELECTION), ui_c(THEME_ON_ACCENT), ui_c(THEME_ACCENT));
        int foot = p->bar_title ? rows - 2 : top + box_h - 1;
        if (p->notice) {
            if (p->notice[0] && foot >= edit_row + edit_rows) screen_text(2, foot, p->notice, at, bg);
            foot--;
        }
        if (foot >= edit_row + edit_rows && foot < rows)
            screen_text(2, foot, p->footer ? p->footer : _("Enter: confirm   Esc: cancel"), dim, bg);
        return MODAL_AGAIN;
    }
    struct ui_input in = *input;
    int key = in.key, mods = in.mods;
    if (in.action == ACT_CANCEL) return 0;
    if (p->reveal_f2 && (edit->spec->flags & UI_EDIT_PASSWORD) && key == K_F1 + 1) { edit->reveal = !edit->reveal; return MODAL_AGAIN; }
    if (!p->edit) {
        /* Default prompts select all with Ctrl+A and accept raw readline controls. */
        if (in.action == ACT_SELECT_ALL) in.key = K_ACT_SELECT_ALL;
        if (key == 4 || key == 5 || key == 11 || key == 21) in.mods |= KEYS_CTRL;
    }
    if ((p->edit || key != '\n') && ui_edit_step(edit, &in)) return MODAL_AGAIN;
    if (key == '\n' && !((edit->spec->flags & UI_EDIT_SHIFT_ENTER) && (mods & KEYS_SHIFT))) {
        if (p->validate && !p->validate(edit->text, p->arg)) return MODAL_AGAIN;
        return 1;
    }
    return MODAL_AGAIN;
}

/* Field editors may have their own callback arg, separate from the modal. */
static int prompt_edit(const struct ui_prompt *p, char *buf, size_t size, void *edit_arg,
                       struct ui_field *field)
{
    if (!p || !buf || size < 2) return 0;
    char stack[1024];
    size_t cap = p->edit || size < sizeof stack ? size : sizeof stack;
    char *work = cap <= sizeof stack ? stack : malloc(cap);
    if (!work) return 0;
    snprintf(work, cap, "%s", buf);
    struct ui_edit_spec spec = p->edit ? *p->edit : (struct ui_edit_spec){
        .flags = UI_EDIT_RANGE | UI_EDIT_READLINE | UI_EDIT_PASTE | UI_EDIT_PRIMARY_PASTE |
                 UI_EDIT_PATH_BYTES | (p->line_flags & UI_EDIT_NO_QUOTE) |
                 ((p->line_flags & UI_LINE_SLASH_WORD) ? UI_EDIT_PATH_WORD : 0),
    };
    if (p->line_flags & UI_LINE_HIDDEN) spec.flags |= UI_EDIT_PASSWORD;
    struct ui_edit edit;
    ui_edit_init(&edit, &spec, work, cap, edit_arg);
    if (p->select_all) edit.anchor = 0;
    struct ui_modal modal = p->modal;
    if (!modal.quit_flag) modal.quit_flag = p->quit_flag;
    int result = modal_run(&(struct modal_ops){ .frame = prompt_frame,
        .modal = modal, .arg = p->arg, .help = p->on_help, .quit = p->on_quit,
        .text_mode = 1 + !!(spec.flags & UI_EDIT_PASSWORD), .cursor = CURSOR_TEXT,
    }, &(struct prompt_state){ p, &edit });
    if (result == 1 && (!field || field->spec->ops->accept(field, work, field->spec_arg)))
        snprintf(buf, size, "%s", work);
    if (spec.flags & UI_EDIT_PASSWORD) ui_edit_wipe(&edit);
    if (work != stack) free(work);
    if (result == UI_FORM_QUIT && p->quit_flag) *p->quit_flag = 1;
    return result;
}

int ui_prompt_ask(const struct ui_prompt *base, const char *title, char *buf, size_t size,
                  unsigned extra_flags)
{
    struct ui_prompt p = base ? *base : (struct ui_prompt){0};
    p.title = title;
    p.line_flags |= extra_flags;
    return prompt_edit(&p, buf, size, p.arg, NULL);
}

/* --- Modal button dialog / confirm --- */

static size_t button_line(const char *text, int cols, int legacy, size_t *advance)
{
    if (!legacy) return ui_wrap_cut(text, cols, 511, advance);
    size_t len = strcspn(text, "\n");
    *advance = len + (text[len] == '\n');
    return len > 511 ? 511 : len;
}

struct buttons_state {
    const struct ui_buttons *dialog;
    struct ui_rect box;
    int sel, safe, bottom, output;
};

static int buttons_frame(void *st, const struct ui_input *input)
{
    struct buttons_state *s = st;
    const struct ui_buttons *d = s->dialog;
    const char *const *buttons = d->buttons;
    int n = d->n;
    if (!input) {
        const char *bar_title = d->bar_title, *title = d->title, *text = d->text;
        int center = d->flags & UI_ASK_CENTER, legacy = d->flags == 0 && !d->width, top = 2;
        uint32_t bg = bar_title && !center ? ui_c(THEME_BG) : ui_c(THEME_PANEL), fg = ui_c(THEME_FG);
        struct ui_rect box = modal_canvas(&d->modal, d->arg, bar_title, bg, bar_title && !center);
        int cols = box.cols, rows = box.rows;
        if (!(bar_title && !center)) {
            if (center) {
                box.cols = base_clamp(d->width > 0 ? d->width : 64, 1, cols > 2 ? cols - 2 : 1);
                box.col = (cols - box.cols) / 2;
            }
            int nlines = legacy && (!text || !*text);
            for (const char *p = text; p && *p && nlines < rows; nlines++) {
                size_t next;
                button_line(p, box.cols - 4, legacy, &next);
                p += next;
                if (legacy && !*p && p[-1] == '\n') nlines++;
            }
            box.rows = base_clamp(nlines + (legacy ? 6 : 8), 1, rows > 2 ? rows - 2 : 1);
            box.row = (rows - box.rows) / 2;
            top = box.row + 1;
            screen_fill(box.col, box.row, box.cols, box.rows, bg);
            ui_hits_clear();
        }
        int bottom = legacy ? rows : box.row + box.rows;
        if (title) ui_draw_fit(box.col + 2, top++, title, box.cols - 4, 0, ui_c(THEME_ACCENT_TEXT), bg);
        top++;
        for (const char *p = text; p && *p && top < bottom - (legacy ? 3 : 4);) {
            char line[512];
            size_t next, len = button_line(p, box.cols - 4, legacy, &next);
            memcpy(line, p, len);
            line[len] = '\0';
            if (legacy) ui_draw_fit(box.col + 2, top++, line, cols > 4 ? cols - 4 : 1, 0, fg, bg);
            else screen_text(box.col + 2, top++, line, fg, bg);
            p += next;
        }
        if (++top > bottom - 2) top = bottom - 2;
        for (int i = 0, x = box.col + 2; i < n; i++) {
            char name[256];
            const char *label = buttons[i];
            if (d->flags & UI_ASK_MNEMONIC) { ui_label_mnemonic(label, name, sizeof name); label = name; }
            int bw = ui_cells(label) + 4;
            if (x + bw > box.col + box.cols) break;
            uint32_t bfg = i == s->sel ? ui_c(THEME_ON_ACCENT) : fg, bbg = i == s->sel ? ui_c(THEME_ACCENT) : ui_c(THEME_SELECTION);
            char button[260];
            snprintf(button, sizeof button, "[ %s ]", label);
            screen_text(x, top, button, bfg, bbg);
            ui_hit(x, top, bw, 1, HIT_BTN_BASE + i);
            x += bw + 1;
        }
        if (top + 2 < bottom)
            ui_draw_fit(box.col + 2, top + 2, d->footer ? d->footer : d->keys ? _("Esc: cancel") :
                    _("Left/Right: choose   Enter: confirm   Esc: cancel"), box.cols - 4, 0, ui_c(THEME_DIM), bg);
        s->box = box;
        s->bottom = bottom;
        return MODAL_AGAIN;
    }
    struct ui_input in = *input;
    struct ui_rect box = s->box;
    int bottom = s->bottom;
    int key = in.key, mods = in.mods;
    struct ui_pointer ptr = in.pointer;
    if (ptr.action == ACT_CANCEL) return d->cancel >= 0 ? d->cancel : -1;
    const struct pointer_event *e = ptr.event;
    if ((d->flags & UI_ASK_OUTSIDE_CANCEL) && e && !e->cancelled && e->button && e->pressed &&
        (e->output != s->output || e->col < box.col || e->col >= box.col + box.cols ||
         e->row < box.row || e->row >= bottom)) return s->safe;
    /* Only a fresh single click answers: the second press of a double
     * click that opened the dialog may land on a button drawn under it. */
    if (in.pointer_kind == UI_POINTER_CLICK && e && e->clicks <= 1 &&
        ptr.hit >= HIT_BTN_BASE && ptr.hit - HIT_BTN_BASE < n)
        return ptr.hit - HIT_BTN_BASE;
    if (!d->keys) {
        if (key == K_LEFT || ptr.action == ACT_PREV_FIELD) { s->sel = (s->sel + n - 1) % n; return MODAL_AGAIN; }
        if (key == K_RIGHT || ptr.action == ACT_NEXT_FIELD) { s->sel = (s->sel + 1) % n; return MODAL_AGAIN; }
        if (key == '\n' || key == ' ') return s->sel;
    }
    int literal = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR));
    if (literal && d->keys && d->yes_no && key == '\n') return d->def;
    if (key == K_POINTER || (!literal && (d->keys || (d->flags & UI_ASK_MNEMONIC)))) return MODAL_AGAIN;
    for (int i = 0; i < n; i++) {
        int mnemonic = d->keys ? d->keys[i] : d->flags & UI_ASK_MNEMONIC ?
                       ui_label_mnemonic(buttons[i], NULL, 0) :
                       key >= 'A' && key <= 'z' ? tolower((unsigned char)buttons[i][0]) : 0;
        if (mnemonic && mnemonic == key) return i;
        if (mnemonic > 0 && mnemonic < 0x80 && key > 0 && key < 0x80 &&
            (!d->keys || d->yes_no) && tolower(mnemonic) == tolower(key)) return i;
    }
    return MODAL_AGAIN;
}

int ui_ask_buttons_run(const struct ui_buttons *d)
{
    if (!d || !d->buttons || d->n <= 0) return -1;
    return modal_run(&(struct modal_ops){ .frame = buttons_frame,
        .modal = d->modal, .arg = d->arg, .help = d->on_help,
        .cancel = -1, .text_mode = -1, .cursor = CURSOR_ARROW,
    }, &(struct buttons_state){ .dialog = d, .sel = d->def >= 0 && d->def < d->n ? d->def : 0,
        .safe = d->cancel >= 0 && d->cancel < d->n ? d->cancel : -1,
        .output = screen_is_extended() ? screen_output_current() : 0,
    });
}

int ui_ask_yes_run(const struct ui_yes_spec *s)
{
    if (!s) return 0;
    const char *buttons[] = { s->yes_label ? s->yes_label : _("Y: yes"),
                              s->no_label ? s->no_label : _("N: no") };
    static const int keys[] = { 'y', 'n' };
    int choice = ui_ask_buttons_run(&(struct ui_buttons){
        .bar_title = s->bar_title, .title = s->title, .text = s->text, .footer = s->footer,
        .buttons = buttons, .n = 2, .def = 1, .cancel = 1, .keys = keys, .yes_no = 1,
        .on_help = s->on_help, .arg = s->arg, .modal = s->modal,
    });
    if (choice != UI_FORM_QUIT) return choice == 0;
    if (s->quit_flag) *s->quit_flag = 1;
    return UI_FORM_QUIT;
}

/* --- Generic scrollable list picker --- */

struct ui_pick_row { int item; const char *heading; ui_row_id id; };
struct ui_pick_state {
    const struct ui_pick *pick;
    int *chosen;
    struct ui_list list;
    struct ui_rect box;
    int bare;
    struct ui_pick_row *items;
    int capacity, initialized;
    char filter[128];
};

static const char *pick_label(const struct ui_pick_state *s, int i, char *buf, size_t size)
{
    const struct ui_pick *p = s->pick;
    return s->pick->strings ? s->pick->strings[i] : p->label(i, buf, size, p->arg);
}

static int pick_heading(int i, void *arg) { return ((struct ui_pick_state *)arg)->items[i].item < 0; }
static ui_row_id pick_id(int i, void *arg) { return ((struct ui_pick_state *)arg)->items[i].id; }

static void pick_draw_row(int i, struct ui_rect area, int selected, void *arg)
{
    const struct ui_pick_state *s = arg;
    const struct ui_pick *p = s->pick;
    const struct ui_pick_row *row = &s->items[i];
    uint32_t bg = selected ? ui_c(THEME_ACCENT) : ui_c(THEME_BG), fg = selected ? ui_c(THEME_ON_ACCENT) : ui_c(THEME_FG);
    if (row->heading) {
        if (p->draw_row) p->draw_row(-1, row->heading, 0, 0, area, p->arg);
        else ui_draw_fit(area.col + 2, area.row, row->heading, area.cols - 2, 0, ui_c(THEME_ACCENT_TEXT), bg);
        return;
    }
    char buf[256];
    const char *label = pick_label(s, row->item, buf, sizeof buf);
    int current = p->current && *p->current == row->item;
    screen_fill(area.col, area.row, area.cols, 1, bg);
    if (p->draw_row) p->draw_row(row->item, label ? label : "", selected, current, area, p->arg);
    else {
        char line[512];
        if (!s->bare && current) {
            snprintf(line, sizeof line, "%s%s", label ? label : "", _("   (now)"));
            label = line;
        }
        ui_draw_fit(area.col + (s->bare ? 1 : 4), area.row, label,
                    s->bare ? area.cols - 2 : area.cols > 6 ? area.cols - 6 : 1, 0, fg, bg);
    }
}

static int pick_frame(void *state, const struct ui_input *in)
{
    struct ui_pick_state *s = state;
    const struct ui_pick *p = s->pick;
    if (!in) {
        modal_canvas(&p->modal, p->arg, NULL, 0, 0);
        int total = p->count_fn ? p->count_fn(p->arg) : p->count;
        if (total < 0) total = 0;
        if ((total > 0 && !p->label && !s->pick->strings) ||
            !base_grow(&s->items, &s->capacity, (size_t)total * 2, sizeof *s->items)) return 0;
        const char *filter = p->query ? p->query->text : s->filter, *previous = NULL;
        int filtered = p->filterable || p->query, n = 0, ordinal = 0, old = 0;
        if (s->initialized && !p->id && s->list.selected > 0)
            for (int i = 0; i < s->list.selected && i < s->list.count; i++) old += s->items[i].item >= 0;
        for (int i = 0; i < total; i++) {
            char buf[256];
            if (filtered && *filter && !(p->match ? p->match(i, filter, p->arg) :
                str_find_ci(pick_label(s, i, buf, sizeof buf), filter) != NULL)) continue;
            const char *group = p->group ? p->group(i, p->arg) : NULL;
            if (group && (!previous || strcmp(group, previous))) s->items[n++] = (struct ui_pick_row){ -1, group, 0 };
            if ((!s->initialized && p->initial == i) ||
                (s->initialized && !p->id && ordinal <= old)) s->list.selected = n;
            s->items[n++] = (struct ui_pick_row){ i, NULL, p->id ? p->id(i, p->arg) : (ui_row_id)i + 1 };
            previous = group;
            ordinal++;
        }
        s->initialized = 1;
        struct ui_rect box = p->bounds;
        int cols = screen_cols(), rows = screen_rows(), overlay = box.cols != 0 && box.rows != 0;
        if (!overlay) box = (struct ui_rect){ 0, 0, cols, rows };
        else {
            if (box.cols < 0) box.cols = cols - box.col + box.cols;
            if (box.rows < 0) box.rows = rows - box.row + box.rows;
            if (box.cols < 1 || box.rows < 1) return 0;
            box.col = base_clamp(box.col, 0, cols > 0 ? cols - 1 : 0);
            box.row = base_clamp(box.row, 0, rows > 0 ? rows - 1 : 0);
            if (box.cols > cols - box.col) box.cols = cols - box.col;
            if (box.rows > rows - box.row) box.rows = rows - box.row;
        }
        s->box = box;
        int bare = s->bare = overlay && (p->flags & UI_PICK_BARE_OVERLAY);
        int compact = overlay && p->compact_overlay;
        int list_y = box.row + (bare ? 0 : (compact ? 1 : 3) + !!p->subtitle + filtered);
        int foot = box.row + box.rows - (bare ? 0 : compact ? 1 : p->show_back ? 3 : 2);
        int height = foot > list_y ? foot - list_y : !overlay;
        s->list.area = (struct ui_rect){ box.col, list_y, box.cols, height };
        s->list.count = n;
        s->list.heading_of = pick_heading;
        s->list.id = p->id ? pick_id : NULL;
        s->list.flags = UI_LIST_KEEP_HEADING | (p->wrap ? UI_LIST_WRAP : 0);
        s->list.wheel_rows = p->wheel_rows;
        s->list.arg = s;
        s->list.draw = pick_draw_row;
        uint32_t bg = ui_c(THEME_BG), fg = ui_c(THEME_FG), dim = ui_c(THEME_DIM);
        screen_fill(box.col, box.row, box.cols, box.rows, bg);
        if (!overlay && p->bar_title) screen_bar(p->bar_title, NULL);
        ui_hits_clear();
        int y = box.row + (compact ? 0 : 2);
        if (!bare) {
            if (p->title) ui_draw_fit(box.col + 2, y++, p->title, box.cols - 2, 0, ui_c(THEME_ACCENT_TEXT), bg);
            if (p->subtitle) ui_draw_fit(box.col + 2, y++, p->subtitle, box.cols - 2, 0, dim, bg);
            if (p->query) ui_edit_draw(p->query, (struct ui_rect){ box.col + 2, y, box.cols - 4, 1 },
                                      fg, ui_c(THEME_SELECTION), ui_c(THEME_ON_ACCENT), ui_c(THEME_ACCENT));
            else if (filtered) {
                char fl[160];
                snprintf(fl, sizeof fl, _("Filter: %s_"), filter);
                ui_draw_fit(box.col + 2, y, fl, box.cols - 2, 0, fg, bg);
            }
        }
        if (!n && height) ui_draw_fit(box.col + 4, list_y, p->empty ? p->empty : _("Nothing matches."), box.cols - 4, 0, dim, bg);
        ui_list_draw(&s->list);
        if (!bare && foot > list_y) ui_draw_fit(box.col + 2, foot, p->footer ? p->footer :
                  _("Up/Down: move   Enter: choose   Esc: back"), box.cols - 2, 0, dim, bg);
        if (!bare && p->show_back && box.rows > 2 && ui_cells(_("Back")) + 4 <= box.cols)
            ui_button(box.col + 2, box.row + box.rows - 2, _("Back"), HIT_BACK);
        return MODAL_AGAIN;
    }
    int selected = s->list.selected, key = in->key, action = in->action;
    int item = selected >= 0 && selected < s->list.count ? s->items[selected].item : -1;
    const struct pointer_event *e = in->pointer.event;
    if ((p->flags & UI_PICK_LIMIT_POINTER) && e &&
        (e->col < s->box.col || e->col >= s->box.col + s->box.cols ||
         e->row < s->box.row || e->row >= s->box.row + s->box.rows)) {
        if (e->button && e->pressed && !e->cancelled) return 0;
        if (in->pointer_kind == UI_POINTER_SCROLL) return MODAL_AGAIN;
    }
    int r = p->on_event ? p->on_event(in, item, p->arg) : 0;
    if (r) return r == UI_FORM_QUIT ? r : r < 0 ? 0 : MODAL_AGAIN;
    if (!key || key == K_REPAINT || key == K_SHOWN) return MODAL_AGAIN;
    int click = in->pointer_kind == UI_POINTER_CLICK || in->pointer_kind == UI_POINTER_DOUBLE;
    if (action == ACT_CANCEL || (click && p->show_back && in->pointer.hit == HIT_BACK)) {
        if (action == ACT_CANCEL && ((p->query && p->query->text[0]) || (p->filterable && s->filter[0]))) {
            if (p->query) ui_edit_reset(p->query, "");
            s->filter[0] = '\0';
        } else return 0;
        s->list.selected = s->list.top = 0;
        s->list.selected_id = 0;
        return MODAL_AGAIN;
    }
    if (action == ACT_HELP) {
        int r = modal_help(&p->modal, p->on_help, p->arg);
        if (r == UI_FORM_QUIT) return r;
        if (r) return MODAL_AGAIN;
    }
    if (p->query && key == '\n' && p->query->spec &&
        (p->query->spec->flags & UI_EDIT_SHIFT_ENTER) && (in->mods & KEYS_SHIFT) && ui_edit_step(p->query, in)) return MODAL_AGAIN;
    struct ui_input nav = *in;
    nav.action = ACT_NONE;
    if ((p->flags & UI_PICK_TAB_DOWN) && key == '\t') nav.key = K_DOWN;
    if (p->flags & UI_PICK_WRAP_ARROWS) {
        s->list.flags &= ~UI_LIST_WRAP;
        if (nav.key == K_UP || nav.key == K_DOWN) s->list.flags |= UI_LIST_WRAP;
    }
    int before_nav = s->list.selected, moved = ui_list_step(&s->list, &nav);
    if ((key == K_UP || key == K_DOWN) && before_nav == s->list.selected) moved = 0;
    int accept = key == '\n' || (click && moved && (p->single_click || in->pointer_kind == UI_POINTER_DOUBLE ||
                                 (p->click_selected && before_nav == s->list.selected)));
    if (accept && s->list.selected >= 0 && s->list.selected < s->list.count) {
        item = s->items[s->list.selected].item;
        if (item < 0) return MODAL_AGAIN;
        if (s->chosen) *s->chosen = item;
        return 1;
    }
    if (moved || (key == K_POINTER && !p->query)) return MODAL_AGAIN;
    if (key != K_POINTER && p->on_key) {
        r = p->on_key(key, in->mods, item, p->arg);
        if (r < 0) return r == UI_FORM_QUIT ? r : 0;
        if (r > 0) return MODAL_AGAIN;
    }
    struct ui_edit edit;
    if (!p->query && p->filterable) ui_edit_init(&edit, NULL, s->filter, sizeof s->filter, NULL);
    struct ui_edit *query = p->query ? p->query : p->filterable ? &edit : NULL;
    if (query && (p->query || key == '\b' || keys_typed(key))) {
        size_t before = strlen(query->text);
        if (ui_edit_step(query, in) && !p->id && (before != strlen(query->text) ||
            action == ACT_PASTE || action == ACT_CUT || keys_typed(key))) {
            s->list.selected = s->list.top = 0;
            s->list.selected_id = 0;
        }
    }
    return MODAL_AGAIN;
}

int ui_pick_run(const struct ui_pick *p, int *chosen)
{
    if (!p || (!p->count_fn && p->count < 0)) return 0;
    struct ui_pick_state s = { .pick = p, .chosen = chosen };
    int result = modal_run(&(struct modal_ops){ .frame = pick_frame,
        .modal = p->modal, .arg = p->arg, .list = !p->filterable && !p->query, .see_idle = 1,
        .text_mode = p->query || p->filterable ? 1 + !!(p->query && p->query->spec &&
                      (p->query->spec->flags & UI_EDIT_PASSWORD)) : 0, .cursor = CURSOR_ARROW,
    }, &s);
    free(s.items);
    return result;
}

int ui_pick_strings(const struct ui_pick *base, const char *title,
                    const char *const *items, int n, int initial)
{
    if (n < 0 || (n > 0 && !items)) return -1;
    struct ui_pick p = base ? *base : (struct ui_pick){0};
    p.title = title;
    p.count = n;
    p.count_fn = NULL;
    p.initial = initial;
    p.strings = items;
    int chosen = -1, result = ui_pick_run(&p, &chosen);
    return result == UI_FORM_QUIT ? result : chosen;
}

/* --- Generic interactive form engine --- */

size_t ui_form_emit_fields(struct ui_field *out, size_t cap, const struct ui_field_spec *specs,
                           size_t count, void *draft, unsigned mode, void *arg)
{
    size_t n = 0;
    for (size_t i = 0; i < count && n < cap; i++) {
        const struct ui_field_spec *s = &specs[i];
        if (s->modes && !(s->modes & mode)) continue;
        void *value = draft ? (char *)draft + s->offset : NULL;
        int integer = s->kind == UI_FIELD_INT || s->kind == UI_FIELD_TOGGLE || s->kind == UI_FIELD_CHOICE;
        out[n++] = (struct ui_field){
            .label = s->label, .kind = s->kind, .id = s->id, .spec = s, .spec_arg = arg,
            .text = s->kind == UI_FIELD_TEXT ? value : NULL, .text_size = s->size,
            .text_flags = s->text_flags,
            .ival = integer && s->size == sizeof(int) ? value : NULL,
            .min = s->min, .max = s->max, .step = s->step, .choices = s->options,
            .nchoices = s->noptions, .empty_hint = s->hint, .readonly = !!(s->flags & UI_FIELD_READONLY),
        };
    }
    return n;
}

static void ui_field_format(const struct ui_field *fld, int idx, int lw, void *arg,
                            char *out, size_t size, enum theme_role *role_out)
{
    *role_out = THEME_FG;
    const struct ui_field_spec *spec = fld->spec;
    int masked = fld->kind == UI_FIELD_TEXT && ((fld->text_flags & UI_LINE_HIDDEN) ||
                 (spec && spec->edit && (spec->edit->flags & UI_EDIT_PASSWORD)));
    int (*format)(const struct ui_field *, char *, size_t, void *) = spec && spec->ops ? spec->ops->format : NULL;
    if (!masked && (format || fld->format)) {
        int r = format ? format(fld, out, size, fld->spec_arg) : fld->format(idx, out, size, arg);
        if (r > 0 && r < THEME_ROLE_COUNT) *role_out = (enum theme_role)r;
        return;
    }
    if (fld->kind == UI_FIELD_SUBMIT) {
        snprintf(out, size, "[ %s ]", fld->label ? fld->label : _("Save"));
        *role_out = THEME_ACCENT_TEXT;
        return;
    }
    char pad[128], val[256];
    ui_pad(pad, sizeof pad, fld->label ? fld->label : "", lw);
    switch (fld->kind) {
    case UI_FIELD_TEXT:
        snprintf(val, sizeof val, "%s%s", fld->text && fld->text[0] ? (masked ? "********" : fld->text) :
                 (fld->empty_hint ? fld->empty_hint : _("(none)")), fld->readonly ? _("  (fixed)") : "");
        break;
    case UI_FIELD_TOGGLE:
        snprintf(val, sizeof val, "< %s >", (fld->ival && *fld->ival) ?
                 (fld->on_label ? fld->on_label : _("ON")) : (fld->off_label ? fld->off_label : _("OFF")));
        break;
    case UI_FIELD_INT:
        snprintf(val, sizeof val, "< %d%s >", fld->ival ? *fld->ival : 0, fld->unit ? fld->unit : "");
        break;
    case UI_FIELD_CHOICE: {
        int v = fld->ival ? *fld->ival : 0;
        snprintf(val, sizeof val, "< %s >", fld->choices && v >= 0 && v < fld->nchoices ? fld->choices[v] : "");
        break;
    }
    case UI_FIELD_ACTION:
    case UI_FIELD_STATIC:
        snprintf(val, sizeof val, "%s", fld->empty_hint ? fld->empty_hint : "");
        break;
    default: val[0] = '\0'; break;
    }
    snprintf(out, size, "%s %s", pad, val);
}

int ui_field_step(struct ui_field *fld, enum ui_field_event event, const struct ui_input *in,
                  const struct ui_prompt *prompt)
{
    if (!fld) return 0;
    const struct ui_field_spec *spec = fld->spec;
    if (spec && spec->ops && spec->ops->step &&
        (!fld->readonly || event == UI_FIELD_SAVE || event == UI_FIELD_CANCEL)) {
        int r = spec->ops->step(fld, event, in, fld->spec_arg);
        if (r) return r;
    }
    if (event == UI_FIELD_SAVE) return 2;
    if (event == UI_FIELD_CANCEL) return -1;
    if (fld->readonly || event == UI_FIELD_DELETE) return 0;
    int dir = (event == UI_FIELD_ADJUST_RIGHT) - (event == UI_FIELD_ADJUST_LEFT);
    if (fld->kind == UI_FIELD_SUBMIT && !dir) return 2;
    if (fld->kind == UI_FIELD_TOGGLE && fld->ival) *fld->ival = !*fld->ival;
    else if (fld->kind == UI_FIELD_CHOICE && fld->ival && fld->nchoices > 0) {
        int value = (int)(((int64_t)*fld->ival + (dir < 0 ? fld->nchoices - 1 : 1)) % fld->nchoices);
        *fld->ival = value < 0 ? value + fld->nchoices : value;
    } else {
        int integer = fld->kind == UI_FIELD_INT && fld->ival;
        if (!integer && !(fld->kind == UI_FIELD_TEXT && fld->text && !dir)) return 0;
        int64_t val = integer ? *fld->ival : 0;
        if (dir) val += (int64_t)dir * (fld->step > 0 ? fld->step : 1);
        else {
            struct ui_prompt p = prompt ? *prompt : (struct ui_prompt){0};
            p.title = spec && spec->prompt ? spec->prompt : fld->label;
            p.hint = integer ? fld->unit : fld->empty_hint;
            p.line_flags = integer ? 0 : fld->text_flags;
            char num[32], *dst = integer ? num : fld->text;
            size_t dsize = integer ? sizeof num : fld->text_size;
            struct ui_field *staged = !integer && spec && spec->ops && spec->ops->accept ? fld : NULL;
            if (integer) { p.select_all = 1; snprintf(num, sizeof num, "%d", *fld->ival); }
            else p.edit = spec ? spec->edit : NULL;
            int r = prompt_edit(&p, dst, dsize, !integer && p.edit ? fld->spec_arg : p.arg, staged);
            if (r != 1) return r == UI_FORM_QUIT ? r : 1;
            if (integer) {
                char *end;
                val = strtol(num, &end, 10);
                if (end == num || *end) return 1;
            }
        }
        if (integer) *fld->ival = (int)(val < fld->min ? fld->min : val > fld->max ? fld->max : val);
    }
    return 1;
}

struct form_state {
    const struct ui_form *form;
    struct ui_field dyn[UI_FORM_MAX_FIELDS], *fields;
    struct ui_list list;
};

static ui_row_id form_id(int i, void *arg) { return (ui_row_id)((struct form_state *)arg)->fields[i].id; }

static void form_row(int i, struct ui_rect row, int selected, void *arg)
{
    struct form_state *s = arg;
    const struct ui_form *f = s->form;
    char line[384];
    enum theme_role role = THEME_FG;
    ui_field_format(&s->fields[i], i, f->label_width > 0 ? f->label_width : 22, f->arg, line, sizeof line, &role);
    uint32_t fg = selected ? ui_c(THEME_ON_ACCENT) : theme_rgb(role, ui_c(THEME_FG));
    uint32_t bg = selected ? ui_c(THEME_ACCENT) : ui_c(THEME_BG);
    screen_fill(row.col, row.row, row.cols, 1, bg);
    ui_draw_fit(row.col + 3, row.row, line, row.cols > 5 ? row.cols - 5 : 1, 0, fg, bg);
}

static int form_frame(void *st, const struct ui_input *input)
{
    struct form_state *s = st;
    const struct ui_form *f = s->form;
    if (!input) {
        uint32_t bg = ui_c(THEME_BG), fg = ui_c(THEME_FG), dim = ui_c(THEME_DIM);
        uint32_t at = ui_c(THEME_ACCENT_TEXT), sb = ui_c(THEME_SELECTION);
        struct ui_rect canvas = modal_canvas(&f->modal, f->arg, f->bar_title, bg, 1);
        struct ui_field *fields = f->fields;
        int n = f->nfields, ninfo = 0;
        if (f->rebuild) {
            memset(s->dyn, 0, sizeof s->dyn);
            n = base_clamp(f->rebuild(s->dyn, UI_FORM_MAX_FIELDS, f->arg), 0, UI_FORM_MAX_FIELDS);
            fields = s->dyn;
        }
        for (int i = 0; i < 3; i++) ninfo += f->info[i] != NULL;
        int cols = canvas.cols, rows = canvas.rows, list_y = 3 + ninfo;
        int notice_row = rows - (f->show_back ? 4 : 3), foot_row = notice_row + 1;
        int height = notice_row > list_y ? notice_row - list_y : 1;

        if (ninfo > 0) {
            screen_fill(0, 2, cols, ninfo, sb);
            for (int i = 0, iy = 2; i < 3; i++)
                if (f->info[i]) ui_draw_fit(2, iy++, f->info[i], cols > 4 ? cols - 4 : 1, 0, i == 0 ? fg : dim, sb);
        }
        s->fields = fields;
        s->list.area = (struct ui_rect){ 0, list_y, cols, height };
        s->list.count = n;
        ui_list_draw(&s->list);
        if (f->notice && f->notice[0] && notice_row > list_y)
            ui_draw_fit(2, notice_row, f->notice, cols > 4 ? cols - 4 : 1, 0, at, bg);
        if (foot_row > list_y)
            screen_text(2, foot_row, f->footer ? f->footer :
                _("Up/Down: move   Left/Right: change   Enter: edit/save   Esc: cancel"), at, bg);
        if (f->show_back && rows - 2 >= 1) ui_button(2, rows - 2, _("Back"), HIT_BACK);
        return MODAL_AGAIN;
    }
    struct ui_input in = *input;
    struct ui_field *fields = s->fields;
    struct ui_list list = s->list;
    int n = list.count, sel = list.selected;
    int key = in.key, mods = in.mods;
    if (in.action == ACT_CANCEL) {
        int r = ui_field_step(n > 0 ? &fields[sel] : NULL, UI_FIELD_CANCEL, &in, NULL);
        if (r == 1) return MODAL_AGAIN;
        return r == UI_FORM_QUIT ? r : 0;
    }
    int activate = key == '\n' || key == ' ', dir = (key == K_RIGHT) - (key == K_LEFT);
    struct ui_input nav = in;
    if (!f->tab_nav) nav.action = ACT_NONE;
    int moved = ui_list_step(&list, &nav);
    if (key == K_POINTER) {
        if (f->show_back && in.pointer.hit == HIT_BACK &&
            (in.pointer_kind == UI_POINTER_CLICK || in.pointer_kind == UI_POINTER_DOUBLE)) return 0;
        /* One click selects; only a double click transfers control to the field. */
        activate = moved && in.pointer_kind == UI_POINTER_DOUBLE;
        moved = !activate;
    } else if (list.selected == sel && (key == K_UP || key == K_DOWN)) moved = 0;
    if (list.selected >= 0) sel = list.selected;
    list.selected = sel;
    struct ui_field *fld = n > 0 ? &fields[sel] : NULL;
    s->list = list;
    if (moved) return MODAL_AGAIN;

    int r = f->on_action ? f->on_action(fld ? fld->id : 0, key, mods, dir, f->arg) : 0;
    if (!r && (activate || dir) && fld && fld->on_act) r = fld->on_act(sel, activate ? '\n' : key, dir, f->arg);
    if (!r && !activate && !dir && f->on_key) r = f->on_key(key, mods, sel, f->arg);
    int field_action = !r && fld;
    if (field_action) {
        enum ui_field_event event;
        if (activate) event = fld->kind == UI_FIELD_SUBMIT ? UI_FIELD_SAVE : UI_FIELD_ENTER;
        else if (dir) event = dir < 0 ? UI_FIELD_ADJUST_LEFT : UI_FIELD_ADJUST_RIGHT;
        else if (fld->spec && (in.action == ACT_DELETE || in.action == ACT_DELETE_PERMANENT)) event = UI_FIELD_DELETE;
        else if (fld->spec && in.action == ACT_SAVE) event = UI_FIELD_SAVE;
        else return MODAL_AGAIN;
        if (fld->readonly && activate && fld->kind == UI_FIELD_SUBMIT) return MODAL_AGAIN;
        r = ui_field_step(fld, event, &in, &(struct ui_prompt){
            .bar_title = f->bar_title, .on_help = f->on_help, .arg = f->arg, .modal = f->modal,
        });
    }
    if (r < 0) return r == UI_FORM_QUIT ? r : 0;
    if (r == 2 && (!f->validate || f->validate(f->arg)) &&
        (!field_action || !f->on_submit || f->on_submit(f->arg))) return 1;
    return MODAL_AGAIN;
}

int ui_form_run(const struct ui_form *f)
{
    if (!f || (!f->fields && !f->rebuild)) return 0;
    struct form_state s = { .form = f, .list = { .selected = f->initial_sel > 0 ? f->initial_sel : 0,
                                                 .id = form_id, .draw = form_row, .arg = &s } };
    return modal_run(&(struct modal_ops){ .frame = form_frame,
        .modal = f->modal, .arg = f->arg, .help = f->on_help, .list = 1, .cursor = CURSOR_ARROW,
    }, &s);
}

/* --- Scrollable, copyable text viewer --- */

static struct ui_kv_row text_view_line(int i, char *buf, size_t size, void *arg)
{
    const char *s = ((const char **)arg)[i];
    size_t span = strcspn(s, "\n"), n = ui_cut(s, INT_MAX, span < size ? span : size - 1);
    memcpy(buf, s, n);
    buf[n] = '\0';
    return (struct ui_kv_row){ .value = buf, .indent = 2, .right_pad = 2 };
}

struct text_view_state {
    struct ui_pane pane;
    struct ui_app app;
    struct ui_notice notice;
    const char *bar_title, *title;
    int show_copy;
};

static int text_view_frame(void *st, const struct ui_input *input)
{
    struct text_view_state *s = st;
    struct ui_pane *pane = &s->pane;
    if (!input) {
        const char *title = s->title;
        pane->bg = ui_c(THEME_BG);
        pane->fg = ui_c(THEME_FG);
        struct ui_rect canvas = modal_canvas(NULL, NULL, s->bar_title, pane->bg, 1);
        int rows = canvas.rows, body = title ? 3 : 2, top = pane->top;
        pane->area = (struct ui_rect){ 0, body, canvas.cols, rows > body + 3 ? rows - body - 3 : 1 };
        if (title) screen_text(2, 2, title,
            ui_c(THEME_ACCENT_TEXT), pane->bg);
        textsel_frame();
        ui_pane_draw(pane);
        if (top != pane->top) textsel_clear();
        textsel_draw(ui_c(THEME_ON_ACCENT), ui_c(THEME_ACCENT));
        s->app.layout.pane = pane->area;
        if (s->notice.text[0] && rows >= 4)
            ui_draw_fit(2, rows - 3, s->notice.text, canvas.cols - 4, 0, ui_c((enum theme_role)s->notice.role), pane->bg);
        if (rows >= 2) {
            int x = ui_button(2, rows - 2, _("Back"), HIT_BACK);
            if (s->show_copy) x = ui_button(x, rows - 2, _("Copy"), HIT_COPY);
            screen_text(x + 1, rows - 2, _("Up/Down/PgUp/PgDn   Ctrl+C: copy   Esc: back"), ui_c(THEME_DIM), pane->bg);
        }
        return MODAL_AGAIN;
    }
    struct ui_input in = *input;
    struct ui_pointer ptr = in.pointer;
    int click = in.pointer_kind == UI_POINTER_CLICK || in.pointer_kind == UI_POINTER_DOUBLE;
    if (click && ptr.hit == HIT_BACK) return 0;
    if (click && ptr.hit == HIT_COPY) {
        textsel_copy_to_notice(0, s->app.pane_copy_fallback, &s->notice);
        return MODAL_AGAIN;
    }
    if (ptr.event && in.pointer_kind == UI_POINTER_NONE && ptr.event->button == BTN_LEFT && !ptr.event->pressed) {
        struct pointer_event cancel = *ptr.event;
        cancel.cancelled = 1;
        textsel_pointer(&cancel, 0);
    } else if (in.pointer_kind != UI_POINTER_NONE || !ptr.event) {
        if (ui_app_pane_input(&s->app, &in) != UI_APP_PASS) return MODAL_AGAIN;
    }
    int top = pane->top;
    enum ui_pane_result r = ui_pane_key(pane, in.key, in.mods);
    if (r == UI_PANE_BACK && !textsel_active()) return 0;
    if (r == UI_PANE_BACK || top != pane->top) textsel_clear();
    return MODAL_AGAIN;
}

int ui_text_view(const char *bar_title, const char *title, const char *text,
                 const char *copy_text, void (*on_help)(void *arg), void *arg)
{
    const char *src = text ? text : "", *fallback = copy_text && *copy_text ? copy_text : src;
    int nlines = 1;
    for (const char *s = src; (s = strchr(s, '\n')); s++) { if (nlines == INT_MAX) return 0; nlines++; }
    const char **starts = reallocarray(NULL, (size_t)nlines, sizeof *starts);
    if (!starts) return 0;
    starts[0] = src;
    for (int i = 1; i < nlines; i++) starts[i] = strchr(starts[i - 1], '\n') + 1;
    struct text_view_state s = {
        .pane = { .nlines = nlines, .hit = UI_APP_HIT_PANE, .line = text_view_line, .arg = starts,
                  .flags = UI_PANE_WHEEL_OUTSIDE, .put = textsel_put },
        .bar_title = bar_title, .title = title, .show_copy = copy_text && *copy_text,
    };
    s.app = (struct ui_app){ .pane_textsel = 1, .pane_copy_fallback = fallback, .notice_buf = &s.notice };
    textsel_clear();
    int result = modal_run(&(struct modal_ops){ .frame = text_view_frame, .arg = arg, .help = on_help,
        .text_mode = -1, .cursor = CURSOR_TEXT,
    }, &s);
    textsel_clear();
    free(starts);
    return result;
}


/* --- Interactive AUR dependency provider picker --- */

static const char *aur_prov_opt_label(int i, char *buf, size_t size, void *arg)
{
    const struct aur_prov_need *need = arg;
    const struct aur_prov_opt *o = &need->opts[i];
    aur_prov_format_opt(o, o->out_of_date ? _("[out-of-date]") : "", buf, size);
    return buf;
}

static void aur_provider_format(const struct aur_prov_need *p, char *out, size_t size)
{
    if (p->chosen[0]) { snprintf(out, size, _("%s -> %s (saved)"), p->spec, p->chosen); return; }
    char names[320];
    aur_prov_names(p, names, sizeof names);
    if (p->previous[0])
        snprintf(out, size, _("%s: recorded %s is no longer valid (%d options): %s"), p->spec, p->previous, p->nopts, names);
    else snprintf(out, size, _("%s (%d options): %s"), p->spec, p->nopts, names);
}

int ui_aur_pause_draw(const struct ui_aur_pause *p, struct ui_rect area, uint32_t bg, FILE *out)
{
    int keys = p->key_width > 0, count = keys ? p->nkeys : p->providers->count;
    int cmd = !out ? textsel_put_command(4, 6, 0, -1, area.cols, p->command, 0, 0) : 0;
    const char *const tail[] = { p->ready, p->intro, p->after };
    int tail_rows = cmd + !!tail[0] + !!tail[1] + !!tail[2];
    if (!out && area.rows == 0) return 1 + count + tail_rows;
    const char *heading = p->heading ? p->heading : _("Waiting for you: source signing keys to trust. None is trusted by itself.");
    int r = area.row, end = r + area.rows - p->reserve, stop = out ? INT_MAX : end - tail_rows;
    if (out) fprintf(out, "%s\n", heading);
    else textsel_put(2, r++, heading, ui_c(THEME_WARNING), bg);
    int i = 0;
    char line[1024];
    for (; i < count && r < stop; i++) {
        if (!out && p->more && i + 1 < count && r + 1 >= stop) break;
        uint32_t fg = ui_c(THEME_FG), row_bg = bg;
        const char *origin = "";
        int indent = 0;
        if (keys) {
            const struct aur_key *key = &p->keys[i];
            char fpr[96], pad[160];
            size_t len = 0, n = strlen(key->fpr);
            for (size_t j = 0; j < n && len + 3 < sizeof fpr; j++) {
                if (p->elaborate_keys && j && j % 4 == 0) {
                    fpr[len++] = ' ';
                    if (j == n / 2) fpr[len++] = ' ';
                }
                fpr[len++] = key->fpr[j];
            }
            fpr[len] = '\0';
            indent = ui_cells(ui_pad(pad, sizeof pad, key->name, p->key_width)) + 1;
            snprintf(line, sizeof line, "%s %s%s%s", pad, fpr, key->trusted ? "   " : "", key->trusted ? _("trusted now") : "");
            if (key->trusted) fg = ui_c(THEME_DIM);
            if (p->elaborate_keys) origin = key->origin;
        } else {
            const struct aur_prov_need *need = &p->providers->items[i];
            aur_provider_format(need, line, sizeof line);
            if (need->chosen[0]) fg = ui_c(THEME_DIM);
            if (i == p->selected) {
                fg = ui_c(THEME_ON_ACCENT); row_bg = ui_c(THEME_ACCENT);
                screen_fill(0, r, area.cols, 1, row_bg);
            }
            ui_hit(0, r, area.cols, 1, p->hit_base + i);
        }
        if (out) { fprintf(out, "  %s\n  %*s%s\n", line, indent, "", origin); continue; }
        textsel_put(4, r++, line, fg, row_bg);
        int col = 4 + indent, width = area.cols - col - 1;
        while (*origin && r < stop - (i + 1 < count)) {
            size_t n = ui_cut(origin, width > 8 ? width : 8, sizeof line - 1);
            if (!n) break;
            snprintf(line, sizeof line, "%.*s", (int)n, origin);
            textsel_put(col, r++, line, ui_c(THEME_DIM), bg);
            origin += n;
        }
    }
    if (!out && i < count && r < stop && p->more) {
        snprintf(line, sizeof line, p->more, count - i, count);
        textsel_put(4, r++, line, ui_c(THEME_DIM), bg);
    }
    for (i = 0; i < 3; i++) {
        if (tail[i]) {
            if (out) fprintf(out, "%s\n", tail[i]);
            else if (r < end) textsel_put(2, r++, tail[i], ui_c(i == 0 ? THEME_ACCENT_TEXT : i == 1 ? THEME_FG : THEME_DIM), bg);
        }
        if (i == 1 && p->command && *p->command) {
            if (out) fprintf(out, "  %s\n", p->command);
            else if (r < end) r = textsel_put_command(4, 6, r, end, area.cols, p->command, ui_c(THEME_ACCENT_TEXT), bg);
        }
    }
    return r;
}

char *ui_aur_pause_copy_text(const struct aur_prov_list *providers, const char *tool,
                            const char *key_command, const char *fallback)
{
    if (providers && aur_prov_unresolved(providers) > 0) {
        char cmd[512];
        aur_prov_command(providers, tool, cmd, sizeof cmd);
        return strdup(cmd);
    }
    const char *src = key_command && *key_command ? key_command : fallback;
    return src && *src ? strdup(src) : NULL;
}

static const char *aur_prov_need_label(int i, char *buf, size_t size, void *arg)
{
    const struct aur_prov_list *list = arg;
    if (i == list->count) return _("[ Continue ]");
    aur_provider_format(&list->items[i], buf, size);
    return buf;
}

static int aur_prov_pick_one(const struct ui_aur_prov_pick *spec, int idx, struct ui_notice *notice)
{
    struct aur_prov_need *p = &spec->list->items[idx];
    int cur = base_text_index(p->opts, sizeof *p->opts, p->nopts, p->chosen), chosen = -1;
    if (cur < 0) cur = 0;
    char title[320];
    if (p->previous[0]) {
        snprintf(title, sizeof title,
                 _("Choose AUR package for %s (was %s; saved for future builds)"), p->spec, p->previous);
    } else {
        snprintf(title, sizeof title,
                 _("Choose AUR package for %s (saved for future builds)"), p->spec);
    }
    struct ui_pick pk = {
        .bar_title = spec->bar_title, .title = title,
        .subtitle = _("Type to filter; Up/Down and Enter or click to choose; Esc to go back."),
        .empty = _("Nothing has that in its name."),
        .count = p->nopts, .initial = cur, .filterable = 1, .show_back = 1, .single_click = 1,
        .label = aur_prov_opt_label, .on_help = spec->on_help, .arg = p, .modal = spec->modal,
    };
    int r = ui_pick_run(&pk, &chosen);
    if (r == UI_FORM_QUIT) return UI_FORM_QUIT;
    if (r != 1 || chosen < 0 || chosen >= p->nopts) return 0;
    char err[512] = "";
    if (spec->save(p->cap, p->opts[chosen].name, err, sizeof err, spec->arg) != 0) {
        if (notice) ui_notice_set(notice, THEME_ERROR, "%s", err[0] ? err : _("Cannot save AUR provider choice."));
        return -1;
    }
    base_copy_z(p->chosen, sizeof p->chosen, p->opts[chosen].name);
    if (spec->refresh) spec->refresh(spec->arg);
    return 1;
}

static int pick_aur_providers(const struct ui_aur_prov_pick *spec, struct ui_notice *notice)
{
    if (!spec || !spec->list || spec->list->count <= 0 || !spec->save) return 0;
    if (spec->focus_idx >= 0 && spec->focus_idx < spec->list->count)
        return aur_prov_pick_one(spec, spec->focus_idx, notice);
    if (spec->list->count == 1) return aur_prov_pick_one(spec, 0, notice);
    for (;;) {
        int unresolved = aur_prov_unresolved(spec->list);
        int count = spec->list->count + (unresolved == 0 ? 1 : 0);
        int cur = 0; /* the first open choice, else [ Continue ] */
        while (cur < spec->list->count && spec->list->items[cur].chosen[0]) cur++;
        struct ui_pick pk = {
            .bar_title = spec->bar_title,
            .title = _("Choose AUR dependency providers"),
            .subtitle = unresolved
                ? _("Choose a dependency below to pick its AUR package; Esc returns to the output.")
                : _("All providers chosen. Select [ Continue ] or press Esc to review."),
            .count = count, .initial = cur, .filterable = 0, .show_back = 1, .single_click = 1,
            .label = aur_prov_need_label, .on_help = spec->on_help, .arg = spec->list, .modal = spec->modal,
        };
        int chosen = -1;
        int r = ui_pick_run(&pk, &chosen);
        if (r == UI_FORM_QUIT) return UI_FORM_QUIT;
        if (r != 1 || chosen < 0) return 0;
        if (chosen == spec->list->count) return 1;
        int pr = aur_prov_pick_one(spec, chosen, notice);
        if (pr == UI_FORM_QUIT || pr < 0) return pr;
    }
}

void ui_aur_pause_reset(struct ui_aur_pause_state *s)
{
    free(s->keys);
    *s = (struct ui_aur_pause_state){0};
}

int ui_aur_pause_feed_line(struct ui_aur_pause_state *s, const char *line, unsigned want)
{
    int result = 0;
    if ((want & UI_AUR_PAUSE_KEYS) && !s->key_error) {
        int n = aur_key_feed(&s->keys, &s->nkeys, &s->key_cap, line);
        if (n < 0) { s->key_error = errno; s->nkeys = 0; return -1; }
        if (n) result |= UI_AUR_PAUSE_KEYS;
    }
    if (want & UI_AUR_PAUSE_PROVIDERS) {
        size_t n = strcspn(line, "\r\n");
        char provider[1024];
        if (n < sizeof provider) {
            memcpy(provider, line, n);
            provider[n] = '\0';
            if (aur_prov_feed(&s->providers, provider)) result |= UI_AUR_PAUSE_PROVIDERS;
        }
    }
    return result;
}

int ui_aur_pause_scan_file(struct ui_aur_pause_state *s, const char *path, const char *providers_path, unsigned want)
{
    if (want & UI_AUR_PAUSE_KEYS) s->nkeys = s->key_error = 0;
    if (want & UI_AUR_PAUSE_PROVIDERS) s->providers.count = 0;
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) (void)ui_aur_pause_feed_line(s, line, want);
    int error = (want & UI_AUR_PAUSE_KEYS) && s->key_error ? s->key_error : feof(f) ? 0 : errno;
    free(line);
    if (fclose(f) != 0 && !error) error = errno;
    if (want & UI_AUR_PAUSE_PROVIDERS) aur_prov_finalize(&s->providers, providers_path);
    if (error) { errno = error; return -1; }
    return 0;
}

int ui_aur_pause_pick_providers_notice(const struct ui_aur_prov_pick *spec, struct ui_notice *notice, const char *saved)
{
    if (!spec) return 0;
    int r = pick_aur_providers(spec, notice);
    if (r == UI_FORM_QUIT) return r;
    if (spec->refresh) spec->refresh(spec->arg);
    if (notice) {
        if (!r) ui_notice_set(notice, THEME_ACCENT_TEXT, "%s", _("Provider choice cancelled."));
        else if (r > 0 && saved && !aur_prov_unresolved(spec->list)) ui_notice_set(notice, THEME_ACCENT_TEXT, "%s", saved);
    }
    return r;
}
