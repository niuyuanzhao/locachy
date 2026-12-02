/* Generic UI widgets shared by framebuffer and window programs (ui-form.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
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
    if (row >= 1 && row < screen_rows()) {
        ui_button(2, row, _("Back"), HIT_BACK);
    }
}

static int back_clicked(const struct pointer_event *e)
{
    return e && e->button == BTN_LEFT && e->pressed &&
           ui_hit_at(e->col, e->row) == HIT_BACK;
}

/* Ctrl+Q, Alt+F4 or the window's close (K_CLOSE): UI_FORM_QUIT. The caller
 * leaves, or calls key_close_kept() itself when it stays open (base.h). */
static int check_quit(int key, int act)
{
    return key == K_CLOSE || act == ACT_QUIT;
}

/* --- Toasts --- */

void ui_toast_set(struct ui_toast *t, const char *msg, double seconds)
{
    if (!t) return;
    if (!msg || !msg[0]) {
        t->text[0] = '\0';
        t->until = 0.0;
        return;
    }
    snprintf(t->text, sizeof t->text, "%s", msg);
    t->until = uptime() + (seconds > 0.0 ? seconds : 2.5);
}

void ui_toast_clear(struct ui_toast *t)
{
    if (!t) return;
    t->text[0] = '\0';
    t->until = 0.0;
}

int ui_toast_active(const struct ui_toast *t)
{
    if (!t || !t->text[0]) return 0;
    return uptime() < t->until;
}

int ui_toast_timeout_ms(const struct ui_toast *t, int max_ms)
{
    if (!ui_toast_active(t)) return max_ms;
    double rem = (t->until - uptime()) * 1000.0;
    int ms = rem < 10.0 ? 10 : (int)rem + 1;
    return (max_ms >= 0 && max_ms < ms) ? max_ms : ms;
}

void ui_toast_draw(const struct ui_toast *t, int row)
{
    if (!ui_toast_active(t)) return;
    int cols = screen_cols(), rows = screen_rows();
    if (cols <= 2 || row < 0 || row >= rows) return;
    char fit[256];
    ui_fit(fit, sizeof fit, t->text, cols - 4, 0);
    int w = ui_cells(fit) + 2;
    int x = cols > w ? (cols - w) / 2 : 0;
    uint32_t bg = c_accent(), fg = c_on_accent();
    screen_fill(x, row, w, 1, bg);
    screen_text(x + 1, row, fit, fg, bg);
}

/* --- Single-line modal text prompt --- */

/* The first byte of s from which the cursor at pos (a character boundary) still
 * fits in avail cells, the cursor's own cell included. */
static size_t view_start(const char *s, size_t pos, int avail)
{
    size_t start = pos;
    int cells = 0;
    while (start > 0) {
        size_t prev = start - 1;
        while (prev > 0 && ((unsigned char)s[prev] & 0xC0) == 0x80) prev--;
        char ch[8];
        size_t clen = start - prev;
        if (clen >= sizeof ch) clen = sizeof ch - 1;
        memcpy(ch, s + prev, clen);
        ch[clen] = '\0';
        int w = ui_cells(ch);
        if (cells + w + 1 > avail) break;
        cells += w;
        start = prev;
    }
    return start;
}

