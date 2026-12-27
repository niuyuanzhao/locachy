/*
 * term [PROGRAM ARG...]: a terminal for LOCachy (TERM=xterm-256color). It opens a
 * pseudo-terminal sized to the screen, and runs PROGRAM ARG... in it, or
 * /bin/bash -l when given none. The shell and all it starts live in this
 * program's cgroup: Super+Esc freezes the whole session and pushes its
 * memory to swap; opening it again from home continues where it was. When
 * the child exits, term exits with its status. Lines scrolled off the top
 * are kept (HISTORY of them) to scroll back to with the wheel or Shift+PgUp.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <poll.h>
#include <pty.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "ime.h"
#include "clipboard.h"
#include "file-io.h"
#include "ui-form.h"
#include "wayland-backend.h"

/* The high byte distinguishes default/indexed colors from literal RGB.
 * Store these in the grid and history; only resolve them when drawing. */
#define DEF_FG      0x80000000u
#define DEF_BG      0x80000001u
#define BOLD_DEF_FG 0x80000002u
#define INDEXED     0x40000000u
#define MAX_PARAMS 16

static const uint32_t palette[16] = {
    0x101820, 0xCC4444, 0x44B866, 0xCCAA44, 0x4488CC, 0xB855B8, 0x44B8B8, 0xD0D0D0,
    0x606870, 0xFF6666, 0x66E088, 0xFFE066, 0x66B0FF, 0xE080E0, 0x66E0E0, 0xFFFFFF,
};

struct cell {
    uint32_t ch, fg, bg;
};

static struct cell *grid, *alt_grid;
static uint8_t *dirty, *soft, *alt_soft;
static int bracketed_paste, mouse_tracking, mouse_sgr;
/* Positions are row * cols + col of what is shown (history when scrolled back). */
static struct { int active, dragging, anchor, end; } selection;
#define HISTORY 10000
static struct cell *history;   /* a ring of HISTORY lines, hist_cols cells each */
static uint8_t *history_soft;
static int hist_cols, hist_len, hist_head, view; /* view: lines scrolled back */
static struct { char *data; size_t offset, size; } output;
static int pty_fd = -1; /* live non-blocking pty fd in main(); -1 in unit tests */
#define OUTPUT_LIMIT (64u * 1024u * 1024u)

/* Send new data directly if nothing is queued, or append it. NULL drains. */
static int write_output(const void *data, size_t size)
{
    size_t sent = 0, pending = output.size - output.offset;
    if (pty_fd >= 0 && (!data || !pending)) {
        const char *src = data ? data : output.data;
        size_t len = data ? size : output.size;
        size_t *offset = data ? &sent : &output.offset;
        while (*offset < len) {
            ssize_t n = write(pty_fd, src + *offset, len - *offset);
            if (n > 0) *offset += (size_t)n;
            else if (n < 0 && errno == EINTR) continue;
            else if (n < 0 && errno == EAGAIN) break;
            else return -1;
        }
    }
    if (!data) {
        if (output.offset == output.size) { free(output.data); memset(&output, 0, sizeof output); }
        return 0;
    }
    size -= sent;
    if (!size) return 0;
    if (size > OUTPUT_LIMIT - pending) return -1;
    if (output.offset) memmove(output.data, output.data + output.offset, pending);
    output.offset = 0;
    output.size = pending;
    char *p = realloc(output.data, pending + size);
    if (!p) return -1;
    output.data = p;
    memcpy(p + pending, (const char *)data + sent, size);
    output.size += size;
    return 0;
}
static int cols, rows;
static int cx, cy, top, bot, wrap, autowrap = 1, cursor_vis = 1;
static uint32_t cur_fg = DEF_FG, cur_bg = DEF_BG;
static int bold, rev;
static int saved_cx, saved_cy, alt_cx, alt_cy, in_alt;
static uint32_t saved_fg = DEF_FG, saved_bg = DEF_BG;
static int saved_bold, saved_rev;

static enum { ST_NORM, ST_ESC, ST_CSI, ST_OSC, ST_OSC_P, ST_CHARSET } state;
static int csi_priv, param[MAX_PARAMS], nparam, osc_n;
static unsigned char utf_seq[4]; /* a UTF-8 sequence being received */
static int utf_len, utf_need;

/* Transient HUD toast for IME mode changes (disappears after ~0.8s) */
static char toast_msg[64];
static double toast_expire;
static int toast_col, toast_row, toast_w;

static void dirty_row_range(int r0, int r1)
{
    if (r0 > r1) { int tmp = r0; r0 = r1; r1 = tmp; }
    r0 = base_clamp(r0, 0, rows);
    r1 = base_clamp(r1 + 1, 0, rows);
    if (r1 > r0) memset(dirty + r0, 1, (size_t)(r1 - r0));
}

static void clear_span(int r, int c0, int c1)
{
    struct cell b = { ' ', rev ? cur_bg : cur_fg, rev ? cur_fg : cur_bg };
    if (r < 0 || r >= rows) return;
    c0 = base_clamp(c0, 0, cols);
    c1 = base_clamp(c1, 0, cols);
    for (int c = c0; c < c1; c++) grid[r * cols + c] = b;
    dirty_row_range(r + view, r + view);
    selection.active = selection.dragging = 0;
    if (soft) soft[r] = 0;
}

/* Rows r0..r1 move n rows up (up) or down; the rows they leave are cleared.
 * Only an upward scroll of the main screen from its top row keeps the rows
 * leaving it in the history. */
