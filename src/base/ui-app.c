/* Canonical full-screen / window TUI application shell (ui-app.h). */
#include <errno.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "textsel.h"
#include "ui-app.h"

/* Device-free UI fixtures supply the single-output screen interface. The
 * real renderer is already linked by programs that open a screen. */
extern __typeof__(screen_draw_outputs) screen_draw_outputs __attribute__((weak));
extern __typeof__(screen_output_select) screen_output_select __attribute__((weak));
/* Keep declarative labels and log diagnostics usable in fixtures without i18n. */
static __typeof__(base_tr) app_translate __attribute__((weakref("base_tr")));
/* Pane text selection lives in textsel.c so apps without pane_textsel do not pull
 * textsel.o and clipboard.o into device-free fixtures that mock the clipboard. */
extern __typeof__(textsel_frame) textsel_frame __attribute__((weak));
extern __typeof__(textsel_put) textsel_put __attribute__((weak));
extern __typeof__(textsel_put_fit) textsel_put_fit __attribute__((weak));
extern __typeof__(textsel_draw) textsel_draw __attribute__((weak));
extern __typeof__(ui_app_pane_input) ui_app_pane_input __attribute__((weak));
extern __typeof__(ui_app_clear_pane_selection) ui_app_clear_pane_selection __attribute__((weak));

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

static int has_sidebar(const struct ui_app *app, int cols, int for_focus)
{
    int body = app->min_body_cols > 0 ? app->min_body_cols : 26;
    return app->sidebar_count > 0 && app->sidebar_width > 0 &&
           (cols - app->sidebar_width >= body ||
            (app->sidebar_single_pane && (for_focus || app->focus == UI_FOCUS_SIDEBAR)));
}

static int app_result(struct ui_app *app, int r, int *result)
{
    if (result && (r == UI_APP_EXIT || r == UI_APP_BACK || r == UI_APP_QUIT)) {
        *result = r == UI_APP_EXIT ? 0 : r;
        return 1;
    }
    if (r == UI_APP_REDRAW) app->dirty = 1;
    else if (r == UI_APP_ROW_DIRTY && !app->dirty) app->dirty = UI_APP_ROW_DIRTY;
    return result ? 0 : r;
}

int ui_app_set_list(struct ui_app *app, int count, int selected, int top)
{
    app->list_count = count;
    app->list_top = top;
    return app->list_sel = base_clamp(selected, 0, count > 0 ? count - 1 : 0);
}

void ui_app_draw_header(struct ui_rect area, const struct ui_app_header_line *lines, int n)
{
    for (int i = 0; i < area.rows && i < n; i++) {
        const struct ui_app_header_line *l = &lines[i];
        if (!l->text) continue;
        if (l->fill) screen_fill(area.col, area.row + i, area.cols, 1, l->bg);
        ui_draw_fit(area.col + l->left, area.row + i, l->text, area.cols - l->left - l->right, 0, l->fg, l->bg);
    }
}

