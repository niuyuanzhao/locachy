/* What the pointer can click in the framebuffer programs: the places a
 * program registers as it draws, buttons, and a menu over the picture. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "internal.h"
#include "clipboard.h"
#include "ui-form.h"

struct hit {
    int col, row, ncols, nrows, id, output;
};
static struct hit *hits;
static int nhits, hits_size;

void ui_hits_clear(void)
{
    if (!screen_is_extended()) { nhits = 0; return; }
    ui_hits_clear_rect((struct ui_rect){0});
}

void ui_hits_clear_rect(struct ui_rect area)
{
    int output = screen_is_extended() ? screen_output_current() : -1, keep = 0;
    for (int i = 0; i < nhits; i++) {
        const struct hit *h = &hits[i];
        if (h->output == output && (!area.cols || (h->col >= area.col && h->row >= area.row &&
            h->ncols <= area.cols - (h->col - area.col) && h->nrows <= area.rows - (h->row - area.row)))) continue;
        hits[keep++] = *h;
    }
    nhits = keep;
}

void ui_hit(int col, int row, int ncols, int nrows, int id)
{
    if (ncols <= 0 || nrows <= 0) return;
    if (!base_grow(&hits, &hits_size, (size_t)nhits + 1, sizeof *hits)) return;
    hits[nhits++] = (struct hit){ col, row, ncols, nrows, id, screen_is_extended() ? screen_output_current() : -1 };
}

/* The last added wins: it was drawn over the others. */
int ui_hit_at(int col, int row)
{
    int output = screen_is_extended() ? screen_output_current() : -1;
    for (int i = nhits - 1; i >= 0; i--) {
        const struct hit *h = &hits[i];
        if (h->output == output && col >= h->col && col < h->col + h->ncols &&
            row >= h->row && row < h->row + h->nrows) return h->id;
    }
    return -1;
}

enum ui_pointer_kind ui_pointer_event(int key, int mods, struct ui_pointer *out)
{
    *out = (struct ui_pointer){ .hit = -1 };
    if (key != K_POINTER) { out->action = key_action(key, mods); return UI_POINTER_NONE; }
    const struct pointer_event *e = out->event = pointer_last();
    if (!e || e->output != (screen_is_extended() ? screen_output_current() : 0)) return UI_POINTER_NONE;
    if (e->cancelled) return UI_POINTER_CANCEL;
    out->hit = ui_hit_at(e->col, e->row);
    if (e->wheel || e->hwheel || e->gesture || e->scroll_dx || e->scroll_dy) return UI_POINTER_SCROLL;
    if (!e->button) return UI_POINTER_MOTION;
    if (!e->pressed) return UI_POINTER_RELEASE;
    if (e->button != BTN_LEFT || out->hit == -1) return UI_POINTER_PRESS;
    return e->clicks == 2 ? UI_POINTER_DOUBLE : UI_POINTER_CLICK;
}

struct ui_input ui_input_decode(int key, int mods, int list)
{
    struct ui_input in = { .key = key, .mods = mods };
    in.pointer_kind = ui_pointer_event(key, mods, &in.pointer);
    in.action = list && key != K_POINTER ? key_list_action(key, mods) : in.pointer.action;
    return in;
}

void ui_notice_set(struct ui_notice *n, int role, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(n->text, sizeof n->text, fmt, ap);
    va_end(ap);
    n->role = role;
}

int ui_cells(const char *s) { return base_utf8_measure(s, BASE_UTF8_TOLERANT, screen_char_cells); }

void ui_fit(char *out, size_t size, const char *s, int cells, int pad)
{
    if (!out || !size) return;
    out[0] = '\0';
    if (!s || cells <= 0) return;
    int ellipsis = ui_cells(s) > cells && size >= 4;
    size_t len = ui_cut(s, cells - ellipsis, size - 1 - 3 * (size_t)ellipsis);
    memcpy(out, s, len);
    if (ellipsis) { memcpy(out + len, "\xe2\x80\xa6", 3); len += 3; }
    out[len] = '\0';
    if (pad) {
        for (int spaces = cells - ui_cells(out); spaces-- > 0 && len + 1 < size;) out[len++] = ' ';
        out[len] = '\0';
    }
}

void ui_put_fit(int col, int row, const char *s, int width, int pad, uint32_t fg, uint32_t bg)
{
    if (!s || width <= 0) return;
    char fit[512];
    ui_fit(fit, sizeof fit, s, width, pad);
    screen_text(col, row, fit, fg, bg);
}

size_t ui_cut(const char *s, int cells, size_t max_bytes)
{
    const unsigned char *start = (const unsigned char *)s, *p = start;
    const unsigned char *end = start + strnlen(s, max_bytes > SIZE_MAX - 3 ? SIZE_MAX : max_bytes + 3);
    while (p < end && (size_t)(p - start) < max_bytes) {
        const unsigned char *from = p;
        int w = screen_char_cells(base_utf8_decode(&p, end));
        if (w > cells || (size_t)(p - start) > max_bytes) return (size_t)(from - start);
        cells -= w;
    }
    return (size_t)(p - start);
}

size_t ui_wrap_cut(const char *s, int cols, size_t max_bytes, size_t *advance)
{
    size_t line = strcspn(s, "\n"), cut = ui_cut(s, cols, line < max_bytes ? line : max_bytes), next = cut;
    if (cut == line) next += s[line] == '\n';
    else if (cut) {
        size_t word = cut;
        while (word && s[word] != ' ' && s[word] != '\t') word--;
        if (word) { cut = word; next = word + strspn(s + word, " \t"); next += s[next] == '\n'; }
    } else {
        /* A glyph wider than the canvas cannot be drawn, but must not stall wrap. */
        const unsigned char *p = (const unsigned char *)s;
        base_utf8_decode(&p, p + line);
        next = (size_t)(p - (const unsigned char *)s);
    }
    *advance = next;
    return cut;
}

int ui_label_mnemonic(const char *label, char *out, size_t size)
{
    int mnemonic = 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)label; *p;) {
        if (*p == '&' && p[1]) {
            if (p[1] == '&') p++;
            else if (p[1] < 0x80 && isalnum(p[1])) { if (!mnemonic) mnemonic = tolower(p[1]); p++; }
        }
        const unsigned char *from = p;
        base_utf8_decode(&p, from + strnlen((const char *)from, 4));
        size_t len = (size_t)(p - from);
        if (size && n < size && len < size - n) memcpy(out + n, from, len);
        else if (size && n < size) { out[n] = '\0'; size = 0; }
        n += len;
    }
    if (size) out[n] = '\0';
    return mnemonic;
}

static size_t edit_boundary(const char *text, size_t pos, size_t len, int dir)
{
    if (dir < 0 && pos) {
        size_t prev = pos - 1;
        while (prev && pos - prev < 4 && ((unsigned char)text[prev] & 0xc0) == 0x80) prev--;
        const unsigned char *p = (const unsigned char *)text + prev;
        base_utf8_next(&p, (const unsigned char *)text + pos, BASE_UTF8_STRICT);
        return p == (const unsigned char *)text + pos ? prev : pos - 1;
    }
    if (dir > 0 && pos < len) {
        const unsigned char *p = (const unsigned char *)text + pos;
        base_utf8_next(&p, (const unsigned char *)text + len, BASE_UTF8_STRICT);
        pos = (size_t)(p - (const unsigned char *)text);
    }
    return pos;
}

void ui_edit_init(struct ui_edit *e, const struct ui_edit_spec *spec, char *text, size_t size, void *arg)
{
    *e = (struct ui_edit){ .spec = spec, .text = text, .size = size, .arg = arg };
    if (size) text[size - 1] = '\0';
    e->anchor = e->caret = size ? strlen(text) : 0;
}

