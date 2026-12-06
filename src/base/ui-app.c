/* Canonical full-screen / window TUI application shell (ui-app.h). */
#include <errno.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>

#include "ui-app.h"
#include "input-raw.h"

/* Device-free UI fixtures supply the single-output screen interface. The
 * real renderer is already linked by programs that open a screen. */
extern __typeof__(screen_draw_outputs) screen_draw_outputs __attribute__((weak));
extern __typeof__(screen_output_select) screen_output_select __attribute__((weak));

static int step_selectable(int target, int count, int scan_dir, int (*is_title)(int, void *), void *arg)
{
    if (count <= 0) return -1;
    target = base_clamp(target, 0, count - 1);
    int step = scan_dir < 0 ? -1 : 1, next = target;
    while (next >= 0 && next < count && is_title && is_title(next, arg)) next += step;
    if (next >= 0 && next < count) return next;
    for (next = target - step; next >= 0 && next < count && is_title && is_title(next, arg); next -= step) {}
    return next >= 0 && next < count ? next : -1;
}

static int has_sidebar(const struct ui_app *app, int cols)
{
    int body = app->min_body_cols > 0 ? app->min_body_cols : 26;
    return app->sidebar_count > 0 && app->sidebar_width > 0 &&
           (cols - app->sidebar_width >= body || (app->sidebar_single_pane && app->focus == UI_FOCUS_SIDEBAR));
}

static int has_sidebar_focus(const struct ui_app *app)
{
    return has_sidebar(app, app->layout.cols) ||
           (app->sidebar_single_pane && app->sidebar_count > 0 && app->sidebar_width > 0);
}

static int has_pane(const struct ui_app *app) { return app->pane != NULL && app->pane_visible; }

static int app_rect_has(struct ui_rect r, int col, int row)
{
    return col >= r.col && col < r.col + r.cols && row >= r.row && row < r.row + r.rows;
}

static void app_put_fit(int col, int row, const char *s, int width, int pad, uint32_t fg, uint32_t bg)
{
    if (!s || width <= 0) return;
    char fit[256];
    ui_fit(fit, sizeof fit, s, width, pad);
    screen_text(col, row, fit, fg, bg);
}

static int app_mark_dirty(struct ui_app *app, int r)
{
    if (r == UI_APP_REDRAW) app->dirty = 1;
    else if (r == UI_APP_ROW_DIRTY && !app->dirty) app->dirty = UI_APP_ROW_DIRTY;
    return r;
}

void ui_app_layout_calc(struct ui_app *app, int cols, int rows)
{
    struct ui_app_layout l = { .cols = cols, .rows = rows };
    int sb = has_sidebar(app, cols), top = app->content_top > 0 ? app->content_top : 1;
    int bottom = rows > 2 ? rows - 1 : rows, mx = 0, mw = cols, pr = 0;
    if ((app->reserve_notice || (app->notice && app->notice[0])) && bottom > top + 1)
        l.notice = (struct ui_rect){ 0, --bottom, cols, 1 };
    if (rows > 1) l.footer = (struct ui_rect){ 0, rows - 1, cols, 1 };
    if (sb) {
        int body = app->min_body_cols > 0 ? app->min_body_cols : 26;
        int w = app->sidebar_single_pane && cols - app->sidebar_width < body ? cols : app->sidebar_width;
        l.sidebar = (struct ui_rect){ 0, top, w, bottom > top ? bottom - top : 0 };
        mx = w + 2;
        mw = cols > mx ? cols - mx : 0;
    } else if (app->tab_count > 0 && bottom > top) l.tabs = (struct ui_rect){ 0, top++, cols, 1 };
    if (mw > 0 && app->header_rows > 0 && bottom > top) {
        int hr = app->header_rows < bottom - top ? app->header_rows : bottom - top;
        l.header = (struct ui_rect){ mx, top, mw, hr };
        top += hr;
    }
    int avail = bottom > top ? bottom - top : 0;
    if (mw > 0 && has_pane(app)) {
        if (app->pane_rows && avail > 1) pr = base_clamp(app->pane_rows(app, avail, app->arg), 0, avail - 1);
        else if (avail >= 5) {
            int pct = app->pane_pct > 0 && app->pane_pct < 85 ? app->pane_pct : 40;
            int minr = app->pane_min_rows > 0 ? app->pane_min_rows : 4;
            pr = base_clamp(avail * pct / 100, minr < avail - 3 ? minr : avail - 3, avail - 3);
        }
    }
    int body_h = pr > 0 ? avail - pr - 1 : avail;
    l.body = (struct ui_rect){ mx, top, mw, body_h > 0 ? body_h : 0 };
    if (pr > 0) {
        l.pane_bar = (struct ui_rect){ mx, top + body_h, mw, 1 };
        l.pane = (struct ui_rect){ mx, top + body_h + 1, mw, pr };
    }
    app->layout = l;
}