int ui_prompt_line(const struct ui_prompt *p, char *buf, size_t size)
{
    if (!p || !buf || size < 2) return 0;
    char work[1024];
    size_t cap = size < sizeof work ? size : sizeof work;
    snprintf(work, cap, "%s", buf);
    size_t pos = strlen(work);
    int all = p->select_all && pos > 0 ? 1 : 0;
    screen_cursor(CURSOR_TEXT);

    for (;;) {
        int cols = screen_cols(), rows = screen_rows();
        uint32_t bg = p->bar_title ? c_bg() : c_panel();
        uint32_t fg = c_fg(), dim = c_dim(), ac = c_accent(), on = c_on_accent(), at = c_acctext();
        int top = 0, box_h = rows;
        if (p->bar_title) {
            screen_fill(0, 0, cols, rows, bg);
            screen_bar(p->bar_title, NULL);
            top = 3;
        } else {
            box_h = p->hint ? 5 : 4;
            top = rows > box_h ? rows - box_h : 0;
            screen_fill(0, top, cols, box_h, bg);
        }
        ui_hits_clear();
        if (p->title) screen_text(2, top, p->title, at, bg);
        int edit_row = top + 2;
        if (p->hint && p->bar_title) {
            screen_text(2, top + 1, p->hint, dim, bg);
            edit_row = top + 3;
        } else if (p->hint) {
            screen_text(2, top + 1, p->hint, dim, bg);
            edit_row = top + 2;
        }
        char disp[1024], masked[1024];
        const char *shown_src = work;
        size_t shown_pos = pos;
        if (p->line_flags & UI_LINE_HIDDEN) {
            size_t n = strlen(work);
            if (n >= sizeof masked) n = sizeof masked - 1;
            memset(masked, '*', n);
            masked[n] = '\0';
            shown_src = masked;
            if (shown_pos > n) shown_pos = n;
        }
        int avail = cols > 6 ? cols - 6 : 1;
        size_t view_off = view_start(shown_src, shown_pos, avail);
        size_t cut = ui_cut(shown_src + view_off, avail, sizeof disp - 1);
        memcpy(disp, shown_src + view_off, cut);
        disp[cut] = '\0';
        uint32_t field_bg = all ? ac : c_sel();
        uint32_t field_fg = all ? on : fg;
        screen_fill(2, edit_row, avail + 2, 1, c_sel());
        if (all && disp[0]) {
            int dw = ui_cells(disp);
            screen_fill(3, edit_row, dw, 1, field_bg);
        }
        screen_text(3, edit_row, disp, field_fg, field_bg);
        /* Draw cursor cell when not select-all. */
        if (!all) {
            char before[1024];
            size_t blen = shown_pos >= view_off ? shown_pos - view_off : 0;
            if (blen >= sizeof before) blen = sizeof before - 1;
            memcpy(before, shown_src + view_off, blen);
            before[blen] = '\0';
            int cx = 3 + ui_cells(before);
            if (cx < cols - 1) {
                char under[8] = " ";
                if (shown_src[shown_pos]) {
                    size_t clen = 1;
                    while (shown_src[shown_pos + clen] && ((unsigned char)shown_src[shown_pos + clen] & 0xC0) == 0x80 && clen < 4) clen++;
                    memcpy(under, shown_src + shown_pos, clen);
                    under[clen] = '\0';
                }
                screen_text(cx, edit_row, under, on, ac);
            }
        }
        int foot = p->bar_title ? rows - 2 : top + box_h - 1;
        if (foot > edit_row && foot < rows) {
            screen_text(2, foot, _("Enter: confirm   Esc: cancel"), dim, bg);
        }
        screen_flush();

        int key = key_get(), mods = keys_modifiers(), act = key_action(key, mods);
        if (check_quit(key, act)) {
            screen_cursor(CURSOR_ARROW);
            return UI_FORM_QUIT;
        }
        if (key == K_REPAINT || key == K_SHOWN) continue;
        if (act == ACT_CANCEL) {
            screen_cursor(CURSOR_ARROW);
            return 0;
        }
        if (act == ACT_HELP && p->on_help) {
            p->on_help(p->arg);
            continue;
        }
        if (key == '\n') {
            snprintf(buf, size, "%s", work);
            screen_cursor(CURSOR_ARROW);
            return 1;
        }
        ui_line_edit_key(key, mods, work, cap, &pos, &all, p->line_flags, NULL);
    }
}

/* --- Modal button dialog / confirm --- */

