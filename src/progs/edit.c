/*
 * edit [PATH...]: LOCachy's text editor, Kate's on the framebuffer. Its keys,
 * mouse, defaults and messages are those of Kate and KTextEditor (their
 * source: kate's apps/lib and addons/project, ktexteditor's src/view,
 * src/document, src/search, src/undo), for what is here: documents in tabs,
 * a vertical split, the Projects tree, tree-sitter highlighting, undo,
 * search and replace, go to line, line numbers, bracket matching, the
 * normal auto-indent, dynamic word wrap, the clipboard, Rime input and the
 * prompts for unsaved documents and files changed on disk. Every file is
 * read and written with the user's permissions (edit-file.c).
 *
 *   Ctrl+N new   Ctrl+O open   Ctrl+S save   Ctrl+Shift+S save as   Ctrl+L save all
 *   Ctrl+W close   Ctrl+Q quit   Alt+Left/Right, Ctrl+PgUp/PgDn: tabs   Alt+1..0: tab N
 *   Ctrl+Shift+L split   Ctrl+Shift+R close the split   F8, Shift+F8: the other split
 *   Ctrl+Alt+Shift+F: the sidebar (Projects)   Esc: close the bar, else deselect
 *   Ctrl+Z undo   Ctrl+Shift+Z redo   Ctrl+X/C/V (Shift+Del, Ctrl+Ins, Shift+Ins)
 *   Ctrl+Shift+Ins: paste the selection   Ctrl+A select all   Ctrl+Shift+A deselect
 *   Ctrl+F find   Ctrl+R replace   F3, Shift+F3: next, previous   Ctrl+H, Ctrl+Shift+H:
 *   find the selection   Ctrl+G go to line   Ctrl+D, Ctrl+Shift+D, Ctrl+/: comment,
 *   uncomment, toggle   Ctrl+I, Ctrl+Shift+I: indent   Ctrl+K delete line
 *   Ctrl+6, Ctrl+Shift+6: the matching bracket   Insert: overwrite
 *   View menu: dynamic word wrap, line numbers
 *   F6 the icon border (a click on it sets or clears the line's bookmark)
 *   Ctrl+Alt+O Quick Open   Ctrl+Tab, Ctrl+Shift+Tab: the last used documents
 *   Alt+Up, Alt+Down: the previous, next document of the Documents list
 *   Ctrl+B bookmark   Alt+PgUp, Alt+PgDown: the previous, next bookmark
 * The pointer: a click places the cursor, Shift extends, a double click a
 * word, a triple one a line, dragging selects, the middle button pastes the
 * selection, the wheel scrolls; tabs, the tree and the buttons click.
 *
 * Ctrl+Space (Kate: code completion) is the system's input method key, and
 * Super+Esc process 1's: neither reaches edit.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <locale.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wctype.h>
#include <glib.h>

#include "base.h"
#include "clipboard.h"
#include "ime.h"
#include "files.h"
#include "file-io.h"
#include "ui-form.h"
#include "edit-buffer.h"
#include "edit-doc.h"
#include "edit-file.h"
#include "edit-search.h"
#include "edit-syntax.h"
#include "edit-tree.h"
#include "edit-layout.h"
#include "font.h"
#include "edit-multicursor.h"

/* KTextEditor's defaults (src/utils/kateconfig.cpp). */
#define TAB_WIDTH     4     /* Tab Width */
#define INDENT_WIDTH  4     /* Indentation Width, with spaces (ReplaceTabsDyn) */
#define ALIGN_INDENT  80    /* Dynamic Word Wrap Align Indent, % of the width */
#define LINE_LIMIT    10000 /* Line Length Limit */
#define BRACKET_LINES 5000  /* how far a matching bracket is looked for */
#define WHEEL_LINES   3     /* QApplication::wheelScrollLines */
#define MAX_HIGHLIGHT 65536 /* Find All's and Replace All's highlights */
#define LINE_MODIFICATION 1 /* Line Modification: the markers in the border */
#define SCROLL_PREVIEW    1 /* Scroll Bar Preview: the text of the hovered place */
#define ICON_COLS     2     /* the icon border: the font's height wide (KateIconBorder::updateFont) */

/* Kate's Breeze Dark colors are the default; use system roles for chrome
 * and distinct, lightly tinted backgrounds for the editor's decorations. */
#define C_BG        theme_rgb(THEME_BG, 0x232629)
#define C_TEXT      theme_rgb(THEME_FG, COLOUR_NORMAL)
#define C_LINE      theme_rgb(THEME_SURFACE, 0x2A2E32) /* CurrentLine */
#define C_SELECT    theme_rgb(THEME_SELECTION, 0x2D5C76)
#define C_SEARCH    theme_rgb(THEME_CONTROL, 0x414857)
#define C_REPLACE   edit_tint(THEME_WARNING, 0x808021, 45)
#define C_BRACKET   edit_tint(THEME_ACCENT, 0x000000, 43)
#define C_BORDER    theme_rgb(THEME_PANEL, 0x31363B) /* IconBorder */
#define C_NUMBER    theme_rgb(THEME_DIM, 0x7A7C7D)
#define C_NUMBER_ON theme_rgb(THEME_FG, 0xA5A6A8)
#define C_BOOKMARK  theme_rgb(THEME_ACCENT, 0x0404BF)
#define C_MODIFIED  theme_rgb(THEME_WARNING, 0xC04900)
#define C_SAVED     theme_rgb(THEME_SUCCESS, 0x1C8042)
#define C_SEPARATOR theme_rgb(THEME_BORDER, 0x3F4347)
#define C_WINDOW    theme_rgb(THEME_SURFACE, 0x2A2E32)
#define C_WTEXT     theme_rgb(THEME_FG, 0xFCFCFC)
#define C_DIM       theme_rgb(THEME_DIM, 0xA1A9B1)
#define C_FOCUS     theme_rgb(THEME_ACCENT, 0x3DAEE9)
#define C_LINK      theme_rgb(THEME_ACCENT_TEXT, 0x3DAEE9)
#define C_ON_FOCUS(legacy) theme_rgb(THEME_ON_ACCENT, legacy)
#define C_BUTTON    theme_rgb(THEME_CONTROL, 0x304860)
#define C_BAD_FIELD edit_tint(THEME_ERROR, 0x5C2328, 37)
#define C_OK_FIELD  edit_tint(THEME_SUCCESS, 0x234D2E, 37)
#define C_FIELD     theme_rgb(THEME_CONTROL, 0x1B1E20)

#define SIDE_DEFAULT 32
#define SIDE_W sidebar_width /* the tool view splitter's current width */
#define MAX_SPACES 4
#define MAX_ROWS   65536 /* visual rows of one line that are laid out */
#define MAX_NOTES  4

/* What clicks (ui_hit ids). */
#define HIT_TAB     100000 /* + space * 1000 + tab */
#define HIT_CLOSE   200000 /* + space * 1000 + tab: its close button */
#define HIT_TREE    300000 /* + row */
#define HIT_ACTION  400000 /* + space * 100 + note * 10 + action */
#define HIT_BAR     500000 /* + BAR_* item */
#define HIT_WELCOME 600000 /* + space * 10 + 0 new, 1 open */
#define HIT_STATUS  700000 /* + space * 10 + 0 cursor, 1 mode */
#define HIT_TABBAR  800000 /* + space: the empty part of a tab bar */
#define HIT_DIALOG  900000 /* + button */
#define HIT_MENU   1000000 /* + menu */
#define HIT_TREE_CLOSE 1000100
#define HIT_SIDE_TAB   1000200 /* + SIDE_*: the sidebar's tool view buttons */
#define HIT_DOCBAR     1000300 /* + button of the Documents toolbar */
#define HIT_SCROLL     1000400 /* + space: its scrollbar or mini-map */
#define HIT_SWITCHER   1001000 /* + row of the document switcher */
#define HIT_DOCROW     1100000 /* + row of the Documents list */
#define HIT_QUICKOPEN  1200000 /* + row of Quick Open's list */
/* The menus' Alt keys, as Kate's: &File, &Edit, Sele&ction, &Go, &View,
 * &LSP Client, &Tools, Sess&ions (edit-actions.inc). */
#define EDITOR_MNEMONICS "fecgvlti"
static void editor_menu(int menu);
static void draw_menubar(void);

enum editor_action {
    EA_NONE, EA_NEW, EA_OPEN, EA_SAVE, EA_SAVE_AS, EA_SAVE_ALL, EA_RELOAD,
    EA_CLOSE, EA_CLOSE_ALL, EA_QUIT, EA_UNDO, EA_REDO, EA_CUT, EA_COPY, EA_PASTE,
    EA_SELECT_ALL, EA_DESELECT, EA_SPLIT_V, EA_SPLIT_H, EA_TOGGLE_SPLIT,
    EA_CLOSE_VIEW, EA_CLOSE_OTHER_VIEWS, EA_NEXT_VIEW, EA_PREV_VIEW, EA_PROJECTS,
    EA_WRAP, EA_NUMBERS, EA_FIND, EA_REPLACE, EA_NEXT_MATCH, EA_PREV_MATCH, EA_GOTO,
    EA_COMMENT, EA_UNCOMMENT, EA_TOGGLE_COMMENT, EA_INDENT, EA_UNINDENT,
    EA_MATCH_BRACKET, EA_READONLY, EA_REOPEN_ENCODING, EA_FONT_UP, EA_FONT_DOWN, EA_FONT_RESET, EA_LANGUAGE, EA_SESSION_MANAGE,
    EA_ADD_ABOVE, EA_ADD_BELOW, EA_LINE_CARETS, EA_NEXT_OCCURRENCE, EA_ALL_OCCURRENCES,
    EA_SKIP_OCCURRENCE, EA_BLOCK, EA_REMOVE_EMPTY, EA_CLEAR_CARETS,
    EA_FOLD_CURRENT, EA_UNFOLD_CURRENT, EA_FOLD_TOP, EA_UNFOLD_TOP, EA_FOLD_ALL, EA_UNFOLD_ALL, EA_FIND_FILES, EA_FILE_RESULTS,
    EA_QUICK_OPEN, EA_LAST_USED, EA_LAST_USED_REVERSE, EA_PREV_DOCUMENT, EA_NEXT_DOCUMENT, EA_DOCUMENTS,
    EA_SCROLLBAR_MARKS, EA_MINIMAP, EA_SET_BOOKMARK, EA_CLEAR_BOOKMARKS, EA_PREV_BOOKMARK, EA_NEXT_BOOKMARK,
    EA_ICON_BORDER, EA_PREV_MODIFIED, EA_NEXT_MODIFIED, EA_SIDEBARS, EA_PASTE_SELECTION, EA_OVERWRITE,
    EA_FIND_SELECTED, EA_FIND_SELECTED_BACK, EA_SELECT_BRACKET, EA_NEXT_TAB, EA_PREV_TAB, EA_DELETE_LINES,
    EA_CONTEXT_MENU, EA_LSP_METHOD = 256, EA_TAB_NUMBER = 512,
    EA_SUBMENU = 1000,       /* + the submenu: it opens */
    EA_BOOKMARK = 2000       /* + the bookmark's index: the Bookmarks menu's list of them */
};
enum editor_origin { EDITOR_MENU, EDITOR_KEY, EDITOR_HELD_CTRL };
static int editor_dispatch(enum editor_action action, int space, enum editor_origin origin);

static void language_changed(struct doc *d);
static void language_closed(struct doc *d);
static void language_saved(struct doc *d);
static void language_opened(struct doc *d);
static void language_tick(void);
static int language_active(void);
static void language_done(void);
static void language_hover_at(struct doc *d, size_t at);
static void language_hover_cancel(void);
static int ask_quit(void);
static void filesearch_menu(void);
/* edit-scrollbar.inc, edit-documents.inc, edit-quickopen.inc */
struct tab;
static void marks_moved(struct doc *d, size_t at, size_t removed, size_t inserted);
static void marks_free(struct doc *d);
static void lines_loaded(struct doc *d);
static void lines_saved(struct doc *d);
static void save_cleanups(struct doc *d);
static int bookmarked(struct doc *d, size_t line);
static void bookmark_set(struct doc *d, size_t line, int on);
static void bookmark_toggle(struct tab *t);
static void bookmark_step(int s, struct tab *t, int dir);
static uint32_t line_marker(struct doc *d, size_t line);
static int scroll_cols(int s, const struct tab *t);
static void draw_scrollbar(int s, struct tab *t);
static int scroll_pointer(int id, const struct pointer_event *e);
static int scroll_dragging(const struct pointer_event *e);
static void scroll_drag_end(void);
static void scroll_hover(int id, const struct pointer_event *e);
static void preview_draw(void);
static void preview_hide(void);
static void docs_draw(void);
static void docs_forget(struct doc *d);
static int docs_pointer(int id, const struct pointer_event *e);
static void docs_wheel(int steps);
static void docs_step(int dir);
static void switcher_draw(void);
static int switcher_pointer(int id, const struct pointer_event *e);
static int switcher_open(void);
static void quick_open(void);
static int auto_brackets(int s, struct tab *t, const char *text, size_t len, int *closing);
static void auto_bracket_close(struct tab *t, int closing);
static void auto_bracket_backspace(struct tab *t);

/* A KTextEditor::Message: posted to a document, shown in each of its views,
 * above the text until one of its actions (or Close) is chosen, or at the
 * bottom of the view until it hides itself. */
enum { NOTE_INFO, NOTE_WARNING, NOTE_ERROR, NOTE_POSITIVE };
enum { MSG_RELOAD = 1, MSG_AUTO_RELOAD, MSG_IGNORE, MSG_CLOSE_FILE, MSG_SAVE_AS, MSG_RAISE_LIMIT, MSG_CLOSE,
       MSG_TRY_AGAIN, MSG_REOPEN_ENCODING, MSG_READ_WRITE };
struct note {
    char text[768];
    int kind, above;
    double until;            /* when it hides itself; 0: when an action is chosen */
    int actions[4], nactions;
};

/* Line starts that move with the text as KTextEditor's marks move with their
 * lines (edit-scrollbar.inc), each with its flags; in order, one a line. */
struct anchors {
    size_t *at;
    unsigned char *flag;
    size_t n, size;
};

/* The program's own about a document. */
struct docui {
    struct anchors bookmarks; /* the marks of type 1 (markType01, Bookmark) */
    struct anchors lines;     /* the line modification system: LINE_MODIFIED, LINE_SAVED */
    struct anchors saved_lines; /* those flags at the last save or load, for undo back to it */
    int lines_restore;        /* undo or redo reached the saved state: saved_lines apply */
    size_t restore_done;      /* the undo position that reached it */
    int autobrace;            /* m_currentAutobraceRange is set: [ab_start, ab_end) */
    size_t ab_start, ab_end;
    int ab_char;              /* m_currentAutobraceClosingChar, or 0 */
    unsigned long version;    /* changed with each edit (the mini-map's cache) */
    unsigned long hl_gen, bm_gen;
    int shade_idx;
    long edited, raised;      /* when last edited, when last shown or created */
    char base[64];           /* KTextEditor's m_docName */
    int number;              /* m_docNameNumber */
    struct note notes[MAX_NOTES];
    int nnotes;
    int check;               /* inotify saw its name: look at the file */
    size_t limit;            /* the line length limit it was read with */
    size_t longest;
    size_t *hl;              /* Find All's or Replace All's ranges, pairs */
    size_t nhl;
    int hl_replace;
    int scope_valid;         /* power search's original selection, not its match */
    size_t scope_lo, scope_hi;
    int reopen_encoding;    /* 0: detect, else ENC_* + 1 */
    struct project *project;
};

/* A view of a document in a space (a KTextEditor::View in a view space). */
struct tab {
    struct doc *doc;
    size_t cursor, anchor;   /* anchor == cursor: no selection */
    size_t top;              /* the start of the first line shown, */
    int sub;                 /* and its first visual row shown */
    int left;                /* columns scrolled, without dynamic wrap */
    int goal;                /* Up's and Down's column (m_preservedX); -1: the cursor's */
    int numbers, wrap;       /* Show Line Numbers, Dynamic Word Wrap: on by default */
    int icons;               /* Show Icon Border: off by default */
    int scrollbar, minimap, marks; /* Show Scrollbars, Show Scrollbar Mini-Map, Show Scrollbar Marks */
    int font_px;             /* 0: system cell renderer, else independent content size */
    struct edit_multicursor *mc;
    struct edit_folding *folding;
    long used;               /* when last shown: the most recent comes next when one closes */
};

#include "edit-folding.inc"

/* A view space owns its tabs; the splitter tree owns its geometry. */
struct space {
    struct tab *tabs;
    int ntabs, size, cur;    /* cur -1: none (the welcome view) */
};

static struct doc **docs;
static int ndocs;
static struct space spaces[MAX_SPACES];
static int nspaces = 1, active;
static struct edit_layout view_layout;
static struct edit_split *split_drag;
static struct edit_rect split_drag_area;
static int sidebar_width = SIDE_DEFAULT, sidebar_drag;
static struct content_font *editor_font;
static long use_clock;
static int quitting;
static int ui_dirty = 1;

static struct paint_cache {
    const struct doc *doc;
    const struct syntax *syntax;
    int lang;
    unsigned long version;
    uint64_t syntax_epoch;
    size_t base, len;
    int light;
    uint32_t normal_fg;
    uint32_t *colour;
    uint8_t *styles;
    size_t cap;
} paint_cache[MAX_SPACES];

static struct {
    const struct doc *doc;
    const struct syntax *syntax;
    int lang;
    unsigned long version;
    uint64_t syntax_epoch;
    size_t cursor;
    int overwrite, light;
    int found;
    size_t a, b;
} bracket_cache;

static void invalidate_syntax_caches(const struct doc *d)
{
    for (int s = 0; s < MAX_SPACES; s++) {
        if (!d || paint_cache[s].doc == d) paint_cache[s].doc = NULL;
    }
    if (!d || bracket_cache.doc == d) bracket_cache.doc = NULL;
}

/* The sidebar: the Documents and Projects tool views, one shown at a time
 * (Kate's left sidebar), the one last shown first. At the first start (no
 * session to restore) Kate shows its default tool view, the Documents list
 * at the left of the editing area (the handbook's Quick Start); a session
 * keeps whether the sidebar is shown (Kate-MDI-ToolView-*-Visible). */
enum { SIDE_DOCUMENTS, SIDE_PROJECTS };
static int sidebar = 1, tree_focus, tree_sel, tree_top;
static int side_view = SIDE_DOCUMENTS;
static struct project *project;

/* What a new view shows at its sides (KTextEditor's defaults,
 * src/utils/kateconfig.cpp): Show Scrollbars AlwaysOn, Scroll Bar MiniMap
 * on, Scroll Bar Marks off, Icon Bar off. */
static int view_scrollbar_default = 1, view_minimap_default = 1, view_marks_default = 0, view_icons_default = 0;

/* The drag of the pointer's left button over the text. */
enum { DRAG_NONE, DRAG_CHARS, DRAG_WORDS, DRAG_LINES };
static struct {
    int mode, space;
    size_t start, end;       /* the word or line first selected */
    int y;                   /* the last pointer row, for scrolling past the edges */
} drag;
static int primary_pending;  /* a keyboard selection, for the primary selection when it ends */
static double primary_since;

/* A short notice of the input method's mode (as term's). */
static char toast[128];
static double toast_until;
static int toast_shown;      /* the toast was drawn: it must be drawn again when it ends */

static int ino = -1;         /* inotify */

static struct tab *tab_of(int s)
{
    struct space *sp = &spaces[s];
    return sp->cur >= 0 && sp->cur < sp->ntabs ? &sp->tabs[sp->cur] : NULL;
}

static struct tab *cur_tab(void)
{
    return tab_of(active);
}

static struct docui *ui_of(struct doc *d)
{
    return d->ui;
}

static double now(void)
{
    return uptime();
}

static size_t min_z(size_t a, size_t b)
{
    return a < b ? a : b;
}

static size_t max_z(size_t a, size_t b)
{
    return a > b ? a : b;
}

/* a with amount/255 of b over it (KColorUtils::mix, an alpha blend). */
static uint32_t colour_mix(uint32_t a, uint32_t b, int amount)
{
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        int x = (int)(a >> shift & 0xFF), y = (int)(b >> shift & 0xFF);
        out |= (uint32_t)((x * (255 - amount) + y * amount + 127) / 255) << shift;
    }
    return out;
}

static uint32_t edit_tint(enum theme_role role, uint32_t legacy, int amount)
{
    return theme_is_light() ? colour_mix(C_BG, theme_rgb(role, legacy), amount) : legacy;
}

static uint32_t note_bg(int kind)
{
    switch (kind) {
    case NOTE_WARNING: return edit_tint(THEME_WARNING, 0x4D3A1F, 34);
    case NOTE_ERROR: return edit_tint(THEME_ERROR, 0x4D1F24, 34);
    case NOTE_POSITIVE: return edit_tint(THEME_SUCCESS, 0x1F4D33, 34);
    default: return edit_tint(THEME_ACCENT, 0x1D3E52, 34);
    }
}

static int has_sel(const struct tab *t)
{
    return t->anchor != t->cursor;
}

static void sel_range(const struct tab *t, size_t *a, size_t *b)
{
    *a = min_z(t->anchor, t->cursor);
    *b = max_z(t->anchor, t->cursor);
}

static size_t line_of(const struct doc *d, size_t at)
{
    return buffer_line_of(&d->buf, at);
}

static size_t line_start(const struct doc *d, size_t line)
{
    return buffer_line_start(&d->buf, line);
}

static size_t line_end(const struct doc *d, size_t line)
{
    return buffer_line_start(&d->buf, line) + buffer_line_length(&d->buf, line);
}

static size_t doc_len(const struct doc *d)
{
    return buffer_length(&d->buf);
}

static int byte_at(const struct doc *d, size_t at)
{
    return buffer_byte(&d->buf, at);
}

/* The key as typed: Ctrl with a letter as the letter, told apart from
 * Backspace, Tab and Enter (which give the same control characters). */
static int real_key(int key, int mods)
{
    if (!(mods & KEYS_CTRL)) {
        return key;
    }
    if (key == '\b' || key == '\t' || key == '\n') {
        char name[64];
        if (keys_last_name(name, sizeof name) == 0) {
            const char *k = strrchr(name, '+');
            k = k ? k + 1 : name;
            if (strlen(k) == 1 && isalpha((unsigned char)k[0])) {
                return tolower((unsigned char)k[0]);
            }
        }
        return key;
    }
    if (key >= 1 && key <= 26 && key != '\b' && key != '\t' && key != '\n') {
        return 'a' + key - 1;
    }
    return key;
}

/* F1: edit's own keys (ui_help adds every program's). */
static const struct ui_help_line edit_help[] = {
    { "Ctrl+N, Ctrl+O, Ctrl+S", N_("New, open, save") },
    { "Ctrl+Shift+S, Ctrl+L", N_("Save as; save all") },
    { "F5", N_("Reload the document") },
    { "Ctrl+W", N_("Close the document (asks about changes)") },
    { "Ctrl+Shift+A", N_("Deselect") },
    { "Ctrl+R, Ctrl+Shift+F", N_("Replace; find in files") },
    { "Ctrl+H, Ctrl+Shift+H", N_("Find the selection forwards, backwards") },
    { "Ctrl+G, Ctrl+6, Ctrl+Shift+6", N_("Go to a line; matching bracket, select to it") },
    { "Ctrl+D, Ctrl+Shift+D, Ctrl+/", N_("Comment, uncomment, toggle comment") },
    { "Ctrl+I, Ctrl+Shift+I, Ctrl+K", N_("Indent, unindent; delete the line") },
    { "Ctrl+B, Alt+PgUp, Alt+PgDn, F6", N_("Toggle, previous, next bookmark; icon border") },
    { "Ctrl+Shift+[, Ctrl+Shift+]", N_("Fold, unfold the top level") },
    { "Ctrl+Shift+B, Ctrl+Alt+Up/Down, Shift+Alt+I", N_("Block selection; carets above/below, at line ends") },
    { "Alt+J, Ctrl+Alt+Shift+J, Alt+K", N_("Add next, all, skip occurrence") },
    { "Ctrl+Shift+L, Ctrl+Shift+R, F8, Shift+F8", N_("Split vertical, close split, next/previous split") },
    { "Ctrl+Alt+O, Ctrl+Alt+Shift+F", N_("Quick Open; toggle sidebars") },
    { "Ctrl+PgDn, Ctrl+PgUp, Alt+Left/Right, Alt+1..0", N_("Next, previous, Nth tab") },
    { "Ctrl+Tab, Alt+Up, Alt+Down", N_("Documents list; previous, next document") },
    { "Ctrl+=, Ctrl+-, Ctrl+0", N_("Zoom in, out, to 100%") },
    { "Ctrl+., F12, Shift+F12, Ctrl+F2", N_("Code actions; definition, declaration; rename symbol") },
    { "Ctrl+Alt+Space, Ctrl+Alt+K", N_("Code completion; Language Server menu") },
    { "Shift+F10", N_("The Edit menu") },
    { "Alt+F", N_("The File menu; the other menus by their letters") },
    { NULL, NULL },
};

/* What a key as real_key gives it means in every program (key_action):
 * Ctrl with a letter back to its control character, as keys.c gives it.
 * Ctrl+H, Ctrl+I and Ctrl+J share Backspace's, Tab's and Enter's codes;
 * real_key told them apart, so they stay edit's own letters (Ctrl+I
 * indents, as Kate's), never the table's Ctrl+Tab. */
static int key_meaning(int key, int mods)
{
    if ((mods & KEYS_CTRL) && key >= 'a' && key <= 'z') {
        if (key == 'h' || key == 'i' || key == 'j') {
            return ACT_NONE;
        }
        key &= 0x1F;
    }
    return key_action(key, mods);
}

/* A quit asked for by Ctrl+Q, Alt+F4 or the window's close (K_CLOSE), read in
 * any question or list too: that question is cancelled, and the quit question
 * is asked again by handle_quit_request, so no close ends edit unasked. K_CLOSE
 * is kept at once (key_close_kept), so a second close within 3 s cannot force
 * the window shut. 1 when the key asked to quit. */
static int quit_requested;
static int quit_key(int key, int mods)
{
    if (key_meaning(key, mods) != ACT_QUIT) {
        return 0;
    }
    if (key == K_CLOSE) {
        key_close_kept();
    }
    quit_requested = 1;
    return 1;
}

