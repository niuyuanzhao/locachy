/* What the pointer can click in the framebuffer programs: the places a
 * program registers as it draws, buttons, and a menu over the picture. */
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
#include "clipboard.h"

struct hit {
    int col, row, ncols, nrows, id, output;
};
static struct hit *hits;
static int nhits, hits_size;

void ui_hits_clear(void)
{
    int output = screen_is_extended() ? screen_output_current() : -1;
    if (output < 0) { nhits = 0; return; }
    for (int i = nhits - 1; i >= 0; i--) {
        if (hits[i].output != output) continue;
        memmove(hits + i, hits + i + 1, (size_t)(nhits - i - 1) * sizeof *hits);
        nhits--;
    }
}

void ui_hit(int col, int row, int ncols, int nrows, int id)
{
    if (ncols <= 0 || nrows <= 0) return;
    if (nhits == hits_size) {
        int size = hits_size ? hits_size * 2 : 64;
        struct hit *h = realloc(hits, (size_t)size * sizeof *h);
        if (!h) return;
        hits = h;
        hits_size = size;
    }
    int output = screen_is_extended() ? screen_output_current() : -1;
    hits[nhits++] = (struct hit){ col, row, ncols, nrows, id, output };
}

/* The last added wins: it was drawn over the others. */
int ui_hit_at(int col, int row)
{
    int output = screen_is_extended() ? screen_output_current() : -1;
    for (int i = nhits - 1; i >= 0; i--) {
        const struct hit *h = &hits[i];
        if (h->output != output) continue;
        if (col >= h->col && col < h->col + h->ncols && row >= h->row && row < h->row + h->nrows) {
            return h->id;
        }
    }
    return -1;
}

/* The cells text takes on the screen: a CJK character two, any other one. */
int ui_cells(const char *s)
{
    int w = 0;
    const unsigned char *p = (const unsigned char *)s, *end = p + strlen(s);
    while (p < end) {
        w += screen_char_cells(base_utf8_decode(&p, end)); /* as screen_text decodes it */
    }
    return w;
}

void ui_fit(char *out, size_t size, const char *s, int cells, int pad)
{
    if (!out || size == 0) return;
    out[0] = '\0';
    if (!s || cells <= 0) return;
    int whole = ui_cells(s) <= cells, room = whole ? cells : cells - 1; /* a cell for the ellipsis */
    const unsigned char *p = (const unsigned char *)s, *end = p + strlen(s);
    size_t len = 0;
    int used = 0;
    while (p < end) {
        const unsigned char *from = p;
        int w = screen_char_cells(base_utf8_decode(&p, end));
        size_t n = (size_t)(p - from);
        if (used + w > room || len + n + (whole ? 1 : 4) > size) break; /* never half a character */
        memcpy(out + len, from, n);
        len += n;
        used += w;
    }
    if (!whole) {
        memcpy(out + len, "\xe2\x80\xa6", 3);
        len += 3;
        used++;
    }
    while (pad && used < cells && len + 1 < size) {
        out[len++] = ' ';
        used++;
    }
    out[len] = '\0';
}

size_t ui_cut(const char *s, int cells, size_t max_bytes)
{
    const unsigned char *start = (const unsigned char *)s, *p = start, *end = start + strlen(s);
    int used = 0;
    while (p < end) {
        const unsigned char *from = p;
        int w = screen_char_cells(base_utf8_decode(&p, end)); /* as screen_text decodes it */
        if (used + w > cells || (size_t)(p - start) > max_bytes) return (size_t)(from - start);
        used += w;
    }
    return (size_t)(p - start);
}

void ui_paste_line(char *text, size_t size, size_t *pos, int primary, const char *forbid)
{
    int fd = -1;
    size_t csize = 0;
    if (clipboard_get(primary, &fd, &csize) != 0 || fd < 0) return;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    size_t len = strlen(text);
    if (*pos > len) *pos = len;
    for (ssize_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c < 0x20 || c == 0x7f || (forbid && strchr(forbid, c)) || len + 1 >= size) continue;
        memmove(text + *pos + 1, text + *pos, len - *pos + 1);
        text[(*pos)++] = (char)c;
        len++;
    }
}

