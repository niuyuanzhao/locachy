/* Generic UI widgets shared by framebuffer and window programs (ui-form.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "textsel.h"
#include "ui-form.h"

#define c_bg()        theme_rgb(THEME_BG, 0x101820)
#define c_fg()        theme_rgb(THEME_FG, 0xD0D0D0)
#define c_dim()       theme_rgb(THEME_DIM, 0x8090A0)
#define c_panel()     theme_rgb(THEME_PANEL, 0x203048)
#define c_sel()       theme_rgb(THEME_SELECTION, 0x203448)
#define c_accent()    theme_rgb(THEME_ACCENT, 0x80C0FF)
#define c_on_accent() theme_rgb(THEME_ON_ACCENT, 0x101820)
#define c_acctext()   theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)

#define HIT_BACK (-100)
#define HIT_COPY (-101)
#define HIT_BTN_BASE 10000

static void draw_back_btn(int row)
{
    if (row >= 1 && row < screen_rows()) ui_button(2, row, _("Back"), HIT_BACK);
}

void ui_repeat_clear(struct ui_repeat *st)
{
    free(st->id);
    free(st->snap);
    *st = (struct ui_repeat){0};
}

int ui_confirm_repeat(struct ui_repeat *st, int action, const char *id, const char *snap)
{
    int same = id && st->id && action == st->action && strcmp(id, st->id) == 0 &&
               (snap && st->snap ? strcmp(snap, st->snap) == 0 : snap == st->snap);
    if (same || !id) {
        ui_repeat_clear(st);
        return same ? 1 : -1;
    }
    struct ui_repeat next = { strdup(id), snap ? strdup(snap) : NULL, action };
    int ok = next.id && (!snap || next.snap);
    ui_repeat_clear(st);
    if (!ok) {
        ui_repeat_clear(&next);
        return -1;
    }
    *st = next;
    return 0;
}

static void modal_frame(const struct ui_modal *m, void *arg)
{
    if (m->tick) m->tick(arg);
    if (m->underlay) m->underlay(arg);
}

/* Read only after presentation. The picker observes every key itself; other
 * dialogs use modal_idle to handle repaint and help before widget actions. */
static struct ui_input modal_input(const struct ui_modal *m, void *arg, int list)
{
    screen_flush();
    int key = m && m->wait ? m->wait(arg) : m && m->tick_ms > 0 ? key_poll_timeout(-1, m->tick_ms) : key_get();
    return ui_input_decode(key, keys_modifiers(), list);
}

static int modal_idle(const struct ui_input *in, void (*help)(void *), void *arg)
{
    if (in->action == ACT_HELP && help) { help(arg); return 1; }
    return !in->key || in->key == K_REPAINT || in->key == K_SHOWN;
}

static struct ui_rect modal_canvas(const char *bar, uint32_t bg)
{
    struct ui_rect area = { 0, 0, screen_cols(), screen_rows() };
    screen_fill(0, 0, area.cols, area.rows, bg);
    if (bar) screen_bar(bar, NULL);
    ui_hits_clear();
    return area;
}

/* --- Single-line modal text prompt --- */