static void clamp_scroll(int sel, int count, int rows, int *top)
{
    if (rows <= 0 || count <= 0) *top = 0;
    else ui_scroll_to_entry_arg(sel, count, rows, top, NULL, NULL);
}

static void app_draw_row(struct ui_app *app, int i, int repaint, uint32_t bg)
{
    struct ui_rect r = app->layout.body;
    int offset = i - app->list_top;
    if (i < 0 || i >= app->list_count || offset < 0 || offset >= r.rows) return;
    r.row += offset;
    r.rows = 1;
    if (repaint) {
        ui_hits_clear_rect(r);
        screen_fill(r.col, r.row, r.cols, 1, bg);
    }
    int title = app->list_is_title && app->list_is_title(i, app->arg);
    if (!title) ui_hit(r.col, r.row, r.cols, 1, UI_APP_HIT_LIST + offset);
    if (app->draw_row) app->draw_row(i, r, !title && i == app->list_sel, app->focus == UI_FOCUS_LIST, app->arg);
}

static void app_draw_notice(struct ui_app *app, uint32_t bg)
{
    struct ui_rect r = app->layout.notice;
    if (r.rows <= 0) return;
    screen_fill(r.col, r.row, r.cols, r.rows, bg);
    if (!app->notice || !app->notice[0]) return;
    uint32_t fg = theme_rgb(app->notice_role ? (enum theme_role)app->notice_role : THEME_ACCENT_TEXT, 0x80C0FF);
    app_put_fit(r.col + 1, r.row, app->notice, r.cols - 2, 0, fg, bg);
}