static int edit_replace(struct ui_edit *e, const char *src, int atomic, int legacy)
{
    if (!e->size) return 0;
    size_t len = strlen(e->text);
    size_t lo = e->anchor < e->caret ? e->anchor : e->caret, hi = e->anchor > e->caret ? e->anchor : e->caret;
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    size_t limit = e->size - 1, chars = 0, kept = len - (hi - lo);
    const struct ui_edit_spec *spec = e->spec;
    if (spec && spec->max_bytes && spec->max_bytes < limit) limit = spec->max_bytes;
    if (spec && spec->max_chars)
        for (size_t i = 0; i < len; i = edit_boundary(e->text, i, len, 1)) chars += i < lo || i >= hi;
    unsigned flags = spec ? spec->flags : 0;
    const unsigned char *p = (const unsigned char *)src, *end = p + strlen(src);
    size_t cap = (size_t)(end - p), n = 0, room = limit > kept ? limit - kept : 0;
    if (cap > room) cap = room;
    char local[256], *insert = cap <= sizeof local ? local : malloc(cap);
    if (!insert) return 0;
    for (; p < end;) {
        const unsigned char *from = p;
        uint32_t cp = base_utf8_next(&p, end, BASE_UTF8_STRICT);
        if (cp == 0xfffd && p - from == 1) { if (!(flags & UI_EDIT_PATH_BYTES)) continue; cp = *from; }
        int control = cp < 0x20 || cp == 0x7f || (!legacy && cp >= 0x80 && cp < 0xa0 &&
                      (!(flags & UI_EDIT_PATH_BYTES) || p - from != 1));
        if ((control && !(cp == '\n' && (flags & UI_EDIT_SHIFT_ENTER))) || (cp == '"' && (flags & UI_EDIT_NO_QUOTE)) ||
            (spec && spec->allow && !spec->allow(cp, e->arg))) continue;
        size_t bytes = (size_t)(p - from);
        if (bytes > cap - n || (spec && spec->max_chars && chars >= spec->max_chars)) { if (atomic) n = 0; break; }
        memcpy(insert + n, from, bytes);
        n += bytes;
        chars++;
    }
    int changed = n || (!*src && hi != lo);
    if (changed) {
        memmove(e->text + lo + n, e->text + hi, len - hi + 1);
        memcpy(e->text + lo, insert, n);
        if ((flags & UI_EDIT_PASSWORD) && kept + n < len)
            explicit_bzero(e->text + kept + n + 1, len - (kept + n));
        e->anchor = e->caret = lo + n;
    }
    if (flags & UI_EDIT_PASSWORD) explicit_bzero(insert, cap);
    if (insert != local) free(insert);
    return changed;
}

int ui_edit_replace(struct ui_edit *e, const char *text) { return edit_replace(e, text ? text : "", 0, 0); }

void ui_edit_reset(struct ui_edit *e, const char *text)
{
    e->anchor = e->view = e->dragging = 0;
    e->caret = e->size ? strlen(e->text) : 0;
    if (!text || !*text || !ui_edit_replace(e, text)) ui_edit_replace(e, "");
}

/* Draw and hit testing use the same cell walk (including wide glyphs and wrapping). */
static size_t edit_cells(const struct ui_edit *e, size_t start, int col, int row,
                         const uint32_t *colors, int *caret_row)
{
    const unsigned char *text = (const unsigned char *)e->text;
    size_t len = strlen(e->text);
    unsigned flags = e->spec ? e->spec->flags : 0;
    int x = 0, y = 0, width = e->area.cols, revealed = (flags & UI_EDIT_PASSWORD) && e->reveal;
    int multiline = flags & UI_EDIT_SHIFT_ENTER;
    size_t lo = e->anchor < e->caret ? e->anchor : e->caret, hi = e->anchor > e->caret ? e->anchor : e->caret;
    for (size_t i = start < len ? start : len; i <= len;) {
        const unsigned char *p = text + i;
        uint32_t cp = i == len ? ' ' : base_utf8_next(&p, text + len, BASE_UTF8_STRICT);
        if ((flags & UI_EDIT_PASSWORD) && !revealed && i < len && cp != '\n') cp = '*';
        int cells = cp == '\n' ? 1 : screen_char_cells(cp);
        if (multiline && x && x + cells > width && cp != '\n') { x = 0; y++; }
        if (i == e->caret) {
            if (caret_row) *caret_row = y;
            if (revealed) {
                if (colors && y < e->area.rows && x < width)
                    screen_text(e->area.col + x, e->area.row + y, "_", colors[0], colors[1]);
                x++;
            }
        }
        if (!colors && !caret_row && (y > row || (y == row && (cp == '\n' || col < x + cells)))) return i;
        if (colors && y < e->area.rows && x + cells <= width &&
            ((i != len && cp != '\n') || (i >= lo && i < hi) || (!revealed && lo == hi && i == e->caret))) {
            char glyph[5];
            glyph[base_utf8_encode(cp == '\n' ? ' ' : cp, glyph)] = '\0';
            int selected = (i >= lo && i < hi) || (lo == hi && i == e->caret);
            screen_text(e->area.col + x, e->area.row + y, glyph, colors[2 * selected], colors[2 * selected + 1]);
            if (revealed) explicit_bzero(glyph, sizeof glyph);
        }
        if (i == len || (colors && (y >= e->area.rows || (!multiline && x >= width)))) break;
        i = (size_t)(p - text);
        if (cp == '\n') { x = 0; y++; }
        else x += cells;
    }
    return len;
}

void ui_edit_draw(struct ui_edit *e, struct ui_rect area, uint32_t fg, uint32_t bg,
                  uint32_t selected_fg, uint32_t selected_bg)
{
    e->area = area;
    if (!e->size || area.cols <= 0 || area.rows <= 0) return;
    unsigned flags = e->spec ? e->spec->flags : 0;
    e->view = 0;
    size_t len = strlen(e->text);
    if (e->caret > len) e->caret = len;
    if (e->anchor > len) e->anchor = len;
    if (!(flags & UI_EDIT_SHIFT_ENTER)) {
        int room = area.cols - 1;
        e->view = e->caret;
        while (e->view) {
            size_t prev = edit_boundary(e->text, e->view, e->caret, -1);
            const unsigned char *p = (const unsigned char *)e->text + prev;
            int cells = (flags & UI_EDIT_PASSWORD) && !e->reveal ? 1 :
                screen_char_cells(base_utf8_decode(&p, p + e->view - prev));
            if (cells > room) break;
            e->view = prev;
            room -= cells;
        }
    } else {
        int row = 0;
        edit_cells(e, 0, 0, 0, NULL, &row);
        if (row >= area.rows) e->view = edit_cells(e, 0, 0, row - area.rows + 1, NULL, NULL);
    }
    screen_fill(area.col, area.row, area.cols, area.rows, bg);
    if (!e->reveal && !*e->text && e->spec && e->spec->placeholder) {
        char fit[256];
        ui_fit(fit, sizeof fit, e->spec->placeholder, area.cols, 0);
        screen_text(area.col, area.row, fit, theme_rgb(THEME_DIM, 0x8090A0), bg);
        return;
    }
    uint32_t colors[] = { fg, bg, selected_fg, selected_bg };
    edit_cells(e, e->view, 0, 0, colors, NULL);
}

size_t ui_edit_at_cell(const struct ui_edit *e, int col, int row)
{
    if (!e->size || row < e->area.row) return e->view;
    return edit_cells(e, e->view, col - e->area.col, row - e->area.row, NULL, NULL);
}