int ui_prompt_line(const struct ui_prompt *p, char *buf, size_t size)
{
    if (!p || !buf || size < 2) return 0;
    char stack[1024];
    size_t cap = p->edit || size < sizeof stack ? size : sizeof stack;
    char *work = cap <= sizeof stack ? stack : malloc(cap);
    if (!work) return 0;
    snprintf(work, cap, "%s", buf);
    struct ui_edit_spec spec = p->edit ? *p->edit : (struct ui_edit_spec){0};
    if (p->line_flags & UI_LINE_HIDDEN) spec.flags |= UI_EDIT_PASSWORD;
    struct ui_edit edit;
    ui_edit_init(&edit, &spec, work, cap, p->arg);
    if (p->select_all) edit.anchor = 0;
    int result = 0;
    screen_cursor(CURSOR_TEXT);

    for (;;) {
        modal_frame(&p->modal, p->arg);
        int cols = screen_cols(), rows = screen_rows();
        uint32_t bg = p->bar_title ? c_bg() : c_panel();
        uint32_t fg = c_fg(), dim = c_dim(), ac = c_accent(), on = c_on_accent(), at = c_acctext();
        int top = 0, box_h = rows, edit_rows = 1;
        int subtitles = !!p->subtitle + !!p->hint;
        if (spec.flags & (UI_EDIT_MULTILINE | UI_EDIT_SHIFT_ENTER))
            edit_rows = rows > 10 ? (rows - 6) / 2 : 1;
        if (p->bar_title) {
            screen_fill(0, 0, cols, rows, bg);
            screen_bar(p->bar_title, NULL);
            top = 3;
        } else {
            box_h = 3 + subtitles + edit_rows + !!p->notice;
            top = rows > box_h ? rows - box_h : 0;
            screen_fill(0, top, cols, box_h, bg);
        }
        ui_hits_clear();
        if (p->title) screen_text(2, top, p->title, at, bg);
        if (p->subtitle) screen_text(2, top + 1, p->subtitle, dim, bg);
        if (p->hint) screen_text(2, top + 1 + !!p->subtitle, p->hint, dim, bg);
        int edit_row = top + 2 + (p->bar_title ? subtitles : !!(p->subtitle && p->hint));
        int avail = cols > 6 ? cols - 6 : 1;
        screen_fill(2, edit_row, avail + 2, edit_rows, c_sel());
        ui_edit_draw(&edit, (struct ui_rect){ 3, edit_row, avail, edit_rows }, fg, c_sel(), on, ac);
        int foot = p->bar_title ? rows - 2 : top + box_h - 1;
        if (p->notice) {
            if (p->notice[0] && foot >= edit_row + edit_rows)
                screen_text(2, foot, p->notice, at, bg);
            foot--;
        }
        if (foot >= edit_row + edit_rows && foot < rows)
            screen_text(2, foot, p->footer ? p->footer : _("Enter: confirm   Esc: cancel"), dim, bg);
        struct ui_input in = modal_input(&p->modal, p->arg, 0);
        int key = in.key, mods = in.mods;
        if (in.action == ACT_QUIT) { result = UI_FORM_QUIT; break; }
        if (modal_idle(&in, p->on_help, p->arg)) continue;
        if (in.action == ACT_CANCEL) break;
        if (p->reveal_f2 && (spec.flags & UI_EDIT_PASSWORD) && key == K_F1 + 1) {
            edit.reveal = !edit.reveal;
            continue;
        }
        if (p->edit) {
            int multiline = spec.flags & (UI_EDIT_MULTILINE | UI_EDIT_SHIFT_ENTER);
            if (ui_edit_step(&edit, &in) || (multiline && key == '\n' &&
                (!(spec.flags & UI_EDIT_SHIFT_ENTER) || (mods & KEYS_SHIFT)))) continue;
        }
        if (key == '\n') {
            if (p->validate && !p->validate(work, p->arg)) continue;
            snprintf(buf, size, "%s", work);
            result = 1;
            break;
        }
        if (!p->edit) {
            int all = edit.anchor != edit.caret;
            ui_line_edit_key(key, mods, work, cap, &edit.caret, &all, p->line_flags, NULL);
            edit.anchor = all ? 0 : edit.caret;
        }
    }
    if (spec.flags & UI_EDIT_PASSWORD) ui_edit_wipe(&edit);
    if (work != stack) free(work);
    screen_cursor(CURSOR_ARROW);
    return result;
}

/* Dialog measure and draw walk exactly the same lines. */
static size_t dialog_line(const char *text, int cols, int legacy, size_t *next)
{
    if (!legacy) return ui_wrap_cut(text, cols, 511, next);
    size_t span = strcspn(text, "\n");
    *next = span + (text[span] == '\n');
    return span > 511 ? 511 : span;
}

/* --- Modal button dialog / confirm --- */

