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
#include <unistd.h>
#include <wctype.h>
#include <glib.h>

#include "base.h"
#include "wayland-backend.h"
#include "clipboard.h"
#include "config.h"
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
/* Private caret hooks used before the editor implementation is included. */
struct tab;
struct ui_command_set;
struct edit_multicursor;
enum mc_phase { MC_BEGIN, MC_BATCH, MC_END };
static void mc_transaction(struct doc *, size_t, size_t, enum mc_phase);
static void copy_selection(struct tab *, int, int);
static void mc_moved(struct tab *, size_t, size_t, size_t);
static int mc_click(int, struct tab *, const struct pointer_event *, size_t, int);
static int mc_block_point(int, struct tab *, size_t, int, int);
static void mc_free(struct tab *);
static int mc_selected(const struct tab *, size_t);
struct edit_paint_context;
struct edit_visual_row;
static void mc_draw_carets(const struct edit_paint_context *, const struct edit_visual_row *, int, int);
static int mc_block(const struct tab *);
static size_t mc_count(const struct tab *);
static void mc_clear(struct tab *);

enum mc_operation { MC_TYPE, MC_NEWLINE, MC_BACKSPACE, MC_DELETE, MC_WORD, MC_LINES,
                    MC_INDENT, MC_TAB, MC_COMMENT, MC_PASTE, MC_CUT, MC_MOVE, MC_BRACKET };
struct mc_request { int operation, s, arg, key, mods; const char *text; size_t len; };
static int mc_apply(struct tab *, const struct mc_request *);

/* KTextEditor's defaults (src/utils/kateconfig.cpp). */
#define TAB_WIDTH     4     /* Tab Width */
#define INDENT_WIDTH  4     /* Indentation Width, with spaces (ReplaceTabsDyn) */
#define ALIGN_INDENT  80    /* Dynamic Word Wrap Align Indent, % of the width */
#define LINE_LIMIT    10000 /* Line Length Limit */
#define BRACKET_LINES 5000  /* how far a matching bracket is looked for */
#define WHEEL_LINES   3     /* QApplication::wheelScrollLines */
#define MAX_HIGHLIGHT 65536 /* Find All's and Replace All's highlights */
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
#define HIT_TAB     100000 /* + 2 * visible tab slot + close-button bit */
#define HIT_TREE    300000 /* + row */
#define HIT_ACTION  400000 /* + space * 100 + note * 10 + action */
#define HIT_BAR     500000 /* + BAR_* item */
#define HIT_WELCOME 600000 /* + space * 10 + 0 new, 1 open */
#define HIT_STATUS  700000 /* + space * 10 + 0 cursor, 1 mode */
#define HIT_TABBAR  800000 /* + space: the empty part of a tab bar */
#define HIT_DIALOG  900000 /* + button */
enum { MENU_FILE, MENU_EDIT, MENU_SELECTION, MENU_GO, MENU_VIEW, MENU_LSP, MENU_TOOLS, MENU_SESSIONS,
       EDITOR_MENUS,
       /* The submenus. */
       SUB_FIND_VARIANTS = EDITOR_MENUS, SUB_BOOKMARKS, SUB_SPLIT_VIEW, SUB_TOOL_VIEWS, SUB_WORD_WRAP, SUB_BORDERS,
       SUB_CODE_FOLDING, FIRST_SHORTCUTS };

#define HIT_MENU   1000000 /* + menu */
#define HIT_TREE_CLOSE 1000100
#define HIT_SIDE_TAB   1000200 /* + SIDE_*: the sidebar's tool view buttons */
#define HIT_DOCBAR     1000300 /* + button of the Documents toolbar */
#define HIT_SCROLL     1000400 /* + space: its scrollbar or mini-map */
#define HIT_SWITCHER   1001000 /* + row of the document switcher */
#define HIT_DOCROW     1100000 /* + row of the Documents list */
/* The menus' Alt keys, as Kate's: &File, &Edit, Sele&ction, &Go, &View,
 * &LSP Client, &Tools, Sess&ions (edit-actions.inc). */
static void editor_menu(int menu);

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
static struct language_document *language_attach(struct doc *d, int explicit_request);
static void language_hover_set(struct doc *d, size_t at);
static int ask_quit(int confirm_modified);
/* edit-scrollbar.inc, edit-documents.inc, edit-quickopen.inc */
static void marks_moved(struct doc *d, size_t at, size_t removed, size_t inserted);
static void marks_free(struct doc *d);
static void lines_sync(struct doc *d, int saving);
static void save_cleanups(struct doc *d);
static int bookmarked(struct doc *d, size_t line);
static void bookmark_set(struct doc *d, size_t line, int on);
static uint32_t line_marker(struct doc *d, size_t line);
static int scroll_cols(int s, const struct tab *t);
static void draw_scrollbar(int s, struct tab *t);
static int scroll_pointer(int id, const struct pointer_event *e);
static void preview_draw(void);
static void preview_hide(void);
static void docs_prepare(struct ui_list *);
static void docs_forget(struct doc *d);
static int docs_pointer(int id, const struct pointer_event *e);
static void switcher_draw(void);
static int switcher_pointer(int id, const struct pointer_event *e);
enum editor_focus { FOCUS_VIEW, FOCUS_BAR, FOCUS_TREE, FOCUS_SWITCHER };
static enum editor_focus editor_focus, switcher_return;
static void editor_focus_set(enum editor_focus focus);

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
    struct anchor { size_t at; unsigned char flag; } *v;
    size_t n;
    int size;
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
    int shade_rank[2];        /* place among the last viewed and the last edited, 0: none */
    uint32_t shade;
    long edited, raised;      /* when last edited, when last shown or created */
    char base[64];           /* KTextEditor's m_docName */
    int number;              /* m_docNameNumber */
    struct note notes[MAX_NOTES];
    int nnotes;
    int check;               /* inotify saw its name: look at the file */
    int saving;              /* guarded against a nested Save As targeting this document */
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
static unsigned long docs_name_gen; /* displayed names or path changed */

static struct doc *live_document(struct doc *d)
{
    for (int i = 0; d && i < ndocs; i++) if (docs[i] == d) return d;
    return NULL;
}

/* Each split's drawn tab range. Hit IDs address the visible slice, not the
 * unbounded tab index; use low bits for the split and the close button. */
static struct { int first, count; } tab_hits[MAX_SPACES];
static struct space spaces[MAX_SPACES];
static int nspaces = 1, active;

static int tab_hit(int id, int *space, int *index)
{
    if (id < HIT_TAB || id >= HIT_TREE) return 0;
    int k = (id - HIT_TAB) / 2, s = k % MAX_SPACES, slot = k / MAX_SPACES;
    if (s >= nspaces || slot >= tab_hits[s].count || tab_hits[s].first >= spaces[s].ntabs ||
        slot >= spaces[s].ntabs - tab_hits[s].first) return 0;
    *space = s;
    *index = tab_hits[s].first + slot;
    return 1;
}
static struct edit_layout view_layout;
static int sidebar_width = SIDE_DEFAULT;
static struct content_font *editor_font;
static long use_clock, edit_clock;
static int quitting;
static int ui_dirty = 1;

/* What a cached drawing was made from. Compared bytewise, so made zeroed by
 * view_key_init; each cache sets the members its content depends on. */
struct view_key {
    const struct doc *doc;
    const struct syntax *syntax;
    unsigned long version, hl_gen, bm_gen;
    uint64_t epoch, folds;
    size_t from, total;
    int lang, light, overwrite, width, rows, cols, h;
    uint32_t text, bookmark;
};

static void view_key_init(struct view_key *k, const struct doc *d, int highlighted)
{
    memset(k, 0, sizeof *k);
    k->doc = d; k->version = d->ui->version; k->light = theme_is_light();
    if (!highlighted) return;
    k->syntax = d->syntax; k->lang = d->lang;
    k->epoch = d->syntax ? syntax_epoch(d->syntax) : 0;
}

static struct paint_cache {
    struct view_key key;
    uint32_t *colour;
    uint8_t *styles;
    size_t cap;
} paint_cache[MAX_SPACES];

static struct {
    struct view_key key;
    int found;
    size_t a, b;
} bracket_cache;

static void invalidate_syntax_caches(const struct doc *d)
{
    for (int s = 0; s < MAX_SPACES; s++) if (paint_cache[s].key.doc == d) paint_cache[s].key.doc = NULL;
    if (bracket_cache.key.doc == d) bracket_cache.key.doc = NULL;
}

/* The sidebar: the Documents and Projects tool views, one shown at a time
 * (Kate's left sidebar), the one last shown first. At the first start (no
 * session to restore) Kate shows its default tool view, the Documents list
 * at the left of the editing area (the handbook's Quick Start); a session
 * keeps whether the sidebar is shown (Kate-MDI-ToolView-*-Visible). */
enum { SIDE_DOCUMENTS, SIDE_PROJECTS };
static int sidebar = 1, tree_sel, tree_top, docs_top;
static int side_view = SIDE_DOCUMENTS;
static struct project *project;

/* What a new view shows at its sides (KTextEditor's defaults,
 * src/utils/kateconfig.cpp): Show Scrollbars AlwaysOn, Scroll Bar MiniMap
 * on, Scroll Bar Marks off, Icon Bar off. */
static struct tab tab_defaults = { .goal = -1, .numbers = 1, .wrap = 1, .scrollbar = 1, .minimap = 1 };

/* Only one pointer operation owns a press at a time. */
static enum { CAP_NONE, CAP_CHARS, CAP_WORDS, CAP_LINES, CAP_SCROLL, CAP_SPLIT, CAP_SIDEBAR, CAP_ICON, CAP_BAR } capture;
static struct { struct edit_split *split; struct edit_rect area; } split_drag;
static struct {
    int space;
    size_t start, end;
    int y;
} drag;
static struct {
    int space, row, rows;
    size_t max, page, value;
} scroll_drag;
static struct { int space; size_t line; } icon_press;
static struct { int space, row, y, shown; double due; } preview = { .space = -1 };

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
static struct tab *cur_tab(void) { return tab_of(active); }

static uint32_t edit_tint(enum theme_role role, uint32_t legacy, int amount)
{
    return theme_is_light() ? theme_mix(C_BG, theme_rgb(role, legacy), amount) : legacy;
}

static uint32_t note_bg(int kind)
{
    static const struct { enum theme_role role; uint32_t legacy; } styles[] = {
        [NOTE_INFO] = { THEME_ACCENT, 0x1D3E52 },
        [NOTE_WARNING] = { THEME_WARNING, 0x4D3A1F },
        [NOTE_ERROR] = { THEME_ERROR, 0x4D1F24 },
        [NOTE_POSITIVE] = { THEME_SUCCESS, 0x1F4D33 },
    };
    int idx = kind >= 0 && kind < (int)G_N_ELEMENTS(styles) ? kind : NOTE_INFO;
    return edit_tint(styles[idx].role, styles[idx].legacy, 34);
}

static int has_sel(const struct tab *t) { return t->anchor != t->cursor; }
static void sel_range(const struct tab *t, size_t *a, size_t *b) { *a = MIN(t->anchor, t->cursor); *b = MAX(t->anchor, t->cursor); }

/* The key as typed: Ctrl with a letter as the letter, told apart from
 * Backspace, Tab and Enter (which give the same control characters). */
static int real_key(int key, int mods)
{
    if (!(mods & KEYS_CTRL)) return key;
    if (key == '\b' || key == '\t' || key == '\n') {
        char name[64];
        if (keys_last_name(name, sizeof name) == 0) {
            const char *k = strrchr(name, '+');
            k = k ? k + 1 : name;
            if (strlen(k) == 1 && isalpha((unsigned char)k[0])) return tolower((unsigned char)k[0]);
        }
        return key;
    }
    if (key >= 1 && key <= 26) return 'a' + key - 1;
    return key;
}

/* What a key as real_key gives it means in every program (key_action):
 * Ctrl with a letter back to its control character, as keys.c gives it.
 * Ctrl+H, Ctrl+I and Ctrl+J share Backspace's, Tab's and Enter's codes;
 * real_key told them apart, so they stay edit's own letters (Ctrl+I
 * indents, as Kate's), never the table's Ctrl+Tab. */
static int key_meaning(int key, int mods)
{
    if ((mods & KEYS_CTRL) && key >= 'a' && key <= 'z') {
        if (key == 'h' || key == 'i' || key == 'j') return ACT_NONE;
        key &= 0x1F;
    }
    return key_action(key, mods);
}

static int quit_requested;

/* The one place the quit question is asked: again after each close that
 * cancelled it, so the program never ends without the question. */
static void handle_quit_request(void)
{
    while (quit_requested) {
        quit_requested = 0;
        if (ask_quit(1)) { quitting = 1; return; }
    }
}

/* Modal quit requests still pass through the editor's unsaved-work question. */
static int edit_modal_result(int result)
{
    if (result != UI_FORM_QUIT) return result;
    quit_requested = 1;
    return 0;
}

static void edit_modal_begin(void)
{
    preview_hide();
    language_hover_set(NULL, 0);
}

static int edit_menu_run(const struct ui_command_set *set, int col, int row)
{
    edit_modal_begin();
    return edit_modal_result(ui_command_menu(set, col, row));
}

static int menu_select(int id, void *arg) { (void)arg; return id; }

static int edit_pick_run(const struct ui_pick *picker, int *picked)
{
    edit_modal_begin();
    return edit_modal_result(ui_pick_run(picker, picked));
}

/* A note for d's views. */
__attribute__((format(printf, 5, 6)))
static struct note *post(struct doc *d, int kind, int above, double seconds, const char *fmt, ...)
{
    struct docui *u = d->ui;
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
    n->kind = kind; n->above = above;
    n->until = seconds > 0 ? uptime() + seconds : 0;
    ui_dirty = 1;
    return n;
}

/* The actions n offers; 0 for none. */
static void note_offer(struct note *n, int first, int second, int third)
{
    const int all[] = { first, second, third };
    for (size_t i = 0; i < G_N_ELEMENTS(all); i++) if (all[i]) n->actions[n->nactions++] = all[i];
}