/* The one place the quit question is asked: again after each close that
 * cancelled it, so the program never ends without the question. */
static void handle_quit_request(void)
{
    while (quit_requested) {
        quit_requested = 0;
        if (ask_quit()) {
            quitting = 1;
            return;
        }
    }
}

/* Modal quit requests still pass through the editor's unsaved-work question. */
static int edit_modal_result(int result)
{
    if (result != UI_FORM_QUIT) return result;
    quit_requested = 1;
    return 0;
}

static int edit_menu(int col, int row, const char *const *items)
{
    int chosen = ui_menu(col, row, items);
    return chosen == UI_MENU_QUIT ? (edit_modal_result(chosen), -1) : chosen;
}

/* A note for d's views. */
__attribute__((format(printf, 5, 6)))
static struct note *post(struct doc *d, int kind, int above, double seconds, const char *fmt, ...)
{
    struct docui *u = ui_of(d);
    if (u->nnotes == MAX_NOTES) {
        memmove(&u->notes[0], &u->notes[1], (MAX_NOTES - 1) * sizeof u->notes[0]);
        u->nnotes--;
    }
    struct note *n = &u->notes[u->nnotes++];
    memset(n, 0, sizeof *n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(n->text, sizeof n->text, fmt, ap);
    va_end(ap);
    n->kind = kind;
    n->above = above;
    n->until = seconds > 0 ? now() + seconds : 0;
    ui_dirty = 1;
    return n;
}

static void drop_note(struct doc *d, int i)
{
    struct docui *u = ui_of(d);
    memmove(&u->notes[i], &u->notes[i + 1], (size_t)(u->nnotes - i - 1) * sizeof u->notes[0]);
    u->nnotes--;
}

/* Notes with an action among them (the prompt for a file changed on disk). */
static void drop_notes_with(struct doc *d, int action)
{
    struct docui *u = ui_of(d);
    for (int i = u->nnotes - 1; i >= 0; i--) {
        for (int k = 0; k < u->notes[i].nactions; k++) {
            if (u->notes[i].actions[k] == action) {
                drop_note(d, i);
                break;
            }
        }
    }
}

/* Note action mnemonics for messages drawn in the active view. */
static const char *const note_labels[] = {
    [MSG_RELOAD] = N_("&Reload"),
    [MSG_AUTO_RELOAD] = N_("Enable Auto Reload"),
    [MSG_IGNORE] = N_("&Ignore"),
    [MSG_CLOSE_FILE] = N_("&Close File"),
    [MSG_SAVE_AS] = N_("&Save As..."),
    [MSG_RAISE_LIMIT] = N_("Temporarily raise limit and reload file"),
    [MSG_CLOSE] = N_("&Close"),
    [MSG_TRY_AGAIN] = N_("Try Again"),
    [MSG_REOPEN_ENCODING] = N_("Reopen with &Encoding..."),
    [MSG_READ_WRITE] = N_("Enable Read-&Write Mode"),
};

/* KTextEditor's documentName: the file's name (with the folders that tell
 * it from another of the same name), or "Untitled", with the first line of
 * its text if it has one, and " (2)" and on for the same name again. */
static void doc_name(struct doc *d, char *out, size_t size)
{
    struct docui *u = ui_of(d);
    if (!d->path[0]) {
        if (u->base[0]) {
            snprintf(out, size, _("Untitled (%s)"), u->base);
        } else {
            snprintf(out, size, "%s", _("Untitled"));
        }
    } else {
        const char *base = strrchr(d->path, '/') + 1;
        /* The shortest end of the folder that the others of this name lack. */
        char prefix[PATH_MAX] = "";
        int same = 0;
        for (int i = 0; i < ndocs; i++) {
            if (docs[i] != d && docs[i]->path[0] && strcmp(strrchr(docs[i]->path, '/') + 1, base) == 0) {
                same = 1;
            }
        }
        if (same) {
            size_t dir_len = (size_t)(base - 1 - d->path);
            for (size_t k = dir_len; k > 0; k--) {
                if (k != dir_len && d->path[k - 1] != '/') {
                    continue;
                }
                const char *tail = d->path + (k == dir_len ? dir_len : k);
                int unique = 1;
                for (int i = 0; i < ndocs && unique; i++) {
                    const char *o = docs[i]->path;
                    if (docs[i] == d || !o[0] || strcmp(strrchr(o, '/') + 1, base) != 0) {
                        continue;
                    }
                    size_t ol = strlen(o), tl = strlen(tail);
                    unique = !(ol >= tl && strcmp(o + ol - tl, tail) == 0 &&
                               (ol == tl || o[ol - tl - 1] == '/'));
                }
                if (unique && k != dir_len) {
                    snprintf(prefix, sizeof prefix, "%.*s", (int)(dir_len - k), d->path + k);
                    break;
                }
            }
        }
        if (prefix[0]) {
            snprintf(out, size, "%s - %s", base, prefix);
        } else {
            snprintf(out, size, "%s", base);
        }
        return;
    }
    if (u->number > 0) {
        size_t n = strlen(out);
        snprintf(out + n, size - n, " (%d)", u->number + 1);
    }
}

/* updateDocName for a document without a file: its first line, without
 * the characters Windows and XML do not allow in names, spaces made one,
 * 32 characters of it. */
static void update_name(struct doc *d)
{
    struct docui *u = ui_of(d);
    char base[64] = "";
    if (!d->path[0]) {
        size_t len = min_z(buffer_line_length(&d->buf, 0), 400), o = 0, chars = 0;
        char line[401];
        buffer_copy(&d->buf, 0, len, line);
        line[len] = '\0';
        int space = 1;
        for (size_t i = 0; i < len && chars < 32 && o + 4 < sizeof base;) {
            size_t k;
            text_decode(line + i, len - i, &k);
            char c = line[i];
            if (k == 1 && strchr("<>[]{}:\"/\\|?*#", c)) {
                i++;
                continue;
            }
            if (k == 1 && (c == ' ' || c == '\t')) {
                if (!space) {
                    base[o++] = ' ';
                    chars++;
                }
                space = 1;
                i++;
                continue;
            }
            memcpy(base + o, line + i, k);
            o += k;
            i += k;
            chars++;
            space = 0;
        }
        while (o > 0 && base[o - 1] == ' ') {
            o--;
        }
        base[o] = '\0';
    }
    if (strcmp(base, u->base) == 0 && (d->path[0] || u->number >= 0)) {
        return;
    }
    snprintf(u->base, sizeof u->base, "%s", base);
    int count = -1;
    for (int i = 0; i < ndocs; i++) {
        struct docui *o = ui_of(docs[i]);
        if (docs[i] != d && !docs[i]->path[0] == !d->path[0] && strcmp(o->base, u->base) == 0 && o->number > count) {
            count = o->number;
        }
    }
    u->number = d->path[0] ? 0 : count + 1;
}

/* A position after an edit of [at, at + removed) into inserted bytes. A
 * cursor moves on with text put where it is (Kate::TextCursor MoveOnInsert),
 * the ends of a selection and the top of a view stay. */
static size_t moved_pos(size_t p, size_t at, size_t removed, size_t inserted, int move_on_insert)
{
    if (p < at || (p == at && !(move_on_insert && removed == 0))) {
        return p;
    }
    if (p < at + removed) {
        return at;
    }
    return p - removed + inserted;
}

static void moved(struct doc *d, size_t at, size_t removed, size_t inserted)
{
    for (int s = 0; s < nspaces; s++) {
        for (int i = 0; i < spaces[s].ntabs; i++) {
            struct tab *t = &spaces[s].tabs[i];
            if (t->doc != d) {
                continue;
            }
            mc_moved(t, at, removed, inserted);
            fold_moved(t, at, removed, inserted);
            int sel = has_sel(t);
            t->cursor = moved_pos(t->cursor, at, removed, inserted, 1);
            t->anchor = sel ? moved_pos(t->anchor, at, removed, inserted, 0) : t->cursor;
            t->top = moved_pos(t->top, at, removed, inserted, 0);
            t->top = line_start(d, line_of(d, t->top));
        }
    }
    struct docui *u = ui_of(d);
    marks_moved(d, at, removed, inserted);
    if (u->scope_valid) {
        u->scope_lo = moved_pos(u->scope_lo, at, removed, inserted, 0);
        u->scope_hi = moved_pos(u->scope_hi, at, removed, inserted, 1);
    }
    if (u->nhl) {
        free(u->hl); /* the highlights of Find All are of the text before */
        u->hl = NULL;
        u->nhl = 0;
        u->hl_gen++;
    }
    language_changed(d);
}

static struct doc *new_doc(void)
{
    struct doc *d = calloc(1, sizeof *d);
    struct docui *u = calloc(1, sizeof *u);
    struct doc **more = realloc(docs, (size_t)(ndocs + 1) * sizeof *more);
    if (!d || !u || !more || doc_init(d) < 0) {
        free(d);
        free(u);
        if (more) {
            docs = more;
        }
        return NULL;
    }
    docs = more;
    d->ui = u;
    d->moved = moved;
    u->number = -1;
    u->limit = LINE_LIMIT;
    u->raised = ++use_clock;
    docs[ndocs++] = d;
    update_name(d);
    return d;
}

static void unwatch(struct doc *d);

static void free_doc(struct doc *d)
{
    invalidate_syntax_caches(d);
    language_closed(d);
    for (int s = 0; s < nspaces; s++) {
        for (int i = 0; i < spaces[s].ntabs; i++) if (spaces[s].tabs[i].doc == d) {
            mc_free(&spaces[s].tabs[i]);
            fold_release(&spaces[s].tabs[i]);
        }
    }
    for (int i = 0; i < ndocs; i++) {
        if (docs[i] == d) {
            memmove(&docs[i], &docs[i + 1], (size_t)(ndocs - i - 1) * sizeof *docs);
            ndocs--;
            break;
        }
    }
    unwatch(d);
    struct docui *u = ui_of(d);
    free(u->hl);
    marks_free(d);
    docs_forget(d);
    free(u);
    doc_free(d);
    free(d);
}

/* The tab of d in space s, or -1. */
static int tab_index(int s, const struct doc *d)
{
    for (int i = 0; i < spaces[s].ntabs; i++) {
        if (spaces[s].tabs[i].doc == d) {
            return i;
        }
    }
    return -1;
}

static void show_tab(int s, int i)
{
    spaces[s].cur = i;
    if (i >= 0) {
        spaces[s].tabs[i].used = ++use_clock;
        ui_of(spaces[s].tabs[i].doc)->raised = use_clock; /* the switcher's last used */
    }
}

/* d shown in space s: its tab there, a new one at the end if it has none
 * (Kate's default: "Open new tabs to the right of the current tab" is off).
 * A new view of a document another view shows starts at its cursor. */
static struct tab *show_doc(int s, struct doc *d)
{
    struct space *sp = &spaces[s];
    int i = tab_index(s, d);
    if (i < 0) {
        if (sp->ntabs == sp->size) {
            int size = sp->size ? sp->size * 2 : 8;
            struct tab *tabs = realloc(sp->tabs, (size_t)size * sizeof *tabs);
            if (!tabs) {
                return tab_of(s);
            }
            sp->tabs = tabs;
            sp->size = size;
        }
        i = sp->ntabs++;
        struct tab *t = &sp->tabs[i];
        *t = (struct tab){ .doc = d, .goal = -1, .numbers = 1, .wrap = 1, .scrollbar = view_scrollbar_default,
                           .minimap = view_minimap_default, .marks = view_marks_default, .icons = view_icons_default };
        for (int o = 0; o < nspaces; o++) {
            int k = o == s ? -1 : tab_index(o, d);
            if (k >= 0) {
                t->cursor = t->anchor = spaces[o].tabs[k].cursor;
                break;
            }
        }
    }
    show_tab(s, i);
    return &sp->tabs[i];
}

/* The tab taken out of its space; the most recently used one shown. */
static void drop_tab(int s, int i)
{
    struct space *sp = &spaces[s];
    mc_free(&sp->tabs[i]);
    fold_release(&sp->tabs[i]);
    memmove(&sp->tabs[i], &sp->tabs[i + 1], (size_t)(sp->ntabs - i - 1) * sizeof *sp->tabs);
    sp->ntabs--;
    int best = -1;
    for (int k = 0; k < sp->ntabs; k++) {
        if (best < 0 || sp->tabs[k].used > sp->tabs[best].used) {
            best = k;
        }
    }
    show_tab(s, best);
}

static int doc_in_spaces(const struct doc *d)
{
    int n = 0;
    for (int s = 0; s < nspaces; s++) {
        n += tab_index(s, d) >= 0;
    }
    return n;
}

/* Space s taken away: its documents go to the active one (Kate's
 * removeViewSpace), its width to its neighbour. */
static void drop_space(int s)
{
    if (nspaces == 1) return;
    if (edit_layout_remove(&view_layout, s) < 0) {
        say("edit: cannot remove view %d from splitter tree", s);
        abort();
    }
    int to = s == active ? (s > 0 ? s - 1 : 1) : active;
    for (int i = 0; i < spaces[s].ntabs; i++) {
        if (tab_index(to, spaces[s].tabs[i].doc) < 0) {
            int keep = spaces[to].cur;
            show_doc(to, spaces[s].tabs[i].doc);
            spaces[to].cur = keep;
        }
    }
    split_drag = NULL;
    for (int i = 0; i < spaces[s].ntabs; i++) {
        mc_free(&spaces[s].tabs[i]);
        fold_release(&spaces[s].tabs[i]);
    }
    free(spaces[s].tabs);
    memmove(&spaces[s], &spaces[s + 1], (size_t)(nspaces - s - 1) * sizeof spaces[0]);
    nspaces--;
    memset(&spaces[nspaces], 0, sizeof spaces[0]);
    if (to > s) {
        to--;
    }
    active = to;
    if (spaces[active].cur < 0 && spaces[active].ntabs > 0) {
        show_tab(active, 0);
    }
}

/*
 * Where things are: row 0 is the top bar, row 1 the tab bars, the last row
 * the status bars; between them each space has its notes, its text, and
 * (the active one) the search or go-to bar.
 */
enum { BAR_NONE, BAR_FIND, BAR_POWER, BAR_GOTO };
static int bar_kind;

static int text_x0(void)
{
    return sidebar ? SIDE_W + 1 : 0;
}

static struct edit_rect editor_area(void)
{
    int x = text_x0();
    return (struct edit_rect){ x, 2, screen_cols() - x, screen_rows() - 2 };
}

static struct edit_rect space_rect(int s)
{
    struct edit_rect r;
    if (!edit_layout_rect(&view_layout, s, editor_area(), &r)) {
        say("edit: view %d missing from splitter tree", s);
        abort();
    }
    return r;
}

/* Space s's columns. */
static void space_cols(int s, int *x, int *w)
{
    struct edit_rect r = space_rect(s);
    *x = r.x;
    *w = r.w;
}

static int bar_rows(int s)
{
    return s != active ? 0 : bar_kind == BAR_POWER ? 2 : bar_kind ? 1 : 0;
}

static int note_rows_of(const struct note *n, int w);

/* The rows of the notes above space s's text. */
static int notes_above(int s)
{
    struct tab *t = tab_of(s);
    int x, w, rows = 0;
    if (!t) {
        return 0;
    }
    space_cols(s, &x, &w);
    struct docui *u = ui_of(t->doc);
    for (int i = 0; i < u->nnotes; i++) {
        if (u->notes[i].above) {
            rows += note_rows_of(&u->notes[i], w);
        }
    }
    int max = (space_rect(s).h - 3) / 2;
    if (max < 0) max = 0;
    return rows < max ? rows : max;
}

static int content_metrics(int s, int *cw, int *ch, int *top)
{
    screen_cells(cw, ch, top);
    struct tab *t = tab_of(s);
    if (!t || !t->font_px) return 0;
    if (!editor_font) editor_font = content_font_new(NULL, t->font_px);
    if (!editor_font || content_font_set_size_px(editor_font, t->font_px) < 0) return 0;
    content_font_metrics(editor_font, cw, ch, NULL);
    return *cw > 0 && *ch > 0;
}

/* UI rows stay in system cells; the document gets its own font metrics. */
static int text_first_row(int s)
{
    return space_rect(s).y + 1 + notes_above(s);
}

static int text_end_row(int s)
{
    struct edit_rect r = space_rect(s);
    return r.y + r.h - 1 - bar_rows(s);
}

/* Space s's text rows: from base-cell row *y, *h visual document lines. */
static void text_rows(int s, int *y, int *h)
{
    *y = text_first_row(s);
    *h = text_end_row(s) - *y;
    int base_w, base_h, top, cw, ch;
    screen_cells(&base_w, &base_h, &top);
    if (content_metrics(s, &cw, &ch, &top)) *h = *h * base_h / ch;
    if (*h < 1) {
        *h = 1;
    }
}

static int digits(size_t n)
{
    int k = 1;
    while (n >= 10) {
        n /= 10;
        k++;
    }
    return k;
}

/* The border at the left of the text (KateIconBorder::paintBorder): the
 * icon border when shown (ICON_COLS), a column for the folding markers (in
 * Kate they follow the modification markers; here they keep the column they
 * had before it), the line numbers, then the line modification markers (Line
 * Modification, for a document with a file) right after the numbers, in the
 * column that is the space before the text. */
static int gutter(const struct tab *t)
{
    int icons = t->icons ? ICON_COLS : 0;
    if (t->numbers) return icons + (digits(t->doc->buf.lines) > 2 ? digits(t->doc->buf.lines) : 2) + 2;
    return icons + 1 + (LINE_MODIFICATION && t->doc->path[0]);
}

static int text_width(int s, const struct tab *t)
{
    int x, w;
    space_cols(s, &x, &w);
    w -= scroll_cols(s, t); /* the scrollbar's or the mini-map's columns at the right */
    int base_w, base_h, top, cw, ch;
    screen_cells(&base_w, &base_h, &top);
    if (content_metrics(s, &cw, &ch, &top)) w = w * base_w / cw;
    int tw = w - gutter(t);
    return tw > 2 ? tw : 2;
}

/* The cells of character cp at column x of a row. */
static int cells_at(uint32_t cp, int x)
{
    if (cp == '\t') {
        return TAB_WIDTH - x % TAB_WIDTH;
    }
    if (cp < 0x20 || cp == 0x7F) {
        return 1;
    }
    return screen_char_cells(cp);
}

/* The character cluster at at (a character and its combining marks, not
 * past end), its cells at column x, and where the next one starts. */
static size_t cluster(const struct doc *d, size_t at, size_t end, int x, int *cells, uint32_t *first)
{
    size_t next = buffer_next_cluster(&d->buf, at), n;
    next = next > end ? end : next;
    *cells = 0;
    *first = buffer_char(&d->buf, at, &n);
    for (size_t p = at; p < next;) {
        uint32_t cp = buffer_char(&d->buf, p, &n);
        *cells += cells_at(cp, x + *cells);
        p += n ? n : 1;
    }
    return next;
}

static int is_wide(uint32_t cp)
{
    return screen_char_cells(cp) == 2;
}

/* Line's visual rows in width cells: where each starts, how many there are
 * (at most max), and *shift, the cells continuation rows are indented by.
 * Without dynamic word wrap a line is one row. With it, as Kate's renderer
 * lays it out (QTextLayout, WrapAtWordBoundaryOrAnywhere): after spaces,
 * which stay at the end of their row, or around a wide (CJK) character, else
 * anywhere; continuation rows indented as the line is when that is at most
 * ALIGN_INDENT% of the width. */
static int layout(const struct tab *t, int width, size_t line, size_t *starts, int max, int *shift)
{
    const struct doc *d = t->doc;
    size_t ls = line_start(d, line), le = line_end(d, line);
    starts[0] = ls;
    *shift = 0;
    if (!t->wrap) {
        return 1;
    }
    int lead = 0;
    for (size_t p = ls; p < le; p++) {
        int c = byte_at(d, p);
        if (c != ' ' && c != '\t') {
            lead = p > ls;
            break;
        }
    }
    if (lead) {
        int x = 0;
        for (size_t p = ls; p < le && (byte_at(d, p) == ' ' || byte_at(d, p) == '\t'); p++) {
            x += cells_at((uint32_t)byte_at(d, p), x);
        }
        *shift = x * 100 <= width * ALIGN_INDENT ? x : 0;
    }
    int n = 1, x = 0, row_w = width;
    size_t brk = 0;
    for (size_t at = ls; at < le;) {
        int w;
        uint32_t cp;
        size_t next = cluster(d, at, le, x, &w, &cp);
        int space = cp == ' ' || cp == '\t', wide = is_wide(cp);
        if (wide && at > starts[n - 1]) {
            brk = at;
        }
        if (!space && x + w > row_w && x > 0) {
            if (n == max) {
                break;
            }
            size_t cut = brk > starts[n - 1] ? brk : at;
            starts[n++] = cut;
            row_w = width - *shift > 1 ? width - *shift : width;
            x = 0;
            for (size_t p = cut; p < at;) {
                int pw;
                uint32_t pc;
                p = cluster(d, p, le, x, &pw, &pc);
                x += pw;
            }
            brk = 0;
            continue;
        }
        x += w;
        if (space || wide) {
            brk = next;
        }
        at = next;
    }
    return n;
}

static size_t row_buf[MAX_ROWS];

static int row_of(const size_t *starts, int n, size_t at)
{
    int r = n - 1;
    while (r > 0 && starts[r] > at) {
        r--;
    }
    return r;
}

/* The cells from from to to on one row (x from 0). */
static int cells_between(const struct doc *d, size_t from, size_t to)
{
    int x = 0;
    for (size_t p = from; p < to;) {
        int w;
        uint32_t cp;
        p = cluster(d, p, to, x, &w, &cp);
        x += w;
    }
    return x;
}

/* Where at is shown: the visual row of its line, and its column. */
static void place_of(const struct tab *t, int width, size_t at, int *row, int *x)
{
    size_t line = line_of(t->doc, at);
    int shift, n = layout(t, width, line, row_buf, MAX_ROWS, &shift);
    *row = row_of(row_buf, n, at);
    *x = (*row > 0 ? shift : 0) + cells_between(t->doc, row_buf[*row], at);
}

/* The position on row r of line at column x: the character there (Up and
 * Down), or with boundary the place between characters nearest to x (a
 * click, x in cells counted to the nearest edge). A wrapped row ends before
 * its last character, which would be shown on the next row. */
static size_t at_column(const struct tab *t, int width, size_t line, int r, int x, int boundary)
{
    const struct doc *d = t->doc;
    int shift, n = layout(t, width, line, row_buf, MAX_ROWS, &shift);
    r = r < 0 ? 0 : r >= n ? n - 1 : r;
    size_t from = row_buf[r], end = r + 1 < n ? row_buf[r + 1] : line_end(d, line);
    int base = r > 0 ? shift : 0, cx = base;
    size_t last = from;
    for (size_t p = from; p < end;) {
        int w;
        uint32_t cp;
        size_t next = cluster(d, p, end, cx - base, &w, &cp);
        if (!boundary && x < cx + w) {
            return p;
        }
        if (boundary && x < cx + w) {
            return x - cx <= cx + w - x ? p : (next < end || r + 1 >= n ? next : p);
        }
        cx += w;
        last = p;
        p = next;
    }
    if (r + 1 < n) {
        return last > from ? last : from;
    }
    return end;
}

static int line_rows(const struct tab *t, int width, size_t line)
{
    int shift;
    return layout(t, width, line, row_buf, MAX_ROWS, &shift);
}

/* (line, row) moved by delta visual rows, within the text. */
static void move_rows(const struct tab *t, int width, size_t *line, int *row, long delta)
{
    size_t lines = t->doc->buf.lines;
    while (delta > 0) {
        int n = line_rows(t, width, *line);
        if (*row + delta < n) {
            *row += (int)delta;
            return;
        }
        size_t next = fold_next(t, *line);
        if (next >= lines) {
            *row = n - 1;
            return;
        }
        delta -= n - *row;
        *line = next;
        *row = 0;
    }
    while (delta < 0) {
        if (*row + delta >= 0) {
            *row += (int)delta;
            return;
        }
        if (*line == 0) {
            *row = 0;
            return;
        }
        delta += *row + 1;
        *line = fold_prev(t, *line);
        *row = line_rows(t, width, *line) - 1;
    }
}

/* Kate does not scroll past the end: the last row at the bottom at most. */
static void clamp_top(int s, struct tab *t)
{
    int y, h, width = text_width(s, t);
    text_rows(s, &y, &h);
    size_t line = fold_line(t, t->doc->buf.lines - 1), top = fold_line(t, line_of(t->doc, t->top));
    int row = line_rows(t, width, line) - 1;
    move_rows(t, width, &line, &row, -(h - 1));
    if (top > line || (top == line && t->sub > row)) {
        t->top = line_start(t->doc, line);
        t->sub = row;
    }
    int n = line_rows(t, width, line_of(t->doc, t->top));
    if (t->sub >= n) {
        t->sub = n - 1;
    }
    if (t->sub < 0) {
        t->sub = 0;
    }
}

/* The cursor in view: scrolled as little as needed, or with its line in
 * the middle (a jump: go to line, a search). */
static void show_cursor(int s, struct tab *t, int center)
{
    fold_reveal(t, line_of(t->doc, t->cursor));
    int y, h, width = text_width(s, t), row, x;
    text_rows(s, &y, &h);
    place_of(t, width, t->cursor, &row, &x);
    size_t cl = line_of(t->doc, t->cursor), tl = line_of(t->doc, t->top);
    int above = cl < tl || (cl == tl && row < t->sub);
    int below = 0;
    if (!above) {
        /* Rows from the top to the cursor, as far as the view goes. */
        size_t line = tl;
        int r = t->sub;
        long k = 0;
        while (k < h && (line < cl || (line == cl && r < row))) {
            size_t pl = line;
            int pr = r;
            move_rows(t, width, &line, &r, 1);
            if (line == pl && r == pr) {
                break;
            }
            k++;
        }
        below = k >= h;
    }
    if (above || below) {
        size_t line = cl;
        int r = row;
        move_rows(t, width, &line, &r, center ? -(h / 2) : above ? 0 : -(h - 1));
        t->top = line_start(t->doc, line);
        t->sub = r;
    }
    if (!t->wrap) {
        int tw = width;
        if (x < t->left) {
            t->left = center ? (x > tw / 2 ? x - tw / 2 : 0) : x;
        } else if (x >= t->left + tw) {
            t->left = center ? x - tw / 2 : x - tw + 1;
        }
    } else {
        t->left = 0;
    }
    clamp_top(s, t);
}

/*
 * The search bars and the go-to bar (KateSearchBar, KateGotoBar), at the
 * bottom of the active view. Their text fields are edited as line edits.
 */
struct field {
    char s[1024];
    struct ui_edit edit;
};

enum { FOCUS_VIEW, FOCUS_BAR };
/* What can have the focus in a bar, in its Tab order. */
enum { ITEM_FIND, ITEM_REPLACE, ITEM_MODE, ITEM_CASE, ITEM_SELECTION, ITEM_LINE,
       ITEM_NEXT, ITEM_PREV, ITEM_REPLACE_ONE, ITEM_REPLACE_ALL, ITEM_FIND_ALL, ITEM_GO, ITEM_POWER, ITEM_CLOSE };
enum { MATCH_NOTHING, MATCH_FOUND, MATCH_WRAPPED_TOP, MATCH_WRAPPED_BOTTOM, MATCH_MISMATCH, MATCH_INVALID };

static struct {
    int focus;               /* FOCUS_VIEW or FOCUS_BAR (on item) */
    int item;
    struct field find, replace, line;
    int inc_case;            /* the incremental bar's Match case: off by default */
    int mode, power_case, selection_only; /* the power bar's: plain text, case-sensitive */
    size_t inc_start;        /* where the incremental search started (m_incInitCursor) */
    int match;               /* MATCH_*: the status label and the field's colour */
    char error[160];         /* an invalid regular expression's reason */
    struct search s;
    char compiled[sizeof ((struct field *)0)->s];
    int counter;
    int last;                /* the kind of the bar last shown: F3 searches as it did */
} bar = { .power_case = 1, .last = BAR_FIND };

static const char *const mode_names[] = { N_("Plain text"), N_("Whole words"), N_("Escape sequences"), N_("Regular expression") };

/* Drawing. */
/* s clipped to the cells from x to max_x (base ui_cut) into out. */
static void clip_cells(char *out, size_t size, const char *s, int x, int max_x)
{
    size_t n = ui_cut(s, max_x - x, size - 1);
    memcpy(out, s, n);
    out[n] = '\0';
}

static void put_text(int col, int row, int max_col, const char *s, uint32_t fg, uint32_t bg)
{
    char buf[1024];
    clip_cells(buf, sizeof buf, s, col, max_col);
    screen_text(col, row, buf, fg, bg);
}

/* The bytes of s that fit in max, backed up so that no character is split:
 * the precision of a %.*s for text that may be UTF-8 (translated or a name). */
static int utf8_fit(const char *s, int max)
{
    int n = (int)strnlen(s, (size_t)max + 1);
    if (n <= max) {
        return n;
    }
    n = max;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) {
        n--;
    }
    return n;
}