int ui_line_edit_key(int key, int mods, char *text, size_t size, size_t *pos, int *all, unsigned flags,
                     void (*copy)(const char *text, int cut))
{
    size_t len = strlen(text);
    int act = key_action(key, mods);
    const char *typed = keys_typed(key);
    const struct pointer_event *e = key == K_POINTER ? pointer_last() : NULL;
    if (e && e->cancelled) return 0;
    int middle = e && e->pressed && e->button == BTN_MIDDLE;
    int byte = key >= 0x80 && key <= 0xff; /* a terminal's 8-bit byte */
    if ((flags & UI_LINE_NO_QUOTE) && key == '"') typed = NULL;
    /* Ctrl+W and Ctrl+Backspace: the word before the cursor (readline). */
    int word = act == ACT_CLOSE_TAB || ((key == '\b' || key == 127) && (mods & KEYS_CTRL));
    int erase = key == '\b' || key == 127 || key == K_DEL || key == 4 || key == 21 || key == 11 || word;
    const char *forbid = flags & UI_LINE_NO_QUOTE ? "\"" : NULL;
    if (*pos > len) *pos = len;
    if (act == ACT_SELECT_ALL) {
        *all = len > 0;
        *pos = len;
        return 1;
    }
    if (act == ACT_COPY || act == ACT_CUT) {
        if (*all && (flags & UI_LINE_HIDDEN)) {
            if (copy) copy(NULL, act == ACT_CUT); /* refused: the caller can say why */
        } else if (*all) {
            if (copy) copy(text, act == ACT_CUT);
            else clipboard_set(0, text, len);
            if (act == ACT_CUT) {
                text[0] = '\0';
                *pos = 0;
                *all = 0;
            }
        }
        return 1;
    }
    if (*all && (key == K_LEFT || key == K_RIGHT || key == K_BOL || key == K_EOL || key == 5)) {
        *pos = key == K_LEFT || key == K_BOL ? 0 : len; /* the selection ends where it goes */
        *all = 0;
        return 1;
    }
    if (*all && (typed || byte || middle || act == ACT_PASTE || erase)) {
        text[0] = '\0'; /* the selection goes; what is typed or pasted takes its place */
        len = *pos = 0;
        *all = 0;
        if (erase) return 1;
    }
    if (key == K_LEFT) {
        while (*pos > 0 && (((unsigned char)text[--*pos]) & 0xC0) == 0x80) {
        }
    } else if (key == K_RIGHT) {
        if (*pos < len) {
            (*pos)++;
            while (*pos < len && ((unsigned char)text[*pos] & 0xC0) == 0x80) (*pos)++;
        }
    } else if (key == K_BOL) {
        *pos = 0;
    } else if (key == K_EOL || key == 5) {
        *pos = len;
    } else if ((key == '\b' || key == 127) && !word) {
        if (*pos > 0) {
            size_t prev = *pos - 1;
            while (prev > 0 && ((unsigned char)text[prev] & 0xC0) == 0x80) prev--;
            memmove(text + prev, text + *pos, len - *pos + 1);
            *pos = prev;
        }
    } else if (key == K_DEL || key == 4) {
        if (*pos < len) {
            size_t next = *pos + 1;
            while (next < len && ((unsigned char)text[next] & 0xC0) == 0x80) next++;
            memmove(text + *pos, text + next, len - next + 1);
        }
    } else if (key == 21) { /* Ctrl+U */
        memmove(text, text + *pos, len - *pos + 1);
        *pos = 0;
    } else if (key == 11) { /* Ctrl+K */
        text[*pos] = '\0';
    } else if (word) { /* Ctrl+W, Ctrl+Backspace: the word before the cursor */
        size_t prev = *pos;
        /* With UI_LINE_SLASH_WORD a trailing '/' goes too (readline's unix-filename-rubout). */
        while (prev > 0 && (text[prev - 1] == ' ' || ((flags & UI_LINE_SLASH_WORD) && text[prev - 1] == '/'))) prev--;
        while (prev > 0 && text[prev - 1] != ' ' && !((flags & UI_LINE_SLASH_WORD) && text[prev - 1] == '/')) prev--;
        memmove(text + prev, text + *pos, len - *pos + 1);
        *pos = prev;
    } else if (act == ACT_PASTE) {
        ui_paste_line(text, size, pos, 0, forbid);
    } else if (middle) {
        ui_paste_line(text, size, pos, 1, forbid);
    } else if (byte && len + 1 < size) {
        memmove(text + *pos + 1, text + *pos, len - *pos + 1);
        text[(*pos)++] = (char)key;
    } else if (typed && len + strlen(typed) < size) {
        size_t n = strlen(typed);
        memmove(text + *pos + n, text + *pos, len - *pos + 1);
        memcpy(text + *pos, typed, n);
        *pos += n;
    } else {
        return 0;
    }
    return 1;
}

void ui_scroll_to_entry(int k, int n, int rows, int *scroll, int (*is_title)(int i))
{
    if (k >= 0) {
        int top = k;
        while (top > 0 && is_title && is_title(top - 1) && k - top < 2) top--; /* its title too */
        if (top < *scroll) *scroll = top;
        if (k >= *scroll + rows) *scroll = k - rows + 1;
    }
    if (*scroll > n - rows) *scroll = n - rows;
    if (*scroll < 0) *scroll = 0;
}