int ui_ask_buttons(const char *bar_title, const char *title, const char *text,
                   const char *const *buttons, int n, int def, int cancel,
                   void (*on_help)(void *arg), void *arg)
{
    if (!buttons || n <= 0) return -1;
    int sel = (def >= 0 && def < n) ? def : 0;
    screen_cursor(CURSOR_ARROW);

    for (;;) {
        int cols = screen_cols(), rows = screen_rows();
        uint32_t bg = bar_title ? c_bg() : c_panel();
        uint32_t fg = c_fg(), ac = c_accent(), on = c_on_accent(), at = c_acctext(), dim = c_dim();
        int top = 2;
        if (bar_title) {
            screen_fill(0, 0, cols, rows, bg);
            screen_bar(bar_title, NULL);
        } else {
            int nlines = 1;
            for (const char *s = text; s && *s; s++) if (*s == '\n') nlines++;
            int box_h = nlines + 6;
            if (box_h > rows - 2) box_h = rows - 2;
            top = rows > box_h ? (rows - box_h) / 2 : 1;
            screen_fill(0, top, cols, box_h, bg);
            top++;
        }
        ui_hits_clear();
        if (title) screen_text(2, top++, title, at, bg);
        top++;
        if (text) {
            const char *p = text;
            while (*p && top < rows - 3) {
                const char *nl = strchr(p, '\n');
                size_t len = nl ? (size_t)(nl - p) : strlen(p);
                char line[512];
                if (len >= sizeof line) len = sizeof line - 1;
                memcpy(line, p, len);
                line[len] = '\0';
                char fit[512];
                ui_fit(fit, sizeof fit, line, cols > 4 ? cols - 4 : 1, 0);
                screen_text(2, top++, fit, fg, bg);
                p = nl ? nl + 1 : p + len;
            }
        }
        top++;
        if (top > rows - 2) top = rows - 2;
        int x = 2;
        for (int i = 0; i < n; i++) {
            int bw = ui_cells(buttons[i]) + 4;
            if (x + bw > cols) break;
            uint32_t bfg = i == sel ? on : fg;
            uint32_t bbg = i == sel ? ac : c_sel();
            screen_fill(x, top, bw, 1, bbg);
            screen_text(x + 1, top, "[", bfg, bbg);
            screen_text(x + 2, top, buttons[i], bfg, bbg);
            screen_text(x + bw - 2, top, "]", bfg, bbg);
            ui_hit(x, top, bw, 1, HIT_BTN_BASE + i);
            x += bw + 1;
        }
        if (top + 2 < rows) {
            screen_text(2, top + 2, _("Left/Right: choose   Enter: confirm   Esc: cancel"), dim, bg);
        }
        screen_flush();

        int key = key_get(), mods = keys_modifiers(), act = key_action(key, mods);
        if (check_quit(key, act)) return UI_FORM_QUIT;
        if (key == K_REPAINT || key == K_SHOWN) continue;
        if (act == ACT_HELP && on_help) { on_help(arg); continue; }
        if (act == ACT_CANCEL) return cancel >= 0 ? cancel : -1;
        if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (e && e->button == BTN_LEFT && e->pressed) {
                int h = ui_hit_at(e->col, e->row);
                if (h >= HIT_BTN_BASE && h < HIT_BTN_BASE + n) return h - HIT_BTN_BASE;
            }
            continue;
        }
        if (key == K_LEFT || act == ACT_PREV_FIELD) sel = (sel + n - 1) % n;
        else if (key == K_RIGHT || act == ACT_NEXT_FIELD) sel = (sel + 1) % n;
        else if (key == '\n' || key == ' ') return sel;
        else if (key >= 'A' && key <= 'z') {
            int low = tolower((unsigned char)key);
            for (int i = 0; i < n; i++) {
                if (buttons[i][0] && tolower((unsigned char)buttons[i][0]) == low) return i;
            }
        }
    }
}

int ui_confirm(const char *bar_title, const char *title, const char *text,
               const char *yes_label, const char *no_label)
{
    const char *btns[2] = { yes_label ? yes_label : _("Yes"), no_label ? no_label : _("No") };
    int r = ui_ask_buttons(bar_title, title, text, btns, 2, 1, 1, NULL, NULL);
    if (r == UI_FORM_QUIT) return UI_FORM_QUIT;
    return r == 0 ? 1 : 0;
}

/* --- Generic scrollable list picker --- */

