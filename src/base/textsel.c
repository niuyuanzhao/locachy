/* Text shown, to select with the pointer and copy (textsel.h): the
 * installer's pages and packages' panes. A cell: its character's UTF-8, ""
 * for none, "\1" for the right half of a wide one; a place in the selection:
 * row * SHOWN_COLS + col. */
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "clipboard.h"
#include "textsel.h"
#include "ui-app.h"
#include "ui-form.h"

static __typeof__(base_tr) textsel_translate __attribute__((weakref("base_tr")));

#define SHOWN_ROWS 160
#define SHOWN_COLS 512
static char (*shown)[SHOWN_COLS][5]; /* from the first picture: a program that draws none has none */
static struct { int active, dragging, anchor, end; } sel;

void textsel_frame(void)
{
    if (!shown) {
        shown = calloc(SHOWN_ROWS, sizeof *shown);
    } else {
        memset(shown, 0, SHOWN_ROWS * sizeof *shown);
    }
}

static void keep(int col, int row, const char *s)
{
    if (!shown || row < 0 || row >= SHOWN_ROWS) return;
    const unsigned char *p = (const unsigned char *)s, *end = p + strlen(s);
    while (p < end && col < SHOWN_COLS) {
        const unsigned char *from = p;
        int w = screen_char_cells(base_utf8_decode(&p, end));
        if (w == 0) continue; /* screen_text also skips zero-cell glyphs */
        if (col >= 0 && p - from < 5) {
            memcpy(shown[row][col], from, (size_t)(p - from));
            shown[row][col][p - from] = '\0';
        }
        for (int k = 1; k < w && col + k < SHOWN_COLS; k++) {
            if (col + k >= 0) strcpy(shown[row][col + k], "\1");
        }
        col += w;
    }
}

void textsel_put(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    screen_text(col, row, s, fg, bg);
    keep(col, row, s);
}

void textsel_put_fit(int col, int row, const char *s, int width, int pad, uint32_t fg, uint32_t bg)
{
    if (!s || width <= 0) return;
    ui_draw_fit(col, row, s, width, pad, fg, bg);
    keep(col, row, s);
}

int textsel_put_command(int col, int cont_col, int row, int bottom, int cols,
                        const char *command, uint32_t fg, uint32_t bg)
{
    if (!command || !*command) return bottom < 0 ? 0 : row;
    int count = 0, c = col;
    while (*command && (bottom < 0 || row < bottom)) {
        int avail = cols - c;
        if (avail < 4) avail = 4;
        size_t len = strlen(command), cut = len;
        if (ui_cells(command) > avail) {
            int max_cells = avail > 2 ? avail - 2 : 1;
            size_t lim = ui_cut(command, max_cells, len);
            cut = lim;
            while (cut > 0 && command[cut] != ' ') cut--;
            if (!cut) cut = strcspn(command, " ");
        }
        const char *rest = command + cut;
        while (*rest == ' ') rest++;
        int cont = *rest != '\0';
        if (bottom >= 0) {
            char stack[512];
            size_t need = cut + (cont ? 3 : 1);
            char *buf = need <= sizeof stack ? stack : malloc(need);
            if (buf) {
                memcpy(buf, command, cut);
                if (cont) { buf[cut] = ' '; buf[cut + 1] = '\\'; buf[cut + 2] = '\0'; }
                else buf[cut] = '\0';
                textsel_put(c, row, buf, fg, bg);
                if (buf != stack) free(buf);
            }
            row++;
        }
        command = rest;
        c = cont_col;
        count++;
    }
    return bottom < 0 ? count : row;
}

static int bounds(int *a, int *b)
{
    if (!sel.active || !shown) return 0;
    *a = sel.anchor < sel.end ? sel.anchor : sel.end;
    *b = sel.anchor < sel.end ? sel.end : sel.anchor;
    return 1;
}

void textsel_draw(uint32_t fg, uint32_t bg)
{
    int a, b;
    if (!bounds(&a, &b)) return;
    for (int i = a; i <= b && i / SHOWN_COLS < screen_rows(); i++) {
        const char *ch = shown[i / SHOWN_COLS][i % SHOWN_COLS];
        if (ch[0] && ch[0] != '\1') screen_text(i % SHOWN_COLS, i / SHOWN_COLS, ch, fg, bg);
    }
}

char *textsel_get(void)
{
    int a, b;
    if (!bounds(&a, &b)) return NULL;
    char *text = malloc((size_t)(b - a + 2) * 5 + 1);
    if (!text) return NULL;
    size_t n = 0, line = 0;
    int row = a / SHOWN_COLS;
    for (int i = a; i <= b; i++) {
        if (i / SHOWN_COLS != row) {
            while (n > line && text[n - 1] == ' ') n--;
            text[n++] = '\n';
            line = n;
            row = i / SHOWN_COLS;
        }
        const char *ch = shown[row][i % SHOWN_COLS];
        if (ch[0] == '\1') continue;
        size_t len = ch[0] ? strlen(ch) : 1;
        memcpy(text + n, ch[0] ? ch : " ", len);
        n += len;
    }
    while (n > line && text[n - 1] == ' ') n--;
    text[n] = '\0';
    return text;
}