void ui_app_layout_calc(struct ui_app *app, int cols, int rows)
{
    struct ui_app_layout l = { .cols = cols, .rows = rows };
    int sb = has_sidebar(app, cols, 0), top = app->content_top > 0 ? app->content_top : 1;
    int bottom = rows > 2 ? rows - 1 : rows, mx = 0, mw = cols, pr = 0;
    const char *notice = app->notice_buf ? app->notice_buf->text : app->notice;
    if ((app->reserve_notice || (notice && notice[0])) && bottom > top + 1)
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
    if (mw > 0 && app->pane && app->pane_visible && avail >= 5) {
        int pct = app->pane_pct > 0 && app->pane_pct < 85 ? app->pane_pct : 40;
        int minr = app->pane_min_rows > 0 ? app->pane_min_rows : 4;
        pr = base_clamp(avail * pct / 100, minr < avail - 3 ? minr : avail - 3, avail - 3);
    }
    int body_h = pr > 0 ? avail - pr - 1 : avail;
    l.body = (struct ui_rect){ mx, top, mw, body_h > 0 ? body_h : 0 };
    if (pr > 0) {
        l.pane_bar = (struct ui_rect){ mx, top + body_h, mw, 1 };
        l.pane = (struct ui_rect){ mx, top + body_h + 1, mw, pr };
    }
    app->layout = l;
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
    if (app->pane_textsel && textsel_frame) textsel_frame();
    if (app->custom_frame) goto done; /* on_frame owns paint and hits */
    ui_app_layout_calc(app, cols, rows);
    const struct ui_app_layout *l = &app->layout;
    uint32_t bg = theme_rgb(THEME_BG, 0x101820), panel = theme_rgb(THEME_PANEL, 0x203048);
    uint32_t fg = theme_rgb(THEME_FG, 0xD0D0D0), dim = theme_rgb(THEME_DIM, 0x9BAAB8);
    uint32_t acc = theme_rgb(THEME_ACCENT, 0x80C0FF), acc_t = theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF);
    uint32_t on_acc = theme_rgb(THEME_ON_ACCENT, 0x101820);

    if (l->body.rows && !app->draw_body) {
        if (app->list_count <= 0) app->list_top = 0;
        else ui_scroll_to_entry(app->list_sel, app->list_count, l->body.rows, &app->list_top, NULL, NULL);
    }
    if (is_input && !app->multi_output && app->retain_frame && app->dirty == UI_APP_ROW_DIRTY &&
        !app->draw_body && l->body.cols > 0 && l->body.rows > 0 &&
        (app->list_count > 0 || !app->empty_msg) &&
        app->painted_gen == app->frame_gen && app->painted_focus == app->focus &&
        app->painted_count == app->list_count && app->painted_top == app->list_top && app->painted_output == output &&
        memcmp(&app->painted, l, sizeof *l) == 0) {
        if (app->painted_sel != app->list_sel) app_draw_row(app, app->painted_sel, 1, bg);
        app_draw_row(app, app->list_sel, 1, bg);
        goto notice;
    }
    ui_hits_clear();
    screen_fill(0, 0, cols, rows, bg);
    if (app->bar_title) screen_bar(app->bar_title, NULL);

    if (l->sidebar.rows > 0 && l->sidebar.cols > 0) {
        screen_fill(l->sidebar.col, l->sidebar.row, l->sidebar.cols, l->sidebar.rows, panel);
        if (l->sidebar.cols < cols) screen_fill(l->sidebar.cols, l->sidebar.row, 1, l->sidebar.rows, dim);
        if (app->sidebar_count <= 0) app->sidebar_top = 0;
        else ui_scroll_to_entry(app->sidebar_sel, app->sidebar_count, l->sidebar.rows, &app->sidebar_top, NULL, NULL);
        for (int r = 0, i = app->sidebar_top; r < l->sidebar.rows && i < app->sidebar_count; r++, i++) {
            char buf[128];
            const char *txt = app->sidebar_label ? app->sidebar_label(i, buf, sizeof buf, app->arg) : "";
            int title = app->sidebar_is_title && app->sidebar_is_title(i, app->arg);
            int sel = !title && i == app->sidebar_sel;
            uint32_t rbg = sel ? (app->focus == UI_FOCUS_SIDEBAR ? acc : bg) : panel;
            uint32_t rfg = title ? dim : sel ? (app->focus == UI_FOCUS_SIDEBAR ? on_acc : acc_t) : fg;
            screen_fill(0, l->sidebar.row + r, l->sidebar.cols, 1, rbg);
            ui_draw_fit(1, l->sidebar.row + r, txt ? txt : "", l->sidebar.cols - 2, 1, rfg, rbg);
            if (!title) ui_hit(0, l->sidebar.row + r, l->sidebar.cols, 1, UI_APP_HIT_SIDEBAR + r);
        }
    } else if (l->tabs.rows > 0) {
        screen_fill(l->tabs.col, l->tabs.row, l->tabs.cols, 1, panel);
        for (int i = 0, x = 1; i < app->tab_count && x < l->tabs.cols; i++) {
            char buf[96], btn[112];
            const char *txt = app->tab_labels ? app->tab_labels[i] : NULL;
            if (app->tab_label) txt = app->tab_label(i, buf, sizeof buf, app->arg);
            else if (txt && app_translate) txt = app_translate(txt);
            int sel = i == app->tab_sel;
            snprintf(btn, sizeof btn, " %s ", txt ? txt : "");
            int w = ui_cells(btn);
            if (x + w > l->tabs.cols) w = l->tabs.cols - x;
            ui_draw_fit(x, l->tabs.row, btn, w, 0, sel ? on_acc : fg, sel ? acc : panel);
            ui_hit(x, l->tabs.row, w, 1, UI_APP_HIT_TAB + i);
            x += w + 1;
        }
    }

    if (app->header_lines) ui_app_draw_header(l->header, app->header_lines, app->header_rows);
    if (l->header.rows > 0 && app->draw_header) app->draw_header(l->header, app->arg);
    if (l->body.rows > 0 && l->body.cols > 0) {
        if (app->draw_body) app->draw_body(l->body, app->focus == UI_FOCUS_LIST, app->arg);
        else if (app->list_count == 0 && app->empty_msg && app->empty_msg[0]) {
            struct ui_rect r = l->body;
            int role = app->empty_role, indent = r.cols > 4 ? 2 : 0;
            uint32_t color = role > 0 && role < THEME_ROLE_COUNT ?
                theme_rgb((enum theme_role)role, role == THEME_ERROR ? 0xFF9090 : dim) : dim;
            ui_draw_fit(r.col + indent, r.row + (r.rows > 1), app->empty_msg, r.cols - 2 * indent, 0, color, bg);
        } else for (int r = 0; r < l->body.rows && r < app->list_count - app->list_top; r++)
            app_draw_row(app, app->list_top + r, 0, bg);
    }
    if (l->pane.rows > 0 && app->pane) {
        uint32_t bar_bg = app->focus == UI_FOCUS_PANE ? acc : panel, bar_fg = app->focus == UI_FOCUS_PANE ? on_acc : acc_t;
        screen_fill(l->pane_bar.col, l->pane_bar.row, l->pane_bar.cols, 1, bar_bg);
        struct ui_pane *p = app->pane;
        p->area = l->pane;
        p->hit = UI_APP_HIT_PANE;
        if (!p->bg) p->bg = panel;
        if (!p->fg) p->fg = fg;
        if (app->pane_prepare) {
            screen_fill(p->area.col, p->area.row, p->area.cols, p->area.rows, p->bg);
            ui_hit(p->area.col, p->area.row, p->area.cols, p->area.rows, p->hit);
            p->area = app->pane_prepare(app, p->area, app->arg);
        }
        ui_hit(l->pane_bar.col, l->pane_bar.row, l->pane_bar.cols, 1, p->hit);
        if (app->pane_textsel && textsel_put_fit)
            textsel_put_fit(l->pane_bar.col + 1, l->pane_bar.row, app->pane_title, l->pane_bar.cols - 2, 0, bar_fg, bar_bg);
        else ui_draw_fit(l->pane_bar.col + 1, l->pane_bar.row, app->pane_title, l->pane_bar.cols - 2, 0, bar_fg, bar_bg);
        struct ui_pane draw = *p;
        if (app->pane_textsel && app->pane_prepare && textsel_put_fit) draw.put_fit = textsel_put_fit;
        if (app->pane_textsel && !draw.put && textsel_put) draw.put = textsel_put;
        ui_pane_draw(&draw);
        p->top = draw.top;
    }

    if (l->footer.rows > 0) {
        screen_fill(0, l->footer.row, cols, 1, panel);
        int x = 1, help = app->auto_help_btn && (app->help.lines || app->on_help);
        int count = app->nbuttons;
        for (int i = 0; i < count + help && x < cols; i++) {
            const char *label = i == count ? N_("F1: help") : app->buttons[i].label;
            if (!label) continue;
            if ((i == count || app->translate_buttons) && app_translate) label = app_translate(label);
            if (i < count && !app->buttons[i].accent) { x = ui_button(x, l->footer.row, label, UI_APP_HIT_BUTTON + i); continue; }
            char btn[96];
            snprintf(btn, sizeof btn, " %s ", label);
            int w = ui_cells(btn);
            if (x + w <= cols) {
                screen_text(x, l->footer.row, btn, on_acc, acc);
                ui_hit(x, l->footer.row, w, 1, UI_APP_HIT_BUTTON + i);
                x += w + 1;
            }
        }
        if (app->footer && app->footer[0]) ui_draw_fit(x, l->footer.row, app->footer, cols - x - 1, 0, dim, panel);
    }