int ui_pick_run(const struct ui_pick *p, int *chosen)
{
    if (!p || (!p->count_fn && p->count < 0)) return 0;
    int cap = 0;
    int *match = NULL;
    char filter[128] = "";
    int sel = 0, top = 0, init_done = 0;
    screen_cursor(CURSOR_ARROW);

    for (;;) {
        int total = p->count_fn ? p->count_fn(p->arg) : p->count;
        if (total < 0) total = 0;
        if (total > 0 && !p->label) { free(match); return 0; }
        if (total > cap) {
            int ncap = total < 16 ? 16 : total;
            int *nm = realloc(match, (size_t)ncap * sizeof *nm);
            if (!nm) { free(match); return 0; }
            match = nm;
            cap = ncap;
        }
        int n = 0;
        char ibuf[256];
        for (int i = 0; i < total; i++) {
            int ok = 1;
            if (p->filterable && filter[0]) {
                if (p->match) {
                    ok = p->match(i, filter, p->arg);
                } else {
                    const char *lbl = p->label(i, ibuf, sizeof ibuf, p->arg);
                    ok = lbl && str_find_ci(lbl, filter) != NULL;
                }
            }
            if (ok) {
                if (!init_done && p->initial == i) sel = n;
                match[n++] = i;
            }
        }
        init_done = 1;

        int cols = screen_cols(), rows = screen_rows();
        int list_y = 3 + (p->subtitle ? 1 : 0) + (p->filterable ? 1 : 0);
        int bottom_pad = p->show_back ? 3 : 2;
        int height = rows - list_y - bottom_pad;
        if (height < 1) height = 1;
        if (sel >= n) sel = n > 0 ? n - 1 : 0;
        if (sel < 0) sel = 0;
        if (sel < top) top = sel;
        if (sel >= top + height) top = sel - height + 1;

        uint32_t bg = c_bg(), fg = c_fg(), dim = c_dim(), ac = c_accent(), on = c_on_accent(), at = c_acctext();
        screen_fill(0, 0, cols, rows, bg);
        if (p->bar_title) screen_bar(p->bar_title, NULL);
        ui_hits_clear();
        int y = 2;
        if (p->title) screen_text(2, y++, p->title, at, bg);
        if (p->subtitle) screen_text(2, y++, p->subtitle, dim, bg);
        if (p->filterable) {
            char fl[160];
            snprintf(fl, sizeof fl, _("Filter: %s_"), filter);
            screen_text(2, y++, fl, fg, bg);
        }
        if (n == 0) {
            screen_text(4, list_y, p->empty ? p->empty : _("Nothing matches."), dim, bg);
        }
        for (int k = 0; k < height && top + k < n; k++) {
            int idx = match[top + k], cur = top + k == sel;
            const char *lbl = p->label(idx, ibuf, sizeof ibuf, p->arg);
            char line[320], fit[320];
            snprintf(line, sizeof line, "%s%s", lbl ? lbl : "",
                     (p->is_current && p->is_current(idx, p->arg)) ? _("   (now)") : "");
            ui_fit(fit, sizeof fit, line, cols > 6 ? cols - 6 : 1, 0);
            screen_fill(0, list_y + k, cols, 1, cur ? ac : bg);
            screen_text(4, list_y + k, fit, cur ? on : fg, cur ? ac : bg);
            ui_hit(0, list_y + k, cols, 1, top + k);
        }
        int foot_row = rows - (p->show_back ? 3 : 2);
        if (foot_row > list_y) {
            const char *ft = p->footer ? p->footer : _("Up/Down: move   Enter: choose   Esc: back");
            screen_text(2, foot_row, ft, dim, bg);
        }
        if (p->show_back) draw_back_btn(rows - 2);
        screen_flush();

        int key = key_get(), mods = keys_modifiers();
        int act = p->filterable ? key_action(key, mods) : key_list_action(key, mods);
        if (check_quit(key, act)) {
            free(match);
            return UI_FORM_QUIT;
        }
        if (key == K_REPAINT || key == K_SHOWN) continue;
        if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (p->show_back && back_clicked(e)) {
                free(match);
                return 0;
            }
            if (e && e->wheel) {
                sel -= 3 * e->wheel;
                if (sel < 0) sel = 0;
                if (sel >= n) sel = n > 0 ? n - 1 : 0;
                continue;
            }
            if (e && e->button == BTN_LEFT && e->pressed) {
                int h = ui_hit_at(e->col, e->row);
                if (h >= 0 && h < n) {
                    sel = h;
                    if (e->clicks == 2) {
                        if (chosen) *chosen = match[sel];
                        free(match);
                        return 1;
                    }
                }
            }
            continue;
        }
        if (act == ACT_CANCEL) {
            if (p->filterable && filter[0]) {
                filter[0] = '\0';
                sel = top = 0;
                continue;
            }
            free(match);
            return 0;
        }
        if (act == ACT_HELP && p->on_help) { p->on_help(p->arg); continue; }
        if (key == '\n' && n > 0) {
            if (chosen) *chosen = match[sel];
            free(match);
            return 1;
        }
        if (key == K_UP && sel > 0) sel--;
        else if (key == K_DOWN && sel < n - 1) sel++;
        else if (key == K_PGUP) sel = sel > height ? sel - height : 0;
        else if (key == K_PGDN) sel = sel + height < n ? sel + height : (n > 0 ? n - 1 : 0);
        else if (key == K_BOL) sel = 0;
        else if (key == K_EOL && n > 0) sel = n - 1;
        else if (p->on_key) {
            int kr = p->on_key(key, mods, n > 0 ? match[sel] : -1, p->arg);
            if (kr == UI_FORM_QUIT) { free(match); return UI_FORM_QUIT; }
            if (kr < 0) { free(match); return 0; }
            if (kr > 0) continue;
        }
        if (p->filterable) {
            size_t len = strlen(filter);
            if (key == '\b' && len > 0) {
                while (len > 1 && ((unsigned char)filter[len - 1] & 0xC0) == 0x80) len--;
                filter[len - 1] = '\0';
                sel = top = 0;
            } else {
                const char *typed = keys_typed(key);
                if (typed && len + strlen(typed) < sizeof filter) {
                    strcat(filter, typed);
                    sel = top = 0;
                }
            }
        }
    }
}