static int tab_label(const struct tab *t, char *out, size_t size)
{
    char name[256];
    doc_name(t->doc, name, sizeof name);
    snprintf(out, size, " %s%s ", doc_modified(t->doc) ? "*" : "", name);
    return ui_cells(out);
}

static void draw_tabbar(int s)
{
    int x0, w;
    space_cols(s, &x0, &w);
    struct space *sp = &spaces[s];
    int row = space_rect(s).y;
    screen_fill(x0, row, w, 1, C_WINDOW);
    ui_hit(x0, row, w, 1, HIT_TABBAR + s);
    /* From the first tab that leaves the current one in view. */
    int first = 0;
    if (sp->cur >= 0) {
        int used = 0;
        for (int i = sp->cur; i >= 0; i--) {
            char label[300];
            used += tab_label(&sp->tabs[i], label, sizeof label) + 2;
            if (used > w) {
                break;
            }
            first = i;
        }
    }
    int x = x0;
    for (int i = first; i < sp->ntabs && x < x0 + w; i++) {
        char label[300];
        int n = tab_label(&sp->tabs[i], label, sizeof label);
        int on = i == sp->cur;
        uint32_t bg = on ? (s == active ? C_BG : C_BORDER) : C_WINDOW, fg = on ? C_WTEXT : C_DIM;
        int end = x + n + 2 < x0 + w ? x + n + 2 : x0 + w;
        screen_fill(x, row, end - x, 1, bg);
        put_text(x, row, end, label, fg, bg);
        ui_hit(x, row, end - x, 1, HIT_TAB + s * 1000 + i);
        if (x + n + 1 < x0 + w) {
            screen_text(x + n, row, "x", on ? C_WTEXT : C_DIM, bg); /* its close button */
            ui_hit(x + n, row, 1, 1, HIT_CLOSE + s * 1000 + i);
        }
        x = end;
    }
}

/* A note's rows at width w: its words, then its buttons. With draw, it is
 * drawn from (x, y), its buttons clickable as id + k. */
static int note_layout(const struct note *n, int x, int y, int w, int draw, int id)
{
    uint32_t bg = draw ? note_bg(n->kind) : 0;
    int col = 1, row = 0;
    if (draw) {
        screen_fill(x, y, w, 1, bg);
    }
    /* The text, word by word ("<br />" as a line break, as Kate's rich text). */
    char text[800];
    size_t o = 0;
    for (const char *p = n->text; *p && o + 2 < sizeof text; p++) {
        if (strncmp(p, "<br />", 6) == 0 || strncmp(p, "<br/>", 5) == 0) {
            text[o++] = '\n';
            p += p[3] == ' ' ? 5 : 4;
        } else {
            text[o++] = *p;
        }
    }
    text[o] = '\0';
    for (char *p = text; *p;) {
        if (*p == '\n') {
            row++;
            col = 1;
            p++;
            if (draw) {
                screen_fill(x, y + row, w, 1, bg);
            }
            continue;
        }
        size_t len = strcspn(p, " \n");
        char word[800];
        snprintf(word, sizeof word, "%.*s", (int)len, p);
        int cells = ui_cells(word);
        if (col > 1 && col + cells > w - 1) {
            row++;
            col = 1;
            if (draw) {
                screen_fill(x, y + row, w, 1, bg);
            }
        }
        if (draw) {
            put_text(x + col, y + row, x + w, word, C_WTEXT, bg);
        }
        col += cells + 1;
        p += len;
        if (*p == ' ') {
            p++;
        }
    }
    for (int k = 0; k < n->nactions; k++) {
        char label[64];
        ui_label_mnemonic(_(note_labels[n->actions[k]]), label, sizeof label);
        int cells = ui_cells(label) + 2;
        if (col > 1 && col + cells > w - 1) {
            row++;
            col = 1;
            if (draw) {
                screen_fill(x, y + row, w, 1, bg);
            }
        }
        if (draw) {
            ui_button(x + col, y + row, label, id + k);
        }
        col += cells + 1;
    }
    return row + 1;
}

static int note_rows_of(const struct note *n, int w)
{
    return note_layout(n, 0, 0, w, 0, 0);
}

/* The matching bracket's position for the cursor (KTextEditor's
 * findMatchingBracket): the bracket after the cursor, else the one before
 * (in overwrite mode only the one after), the match of the same colour,
 * within BRACKET_LINES lines. 1 with both, else 0. */
static int bracket_pair(const struct tab *t, size_t *a, size_t *b);

/* The colour of the text from from to to (syntax highlighting). */
static uint32_t *colours_of(struct doc *d, size_t from, size_t to)
{
    uint32_t *c = malloc((to - from + 1) * sizeof *c);
    if (!c) {
        return NULL;
    }
    if (d->syntax && to > from) {
        syntax_paint(d->syntax, &d->buf, from, to, c, NULL);
    } else {
        for (size_t i = 0; i <= to - from; i++) {
            c[i] = C_TEXT;
        }
    }
    return c;
}

/* Inside a Find All or Replace All range (u->hl pairs, in order). */
static int in_highlight(const struct docui *u, size_t at)
{
    size_t lo = 0, hi = u->nhl;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (u->hl[2 * mid + 1] <= at) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < u->nhl && u->hl[2 * lo] <= at && at < u->hl[2 * lo + 1];
}

static int cell_px(int *w, int *h, int *top)
{
    screen_cells(w, h, top);
    return *w > 0;
}

/* Only document painting uses these metrics; chrome stays in system cells. */
struct edit_paint_context {
    struct tab *tab;
    struct content_font *font;
    int x, y, w, h;               /* content coordinates in cells */
    int cw, ch, px, py, clip_x, clip_w; /* pixel origin and horizontal clip */
    int light;
    uint32_t normal, selected;
    size_t bracket_a, bracket_b;
};
struct edit_visual_row {
    size_t line, from, to;
    int y, indent, last;
};
struct edit_paint_style {
    const uint32_t *colour;
    const uint8_t *styles;
    size_t base;
    uint32_t bg;
    int decorations;
};

static void content_fill(const struct edit_paint_context *p, int x, int y, int w, int h, uint32_t bg)
{
    if (p->font) screen_fill_px(p->px + (x - p->x) * p->cw, p->py + (y - p->y) * p->ch,
                               w * p->cw, h * p->ch, bg);
    else screen_fill(x, y, w, h, bg);
}

static void content_text(const struct edit_paint_context *p, int x, int y, const char *text,
                         uint32_t fg, uint32_t bg, unsigned style)
{
    if (p->font) content_font_draw(p->font, p->px + (x - p->x) * p->cw, p->py + (y - p->y) * p->ch,
                                   text, p->clip_x, p->py, p->clip_w, p->h * p->ch, fg, bg, style);
    else screen_text(x, y, text, fg, bg);
}

/* Kate's thin insert caret or a cell in overwrite mode. */
static void content_caret(const struct edit_paint_context *p, int x, int y, int overwrite,
                          const char *glyph, uint32_t bg)
{
    if (!overwrite && p->cw > 0) {
        screen_fill_px(p->px + (x - p->x) * p->cw, p->py + (y - p->y) * p->ch, MAX(2, p->cw / 6), p->ch, p->normal);
        return;
    }
    content_fill(p, x, y, 1, 1, p->normal);
    content_text(p, x, y, glyph, bg, p->normal, 0);
}

/* The colours and styles of [from, from + len) as they are painted, kept per
 * view space: no syntax query runs again while the text, its highlighting,
 * the theme and the range stay the same (cursor movement, a hover, a caret
 * blink). NULL where memory ran out: the caller paints the normal colour. */
static void painted_text(int s, struct doc *d, size_t from, size_t len, const uint32_t **colour,
                         const uint8_t **styles)
{
    struct paint_cache *c = &paint_cache[s];
    uint64_t epoch = d->syntax ? syntax_epoch(d->syntax) : 0;
    int light = theme_is_light();
    uint32_t normal = C_TEXT;
    *colour = NULL;
    *styles = NULL;
    if (!len) {
        return;
    }
    if (c->doc == d && c->syntax == d->syntax && c->lang == d->lang &&
        c->version == ui_of(d)->version && c->syntax_epoch == epoch &&
        c->base == from && c->len == len && c->light == light && c->normal_fg == normal && c->colour && c->styles) {
        *colour = c->colour;
        *styles = c->styles;
        return;
    }
    if (len > c->cap) {
        uint32_t *more_colour = realloc(c->colour, len * sizeof *more_colour);
        if (!more_colour) {
            c->doc = NULL;
            return;
        }
        c->colour = more_colour;
        uint8_t *more_styles = realloc(c->styles, len);
        if (!more_styles) {
            c->doc = NULL;
            return;
        }
        c->styles = more_styles;
        c->cap = len;
    }
    if (d->syntax) {
        syntax_paint(d->syntax, &d->buf, from, from + len, c->colour, c->styles);
    } else {
        for (size_t i = 0; i < len; i++) {
            c->colour[i] = normal;
            c->styles[i] = 0;
        }
    }
    c->doc = d;
    c->syntax = d->syntax;
    c->lang = d->lang;
    c->version = ui_of(d)->version;
    c->syntax_epoch = epoch;
    c->base = from;
    c->len = len;
    c->light = light;
    c->normal_fg = normal;
    *colour = c->colour;
    *styles = c->styles;
}

static void edit_paint_row(const struct edit_paint_context *p, const struct edit_visual_row *v,
                           const struct edit_paint_style *s)
{
    struct tab *t = p->tab;
    struct doc *d = t->doc;
    struct docui *u = ui_of(d);
    int x = v->indent - (s->decorations ? t->left : 0), rx = 0, run_x = x;
    char run[2048];
    size_t len = 0;
    uint32_t run_fg = 0, run_bg = 0;
    unsigned run_style = 0;
    for (size_t at = v->from;;) {
        int end = at >= v->to, cells = 0;
        uint32_t cp = 0;
        size_t next = end ? at : cluster(d, at, v->to, rx, &cells, &cp);
        if (!s->decorations && (x >= p->w || x + cells > p->w)) end = 1;
        uint32_t fg = s->colour && !end ? s->colour[at - s->base] : p->normal, bg = s->bg;
        unsigned style = s->styles && !end ? s->styles[at - s->base] : 0;
        if (s->decorations) {
            if (mc_selected(t, at)) {
                bg = p->selected;
                if (p->light) fg = p->normal; /* contrast against arbitrary accent tints */
            } else if (u->nhl && in_highlight(u, at)) bg = u->hl_replace ? C_REPLACE : C_SEARCH;
            else if (at == p->bracket_a || at == p->bracket_b) bg = C_BRACKET;
        }
        if (end || fg != run_fg || bg != run_bg || style != run_style || len + 64 > sizeof run) {
            if (len) {
                run[len] = '\0';
                content_text(p, p->x + run_x, v->y, run, run_fg, run_bg, run_style);
            }
            len = 0;
            run_fg = fg; run_bg = bg; run_style = style;
        }
        if (end) break;
        /* Tabs as spaces; a control character or a malformed byte as ?. */
        if (x >= 0 && x + cells <= p->w) {
            if (!len) run_x = x;
            if (cp == '\t') {
                memset(run + len, ' ', (size_t)cells);
                len += (size_t)cells;
            } else {
                for (size_t q = at; q < next && len + 4 < sizeof run;) {
                    size_t k;
                    uint32_t c = buffer_char(&d->buf, q, &k);
                    if (c < 0x20 || c == 0x7F || (k == 1 && byte_at(d, q) >= 0x80)) run[len++] = '?';
                    else len += (size_t)text_put(run + len, c);
                    q += k ? k : 1;
                }
            }
        }
        x += cells;
        rx += cells;
        at = next;
    }
    /* A selected line break extends the selection to the right edge. */
    if (s->decorations && v->last && v->to < doc_len(d) && mc_selected(t, v->to) && x < p->w) {
        int col = MAX(0, x);
        content_fill(p, p->x + col, v->y, p->w - col, 1, p->selected);
    }
}

static void draw_text(int s)
{
    struct tab *t = tab_of(s);
    struct doc *d = t->doc;
    struct docui *u = ui_of(d);
    int x0, w, y0 = text_first_row(s), h = text_end_row(s) - y0;
    int bw, bh, top, cw, ch;
    space_cols(s, &x0, &w);
    screen_cells(&bw, &bh, &top);
    struct edit_paint_context p = {
        .tab = t, .y = y0, .clip_x = x0 * bw, .py = top + y0 * bh, .clip_w = w * bw,
        .light = theme_is_light(), .normal = C_TEXT, .selected = C_SELECT,
        .bracket_a = SIZE_MAX, .bracket_b = SIZE_MAX,
    };
    w -= scroll_cols(s, t);
    if (content_metrics(s, &cw, &ch, &top)) {
        p.font = editor_font;
        w = w * bw / cw;
        h = h * bh / ch;
    }
    p.cw = p.font ? cw : bw;
    p.ch = p.font ? ch : bh;
    p.h = h = MAX(1, h);
    int g = gutter(t), tw = w - g, focus = s == active && bar.focus == FOCUS_VIEW && !tree_focus;
    p.x = x0 + g; p.w = tw;
    p.px = p.clip_x + g * p.cw;
    size_t cl = line_of(d, t->cursor);
    bracket_pair(t, &p.bracket_a, &p.bracket_b);
    /* Build the visible-row map once, for the syntax cache and all carets. */
    struct edit_visual_row *rows = calloc((size_t)h, sizeof *rows);
    if (!rows) return;
    size_t line = fold_line(t, line_of(d, t->top));
    int r = t->sub, n = 0, shift = 0;
    while (n < h && line < d->buf.lines) {
        int count = layout(t, tw, line, row_buf, MAX_ROWS, &shift);
        for (; r < count && n < h; r++, n++) {
            rows[n] = (struct edit_visual_row){ line, row_buf[r], r + 1 < count ? row_buf[r + 1] : line_end(d, line),
                                                 y0 + n, r ? shift : 0, r + 1 == count };
        }
        line = fold_next(t, line);
        r = 0;
    }
    struct edit_paint_style style = { .base = n ? rows[0].from : 0, .decorations = 1 };
    painted_text(s, d, style.base, n ? rows[n - 1].to - style.base : 0, &style.colour, &style.styles);
    content_fill(&p, x0, y0, g, h, C_BORDER);
    if (n < h && tw > 0) content_fill(&p, p.x, y0 + n, tw, h - n, C_BG);
    for (int i = 0; i < n; i++) {
        const struct edit_visual_row *v = &rows[i];
        int y = v->y, ic = t->icons ? ICON_COLS : 0;
        int mark = bookmarked(d, v->line);
        style.bg = v->line == cl ? C_LINE : C_BG;
        if (mark) style.bg = colour_mix(style.bg, C_BOOKMARK, 26); /* KateRenderer: a tenth of the mark's colour */
        content_fill(&p, p.x, y, tw, 1, style.bg);
        if (v->from == line_start(d, v->line)) {
            if (t->numbers) {
                char num[32];
                snprintf(num, sizeof num, "%*zu", g - ic - 2, v->line + 1);
                content_text(&p, x0 + ic + 1, y, num, v->line == cl ? C_NUMBER_ON : C_NUMBER, C_BORDER, 0);
            }
            int marker = fold_marker(t, v->line);
            if (marker) {
                char sign[2] = { (char)marker, 0 };
                content_text(&p, x0 + ic, y, sign, C_LINK, C_BORDER, 0);
            }
            /* The icon border: the bookmark's mark on its line's first row. */
            if (ic && mark) content_fill(&p, x0, y, ic, 1, C_BOOKMARK);
        }
        /* Per-row ModifiedLines/SavedLines indicator. */
        uint32_t modified = line_marker(d, v->line);
        if (modified) content_text(&p, p.x - 1, y, "▌", modified, C_BORDER, 0);
        edit_paint_row(&p, v, &style);
    }
    mc_draw_carets(&p, rows, n, focus);
    free(rows);
    /* Notes at the bottom of the view (Search wrapped, N replacements made). */
    int k = 0;
    for (int i = u->nnotes - 1; i >= 0 && k < h; i--) {
        const struct note *nt = &u->notes[i];
        if (!nt->above) {
            int len = ui_cells(nt->text) + 2, col = x0 + (w > len ? (w - len) / 2 : 0);
            uint32_t bg = note_bg(nt->kind);
            char clipped[sizeof nt->text];
            clip_cells(clipped, sizeof clipped, nt->text, col + 1, x0 + w);
            content_fill(&p, col, y0 + h - 1 - k, MIN(len, w), 1, bg);
            content_text(&p, col + 1, y0 + h - 1 - k, clipped, C_WTEXT, bg, 0);
            k++;
        }
    }
    draw_scrollbar(s, t);
}

/* Kate's virtual column: tabs to the next stop, a character one (and one
 * past the BMP two, as UTF-16 counts them). */
static size_t virtual_column(const struct doc *d, size_t at)
{
    size_t col = 0;
    for (size_t p = line_start(d, line_of(d, at)); p < at;) {
        size_t k;
        uint32_t c = buffer_char(&d->buf, p, &k);
        col = c == '\t' ? (col / TAB_WIDTH + 1) * TAB_WIDTH : col + (c >= 0x10000 ? 2 : 1);
        p += k ? k : 1;
    }
    return col;
}

/* KTextEditor's status bar (katestatusbar.cpp): right-aligned, the cursor
 * (its compact form, line:column), INSERT or OVERWRITE, the tabs, the
 * encoding, the line ends (Kate hides them by default; LOCachy's plan
 * shows them) and the mode, with the modified mark (Kate's window title's
 * [*]) before them. */
static void draw_status(int s)
{
    struct edit_rect r = space_rect(s);
    int x0, w, row = r.y + r.h - 1;
    space_cols(s, &x0, &w);
    screen_fill(x0, row, w, 1, C_WINDOW);
    struct tab *t = tab_of(s);
    if (!t) {
        return;
    }
    struct doc *d = t->doc;
    char cursor[48], tabs[64];
    snprintf(cursor, sizeof cursor, "%zu:%zu", line_of(d, t->cursor) + 1, virtual_column(d, t->cursor) + 1);
    if (mc_count(t) > 1 || mc_block(t)) {
        size_t n = mc_count(t);
        snprintf(tabs, sizeof tabs, mc_block(t) ? P_("%zu cursor [BLOCK]", "%zu cursors [BLOCK]", n) :
                                                  P_("%zu cursor", "%zu cursors", n), n);
    } else {
        snprintf(tabs, sizeof tabs, _("Soft Tabs: %d"), INDENT_WIDTH);
    }
    const char *items[] = { doc_modified(d) ? "*" : "", cursor, d->overwrite ? _("OVERWRITE") : _("INSERT"), tabs,
                            file_encoding_name(&d->format), file_eol_name(d->format.eol),
                            syntax_name(d->lang) };
    int total = 0;
    for (size_t i = 0; i < sizeof items / sizeof items[0]; i++) {
        total += items[i][0] ? ui_cells(items[i]) + 3 : 0;
    }
    int x = x0 + w - total;
    x = x < x0 ? x0 : x;
    for (size_t i = 0; i < sizeof items / sizeof items[0]; i++) {
        if (!items[i][0]) {
            continue;
        }
        int n = ui_cells(items[i]);
        put_text(x + 1, row, x0 + w, items[i], i == 0 ? C_LINK : C_WTEXT, C_WINDOW);
        if (i == 1 || i == 2) {
            ui_hit(x, row, n + 2, 1, HIT_STATUS + s * 10 + (i == 1 ? 0 : 1));
        }
        x += n + 3;
    }
}

static int goto_digit(uint32_t cp, void *arg)
{
    (void)arg;
    return (cp >= '0' && cp <= '9') || cp == '-';
}

static void field_init(struct field *f)
{
    static const struct ui_edit_spec text = { .flags = UI_EDIT_RANGE | UI_EDIT_PASTE };
    static const struct ui_edit_spec number = { .flags = UI_EDIT_RANGE | UI_EDIT_PASTE, .allow = goto_digit };
    if (!f->edit.text) ui_edit_init(&f->edit, f == &bar.line ? &number : &text, f->s, sizeof f->s, NULL);
}

static void draw_field(int col, int row, int width, struct field *f, int focused, uint32_t bg)
{
    field_init(f);
    ui_edit_draw(&f->edit, (struct ui_rect){ col, row, width, 1 }, C_WTEXT, bg,
                 focused ? C_ON_FOCUS(0x2A2E32) : C_WTEXT, focused ? C_FOCUS : bg);
}

static void field_click(struct field *f, const struct pointer_event *e)
{
    f->edit.caret = f->edit.anchor = ui_edit_at_cell(&f->edit, e->col, e->row);
}