notice:
    if (l->notice.rows > 0) {
        struct ui_rect r = l->notice;
        screen_fill(r.col, r.row, r.cols, r.rows, bg);
        const char *notice = app->notice_buf ? app->notice_buf->text : app->notice;
        if (notice && notice[0]) {
            int role = app->notice_buf ? app->notice_buf->role : app->notice_role;
            if (role <= 0 || role >= THEME_ROLE_COUNT) role = THEME_ACCENT_TEXT;
            uint32_t legacy = app->notice_buf && role == THEME_ERROR ? 0xFF9090 : 0x80C0FF;
            ui_draw_fit(r.col + 1, r.row, notice, r.cols - 2, 0, theme_rgb((enum theme_role)role, legacy), bg);
        }
    }
done:
    if (app->post_paint) app->post_paint(app, app->arg);
    if (app->pane_textsel && is_input) {
        if (app->layout.pane.rows || app->pane_select_hit || app->pane_select_body || app->pane_select_footer) {
            if (textsel_draw) textsel_draw(theme_rgb(THEME_ON_ACCENT, 0x101820), theme_rgb(THEME_ACCENT, 0x80C0FF));
        } else if (ui_app_clear_pane_selection) ui_app_clear_pane_selection(app);
    }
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

static void app_draw(struct ui_app *app)
{
    int output = screen_output_current();
    if (app->multi_output && screen_is_extended() && screen_draw_outputs) screen_draw_outputs(output, app_paint, app);
    else { app_paint(output, 1, app); screen_flush(); }
    app->dirty = 0;
}

