/* Pure terminal grid and nonblocking PTY-output tests: no display or input
 * device is opened, no real clipboard is accessed; pointer events are
 * synthetic. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* the doubles below stand in for the base library's own (it is linked too) */
#define clipboard_error test_clipboard_error
#define clipboard_get test_clipboard_get
#define clipboard_set test_clipboard_set
#define keys_modifiers test_keys_modifiers
#define screen_bar test_screen_bar
#define screen_char_cells test_screen_char_cells
#define screen_cursor test_screen_cursor
#define screen_fill test_screen_fill
#define screen_flush test_screen_flush
#define screen_text test_screen_text
#define theme_get test_theme_get
#define uptime test_uptime
#define ui_command_menu test_ui_command_menu
#define main term_main
#include "../progs/term.c"
#include "i18n-stub.h"
#undef main
#include <assert.h>

static int mods, offer_fd = -1, copy_primary = 1, paste_primary = 1;
static int menu_calls, menu_pick, menu_col, menu_row;
static unsigned menu_disabled;
static size_t offer_size;
static char copied[256];
int keys_modifiers(void) { return mods; }
int clipboard_set(int primary, const void *text, size_t size)
{
    assert(primary == copy_primary && size < sizeof copied);
    memcpy(copied, text, size);
    copied[size] = '\0';
    return CLIPBOARD_OK;
}
const char *clipboard_error(int status) { (void)status; abort(); }
int clipboard_get(int primary, int *fd, size_t *size)
{
    assert(primary == paste_primary && offer_fd >= 0);
    *fd = dup(offer_fd);
    assert(*fd >= 0);
    *size = offer_size;
    return CLIPBOARD_OK;
}
double uptime(void) { abort(); }

int ui_command_menu(const struct ui_command_set *set, int col, int row)
{
    assert(set->count == 3);
    menu_calls++;
    menu_col = col;
    menu_row = row;
    menu_disabled = 0;
    for (size_t i = 0; i < set->count; i++) {
        const struct ui_command *c = &set->commands[i];
        assert((c->projections & UI_CMD_MENU) && c->name && c->shortcut);
        if (c->state && (c->state(c->id, set->arg) & UI_CMD_DISABLED)) menu_disabled |= 1u << i;
        if (c->id == menu_pick && !(menu_disabled & (1u << i))) return set->invoke(c->id, set->arg);
    }
    return menu_pick == UI_FORM_QUIT ? UI_FORM_QUIT : 0;
}

/* Standalone screen and shared-palette doubles. The screen records the RGB
 * actually used, not the tagged values stored in the terminal. */
static struct theme_palette test_theme = {
    .rgb = { [THEME_FG] = 0x202934, [THEME_BG] = 0xF6F8FB, [THEME_SELECTION] = 0xBBCDE2 },
    .ansi = { [1] = 0x912733, [4] = 0x245290, [9] = 0xA22943 },
};
const struct theme_palette *theme_get(void) { return &test_theme; }
static struct cell screen_drawn[8][64];
void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    assert(row >= 0 && row < 8 && fg <= 0xFFFFFF && bg <= 0xFFFFFF);
    for (; *s && col < cols; s++, col++) if (col >= 0) screen_drawn[row][col] = (struct cell){ (uint8_t)*s, fg, bg };
}
void screen_fill(int col, int row, int width, int height, uint32_t rgb)
{
    for (int r = row; r < row + height; r++)
        for (int c = col; c < col + width; c++) screen_text(c, r, " ", rgb, rgb);
}
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
void screen_cursor(int cursor) { (void)cursor; }
void screen_flush(void) {}
int screen_char_cells(uint32_t cp) { return base_unicode_char_cells(cp); }

static void setup_grid(int width, int height)
{
    free(grid); free(alt_grid); free(dirty); free(soft); free(alt_soft);
    free(history); free(history_soft);
    history = NULL; history_soft = NULL;
    hist_len = hist_head = view = 0;
    grid = calloc((size_t)width * height, sizeof *grid);
    alt_grid = calloc((size_t)width * height, sizeof *grid);
    dirty = calloc((size_t)height, 1);
    soft = calloc((size_t)height, 1);
    alt_soft = calloc((size_t)height, 1);
    cols = width; rows = height;
    reset_term();
    state = ST_NORM;
    utf_need = 0;
}