static int edit_step(struct ui_edit *e, const struct ui_input *in, int legacy,
                     void (*copy)(const char *, int))
{
    if (!e->size) return 0;
    int key = in->key, act = in->action, mods = in->mods;
    unsigned flags = e->spec ? e->spec->flags : 0;
    void (*notice_fn)(int, const char *, void *) = e->spec ? e->spec->notice : NULL;
    size_t len = strlen(e->text);
    if (e->caret > len) e->caret = len;
    if (e->anchor > len) e->anchor = len;
    const struct pointer_event *p = in->pointer.event;
    if (p && p->cancelled) { e->dragging = 0; return 0; }
    int middle = p && p->pressed && p->button == BTN_MIDDLE;
    int inside = p && p->col >= e->area.col && p->col - e->area.col < e->area.cols &&
                 p->row >= e->area.row && p->row - e->area.row < e->area.rows;
    const char *split = flags & UI_EDIT_PATH_WORD ? " /" : " ";
    if (!legacy && p && in->pointer_kind == UI_POINTER_NONE) { e->dragging = 0; return 0; }
    if (!legacy && (flags & UI_EDIT_RANGE) && p &&
        ((inside && p->button == BTN_LEFT && p->pressed) || (e->dragging &&
         (p->button == BTN_LEFT || in->pointer_kind == UI_POINTER_MOTION)))) {
        int row = p->row;
        if (e->dragging && e->area.rows > 0) row = base_clamp(row, e->area.row, e->area.row + e->area.rows - 1);
        e->caret = ui_edit_at_cell(e, p->col, row);
        if (inside && p->button == BTN_LEFT && p->pressed && p->clicks >= 2) {
            size_t a = 0, b = len;
            if (p->clicks == 2) {
                a = b = e->caret;
                while (a && !strchr(split, e->text[a - 1])) a--;
                while (b < len && !strchr(split, e->text[b])) b++;
            }
            e->anchor = a;
            e->caret = b;
            e->dragging = 0;
            return 1;
        }
        if (!e->dragging && !(mods & KEYS_SHIFT)) e->anchor = e->caret;
        e->dragging = !p->button || p->pressed;
        return 1;
    }
    if (!legacy && inside && p->button == BTN_RIGHT && p->pressed) {
        int can_copy = e->anchor != e->caret && !(flags & (UI_EDIT_PASSWORD | UI_EDIT_NO_COPY));
        int acts[4], n = 0;
        const char *items[5];
        if (can_copy) {
            items[n] = _("Cut"); acts[n++] = ACT_CUT;
            items[n] = _("Copy"); acts[n++] = ACT_COPY;
        }
        if (flags & UI_EDIT_PASTE) { items[n] = _("Paste"); acts[n++] = ACT_PASTE; }
        if ((flags & UI_EDIT_RANGE) && len) { items[n] = _("Select All"); acts[n++] = ACT_SELECT_ALL; }
        if (n) {
            items[n] = NULL;
            e->dragging = 0;
            int pick = ui_menu(p->col, p->row, items);
            screen_cursor(CURSOR_TEXT);
            if (pick >= 0) {
                int chosen = acts[pick];
                edit_step(e, &(struct ui_input){ .action = chosen, .key = chosen == ACT_SELECT_ALL ? K_ACT_SELECT_ALL : 0 }, 0, copy);
            }
            return 1;
        }
    }
    /* Backend-specific IME adapters are optional; no rime/Wayland API here. */
    if (!p && (flags & UI_EDIT_IME) && !(flags & UI_EDIT_PASSWORD) && e->spec->ime) {
        const char *commit = NULL, *notice = NULL;
        if (e->spec->ime(in, &commit, &notice, e->arg)) {
            if (commit && *commit) ui_edit_replace(e, commit);
            if (notice && notice_fn) notice_fn(CLIPBOARD_OK, notice, e->arg);
            return 1;
        }
    }
    int secret_line = flags & UI_EDIT_SECRET_LINE;
    if (secret_line && key == 21) { int reveal = e->reveal; ui_edit_wipe(e); e->reveal = reveal; return 1; }
    if (act == ACT_SELECT_ALL && (legacy || ((flags & UI_EDIT_RANGE) &&
        (secret_line || !(flags & UI_EDIT_READLINE) || key == K_ACT_SELECT_ALL)))) {
        e->anchor = 0;
        e->caret = len;
        return 1;
    }
    if (act == ACT_COPY || act == ACT_CUT) {
        if (e->anchor == e->caret) return legacy;
        if (flags & (UI_EDIT_PASSWORD | UI_EDIT_NO_COPY)) {
            if (copy) copy(NULL, act == ACT_CUT);
            if (notice_fn) notice_fn(CLIPBOARD_FAILED, _("Copy is disabled for this field."), e->arg);
            return 1;
        }
        size_t lo = e->anchor < e->caret ? e->anchor : e->caret, hi = e->anchor > e->caret ? e->anchor : e->caret;
        int status = copy ? (copy(e->text, act == ACT_CUT), CLIPBOARD_OK) : clipboard_set(0, e->text + lo, hi - lo);
        if (status != CLIPBOARD_OK && notice_fn) notice_fn(status, _("Clipboard copy was incomplete."), e->arg);
        if (act == ACT_CUT && (legacy || status == CLIPBOARD_OK)) ui_edit_replace(e, "");
        return 1;
    }
    if ((act == ACT_PASTE && (flags & UI_EDIT_PASTE)) ||
        (middle && (legacy || (inside && !(flags & UI_EDIT_PASSWORD))) && (flags & UI_EDIT_PRIMARY_PASTE))) {
        if (!legacy && middle && (flags & UI_EDIT_RANGE)) e->anchor = e->caret = ui_edit_at_cell(e, p->col, p->row);
        if (legacy && e->anchor != e->caret) ui_edit_replace(e, "");
        int fd = -1;
        size_t size = 0, n = 0;
        int status = clipboard_get(middle, &fd, &size);
        if (fd < 0 || (status != CLIPBOARD_OK && (legacy || status != CLIPBOARD_TRUNCATED))) {
            if (fd >= 0) close(fd);
            if (notice_fn) notice_fn(status, _("Clipboard paste failed."), e->arg);
            return 1;
        }
        char buf[512];
        size_t limit = legacy ? sizeof buf - 1 : e->size > 65536 ? e->size : 65536;
        if (limit > CLIPBOARD_DEFAULT_LIMIT) limit = CLIPBOARD_DEFAULT_LIMIT;
        char *data = limit < sizeof buf ? buf : malloc(limit + 1);
        if (data) {
            while (n < limit) {
                ssize_t got = read(fd, data + n, limit - n);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) { if (got < 0) status = CLIPBOARD_FAILED; break; }
                n += (size_t)got;
                if (legacy) break;
            }
            data[n] = '\0';
            if (status != CLIPBOARD_FAILED) edit_replace(e, data, 0, legacy);
            if (flags & UI_EDIT_PASSWORD) explicit_bzero(data, n);
            if (data != buf) free(data);
        } else status = CLIPBOARD_FAILED;
        close(fd);
        if (status == CLIPBOARD_FAILED) {
            if (notice_fn) notice_fn(status, _("Clipboard paste failed."), e->arg);
        } else if ((status == CLIPBOARD_TRUNCATED || (!legacy && size > n)) && notice_fn)
            notice_fn(CLIPBOARD_TRUNCATED, _("Clipboard paste was shortened."), e->arg);
        return 1;
    }
    if (act == ACT_DESELECT && !legacy && (flags & UI_EDIT_RANGE)) { e->anchor = e->caret; return 1; }
    int readline = !!(flags & UI_EDIT_READLINE);
    int left = key == K_LEFT || key == K_BOL || (!legacy && readline && key == 1 && (mods & KEYS_CTRL));
    int right = key == K_RIGHT || key == K_EOL || (readline && key == 5 && (legacy || (mods & KEYS_CTRL)));
    if (!legacy && (act == ACT_BACK || act == ACT_FORWARD)) return 0;
    size_t next = e->caret;
    if (left || right) {
        int extend = (flags & UI_EDIT_RANGE) && (mods & KEYS_SHIFT);
        if (key == K_BOL || key == 1) next = 0;
        else if (key == K_EOL || key == 5) next = len;
        else if (!extend && e->caret != e->anchor) next = (e->caret < e->anchor) == left ? e->caret : e->anchor;
        else next = edit_boundary(e->text, next, len, left ? -1 : 1);
        e->caret = next;
        if (!extend) e->anchor = next;
        return 1;
    }
    int back = key == '\b' || key == 127;
    int word = readline && (act == ACT_CLOSE_TAB || (back && (mods & KEYS_CTRL)));
    int kill = readline && (legacy || (mods & KEYS_CTRL)) && (key == 4 || key == 11 || key == 21);
    if (back || key == K_DEL || kill || word) {
        if (e->anchor == e->caret) {
            if (word) {
                while (next && strchr(split, e->text[next - 1])) next--;
                while (next && !strchr(split, e->text[next - 1])) next--;
            } else if (key == 11) next = len;
            else if (key == 21) next = 0;
            else next = edit_boundary(e->text, next, len, back ? -1 : 1);
            e->anchor = next;
        }
        ui_edit_replace(e, "");
        return 1;
    }
    const char *typed = keys_typed(key);
    char byte[] = { (char)key, 0 };
    if (key >= 0x80 && key <= 0xff && (flags & UI_EDIT_PATH_BYTES)) typed = byte;
    if ((key == '\n' || key == '\r') && (flags & UI_EDIT_SHIFT_ENTER) && (mods & KEYS_SHIFT)) typed = "\n";
    if (!typed || (!legacy && (mods & (KEYS_CTRL | KEYS_META | KEYS_ALT)) && !(mods & KEYS_ALTGR)) ||
        (key == '"' && (flags & UI_EDIT_NO_QUOTE))) return 0;
    if (legacy && e->anchor != e->caret) ui_edit_replace(e, "");
    if (secret_line) {
        size_t range = e->anchor > e->caret ? e->anchor - e->caret : e->caret - e->anchor;
        if (strlen(typed) >= e->size - len + range) {
            if (notice_fn) notice_fn(CLIPBOARD_FAILED, _("Input is too long; nothing was added."), e->arg);
            return 1;
        }
    }
    return edit_replace(e, typed, legacy || secret_line, legacy);
}