int ui_ask_buttons_run(const struct ui_buttons *d)
{
    if (!d || !d->buttons || d->n <= 0) return -1;
    const char *bar_title = d->bar_title, *title = d->title, *text = d->text;
    const char *const *buttons = d->buttons;
    int n = d->n, sel = d->def >= 0 && d->def < n ? d->def : 0;
    int safe = d->cancel >= 0 && d->cancel < n ? d->cancel : -1;
    int explicit = d->flags & UI_ASK_EXPLICIT;
    if (explicit && safe >= 0) sel = safe;
    int output = screen_is_extended() ? screen_output_current() : 0;
    screen_cursor(CURSOR_ARROW);

    for (;;) {
        modal_frame(&d->modal, d->arg);
        int cols = screen_cols(), rows = screen_rows();
        int center = d->flags & UI_ASK_CENTER;
        int legacy = d->flags == 0 && !d->width;
        uint32_t bg = bar_title && !center ? c_bg() : c_panel();
        uint32_t fg = c_fg(), ac = c_accent(), on = c_on_accent(), at = c_acctext(), dim = c_dim();
        struct ui_rect box = { 0, 0, cols, rows };
        int top = 2;
        if (bar_title && !center) {
            screen_fill(0, 0, cols, rows, bg);
            screen_bar(bar_title, NULL);
        } else {
            if (center) {
                box.cols = base_clamp(d->width > 0 ? d->width : 64, 1, cols > 2 ? cols - 2 : 1);
                box.col = (cols - box.cols) / 2;
            }
            int nlines = legacy && (!text || !*text);
            for (const char *p = text; p && *p && nlines < rows; nlines++) {
                size_t next;
                dialog_line(p, box.cols - 4, legacy, &next);
                p += next;
                if (legacy && !*p && p[-1] == '\n') nlines++;
            }
            box.rows = base_clamp(nlines + (legacy ? 6 : 8), 1, rows > 2 ? rows - 2 : 1);
            box.row = (rows - box.rows) / 2;
            top = box.row + 1;
            screen_fill(box.col, box.row, box.cols, box.rows, bg);
        }
        int bottom = legacy ? rows : box.row + box.rows;
        ui_hits_clear();
        if (title) {
            char fit[512];
            ui_fit(fit, sizeof fit, title, box.cols - 4, 0);
            screen_text(box.col + 2, top++, fit, at, bg);
        }
        top++;
        for (const char *p = text; p && *p && top < bottom - (legacy ? 3 : 4);) {
            char line[512], fit[512];
            size_t next, len = dialog_line(p, box.cols - 4, legacy, &next);
            memcpy(line, p, len);
            line[len] = '\0';
            if (legacy) ui_fit(fit, sizeof fit, line, cols > 4 ? cols - 4 : 1, 0);
            screen_text(box.col + 2, top++, legacy ? fit : line, fg, bg);
            p += next;
        }
        top++;
        if (top > bottom - 2) top = bottom - 2;
        int x = box.col + 2;
        for (int i = 0; i < n; i++) {
            char name[256];
            const char *label = buttons[i];
            if (d->flags & UI_ASK_MNEMONIC) { ui_label_mnemonic(label, name, sizeof name); label = name; }
            int bw = ui_cells(label) + 4;
            if (x + bw > box.col + box.cols) break;
            uint32_t bfg = i == sel ? on : fg;
            uint32_t bbg = i == sel ? ac : c_sel();
            screen_fill(x, top, bw, 1, bbg);
            screen_text(x + 1, top, "[", bfg, bbg);
            screen_text(x + 2, top, label, bfg, bbg);
            screen_text(x + bw - 2, top, "]", bfg, bbg);
            ui_hit(x, top, bw, 1, HIT_BTN_BASE + i);
            x += bw + 1;
        }
        if (top + 2 < bottom) {
            const char *footer = d->footer ? d->footer : d->keys || explicit ? _("Esc: cancel") :
                _("Left/Right: choose   Enter: confirm   Esc: cancel");
            char fit[512];
            ui_fit(fit, sizeof fit, footer, box.cols - 4, 0);
            screen_text(box.col + 2, top + 2, fit, dim, bg);
        }
        struct ui_input in = modal_input(&d->modal, d->arg, 0);
        int key = in.key, mods = in.mods;
        struct ui_pointer ptr = in.pointer;
        enum ui_pointer_kind kind = in.pointer_kind;
        if (in.action == ACT_QUIT) return UI_FORM_QUIT;
        if (modal_idle(&in, d->on_help, d->arg)) continue;
        if (ptr.action == ACT_CANCEL) return explicit ? safe : d->cancel >= 0 ? d->cancel : -1;
        if (explicit && (key == '\n' || key == '\r')) return safe;
        const struct pointer_event *e = ptr.event;
        if ((d->flags & UI_ASK_OUTSIDE_CANCEL) && e && !e->cancelled && e->button && e->pressed &&
            (e->output != output || e->col < box.col || e->col >= box.col + box.cols ||
             e->row < box.row || e->row >= bottom)) return safe;
        if (kind == UI_POINTER_CLICK || kind == UI_POINTER_DOUBLE) {
            if (ptr.hit >= HIT_BTN_BASE && ptr.hit - HIT_BTN_BASE < n) return ptr.hit - HIT_BTN_BASE;
        }
        if (!d->keys && !explicit) {
            if (key == K_LEFT || ptr.action == ACT_PREV_FIELD) { sel = (sel + n - 1) % n; continue; }
            if (key == K_RIGHT || ptr.action == ACT_NEXT_FIELD) { sel = (sel + 1) % n; continue; }
            if (key == '\n' || key == ' ') return sel;
        }
        int literal = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR));
        if (literal && d->keys && d->yes_no && key == '\n') return d->def;
        if (key == K_POINTER || (!literal && (d->keys || explicit || (d->flags & UI_ASK_MNEMONIC)))) continue;
        for (int i = 0; i < n; i++) {
            int mnemonic = d->keys ? d->keys[i] : d->flags & UI_ASK_MNEMONIC ?
                           ui_label_mnemonic(buttons[i], NULL, 0) :
                           !explicit && key >= 'A' && key <= 'z' ? tolower((unsigned char)buttons[i][0]) : 0;
            if (mnemonic && mnemonic == key) return i;
            if (mnemonic > 0 && mnemonic < 0x80 && key > 0 && key < 0x80 &&
                (!d->keys || d->yes_no) && tolower(mnemonic) == tolower(key)) return i;
        }
    }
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

static int pick_heading(int i, void *arg)
{
    return ((struct ui_pick_state *)arg)->items[i].item < 0;
}

static ui_row_id pick_id(int i, void *arg)
{
    return ((struct ui_pick_state *)arg)->items[i].id;
}