static void scroll_rows(int r0, int r1, int n, int up)
{
    if (n <= 0 || r0 > r1) return;
    if (n > r1 - r0 + 1) n = r1 - r0 + 1;
    selection.active = selection.dragging = 0;
    int view_shifted = 0;
    if (up && r0 == 0 && !in_alt) {
        if (!history) {
            history = calloc((size_t)HISTORY * (size_t)cols, sizeof *history);
            history_soft = calloc(HISTORY, 1);
            if (!history || !history_soft) {
                free(history); free(history_soft);
                history = NULL; history_soft = NULL;
            } else hist_cols = cols;
        }
        for (int r = 0; history && r < n; r++) {
            int slot = (hist_head + hist_len) % HISTORY;
            int wrapped = hist_len == HISTORY;
            if (wrapped) hist_head = (hist_head + 1) % HISTORY;
            else hist_len++;
            int keep_c = cols < hist_cols ? cols : hist_cols;
            for (int c = 0; c < hist_cols; c++)
                history[(size_t)slot * hist_cols + c] = c < keep_c ? grid[r * cols + c] : (struct cell){ ' ', DEF_FG, DEF_BG };
            history_soft[slot] = soft ? soft[r] : 0;
            if (view > 0) {
                if (view < hist_len) view++; /* what is looked at stays */
                else if (wrapped) view_shifted = 1; /* oldest history line fell off the ring */
            }
        }
    }
    int keep = r1 + 1 - r0 - n, from = up ? r0 + n : r0, to = up ? r0 : r0 + n;
    if (soft) memmove(soft + to, soft + from, (size_t)keep);
    if (keep > 0) memmove(&grid[to * cols], &grid[from * cols], sizeof *grid * (size_t)(keep * cols));
    for (int r = up ? r1 + 1 - n : r0; r < (up ? r1 + 1 : r0 + n); r++) clear_span(r, 0, cols);
    if (view_shifted || (view > 0 && r1 < rows - 1)) memset(dirty, 1, (size_t)rows);
    else dirty_row_range(r0 + view, r1 + view);
}

static void step_line(int down)
{
    wrap = 0;
    if (cy == (down ? bot : top)) scroll_rows(top, bot, 1, down);
    else cy = base_clamp(cy + (down ? 1 : -1), 0, rows - 1);
}

static void put_cp(uint32_t cp)
{
    selection.active = selection.dragging = 0;
    int wide = base_unicode_is_wide(cp);
    if (wrap || (wide && cx == cols - 1 && autowrap)) {
        if (soft) soft[cy] = 1;
        cx = 0;
        step_line(1);
    }
    uint32_t fg = rev ? cur_bg : cur_fg, bg = rev ? cur_fg : cur_bg;
    grid[cy * cols + cx] = (struct cell){ cp, fg, bg };
    dirty_row_range(cy + view, cy + view);
    if (wide && cx < cols - 1) grid[cy * cols + ++cx] = (struct cell){ 0, fg, bg };
    if (cx < cols - 1) cx++;
    else if (autowrap) wrap = 1;
}

static uint32_t terminal_rgb(uint32_t color)
{
    switch (color) {
    case DEF_FG: return theme_rgb(THEME_FG, 0xD0D0D0);
    case DEF_BG: return theme_rgb(THEME_BG, 0x101820);
    case BOLD_DEF_FG: return theme_rgb(THEME_FG, 0xFFFFFF);
    }
    if (color & INDEXED) {
        unsigned n = color & 0xFF;
        if (n < 16) return theme_ansi(n, palette[n]);
        if (n < 232) {
            static const uint32_t v[6] = { 0, 95, 135, 175, 215, 255 };
            unsigned i = n - 16;
            return (v[i / 36] << 16) | (v[(i / 6) % 6] << 8) | v[i % 6];
        }
        uint32_t gray = (uint32_t)(8 + ((int)n - 232) * 10) & 0xFF;
        return (gray << 16) | (gray << 8) | gray;
    }
    return color;
}

static void reset_term(void)
{
    cx = cy = top = wrap = mouse_tracking = mouse_sgr = bracketed_paste = bold = rev = 0;
    bot = rows - 1;
    autowrap = cursor_vis = 1;
    cur_fg = DEF_FG;
    cur_bg = DEF_BG;
    for (int r = 0; r < rows; r++) clear_span(r, 0, cols);
}