int ui_edit_step(struct ui_edit *e, const struct ui_input *in) { return edit_step(e, in, 0, NULL); }

void ui_edit_wipe(struct ui_edit *e)
{
    if (e->size) explicit_bzero(e->text, e->size);
    e->view = e->anchor = e->caret = 0;
    e->dragging = e->reveal = 0;
}

int ui_line_edit_key(int key, int mods, char *text, size_t size, size_t *pos, int *all, unsigned flags,
                     void (*copy)(const char *text, int cut))
{
    struct ui_edit_spec spec = { .flags = UI_EDIT_READLINE | UI_EDIT_PASTE | UI_EDIT_PRIMARY_PASTE |
        UI_EDIT_PATH_BYTES | (flags & UI_EDIT_NO_QUOTE) | ((flags & UI_LINE_HIDDEN) ? UI_EDIT_PASSWORD : 0) |
        ((flags & UI_LINE_SLASH_WORD) ? UI_EDIT_PATH_WORD : 0) };
    struct ui_edit e;
    ui_edit_init(&e, &spec, text, size, NULL);
    if (*all) e.anchor = 0;
    else if (*pos < e.caret) e.anchor = e.caret = *pos;
    struct ui_input in = { .key = key, .mods = mods, .action = key_action(key, mods),
                           .pointer.event = key == K_POINTER ? pointer_last() : NULL };
    int taken = edit_step(&e, &in, 1, copy);
    *pos = e.caret;
    *all = e.anchor != e.caret;
    return taken;
}