static void feed_text(const char *s)
{
    while (*s) feed((uint8_t)*s++);
}

static void color_is(int row, int col, int ch, uint32_t fg, uint32_t bg)
{
    struct cell c = screen_drawn[row][col];
    assert(c.ch == (uint32_t)ch && c.fg == fg && c.bg == bg);
}

static void test_theme_repaint(void)
{
    setup_grid(64, 3);
    feed_text("d\033[1mb\033[0;31;44ma\033[1mA\033[0;38;2;204;68;68;48;2;16;24;32;1mr"
              "\033[0;38;5;196;48;5;232me\033[39;49;7mv\033[0m\r\n"
              "live\r\n\r\n\033[?25l");
    assert(hist_len == 1);
    scroll_view(1);
    paint(1);
    color_is(1, 0, 'd', 0xD0D0D0, 0x101820);
    color_is(1, 1, 'b', 0xFFFFFF, 0x101820);
    color_is(1, 2, 'a', 0xCC4444, 0x4488CC);
    color_is(1, 3, 'A', 0xFF6666, 0x4488CC);
    color_is(1, 4, 'r', 0xCC4444, 0x101820);
    color_is(1, 5, 'e', 0xFF0000, 0x080808);
    color_is(1, 6, 'v', 0x101820, 0xD0D0D0);

    test_theme.config.scheme = THEME_LIGHT;
    memset(dirty, 1, (size_t)rows); /* K_SHOWN's repaint */
    paint(1);
    color_is(1, 0, 'd', 0x202934, 0xF6F8FB);
    color_is(1, 1, 'b', 0x202934, 0xF6F8FB);
    color_is(1, 2, 'a', 0x912733, 0x245290);
    color_is(1, 3, 'A', 0xA22943, 0x245290);
    color_is(1, 4, 'r', 0xCC4444, 0x101820);
    color_is(1, 5, 'e', 0xFF0000, 0x080808);
    color_is(1, 6, 'v', 0xF6F8FB, 0x202934);
    color_is(2, 0, 'l', 0x202934, 0xF6F8FB);
    selection.active = 1;
    selection.anchor = 2;
    selection.end = 3;
    paint(1);
    color_is(1, 2, 'a', 0x202934, 0xBBCDE2);
    test_theme.config.scheme = THEME_DARK;
    puts("PASS theme repaint: live grid, scrollback, defaults, bold, indexed ANSI, exact RGB and selection");
}

/* A pointer event on cell (col, row) of the terminal (the bar is above). */
static void point(int col, int row, int button, int pressed, int clicks, int wheel)
{
    struct pointer_event e = { .col = col, .row = row + 1, .button = button, .pressed = pressed,
                               .clicks = clicks, .wheel = wheel };
    const char *notice = NULL;
    pointer_input(&e, &notice);
    assert(!notice);
}

static void output_is(const char *expected)
{
    assert(output.size == strlen(expected) && memcmp(output.data, expected, output.size) == 0);
    free(output.data);
    memset(&output, 0, sizeof output);
}

static void choose_text(int a, int b, const char *expected)
{
    selection.active = 1;
    selection.anchor = a;
    selection.end = b;
    size_t size;
    char *text = selection_text(&size);
    assert(text && size == strlen(expected) && strcmp(text, expected) == 0);
    free(text);
}