static void feed(uint8_t b)
{
    if (b == 0x1B) { state = ST_ESC; return; } /* also ends a string that was never closed */
    switch (state) {
    case ST_OSC:
        if (b == '\a' || b == '\n' || (!osc_n && b == 'R')) state = ST_NORM;
        else if (!osc_n && b == 'P') state = ST_OSC_P;
        else osc_n = 1; /* its text is not kept, so its length does not matter */
        return;
    case ST_OSC_P:
        if (++osc_n >= 7) state = ST_NORM;
        return;
    case ST_CHARSET:
        state = ST_NORM;
        return;
    default:
        break;
    }
    if (b < 0x20 || b == 0x7F) {
        if (b == '\r') cx = wrap = 0;
        else if (b == '\n' || b == '\v' || b == '\f') { if (soft) soft[cy] = 0; step_line(1); }
        else if (b == '\b') { wrap = 0; if (cx > 0) cx--; }
        else if (b == '\t') { wrap = 0; cx = (cx + 8) & ~7; if (cx >= cols) cx = cols - 1; }
        return;
    }
    if (state == ST_ESC) {
        state = ST_NORM;
        switch (b) {
        case '[': state = ST_CSI; csi_priv = nparam = param[0] = 0; break;
        case ']': state = ST_OSC; osc_n = 0; break;
        case '(': case ')': case '#': case '%': state = ST_CHARSET; break;
        case 'D': step_line(1); break;
        case 'E': cx = 0; step_line(1); break;
        case 'M': step_line(0); break;
        case '7': case '8': goto cursor_state;
        case 'c': reset_term(); break;
        }
        return;
    }
    if (state == ST_CSI) {
        if (b == '?' || b == '>') csi_priv = b;
        else if (b >= '0' && b <= '9') {
            if (nparam == 0) nparam = 1;
            int *p = &param[nparam - 1], digit = b - '0';
            *p = *p > (INT_MAX - digit) / 10 ? INT_MAX : *p * 10 + digit;
        } else if (b == ';') {
            if (nparam == 0) nparam = 1;
            if (nparam < MAX_PARAMS) param[nparam++] = 0;
        } else if (b >= 0x40 && b <= 0x7E) {
            state = ST_NORM;
            int p0 = nparam > 0 ? param[0] : 0, p1 = nparam > 1 ? param[1] : 0;
            int n = p0 > 0 ? p0 : 1;
            if (csi_priv) {
                static const struct { int code; int *flag; } modes[] = {
                    { 7, &autowrap }, { 25, &cursor_vis }, { 1006, &mouse_sgr }, { 2004, &bracketed_paste },
                };
                for (int i = 0; csi_priv == '?' && (b == 'h' || b == 'l') && i < nparam; i++) {
                    int p = param[i], on = b == 'h', hit = 0;
                    for (size_t j = 0; j < sizeof modes / sizeof modes[0]; j++)
                        if (p == modes[j].code) { *modes[j].flag = on; hit = 1; break; }
                    if (hit) continue;
                    if (p == 1000 || p == 1002 || p == 1003) {
                        if (on || mouse_tracking == p) mouse_tracking = on ? p : 0;
                    } else if ((p == 1049 || p == 47 || p == 1047) && on != in_alt) {
                        selection.active = selection.dragging = 0;
                        memcpy(on ? alt_grid : grid, on ? grid : alt_grid, sizeof *grid * (size_t)(cols * rows));
                        if (soft && alt_soft) memcpy(on ? alt_soft : soft, on ? soft : alt_soft, (size_t)rows);
                        if (on) {
                            alt_cx = cx; alt_cy = cy;
                            for (int r = 0; r < rows; r++) clear_span(r, 0, cols);
                        }
                        cx = on ? 0 : alt_cx; cy = on ? 0 : alt_cy;
                        in_alt = on;
                        memset(dirty, 1, (size_t)rows);
                    }
                }
                return;
            }
            wrap = 0;
            switch (b) {
            case 'A': case 'B': case 'E': case 'F':
                cy += base_clamp(b == 'A' || b == 'F' ? -n : n, -cy, rows - 1 - cy);
                if (b == 'E' || b == 'F') cx = 0;
                break;
            case 'C': case 'D': cx += base_clamp(b == 'C' ? n : -n, -cx, cols - 1 - cx); break;
            case 'G': case '`': cx = base_clamp(n - 1, 0, cols - 1); break;
            case 'd': cy = base_clamp(n - 1, 0, rows - 1); break;
            case 'H': case 'f':
                cy = base_clamp(n - 1, 0, rows - 1);
                cx = base_clamp((p1 > 0 ? p1 : 1) - 1, 0, cols - 1);
                break;
            case 'J':
                for (int r = p0 == 0 ? cy + 1 : 0; p0 <= 3 && r < (p0 == 1 ? cy : rows); r++) clear_span(r, 0, cols);
                if (p0 < 2) clear_span(cy, p0 ? 0 : cx, p0 ? cx + 1 : cols);
                break;
            case 'K':
                if (p0 <= 2) clear_span(cy, p0 == 0 ? cx : 0, p0 == 1 ? cx + 1 : cols);
                break;
            case 'L': case 'M':
                if (cy >= top && cy <= bot) scroll_rows(cy, bot, n, b == 'M');
                break;
            case '@': case 'P':
                if (n > cols - cx) n = cols - cx;
                memmove(&grid[cy * cols + cx + (b == '@' ? n : 0)], &grid[cy * cols + cx + (b == 'P' ? n : 0)],
                        sizeof *grid * (size_t)(cols - cx - n));
                clear_span(cy, b == '@' ? cx : cols - n, b == '@' ? cx + n : cols);
                break;
            case 'X': clear_span(cy, cx, cx + base_clamp(n, 0, cols - cx)); break;
            case 'S': case 'T': scroll_rows(top, bot, n, b == 'S'); break;
            case 'r':
                top = base_clamp(n - 1, 0, rows - 1);
                bot = base_clamp((p1 > 0 ? p1 : rows) - 1, top, rows - 1);
                cx = cy = 0;
                break;
            case 's': case 'u': goto cursor_state;
            case 'm':
                if (nparam == 0) param[nparam++] = 0;
                for (int i = 0; i < nparam; i++) {
                    int p = param[i];
                    uint32_t *target = p == 38 || (p >= 30 && p <= 39) || (p >= 90 && p <= 97) ? &cur_fg : &cur_bg;
                    if (p == 0) { cur_fg = DEF_FG; cur_bg = DEF_BG; bold = rev = 0; }
                    else if (p == 1) {
                        bold = 1;
                        if (cur_fg == DEF_FG) cur_fg = BOLD_DEF_FG;
                        else if (cur_fg >= INDEXED && cur_fg < INDEXED + 8) cur_fg += 8;
                    } else if (p == 2 || p == 22) bold = 0;
                    else if (p == 7 || p == 27) rev = p == 7;
                    else if (p == 39 || p == 49) *target = p == 39 ? DEF_FG : DEF_BG;
                    else if ((p == 38 || p == 48) && i + 2 < nparam && param[i + 1] == 5) {
                        *target = INDEXED + base_clamp(param[i + 2], 0, 255);
                        i += 2;
                    } else if ((p == 38 || p == 48) && i + 4 < nparam && param[i + 1] == 2) {
                        *target = ((uint32_t)(param[i + 2] & 0xFF) << 16) | ((uint32_t)(param[i + 3] & 0xFF) << 8) |
                                  (uint32_t)(param[i + 4] & 0xFF);
                        i += 4;
                    } else if ((p >= 30 && p <= 37) || (p >= 90 && p <= 97)) cur_fg = INDEXED + p % 10 + (p >= 90 || bold ? 8 : 0);
                    else if ((p >= 40 && p <= 47) || (p >= 100 && p <= 107)) cur_bg = INDEXED + p % 10 + (p >= 100 ? 8 : 0);
                }
                break;
            case 'n':
                if (p0 == 6) {
                    char rep[32];
                    int len = snprintf(rep, sizeof rep, "\033[%d;%dR", cy + 1, cx + 1);
                    write_output(rep, (size_t)len);
                }
                break;
            case 'c': write_output("\033[?6c", 5); break;
            }
        }
        return;
    }
    /* A sequence may be split across reads: its bytes are kept until it is
     * complete, then decoded as everywhere else (base_utf8_decode). */
    if (utf_need > 0) {
        if ((b & 0xC0) == 0x80) {
            utf_seq[utf_len++] = b;
            if (--utf_need == 0) {
                const unsigned char *s = utf_seq;
                put_cp(base_utf8_decode(&s, utf_seq + utf_len));
            }
            return;
        }
        utf_need = 0;
    }
    int more = b < 0x80 ? 0 : (b & 0xE0) == 0xC0 ? 1 : (b & 0xF0) == 0xE0 ? 2 : (b & 0xF8) == 0xF0 ? 3 : -1;
    if (more == 0) put_cp(b);
    else if (more > 0) { utf_seq[0] = b; utf_len = 1; utf_need = more; }
    else put_cp('?');
    return;

cursor_state:
    if (b == '7' || b == 's') {
        saved_cx = cx; saved_cy = cy;
        if (b == '7') { saved_fg = cur_fg; saved_bg = cur_bg; saved_bold = bold; saved_rev = rev; }
    } else {
        cx = base_clamp(saved_cx, 0, cols - 1);
        cy = base_clamp(saved_cy, 0, rows - 1);
        wrap = 0;
        if (b == '8') { cur_fg = saved_fg; cur_bg = saved_bg; bold = saved_bold; rev = saved_rev; }
    }
}

