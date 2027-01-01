/* F1's help panel (base.h ui_help): the program's own keys, then the keys every
 * program has. The table is key-action.c's, so a program that shows this links it. */
#include <errno.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>

#include "ui-app.h"

static const struct ui_help_line every_program[] = {
    { "Ctrl+Q", N_("Quit, asking first when work would be lost") },
    { "Esc", N_("Close the innermost menu, dialog or search; else back one level") },
    { "Super+Esc", N_("Home; the program waits where it is") },
    { "F1", N_("This help") },
    { "Tab, Shift+Tab", N_("Next or previous field") },
    { "Ctrl+C, Ctrl+X, Ctrl+V", N_("Copy, cut, paste") },
    { "Ctrl+Z, Ctrl+Shift+Z", N_("Undo, redo") },
    { "Ctrl+A", N_("Select all") },
    { "Ctrl+F, F3, Shift+F3", N_("Find; next, previous match") },
    { NULL, NULL },
};

static int help_count(const struct ui_help_line *l, int *keyw)
{
    int n = 0;
    for (; l && l->keys; l++, n++) {
        int w = ui_cells(l->keys);
        if (w > *keyw) *keyw = w;
    }
    return n;
}

struct help_source { const struct ui_help_line *lines; int own, heading, keyw; };

static struct ui_kv_row help_line(int i, char *buf, size_t size, void *arg)
{
    (void)buf;
    (void)size;
    const struct help_source *s = arg;
    if (i == s->heading)
        return (struct ui_kv_row){ .value = _("Every program"), .indent = 1, .kind = UI_KV_HEADING };
    if (i == s->own) return (struct ui_kv_row){0};
    const struct ui_help_line *l = i < s->own ? &s->lines[i] : &every_program[i - s->heading - 1];
    return (struct ui_kv_row){ .key = l->keys, .value = _(l->what), .key_width = s->keyw, .indent = 2 };
}

int ui_help(const char *title, const struct ui_help_line *lines)
{
    struct help_source src = { .lines = lines };
    src.own = help_count(lines, &src.keyw);
    src.heading = src.own + (src.own > 0);
    struct ui_pane pane = { .hit = -1, .line = help_line, .arg = &src,
        .nlines = src.heading + 1 + help_count(every_program, &src.keyw), .flags = UI_PANE_WHEEL_OUTSIDE };
    const char *close = _("[Esc / F1: close]");
    int close_w = ui_cells(close), redraw = 1;
    screen_cursor(CURSOR_ARROW);
    for (;;) {
        int cols = screen_cols(), rows = screen_rows(), body = rows > 3 ? rows - 3 : 0;
        int close_col = cols > 1;
        if ((redraw || pane.area.cols != cols || pane.area.rows != body) && cols > 0 && rows > 1) {
            pane.area = (struct ui_rect){ 0, 2, cols, body };
            pane.bg = theme_rgb(THEME_PANEL, 0x203048);
            pane.fg = theme_rgb(THEME_FG, 0xD0D0D0);
            screen_fill(0, 1, cols, rows - 1, pane.bg);
            if (rows > 2) screen_text(1, 1, title, theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF), pane.bg);
            ui_pane_draw(&pane);
            screen_text(close_col, rows - 1, close, theme_rgb(THEME_ON_ACCENT, 0x203048),
                        theme_rgb(THEME_ACCENT, 0x80C0FF));
            screen_flush();
        }
        errno = 0;
        int key = key_poll_timeout(-1, -1);
        if (!key && errno == EINTR) return ACT_NONE;
        int mods = keys_modifiers();
        struct ui_pointer ptr;
        enum ui_pointer_kind kind = ui_pointer_event(key, mods, &ptr);
        if (ptr.action == ACT_HELP) return ACT_NONE;
        const struct pointer_event *e = ptr.event;
        if (e && !e->cancelled) {
            int inside = kind != UI_POINTER_NONE && e->col >= 0 && e->col < cols && e->row >= 1 && e->row < rows;
            if (!inside && e->pressed) return ACT_NONE;
            if (!inside) continue;
            if (e->button == BTN_LEFT && e->pressed && e->row == rows - 1 &&
                e->col >= close_col && e->col < close_col + close_w) return ACT_NONE;
        }
        enum ui_pane_result r = ui_pane_key(&pane, key, mods);
        if (r == UI_PANE_QUIT) return ACT_QUIT;
        if (r == UI_PANE_BACK) return ACT_NONE;
        redraw = r == UI_PANE_REDRAW;
    }
}

int ui_app_help(const struct ui_app *app)
{
    if (!app || (!app->on_help && !app->help.lines)) return ACT_NONE;
    if (app->on_help) app->on_help(app->arg);
    else if (ui_help(_(app->help.title), app->help.lines) == ACT_QUIT) return ACT_QUIT;
    return ACT_HELP;
}

int ui_command_help(const struct ui_command_set *set, const char *title)
{
    if (set->count == SIZE_MAX) return ACT_NONE;
    struct ui_help_line *lines = calloc(set->count + 1, sizeof *lines);
    if (!lines) return ACT_NONE;
    size_t n = 0;
    for (size_t i = 0; i < set->count; i++) {
        const struct ui_command *c = &set->commands[i];
        if (!(c->projections & UI_CMD_HELP) || !c->shortcut) continue;
        unsigned state = c->state ? c->state(c->id, set->arg) : 0;
        if (state & (UI_CMD_HIDDEN | UI_CMD_DISABLED)) continue;
        const char *label = c->label && !c->description ? c->label(c->id, set->arg) : NULL;
        lines[n++] = (struct ui_help_line){ c->shortcut, c->description ? c->description : label ? label : c->name ? c->name : "" };
    }
    int result = ui_help(title, lines);
    free(lines);
    return result;
}