void ui_app_draw(struct ui_app *app)
{
    if (app->on_sync) app->on_sync(app, app->arg);
    app_draw(app);
}

void ui_app_underlay(void *opaque)
{
    struct ui_app *app = opaque;
    if (app->on_sync) app->on_sync(app, app->arg);
    app->dirty = 1; /* Both the underlay and the frame after dismissal need full paints. */
    app_paint(screen_output_current(), 1, app);
}

struct ui_kv_row ui_app_log_pane_line(int i, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size;
    return (struct ui_kv_row){ .value = ui_log_line(arg, (size_t)i, NULL), .indent = 1, .right_pad = 1 };
}

void ui_app_sync_log_pane(struct ui_app *app, struct ui_log *l, const char *path, const char *title)
{
    struct ui_pane *p = app->pane;
    if (!p) return;
    if (app->pane_title != title) app->dirty = 1;
    app->pane_title = title;
    if (!p->line || p->line == ui_app_log_pane_line) {
        p->line = ui_app_log_pane_line;
        p->arg = l;
    }
    size_t old_top = l->top, old_count = l->count + !!l->used;
    l->top = p->top > 0 ? (size_t)p->top : 0;
    l->view_rows = p->area.rows > 0 ? (size_t)p->area.rows : 1;
    int result = ui_log_tail_path(l, path), error = errno;
    /* Do not clobber a caller's own notice (e.g. pending keys/providers). */
    int owns = app->notice_buf && app->log_notice.text[0] && app->notice_buf->role == app->log_notice.role &&
               strcmp(app->notice_buf->text, app->log_notice.text) == 0;
    if (result < 0 && error != EAGAIN) {
        ui_log_reset(l);
        if (app->notice_buf) {
            const char *msg = N_("Cannot read %s: %s");
            struct ui_notice notice = {0};
            ui_notice_set(&notice, THEME_ERROR, app_translate ? app_translate(msg) : msg, path, strerror(error));
            if (!app->notice_buf->text[0] || owns) {
                if (app->notice_buf->role != notice.role || strcmp(app->notice_buf->text, notice.text))
                    app->dirty = 1;
                *app->notice_buf = notice;
                app->log_notice = notice;
            } else {
                app->log_notice.text[0] = '\0';
            }
        } else fprintf(stderr, "Cannot read %s: %s\n", path, strerror(error));
    } else if (result >= 0) {
        if (owns) {
            app->notice_buf->text[0] = '\0';
            app->dirty = 1;
        }
        app->log_notice.text[0] = '\0';
    }
    size_t count = l->count + !!l->used, max = count > l->view_rows ? count - l->view_rows : 0;
    if (l->top > max) l->top = max;
    p->nlines = count > INT_MAX ? INT_MAX : (int)count;
    p->top = l->top > INT_MAX ? INT_MAX : (int)l->top;
    if (result > 0 || count != old_count || l->top != old_top) app->dirty = 1;
}