static void app_paint(int output, int is_input, void *arg)
{
    struct ui_app *app = arg;
    int cols = screen_cols(), rows = screen_rows();
    if (cols <= 0 || rows <= 0) return;
    int sb_top = app->sidebar_top, list_top = app->list_top;
    struct ui_pane *saved_pane = app->pane, pane = saved_pane ? *saved_pane : (struct ui_pane){0};
    app->frame = (struct ui_rect){ 0, 0, cols, rows };
    if (app->custom_frame) { ui_app_layout_calc(app, cols, rows); ui_hits_clear(); }
    app->frame_output = output;
    app->frame_is_input = is_input;
    if (app->on_frame) app->on_frame(app, cols, rows, app->arg);
    if (app->custom_frame) goto done; /* on_frame owns paint and hits */
    ui_app_layout_calc(app, cols, rows);
    const struct ui_app_layout *l = &app->layout;
    uint32_t bg = theme_rgb(THEME_BG, 0x101824), panel = theme_rgb(THEME_PANEL, 0x1A2436);
    uint32_t fg = theme_rgb(THEME_FG, 0xE0E0E0), dim = theme_rgb(THEME_DIM, 0x9098A8);
    uint32_t acc = theme_rgb(THEME_ACCENT, 0x80C0FF), acc_t = theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF);
    uint32_t on_acc = theme_rgb(THEME_ON_ACCENT, 0x101824);

    if (l->body.rows && !app->draw_body) clamp_scroll(app->list_sel, app->list_count, l->body.rows, &app->list_top);
    if (is_input && !app->multi_output && app->retain_frame && app->dirty == UI_APP_ROW_DIRTY &&
        !app->draw_body && l->body.cols > 0 && l->body.rows > 0 &&
        app->painted_gen == app->frame_gen && app->painted_focus == app->focus &&
        app->painted_count == app->list_count && app->painted_top == app->list_top && app->painted_output == output &&
        memcmp(&app->painted, l, sizeof *l) == 0) {
        if (app->painted_sel != app->list_sel) app_draw_row(app, app->painted_sel, 1, bg);
        app_draw_row(app, app->list_sel, 1, bg);
        app_draw_notice(app, bg);
        goto done;
    }
    ui_hits_clear();
    screen_fill(0, 0, cols, rows, bg);
    if (app->bar_title) screen_bar(app->bar_title, NULL);

    if (l->sidebar.rows > 0 && l->sidebar.cols > 0) {
        screen_fill(l->sidebar.col, l->sidebar.row, l->sidebar.cols, l->sidebar.rows, panel);
        if (l->sidebar.cols < cols) screen_fill(l->sidebar.cols, l->sidebar.row, 1, l->sidebar.rows, dim);
        int gap = app->sidebar_group_gap > 0 ? app->sidebar_group_gap : 0;
        if (gap) {
            /* Make enough physical room for the selected entry and group gaps. */
            app->sidebar_top = base_clamp(app->sidebar_top, 0, app->sidebar_count - 1);
            if (app->sidebar_sel >= 0 && app->sidebar_sel < app->sidebar_count) {
                if (app->sidebar_top > app->sidebar_sel) app->sidebar_top = app->sidebar_sel;
                int room = l->sidebar.rows - 1, i = app->sidebar_sel;
                while (i > app->sidebar_top && room > 0) {
                    if (app->sidebar_is_title && app->sidebar_is_title(i, app->arg)) room -= gap;
                    if (room-- <= 0) break;
                    i--;
                }
                app->sidebar_top = i;
            }
        } else clamp_scroll(app->sidebar_sel, app->sidebar_count, l->sidebar.rows, &app->sidebar_top);
        for (int r = 0, i = app->sidebar_top; r < l->sidebar.rows && i < app->sidebar_count; r++, i++) {
            char buf[128];
            const char *txt = app->sidebar_label ? app->sidebar_label(i, buf, sizeof buf, app->arg) : "";
            int title = app->sidebar_is_title && app->sidebar_is_title(i, app->arg);
            if (title && r) { if (gap >= l->sidebar.rows - r) break; r += gap; }
            int sel = !title && i == app->sidebar_sel;
            uint32_t rbg = sel ? (app->focus == UI_FOCUS_SIDEBAR ? acc : bg) : panel;
            uint32_t rfg = title ? dim : sel ? (app->focus == UI_FOCUS_SIDEBAR ? on_acc : acc_t) : fg;
            screen_fill(0, l->sidebar.row + r, l->sidebar.cols, 1, rbg);
            app_put_fit(1, l->sidebar.row + r, txt ? txt : "", l->sidebar.cols - 2, 1, rfg, rbg);
            if (!title) ui_hit(0, l->sidebar.row + r, l->sidebar.cols, 1, UI_APP_HIT_SIDEBAR + (gap ? i : r));
        }
    } else if (l->tabs.rows > 0) {
        screen_fill(l->tabs.col, l->tabs.row, l->tabs.cols, 1, panel);
        for (int i = 0, x = 1; i < app->tab_count && x < l->tabs.cols; i++) {
            char buf[96], btn[112];
            const char *txt = app->tab_label ? app->tab_label(i, buf, sizeof buf, app->arg) : "";
            int sel = i == app->tab_sel;
            snprintf(btn, sizeof btn, " %s ", txt ? txt : "");
            int w = ui_cells(btn);
            if (x + w > l->tabs.cols) w = l->tabs.cols - x;
            app_put_fit(x, l->tabs.row, btn, w, 0, sel ? on_acc : fg, sel ? acc : panel);
            ui_hit(x, l->tabs.row, w, 1, UI_APP_HIT_TAB + i);
            x += w + 1;
        }
    }

    if (l->header.rows > 0 && app->draw_header) app->draw_header(l->header, app->arg);
    if (l->body.rows > 0 && l->body.cols > 0) {
        if (app->draw_body) app->draw_body(l->body, app->focus == UI_FOCUS_LIST, app->arg);
        else for (int r = 0; r < l->body.rows && r < app->list_count - app->list_top; r++)
            app_draw_row(app, app->list_top + r, 0, bg);
    }
    if (l->pane.rows > 0 && app->pane) {
        uint32_t bar_bg = app->focus == UI_FOCUS_PANE ? acc : panel, bar_fg = app->focus == UI_FOCUS_PANE ? on_acc : acc_t;
        screen_fill(l->pane_bar.col, l->pane_bar.row, l->pane_bar.cols, 1, bar_bg);
        app_put_fit(l->pane_bar.col + 1, l->pane_bar.row, app->pane_title, l->pane_bar.cols - 2, 0, bar_fg, bar_bg);
        ui_hit(l->pane_bar.col, l->pane_bar.row, l->pane_bar.cols, 1, UI_APP_HIT_PANE);
        app->pane->area = l->pane;
        app->pane->hit = UI_APP_HIT_PANE;
        if (!app->pane->bg) app->pane->bg = panel;
        if (!app->pane->fg) app->pane->fg = fg;
        ui_pane_draw(app->pane);
    }

    app_draw_notice(app, bg);
    if (l->footer.rows > 0) {
        screen_fill(0, l->footer.row, cols, 1, panel);
        int x = 1;
        for (int i = 0; i < app->nbuttons && x < cols; i++) {
            const struct ui_app_button *b = &app->buttons[i];
            if (!b->label) continue;
            if (!b->accent) { x = ui_button(x, l->footer.row, b->label, UI_APP_HIT_BUTTON + i); continue; }
            char btn[96];
            snprintf(btn, sizeof btn, " %s ", b->label);
            int w = ui_cells(btn);
            if (x + w <= cols) {
                screen_text(x, l->footer.row, btn, on_acc, acc);
                ui_hit(x, l->footer.row, w, 1, UI_APP_HIT_BUTTON + i);
                x += w + 1;
            }
        }
        if (app->footer && app->footer[0]) app_put_fit(x, l->footer.row, app->footer, cols - x - 1, 0, dim, panel);
    }