static void test_context_menu(void)
{
    setup_grid(8, 3);
    feed_text("alpha\r\nbeta");
    const struct pointer_event right = { .col = 2, .row = 2, .button = BTN_RIGHT, .pressed = 1 };
    const char *notice = NULL;
    memset(dirty, 0, (size_t)rows);
    menu_pick = TERM_COPY;
    assert(pointer_input(&right, &notice) && !notice && !selection.active);
    assert(menu_calls == 1 && menu_col == right.col && menu_row == right.row && menu_disabled == 1);
    for (int row = 0; row < rows; row++) assert(dirty[row]);

    point(0, 0, BTN_LEFT, 1, 2, 0);
    assert(strcmp(copied, "alpha") == 0);
    copy_primary = 0;
    assert(pointer_input(&right, &notice) && notice && strcmp(notice, "Copied") == 0);
    assert(menu_calls == 2 && !menu_disabled && strcmp(copied, "alpha") == 0);
    notice = NULL;

    offer_size = 3;
    offer_fd = base_memfd_sealed("test-term-menu-paste", offer_size, "xyz");
    assert(offer_fd >= 0);
    paste_primary = 0;
    menu_pick = TERM_PASTE;
    assert(pointer_input(&right, &notice) && !notice && menu_calls == 3);
    output_is("xyz");
    close(offer_fd);
    offer_fd = -1;
    paste_primary = copy_primary = 1;

    menu_pick = TERM_SELECT_LINE;
    assert(pointer_input(&right, &notice) && !notice && menu_calls == 4);
    assert(selection.active && !selection.dragging && selection.anchor == cols && selection.end == 2 * cols - 1);
    assert(strcmp(copied, "beta") == 0);

    feed_text("\033[?1000;1006h");
    assert(!pointer_input(&right, &notice) && !notice && menu_calls == 4);
    struct pointer_event release = right;
    release.pressed = 0;
    assert(!pointer_input(&release, &notice));
    output_is("\033[<2;3;2M\033[<2;3;2m");
    mods = KEYS_SHIFT;
    menu_pick = 0;
    assert(pointer_input(&right, &notice) && !notice && menu_calls == 5 && !output.size);
    menu_pick = UI_FORM_QUIT;
    assert(pointer_input(&right, &notice) == UI_FORM_QUIT && !notice);
    mods = 0;
    puts("PASS terminal context menu: disabled copy, regular clipboard, select line and Shift override of PTY mouse tracking");
}