static void pick_draw_row(int i, struct ui_rect area, int selected, void *arg)
{
    const struct ui_pick_state *s = arg;
    const struct ui_pick *p = s->pick;
    const struct ui_pick_row *row = &s->items[i];
    uint32_t bg = selected ? c_accent() : c_bg(), fg = selected ? c_on_accent() : c_fg();
    if (row->heading) {
        if (p->draw_row) p->draw_row(-1, row->heading, 0, 0, area, p->arg);
        else ui_kv_draw(&(struct ui_kv_row){ .value = row->heading, .indent = 2,
                        .kind = UI_KV_HEADING }, area, fg, bg, screen_text);
        return;
    }
    char buf[256];
    const char *label = p->label(row->item, buf, sizeof buf, p->arg);
    int current = (p->current && *p->current == row->item) || (p->is_current && p->is_current(row->item, p->arg));
    screen_fill(area.col, area.row, area.cols, 1, bg);
    if (p->draw_row) p->draw_row(row->item, label ? label : "", selected, current, area, p->arg);
    else {
        char line[320], fit[320];
        snprintf(line, sizeof line, "%s%s", label ? label : "", current ? _("   (now)") : "");
        ui_fit(fit, sizeof fit, line, area.cols > 6 ? area.cols - 6 : 1, 0);
        screen_text(area.col + 4, area.row, fit, fg, bg);
    }
}

int ui_pick_draw(const struct ui_pick *p, struct ui_pick_state *s)
{
    int total = p->count_fn ? p->count_fn(p->arg) : p->count;
    if (total < 0) total = 0;
    if (total > INT_MAX / 2 || (total > 0 && !p->label)) return 0;
    size_t capacity = (size_t)total * 2;
    if (capacity > s->capacity) {
        struct ui_pick_row *items = reallocarray(s->items, capacity, sizeof *items);
        if (!items) return 0;
        s->items = items;
        s->capacity = capacity;
    }
    const char *filter = p->query ? p->query->text : s->filter;
    int filtered = p->filterable || p->query;
    ui_row_id scope = s->depth ? s->path[s->depth - 1] : 0;
    int n = 0, ordinal = 0, old = 0;
    if (s->initialized && !p->id && !p->child_scope && s->list.selected > 0) {
        for (int i = 0; i < s->list.selected && i < s->list.count; i++) old += s->items[i].item >= 0;
    }
    const char *previous = NULL;
    for (int i = 0; i < total; i++) {
        char buf[256];
        if (p->in_scope && !p->in_scope(i, scope, p->arg)) continue;
        if (filtered && *filter && !(p->match ? p->match(i, filter, p->arg) :
            str_find_ci(p->label(i, buf, sizeof buf, p->arg), filter) != NULL)) continue;
        const char *group = p->group ? p->group(i, p->arg) : NULL;
        if (group && (!previous || strcmp(group, previous))) s->items[n++] = (struct ui_pick_row){ -1, group, 0 };
        if ((!s->initialized && p->initial == i) ||
            (s->initialized && !p->id && !p->child_scope && ordinal <= old)) s->list.selected = n;
        s->items[n++] = (struct ui_pick_row){ i, NULL, p->id ? p->id(i, p->arg) : (ui_row_id)i + 1 };
        previous = group;
        ordinal++;
    }
    s->initialized = 1;
    struct ui_rect box = p->bounds;
    int cols = screen_cols(), rows = screen_rows(), overlay = box.cols > 0 && box.rows > 0;
    if (!overlay) box = (struct ui_rect){ 0, 0, cols, rows };
    else {
        box.col = base_clamp(box.col, 0, cols > 0 ? cols - 1 : 0);
        box.row = base_clamp(box.row, 0, rows > 0 ? rows - 1 : 0);
        if (box.cols > cols - box.col) box.cols = cols - box.col;
        if (box.rows > rows - box.row) box.rows = rows - box.row;
    }
    int list_y = box.row + 3 + !!p->subtitle + filtered;
    int foot = box.row + box.rows - (p->show_back ? 3 : 2);
    int height = foot > list_y ? foot - list_y : !overlay;
    s->list.area = (struct ui_rect){ box.col, list_y, box.cols, height };
    s->list.count = n;
    s->list.heading_of = pick_heading;
    s->list.id = p->id || p->child_scope ? pick_id : NULL;
    s->list.flags = UI_LIST_KEEP_HEADING;
    s->list.arg = s;
    s->list.draw = pick_draw_row;
    s->pick = p;
    uint32_t bg = c_bg();
    screen_fill(box.col, box.row, box.cols, box.rows, bg);
    if (!overlay && p->bar_title) screen_bar(p->bar_title, NULL);
    ui_hits_clear();
    int y = box.row + 2;
    if (p->title) ui_kv_draw(&(struct ui_kv_row){ .value = p->title, .indent = 2, .kind = UI_KV_HEADING },
                            (struct ui_rect){ box.col, y++, box.cols, 1 }, c_fg(), bg, screen_text);
    if (p->subtitle) ui_kv_draw(&(struct ui_kv_row){ .value = p->subtitle, .indent = 2 },
                               (struct ui_rect){ box.col, y++, box.cols, 1 }, c_dim(), bg, screen_text);
    if (p->query) ui_edit_draw(p->query, (struct ui_rect){ box.col + 2, y, box.cols - 4, 1 },
                              c_fg(), c_sel(), c_on_accent(), c_accent());
    else if (filtered) {
        char fl[160];
        snprintf(fl, sizeof fl, _("Filter: %s_"), filter);
        ui_kv_draw(&(struct ui_kv_row){ .value = fl, .indent = 2 }, (struct ui_rect){ box.col, y, box.cols, 1 }, c_fg(), bg, screen_text);
    }
    if (!n && height) ui_kv_draw(&(struct ui_kv_row){ .value = p->empty ? p->empty : _("Nothing matches."), .indent = 4 },
                                 (struct ui_rect){ box.col, list_y, box.cols, 1 }, c_dim(), bg, screen_text);
    ui_list_draw(&s->list);
    if (foot > list_y) ui_kv_draw(&(struct ui_kv_row){ .indent = 2,
              .value = p->footer ? p->footer : _("Up/Down: move   Enter: choose   Esc: back") },
              (struct ui_rect){ box.col, foot, box.cols, 1 }, c_dim(), bg, screen_text);
    if (p->show_back && box.rows > 2 && ui_cells(_("Back")) + 4 <= box.cols)
        ui_button(box.col + 2, box.row + box.rows - 2, _("Back"), HIT_BACK);
    return 1;
}