void ui_scroll_to_entry(int k, int n, int rows, int *scroll, int (*heading)(int, void *), void *arg)
{
    if (k >= 0) {
        int top = k;
        while (top > 0 && heading && heading(top - 1, arg) && k - top < 2) top--;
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

void ui_kv_draw(const struct ui_kv_row *row, struct ui_rect area, uint32_t fg,
                uint32_t bg, ui_pane_put_fn put)
{
    if (!put) put = screen_text;
    char fit[512];
    int col = area.col + row->indent, width = area.cols - row->indent - row->right_pad;
    if (width <= 0) return;
    if (row->kind == UI_KV_HEADING) fg = theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF);
    else if (row->kind == UI_KV_NOTE) fg = theme_rgb(THEME_DIM, 0x8090A0);
    if (row->key) {
        int keyw = row->key_width > 0 ? row->key_width : ui_cells(row->key);
        if (keyw > width) keyw = width;
        ui_fit(fit, sizeof fit, row->key, keyw, 1);
        put(col, area.row, fit, fg, bg);
        col += keyw + 2;
        width -= keyw + 2;
    }
    ui_fit(fit, sizeof fit, row->value, width, 0);
    if (fit[0]) put(col, area.row, fit, fg, bg);
}

void ui_pane_draw(struct ui_pane *p)
{
    struct ui_rect r = p->area;
    if (r.rows <= 0 || r.cols <= 0) return;
    ui_scroll_to_entry(-1, p->nlines, r.rows, &p->top, NULL, NULL);
    screen_fill(r.col, r.row, r.cols, r.rows, p->bg);
    if (p->hit != -1) ui_hit(r.col, r.row, r.cols, r.rows, p->hit);
    for (int i = 0; p->line && i < r.rows && i < p->nlines - p->top; i++, r.row++) {
        char buf[512];
        struct ui_kv_row line = p->line(p->top + i, buf, sizeof buf, p->arg);
        ui_kv_draw(&line, r, p->fg, p->bg, p->put);
    }
}

enum ui_pane_result ui_pane_key(struct ui_pane *p, int key, int mods)
{
    struct ui_pointer ptr = {0};
    enum ui_pointer_kind kind = key == K_POINTER ? ui_pointer_event(key, mods, &ptr) : UI_POINTER_NONE;
    int action = key == K_POINTER ? ACT_NONE : key_list_action(key, mods);
    if (action == ACT_QUIT) return UI_PANE_QUIT;
    if (action == ACT_CANCEL) return UI_PANE_BACK;
    if (key == K_SHOWN || key == K_REPAINT) return UI_PANE_REDRAW;
    int64_t next = p->top;
    if (kind == UI_POINTER_SCROLL && ((p->hit != -1 && ptr.hit == p->hit) || (p->flags & UI_PANE_WHEEL_OUTSIDE)))
        next -= 3LL * ptr.event->wheel;
    else switch (key) {
    case K_UP: next--; break;
    case K_DOWN: next++; break;
    case K_PGUP: next -= p->area.rows; break;
    case K_PGDN: next += p->area.rows; break;
    case K_BOL: next = 0; break;
    case K_EOL: next = p->nlines; break;
    default: return UI_PANE_IGNORED;
    }
    int top = p->top;
    p->top = next < 0 ? 0 : next > p->nlines ? p->nlines : (int)next;
    ui_scroll_to_entry(-1, p->nlines, p->area.rows, &p->top, NULL, NULL);
    return top != p->top ? UI_PANE_REDRAW : UI_PANE_IGNORED;
}

int ui_button_colored(int col, int row, const char *label, int id, uint32_t fg, uint32_t bg)
{
    int n = ui_cells(label) + 2;
    if (col + n > screen_cols()) return col;
    screen_fill(col, row, n, 1, bg);
    screen_text(col, row, "[", fg, bg);
    screen_text(col + 1, row, label, fg, bg);
    screen_text(col + n - 1, row, "]", fg, bg);
    ui_hit(col, row, n, 1, id);
    return col + n + 1;
}

int ui_button(int col, int row, const char *label, int id)
{
    return ui_button_colored(col, row, label, id, theme_rgb(THEME_FG, 0xD0D0D0),
                             theme_rgb(THEME_CONTROL, 0x304860));
}

/* Screen-independent list geometry. Headings occupy the full cross axis and
 * close any incomplete track in either grid orientation. */
struct list_track { int64_t start; int lane, size; };

static int list_lanes(const struct ui_list *l)
{
    if (l->layout == UI_LIST_ROWS) return 1;
    int cross = l->layout == UI_LIST_COLUMN_GRID ? l->area.rows : l->area.cols;
    int lanes = l->columns > 0 ? l->columns : l->layout == UI_LIST_COLUMN_GRID ? cross : 1;
    return base_clamp(lanes, 1, cross > 0 ? cross : 1);
}

static void list_track(const struct ui_list *l, int item, struct list_track *t)
{
    int lanes = list_lanes(l), head = l->heading_of && l->heading_of(item, l->arg);
    if (!t->lane || head) {
        t->start += t->size;
        t->size = l->row_height > 0 ? l->row_height : 1;
        t->lane = 0;
        if (l->height && l->layout == UI_LIST_ROWS) {
            int h = l->height(item, l->arg);
            if (h > 0) t->size = h;
        }
    }
    t->lane = head ? 0 : (t->lane + 1) % lanes;
}

static struct ui_rect list_rect(const struct ui_list *l, struct list_track t, int head)
{
    int column = l->layout == UI_LIST_COLUMN_GRID;
    int extent = column ? l->area.cols : l->area.rows;
    int64_t start = t.start - l->top, end = start + t.size;
    if (start >= extent || end <= 0) return (struct ui_rect){0};
    int cross = column ? l->area.rows : l->area.cols, lanes = list_lanes(l), lane = (t.lane + lanes - 1) % lanes;
    int begin = head ? 0 : (int)((int64_t)cross * lane / lanes);
    int finish = head ? cross : (int)((int64_t)cross * (lane + 1) / lanes);
    int offset = start > 0 ? (int)start : 0, span = (end > extent ? extent : (int)end) - offset;
    return column ? (struct ui_rect){ l->area.col + offset, l->area.row + begin, span, finish - begin } :
                    (struct ui_rect){ l->area.col + begin, l->area.row + offset, finish - begin, span };
}

struct ui_rect ui_list_item_rect(const struct ui_list *l, int item)
{
    if (item < 0 || item >= l->count) return (struct ui_rect){0};
    struct list_track t = {0};
    for (int i = 0; i <= item; i++) list_track(l, i, &t);
    return list_rect(l, t, l->heading_of && l->heading_of(item, l->arg));
}

void ui_list_visible(struct ui_list *l, int *first, int *last)
{
    if (first) *first = -1;
    if (last) *last = -1;
    if (l->selected_id && l->id)
        for (int i = 0; i < l->count; i++)
            if (!(l->heading_of && l->heading_of(i, l->arg)) && l->id(i, l->arg) == l->selected_id) { l->selected = i; break; }
    if (l->count <= 0) { l->selected = -1; l->top = 0; return; }
    l->selected = base_clamp(l->selected, 0, l->count - 1);
    if (l->heading_of && l->heading_of(l->selected, l->arg)) {
        int i = l->selected;
        while (i < l->count && l->heading_of(i, l->arg)) i++;
        if (i == l->count) { i = l->selected - 1; while (i >= 0 && l->heading_of(i, l->arg)) i--; }
        l->selected = i;
    }
    if (l->id) l->selected_id = l->selected >= 0 ? l->id(l->selected, l->arg) : 0;
    int extent = l->layout == UI_LIST_COLUMN_GRID ? l->area.cols : l->area.rows;
    if (extent <= 0) return;
    struct list_track t = {0}, selected = {0};
    int64_t head = -1, prev_head = -1, top = l->top;
    for (int i = 0; i < l->count; i++) {
        list_track(l, i, &t);
        if (l->heading_of && l->heading_of(i, l->arg)) prev_head = t.start;
        if (i == l->selected) { selected = t; head = prev_head; }
    }
    int64_t limit = t.start + t.size - extent;
    if (!(l->flags & UI_LIST_WHEEL_SCROLL) && l->selected >= 0) {
        if (selected.start < top) top = selected.start;
        if (selected.start + selected.size > top + extent)
            top = selected.start + (selected.size > extent ? 0 : selected.size - extent);
        if ((l->flags & UI_LIST_KEEP_HEADING) && head >= 0 && selected.start + selected.size - head <= extent &&
            head < top) top = head;
    }
    if (top > limit) top = limit;
    l->top = top < 0 ? 0 : top > INT_MAX ? INT_MAX : (int)top;
    if (!first && !last) return;
    t = (struct list_track){0};
    for (int i = 0, found = 0; i < l->count; i++) {
        list_track(l, i, &t);
        if (t.start >= (int64_t)l->top + extent) break;
        if (t.start + t.size <= l->top) continue;
        if (!found && first) *first = i;
        found = 1;
        if (last) *last = i + 1;
    }
}

int ui_list_step(struct ui_list *l, const struct ui_input *in)
{
    int key = in->key, wheel = in->pointer_kind == UI_POINTER_SCROLL && in->pointer.event ? in->pointer.event->wheel : 0;
    int lanes = list_lanes(l), extent = l->layout == UI_LIST_COLUMN_GRID ? l->area.cols : l->area.rows;
    int page = l->page_rows > 0 ? l->page_rows : extent > 0 ? extent : 1;
    int stride = l->wheel_rows > 0 ? l->wheel_rows : 3;
    int64_t next = l->selected, delta = 0;
    if (wheel) {
        delta = -(int64_t)wheel * stride;
        if (l->flags & UI_LIST_WHEEL_SCROLL) {
            int64_t top = l->top + delta;
            l->top = top < 0 ? 0 : top > INT_MAX ? INT_MAX : (int)top;
            ui_list_visible(l, NULL, NULL);
            return 1;
        }
    } else if (in->pointer_kind == UI_POINTER_CLICK || in->pointer_kind == UI_POINTER_DOUBLE) {
        next = (int64_t)in->pointer.hit - l->hit_base;
        if (next < 0 || next >= l->count || (l->heading_of && l->heading_of((int)next, l->arg))) return 0;
    } else if (in->action == ACT_NEXT_FIELD || in->action == ACT_PREV_FIELD) {
        delta = in->action == ACT_NEXT_FIELD ? 1 : -1;
    } else switch (key) {
    case K_UP:    delta = l->layout == UI_LIST_ROW_GRID ? -lanes : -1; break;
    case K_DOWN:  delta = l->layout == UI_LIST_ROW_GRID ? lanes : 1; break;
    case K_LEFT:  if (l->layout == UI_LIST_ROWS) return 0;
        delta = l->layout == UI_LIST_COLUMN_GRID ? -lanes : -1; break;
    case K_RIGHT: if (l->layout == UI_LIST_ROWS) return 0;
        delta = l->layout == UI_LIST_COLUMN_GRID ? lanes : 1; break;
    case K_PGUP:  delta = -(int64_t)page * lanes; break;
    case K_PGDN:  delta = (int64_t)page * lanes; break;
    case K_BOL:   next = 0; break;
    case K_EOL:   next = l->count - 1; break;
    default:      return 0;
    }
    if (l->count <= 0) return 1;
    int wrap = (l->flags & UI_LIST_WRAP) || in->action == ACT_NEXT_FIELD || in->action == ACT_PREV_FIELD;
    int dir = delta < 0 || key == K_EOL ? -1 : 1, old = l->selected;
    if (delta && l->layout == UI_LIST_ROWS && l->heading_of && !wrap) {
        int64_t steps = delta > 0 ? delta : -delta;
        for (int i = old < 0 ? (dir > 0 ? 0 : l->count - 1) : old + dir; steps > 0 && i >= 0 && i < l->count; i += dir)
            if (!l->heading_of(i, l->arg)) { next = i; steps--; }
    } else next += delta;
    if ((l->flags & UI_LIST_KEEP_COLUMN) && lanes > 1 && !wheel && old >= 0 &&
        ((l->layout == UI_LIST_ROW_GRID && (key == K_UP || key == K_DOWN)) ||
         (l->layout == UI_LIST_COLUMN_GRID && (key == K_LEFT || key == K_RIGHT)))) {
        struct list_track t = {0};
        int64_t target = -1;
        int lane = 0, first = -1, last = -1, best = -1;
        for (int i = 0; i < l->count; i++) {
            list_track(l, i, &t);
            if (i == old) { lane = t.lane; target = t.start + (dir > 0 ? t.size : -t.size); break; }
        }
        t = (struct list_track){0};
        for (int i = 0; i < l->count; i++) {
            list_track(l, i, &t);
            if (t.lane != lane || (l->heading_of && l->heading_of(i, l->arg))) continue;
            if (first < 0) first = i;
            last = i;
            if (dir < 0 && t.start <= target) best = i;
            if (dir > 0 && t.start >= target) { best = i; break; }
        }
        next = best >= 0 ? best : wrap ? (dir < 0 ? last : first) : old;
    }
    if (next < 0 || next >= l->count) next = next < 0 ? (wrap ? l->count - 1 : 0) : (wrap ? 0 : l->count - 1);
    int i = (int)next;
    while (i >= 0 && i < l->count && l->heading_of && l->heading_of(i, l->arg)) i += dir;
    if ((i < 0 || i >= l->count) && (wrap || wheel)) {
        if (wrap) i = dir < 0 ? l->count - 1 : 0;
        else { i = (int)next - dir; dir = -dir; }
        while (i >= 0 && i < l->count && l->heading_of && l->heading_of(i, l->arg)) i += dir;
    }
    l->selected = i >= 0 && i < l->count ? i : old;
    l->selected_id = 0;
    unsigned flags = l->flags;
    l->flags &= ~UI_LIST_WHEEL_SCROLL;
    ui_list_visible(l, NULL, NULL);
    l->flags = flags;
    return 1;
}

void ui_list_draw(struct ui_list *l)
{
    int first, last;
    ui_list_visible(l, &first, &last);
    struct list_track t = {0};
    for (int i = 0; i < last; i++) {
        list_track(l, i, &t);
        if (i < first) continue;
        int head = l->heading_of && l->heading_of(i, l->arg);
        struct ui_rect r = list_rect(l, t, head);
        if (r.cols <= 0 || r.rows <= 0) continue;
        if (!head) ui_hit(r.col, r.row, r.cols, r.rows, l->hit_base + i);
        if (l->draw) l->draw(i, r, !head && i == l->selected, l->arg);
    }
}

struct command_menu_item { char label[256]; const char *shortcut; unsigned state; int id; const struct ui_command_set *submenu; };

static int menu_run(int col, int row, const char *const *items, const struct command_menu_item *commands, int n,
                    int initial, int *out_col, int *out_row)
{
    int w = 0, sw = 0, sel = initial >= 0 && initial < n ? initial : 0, top = 0, armed = 0;
    if (items) while (items[n]) n++;
    const struct pointer_event *opening = pointer_last();
    int press_row = opening && opening->pressed ? opening->row : row;
    for (int i = 0; i < n; i++) {
        int len = ui_cells(commands ? commands[i].label : items[i]);
        if (len > w) w = len;
        if (commands && commands[i].shortcut && *commands[i].shortcut) {
            int sl = ui_cells(commands[i].shortcut);
            if (sl > sw) sw = sl;
        }
    }
    int label_w = w, output = screen_is_extended() ? screen_output_current() : 0;
    int cols = screen_cols(), rows = screen_rows();
    if (!n || cols <= 0 || rows <= 0) return -1;
    w += (sw ? sw + 2 : 0) + 2;
    int min_row = rows > 1, visible = n < rows - min_row ? n : rows - min_row;
    if (w > cols) w = cols;
    col = base_clamp(col, 0, cols - w);
    row = base_clamp(row, min_row, rows - visible);
    if (sel >= visible) top = sel - visible + 1;
    screen_cursor(CURSOR_ARROW);
    int drawn_top = -1, drawn_sel = -1;
    for (;;) {
        if (drawn_top != top || drawn_sel != sel) {
            for (int i = 0; i < visible; i++) {
                int selected = top + i == sel;
                uint32_t bg = selected ? theme_rgb(THEME_ACCENT, 0x80C0FF) : theme_rgb(THEME_PANEL, 0x203048);
                uint32_t fg = selected ? theme_rgb(THEME_ON_ACCENT, 0x203048) : theme_rgb(THEME_FG, 0xD0D0D0);
                uint32_t dim = selected ? fg : theme_rgb(THEME_DIM, 0x8090A0);
                screen_fill(col, row + i, w, 1, bg);
                unsigned state = commands ? commands[top + i].state : 0;
                if (state & UI_CMD_DISABLED) fg = dim;
                screen_text(col + 1, row + i, commands ? commands[top + i].label : items[top + i], fg, bg);
                if (sw && commands && commands[top + i].shortcut && *commands[top + i].shortcut &&
                    col + 3 + label_w < col + w)
                    screen_text(col + 3 + label_w, row + i, commands[top + i].shortcut, dim, bg);
            }
            screen_flush();
            drawn_top = top;
            drawn_sel = sel;
        }
        int key = key_poll_timeout(-1, -1), pick = -1;
        int act = key != K_POINTER ? key_action(key, keys_modifiers()) : ACT_NONE;
        if (act == ACT_QUIT) { if (key == K_CLOSE) key_close_kept(); return UI_MENU_QUIT; }
        if (key == K_REPAINT) { drawn_top = -1; continue; }
        if (key == K_UP || key == K_DOWN) {
            sel = (sel + (key == K_UP ? -1 : 1) + n) % n;
            if (sel < top) top = sel;
            if (sel >= top + visible) top = sel - visible + 1;
            continue;
        }
        if (key == '\n' || (commands && key == K_RIGHT && (commands[sel].state & UI_CMD_SUBMENU))) pick = sel;
        else if (commands && key == K_LEFT) return -3; /* back to parent menu */
        else if (key == 27 || key == K_SHOWN) return -1;
        else if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (!e) continue;
            if (e->cancelled) { armed = 0; continue; }
            int inside = e->output == output && e->col >= col && e->col < col + w &&
                         e->row >= row && e->row < row + visible;
            if (inside && e->wheel && visible < n) {
                int64_t next = (int64_t)top - e->wheel;
                top = next < 0 ? 0 : next > n - visible ? n - visible : (int)next;
                sel = top + e->row - row;
            } else if (!e->button && !e->wheel && !e->hwheel && !e->gesture && !e->scroll_dx && !e->scroll_dy) {
                /* The opening release alone must not choose an item. */
                if (!e->buttons || e->row != press_row) armed = 1;
                if (inside) sel = top + e->row - row;
            } else if (e->button == BTN_LEFT || e->button == BTN_RIGHT || e->button == BTN_MIDDLE) {
                if (!inside && e->pressed) return -1;
                if (e->button == BTN_MIDDLE) continue;
                if (inside && !e->pressed && armed) pick = top + e->row - row;
                armed = e->pressed && inside;
                if (armed) sel = top + e->row - row;
            }
        }
        if (pick >= 0 && (!commands || !(commands[pick].state & UI_CMD_DISABLED))) {
            if (out_col) *out_col = col + w;
            if (out_row) *out_row = row + (pick - top);
            return pick;
        }
    }
}