int textsel_active(void)
{
    return sel.active;
}

void textsel_clear(void)
{
    sel.active = sel.dragging = 0;
}

static int word_cell(int row, int col)
{
    const char *ch = shown[row][col];
    return ch[0] && strcmp(ch, " ") != 0;
}

/* Trim the blank cells around a displayed line. */
static void line_bounds(int row, int *a, int *b)
{
    for (*a = 0; *a < SHOWN_COLS - 1 && !word_cell(row, *a); ++*a) {}
    for (*b = SHOWN_COLS - 1; *b > *a && !word_cell(row, *b); --*b) {}
}

int textsel_pointer(const struct pointer_event *e, int may_start)
{
    int inside = shown && e->row >= 0 && e->row < SHOWN_ROWS && e->col >= 0 && e->col < SHOWN_COLS;
    int at = inside ? e->row * SHOWN_COLS + e->col : sel.end;
    if (e->cancelled) {
        if (!sel.dragging || e->button != BTN_LEFT) return TEXTSEL_NONE;
        textsel_clear();
        return TEXTSEL_ON;
    }
    if (sel.dragging && e->button == BTN_LEFT && !e->pressed) {
        sel.end = at;
        sel.dragging = 0;
        if (sel.anchor != sel.end) return TEXTSEL_MADE;
        sel.active = 0; /* a click: no selection */
        return TEXTSEL_ON;
    }
    if (sel.dragging && (e->wheel || e->hwheel || e->gesture || e->scroll_dx || e->scroll_dy ||
                         (e->button && e->button != BTN_LEFT))) return TEXTSEL_ON;
    if (!inside) return TEXTSEL_NONE;
    if (e->button == BTN_LEFT && e->pressed) {
        if (!may_start) return TEXTSEL_NONE;
        sel.active = sel.dragging = 1;
        sel.anchor = sel.end = at;
        if (e->clicks < 2) return TEXTSEL_ON;
        int a = e->col, b = e->col;
        if (e->clicks == 2) {
            while (a > 0 && word_cell(e->row, a - 1)) a--;
            while (b + 1 < SHOWN_COLS && word_cell(e->row, b + 1)) b++;
        } else line_bounds(e->row, &a, &b);
        sel.anchor = e->row * SHOWN_COLS + a;
        sel.end = e->row * SHOWN_COLS + b;
        sel.dragging = 0;
        return TEXTSEL_MADE;
    }
    if (!sel.dragging) return TEXTSEL_NONE;
    sel.end = at;
    return TEXTSEL_ON;
}

static int copy_status(int primary, const char *text, char *msg, size_t size)
{
    int status = text ? clipboard_set(primary, text, strlen(text)) : CLIPBOARD_FAILED;
    if (!msg || !size) return status;
    if (status != CLIPBOARD_OK) {
        int error = status != CLIPBOARD_TRUNCATED && status != CLIPBOARD_TERMINAL_ONLY;
        snprintf(msg, size, error ? _("Not copied: %s") : _("Partly copied: %s"), _(clipboard_error(status)));
        return status;
    }
    msg[0] = '\0';
    if (primary) return status;
    /* Of several lines, how many and the first: a notice is one line. */
    int lines = 1;
    size_t first = strcspn(text, "\n");
    for (const char *s = text; (s = strchr(s, '\n')) != NULL; s++) {
        lines += s[1] != '\0';
    }
    if (lines == 1) {
        snprintf(msg, size, _("Copied: %.200s"), text);
    } else {
        snprintf(msg, size, P_("Copied %d line: %.*s ...", "Copied %d lines: %.*s ...", (unsigned long)lines), lines,
                 (int)(first < 200 ? first : 200), text);
    }
    return status;
}

int textsel_copy(int primary, const char *text, char *msg, size_t size)
{
    int status = copy_status(primary, text, msg, size);
    return status == CLIPBOARD_OK ? 0 :
           (status != CLIPBOARD_TRUNCATED && status != CLIPBOARD_TERMINAL_ONLY) ? 1 : 2;
}

void textsel_copy_notice(int status, const char *msg, void *arg)
{
    struct ui_notice *n = arg;
    int error = status != CLIPBOARD_OK && status != CLIPBOARD_TRUNCATED && status != CLIPBOARD_TERMINAL_ONLY;
    if (n && msg)
        ui_notice_set(n, error ? THEME_ERROR : THEME_ACCENT_TEXT, "%s", msg);
}