/* --- Generic interactive form engine --- */

static void format_field_line(const struct ui_field *fld, int idx, int lw, void *arg,
                              char *out, size_t size, enum theme_role *role_out)
{
    *role_out = THEME_FG;
    if (fld->format) {
        int r = fld->format(idx, out, size, arg);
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
        snprintf(val, sizeof val, "%s%s",
                 (fld->text && fld->text[0]) ? fld->text : (fld->empty_hint ? fld->empty_hint : _("(none)")),
                 fld->readonly ? _("  (fixed)") : "");
        break;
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

int ui_form_run(const struct ui_form *f)
{
    if (!f || (!f->fields && !f->rebuild)) return 0;
    struct ui_field dyn[UI_FORM_MAX_FIELDS];
    int sel = f->initial_sel > 0 ? f->initial_sel : 0;
    int top = 0;
    int lw = f->label_width > 0 ? f->label_width : 22;
    screen_cursor(CURSOR_ARROW);

    for (;;) {
        struct ui_field *fields = f->fields;
        int n = f->nfields;
        if (f->rebuild) {
            memset(dyn, 0, sizeof dyn);
            n = f->rebuild(dyn, UI_FORM_MAX_FIELDS, f->arg);
            if (n < 0) n = 0;
            if (n > UI_FORM_MAX_FIELDS) n = UI_FORM_MAX_FIELDS;
            fields = dyn;
        }
        int ninfo = 0;
        for (int i = 0; i < 3; i++) if (f->info[i]) ninfo++;

        int cols = screen_cols(), rows = screen_rows();
        int list_y = ninfo > 0 ? 2 + ninfo + 1 : 3;
        int bottom_pad = (f->show_back ? 4 : 3);
        int height = rows - list_y - bottom_pad;
        if (height < 1) height = 1;
        if (sel >= n) sel = n > 0 ? n - 1 : 0;
        if (sel < 0) sel = 0;
        if (sel < top) top = sel;
        if (sel >= top + height) top = sel - height + 1;

        uint32_t bg = c_bg(), fg = c_fg(), dim = c_dim(), ac = c_accent(), on = c_on_accent();
        uint32_t at = c_acctext(), sb = c_sel();
        screen_fill(0, 0, cols, rows, bg);
        if (f->bar_title) screen_bar(f->bar_title, NULL);
        ui_hits_clear();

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
            format_field_line(&fields[idx], idx, lw, f->arg, line, sizeof line, &role);
            ui_fit(fit, sizeof fit, line, cols > 5 ? cols - 5 : 1, 0);
            uint32_t rfg = cur ? on : theme_rgb(role, fg);
            uint32_t rbg = cur ? ac : bg;
            screen_fill(0, y, cols, 1, rbg);
            screen_text(3, y, fit, rfg, rbg);
            ui_hit(0, y, cols, 1, idx);
        }

        int notice_row = rows - (f->show_back ? 4 : 3);
        int foot_row = rows - (f->show_back ? 3 : 2);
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
        screen_flush();

        int key = key_get(), mods = keys_modifiers(), act = key_list_action(key, mods);
        if (check_quit(key, act)) return UI_FORM_QUIT;
        if (key == K_REPAINT || key == K_SHOWN) continue;
        if (act == ACT_HELP && f->on_help) { f->on_help(f->arg); continue; }
        if (act == ACT_CANCEL) return 0;

        int activate = 0, dir = 0;
        if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (f->show_back && back_clicked(e)) return 0;
            if (e && e->wheel) {
                sel -= 3 * e->wheel;
                if (sel < 0) sel = 0;
                if (sel >= n) sel = n > 0 ? n - 1 : 0;
                continue;
            }
            if (e && e->button == BTN_LEFT && e->pressed) {
                int h = ui_hit_at(e->col, e->row);
                if (h >= 0 && h < n) {
                    if (sel == h || e->clicks == 2) activate = 1;
                    sel = h;
                }
            }
            if (!activate) continue;
        } else if (key == K_UP && sel > 0) {
            sel--;
            continue;
        } else if (key == K_DOWN && sel < n - 1) {
            sel++;
            continue;
        } else if (key == K_PGUP) {
            sel = sel > height ? sel - height : 0;
            continue;
        } else if (key == K_PGDN) {
            sel = sel + height < n ? sel + height : (n > 0 ? n - 1 : 0);
            continue;
        } else if (key == K_BOL) {
            sel = 0;
            continue;
        } else if (key == K_EOL && n > 0) {
            sel = n - 1;
            continue;
        } else if (key == K_LEFT) {
            dir = -1;
        } else if (key == K_RIGHT) {
            dir = 1;
        } else if (key == '\n' || key == ' ') {
            activate = 1;
        } else if (f->on_key) {
            int kr = f->on_key(key, mods, sel, f->arg);
            if (kr == UI_FORM_QUIT) return UI_FORM_QUIT;
            if (kr == 2) return 1;
            if (kr < 0) return 0;
            continue;
        } else {
            continue;
        }

        if (n == 0 || sel < 0 || sel >= n) continue;
        struct ui_field *fld = &fields[sel];
        if (fld->on_act) {
            int ar = fld->on_act(sel, activate ? '\n' : key, dir, f->arg);
            if (ar == UI_FORM_QUIT) return UI_FORM_QUIT;
            if (ar == 2) return 1;
            if (ar < 0) return 0;
            if (ar > 0) continue;
        }
        if (fld->readonly) continue;
        if (fld->kind == UI_FIELD_SUBMIT && activate) {
            if (!f->on_submit || f->on_submit(f->arg)) return 1;
            continue;
        }
        if (fld->kind == UI_FIELD_TOGGLE && fld->ival && (dir != 0 || activate)) {
            *fld->ival = !*fld->ival;
            continue;
        }
        if (fld->kind == UI_FIELD_CHOICE && fld->ival && fld->nchoices > 0 && (dir != 0 || activate)) {
            int step = dir < 0 ? fld->nchoices - 1 : 1;
            *fld->ival = (*fld->ival + step) % fld->nchoices;
            continue;
        }
        if (fld->kind == UI_FIELD_INT && fld->ival) {
            if (dir != 0) {
                int step = fld->step > 0 ? fld->step : 1;
                int v = *fld->ival + dir * step;
                if (v < fld->min) v = fld->min;
                if (v > fld->max) v = fld->max;
                *fld->ival = v;
            } else if (activate) {
                char num[32];
                snprintf(num, sizeof num, "%d", *fld->ival);
                struct ui_prompt pr = { f->bar_title, fld->label, fld->unit, 0, 1, f->on_help, f->arg };
                int r = ui_prompt_line(&pr, num, sizeof num);
                if (r == UI_FORM_QUIT) return UI_FORM_QUIT;
                if (r == 1) {
                    char *end = NULL;
                    long v = strtol(num, &end, 10);
                    if (end && end != num && *end == '\0') {
                        if (v < fld->min) v = fld->min;
                        if (v > fld->max) v = fld->max;
                        *fld->ival = (int)v;
                    }
                }
            }
            continue;
        }
        if (fld->kind == UI_FIELD_TEXT && fld->text && fld->text_size > 1 && activate) {
            struct ui_prompt pr = { f->bar_title, fld->label, fld->empty_hint, fld->text_flags, 0, f->on_help, f->arg };
            int r = ui_prompt_line(&pr, fld->text, fld->text_size);
            if (r == UI_FORM_QUIT) return UI_FORM_QUIT;
        }
    }
}