int main(void)
{
    test_theme_repaint();
    test_context_menu();
    setup_grid(120, 80);
    feed_text("To authenticate, visit:\r\nhttps://example.invalid/login\r\n"
              "  \xe2\x96\x88\xe2\x96\x88  \r\n"
              "  \xe2\x96\x80\xe2\x96\x84  \r\n");
    assert(grid[2 * cols + 2].ch == 0x2588 && grid[2 * cols + 3].ch == 0x2588);
    assert(grid[3 * cols + 2].ch == 0x2580 && grid[3 * cols + 3].ch == 0x2584);
    assert(cy == 4 && hist_len == 0);
    puts("PASS sequential login output preserves Unicode QR rows and spaces");

    setup_grid(8, 4);
    feed_text("abcdefghij\r\n中文🌍");
    assert(soft[0] == 1 && soft[1] == 0);
    choose_text(0, 2 * cols + 5, "abcdefghij\n中文🌍");
    choose_text(2 * cols + 1, 2 * cols + 5, "中文🌍");
    choose_text(2 * cols + 5, 2 * cols, "中文🌍");
    puts("PASS selection: soft wraps, hard newlines, wide placeholders and four-byte UTF-8");

    feed_text("\033[?2004h");
    assert(bracketed_paste);
    const char text[] = "one\r\n中文\t🌍\n\033[201~\001\xc2\x9b";
    assert(queue_paste(text, sizeof text - 1) == 0);
    const char expected[] = "\033[200~one\n中文\t🌍\n[201~\033[201~";
    assert(output.size == sizeof expected - 1 && memcmp(output.data, expected, output.size) == 0);
    free(output.data); memset(&output, 0, sizeof output);
    feed_text("\033[?2004l");
    assert(!bracketed_paste && queue_paste("one\ntwo\r\n", 9) == 0);
    assert(output.size == 8 && memcmp(output.data, "one\rtwo\r", 8) == 0);
    free(output.data); memset(&output, 0, sizeof output);
    puts("PASS bracketed paste modes, line endings and control-byte filtering");

    offer_size = 3;
    offer_fd = base_memfd_sealed("test-term-paste", offer_size, "abc");
    assert(offer_fd >= 0 && lseek(offer_fd, 1, SEEK_SET) == 1);
    for (int i = 0; i < 2; i++) {
        point(0, 0, BTN_MIDDLE, 1, 1, 0);
        output_is("abc");
        assert(lseek(offer_fd, 0, SEEK_CUR) == 1);
    }
    offer_size++;
    const char *notice = selection_clipboard(1, 1);
    assert(notice && strcmp(notice, "Cannot queue paste") == 0 && !output.size);
    close(offer_fd);
    offer_fd = -1;
    puts("PASS repeated clipboard paste keeps the shared offset and rejects an incomplete payload");

    send_key(3);
    assert(output.size == 1 && output.data[0] == 3);
    free(output.data); memset(&output, 0, sizeof output);
    puts("PASS Ctrl+C remains an interrupt byte");
    mods = KEYS_ALT;
    send_key('b'); output_is("\033b");
    send_key(K_LEFT); output_is("\033[1;3D");
    mods = KEYS_CTRL;
    send_key(K_LEFT); output_is("\033[1;5D");
    send_key(K_DEL); output_is("\033[3;5~");
    send_key(K_F1); output_is("\033[1;5P");
    send_key(K_F1 + 4); output_is("\033[15;5~");
    send_key('@');
    assert(output.size == 1 && output.data[0] == 0);
    free(output.data); memset(&output, 0, sizeof output);
    mods = KEYS_SHIFT;
    send_key('\t'); output_is("\033[Z");
    mods = 0;
    puts("PASS terminal modifiers: Alt text, Ctrl/Alt arrows, modified function keys and JIS Ctrl+@");

    static const char *const fkeys[] = { "\033OP", "\033OQ", "\033OR", "\033OS", "\033[15~", "\033[17~",
                                         "\033[18~", "\033[19~", "\033[20~", "\033[21~", "\033[23~", "\033[24~" };
    for (int i = 0; i < 12; i++) {
        send_key(K_F1 + i);
        assert(output.size == strlen(fkeys[i]) && memcmp(output.data, fkeys[i], output.size) == 0);
        free(output.data); memset(&output, 0, sizeof output);
    }
    send_key(K_INS);
    assert(output.size == 4 && memcmp(output.data, "\033[2~", 4) == 0);
    free(output.data); memset(&output, 0, sizeof output);
    puts("PASS F1..F12 and Insert send xterm's sequences");

    int p[2];
    assert(pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0);
    int pipe_size = fcntl(p[1], F_GETPIPE_SZ);
    assert(pipe_size > 0);
    size_t n = 4 * (size_t)pipe_size;
    char *payload = malloc(n);
    assert(payload);
    for (size_t i = 0; i < n; i++) payload[i] = (char)(i % 251);
    pty_fd = p[1];
    assert(write_output(payload, n / 2) == 0 && output.size > 0 && output.size < n / 2);
    assert(write_output(payload + n / 2, n / 2) == 0);
    assert(write_output(NULL, 0) == 0 && output.offset == 0);
    size_t received = 0;
    char buf[8192];
    while (received < n) {
        ssize_t got = read(p[0], buf, sizeof buf);
        if (got > 0) {
            assert(memcmp(payload + received, buf, (size_t)got) == 0);
            received += (size_t)got;
        } else assert(errno == EAGAIN);
        assert(write_output(NULL, 0) == 0);
    }
    assert(!output.data && !output.offset && !output.size);
    pty_fd = -1;
    close(p[0]); close(p[1]); free(payload);
    puts("PASS direct and queued writes preserve byte order across short writes and EAGAIN");
    setup_grid(4, 3);
    feed_text("abc");
    selection.active = 1;
    selection.anchor = 0; selection.end = 2;
    feed_text("d");
    assert(!selection.active);
    puts("PASS overwritten grid content invalidates its selection");

    setup_grid(4, 3);
    feed_text("1\r\n2\r\n3\r\n4\r\n5");
    assert(hist_len == 2 && view == 0 && shown_row(0)[0].ch == '3');
    point(0, 0, 0, 0, 0, 1);
    assert(view == 2 && shown_row(0)[0].ch == '1' && shown_row(2)[0].ch == '3');
    choose_text(0, 2 * cols, "1\n2\n3");
    point(0, 0, 0, 0, 0, -1);
    assert(view == 0);
    /* Partially scrolled back (view=1): live row 0 ('3') sits at visible row 1,
     * live row 1 ('4') at visible row 2, live row 2 ('5') is off-screen below. */
    scroll_view(1);
    memset(dirty, 0, (size_t)rows);
    feed_text("!"); /* single-byte output on off-screen live row 2 */
    assert(view == 1 && shown_row(0)[0].ch == '2' && shown_row(1)[0].ch == '3' && shown_row(2)[0].ch == '4');
    assert(!dirty[0] && !dirty[1] && !dirty[2]);
    feed_text("\033[2;2H*"); /* live row 1 is visible at row 2 */
    assert(view == 1 && dirty[2] && !dirty[0] && !dirty[1]);
    memset(dirty, 0, (size_t)rows);
    feed_text("\033[3;2H\r\n6"); /* scrolling newline shifts history under view */
    assert(view == 2 && shown_row(0)[0].ch == '2' && shown_row(2)[0].ch == '4');
    assert(dirty[2]);
    send_key('x');
    assert(view == 0);
    output_is("x");
    mods = KEYS_SHIFT;
    send_key(K_PGUP);
    assert(view == 2 && output.size == 0);
    send_key(K_PGDN);
    assert(view == 0 && output.size == 0);
    mods = 0;
    for (int i = 0; i < HISTORY + 5; i++) feed_text("z\r\n");
    assert(hist_len == HISTORY && history[(size_t)hist_head * hist_cols].ch == 'z');
    /* At full ring capacity with view == HISTORY, scrolling drops the oldest
     * visible line and must dirty all rows so paint() refreshes the viewport. */
    scroll_view(HISTORY);
    memset(dirty, 0, (size_t)rows);
    feed_text("q\r\n");
    assert(view == HISTORY && dirty[0] && dirty[1] && dirty[2]);
    send_key('y');
    assert(view == 0);
    output_is("y");
    puts("PASS history: kept lines, wheel and Shift+PgUp scroll back, what is looked at stays, typing returns, "
         "a bounded ring");

    setup_grid(16, 2);
    feed_text("ab cd.e/f  !!x");
    point(4, 0, BTN_LEFT, 1, 2, 0);
    assert(strcmp(copied, "cd.e/f") == 0 && !selection.dragging);
    point(11, 0, BTN_LEFT, 1, 2, 0);
    assert(strcmp(copied, "!!") == 0);
    point(1, 0, BTN_LEFT, 1, 3, 0);
    assert(strcmp(copied, "ab cd.e/f  !!x") == 0);
    point(0, 0, BTN_LEFT, 1, 1, 0);
    point(4, 0, 0, 0, 0, 0);
    point(4, 0, BTN_LEFT, 0, 0, 0);
    assert(strcmp(copied, "ab cd") == 0 && !selection.dragging);
    puts("PASS double click a word, triple click a line, a drag: each copied as the primary selection");

    point(3, 0, BTN_LEFT, 1, 1, 0);
    point(6, 0, 0, 0, 0, 0);
    const struct pointer_event lost = { .col = 6, .row = 1, .button = BTN_LEFT, .cancelled = 1 };
    notice = NULL;
    pointer_input(&lost, &notice);
    assert(!notice && strcmp(copied, "ab cd") == 0 && !selection.dragging);
    feed_text("\033[?1003;1006h");
    point(6, 0, BTN_LEFT, 1, 1, 0);
    pointer_input(&lost, &notice);
    pointer_input(&(struct pointer_event){ .x = -1, .y = -1 }, &notice);
    assert(!notice);
    output_is("\033[<0;7;1M\033[<0;7;1m");
    feed_text("\033[?1003;1006l");
    puts("PASS losing the pointer ends the PTY grab without a bogus motion or publishing local selection");

    feed_text("\033[?1049h");
    assert(in_alt);
    point(0, 0, 0, 0, 0, 1);
    output_is("\033[A\033[A\033[A");
    feed_text("\033[?1000h\033[?1006h");
    point(2, 1, 0, 0, 0, -2);
    output_is("\033[<65;3;2M\033[<65;3;2M");
    feed_text("\033[?1000l\033[?1006l\033[?1049l");
    puts("PASS full-screen programs: the wheel as arrow keys, or reported once a step when they track the mouse");
    puts("ALL PASSED");
    return 0;
}