int ui_pick_step(const struct ui_pick *p, struct ui_pick_state *s, const struct ui_input *in, int *chosen)
{
    int selected = s->list.selected;
    int item = selected >= 0 && selected < s->list.count ? s->items[selected].item : -1;
    int key = in->key, action = in->action;
    if (action == ACT_QUIT) return UI_FORM_QUIT;
    if (p->on_event) {
        int r = p->on_event(in, item, p->arg);
        if (r) return r == UI_FORM_QUIT ? r : r < 0 ? 0 : 2;
    }
    if (!key || key == K_REPAINT || key == K_SHOWN) return 2;
    int click = in->pointer_kind == UI_POINTER_CLICK || in->pointer_kind == UI_POINTER_DOUBLE;
    if (action == ACT_CANCEL || (click && p->show_back && in->pointer.hit == HIT_BACK)) {
        if (action == ACT_CANCEL && ((p->query && p->query->text[0]) || (p->filterable && s->filter[0]))) {
            if (p->query) ui_edit_reset(p->query, "");
            s->filter[0] = '\0';
        } else if (s->depth) {
            s->depth--;
            s->list.selected = s->list.top = 0;
            s->list.selected_id = s->path_focus[s->depth];
            return 2;
        } else return 0;
        s->list.selected = s->list.top = 0;
        s->list.selected_id = 0;
        return 2;
    }
    if (action == ACT_HELP && p->on_help) { p->on_help(p->arg); return 2; }
    if (p->query && key == '\n' && p->query->spec &&
        (p->query->spec->flags & UI_EDIT_SHIFT_ENTER) && (in->mods & KEYS_SHIFT) && ui_edit_step(p->query, in)) return 2;
    struct ui_input nav = *in;
    nav.action = ACT_NONE;
    int before_nav = s->list.selected;
    int moved = ui_list_step(&s->list, &nav);
    if ((key == K_UP || key == K_DOWN) && before_nav == s->list.selected) moved = 0;
    int accept = key == '\n' || (click && moved && (p->single_click || in->pointer_kind == UI_POINTER_DOUBLE));
    if (accept && s->list.selected >= 0 && s->list.selected < s->list.count) {
        item = s->items[s->list.selected].item;
        ui_row_id child = item >= 0 && p->child_scope ? p->child_scope(item, p->arg) : 0;
        if (child) {
            if (s->depth >= sizeof s->path / sizeof s->path[0]) return 2;
            s->path_focus[s->depth] = s->list.selected_id;
            s->path[s->depth++] = child;
            if (p->query) ui_edit_reset(p->query, "");
            s->filter[0] = '\0';
            s->list.selected = s->list.top = 0;
            s->list.selected_id = 0;
            return 2;
        }
        if (item < 0) return 2;
        int r = p->on_accept ? p->on_accept(item, key, in->mods, p->arg) : 1;
        if (r == 1 && chosen) *chosen = item;
        return r == 1 || r == UI_FORM_QUIT ? r : r < 0 ? 0 : 2;
    }
    if (moved || (key == K_POINTER && !p->query)) return 2;
    if (key != K_POINTER && p->on_key) {
        int r = p->on_key(key, in->mods, item, p->arg);
        if (r) return r == UI_FORM_QUIT ? r : r < 0 ? 0 : 2;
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
    return 2;
}

void ui_pick_dispose(struct ui_pick_state *s)
{
    free(s->items);
    *s = (struct ui_pick_state){0};
}

int ui_pick_run(const struct ui_pick *p, int *chosen)
{
    if (!p || (!p->count_fn && p->count < 0)) return 0;
    struct ui_pick_state s = {0};
    int result = 0;
    screen_cursor(CURSOR_ARROW);
    for (;;) {
        modal_frame(&p->modal, p->arg);
        if (!ui_pick_draw(p, &s)) break;
        struct ui_input in = modal_input(&p->modal, p->arg, !p->filterable && !p->query);
        result = ui_pick_step(p, &s, &in, chosen);
        if (result != 2) break;
        result = 0;
    }
    ui_pick_dispose(&s);
    return result;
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
            .ival = integer && s->size == sizeof(int) ? value : NULL,
            .min = s->min, .max = s->max, .step = s->step, .choices = s->options,
            .nchoices = s->noptions, .empty_hint = s->hint, .readonly = !!(s->flags & UI_FIELD_READONLY),
        };
    }
    return n;
}