/* Row/order, focus traversal and field ownership all follow this table. */
static const struct {
    int id, row;
    unsigned modes;
    const char *label;
    struct field *field;
    int needs_pattern;
} bar_controls[] = {
    { ITEM_FIND, 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Find:"), &bar.find, 0 },
    { ITEM_NEXT, 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Next"), NULL, 1 },
    { ITEM_PREV, 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Previous"), NULL, 1 },
    { ITEM_MODE, 0, 1u << BAR_POWER, N_("&Mode: %s"), NULL, 0 },
    { ITEM_CASE, 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Match case"), NULL, 0 },
    { ITEM_SELECTION, 0, 1u << BAR_POWER, N_("Selection only"), NULL, 0 },
    { ITEM_POWER, 0, 1u << BAR_FIND, N_("Replace..."), NULL, 0 },
    { ITEM_REPLACE, 1, 1u << BAR_POWER, N_("Replace:"), &bar.replace, 0 },
    { ITEM_REPLACE_ONE, 1, 1u << BAR_POWER, N_("&Replace"), NULL, 1 },
    { ITEM_REPLACE_ALL, 1, 1u << BAR_POWER, N_("Replace &All"), NULL, 1 },
    { ITEM_FIND_ALL, 1, 1u << BAR_POWER, N_("&Find All"), NULL, 1 },
    { ITEM_LINE, 0, 1u << BAR_GOTO, N_("Line:"), &bar.line, 0 },
    { ITEM_GO, 0, 1u << BAR_GOTO, N_("Go to"), NULL, 0 },
};

static struct field *bar_field(int item)
{
    for (size_t i = 0; i < G_N_ELEMENTS(bar_controls); i++)
        if (bar_controls[i].id == item) return bar_controls[i].field;
    return NULL;
}

static const char *match_text(void)
{
    switch (bar.match) {
    case MATCH_WRAPPED_TOP: return _("Reached top, continued from bottom");
    case MATCH_WRAPPED_BOTTOM: return _("Reached bottom, continued from top");
    case MATCH_MISMATCH: return _("Not found");
    case MATCH_INVALID: return bar.error;
    }
    return "";
}

static int pattern_ok(void);

static void draw_bar(void)
{
    if (!bar_kind) return;
    struct edit_rect r = space_rect(active);
    int x0, w, height = bar_rows(active), y = r.y + r.h - 1 - height;
    space_cols(active, &x0, &w);
    int end = x0 + w, label_width = 0, x[2] = { x0 + 1, x0 + 1 };
    unsigned mode = 1u << bar_kind;
    int ok = bar_kind == BAR_GOTO || pattern_ok();
    screen_fill(x0, y, w, height, C_WINDOW);
    for (size_t i = 0; i < G_N_ELEMENTS(bar_controls); i++)
        if (bar_controls[i].field && (bar_controls[i].modes & mode))
            label_width = MAX(label_width, ui_cells(_(bar_controls[i].label)));
    for (size_t i = 0; i < G_N_ELEMENTS(bar_controls); i++) {
        if (!(bar_controls[i].modes & mode)) continue;
        int id = bar_controls[i].id, k = bar_controls[i].row, row = y + k;
        int focus = bar.focus == FOCUS_BAR && bar.item == id;
        const char *label = _(bar_controls[i].label);
        if (bar_controls[i].field) {
            int col = x0 + 2 + label_width, width = id == ITEM_LINE ? 12 : MAX(w / 4, 12);
            uint32_t bg = C_FIELD;
            if (id == ITEM_FIND) {
                if (bar.match == MATCH_MISMATCH || bar.match == MATCH_INVALID) bg = C_BAD_FIELD;
                else if (bar.match) bg = C_OK_FIELD;
            }
            screen_text(x[k], row, label, C_WTEXT, C_WINDOW);
            draw_field(col, row, width, bar_controls[i].field, focus, bg);
            ui_hit(col, row, width, 1, HIT_BAR + id);
            x[k] = col + width + 1;
            if (id == ITEM_LINE) {
                char of[48]; struct tab *t = cur_tab();
                /* TRANSLATORS: Total in Go to Line, e.g. "Line: [12] of 100". */
                snprintf(of, sizeof of, _("of %zu"), t ? t->doc->buf.lines : 0);
                screen_text(x[k], row, of, C_DIM, C_WINDOW);
                x[k] += ui_cells(of) + 1;
            }
        } else {
            char title[64], clean[64], text[72];
            int check = id == ITEM_CASE || id == ITEM_SELECTION, enabled = ok || !bar_controls[i].needs_pattern;
            if (id == ITEM_MODE) {
                snprintf(title, sizeof title, label, _(mode_names[bar.mode]));
                label = title;
            }
            ui_label_mnemonic(label, clean, sizeof clean);
            int checked = id == ITEM_SELECTION ? bar.selection_only : bar_kind == BAR_FIND ? bar.inc_case : bar.power_case;
            if (check) snprintf(text, sizeof text, "[%c] %s", checked ? 'x' : ' ', clean);
            else snprintf(text, sizeof text, "[%s]", clean);
            int width = ui_cells(text);
            if (width > end - x[k]) continue;
            uint32_t bg = focus ? C_FOCUS : check ? C_WINDOW : C_BUTTON;
            uint32_t fg = enabled ? (focus ? C_ON_FOCUS(0xFCFCFC) : C_WTEXT) : (focus ? C_ON_FOCUS(0xA1A9B1) : C_DIM);
            screen_text(x[k], row, text, fg, bg);
            if (enabled) ui_hit(x[k], row, width, 1, HIT_BAR + id);
            x[k] += width + 1;
        }
    }
    if (bar_kind != BAR_GOTO) {
        int last = bar_kind == BAR_POWER;
        uint32_t fg = bar.match == MATCH_MISMATCH || bar.match == MATCH_INVALID ? theme_rgb(THEME_ERROR, 0xFF9090) : C_DIM;
        put_text(x[last], y + last, end, match_text(), fg, C_WINDOW);
    }
}

static struct node *tree_nodes[8192];
static int tree_depth[8192];

static void tree_clamp(int reveal)
{
    int n = tree_rows(project, tree_nodes, tree_depth, 8192);
    int h = screen_rows() - 3;
    if (h < 1) h = 1;
    tree_sel = !n ? -1 : tree_sel < 0 ? 0 : tree_sel >= n ? n - 1 : tree_sel;
    if (reveal && tree_sel >= 0) {
        if (tree_sel < tree_top) tree_top = tree_sel;
        if (tree_sel >= tree_top + h) tree_top = tree_sel - h + 1;
    }
    int max = n > h ? n - h : 0;
    tree_top = tree_top < 0 ? 0 : tree_top > max ? max : tree_top;
}

/* Keep the selected path and first visible path through insertions/deletions;
 * drawing alone must never pull a wheel-scrolled view back to selection. */
static void refresh_project(void)
{
    if (!project) return;
    char selected[PATH_MAX] = "", first[PATH_MAX] = "";
    int n = tree_rows(project, tree_nodes, tree_depth, 8192);
    if (tree_sel >= 0 && tree_sel < n) node_path(project, tree_nodes[tree_sel], selected, sizeof selected);
    if (tree_top >= 0 && tree_top < n) node_path(project, tree_nodes[tree_top], first, sizeof first);
    project_refresh(project);
    n = tree_rows(project, tree_nodes, tree_depth, 8192);
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX];
        node_path(project, tree_nodes[i], path, sizeof path);
        if (strcmp(path, selected) == 0) tree_sel = i;
        if (strcmp(path, first) == 0) tree_top = i;
    }
    tree_clamp(0);
}

/* The sidebar's row of tool view buttons (Kate's sidebar tabs): Documents,
 * then Projects with its project's name; the one shown is pressed. */
static void draw_side_tabs(void)
{
    char projects[PATH_MAX + 16];
    snprintf(projects, sizeof projects, _("Projects: %s"), project && project->top ? project->top->name : "");
    const char *labels[] = { _("Documents"), projects };
    int x = 1;
    for (int i = 0; i < 2 && x < SIDE_W - 2; i++) {
        int n = ui_cells(labels[i]), on = side_view == i;
        uint32_t bg = on ? C_BORDER : C_WINDOW;
        int end = x + n < SIDE_W - 2 ? x + n : SIDE_W - 2;
        screen_fill(x, 2, end - x, 1, bg);
        put_text(x, 2, end, labels[i], on ? C_WTEXT : C_DIM, bg);
        ui_hit(x, 2, end - x, 1, HIT_SIDE_TAB + i);
        x = end + 2;
    }
}

static void draw_sidebar(void)
{
    int rows = screen_rows();
    screen_fill(0, 2, SIDE_W, rows - 2, C_WINDOW);
    screen_fill(SIDE_W, 2, 1, rows - 2, C_SEPARATOR);
    draw_side_tabs();
    if (side_view == SIDE_DOCUMENTS) {
        docs_draw();
        return;
    }
    int n = tree_rows(project, tree_nodes, tree_depth, 8192), h = rows - 3;
    tree_clamp(0);
    for (int i = tree_top; i < n && i < tree_top + h; i++) {
        struct node *nd = tree_nodes[i];
        int on = i == tree_sel;
        uint32_t bg = on ? (tree_focus ? C_FOCUS : C_BORDER) : C_WINDOW;
        char line[400];
        snprintf(line, sizeof line, "%*s%s%s", 1 + 2 * tree_depth[i], "", nd->dir ? (nd->expanded ? "- " : "+ ") : "  ",
                 nd->name);
        screen_fill(0, 3 + i - tree_top, SIDE_W, 1, bg);
        put_text(0, 3 + i - tree_top, SIDE_W, line, on && tree_focus ? C_ON_FOCUS(0x2A2E32) : nd->dir ? C_LINK : C_WTEXT, bg);
        ui_hit(0, 3 + i - tree_top, SIDE_W, 1, HIT_TREE + i);
    }
}

/* Kate's welcome view, for a space without documents. */
static void draw_welcome(int s)
{
    int x0, w, y0, h;
    space_cols(s, &x0, &w);
    text_rows(s, &y0, &h);
    screen_fill(x0, y0 - 1, w, h + 1, C_BG);
    int y = y0 + h / 3;
    put_text(x0 + 2, y, x0 + w, _("No document is open."), C_WTEXT, C_BG);
    int c = ui_button(x0 + 2, y + 2, _("New File"), HIT_WELCOME + s * 10);
    ui_button(c, y + 2, _("Open File..."), HIT_WELCOME + s * 10 + 1);
}

static void draw_frame(int modal_prompt)
{
    int cols = screen_cols(), rows = screen_rows();
    ui_hits_clear();
    screen_fill(0, 0, cols, rows, C_WINDOW);
    if (sidebar) {
        draw_sidebar();
    }
    for (int s = 0; s < nspaces; s++) {
        int x0, w;
        space_cols(s, &x0, &w);
        struct edit_rect r = space_rect(s);
        if (r.x > text_x0()) screen_fill(r.x - 1, r.y, 1, r.h, C_SEPARATOR);
        if (r.y > 2) screen_fill(r.x, r.y - 1, r.w, 1, C_SEPARATOR);
        draw_tabbar(s);
        struct tab *t = tab_of(s);
        if (!t) {
            draw_welcome(s);
            draw_status(s);
            continue;
        }
        int y = r.y + 1;
        struct docui *u = ui_of(t->doc);
        for (int i = 0; i < u->nnotes; i++) {
            if (u->notes[i].above) {
                y += note_layout(&u->notes[i], x0, y, w, 1, HIT_ACTION + s * 100 + i * 10);
            }
        }
        draw_text(s);
        draw_status(s);
    }
    draw_bar();
    preview_draw();
    char row1[512], row2[512];
    int composing = ime_get_overlay(row1, row2, sizeof row1);
    if (composing) {
        uint32_t bg = theme_rgb(THEME_PANEL, 0x182848), fg = theme_rgb(THEME_FG, 0xFFFFFF);
        /* A shared prompt occupies the bottom four rows; keep its IME above it. */
        int row = rows - (modal_prompt ? 5 : 1);
        if (row2[0] && row > 1) {
            screen_fill(0, row - 1, cols, 1, bg);
            screen_text(1, row - 1, row1, fg, bg);
            screen_fill(0, row, cols, 1, bg);
            screen_text(1, row, row2, theme_rgb(THEME_ACCENT_TEXT, 0xB8D8FF), bg);
        } else if (row >= 0) {
            screen_fill(0, row, cols, 1, bg);
            screen_text(1, row, row1, fg, bg);
        }
    }
    if (toast[0] && now() < toast_until) {
        int n = ui_cells(toast), col = cols > n ? (cols - n) / 2 : 0;
        uint32_t bg = theme_rgb(THEME_PANEL, 0x183860);
        screen_fill(col, rows - 4, n, 1, bg);
        screen_text(col, rows - 4, toast, theme_rgb(THEME_FG, 0xFFFFFF), bg);
        toast_shown = 1;
    } else {
        toast_shown = 0;
    }
    draw_menubar();
    switcher_draw();
    screen_bar("edit", ime_mode_label());
}

static void draw(void)
{
    draw_frame(0);
    screen_flush();
}

/*
 * Editing, as KTextEditor's view and document do it.
 */

/* Characters of a word for double clicks and word moves (KateHighlighting's
 * isInWord with KSyntaxHighlighting's default delimiters), and those of
 * WordCursor (letters, digits, _). */
static int in_word(uint32_t c)
{
    return !(c < 0x80 && strchr(" \t.():!+,-<=>%&*/;?[]^{|}~\\\"'`", (int)c)) && c != '\n' && !iswspace((wint_t)c);
}

static int word_char(uint32_t c)
{
    return c == '_' || iswalnum((wint_t)c);
}

static int is_space(uint32_t c)
{
    return c == ' ' || c == '\t' || (c >= 0x80 && iswspace((wint_t)c));
}

/* Line's characters (code points) and where each starts. */
struct chars {
    uint32_t *cp;
    size_t *at;
    size_t n;
};

static void line_chars(const struct doc *d, size_t line, struct chars *c)
{
    size_t ls = line_start(d, line), le = line_end(d, line);
    c->cp = malloc((le - ls + 1) * sizeof *c->cp);
    c->at = malloc((le - ls + 1) * sizeof *c->at);
    c->n = 0;
    for (size_t p = ls; c->cp && c->at && p < le;) {
        size_t k;
        c->at[c->n] = p;
        c->cp[c->n++] = buffer_char(&d->buf, p, &k);
        p += k ? k : 1;
    }
    if (c->at) {
        c->at[c->n] = le;
    }
}

static void chars_free(struct chars *c)
{
    free(c->cp);
    free(c->at);
}

static size_t char_index(const struct chars *c, size_t at)
{
    size_t i = 0;
    while (i < c->n && c->at[i] < at) {
        i++;
    }
    return i;
}

/* KateViewInternal::wordNext. */
static size_t word_next(const struct doc *d, size_t at)
{
    size_t line = line_of(d, at);
    if (at >= line_end(d, line)) {
        return line + 1 < d->buf.lines ? line_start(d, line + 1) : at;
    }
    struct chars c;
    line_chars(d, line, &c);
    if (!c.cp || !c.at) {
        chars_free(&c);
        return at;
    }
    size_t i = char_index(&c, at), j = i;
    if (in_word(c.cp[i])) {
        /* WordCursor: the word, then spaces; at least one character. */
        while (j < c.n && word_char(c.cp[j])) {
            j++;
        }
        if (j < c.n && is_space(c.cp[j])) {
            while (j < c.n && is_space(c.cp[j])) {
                j++;
            }
        }
        j = j == i ? i + 1 : j;
    } else {
        while (j < c.n && !in_word(c.cp[j]) && !is_space(c.cp[j])) {
            j++;
        }
        while (j < c.n && is_space(c.cp[j])) {
            j++;
        }
    }
    size_t r = c.at[j];
    chars_free(&c);
    return r;
}

/* KateViewInternal::wordPrev. */
static size_t word_prev(const struct doc *d, size_t at)
{
    size_t line = line_of(d, at);
    struct chars c;
    line_chars(d, line, &c);
    if (!c.cp || !c.at) {
        chars_free(&c);
        return at;
    }
    size_t col = char_index(&c, at), i = col;
    while (i > 0 && is_space(c.cp[i - 1])) {
        i--;
    }
    size_t r;
    if (i == 0) {
        r = line > 0 && col == 0 ? line_end(d, line - 1) : c.at[0];
        if (line > 0 && col == 0) {
            chars_free(&c);
            return r;
        }
    }
    if (i > 0 && in_word(c.cp[i - 1])) {
        /* WordCursor backwards, from the cursor. */
        long k = (long)(col < c.n ? col : c.n - 1) - 1;
        if (col == c.n && k + 1 >= 0 && k + 1 < (long)c.n && iswalpha((wint_t)c.cp[k + 1]) && k >= 0 &&
            is_space(c.cp[k])) {
            k++;
        }
        if (k > 0 && is_space(c.cp[k])) {
            while (k > 0 && is_space(c.cp[k])) {
                k--;
            }
        }
        for (long m = k; m > 0; m--) {
            if (!word_char(c.cp[m])) {
                break;
            }
            k--;
        }
        if (k >= 0 && !word_char(c.cp[k])) {
            k++;
        }
        size_t jump = k < 0 ? 0 : (size_t)k == col && col > 0 ? col - 1 : (size_t)k;
        r = c.at[jump];
    } else if (i > 0) {
        while (i > 0 && !in_word(c.cp[i - 1]) && !is_space(c.cp[i - 1])) {
            i--;
        }
        r = c.at[i];
    } else {
        r = c.at[0];
    }
    chars_free(&c);
    return r;
}

/* KTextEditor's wordRangeAt: the run of word characters around at. */
static void word_at(const struct doc *d, size_t at, size_t *a, size_t *b)
{
    size_t line = line_of(d, at);
    struct chars c;
    line_chars(d, line, &c);
    *a = *b = at;
    if (c.cp && c.at) {
        size_t i = char_index(&c, at), s = i, e = i;
        while (s > 0 && in_word(c.cp[s - 1])) {
            s--;
        }
        while (e < c.n && in_word(c.cp[e])) {
            e++;
        }
        *a = c.at[s];
        *b = c.at[e];
    }
    chars_free(&c);
}

/* The first character that is not a space, or -1 (Kate's firstChar). */
static long first_char(const struct doc *d, size_t line)
{
    size_t ls = line_start(d, line), le = line_end(d, line);
    for (size_t p = ls; p < le; p++) {
        int c = byte_at(d, p);
        if (c != ' ' && c != '\t') {
            return (long)(p - ls);
        }
    }
    return -1;
}

/* A move of the cursor by the user: the selection follows it or ends, and
 * the edit before it can no more grow (undoCancel's safe point). */
static void move_to(int s, struct tab *t, size_t at, int sel, int keep_goal)
{
    t->cursor = at;
    if (!sel) {
        t->anchor = at;
    } else {
        primary_pending = 1;
        primary_since = now();
    }
    if (!keep_goal) {
        t->goal = -1;
    }
    doc_safe_point(t->doc);
    show_cursor(s, t, 0);
}

static void set_primary(struct tab *t)
{
    if (mc_copy(t, 0, 1)) return;
    if (!t || !has_sel(t)) {
        return;
    }
    size_t a, b;
    sel_range(t, &a, &b);
    char *text = buffer_dup(&t->doc->buf, a, b - a);
    if (text) {
        clipboard_set(1, text, b - a);
        free(text);
    }
}

static int writable(struct doc *d)
{
    return !d->readonly;
}

static void remove_selection(struct tab *t)
{
    size_t a, b;
    sel_range(t, &a, &b);
    doc_remove(t->doc, a, b - a);
    t->cursor = t->anchor = a;
}

/* After an edit of the first line, a document without a file is named again. */
static void edited(struct tab *t)
{
    if (!t->doc->path[0]) {
        update_name(t->doc);
    }
}

/* KTextEditor's typeChars: over the selection, or in overwrite mode over as
 * many characters as are typed (not past the line's end); a tab as spaces
 * to the next indentation stop (ReplaceTabsDyn). */
static void type_text(int s, struct tab *t, const char *text, size_t len)
{
    if (mc_type_text(s, t, text, len)) return;
    struct doc *d = t->doc;
    if (!writable(d) || len == 0) {
        return;
    }
    int closing = 0; /* Auto Brackets: the closing one to add after the text */
    if (auto_brackets(s, t, text, len, &closing)) {
        return;
    }
    char *spaces = NULL;
    if (len == 1 && text[0] == '\t') {
        size_t col = virtual_column(d, has_sel(t) ? min_z(t->anchor, t->cursor) : t->cursor);
        size_t n = INDENT_WIDTH - col % INDENT_WIDTH;
        spaces = malloc(n);
        if (!spaces) {
            return;
        }
        memset(spaces, ' ', n);
        text = spaces;
        len = n;
    }
    doc_begin(d, t->cursor, t->anchor);
    if (has_sel(t)) {
        remove_selection(t);
    } else if (d->overwrite) {
        size_t le = line_end(d, line_of(d, t->cursor)), end = t->cursor;
        for (size_t i = 0; i < len && end < le;) {
            size_t k;
            text_decode(text + i, len - i, &k);
            end = min_z(buffer_next_cluster(&d->buf, end), le);
            i += k;
        }
        doc_remove(d, t->cursor, end - t->cursor);
    }
    doc_insert(d, t->cursor, text, len);
    if (closing) {
        auto_bracket_close(t, closing);
    }
    t->anchor = t->cursor;
    doc_end(d, t->cursor, t->anchor);
    free(spaces);
    edited(t);
    show_cursor(s, t, 0);
}

/* KateAutoIndent::keepIndent: line's leading space as the nearest line
 * above it that is not empty has it. */
static void keep_indent(struct doc *d, size_t line)
{
    long prev = (long)line - 1;
    while (prev >= 0 && buffer_line_length(&d->buf, (size_t)prev) == 0) {
        prev--;
    }
    if (prev < 0) {
        return;
    }
    size_t ps = line_start(d, (size_t)prev), pe = ps;
    while (pe < line_end(d, (size_t)prev) && (byte_at(d, pe) == ' ' || byte_at(d, pe) == '\t')) {
        pe++;
    }
    char *ws = buffer_dup(&d->buf, ps, pe - ps);
    size_t ls = line_start(d, line), le = ls;
    while (le < line_end(d, line) && (byte_at(d, le) == ' ' || byte_at(d, le) == '\t')) {
        le++;
    }
    doc_remove(d, ls, le - ls);
    if (ws) {
        doc_insert(d, ls, ws, pe - ps);
    }
    free(ws);
}

enum { NEWLINE_INDENT, NEWLINE_PLAIN, NEWLINE_SMART, NEWLINE_ABOVE, NEWLINE_BELOW };

/* Return (the normal indenter), Ctrl+Return (no indent), Shift+Return (the
 * line's leading non-word characters again), Ctrl+Alt+Return and
 * Ctrl+Shift+Return (a line above or below). */
static void newline(int s, struct tab *t, int how)
{
    if (mc_newline(s, t, how)) return;
    struct doc *d = t->doc;
    if (!writable(d)) {
        return;
    }
    doc_begin(d, t->cursor, t->anchor);
    if (how == NEWLINE_SMART) {
        size_t line = line_of(d, t->cursor), ls = line_start(d, line);
        long first = first_char(d, line), col = (long)(t->cursor - ls);
        size_t le = line_end(d, line), keep;
        if (first >= 0) {
            size_t p = ls + (size_t)(first < col ? first : col);
            while (p < le && p < t->cursor) {
                size_t k;
                uint32_t c = buffer_char(&d->buf, p, &k);
                if (iswalnum((wint_t)c) || c == '_') {
                    break;
                }
                p += k ? k : 1;
            }
            keep = p - ls;
        } else {
            keep = le - ls;
        }
        char *lead = buffer_dup(&d->buf, ls, keep);
        doc_insert(d, t->cursor, "\n", 1);
        if (lead) {
            doc_insert(d, line_start(d, line + 1), lead, keep);
        }
        free(lead);
    } else {
        if (has_sel(t)) {
            remove_selection(t);
        }
        size_t line = line_of(d, t->cursor);
        if (how == NEWLINE_BELOW) {
            t->cursor = line_end(d, line);
        } else if (how == NEWLINE_ABOVE) {
            t->cursor = line > 0 ? line_end(d, line - 1) : 0;
        }
        size_t at = t->cursor;
        doc_insert(d, at, "\n", 1);
        if (how == NEWLINE_ABOVE && line == 0) {
            t->cursor = 0;
        }
        if (how != NEWLINE_PLAIN) {
            keep_indent(d, line_of(d, t->cursor));
        }
    }
    t->anchor = t->cursor;
    doc_end(d, t->cursor, t->anchor);
    edited(t);
    show_cursor(s, t, 0);
}

/* The indentation of a line in cells, and its leading space's bytes. */
static int indent_depth(const struct doc *d, size_t line, size_t *bytes)
{
    size_t ls = line_start(d, line), p = ls;
    int x = 0;
    while (p < line_end(d, line) && (byte_at(d, p) == ' ' || byte_at(d, p) == '\t')) {
        x = byte_at(d, p) == '\t' ? (x / TAB_WIDTH + 1) * TAB_WIDTH : x + 1;
        p++;
    }
    *bytes = p - ls;
    return x;
}

/* KateAutoIndent::doIndentRelative: by change cells, to a multiple of the
 * indentation width, in spaces. */
static void indent_relative(struct doc *d, size_t line, int change)
{
    size_t old;
    int depth = indent_depth(d, line, &old), extra = depth % INDENT_WIDTH;
    depth += change;
    if (extra > 0) {
        depth += change < 0 ? INDENT_WIDTH - extra : -extra;
    }
    depth = depth < 0 ? 0 : depth;
    char *ws = malloc((size_t)depth + 1);
    if (!ws) {
        return;
    }
    memset(ws, ' ', (size_t)depth);
    size_t ls = line_start(d, line);
    char *now_ws = buffer_dup(&d->buf, ls, old);
    if (now_ws && (old != (size_t)depth || memcmp(now_ws, ws, old) != 0)) {
        /* The new one put in before the old one is taken out, as Kate does. */
        doc_insert(d, ls, ws, (size_t)depth);
        doc_remove(d, ls + (size_t)depth, old);
    }
    free(now_ws);
    free(ws);
}

/* KateAutoIndent::changeIndent over [a, b]: empty lines left as they are
 * (unless all are), nor the last line when b is at its start. */
static void change_indent(struct tab *t, size_t a, size_t b, int change)
{
    struct doc *d = t->doc;
    if (!writable(d)) {
        return;
    }
    size_t first = line_of(d, a), last = line_of(d, b), skipped = 0;
    doc_begin(d, t->cursor, t->anchor);
    for (size_t l = first; l <= last; l++) {
        if (buffer_line_length(&d->buf, l) == 0 || (l == last && b == line_start(d, l))) {
            skipped++;
            continue;
        }
        indent_relative(d, l, change * INDENT_WIDTH);
    }
    if (skipped > last - first) {
        for (size_t l = first; l <= last; l++) {
            indent_relative(d, l, change * INDENT_WIDTH);
        }
    }
    doc_end(d, t->cursor, t->anchor);
}

static void indent_selection(struct tab *t, int change)
{
    if (mc_indent(t, change)) return;
    size_t a, b;
    if (has_sel(t)) {
        sel_range(t, &a, &b);
    } else {
        a = b = line_start(t->doc, line_of(t->doc, t->cursor));
    }
    change_indent(t, a, b, change);
}

/* Tab (tabSmart): a selection over lines, or the cursor in a line's
 * leading space, indents; otherwise a tab is typed. */
static void key_tab(int s, struct tab *t)
{
    if (mc_tab(s, t)) return;
    struct doc *d = t->doc;
    size_t a, b;
    sel_range(t, &a, &b);
    if (has_sel(t) && line_of(d, a) != line_of(d, b)) {
        indent_selection(t, 1);
        return;
    }
    size_t line = line_of(d, t->cursor);
    long first = first_char(d, line);
    if (first < 0 || (long)(t->cursor - line_start(d, line)) <= first) {
        indent_selection(t, 1);
        show_cursor(s, t, 0);
        return;
    }
    type_text(s, t, "\t", 1);
}

/* KTextEditor's backspace: the selection; else in the leading space, one
 * indentation level (Indent On Backspace); else one character (a code
 * point, as Backspace Remove Composed Characters is off), or the line
 * break before. */
static void key_backspace(int s, struct tab *t)
{
    if (mc_backspace(s, t)) return;
    struct doc *d = t->doc;
    if (!writable(d)) {
        return;
    }
    doc_begin(d, t->cursor, t->anchor);
    if (has_sel(t)) {
        remove_selection(t);
    } else {
        size_t line = line_of(d, t->cursor), ls = line_start(d, line);
        if (t->cursor > ls) {
            long first = first_char(d, line);
            size_t col = virtual_column(d, t->cursor), fcol = first < 0 ? 0 : virtual_column(d, ls + (size_t)first);
            if (first < 0 || fcol >= col) {
                change_indent(t, ls, ls, -1);
            } else {
                size_t p = buffer_prev_char(&d->buf, t->cursor);
                doc_remove(d, p, t->cursor - p);
            }
        } else if (line > 0) {
            doc_remove(d, t->cursor - 1, 1);
        }
        t->anchor = t->cursor;
        auto_bracket_backspace(t);
    }
    doc_end(d, t->cursor, t->anchor);
    edited(t);
    show_cursor(s, t, 0);
}

/* Delete: the selection, else the character cluster after the cursor (its
 * grapheme), or the line break. */
static void key_delete(int s, struct tab *t)
{
    if (mc_delete(s, t)) return;
    struct doc *d = t->doc;
    if (!writable(d)) {
        return;
    }
    doc_begin(d, t->cursor, t->anchor);
    if (has_sel(t)) {
        remove_selection(t);
    } else if (t->cursor < doc_len(d)) {
        size_t le = line_end(d, line_of(d, t->cursor));
        size_t next = t->cursor < le ? min_z(buffer_next_cluster(&d->buf, t->cursor), le) : t->cursor + 1;
        doc_remove(d, t->cursor, next - t->cursor);
    }
    doc_end(d, t->cursor, t->anchor);
    edited(t);
    show_cursor(s, t, 0);
}

static void delete_word(int s, struct tab *t, int right)
{
    if (mc_delete_word(s, t, right)) return;
    struct doc *d = t->doc;
    if (!writable(d)) {
        return;
    }
    size_t to = right ? word_next(d, t->cursor) : word_prev(d, t->cursor);
    doc_begin(d, t->cursor, t->anchor);
    doc_remove(d, min_z(to, t->cursor), max_z(to, t->cursor) - min_z(to, t->cursor));
    t->anchor = t->cursor;
    doc_end(d, t->cursor, t->anchor);
    edited(t);
    show_cursor(s, t, 0);
}

/* Ctrl+K: the lines of the selection, or the cursor's. */
static void delete_lines(int s, struct tab *t)
{
    if (mc_delete_lines(s, t)) return;
    struct doc *d = t->doc;
    if (!writable(d)) {
        return;
    }
    size_t a, b;
    sel_range(t, &a, &b);
    size_t first = line_of(d, a), last = line_of(d, b);
    if (has_sel(t) && last > first && b == line_start(d, last)) {
        last--;
    }
    size_t from = line_start(d, first), to = last + 1 < d->buf.lines ? line_start(d, last + 1) : line_end(d, last);
    if (last + 1 >= d->buf.lines && first > 0) {
        from = line_end(d, first - 1); /* the last line: the line break before it */
    }
    doc_begin(d, t->cursor, t->anchor);
    doc_remove(d, from, to - from);
    t->anchor = t->cursor;
    doc_end(d, t->cursor, t->anchor);
    edited(t);
    show_cursor(s, t, 0);
}

/* Remove str at line's start, or after its leading space. */
static int remove_from_start(struct doc *d, size_t line, const char *str)
{
    size_t ls = line_start(d, line), n = strlen(str), le = line_end(d, line);
    long first = first_char(d, line);
    size_t at[2] = { ls, first >= 0 ? ls + (size_t)first : ls };
    for (int i = 0; i < 2; i++) {
        if (at[i] + n <= le) {
            char *s = buffer_dup(&d->buf, at[i], n);
            int there = s && memcmp(s, str, n) == 0;
            free(s);
            if (there) {
                doc_remove(d, at[i], n);
                return 1;
            }
        }
    }
    return 0;
}

static int remove_from_end(struct doc *d, size_t line, const char *str)
{
    size_t ls = line_start(d, line), le = line_end(d, line), n = strlen(str);
    size_t last = le;
    while (last > ls && (byte_at(d, last - 1) == ' ' || byte_at(d, last - 1) == '\t')) {
        last--;
    }
    size_t at[2] = { le, last };
    for (int i = 0; i < 2; i++) {
        if (at[i] >= ls + n) {
            char *s = buffer_dup(&d->buf, at[i] - n, n);
            int there = s && memcmp(s, str, n) == 0;
            free(s);
            if (there) {
                doc_remove(d, at[i] - n, n);
                return 1;
            }
        }
    }
    return 0;
}

static int text_at(struct doc *d, size_t at, const char *str)
{
    size_t n = strlen(str);
    if (at + n > doc_len(d)) {
        return 0;
    }
    char *s = buffer_dup(&d->buf, at, n);
    int same = s && memcmp(s, str, n) == 0;
    free(s);
    return same;
}

enum { COMMENT, UNCOMMENT, TOGGLE_COMMENT };

/* KTextEditor's commentSelection, with the marks of the document's
 * language (one language for all of it: tree-sitter's injections are not
 * read). */
static int comment(int s, struct tab *t, int how)
{
    if (mc_comment(s, t, how)) return 1;
    struct doc *d = t->doc;
    const char *mark, *start, *end;
    int after;
    syntax_comment_marks(d->lang, &mark, &after, &start, &end);
    if (!writable(d) || (!mark && !(start && end))) {
        return 0;
    }
    size_t a, b;
    sel_range(t, &a, &b);
    int sel = has_sel(t), done = 0;
    size_t line = line_of(d, t->cursor);
    char m1[16] = "", m2[16] = "";
    if (mark) {
        snprintf(m1, sizeof m1, "%s ", mark);
        snprintf(m2, sizeof m2, "%s", mark);
    }
    doc_begin(d, t->cursor, t->anchor);
    if (how == COMMENT) {
        if (!sel) {
            if (mark) {
                long first = first_char(d, line);
                doc_insert(d, line_start(d, line) + (after && first > 0 ? (size_t)first : 0), m1, strlen(m1));
            } else {
                char st[16], en[16];
                snprintf(st, sizeof st, "%s ", start);
                snprintf(en, sizeof en, " %s", end);
                doc_insert(d, line_start(d, line), st, strlen(st));
                doc_insert(d, line_end(d, line), en, strlen(en));
            }
        } else {
            size_t sl = line_of(d, a), el = line_of(d, b);
            long first = first_char(d, sl);
            if (start && end &&
                (!mark || (long)(a - line_start(d, sl)) > first ||
                 (b > line_start(d, el) && b < line_end(d, el)))) {
                size_t e = b;
                if (e == line_start(d, el) && el > 0) {
                    e = line_end(d, el - 1);
                }
                doc_insert(d, e, end, strlen(end));
                doc_insert(d, a, start, strlen(start));
            } else if (mark) {
                if (b == line_start(d, el) && el > sl) {
                    el--;
                }
                size_t col = 0;
                if (after) {
                    col = (size_t)-1;
                    for (size_t l = el + 1; l-- > sl;) {
                        if (buffer_line_length(&d->buf, l) == 0) {
                            continue;
                        }
                        long f = first_char(d, l);
                        col = min_z(col, f > 0 ? (size_t)f : 0);
                    }
                    col = col == (size_t)-1 ? 0 : col;
                }
                for (size_t l = el + 1; l-- > sl;) {
                    doc_insert(d, line_start(d, l) + col, m1, strlen(m1));
                }
            }
        }
        done = 1;
    } else if (!sel) {
        if (mark) {
            done = remove_from_start(d, line, m1) || remove_from_start(d, line, m2);
        }
        if (!done && start && end) {
            char st[16], en[16];
            snprintf(st, sizeof st, "%s ", start);
            snprintf(en, sizeof en, " %s", end);
            done = remove_from_start(d, line, st) || remove_from_start(d, line, start);
            if (done) {
                if (!remove_from_end(d, line, en)) {
                    remove_from_end(d, line, end);
                }
            }
        }
    } else {
        size_t sl = line_of(d, a), el = line_of(d, b);
        /* The start and end marks around the selection, inside its spaces. */
        if (start && end) {
            size_t p = a, q = b;
            while (p < q && (byte_at(d, p) == ' ' || byte_at(d, p) == '\t' || byte_at(d, p) == '\n')) {
                p++;
            }
            while (q > p && (byte_at(d, q - 1) == ' ' || byte_at(d, q - 1) == '\t' || byte_at(d, q - 1) == '\n')) {
                q--;
            }
            if (q >= p + strlen(start) + strlen(end) && text_at(d, p, start) && text_at(d, q - strlen(end), end)) {
                doc_remove(d, q - strlen(end), strlen(end));
                doc_remove(d, p, strlen(start));
                done = 1;
            }
        }
        if (!done && mark) {
            if (b == line_start(d, el) && el > sl) {
                el--;
            }
            int all = 1;
            for (size_t l = sl; how == TOGGLE_COMMENT && l <= el && all; l++) {
                long f = first_char(d, l);
                if (buffer_line_length(&d->buf, l) == 0) {
                    continue;
                }
                all = f >= 0 && text_at(d, line_start(d, l) + (size_t)f, m2);
            }
            if (all) {
                for (size_t l = el + 1; l-- > sl;) {
                    done = remove_from_start(d, l, m1) || remove_from_start(d, l, m2) || done;
                }
            }
        }
    }
    doc_end(d, t->cursor, t->anchor);
    if (!done && how == TOGGLE_COMMENT) {
        return comment(s, t, COMMENT);
    }
    edited(t);
    show_cursor(s, t, 0);
    return done;
}

static void copy(struct tab *t, int cut)
{
    if (mc_copy(t, cut, 0)) return;
    struct doc *d = t->doc;
    size_t a, b;
    sel_range(t, &a, &b);
    int line = !has_sel(t); /* Smart Copy Cut: the line */
    if (line) {
        size_t l = line_of(d, t->cursor);
        a = line_start(d, l);
        b = l + 1 < d->buf.lines ? line_start(d, l + 1) : line_end(d, l);
    }
    char *text = buffer_dup(&d->buf, a, b - a);
    if (!text) {
        return;
    }
    size_t n = b - a;
    if (line && (n == 0 || text[n - 1] != '\n')) {
        char *more = realloc(text, n + 2);
        if (more) {
            text = more;
            text[n++] = '\n';
        }
    }
    clipboard_set(0, text, n);
    free(text);
    if (cut && writable(d)) {
        doc_begin(d, t->cursor, t->anchor);
        doc_remove(d, a, b - a);
        t->anchor = t->cursor;
        doc_end(d, t->cursor, t->anchor);
        edited(t);
    } else if (line && !cut) {
        t->cursor = t->anchor = a; /* the cursor to the line's start, as Kate's copy */
    }
}

/* KTextEditor's paste: line ends made \n, a step of its own in undo. */
static void paste_text(int s, struct tab *t, char *text, size_t n)
{
    struct doc *d = t->doc;
    if (!writable(d) || n == 0) {
        return;
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (text[i] == '\r') {
            text[o++] = '\n';
            i += i + 1 < n && text[i + 1] == '\n';
        } else if ((unsigned char)text[i] == 0xE2 && i + 2 < n && (unsigned char)text[i + 1] == 0x80 &&
                   ((unsigned char)text[i + 2] == 0xA8 || (unsigned char)text[i + 2] == 0xA9)) {
            text[o++] = '\n'; /* U+2028, U+2029 */
            i += 2;
        } else {
            text[o++] = text[i];
        }
    }
    if (mc_paste(s, t, text, o)) return;
    doc_safe_point(d);
    doc_begin(d, t->cursor, t->anchor);
    if (has_sel(t)) {
        remove_selection(t);
    }
    doc_insert(d, t->cursor, text, o);
    t->anchor = t->cursor;
    doc_end(d, t->cursor, t->anchor);
    doc_safe_point(d);
    edited(t);
    show_cursor(s, t, 0);
}

static void say_toast(const char *msg);

static void paste(int s, struct tab *t, int primary)
{
    int fd;
    size_t size;
    int status = clipboard_get(primary, &fd, &size);
    if (status != CLIPBOARD_OK) {
        if (status != CLIPBOARD_EMPTY) {
            say_toast(clipboard_error(status));
        }
        return;
    }
    char *text = malloc(size + 1);
    size_t got = 0;
    while (text && got < size) {
        ssize_t n = pread(fd, text + got, size - got, (off_t)got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(fd);
    if (text && got == size) {
        paste_text(s, t, text, size);
    }
    free(text);
}

static void undo_redo(int s, struct tab *t, int redo)
{
    if (mc_undo_redo(s, t, redo)) return;
    size_t c, a;
    if ((redo ? doc_redo : doc_undo)(t->doc, &c, &a)) {
        t->cursor = c;
        t->anchor = a;
        edited(t);
        show_cursor(s, t, 0);
    }
}

/* The bracket at at and the one that matches it (of the same colour). */
static int match_bracket(struct doc *d, size_t at, size_t *other)
{
    int c = byte_at(d, at);
    const char *open = "([{", *close = ")]}";
    const char *o = c > 0 ? strchr(open, c) : NULL, *k = c > 0 ? strchr(close, c) : NULL;
    if (!c || (!o && !k)) {
        return 0;
    }
    int forward = o != NULL, want = forward ? close[o - open] : open[k - close], depth = 0;
    size_t line = line_of(d, at), lo = line > BRACKET_LINES ? line_start(d, line - BRACKET_LINES) : 0;
    size_t hi = line + BRACKET_LINES < d->buf.lines ? line_end(d, line + BRACKET_LINES) : doc_len(d);
    /* The colours of the range, to skip brackets in strings and comments. */
    size_t from = forward ? at : lo, to = forward ? hi : at + 1;
    uint32_t *colour = d->syntax ? colours_of(d, from, to) : NULL;
    uint32_t mine = colour ? colour[at - from] : 0;
    for (size_t p = at;;) {
        int b = byte_at(d, p);
        if (!colour || colour[p - from] == mine) {
            if (b == c) {
                depth++;
            } else if (b == want && --depth == 0) {
                *other = p;
                free(colour);
                return 1;
            }
        }
        if (forward) {
            if (++p >= hi) {
                break;
            }
        } else {
            if (p == lo) {
                break;
            }
            p--;
        }
    }
    free(colour);
    return 0;
}

static int bracket_pair_uncached(const struct tab *t, size_t *a, size_t *b)
{
    struct doc *d = t->doc;
    size_t le = line_end(d, line_of(d, t->cursor)), other;
    if (t->cursor < le && match_bracket(d, t->cursor, &other)) {
        *a = t->cursor;
        *b = other;
        return 1;
    }
    if (!d->overwrite && t->cursor > line_start(d, line_of(d, t->cursor)) && match_bracket(d, t->cursor - 1, &other)) {
        *a = t->cursor - 1;
        *b = other;
        return 1;
    }
    return 0;
}

/* The matching pair for the cursor, kept while the text, its highlighting,
 * the cursor, the overwrite mode and the theme stay the same: the search reads
 * up to BRACKET_LINES lines of colours, and drawing asks on every frame. */
static int bracket_pair(const struct tab *t, size_t *a, size_t *b)
{
    struct doc *d = t->doc;
    uint64_t epoch = d->syntax ? syntax_epoch(d->syntax) : 0;
    int light = theme_is_light();
    if (bracket_cache.doc == d && bracket_cache.syntax == d->syntax && bracket_cache.lang == d->lang &&
        bracket_cache.version == ui_of(d)->version &&
        bracket_cache.syntax_epoch == epoch && bracket_cache.cursor == t->cursor &&
        bracket_cache.overwrite == d->overwrite && bracket_cache.light == light) {
        if (bracket_cache.found) {
            *a = bracket_cache.a;
            *b = bracket_cache.b;
        }
        return bracket_cache.found;
    }
    int found = bracket_pair_uncached(t, a, b);
    bracket_cache.doc = d;
    bracket_cache.syntax = d->syntax;
    bracket_cache.lang = d->lang;
    bracket_cache.version = ui_of(d)->version;
    bracket_cache.syntax_epoch = epoch;
    bracket_cache.cursor = t->cursor;
    bracket_cache.overwrite = d->overwrite;
    bracket_cache.light = light;
    bracket_cache.found = found;
    bracket_cache.a = found ? *a : 0;
    bracket_cache.b = found ? *b : 0;
    return found;
}

/* Ctrl+6, Ctrl+Shift+6 (KateViewInternal::cursorToMatchingBracket): to
 * the other bracket (after it, when it closes), selecting with sel. */
static void to_bracket(int s, struct tab *t, int sel)
{
    if (mc_to_bracket(s, t, sel)) return;
    size_t a, b;
    if (!bracket_pair(t, &a, &b)) {
        return;
    }
    size_t to = b > a ? b + 1 : b;
    if (sel && b < a && a + 1 == t->cursor) {
        to = b;
    }
    move_to(s, t, to, sel, 0);
}

/* Up and Down by visual rows, keeping the column (m_preservedX); past the
 * first row to the line's start, past the last to its end. */
static void move_vertical(int s, struct tab *t, long rows, int sel)
{
    int width = text_width(s, t), row, x;
    place_of(t, width, t->cursor, &row, &x);
    if (t->goal < 0) {
        t->goal = x;
    }
    size_t line = line_of(t->doc, t->cursor);
    int r = row;
    move_rows(t, width, &line, &r, rows);
    size_t to;
    if (line == line_of(t->doc, t->cursor) && r == row) {
        /* At the last visible line, its end: a fold reaching the end stays closed (cursorDown). */
        to = rows < 0 ? line_start(t->doc, 0) : line_end(t->doc, line_of(t->doc, t->cursor));
        if (rows < 0 && line != 0) {
            to = t->cursor;
        }
    } else {
        to = at_column(t, width, line, r, t->goal, 0);
    }
    move_to(s, t, to, sel, 1);
}

/* PageUp and PageDown (PageUp/PageDown Moves Cursor is off): the view by a
 * page less a row, the cursor at the same place in it; at the top or the
 * bottom of the text, the cursor a page. */
static void page(int s, struct tab *t, int dir, int sel)
{
    int y, h, width = text_width(s, t), row, x;
    text_rows(s, &y, &h);
    place_of(t, width, t->cursor, &row, &x);
    if (t->goal < 0) {
        t->goal = x;
    }
    size_t tl = line_of(t->doc, t->top), before_top = t->top;
    int before_sub = t->sub;
    /* The cursor's row in the view. */
    size_t cl = line_of(t->doc, t->cursor), line = tl;
    int r = t->sub;
    long view_row = 0;
    while (view_row < h && (line < cl || (line == cl && r < row))) {
        size_t pl = line;
        int pr = r;
        move_rows(t, width, &line, &r, 1);
        if (pl == line && pr == r) {
            break;
        }
        view_row++;
    }
    line = tl;
    r = t->sub;
    move_rows(t, width, &line, &r, dir * (h - 1 > 0 ? h - 1 : 1));
    t->top = line_start(t->doc, line);
    t->sub = r;
    clamp_top(s, t);
    if (t->top == before_top && t->sub == before_sub) {
        move_vertical(s, t, dir * (h - 1 > 0 ? h - 1 : 1), sel);
        return;
    }
    line = line_of(t->doc, t->top);
    r = t->sub;
    move_rows(t, width, &line, &r, view_row);
    size_t to = at_column(t, width, line, r, t->goal, 0);
    t->cursor = to;
    if (!sel) {
        t->anchor = to;
    } else {
        primary_pending = 1;
        primary_since = now();
    }
    doc_safe_point(t->doc);
}

/* Home (Smart Home): a continuation row's start, else the first character
 * that is not a space, else (there already) the line's start. */
static void key_home(int s, struct tab *t, int sel)
{
    struct doc *d = t->doc;
    int width = text_width(s, t), shift;
    size_t line = line_of(d, t->cursor), ls = line_start(d, line);
    int n = layout(t, width, line, row_buf, MAX_ROWS, &shift), r = row_of(row_buf, n, t->cursor);
    if (r > 0 && t->cursor != row_buf[r]) {
        move_to(s, t, row_buf[r], sel, 0);
        return;
    }
    long first = first_char(d, line);
    size_t to = first < 0 || ls + (size_t)first == t->cursor ? ls : ls + (size_t)first;
    move_to(s, t, to, sel, 0);
}

/* End: a wrapped row's end, then the line's; there already (Smart End),
 * after its last character that is not a space. */
static void key_end(int s, struct tab *t, int sel)
{
    struct doc *d = t->doc;
    int width = text_width(s, t), shift;
    size_t line = line_of(d, t->cursor), le = line_end(d, line);
    int n = layout(t, width, line, row_buf, MAX_ROWS, &shift), r = row_of(row_buf, n, t->cursor);
    if (r + 1 < n) {
        size_t end = buffer_prev_cluster(&d->buf, row_buf[r + 1]);
        if (t->cursor != end) {
            move_to(s, t, end, sel, 0);
            return;
        }
    }
    size_t to = le;
    if (t->cursor == le) {
        while (to > line_start(d, line) && (byte_at(d, to - 1) == ' ' || byte_at(d, to - 1) == '\t')) {
            to--;
        }
    }
    move_to(s, t, to, sel, 0);
}

/* Left and Right: a character cluster, over line ends. */
static void key_left_right(int s, struct tab *t, int right, int sel)
{
    struct doc *d = t->doc;
    size_t to = right ? buffer_next_cluster(&d->buf, t->cursor) : buffer_prev_cluster(&d->buf, t->cursor);
    move_to(s, t, to, sel, 0); /* over a fold it unfolds, as WrappingCursor and ensureLineIsVisible */
}

/* Alt+Home, Alt+End: the first or last row shown. */
static void view_edge(int s, struct tab *t, int bottom, int sel)
{
    int y, h, width = text_width(s, t);
    text_rows(s, &y, &h);
    size_t line = line_of(t->doc, t->top);
    int r = t->sub;
    if (bottom) {
        move_rows(t, width, &line, &r, h - 1);
    }
    if (t->goal < 0) {
        int row, x;
        place_of(t, width, t->cursor, &row, &x);
        t->goal = x;
    }
    move_to(s, t, at_column(t, width, line, r, t->goal, 0), sel, 1);
}

/* Ctrl+Up, Ctrl+Down, the wheel: the view only. */
static void scroll_rows(int s, struct tab *t, long rows)
{
    size_t line = line_of(t->doc, t->top);
    int r = t->sub;
    move_rows(t, text_width(s, t), &line, &r, rows);
    t->top = line_start(t->doc, line);
    t->sub = r;
    clamp_top(s, t);
}

/*
 * The bars (KateSearchBar, KateGotoBar).
 */

static void field_set(struct field *f, const char *text)
{
    field_init(f);
    ui_edit_reset(&f->edit, text);
}

/* Leave Kate's Ctrl+W/K/D/U/E and Alt mnemonics to the editor. */
static int field_key(struct field *f, int key, int mods, int *changed)
{
    field_init(f);
    *changed = 0;
    int act = key_meaning(key, mods);
    if ((mods & KEYS_ALT) || ((mods & KEYS_CTRL) && act != ACT_SELECT_ALL && act != ACT_PASTE &&
        key != K_LEFT && key != K_RIGHT && key != K_BOL && key != K_EOL && key != K_DEL) ||
        (key == K_DEL && (mods & KEYS_SHIFT))) return 0;
    char before[sizeof f->s];
    memcpy(before, f->s, sizeof before);
    struct ui_input in = { .key = key, .mods = mods, .action = act };
    int taken = ui_edit_step(&f->edit, &in);
    *changed = strcmp(before, f->s) != 0;
    return taken;
}

static int bar_settings(void)
{
    return bar_kind == BAR_FIND || bar_kind == BAR_POWER ? bar_kind : bar.last;
}

static int search_mode(void)
{
    return bar_settings() == BAR_POWER ? bar.mode : SEARCH_PLAIN;
}

static int search_case(void)
{
    return bar_settings() == BAR_POWER ? bar.power_case : bar.inc_case;
}

static int pattern_ok(void)
{
    int mode = search_mode(), match_case = search_case();
    if (!bar.find.s[0] || (mode == SEARCH_WORDS && !search_valid(bar.find.s, mode))) return 0;
    if (mode != bar.s.mode || match_case != bar.s.match_case || strcmp(bar.compiled, bar.find.s)) {
        strcpy(bar.compiled, bar.find.s);
        search_compile(&bar.s, bar.compiled, mode, match_case);
    }
    return bar.s.re != NULL;
}

/* Report an invalid pattern when a search is requested, not while drawing. */
static int compile_pattern(void)
{
    if (pattern_ok()) return 0;
    if (search_mode() == bar.s.mode && bar.find.s[0] && !strcmp(bar.compiled, bar.find.s) && bar.s.error[0]) {
        snprintf(bar.error, sizeof bar.error, _("Invalid regular expression: %.120s"), bar.s.error);
        bar.match = MATCH_INVALID;
    }
    return -1;
}

static void clear_highlights(struct doc *d)
{
    struct docui *u = ui_of(d);
    free(u->hl);
    u->hl = NULL;
    u->nhl = 0;
    u->hl_gen++;
}

static void close_bar(void)
{
    struct tab *t = cur_tab();
    if (t) {
        clear_highlights(t->doc);
    }
    if (bar_kind == BAR_FIND || bar_kind == BAR_POWER) {
        bar.last = bar_kind;
    }
    bar_kind = BAR_NONE;
    bar.focus = FOCUS_VIEW;
}

/* The match selected, the cursor at its end (selectRange). */
static void select_match(int s, struct tab *t, size_t a, size_t b)
{
    t->anchor = a;
    t->cursor = b;
    t->goal = -1;
    doc_safe_point(t->doc);
    show_cursor(s, t, 1);
}

/* onIncPatternChanged: from where the search started, else from the top. */
static void inc_search(int s)
{
    struct tab *t = tab_of(s);
    if (!t) {
        return;
    }
    clear_highlights(t->doc);
    if (!bar.find.s[0]) {
        t->cursor = t->anchor = min_z(bar.inc_start, doc_len(t->doc));
        bar.match = MATCH_NOTHING;
        return;
    }
    if (compile_pattern() < 0) {
        return;
    }
    size_t a, b, len = doc_len(t->doc);
    int found = search_find(&bar.s, &t->doc->buf, min_z(bar.inc_start, len), 0, 0, len, &a, &b), wrapped = 0;
    if (!found) {
        found = search_find(&bar.s, &t->doc->buf, 0, 0, 0, len, &a, &b);
        wrapped = found;
    }
    if (found) {
        select_match(s, t, a, b);
        bar.match = wrapped ? MATCH_WRAPPED_BOTTOM : MATCH_FOUND;
    } else {
        bar.match = MATCH_MISMATCH;
    }
}

/* The search's range for the selection only (Search in the selection only). */
static void search_range(struct tab *t, size_t *lo, size_t *hi)
{
    *lo = 0;
    *hi = doc_len(t->doc);
    if (bar_settings() == BAR_POWER && bar.selection_only) {
        struct docui *u = ui_of(t->doc);
        *lo = u->scope_valid ? min_z(u->scope_lo, *hi) : 0;
        *hi = u->scope_valid ? min_z(u->scope_hi, *hi) : 0;
    }
}

/* What Find, Replace, Find All and Replace All search in space s: its tab,
 * the pattern compiled (edit: the document writable too), the highlights
 * cleared and the range [*lo, *hi); NULL when there is nothing to search
 * (Search in the selection only without a selection: Not found). */
static struct tab *search_setup(int s, int edit, size_t *lo, size_t *hi)
{
    struct tab *t = tab_of(s);
    if (!t || compile_pattern() < 0 || (edit && !writable(t->doc))) {
        return NULL;
    }
    clear_highlights(t->doc);
    search_range(t, lo, hi);
    if (bar_settings() == BAR_POWER && bar.selection_only && !ui_of(t->doc)->scope_valid) {
        bar.match = MATCH_MISMATCH;
        return NULL;
    }
    return t;
}

/* findOrReplace: the next match from the cursor (past a selected match, which
 * is replaced first when replacing), wrapping around to the other end. */
static void find_or_replace(int s, int backwards, const char *replacement)
{
    size_t lo, hi, a, b, sa, sb;
    struct tab *t = search_setup(s, 0, &lo, &hi);
    if (!t) {
        return;
    }
    struct doc *d = t->doc;
    int sel = has_sel(t), only = bar_settings() == BAR_POWER && bar.selection_only;
    sel_range(t, &sa, &sb);
    size_t from = backwards ? (sel ? sb : t->cursor) : (sel ? sa : t->cursor);
    int found = search_find(&bar.s, &d->buf, from, backwards, lo, hi, &a, &b);
    size_t after_a = 0, after_b = 0;
    int replaced = 0;
    if (found && sel && a == sa && b == sb) {
        if (replacement && writable(d)) {
            size_t n;
            char *text = search_replacement(&bar.s, &d->buf, replacement, ++bar.counter, &n);
            if (text) {
                doc_begin(d, t->cursor, t->anchor);
                doc_remove(d, a, b - a);
                doc_insert(d, a, text, n);
                t->cursor = t->anchor = a + n;
                doc_end(d, t->cursor, t->anchor);
                doc_safe_point(d);
                free(text);
                after_a = a;
                after_b = a + n;
                replaced = 1;
                hi = hi - (b - a) + n;
                if (only) {
                    search_range(t, &lo, &hi);
                }
            } else {
                post(d, NOTE_ERROR, 0, 5, "%s", _("Replace failed: not enough memory. No text was changed."));
            }
        }
        from = backwards ? (replaced ? after_a : sa) : (replaced ? after_b : sb);
        found = backwards ? search_find(&bar.s, &d->buf, from, 1, lo, from, &a, &b) :
                            search_find(&bar.s, &d->buf, from, 0, lo, hi, &a, &b);
    } else if (found && a == b && b == t->cursor) {
        /* An empty match where the cursor is: one character on. */
        from = backwards ? buffer_prev_char(&d->buf, a) : buffer_next_char(&d->buf, a);
        found = from != a && search_find(&bar.s, &d->buf, from, backwards, lo, hi, &a, &b);
    }
    int wrapped = 0;
    if (!found && !(replaced && only)) {
        wrapped = 1;
        post(d, NOTE_INFO, 0, 2.0, "%s", _("Search wrapped")); /* showSearchWrappedHint */
        found = search_find(&bar.s, &d->buf, backwards ? hi : lo, backwards, lo, hi, &a, &b);
    }
    if (found) {
        select_match(s, t, a, b);
    }
    bar.match = !found ? MATCH_MISMATCH : !wrapped ? MATCH_FOUND : backwards ? MATCH_WRAPPED_TOP : MATCH_WRAPPED_BOTTOM;
    bar.inc_start = t->cursor;
    if (replaced) {
        struct docui *u = ui_of(d);
        u->hl = malloc(2 * sizeof *u->hl);
        if (u->hl) {
            u->hl[0] = after_a;
            u->hl[1] = after_b;
            u->nhl = 1;
            u->hl_gen++;
            u->hl_replace = 1;
        }
    }
}

struct edit_matches {
    struct buffer *buf;
    size_t n, cap;
    size_t *hl;
    struct replacement *edits;
    int replace;
};

static int collect_match(struct search *s, size_t a, size_t b, void *data)
{
    struct edit_matches *m = data;
    if (!m->replace && m->n >= MAX_HIGHLIGHT) {
        /* Count the rest without keeping highlights that cannot be drawn. */
        m->n++;
        return 0;
    }
    if (m->n == m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 256;
        void *next = reallocarray(m->replace ? (void *)m->edits : m->hl, cap,
                                  m->replace ? sizeof *m->edits : 2 * sizeof *m->hl);
        if (!next) return -1;
        if (m->replace) m->edits = next;
        else m->hl = next;
        m->cap = cap;
    }
    if (m->replace) {
        size_t len;
        char *text = search_replacement(s, m->buf, bar.replace.s, (int)m->n + 1, &len);
        if (!text) return -1;
        m->edits[m->n] = (struct replacement){ a, b - a, text, len };
    } else {
        m->hl[2 * m->n] = a;
        m->hl[2 * m->n + 1] = b;
    }
    m->n++;
    return 0;
}

/* Find All and Replace All consume the same matches. Replacements are
 * prepared with live captures before making any change, in one undo step. */
static void search_all(int s, int replace)
{
    size_t lo, hi;
    struct tab *t = search_setup(s, replace, &lo, &hi);
    if (!t) return;
    struct doc *d = t->doc;
    struct edit_matches m = { .buf = &d->buf, .replace = replace };
    int failed = search_each(&bar.s, m.buf, lo, hi, collect_match, &m);
    size_t nhl = min_z(m.n, MAX_HIGHLIGHT);
    if (replace && m.n) {
        if (!failed) {
            doc_begin(d, t->cursor, t->anchor);
            failed = doc_replace_many(d, m.edits, m.n);
            if (!failed) t->anchor = t->cursor;
            doc_end(d, t->cursor, t->anchor);
        }
        for (size_t i = 0; i < m.n; i++) free((char *)m.edits[i].text);
        if (!failed) {
            m.hl = malloc(2 * nhl * sizeof *m.hl);
            for (size_t i = 0; m.hl && i < nhl; i++) {
                m.hl[2 * i] = m.edits[i].at; /* now the replacements' places */
                m.hl[2 * i + 1] = m.edits[i].at + m.edits[i].len;
            }
            doc_safe_point(d); /* never merged with what follows */
            edited(t);
            clear_highlights(d);
        }
    }
    free(m.edits);
    if (failed && replace) {
        post(d, NOTE_ERROR, 0, 5, "%s", _("Replace All failed: not enough memory. No text was changed."));
        bar.match = MATCH_MISMATCH;
        return;
    }
    struct docui *u = ui_of(d);
    u->hl = m.hl;
    u->nhl = m.hl ? nhl : 0;
    u->hl_gen++;
    u->hl_replace = replace;
    post(d, NOTE_POSITIVE, 0, 3.0, replace ? P_("%zu replacement made", "%zu replacements made", m.n) :
                                          P_("%zu match found", "%zu matches found", m.n), m.n);
    bar.match = m.n ? MATCH_FOUND : MATCH_MISMATCH;
}

/* Ctrl+F (enterIncrementalMode) and Ctrl+R (enterPowerMode): the pattern
 * from a selection on one line, else the bar's, else the word at the
 * cursor; all of it selected in its field. */
static void open_search(int power)
{
    struct tab *t = cur_tab();
    if (!t) {
        return;
    }
    struct doc *d = t->doc;
    size_t a, b;
    sel_range(t, &a, &b);
    int was = bar_kind;
    if (has_sel(t) && line_of(d, a) == line_of(d, b)) {
        char *text = buffer_dup(&d->buf, a, b - a);
        if (text) {
            field_set(&bar.find, text);
            free(text);
        }
    } else if (!(was == BAR_FIND || was == BAR_POWER) || !bar.find.s[0]) {
        size_t wa, wb;
        word_at(d, t->cursor, &wa, &wb);
        char *text = buffer_dup(&d->buf, wa, wb - wa);
        if (text) {
            field_set(&bar.find, text);
            free(text);
        }
    }
    bar_kind = power ? BAR_POWER : BAR_FIND;
    bar.focus = FOCUS_BAR;
    bar.item = ITEM_FIND;
    field_init(&bar.find);
    bar.find.edit.anchor = 0;
    bar.find.edit.caret = strlen(bar.find.s);
    bar.match = MATCH_NOTHING;
    bar.inc_start = has_sel(t) ? a : t->cursor;
    if (power) {
        struct docui *u = ui_of(d);
        u->scope_valid = has_sel(t);
        u->scope_lo = a;
        u->scope_hi = b;
        bar.selection_only = has_sel(t) && line_of(d, a) != line_of(d, b);
    } else if (bar.find.s[0]) {
        inc_search(active);
    }
}

static void open_goto(void)
{
    struct tab *t = cur_tab();
    if (!t) {
        return;
    }
    char num[32];
    snprintf(num, sizeof num, "%zu", line_of(t->doc, t->cursor) + 1);
    field_set(&bar.line, num);
    bar.line.edit.anchor = 0;
    bar_kind = BAR_GOTO;
    bar.focus = FOCUS_BAR;
    bar.item = ITEM_LINE;
}

/* KateGotoBar::gotoLine: N is line N, 0 the first, -N the Nth from the end;
 * the cursor at its start. */
static void go_to_line(int s)
{
    struct tab *t = tab_of(s);
    if (!t) {
        return;
    }
    long lines = (long)t->doc->buf.lines, v = strtol(bar.line.s, NULL, 10);
    v = v < -lines ? -lines : v > lines ? lines : v;
    if (v < 0) {
        v += lines;
    } else if (v > 0) {
        v--;
    }
    close_bar();
    t->cursor = t->anchor = line_start(t->doc, (size_t)v);
    t->goal = -1;
    doc_safe_point(t->doc);
    show_cursor(s, t, 1);
}

/* Ctrl+H, Ctrl+Shift+H (findSelectedForwards): the word at the cursor if
 * nothing is selected, else the next match of the selection, its case. */
static void find_selected(int s, int backwards)
{
    struct tab *t = tab_of(s);
    if (!t) {
        return;
    }
    struct doc *d = t->doc;
    if (!has_sel(t)) {
        size_t a, b;
        word_at(d, t->cursor, &a, &b);
        t->anchor = a;
        t->cursor = b;
        return;
    }
    size_t a, b;
    sel_range(t, &a, &b);
    char *text = buffer_dup(&d->buf, a, b - a);
    if (!text) {
        return;
    }
    struct search one = { 0 };
    if (search_compile(&one, text, SEARCH_PLAIN, 1) == 0) {
        size_t ma, mb, len = doc_len(d);
        int found = backwards ? (a > 0 && search_find(&one, &d->buf, a, 1, 0, a, &ma, &mb)) :
                                search_find(&one, &d->buf, b, 0, 0, len, &ma, &mb);
        if (!found) {
            found = search_find(&one, &d->buf, backwards ? len : 0, backwards, 0, len, &ma, &mb);
        }
        if (found) {
            select_match(s, t, ma, mb);
        }
    }
    search_free(&one);
    free(text);
}

static void cycle_focus(int dir)
{
    int ring[G_N_ELEMENTS(bar_controls)], n = 0, at = 0;
    for (size_t i = 0; i < G_N_ELEMENTS(bar_controls); i++) if (bar_controls[i].modes & (1u << bar_kind)) {
        if (bar_controls[i].id == bar.item) at = n;
        ring[n++] = bar_controls[i].id;
    }
    if (n) bar.item = ring[(at + dir + n) % n];
}

static void set_mode(int mode)
{
    bar.mode = mode;
    if (mode == SEARCH_REGEX) {
        bar.power_case = 1; /* Kate: a regular expression matches case */
    }
    bar.match = MATCH_NOTHING;
}

/* A bar's item chosen (Enter, Space, a click). */
static void bar_activate(int item, int mods)
{
    switch (item) {
    case ITEM_FIND:
        find_or_replace(active, (mods & KEYS_SHIFT) != 0, NULL);
        if (mods & KEYS_CTRL) {
            close_bar();
        }
        break;
    case ITEM_NEXT:
    case ITEM_PREV:
        if (pattern_ok()) {
            find_or_replace(active, item == ITEM_PREV, NULL);
        }
        break;
    case ITEM_REPLACE:
    case ITEM_REPLACE_ONE:
        if (pattern_ok()) {
            find_or_replace(active, 0, bar.replace.s);
        }
        break;
    case ITEM_REPLACE_ALL:
    case ITEM_FIND_ALL:
        if (pattern_ok()) search_all(active, item == ITEM_REPLACE_ALL);
        break;
    case ITEM_MODE:
        set_mode((bar.mode + 1) % 4);
        break;
    case ITEM_CASE:
        if (bar_kind == BAR_FIND) {
            bar.inc_case = !bar.inc_case;
            inc_search(active); /* onMatchCaseToggled */
        } else {
            bar.power_case = !bar.power_case;
            bar.match = MATCH_NOTHING;
        }
        break;
    case ITEM_SELECTION:
        bar.selection_only = !bar.selection_only;
        if (bar.selection_only) {
            struct tab *t = cur_tab();
            if (t) {
                struct docui *u = ui_of(t->doc);
                u->scope_valid = has_sel(t);
                sel_range(t, &u->scope_lo, &u->scope_hi);
            }
        }
        break;
    case ITEM_POWER:
        open_search(1);
        break;
    case ITEM_LINE:
    case ITEM_GO:
        go_to_line(active);
        break;
    }
}

/* A key while a bar has the focus: 1 if the bar took it. */
static int bar_key(int key, int mods)
{
    struct field *f = bar_field(bar.item);
    int act = key_meaning(key, mods);
    if (act == ACT_CANCEL) {
        close_bar();
        return 1;
    }
    if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) {
        cycle_focus(act == ACT_PREV_FIELD ? -1 : 1);
        return 1;
    }
    if (mods == KEYS_ALT && key < 0x80 && key > 0) {
        int k = tolower(key);
        if (bar_kind == BAR_POWER) {
            switch (k) {
            case 'd': bar.item = ITEM_FIND; return 1;
            case 'l': bar.item = ITEM_REPLACE; return 1;
            case 'm': set_mode((bar.mode + 1) % 4); bar.item = ITEM_MODE; return 1;
            case 'r': bar_activate(ITEM_REPLACE_ONE, 0); return 1;
            case 'a': bar_activate(ITEM_REPLACE_ALL, 0); return 1;
            case 'f': bar_activate(ITEM_FIND_ALL, 0); return 1;
            }
        } else if (bar_kind == BAR_FIND && k == 'i') {
            bar.item = ITEM_FIND;
            return 1;
        }
    }
    if (key == '\n') {
        bar_activate(bar.item, mods);
        return 1;
    }
    if (f) {
        int changed;
        if (bar.item == ITEM_LINE && keys_typed(key) && !(mods & (KEYS_CTRL | KEYS_ALT)) &&
            !goto_digit((uint32_t)key, NULL)) return 1; /* a spin box: numbers only */
        if (field_key(f, key, mods, &changed)) {
            if (changed && bar.item == ITEM_FIND) {
                if (bar_kind == BAR_FIND) {
                    inc_search(active);
                } else {
                    bar.match = MATCH_NOTHING; /* onPowerPatternChanged */
                }
            }
            return 1;
        }
        return 0;
    }
    if (key == ' ' && !(mods & (KEYS_CTRL | KEYS_ALT))) {
        bar_activate(bar.item, 0);
        return 1;
    }
    if (bar.item == ITEM_MODE && (key == K_UP || key == K_DOWN)) {
        set_mode((bar.mode + (key == K_DOWN ? 1 : 3)) % 4);
        return 1;
    }
    return 0;
}

/* F3, Shift+F3: with the bar's pattern, or the incremental bar opened. */
static void find_next(int backwards)
{
    if (!bar.find.s[0]) {
        open_search(0);
        return;
    }
    find_or_replace(active, backwards, NULL);
}

/*
 * Dialogs (KMessageBox's, over the picture until answered) and a line
 * typed for a file's name.
 */

static void say_toast(const char *msg)
{
    snprintf(toast, sizeof toast, "%s", msg);
    toast_until = now() + 0.8;
    ui_dirty = 1;
}

static void modal_underlay(void *arg)
{
    draw_frame(arg != NULL);
}

static int edit_modal_wait(void *arg)
{
    (void)arg;
    int key = key_poll_timeout(-1, -1);
    quit_key(key, keys_modifiers());
    return key;
}

static int ask(const char *title, const char *text, const char *const *buttons, int n, int def, int cancel)
{
    int cols = screen_cols(), width = cols * 3 / 5;
    struct ui_buttons dialog = { .title = title, .text = text, .buttons = buttons, .n = n,
        .def = def, .cancel = cancel, .width = width > 50 ? width : cols - 2,
        .flags = UI_ASK_CENTER | UI_ASK_MNEMONIC | UI_ASK_OUTSIDE_CANCEL,
        .modal = { .wait = edit_modal_wait, .underlay = modal_underlay } };
    int choice = ui_ask_buttons_run(&dialog);
    return choice == UI_FORM_QUIT ? cancel : choice;
}

static int prompt_ime(const struct ui_input *in, const char **commit, const char **notice, void *arg)
{
    (void)arg;
    if (ime_action(in->key, notice)) return 1;
    int taken = ime_process_key(in->key);
    *commit = ime_get_commit();
    return taken || (*commit && **commit);
}

static void prompt_notice(int status, const char *msg, void *arg)
{
    (void)status;
    (void)arg;
    say_toast(msg);
}

static int prompt_line(const char *label, struct field *f)
{
    static const struct ui_edit_spec spec = {
        .flags = UI_EDIT_RANGE | UI_EDIT_PASTE | UI_EDIT_IME, .ime = prompt_ime, .notice = prompt_notice,
    };
    preview_hide();
    language_hover_cancel();
    ime_set_focus(1);
    struct ui_prompt p = { .title = label, .select_all = f->edit.anchor != f->edit.caret, .edit = &spec, .arg = f,
        .modal = { .wait = edit_modal_wait, .underlay = modal_underlay } };
    int ok = ui_prompt_line(&p, f->s, sizeof f->s) == 1;
    draw();
    return ok;
}

static void error_box(const char *text)
{
    const char *const ok[] = { _("&OK") };
    ask(_("Error"), text, ok, 1, 0, 0);
}

/*
 * Files: opening, saving, closing, and what happens to them on disk.
 */

/* The folder of d's file watched (inotify), as the user. */
static void watch(struct doc *d)
{
    if (ino < 0 || !d->path[0] || d->watch >= 0) {
        return;
    }
    char target[PATH_MAX];
    file_as_user(1);
    file_resolve(d->path, target, sizeof target);
    char *slash = strrchr(target, '/');
    if (slash) {
        *slash = '\0';
        d->watch = inotify_add_watch(ino, target[0] ? target : "/",
                                     IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE | IN_CREATE);
    }
    file_as_user(0);
}

static void unwatch(struct doc *d)
{
    if (d->watch < 0) {
        return;
    }
    int shared = 0;
    for (int i = 0; i < ndocs; i++) {
        shared |= docs[i] != d && docs[i]->watch == d->watch;
    }
    if (!shared && ino >= 0) {
        inotify_rm_watch(ino, d->watch);
    }
    d->watch = -1;
}

static const char *display_path(const struct doc *d)
{
    return d->path[0] ? d->path : _("Untitled");
}

/* d's file read again into it (TextBuffer::load), with KTextEditor's
 * messages for what was found. 0, or -1 if it could not be read. */
static int load(struct doc *d)
{
    struct docui *u = ui_of(d);
    char *text;
    size_t len, longest;
    struct stat st;
    uint8_t digest[DIGEST_SIZE];
    struct file_format format;
    int flags, err = file_load_encoding(d->path, &text, &len, &format, &flags, &st, digest, u->limit, &longest,
                                        u->reopen_encoding - 1);
    if (err) {
        struct note *n = post(d, NOTE_ERROR, 1, 0,
                              _("The file %s could not be loaded, as it was not possible to read from it.<br />"
                                "Check if you have read access to this file."), display_path(d));
        n->actions[n->nactions++] = MSG_TRY_AGAIN;
        n->actions[n->nactions++] = MSG_CLOSE;
        say("edit: %s: %s", d->path, strerror(err));
        return -1;
    }
    if (doc_take_text(d, text, len) < 0) {
        post(d, NOTE_ERROR, 1, 0, _("No memory to load %s."), display_path(d));
        return -1;
    }
    lines_loaded(d);
    for (int i = u->nnotes - 1; i >= 0; i--) {
        if (u->notes[i].above) drop_note(d, i);
    }
    d->readonly = 0;
    d->format = format;
    d->st = st;
    d->flags = flags;
    u->scope_valid = 0;
    u->longest = longest;
    memcpy(d->digest, digest, sizeof digest);
    if (!st.st_ino) {
        post(d, NOTE_INFO, 1, 1.0, "%s", _("New file"));
    }
    if (flags & FILE_BROKEN) {
        d->readonly = 1;
        struct note *n = post(d, NOTE_WARNING, 1, 0,
             _("The file %s was opened with %s encoding but contained invalid characters.<br />"
               "It is set to read-only mode, as saving might destroy its content.<br />"
               "Reopen with the correct encoding, or explicitly enable read-write mode to edit these bytes."),
             display_path(d), file_encoding_name(&d->format));
        n->actions[n->nactions++] = MSG_REOPEN_ENCODING;
        n->actions[n->nactions++] = MSG_READ_WRITE;
    }
    if (flags & FILE_WRAPPED) {
        d->readonly = 1;
        struct note *n = post(d, NOTE_WARNING, 1, 0,
                              _("The file %s was opened and contained lines longer than the configured Line Length "
                                "Limit (%zu characters).<br />The longest of those lines was %zu characters long<br/>"
                                "Those lines were wrapped and the document is set to read-only mode, as saving will "
                                "modify its content."), display_path(d), u->limit, longest);
        n->actions[n->nactions++] = MSG_RAISE_LIMIT;
        n->actions[n->nactions++] = MSG_CLOSE;
    }
    d->disk = d->disk_shown = DISK_NONE;
    doc_detect_syntax(d);
    if (d->lang >= 0 && !d->syntax) {
        say("edit: %s: no highlighting: %s", d->path, d->syntax_why);
    }
    return 0;
}

/* documentReload: the text again, undo cleared, each view's cursor kept at
 * its line and column. */
static void reload(struct doc *d)
{
    size_t lines[MAX_SPACES], cols[MAX_SPACES];
    for (int s = 0; s < nspaces; s++) {
        int i = tab_index(s, d);
        if (i >= 0) {
            doc_line_col(d, spaces[s].tabs[i].cursor, &lines[s], &cols[s]);
        }
    }
    /* The marks stay on their lines (documentReload). */
    struct anchors *bm = &ui_of(d)->bookmarks;
    size_t nmarks = bm->n, *marks = nmarks ? malloc(nmarks * sizeof *marks) : NULL;
    for (size_t i = 0; marks && i < nmarks; i++) {
        marks[i] = line_of(d, bm->at[i]);
    }
    unwatch(d);
    load(d);
    watch(d);
    for (size_t i = 0; marks && i < nmarks; i++) {
        if (marks[i] < d->buf.lines) {
            bookmark_set(d, marks[i], 1);
        }
    }
    free(marks);
    for (int s = 0; s < nspaces; s++) {
        int i = tab_index(s, d);
        if (i >= 0) {
            struct tab *t = &spaces[s].tabs[i];
            size_t l = lines[s] < d->buf.lines ? lines[s] : d->buf.lines - 1;
            t->cursor = t->anchor = line_start(d, l) + min_z(cols[s], buffer_line_length(&d->buf, l));
            t->cursor = t->anchor = buffer_prev_cluster(&d->buf, buffer_next_cluster(&d->buf, t->cursor)) == t->cursor ?
                                    t->cursor : buffer_prev_cluster(&d->buf, t->cursor);
            clamp_top(s, t);
        }
    }
}

/* Public action hooks within this translation unit: menus and warning
 * buttons call the same controls, including cancellation and safety checks. */
static void reopen_encoding(struct doc *d)
{
    if (!d || !d->path[0]) return;
    struct field choice = { 0 };
    const char *current = file_encoding_name(&d->format);
    field_set(&choice, current);
    choice.edit.anchor = 0;
    if (!prompt_line(_("Reopen encoding: Auto, UTF-8, UTF-16LE, UTF-16BE, GB18030, ISO-8859-1, WINDOWS-1252"), &choice)) return;
    int encoding = -2;
    if (strcasecmp(choice.s, "Auto") == 0) encoding = -1;
    for (int i = 0; i < ENC_COUNT; i++) {
        struct file_format f = { .encoding = i };
        if (strcasecmp(choice.s, file_encoding_name(&f)) == 0) encoding = i;
    }
    if (encoding == -2) {
        error_box(_("Unknown encoding. Choose one of the encodings listed in the prompt."));
        return;
    }
    if (doc_modified(d)) {
        const char *const go[] = { _("&Discard Changes and Reload"), _("&Cancel") };
        if (ask(_("Reopen with Encoding"), _("Reloading discards unsaved changes. Continue?"), go, 2, 1, 1) != 0) return;
    }
    ui_of(d)->reopen_encoding = encoding + 1;
    reload(d);
}

static void toggle_readonly(struct doc *d)
{
    if (!d) return;
    if (d->readonly && (d->flags & (FILE_BROKEN | FILE_WRAPPED))) {
        const char *const go[] = { _("Enable Read-&Write Mode"), _("&Cancel") };
        if (ask(_("Possible Data Loss"), _("This document contains invalid encoded bytes or lines wrapped while loading.\n"
                "Saving may change its content. Reopen with the correct encoding or raise the line limit instead.\n"
                "Enable editing anyway?"), go, 2, 1, 1) != 0) return;
    }
    d->readonly = !d->readonly;
    if (!d->readonly) drop_notes_with(d, MSG_READ_WRITE);
}

static struct doc *doc_for_path(const char *path)
{
    for (int i = 0; i < ndocs; i++) {
        if (docs[i]->path[0] && strcmp(docs[i]->path, path) == 0) {
            return docs[i];
        }
    }
    return NULL;
}

/* An absolute path for a file named on the command line. */
static void absolute(const char *path, char *out, size_t size)
{
    char real[PATH_MAX], dir[PATH_MAX];
    if (realpath(path, real)) {
        snprintf(out, size, "%s", real);
        return;
    }
    if (path[0] == '/' || !getcwd(dir, sizeof dir)) {
        snprintf(out, size, "%s", path);
    } else {
        if (snprintf(out, size, "%s/%s", dir, path) >= (int)size) {
            snprintf(out, size, "%s", path); /* too long to join: as given */
        }
    }
}

/* The project of the active document shown in the tree, its file selected. */
static void follow_project(void)
{
    struct tab *t = cur_tab();
    if (!t || !t->doc->path[0]) {
        return;
    }
    struct docui *u = ui_of(t->doc);
    if (!u->project) {
        u->project = project_for(t->doc->path);
    }
    if (u->project) {
        if (project != u->project) tree_top = 0;
        project = u->project;
        refresh_project();
        struct node *n = node_find(project, t->doc->path);
        int count = tree_rows(project, tree_nodes, tree_depth, 8192);
        for (int i = 0; n && i < count; i++) {
            if (tree_nodes[i] == n) {
                tree_sel = i;
            }
        }
        tree_clamp(1);
    }
}

/* KateViewManager::openUrl in the active space: a file already open is
 * shown; a single unmodified Untitled document is replaced. */
static struct doc *open_file(const char *path)
{
    char abs[PATH_MAX];
    absolute(path, abs, sizeof abs);
    struct doc *d = doc_for_path(abs);
    if (d) {
        show_doc(active, d);
        follow_project();
        return d;
    }
    struct doc *replace = NULL;
    if (nspaces == 1 && spaces[0].ntabs == 1) {
        struct doc *o = spaces[0].tabs[0].doc;
        if (!doc_modified(o) && !o->path[0] && doc_in_spaces(o) == 1) {
            replace = o;
        }
    }
    d = new_doc();
    if (!d) {
        return NULL;
    }
    snprintf(d->path, sizeof d->path, "%s", abs);
    update_name(d);
    load(d);
    watch(d);
    show_doc(active, d);
    if (replace) {
        int i = tab_index(active, replace);
        if (i >= 0) {
            drop_tab(active, i);
        }
        free_doc(replace);
        show_doc(active, d);
    }
    language_opened(d);
    follow_project();
    return d;
}

/* save() writes at once: 0 when the file was written, -1 when it was not (the
 * reason is shown). Format on Save follows a successful write, as in Kate
 * (language_saved), so close and quit go on as soon as the write succeeded. */
static int save_as(struct doc *d);
static int query_close(struct doc *d);

/* documentSave: Save As for a document without a file (or read-only). */
static int save(struct doc *d)
{
    if (!d->path[0] || d->readonly) {
        return save_as(d);
    }
    if (d->disk != DISK_NONE) {
        const char *const go[] = { _("Save Nevertheless"), _("&Cancel") };
        char text[PATH_MAX + 400];
        const char *why;
        if (d->disk == DISK_DELETED) {
            why = doc_modified(d) ?
                _("The file '%s' was deleted or moved on disk.\n\nDo you really want to save this file? Both your open file and the file on disk were changed. There could be some data lost.") :
                _("The file '%s' was deleted or moved on disk.\n\nDo you really want to save this unmodified file? You could overwrite changed data in the file on disk.");
        } else {
            why = doc_modified(d) ?
                _("The file '%s' was modified on disk.\n\nDo you really want to save this file? Both your open file and the file on disk were changed. There could be some data lost.") :
                _("The file '%s' was modified on disk.\n\nDo you really want to save this unmodified file? You could overwrite changed data in the file on disk.");
        }
        snprintf(text, sizeof text, why, d->path);
        if (ask(doc_modified(d) ? _("Possible Data Loss") : _("Trying to Save Unmodified File"), text, go, 2, 0, 1) != 0) {
            return -1;
        }
    }
    save_cleanups(d); /* Remove Spaces, then Newline at End of File, as one edit */
    struct stat st;
    char final[PATH_MAX];
    uint8_t digest[DIGEST_SIZE];
    int err = file_save(d->path, buffer_text(&d->buf), doc_len(d), &d->format, &st, final, sizeof final, digest);
    if (err) {
        char text[PATH_MAX + 400];
        snprintf(text, sizeof text,
                 _("The document could not be saved, as it was not possible to write to %s.\nCheck that you have write "
                   "access to this file or that enough disk space is available.\nThe original file may be lost or "
                   "damaged. Don't quit the application until the file is successfully written."), d->path);
        say("edit: saving %s: %s", d->path, strerror(err));
        error_box(text);
        return -1;
    }
    d->st = st;
    memcpy(d->digest, digest, sizeof digest);
    doc_mark_saved(d);
    lines_saved(d);
    d->disk = d->disk_shown = DISK_NONE;
    drop_notes_with(d, MSG_IGNORE);
    say("edit: saved %s", final);
    language_saved(d);
    return 0;
}

/* documentSaveAs: a folder (files_pick), then the name; a file that is there
 * replaced only when the user says so. */
static int save_as(struct doc *d)
{
    if (d->flags & (FILE_BROKEN | FILE_WRAPPED)) {
        const char *const go[] = { _("&Save Copy"), _("&Cancel") };
        if (ask(_("Possible Data Loss"), _("This document contains invalid encoded bytes or lines wrapped while loading.\n"
                "The saved copy may differ from the original. Reopen with the correct encoding or raise the line "
                "limit for an intact copy. Continue?"), go, 2, 1, 1) != 0) return -1;
    }
    char dir[PATH_MAX], folder[PATH_MAX], home[256] = "", dirs[256];
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    if (d->path[0]) {
        snprintf(dir, sizeof dir, "%s", d->path);
        *strrchr(dir, '/') = '\0';
    } else {
        snprintf(dir, sizeof dir, "%s", home[0] ? home : "/");
    }
    /* TRANSLATORS: (o) is the key to choose a folder in the file picker; keep it. */
    if (!files_pick(dir, NULL, "inode/directory", _("Save As: choose the folder (o), then type the name."), folder,
                    sizeof folder)) {
        return -1;
    }
    struct field name = { 0 };
    if (d->path[0]) {
        field_set(&name, strrchr(d->path, '/') + 1);
    } else {
        field_set(&name, ui_of(d)->base); /* the first line, as Kate suggests */
    }
    name.edit.anchor = 0; /* Typing replaces the suggested name. */
    if (!prompt_line(_("File name:"), &name) || !name.s[0] || strchr(name.s, '/')) {
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", folder, name.s) >= (int)sizeof path) {
        return -1;
    }
    struct doc *other = doc_for_path(path);
    if (other && other != d) {
        const char *const go[] = { _("Close Other && Save"), _("&Cancel") };
        char text[PATH_MAX + 300];
        snprintf(text, sizeof text,
                 _("The file %s is already open in another document.\n\nSaving this document there would leave two "
                   "documents for the same file, saving one of them would overwrite the changes of the other one."
                   "\n\nClose the other document and save?"), path);
        if (ask(_("File Already Open"), text, go, 2, 1, 1) != 0 || !query_close(other)) {
            return -1;
        }
        for (int s = 0; s < nspaces; s++) {
            int i = tab_index(s, other);
            if (i >= 0) {
                drop_tab(s, i);
            }
        }
        free_doc(other);
    } else {
        struct stat st;
        file_as_user(1);
        int there = stat(path, &st) == 0;
        file_as_user(0);
        if (there) {
            const char *const go[] = { _("&Overwrite"), _("&Cancel") };
            char text[PATH_MAX + 100];
            snprintf(text, sizeof text, _("The file \"%s\" already exists. Do you wish to overwrite it?"), name.s);
            if (ask(_("Overwrite File?"), text, go, 2, 1, 1) != 0) {
                return -1;
            }
        }
    }
    char old[PATH_MAX];
    snprintf(old, sizeof old, "%s", d->path);
    unwatch(d);
    int readonly = d->readonly, disk = d->disk, disk_shown = d->disk_shown;
    snprintf(d->path, sizeof d->path, "%s", path);
    d->readonly = 0; /* Save As writes a chosen copy, even in read-only mode. */
    d->disk = DISK_NONE;
    doc_detect_syntax(d);
    invalidate_syntax_caches(d);
    if (save(d) < 0) {
        snprintf(d->path, sizeof d->path, "%s", old);
        d->readonly = readonly;
        d->disk = disk;
        d->disk_shown = disk_shown;
        doc_detect_syntax(d);
        invalidate_syntax_caches(d);
        watch(d);
        return -1;
    }
    d->readonly = readonly;
    update_name(d);
    watch(d);
    language_opened(d);
    ui_of(d)->project = NULL;
    follow_project();
    return 0;
}

static void save_all(void)
{
    for (int i = 0; i < ndocs; i++) {
        if (doc_modified(docs[i])) {
            save(docs[i]);
        }
    }
}

/* queryClose: 1 when d may be closed (saved, discarded, or not modified). */
static int query_close(struct doc *d)
{
    if (d->disk != DISK_NONE && d->path[0]) {
        const char *const go[] = { _("Close Nevertheless"), _("&Cancel") };
        char text[PATH_MAX + 300];
        snprintf(text, sizeof text,
                 d->disk == DISK_DELETED ?
                     _("The file '%s' was deleted or moved on disk.\n\nDo you really want to continue to close this file? Data loss may occur.") :
                     _("The file '%s' was modified on disk.\n\nDo you really want to continue to close this file? Data loss may occur."),
                 d->path);
        if (ask(_("Possible Data Loss"), text, go, 2, 1, 1) != 0) {
            return 0;
        }
    }
    if (!doc_modified(d) || (doc_len(d) == 0 && !d->path[0])) {
        return 1;
    }
    const char *const go[] = { _("&Save"), _("&Discard"), _("&Cancel") };
    char name[256], text[600];
    doc_name(d, name, sizeof name);
    snprintf(text, sizeof text, _("The document \"%s\" has been modified.\nDo you want to save your changes or discard them?"),
             name);
    int a = ask(_("Close Document"), text, go, 3, 0, 2);
    if (a == 0) {
        return save(d) == 0;
    }
    return a == 1;
}

/* An emptied space: taken away, or (the last one) the welcome view. */
static void space_emptied(int s)
{
    if (spaces[s].ntabs == 0 && nspaces > 1) {
        drop_space(s);
    }
}

/* Ctrl+W (KateViewSpace::closeDocument): the document, if this is its only
 * space, else just its view here. */
static void close_tab(int s, int i)
{
    struct doc *d = spaces[s].tabs[i].doc;
    if (doc_in_spaces(d) > 1) {
        drop_tab(s, i);
        space_emptied(s);
        return;
    }
    if (!query_close(d)) {
        return;
    }
    i = tab_index(s, d);
    if (i >= 0) {
        drop_tab(s, i);
    }
    free_doc(d);
    space_emptied(s);
    follow_project();
}

/* After confirmation: close the document everywhere and remove empty splits. */
static void close_doc_views(struct doc *d)
{
    for (int s = nspaces - 1; s >= 0; s--) {
        int i = tab_index(s, d);
        if (i >= 0) drop_tab(s, i);
    }
    free_doc(d);
    for (int s = nspaces - 1; s >= 0; s--) space_emptied(s);
}

/* The prompt's Close File: 1, or 0 if the user kept the document. */
static int close_doc(struct doc *d)
{
    if (!query_close(d)) return 0;
    close_doc_views(d);
    return 1;
}

/* Ctrl+Q (queryClose_internal): documents changed both here and on disk
 * first (Documents Modified on Disk), then the modified ones (Kate's Save
 * Documents dialog, a question for each here). 1: quit. */
static int query_quit(void)
{
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        if (d->disk == DISK_NONE || !doc_modified(d)) {
            continue;
        }
        const char *const go[] = { _("&Ignore Changes"), _("&Overwrite"), _("&Reload") };
        static const char *const states[] = { "", N_("Modified"), N_("Created"), N_("Deleted") };
        char text[PATH_MAX + 300];
        snprintf(text, sizeof text, _("The documents listed below have changed on disk.\n\n%s   %s"), d->path,
                 _(states[d->disk]));
        int a = ask(_("Documents Modified on Disk"), text, go, 3, 2, -1);
        if (a < 0) {
            return 0;
        }
        if (a == 0) {
            d->disk = DISK_NONE;
        } else if (a == 1) {
            d->disk = DISK_NONE;
            if (save(d) != 0) {
                return 0;
            }
        } else {
            reload(d);
        }
    }
    int modified = 0;
    for (int i = 0; i < ndocs; i++) {
        modified += doc_modified(docs[i]) && !(doc_len(docs[i]) == 0 && !docs[i]->path[0]);
    }
    if (modified == 0) {
        return 1;
    }
    char text[4096];
    int n = snprintf(text, sizeof text, "%s", modified == 1 ? "" :
                     _("The following documents have been modified. Do you want to save them before closing?\n"));
    for (int i = 0; i < ndocs && n < (int)sizeof text - 300; i++) {
        struct doc *d = docs[i];
        if (doc_modified(d) && !(doc_len(d) == 0 && !d->path[0])) {
            char name[256];
            doc_name(d, name, sizeof name);
            if (modified == 1) {
                n += snprintf(text + n, sizeof text - (size_t)n,
                              _("The document \"%s\" has been modified. Do you want to save your changes or discard them?"),
                              name);
            } else {
                n += snprintf(text + n, sizeof text - (size_t)n, "\n%s   %s", name, d->path[0] ? d->path : "");
            }
        }
    }
    const char *const go[] = { _("&Save"), _("&Discard"), _("&Cancel") };
    int a = ask(modified == 1 ? _("Close Document") : _("Save Documents"), text, go, 3, 2, 2);
    if (a == 2) {
        return 0;
    }
    for (int i = 0; a == 0 && i < ndocs; i++) {
        if (doc_modified(docs[i]) && !(doc_len(docs[i]) == 0 && !docs[i]->path[0]) && save(docs[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

/* Kate's checksum check and its "Auto Reload If State Is In Version
 * Control": an unmodified document whose old text git has is reloaded. */
static int old_text_in_git(struct doc *d)
{
    char hex[2 * DIGEST_SIZE + 1], dir[PATH_MAX];
    file_digest_hex(d->digest, hex);
    snprintf(dir, sizeof dir, "%s", d->path);
    *strrchr(dir, '/') = '\0';
    char *args[] = { "git", "cat-file", "-e", hex, NULL };
    size_t n;
    char *out = project_git(dir, args, &n); /* edit-tree.c's runner: as the user, exit status 0 */
    int known = out != NULL;
    free(out);
    return known;
}

/* The file of d looked at after inotify saw its name (slotDelayedHandleModOnHd
 * and slotModifiedOnDisk). */
static void check_disk(struct doc *d)
{
    struct docui *u = ui_of(d);
    char target[PATH_MAX];
    struct stat st;
    file_as_user(1);
    file_resolve(d->path, target, sizeof target);
    int there = stat(target, &st) == 0;
    file_as_user(0);
    int reason;
    if (!there) {
        reason = d->st.st_ino || d->disk == DISK_MODIFIED ? DISK_DELETED : DISK_NONE;
    } else {
        uint8_t digest[DIGEST_SIZE];
        int err = file_digest(target, digest);
        if (err == EAGAIN) {
            return; /* still being written: looked at again at the next event */
        }
        u->check = 0;
        if (!err && memcmp(digest, d->digest, DIGEST_SIZE) == 0 && d->st.st_ino) {
            reason = DISK_NONE; /* the same bytes: no change (a touch, or edit's own save) */
        } else {
            reason = d->disk == DISK_DELETED || !d->st.st_ino ? DISK_CREATED : DISK_MODIFIED;
        }
    }
    u->check = 0;
    if (reason == DISK_NONE) {
        if (d->disk == DISK_DELETED && there) {
            d->disk = d->disk_shown = DISK_NONE;
            drop_notes_with(d, MSG_IGNORE);
        }
        return;
    }
    if (reason != DISK_DELETED && !doc_modified(d) && (d->auto_reload || (d->st.st_ino && old_text_in_git(d)))) {
        say("edit: %s changed on disk: reloaded", d->path);
        reload(d);
        return;
    }
    d->disk = reason;
    if (reason == d->disk_shown) {
        return; /* not asked again for the same */
    }
    d->disk_shown = reason;
    drop_notes_with(d, MSG_IGNORE);
    struct note *n = post(d, NOTE_INFO, 1, 0, reason == DISK_DELETED ? _("The file '%s' was deleted or moved on disk.") :
                                                                     _("The file '%s' was modified on disk."), d->path);
    if (reason == DISK_DELETED) {
        n->actions[n->nactions++] = MSG_CLOSE_FILE;
        n->actions[n->nactions++] = MSG_SAVE_AS;
    } else {
        n->actions[n->nactions++] = MSG_AUTO_RELOAD;
        n->actions[n->nactions++] = MSG_RELOAD;
    }
    n->actions[n->nactions++] = MSG_IGNORE;
}

/* inotify's events: the documents whose names they are, looked at. */
static void disk_events(void)
{
    if (projects_changed()) refresh_project();
    char buf[8192] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t n = read(ino, buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        for (char *p = buf; p < buf + n;) {
            const struct inotify_event *e = (const struct inotify_event *)p;
            for (int i = 0; e->len && i < ndocs; i++) {
                struct doc *d = docs[i];
                char target[PATH_MAX];
                if (d->watch != e->wd || !d->path[0]) {
                    continue;
                }
                file_resolve(d->path, target, sizeof target);
                if (strcmp(strrchr(target, '/') + 1, e->name) == 0) {
                    ui_of(d)->check = 1;
                }
            }
            p += sizeof *e + e->len;
        }
    }
    for (int i = 0; i < ndocs; i++) {
        if (ui_of(docs[i])->check) {
            check_disk(docs[i]);
        }
    }
}

/* A note's action. */
static void note_action(struct doc *d, int note, int action)
{
    struct docui *u = ui_of(d);
    switch (action) {
    case MSG_RELOAD:
    case MSG_TRY_AGAIN:
        d->disk = d->disk_shown = DISK_NONE;
        reload(d);
        break;
    case MSG_AUTO_RELOAD:
        d->auto_reload = 1;
        d->disk = d->disk_shown = DISK_NONE;
        reload(d);
        break;
    case MSG_IGNORE:
    case MSG_CLOSE:
        if (note < u->nnotes) {
            drop_note(d, note);
        }
        break;
    case MSG_CLOSE_FILE: {
        /* Without the prompt about the file on disk (onModOnHdClose), with
         * the one about unsaved changes. */
        int disk = d->disk;
        d->disk = DISK_NONE;
        if (!close_doc(d)) {
            d->disk = disk;
        }
        break;
    }
    case MSG_SAVE_AS:
        if (save_as(d) == 0) {
            drop_notes_with(d, MSG_SAVE_AS);
        }
        break;
    case MSG_REOPEN_ENCODING:
        reopen_encoding(d);
        break;
    case MSG_READ_WRITE:
        toggle_readonly(d);
        break;
    case MSG_RAISE_LIMIT: {
        /* The next power of two above the longest line. */
        size_t limit = 1;
        while (limit <= u->longest) {
            limit *= 2;
        }
        u->limit = limit;
        reload(d);
        break;
    }
    }
}

/*
 * Spaces, tabs and the sidebar.
 */

static void new_document(void)
{
    struct doc *d = new_doc();
    if (d) {
        show_doc(active, d);
    }
}

/* Ctrl+O (slotDocumentOpen): a file chosen; past 10 MiB, Kate asks first. */
static void open_dialog(void)
{
    char dir[PATH_MAX], path[PATH_MAX], home[256] = "", dirs[256];
    struct tab *t = cur_tab();
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    if (t && t->doc->path[0]) {
        snprintf(dir, sizeof dir, "%s", t->doc->path);
        *strrchr(dir, '/') = '\0';
    } else {
        snprintf(dir, sizeof dir, "%s", home[0] ? home : "/");
    }
    /* TRANSLATORS: (Enter) is the key to choose a file in the file picker; keep it. */
    if (!files_pick(dir, NULL, "", _("Open File: choose a file (Enter)."), path, sizeof path)) {
        return;
    }
    struct stat st;
    file_as_user(1);
    int big = stat(path, &st) == 0 && st.st_size > 10L * 1024 * 1024;
    file_as_user(0);
    if (big) {
        const char *const go[] = { _("C&ontinue"), _("Stop") };
        char text[PATH_MAX + 300];
        snprintf(text, sizeof text,
                 _("You are attempting to open one or more large files:\n  %s (%lldMB)\nDo you want to proceed?\n"
                   "Beware that edit may stop responding for some time when opening large files."),
                 strrchr(path, '/') + 1, (long long)(st.st_size / 1024 / 1024));
        if (ask(_("Opening Large File"), text, go, 2, 0, 1) != 0) {
            return;
        }
    }
    open_file(path);
}

/* Ctrl+Shift+L: the active space split in two, side by side, the new one
 * at its right showing the same document, and active. */
static void split_direction(int vertical)
{
    if (nspaces == MAX_SPACES) {
        return;
    }
    struct edit_rect r = space_rect(active);
    if ((vertical && r.w < 12) || (!vertical && r.h < 9)) return;
    if (edit_layout_split(&view_layout, active, active + 1, vertical) < 0) {
        say("edit: cannot split view %d: %s", active, strerror(errno));
        return;
    }
    split_drag = NULL;
    struct tab *t = cur_tab();
    memmove(&spaces[active + 2], &spaces[active + 1], (size_t)(nspaces - active - 1) * sizeof spaces[0]);
    nspaces++;
    spaces[++active] = (struct space){ .cur = -1 };
    if (t) {
        show_doc(active, t->doc);
    }
}

static void font_zoom(int change, int reset)
{
    struct tab *t = cur_tab();
    if (!t) return;
    if (reset) {
        t->font_px = 0;
    } else {
        int cw, ch, top;
        screen_cells(&cw, &ch, &top);
        int size = (t->font_px ? t->font_px : ch - 2) + change * 2;
        size = size < CONTENT_FONT_MIN_PX ? CONTENT_FONT_MIN_PX :
               size > CONTENT_FONT_MAX_PX ? CONTENT_FONT_MAX_PX : size;
        if (!editor_font) editor_font = content_font_new(NULL, size);
        if (!editor_font || content_font_set_size_px(editor_font, size) < 0) {
            post(t->doc, NOTE_ERROR, 0, 4, "%s", _("The content font could not be loaded."));
            return;
        }
        t->font_px = size;
    }
    t->sub = 0;
    show_cursor(active, t, 0);
}

static void tab_step(int dir)
{
    struct space *sp = &spaces[active];
    if (sp->ntabs > 0) {
        show_tab(active, ((sp->cur < 0 ? 0 : sp->cur) + dir + sp->ntabs) % sp->ntabs); /* Cycle To First Tab */
        follow_project();
    }
}

/* Show Sidebars: the tool view last shown. The Projects tree takes the keys
 * when shown; the Documents list never does (KateFileTree is Qt::NoFocus). */
static void toggle_sidebar(void)
{
    sidebar = !sidebar;
    tree_focus = sidebar && side_view == SIDE_PROJECTS;
    if (sidebar) {
        follow_project();
    }
}

/* View > Tool Views > Documents or Projects: shown, or hidden if shown. */
static void show_tool_view(int view)
{
    if (sidebar && side_view == view) {
        toggle_sidebar();
        return;
    }
    side_view = view;
    sidebar = 0;
    toggle_sidebar();
}

/* The tree's selected row opened: a file shown, a folder opened or closed. */
static void tree_open(int row, int toggle_only)
{
    int n = tree_rows(project, tree_nodes, tree_depth, 8192);
    if (row < 0 || row >= n) {
        return;
    }
    struct node *nd = tree_nodes[row];
    if (nd->dir) {
        if (nd->expanded) {
            nd->expanded = 0;
        } else {
            node_expand(project, nd);
        }
        return;
    }
    if (!toggle_only) {
        char path[PATH_MAX];
        node_path(project, nd, path, sizeof path);
        open_file(path);
    }
}

static void tree_key(int key, int mods)
{
    tree_clamp(0);
    int n = tree_rows(project, tree_nodes, tree_depth, 8192), h = screen_rows() - 3;
    if (key_list_action(key, mods) == ACT_CANCEL) {
        tree_focus = 0;
        return;
    }
    if (!n) return;
    if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN || key == K_BOL || key == K_EOL) {
        int step = key == K_PGUP || key == K_PGDN ? h : 1;
        tree_sel = key == K_BOL ? 0 : key == K_EOL ? n - 1 : tree_sel + (key == K_UP || key == K_PGUP ? -step : step);
        tree_sel = tree_sel >= n ? n - 1 : tree_sel < 0 ? 0 : tree_sel;
    } else if (key == K_RIGHT && tree_sel < n && tree_nodes[tree_sel]->dir && !tree_nodes[tree_sel]->expanded) {
        node_expand(project, tree_nodes[tree_sel]);
    } else if (key == K_LEFT && tree_sel < n) {
        struct node *nd = tree_nodes[tree_sel];
        if (nd->dir && nd->expanded) {
            nd->expanded = 0;
        } else {
            for (int i = tree_sel - 1; i >= 0; i--) {
                if (tree_nodes[i] == nd->parent) {
                    tree_sel = i;
                    break;
                }
            }
        }
    } else if (key == '\n' || key == ' ') {
        tree_open(tree_sel, 0);
    }
    tree_clamp(1);
}

/*
 * The pointer.
 */

/* The text position under the pointer in space s: 1 and *at, or 0. With
 * clamp, a point above or below the text is its first or last row. */
static int point_at(int s, const struct pointer_event *e, size_t *at, int clamp)
{
    struct tab *t = tab_of(s);
    int x0, w, y0, h;
    if (!t) {
        return 0;
    }
    space_cols(s, &x0, &w);
    text_rows(s, &y0, &h);
    w -= scroll_cols(s, t);
    int row = e->row - y0;
    int g = gutter(t), cw, ch, top, col, bw, bh, base_top;
    screen_cells(&bw, &bh, &base_top);
    int own_font = content_metrics(s, &cw, &ch, &top);
    if (own_font) {
        int dy = e->y - base_top - y0 * bh;
        row = dy < 0 ? -1 : dy / ch;
        col = (e->x - x0 * bw - g * cw + cw / 2) / cw;
    } else if (cell_px(&cw, &ch, &top)) {
        col = (e->x - (x0 + g) * cw + cw / 2) / cw;
    } else {
        col = e->col - x0 - g;
    }
    if (!clamp && (row < 0 || row >= h || e->col < x0 || e->col >= x0 + w)) {
        return 0;
    }
    row = row < 0 ? 0 : row >= h ? h - 1 : row;
    col = col < 0 ? 0 : col;
    size_t line = line_of(t->doc, t->top);
    int r = t->sub;
    move_rows(t, text_width(s, t), &line, &r, row);
    *at = at_column(t, text_width(s, t), line, r, col + t->left, 1);
    return 1;
}

static int space_at(int col, int row)
{
    for (int s = 0; s < nspaces; s++) {
        struct edit_rect r = space_rect(s);
        if (col >= r.x && col < r.x + r.w && row >= r.y && row < r.y + r.h) {
            return s;
        }
    }
    return -1;
}

/* The selection a drag makes: by characters, whole words or whole lines,
 * from what the press selected. */
static void drag_to(struct tab *t, size_t at)
{
    if (mc_drag(t, at)) return;
    struct doc *d = t->doc;
    if (drag.mode == DRAG_CHARS) {
        t->cursor = at;
    } else {
        size_t a = at, b = at;
        if (drag.mode == DRAG_WORDS) {
            word_at(d, at, &a, &b);
        } else {
            size_t l = line_of(d, at);
            a = line_start(d, l);
            b = l + 1 < d->buf.lines ? line_start(d, l + 1) : line_end(d, l);
        }
        if (at < drag.start) {
            t->anchor = drag.end;
            t->cursor = a;
        } else {
            t->anchor = drag.start;
            t->cursor = max_z(b, drag.end);
        }
    }
    t->goal = -1;
}

static void click_text(int s, const struct pointer_event *e)
{
    size_t at;
    if (!point_at(s, e, &at, 0)) {
        return;
    }
    struct tab *t = tab_of(s);
    int x0, width, cw, ch, top, bw, bh, base_top;
    space_cols(s, &x0, &width);
    screen_cells(&bw, &bh, &base_top);
    int own_font = content_metrics(s, &cw, &ch, &top);
    int gutter_end = own_font ? x0 * bw + gutter(t) * cw : (x0 + gutter(t)) * bw;
    if (e->x < gutter_end && fold_marker(t, line_of(t->doc, at))) {
        active = s;
        fold_toggle(t, line_of(t->doc, at), (keys_modifiers() & KEYS_SHIFT) != 0);
        return;
    }
    if (mc_click(s, t, e, at)) return;
    struct doc *d = t->doc;
    active = s;
    bar.focus = FOCUS_VIEW;
    tree_focus = 0;
    doc_safe_point(d);
    if (e->clicks == 2) {
        /* selectWord, then cursorToMatchingBracket(true) on a bracket */
        size_t a, b, other;
        int c = byte_at(d, at);
        if (c > 0 && strchr("()[]{}", c) && match_bracket(d, at, &other)) {
            a = min_z(at, other);
            b = max_z(at, other) + 1;
        } else {
            word_at(d, at, &a, &b);
        }
        t->anchor = a;
        t->cursor = b;
        drag = (typeof(drag)){ DRAG_WORDS, s, a, b, e->row };
        set_primary(t);
    } else if (e->clicks >= 3) {
        /* selectLine: with its line break */
        size_t l = line_of(d, at);
        t->anchor = line_start(d, l);
        t->cursor = l + 1 < d->buf.lines ? line_start(d, l + 1) : line_end(d, l);
        drag = (typeof(drag)){ DRAG_LINES, s, t->anchor, t->cursor, e->row };
        set_primary(t);
    } else if (keys_modifiers() & KEYS_SHIFT) {
        t->cursor = at;
        drag = (typeof(drag)){ DRAG_CHARS, s, t->anchor, t->anchor, e->row };
        set_primary(t);
    } else {
        t->cursor = t->anchor = at;
        drag = (typeof(drag)){ DRAG_CHARS, s, at, at, e->row };
    }
    t->goal = -1;
    bar.inc_start = t->cursor;
}

/* The icon border (KateIconBorder::mousePressEvent, mouseReleaseEvent): a
 * press there does not move the cursor; its release on the line pressed
 * toggles the line's bookmark (the only editable mark: the left button), or
 * shows the mark menu (the right one, Allow Mark Menu being on). */
static struct {
    int on, space;
    size_t line;
} icon_press;

static int icon_border_at(int s, const struct pointer_event *e, size_t *line)
{
    struct tab *t = s >= 0 ? tab_of(s) : NULL;
    if (!t || !t->icons) return 0;
    int x0, w, cw, ch, top, bw, bh, base_top;
    space_cols(s, &x0, &w);
    screen_cells(&bw, &bh, &base_top);
    int own_font = content_metrics(s, &cw, &ch, &top);
    int end = own_font ? x0 * bw + ICON_COLS * cw : (x0 + ICON_COLS) * bw;
    size_t at;
    if (e->x < x0 * bw || e->x >= end || !point_at(s, e, &at, 0)) return 0;
    *line = line_of(t->doc, at);
    return 1;
}

static void icon_border_click(int s, size_t line, int button, const struct pointer_event *e)
{
    struct tab *t = tab_of(s);
    if (!t) return;
    int on = bookmarked(t->doc, line);
    if (button == BTN_RIGHT) {
        char item[64];
        snprintf(item, sizeof item, "%c %s", on ? '*' : ' ', _("Bookmark"));
        const char *items[] = { item, NULL }; /* showMarkMenu: the mark types, checkable */
        if (edit_menu(e->col, e->row, items) != 0) return;
    }
    bookmark_set(t->doc, line, !on);
}

static int over_text_gutter(int s, struct tab *t, const struct pointer_event *e)
{
    int x, w, bw, bh, top, cw, ch;
    space_cols(s, &x, &w);
    screen_cells(&bw, &bh, &top);
    if (!content_metrics(s, &cw, &ch, &top)) cw = bw;
    return bw > 0 ? e->x < x * bw + gutter(t) * cw : e->col < x + gutter(t);
}

static void pointer(const struct pointer_event *e)
{
    if (e->cancelled) {
        /* Focus loss ends the grabs, not the selection already made. The
         * old coordinates must not count as a click or a completed drag. */
        icon_press.on = 0;
        drag.mode = DRAG_NONE;
        split_drag = NULL;
        sidebar_drag = 0;
        scroll_drag_end();
        preview_hide();
        language_hover_cancel();
        return;
    }
    int id = ui_hit_at(e->col, e->row), s = space_at(e->col, e->row);
    int motion = !e->button && !e->wheel && !e->hwheel && !e->gesture;
    if (!motion || id < HIT_SCROLL || id >= HIT_SCROLL + MAX_SPACES) preview_hide();
    if (!motion || drag.mode || split_drag || sidebar_drag || switcher_open()) language_hover_cancel();
    if (scroll_dragging(e)) {
        return;
    }
    if (switcher_pointer(id, e)) {
        return;
    }
    if (split_drag || sidebar_drag) {
        if (e->button == BTN_LEFT && !e->pressed) {
            split_drag = NULL;
            sidebar_drag = 0;
        } else if (motion) {
            if (split_drag) edit_layout_resize(split_drag, split_drag_area, e->col, e->row,
                                               split_drag->vertical ? 8 : 4);
            else {
                int max = screen_cols() / 2;
                sidebar_width = e->col < 12 ? 12 : e->col > max ? max : e->col;
            }
        }
        return;
    }
    if (e->button == BTN_LEFT && e->pressed) {
        if (sidebar && e->col == SIDE_W && e->row >= 2) {
            sidebar_drag = 1;
            drag.mode = DRAG_NONE;
            return;
        }
        split_drag = edit_layout_separator(&view_layout, editor_area(), e->col, e->row, &split_drag_area);
        if (split_drag) { drag.mode = DRAG_NONE; return; }
    }
    if (motion) {
        if (drag.mode && (e->buttons & 1)) {
            struct tab *t = tab_of(drag.space);
            size_t at;
            drag.y = e->row;
            if (t && point_at(drag.space, e, &at, 1)) {
                drag_to(t, at);
            }
        } else {
            size_t at;
            scroll_hover(id, e); /* the scrollbar's text preview */
            struct tab *t = s >= 0 ? tab_of(s) : NULL;
            int over_text = t && !over_text_gutter(s, t, e) && point_at(s, e, &at, 0);
            screen_cursor(over_text ? CURSOR_TEXT : CURSOR_ARROW);
            if (over_text) language_hover_at(t->doc, at);
            else language_hover_cancel();
        }
        return;
    }
    if (e->gesture) return;
    if (e->wheel || e->hwheel) {
        if (e->wheel && (keys_modifiers() & KEYS_CTRL) && s >= 0 && tab_of(s)) {
            active = s;
            editor_dispatch(e->wheel > 0 ? EA_FONT_UP : EA_FONT_DOWN, s, 0);
            return;
        }
        if (sidebar && e->col < SIDE_W) {
            if (side_view == SIDE_DOCUMENTS) {
                docs_wheel(-e->wheel * WHEEL_LINES);
                return;
            }
            tree_top -= e->wheel * WHEEL_LINES;
            tree_clamp(0);
            return;
        }
        struct tab *t = s >= 0 ? tab_of(s) : NULL;
        if (t && e->wheel) {
            int y, h;
            text_rows(s, &y, &h);
            scroll_rows(s, t, (keys_modifiers() & KEYS_SHIFT ? h : WHEEL_LINES) * -(long)e->wheel);
        }
        if (t && !t->wrap && e->hwheel) {
            long left = t->left + (long)WHEEL_LINES * e->hwheel;
            t->left = left < 0 ? 0 : left > INT_MAX - screen_cols() ? INT_MAX - screen_cols() : (int)left;
        }
        return;
    }
    size_t icon_line;
    if (icon_press.on && !e->pressed && (e->button == BTN_LEFT || e->button == BTN_RIGHT)) {
        icon_press.on = 0;
        if (s == icon_press.space && icon_border_at(s, e, &icon_line) && icon_line == icon_press.line) {
            icon_border_click(s, icon_line, e->button, e);
        }
        return;
    }
    if (e->pressed && (e->button == BTN_LEFT || e->button == BTN_RIGHT) && icon_border_at(s, e, &icon_line)) {
        icon_press.on = 1;
        icon_press.space = s;
        icon_press.line = icon_line;
        active = s;
        preview_hide();
        return;
    }
    if (e->button == BTN_LEFT && !e->pressed) {
        struct tab *t = drag.mode ? tab_of(drag.space) : NULL;
        if (t) {
            set_primary(t); /* the selection the user made, as Kate's release */
        }
        drag.mode = DRAG_NONE;
        return;
    }
    if (e->pressed && (scroll_pointer(id, e) || docs_pointer(id, e))) {
        return; /* the scrollbar, the mini-map, the Documents list */
    }
    if (e->button == BTN_MIDDLE && e->pressed) {
        int tab = id >= HIT_CLOSE && id < HIT_CLOSE + MAX_SPACES * 1000 ? id - HIT_CLOSE :
                  id >= HIT_TAB && id < HIT_TAB + MAX_SPACES * 1000 ? id - HIT_TAB : -1;
        if (tab >= 0) close_tab(tab / 1000, tab % 1000); /* a middle click closes a tab */
        return;
    }
    if (e->button == BTN_MIDDLE && !e->pressed) {
        size_t at;
        if (s >= 0 && point_at(s, e, &at, 0)) {
            /* Paste the selection where clicked (MousePasteAtCursorPosition is off). */
            struct tab *t = tab_of(s);
            active = s;
            t->cursor = t->anchor = at;
            paste(s, t, 1);
        }
        return;
    }
    if (e->button != BTN_LEFT || !e->pressed) {
        return;
    }
    if (id == HIT_TREE_CLOSE) {
        if (sidebar) toggle_sidebar();
        return;
    }
    if (id == HIT_SIDE_TAB + SIDE_DOCUMENTS || id == HIT_SIDE_TAB + SIDE_PROJECTS) {
        side_view = id - HIT_SIDE_TAB;
        tree_focus = side_view == SIDE_PROJECTS;
        if (tree_focus) follow_project();
        return;
    }
    if (id >= HIT_MENU && id < HIT_MENU + 8) {
        editor_menu(id - HIT_MENU);
        return;
    }
    if (id >= HIT_DIALOG) {
        return;
    }
    if (id >= HIT_TABBAR) {
        if (e->clicks == 2) {
            active = id - HIT_TABBAR;
            editor_dispatch(EA_NEW, active, 0); /* a double click on the empty tab bar */
        }
    } else if (id >= HIT_STATUS) {
        active = (id - HIT_STATUS) / 10;
        struct tab *t = cur_tab();
        if ((id - HIT_STATUS) % 10 == 0) {
            open_goto();
        } else if (t) {
            t->doc->overwrite = !t->doc->overwrite;
        }
    } else if (id >= HIT_WELCOME) {
        active = (id - HIT_WELCOME) / 10;
        editor_dispatch((id - HIT_WELCOME) % 10 == 0 ? EA_NEW : EA_OPEN, active, 0);
    } else if (id >= HIT_BAR) {
        int item = id - HIT_BAR;
        bar.focus = FOCUS_BAR;
        tree_focus = 0;
        bar.item = item;
        struct field *f = bar_field(item);
        if (f) field_click(f, e);
        else bar_activate(item, 0);
    } else if (id >= HIT_ACTION) {
        int sp = (id - HIT_ACTION) / 100, note = (id - HIT_ACTION) % 100 / 10, k = (id - HIT_ACTION) % 10;
        struct tab *t = tab_of(sp);
        if (t && note < ui_of(t->doc)->nnotes && k < ui_of(t->doc)->notes[note].nactions) {
            note_action(t->doc, note, ui_of(t->doc)->notes[note].actions[k]);
        }
    } else if (id >= HIT_TREE) {
        tree_focus = 1;
        int row = id - HIT_TREE;
        tree_sel = row;
        int n = tree_rows(project, tree_nodes, tree_depth, 8192);
        if (row < n) {
            /* A file opens on a click, as Kate's tree; a folder on a double
             * click or on its mark. */
            int mark_col = 1 + 2 * tree_depth[row];
            if (!tree_nodes[row]->dir || e->clicks == 2 || e->col == mark_col) {
                tree_open(row, 0);
            }
        }
    } else if (id >= HIT_CLOSE) {
        close_tab((id - HIT_CLOSE) / 1000, (id - HIT_CLOSE) % 1000);
    } else if (id >= HIT_TAB) {
        active = (id - HIT_TAB) / 1000;
        show_tab(active, (id - HIT_TAB) % 1000);
        bar.focus = FOCUS_VIEW;
        tree_focus = 0;
        follow_project();
    } else if (s >= 0 && tab_of(s)) {
        click_text(s, e);
    }
}

/*
 * The keys.
 */

/* Keys of the text itself (KateViewInternal, the view's edit actions). */
static void view_key(int s, struct tab *t, int key, int mods)
{
    if (mc_view_key(s, t, key, mods)) return;
    int shift = (mods & KEYS_SHIFT) != 0, ctrl = (mods & KEYS_CTRL) != 0, alt = (mods & KEYS_ALT) != 0;
    struct doc *d = t->doc;
    switch (key) {
    case K_LEFT:
    case K_RIGHT:
        if (ctrl || (alt && shift)) {
            move_to(s, t, key == K_RIGHT ? word_next(d, t->cursor) : word_prev(d, t->cursor), shift, 0);
        } else {
            key_left_right(s, t, key == K_RIGHT, shift);
        }
        return;
    case K_UP:
    case K_DOWN:
        if (ctrl && !shift) {
            scroll_rows(s, t, key == K_UP ? -1 : 1);
        } else if (!ctrl) {
            move_vertical(s, t, key == K_UP ? -1 : 1, shift);
        }
        return;
    case K_PGUP:
    case K_PGDN:
        if (!ctrl && !alt) {
            page(s, t, key == K_PGUP ? -1 : 1, shift);
            show_cursor(s, t, 0);
        }
        return;
    case K_BOL:
    case K_EOL:
        if (ctrl) {
            move_to(s, t, key == K_BOL ? 0 : doc_len(d), shift, 0);
        } else if (alt) {
            view_edge(s, t, key == K_EOL, shift);
        } else if (key == K_BOL) {
            key_home(s, t, shift);
        } else {
            key_end(s, t, shift);
        }
        return;
    case K_DEL:
        if (ctrl) delete_word(s, t, 1);
        else if (shift) editor_dispatch(EA_CUT, s, EDITOR_KEY);
        else key_delete(s, t);
        return;
    case K_INS:
        editor_dispatch(shift ? (ctrl ? EA_PASTE_SELECTION : EA_PASTE) : ctrl ? EA_COPY : EA_OVERWRITE, s, EDITOR_MENU);
        return;
    case '\b':
        if (ctrl) {
            delete_word(s, t, 0);
        } else {
            key_backspace(s, t);
        }
        return;
    case '\n':
        newline(s, t, ctrl && alt ? NEWLINE_ABOVE : ctrl && shift ? NEWLINE_BELOW : ctrl ? NEWLINE_PLAIN :
                      shift ? NEWLINE_SMART : NEWLINE_INDENT);
        return;
    case '\t':
        if (!ctrl && !alt) {
            if (shift) editor_dispatch(EA_UNINDENT, s, EDITOR_KEY);
            else key_tab(s, t);
        }
        return;
    case 27:
        if (key_meaning(key, mods) == ACT_CANCEL && has_sel(t)) {
            t->anchor = t->cursor; /* Esc: deselect */
        }
        return;
    }
    const char *typed = keys_typed(key);
    if (typed && !ctrl && !alt) {
        type_text(s, t, typed, strlen(typed));
    }
}

#include "edit-multicursor.inc"
#include "edit-language.inc"
#include "edit-session-ui.inc"
#include "edit-filesearch-ui.inc"
#include "edit-scrollbar.inc"
#include "edit-documents.inc"
#include "edit-quickopen.inc"
#include "edit-actions.inc"

/* What a key does: process 1's and the input method's first, then Rime's
 * composition, then edit's. */
static void key_event(int key)
{
    if (key == 0) return;
    if (key == K_REPAINT) {
        ui_dirty = 1; /* the palette changed */
        return;
    }
    int mods = keys_modifiers();
    if (key == K_SHOWN) {
        preview_hide();
        ui_dirty = 1;
        return;
    }
    if (key == K_POINTER) {
        const struct pointer_event *e = pointer_last();
        /* A plain motion, with nothing held, dragged or previewed, draws nothing. */
        int still = !e->button && !e->wheel && !e->hwheel && !e->gesture && !e->cancelled && !drag.mode &&
                    !split_drag && !sidebar_drag && !scroll_drag.on && !icon_press.on && preview.space < 0 &&
                    !switcher_open();
        if (!still) ui_dirty = 1;
        if (e->wheel || e->hwheel) session_bump_idle(0);
        pointer(e);
        auto_bracket_check();
        handle_quit_request();
        return;
    }
    ui_dirty = 1;
    session_bump_idle(1);
    preview_hide();
    language_hover_cancel();
    int act = key_action(key, mods); /* the raw key: Ctrl+Q is 17 */
    if (act == ACT_QUIT) {
        /* Ctrl+Q, Alt+F4, the window's close: the Save Documents question, with
         * or without a session; a cancelled question is asked again by close. */
        if (key == K_CLOSE) key_close_kept();
        editor_dispatch(EA_QUIT, active, EDITOR_KEY);
        return;
    }
    if (act == ACT_HELP) {
        if (ui_help(_("Edit keys"), edit_help) == ACT_QUIT) {
            quit_requested = 1;
            handle_quit_request();
        }
        return;
    }
    if (switcher_key(real_key(key, mods), mods)) {
        return; /* Ctrl+Tab's list of documents */
    }
    if (primary_pending && !(mods & KEYS_SHIFT)) {
        set_primary(cur_tab()); /* a keyboard selection ended (Kate: on the Shift key's release) */
        primary_pending = 0;
    }
    const char *ime_notice;
    if (ime_action(key, &ime_notice)) {
        if (ime_notice) say_toast(ime_notice);
        return;
    }
    if (ime_mode() == IME_MODE_CN && ime_width_key(key, mods)) {
        const char *msg = ime_toggle_width();
        if (msg) {
            say_toast(msg);
        }
        return;
    }
    if (key_action_is_system(key)) {
        return;
    }
    struct tab *t = cur_tab();
    int text_focus = t && !tree_focus && (bar.focus == FOCUS_VIEW || bar.item == ITEM_FIND ||
                                          bar.item == ITEM_REPLACE);
    ime_set_focus(text_focus);
    if (text_focus) {
        int taken = ime_process_key(key);
        const char *commit = ime_get_commit();
        if (commit && commit[0]) {
            if (bar_kind && bar.focus == FOCUS_BAR) {
                struct field *f = bar.item == ITEM_REPLACE ? &bar.replace : &bar.find;
                field_init(f);
                ui_edit_replace(&f->edit, commit);
                if (f == &bar.find && bar_kind == BAR_FIND) {
                    inc_search(active);
                }
            } else {
                type_text(active, t, commit, strlen(commit));
            }
        }
        if (taken) {
            return;
        }
    }
    global_or_view_key(real_key(key, mods), mods);
    auto_bracket_check();
    handle_quit_request();
}

/* Notes that hid themselves, and how long until the next one does. */
static int expire(void)
{
    double t = now(), next = -1;
    for (int i = 0; i < ndocs; i++) {
        struct docui *u = ui_of(docs[i]);
        for (int k = u->nnotes - 1; k >= 0; k--) {
            if (u->notes[k].until > 0 && u->notes[k].until <= t) {
                drop_note(docs[i], k);
                ui_dirty = 1;
            } else if (u->notes[k].until > 0 && (next < 0 || u->notes[k].until < next)) {
                next = u->notes[k].until;
            }
        }
    }
    if (toast[0] && toast_until > t && (next < 0 || toast_until < next)) {
        next = toast_until;
    }
    return next < 0 ? -1 : (int)((next - t) * 1000) + 1;
}

/* Highlighting parsed a slice at a time, for the documents shown. 1 when
 * there is more to do. */
static int parse_shown(void)
{
    int more = 0;
    for (int s = 0; s < nspaces; s++) {
        struct tab *t = tab_of(s);
        if (t && t->doc->syntax && syntax_pending(t->doc->syntax)) {
            int r = syntax_parse(t->doc->syntax, &t->doc->buf, 30);
            if (r != 0) ui_dirty = 1; /* finished (or off): the colours changed */
            more |= r == 0;
        }
    }
    return more;
}

/* One turn: drawn if anything changed, then an event (or a timeout) handled. */
static void step(void)
{
    language_tick();
    if (language_tick_changed) ui_dirty = 1;
    handle_quit_request();
    if (quitting) return;
    session_tick();
    size_t fs_count = filesearch_ui.search ? edit_filesearch_count(filesearch_ui.search) : 0;
    int fs_running = filesearch_active();
    filesearch_tick(); /* completion calls say_toast, which marks ui_dirty */
    if (fs_running != filesearch_active() ||
        (filesearch_ui.search && edit_filesearch_count(filesearch_ui.search) != fs_count)) {
        ui_dirty = 1; /* results or the search's state moved */
    }
    if (preview.due && now() >= preview.due) ui_dirty = 1;
    if (toast_shown && now() >= toast_until) ui_dirty = 1;
    int more = parse_shown();
    int note_timeout = expire();
    if (ui_dirty) {
        draw();
        ui_dirty = 0;
    }
    int timeout = session_timeout(note_timeout);
    if ((language_active() || filesearch_active()) && (timeout < 0 || timeout > 50)) timeout = 50;
    if (more) {
        timeout = 0;
    }
    if (primary_pending) {
        timeout = timeout < 0 || timeout > 500 ? 500 : timeout;
    }
    if (switcher_open()) {
        timeout = timeout < 0 || timeout > 50 ? 50 : timeout; /* Ctrl's release has no key of its own */
    }
    int preview_due = preview_timeout(); /* the scrollbar's text preview, 250 ms after the pointer came */
    if (preview_due >= 0 && (timeout < 0 || timeout > preview_due)) timeout = preview_due;
    int y0 = 0, end = 0;
    if (drag.mode && tab_of(drag.space)) {
        y0 = text_first_row(drag.space);
        end = text_end_row(drag.space);
        if (drag.y < y0 || drag.y >= end) {
            timeout = timeout < 0 || timeout > 50 ? 50 : timeout;
        }
    }
    struct pollfd p[2] = { { .fd = ino, .events = POLLIN },
                           { .fd = projects_poll_fd(), .events = POLLIN } };
    int key = key_poll_many(p, 2, timeout);
    if ((p[0].revents | p[1].revents) & POLLIN) {
        disk_events();
        ui_dirty = 1;
    }
    if (key) {
        key_event(key);
        return;
    }
    int switcher_was = switcher_open();
    switcher_tick();
    if (switcher_was != switcher_open()) ui_dirty = 1;
    if (primary_pending && now() - primary_since >= 0.5) {
        set_primary(cur_tab());
        primary_pending = 0;
    }
    struct tab *t = drag.mode ? tab_of(drag.space) : NULL;
    if (t && (drag.y < y0 || drag.y >= end)) {
        /* Dragged past the text: it scrolls a row each 50 ms. */
        ui_dirty = 1;
        scroll_rows(drag.space, t, drag.y < y0 ? -1 : 1);
        struct pointer_event e = *pointer_last();
        int cw, ch, top;
        screen_cells(&cw, &ch, &top);
        e.row = drag.y < y0 ? y0 : end - 1;
        e.y = top + e.row * ch + (drag.y < y0 ? 0 : ch - 1);
        size_t at;
        if (point_at(drag.space, &e, &at, 1)) {
            drag_to(t, at);
        }
    }
}

int main(int argc, char **argv)
{
    setlocale(LC_CTYPE, "C.UTF-8");
    screen_open(BASE_FONT);
    keys_open();
    if (screen_cols() <= 0 || screen_rows() <= 3) {
        say("edit: no screen");
        return 1;
    }
    ime_init(NULL, NULL);
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    spaces[0] = (struct space){ .cur = -1 };
    if (edit_layout_init(&view_layout) < 0) {
        say("edit: cannot initialize splitter tree: %s", strerror(errno));
        return 1;
    }
    session_startup();
    for (int i = 1; i < argc; i++) {
        open_file(argv[i]);
    }
    say("edit: started with %d document(s)", ndocs);
    while (!quitting) {
        step();
    }
    filesearch_done();
    language_done();
    ime_done();
    edit_layout_free(&view_layout);
    content_font_free(editor_font);
    editor_font = NULL;
    return 0;
}