/* What row r shows: the history when scrolled back, else the screen. */
static const struct cell *shown_row(int r)
{
    int line = hist_len - view + r;
    return r < view ? history + (size_t)((hist_head + line) % HISTORY) * hist_cols : grid + (r - view) * cols;
}

static void scroll_view(int lines)
{
    int v = base_clamp(view + lines, 0, hist_len);
    if (v == view) return;
    view = v;
    selection.active = selection.dragging = 0;
    memset(dirty, 1, (size_t)rows);
}

static struct paint_snapshot {
    int x, y, visible, mouse, mode, overlay_rows, toast_row;
    double toast;
    char overlay[2][512], note[64];
} painted = { .y = -1, .mouse = -1 };

static int sel_drawn, sel_drawn_a, sel_drawn_b;

static void paint(int redraw)
{
    if (toast_expire && uptime() >= toast_expire) toast_expire = 0;
    struct paint_snapshot now = {
        .x = cx, .y = cy + view, .visible = cursor_vis, .mouse = mouse_tracking, .mode = ime_mode(),
        .toast = toast_expire, .toast_row = toast_row,
    };
    if (ime_get_overlay(now.overlay[0], now.overlay[1], sizeof now.overlay[0]))
        now.overlay_rows = now.overlay[1][0] && rows >= 2 ? 2 : 1;
    if (view > 0) snprintf(now.note, sizeof now.note, _(" %d/%d lines back "), view, hist_len);
    if (strcmp(now.note, painted.note)) dirty[0] = 1;
    if (now.x != painted.x || now.y != painted.y || now.visible != painted.visible) {
        if (painted.y >= 0 && painted.y < rows) dirty[painted.y] = 1;
        if (now.y < rows) dirty[now.y] = 1;
    }
    if (now.overlay_rows != painted.overlay_rows || strcmp(now.overlay[0], painted.overlay[0]) ||
        strcmp(now.overlay[1], painted.overlay[1])) {
        int n = now.overlay_rows > painted.overlay_rows ? now.overlay_rows : painted.overlay_rows;
        if (n) dirty_row_range(rows - n, rows - 1);
    }
    if (now.toast != painted.toast || (now.toast && now.toast_row != painted.toast_row)) {
        if (painted.toast && (unsigned)painted.toast_row < (unsigned)rows) dirty[painted.toast_row] = 1;
        if (now.toast && (unsigned)now.toast_row < (unsigned)rows) dirty[now.toast_row] = 1;
    }
    if (sel_drawn && !selection.active) {
        dirty_row_range(sel_drawn_a / cols, sel_drawn_b / cols);
        sel_drawn = 0;
    }
    if (!redraw && now.mouse == painted.mouse && now.mode == painted.mode && !memchr(dirty, 1, (size_t)rows)) return;
    screen_bar("term", ime_mode_label());
    char buf[1024];
    /* A program that follows the mouse gets the arrow; text, the beam. */
    if (now.mouse != painted.mouse) screen_cursor(now.mouse ? CURSOR_ARROW : CURSOR_TEXT);
    for (int r = 0; r < rows; r++) {
        if (!dirty[r]) continue;
        dirty[r] = 0;
        const struct cell *line = shown_row(r);
        int c = 0, n = r < view ? base_clamp(hist_cols, 0, cols) : cols;
        const int rest = n < cols ? n : cols - 1; /* the last column at least: the screen's edge beside it */
        screen_fill(rest, r + 1, cols - rest, 1, terminal_rgb(DEF_BG));
        while (c < n) {
            struct cell first = line[c];
            if (first.ch == 0) { c++; continue; }
            int start = c;
            size_t len = 0;
            while (c < n && line[c].fg == first.fg && line[c].bg == first.bg && len + 4 < sizeof buf) {
                if (line[c].ch != 0) len += (size_t)base_utf8_encode(line[c].ch, buf + len);
                c++;
            }
            buf[len] = '\0';
            screen_text(start, r + 1, buf, terminal_rgb(first.fg), terminal_rgb(first.bg));
        }
    }
    if (selection.active) {
        int a = selection.anchor < selection.end ? selection.anchor : selection.end;
        int b = selection.anchor > selection.end ? selection.anchor : selection.end;
        uint32_t fg = theme_rgb(THEME_FG, 0xFFFFFF), bg = theme_rgb(THEME_SELECTION, 0x305878);
        for (int i = a; i <= b; i++) {
            int r = i / cols, n = r < view ? base_clamp(hist_cols, 0, cols) : cols;
            if (i % cols >= n) continue;
            struct cell cell = shown_row(r)[i % cols];
            if (!cell.ch) continue;
            buf[base_utf8_encode(cell.ch, buf)] = '\0';
            screen_text(i % cols, r + 1, buf, fg, bg);
        }
        sel_drawn = 1;
        sel_drawn_a = a;
        sel_drawn_b = b;
    }
    if (cursor_vis && cy + view < rows) {
        struct cell cur = grid[cy * cols + cx];
        buf[base_utf8_encode(cur.ch ? cur.ch : ' ', buf)] = '\0';
        screen_text(cx, cy + view + 1, buf, terminal_rgb(cur.bg), terminal_rgb(cur.fg));
    }
    if (view > 0)
        screen_text(cols - ui_cells(now.note), 1, now.note, theme_rgb(THEME_ON_ACCENT, 0x101820), theme_rgb(THEME_ACCENT, 0xB8D8FF));
    if (now.toast) {
        uint32_t bg = theme_rgb(THEME_PANEL, 0x183860);
        screen_fill(toast_col, toast_row + 1, toast_w, 1, bg);
        screen_text(toast_col, toast_row + 1, toast_msg, theme_rgb(THEME_FG, 0xFFFFFF), bg);
    }
    for (int i = 0; i < now.overlay_rows; i++) {
        int r = rows - now.overlay_rows + 1 + i;
        uint32_t bg = theme_rgb(THEME_PANEL, 0x182848);
        screen_fill(0, r, cols, 1, bg);
        screen_text(1, r, now.overlay[i], i ? theme_rgb(THEME_ACCENT_TEXT, 0xB8D8FF) : theme_rgb(THEME_FG, 0xFFFFFF), bg);
    }
    painted = now;
    screen_flush();
}