void ui_field_format(const struct ui_field *fld, int idx, int lw, void *arg,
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
    case UI_FIELD_TEXT: {
        const char *text = fld->text && fld->text[0] ?
            (masked ? "********" : fld->text) :
            (fld->empty_hint ? fld->empty_hint : _("(none)"));
        snprintf(val, sizeof val, "%s%s", text, fld->readonly ? _("  (fixed)") : "");
        break;
    }
    case UI_FIELD_TOGGLE: {
        int on = fld->ival && *fld->ival;
        snprintf(val, sizeof val, "< %s >",
                 on ? (fld->on_label ? fld->on_label : _("ON"))
                    : (fld->off_label ? fld->off_label : _("OFF")));
        break;
    }
    case UI_FIELD_INT:
        snprintf(val, sizeof val, "< %d%s >", fld->ival ? *fld->ival : 0, fld->unit ? fld->unit : "");
        break;
    case UI_FIELD_CHOICE: {
        int v = fld->ival ? *fld->ival : 0;
        const char *c = (fld->choices && v >= 0 && v < fld->nchoices) ? fld->choices[v] : "";
        snprintf(val, sizeof val, "< %s >", c);
        break;
    }
    case UI_FIELD_ACTION:
    case UI_FIELD_STATIC:
        snprintf(val, sizeof val, "%s", fld->empty_hint ? fld->empty_hint : "");
        break;
    default:
        val[0] = '\0';
        break;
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
    if (fld->kind == UI_FIELD_TOGGLE && fld->ival) {
        *fld->ival = !*fld->ival;
    } else if (fld->kind == UI_FIELD_CHOICE && fld->ival && fld->nchoices > 0) {
        int step = dir < 0 ? fld->nchoices - 1 : 1;
        int value = (int)(((int64_t)*fld->ival + step) % fld->nchoices);
        *fld->ival = value < 0 ? value + fld->nchoices : value;
    } else if (fld->kind == UI_FIELD_INT && fld->ival) {
        int64_t val = *fld->ival;
        if (dir) val += (int64_t)dir * (fld->step > 0 ? fld->step : 1);
        else {
            struct ui_prompt p = prompt ? *prompt : (struct ui_prompt){0};
            p.title = spec && spec->prompt ? spec->prompt : fld->label;
            p.hint = fld->unit;
            p.select_all = 1;
            p.line_flags = 0;
            char num[32], *end;
            snprintf(num, sizeof num, "%d", *fld->ival);
            int r = ui_prompt_line(&p, num, sizeof num);
            if (r != 1) return r == UI_FORM_QUIT ? r : 1;
            val = strtol(num, &end, 10);
            if (end == num || *end) return 1;
        }
        if (val < fld->min) val = fld->min;
        if (val > fld->max) val = fld->max;
        *fld->ival = (int)val;
    } else if (fld->kind == UI_FIELD_TEXT && fld->text && !dir) {
        struct ui_prompt p = prompt ? *prompt : (struct ui_prompt){0};
        p.title = spec && spec->prompt ? spec->prompt : fld->label;
        p.hint = fld->empty_hint;
        p.line_flags = fld->text_flags;
        p.edit = spec ? spec->edit : NULL;
        if (spec && spec->edit) p.arg = fld->spec_arg;
        if (ui_prompt_line(&p, fld->text, fld->text_size) == UI_FORM_QUIT) return UI_FORM_QUIT;
    } else return 0;
    return 1;
}

