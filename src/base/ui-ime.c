/* The input method in a line editor and on a text screen, over ime.h: apart
 * from the engine (ime.c), which draws nothing. */
#include "base.h"
#include "ime.h"
#include "ui-form.h"

#ifdef CONFIG_IME
int ui_ime_line_callback(const struct ui_input *in, const char **commit, const char **notice, void *arg)
{
    struct ui_ime_line_state *state = arg;
    if (state) state->passthrough = 0;
    *commit = *notice = NULL;
    int key = in->key;
    if (key == K_CTRL_SPACE || key == K_ACT_IME_CN || key == K_ACT_IME_RAW || key == K_ACT_IME_WIDTH) {
        const char *message = NULL;
        if (ime_action(key, &message) && key == K_ACT_IME_WIDTH) *notice = message;
        return 1;
    }
    if (ime_mode() == IME_MODE_CN && ime_width_key(key, in->mods)) {
        *notice = ime_toggle_width();
        return 1;
    }
    int taken = ime_process_key(key);
    *commit = ime_get_commit();
    int committed = *commit && **commit;
    /* English can finish a word while passing its delimiter to the editor. */
    if (state) state->passthrough = !taken && committed;
    return taken || committed;
}

int ui_ime_draw_overlay(const struct ui_ime_overlay *o)
{
    char preedit[512], candidates[512];
    if (!o || o->row < 0 || !ime_get_overlay(preedit, candidates, sizeof preedit)) return 0;
    int two = o->row > 1 && (o->fixed_rows || candidates[0]);
    if (o->fill) screen_fill(0, o->row - two, o->width, 1 + two, o->bg);
    screen_text(o->col, o->row - two, preedit, o->preedit_fg, o->bg);
    if (two) screen_text(o->col, o->row, candidates, o->candidates_fg, o->bg);
    return 1 + two;
}
#endif