static char *selection_text(size_t *size)
{
    *size = 0;
    if (!selection.active) return NULL;
    int a = selection.anchor < selection.end ? selection.anchor : selection.end;
    int b = selection.anchor > selection.end ? selection.anchor : selection.end;
    char *text = malloc((size_t)(b - a + rows + 1) * 4 + 1);
    if (!text) return NULL;
    for (int r = a / cols; r <= b / cols; r++) {
        const struct cell *line = shown_row(r);
        int in_hist = r < view;
        int n = in_hist ? base_clamp(hist_cols, 0, cols) : cols;
        int is_soft = in_hist ? history_soft[(hist_head + hist_len - view + r) % HISTORY] : soft[r - view];
        int first = r == a / cols ? a % cols : 0;
        int last = r == b / cols ? b % cols : cols - 1;
        if (last >= n) last = n - 1;
        if (first > 0 && first < n && line[first].ch == 0) first--;
        if (!is_soft) while (last >= first && line[last].ch == ' ') last--;
        for (int c = first; c <= last; c++)
            if (line[c].ch) *size += (size_t)base_utf8_encode(line[c].ch, text + *size);
        if (r < b / cols && !is_soft) text[(*size)++] = '\n';
    }
    text[*size] = '\0';
    return text;
}

static int queue_paste(const char *text, size_t size)
{
    size_t pending = output.size - output.offset;
    if (pending > OUTPUT_LIMIT - 12 || size > OUTPUT_LIMIT - pending - 12) return -1;
    char *packet = malloc(size + 12);
    if (!packet) return -1;
    size_t n = bracketed_paste ? 6 : 0;
    if (n) memcpy(packet, "\033[200~", n);
    for (size_t i = 0; i < size; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0xc2 && i + 1 < size && (unsigned char)text[i + 1] >= 0x80 &&
            (unsigned char)text[i + 1] <= 0x9f) { i++; continue; }
        if (c == '\r') {
            packet[n++] = bracketed_paste ? '\n' : '\r';
            if (i + 1 < size && text[i + 1] == '\n') i++;
        } else if (c == '\n') packet[n++] = bracketed_paste ? '\n' : '\r';
        else if (c == '\t' || (c >= 0x20 && c != 0x7f)) packet[n++] = (char)c;
    }
    if (bracketed_paste) { memcpy(packet + n, "\033[201~", 6); n += 6; }
    int ok = write_output(packet, n);
    free(packet);
    return ok;
}

/* Return a notice only when the action needs user-visible feedback. */
static const char *selection_clipboard(int primary, int paste)
{
    size_t size;
    if (!paste) {
        char *text = selection_text(&size);
        if (!size) { free(text); return primary ? NULL : _("No selection"); }
        int status = clipboard_set(primary, text, size);
        free(text);
        if (status != CLIPBOARD_OK) return _(clipboard_error(status));
        return primary ? NULL : _("Copied");
    }
    int fd;
    int status = clipboard_get(primary, &fd, &size);
    if (status != CLIPBOARD_OK) return _(clipboard_error(status));
    if (size > OUTPUT_LIMIT) { close(fd); return _("Paste exceeds memory budget"); }
    char *text = malloc(size + 1);
    if (!text) { close(fd); return _("Cannot allocate paste"); }
    /* Reopen at zero without moving the clipboard service's shared offset. */
    int input = size ? base_memfd_open_ro(fd, 0) : -1;
    close(fd);
    ssize_t n = size ? base_read_bytes_fd(input, text, size) : 0;
    base_close(input);
    int failed = n != (ssize_t)size || queue_paste(text, size) < 0;
    free(text);
    return failed ? _("Cannot queue paste") : NULL;
}

enum { TERM_COPY = 1, TERM_PASTE, TERM_SELECT_LINE };

static unsigned terminal_menu_state(int id, void *arg)
{
    (void)arg;
    return ((id == TERM_COPY && !selection.active) || (id == TERM_SELECT_LINE && (rows <= 0 || cols <= 0)))
        ? UI_CMD_DISABLED : 0;
}

static int terminal_menu_pick(int id, void *arg) { (void)arg; return id; }

/* Returns whether the display changed, or UI_FORM_QUIT on a menu quit;
 * sets a notice when a clipboard action needs feedback. */