int ui_form_run(const struct ui_form *f)
{
    if (!f || (!f->fields && !f->rebuild)) return 0;
    struct ui_field dyn[UI_FORM_MAX_FIELDS];
    int sel = f->initial_sel > 0 ? f->initial_sel : 0;
    int top = 0, focused = 0;
    int lw = f->label_width > 0 ? f->label_width : 22;
    screen_cursor(CURSOR_ARROW);

    for (;;) {
        modal_frame(&f->modal, f->arg);
        struct ui_field *fields = f->fields;
        int n = f->nfields;
        if (f->rebuild) {
            memset(dyn, 0, sizeof dyn);
            n = base_clamp(f->rebuild(dyn, UI_FORM_MAX_FIELDS, f->arg), 0, UI_FORM_MAX_FIELDS);
            fields = dyn;
            for (int i = 0; focused && i < n; i++) {
                if (fields[i].id == focused) { sel = i; break; }
            }
        }
        int ninfo = 0;
        for (int i = 0; i < 3; i++) if (f->info[i]) ninfo++;

        uint32_t bg = c_bg(), fg = c_fg(), dim = c_dim(), ac = c_accent(), on = c_on_accent();
        uint32_t at = c_acctext(), sb = c_sel();
        struct ui_rect canvas = modal_canvas(f->bar_title, bg);
        int cols = canvas.cols, rows = canvas.rows, list_y = 3 + ninfo;
        int notice_row = rows - (f->show_back ? 4 : 3), foot_row = notice_row + 1;
        int height = notice_row > list_y ? notice_row - list_y : 1;
        sel = n > 0 ? base_clamp(sel, 0, n - 1) : 0;
        top = base_clamp(top, sel >= height ? sel - height + 1 : 0, sel);
        focused = n > 0 ? fields[sel].id : 0;

        if (ninfo > 0) {
            screen_fill(0, 2, cols, ninfo, sb);
            int iy = 2;
            for (int i = 0; i < 3; i++) {
                if (!f->info[i]) continue;
                char fit[320];
                ui_fit(fit, sizeof fit, f->info[i], cols > 4 ? cols - 4 : 1, 0);
                screen_text(2, iy++, fit, i == 0 ? fg : dim, sb);
            }
        }

        for (int r = 0; r < height && top + r < n; r++) {
            int idx = top + r, y = list_y + r, cur = idx == sel;
            char line[384], fit[384];
            enum theme_role role = THEME_FG;
            ui_field_format(&fields[idx], idx, lw, f->arg, line, sizeof line, &role);
            ui_fit(fit, sizeof fit, line, cols > 5 ? cols - 5 : 1, 0);
            uint32_t rfg = cur ? on : theme_rgb(role, fg);
            uint32_t rbg = cur ? ac : bg;
            screen_fill(0, y, cols, 1, rbg);
            screen_text(3, y, fit, rfg, rbg);
            ui_hit(0, y, cols, 1, idx);
        }

        if (f->notice && f->notice[0] && notice_row > list_y) {
            char fit[320];
            ui_fit(fit, sizeof fit, f->notice, cols > 4 ? cols - 4 : 1, 0);
            screen_text(2, notice_row, fit, at, bg);
        }
        if (foot_row > list_y) {
            const char *ft = f->footer ? f->footer :
                _("Up/Down: move   Left/Right: change   Enter: edit/save   Esc: cancel");
            screen_text(2, foot_row, ft, at, bg);
        }
        if (f->show_back) draw_back_btn(rows - 2);
        struct ui_input in = modal_input(&f->modal, f->arg, 1);
        int key = in.key, mods = in.mods;
        if (in.action == ACT_QUIT) return UI_FORM_QUIT;
        if (modal_idle(&in, f->on_help, f->arg)) continue;
        if (in.action == ACT_CANCEL) {
            struct ui_field *fld = n > 0 ? &fields[sel] : NULL;
            int r = ui_field_step(fld, UI_FIELD_CANCEL, &in, NULL);
            if (r == 1) continue;
            return r == UI_FORM_QUIT ? r : 0;
        }

        int activate = key == '\n' || key == ' ', dir = (key == K_RIGHT) - (key == K_LEFT);
        struct ui_list list = { .area = { 0, list_y, cols, height }, .count = n, .selected = sel, .top = top };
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
        top = base_clamp(top, sel >= height ? sel - height + 1 : 0, sel);
        struct ui_field *fld = n > 0 ? &fields[sel] : NULL;
        focused = fld ? fld->id : 0;
        if (moved) continue;

        int r = f->on_action ? f->on_action(focused, key, mods, dir, f->arg) : 0;
        if (!r && (activate || dir) && fld && fld->on_act)
            r = fld->on_act(sel, activate ? '\n' : key, dir, f->arg);
        if (!r && !activate && !dir && f->on_key) r = f->on_key(key, mods, sel, f->arg);
        if (r < 0) return r == UI_FORM_QUIT ? r : 0;
        if (r == 2) {
            if (!f->validate || f->validate(f->arg)) return 1;
        }
        if (r || !fld) continue;
        enum ui_field_event event;
        if (activate) event = fld->kind == UI_FIELD_SUBMIT ? UI_FIELD_SAVE : UI_FIELD_ENTER;
        else if (dir) event = dir < 0 ? UI_FIELD_ADJUST_LEFT : UI_FIELD_ADJUST_RIGHT;
        else if (fld->spec && (in.action == ACT_DELETE || in.action == ACT_DELETE_PERMANENT)) event = UI_FIELD_DELETE;
        else if (fld->spec && in.action == ACT_SAVE) event = UI_FIELD_SAVE;
        else continue;
        if (fld->readonly && activate && fld->kind == UI_FIELD_SUBMIT) continue;
        struct ui_prompt pr = { .bar_title = f->bar_title, .on_help = f->on_help, .arg = f->arg };
        r = ui_field_step(fld, event, &in, &pr);
        if (r < 0) return r == UI_FORM_QUIT ? r : 0;
        if (r == 2 && (!f->validate || f->validate(f->arg)) && (!f->on_submit || f->on_submit(f->arg))) return 1;
    }
}