/* s and spaces to cells wide (as %-*s counts bytes, this counts cells), in
 * out; s whole if it is wider. */
const char *ui_pad(char *out, size_t size, const char *s, int cells)
{
    int n = snprintf(out, size, "%s", s);
    for (int w = ui_cells(s); w < cells && n >= 0 && (size_t)n + 1 < size; w++) {
        out[n++] = ' ';
        out[n] = '\0';
    }
    return out;
}

int ui_button(int col, int row, const char *label, int id)
{
    int n = ui_cells(label) + 2;
    if (col + n > screen_cols()) return col;
    uint32_t fg = theme_rgb(THEME_FG, 0xD0D0D0), bg = theme_rgb(THEME_CONTROL, 0x304860);
    screen_fill(col, row, n, 1, bg);
    screen_text(col, row, "[", fg, bg);
    screen_text(col + 1, row, label, fg, bg);
    screen_text(col + n - 1, row, "]", fg, bg);
    ui_hit(col, row, n, 1, id);
    return col + n + 1;
}

int ui_menu(int col, int row, const char *const *items)
{
    int n = 0, w = 0, sel = 0, top = 0, armed = 0;
    const struct pointer_event *opening = pointer_last();
    int press_row = opening && opening->pressed ? opening->row : row;
    while (items[n]) {
        int len = ui_cells(items[n]);
        w = len > w ? len : w;
        n++;
    }
    if (n == 0) return -1;
    w += 2;
    /* Drawn on the selected output: a press on another is outside. */
    int output = screen_is_extended() ? screen_output_current() : 0;
    int cols = screen_cols(), rows = screen_rows();
    if (cols <= 0 || rows <= 0) return -1;
    int min_row = rows > 1, max_rows = rows - min_row;
    int visible = n < max_rows ? n : max_rows;
    if (w > cols) w = cols;
    if (col > cols - w) col = cols - w;
    if (row > rows - visible) row = rows - visible;
    if (col < 0) col = 0;
    if (row < min_row) row = min_row;
    screen_cursor(CURSOR_ARROW);
    int drawn_top = -1, drawn_sel = -1;
    for (;;) {
        if (drawn_top != top || drawn_sel != sel) {
            for (int i = 0; i < visible; i++) {
                int selected = top + i == sel;
                uint32_t bg = selected ? theme_rgb(THEME_ACCENT, 0x80C0FF) : theme_rgb(THEME_PANEL, 0x203048);
                uint32_t fg = selected ? theme_rgb(THEME_ON_ACCENT, 0x203048) : theme_rgb(THEME_FG, 0xD0D0D0);
                screen_fill(col, row + i, w, 1, bg);
                screen_text(col + 1, row + i, items[top + i], fg, bg);
            }
            screen_flush();
            drawn_top = top;
            drawn_sel = sel;
        }
        int key = key_poll_timeout(-1, -1);
        if (key == K_REPAINT) {
            drawn_top = -1;
        } else if (key == K_UP || key == K_DOWN) {
            sel = (sel + (key == K_UP ? n - 1 : 1)) % n;
            if (sel < top) top = sel;
            if (sel >= top + visible) top = sel - visible + 1;
        } else if (key == '\n') {
            return sel;
        } else if (key == K_CLOSE ||
                   (key != K_POINTER && key_action(key, keys_modifiers()) == ACT_QUIT)) {
            if (key == K_CLOSE) key_close_kept();
            return UI_MENU_QUIT; /* the window's close or Ctrl+Q: the program's quit, asked first */
        } else if (key == 27 || key == K_SHOWN) {
            return -1;
        } else if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (!e) continue;
            if (e->cancelled) { armed = 0; continue; }
            int inside = e->output == output && e->col >= col && e->col < col + w &&
                         e->row >= row && e->row < row + visible;
            if (inside && e->wheel && visible < n) {
                int64_t next = (int64_t)top - e->wheel;
                top = next < 0 ? 0 : next > n - visible ? n - visible : (int)next;
                sel = top + e->row - row;
            } else if (!e->button && !e->wheel && !e->hwheel && !e->gesture &&
                       !e->scroll_dx && !e->scroll_dy) {
                /* The opening release alone must not choose an item. */
                if (!e->buttons || e->row != press_row) armed = 1;
                if (inside) sel = top + e->row - row;
            } else if (e->button == BTN_LEFT || e->button == BTN_RIGHT || e->button == BTN_MIDDLE) {
                if (!inside && e->pressed) return -1;
                if (e->button == BTN_MIDDLE) continue;
                if (inside && !e->pressed && armed) return top + e->row - row;
                armed = e->pressed && inside;
                if (armed) sel = top + e->row - row;
            }
        }
    }
}