/* Remove notes matching action (>0), a single index (-index - 1), or all above (0). */
static void drop_notes_with(struct doc *d, int action)
{
    struct docui *u = d->ui;
    for (int i = u->nnotes - 1; i >= 0; i--) {
        int drop = action < 0 ? i == -action - 1 : !action ? u->notes[i].above : 0;
        for (int k = 0; !drop && k < u->notes[i].nactions; k++) drop = u->notes[i].actions[k] == action;
        if (drop) {
            memmove(&u->notes[i], &u->notes[i + 1], (size_t)(u->nnotes - i - 1) * sizeof u->notes[0]);
            u->nnotes--;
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
    struct docui *u = d->ui;
    if (!d->path[0]) {
        if (u->base[0]) snprintf(out, size, _("Untitled (%s)"), u->base);
        else base_copy_z(out, size, _("Untitled"));
        if (u->number > 0) {
            size_t n = strlen(out);
            snprintf(out + n, size - n, " (%d)", u->number + 1);
        }
        return;
    }
    const char *base = strrchr(d->path, '/') + 1;
    /* The shortest end of the path that no other document's has: the name
     * alone, else with the folders before it as the prefix. */
    char prefix[PATH_MAX] = "";
    size_t name_at = (size_t)(base - d->path);
    for (size_t k = name_at; k > 0; k--) {
        if (d->path[k - 1] != '/' || d->path[k] == '/') continue;
        const char *tail = d->path + k;
        int unique = 1;
        for (int i = 0; i < ndocs && unique; i++) {
            const char *o = docs[i]->path;
            if (docs[i] == d || !o[0]) continue;
            size_t ol = strlen(o), tl = strlen(tail);
            unique = ol < tl || strcmp(o + ol - tl, tail) != 0 || (ol > tl && o[ol - tl - 1] != '/');
        }
        if (!unique) continue;
        if (k < name_at) snprintf(prefix, sizeof prefix, "%.*s", (int)(name_at - 1 - k), tail);
        break;
    }
    if (prefix[0]) snprintf(out, size, "%s - %s", base, prefix);
    else base_copy_z(out, size, base);
}

/* updateDocName for a document without a file: its first line, without
 * the characters Windows and XML do not allow in names, spaces made one,
 * 32 characters of it. */
static void update_name(struct doc *d)
{
    struct docui *u = d->ui;
    char base[64] = "";
    if (!d->path[0]) {
        size_t len = MIN(buffer_line_length(&d->buf, 0), 400), o = 0, chars = 0;
        char line[401];
        buffer_copy(&d->buf, 0, len, line);
        line[len] = '\0';
        int space = 1;
        for (size_t i = 0; i < len && chars < 32 && o + 4 < sizeof base;) {
            const unsigned char *start = (const unsigned char *)line, *next = start + i;
            base_utf8_decode(&next, start + len);
            size_t k = (size_t)(next - start) - i;
            char c = line[i];
            if (k == 1 && strchr("<>[]{}:\"/\\|?*#", c)) { i++; continue; }
            if (k == 1 && (c == ' ' || c == '\t')) {
                if (!space) { base[o++] = ' '; chars++; }
                space = 1; i++; continue;
            }
            memcpy(base + o, line + i, k);
            o += k; i += k; chars++; space = 0;
        }
        while (o > 0 && base[o - 1] == ' ') o--;
        base[o] = '\0';
    }
    int unchanged = strcmp(base, u->base) == 0;
    if (d->path[0] || !unchanged || u->number < 0) docs_name_gen++;
    if (unchanged && (d->path[0] || u->number >= 0)) return;
    base_copy_z(u->base, sizeof u->base, base);
    int count = -1;
    for (int i = 0; i < ndocs; i++) {
        struct docui *o = docs[i]->ui;
        if (docs[i] != d && !docs[i]->path[0] == !d->path[0] && strcmp(o->base, u->base) == 0 && o->number > count)
            count = o->number;
    }
    u->number = d->path[0] ? 0 : count + 1;
}

/* A position after an edit of [at, at + removed) into inserted bytes. A
 * cursor moves on with text put where it is (Kate::TextCursor MoveOnInsert),
 * the ends of a selection and the top of a view stay. */
static size_t moved_pos(size_t p, size_t at, size_t removed, size_t inserted, int move_on_insert)
{
    if (p < at || (p == at && !(move_on_insert && removed == 0))) return p;
    return p < at + removed ? at : p - removed + inserted;
}

static void clear_highlights(struct doc *d)
{
    struct docui *u = d->ui;
    free(u->hl); u->hl = NULL; u->nhl = 0; u->hl_gen++;
}

static void moved(struct doc *d, size_t at, size_t removed, size_t inserted)
{
    for (int s = 0; s < nspaces; s++) {
        for (int i = 0; i < spaces[s].ntabs; i++) {
            struct tab *t = &spaces[s].tabs[i];
            if (t->doc != d) continue;
            mc_moved(t, at, removed, inserted);
            if (t->folding) {
                struct edit_folding *f = t->folding;
                for (size_t fi = 0; fi < f->count; fi++) {
                    struct syntax_fold *r = &f->ranges[fi];
                    if (removed && at <= r->start_byte && at + removed > r->start_byte) f->closed[fi] = 0;
                    size_t *points[] = { &r->start_byte, &r->end_byte };
                    for (size_t p = 0; p < 2; p++) {
                        size_t value = *points[p];
                        if (value > at || (value == at && p == 0))
                            *points[p] = value < at + removed ? at + inserted : value - removed + inserted;
                    }
                }
                f->live = 0;
            }
            int sel = has_sel(t);
            t->cursor = moved_pos(t->cursor, at, removed, inserted, 1);
            t->anchor = sel ? moved_pos(t->anchor, at, removed, inserted, 0) : t->cursor;
            t->top = buffer_line_start(&d->buf, buffer_line_of(&d->buf, moved_pos(t->top, at, removed, inserted, 0)));
        }
    }
    struct docui *u = d->ui;
    marks_moved(d, at, removed, inserted);
    if (u->scope_valid) {
        u->scope_lo = moved_pos(u->scope_lo, at, removed, inserted, 0);
        u->scope_hi = moved_pos(u->scope_hi, at, removed, inserted, 1);
    }
    if (u->nhl) clear_highlights(d);
    language_changed(d);
}

static struct doc *new_doc(int add)
{
    struct doc *d = calloc(1, sizeof *d);
    struct docui *u = calloc(1, sizeof *u);
    if (!d || !u || doc_init(d) < 0) { free(d); free(u); return NULL; }
    d->ui = u; u->number = -1; u->limit = LINE_LIMIT;
    if (!add) return d;
    struct doc **more = realloc(docs, (size_t)(ndocs + 1) * sizeof *more);
    if (!more) { free(u); doc_free(d); free(d); return NULL; }
    docs = more; d->moved = moved; u->raised = ++use_clock; docs[ndocs++] = d;
    update_name(d);
    return d;
}

/* The tab of d in space s, or -1. */
static int tab_index(int s, const struct doc *d)
{
    for (int i = 0; i < spaces[s].ntabs; i++) if (spaces[s].tabs[i].doc == d) return i;
    return -1;
}

static void show_tab(int s, int i)
{
    spaces[s].cur = i;
    use_clock++;
    if (i >= 0) {
        spaces[s].tabs[i].used = use_clock;
        spaces[s].tabs[i].doc->ui->raised = use_clock; /* the switcher's last used */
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
        if (!base_grow(&sp->tabs, &sp->size, (size_t)sp->ntabs + 1, sizeof *sp->tabs)) return tab_of(s);
        i = sp->ntabs++;
        struct tab *t = &sp->tabs[i];
        *t = tab_defaults;
        t->doc = d;
        for (int o = 0; o < nspaces; o++) {
            int k = o == s ? -1 : tab_index(o, d);
            if (k >= 0) { t->cursor = t->anchor = spaces[o].tabs[k].cursor; break; }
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
    for (int k = 0; k < sp->ntabs; k++) if (best < 0 || sp->tabs[k].used > sp->tabs[best].used) best = k;
    show_tab(s, best);
}

static void watch_doc(struct doc *d, int add);

/* The document gone, with its view in each space: in the active one last, so
 * that what is shown there stays the last used (Ctrl+Tab starts from it). */
static void free_doc(struct doc *d)
{
    invalidate_syntax_caches(d);
    language_closed(d);
    for (int k = nspaces - 1; k >= 0; k--) {
        int s = (active + k) % nspaces, i = tab_index(s, d);
        if (i >= 0) drop_tab(s, i);
    }
    for (int i = 0; i < ndocs; i++) if (docs[i] == d) {
        memmove(&docs[i], &docs[i + 1], (size_t)(--ndocs - i) * sizeof *docs);
        break;
    }
    watch_doc(d, 0);
    struct docui *u = d->ui;
    free(u->hl);
    marks_free(d);
    docs_forget(d);
    free(u);
    doc_free(d);
    free(d);
}

/* Space s taken away: its documents go to the active one (Kate's
 * removeViewSpace), its width to its neighbour. */
static void drop_space(int s)
{
    if (nspaces == 1) return;
    if (edit_layout_change(&view_layout, s, EDIT_LAYOUT_REMOVE, 0) < 0) { say("edit: cannot remove view %d from splitter tree", s); abort(); }
    int to = s == active ? (s > 0 ? s - 1 : 1) : active;
    for (int i = 0; i < spaces[s].ntabs; i++) {
        if (tab_index(to, spaces[s].tabs[i].doc) < 0) {
            int keep = spaces[to].cur;
            show_doc(to, spaces[s].tabs[i].doc);
            spaces[to].cur = keep;
        }
    }
    if (capture == CAP_SPLIT) capture = CAP_NONE;
    for (int i = 0; i < spaces[s].ntabs; i++) {
        mc_free(&spaces[s].tabs[i]);
        fold_release(&spaces[s].tabs[i]);
    }
    free(spaces[s].tabs);
    use_clock++; /* dropping views may remove a document's last-viewed tab */
    memmove(&spaces[s], &spaces[s + 1], (size_t)(nspaces - s - 1) * sizeof spaces[0]);
    nspaces--;
    memset(&spaces[nspaces], 0, sizeof spaces[0]);
    if (to > s) to--;
    active = to;
    if (spaces[active].cur < 0 && spaces[active].ntabs > 0) show_tab(active, 0);
}

/*
 * Where things are: row 0 is the top bar, row 1 the tab bars, the last row
 * the status bars; between them each space has its notes, its text, and
 * (the active one) the search or go-to bar.
 */
enum { BAR_NONE, BAR_FIND, BAR_POWER, BAR_GOTO };
static int bar_kind;

static struct edit_rect editor_area(void)
{
    int x = sidebar ? SIDE_W + 1 : 0;
    return (struct edit_rect){ x, 2, screen_cols() - x, screen_rows() - 2 };
}

static struct edit_rect space_rect(int s)
{
    struct edit_rect r;
    if (!edit_layout_locate(view_layout.root, editor_area(), s, 0, 0, &r)) { say("edit: view %d missing from splitter tree", s); abort(); }
    return r;
}

static int note_layout(const struct note *n, int x, int y, int w, int draw, int id);

/* The border at the left of the text (KateIconBorder::paintBorder): the
 * icon border when shown (ICON_COLS), a column for the folding markers (in
 * Kate they follow the modification markers; here they keep the column they
 * had before it), the line numbers, then the line modification markers (Line
 * Modification, for a document with a file) right after the numbers, in the
 * column that is the space before the text. */
static int gutter(const struct tab *t)
{
    int icons = t->icons ? ICON_COLS : 0;
    if (t->numbers) {
        int digits = snprintf(NULL, 0, "%zu", t->doc->buf.lines);
        return icons + MAX(digits, 2) + 2;
    }
    return icons + 1 + (t->doc->path[0] != '\0');
}

struct view_geom {
    struct edit_rect area;
    int bw, bh, top, cw, ch, own_font, gutter, scroll, y, base_rows, rows, width;
};

static struct view_geom view_geometry(int s, const struct tab *t)
{
    struct view_geom g = { .area = space_rect(s) };
    screen_cells(&g.bw, &g.bh, &g.top);
    g.cw = g.bw; g.ch = g.bh;
    if (t && t->font_px) {
        if (!editor_font) editor_font = content_font_new(NULL, t->font_px);
        if (editor_font && content_font_set_size_px(editor_font, t->font_px) >= 0) {
            int cw, ch;
            content_font_metrics(editor_font, &cw, &ch, NULL);
            if (cw > 0 && ch > 0) { g.cw = cw; g.ch = ch; g.own_font = 1; }
        }
    }
    int notes = 0, bars = s != active ? 0 : bar_kind == BAR_POWER ? 2 : bar_kind ? 1 : 0;
    if (t) {
        struct docui *u = t->doc->ui;
        for (int i = 0; i < u->nnotes; i++)
            if (u->notes[i].above) notes += note_layout(&u->notes[i], 0, 0, g.area.w, 0, 0);
    }
    int before = 1 + MIN(notes, MAX((g.area.h - 3) / 2, 0));
    g.y = g.area.y + before;
    g.base_rows = g.area.h - before - 1 - bars;
    g.rows = MAX(1, g.own_font ? g.base_rows * g.bh / g.ch : g.base_rows);
    if (t) { g.gutter = gutter(t); g.scroll = scroll_cols(s, t); }
    int w = g.area.w - g.scroll;
    g.width = (g.own_font ? w * g.bw / g.cw : w) - g.gutter;
    return g;
}

/* The character cluster at at (a character and its combining marks, not
 * past end), its cells at column x, and where the next one starts. */
static size_t cluster(const struct doc *d, size_t at, size_t end, int x, int *cells, uint32_t *first)
{
    size_t next = MIN(buffer_next_cluster(&d->buf, at), end), n;
    *cells = 0;
    *first = buffer_char(&d->buf, at, &n);
    for (size_t p = at; p < next;) {
        uint32_t cp = buffer_char(&d->buf, p, &n);
        *cells += cp == '\t' ? TAB_WIDTH - (x + *cells) % TAB_WIDTH :
                  cp < 0x20 || cp == 0x7F ? 1 : screen_char_cells(cp);
        p += n ? n : 1;
    }
    return next;
}

/* The cells from from to to on one row (x from 0). */
static int cells_between(const struct doc *d, size_t from, size_t to)
{
    int x = 0;
    for (size_t p = from; p < to;) { int w; uint32_t cp; p = cluster(d, p, to, x, &w, &cp); x += w; }
    return x;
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
    size_t ls = buffer_line_start(&d->buf, line), le = buffer_line_end(&d->buf, line);
    starts[0] = ls;
    *shift = 0;
    if (!t->wrap) return 1;
    int lead = 0, lx = 0;
    for (size_t p = ls; p < le; p++) {
        int c = buffer_byte(&d->buf, p);
        if (!isblank(c)) { lead = p > ls; break; }
        lx += c == '\t' ? TAB_WIDTH - lx % TAB_WIDTH : 1;
    }
    if (lead && lx * 100 <= width * ALIGN_INDENT) *shift = lx;
    int n = 1, x = 0, row_w = width;
    size_t brk = 0;
    for (size_t at = ls; at < le;) {
        int w; uint32_t cp;
        size_t next = cluster(d, at, le, x, &w, &cp);
        int space = cp < 0x80 && isblank((int)cp), wide = screen_char_cells(cp) == 2;
        if (wide && at > starts[n - 1]) brk = at;
        if (!space && x + w > row_w && x > 0) {
            if (n == max) break;
            size_t cut = brk > starts[n - 1] ? brk : at;
            starts[n++] = cut;
            row_w = width - *shift > 1 ? width - *shift : width;
            x = cells_between(d, cut, at);
            brk = 0;
            continue;
        }
        x += w;
        if (space || wide) brk = next;
        at = next;
    }
    return n;
}

static size_t row_buf[MAX_ROWS];

/* Screen/layout columns, never UTF-8 bytes. Tabs use the same stops and
 * grapheme widths as edit.c's renderer and hit testing. */
static int line_cells(const struct doc *d, size_t at)
{
    return cells_between(d, buffer_line_start(&d->buf, buffer_line_of(&d->buf, at)), at);
}

/* Where at is shown: the visual row of its line, and its column. */
static int place_of(const struct tab *t, int width, size_t at, int *row, int *x)
{
    size_t line = buffer_line_of(&t->doc->buf, at);
    int shift, n = layout(t, width, line, row_buf, MAX_ROWS, &shift), r = n - 1;
    while (r > 0 && row_buf[r] > at) r--;
    *row = r;
    if (x) *x = (r > 0 ? shift : 0) + cells_between(t->doc, row_buf[r], at);
    return n;
}

/* Cell-to-byte conversion, shared by text hit testing and block selection. */
static size_t at_column(const struct tab *t, int width, size_t line, int r, int x, int boundary)
{
    int shift, n = layout(t, width, line, row_buf, MAX_ROWS, &shift);
    r = base_clamp(r, 0, n - 1);
    int wrapped = r + 1 < n;
    size_t from = row_buf[r], end = wrapped ? row_buf[r + 1] : buffer_line_end(&t->doc->buf, line), last = from;
    x -= r > 0 ? shift : 0;
    int col = 0;
    for (size_t p = from; p < end;) {
        int w; uint32_t cp;
        size_t next = cluster(t->doc, p, end, col, &w, &cp);
        if (x < w) return boundary && x > w - x && (next < end || !wrapped) ? next : p;
        x -= w; col += w; last = p; p = next;
    }
    return wrapped ? last : end;
}

static size_t line_at_cell(const struct doc *d, size_t line, int col)
{
    return at_column(&(struct tab){ .doc = (struct doc *)d }, 1, line, 0, col, 1);
}

static int line_rows(const struct tab *t, int width, size_t line)
{
    const struct buffer *b = &t->doc->buf;
    size_t len = buffer_line_length(b, line);
    if (!t->wrap || width <= 0 || len <= (size_t)width / TAB_WIDTH) return 1;
    if (len <= (size_t)width) {
        /* Without tabs, each UTF-8 character takes at most its byte length. */
        size_t span;
        const char *text = buffer_chunk(b, buffer_line_start(b, line), &span);
        if (span >= len && !memchr(text, '\t', len)) return 1;
    }
    int shift;
    return layout(t, width, line, row_buf, MAX_ROWS, &shift);
}

/* (line, row) moved by delta visual rows, within the text. */
static void move_rows(const struct tab *t, int width, size_t *line, int *row, long delta)
{
    size_t lines = t->doc->buf.lines;
    while (delta > 0) {
        int n = line_rows(t, width, *line);
        if (*row + delta < n) { *row += (int)delta; return; }
        size_t next = fold_step(t, *line, 1);
        if (next >= lines) { *row = n - 1; return; }
        delta -= n - *row; *line = next; *row = 0;
    }
    while (delta < 0) {
        if (*row + delta >= 0) { *row += (int)delta; return; }
        if (*line == 0) { *row = 0; return; }
        delta += *row + 1;
        *line = fold_step(t, *line, -1);
        *row = line_rows(t, width, *line) - 1;
    }
}

/* Visual rows from (line, sub) to (to, row), capped at limit. */
static long rows_between(const struct tab *t, int width, size_t line, int sub, size_t to, int row, long limit)
{
    long k = 0;
    while (k < limit && (line < to || (line == to && sub < row))) {
        size_t before = line; int before_sub = sub;
        move_rows(t, width, &line, &sub, 1);
        if (line == before && sub == before_sub) break;
        k++;
    }
    return k;
}

/* The view's top at most where the text's last row is the last one shown. */
static void clamp_top(int s, struct tab *t)
{
    struct view_geom g = view_geometry(s, t);
    int h = g.rows, width = MAX(g.width, 2);
    size_t line = fold_map_line(t, t->doc->buf.lines - 1, FOLD_TO_HEADER), top = fold_map_line(t, buffer_line_of(&t->doc->buf, t->top), FOLD_TO_HEADER);
    int row = line_rows(t, width, line) - 1;
    move_rows(t, width, &line, &row, -(h - 1));
    if (top > line || (top == line && t->sub > row)) { t->top = buffer_line_start(&t->doc->buf, line); t->sub = row; }
    int n = line_rows(t, width, buffer_line_of(&t->doc->buf, t->top));
    t->sub = base_clamp(t->sub, 0, n - 1);
}

/* The cursor in view: scrolled as little as needed, or with its line in
 * the middle (a jump: go to line, a search). */
static void show_cursor(int s, struct tab *t, int center)
{
    fold_action(t, FOLD_REVEAL, buffer_line_of(&t->doc->buf, t->cursor), FOLD_OPEN, 0);
    struct view_geom g = view_geometry(s, t);
    int h = g.rows, width = MAX(g.width, 2), row, x;
    place_of(t, width, t->cursor, &row, &x);
    size_t cl = buffer_line_of(&t->doc->buf, t->cursor), tl = buffer_line_of(&t->doc->buf, t->top);
    int above = cl < tl || (cl == tl && row < t->sub);
    int below = rows_between(t, width, tl, t->sub, cl, row, h) >= h;
    if (above || below) {
        size_t line = cl; int r = row;
        move_rows(t, width, &line, &r, center ? -(h / 2) : above ? 0 : -(h - 1));
        t->top = buffer_line_start(&t->doc->buf, line); t->sub = r;
    }
    if (!t->wrap) {
        if (x < t->left) t->left = center ? MAX(x - width / 2, 0) : x;
        else if (x >= t->left + width) t->left = center ? x - width / 2 : x - width + 1;
    } else t->left = 0;
    clamp_top(s, t);
}

/*
 * The search bars and the go-to bar (KateSearchBar, KateGotoBar), at the
 * bottom of the active view. Their text fields are edited as line edits.
 */
enum { FIELD_SIZE = 1024 };

/* What can have the focus in a bar, in its Tab order. */
enum { ITEM_FIND, ITEM_NEXT, ITEM_PREV, ITEM_MODE, ITEM_CASE, ITEM_SELECTION, ITEM_POWER,
       ITEM_REPLACE, ITEM_REPLACE_ONE, ITEM_REPLACE_ALL, ITEM_FIND_ALL, ITEM_LINE, ITEM_GO };
enum { MATCH_NOTHING, MATCH_FOUND, MATCH_WRAPPED_TOP, MATCH_WRAPPED_BOTTOM, MATCH_MISMATCH, MATCH_INVALID };

static const struct ui_edit_spec edit_field_spec = { .flags = UI_EDIT_RANGE | UI_EDIT_PASTE };
static const struct ui_edit_spec number_field_spec;
static char find_text[FIELD_SIZE], replace_text[FIELD_SIZE], goto_text[FIELD_SIZE];

static struct {
    int item;
    struct ui_edit find, replace, line;
    int inc_case;            /* the incremental bar's Match case: off by default */
    int mode, power_case, selection_only; /* the power bar's: plain text, case-sensitive */
    size_t inc_start;        /* where the incremental search started (m_incInitCursor) */
    int match;               /* MATCH_*: the status label and the field's colour */
    char error[160];         /* an invalid regular expression's reason */
    struct search s;
    char compiled[FIELD_SIZE];
    int counter;
    int last;                /* the kind of the bar last shown: F3 searches as it did */
} bar = {
    .find = { .text = find_text, .size = sizeof find_text, .spec = &edit_field_spec },
    .replace = { .text = replace_text, .size = sizeof replace_text, .spec = &edit_field_spec },
    .line = { .text = goto_text, .size = sizeof goto_text, .spec = &number_field_spec },
    .power_case = 1, .last = BAR_FIND,
};

static const char *const mode_names[] = { N_("Plain text"), N_("Whole words"), N_("Escape sequences"), N_("Regular expression") };

/* A note's rows at width w: its words, then its buttons. With draw, it is
 * drawn from (x, y), its buttons clickable as id + k. */
static int note_layout(const struct note *n, int x, int y, int w, int draw, int id)
{
    uint32_t bg = draw ? note_bg(n->kind) : 0;
    int col = 1, row = 0;
    if (draw) screen_fill(x, y, w, 1, bg);
    /* The text, word by word ("<br />" as a line break, as Kate's rich text). */
    char text[800];
    size_t o = 0;
    for (const char *p = n->text; *p && o + 2 < sizeof text; p++) {
        if (strncmp(p, "<br />", 6) == 0 || strncmp(p, "<br/>", 5) == 0) {
            text[o++] = '\n'; p += p[3] == ' ' ? 5 : 4;
        } else text[o++] = *p;
    }
    text[o] = '\0';
    char *p = text;
    for (int k = 0; *p || k < n->nactions;) {
        if (*p == '\n') { row++; col = 1; p++; if (draw) screen_fill(x, y + row, w, 1, bg); continue; }
        char word[800];
        int button = !*p;
        if (button) ui_label_mnemonic(_(note_labels[n->actions[k]]), word, 64);
        else {
            size_t len = strcspn(p, " \n");
            memcpy(word, p, len); word[len] = 0;
            p += len + (p[len] == ' ');
        }
        int cells = ui_cells(word) + 2 * button;
        if (col > 1 && col + cells > w - 1) { row++; col = 1; if (draw) screen_fill(x, y + row, w, 1, bg); }
        if (draw) {
            if (button) ui_button(x + col, y + row, word, id + k);
            else ui_put_fit(x + col, y + row, word, w - col, 0, C_WTEXT, bg);
        }
        col += cells + 1;
        k += button;
    }
    return row + 1;
}

/* The matching bracket's position for the cursor (KTextEditor's
 * findMatchingBracket): the bracket after the cursor, else the one before
 * (in overwrite mode only the one after), the match of the same colour,
 * within BRACKET_LINES lines. 1 with both, else 0. */
static int bracket_pair(const struct tab *t, size_t *a, size_t *b);

/* The colours of [from, to) (syntax highlighting), or NULL: all of it C_TEXT. */
static uint32_t *colours_of(struct doc *d, size_t from, size_t to)
{
    uint32_t *c = d->syntax && to > from ? malloc((to - from) * sizeof *c) : NULL;
    if (c) syntax_paint(d->syntax, &d->buf, from, to, c, NULL, NULL);
    return c;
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

static void edit_paint_row(const struct edit_paint_context *p, const struct edit_visual_row *v,
                           const struct edit_paint_style *s)
{
    struct tab *t = p->tab;
    struct doc *d = t->doc;
    struct docui *u = d->ui;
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
            } else {
                size_t lo = 0, hi = u->nhl;
                while (lo < hi) {
                    size_t mid = (lo + hi) / 2;
                    if (u->hl[2 * mid + 1] <= at) lo = mid + 1; else hi = mid;
                }
                if (lo < u->nhl && u->hl[2 * lo] <= at && at < u->hl[2 * lo + 1])
                    bg = u->hl_replace ? C_REPLACE : C_SEARCH;
                else if (at == p->bracket_a || at == p->bracket_b) bg = C_BRACKET;
            }
        }
        if (end || fg != run_fg || bg != run_bg || style != run_style || len + 64 > sizeof run) {
            if (len) { run[len] = '\0'; content_text(p, p->x + run_x, v->y, run, run_fg, run_bg, run_style); }
            len = 0; run_fg = fg; run_bg = bg; run_style = style;
        }
        if (end) break;
        /* Tabs as spaces; a control character or a malformed byte as ?. */
        if (x >= 0 && x + cells <= p->w) {
            if (!len) run_x = x;
            if (cp == '\t') { memset(run + len, ' ', (size_t)cells); len += (size_t)cells; }
            else for (size_t q = at; q < next && len + 4 < sizeof run;) {
                size_t k;
                uint32_t c = buffer_char(&d->buf, q, &k);
                if (c < 0x20 || c == 0x7F || (k == 1 && buffer_byte(&d->buf, q) >= 0x80)) run[len++] = '?';
                else len += (size_t)base_utf8_encode(c, run + len);
                q += k ? k : 1;
            }
        }
        x += cells; rx += cells; at = next;
    }
    if (s->decorations && v->last && v->to < buffer_length(&d->buf) && mc_selected(t, v->to) && x < p->w)
        content_fill(p, p->x + MAX(0, x), v->y, p->w - MAX(0, x), 1, p->selected);
}

static void draw_text(int s)
{
    struct tab *t = tab_of(s);
    struct doc *d = t->doc;
    struct docui *u = d->ui;
    struct view_geom geom = view_geometry(s, t);
    int x0 = geom.area.x, y0 = geom.y, h = geom.rows, g = geom.gutter, tw = geom.width;
    int w = tw + g, focus = s == active && (editor_focus == FOCUS_SWITCHER ? switcher_return : editor_focus) == FOCUS_VIEW;
    struct edit_paint_context p = {
        .tab = t, .x = x0 + g, .y = y0, .w = tw, .h = h, .cw = geom.cw, .ch = geom.ch,
        .clip_x = x0 * geom.bw, .clip_w = geom.area.w * geom.bw,
        .px = x0 * geom.bw + g * geom.cw, .py = geom.top + y0 * geom.bh,
        .font = geom.own_font ? editor_font : NULL,
        .light = theme_is_light(), .normal = C_TEXT, .selected = C_SELECT,
        .bracket_a = SIZE_MAX, .bracket_b = SIZE_MAX,
    };
    size_t cl = buffer_line_of(&d->buf, t->cursor);
    bracket_pair(t, &p.bracket_a, &p.bracket_b);
    /* Build the visible-row map once, for the syntax cache and all carets. */
    struct edit_visual_row *rows = calloc((size_t)h, sizeof *rows);
    if (!rows) return;
    size_t line = fold_map_line(t, buffer_line_of(&d->buf, t->top), FOLD_TO_HEADER);
    int r = t->sub, n = 0, shift = 0;
    while (n < h && line < d->buf.lines) {
        int count = layout(t, tw, line, row_buf, MAX_ROWS, &shift);
        for (; r < count && n < h; r++, n++)
            rows[n] = (struct edit_visual_row){ line, row_buf[r], r + 1 < count ? row_buf[r + 1] : buffer_line_end(&d->buf, line),
                                                y0 + n, r ? shift : 0, r + 1 == count };
        line = fold_step(t, line, 1); r = 0;
    }
    struct edit_paint_style style = { .base = n ? rows[0].from : 0, .decorations = 1 };
    size_t span = n ? rows[n - 1].to - style.base : 0;
    if (span) {
        struct paint_cache *c = &paint_cache[s];
        struct view_key key;
        view_key_init(&key, d, 1);
        key.from = style.base; key.total = span; key.text = p.normal;
        if (!c->colour || !c->styles || memcmp(&c->key, &key, sizeof key)) {
            int ok = 1;
            if (span > c->cap) {
                uint32_t *mc = realloc(c->colour, span * sizeof *mc);
                if (mc) c->colour = mc; else ok = 0;
                uint8_t *ms = ok ? realloc(c->styles, span) : NULL;
                if (ms) { c->styles = ms; c->cap = span; } else ok = 0;
            }
            if (ok) {
                if (d->syntax) syntax_paint(d->syntax, &d->buf, style.base, style.base + span, c->colour, c->styles, NULL);
                else for (size_t i = 0; i < span; i++) { c->colour[i] = p.normal; c->styles[i] = 0; }
                c->key = key;
            } else c->key.doc = NULL;
        }
        if (c->key.doc == d) { style.colour = c->colour; style.styles = c->styles; }
    }
    content_fill(&p, x0, y0, g, h, C_BORDER);
    if (n < h && tw > 0) content_fill(&p, p.x, y0 + n, tw, h - n, C_BG);
    for (int i = 0; i < n; i++) {
        const struct edit_visual_row *v = &rows[i];
        int y = v->y, ic = t->icons ? ICON_COLS : 0, mark = bookmarked(d, v->line);
        style.bg = v->line == cl ? C_LINE : C_BG;
        if (mark) style.bg = theme_mix(style.bg, C_BOOKMARK, 26); /* KateRenderer: a tenth of the mark's colour */
        content_fill(&p, p.x, y, tw, 1, style.bg);
        if (v->from == buffer_line_start(&d->buf, v->line)) {
            if (t->numbers) {
                char num[32];
                snprintf(num, sizeof num, "%*zu", g - ic - 2, v->line + 1);
                content_text(&p, x0 + ic + 1, y, num, v->line == cl ? C_NUMBER_ON : C_NUMBER, C_BORDER, 0);
            }
            int marker = fold_marker(t, v->line);
            if (marker) { char sign[2] = { (char)marker, 0 }; content_text(&p, x0 + ic, y, sign, C_LINK, C_BORDER, 0); }
            if (ic && mark) content_fill(&p, x0, y, ic, 1, C_BOOKMARK);
        }
        uint32_t modified = line_marker(d, v->line);
        if (modified) content_text(&p, p.x - 1, y, "▌", modified, C_BORDER, 0);
        edit_paint_row(&p, v, &style);
    }
    mc_draw_carets(&p, rows, n, focus);
    free(rows);
    for (int i = u->nnotes - 1, k = 0; i >= 0 && k < h; i--) {
        const struct note *nt = &u->notes[i];
        if (nt->above) continue;
        int len = ui_cells(nt->text) + 2, col = x0 + (w > len ? (w - len) / 2 : 0);
        uint32_t bg = note_bg(nt->kind);
        char clipped[sizeof nt->text];
        size_t cn = ui_cut(nt->text, x0 + w - (col + 1), sizeof clipped - 1);
        memcpy(clipped, nt->text, cn); clipped[cn] = '\0';
        content_fill(&p, col, y0 + h - 1 - k, MIN(len, w), 1, bg);
        content_text(&p, col + 1, y0 + h - 1 - k, clipped, C_WTEXT, bg, 0);
        k++;
    }
    draw_scrollbar(s, t);
}

/* Kate's virtual column: tabs to the next stop, a character one (and one
 * past the BMP two, as UTF-16 counts them). */
static size_t virtual_column(const struct doc *d, size_t at)
{
    size_t col = 0;
    for (size_t p = buffer_line_start(&d->buf, buffer_line_of(&d->buf, at)); p < at;) {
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
    int x0 = r.x, w = r.w, row = r.y + r.h - 1;
    screen_fill(x0, row, w, 1, C_WINDOW);
    struct tab *t = tab_of(s);
    if (!t) return;
    struct doc *d = t->doc;
    char cursor[48], tabs[64];
    snprintf(cursor, sizeof cursor, "%zu:%zu", buffer_line_of(&d->buf, t->cursor) + 1, virtual_column(d, t->cursor) + 1);
    if (mc_count(t) > 1 || mc_block(t)) {
        size_t n = mc_count(t);
        snprintf(tabs, sizeof tabs, mc_block(t) ? P_("%zu cursor [BLOCK]", "%zu cursors [BLOCK]", n) :
                                                  P_("%zu cursor", "%zu cursors", n), n);
    } else snprintf(tabs, sizeof tabs, _("Soft Tabs: %d"), INDENT_WIDTH);
    const char *eol = d->format.eol == EOL_CRLF ? "CRLF" : d->format.eol == EOL_CR ? "CR" : "LF";
    const char *items[] = { doc_modified(d) ? "*" : "", cursor, d->overwrite ? _("OVERWRITE") : _("INSERT"), tabs,
                            file_encoding_name(&d->format), eol,
                            syntax_name(d->lang) };
    int total = 0;
    for (size_t i = 0; i < G_N_ELEMENTS(items); i++) total += items[i][0] ? ui_cells(items[i]) + 3 : 0;
    int x = MAX(x0, x0 + w - total);
    for (size_t i = 0; i < G_N_ELEMENTS(items); i++) {
        if (!items[i][0]) continue;
        int n = ui_cells(items[i]);
        ui_put_fit(x + 1, row, items[i], x0 + w - x - 1, 0, i == 0 ? C_LINK : C_WTEXT, C_WINDOW);
        if (i == 1 || i == 2) ui_hit(x, row, n + 2, 1, HIT_STATUS + s * 10 + (i == 2));
        x += n + 3;
    }
}

static int goto_digit(uint32_t cp, void *arg) { (void)arg; return (cp >= '0' && cp <= '9') || cp == '-'; }

static const struct ui_edit_spec number_field_spec = { .flags = UI_EDIT_RANGE | UI_EDIT_PASTE, .allow = goto_digit };

/* Row/order, focus traversal and field ownership all follow this table. */
static const struct bar_control {
    int row;
    unsigned modes;
    const char *label;
    struct ui_edit *field;
    int needs_pattern;
    char find_mnemonic, power_mnemonic;
} bar_controls[] = {
    [ITEM_FIND] = { 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Find:"), &bar.find, 0, 'i', 'd' },
    [ITEM_NEXT] = { 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Next"), NULL, 1, 0, 0 },
    [ITEM_PREV] = { 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Previous"), NULL, 1, 0, 0 },
    [ITEM_MODE] = { 0, 1u << BAR_POWER, N_("&Mode: %s"), NULL, 0, 0, 'm' },
    [ITEM_CASE] = { 0, (1u << BAR_FIND) | (1u << BAR_POWER), N_("Match case"), NULL, 0, 0, 0 },
    [ITEM_SELECTION] = { 0, 1u << BAR_POWER, N_("Selection only"), NULL, 0, 0, 0 },
    [ITEM_POWER] = { 0, 1u << BAR_FIND, N_("Replace..."), NULL, 0, 0, 0 },
    [ITEM_REPLACE] = { 1, 1u << BAR_POWER, N_("Replace:"), &bar.replace, 0, 0, 'l' },
    [ITEM_REPLACE_ONE] = { 1, 1u << BAR_POWER, N_("&Replace"), NULL, 1, 0, 'r' },
    [ITEM_REPLACE_ALL] = { 1, 1u << BAR_POWER, N_("Replace &All"), NULL, 1, 0, 'a' },
    [ITEM_FIND_ALL] = { 1, 1u << BAR_POWER, N_("&Find All"), NULL, 1, 0, 'f' },
    [ITEM_LINE] = { 0, 1u << BAR_GOTO, N_("Line:"), &bar.line, 0, 0, 0 },
    [ITEM_GO] = { 0, 1u << BAR_GOTO, N_("Go to"), NULL, 0, 0, 0 },
};

static int pattern_ok(void);

static struct node *tree_nodes[8192];
static int tree_depth[8192];

static int tree_clamp(int reveal)
{
    int n = tree_rows(project, tree_nodes, tree_depth, G_N_ELEMENTS(tree_nodes));
    int h = MAX(screen_rows() - 3, 1);
    tree_sel = n ? base_clamp(tree_sel, 0, n - 1) : -1;
    if (reveal && n) ui_scroll_to_entry(tree_sel, n, h, &tree_top, NULL, NULL);
    else tree_top = base_clamp(tree_top, 0, MAX(n - h, 0));
    return n;
}

static void say_toast(const char *msg);

static void project_skipped(int count)
{
    if (!count) return;
    char note[160];
    snprintf(note, sizeof note, P_("Skipped %d project entry that could not be inspected.",
                                      "Skipped %d project entries that could not be inspected.", count), count);
    say_toast(note);
}

static void project_error(void)
{
    int error = errno;
    char note[512];
    snprintf(note, sizeof note, _("Cannot read the project: %s"), strerror(error));
    say_toast(note);
    say("edit: project %s: %s", project->root, strerror(error));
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
    if (project_refresh(project) < 0) { project_error(); return; }
    int skipped = project->top->skipped;
    n = tree_rows(project, tree_nodes, tree_depth, 8192);
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX];
        node_path(project, tree_nodes[i], path, sizeof path);
        if (strcmp(path, selected) == 0) tree_sel = i;
        if (strcmp(path, first) == 0) tree_top = i;
        if (tree_nodes[i]->expanded) skipped += tree_nodes[i]->skipped;
    }
    project_skipped(skipped);
    tree_clamp(0);
}

static void side_row(struct ui_rect area, int depth, const char *mark, const char *name, uint32_t fg, uint32_t bg)
{
    char line[400];
    snprintf(line, sizeof line, "%*s%s%s", 1 + 2 * depth, "", mark, name);
    screen_fill(area.col, area.row, area.cols, 1, bg);
    ui_put_fit(area.col, area.row, line, area.cols, 0, fg, bg);
}

static void tree_draw_row(int i, struct ui_rect area, int selected, void *arg)
{
    (void)arg;
    struct node *nd = tree_nodes[i];
    int tree_focused = (editor_focus == FOCUS_SWITCHER ? switcher_return : editor_focus) == FOCUS_TREE;
    side_row(area, tree_depth[i], nd->dir ? (nd->expanded ? "- " : "+ ") : "  ", nd->name,
             selected && tree_focused ? C_ON_FOCUS(0x2A2E32) : nd->dir ? C_LINK : C_WTEXT,
             selected ? (tree_focused ? C_FOCUS : C_BORDER) : C_WINDOW);
}

/* Files open on a click; folders on their disclosure mark or a double click. */
static int side_row_opens(const struct pointer_event *e, int folder, int depth)
{
    return !folder || e->clicks == 2 || e->col == 1 + 2 * depth;
}

static int tab_label(struct doc *d, char *label, size_t size)
{
    char name[256];
    doc_name(d, name, sizeof name);
    snprintf(label, size, " %s%s ", doc_modified(d) ? "*" : "", name);
    return ui_cells(label);
}

static struct ui_list sidebar_rows;
static void modal_underlay(void *arg)
{
    int cols = screen_cols(), rows = screen_rows();
    ui_hits_clear();
    screen_fill(0, 0, cols, rows, C_WINDOW);
    if (sidebar) {
        screen_fill(0, 2, SIDE_W, rows - 2, C_WINDOW);
        screen_fill(SIDE_W, 2, 1, rows - 2, C_SEPARATOR);
        char projects[PATH_MAX + 16];
        snprintf(projects, sizeof projects, _("Projects: %s"), project && project->top ? project->top->name : "");
        const char *labels[] = { _("Documents"), projects };
        for (int i = 0, x = 1; i < 2 && x < SIDE_W - 2; i++) {
            int n = ui_cells(labels[i]), on = side_view == i, end = MIN(x + n, SIDE_W - 2);
            uint32_t bg = on ? C_BORDER : C_WINDOW;
            screen_fill(x, 2, end - x, 1, bg);
            ui_put_fit(x, 2, labels[i], end - x, 0, on ? C_WTEXT : C_DIM, bg);
            ui_hit(x, 2, end - x, 1, HIT_SIDE_TAB + i);
            x = end + 2;
        }
        int documents = side_view == SIDE_DOCUMENTS, y = documents ? 4 : 3;
        int *top = documents ? &docs_top : &tree_top;
        sidebar_rows = (struct ui_list){ .area = {0, y, SIDE_W, rows - y}, .wheel_rows = WHEEL_LINES,
            .flags = UI_LIST_WHEEL_SCROLL, .hit_base = documents ? HIT_DOCROW : HIT_TREE, .selected = -1 };
        if (documents) docs_prepare(&sidebar_rows);
        else { sidebar_rows.count = tree_clamp(0); sidebar_rows.draw = tree_draw_row; sidebar_rows.selected = tree_sel; }
        sidebar_rows.top = *top;
        ui_list_draw(&sidebar_rows);
        *top = sidebar_rows.top;
    }
    for (int s = 0; s < nspaces; s++) {
        struct edit_rect r = space_rect(s);
        int x0 = r.x, w = r.w;
        if (r.x > (sidebar ? SIDE_W + 1 : 0)) screen_fill(r.x - 1, r.y, 1, r.h, C_SEPARATOR);
        if (r.y > 2) screen_fill(r.x, r.y - 1, r.w, 1, C_SEPARATOR);
        struct space *sp = &spaces[s];
        screen_fill(x0, r.y, w, 1, C_WINDOW);
        ui_hit(x0, r.y, w, 1, HIT_TABBAR + s);
        char label[300];
        int first = 0;
        for (int i = sp->cur, used = 0; i >= 0; i--) {
            int width = tab_label(sp->tabs[i].doc, label, sizeof label) + 2;
            if (width > w - used) break;
            used += width;
            first = i;
        }
        tab_hits[s].first = first;
        tab_hits[s].count = 0;
        for (int i = first, x = x0; i < sp->ntabs && x < x0 + w; i++) {
            int n = tab_label(sp->tabs[i].doc, label, sizeof label);
            int on = i == sp->cur, end = MIN(x + n + 2, x0 + w);
            uint32_t bg = on ? (s == active ? C_BG : C_BORDER) : C_WINDOW, fg = on ? C_WTEXT : C_DIM;
            screen_fill(x, r.y, end - x, 1, bg);
            ui_put_fit(x, r.y, label, end - x, 0, fg, bg);
            int slot = i - first;
            if (slot < (HIT_TREE - HIT_TAB) / (2 * MAX_SPACES)) {
                int id = HIT_TAB + 2 * (slot * MAX_SPACES + s);
                ui_hit(x, r.y, end - x, 1, id);
                if (x + n + 1 < x0 + w) ui_hit(x + n, r.y, 1, 1, id + 1);
                tab_hits[s].count++;
            }
            if (x + n + 1 < x0 + w) screen_text(x + n, r.y, "x", fg, bg);
            x = end;
        }
        struct tab *t = tab_of(s);
        if (!t) {
            struct view_geom g = view_geometry(s, NULL);
            int y0 = g.y, h = g.rows, y = y0 + h / 3;
            screen_fill(x0, y0 - 1, w, h + 1, C_BG);
            ui_put_fit(x0 + 2, y, _("No document is open."), w - 2, 0, C_WTEXT, C_BG);
            int c = ui_button(x0 + 2, y + 2, _("New File"), HIT_WELCOME + s * 10);
            ui_button(c, y + 2, _("Open File..."), HIT_WELCOME + s * 10 + 1);
        } else {
            int y = r.y + 1;
            struct docui *u = t->doc->ui;
            for (int i = 0; i < u->nnotes; i++)
                if (u->notes[i].above) y += note_layout(&u->notes[i], x0, y, w, 1, HIT_ACTION + s * 100 + i * 10);
            draw_text(s);
        }
        draw_status(s);
    }
    if (bar_kind) {
        struct edit_rect r = space_rect(active);
        int x0 = r.x, w = r.w, height = bar_kind == BAR_POWER ? 2 : 1, y = r.y + r.h - 1 - height;
        int end = x0 + w, label_width = 0, x[2] = { x0 + 1, x0 + 1 }, ok = bar_kind == BAR_GOTO || pattern_ok();
        unsigned mode = 1u << bar_kind;
        screen_fill(x0, y, w, height, C_WINDOW);
        for (size_t i = 0; i < G_N_ELEMENTS(bar_controls); i++)
            if (bar_controls[i].field && (bar_controls[i].modes & mode))
                label_width = MAX(label_width, ui_cells(_(bar_controls[i].label)));
        for (size_t i = 0; i < G_N_ELEMENTS(bar_controls); i++) {
            if (!(bar_controls[i].modes & mode)) continue;
            int id = (int)i, k = bar_controls[i].row, row = y + k;
            int focus = (editor_focus == FOCUS_SWITCHER ? switcher_return : editor_focus) == FOCUS_BAR && bar.item == id;
            const char *label = _(bar_controls[i].label);
            if (bar_controls[i].field) {
                int col = x0 + 2 + label_width, width = id == ITEM_LINE ? 12 : MAX(w / 4, 12);
                uint32_t bg = id != ITEM_FIND ? C_FIELD :
                              bar.match == MATCH_MISMATCH || bar.match == MATCH_INVALID ? C_BAD_FIELD :
                              bar.match ? C_OK_FIELD : C_FIELD;
                screen_text(x[k], row, label, C_WTEXT, C_WINDOW);
                ui_edit_draw(bar_controls[i].field, (struct ui_rect){ col, row, width, 1 }, C_WTEXT, bg,
                             focus ? C_ON_FOCUS(0x2A2E32) : C_WTEXT, focus ? C_FOCUS : bg);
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
                if (id == ITEM_MODE) { snprintf(title, sizeof title, label, _(mode_names[bar.mode])); label = title; }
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
            static const char *const match_labels[] = {
                [MATCH_WRAPPED_TOP] = N_("Reached top, continued from bottom"),
                [MATCH_WRAPPED_BOTTOM] = N_("Reached bottom, continued from top"),
                [MATCH_MISMATCH] = N_("Not found"),
            };
            int last = bar_kind == BAR_POWER;
            uint32_t fg = bar.match == MATCH_MISMATCH || bar.match == MATCH_INVALID ? theme_rgb(THEME_ERROR, 0xFF9090) : C_DIM;
            const char *status = bar.match == MATCH_INVALID ? bar.error :
                                 bar.match >= MATCH_WRAPPED_TOP && bar.match <= MATCH_MISMATCH ? _(match_labels[bar.match]) : "";
            ui_put_fit(x[last], y + last, status, end - x[last], 0, fg, C_WINDOW);
        }
    }
    preview_draw();
    /* A shared prompt occupies the bottom four rows; keep its IME above it. */
    ui_ime_draw_overlay(&(struct ui_ime_overlay){ .col = 1, .row = rows - (arg ? 5 : 1), .width = cols, .fill = 1,
        .bg = theme_rgb(THEME_PANEL, 0x182848), .preedit_fg = theme_rgb(THEME_FG, 0xFFFFFF),
        .candidates_fg = theme_rgb(THEME_ACCENT_TEXT, 0xB8D8FF) });
    if (toast[0] && uptime() < toast_until) {
        int n = ui_cells(toast), col = cols > n ? (cols - n) / 2 : 0;
        uint32_t bg = theme_rgb(THEME_PANEL, 0x183860);
        screen_fill(col, rows - 4, n, 1, bg);
        screen_text(col, rows - 4, toast, theme_rgb(THEME_FG, 0xFFFFFF), bg);
        toast_shown = 1;
    } else toast_shown = 0;
    editor_menu(-1);
    switcher_draw();
    screen_bar("edit", ime_mode_label());
}

static void draw(void) { modal_underlay(NULL); screen_flush(); }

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
static int word_char(uint32_t c) { return c == '_' || iswalnum((wint_t)c); }
static int is_space(uint32_t c) { return (c < 0x80 && isblank((int)c)) || (c >= 0x80 && iswspace((wint_t)c)); }

/* The line's character boundaries (code points and byte offsets) plus the
 * index of `at` (stored in *idx when non-NULL). Free cp and at after use. */
struct chars { uint32_t *cp; size_t *at; size_t n; };

static size_t line_chars(const struct doc *d, size_t line, size_t at, struct chars *c)
{
    size_t ls = buffer_line_start(&d->buf, line), le = buffer_line_end(&d->buf, line), idx = 0;
    c->cp = malloc((le - ls + 1) * sizeof *c->cp);
    c->at = malloc((le - ls + 1) * sizeof *c->at);
    c->n = 0;
    for (size_t p = ls; c->cp && c->at && p < le;) {
        size_t k;
        c->at[c->n] = p;
        if (p < at) idx++;
        c->cp[c->n++] = buffer_char(&d->buf, p, &k);
        p += k ? k : 1;
    }
    if (c->at) c->at[c->n] = le;
    return idx;
}

/* KateViewInternal::wordNext / wordPrev share the line's character index. */
static size_t word_step(const struct doc *d, size_t at, int dir)
{
    size_t line = buffer_line_of(&d->buf, at);
    if (dir > 0 && at >= buffer_line_end(&d->buf, line)) return line + 1 < d->buf.lines ? buffer_line_start(&d->buf, line + 1) : at;
    struct chars c;
    size_t col = line_chars(d, line, at, &c), i = col, r = c.at ? c.at[0] : at;
    if (!c.cp || !c.at) { free(c.cp); free(c.at); return at; }
    if (dir > 0) {
        if (i < c.n && in_word(c.cp[i])) {
            while (i < c.n && word_char(c.cp[i])) i++;
            while (i < c.n && is_space(c.cp[i])) i++;
            if (i == col) i++;
        } else {
            while (i < c.n && !in_word(c.cp[i]) && !is_space(c.cp[i])) i++;
            while (i < c.n && is_space(c.cp[i])) i++;
        }
        r = c.at[i];
    } else {
        while (i > 0 && is_space(c.cp[i - 1])) i--;
        if (i == 0 && line > 0 && col == 0) r = buffer_line_end(&d->buf, line - 1);
        else if (i > 0 && in_word(c.cp[i - 1])) {
            long k = (long)(col < c.n ? col : c.n - 1) - 1;
            if (col == c.n && k >= 0 && iswalpha((wint_t)c.cp[k + 1]) && is_space(c.cp[k])) k++;
            while (k > 0 && is_space(c.cp[k])) k--;
            while (k > 0 && word_char(c.cp[k])) k--;
            if (k >= 0 && !word_char(c.cp[k])) k++;
            size_t jump = k < 0 ? 0 : (size_t)k == col && col > 0 ? col - 1 : (size_t)k;
            r = c.at[jump];
        } else if (i > 0) {
            while (i > 0 && !in_word(c.cp[i - 1]) && !is_space(c.cp[i - 1])) i--;
            r = c.at[i];
        }
    }
    free(c.cp); free(c.at);
    return r;
}

/* KTextEditor's wordRangeAt: the run of word characters around at. */
static void word_at(const struct doc *d, size_t at, size_t *a, size_t *b)
{
    struct chars c;
    size_t i = line_chars(d, buffer_line_of(&d->buf, at), at, &c);
    *a = *b = at;
    if (c.cp && c.at) {
        size_t s = i, e = i;
        while (s > 0 && in_word(c.cp[s - 1])) s--;
        while (e < c.n && in_word(c.cp[e])) e++;
        *a = c.at[s]; *b = c.at[e];
    }
    free(c.cp); free(c.at);
}

/* The first character that is not a space, or -1 (Kate's firstChar). */
static long first_char(const struct doc *d, size_t line)
{
    size_t ls = buffer_line_start(&d->buf, line), le = buffer_line_end(&d->buf, line);
    for (size_t p = ls; p < le; p++) if (!isblank(buffer_byte(&d->buf, p))) return (long)(p - ls);
    return -1;
}

/* A move of the cursor by the user: the selection follows it or ends, and
 * the edit before it can no more grow (undoCancel's safe point). */
static void move_to(int s, struct tab *t, size_t at, int sel, int keep_goal)
{
    t->cursor = at;
    if (!sel) t->anchor = at;
    else { primary_pending = 1; primary_since = uptime(); }
    if (!keep_goal) t->goal = -1;
    doc_safe_point(t->doc);
    show_cursor(s, t, 0);
}

static void remove_selection(struct tab *t)
{
    size_t a, b;
    sel_range(t, &a, &b);
    doc_edit(t->doc, a, NULL, b - a);
    t->cursor = t->anchor = a;
}

/* An edit can rename an untitled buffer; reveal the resulting caret. */
static void show_edit(int s, struct tab *t)
{
    if (!t->doc->path[0]) update_name(t->doc);
    show_cursor(s, t, 0);
}

/* checkCursorForAutobrace: the pair is forgotten when the cursor leaves it. */
/* KTextEditor's typeChars: over the selection, or in overwrite mode over as
 * many characters as are typed (not past the line's end); a tab as spaces
 * to the next indentation stop (ReplaceTabsDyn). */
static int match_bracket(struct doc *d, size_t at, size_t *other);

static void type_text(int s, struct tab *t, const char *text, size_t len)
{
    struct doc *d = t->doc;
    if (d->readonly || len == 0) return;
    struct docui *u = d->ui;
    int typed = (unsigned char)text[0], selected = has_sel(t), closing = 0;
    const char *pairs = "()[]{}<>", *pair = typed ? strchr(pairs, typed) : NULL;
    if (typed == ')' || typed == ']' || typed == '}') {
        size_t other;
        if (t->cursor < buffer_line_end(&d->buf, buffer_line_of(&d->buf, t->cursor)) && buffer_byte(&d->buf, t->cursor) == typed &&
            match_bracket(d, t->cursor, &other)) {
            move_to(s, t, t->cursor + 1, 0, 0); /* type over a balanced closer */
            return;
        }
    }
    if (len == 1 && u->autobrace && u->ab_char == typed && t->cursor >= u->ab_start &&
        t->cursor < u->ab_end && buffer_byte(&d->buf, t->cursor) == typed) {
        u->autobrace = 0;
        move_to(s, t, t->cursor + 1, 0, 0);
        return;
    }
    if (pair && (selected || (len == 1 && pair - pairs < 6 && (pair - pairs) % 2 == 0)))
        closing = pairs[(pair - pairs) ^ 1];
    else if ((selected || len == 1) && (typed == '\'' || typed == '"')) closing = typed;
    if (selected && closing) {
        /* Keep the enclosed text selected. */
        size_t a, b;
        sel_range(t, &a, &b);
        char c = (char)closing;
        mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
        doc_edit(d, b, &c, 1);
        doc_edit(d, a, text, len);
        t->anchor = a + len; t->cursor = b + len;
        mc_transaction(d, t->cursor, t->anchor, MC_END);
        show_edit(s, t);
        return;
    }
    char spaces[INDENT_WIDTH];
    if (len == 1 && text[0] == '\t') {
        size_t col = virtual_column(d, MIN(t->anchor, t->cursor));
        len = INDENT_WIDTH - col % INDENT_WIDTH;
        memset(spaces, ' ', len);
        text = spaces;
    }
    mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
    if (has_sel(t)) {
        remove_selection(t);
    } else if (d->overwrite) {
        size_t le = buffer_line_end(&d->buf, buffer_line_of(&d->buf, t->cursor)), end = t->cursor;
        const unsigned char *p = (const unsigned char *)text, *last = p + len;
        while (p < last && end < le) {
            base_utf8_decode(&p, last);
            end = MIN(buffer_next_cluster(&d->buf, end), le);
        }
        doc_edit(d, t->cursor, NULL, end - t->cursor);
    }
    doc_edit(d, t->cursor, text, len);
    /* The closing bracket after what was typed, unless a letter or a digit
     * follows; the cursor stays before it. */
    if (closing) {
        size_t pos = t->cursor;
        int ok = 1;
        if (closing == '\'' || closing == '"') {
            if (closing == '\'') {
                if (!d->syntax || d->lang == syntax_by_name("Markdown")) ok = 0;
                else if (pos >= 2) {
                    const char *cap = syntax_capture_at(d->syntax, &d->buf, pos - 2);
                    if (strncmp(cap, "comment", 7) == 0 || strncmp(cap, "string", 6) == 0 ||
                        strncmp(cap, "text", 4) == 0 || strncmp(cap, "markup", 6) == 0) ok = 0;
                }
            }
            size_t ls = buffer_line_start(&d->buf, buffer_line_of(&d->buf, pos)), count = 0;
            for (size_t p = ls; ok && p < pos; p++) {
                if (buffer_byte(&d->buf, p) != closing) continue;
                size_t slashes = 0;
                while (p - slashes > ls && buffer_byte(&d->buf, p - slashes - 1) == '\\') slashes++;
                count += slashes % 2 == 0;
            }
            if (count % 2 == 0) ok = 0;
        }
        if (ok) {
            u->ab_char = closing;
            size_t le = buffer_line_end(&d->buf, buffer_line_of(&d->buf, pos)), n;
            uint32_t next = pos < le ? buffer_char(&d->buf, pos, &n) : ' ';
            if (!(pos < le && !iswspace((wint_t)next) && iswalnum((wint_t)next))) {
                char c = (char)closing;
                doc_edit(d, pos, &c, 1);
                t->cursor = pos;
                u->autobrace = 1; u->ab_start = pos - 1; u->ab_end = pos + 1;
            }
        }
    }
    t->anchor = t->cursor;
    mc_transaction(d, t->cursor, t->anchor, MC_END);
    show_edit(s, t);
}

enum { NEWLINE_INDENT, NEWLINE_PLAIN, NEWLINE_SMART, NEWLINE_ABOVE, NEWLINE_BELOW };

/* Return (the normal indenter), Ctrl+Return (no indent), Shift+Return (the
 * line's leading non-word characters again), Ctrl+Alt+Return and
 * Ctrl+Shift+Return (a line above or below). */
static void newline(int s, struct tab *t, int how)
{
    if (t->doc->readonly) return;
    struct doc *d = t->doc;
    mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
    if (how == NEWLINE_SMART) {
        size_t line = buffer_line_of(&d->buf, t->cursor), ls = buffer_line_start(&d->buf, line), le = buffer_line_end(&d->buf, line), keep = le - ls;
        long first = first_char(d, line), col = (long)(t->cursor - ls);
        if (first >= 0) {
            size_t p = ls + (size_t)(first < col ? first : col);
            while (p < le && p < t->cursor) {
                size_t k; uint32_t c = buffer_char(&d->buf, p, &k);
                if (word_char(c)) break;
                p += k ? k : 1;
            }
            keep = p - ls;
        }
        char *lead = buffer_dup(&d->buf, ls, keep);
        doc_edit(d, t->cursor, "\n", 1);
        if (lead) doc_edit(d, buffer_line_start(&d->buf, line + 1), lead, keep);
        free(lead);
    } else {
        if (has_sel(t)) remove_selection(t);
        size_t line = buffer_line_of(&d->buf, t->cursor);
        if (how == NEWLINE_BELOW) t->cursor = buffer_line_end(&d->buf, line);
        else if (how == NEWLINE_ABOVE) t->cursor = line > 0 ? buffer_line_end(&d->buf, line - 1) : 0;
        doc_edit(d, t->cursor, "\n", 1);
        if (how == NEWLINE_ABOVE && line == 0) t->cursor = 0;
        if (how != NEWLINE_PLAIN) {
            size_t cur_line = buffer_line_of(&d->buf, t->cursor);
            long prev = (long)cur_line - 1;
            while (prev >= 0 && buffer_line_length(&d->buf, (size_t)prev) == 0) prev--;
            if (prev >= 0) {
                size_t ps = buffer_line_start(&d->buf, (size_t)prev), pe = ps;
                while (pe < buffer_line_end(&d->buf, (size_t)prev) && isblank(buffer_byte(&d->buf, pe))) pe++;
                char *ws = buffer_dup(&d->buf, ps, pe - ps);
                size_t ls = buffer_line_start(&d->buf, cur_line), le = ls;
                while (le < buffer_line_end(&d->buf, cur_line) && isblank(buffer_byte(&d->buf, le))) le++;
                doc_edit(d, ls, NULL, le - ls);
                if (ws) doc_edit(d, ls, ws, pe - ps);
                free(ws);
            }
        }
    }
    t->anchor = t->cursor;
    mc_transaction(d, t->cursor, t->anchor, MC_END);
    show_edit(s, t);
}

/* KateAutoIndent::changeIndent over [a, b]: empty lines left as they are
 * (unless all are), nor the last line when b is at its start. */
static void change_indent(struct tab *t, int change, int whole_lines)
{
    struct doc *d = t->doc;
    if (d->readonly) return;
    size_t a, b;
    sel_range(t, &a, &b);
    size_t first = buffer_line_of(&d->buf, a), last = buffer_line_of(&d->buf, b), skipped = 0;
    if (!whole_lines && a == b) b = buffer_line_start(&d->buf, first);
    int delta = change * INDENT_WIDTH;
    mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && skipped <= last - first) break;
        for (size_t l = first; l <= last; l++) {
            size_t ls = buffer_line_start(&d->buf, l), end = buffer_line_end(&d->buf, l), p = ls;
            if (pass == 0 && (ls == end || (l == last && b == ls))) { skipped++; continue; }
            int depth = 0, tabs = 0;
            for (; p < end && isblank(buffer_byte(&d->buf, p)); p++) {
                int tab = buffer_byte(&d->buf, p) == '\t';
                depth = tab ? (depth / TAB_WIDTH + 1) * TAB_WIDTH : depth + 1;
                tabs |= tab;
            }
            size_t old = p - ls;
            int extra = depth % INDENT_WIDTH;
            depth += delta + (extra > 0 ? (delta < 0 ? INDENT_WIDTH - extra : -extra) : 0);
            if (depth < 0) depth = 0;
            if (!tabs && old == (size_t)depth) continue;
            char *ws = malloc((size_t)depth + 1);
            if (!ws) continue;
            memset(ws, ' ', (size_t)depth);
            doc_edit(d, ls, ws, (size_t)depth);
            doc_edit(d, ls + (size_t)depth, NULL, old);
            free(ws);
        }
    }
    mc_transaction(d, t->cursor, t->anchor, MC_END);
}

/* Delete by grapheme, code point, word or whole selected lines. Backspace
 * in leading space indents instead; ordinary word delete starts at the caret. */
static void delete_text(int s, struct tab *t, enum mc_operation op, int right)
{
    if (t->doc->readonly) return;
    struct doc *d = t->doc;
    size_t at = t->cursor, line = buffer_line_of(&d->buf, at), ls = buffer_line_start(&d->buf, line);
    int back_pair = op == MC_BACKSPACE && !has_sel(t);
    mc_transaction(d, at, t->anchor, MC_BEGIN);
    if (op == MC_LINES) {
        size_t a, b;
        sel_range(t, &a, &b);
        size_t first = buffer_line_of(&d->buf, a), last = buffer_line_of(&d->buf, b);
        if (last > first && b == buffer_line_start(&d->buf, last)) last--;
        size_t from = last + 1 >= d->buf.lines && first ? buffer_line_end(&d->buf, first - 1) : buffer_line_start(&d->buf, first);
        doc_edit(d, from, NULL, buffer_line_start(&d->buf, last + 1) - from);
    } else if (op == MC_WORD) {
        size_t to = word_step(d, at, right ? 1 : -1);
        doc_edit(d, MIN(to, at), NULL, MAX(to, at) - MIN(to, at));
    } else if (has_sel(t)) remove_selection(t);
    else if (op == MC_BACKSPACE) {
        if (at > ls) {
            long first = first_char(d, line);
            if (first < 0 || virtual_column(d, ls + (size_t)first) >= virtual_column(d, at))
                change_indent(t, -1, 0);
            else {
                size_t from = buffer_prev_char(&d->buf, at);
                doc_edit(d, from, NULL, at - from);
            }
        } else if (line) doc_edit(d, at - 1, NULL, 1);
    } else if (at < buffer_length(&d->buf)) {
        size_t le = buffer_line_end(&d->buf, line);
        size_t next = at < le ? MIN(buffer_next_cluster(&d->buf, at), le) : at + 1;
        doc_edit(d, at, NULL, next - at);
    }
    if (op != MC_DELETE || back_pair) t->anchor = t->cursor;
    if (back_pair) {
        struct docui *u = d->ui;
        if (u->autobrace && u->ab_end == u->ab_start + 1 && t->cursor == u->ab_start && t->cursor < buffer_length(&d->buf)) {
            u->autobrace = 0;
            doc_edit(d, t->cursor, NULL, 1);
        }
    }
    mc_transaction(d, t->cursor, t->anchor, MC_END);
    show_edit(s, t);
}

static int text_at(struct doc *d, size_t at, const char *str)
{
    size_t n = strlen(str);
    if (at + n > buffer_length(&d->buf)) return 0;
    char *s = buffer_dup(&d->buf, at, n);
    int same = s && memcmp(s, str, n) == 0;
    free(s);
    return same;
}

/* Remove str at line's start/end (or inside leading/trailing blanks). */
static int remove_at_edge(struct doc *d, size_t line, const char *str, int at_end)
{
    size_t ls = buffer_line_start(&d->buf, line), le = buffer_line_end(&d->buf, line), n = strlen(str);
    size_t p1 = ls, p2 = ls;
    if (at_end) {
        size_t last = le;
        while (last > ls && isblank(buffer_byte(&d->buf, last - 1))) last--;
        p1 = le >= ls + n ? le - n : SIZE_MAX;
        p2 = last >= ls + n ? last - n : SIZE_MAX;
    } else {
        long first = first_char(d, line);
        p1 = ls + n <= le ? ls : SIZE_MAX;
        p2 = first >= 0 && ls + (size_t)first + n <= le ? ls + (size_t)first : SIZE_MAX;
    }
    size_t pos[2] = { p1, p2 };
    for (int i = 0; i < 2; i++) if (pos[i] != SIZE_MAX && text_at(d, pos[i], str)) {
        doc_edit(d, pos[i], NULL, n);
        return 1;
    }
    return 0;
}

enum { COMMENT, UNCOMMENT, TOGGLE_COMMENT };

/* KTextEditor's commentSelection, with the marks of the document's
 * language (one language for all of it: tree-sitter's injections are not
 * read). */
static int comment(int s, struct tab *t, int how)
{
    struct doc *d = t->doc;
    const char *mark, *start, *end;
    int after;
    syntax_comment_marks(d->lang, &mark, &after, &start, &end);
    if (d->readonly || (!mark && !(start && end))) return 0;
    size_t a, b;
    sel_range(t, &a, &b);
    int sel = has_sel(t), done = 0;
    size_t line = buffer_line_of(&d->buf, t->cursor);
    char m1[16] = "", st[16] = "", en[16] = ""; /* the marks with their space */
    if (mark) snprintf(m1, sizeof m1, "%s ", mark);
    if (start && end) { snprintf(st, sizeof st, "%s ", start); snprintf(en, sizeof en, " %s", end); }
    mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
    if (how == COMMENT) {
        if (!sel) {
            if (mark) {
                long first = first_char(d, line);
                doc_edit(d, buffer_line_start(&d->buf, line) + (after && first > 0 ? (size_t)first : 0), m1, strlen(m1));
            } else {
                doc_edit(d, buffer_line_start(&d->buf, line), st, strlen(st));
                doc_edit(d, buffer_line_end(&d->buf, line), en, strlen(en));
            }
        } else {
            size_t sl = buffer_line_of(&d->buf, a), el = buffer_line_of(&d->buf, b);
            long first = first_char(d, sl);
            if (start && end &&
                (!mark || (long)(a - buffer_line_start(&d->buf, sl)) > first ||
                 (b > buffer_line_start(&d->buf, el) && b < buffer_line_end(&d->buf, el)))) {
                size_t e = b == buffer_line_start(&d->buf, el) && el > 0 ? buffer_line_end(&d->buf, el - 1) : b;
                doc_edit(d, e, end, strlen(end));
                doc_edit(d, a, start, strlen(start));
            } else if (mark) {
                if (b == buffer_line_start(&d->buf, el) && el > sl) el--;
                size_t col = 0;
                if (after) {
                    col = SIZE_MAX;
                    for (size_t l = el + 1; l-- > sl;) {
                        if (buffer_line_length(&d->buf, l) == 0) continue;
                        long f = first_char(d, l);
                        col = MIN(col, f > 0 ? (size_t)f : 0);
                    }
                    if (col == SIZE_MAX) col = 0;
                }
                for (size_t l = el + 1; l-- > sl;) doc_edit(d, buffer_line_start(&d->buf, l) + col, m1, strlen(m1));
            }
        }
        done = 1;
    } else if (!sel) {
        if (mark) done = remove_at_edge(d, line, m1, 0) || remove_at_edge(d, line, mark, 0);
        if (!done && start && end) {
            done = remove_at_edge(d, line, st, 0) || remove_at_edge(d, line, start, 0);
            if (done && !remove_at_edge(d, line, en, 1)) remove_at_edge(d, line, end, 1);
        }
    } else {
        size_t sl = buffer_line_of(&d->buf, a), el = buffer_line_of(&d->buf, b);
        /* The start and end marks around the selection, inside its spaces. */
        if (start && end) {
            size_t p = a, q = b;
            while (p < q && (isblank(buffer_byte(&d->buf, p)) || buffer_byte(&d->buf, p) == '\n')) p++;
            while (q > p && (isblank(buffer_byte(&d->buf, q - 1)) || buffer_byte(&d->buf, q - 1) == '\n')) q--;
            if (q >= p + strlen(start) + strlen(end) && text_at(d, p, start) && text_at(d, q - strlen(end), end)) {
                doc_edit(d, q - strlen(end), NULL, strlen(end));
                doc_edit(d, p, NULL, strlen(start));
                done = 1;
            }
        }
        if (!done && mark) {
            if (b == buffer_line_start(&d->buf, el) && el > sl) el--;
            int all = 1;
            for (size_t l = sl; how == TOGGLE_COMMENT && l <= el && all; l++) {
                if (buffer_line_length(&d->buf, l) == 0) continue;
                long f = first_char(d, l);
                all = f >= 0 && text_at(d, buffer_line_start(&d->buf, l) + (size_t)f, mark);
            }
            if (all) for (size_t l = el + 1; l-- > sl;)
                done = remove_at_edge(d, l, m1, 0) || remove_at_edge(d, l, mark, 0) || done;
        }
    }
    mc_transaction(d, t->cursor, t->anchor, MC_END);
    if (!done && how == TOGGLE_COMMENT) return comment(s, t, COMMENT);
    show_edit(s, t);
    return done;
}

static void say_toast(const char *msg);

static void paste(int s, struct tab *t, int primary)
{
    int fd;
    size_t size;
    int status = clipboard_get(primary, &fd, &size);
    if (status != CLIPBOARD_OK) {
        if (status != CLIPBOARD_EMPTY) say_toast(clipboard_error(status));
        return;
    }
    char *text = malloc(size + 1);
    ssize_t got = text && lseek(fd, 0, SEEK_SET) == 0 ? base_read_bytes_fd(fd, text, size) : -1;
    close(fd);
    if (text && got == (ssize_t)size && size && !t->doc->readonly)
        mc_apply(t, &(struct mc_request){ .operation = MC_PASTE, .s = s,
            .text = text, .len = file_normalize_lf(text, size, 1, NULL) });
    free(text);
}


/* The bracket at at and the one that matches it (of the same colour). */
static int match_bracket(struct doc *d, size_t at, size_t *other)
{
    int c = buffer_byte(&d->buf, at);
    const char *open = "([{", *close = ")]}";
    const char *o = c > 0 ? strchr(open, c) : NULL, *k = c > 0 ? strchr(close, c) : NULL;
    if (!c || (!o && !k)) return 0;
    int forward = o != NULL, want = forward ? close[o - open] : open[k - close], depth = 0;
    size_t line = buffer_line_of(&d->buf, at), lo = line > BRACKET_LINES ? buffer_line_start(&d->buf, line - BRACKET_LINES) : 0;
    size_t hi = line + BRACKET_LINES < d->buf.lines ? buffer_line_end(&d->buf, line + BRACKET_LINES) : buffer_length(&d->buf);
    /* The colours of the range, to skip brackets in strings and comments. */
    size_t from = forward ? at : lo, to = forward ? hi : at + 1;
    uint32_t *colour = colours_of(d, from, to);
    uint32_t mine = colour ? colour[at - from] : 0;
    for (size_t p = at;;) {
        int b = buffer_byte(&d->buf, p);
        if (!colour || colour[p - from] == mine) {
            if (b == c) depth++;
            else if (b == want && --depth == 0) { *other = p; free(colour); return 1; }
        }
        if (forward) { if (++p >= hi) break; }
        else { if (p == lo) break; p--; }
    }
    free(colour);
    return 0;
}

/* The matching pair for the cursor, kept while the text, its highlighting,
 * the cursor, the overwrite mode and the theme stay the same: the search reads
 * up to BRACKET_LINES lines of colours, and drawing asks on every frame. */
static int bracket_pair(const struct tab *t, size_t *a, size_t *b)
{
    struct doc *d = t->doc;
    struct view_key key;
    view_key_init(&key, d, 1);
    key.from = t->cursor; key.overwrite = d->overwrite;
    if (!memcmp(&bracket_cache.key, &key, sizeof key)) {
        if (bracket_cache.found) { *a = bracket_cache.a; *b = bracket_cache.b; }
        return bracket_cache.found;
    }
    size_t line = buffer_line_of(&d->buf, t->cursor), other;
    int found = 0;
    if (t->cursor < buffer_line_end(&d->buf, line) && match_bracket(d, t->cursor, &other)) {
        *a = t->cursor; *b = other; found = 1;
    } else if (!d->overwrite && t->cursor > buffer_line_start(&d->buf, line) && match_bracket(d, t->cursor - 1, &other)) {
        *a = t->cursor - 1; *b = other; found = 1;
    }
    bracket_cache.key = key; bracket_cache.found = found;
    if (found) { bracket_cache.a = *a; bracket_cache.b = *b; }
    return found;
}

/* Move by a visual row or page while preserving the cursor column. */
static void move_vertical(int s, struct tab *t, int dir, int sel, int by_page)
{
    struct view_geom g = view_geometry(s, t);
    int width = MAX(g.width, 2), row, x;
    place_of(t, width, t->cursor, &row, &x);
    if (t->goal < 0) t->goal = x;
    size_t cl = buffer_line_of(&t->doc->buf, t->cursor), line = cl;
    int r = row;
    long delta = dir;
    if (by_page) {
        int h = g.rows, before_sub = t->sub;
        size_t before_top = t->top, tl = buffer_line_of(&t->doc->buf, t->top);
        long view_row = rows_between(t, width, tl, t->sub, cl, row, h);
        delta *= MAX(h - 1, 1);
        move_rows(t, width, &tl, &t->sub, delta);
        t->top = buffer_line_start(&t->doc->buf, tl);
        clamp_top(s, t);
        if (t->top != before_top || t->sub != before_sub) {
            line = buffer_line_of(&t->doc->buf, t->top); r = t->sub;
            move_rows(t, width, &line, &r, view_row);
            move_to(s, t, at_column(t, width, line, r, t->goal, 0), sel, 1);
            return;
        }
    }
    move_rows(t, width, &line, &r, delta);
    /* A fold reaching the last visible line stays closed. */
    size_t to = line == cl && r == row ?
        (dir < 0 ? (line == 0 ? buffer_line_start(&t->doc->buf, 0) : t->cursor) : buffer_line_end(&t->doc->buf, line)) :
        at_column(t, width, line, r, t->goal, 0);
    move_to(s, t, to, sel, 1);
}

/* Ctrl+Up, Ctrl+Down, the wheel: the view only. */
static void scroll_rows(int s, struct tab *t, long rows)
{
    size_t line = buffer_line_of(&t->doc->buf, t->top);
    int r = t->sub;
    move_rows(t, MAX(view_geometry(s, t).width, 2), &line, &r, rows);
    t->top = buffer_line_start(&t->doc->buf, line); t->sub = r;
    clamp_top(s, t);
}

/*
 * The bars (KateSearchBar, KateGotoBar).
 */

static int pattern_ok(void)
{
    int power = (bar_kind == BAR_FIND || bar_kind == BAR_POWER ? bar_kind : bar.last) == BAR_POWER;
    int mode = power ? bar.mode : SEARCH_PLAIN, match_case = power ? bar.power_case : bar.inc_case;
    if (!search_valid(bar.find.text, mode)) return 0;
    if (mode != bar.s.mode || match_case != bar.s.match_case || strcmp(bar.compiled, bar.find.text)) {
        strcpy(bar.compiled, bar.find.text);
        search_compile(&bar.s, bar.compiled, mode, match_case);
    }
    return bar.s.re != NULL;
}

static void close_bar(void)
{
    struct tab *t = cur_tab();
    if (t) clear_highlights(t->doc);
    if (bar_kind == BAR_FIND || bar_kind == BAR_POWER) bar.last = bar_kind;
    bar_kind = BAR_NONE;
    if (editor_focus == FOCUS_BAR) editor_focus_set(FOCUS_VIEW);
}

/* What Find, Replace, Find All and Replace All search in space s: its tab,
 * the pattern compiled (edit: the document writable too), the highlights
 * cleared and the range [*lo, *hi); NULL when there is nothing to search
 * (Search in the selection only without a selection: Not found). */
static struct tab *search_setup(int s, int edit, int scoped, size_t *lo, size_t *hi)
{
    struct tab *t = tab_of(s);
    if (!t || (edit && t->doc->readonly)) return NULL;
    int power = (bar_kind == BAR_FIND || bar_kind == BAR_POWER ? bar_kind : bar.last) == BAR_POWER;
    if (!pattern_ok()) {
        int mode = power ? bar.mode : SEARCH_PLAIN;
        if (mode == bar.s.mode && bar.find.text[0] && !strcmp(bar.compiled, bar.find.text) && bar.s.error[0]) {
            snprintf(bar.error, sizeof bar.error, _("Invalid regular expression: %.120s"), bar.s.error);
            bar.match = MATCH_INVALID;
        }
        return NULL;
    }
    clear_highlights(t->doc);
    *lo = 0; *hi = buffer_length(&t->doc->buf);
    if (scoped && power && bar.selection_only) {
        struct docui *u = t->doc->ui;
        if (!u->scope_valid) { *lo = *hi = 0; bar.match = MATCH_MISMATCH; return NULL; }
        *lo = MIN(u->scope_lo, *hi);
        *hi = MIN(u->scope_hi, *hi);
    }
    return t;
}

enum { WRAP_SILENT, WRAP_HINT, WRAP_NEVER };

/* Select the first result of the given search leg, then retry on the whole
 * range when allowed. The initial upper bound may differ for backwards
 * search past a selection, where Kate treats its start as the subject end. */
static int search_select(int s, struct tab *t, struct search *pattern, int backwards,
                         size_t from, size_t lo, size_t hi, size_t first_hi, int wrap, int found)
{
    struct buffer *buf = &t->doc->buf;
    size_t a, b;
    if (found) { a = pattern->group_start[0]; b = pattern->group_end[0]; }
    else if (from != SIZE_MAX) found = search_find(pattern, buf, from, backwards, lo, first_hi, &a, &b);
    int result = MATCH_FOUND;
    if (!found && wrap != WRAP_NEVER) {
        if (wrap == WRAP_HINT) post(t->doc, NOTE_INFO, 0, 2.0, "%s", _("Search wrapped"));
        found = search_find(pattern, buf, backwards ? hi : lo, backwards, lo, hi, &a, &b);
        result = backwards ? MATCH_WRAPPED_TOP : MATCH_WRAPPED_BOTTOM;
    }
    if (found) { t->anchor = a; t->cursor = b; t->goal = -1; doc_safe_point(t->doc); show_cursor(s, t, 1); }
    return found ? result : MATCH_MISMATCH;
}

/* onIncPatternChanged: from where the search started, else from the top. */
static void inc_search(int s)
{
    struct tab *t = tab_of(s);
    if (!t) return;
    if (!bar.find.text[0]) {
        clear_highlights(t->doc);
        t->cursor = t->anchor = MIN(bar.inc_start, buffer_length(&t->doc->buf));
        bar.match = MATCH_NOTHING;
        return;
    }
    size_t lo, hi;
    if (search_setup(s, 0, 0, &lo, &hi))
        bar.match = search_select(s, t, &bar.s, 0, bar.inc_start, lo, hi, hi, WRAP_SILENT, 0);
    else clear_highlights(t->doc);
}

static struct ui_edit *bar_drag;

/* A search field updates the same way for key edits and pointer-menu edits. */
static int field_step(struct ui_edit *f, const struct ui_input *in)
{
    int key = in->key, mods = in->mods, act = in->action;
    /* Leave Kate's Ctrl+W/K/D/U/E and Alt mnemonics to the editor. */
    if (!in->pointer.event && ((mods & KEYS_ALT) || ((mods & KEYS_CTRL) && act != ACT_SELECT_ALL && act != ACT_PASTE &&
        key != K_LEFT && key != K_RIGHT && key != K_BOL && key != K_EOL && key != K_DEL) ||
        (key == K_DEL && (mods & KEYS_SHIFT)))) return 0;
    char before[FIELD_SIZE];
    if (f == &bar.find) base_copy_z(before, sizeof before, f->text);
    int taken = ui_edit_step(f, in);
    if (f == &bar.find && strcmp(before, f->text)) {
        if (bar_kind == BAR_FIND) inc_search(active); else bar.match = MATCH_NOTHING;
    }
    return taken;
}

/* findOrReplace: the next match from the cursor (past a selected match, which
 * is replaced first when replacing), wrapping around to the other end. */
static void find_or_replace(int s, int backwards, const char *replacement)
{
    size_t lo, hi, a, b, sa, sb;
    struct tab *t = search_setup(s, 0, 1, &lo, &hi);
    if (!t) return;
    struct doc *d = t->doc;
    int sel = has_sel(t), only = (bar_kind == BAR_FIND || bar_kind == BAR_POWER ? bar_kind : bar.last) == BAR_POWER && bar.selection_only, replaced = 0;
    sel_range(t, &sa, &sb);
    size_t from = backwards ? (sel ? sb : t->cursor) : (sel ? sa : t->cursor), after_a = 0, after_b = 0, first_hi = hi;
    int found = search_find(&bar.s, &d->buf, from, backwards, lo, hi, &a, &b);
    if (found && sel && a == sa && b == sb) {
        if (replacement && !d->readonly) {
            size_t n = 0;
            char *text = search_replacement(&bar.s, &d->buf, replacement, ++bar.counter, &n);
            if (text) {
                struct replacement change = { a, b - a, text, n };
                mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
                replaced = doc_replace_many(d, &change, 1) == 0;
                if (replaced) t->cursor = t->anchor = a + n;
                mc_transaction(d, t->cursor, t->anchor, MC_END);
                free(text);
            }
            if (replaced) {
                doc_safe_point(d);
                after_a = a; after_b = a + n;
                hi = hi - (b - a) + n;
                if (only) {
                    struct docui *u = d->ui;
                    size_t dlen = buffer_length(&d->buf);
                    lo = u->scope_valid ? MIN(u->scope_lo, dlen) : 0;
                    hi = u->scope_valid ? MIN(u->scope_hi, dlen) : 0;
                }
            } else post(d, NOTE_ERROR, 0, 5, "%s", _("Replace failed: not enough memory. No text was changed."));
        }
        from = backwards ? (replaced ? after_a : sa) : (replaced ? after_b : sb);
        first_hi = backwards ? from : hi;
        found = 0;
    } else if (found && a == b && b == t->cursor) {
        /* An empty match where the cursor is: one character on. */
        from = backwards ? buffer_prev_char(&d->buf, a) : buffer_next_char(&d->buf, a);
        if (from == a) from = SIZE_MAX;
        found = 0;
    } else if (!found) from = SIZE_MAX;
    bar.match = search_select(s, t, &bar.s, backwards, from, lo, hi, first_hi,
                              replaced && only ? WRAP_NEVER : WRAP_HINT, found);
    bar.inc_start = t->cursor;
    if (replaced) {
        struct docui *u = d->ui;
        if ((u->hl = malloc(2 * sizeof *u->hl))) {
            u->hl[0] = after_a; u->hl[1] = after_b; u->nhl = 1; u->hl_gen++; u->hl_replace = 1;
        }
    }
}

struct edit_matches {
    struct buffer *buf;
    size_t n, *hl;
    struct replacement *edits;
    int cap, replace;
};

static int collect_match(struct search *s, size_t a, size_t b, void *data)
{
    struct edit_matches *m = data;
    if (!m->replace && m->n >= MAX_HIGHLIGHT) { m->n++; return 0; }
    if (!(m->replace ? base_grow(&m->edits, &m->cap, m->n + 1, sizeof *m->edits)
                     : base_grow(&m->hl, &m->cap, m->n + 1, 2 * sizeof *m->hl))) return -1;
    if (m->replace) {
        size_t len;
        char *text = search_replacement(s, m->buf, bar.replace.text, (int)m->n + 1, &len);
        if (!text) return -1;
        m->edits[m->n] = (struct replacement){ a, b - a, text, len };
    } else {
        m->hl[2 * m->n] = a; m->hl[2 * m->n + 1] = b;
    }
    m->n++;
    return 0;
}

/* Ctrl+F (enterIncrementalMode) and Ctrl+R (enterPowerMode): the pattern
 * from a selection on one line, else the bar's, else the word at the
 * cursor; all of it selected in its field. */
static void open_search(int power)
{
    struct tab *t = cur_tab();
    if (!t) return;
    struct doc *d = t->doc;
    size_t a, b;
    sel_range(t, &a, &b);
    int was = bar_kind;
    size_t fa = 0, fb = 0;
    if (has_sel(t) && buffer_line_of(&d->buf, a) == buffer_line_of(&d->buf, b)) { fa = a; fb = b; }
    else if (!(was == BAR_FIND || was == BAR_POWER) || !bar.find.text[0]) word_at(d, t->cursor, &fa, &fb);
    if (fb > fa || (!(was == BAR_FIND || was == BAR_POWER) || !bar.find.text[0])) {
        char *text = buffer_dup(&d->buf, fa, fb - fa);
        if (text) { ui_edit_reset(&bar.find, text); free(text); }
    }
    bar_kind = power ? BAR_POWER : BAR_FIND;
    editor_focus_set(FOCUS_BAR); bar.item = ITEM_FIND;
    bar.find.anchor = 0; bar.find.caret = strlen(bar.find.text);
    bar.match = MATCH_NOTHING;
    bar.inc_start = has_sel(t) ? a : t->cursor;
    if (power) {
        struct docui *u = d->ui;
        u->scope_valid = has_sel(t); u->scope_lo = a; u->scope_hi = b;
        bar.selection_only = has_sel(t) && buffer_line_of(&d->buf, a) != buffer_line_of(&d->buf, b);
    } else if (bar.find.text[0]) inc_search(active);
}

/* A bar's item chosen (Enter, Space, a click). */
static void bar_activate(int item, int mods)
{
    switch (item) {
    case ITEM_FIND:
        find_or_replace(active, (mods & KEYS_SHIFT) != 0, NULL);
        if (mods & KEYS_CTRL) close_bar();
        break;
    case ITEM_NEXT: case ITEM_PREV: if (pattern_ok()) find_or_replace(active, item == ITEM_PREV, NULL); break;
    case ITEM_REPLACE: case ITEM_REPLACE_ONE: if (pattern_ok()) find_or_replace(active, 0, bar.replace.text); break;
    case ITEM_REPLACE_ALL: case ITEM_FIND_ALL: {
        if (!pattern_ok()) break;
        int replace = item == ITEM_REPLACE_ALL;
        size_t lo, hi;
        struct tab *t = search_setup(active, replace, 1, &lo, &hi);
        if (!t) break;
        struct doc *d = t->doc;
        struct edit_matches m = { .buf = &d->buf, .replace = replace };
        int failed = search_each(&bar.s, m.buf, lo, hi, collect_match, &m);
        size_t nhl = MIN(m.n, MAX_HIGHLIGHT);
        if (replace && m.n) {
            if (!failed) {
                mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
                failed = doc_replace_many(d, m.edits, m.n);
                if (!failed) t->anchor = t->cursor;
                mc_transaction(d, t->cursor, t->anchor, MC_END);
            }
            for (size_t i = 0; i < m.n; i++) free((char *)m.edits[i].text);
            if (!failed) {
                m.hl = malloc(2 * nhl * sizeof *m.hl);
                for (size_t i = 0; m.hl && i < nhl; i++) {
                    m.hl[2 * i] = m.edits[i].at;
                    m.hl[2 * i + 1] = m.edits[i].at + m.edits[i].len;
                }
                doc_safe_point(d);
                if (!t->doc->path[0]) update_name(t->doc);
                clear_highlights(d);
            }
        }
        free(m.edits);
        if (failed && replace) {
            post(d, NOTE_ERROR, 0, 5, "%s", _("Replace All failed: not enough memory. No text was changed."));
            bar.match = MATCH_MISMATCH;
            break;
        }
        struct docui *u = d->ui;
        u->hl = m.hl; u->nhl = m.hl ? nhl : 0; u->hl_gen++; u->hl_replace = replace;
        post(d, NOTE_POSITIVE, 0, 3.0, replace ? P_("%zu replacement made", "%zu replacements made", m.n) :
                                                 P_("%zu match found", "%zu matches found", m.n), m.n);
        bar.match = m.n ? MATCH_FOUND : MATCH_MISMATCH;
        break;
    }
    case ITEM_MODE:
        bar.mode = (bar.mode + (mods & KEYS_SHIFT ? 3 : 1)) % (int)G_N_ELEMENTS(mode_names);
        if (bar.mode == SEARCH_REGEX) bar.power_case = 1; /* Kate's regex default */
        bar.match = MATCH_NOTHING;
        break;
    case ITEM_CASE:
        if (bar_kind == BAR_FIND) { bar.inc_case = !bar.inc_case; inc_search(active); }
        else { bar.power_case = !bar.power_case; bar.match = MATCH_NOTHING; }
        break;
    case ITEM_SELECTION:
        bar.selection_only = !bar.selection_only;
        if (bar.selection_only) {
            struct tab *t = cur_tab();
            if (t) { struct docui *u = t->doc->ui; u->scope_valid = has_sel(t); sel_range(t, &u->scope_lo, &u->scope_hi); }
        }
        break;
    case ITEM_POWER: open_search(1); break;
    case ITEM_LINE: case ITEM_GO: {
        struct tab *t = cur_tab();
        if (!t) break;
        long lines = (long)t->doc->buf.lines, v = strtol(bar.line.text, NULL, 10);
        v = v < -lines ? -lines : v > lines ? lines : v;
        if (v < 0) v += lines; else if (v > 0) v--;
        close_bar();
        t->anchor = t->cursor = buffer_line_start(&t->doc->buf, (size_t)v); t->goal = -1;
        doc_safe_point(t->doc);
        show_cursor(active, t, 1);
        break;
    }
    }
}

/*
 * Dialogs (KMessageBox's, over the picture until answered) and a line
 * typed for a file's name.
 */

static void say_toast(const char *msg)
{
    base_copy_z(toast, sizeof toast, msg);
    toast_until = uptime() + 0.8;
    ui_dirty = 1;
}

static int edit_modal_wait(void *arg);

static int ask(const char *title, const char *text, const char *const *buttons, int n, int def, int cancel)
{
    int cols = screen_cols(), width = cols * 3 / 5;
    struct ui_buttons dialog = { .title = title, .text = text, .buttons = buttons, .n = n,
        .def = def, .cancel = cancel, .width = width > 50 ? width : cols - 2,
        .flags = UI_ASK_CENTER | UI_ASK_MNEMONIC | UI_ASK_OUTSIDE_CANCEL,
        .modal = { .wait = edit_modal_wait, .underlay = modal_underlay } };
    edit_modal_begin();
    int choice = ui_ask_buttons_run(&dialog);
    return choice == UI_FORM_QUIT ? cancel : choice;
}

/* A question answered with yes or Cancel (def: the one Enter gives, 0 or 1): 1 for yes. */
static int confirm(const char *title, const char *text, const char *yes, int def)
{
    const char *const buttons[] = { yes, _("&Cancel") };
    return ask(title, text, buttons, 2, def, 1) == 0;
}

static int prompt_ime(const struct ui_input *in, const char **commit, const char **notice, void *arg)
{
    (void)arg;
    if (ime_action(in->key, notice)) return 1;
    return ui_ime_line_callback(in, commit, notice, NULL);
}

static void prompt_notice(int status, const char *msg, void *arg) { (void)status; (void)arg; say_toast(msg); }

static const struct ui_edit_spec edit_prompt_spec = {
    .flags = UI_EDIT_RANGE | UI_EDIT_PASTE | UI_EDIT_IME, .ime = prompt_ime, .notice = prompt_notice,
};

static int prompt_line(const char *label, char *text, size_t size, int select_all)
{
    edit_modal_begin();
    ime_set_focus(1);
    struct ui_prompt p = { .select_all = select_all, .edit = &edit_prompt_spec,
        .modal = { .wait = edit_modal_wait, .underlay = modal_underlay } };
    int ok = ui_prompt_ask(&p, label, text, size, 0) == 1;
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

/* A document's inotify watch, or unwatch when add == 0. */
static void watch_doc(struct doc *d, int add)
{
    if (!add) {
        if (d->watch < 0) return;
        int shared = 0;
        for (int i = 0; i < ndocs; i++) shared |= docs[i] != d && docs[i]->watch == d->watch;
        if (!shared && ino >= 0) inotify_rm_watch(ino, d->watch);
        d->watch = -1;
        return;
    }
    if (ino < 0 || !d->path[0] || d->watch >= 0) return;
    char target[PATH_MAX];
    if (file_as_user(1) < 0) { say("edit: cannot watch %s: %s", d->path, strerror(errno)); return; }
    if (file_resolve(d->path, target, sizeof target) == 0 && base_path_parent(target, target, sizeof target) == 0)
        d->watch = inotify_add_watch(ino, target, IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE | IN_CREATE);
    file_as_user(0);
}

static int doc_unsaved(const struct doc *d) { return doc_modified(d) && !(buffer_length(&d->buf) == 0 && !d->path[0]); }

static int any_unsaved(void)
{
    for (int i = 0; i < ndocs; i++) if (doc_unsaved(docs[i])) return 1;
    return 0;
}

static void picker_start_dir(const struct doc *d, char *dir, size_t size)
{
    if (d && base_path_parent(d->path, dir, size) == 0) return;
    char home[256] = "", dirs[256];
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    base_copy_z(dir, size, home[0] ? home : "/");
}

/* d's file read again into it (TextBuffer::load), with KTextEditor's
 * messages for what was found. 0, or -1 if it could not be read. */
static int load(struct doc *d)
{
    struct docui *u = d->ui;
    struct edit_file_image image;
    int err = file_load(d->path, u->reopen_encoding - 1, u->limit, &image);
    if (err) {
        struct note *n = post(d, NOTE_ERROR, 1, 0,
                              _("The file %s could not be loaded, as it was not possible to read from it.<br />"
                                "Check if you have read access to this file."), (d->path[0] ? d->path : _("Untitled")));
        note_offer(n, MSG_TRY_AGAIN, MSG_CLOSE, 0);
        say("edit: %s: %s", d->path, strerror(err));
        return -1;
    }
    if (doc_set_text(d, image.text, image.length, DOC_TEXT_TAKE) < 0) {
        post(d, NOTE_ERROR, 1, 0, _("No memory to load %s."), (d->path[0] ? d->path : _("Untitled")));
        return -1;
    }
    u->lines.n = u->saved_lines.n = 0;
    u->lines_restore = 0;
    drop_notes_with(d, 0);
    d->readonly = 0; d->format = image.format; d->st = image.st; d->flags = image.flags;
    u->scope_valid = 0; u->longest = image.longest;
    memcpy(d->digest, image.digest, sizeof image.digest);
    if (!image.st.st_ino) post(d, NOTE_INFO, 1, 1.0, "%s", _("New file"));
    if (image.flags & FILE_BROKEN) {
        d->readonly = 1;
        struct note *n = post(d, NOTE_WARNING, 1, 0,
             _("The file %s was opened with %s encoding but contained invalid characters.<br />"
               "It is set to read-only mode, as saving might destroy its content.<br />"
               "Reopen with the correct encoding, or explicitly enable read-write mode to edit these bytes."),
             (d->path[0] ? d->path : _("Untitled")), file_encoding_name(&d->format));
        note_offer(n, MSG_REOPEN_ENCODING, MSG_READ_WRITE, 0);
    }
    if (image.flags & FILE_WRAPPED) {
        d->readonly = 1;
        struct note *n = post(d, NOTE_WARNING, 1, 0,
                              _("The file %s was opened and contained lines longer than the configured Line Length "
                                "Limit (%zu characters).<br />The longest of those lines was %zu characters long<br/>"
                                "Those lines were wrapped and the document is set to read-only mode, as saving will "
                                "modify its content."), (d->path[0] ? d->path : _("Untitled")), u->limit, image.longest);
        note_offer(n, MSG_RAISE_LIMIT, MSG_CLOSE, 0);
    }
    d->disk = d->disk_shown = DISK_NONE;
    doc_detect_syntax(d);
    if (d->lang >= 0 && !d->syntax) say("edit: %s: no highlighting: %s", d->path, d->syntax_why);
    return 0;
}

/* documentReload: the text again, undo cleared, each view's cursor kept at
 * its line and column. */
static void reload(struct doc *d)
{
    size_t lines[MAX_SPACES], cols[MAX_SPACES];
    for (int s = 0; s < nspaces; s++) {
        int i = tab_index(s, d);
        if (i >= 0) doc_line_col(d, spaces[s].tabs[i].cursor, &lines[s], &cols[s]);
    }
    /* The marks stay on their lines (documentReload). */
    struct anchors *bm = &d->ui->bookmarks;
    size_t nmarks = bm->n, *marks = nmarks ? malloc(nmarks * sizeof *marks) : NULL;
    for (size_t i = 0; marks && i < nmarks; i++) marks[i] = buffer_line_of(&d->buf, bm->v[i].at);
    watch_doc(d, 0);
    load(d);
    watch_doc(d, 1);
    for (size_t i = 0; marks && i < nmarks; i++) if (marks[i] < d->buf.lines) bookmark_set(d, marks[i], 1);
    free(marks);
    for (int s = 0; s < nspaces; s++) {
        int i = tab_index(s, d);
        if (i >= 0) {
            struct tab *t = &spaces[s].tabs[i];
            size_t l = MIN(lines[s], d->buf.lines - 1);
            t->cursor = buffer_line_start(&d->buf, l) + MIN(cols[s], buffer_line_length(&d->buf, l));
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
    char choice[FIELD_SIZE];
    base_copy_z(choice, sizeof choice, file_encoding_name(&d->format));
    if (!prompt_line(_("Reopen encoding: Auto, UTF-8, UTF-16LE, UTF-16BE, GB18030, ISO-8859-1, WINDOWS-1252"), choice, sizeof choice, 1)) return;
    int encoding = strcasecmp(choice, "Auto") == 0 ? -1 : -2;
    for (int i = 0; i < ENC_COUNT; i++) {
        struct file_format f = { .encoding = i };
        if (strcasecmp(choice, file_encoding_name(&f)) == 0) encoding = i;
    }
    if (encoding == -2) { error_box(_("Unknown encoding. Choose one of the encodings listed in the prompt.")); return; }
    if (doc_modified(d) && !confirm(_("Reopen with Encoding"), _("Reloading discards unsaved changes. Continue?"),
                                    _("&Discard Changes and Reload"), 1)) return;
    d->ui->reopen_encoding = encoding + 1;
    reload(d);
}

static void toggle_readonly(struct doc *d)
{
    if (!d) return;
    if (d->readonly && (d->flags & (FILE_BROKEN | FILE_WRAPPED)) &&
        !confirm(_("Possible Data Loss"), _("This document contains invalid encoded bytes or lines wrapped while loading.\n"
                "Saving may change its content. Reopen with the correct encoding or raise the line limit instead.\n"
                "Enable editing anyway?"), _("Enable Read-&Write Mode"), 1)) return;
    d->readonly = !d->readonly;
    if (!d->readonly) drop_notes_with(d, MSG_READ_WRITE);
}

static struct doc *doc_for_path(const char *path)
{
    for (int i = 0; i < ndocs; i++) if (docs[i]->path[0] && strcmp(docs[i]->path, path) == 0) return docs[i];
    return NULL;
}

/* The project of the active document shown in the tree, its file selected. */
static void follow_project(void)
{
    struct tab *t = cur_tab();
    if (!t || !t->doc->path[0]) return;
    struct doc *d = t->doc;
    if (!d->ui->project) d->ui->project = project_for(d->path);
    if (!d->ui->project) return;
    if (project != d->ui->project) tree_top = 0;
    project = d->ui->project;
    int loaded = project->top->loaded;
    refresh_project();
    struct node *n = node_find(project, t->doc->path);
    if (!n && errno) project_error();
    else if (!loaded) project_skipped(project->top->skipped);
    int count = tree_rows(project, tree_nodes, tree_depth, 8192);
    for (int i = 0; n && i < count; i++) if (tree_nodes[i] == n) tree_sel = i;
    tree_clamp(1);
}

/* KateViewManager::openUrl in the active space: a file already open is
 * shown; a single unmodified Untitled document is replaced. */
static struct doc *open_file(const char *path)
{
    char abs[PATH_MAX], real[PATH_MAX], cwd[PATH_MAX];
    if (realpath(path, real)) base_copy_z(abs, sizeof abs, real);
    else if (path[0] == '/' || !getcwd(cwd, sizeof cwd) || snprintf(abs, sizeof abs, "%s/%s", cwd, path) >= (int)sizeof abs)
        base_copy_z(abs, sizeof abs, path);
    struct doc *d = doc_for_path(abs);
    if (d) { show_doc(active, d); follow_project(); return d; }
    struct doc *replace = NULL;
    if (nspaces == 1 && spaces[0].ntabs == 1) {
        struct doc *o = spaces[0].tabs[0].doc;
        if (!doc_modified(o) && !o->path[0]) replace = o;
    }
    if (!(d = new_doc(1))) return NULL;
    base_copy_z(d->path, sizeof d->path, abs);
    update_name(d);
    load(d);
    watch_doc(d, 1);
    show_doc(active, d);
    if (replace) {
        free_doc(replace);
        show_doc(active, d);
    }
    language_attach(d, 0);
    follow_project();
    return d;
}

/* Save to the current file or an explicitly chosen copy. The chosen path is
 * provisional until the write succeeds; either way there is one write path. */
static int query_close(struct doc *single);

static int save(struct doc *d, int as);

static int save_document(struct doc *d, int as)
{
    as |= !d->path[0] || d->readonly;
    char old[PATH_MAX];
    struct doc *other = NULL;
    int readonly = 0, disk = 0, disk_shown = 0, must_be_new = 0;
    if (as) {
        if ((d->flags & (FILE_BROKEN | FILE_WRAPPED)) &&
            !confirm(_("Possible Data Loss"), _("This document contains invalid encoded bytes or lines wrapped while loading.\n"
                    "The saved copy may differ from the original. Reopen with the correct encoding or raise the line "
                    "limit for an intact copy. Continue?"), _("&Save Copy"), 1)) return -1;
        char dir[PATH_MAX], folder[PATH_MAX], path[PATH_MAX];
        picker_start_dir(d, dir, sizeof dir);
        /* TRANSLATORS: (o) is the key to choose a folder in the file picker; keep it. */
        if (!files_pick(dir, NULL, "inode/directory", _("Save As: choose the folder (o), then type the name."), folder,
                        sizeof folder)) return -1;
        char name[FIELD_SIZE];
        base_copy_z(name, sizeof name, d->path[0] ? strrchr(d->path, '/') + 1 : d->ui->base);
        if (!prompt_line(_("File name:"), name, sizeof name, 1) || !name[0] || strchr(name, '/') ||
            snprintf(path, sizeof path, "%s/%s", folder, name) >= (int)sizeof path) return -1;
        other = doc_for_path(path);
        if (other == d) other = NULL;
        if (other) {
            if (other->ui->saving) {
                error_box(_("This document is already being saved. Choose another name."));
                return -1;
            }
            char text[PATH_MAX + 300];
            snprintf(text, sizeof text,
                     _("The file %s is already open in another document.\n\nSaving this document there would leave two "
                       "documents for the same file, saving one of them would overwrite the changes of the other one."
                       "\n\nClose the other document and save?"), path);
            if (!confirm(_("File Already Open"), text, _("Close Other && Save"), 1) || !query_close(other)) return -1;
        } else {
            struct stat st;
            if (base_user_stat(path, &st, 1) == 0) {
                char text[PATH_MAX + 100];
                snprintf(text, sizeof text, _("The file \"%s\" already exists. Do you wish to overwrite it?"), name);
                if (!confirm(_("Overwrite File?"), text, _("&Overwrite"), 1)) return -1;
            } else if (errno == ENOENT) must_be_new = 1;
            else {
                char text[PATH_MAX + 200];
                snprintf(text, sizeof text, _("Could not check %s before saving: %s"), path, strerror(errno));
                error_box(text);
                return -1;
            }
        }
        base_copy_z(old, sizeof old, d->path);
        watch_doc(d, 0);
        readonly = d->readonly; disk = d->disk; disk_shown = d->disk_shown;
        base_copy_z(d->path, sizeof d->path, path);
        docs_name_gen++;
        d->readonly = 0; /* Save As writes a chosen copy, even in read-only mode. */
        d->disk = DISK_NONE;
        doc_detect_syntax(d);
        invalidate_syntax_caches(d);
    } else if (d->disk != DISK_NONE) {
        char text[PATH_MAX + 400];
        const char *why = d->disk == DISK_DELETED
            ? (doc_modified(d)
                ? _("The file '%s' was deleted or moved on disk.\n\nDo you really want to save this file? Both your open file and the file on disk were changed. There could be some data lost.")
                : _("The file '%s' was deleted or moved on disk.\n\nDo you really want to save this unmodified file? You could overwrite changed data in the file on disk."))
            : (doc_modified(d)
                ? _("The file '%s' was modified on disk.\n\nDo you really want to save this file? Both your open file and the file on disk were changed. There could be some data lost.")
                : _("The file '%s' was modified on disk.\n\nDo you really want to save this unmodified file? You could overwrite changed data in the file on disk."));
        snprintf(text, sizeof text, why, d->path);
        if (!confirm(doc_modified(d) ? _("Possible Data Loss") : _("Trying to Save Unmodified File"), text,
                     _("Save Nevertheless"), 0)) return -1;
    }
    save_cleanups(d); /* Remove Spaces, then Newline at End of File, as one edit */
    struct stat st;
    char final[PATH_MAX];
    uint8_t digest[DIGEST_SIZE];
    int err = file_save(d->path, buffer_text(&d->buf), buffer_length(&d->buf), &d->format, must_be_new,
                        &st, final, sizeof final, digest);
    if (err) {
        char text[PATH_MAX + 400];
        snprintf(text, sizeof text,
                 _("The document could not be saved, as it was not possible to write to %s.\nCheck that you have write "
                   "access to this file or that enough disk space is available.\nThe original file may be lost or "
                   "damaged. Don't quit the application until the file is successfully written."), d->path);
        say("edit: saving %s: %s", d->path, strerror(err));
        error_box(text);
        if (as) {
            base_copy_z(d->path, sizeof d->path, old);
            docs_name_gen++;
            d->readonly = readonly; d->disk = disk; d->disk_shown = disk_shown;
            doc_detect_syntax(d); invalidate_syntax_caches(d); watch_doc(d, 1);
        }
        return -1;
    }
    d->st = st;
    memcpy(d->digest, digest, sizeof digest);
    doc_mark_saved(d);
    lines_sync(d, 1);
    d->disk = d->disk_shown = DISK_NONE;
    drop_notes_with(d, MSG_IGNORE);
    say("edit: saved %s", final);
    if (as) {
        if (other) free_doc(other);
        d->readonly = readonly;
        update_name(d);
        watch_doc(d, 1);
        d->ui->project = NULL;
        follow_project();
    }
    language_saved(d);
    return 0;
}

static int save(struct doc *d, int as)
{
    d->ui->saving = 1;
    int result = save_document(d, as);
    d->ui->saving = 0;
    return result;
}

/* Save As can close a different document and shift the live arrays. Walk
 * the original order, skipping documents explicitly closed along the way. */
static int save_all(int closing)
{
    int count = ndocs, ok = 1;
    struct doc **order = count ? malloc((size_t)count * sizeof *order) : NULL;
    if (count && !order) { error_box(_("Not enough memory to save all documents.")); return 0; }
    if (order) memcpy(order, docs, (size_t)count * sizeof *order);
    for (int i = 0; i < count; i++) {
        struct doc *d = live_document(order[i]);
        if (d && (closing ? doc_unsaved(d) : doc_modified(d)) && save(d, 0) != 0) {
            ok = 0;
            if (closing) break;
        }
    }
    free(order);
    return ok && !(closing && any_unsaved());
}

/* Ctrl+W (KateViewSpace::closeDocument): the document, if this is its only
 * space, else just its view here. */
static void close_tab(int s, int i)
{
    struct doc *d = spaces[s].tabs[i].doc;
    for (int o = 0; o < nspaces; o++) if (o != s && tab_index(o, d) >= 0) {
        drop_tab(s, i);
        if (!spaces[s].ntabs && nspaces > 1) drop_space(s);
        return;
    }
    if (!query_close(d)) return;
    free_doc(d);
    if (!spaces[s].ntabs && nspaces > 1) drop_space(s);
    follow_project();
}

/* After confirmation: close the document everywhere and remove empty splits. */
static void close_doc_views(struct doc *d)
{
    free_doc(d);
    for (int s = nspaces - 1; s >= 0 && nspaces > 1; s--) if (!spaces[s].ntabs) drop_space(s);
}

/* Close a document everywhere, after confirmation. */
/* Confirm close for one document, or all documents when single is NULL.
 * Handle on-disk changes before asking what to do with unsaved edits. */
static int query_close(struct doc *single)
{
    if (single && single->disk != DISK_NONE && single->path[0]) {
        char text[PATH_MAX + 300];
        snprintf(text, sizeof text, single->disk == DISK_DELETED ?
                 _("The file '%s' was deleted or moved on disk.\n\nDo you really want to continue to close this file? Data loss may occur.") :
                 _("The file '%s' was modified on disk.\n\nDo you really want to continue to close this file? Data loss may occur."),
                 single->path);
        if (!confirm(_("Possible Data Loss"), text, _("Close Nevertheless"), 1)) return 0;
    }
    for (int i = 0; !single && i < ndocs;) {
        struct doc *d = docs[i];
        if (d->disk == DISK_NONE || !doc_modified(d)) { i++; continue; }
        const char *const go[] = { _("&Ignore Changes"), _("&Overwrite"), _("&Reload") };
        static const char *const states[] = { "", N_("Modified"), N_("Created"), N_("Deleted") };
        char text[PATH_MAX + 300];
        snprintf(text, sizeof text, _("The documents listed below have changed on disk.\n\n%s   %s"), d->path,
                 _(states[d->disk]));
        int a = ask(_("Documents Modified on Disk"), text, go, 3, 2, -1);
        if (a < 0) return 0;
        if (a == 0) d->disk = DISK_NONE;
        else if (a == 1) {
            int disk = d->disk;
            d->disk = DISK_NONE;
            if (save(d, 0) != 0) { d->disk = disk; return 0; }
        } else reload(d);
        /* A nested Save As may remove an earlier document. Resume after d. */
        while (i > 0 && (i >= ndocs || docs[i] != d)) i--;
        i++;
    }
    /* Both scopes use the same save question, with different defaults. */
    struct doc **list = single ? &single : docs;
    int count = single ? 1 : ndocs, modified = 0;
    for (int i = 0; i < count; i++) modified += doc_unsaved(list[i]);
    if (modified == 0) return 1;
    char text[4096];
    int n = snprintf(text, sizeof text, "%s", modified == 1 ? "" :
                     _("The following documents have been modified. Do you want to save them before closing?\n"));
    for (int i = 0; i < count && n < (int)sizeof text - 300; i++) {
        struct doc *d = list[i];
        if (!doc_unsaved(d)) continue;
        char name[256];
        doc_name(d, name, sizeof name);
        if (modified == 1)
            n += snprintf(text + n, sizeof text - (size_t)n,
                          _("The document \"%s\" has been modified. Do you want to save your changes or discard them?"), name);
        else n += snprintf(text + n, sizeof text - (size_t)n, "\n%s   %s", name, d->path[0] ? d->path : "");
    }
    const char *const go[] = { _("&Save"), _("&Discard"), _("&Cancel") };
    int a = ask(modified == 1 ? _("Close Document") : _("Save Documents"), text, go, 3, single ? 0 : 2, 2);
    if (a != 0) return a == 1;
    return single ? save(single, 0) == 0 : save_all(1);
}

/* Match a watched name, or recheck every named document after overflow. */
static void disk_event(const struct inotify_event *e, void *arg)
{
    (void)arg;
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        if (!d->path[0]) continue;
        if (e->mask & IN_Q_OVERFLOW) { d->ui->check = 1; continue; }
        if (!e->len || d->watch != e->wd) continue;
        char target[PATH_MAX];
        if (file_resolve(d->path, target, sizeof target) == 0 && !strcmp(base_path_name(target), e->name)) d->ui->check = 1;
    }
}

static void disk_events(void)
{
    int project_fd = projects_poll_fd();
    if (project_fd >= 0 && base_inotify_drain(project_fd, 0, NULL, NULL) > 0) refresh_project();
    /* A save may be ready in the same poll; process the whole backlog first. */
    if (ino >= 0 && base_inotify_drain(ino, 0, disk_event, NULL) < 0) {
        for (int i = 0; i < ndocs; i++) if (docs[i]->path[0]) docs[i]->ui->check = 1;
    }
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        struct docui *u = d->ui;
        if (!u->check) continue;
        char target[PATH_MAX];
        struct stat st;
        if (file_as_user(1) < 0) { say("edit: cannot check %s: %s", d->path, strerror(errno)); continue; }
        int there = file_resolve(d->path, target, sizeof target) == 0 && stat(target, &st) == 0;
        file_as_user(0);
        int reason;
        if (!there) {
            reason = d->st.st_ino || d->disk == DISK_MODIFIED ? DISK_DELETED : DISK_NONE;
        } else {
            uint8_t digest[DIGEST_SIZE];
            int err = file_digest(target, digest);
            if (err == EAGAIN) continue; /* still being written: looked at again at the next event */
            reason = !err && memcmp(digest, d->digest, DIGEST_SIZE) == 0 && d->st.st_ino ? DISK_NONE :
                     d->disk == DISK_DELETED || !d->st.st_ino ? DISK_CREATED : DISK_MODIFIED;
        }
        u->check = 0;
        if (reason == DISK_NONE) {
            if (d->disk == DISK_DELETED && there) { d->disk = d->disk_shown = DISK_NONE; drop_notes_with(d, MSG_IGNORE); }
            continue;
        }
        int in_git = 0;
        if (reason != DISK_DELETED && !doc_modified(d) && !d->auto_reload && d->st.st_ino) {
            char hex[2 * DIGEST_SIZE + 1], dir[PATH_MAX];
            base_hex_encode(d->digest, DIGEST_SIZE, hex);
            base_copy_z(dir, sizeof dir, d->path);
            *strrchr(dir, '/') = '\0';
            char *args[] = { "git", "cat-file", "-e", hex, NULL };
            size_t gn;
            char *out = project_git(dir, args, &gn);
            in_git = out != NULL;
            free(out);
        }
        if (reason != DISK_DELETED && !doc_modified(d) && (d->auto_reload || in_git)) {
            say("edit: %s changed on disk: reloaded", d->path);
            reload(d);
            continue;
        }
        d->disk = reason;
        if (reason == d->disk_shown) continue; /* not asked again for the same */
        d->disk_shown = reason;
        drop_notes_with(d, MSG_IGNORE);
        struct note *nt = post(d, NOTE_INFO, 1, 0, reason == DISK_DELETED ? _("The file '%s' was deleted or moved on disk.") :
                                                                          _("The file '%s' was modified on disk."), d->path);
        int gone = reason == DISK_DELETED;
        note_offer(nt, gone ? MSG_CLOSE_FILE : MSG_AUTO_RELOAD, gone ? MSG_SAVE_AS : MSG_RELOAD, MSG_IGNORE);
    }
}

/* A note's action. */
static void note_action(struct doc *d, int note, int action)
{
    struct docui *u = d->ui;
    switch (action) {
    case MSG_AUTO_RELOAD: d->auto_reload = 1; /* fall through */
    case MSG_RELOAD: case MSG_TRY_AGAIN: d->disk = d->disk_shown = DISK_NONE; reload(d); break;
    case MSG_IGNORE: case MSG_CLOSE: if (note >= 0 && note < u->nnotes) drop_notes_with(d, -note - 1); break;
    case MSG_CLOSE_FILE: {
        /* Without the prompt about the file on disk (onModOnHdClose), with
         * the one about unsaved changes. */
        int disk = d->disk;
        d->disk = DISK_NONE;
        if (query_close(d)) close_doc_views(d);
        else d->disk = disk;
        break;
    }
    case MSG_SAVE_AS: if (save(d, 1) == 0) drop_notes_with(d, MSG_SAVE_AS); break;
    case MSG_REOPEN_ENCODING: reopen_encoding(d); break;
    case MSG_READ_WRITE: toggle_readonly(d); break;
    case MSG_RAISE_LIMIT: {
        size_t limit = 1;
        while (limit <= u->longest) limit *= 2;
        u->limit = limit;
        reload(d);
        break;
    }
    }
}

/*
 * Spaces, tabs and the sidebar.
 */

/* Ctrl+Shift+L: the active space split in two, side by side, the new one
 * at its right showing the same document, and active. */
static void split_direction(int vertical)
{
    if (nspaces == MAX_SPACES) return;
    struct edit_rect r = space_rect(active);
    if ((vertical && r.w < 12) || (!vertical && r.h < 9)) return;
    if (edit_layout_change(&view_layout, active, vertical ? EDIT_LAYOUT_VERTICAL : EDIT_LAYOUT_HORIZONTAL, active + 1) < 0) {
        say("edit: cannot split view %d: %s", active, strerror(errno));
        return;
    }
    if (capture == CAP_SPLIT) capture = CAP_NONE;
    struct tab *t = cur_tab();
    memmove(&spaces[active + 2], &spaces[active + 1], (size_t)(nspaces - active - 1) * sizeof spaces[0]);
    nspaces++;
    spaces[++active] = (struct space){ .cur = -1 };
    if (t) show_doc(active, t->doc);
}

/* Show Sidebars: the tool view last shown. The Projects tree takes the keys
 * when shown; the Documents list never does (KateFileTree is Qt::NoFocus). */
static void toggle_sidebar(void)
{
    sidebar = !sidebar;
    if (sidebar && side_view == SIDE_PROJECTS) editor_focus_set(FOCUS_TREE);
    else if (editor_focus == FOCUS_TREE) editor_focus_set(FOCUS_VIEW);
    if (sidebar) follow_project();
}

static void tree_open(int row)
{
    int n = tree_rows(project, tree_nodes, tree_depth, 8192);
    if (row < 0 || row >= n) return;
    struct node *nd = tree_nodes[row];
    if (nd->dir) {
        if (nd->expanded) nd->expanded = 0;
        else if (node_expand(project, nd) < 0) project_error();
        else project_skipped(nd->skipped);
        return;
    }
    char path[PATH_MAX];
    node_path(project, nd, path, sizeof path);
    open_file(path);
}

/*
 * The pointer.
 */

/* The text position under the pointer in space s: 1 and *at, or 0. With
 * clamp, a point above or below the text is its first or last row. */
static int point_at(struct tab *t, struct view_geom g, const struct pointer_event *e, size_t *at, int *col, int clamp)
{
    int dy = e->y - g.top - g.y * g.bh;
    int row = g.own_font ? (dy < 0 ? -1 : dy / g.ch) : e->row - g.y;
    int x = MAX(0, g.cw > 0 ? (e->x - g.area.x * g.bw - g.gutter * g.cw + g.cw / 2) / g.cw :
                e->col - g.area.x - g.gutter);
    if (col) *col = x;
    if (!clamp && (row < 0 || row >= g.rows || e->col < g.area.x || e->col >= g.area.x + g.area.w - g.scroll)) return 0;
    size_t line = buffer_line_of(&t->doc->buf, t->top);
    int r = t->sub, width = MAX(g.width, 2);
    move_rows(t, width, &line, &r, base_clamp(row, 0, g.rows - 1));
    *at = at_column(t, width, line, r, x + t->left, 1);
    return 1;
}

/* The pointer/text drag selection: characters, words, lines, or block. */
static void drag_to(struct tab *t, size_t at, int col)
{
    if (mc_block_point(drag.space, t, at, col, -1)) return;
    struct doc *d = t->doc;
    if (capture == CAP_CHARS) t->cursor = at;
    else {
        size_t a = at, b = at;
        if (capture == CAP_WORDS) word_at(d, at, &a, &b);
        else { size_t l = buffer_line_of(&d->buf, at); a = buffer_line_start(&d->buf, l); b = buffer_line_start(&d->buf, l + 1); }
        if (at < drag.start) { t->anchor = drag.end; t->cursor = a; }
        else { t->anchor = drag.start; t->cursor = MAX(b, drag.end); }
    }
    t->goal = -1;
}

/* The icon border (KateIconBorder::mousePressEvent, mouseReleaseEvent): a
 * press there does not move the cursor; its release on the line pressed
 * toggles the line's bookmark (the only editable mark: the left button), or
 * shows the mark menu (the right one, Allow Mark Menu being on). */
static int icon_border_at(struct tab *t, struct view_geom g, const struct pointer_event *e, size_t *line)
{
    if (!t || !t->icons) return 0;
    int x = g.area.x * g.bw;
    size_t at;
    if (e->x < x || e->x >= x + ICON_COLS * g.cw || !point_at(t, g, e, &at, NULL, 0)) return 0;
    *line = buffer_line_of(&t->doc->buf, at);
    return 1;
}

static void editor_canvas_menu(int col, int row);

static void pointer(const struct pointer_event *e)
{
    struct ui_input in = ui_input_decode(K_POINTER, keys_modifiers(), 0);
    int id = in.pointer.hit, item = id - HIT_BAR, s = -1;
    if (capture == CAP_BAR) {
        if (in.pointer_kind == UI_POINTER_MOTION || in.pointer_kind == UI_POINTER_NONE ||
            e->cancelled || (e->button == BTN_LEFT && !e->pressed)) field_step(bar_drag, &in);
        if (!bar_drag->dragging) { bar_drag = NULL; capture = CAP_NONE; }
        if (!e->cancelled) return;
    }
    if (e->cancelled) { capture = CAP_NONE; preview_hide(); language_hover_set(NULL, 0); return; }
    for (int i = 0; i < nspaces; i++) {
        struct edit_rect r = space_rect(i);
        if (e->col >= r.x && e->col < r.x + r.w && e->row >= r.y && e->row < r.y + r.h) { s = i; break; }
    }
    int motion = !e->button && !e->wheel && !e->hwheel && !e->gesture;
    if (!motion || id < HIT_SCROLL || id >= HIT_SCROLL + MAX_SPACES) preview_hide();
    if (!motion || capture != CAP_NONE || editor_focus == FOCUS_SWITCHER) language_hover_set(NULL, 0);
    if (capture == CAP_SCROLL ? scroll_pointer(id, e) : switcher_pointer(id, e)) return;
    if (capture == CAP_SPLIT || capture == CAP_SIDEBAR) {
        if (e->button == BTN_LEFT && !e->pressed) capture = CAP_NONE;
        else if (motion && capture == CAP_SPLIT)
            edit_layout_resize(split_drag.split, split_drag.area, e->col, e->row, split_drag.split->vertical ? 8 : 4);
        else if (motion) sidebar_width = base_clamp(e->col, 12, screen_cols() / 2);
        return;
    }
    if (e->button == BTN_LEFT && e->pressed) {
        if (sidebar && e->col == SIDE_W && e->row >= 2) { capture = CAP_SIDEBAR; return; }
        if ((split_drag.split = edit_layout_locate(view_layout.root, editor_area(), -1, e->col, e->row, &split_drag.area))) {
            capture = CAP_SPLIT; return;
        }
    }
    struct tab *hit = s >= 0 ? tab_of(s) : NULL;
    struct view_geom g = hit ? view_geometry(s, hit) : (struct view_geom){0};
    int gutter_hit = g.bw > 0 ? e->x < g.area.x * g.bw + g.gutter * g.cw : e->col < g.area.x + g.gutter;
    if (motion) {
        size_t at; int col;
        if (capture >= CAP_CHARS && capture <= CAP_LINES && (e->buttons & 1)) {
            struct tab *t = tab_of(drag.space);
            struct view_geom held = s == drag.space ? g : (t ? view_geometry(drag.space, t) : (struct view_geom){0});
            drag.y = e->row;
            if (t && point_at(t, held, e, &at, &col, 1)) drag_to(t, at, col);
        } else {
            if (id < HIT_SCROLL || id >= HIT_SCROLL + MAX_SPACES || (e->buttons & 1)) preview_hide();
            else {
                preview.space = id - HIT_SCROLL; preview.row = e->row; preview.y = e->y;
                if (!preview.shown && !preview.due) preview.due = uptime() + 0.25;
            }
            int over_text = hit && !gutter_hit && point_at(hit, g, e, &at, NULL, 0);
            screen_cursor(over_text ? CURSOR_TEXT : CURSOR_ARROW);
            if (over_text) language_hover_set(hit->doc, at); else language_hover_set(NULL, 0);
        }
        return;
    }
    if (e->gesture) return;
    if (e->wheel || e->hwheel) {
        if (e->wheel && (keys_modifiers() & KEYS_CTRL) && hit) {
            active = s; editor_dispatch(e->wheel > 0 ? EA_FONT_UP : EA_FONT_DOWN, s, 0); return;
        }
        if (sidebar && e->col < SIDE_W) {
            ui_list_step(&sidebar_rows, &(struct ui_input){ .key = K_POINTER, .pointer_kind = UI_POINTER_SCROLL, .pointer.event = e });
            *(side_view == SIDE_DOCUMENTS ? &docs_top : &tree_top) = sidebar_rows.top;
            return;
        }
        if (hit && e->wheel) scroll_rows(s, hit, (keys_modifiers() & KEYS_SHIFT ? g.rows : WHEEL_LINES) * -(long)e->wheel);
        if (hit && !hit->wrap && e->hwheel) {
            long left = (long)hit->left + (long)WHEEL_LINES * e->hwheel;
            hit->left = left < 0 ? 0 : left > INT_MAX - screen_cols() ? INT_MAX - screen_cols() : (int)left;
        }
        return;
    }
    size_t icon_line;
    if (capture == CAP_ICON && !e->pressed && (e->button == BTN_LEFT || e->button == BTN_RIGHT)) {
        capture = CAP_NONE;
        if (s == icon_press.space && icon_border_at(hit, g, e, &icon_line) && icon_line == icon_press.line) {
            int on = bookmarked(hit->doc, icon_line);
            if (e->button == BTN_RIGHT) {
                char item[64];
                snprintf(item, sizeof item, "%c %s", on ? '*' : ' ', _("Bookmark"));
                const struct ui_command row = { .id = 1, .projections = UI_CMD_MENU, .name = item };
                if (!edit_menu_run(&(struct ui_command_set){ &row, 1, menu_select, NULL }, e->col, e->row)) return;
            }
            bookmark_set(hit->doc, icon_line, !on);
        }
        return;
    }
    if (e->pressed && (e->button == BTN_LEFT || e->button == BTN_RIGHT) && icon_border_at(hit, g, e, &icon_line)) {
        capture = CAP_ICON; icon_press = (typeof(icon_press)){ s, icon_line }; active = s; preview_hide(); return;
    }
    if (e->button == BTN_LEFT && !e->pressed) {
        struct tab *t = capture >= CAP_CHARS && capture <= CAP_LINES ? tab_of(drag.space) : NULL;
        if (t) copy_selection(t, 0, 1);
        capture = CAP_NONE;
        return;
    }
    if (e->pressed && (scroll_pointer(id, e) || docs_pointer(id, e))) return;
    if (bar_kind && (unsigned)item < G_N_ELEMENTS(bar_controls) && e->pressed &&
        (e->button == BTN_LEFT || e->button == BTN_RIGHT)) {
        struct ui_edit *f = bar_controls[item].field;
        if (f || e->button == BTN_LEFT) {
            editor_focus_set(FOCUS_BAR); bar.item = item;
            if (f) {
                field_step(f, &in);
                if (f->dragging) { bar_drag = f; capture = CAP_BAR; }
            } else bar_activate(item, 0);
        }
        return;
    }
    int tab_space, tab_index_hit;
    int over_tab = tab_hit(id, &tab_space, &tab_index_hit);
    if (e->button == BTN_MIDDLE) {
        size_t at;
        if (e->pressed) {
            if (over_tab) close_tab(tab_space, tab_index_hit);
        } else if (hit && point_at(hit, g, e, &at, NULL, 0)) {
            active = s; hit->cursor = hit->anchor = at; paste(s, hit, 1);
        }
        return;
    }
    if (e->button == BTN_RIGHT && e->pressed && hit) {
        size_t at;
        if (!point_at(hit, g, e, &at, NULL, 0)) return;
        active = s; editor_focus_set(FOCUS_VIEW);
        size_t lo = MIN(hit->anchor, hit->cursor), hi = MAX(hit->anchor, hit->cursor);
        if (at < lo || at >= hi) {
            hit->cursor = hit->anchor = at;
            hit->goal = -1;
            mc_clear(hit);
            doc_safe_point(hit->doc);
            bar.inc_start = at;
        }
        capture = CAP_NONE;
        draw();
        editor_canvas_menu(e->col, e->row);
        return;
    }
    if (e->button != BTN_LEFT || !e->pressed) return;
    if (id == HIT_TREE_CLOSE) { if (sidebar) toggle_sidebar(); }
    else if (id == HIT_SIDE_TAB + SIDE_DOCUMENTS || id == HIT_SIDE_TAB + SIDE_PROJECTS) {
        side_view = id - HIT_SIDE_TAB;
        if (side_view == SIDE_PROJECTS) { editor_focus_set(FOCUS_TREE); follow_project(); }
        else if (editor_focus == FOCUS_TREE) editor_focus_set(FOCUS_VIEW);
    } else if (id >= HIT_MENU && id < HIT_MENU + EDITOR_MENUS) editor_menu(id - HIT_MENU);
    else if (id >= HIT_DIALOG) return;
    else if (id >= HIT_TABBAR) { if (e->clicks == 2) { active = id - HIT_TABBAR; editor_dispatch(EA_NEW, active, 0); } }
    else if (id >= HIT_STATUS) {
        active = (id - HIT_STATUS) / 10;
        if ((id - HIT_STATUS) % 10 == 0) editor_dispatch(EA_GOTO, active, EDITOR_MENU);
        else if (cur_tab()) cur_tab()->doc->overwrite = !cur_tab()->doc->overwrite;
    } else if (id >= HIT_WELCOME) {
        active = (id - HIT_WELCOME) / 10;
        editor_dispatch((id - HIT_WELCOME) % 10 == 0 ? EA_NEW : EA_OPEN, active, 0);
    } else if (id >= HIT_ACTION) {
        int sp = (id - HIT_ACTION) / 100, note = (id - HIT_ACTION) % 100 / 10, k = (id - HIT_ACTION) % 10;
        struct tab *t = tab_of(sp);
        if (t && note < t->doc->ui->nnotes && k < t->doc->ui->notes[note].nactions)
            note_action(t->doc, note, t->doc->ui->notes[note].actions[k]);
    } else if (id >= HIT_TREE) {
        editor_focus_set(FOCUS_TREE);
        if (ui_list_step(&sidebar_rows, &(struct ui_input){ .key = K_POINTER, .pointer_kind = UI_POINTER_CLICK, .pointer.hit = id })) {
            /* The rows as drawn may be gone: a project change read in the
             * same wakeup frees the nodes of deleted entries. */
            int row = tree_sel = sidebar_rows.selected;
            if (row < tree_clamp(0) && side_row_opens(e, tree_nodes[row]->dir, tree_depth[row])) tree_open(row);
        }
    } else if (id >= HIT_TAB) {
        if (!over_tab) return;
        if ((id - HIT_TAB) % 2) close_tab(tab_space, tab_index_hit);
        else {
            active = tab_space; show_tab(active, tab_index_hit);
            editor_focus_set(FOCUS_VIEW); follow_project();
        }
    } else if (hit) {
        size_t at; int col;
        if (!point_at(hit, g, e, &at, &col, 0)) return;
        if (gutter_hit && fold_action(hit, FOLD_HEADER, buffer_line_of(&hit->doc->buf, at), FOLD_TOGGLE,
                                      (keys_modifiers() & KEYS_SHIFT) != 0)) { active = s; return; }
        if (mc_click(s, hit, e, at, col)) return;
        struct doc *d = hit->doc;
        active = s; editor_focus_set(FOCUS_VIEW); doc_safe_point(d);
        size_t a = at, b = at, other;
        if (e->clicks == 2) {
            int c = buffer_byte(&d->buf, at);
            if (c > 0 && strchr("()[]{}", c) && match_bracket(d, at, &other)) { a = MIN(at, other); b = MAX(at, other) + 1; }
            else word_at(d, at, &a, &b);
            hit->anchor = a; hit->cursor = b; capture = CAP_WORDS;
        } else if (e->clicks >= 3) {
            size_t l = buffer_line_of(&d->buf, at);
            a = hit->anchor = buffer_line_start(&d->buf, l); b = hit->cursor = buffer_line_start(&d->buf, l + 1); capture = CAP_LINES;
        } else if (keys_modifiers() & KEYS_SHIFT) {
            hit->cursor = at; a = b = hit->anchor; capture = CAP_CHARS;
        } else {
            hit->cursor = hit->anchor = at; capture = CAP_CHARS;
        }
        drag = (typeof(drag)){ s, a, b, e->row };
        if (e->clicks >= 2 || (keys_modifiers() & KEYS_SHIFT)) copy_selection(hit, 0, 1);
        hit->goal = -1; bar.inc_start = hit->cursor;
    }
}

/*
 * The keys.
 */

/* Keys of the text itself (KateViewInternal, the view's edit actions). */
static void view_key(int s, struct tab *t, int key, int mods)
{
    int shift = (mods & KEYS_SHIFT) != 0, ctrl = (mods & KEYS_CTRL) != 0, alt = (mods & KEYS_ALT) != 0;
    struct doc *d = t->doc;
    switch (key) {
    case K_LEFT: case K_RIGHT: {
        int right = key == K_RIGHT;
        size_t to = ctrl || (alt && shift) ? word_step(d, t->cursor, right ? 1 : -1) :
                    right ? buffer_next_cluster(&d->buf, t->cursor) : buffer_prev_cluster(&d->buf, t->cursor);
        move_to(s, t, to, shift, 0);
        return;
    }
    case K_UP: case K_DOWN:
        if (ctrl && !shift) scroll_rows(s, t, key == K_UP ? -1 : 1);
        else if (!ctrl) move_vertical(s, t, key == K_UP ? -1 : 1, shift, 0);
        return;
    case K_PGUP: case K_PGDN:
        if (!ctrl && !alt) move_vertical(s, t, key == K_PGUP ? -1 : 1, shift, 1);
        return;
    case K_BOL: case K_EOL:
        if (ctrl) move_to(s, t, key == K_BOL ? 0 : buffer_length(&d->buf), shift, 0);
        else {
            int width = MAX(view_geometry(s, t).width, 2), end_key = key == K_EOL;
            if (alt) {
                int h = view_geometry(s, t).rows;
                size_t line = buffer_line_of(&d->buf, t->top);
                int r = t->sub;
                if (end_key) move_rows(t, width, &line, &r, h - 1);
                if (t->goal < 0) { int row, x; place_of(t, width, t->cursor, &row, &x); t->goal = x; }
                move_to(s, t, at_column(t, width, line, r, t->goal, 0), shift, 1);
            } else {
                size_t line = buffer_line_of(&d->buf, t->cursor), ls = buffer_line_start(&d->buf, line), le = buffer_line_end(&d->buf, line);
                int r, n = place_of(t, width, t->cursor, &r, NULL);
                if (!end_key) {
                    if (r > 0 && t->cursor != row_buf[r]) { move_to(s, t, row_buf[r], shift, 0); return; }
                    long first = first_char(d, line);
                    move_to(s, t, first < 0 || ls + (size_t)first == t->cursor ? ls : ls + (size_t)first, shift, 0);
                } else {
                    if (r + 1 < n) {
                        size_t end = buffer_prev_cluster(&d->buf, row_buf[r + 1]);
                        if (t->cursor != end) { move_to(s, t, end, shift, 0); return; }
                    }
                    size_t to = le;
                    if (t->cursor == le) while (to > ls && isblank(buffer_byte(&d->buf, to - 1))) to--;
                    move_to(s, t, to, shift, 0);
                }
            }
        }
        return;
    case K_DEL:
        if (ctrl) mc_apply(t, &(struct mc_request){ .operation = MC_WORD, .s = s, .arg = 1 });
        else if (shift) editor_dispatch(EA_CUT, s, EDITOR_KEY);
        else mc_apply(t, &(struct mc_request){ .operation = MC_DELETE, .s = s });
        return;
    case K_INS:
        editor_dispatch(shift ? (ctrl ? EA_PASTE_SELECTION : EA_PASTE) : ctrl ? EA_COPY : EA_OVERWRITE, s, EDITOR_MENU);
        return;
    case '\b': mc_apply(t, &(struct mc_request){ .operation = ctrl ? MC_WORD : MC_BACKSPACE, .s = s }); return;
    case '\n':
        mc_apply(t, &(struct mc_request){ .operation = MC_NEWLINE, .s = s,
            .arg = ctrl && alt ? NEWLINE_ABOVE : ctrl && shift ? NEWLINE_BELOW : ctrl ? NEWLINE_PLAIN :
                   shift ? NEWLINE_SMART : NEWLINE_INDENT });
        return;
    case '\t':
        if (!ctrl && !alt) { if (shift) editor_dispatch(EA_UNINDENT, s, EDITOR_KEY); else mc_apply(t, &(struct mc_request){ .operation = MC_TAB, .s = s }); }
        return;
    case 27: if (key_meaning(key, mods) == ACT_CANCEL && has_sel(t)) t->anchor = t->cursor; return;
    }
    const char *typed = keys_typed(key);
    if (typed && !ctrl && !alt) mc_apply(t, &(struct mc_request){ .operation = MC_TYPE, .s = s, .text = typed, .len = strlen(typed) });
}

#include "edit-multicursor.inc"
#include "edit-language.inc"
#include "edit-session-ui.inc"
#include "edit-filesearch-ui.inc"
#include "edit-scrollbar.inc"
#include "edit-documents.inc"
#include "edit-quickopen.inc"
#include "edit-actions.inc"

static void editor_canvas_menu(int col, int row)
{
    struct ui_command rows[EDITOR_CONTEXT_COUNT] = {0};
    for (size_t i = 0; i < G_N_ELEMENTS(editor_rows); i++) {
        unsigned rank = editor_rows[i].projections / EDITOR_CONTEXT_RANK;
        if (rank) rows[rank - 1] = editor_rows[i];
    }
    edit_menu_run(&(struct ui_command_set){ rows, G_N_ELEMENTS(rows), editor_invoke, &menu_origin }, col, row);
}

/* What a key does: process 1's and the input method's first, then Rime's
 * composition, then edit's. */
static void key_event(int key)
{
    if (key == 0) return;
    if (key == K_REPAINT) { ui_dirty = 1; return; }
    int mods = keys_modifiers();
    if (key == K_SHOWN) { preview_hide(); ui_dirty = 1; return; }
    if (key == K_POINTER) {
        const struct pointer_event *e = pointer_last();
        /* A plain motion, with nothing held, dragged or previewed, draws nothing. */
        int still = !e->button && !e->wheel && !e->hwheel && !e->gesture && !e->cancelled &&
                    capture == CAP_NONE && preview.space < 0 &&
                    editor_focus != FOCUS_SWITCHER;
        if (!still) ui_dirty = 1;
        if (e->wheel || e->hwheel) session_bump_idle(0);
        pointer(e);
        goto key_done;
    }
    ui_dirty = 1;
    session_bump_idle(1);
    preview_hide();
    language_hover_set(NULL, 0);
    int act = key_action(key, mods); /* the raw key: Ctrl+Q is 17 */
    if (act == ACT_QUIT) {
        /* Ctrl+Q, Alt+F4, the window's close: the Save Documents question, with
         * or without a session; a cancelled question is asked again by close. */
        if (key == K_CLOSE) key_close_kept();
        editor_dispatch(EA_QUIT, active, EDITOR_KEY);
        return;
    }
    if (act == ACT_HELP) {
        static const struct ui_command extra[] = {
            { .shortcut = "Ctrl+PgDn, Ctrl+PgUp, Alt+1..0", .name = N_("Next, previous, Nth tab"), .projections = UI_CMD_HELP },
            { .shortcut = "Alt+F", .name = N_("The File menu; the other menus by their letters"), .projections = UI_CMD_HELP },
        };
        size_t n = 0;
        struct ui_command rows[G_N_ELEMENTS(editor_rows) + G_N_ELEMENTS(extra)];
        for (size_t i = 0; i < G_N_ELEMENTS(editor_rows); i++) {
            const struct ui_command *c = &editor_rows[i];
            if (c->name && c->shortcut && *c->shortcut && c->id != EA_QUIT) { rows[n] = *c; rows[n++].projections = UI_CMD_HELP; }
        }
        memcpy(rows + n, extra, sizeof extra);
        if (ui_command_help(&(struct ui_command_set){ .commands = rows, .count = n + G_N_ELEMENTS(extra) }, _("Edit keys")) == ACT_QUIT) {
            quit_requested = 1; handle_quit_request();
        }
        return;
    }
    int rkey = real_key(key, mods);
    if (editor_focus != FOCUS_SWITCHER) {
        if ((mods & (KEYS_CTRL | KEYS_ALT)) == KEYS_CTRL && rkey == '\t' &&
            editor_dispatch(mods & KEYS_SHIFT ? EA_LAST_USED_REVERSE : EA_LAST_USED, active, EDITOR_HELD_CTRL))
            return;
    } else if (!(mods & KEYS_CTRL) && doc_switcher.held) {
        switcher_close(1); /* Ctrl went up before this key: switched, then the key as ever */
    } else {
        int sact = key_meaning(rkey, mods);
        if (sact == ACT_CANCEL || rkey == '\n') switcher_close(rkey == '\n');
        else if (rkey == '\t') switcher_walk((mods & KEYS_SHIFT) != 0);
        else if (rkey == K_UP || rkey == K_DOWN || rkey == K_BOL || rkey == K_EOL)
            ui_list_step(&doc_switcher.rows, &(struct ui_input){ .key = rkey });
        else if (sact == ACT_CLOSE_TAB) {
            int sel = doc_switcher.rows.selected;
            struct doc *doc = doc_switcher.list[sel];
            if (query_close(doc)) {
                close_doc_views(doc);
                switcher_list();
                if (doc_switcher.rows.count) doc_switcher.rows.selected = MIN(sel, doc_switcher.rows.count - 1);
                else switcher_close(0);
            }
        } else if (rkey > 0 && rkey < 0x80 && isalnum(rkey)) {
            for (int k = 1; k <= doc_switcher.rows.count; k++) {
                int i = (doc_switcher.rows.selected + k) % doc_switcher.rows.count;
                char name[256];
                doc_name(doc_switcher.list[i], name, sizeof name);
                if (tolower((unsigned char)name[0]) == tolower(rkey)) { doc_switcher.rows.selected = i; break; }
            }
        }
        return;
    }
    if (primary_pending && !(mods & KEYS_SHIFT)) {
        copy_selection(cur_tab(), 0, 1); /* a keyboard selection ended (Kate: on the Shift key's release) */
        primary_pending = 0;
    }
    const char *ime_notice;
    if (ime_action(key, &ime_notice)) { if (ime_notice) say_toast(ime_notice); return; }
    if (ime_mode() == IME_MODE_CN && ime_width_key(key, mods)) {
        const char *msg = ime_toggle_width();
        if (msg) say_toast(msg);
        return;
    }
    if (key_action_is_system(key)) return;
    struct tab *t = cur_tab();
    int text_focus = t && (editor_focus == FOCUS_VIEW || (editor_focus == FOCUS_BAR &&
                           (bar.item == ITEM_FIND || bar.item == ITEM_REPLACE)));
    ime_set_focus(text_focus);
    if (wl_backend_text_input) wl_backend_text_input(text_focus, 0);
    if (text_focus) {
        struct ui_ime_line_state ime = {0};
        const char *commit, *notice;
        int taken = ui_ime_line_callback(&(struct ui_input){ .key = key, .mods = mods }, &commit, &notice, &ime);
        if (commit && commit[0]) {
            if (bar_kind && editor_focus == FOCUS_BAR) {
                struct ui_edit *f = bar.item == ITEM_REPLACE ? &bar.replace : &bar.find;
                ui_edit_replace(f, commit);
                if (f == &bar.find && bar_kind == BAR_FIND) inc_search(active);
            } else mc_apply(t, &(struct mc_request){ .operation = MC_TYPE, .s = active, .text = commit, .len = strlen(commit) });
        }
        if (taken && !ime.passthrough) return;
    }
    int mact = key_meaning(rkey, mods);
    int bar_focused = bar_kind && editor_focus == FOCUS_BAR;
    if ((mods & (KEYS_ALT | KEYS_CTRL | KEYS_SHIFT)) == KEYS_ALT && !bar_focused) {
        for (int i = 0; i < EDITOR_MENUS; i++) if (editor_titles[i].alt == rkey) {
            editor_menu(i);
            goto key_done;
        }
    }
    if (editor_shortcut(1, rkey, mods, mact)) goto key_done;
    if (editor_focus == FOCUS_TREE) {
        int n = tree_clamp(0), h = screen_rows() - 3;
        if (key_list_action(rkey, mods) == ACT_CANCEL) editor_focus_set(FOCUS_VIEW);
        else if (n) {
            sidebar_rows.count = n; sidebar_rows.selected = tree_sel; sidebar_rows.page_rows = MAX(h, 1);
            if (ui_list_step(&sidebar_rows, &(struct ui_input){ .key = rkey })) tree_sel = sidebar_rows.selected;
            else if (rkey == K_RIGHT && tree_sel < n && tree_nodes[tree_sel]->dir && !tree_nodes[tree_sel]->expanded) {
                if (node_expand(project, tree_nodes[tree_sel]) < 0) project_error();
                else project_skipped(tree_nodes[tree_sel]->skipped);
            } else if (rkey == K_LEFT && tree_sel < n) {
                struct node *nd = tree_nodes[tree_sel];
                if (nd->dir && nd->expanded) nd->expanded = 0;
                else for (int i = tree_sel - 1; i >= 0; i--) if (tree_nodes[i] == nd->parent) { tree_sel = i; break; }
            } else if (rkey == '\n' || rkey == ' ') tree_open(tree_sel);
            tree_clamp(1);
        }
        goto key_done;
    }
    t = cur_tab();
    if (!t) goto key_done;
    if (bar_focused) {
        struct ui_edit *f = bar_controls[bar.item].field;
        if (mact == ACT_CANCEL) { close_bar(); goto key_done; }
        if (mact == ACT_NEXT_FIELD || mact == ACT_PREV_FIELD) {
            int n = (int)G_N_ELEMENTS(bar_controls), dir = mact == ACT_PREV_FIELD ? -1 : 1;
            do bar.item = (bar.item + dir + n) % n; while (!(bar_controls[bar.item].modes & (1u << bar_kind)));
            goto key_done;
        }
        if (mods == KEYS_ALT && rkey > 0 && rkey < 0x80) {
            for (size_t i = 0; i < G_N_ELEMENTS(bar_controls); i++) {
                const struct bar_control *c = &bar_controls[i];
                int mn = bar_kind == BAR_POWER ? c->power_mnemonic : bar_kind == BAR_FIND ? c->find_mnemonic : 0;
                if (mn != tolower(rkey)) continue;
                if (c->field || i == ITEM_MODE) bar.item = (int)i;
                if (!c->field) bar_activate((int)i, 0);
                goto key_done;
            }
        }
        if (rkey == '\n') { bar_activate(bar.item, bar.item == ITEM_MODE ? 0 : mods); goto key_done; }
        if (f) {
            if (bar.item == ITEM_LINE && keys_typed(rkey) && !(mods & (KEYS_CTRL | KEYS_ALT)) &&
                !goto_digit((uint32_t)rkey, NULL)) goto key_done;
            if (field_step(f, &(struct ui_input){ .key = rkey, .mods = mods, .action = mact })) goto key_done;
        } else if (rkey == ' ' && !(mods & (KEYS_CTRL | KEYS_ALT))) { bar_activate(bar.item, 0); goto key_done; }
        else if (bar.item == ITEM_MODE && (rkey == K_UP || rkey == K_DOWN)) { bar_activate(ITEM_MODE, rkey == K_UP ? KEYS_SHIFT : 0); goto key_done; }
    }
    if (editor_shortcut(0, rkey, mods, mact)) goto key_done;
    if (mact == ACT_CANCEL && bar_kind) close_bar(); /* Esc: the bar first */
    else if (!bar_focused && !mc_view_key(active, t, rkey, mods)) view_key(active, t, rkey, mods);
key_done:;
    struct tab *current = cur_tab();
    if (current) {
        struct docui *u = current->doc->ui;
        if (u->autobrace && (current->cursor < u->ab_start || current->cursor >= u->ab_end)) u->autobrace = 0;
    }
    handle_quit_request();
}

/* One clock for redraws, background polling and delayed editor actions. */
static int editor_timeout(double now, const double *deadlines, size_t n)
{
    double next = 0;
    for (size_t i = 0; i < n; i++) {
        double due = deadlines[i];
        if (due > 0 && (next == 0 || due < next)) next = due;
    }
    if (next == 0) return -1;
    if (next <= now) return 0;
    double ms = (next - now) * 1000;
    return ms >= INT_MAX - 1 ? INT_MAX : (int)ms + 1;
}

/* One turn: drawn if anything changed, then an event (or a timeout) handled. */
static void step(void)
{
    language_tick();
    if (language_tick_changed) ui_dirty = 1;
    handle_quit_request();
    if (quitting) return;
    session_tick();
    if (filesearch_tick()) ui_dirty = 1;
    int more = 0;
    for (int s = 0; s < nspaces; s++) {
        struct tab *st = tab_of(s);
        if (st && st->doc->syntax && syntax_pending(st->doc->syntax)) {
            int r = syntax_parse(st->doc->syntax, &st->doc->buf, 30);
            if (r != 0) ui_dirty = 1;
            more |= r == 0;
        }
    }
    double now = uptime(), note_due = 0;
    if ((preview.due && now >= preview.due) || (toast_shown && now >= toast_until)) ui_dirty = 1;
    for (int i = 0; i < ndocs; i++) {
        struct docui *u = docs[i]->ui;
        for (int k = u->nnotes - 1; k >= 0; k--) {
            double due = u->notes[k].until;
            if (due <= 0) continue;
            if (due <= now) { drop_notes_with(docs[i], -k - 1); ui_dirty = 1; }
            else if (!note_due || due < note_due) note_due = due;
        }
    }
    if (ui_dirty) { draw(); ui_dirty = 0; }
    struct tab *held = capture >= CAP_CHARS && capture <= CAP_LINES ? tab_of(drag.space) : NULL;
    struct view_geom view = held ? view_geometry(drag.space, held) : (struct view_geom){0};
    int y0 = view.y, end = y0 + view.base_rows, outside = held && (drag.y < y0 || drag.y >= end);
    now = uptime();
    double deadlines[] = { note_due, toast_shown ? toast_until : 0, preview.due,
        session_enabled && !session_blocked ? session_next : 0, primary_pending ? primary_since + 0.5 : 0,
        outside || (language_servers && language_servers->len) || (filesearch_ui.search && !filesearch_ui.search->done) || editor_focus == FOCUS_SWITCHER ? now + 0.05 : 0 };
    int timeout = more ? 0 : editor_timeout(now, deadlines, G_N_ELEMENTS(deadlines));
    struct pollfd p[2] = { { .fd = ino, .events = POLLIN }, { .fd = projects_poll_fd(), .events = POLLIN } };
    int key = key_poll_many(p, 2, timeout);
    /* Buffered keys can be returned before poll reports ready descriptors. */
    if (((p[0].revents | p[1].revents) & POLLIN) || (key && key_meaning(key, keys_modifiers()) == ACT_SAVE)) {
        disk_events(); ui_dirty = 1;
    }
    if (key) { key_event(key); return; }
    if (editor_focus == FOCUS_SWITCHER && doc_switcher.held && !(keys_modifiers() & KEYS_CTRL)) switcher_close(1);
    if (primary_pending && uptime() - primary_since >= 0.5) { copy_selection(cur_tab(), 0, 1); primary_pending = 0; }
    if (outside) {
        /* Dragged past the text: it scrolls a row each 50 ms. */
        ui_dirty = 1;
        scroll_rows(drag.space, held, drag.y < y0 ? -1 : 1);
        struct pointer_event e = *pointer_last();
        e.row = drag.y < y0 ? y0 : end - 1;
        e.y = view.top + e.row * view.bh + (drag.y < y0 ? 0 : view.bh - 1);
        size_t at; int col;
        if (point_at(held, view, &e, &at, &col, 1)) drag_to(held, at, col);
    }
}

int main(int argc, char **argv)
{
    setlocale(LC_CTYPE, "C.UTF-8");
    screen_open(BASE_FONT);
    if (wl_backend_text_input) wl_backend_text_input(1, 0);
    keys_open();
    if (screen_cols() <= 0 || screen_rows() <= 3) { say("edit: no screen"); return 1; }
    ime_init(NULL, NULL);
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    spaces[0] = (struct space){ .cur = -1 };
    if (edit_layout_init(&view_layout) < 0) { say("edit: cannot initialize splitter tree: %s", strerror(errno)); return 1; }
    session_startup();
    for (int i = 1; i < argc; i++) open_file(argv[i]);
    say("edit: started with %d document(s)", ndocs);
    while (!quitting) step();
    filesearch_done();
    language_done();
    ime_done();
    edit_layout_free(&view_layout);
    content_font_free(editor_font);
    editor_font = NULL;
    return 0;
}