int textsel_copy_to_notice(int primary, const char *text, struct ui_notice *n)
{
    char msg[sizeof n->text];
    int status = copy_status(primary, text, n ? msg : NULL, sizeof msg);
    textsel_copy_notice(status, n ? msg : NULL, n);
    return status == CLIPBOARD_OK;
}

int textsel_pointer_copy(const struct pointer_event *e, int may_start,
                         void (*notice)(int status, const char *msg, void *), void *arg)
{
    int primary = 1, result;
    int row = e->row;
    if (may_start && !e->cancelled && e->button == BTN_RIGHT && e->pressed && shown &&
        row >= 0 && row < SHOWN_ROWS && e->col >= 0 && e->col < SHOWN_COLS) {
        sel.dragging = 0;
        if (textsel_active()) {
            int pick = ui_menu(e->col, row, (const char *const[]){ _("Copy"), _("Clear selection"), NULL });
            if (pick == 1) textsel_clear();
            if (pick != 0) return TEXTSEL_ON;
        } else {
            int a, b;
            line_bounds(row, &a, &b);
            if (!word_cell(row, a)) return TEXTSEL_NONE;
            if (ui_menu(e->col, row, (const char *const[]){ _("Copy line"), NULL }) != 0) return TEXTSEL_ON;
            sel.anchor = row * SHOWN_COLS + a;
            sel.end = row * SHOWN_COLS + b;
            sel.active = 1;
        }
        primary = 0;
        result = TEXTSEL_ON;
    } else result = textsel_pointer(e, may_start);
    if (!primary || result == TEXTSEL_MADE) {
        char *text = textsel_get(), msg[256];
        int status = copy_status(primary, text, notice ? msg : NULL, sizeof msg);
        if (notice) notice(status, msg, arg);
        free(text);
    }
    return result;
}

int ui_app_clear_pane_selection(struct ui_app *app)
{
    int had = textsel_active() || (app->pane_select_all && *app->pane_select_all);
    textsel_clear();
    if (app->pane_select_all) *app->pane_select_all = 0;
    return had;
}

int ui_app_copy_pane(struct ui_app *app)
{
    int all = app->pane_select_all && *app->pane_select_all;
    char *text = all ? NULL : textsel_get();
    struct ui_notice before = app->notice_buf ? *app->notice_buf : (struct ui_notice){0};
    if ((!text || !text[0]) && app->pane_copy_source) {
        free(text);
        text = app->pane_copy_source(all, app->arg);
    }
    const char *copy = text && (text[0] || all) ? text : app->pane_copy_fallback;
    if (copy) textsel_copy_to_notice(0, copy, app->notice_buf);
    else if (!all && app->pane_no_selection && app->notice_buf && before.role == app->notice_buf->role &&
             strcmp(before.text, app->notice_buf->text) == 0)
        ui_notice_set(app->notice_buf, THEME_ACCENT_TEXT, "%s", textsel_translate ?
                      textsel_translate(app->pane_no_selection) : app->pane_no_selection);
    free(text);
    if (app->pane_select_all) *app->pane_select_all = 0;
    app->dirty = 1;
    return UI_APP_REDRAW;
}

int ui_app_pane_input(struct ui_app *app, const struct ui_input *in)
{
    if (!app->pane_textsel) return UI_APP_PASS;
    const struct pointer_event *e = in->pointer.event;
    if (e && (!e->wheel || e->cancelled)) {
        int id = in->pointer.hit, hit = (app->pane_select_hit && id == app->pane_select_hit) ||
            (app->pane_select_footer && e->row == app->layout.footer.row) ||
            (id == UI_APP_HIT_PANE && (app->pane_select_footer || e->row >= app->layout.pane.row)) ||
            (app->pane_select_body && e->row >= app->layout.body.row && e->row < app->layout.body.row + app->layout.body.rows);
        struct ui_notice feedback = {0};
        int acted = textsel_pointer_copy(e, hit, app->pane_quiet_pointer_copy ? NULL : textsel_copy_notice, &feedback);
        if (feedback.text[0] && app->notice_buf) *app->notice_buf = feedback;
        if (acted == TEXTSEL_NONE) return UI_APP_PASS;
        if (app->pane_select_all) *app->pane_select_all = 0;
        return UI_APP_REDRAW;
    }
    if (in->action == ACT_COPY && (textsel_active() || app->pane_copy_source || app->pane_copy_fallback || app->pane_no_selection))
        return ui_app_copy_pane(app);
    if (in->action == ACT_SELECT_ALL && app->pane_select_all) {
        textsel_clear();
        *app->pane_select_all = 1;
        if (app->pane_all_selected && app->notice_buf)
            ui_notice_set(app->notice_buf, THEME_ACCENT_TEXT, "%s", textsel_translate ?
                          textsel_translate(app->pane_all_selected) : app->pane_all_selected);
        return UI_APP_REDRAW;
    }
    return UI_APP_PASS;
}