int ui_menu(int col, int row, const char *const *items) { return menu_run(col, row, items, NULL, 0, 0, NULL, NULL); }

static unsigned command_state(const struct ui_command_set *set, const struct ui_command *cmd)
{
    return (cmd->state ? cmd->state(cmd->id, set->arg) : 0) | (cmd->submenu ? UI_CMD_SUBMENU : 0);
}

const struct ui_command *ui_command_match(const struct ui_command_set *set, int key, int mods, int list)
{
    int action = list ? key_list_action(key, mods) : key_action(key, mods);
    for (size_t i = 0; i < set->count; i++) {
        const struct ui_command *c = &set->commands[i];
        if (action && action == c->action)
            return command_state(set, c) & (UI_CMD_HIDDEN | UI_CMD_DISABLED) ? NULL : c;
    }
    mods &= KEYS_CTRL | KEYS_SHIFT | KEYS_ALT | KEYS_ALTGR | KEYS_META;
    for (size_t i = 0; i < set->count; i++) {
        const struct ui_command *c = &set->commands[i];
        if (command_state(set, c) & (UI_CMD_HIDDEN | UI_CMD_DISABLED)) continue;
        for (size_t k = 0; k < c->nchords; k++)
            if (key == c->chords[k].key && mods == c->chords[k].mods) return c;
    }
    return NULL;
}

