/* Lock painting on native outputs of different sizes/scales, without PAM,
 * DRM, input devices or a running lock. Build with gc-sections: only draw
 * and the shared state it reads are linked from progs/lock.c. The screen's
 * stand-ins take test_ names so the base library's screen.o linked beside
 * them keeps its own. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define screen_cols test_screen_cols
#define screen_rows test_screen_rows
#define screen_pixels test_screen_pixels
#define screen_cells test_screen_cells
#define screen_output_current test_screen_output_current
#define screen_draw_outputs test_screen_draw_outputs
#define screen_fill test_screen_fill
#define screen_fill_px test_screen_fill_px
#define screen_text test_screen_text
#define screen_bar test_screen_bar
#define screen_flush test_screen_flush
#define screen_osk_height test_screen_osk_height
#define cc_rotation test_cc_rotation
#define ui_hits_clear test_ui_hits_clear
#define ui_hit test_ui_hit
#define main lock_main
#include "../progs/lock.c"
#include "i18n-stub.h"
#undef main

static int extended_fixture = 1, selected, count = 2, fills[2], flushes, fake_osk_h;
static int columns[] = { 151, 160 }, row_count[] = { 42, 44 };
static int pixels_w[] = { 1366, 1920 }, pixels_h[] = { 768, 1080 };
static char picture[2][80][200];
static struct button { int col, row, ncols, nrows, id; uint32_t bg; } buttons[2][3]; /* by HIT_* */
static uint32_t filled;
#define osk_btn(i) buttons[i][HIT_OSK]
#define rotate_btn(i) buttons[i][HIT_ROTATE]

int screen_cols(void) { return columns[selected]; }
int screen_rows(void) { return row_count[selected]; }
void screen_pixels(int *w, int *h) { *w = pixels_w[selected]; *h = pixels_h[selected]; }
void screen_cells(int *cw, int *ch, int *top) { *cw = 8; *ch = 16; *top = 24; }
int screen_output_current(void) { return selected; }
int screen_osk_height(void) { return fake_osk_h; }
static int can_rotate, rotate_on;
int cc_rotation(int tablet_on, int *on, int toggle) { (void)tablet_on; assert(!toggle); *on = rotate_on; return can_rotate; }
void ui_hits_clear(void) { memset(buttons[selected], 0, sizeof buttons[selected]); }
void ui_hit(int col, int row, int ncols, int nrows, int id)
{
    assert(id > 0 && id < 3 && !buttons[selected][id].id);
    buttons[selected][id] = (struct button){ col, row, ncols, nrows, id, filled };
}
void screen_draw_outputs(int input, void (*paint)(int, int, void *), void *arg)
{
    assert(input == selected);
    if (extended_fixture) {
        for (int i = 0; i < count; i++) {
            if (i == input) continue;
            selected = i;
            paint(i, 0, arg);
        }
    }
    selected = input;
    paint(input, 1, arg);
    screen_flush();
}
void screen_fill(int col, int row, int ncols, int nrows, uint32_t color) {
    assert(col >= 0 && row >= 0 && col + ncols <= columns[selected] && row + nrows <= row_count[selected]);
    filled = color;
}
void screen_fill_px(int x, int y, int w, int h, uint32_t color) {
    assert(x == 0 && y == 0 && w == pixels_w[selected] && h == pixels_h[selected] && color == BG);
    memset(picture[selected], ' ', sizeof picture[selected]);
    fills[selected]++;
}
void screen_text(int col, int row, const char *text, uint32_t fg, uint32_t bg) {
    (void)fg; (void)bg;
    assert(row >= 0 && row < row_count[selected]);
    for (int i = 0; text[i] && col + i < columns[selected]; i++) picture[selected][row][col + i] = text[i];
}
void screen_bar(const char *title, const char *ime) { (void)ime; assert(!strcmp(title, "locked")); }
void screen_flush(void) { flushes++; }