static int pointer_input(const struct pointer_event *event, const char **notice)
{
    if (!event || cols <= 0 || rows <= 0 || event->gesture || (event->hwheel && !event->wheel) ||
        (!event->button && !event->buttons && !event->wheel && (event->x < 0 || event->y < 0))) return 0;
    int col = base_clamp(event->col, 0, cols - 1), row = base_clamp(event->row - 1, 0, rows - 1); /* row 0: the bar */
    int mods = keys_modifiers();
    if (mouse_tracking && !(mods & KEYS_SHIFT)) {
        char sequence[64];
        int button = event->button == BTN_LEFT ? 0 : event->button == BTN_MIDDLE ? 1 : 2;
        if (event->wheel) button = event->wheel > 0 ? 64 : 65;
        else if (!event->button) {
            if (mouse_tracking != 1003 && !(mouse_tracking == 1002 && event->buttons)) return 0;
            button = event->buttons & 1 ? 32 : event->buttons & 4 ? 33 : event->buttons & 2 ? 34 : 35;
        }
        if (mods & KEYS_CTRL) button |= 16;
        if (mods & KEYS_ALT) button |= 8;
        int n, release = event->button && !event->pressed;
        if (mouse_sgr) n = snprintf(sequence, sizeof sequence, "\033[<%d;%d;%d%c", button, col + 1, row + 1, release ? 'm' : 'M');
        else if (col >= 223 || row >= 223) return 0;
        else {
            const char report[] = { 27, '[', 'M', (char)(32 + (release ? 3 : button)), (char)(33 + col), (char)(33 + row) };
            n = sizeof report;
            memcpy(sequence, report, sizeof report);
        }
        for (int i = 0, ticks = event->wheel ? abs(event->wheel) : 1; i < ticks; i++) write_output(sequence, (size_t)n);
        return 0;
    }
    if (event->cancelled) {
        /* The PTY above needs a release to end a mouse grab. A local text
         * selection, on the other hand, must not publish a clipboard offer. */
        if (event->button == BTN_LEFT && selection.dragging) {
            selection.dragging = 0;
            dirty_row_range(selection.anchor / cols, selection.end / cols);
            return 1;
        }
        return 0;
    }
    if (event->wheel) {
        if (in_alt) { /* a full-screen program: the wheel is the arrow keys */
            for (int i = 0; i < 3 * abs(event->wheel); i++)
                write_output(event->wheel > 0 ? "\033[A" : "\033[B", 3);
            return 0;
        }
        int prev_view = view;
        scroll_view(3 * event->wheel);
        return view != prev_view;
    }
    if (event->button == BTN_MIDDLE && event->pressed) {
        *notice = selection_clipboard(1, 1);
        return toast_expire > 0;
    }
    int n = row < view ? base_clamp(hist_cols, 0, cols) : cols;
    int pick = 0;
    if (event->button == BTN_RIGHT && event->pressed) {
        static const struct ui_command commands[] = {
            { .id = TERM_COPY, .name = N_("Copy"), .shortcut = "Ctrl+Shift+C", .state = terminal_menu_state, .projections = UI_CMD_MENU },
            { .id = TERM_PASTE, .name = N_("Paste"), .shortcut = "Ctrl+Shift+V", .projections = UI_CMD_MENU },
            { .id = TERM_SELECT_LINE, .name = N_("Select line"), .shortcut = "", .state = terminal_menu_state, .projections = UI_CMD_MENU },
        };
        static const struct ui_command_set menu = {
            .commands = commands, .count = sizeof commands / sizeof commands[0], .invoke = terminal_menu_pick,
        };
        selection.dragging = 0;
        pick = ui_command_menu(&menu, event->col, event->row);
        memset(dirty, 1, (size_t)rows);
        painted.mouse = -1;
        if (pick == UI_FORM_QUIT) return UI_FORM_QUIT;
        if (pick == TERM_COPY || pick == TERM_PASTE) *notice = selection_clipboard(0, pick == TERM_PASTE);
        if (pick != TERM_SELECT_LINE) return 1;
    }
    if (pick == TERM_SELECT_LINE || (event->button == BTN_LEFT && event->pressed)) {
        int was_active = selection.active, old_anchor = selection.anchor, old_end = selection.end;
        int clicks = pick == TERM_SELECT_LINE ? 3 : event->clicks;
        selection.active = 0;
        selection.dragging = clicks < 2;
        selection.anchor = selection.end = row * cols + col;
        if (clicks == 2 && col < n) { /* a word, stepping over wide placeholders */
            const struct cell *line = shown_row(row);
            if (col > 0 && !line[col].ch) col--;
            int bounds[2] = { col, col }, kind = -1;
            for (int side = 0; side < 2; side++) {
                int step = side ? 1 : -1;
                for (int at = col; at >= 0 && at < n; at += step) {
                    if (!side && at != col && at > 0 && !line[at].ch) at--;
                    uint32_t cp = line[at].ch;
                    int cls = cp == ' ' || !cp ? 0 :
                              cp >= 0x80 || (cp >= '0' && cp <= '9') ||
                              ((cp | 0x20) >= 'a' && (cp | 0x20) <= 'z') ||
                              strchr("_-./~:@%+", (int)cp) ? 1 : 2;
                    if (kind < 0) kind = cls;
                    if (cls != kind && (!side || cp)) break;
                    bounds[side] = at;
                }
            }
            selection.anchor = row * cols + bounds[0];
            selection.end = row * cols + bounds[1];
            selection.active = 1;
        } else if (clicks >= 3 && n > 0) { /* a line */
            selection.anchor = row * cols;
            selection.end = row * cols + n - 1;
            selection.active = 1;
        }
        if (selection.active) *notice = selection_clipboard(1, 0);
        if (was_active) dirty_row_range(old_anchor / cols, old_end / cols);
        if (selection.active) dirty_row_range(selection.anchor / cols, selection.end / cols);
        return pick || was_active || selection.active;
    }
    if (!selection.dragging || (event->button && event->button != BTN_LEFT)) return 0;
    int end = row * cols + col, moved = end != selection.end;
    if (moved) {
        dirty_row_range(selection.end / cols, row);
        selection.end = end;
        selection.active |= end != selection.anchor;
    }
    if (event->button == BTN_LEFT) {
        selection.dragging = 0;
        if (selection.active) {
            *notice = selection_clipboard(1, 0);
            dirty_row_range(selection.anchor / cols, row);
        }
        return moved || selection.active;
    }
    return moved && selection.active;
}

/* What a key sends, as xterm sends it: a key that types nothing its CSI (or
 * F1..F4's SS3) sequence, with modifiers xterm's parameter 1 + Shift + 2 Alt
 * + 4 Ctrl (CSI 1;M letter, or CSI number;M ~); a character its byte (Ctrl's
 * control character), after ESC with Alt. Shift+PgUp/PgDn scroll back. */