done:
    if (!is_input) {
        app->sidebar_top = sb_top; app->list_top = list_top;
        if (saved_pane) *saved_pane = pane;
        app->pane = saved_pane;
    } else {
        app->painted = app->layout; app->painted_gen = app->frame_gen;
        app->painted_top = app->list_top; app->painted_sel = app->list_sel;
        app->painted_output = output; app->painted_count = app->list_count;
        app->painted_focus = app->focus;
    }
}

void ui_app_draw(struct ui_app *app)
{
    int output = screen_output_current();
    if (app->multi_output && screen_is_extended() && screen_draw_outputs) screen_draw_outputs(output, app_paint, app);
    else { app_paint(output, 1, app); screen_flush(); }
    app->dirty = 0;
}

static int emit(struct ui_app *app, enum ui_app_event ev, int idx, int key, int mods, const struct ui_pointer *ptr)
{
    return app->on_event ? app->on_event(app, ev, idx, key, mods, ptr, app->arg) : UI_APP_CONT;
}

static int emit_update(struct ui_app *app, enum ui_app_event event, int index, const struct ui_input *in)
{
    app->dirty = 1;
    int r = emit(app, event, index, in->key, in->mods, in->key == K_POINTER ? &in->pointer : NULL);
    return r == UI_APP_CONT ? UI_APP_REDRAW : r;
}