/* --- Scrollable, copyable text viewer --- */

int ui_text_view(const char *bar_title, const char *title, const char *text,
                 const char *copy_text, void (*on_help)(void *arg), void *arg)
{
    const char *src = text ? text : "";
    int nlines = 1;
    for (const char *p = src; *p; p++) if (*p == '\n') nlines++;
    const char **starts = malloc((size_t)nlines * sizeof *starts);
    size_t *lens = malloc((size_t)nlines * sizeof *lens);
    if (!starts || !lens) { free(starts); free(lens); return 0; }
    int count = 0;
    const char *p = src;
    while (count < nlines) {
        const char *nl = strchr(p, '\n');
        starts[count] = p;
        lens[count] = nl ? (size_t)(nl - p) : strlen(p);
        count++;
        if (!nl) break;
        p = nl + 1;
    }

    int top = 0;
    char msg[160] = "";
    textsel_clear();
    screen_cursor(CURSOR_TEXT);

    for (;;) {
        int cols = screen_cols(), rows = screen_rows();
        int body_y = title ? 3 : 2;
        int height = rows - body_y - 3;
        if (height < 1) height = 1;
        if (top > count - height) top = count - height;
        if (top < 0) top = 0;

        uint32_t bg = c_bg(), fg = c_fg(), dim = c_dim(), at = c_acctext();
        screen_fill(0, 0, cols, rows, bg);
        if (bar_title) screen_bar(bar_title, NULL);
        ui_hits_clear();
        textsel_frame();
        if (title) screen_text(2, 2, title, at, bg);
        for (int r = 0; r < height && top + r < count; r++) {
            char line[512], fit[512];
            size_t len = lens[top + r];
            if (len >= sizeof line) len = sizeof line - 1;
            memcpy(line, starts[top + r], len);
            line[len] = '\0';
            ui_fit(fit, sizeof fit, line, cols > 4 ? cols - 4 : 1, 0);
            textsel_put(2, body_y + r, fit, fg, bg);
        }
        textsel_draw(c_on_accent(), c_accent());
        if (msg[0] && rows >= 4) screen_text(2, rows - 3, msg, at, bg);
        int x = 2;
        if (rows >= 2) {
            x = ui_button(x, rows - 2, _("Back"), HIT_BACK);
            if (copy_text && copy_text[0]) x = ui_button(x, rows - 2, _("Copy"), HIT_COPY);
            screen_text(x + 1, rows - 2, _("Up/Down/PgUp/PgDn   Ctrl+C: copy   Esc: back"), dim, bg);
        }
        screen_flush();

        int key = key_get(), mods = keys_modifiers(), act = key_list_action(key, mods);
        if (check_quit(key, act)) {
            textsel_clear();
            free(starts);
            free(lens);
            screen_cursor(CURSOR_ARROW);
            return UI_FORM_QUIT;
        }
        if (key == K_REPAINT || key == K_SHOWN) continue;
        if (act == ACT_HELP && on_help) { on_help(arg); continue; }
        if (act == ACT_CANCEL) {
            if (textsel_active()) { textsel_clear(); continue; }
            break;
        }
        if (act == ACT_COPY) {
            char *sel = textsel_get();
            const char *what = sel ? sel : (copy_text && copy_text[0] ? copy_text : src);
            textsel_copy(0, what, msg, sizeof msg);
            free(sel);
            continue;
        }
        if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (back_clicked(e)) break;
            if (e && e->button == BTN_LEFT && e->pressed && ui_hit_at(e->col, e->row) == HIT_COPY) {
                textsel_copy(0, (copy_text && copy_text[0]) ? copy_text : src, msg, sizeof msg);
                continue;
            }
            if (e && e->wheel) {
                top -= 3 * e->wheel;
                continue;
            }
            if (e) {
                int ts = textsel_pointer(e, e->row >= body_y && e->row < body_y + height);
                if (ts == TEXTSEL_MADE) {
                    char *sel = textsel_get();
                    if (sel) {
                        textsel_copy(1, sel, msg, sizeof msg);
                        free(sel);
                    }
                }
            }
            continue;
        }
        if (key == K_UP) top--;
        else if (key == K_DOWN) top++;
        else if (key == K_PGUP) top -= height;
        else if (key == K_PGDN) top += height;
        else if (key == K_BOL) top = 0;
        else if (key == K_EOL) top = count;
    }

    textsel_clear();
    free(starts);
    free(lens);
    screen_cursor(CURSOR_ARROW);
    return 0;
}