static int emit(struct ui_app *app, enum ui_app_event ev, int idx, const struct ui_input *in, int redraw)
{
    if (redraw) app->dirty = 1;
    int r = app->on_event ? app->on_event(app, ev, idx, in->key, in->mods,
                                          in->key == K_POINTER ? &in->pointer : NULL, app->arg) : UI_APP_CONT;
    return redraw && r == UI_APP_CONT ? UI_APP_REDRAW : r;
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
    if (app->raw_pointer && key == K_POINTER) return emit(app, UI_APP_EV_POINTER, in.pointer.hit, &in, 0);
    int act = in.action, pane_on = app->pane != NULL && app->pane_visible;
    if (key == K_CLOSE || act == ACT_QUIT) {
        if (!app->on_quit || app->on_quit(app->arg)) return UI_APP_QUIT;
        if (key == K_CLOSE) key_close_kept();
        return app_result(app, UI_APP_REDRAW, NULL);
    }
    if (app->on_input) {
        int r = app->on_input(app, &in, app->arg);
        if (r != UI_APP_PASS) return app_result(app, r, NULL);
    }
    int pane_result = app->pane_textsel && ui_app_pane_input ? ui_app_pane_input(app, &in) : UI_APP_PASS;
    if (pane_result != UI_APP_PASS) return app_result(app, pane_result, NULL);
    if (key == K_SHOWN) return emit(app, UI_APP_EV_SHOWN, 0, &in, 1);
    struct ui_pointer ptr = in.pointer;
    enum ui_pointer_kind pk = in.pointer_kind;
    if (app->custom_frame && key == K_POINTER) return emit(app, UI_APP_EV_POINTER, ptr.hit, &in, 0);
    if (key == K_POINTER) {
        const struct pointer_event *e = ptr.event;
        if (!e) return UI_APP_CONT;
        if (pk == UI_POINTER_SCROLL && e->wheel) {
            if (pane_on && ptr.hit == UI_APP_HIT_PANE)
                return ui_pane_key(app->pane, key, mods) == UI_PANE_REDRAW ? app_result(app, UI_APP_REDRAW, NULL) : UI_APP_CONT;
            struct ui_rect sb = app->layout.sidebar, bd = app->layout.body;
            int sidebar = has_sidebar(app, app->layout.cols, 0) && e->col >= sb.col &&
                          e->col < sb.col + sb.cols && e->row >= sb.row && e->row < sb.row + sb.rows;
            int body = !app->draw_body && e->col >= bd.col && e->col < bd.col + bd.cols &&
                       e->row >= bd.row && e->row < bd.row + bd.rows;
            if (sidebar || (body && !app->wheel_moves_sel)) {
                int *top = sidebar ? &app->sidebar_top : &app->list_top;
                int count = sidebar ? app->sidebar_count : app->list_count, rows = sidebar ? sb.rows : bd.rows;
                *top -= e->wheel * (sidebar ? 2 : 3);
                if (rows <= 0 || count <= 0) *top = 0;
                else ui_scroll_to_entry(-1, count, rows, top, NULL, NULL);
                return app_result(app, UI_APP_REDRAW, NULL);
            }
            if (body) {
                int step = e->wheel > 0 ? -1 : 1;
                int next = step_selectable(app->list_sel + step, app->list_count, step, app->list_is_title, app->arg);
                if (next == app->list_sel) return UI_APP_CONT;
                app->list_sel = next;
                return emit(app, UI_APP_EV_SELECT, next, &in, 1);
            }
        } else if (pk == UI_POINTER_CLICK || pk == UI_POINTER_DOUBLE) {
            const int hits[] = { UI_APP_HIT_SIDEBAR, UI_APP_HIT_TAB, UI_APP_HIT_LIST, UI_APP_HIT_PANE };
            const int tops[] = { app->sidebar_top, 0, app->list_top };
            const int counts[] = { app->sidebar_count, app->tab_count, app->list_count };
            int *sels[] = { &app->sidebar_sel, &app->tab_sel, &app->list_sel };
            enum ui_app_event list_event = pk == UI_POINTER_DOUBLE || app->single_click_activate ?
                                           UI_APP_EV_ACTIVATE : UI_APP_EV_SELECT;
            const enum ui_app_event events[] = { UI_APP_EV_SIDEBAR, UI_APP_EV_TAB, list_event };
            for (int lane = 0; lane < 3; lane++) {
                if (ptr.hit < hits[lane] || ptr.hit >= hits[lane + 1]) continue;
                int i = ptr.hit - hits[lane] + tops[lane];
                if (i < 0 || i >= counts[lane]) break;
                *sels[lane] = i;
                app->focus = UI_FOCUS_LIST;
                return emit(app, events[lane], i, &in, 1);
            }
            if (ptr.hit == UI_APP_HIT_PANE && pane_on) {
                app->focus = UI_FOCUS_PANE;
                return emit(app, UI_APP_EV_POINTER, ptr.hit, &in, 1);
            }
            if (ptr.hit >= UI_APP_HIT_BUTTON && ptr.hit < UI_APP_HIT_USER) {
                int i = ptr.hit - UI_APP_HIT_BUTTON;
                int help = app->help.lines || app->on_help;
                if (i < app->nbuttons || (i == app->nbuttons && help && app->auto_help_btn)) {
                    int id = i == app->nbuttons ? K_F1 : app->buttons[i].id;
                    if (app->button_back && id == app->button_back) return UI_APP_BACK;
                    if (id == K_F1 && help && (i == app->nbuttons || app->translate_buttons))
                        return ui_app_step(app, K_F1, 0);
                    return emit(app, UI_APP_EV_BUTTON, id, &in, 0);
                }
            }
        }
        return emit(app, UI_APP_EV_POINTER, ptr.hit, &in, 0);
    }

    int help = act == ACT_HELP ? ui_app_help(app) : ACT_NONE;
    if (help != ACT_NONE) {
        if (help == ACT_QUIT) {
            if (!app->on_quit || app->on_quit(app->arg)) return UI_APP_QUIT;
            key_close_kept();
        }
        return app_result(app, UI_APP_REDRAW, NULL);
    }
    int sb_focus = has_sidebar(app, app->layout.cols, 1);
    if ((act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) && (sb_focus || pane_on)) {
        enum ui_app_focus order[3];
        int n = 0, cur = 0;
        if (sb_focus) order[n++] = UI_FOCUS_SIDEBAR;
        order[n++] = UI_FOCUS_LIST;
        if (pane_on) order[n++] = UI_FOCUS_PANE;
        for (int i = 0; i < n; i++) if (order[i] == app->focus) cur = i;
        app->focus = order[(cur + (act == ACT_NEXT_FIELD ? 1 : -1) + n) % n];
        return app_result(app, UI_APP_REDRAW, NULL);
    }
    if (act == ACT_CANCEL) {
        int r = emit(app, UI_APP_EV_CANCEL, 0, &in, 0);
        if (r != UI_APP_CONT) return r;
        if (app->focus == UI_FOCUS_PANE) { app->focus = UI_FOCUS_LIST; return app_result(app, UI_APP_REDRAW, NULL); }
        if (app->focus == UI_FOCUS_LIST && sb_focus) {
            app->focus = UI_FOCUS_SIDEBAR;
            return app_result(app, UI_APP_REDRAW, NULL);
        }
        r = emit(app, UI_APP_EV_BACK, 0, &in, 0);
        return r != UI_APP_CONT ? r : app->esc_back ? UI_APP_BACK : app->esc_exits ? UI_APP_EXIT : UI_APP_CONT;
    }
    if (app->focus == UI_FOCUS_PANE && pane_on) {
        enum ui_pane_result pr = ui_pane_key(app->pane, key, mods);
        if (pr == UI_PANE_REDRAW) return app_result(app, UI_APP_REDRAW, NULL);
        if (pr == UI_PANE_QUIT) return UI_APP_QUIT;
    }
    int sidebar = app->focus == UI_FOCUS_SIDEBAR && has_sidebar(app, app->layout.cols, 0);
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
            return emit(app, sidebar ? UI_APP_EV_SIDEBAR : UI_APP_EV_SELECT, next, &in, 1);
        }
        if (key == '\n' || key == '\r' || (sidebar && key == K_RIGHT)) {
            if (sidebar) { app->focus = UI_FOCUS_LIST; return app_result(app, UI_APP_REDRAW, NULL); }
            int r = emit(app, UI_APP_EV_ACTIVATE, *sel, &in, 0);
            if (r != UI_APP_CONT) return r;
        }
    }
    return emit(app, UI_APP_EV_KEY, app->list_sel, &in, 0);
}

int ui_app_run(struct ui_app *app)
{
    app->dirty = 1;
    int result = 0;
    screen_cursor(CURSOR_ARROW);
    for (;;) {
        if (app->on_tick && app_result(app, app->on_tick(app, app->arg), &result)) break;
        if (app->on_sync) app->on_sync(app, app->arg);
        if (app->dirty || app->painted_gen != app->frame_gen ||
            app->layout.cols != screen_cols() || app->layout.rows != screen_rows()) app_draw(app);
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
    return result;
}