int ui_command_invoke(const struct ui_command_set *set, int id)
{
    for (size_t i = 0; i < set->count; i++) {
        const struct ui_command *c = &set->commands[i];
        if (c->id != id) continue;
        unsigned state = command_state(set, c);
        if (state & (UI_CMD_HIDDEN | UI_CMD_DISABLED)) return 0;
        if (state & UI_CMD_SUBMENU) return c->submenu ? ui_command_menu(c->submenu, 2, 2) : 0;
        return set->invoke ? set->invoke(id, set->arg) : 0;
    }
    return 0;
}

static void command_caption(const struct ui_command_set *set, const struct ui_command *c,
                            unsigned state, int toolbar, char *out, size_t size)
{
    const char *label = c->label ? c->label(c->id, set->arg) : NULL;
    const char *mark = state & UI_CMD_RADIO ? (state & UI_CMD_CHECKED ? "(*) " : "( ) ") :
                       state & UI_CMD_CHECKED ? "[x] " : "";
    snprintf(out, size, "%s%s%s%s%s", toolbar ? " " : "", mark,
             label ? label : c->name ? _(c->name) : "", (state & UI_CMD_SUBMENU) ? " >" : "", toolbar ? " " : "");
}

int ui_command_menu(const struct ui_command_set *set, int col, int row)
{
    struct menu_frame { const struct ui_command_set *set; int col, row, sel; } stack[16];
    int depth = 0, result = 0;
    stack[0] = (struct menu_frame){ set, col, row, 0 };
    while (depth >= 0) {
        const struct ui_command_set *cur = stack[depth].set;
        if (!cur || !cur->count || cur->count > INT_MAX) { result = 0; break; }
        struct command_menu_item *items = calloc(cur->count, sizeof *items);
        if (!items) { result = 0; break; }
        int n = 0;
        for (size_t i = 0; i < cur->count; i++) {
            const struct ui_command *c = &cur->commands[i];
            unsigned state = command_state(cur, c);
            if (!(c->projections & UI_CMD_MENU) || (state & UI_CMD_HIDDEN)) continue;
            items[n] = (struct command_menu_item){ .shortcut = c->shortcut,
                .state = state, .id = c->id, .submenu = c->submenu };
            command_caption(cur, c, state, 0, items[n++].label, sizeof items[0].label);
        }
        int sub_col = stack[depth].col, sub_row = stack[depth].row;
        int chosen = menu_run(sub_col, sub_row, NULL, items, n, stack[depth].sel, &sub_col, &sub_row);
        if (chosen < 0) {
            free(items);
            if (chosen == UI_MENU_QUIT) { result = UI_FORM_QUIT; break; }
            if (chosen == -3 && depth > 0) { depth--; continue; }
            result = 0;
            break;
        }
        stack[depth].sel = chosen;
        if (items[chosen].state & UI_CMD_SUBMENU) {
            const struct ui_command_set *sub = items[chosen].submenu;
            free(items);
            if (!sub || depth + 1 >= (int)(sizeof stack / sizeof *stack)) { result = 0; break; }
            stack[++depth] = (struct menu_frame){ sub, sub_col, sub_row, 0 };
            continue;
        }
        int id = items[chosen].id;
        free(items);
        return ui_command_invoke(cur, id);
    }
    return result;
}

int ui_command_draw(const struct ui_command_set *set, unsigned projection, struct ui_rect area, int hit_base)
{
    uint32_t fg = theme_rgb(THEME_FG, 0xD0D0D0), bg = theme_rgb(THEME_CONTROL, 0x304860);
    int x = area.col;
    for (size_t i = 0; i < set->count; i++) {
        const struct ui_command *c = &set->commands[i];
        unsigned state = command_state(set, c);
        if (!(c->projections & projection) || (state & UI_CMD_HIDDEN)) continue;
        char name[256];
        command_caption(set, c, state, 1, name, sizeof name);
        int width = ui_cells(name), disabled = state & UI_CMD_DISABLED;
        if (area.rows <= 0 || width > area.cols - (x - area.col)) break;
        screen_fill(x, area.row, width, 1, bg);
        screen_text(x, area.row, name, disabled ? theme_rgb(THEME_DIM, 0x8090A0) : fg, bg);
        if (!disabled) ui_hit(x, area.row, width, 1, hit_base + c->id);
        x += width + 1;
    }
    return x;
}