static int line_of(int output, const char *text) {
    for (int row = 0; row < row_count[output]; row++) {
        char line[201];
        memcpy(line, picture[output][row], (size_t)columns[output]);
        line[columns[output]] = '\0';
        if (strstr(line, text)) return row;
    }
    return -1;
}
static void check(void) {
    for (int i = 0; i < (extended_fixture ? count : 1); i++) {
        assert(fills[i] > 0);
        int prompt = line_of(i, "Password: ***_");
        int failure = line_of(i, "Wrong password.");
        int footer = line_of(i, "Enter: unlock");
        assert(prompt >= 0 && failure > prompt && failure < footer && footer == row_count[i] - 2);
        assert(line_of(i, "Fingerprint: waiting") > prompt);
        assert(line_of(i, "Face: waiting") > prompt);
        int btn_line = line_of(i, "On-screen keyboard");
        if (strcmp(osk_setting, "off") != 0) {
            int want_h = row_count[i] >= 18 ? 3 : 1;
            assert(osk_btn(i).id == HIT_OSK && osk_btn(i).ncols >= (can_rotate ? 23 : 24) && osk_btn(i).nrows == want_h);
            assert(osk_btn(i).row > failure && osk_btn(i).row + osk_btn(i).nrows <= footer);
            assert(btn_line == osk_btn(i).row + osk_btn(i).nrows / 2);
        } else {
            assert(osk_btn(i).id == 0 && btn_line < 0);
        }
        /* The rotation button: beside the keyboard's, as large, on the screen. */
        const struct button *k = &osk_btn(i), *b = &rotate_btn(i);
        assert(!b->id == !can_rotate && line_of(i, rotate_on ? "Rotate lock" : "Rotate on") < 0);
        if (can_rotate) {
            assert(line_of(i, rotate_on ? "Rotate on" : "Rotate lock") == b->row + b->nrows / 2);
            assert(b->bg == (rotate_on ? theme_rgb(THEME_ACCENT, 0x46669A) : theme_rgb(THEME_CONTROL, 0x304860)));
            assert(b->row > failure && b->row + b->nrows <= footer && b->col >= 0 && b->col + b->ncols <= columns[i]);
            assert(!k->id || (k->row == b->row && k->nrows == b->nrows && k->ncols == b->ncols && k->col + k->ncols < b->col));
        }
    }
    assert(!strcmp(typed, "abc") && password.caret == 3 && ways[0].a.pid == 123 && ways[0].a.asking);
}
int main(void) {
    snprintf(user, sizeof user, "example");
    assert(ui_edit_replace(&password, "abc"));
    snprintf(status_line, sizeof status_line, "Wrong password.");
    ways[0].a.pid = 123; ways[0].a.asking = 1;
    snprintf(ways[0].a.prompt, sizeof ways[0].a.prompt, "Password:");
    ways[1].on = ways[2].on = 1;
    ways[1].a.pid = 124; ways[2].a.pid = 125;
    selected = 1;
    screen_draw_outputs(screen_output_current(), draw_output, NULL);
    check();
    assert(selected == 1 && flushes == 1);
    assert(osk_btn(0).bg == theme_rgb(THEME_CONTROL, 0x304860) && osk_btn(1).bg == theme_rgb(THEME_CONTROL, 0x304860));
    puts("PASS lock lays out one shared authentication state natively on 1366x768 and 1920x1080 outputs");
    /* With OSK open on the input output, that output's button highlights with THEME_ACCENT. */
    fake_osk_h = 240;
    screen_draw_outputs(screen_output_current(), draw_output, NULL);
    assert(osk_btn(1).id == HIT_OSK && osk_btn(1).bg == theme_rgb(THEME_ACCENT, 0x46669A));
    assert(osk_btn(0).id == HIT_OSK && osk_btn(0).bg == theme_rgb(THEME_CONTROL, 0x304860));
    fake_osk_h = 0;
    /* A short, high-scale screen and a portrait canvas: native rows, no
     * fitted shared image, and no password/error pushed below the footer. */
    row_count[0] = 13; columns[0] = 48;
    pixels_w[1] = 1080; pixels_h[1] = 1920; row_count[1] = 79; columns[1] = 90;
    screen_draw_outputs(screen_output_current(), draw_output, NULL); check();
    assert(selected == 1);
    puts("PASS lock compacts short screens independently while retaining a portrait output's native layout");
    count = 1; selected = 0;
    screen_draw_outputs(screen_output_current(), draw_output, NULL); check();
    count = 2; selected = 1;
    screen_draw_outputs(screen_output_current(), draw_output, NULL); check();
    assert(selected == 1 && ways[0].a.pid == 123 && !strcmp(typed, "abc"));
    puts("PASS lock redraw after output removal/reappearance preserves the password and PAM transaction");
    /* With an accelerometer: a second button, on a short and a portrait screen, the keyboard open or not. */
    can_rotate = 1;
    for (rotate_on = 0; rotate_on < 2; rotate_on++) {
        screen_draw_outputs(screen_output_current(), draw_output, NULL); check();
        fake_osk_h = 240;
        screen_draw_outputs(screen_output_current(), draw_output, NULL);
        assert(osk_btn(1).bg == theme_rgb(THEME_ACCENT, 0x46669A) && rotate_btn(1).row == osk_btn(1).row);
        fake_osk_h = 0;
        snprintf(osk_setting, sizeof osk_setting, "off");
        screen_draw_outputs(screen_output_current(), draw_output, NULL); check();
        snprintf(osk_setting, sizeof osk_setting, "tablet");
    }
    /* Too narrow for the words: they are cut, not drawn over each other. */
    columns[0] = 32; rotate_on = 0;
    screen_draw_outputs(screen_output_current(), draw_output, NULL);
    assert(osk_btn(0).ncols == 15 && rotate_btn(0).col == osk_btn(0).col + 17 && line_of(0, "Rotate lock") == osk_btn(0).row);
    assert(line_of(0, "On-screen keyboard") < 0 && line_of(0, "On-screen") == osk_btn(0).row);
    columns[0] = 48; can_rotate = 0;
    puts("PASS lock shows the rotation button beside the keyboard's, with its state, where there is an accelerometer");
    /* osk="off" hides the login screen's keyboard button cleanly. */
    snprintf(osk_setting, sizeof osk_setting, "off");
    screen_draw_outputs(screen_output_current(), draw_output, NULL); check();
    snprintf(osk_setting, sizeof osk_setting, "tablet");
    puts("PASS lock draws a large On-screen keyboard button when enabled and hides it when osk=off");
    extended_fixture = 0; selected = 0;
    screen_draw_outputs(screen_output_current(), draw_output, NULL); check();
    puts("PASS lock retains one safely mirrored layout when native per-output mode is unavailable");
    /* In a view: no Rotate button even when the host has an accelerometer, while OSK stays available. */
    in_view = 1; can_rotate = 1; rotate_on = 1;
    screen_draw_outputs(screen_output_current(), draw_output, NULL);
    assert(osk_btn(0).id == HIT_OSK && rotate_btn(0).id == 0 && line_of(0, "Rotate") < 0);
    in_view = 0; can_rotate = 0;
    puts("PASS lock --view hides the rotation button while keeping On-screen keyboard");
    return 0;
}