static void send_key(int key)
{
    static const struct { int key; char letter, ss3; int number; } seqs[] = {
        { K_UP, 'A', 0, 0 }, { K_DOWN, 'B', 0, 0 }, { K_RIGHT, 'C', 0, 0 }, { K_LEFT, 'D', 0, 0 },
        { K_BOL, 'H', 0, 1 }, { K_EOL, 'F', 0, 4 }, { K_INS, 0, 0, 2 }, { K_DEL, 0, 0, 3 },
        { K_PGUP, 0, 0, 5 }, { K_PGDN, 0, 0, 6 }, { K_F1, 'P', 1, 0 }, { K_F1 + 1, 'Q', 1, 0 },
        { K_F1 + 2, 'R', 1, 0 }, { K_F1 + 3, 'S', 1, 0 }, { K_F1 + 4, 0, 0, 15 }, { K_F1 + 5, 0, 0, 17 },
        { K_F1 + 6, 0, 0, 18 }, { K_F1 + 7, 0, 0, 19 }, { K_F1 + 8, 0, 0, 20 }, { K_F1 + 9, 0, 0, 21 },
        { K_F1 + 10, 0, 0, 23 }, { K_F1 + 11, 0, 0, 24 },
    };
    static const short ctrl_digit[10] = { -1, -1, 0, 033, 034, 035, 036, 037, 0177, -1 }; /* Ctrl+0..Ctrl+9 */
    int mods = keys_modifiers();
    int modifier = 1 + !!(mods & KEYS_SHIFT) + 2 * !!(mods & KEYS_ALT) + 4 * !!(mods & KEYS_CTRL);
    char seq[24];
    if ((key == K_PGUP || key == K_PGDN) && mods == KEYS_SHIFT && !in_alt) {
        scroll_view((key == K_PGUP ? 1 : -1) * (rows - 1));
        return;
    }
    scroll_view(-view); /* typing shows the screen again */
    for (size_t i = 0; i < sizeof seqs / sizeof seqs[0]; i++) {
        if (seqs[i].key != key) continue;
        int n = modifier > 1 && seqs[i].letter ? snprintf(seq, sizeof seq, "\033[1;%d%c", modifier, seqs[i].letter) :
                modifier > 1 ? snprintf(seq, sizeof seq, "\033[%d;%d~", seqs[i].number, modifier) :
                seqs[i].ss3 ? snprintf(seq, sizeof seq, "\033O%c", seqs[i].letter) :
                seqs[i].number ? snprintf(seq, sizeof seq, "\033[%d~", seqs[i].number) :
                snprintf(seq, sizeof seq, "\033[%c", seqs[i].letter);
        write_output(seq, (size_t)n);
        return;
    }
    int digit = key >= K_CTRL_0 && key <= K_CTRL_0 + 9 ? ctrl_digit[key - K_CTRL_0] : -2;
    if ((mods & KEYS_ALT) && (key < 0x80 || key == K_TEXT || digit > -2)) write_output("\033", 1);
    if (key == '\t' && (mods & KEYS_SHIFT)) {
        write_output("\033[Z", 3);
    } else if (key == K_TEXT) {
        write_output(keys_text(), strlen(keys_text()));
    } else if (digit >= 0 || (key > 0 && key < 0x80)) {
        char ch = digit >= 0 ? (char)digit : key == '\n' ? '\r' : (char)key;
        if (digit < 0 && (mods & KEYS_CTRL)) {
            ch = key == '@' || key == ' ' ? 0 : key == '^' || key == '~' ? 036 : key == '?' ? 0177 : ch;
        } else if (digit < 0 && key == '\b') {
            ch = 0177;
        }
        write_output(&ch, 1);
    }
}

/* Leave the current terminal intact if a new grid cannot be allocated. */
static int alloc_grids(int nc, int nr)
{
    struct cell *next[2] = { NULL, NULL }, **planes[] = { &grid, &alt_grid };
    uint8_t *flags[3] = { NULL, NULL, NULL }, **lines[] = { &dirty, &soft, &alt_soft };
    size_t cells = (size_t)nc * nr;
    int shift = cy >= nr ? cy - nr + 1 : 0, keep = nc < cols ? nc : cols;
    for (int i = 0; i < 2; i++) {
        next[i] = calloc(cells, sizeof **next);
        if (!next[i]) goto fail;
        for (size_t j = 0; j < cells; j++) next[i][j] = (struct cell){ ' ', DEF_FG, DEF_BG };
        for (int r = 0; r < nr && r + shift < rows; r++)
            memcpy(next[i] + (size_t)r * nc, *planes[i] + (size_t)(r + shift) * cols,
                   (size_t)keep * sizeof **next);
    }
    for (int i = 0; i < 3; i++) {
        flags[i] = calloc((size_t)nr, 1);
        if (!flags[i]) goto fail;
        if (i && rows > shift) memcpy(flags[i], *lines[i] + shift, (size_t)base_clamp(rows - shift, 0, nr));
    }
    for (int i = 0; i < 2; i++) { free(*planes[i]); *planes[i] = next[i]; }
    for (int i = 0; i < 3; i++) { free(*lines[i]); *lines[i] = flags[i]; }
    if (nc != cols) view = 0;
    else if (view > hist_len) view = hist_len;
    cols = nc; rows = nr;
    cy = base_clamp(cy - shift, 0, rows - 1); cx = base_clamp(cx, 0, cols - 1);
    saved_cx = base_clamp(saved_cx, 0, cols - 1); saved_cy = base_clamp(saved_cy, 0, rows - 1);
    alt_cx = base_clamp(alt_cx, 0, cols - 1); alt_cy = base_clamp(alt_cy, 0, rows - 1);
    top = 0; bot = rows - 1; wrap = 0;
    selection.active = selection.dragging = 0;
    return 0;
fail:
    for (int i = 0; i < 2; i++) free(next[i]);
    for (int i = 0; i < 3; i++) free(flags[i]);
    return -1;
}

/* The PTY can close before the child exits. Give exit (or the hangup trap)
 * a short grace period, then leave the remaining process tree to its cgroup. */
static pid_t wait_child_grace(pid_t pid, int *status)
{
    pid_t done;
    do { done = waitpid(pid, status, WNOHANG); } while (done < 0 && errno == EINTR);
    if (done != 0) return done;
    struct pollfd child = { .fd = (int)syscall(SYS_pidfd_open, pid, 0), .events = POLLIN };
    if (child.fd < 0) return -1;
    const struct base_deadline grace = { CLOCK_MONOTONIC, base_monotonic_ms() + 500 };
    int ready = 0, left;
    while ((left = base_deadline_left_ms(&grace)) > 0) {
        ready = poll(&child, 1, left);
        if (ready >= 0 || errno != EINTR) break;
    }
    if (ready < 0 && errno != EINTR) { base_close(child.fd); return -1; }
    base_close(child.fd);
    do { done = waitpid(pid, status, WNOHANG); } while (done < 0 && errno == EINTR);
    return done;
}