/* --- Scrollable, copyable text viewer --- */

static struct ui_kv_row text_view_line(int i, char *buf, size_t size, void *arg)
{
    const char *s = ((const char **)arg)[i];
    size_t span = strcspn(s, "\n");
    size_t n = ui_cut(s, INT_MAX, span < size ? span : size - 1);
    memcpy(buf, s, n);
    buf[n] = '\0';
    return (struct ui_kv_row){ .value = buf, .indent = 2, .right_pad = 2 };
}

static void text_view_notice(int status, const char *msg, void *arg)
{
    (void)status;
    base_copy_z(arg, 160, msg);
}

int ui_text_view(const char *bar_title, const char *title, const char *text,
                 const char *copy_text, void (*on_help)(void *arg), void *arg)
{
    const char *src = text ? text : "";
    int nlines = 1;
    for (const char *s = src; (s = strchr(s, '\n')); s++) {
        if (nlines == INT_MAX) return 0;
        nlines++;
    }
    const char **starts = reallocarray(NULL, (size_t)nlines, sizeof *starts);
    if (!starts) return 0;
    starts[0] = src;
    for (int i = 1; i < nlines; i++) starts[i] = strchr(starts[i - 1], '\n') + 1;
    struct ui_pane pane = { .nlines = nlines, .hit = -102, .line = text_view_line, .arg = starts,
        .flags = UI_PANE_WHEEL_OUTSIDE, .put = textsel_put };
    const char *fallback = copy_text && *copy_text ? copy_text : src;
    char notice[160] = "";
    int result = 0;
    textsel_clear();
    screen_cursor(CURSOR_TEXT);
    for (;;) {
        pane.bg = c_bg();
        pane.fg = c_fg();
        struct ui_rect canvas = modal_canvas(bar_title, pane.bg);
        int rows = canvas.rows, body = title ? 3 : 2;
        pane.area = (struct ui_rect){ 0, body, canvas.cols, rows > body + 3 ? rows - body - 3 : 1 };
        if (title) screen_text(2, 2, title, c_acctext(), pane.bg);
        int top = pane.top;
        textsel_frame();
        ui_pane_draw(&pane);
        if (top != pane.top) textsel_clear();
        textsel_draw(c_on_accent(), c_accent());
        if (notice[0] && rows >= 4) screen_text(2, rows - 3, notice, c_acctext(), pane.bg);
        if (rows >= 2) {
            int x = ui_button(2, rows - 2, _("Back"), HIT_BACK);
            if (copy_text && *copy_text) x = ui_button(x, rows - 2, _("Copy"), HIT_COPY);
            screen_text(x + 1, rows - 2, _("Up/Down/PgUp/PgDn   Ctrl+C: copy   Esc: back"), c_dim(), pane.bg);
        }
        struct ui_input in = modal_input(NULL, NULL, 0);
        struct ui_pointer ptr = in.pointer;
        enum ui_pointer_kind kind = in.pointer_kind;
        if (in.action == ACT_QUIT) { result = UI_FORM_QUIT; break; }
        if (modal_idle(&in, on_help, arg)) continue;
        int click = kind == UI_POINTER_CLICK || kind == UI_POINTER_DOUBLE;
        if (click && ptr.hit == HIT_BACK) break;
        if (ptr.action == ACT_COPY || (click && ptr.hit == HIT_COPY)) {
            char *selected = ptr.action == ACT_COPY ? textsel_get() : NULL;
            textsel_copy(0, selected ? selected : fallback, notice, sizeof notice);
            free(selected);
            continue;
        }
        if (ptr.event) {
            const struct pointer_event *e = ptr.event;
            int ts = TEXTSEL_NONE;
            if (kind == UI_POINTER_NONE && e->button == BTN_LEFT && !e->pressed) {
                struct pointer_event cancel = *e;
                cancel.cancelled = 1;
                ts = textsel_pointer(&cancel, 0);
            } else if (kind != UI_POINTER_NONE && (!e->wheel || e->cancelled)) {
                ts = textsel_pointer_copy(e, ptr.hit == pane.hit, text_view_notice, notice);
            }
            if (ts != TEXTSEL_NONE) continue;
        }
        top = pane.top;
        enum ui_pane_result r = ui_pane_key(&pane, in.key, in.mods);
        if (r == UI_PANE_BACK && !textsel_active()) break;
        if (r == UI_PANE_BACK || top != pane.top) textsel_clear();
    }
    textsel_clear();
    free(starts);
    screen_cursor(CURSOR_ARROW);
    return result;
}