int ui_log_init(struct ui_log *l, const struct ui_log_spec *spec, void *arg)
{
    *l = (struct ui_log){ .spec = *spec, .arg = arg };
    if (!l->spec.tail_bytes) l->spec.tail_bytes = 65536;
    if (!l->spec.max_lines) l->spec.max_lines = 256;
    if (!l->spec.max_line) l->spec.max_line = 1024;
    if (l->spec.max_line == SIZE_MAX || l->spec.max_lines >= SIZE_MAX / (l->spec.max_line + 1)) {
        errno = EOVERFLOW;
        return -1;
    }
    size_t total = l->spec.max_lines * (l->spec.max_line + 1);
    l->lines = calloc(1, total);
    l->pending = calloc(1, l->spec.max_line + 1);
    l->display_pending = calloc(1, l->spec.max_line + 1);
    l->joined = malloc(total + l->spec.max_line + 1);
    if (l->spec.flags & UI_LOG_KEEP_RAW_COPY) l->raw = calloc(1, total);
    if (!l->lines || !l->pending || !l->display_pending || !l->joined ||
        ((l->spec.flags & UI_LOG_KEEP_RAW_COPY) && !l->raw)) {
        ui_log_dispose(l);
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

void ui_log_dispose(struct ui_log *l)
{
    free(l->lines);
    free(l->raw);
    free(l->pending);
    free(l->display_pending);
    free(l->joined);
    *l = (struct ui_log){0};
}

void ui_log_reset(struct ui_log *l)
{
    l->first = l->count = l->used = l->top = 0;
    l->cr = l->cached = 0;
    if (l->pending) l->pending[0] = '\0';
}

static void log_line_display(const struct ui_log *l, char *out)
{
    size_t stride = l->spec.max_line + 1;
    base_copy_z(out, stride, l->pending);
    if (l->spec.flags & UI_LOG_SANITIZE) {
        char *dst = out;
        const unsigned char *p = (const unsigned char *)out, *end = p + strlen(out);
        while (p < end) {
            const unsigned char *from = p;
            uint32_t cp = base_utf8_next(&p, end, BASE_UTF8_STRICT);
            if (cp == 0xfffd && p - from == 1) cp = '?';
            if (cp == '\t' || (cp >= 0x20 && (cp < 0x7f || cp >= 0xa0)))
                dst += base_utf8_encode(cp, dst); /* never expands in place */
        }
        *dst = '\0';
    }
}

int ui_log_feed(struct ui_log *l, const char *bytes, size_t size)
{
    if (!l->pending || (size && !bytes)) { errno = EINVAL; return -1; }
    size_t old = l->count + !!l->used, stride = l->spec.max_line + 1;
    int follow = (l->spec.flags & UI_LOG_FOLLOW_IF_AT_END) && (l->top >= old || l->view_rows >= old - l->top);
    for (size_t i = 0; i < size; i++) {
        unsigned char c = (unsigned char)bytes[i];
        int after_cr = l->cr;
        l->cr = 0;
        if (after_cr && (l->spec.flags & UI_LOG_CR_RECORD) && c == '\n') continue;
        if (after_cr && c != '\n' && (l->spec.flags & UI_LOG_CR_REPLACE)) l->pending[l->used = 0] = '\0';
        if (c == '\n' || (c == '\r' && (l->spec.flags & UI_LOG_CR_RECORD))) {
            if (l->spec.on_record) l->spec.on_record(l->pending, l->arg);
            if (l->count == l->spec.max_lines) {
                l->first = (l->first + 1) % l->spec.max_lines;
                l->count--;
                if (l->top) l->top--;
            }
            size_t idx = ((l->first + l->count) % l->spec.max_lines) * stride;
            if (l->raw) base_copy_z(l->raw + idx, stride, l->pending);
            log_line_display(l, l->lines + idx);
            l->count++;
            l->pending[l->used = 0] = '\0';
        } else if (c && !(c == '\r' && (l->spec.flags & UI_LOG_CR_REPLACE)) && l->used < l->spec.max_line) {
            l->pending[l->used++] = (char)c;
            l->pending[l->used] = '\0';
        }
        l->cr = c == '\r';
    }
    if (l->used) log_line_display(l, l->display_pending);
    else l->display_pending[0] = '\0';
    size_t count = l->count + !!l->used;
    if (follow) l->top = count > l->view_rows ? count - l->view_rows : 0;
    if (size) l->cached = 0;
    return size != 0;
}

int ui_log_tail_fd(struct ui_log *l, int fd)
{
    struct stat st, end;
    if (!l->pending) { errno = EINVAL; return -1; }
    if (fstat(fd, &st) < 0) return -1;
    if (!S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
    if (l->cached && l->dev == (uintmax_t)st.st_dev && l->ino == (uintmax_t)st.st_ino &&
        l->file_size == st.st_size && l->mtime_sec == st.st_mtim.tv_sec && l->mtime_ns == st.st_mtim.tv_nsec) return 0;
    size_t window = l->spec.tail_bytes;
    size_t size = (uintmax_t)st.st_size <= window ? (size_t)st.st_size : window, skip = 0;
    off_t from = st.st_size - (off_t)size;
    char *buf = malloc(size ? size : 1);
    if (!buf) return -1;
    int err = 0;
    for (size_t used = 0; used < size;) {
        size_t chunk = size - used;
        if (chunk > (size_t)SSIZE_MAX) chunk = SSIZE_MAX;
        ssize_t got = pread(fd, buf + used, chunk, from + (off_t)used);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { err = got < 0 ? errno : EIO; goto fail; }
        used += (size_t)got;
    }
    if (from) {
        char prev;
        ssize_t n;
        do n = pread(fd, &prev, 1, from - 1); while (n < 0 && errno == EINTR);
        if (n != 1) { err = n < 0 ? errno : EIO; goto fail; }
        if (prev != '\n' && !(prev == '\r' && (l->spec.flags & UI_LOG_CR_RECORD))) {
            while (skip < size && buf[skip] != '\n' &&
                   !(buf[skip] == '\r' && (l->spec.flags & UI_LOG_CR_RECORD))) skip++;
            if (skip < size) skip++;
        } else if (size && prev == '\r' && buf[0] == '\n') skip++;
    }
    if (fstat(fd, &end) < 0) { err = errno; goto fail; }
    if (end.st_dev != st.st_dev || end.st_ino != st.st_ino || end.st_size != st.st_size ||
        end.st_mtim.tv_sec != st.st_mtim.tv_sec || end.st_mtim.tv_nsec != st.st_mtim.tv_nsec) {
        err = EAGAIN; goto fail;
    }
    size_t top = l->top, old = l->count + !!l->used;
    unsigned flags = l->spec.flags;
    if ((flags & UI_LOG_FOLLOW_IF_AT_END) &&
        top < old && l->view_rows < old - top) l->spec.flags &= ~UI_LOG_FOLLOW_IF_AT_END;
    ui_log_reset(l);
    ui_log_feed(l, buf + skip, size - skip);
    free(buf);
    if (!(l->spec.flags & UI_LOG_FOLLOW_IF_AT_END)) {
        size_t len = l->count + !!l->used, max = len > l->view_rows ? len - l->view_rows : 0;
        l->top = top < max ? top : max;
    }
    l->spec.flags = flags;
    l->dev = st.st_dev;
    l->ino = st.st_ino;
    l->file_size = st.st_size;
    l->mtime_sec = st.st_mtim.tv_sec;
    l->mtime_ns = st.st_mtim.tv_nsec;
    l->cached = 1;
    return 1;
fail:
    free(buf);
    errno = err;
    return -1;
}

int ui_log_tail_path(struct ui_log *l, const char *path)
{
    if (path && *path) {
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd >= 0) {
            int result = ui_log_tail_fd(l, fd), saved = errno;
            close(fd);
            if (result < 0) errno = saved;
            return result;
        }
        if (errno != ENOENT && errno != ENOTDIR) return -1;
    }
    int changed = l->count || l->used;
    if (changed || l->cached) ui_log_reset(l);
    return changed;
}

const char *ui_log_line(const struct ui_log *l, size_t index, uint32_t *color)
{
    const char *line = index < l->count ? l->lines + ((l->first + index) % l->spec.max_lines) *
                       (l->spec.max_line + 1) : index == l->count && l->used ? l->display_pending : NULL;
    if (color) *color = line && l->spec.color ? l->spec.color(line, l->arg) : 0;
    return line;
}

const char *ui_log_text(struct ui_log *l, int raw)
{
    if (!l->joined) return "";
    char *out = l->joined;
    size_t stride = l->spec.max_line + 1;
    for (size_t i = 0; i < l->count; i++) {
        const char *line = raw && l->raw ? l->raw + ((l->first + i) % l->spec.max_lines) * stride :
                           ui_log_line(l, i, NULL);
        size_t n = strlen(line);
        memcpy(out, line, n);
        out += n;
        *out++ = '\n';
    }
    base_copy_z(out, stride, l->used ? (raw && l->raw ? l->pending : l->display_pending) : "");
    return l->joined;
}

struct ui_scrollbar_geom ui_scrollbar_layout(int track_start, int track_len,
                                             int visible, int total, int pos, int min_thumb)
{
    struct ui_scrollbar_geom g = { .track_start = track_start, .track_len = track_len > 0 ? track_len : 0 };
    if (g.track_len <= 0 || visible <= 0 || total <= visible) {
        g.thumb_start = g.track_start;
        g.thumb_len = g.track_len;
        return g;
    }
    g.max = total - visible;
    pos = base_clamp(pos, 0, g.max);
    int min_t = base_clamp(min_thumb > 0 ? min_thumb : 1, 1, g.track_len);
    int64_t tlen = (int64_t)g.track_len * visible / total;
    g.thumb_len = base_clamp(tlen > INT_MAX ? INT_MAX : (int)tlen, min_t, g.track_len);
    int travel = g.track_len - g.thumb_len;
    g.thumb_start = g.track_start + (travel > 0 ? (int)(((int64_t)pos * travel + g.max / 2) / g.max) : 0);
    return g;
}

int ui_scrollbar_pos_at(const struct ui_scrollbar_geom *g, int coord, int offset)
{
    if (!g || g->max <= 0) return 0;
    int travel = g->track_len - g->thumb_len;
    if (travel <= 0) return 0;
    int rel = base_clamp(coord - offset - g->track_start, 0, travel);
    return (int)(((int64_t)rel * g->max + travel / 2) / travel);
}

int ui_scrollbar_drag_begin(struct ui_scrollbar_drag *d, const struct ui_scrollbar_geom *g,
                            int coord, int pos)
{
    if (!d || !g || g->max <= 0) {
        if (d) d->active = 0;
        return 0;
    }
    d->active = 1;
    if (coord >= g->thumb_start && coord < g->thumb_start + g->thumb_len) {
        d->offset = coord - g->thumb_start;
        return base_clamp(pos, 0, g->max);
    }
    d->offset = g->thumb_len / 2;
    return ui_scrollbar_pos_at(g, coord, d->offset);
}

int ui_scrollbar_drag_move(const struct ui_scrollbar_drag *d, const struct ui_scrollbar_geom *g,
                           int coord)
{
    return (d && d->active) ? ui_scrollbar_pos_at(g, coord, d->offset) : 0;
}