int main(int argc, char **argv)
{
    static char *default_argv[] = { "/bin/bash", "-l", NULL };
    char **cmd = argc > 1 ? argv + 1 : default_argv;
    const char *req_env = getenv("LOCACHY_REQUEST_FD");
    if (req_env) {
        long rfd = strtol(req_env, NULL, 10);
        if (rfd >= 3 && rfd <= 1023) fcntl((int)rfd, F_SETFD, FD_CLOEXEC);
    }

    screen_open(BASE_FONT);
    if (wl_backend_text_input) wl_backend_text_input(1, 0);
    const char *keymap = getenv("LOCACHY_KEYMAP_TABLE");
    if (keymap && (keymap[0] != '/' || keys_layout_load(keymap) < 0)) {
        say("term: cannot load the explicit keyboard table");
        return 1;
    }
    keys_open();
    int nc = screen_cols(), nr = screen_rows() - 1;
    if (nc <= 0 || nr <= 0) { say("term: no screen"); return 1; }
    if (alloc_grids(nc, nr) < 0) { say("term: no memory for %dx%d", nc, nr); return 1; }
    reset_term();

    int pty;
    struct winsize ws = { .ws_col = (unsigned short)cols, .ws_row = (unsigned short)rows };
    pid_t pid = forkpty(&pty, NULL, NULL, &ws);
    if (pid < 0) {
        say("term: cannot start a pty: %s", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        static const char *const drop[] = {
            "LOCACHY_BACKEND", "LOCACHY_WINDOW_TITLE", "LOCACHY_WINDOW_APP_ID",
            "LOCACHY_WINDOW_READY_FD", "LOCACHY_REQUEST_FD", "LOCACHY_KEYMAP_TABLE",
        };
        for (size_t i = 0; i < sizeof drop / sizeof *drop; i++) unsetenv(drop[i]);
        setenv("TERM", "xterm-256color", 1); /* what this terminal is; the rest as process 1 set it */
        execvp(cmd[0], cmd);
        dprintf(2, "term: %s: %s\n", cmd[0], strerror(errno));
        _exit(127);
    }
    if (fcntl(pty, F_SETFD, FD_CLOEXEC) < 0 || fcntl(pty, F_SETFL, O_NONBLOCK) < 0) {
        say("term: cannot configure the pty master: %s", strerror(errno));
        close(pty);
        return 1;
    }
    pty_fd = pty;
    say("term: started %s (pid %d), %dx%d", cmd[0], (int)pid, cols, rows);
    ime_init(NULL, NULL);

    int shown = 0, pty_more = 0, result = 0;
    paint(1);
    for (;;) {
        int need_draw = 0, timeout = pty_more ? 0 : -1;
        if (timeout && toast_expire) {
            double ms = (toast_expire - uptime()) * 1000;
            timeout = ms <= 0 ? 0 : (int)ms + 1;
        }
        struct pollfd p = { .fd = pty, .events = POLLIN | (output.size > output.offset ? POLLOUT : 0) };
        int key = key_poll_many(&p, 1, timeout);
        if (p.revents & POLLOUT) write_output(NULL, 0);
        const char *notice = NULL;
        if (key > 0 && key != K_CTRL_SPACE && key != K_ACT_IME_CN && key != K_ACT_IME_RAW &&
            key != K_ACT_IME_WIDTH && key != K_POINTER && key != K_REPAINT) toast_expire = 0;
        if (key == K_POINTER) need_draw = pointer_input(pointer_last(), &notice);
        if (key == K_CLOSE || need_draw == UI_FORM_QUIT) {
            /* The window's close: as a terminal closing, the child's process
             * group is hung up (SIGHUP) and the terminal goes; whatever is
             * left of it ends with the window's cgroup. */
            say("term: closed: hanging up %s (pid %d)", cmd[0], (int)pid);
            kill(-pid, SIGHUP);
            close(pty);
            if (wait_child_grace(pid, NULL) < 0)
                say("term: cannot wait for the shell's hangup trap: %s", strerror(errno));
            break;
        }
        if (key == K_SHOWN || key == K_REPAINT) {
            if (key == K_SHOWN) {
                say("term: shown %d (pid %d)", ++shown, (int)getpid());
                int ncols = screen_cols(), nrows = screen_rows() - 1;
                if ((ncols != cols || nrows != rows) && ncols > 0 && nrows > 0) {
                    if (alloc_grids(ncols, nrows) < 0) {
                        say("term: no memory to resize to %dx%d", ncols, nrows);
                    } else {
                        ws = (struct winsize){ .ws_col = (unsigned short)cols, .ws_row = (unsigned short)rows };
                        ioctl(pty, TIOCSWINSZ, &ws);
                        say("term: resized to %dx%d", cols, rows);
                    }
                }
            }
            screen_fill(0, 1, cols, rows, terminal_rgb(DEF_BG)); /* the screen's edge below the last row too */
            memset(dirty, 1, (size_t)rows);
            painted.mouse = -1;
        } else if (key != K_POINTER) {
            int mods = keys_modifiers(), handled = ime_action(key, &notice);
            int commit = handled, send = 0;
            if (handled) {
                say("term: ime mode %s", ime_mode_label());
                need_draw = 1;
            } else if (ime_mode() == IME_MODE_CN && ime_width_key(key, mods)) {
                notice = ime_toggle_width();
            } else if ((key == 3 || key == 22) && mods == (KEYS_CTRL | KEYS_SHIFT)) {
                notice = selection_clipboard(0, key == 22);
                need_draw = key == 3 || toast_expire > 0;
            } else if (key > 0) {
                send = !ime_process_key(key);
                commit = 1;
            }
            if (commit) {
                const char *text = ime_get_commit();
                if (text && *text) write_output(text, strlen(text));
            }
            if (send) send_key(key);
        }
        if (notice) {
            base_copy_z(toast_msg, sizeof toast_msg, notice);
            toast_expire = uptime() + 0.8;
            toast_w = ui_cells(toast_msg);
            toast_col = (cols > toast_w) ? (cols - toast_w) / 2 : 0;
            toast_row = (rows > 5) ? rows - 4 : (rows > 1 ? rows - 1 : 0);
            need_draw = 1;
        }
        if (output.offset < output.size) write_output(NULL, 0);
        pty_more = 0;
        uint8_t buf[4096];
        for (int reads = 0; reads < 16; reads++) {
            ssize_t n = read(pty, buf, sizeof buf);
            if (n > 0) {
                for (ssize_t i = 0; i < n; i++) feed(buf[i]);
                need_draw = 1;
                pty_more = reads == 15 && n == (ssize_t)sizeof buf;
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
            close(pty);
            int status;
            pid_t ended = wait_child_grace(pid, &status);
            if (ended == pid && (WIFEXITED(status) || WIFSIGNALED(status))) {
                result = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
                say("term: %s (pid %d) exited with status %d", cmd[0], (int)pid, result);
            } else {
                result = 1;
                say("term: %s (pid %d): no exit status after PTY closed: %s", cmd[0], (int)pid,
                    ended < 0 ? strerror(errno) : "child still running");
            }
            goto done;
        }
        paint(need_draw);
    }
done:
    pty_fd = -1;
    ime_done();
    return result;
}