static void cycle_focus(struct ui_app *app, int dir)
{
    enum ui_app_focus order[3];
    int n = 0, cur = 0;
    if (has_sidebar_focus(app)) order[n++] = UI_FOCUS_SIDEBAR;
    order[n++] = UI_FOCUS_LIST;
    if (has_pane(app)) order[n++] = UI_FOCUS_PANE;
    for (int i = 0; i < n; i++) if (order[i] == app->focus) cur = i;
    app->focus = order[(cur + dir + n) % n];
    app->dirty = 1;
}

int ui_app_step(struct ui_app *app, int key, int mods)
{
    if (key == K_SHOWN || (key == K_REPAINT && (app->retain_frame || app->custom_frame || app->multi_output)))
        app->dirty = 1;
    if (app->multi_output && key == K_POINTER && screen_is_extended() && screen_output_select) {
        const struct pointer_event *e = pointer_last();
        if (e && !e->cancelled && e->output != screen_output_current() && screen_output_select(e->output) >= 0) {
            /* Derive hit-to-item offsets for the newly active canvas. */
            app->dirty = 1;
            ui_app_draw(app);
        }
    }
    struct ui_input in = ui_input_decode(key, mods, 1);
    int act = in.action;
    if (key == K_CLOSE || (act == ACT_QUIT && !app->capture_keys)) {
        if (!app->on_quit || app->on_quit(app->arg)) return UI_APP_QUIT;
        if (key == K_CLOSE) key_close_kept();
        return app_mark_dirty(app, UI_APP_REDRAW);
    }
    if (app->on_input) {
        int r = app->on_input(app, &in, app->arg);
        if (r != UI_APP_PASS) return app_mark_dirty(app, r);
    }
    if (key == K_SHOWN) return emit_update(app, UI_APP_EV_SHOWN, 0, &in);
    struct ui_pointer ptr = in.pointer;
    enum ui_pointer_kind pk = in.pointer_kind;
    if (app->capture_keys || (app->custom_frame && key == K_POINTER))
        return emit(app, key == K_POINTER ? UI_APP_EV_POINTER : UI_APP_EV_KEY,
                    key == K_POINTER ? ptr.hit : app->list_sel, key, mods, key == K_POINTER ? &ptr : NULL);
    if (key == K_POINTER) {
        const struct pointer_event *e = ptr.event;
        if (!e) return UI_APP_CONT;
        if (pk == UI_POINTER_SCROLL && e->wheel) {
            if (has_pane(app) && ptr.hit == UI_APP_HIT_PANE)
                return ui_pane_key(app->pane, key, mods) == UI_PANE_REDRAW ? app_mark_dirty(app, UI_APP_REDRAW) : UI_APP_CONT;
            if (has_sidebar(app, app->layout.cols) && app_rect_has(app->layout.sidebar, e->col, e->row)) {
                app->sidebar_top -= e->wheel * 2;
                clamp_scroll(-1, app->sidebar_count, app->layout.sidebar.rows, &app->sidebar_top);
                return app_mark_dirty(app, UI_APP_REDRAW);
            }
            if (!app->draw_body && app_rect_has(app->layout.body, e->col, e->row)) {
                if (!app->wheel_moves_sel) {
                    app->list_top -= e->wheel * 3;
                    clamp_scroll(-1, app->list_count, app->layout.body.rows, &app->list_top);
                    return app_mark_dirty(app, UI_APP_REDRAW);
                }
                int step = e->wheel > 0 ? -1 : 1;
                int next = step_selectable(app->list_sel + step, app->list_count, step, app->list_is_title, app->arg);
                if (next == app->list_sel) return UI_APP_CONT;
                app->list_sel = next;
                return emit_update(app, UI_APP_EV_SELECT, next, &in);
            }
        } else if (pk == UI_POINTER_CLICK || pk == UI_POINTER_DOUBLE) {
            int i;
            if (ptr.hit >= UI_APP_HIT_SIDEBAR && ptr.hit < UI_APP_HIT_TAB &&
                (i = ptr.hit - UI_APP_HIT_SIDEBAR + (app->sidebar_group_gap > 0 ? 0 : app->sidebar_top)) >= 0 &&
                i < app->sidebar_count) {
                app->sidebar_sel = i;
                app->focus = UI_FOCUS_LIST;
                return emit_update(app, UI_APP_EV_SIDEBAR, i, &in);
            }
            if (ptr.hit >= UI_APP_HIT_TAB && ptr.hit < UI_APP_HIT_LIST &&
                (i = ptr.hit - UI_APP_HIT_TAB) >= 0 && i < app->tab_count) {
                app->tab_sel = i;
                app->focus = UI_FOCUS_LIST;
                return emit_update(app, UI_APP_EV_TAB, i, &in);
            }
            if (ptr.hit >= UI_APP_HIT_LIST && ptr.hit < UI_APP_HIT_PANE &&
                (i = app->list_top + ptr.hit - UI_APP_HIT_LIST) >= 0 && i < app->list_count) {
                app->focus = UI_FOCUS_LIST;
                app->list_sel = i;
                return emit_update(app, pk == UI_POINTER_DOUBLE || app->single_click_activate ?
                                   UI_APP_EV_ACTIVATE : UI_APP_EV_SELECT, i, &in);
            }
            if (ptr.hit == UI_APP_HIT_PANE && has_pane(app)) {
                app->focus = UI_FOCUS_PANE;
                return emit_update(app, UI_APP_EV_POINTER, ptr.hit, &in);
            }
            if (ptr.hit >= UI_APP_HIT_BUTTON && ptr.hit < UI_APP_HIT_USER &&
                (i = ptr.hit - UI_APP_HIT_BUTTON) >= 0 && i < app->nbuttons)
                return emit(app, UI_APP_EV_BUTTON, app->buttons[i].id, key, mods, &ptr);
        }
        return emit(app, UI_APP_EV_POINTER, ptr.hit, key, mods, &ptr);
    }

    if (act == ACT_HELP && app->on_help) { app->on_help(app->arg); return app_mark_dirty(app, UI_APP_REDRAW); }
    if ((act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) && (has_sidebar_focus(app) || has_pane(app))) {
        cycle_focus(app, act == ACT_NEXT_FIELD ? 1 : -1);
        return UI_APP_REDRAW;
    }
    if (act == ACT_CANCEL) {
        int r = emit(app, UI_APP_EV_CANCEL, 0, key, mods, NULL);
        if (r != UI_APP_CONT) return r;
        if (app->focus == UI_FOCUS_PANE) { app->focus = UI_FOCUS_LIST; return app_mark_dirty(app, UI_APP_REDRAW); }
        if (app->focus == UI_FOCUS_LIST && has_sidebar_focus(app)) {
            app->focus = UI_FOCUS_SIDEBAR;
            return app_mark_dirty(app, UI_APP_REDRAW);
        }
        r = emit(app, UI_APP_EV_BACK, 0, key, mods, NULL);
        return r != UI_APP_CONT ? r : app->esc_back ? UI_APP_BACK : app->esc_exits ? UI_APP_EXIT : UI_APP_CONT;
    }
    if (app->focus == UI_FOCUS_PANE && has_pane(app)) {
        enum ui_pane_result pr = ui_pane_key(app->pane, key, mods);
        if (pr == UI_PANE_REDRAW) return app_mark_dirty(app, UI_APP_REDRAW);
        if (pr == UI_PANE_QUIT) return UI_APP_QUIT;
    }
    int sidebar = app->focus == UI_FOCUS_SIDEBAR && has_sidebar(app, app->layout.cols);
    if (sidebar || (app->focus == UI_FOCUS_LIST && !app->draw_body)) {
        int count = sidebar ? app->sidebar_count : app->list_count;
        int *sel = sidebar ? &app->sidebar_sel : &app->list_sel;
        int (*heading)(int, void *) = sidebar ? app->sidebar_is_title : app->list_is_title;
        int page = sidebar ? 8 : app->layout.body.rows > 1 ? app->layout.body.rows - 1 : 1;
        int delta = key == K_UP ? -1 : key == K_DOWN ? 1 : key == K_PGUP ? -page : key == K_PGDN ? page : 0;
        if (delta || key == K_BOL || key == K_EOL) {
            int target = key == K_BOL ? 0 : key == K_EOL ? count - 1 : *sel + delta;
            int next = step_selectable(target, count, key == K_EOL ? -1 : delta, heading, app->arg);
            if (next == *sel) return UI_APP_CONT;
            *sel = next;
            return emit_update(app, sidebar ? UI_APP_EV_SIDEBAR : UI_APP_EV_SELECT, next, &in);
        }
        if (key == '\n' || key == '\r' || (sidebar && key == K_RIGHT)) {
            if (sidebar) { app->focus = UI_FOCUS_LIST; return app_mark_dirty(app, UI_APP_REDRAW); }
            int r = emit(app, UI_APP_EV_ACTIVATE, *sel, key, mods, NULL);
            if (r != UI_APP_CONT) return r;
        }
    }
    return emit(app, UI_APP_EV_KEY, app->list_sel, key, mods, NULL);
}

/* Leave the raw queue with its previous owner even when a callback exits. */
extern __typeof__(base_raw_enable) base_raw_enable __attribute__((weak));

static int app_result(struct ui_app *app, int r, int *result)
{
    if (r == UI_APP_EXIT || r == UI_APP_BACK || r == UI_APP_QUIT) {
        *result = r == UI_APP_EXIT ? 0 : r;
        return 1;
    }
    app_mark_dirty(app, r);
    return 0;
}

int ui_app_run(struct ui_app *app)
{
    app->dirty = 1;
    int result = 0, raw = 0;
    enum base_raw_mode previous = BASE_RAW_OFF;
    screen_cursor(CURSOR_ARROW);
    for (;;) {
        if (app->on_tick && app_result(app, app->on_tick(app, app->arg), &result)) break;
        if (app->dirty || app->painted_gen != app->frame_gen ||
            app->layout.cols != screen_cols() || app->layout.rows != screen_rows()) ui_app_draw(app);
        if (base_raw_enable && !!app->capture_keys != raw) {
            raw = !!app->capture_keys;
            if (raw) previous = base_raw_enable(BASE_RAW_EXCLUSIVE);
            else base_raw_enable(previous);
        }
        struct pollfd *fds = app->extra_fds;
        size_t nfds = app->nextra_fds;
        errno = 0;
        int key = nfds ? key_poll_many(fds, nfds, app->timeout_ms) : key_poll_timeout(-1, app->timeout_ms);
        int interrupted = !key && errno == EINTR;
        if (app->on_wake) {
            int ready = 0;
            for (size_t i = 0; i < nfds; i++) ready |= fds[i].revents != 0;
            enum ui_wake_reason why = interrupted ? UI_WAKE_SIGNAL : ready ? UI_WAKE_FD : UI_WAKE_TIMEOUT;
            if ((!key || ready) && app_result(app, app->on_wake(app, why, fds, nfds, app->arg), &result)) break;
        }
        if (key && app_result(app, ui_app_step(app, key, keys_modifiers()), &result)) break;
    }
    if (raw) base_raw_enable(previous);
    return result;
}
