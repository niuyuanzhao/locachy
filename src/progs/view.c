/*
 * view [PATH]: documents on the screen, as Okular shows them (PDF, XPS,
 * EPUB, MOBI, FictionBook, Markdown, text, HTML, OpenDocument text, CHM,
 * comic books, DjVu, PostScript, DVI, fax and images), and folders of
 * images as Gwenview browses them. The documents are read
 * by view-render (view-proto.h), as the user in a sandbox; this program is
 * the screen, the keys, the pointer and the clipboard. It never waits for a
 * page: one request is out at a time, the pages on the screen first, then
 * those next to them, then the sidebar's thumbnails, and what is no longer
 * wanted is cancelled (SIGUSR1). Without PATH, or on Ctrl+O, a file is chosen as in
 * home's file manager.
 *
 * Okular's keys (its part.cpp, pageview.cpp and KDE's standard shortcuts):
 *   Ctrl+O open   Ctrl+Q quit   Alt+Return properties   Ctrl+F or / find
 *   F3, Shift+F3 the next, previous match   Ctrl+G go to page   Ctrl+C copy
 *   Ctrl++ Ctrl+- zoom in, out   Ctrl+0 zoom to 100%   F7 the sidebar
 *   Space, PgDn / Shift+Space, PgUp, Backspace: a screen down / up
 *   Down, J / Up, K: a step down / up (Shift+J, Shift+K: ten)
 *   Left, H / Right, L: sideways, or the previous / next page
 *   Ctrl+Home, Ctrl+End: the beginning, the end of the document
 *   Alt+Left / Alt+Right: back / forward (after links, ...)
 *   Ctrl+1 to Ctrl+6, Tools: Browse, Zoom, Area Selection, Text Selection,
 *   Table Selection, Magnifier (Okular's mouse modes)
 *   Ctrl+Shift+P, View > Presentation: a page at a time on the whole screen
 *   (Right, Space, PgDn, Down and Left, Backspace, PgUp, Up, Home, End, the
 *   buttons and the wheel; B black; Esc leaves)
 *   View > Color Mode, Change Colors: Okular's colour modes and their toggle
 *   View > Overview Columns, Use Right to Left Reading Direction
 *   File > Open Recent, Open Containing Folder
 *   Esc: closes the find bar, clears the selection
 *   Alt+F, E, V, G, T, S: the menus, for what has no key in Okular either
 *   (fit width or page, facing pages, rotation, inverted colours, the
 *   embedded files, export as plain text)
 *   < and > (MuPDF's viewer's keys): a reflowed document's text smaller, larger
 *   A PDF's (view-pdf-ui.inc): F6 the annotation tools, Ctrl+Z, Ctrl+Shift+Z
 *   undo, redo, Ctrl+S, Ctrl+Shift+S save, save as; its forms, signatures
 * Gwenview's Browse and View modes (gal) for a folder (it opens in Browse),
 * a comic book and an image by itself: in Browse the arrows, Page Up, Page
 * Down, Home and End move in the grid, Enter or a double click opens a
 * folder or an archive or views an image, Alt+Up goes to the parent folder,
 * Ctrl+wheel and the status bar's - and + size the thumbnails, View > Sort
 * By orders by name, date (taken) or size; in View mode Esc and Alt+Up go
 * back to Browse, F toggles Zoom to Fit, Home and End are the first and the
 * last image, Ctrl+R and Ctrl+Shift+R rotate, F4 the Information panel.
 * The pointer: with Browse, dragging moves the pages and a click follows a
 * link (the right button dragged is Area Selection); with Text Selection,
 * dragging selects text for the primary selection (a double click a word, a
 * triple click a line); Zoom, Area and Table Selection drag a rectangle; the
 * Magnifier shows the page at ten times while a button is held. The wheel scrolls; with
 * Ctrl, or a pinch, it zooms at the pointer, as does the middle button
 * dragged up or down. The right button gives Okular's menus.
 *
 * Every question is typed with the find bar's editor (UTF-8, the input
 * method, selection and the clipboard). A reflowed document's bookmarks keep
 * their place in the text (MuPDF's bookmarks) through new layouts.
 *
 * Each document's place, zoom, rotation and view mode are kept in the
 * user's ~/.local/state/locachy/view, written as the user (fsuid 1000) when
 * they have not changed for a second: process 1 may freeze this program, or
 * end it, without notice.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base.h"
#include "internal.h"
#include "clipboard.h"
#include "ime.h"
#include "files.h"
#include "file-io.h"
#include "png-write.h"
#include "ui-form.h"
#include "view-layout.h"
#include "view-proto.h"

#define FG      theme_rgb(THEME_FG, 0xD0D0D0)
#define BG      theme_rgb(THEME_BG, 0x101820)
#define DESK    theme_rgb(THEME_DESKTOP, 0x2E3238) /* around the pages */
#define PAPER   0xFFFFFF /* a page not drawn yet */
#define ACCENT  theme_rgb(THEME_ACCENT, 0x80C0FF)
#define LINK    theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM     theme_rgb(THEME_DIM, 0x808890)
#define BORDER  theme_rgb(THEME_BORDER, 0x50647B)
#define ERROR   theme_rgb(THEME_ERROR, 0xFF9090)
#define FIELD   theme_rgb(THEME_CONTROL, 0x202838)
#define TOAST   theme_rgb(THEME_PANEL, 0x183860)
#define FIND_HIT   0xFFFF40 /* Okular's yellow document search highlight */
#define SELECTED   theme_rgb(THEME_ACCENT, 0x3DAEE9) /* Breeze's selection overlay */
/* The rendered pages kept: 256 MiB is a dozen pages at fit width on a 1920
 * by 1080 screen (19 MiB each), the pages on the screen and those next to
 * them several times over, and a small part of the memory of the X230 (4 to
 * 16 GiB). A page of more than WHOLE_MAX pixels is drawn from tiles of TILE
 * by TILE (4 MiB each), only those on the screen. */
#define CACHE_LIMIT (256ull << 20)
#define WHOLE_MAX   (8u << 20)
#define TILE        1024
#define HISTORY     100   /* Okular's OKULAR_HISTORY_MAXSTEPS */
#define STATE_LINES 200   /* documents remembered */
#define QUEUE       64
#define EM_DEFAULT  11.0f /* MuPDF's FZ_DEFAULT_LAYOUT_EM, points */
#define EM_MIN      6.0f  /* and its viewer's limits */
#define EM_MAX      36.0f
#define STATE_FILE  ".local/state/locachy/view"

/* Okular's mouse modes (okular.kcfg MouseMode, Tools menu, Ctrl+1 to Ctrl+6;
 * pageview.cpp setupViewerActions and setupActions). */
enum { TOOL_BROWSE, TOOL_TEXT, TOOL_ZOOM, TOOL_AREA, TOOL_TABLE, TOOL_MAGNIFIER };
enum { FOCUS_DOC, FOCUS_SIDEBAR, FOCUS_FIND, FOCUS_PROMPT, FOCUS_LIST };
enum { TAB_CONTENTS, TAB_THUMBNAILS, TAB_BOOKMARKS, TAB_ANNOTATIONS, TAB_SIGNATURES, TAB_INFO };
enum { J_NONE, J_OPEN, J_AUTH, J_PAGE, J_RENDER, J_THUMB, J_LINKS, J_HITS, J_SELECT, J_OUTLINE,
       J_INFO, J_EXPORT, J_EMBEDDED, J_SAVE, J_LAYOUT, J_RESOLVE, J_TOPTEXT, J_REFIND, J_BBOX,
       J_PDF_STATUS, J_PDF_ANNOTS, J_PDF_FIELDS, J_PDF_SIGS, J_PDF_EDIT, J_PDF_WRITE, J_WORDS, J_MAGNIFY,
       J_MARK, J_FIND_MARK, J_SLIDE, J_GRID, J_META };
enum { P_NONE, P_GOTO, P_PASSWORD, P_EXPORT, P_SAVE, P_OVERWRITE, P_BOOKMARK,
       P_PDF_TEXT, P_PDF_SAVE_AS, P_PDF_UNSAVED, P_PDF_CONSENT, P_COLOR, P_IMAGE };
enum { L_NONE, L_INFO, L_EMBEDDED, LIST_ROWS_MAX = 10000 };

/* Okular's Change Colors (okular_core.kcfg Document: ChangeColors,
 * RenderMode, PaperColor; okular.kcfg Dlg Accessibility: RecolorForeground,
 * RecolorBackground, BWThreshold, BWContrast), in its RenderMode order. */
enum { CM_INVERTED, CM_PAPER, CM_RECOLOR, CM_BLACK_WHITE, CM_INVERT_LIGHTNESS, CM_INVERT_LUMA,
       CM_INVERT_LUMA_SYMMETRIC, CM_HUE_POSITIVE, CM_HUE_NEGATIVE, CM_COUNT };

/* Keep the top-level menu projections contiguous in the action table. */
enum { A_NONE,
       A_OPEN, A_RECENT, A_PROPERTIES, A_EMBEDDED, A_EXPORT, A_QUIT, A_RELOAD,
       A_CONTAINING, A_CLOSE_TAB, A_REOPEN_TAB, A_SAVE, A_SAVE_AS,
       A_UNDO, A_REDO, A_COPY, A_FIND, A_FIND_NEXT, A_FIND_PREV,
       A_ZOOM_IN, A_ZOOM_OUT, A_ZOOM_100, A_FIT_WIDTH, A_FIT_PAGE, A_SINGLE, A_FACING,
       A_ROTATE_RIGHT, A_ROTATE_LEFT, A_ROTATE_NONE, A_INVERT, A_FONT_UP, A_FONT_DOWN, A_TRIM_MARGINS,
       A_TRIM_SELECTION, A_FIT_AUTO, A_FIRST_CENTERED, A_OVERVIEW, A_CONTINUOUS, A_SHOW_FORMS, A_GAL_BROWSE,
       A_GAL_VIEW, A_SORT_MENU, A_PRESENTATION, A_COLOR_MENU, A_CHANGE_COLORS, A_COLUMNS_MENU, A_RTL,
       A_PREV_PAGE, A_NEXT_PAGE, A_FIRST, A_LAST, A_BACK, A_FORWARD, A_GOTO,
       A_BOOKMARK, A_BOOKMARK_PREV, A_BOOKMARK_NEXT, A_BOOKMARK_RENAME,
       A_BROWSE, A_ZOOM_TOOL, A_AREA_TOOL, A_TEXT_SELECT, A_TABLE_TOOL, A_MAGNIFIER, A_ANNOTATE,
       A_SIDEBAR, A_INFO_PANEL,
       A_FOLLOW_LINK, A_COPY_LINK, A_COPY_TEXT, A_NEXT_TAB, A_PREV_TAB, A_ANNOT_OPEN, A_ANNOT_COPY,
       A_ANNOT_DELETE, A_ANNOT_PROPERTIES, A_TAB_SWITCH, A_AREA_COPY, A_AREA_COPY_FLAT, A_AREA_SEARCH, A_AREA_IMAGE_COPY,
       A_AREA_IMAGE_SAVE, A_TABLE_COPY,
       A_COUNT };

/* Places the pointer clicks, as registered with ui_hit. */
#define HIT_MENU   1000    /* + the menu */
#define HIT_GOTO   1100
#define HIT_ZOOM   1101
#define HIT_TAB    1200    /* + the tab */
#define HIT_FIND   1300    /* + 0 next, 1 previous, 2 close */
#define HIT_SIDEBAR 1150
#define HIT_FIND_INPUT 1350
#define HIT_LIST   1400    /* + 0 save, 1 close */
#define HIT_LINE   100000  /* + a line of the list */
#define HIT_TOC    1000000 /* + an entry of the contents */
#define HIT_THUMB  2000000 /* + a page */
#define HIT_BOOKMARK 3000000 /* + a bookmarked page */
#define HIT_GAL_SMALLER 1600    /* Browse's thumbnail size slider's - and + */
#define HIT_GAL_LARGER  1601
#define HIT_MODE        1602    /* + 0 Browse, 1 View: Gwenview's toolbar buttons */
#define HIT_INFO_MORE   1604    /* the Information panel's "Show more details" */
#define HIT_DOCUMENT_TAB 5000
#define HIT_CLOSE_TAB 6000
#define TABS_MAX 32
struct tab_keep;
static struct {
    char *path[TABS_MAX], *closed[TABS_MAX];
    struct tab_keep *keep[TABS_MAX]; /* an inactive tab's find, history, selection */
    int n, current, nclosed;
} tabs;

#define RECENT_MAX 10         /* okular.kcfg MaxRecentItems */
static struct {
    char *path[RECENT_MAX];   /* the newest first */
    int n;
} recent;

struct job {
    int kind, page, tx, ty, rotate, gen;
    float zoom;
    int resume, resume_arg;  /* PDF write: the action to continue only on success */
    struct view_request req;
};

struct page {
    unsigned char known;      /* its size has come (else an estimate) */
    unsigned char asked;      /* its size was asked for */
    unsigned char links;      /* 0: not asked, 1: asked, 2: here */
    unsigned char hits;       /* the same, for the search */
    unsigned char failed;     /* cannot be shown */
    unsigned char deaths;     /* times view-render ended rendering it */
    unsigned char text;       /* VIEW_HAS_TEXT */
    unsigned char bounds;     /* 0 unknown, 1 requested, 2 known */
    struct vl_crop bbox;
    float bbox_failed;        /* the display zoom whose raster could not be scanned (0: none) */
    struct view_link *link;
    int nlink;
    struct view_rect *hit;
    int nhit;
    /* A PDF's: its annotations and form fields (0 not asked, 1 asked, 2 here). */
    unsigned char annots, fields;
    struct view_annot *annot;
    int nannot;
    struct view_field *field;
    int nfield;
    struct view_option *option;
    int noption;
};

static struct {
    int open;                 /* there are pages to show */
    int opening;              /* OPEN or AUTH is out */
    int gen;                  /* a new one with each document and layout */
    char path[PATH_MAX];
    char format[64], title[256];
    int pages;
    unsigned flags;
    struct page *page;
    float *pw, *ph;
    struct vl_item *item;
    struct vl_crop *crop;
    int full_w, full_h;
    struct view_outline *outline;
    int noutline;
    char password[VIEW_TEXT];
    int with_password;
    float em, lw, lh;         /* a reflowed document's font size and page, points */
    int size_next;            /* the next page whose size to ask for */
    char **bookmark;          /* per-page title, persisted with the document */
    char **bmark;             /* and, of a reflowed document, its MuPDF bookmark (VIEW_MARK) */
    struct bpend { char *title, *mark; int page; } *bpend; /* bookmarks being placed (VIEW_FIND_MARK) */
    int nbpend;
} doc;

/* Kept across documents and runs, as Okular keeps its settings. */
static struct {
    int sidebar, invert, tool, facing; /* invert: Okular's ChangeColors, in render_mode */
    int side_width, trim_margins; /* logical pixels, and the persistent trim mode */
    int paged;
    int render_mode, bw_threshold, bw_contrast;
    uint32_t paper, recolor_fg, recolor_bg;
    int columns, rtl;         /* okular.kcfg ViewColumns (1 to 8), rtlReadingDirection */
    int thumbnail_size, sort, sort_desc; /* Browse mode's: gwenviewconfig.kcfg ThumbnailSize, Sorting, SortDescending */
} settings;

/* Gwenview's Browse mode (its handbook's "Browse Mode"; browsemainpage.cpp,
 * thumbnailview.cpp): a folder's images, or a comic book's pages, as a grid
 * of thumbnails, the folder's folders and archives first; View mode is the
 * page view. A folder opens in Browse, its own images the pages
 * (VIEW_GALLERY); Enter or a double click on an image goes to View, on a
 * folder or an archive opens it; Esc and Alt+Up go back to Browse, and in
 * Browse Alt+Up goes to the parent folder. An image opened by itself is
 * shown alone (Okular's), and Esc browses its folder with it selected. */
#define GAL_SIZE     128      /* gwenviewconfig.kcfg ThumbnailSize */
#define GAL_SIZE_MIN 48       /* thumbnailview.h MinThumbnailSize, MaxThumbnailSize */
#define GAL_SIZE_MAX 1024
#define GAL_WHEEL    4        /* thumbnailview.cpp WHEEL_ZOOM_MULTIPLIER: pixels a Ctrl+wheel step */
#define GAL_STEP     10       /* the slider's -/+ buttons: QSlider's page step */
struct gal_item {
    char *name;
    int archive;              /* else a folder */
    time_t mtime;
    long long size;           /* a folder's: its items (Gwenview sorts folders by their count) */
};
static struct {
    int on;                   /* Browse mode is shown */
    int folder;               /* the document is a folder (VIEW_GALLERY) */
    char dir[PATH_MAX];       /* that folder */
    int sel, top;             /* the selected item; the grid scrolled by top pixels */
    char **name;              /* each page's name (OPEN's list) */
    int nname;
    struct gal_item *item;    /* the folder's folders and archives, shown first */
    int nitem;
    char want[NAME_MAX + 1];  /* the item to select once listed */
    char *info;               /* the Information panel: VIEW_META of info_page */
    int info_page, info_asked, info_more;
} gal = { .info_page = -1 };

static struct {
    int selection, picking, page;
    double xa, ya, xb, yb;
    struct vl_crop box; /* unrotated normalized selection, shared by every page */
} trim;

static struct {
    int mode;                 /* VL_FIXED ... (Okular's default: fit width) */
    double zoom;              /* VL_FIXED: Okular's factor, 1 for 100% */
    int rotate, facing;
    int sx, sy;               /* the content's pixel at the area's top left */
    int current;
} v = { VL_FIT_WIDTH, 1, 0, 0, 0, 0, 0 };

/* A place in the document: the area's top left, in fractions of a page's item. */
struct pos {
    int page;
    double nx, ny;
};

static struct {
    struct pos at[HISTORY];
    int n, i;
} hist;

/* view-render and the one request out. */
static int sock = -1;
static pid_t render_pid = -1;
static int restarts;
static double last_death;
static struct {
    int busy, cancelled;
    struct job job;
} fly;
static struct job *queue;
static int nqueue, qcap;

/* The screen: pixels, cells, the document area and the sidebar. */
static int W, H, cw, ch, top, ncols, nrows;
static int ax, ay, aw, ah, side_cols, side_px, splitter_px, scroll_w;
static struct { struct ui_scrollbar_drag drag; int hover; } sb;
static struct {
    int on, page, bar, black, playing, press, press_link;
    double overlay_until, next_at;
} pres;                       /* the presentation */
static void reflow(int delta);
static double scale = 1, z100 = 96.0 / 72.0; /* pixels a point at 100%: 96 dpi at the screen's scale */
static int col_margin, row_margin;
static uint32_t *scratch;
static size_t scratch_size;

/* The rendered pictures. */
struct pix {
    uint64_t used;            /* 0: an empty slot */
    int kind, page, rotate, tx, ty; /* kind 1: a thumbnail; tx -1: the whole page */
    float zoom;
    int w, h;
    uint32_t *px;
    size_t size;
    uint32_t *recol_px;       /* the picture with the colour mode applied, for recol_gen */
    size_t recol_size;
    uint64_t recol_gen;
};
static struct pix *cache;
static int ncache;
static uint64_t cache_used_bytes; /* the pictures' bytes, the recoloured copies too */
static uint64_t ticks, frame_start;
/* Bumped when a colour setting changes: the recoloured copies are made again. */
static uint64_t color_gen = 1;
static struct color_sig {
    int valid, invert, render_mode, bw_threshold, bw_contrast;
    uint32_t recolor_fg, recolor_bg;
} color_sig;
/* Prefix sums of the sidebar thumbnails' vertical offsets (pages + 1 entries). */
static long long *thumb_y;
static int thumb_y_cap, thumb_y_valid;
static int thumb_y_pages, thumb_y_rotate, thumb_y_w, thumb_y_ch;
static int *scaled_sx_lut;
static int scaled_sx_cap;

static struct {
    int active;               /* rects to show */
    int started;              /* the selection has moved */
    int mode;
    int pa, pb;               /* the ends: pages and points */
    double xa, ya, xb, yb;
    int pending;              /* the range changed: ask again */
    int final;                /* released: the text goes to the primary selection */
    int round, next, waiting; /* a round of requests, the next page of it */
    int from, to;             /* the round's pages */
    struct sel_part { int page; struct view_rect *rect; int nrect; char *text; size_t len; } *part, *staged;
    int npart, nstaged;
} sel;

struct line {
    char text[VIEW_TEXT];
    struct ui_edit edit;
};
static void line_notice(int status, const char *msg, void *arg);
static struct ui_edit_spec prompt_edit;

static struct {
    int bar;                  /* the find bar is shown */
    struct line in;           /* what is typed */
    double typed;             /* when (find as you type, 700 ms later) */
    char active[256];         /* what the hits are of */
    int gen;
    int cur_page, cur_hit;    /* the current match, or -1 */
    int dir;                  /* looking: +1 or -1, else 0 */
    int step_page, after, done;
    int failed;               /* no match */
} find = { .cur_page = -1 };
static const struct ui_edit_spec find_edit = {
    .flags = UI_EDIT_RANGE | UI_EDIT_PASTE | UI_EDIT_PRIMARY_PASTE,
    .max_bytes = sizeof find.active - 1, .notice = line_notice,
};

static struct {
    int kind;
    char question[600];
    struct line in;           /* the answer, typed as in the find bar */
    int then;                 /* the bookmark page or colour being edited */
} prompt;

enum save_event { SAVE_NAME, SAVE_YES, SAVE_NO, SAVE_WRITE, SAVE_REPLY, SAVE_DISCARD, SAVE_CONSENT, SAVE_ASK };
static struct view_save {
    int kind;
    struct job job;
    char dir[PATH_MAX];
} save;
static struct job consent_job;
static int pdf_writes;
static int save_step(struct view_save *s, enum save_event event, const struct view_reply *rep);
static void prompt_close(void);

static struct {
    int kind;
    struct ui_list rows;
    struct document_row { char *label, *name; int index; } *row;
} list;

static struct {
    double em;                /* the new size */
    char needle[96];          /* the text at the top before */
    int page, tries, busy;
    float lw, lh;
} font;

static struct {
    int focus, dirty, quit, tab;
    int toc_sel, toc_top, thumb_sel, thumb_top; /* thumb_top: pixels */
    int bm_page, bm_top;      /* selected page and first visible bookmark row */
    int follow_thumbs;        /* keep the current page's thumbnail in sight */
    char toast[256];
    double toast_until;
    int toast_error;
    int cursor;
    double changed;           /* when the place or a setting last changed (0: saved) */
} ui = { .cursor = -1 };

static void cursor_shape(int shape);

enum drag_mode { D_NONE, D_SCROLL, D_SPLIT, D_TRIM, D_MIDDLE, D_PAN, D_TEXT,
                 D_RECT, D_MAG, D_RIGHT, D_SELECT, D_DRAW, D_LINE, D_POLYGON };
static struct {
    enum drag_mode drag, saved_drag; /* pending D_LINE/D_POLYGON across scrollbar drags */
    int button;
    int x, y, last_x, last_y, moved;
    int press_x, press_y, press_page, press_link;
    int split_offset;
} ptr = { .press_page = -1, .press_link = -1 };


/* Okular's other mouse tools (pageview.cpp mousePressEvent, mouseMoveEvent,
 * mouseReleaseEvent, guessTableDividers, getTableContents; magnifierview.cpp):
 * a rectangle dragged for Zoom, Area Selection and Table Selection, in the
 * content's pixels; the Magnifier while a button is held. */
static struct {
    int prev_tool; /* Browse's right drag (-1: none) */
    int x0, y0, x1, y1;
} rsel = { .prev_tool = -1 };

/* The words view-render gives (VIEW_WORDS) of the pages a rectangle covers. */
struct word {
    int page, line;
    float x0, y0, x1, y1;     /* page points */
    char *text;
};
static struct {
    int purpose, pending;     /* 1 Area Selection's menu, 2 Table Selection; replies still to come */
    int x0, y0, x1, y1;       /* the rectangle, content pixels */
    struct word *w;
    int n, size;
    char *text;               /* Area Selection's text */
} words;

/* Table Selection: its parts (a page's piece of the rectangle) and dividers,
 * normalized in the rectangle as Okular's tableSelectionCols and Rows. */
#define TABLE_LINES 64
static struct {
    int on, guessed;
    int x0, y0, x1, y1;       /* content pixels */
    int nparts, part_page[16];
    int part[16][4];          /* content pixels, within the rectangle */
    struct vl_item item[16];  /* its pages as laid out then: laid out again, it goes */
    double cols[TABLE_LINES], rows[TABLE_LINES];
    int ncols, nrows;
} table;

#define MAG_W 351             /* Okular's magnifier: 351 by 201, 10 pixels a page pixel */
#define MAG_H 201
#define MAG_SCALE 10
static struct {
    int X, Y, page, asked, seq, done_seq;
    double px, py;
    int w, h;
    uint32_t *px_buf;
} mag;

static void drag_set(enum drag_mode mode, int button)
{
    ptr.drag = mode;
    ptr.button = button;
    if (mode != D_SCROLL) ptr.saved_drag = D_NONE;
    sb.drag.active = mode == D_SCROLL;
    if (mode == D_NONE) ptr.press_page = ptr.press_link = -1;
}



#define HIT_PDF_TOOL  7000    /* + a tool */
#define HIT_PDF_SET   7040    /* + a toolbar setting */
#define HIT_PDF_BAR   7060    /* + 0 forms shown, 1 its bar closed, 2 signatures panel, 3 its bar closed */
#define HIT_PDF_ANNOT 4000000 /* + a row of the annotations panel */
#define HIT_PDF_SIG   4500000 /* + a row of the signatures panel */

/* The PDF's annotation flags (ISO 32000 12.5.3) */
#define AF_READ_ONLY       64
#define AF_LOCKED          128
#define AF_LOCKED_CONTENTS 512
#define TX_MULTILINE       4096 /* a text field's /Ff */

enum { T_NONE, T_HIGHLIGHT, T_UNDERLINE, T_SQUIGGLE, T_STRIKE, T_TYPEWRITER, T_INLINE, T_POPUP, T_INK,
       T_LINE, T_RECT, T_ELLIPSE, T_POLYGON, T_STAMP, T_COUNT };

/* Okular's default tools (tools.xml): their colours and widths. Its Arrow
 * (Alt+9) needs line endings, which view-pdf.c does not set. The Inline
 * Note's yellow fill needs an interior colour, which it does not set
 * either: the note is black text in a frame. */
static const struct tool {
    const char *name;
    int type;
    uint32_t rgb;
    float width;
    char alt;
} tools[T_COUNT] = {
    [T_HIGHLIGHT] = { N_("Highlighter"), VIEW_ANNOT_HIGHLIGHT, 0xFFFF00, 1, '1' },
    [T_UNDERLINE] = { N_("Underline"), VIEW_ANNOT_UNDERLINE, 0xFF0000, 1, '2' },
    [T_SQUIGGLE] = { N_("Squiggle"), VIEW_ANNOT_SQUIGGLY, 0xFF0000, 1, '3' },
    [T_STRIKE] = { N_("Strike Out"), VIEW_ANNOT_STRIKE_OUT, 0xFF0000, 1, '4' },
    [T_TYPEWRITER] = { N_("Typewriter"), VIEW_ANNOT_FREE_TEXT, 0x000000, 0, '5' },
    [T_INLINE] = { N_("Inline Note"), VIEW_ANNOT_FREE_TEXT, 0x000000, 1, '6' },
    [T_POPUP] = { N_("Popup Note"), VIEW_ANNOT_TEXT, 0xFFFF00, 1, '7' },
    [T_INK] = { N_("Freehand Line"), VIEW_ANNOT_INK, 0x00FF00, 2, '8' },
    [T_LINE] = { N_("Straight Line"), VIEW_ANNOT_LINE, 0x000000, 2, 0 },
    [T_RECT] = { N_("Rectangle"), VIEW_ANNOT_SQUARE, 0xFF0000, 3, '0' },
    [T_ELLIPSE] = { N_("Ellipse"), VIEW_ANNOT_CIRCLE, 0x00FFFF, 3, 0 },
    [T_POLYGON] = { N_("Polygon"), VIEW_ANNOT_POLYGON, 0x007EEE, 2, 0 },
    [T_STAMP] = { N_("Stamp"), VIEW_ANNOT_STAMP, 0xFF0000, 1, 0 },
};

/* Okular's colour choices (annotationactionhandler.cpp). */
static const struct { const char *name; uint32_t rgb; } colors[] = {
    { N_("Red"), 0xFF0000 }, { N_("Orange"), 0xFF5500 }, { N_("Yellow"), 0xFFFF00 }, { N_("Green"), 0x00FF00 },
    { N_("Cyan"), 0x00FFFF }, { N_("Blue"), 0x0000FF }, { N_("Magenta"), 0xFF00FF }, { N_("White"), 0xFFFFFF },
    { N_("Gray"), 0xA0A0A4 }, { N_("Black"), 0x000000 },
};
#define NCOLORS (int)(sizeof colors / sizeof colors[0])

/* The standard stamps and note icons (ISO 32000 tables 175 and 181). */
static const char *const stamps[] = {
    "Approved", "AsIs", "Confidential", "Departmental", "Draft", "Experimental", "Expired", "Final",
    "ForComment", "ForPublicRelease", "NotApproved", "NotForPublicRelease", "Sold", "TopSecret",
};
static const char *const note_icons[] = { "Comment", "Key", "Note", "Help", "NewParagraph", "Paragraph", "Insert" };

enum { E_NONE, E_CONTENTS, E_AUTHOR, E_FIELD, E_NEW };
enum { PDF_BAR_FORMS = 1, PDF_BAR_SIG = 2 };
enum { H_L = 1, H_R = 2, H_T = 4, H_B = 8 };
static const int handles[8] = { H_L | H_T, H_T, H_R | H_T, H_R, H_R | H_B, H_B, H_L | H_B, H_L };

static struct {
    int attached;                 /* view-render edits this PDF */
    unsigned flags;               /* VIEW_PDF_* of its last answer */
    uint64_t revision;
    int nsig_fields;
    struct view_signature *sig;
    int nsig, sigs;               /* sigs: 0 not asked, 1 asked, 2 here */
    /* the annotation toolbar */
    int toolbar, tool, keep;
    char stamp[32];
    struct { uint32_t rgb; float width, opacity; } set[T_COUNT];
    /* a press on the pages: what it is doing */
    int dpage, handle, moved, press_x, press_y;
    double ax, ay, bx, by;        /* page points: where it began, where it is */
    struct view_rect orig;        /* the selected one's rectangle at the press */
    int npts;
    float pts[2 * VIEW_PDF_POINTS];
    /* the selected annotation, and its rectangle moved, not answered yet */
    int spage, sobject, sgen, pending;
    struct view_rect pending_rect;
    /* forms, and the bars about them */
    int forms;
    unsigned closed_bars;
    int fpage, fobject, fgen;     /* the focused field (fobject 0: none) */
    /* what is typed: an annotation's contents or author, a field, a new note */
    struct {
        int what, page, object, gen; /* the text itself: prompt.in */
        struct job create;
    } ed;
    int discard;                  /* the user approved leaving, or their save finished */
    /* the sidebar panels */
    int asel, atop, ssel, stop;
} pdf;

/* A scrollbar grab suspends pointer input, not the annotation preview. */

static void pdf_cancel_drag(void)
{
    if (ptr.drag == D_SCROLL) ptr.saved_drag = D_NONE;
    else if (ptr.drag >= D_SELECT) drag_set(D_NONE, 0);
    pdf.npts = pdf.moved = 0;
}

static int pdf_on(void) { return doc.open && pdf.attached; }
static int pdf_modified(void) { return pdf_on() && (pdf.flags & VIEW_PDF_DIRTY); }
/* The sidebar's panels: Okular's Annotations and Signatures row tables. */
struct arow { int page, index; }; /* index -1: the page's heading */
static struct arow *arows;
static int narows, arows_size;
#define SIG_LINES 4096
struct sline { int sig; char text[300]; };
static struct sline *slines;
static int nslines;

/* Total gallery grid items: folders/archives plus document pages. */
static int gal_able(int info_only) { return (doc.open && (gal.name || (doc.flags & VIEW_IS_IMAGE))) || (!info_only && gal.folder); }

struct gallery_layout { int w, h, box_w, box_h, cols, count, max, first, last; };

static struct gallery_layout gallery_layout(void)
{
    struct gallery_layout g = { .box_w = (int)lround(settings.thumbnail_size * scale), .count = (gal.nitem + (doc.open && gal.name ? (doc.pages < gal.nname ? doc.pages : gal.nname) : 0)) };
    g.box_h = g.box_w * 2 / 3;
    g.w = (g.box_w + 2 * col_margin + cw - 1) / cw * cw;
    g.h = (g.box_h + 2 * col_margin + ch - 1) / ch * ch + ch;
    g.cols = aw >= g.w ? aw / g.w : 1;
    int excess = (g.count + g.cols - 1) / g.cols * g.h - ah;
    g.max = excess > 0 ? (excess + g.h - 1) / g.h * g.h : 0;
    int top_y = base_clamp(gal.top / g.h * g.h, 0, g.max);
    g.first = top_y / g.h * g.cols;
    g.last = ((top_y + ah + g.h - 1) / g.h + 1) * g.cols;
    if (g.last > g.count) g.last = g.count;
    return g;
}


static struct gallery_layout gal_place(int reveal)
{
    struct gallery_layout g = gallery_layout();
    gal.sel = base_clamp(gal.sel, 0, g.count > 0 ? g.count - 1 : 0);
    if (reveal) {
        int y = gal.sel / g.cols * g.h;
        if (y < gal.top) gal.top = y;
        else if (y + g.h > gal.top + ah) gal.top = y + g.h - ah;
    }
    gal.top = base_clamp(gal.top / g.h * g.h, 0, g.max);
    return gallery_layout();
}

static void restore_fs_ids(void)
{
    int error = errno;
    if (base_as_user(0) < 0) {
        say("view: cannot restore filesystem credentials: %s", strerror(errno));
        _Exit(EXIT_FAILURE);
    }
    errno = error;
}

__attribute__((format(printf, 2, 3)))
static void toast(int error, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ui.toast, sizeof ui.toast, fmt, ap);
    va_end(ap);
    for (char *c = ui.toast; *c; c++) if ((unsigned char)*c < ' ') *c = ' '; /* no control characters */
    ui.toast_error = error;
    ui.toast_until = base_monotonic() + (error ? 5 : 3);
    ui.dirty = 1;
    say("view: %s", ui.toast);
}

/* What a copy's status (clipboard.h) tells: nothing when it worked; a
 * notice, not an error, when a terminal took it in part; else why not. */
static void line_notice(int status, const char *msg, void *arg)
{
    (void)arg;
    int partial = status == CLIPBOARD_TRUNCATED || status == CLIPBOARD_TERMINAL_ONLY;
    if (msg) toast(status != CLIPBOARD_OK && !partial, "%s", msg);
    else if (partial) toast(0, _("Partly copied: %s"), _(clipboard_error(status)));
    else if (status != CLIPBOARD_OK) toast(1, "%s", _(clipboard_error(status)));
}

static int pdf_bars(unsigned *visible);               /* rows of its bars above the pages */
static void geometry(void)
{
    screen_pixels(&W, &H);
    screen_cells(&cw, &ch, &top);
    ncols = screen_cols(); nrows = screen_rows();
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    scale = screen_scale();
    if (!(scale > 0)) scale = 1;
    z100 = 96.0 / 72.0 * scale;
    col_margin = (int)(6 * scale + 0.5); /* Okular's kcolWidthMargin and krowHeightMargin */
    row_margin = (int)(12 * scale + 0.5);
    splitter_px = (int)lround(5 * scale);
    if (splitter_px < 1) splitter_px = 1;
    int sb_w = (int)lround(12 * scale);
    if (sb_w < 8) sb_w = 8;
    scroll_w = (!pres.on && (doc.open || gal.on)) ? sb_w : 0;
    int logical_w = (int)(W / scale);
    if (!settings.side_width) settings.side_width = base_clamp(logical_w / 11, 90, 600);
    /* Browse mode is the grid alone, with its status bar on the bottom row. */
    side_px = settings.sidebar && !gal.on ? (int)lround(base_clamp(settings.side_width, 90, 600) * scale) : 0;
    /* Preserve the stored width on a temporarily narrow screen. */
    if (side_px > W - splitter_px - scroll_w - cw) side_px = W - splitter_px - scroll_w - cw;
    if (side_px < 0) side_px = 0;
    side_cols = side_px / cw;
    ax = side_px ? side_px + splitter_px : 0;
    ay = top + (2 + (tabs.n > 1) + pdf_bars(NULL)) * ch;
    int bottom = (find.bar || prompt.kind) || gal.on ? top + (nrows - 1) * ch : H;
    aw = W - ax - scroll_w > 1 ? W - ax - scroll_w : 1;
    ah = bottom - ay > 1 ? bottom - ay : 1;
    size_t need = (size_t)(W > 0 ? W : 1) * (size_t)(H > 0 ? H : 1);
    if (need > scratch_size) {
        uint32_t *s = realloc(scratch, need * sizeof *s);
        if (s) { scratch = s; scratch_size = need; }
    }
}

static struct vl_params params(void)
{
    return (struct vl_params){ aw, ah, v.facing, v.rotate, v.mode, v.zoom * z100, col_margin, row_margin,
        settings.paged, v.current, settings.columns, settings.rtl };
}

static void clamp_scroll(void)
{
    v.sx = base_clamp(v.sx, 0, doc.full_w - aw > 0 ? doc.full_w - aw : 0);
    v.sy = base_clamp(v.sy, 0, doc.full_h - ah > 0 ? doc.full_h - ah : 0);
}

static void layout(void)
{
    if (!doc.open) return;
    struct vl_params p = params();
    for (int i = 0; i < doc.pages; i++) {
        struct vl_crop b = { 0, 0, 1, 1 };
        if (settings.trim_margins && doc.page[i].bounds == 2) b = vl_crop_box(doc.page[i].bbox, v.rotate, 1);
        else if (trim.selection && !trim.picking) b = vl_crop_box(trim.box, v.rotate, 0);
        doc.crop[i] = b;
    }
    vl_layout_crop(&p, doc.pages, doc.pw, doc.ph, doc.crop, doc.item, &doc.full_w, &doc.full_h);
    clamp_scroll();
}

/* A screen point and the page's point under it, to keep there. */
struct pixel_rect { int x0, y0, x1, y1; };

struct anchor { int page, X, Y; double px, py; };

/* The page and point under screen (X, Y): -1 if on none (nearest: the nearest). */
static int page_point(int X, int Y, int nearest, double *px, double *py)
{
    struct vl_params p = params();
    return doc.open ? vl_screen_to_page(&p, doc.pages, doc.item, doc.pw, doc.ph, ax, ay, v.sx, v.sy, X, Y, nearest, px, py) : -1;
}

/* The point of page under screen (X, Y), held to the page's rectangle (a drag). */
static void point_clamped(int page, int X, int Y, double *px, double *py)
{
    struct vl_params p = params();
    const struct vl_item *it = &doc.item[page];
    double lx = fmax(0, fmin(it->w, X - ax + v.sx - it->x)), ly = fmax(0, fmin(it->h, Y - ay + v.sy - it->y));
    vl_item_to_point(p.rotate, doc.pw[page], doc.ph[page], it->zoom, lx + it->ox, ly + it->oy, px, py);
}

static void to_screen(int page, double x, double y, double *X, double *Y)
{
    struct vl_params p = params();
    vl_page_to_screen(&p, &doc.item[page], doc.pw[page], doc.ph[page], ax, ay, v.sx, v.sy, x, y, X, Y);
}

static struct pixel_rect screen_box(int page, double x0, double y0, double x1, double y1)
{
    double a, b, c, d;
    to_screen(page, x0, y0, &a, &b);
    to_screen(page, x1, y1, &c, &d);
    return (struct pixel_rect){ (int)floor(fmin(a, c)), (int)floor(fmin(b, d)),
                                (int)ceil(fmax(a, c)), (int)ceil(fmax(b, d)) };
}


static struct anchor anchor_at(int X, int Y)
{
    struct anchor a = { -1, X, Y, 0, 0 };
    a.page = page_point(X, Y, 1, &a.px, &a.py);
    return a;
}

/* Laid out again (geo: the screen's geometry read again first), keeping anchor a in place. */
static void relayout_keep(const struct anchor *a, int geo)
{
    if (geo) geometry();
    layout();
    if (a->page >= 0 && a->page < doc.pages) {
        double X, Y;
        to_screen(a->page, a->px, a->py, &X, &Y);
        v.sx += (int)lround(X - a->X);
        v.sy += (int)lround(Y - a->Y);
    }
    clamp_scroll();
}

/* The page at the middle of the area: Okular's current page; of facing
 * pages, the row's first. */
static int current_page(void)
{
    if (!doc.open) return 0;
    if (settings.paged) return base_clamp(v.current, 0, doc.pages - 1);
    int i = vl_item_at(doc.pages, doc.item, v.sx + aw / 2, v.sy + ah / 2, 1);
    struct vl_grid g = vl_grid(params(), doc.pages);
    return i < 0 ? 0 : vl_row_page(g, vl_page_row(g, i), doc.pages);
}

static struct pos pos_now(void)
{
    struct pos p = { 0, 0, 0 };
    if (!doc.open) return p;
    /* The page at the top edge; in the gap above a page, that page. */
    p.page = vl_item_at(doc.pages, doc.item, v.sx + aw / 2, v.sy, 0);
    if (p.page < 0) p.page = vl_item_at(doc.pages, doc.item, v.sx + aw / 2, v.sy + row_margin + 1, 1);
    if (p.page < 0) p.page = 0;
    const struct vl_item *it = &doc.item[p.page];
    p.ny = (v.sy - it->y) / (double)it->h;
    p.nx = (v.sx - it->x) / (double)it->w;
    return p;
}

static void pos_go(struct pos p)
{
    if (!doc.open) return;
    p.page = base_clamp(p.page, 0, doc.pages - 1);
    if (settings.paged) { v.current = p.page; layout(); }
    const struct vl_item *it = &doc.item[p.page];
    v.sy = it->y + (int)lround(p.ny * it->h);
    v.sx = it->x + (int)lround(p.nx * it->w);
    clamp_scroll();
}

/* A page point at the viewport's top-left. Negative y shows the page
 * centred with Okular's 10-pixel top margin. */
static struct pos pos_point(int page, double x, double y)
{
    page = base_clamp(page, 0, doc.pages - 1);
    if (settings.paged && doc.open && (v.current != page || doc.item[page].hidden)) { v.current = page; layout(); }
    const struct vl_item *it = &doc.item[page];
    if (!isfinite(y) || y < 0) return (struct pos){ page, (it->w / 2 - aw / 2) / (double)it->w, -10 * scale / it->h };
    double ix, iy;
    vl_point_to_item(v.rotate, doc.pw[page], doc.ph[page], it->zoom, isfinite(x) && x > 0 ? x : 0, y, &ix, &iy);
    return (struct pos){ page, (ix - it->ox) / it->w, (iy - it->oy) / it->h };
}

static void check_stale(void);
static void pres_pointer(const struct pointer_event *e);
static void pres_exit(void);
static void pres_go(int page);
static void keep_free(struct tab_keep *k);

static void tools_reset(void);
static void copy_clip(int mode, const char *text);
static void table_clear(void);
static int utf8_count(const char *s);
static uint32_t paper_rgb(void);
static void area_menu(void);
static void table_ready(void);
static void mag_ask(void);

/* The place, the zoom or a setting changed: draw, drop work no longer wanted, save in a while. */
static void changed(void) { ui.dirty = 1; ui.changed = base_monotonic(); check_stale(); }

/* Okular's history (Document::setViewport): the current entry follows the
 * place; going to another page adds an entry after it, dropping those
 * forward of it. */
static void go(struct pos to)
{
    if (!doc.open) return;
    if (hist.n == 0) hist.n = 1;
    hist.at[hist.i] = pos_now();
    if (hist.at[hist.i].page != to.page) {
        hist.n = hist.i + 1;
        if (hist.n == HISTORY) { memmove(hist.at, hist.at + 1, sizeof hist.at[0] * (HISTORY - 1)); hist.n--; }
        hist.i = hist.n++;
    }
    hist.at[hist.i] = to;
    pos_go(to);
    ui.follow_thumbs = 1;
    changed();
}

static void hist_move(int step)
{
    if (!doc.open) return;
    if (hist.n == 0) hist.n = 1;
    hist.at[hist.i] = pos_now();
    if (hist.i + step < 0 || hist.i + step >= hist.n) return;
    hist.i += step;
    pos_go(hist.at[hist.i]);
    ui.follow_thumbs = 1;
    changed();
}

/* The pictures. */
static int pix_find(int kind, int page, int rotate, float zoom, int tx, int ty)
{
    for (int i = 0; i < ncache; i++) {
        const struct pix *c = &cache[i];
        if (c->used && c->kind == kind && c->page == page && c->rotate == rotate && c->zoom == zoom && c->tx == tx && c->ty == ty)
            return i;
    }
    return -1;
}

static void pix_drop(int i, int recolor_only)
{
    struct pix *c = &cache[i];
    if (!c->used) return;
    free(c->recol_px);
    size_t bytes = c->recol_size + (recolor_only ? 0 : c->size);
    cache_used_bytes = cache_used_bytes >= bytes ? cache_used_bytes - bytes : 0;
    if (recolor_only) {
        c->recol_px = NULL; c->recol_size = c->recol_gen = 0;
    } else {
        if (c->px) munmap(c->px, c->size);
        memset(c, 0, sizeof *c);
    }
}

static void pix_flush(void) { for (int i = 0; i < ncache; i++) pix_drop(i, 0); cache_used_bytes = 0; }

/* Room for need bytes, dropping the least recently used, never what the
 * screen shows (or anything when keep is 0): 0, or -1 if there is none. */
static int pix_room(uint64_t need, uint64_t keep, int apply)
{
    if (need <= CACHE_LIMIT && cache_used_bytes <= CACHE_LIMIT - need) return 0;
    struct vl_lru *e = calloc((size_t)ncache + 1, sizeof *e);
    int *out = calloc((size_t)ncache + 1, sizeof *out);
    int n = -1;
    if (e && out) {
        for (int i = 0; i < ncache; i++) {
            uint64_t bytes = cache[i].size + (cache[i].used >= keep ? cache[i].recol_size : 0);
            e[i] = (struct vl_lru){ cache[i].used ? bytes : 0, cache[i].used };
        }
        n = vl_evict(e, ncache, CACHE_LIMIT, need, keep, out);
        for (int i = 0; apply && n >= 0 && i < ncache; i++)
            if (cache[i].used && cache[i].recol_px && cache[i].used < keep) pix_drop(i, 1);
        for (int k = 0; apply && k < n; k++) pix_drop(out[k], 0);
    }
    free(e); free(out);
    return n < 0 ? -1 : 0;
}

/* Keep a picture (mapped, size bytes); what the screen shows is kept even
 * over the limit, dropping all else. 0, or -1 (then it is unmapped). */
/* view-render. */

static void start_renderer(void)
{
    if ((render_pid = view_spawn(&sock)) < 0) {
        sock = -1;
        /* TRANSLATORS: %s is the system error message (strerror). */
        toast(1, _("Cannot start the document renderer: %s."), strerror(errno));
    }
}

static void stop_renderer(void)
{
    if (sock >= 0) close(sock);
    if (render_pid > 0) { kill(render_pid, SIGKILL); waitpid(render_pid, NULL, 0); }
    sock = -1; render_pid = -1; fly.busy = 0;
}

/* Queue a job, first or after the others: 0 if it is queued. */
static int push_job(const struct job *j, int first)
{
    if (nqueue == qcap) {
        int next = qcap ? qcap * 2 : QUEUE;
        if (next > 4096) { toast(1, "%s", _("The document renderer has too many requests waiting; try again in a moment.")); return -1; }
        struct job *grown = realloc(queue, sizeof *grown * (size_t)next);
        if (!grown) { toast(1, "%s", _("Out of memory queuing request to the document renderer.")); return -1; }
        queue = grown; qcap = next;
    }
    if (first) { memmove(queue + 1, queue, sizeof queue[0] * (size_t)nqueue); queue[0] = *j; }
    else queue[nqueue] = *j;
    nqueue++;
    /* What is asked for now goes before a picture being drawn. */
    if (fly.busy && !fly.cancelled && (fly.job.kind == J_RENDER || fly.job.kind == J_THUMB || fly.job.kind == J_SLIDE ||
                                       fly.job.kind == J_GRID) && render_pid > 0) {
        kill(render_pid, SIGUSR1);
        fly.cancelled = 1;
    }
    return 0;
}

/* A request for the renderer (page < 0: document-level). */
static struct job job_at(int kind, int op, int page)
{
    struct job j = { .kind = kind, .gen = doc.gen, .page = page, .req = { .op = (uint32_t)op, .page = page >= 0 ? page : 0 } };
    if (kind == J_OPEN) {
        base_copy_z(j.req.text, sizeof j.req.text, doc.path);
        j.req.ax = doc.lw; j.req.ay = doc.lh; j.req.bx = doc.em;
        j.req.mode = settings.sort | (settings.sort_desc ? VIEW_SORT_DESCENDING : 0) | (gal.folder ? VIEW_GALLERY : 0);
    } else if (kind == J_PAGE) doc.page[page].asked = 1;
    else if (kind == J_HITS || kind == J_REFIND) {
        if (kind == J_HITS) { j.tx = find.gen; doc.page[page].hits = 1; }
        base_copy_z(j.req.text, sizeof j.req.text, kind == J_HITS ? find.active : font.needle);
    }
    return j;
}

/* view-render has gone (ended, or said something it should not): start it
 * again and open the document where it was. Twice on the same page, and
 * that page is not drawn again; three times in a row with no answer at
 * all, and the document is closed. */
static void renderer_gone(void)
{
    int was = fly.busy ? fly.job.kind : J_NONE, page = fly.job.page;
    stop_renderer();
    if (was == J_RENDER && page >= 0 && page < doc.pages && doc.gen == fly.job.gen &&
        ++doc.page[page].deaths >= 2) {
        doc.page[page].failed = 1;
    }
    nqueue = pdf_writes = consent_job.kind = 0;
    if (save.kind && save.job.kind == J_PDF_WRITE) {
        prompt_close();
        save.kind = 0;
    }
    sel.pending = sel.pending || sel.round; /* a round cut short is asked again */
    sel.waiting = sel.round = 0;
    find.dir = 0;
    /* Deaths count against it when they come within ten seconds of each other. */
    if (base_monotonic() - last_death > 10) restarts = 0;
    last_death = base_monotonic();
    if (++restarts > 3) {
        toast(1, "%s", _("The document renderer keeps stopping; the document is closed."));
        doc.open = doc.opening = 0;
        return;
    }
    toast(1, "%s", _("The document renderer stopped; it was started again."));
    start_renderer();
    if (sock >= 0 && (doc.open || doc.opening)) {
        doc.opening = 1;
        struct job j = job_at(J_OPEN, VIEW_OPEN, -1);
        j.tx = 1;
        push_job(&j, 1); /* a password given is given again (opened) */
    }
}

/* The sidebar's thumbnails: their width, and each page's picture there. */
static int thumb_width(void) { return side_cols * cw - 3 * cw > 8 ? side_cols * cw - 3 * cw : 8; }

struct preview { int kind, cache, w, h, cropped, current, error_fill; double cap; };

static struct preview preview_spec(int kind, int current)
{
    if (kind == J_SLIDE) return (struct preview){ .kind = kind, .cache = 2, .w = W, .h = H - screen_window_top(), .current = current };
    if (kind == J_THUMB) return (struct preview){ .kind = kind, .cache = 1, .w = thumb_width() };
    struct gallery_layout g = gallery_layout();
    /* Browse never enlarges a small image and requests the document crop. */
    return (struct preview){ .kind = kind, .cache = 1, .w = g.box_w, .h = g.box_h, .cropped = 1, .cap = z100, .error_fill = 1 };
}

static struct vl_item preview_size(const struct preview *p, int page)
{
    float rw, rh;
    vl_rotated(v.rotate, doc.pw[page] > 0 ? doc.pw[page] : 1, doc.ph[page] > 0 ? doc.ph[page] : 1, &rw, &rh);
    double z = p->w / (double)rw;
    if (p->kind != J_THUMB) z = fmin(z, p->h / (double)rh);
    if (p->cap) z = fmin(z, p->cap);
    if (p->kind == J_SLIDE) {
        float f = (float)z;
        int w = (int)(rw * f + .5f), h = (int)(rh * f + .5f);
        return (struct vl_item){ .x = (p->w - w) / 2, .y = H - p->h + (p->h - h) / 2, .w = w, .h = h, .zoom = f };
    }
    int w = (int)(rw * z + .5), h = (int)(rh * z + .5);
    return (struct vl_item){ .w = p->cap && w < 1 ? 1 : w, .h = p->cap && h < 1 ? 1 : h, .zoom = z };
}

/* A thumbnail's entry: the picture, its number under it, a gap. */
static int thumb_entry(int i) { struct preview p = preview_spec(J_THUMB, 0); return preview_size(&p, i).h + ch + ch / 2; }

/* Where page i's thumbnail is in the list's pixels (i == doc.pages: total height);
 * also ensures the O(1) prefix-sum table when doc/geometry/rotate changed. */
static long long thumb_off(int i)
{
    int tw = thumb_width();
    if (!thumb_y_valid || thumb_y_pages != doc.pages || thumb_y_rotate != v.rotate || thumb_y_w != tw || thumb_y_ch != ch) {
        if (doc.pages + 1 > thumb_y_cap) {
            int cap = doc.pages + 64;
            long long *p = realloc(thumb_y, sizeof *p * (size_t)cap);
            if (!p) { thumb_y_valid = 0; goto slow; }
            thumb_y = p; thumb_y_cap = cap;
        }
        thumb_y[0] = 0;
        for (int k = 0; k < doc.pages; k++) thumb_y[k + 1] = thumb_y[k] + thumb_entry(k);
        thumb_y_pages = doc.pages; thumb_y_rotate = v.rotate; thumb_y_w = tw; thumb_y_ch = ch; thumb_y_valid = 1;
    }
    return thumb_y[i];
slow:;
    long long y = 0;
    for (int k = 0; k < i; k++) y += thumb_entry(k);
    return y;
}

/* Intersect a pixel interval with the variable-height thumbnail rows. */
struct thumb_range { int first, last; long long y; };

static struct thumb_range thumb_range(int overscan)
{
    int rows = nrows - 3 - !!(find.bar || prompt.kind);
    long long top_y = ui.thumb_top, end = top_y + (long long)(rows + overscan) * ch;
    (void)thumb_off(0);
    if (end <= top_y) return (struct thumb_range){0};
    if (!thumb_y_valid) {
        int first = 0, last;
        long long y = 0, start;
        while (first < doc.pages) {
            int h = thumb_entry(first);
            if (y + h > top_y) break;
            y += h;
            first++;
        }
        start = y;
        for (last = first; last < doc.pages && y < end; last++) y += thumb_entry(last);
        return (struct thumb_range){ first, last, start };
    }
    int bounds[2];
    for (int k = 0; k < 2; k++) {
        long long at = k ? end - 1 : top_y;
        int lo = 0, hi = doc.pages;
        while (lo < hi) { int mid = lo + (hi - lo) / 2; if (thumb_y[mid + 1] <= at) lo = mid + 1; else hi = mid; }
        bounds[k] = lo;
    }
    return (struct thumb_range){ bounds[0], bounds[1] < doc.pages ? bounds[1] + 1 : doc.pages, thumb_y[bounds[0]] };
}

/* What is wanted, in order: the pages seen, then a row before and after. */
static int prio[64], nprio, nvis;

static void compute_prio(void)
{
    nprio = nvis = 0;
    if (doc.open) nprio = vl_priority(doc.pages, doc.item, vl_grid(params(), doc.pages).cols, v.sx, v.sy, aw, ah, prio, 64, &nvis);
}



static int whole(int i) { return (uint64_t)doc.item[i].w * (uint64_t)doc.item[i].h <= WHOLE_MAX; }

/* Build a render/preview job for page (whole or nearest missing tile): 1 if needed. */
static int preview_job(struct job *j, const struct preview *p, int page)
{
    const struct page *pg = &doc.page[page];
    if (!pg->known || pg->failed) return 0;
    struct vl_item it = p->kind == J_RENDER ? doc.item[page] : preview_size(p, page);
    float z = (float)it.zoom;
    int tx = -1, ty = -1;
    if (p->kind == J_RENDER && !whole(page)) {
        int x0 = v.sx > it.x ? v.sx - it.x : 0, y0 = v.sy > it.y ? v.sy - it.y : 0;
        int x1 = v.sx + aw - it.x < it.w ? v.sx + aw - it.x : it.w, y1 = v.sy + ah - it.y < it.h ? v.sy + ah - it.y : it.h, best = -1;
        if (!p->current || x0 >= x1 || y0 >= y1) return 0;
        int mx = v.sx + aw / 2 - it.x, my = v.sy + ah / 2 - it.y;
        for (int r = y0 / TILE; r <= (y1 - 1) / TILE; r++)
            for (int c = x0 / TILE; c <= (x1 - 1) / TILE; c++) {
                if (pix_find(0, page, v.rotate, z, c, r) >= 0) continue;
                int d = abs(c * TILE + TILE / 2 - mx) + abs(r * TILE + TILE / 2 - my);
                if (best < 0 || d < best) { best = d; tx = c; ty = r; }
            }
        if (best < 0) return 0;
    } else if (pix_find(p->cache, page, v.rotate, z, -1, -1) >= 0 ||
               (!p->current && pix_room((uint64_t)it.w * (uint64_t)it.h * sizeof(uint32_t), frame_start, 0) < 0))
        return 0;
    *j = job_at(p->kind, VIEW_RENDER, page);
    j->zoom = j->req.zoom = z; j->rotate = j->req.rotate = v.rotate; j->tx = tx; j->ty = ty;
    if (settings.invert && settings.render_mode == CM_PAPER) j->req.paper = VIEW_PAPER | settings.paper;
    if (p->cropped) {
        const struct vl_item *di = &doc.item[page];
        int x = tx >= 0 ? tx * TILE : 0, y = ty >= 0 ? ty * TILE : 0;
        j->req.x = di->ox + x; j->req.y = di->oy + y;
        j->req.w = tx >= 0 && di->w - x > TILE ? TILE : di->w - x;
        j->req.h = ty >= 0 && di->h - y > TILE ? TILE : di->h - y;
    }
    return 1;
}

static int still_wanted(const struct job *j)
{
    if (j->gen != doc.gen) return 0;
    if (j->kind == J_HITS) return j->tx == find.gen;
    if (gal.on && (j->kind == J_RENDER || j->kind == J_THUMB)) return 0; /* Browse shows neither */
    if (j->kind == J_THUMB || j->kind == J_GRID || j->kind == J_SLIDE) {
        if (j->rotate != v.rotate) return 0;
        if (j->kind == J_GRID) {
            if (!gal.on || !gal.name) return 0;
            struct gallery_layout g = gallery_layout();
            if (gal.nitem + j->page < g.first || gal.nitem + j->page >= g.last) return 0;
        } else if (j->kind == J_SLIDE) { if (!pres.on || abs(j->page - pres.page) > 1) return 0; }
        else {
            if (!(side_cols > 0 && doc.open && ui.tab == TAB_THUMBNAILS)) return 0;
            struct thumb_range r = thumb_range(3);
            if (j->page < r.first || j->page >= r.last) return 0;
        }
        struct preview p = preview_spec(j->kind, 0);
        return (float)preview_size(&p, j->page).zoom == j->zoom;
    }
    if (j->kind != J_RENDER) return 1;
    compute_prio();
    int k = 0;
    while (k < nprio && prio[k] != j->page) k++;
    if (k == nprio || j->rotate != v.rotate || (float)doc.item[j->page].zoom != j->zoom) return 0;
    const struct vl_item *it = &doc.item[j->page];
    if (j->req.x != it->ox + (j->tx >= 0 ? j->tx * TILE : 0) || j->req.y != it->oy + (j->ty >= 0 ? j->ty * TILE : 0)) return 0;
    if (j->tx < 0) return j->req.w == it->w && j->req.h == it->h;
    int x0 = v.sx > it->x ? v.sx - it->x : 0, y0 = v.sy > it->y ? v.sy - it->y : 0;
    int x1 = v.sx + aw - it->x < it->w ? v.sx + aw - it->x : it->w, y1 = v.sy + ah - it->y < it->h ? v.sy + ah - it->y : it->h;
    return x0 < x1 && y0 < y1 && j->tx * TILE < x1 && (j->tx + 1) * TILE > x0 && j->ty * TILE < y1 && (j->ty + 1) * TILE > y0;
}

static void check_stale(void)
{
    if (fly.busy && !fly.cancelled && render_pid > 0 &&
        (fly.job.kind == J_RENDER || fly.job.kind == J_THUMB || fly.job.kind == J_HITS || fly.job.kind == J_SLIDE ||
         fly.job.kind == J_GRID) && !still_wanted(&fly.job)) {
        kill(render_pid, SIGUSR1);
        fly.cancelled = 1;
    }
}

/* Selection, focused search, and background work follow the explicit queue. */
static void schedule(void)
{
    if (sock < 0 || fly.busy) return;
    if (consent_job.kind) {
        /* A second PDF write cannot replace the job waiting for consent. */
        if (!prompt.kind) save_step(&save, SAVE_ASK, NULL);
        if (nqueue && queue[0].kind == J_PDF_WRITE) return;
    }
    struct job j;
    if (nqueue > 0) {
        j = queue[0];
        memmove(queue, queue + 1, sizeof queue[0] * (size_t)--nqueue);
        goto send;
    }
    if (!doc.open || doc.opening) return;
    if (!sel.waiting && (sel.round || sel.pending)) {
        if (!sel.round) {
            sel.pending = 0; sel.round = 1;
            sel.from = sel.pa < sel.pb ? sel.pa : sel.pb; sel.to = sel.pa < sel.pb ? sel.pb : sel.pa;
            sel.next = sel.from;
            for (int k = 0; k < sel.nstaged; k++) { free(sel.staged[k].rect); free(sel.staged[k].text); }
            sel.nstaged = 0;
        }
        int k = sel.next, first = sel.pa <= sel.pb;
        j = job_at(J_SELECT, VIEW_SELECT, k); j.req.mode = sel.mode;
        j.req.ax = sel.from == sel.to ? (float)sel.xa : k == sel.from ? (float)(first ? sel.xa : sel.xb) : 0;
        j.req.ay = sel.from == sel.to ? (float)sel.ya : k == sel.from ? (float)(first ? sel.ya : sel.yb) : 0;
        j.req.bx = sel.from == sel.to ? (float)sel.xb : k == sel.to ? (float)(first ? sel.xb : sel.xa) : doc.pw[k];
        j.req.by = sel.from == sel.to ? (float)sel.yb : k == sel.to ? (float)(first ? sel.yb : sel.ya) : doc.ph[k];
        sel.waiting = 1;
        goto send;
    }
    if (find.dir && find.step_page >= 0 && find.step_page < doc.pages && !doc.page[find.step_page].hits) {
        j = job_at(J_HITS, VIEW_SEARCH, find.step_page); goto send;
    }
    if (pres.on) {
        struct preview p = preview_spec(J_SLIDE, 0);
        for (int k = 0; k < 3; k++) {
            int i = pres.page + (k == 2 ? -1 : k);
            if (i < 0 || i >= doc.pages) continue;
            struct page *pg = &doc.page[i];
            if (!pg->known) { if (!pg->asked) { j = job_at(J_PAGE, VIEW_PAGE, i); goto send; } continue; }
            p.current = k == 0;
            if (preview_job(&j, &p, i)) goto send;
            if (k == 0 && !pg->links) { j = job_at(J_LINKS, VIEW_LINKS, i); pg->links = 1; goto send; }
        }
        return;
    }
    if (gal.on) {
        if (!doc.open || !gal.name) return;
        struct gallery_layout g = gallery_layout();
        struct preview p = preview_spec(J_GRID, 0);
        int from = g.first > gal.nitem ? g.first : gal.nitem;
        for (int pass = 0; pass < 2; pass++)
            for (int k = from; k < g.last; k++) {
                int pg_i = k - gal.nitem;
                if (!pass) { if (!doc.page[pg_i].known && !doc.page[pg_i].asked) { j = job_at(J_PAGE, VIEW_PAGE, pg_i); goto send; } }
                else if (preview_job(&j, &p, pg_i)) goto send;
            }
        return;
    }
    compute_prio();
    for (int k = 0; k < nprio; k++)
        if (!doc.page[prio[k]].known && !doc.page[prio[k]].asked) { j = job_at(J_PAGE, VIEW_PAGE, prio[k]); goto send; }
    for (int k = 0; settings.trim_margins && k < nvis; k++) {
        struct page *pg = &doc.page[prio[k]];
        if (pg->known && !pg->bounds && pg->bbox_failed != (float)doc.item[prio[k]].zoom) {
            j = job_at(J_BBOX, VIEW_BBOX, prio[k]); j.req.zoom = (float)doc.item[prio[k]].zoom; pg->bounds = 1; goto send;
        }
    }
    for (int k = 0; k < nvis; k++) if (preview_job(&j, &(struct preview){ .kind = J_RENDER, .current = 1, .cropped = 1 }, prio[k])) goto send;
    for (int k = 0; k < nvis; k++)
        if (doc.page[prio[k]].known && !doc.page[prio[k]].links) { j = job_at(J_LINKS, VIEW_LINKS, prio[k]); doc.page[prio[k]].links = 1; goto send; }
    if (pdf_on()) {
        if (pdf.nsig_fields && !pdf.sigs) { j = job_at(J_PDF_SIGS, VIEW_PDF_SIGNATURES, -1); pdf.sigs = 1; goto send; }
        for (int pass = 0; pass < 2; pass++)
            for (int k = 0; k < (pass ? doc.pages : nvis); k++) {
                int page = pass ? k : prio[k];
                for (int t = 0; t < 2; t++) {
                    int fields = t ^ pass;
                    unsigned char *asked = fields ? &doc.page[page].fields : &doc.page[page].annots;
                    int need = !pass ? !fields || (pdf.flags & VIEW_PDF_HAS_FORMS) :
                        fields ? pdf.forms : side_cols && ui.tab == TAB_ANNOTATIONS;
                    if (!need || *asked) continue;
                    *asked = 1;
                    j = job_at(fields ? J_PDF_FIELDS : J_PDF_ANNOTS, fields ? VIEW_PDF_FIELDS : VIEW_PDF_ANNOTS, page);
                    goto send;
                }
            }
    }
    for (int k = 0; find.active[0] && k < nvis; k++) if (!doc.page[prio[k]].hits) { j = job_at(J_HITS, VIEW_SEARCH, prio[k]); goto send; }
    for (int k = nvis; k < nprio; k++) if (preview_job(&j, &(struct preview){ .kind = J_RENDER, .cropped = 1 }, prio[k])) goto send;
    if (side_cols > 0 && doc.open && ui.tab == TAB_THUMBNAILS) {
        struct preview p = preview_spec(J_THUMB, 0);
        struct thumb_range r = thumb_range(3);
        for (int i = r.first; i < r.last; i++) {
            if (!doc.page[i].known) { if (!doc.page[i].asked) { j = job_at(J_PAGE, VIEW_PAGE, i); goto send; } }
            else if (preview_job(&j, &p, i)) goto send;
        }
    }
    if (side_cols && ui.tab == TAB_INFO && gal_able(1) && !gal.info_asked && gal.info_page != current_page()) {
        j = job_at(J_META, VIEW_META, current_page()); gal.info_asked = 1; goto send;
    }
    for (; doc.size_next < doc.pages; doc.size_next++)
        if (!doc.page[doc.size_next].known && !doc.page[doc.size_next].asked) { j = job_at(J_PAGE, VIEW_PAGE, doc.size_next++); goto send; }
    return;
send:
    if (view_send(sock, &j.req) < 0) { renderer_gone(); return; }
    fly.busy = 1; fly.cancelled = 0; fly.job = j;
}

/* The state file: a line a document, the newest first, "page=N y=F mode=N
 * zoom=F rotate=N facing=N em=F" a tab and its path; and the settings'
 * line, with no path. */
static struct saved {
    int found, page, mode, rotate, facing;
    double ny, zoom, em;
} saved;

/* The state file's text (NUL-terminated, at most 1 MiB), as the user; NULL
 * if there is none. */
static char *state_read(void)
{
    char path[PATH_MAX];
    struct base_user user;
    if (base_user(VIEW_USER, &user) < 0 || base_path_join(path, sizeof path, user.home, STATE_FILE) < 0) return NULL;
    const size_t cap = 1u << 20;
    char *data = malloc(cap);
    if (!data) return NULL;
    int switched = base_as_user(1) == 0;
    ssize_t n = switched ? base_read_text(path, data, cap) : -1;
    if (switched) restore_fs_ids();
    else say("view: cannot read state as the desktop user: %s", strerror(errno));
    if (n < 0) {
        free(data);
        return NULL;
    }
    return data;
}

enum { STATE_SETTINGS = 1, STATE_PLACE, STATE_RECENT, STATE_BOOKMARK, STATE_INVALID };
struct state_record {
    const char *line, *path, *end;
    int matches;
};

static int state_record_next(const char **cursor, struct state_record *r, const char *path)
{
    if (!*cursor || !**cursor) return 0;
    r->line = *cursor;
    r->end = r->line + strcspn(r->line, "\n");
    *cursor = r->end + (*r->end == '\n');
    const char *tab = memchr(r->line, '\t', (size_t)(r->end - r->line));
    r->matches = 0;
    if (!tab) return STATE_INVALID;
    r->path = tab + 1;
    if (r->path == r->end) return STATE_SETTINGS;
    size_t len = (size_t)(r->end - r->path);
    r->matches = path && !strncmp(r->path, path, len) && !path[len];
    if (!strncmp(r->line, "recent\t", 7)) return STATE_RECENT;
    if (!strncmp(r->line, "bookmark=", 9)) return STATE_BOOKMARK;
    return STATE_PLACE;
}

/* The settings line's keys, in the order written: a switch (any number but 0
 * is on), a number held to lo..hi, or a colour (hex). */
enum { SET_FLAG, SET_INT, SET_RGB };
enum { COLOR_MIN = 0, COLOR_MAX = 0xFFFFFF, BW_MIN = 2, BW_THRESHOLD_MAX = 253, BW_CONTRAST_MAX = 6 };
static const struct setting_key {
    const char *name;
    int kind, lo, hi;
    void *at;
} setting_keys[] = {
    { "sidebar", SET_FLAG, 0, 0, &settings.sidebar }, { "invert", SET_FLAG, 0, 0, &settings.invert },
    { "tool", SET_INT, TOOL_BROWSE, TOOL_MAGNIFIER, &settings.tool },
    { "facing", SET_INT, VL_SINGLE, VL_OVERVIEW, &settings.facing },
    { "side_width", SET_INT, 90, 600, &settings.side_width }, { "paged", SET_FLAG, 0, 0, &settings.paged },
    { "thumbnail_size", SET_INT, GAL_SIZE_MIN, GAL_SIZE_MAX, &settings.thumbnail_size },
    { "sort", SET_INT, VIEW_SORT_NAME, VIEW_SORT_SIZE, &settings.sort },
    { "sort_desc", SET_FLAG, 0, 0, &settings.sort_desc }, { "trim_margins", SET_FLAG, 0, 0, &settings.trim_margins },
    { "render_mode", SET_INT, 0, CM_COUNT - 1, &settings.render_mode },
    { "paper", SET_RGB, 0, 0, &settings.paper }, { "recolor_fg", SET_RGB, 0, 0, &settings.recolor_fg },
    { "recolor_bg", SET_RGB, 0, 0, &settings.recolor_bg },
    { "bw_threshold", SET_INT, BW_MIN, BW_THRESHOLD_MAX, &settings.bw_threshold },
    { "bw_contrast", SET_INT, BW_MIN, BW_CONTRAST_MAX, &settings.bw_contrast },
    { "columns", SET_INT, 1, 8, &settings.columns }, { "rtl", SET_FLAG, 0, 0, &settings.rtl },
};

/* Settings and the document's saved place; at startup, also the recent list. */
static void state_load(const char *path, struct saved *s, int load_recent)
{
    memset(s, 0, sizeof *s);
    s->zoom = 1;
    s->mode = VL_FIT_WIDTH;
    char *data = state_read();
    struct state_record r;
    const char *at = data;
    int type;
    while ((type = state_record_next(&at, &r, path))) {
        int place = type == STATE_PLACE && path && !s->found && r.matches;
        if (place || type == STATE_SETTINGS) {
            char copy[512];
            snprintf(copy, sizeof copy, "%.*s", (int)(r.path - r.line - 1), r.line);
            for (char *t = strtok(copy, " "); t; t = strtok(NULL, " ")) {
                char *eq = strchr(t, '=');
                if (!eq) continue;
                *eq++ = '\0';
                double x = atof(eq);
                if (type == STATE_SETTINGS) {
                    for (size_t k = 0; k < sizeof setting_keys / sizeof *setting_keys; k++) {
                        const struct setting_key *sk = &setting_keys[k];
                        if (strcmp(t, sk->name)) continue;
                        if (sk->kind == SET_RGB) *(uint32_t *)sk->at = (uint32_t)strtoul(eq, NULL, 16) & 0xFFFFFF;
                        else *(int *)sk->at = sk->kind == SET_FLAG ? x != 0 : base_clamp((int)x, sk->lo, sk->hi);
                    }
                    continue;
                }
                if (!strcmp(t, "page")) s->page = (int)x;
                else if (!strcmp(t, "y") && isfinite(x)) s->ny = x;
                else if (!strcmp(t, "mode")) s->mode = base_clamp((int)x, VL_FIXED, VL_FIT_AUTO);
                else if (!strcmp(t, "zoom") && isfinite(x)) s->zoom = fmin(fmax(x, VL_ZOOM_MIN), VL_ZOOM_MAX);
                else if (!strcmp(t, "rotate")) s->rotate = ((int)x % 360 + 360) % 360 / 90 * 90;
                else if (!strcmp(t, "facing")) s->facing = base_clamp((int)x, VL_SINGLE, VL_OVERVIEW);
                else if (!strcmp(t, "em") && isfinite(x)) s->em = x;
            }
        }
        s->found |= place;
        if (load_recent && type == STATE_RECENT && recent.n < RECENT_MAX &&
            (recent.path[recent.n] = strndup(r.path, (size_t)(r.end - r.path)))) recent.n++;
    }
    free(data);
}

/* The state file's new text, built from the text the lock holds (old): the
 * settings line, the recent documents and this document's place and bookmarks
 * in front, then the other lines the file had, STATE_LINES at most. Two windows'
 * saves are each built on the other's, never on a stale copy. */
static int state_transform(const char *old, size_t length, int exists, char **out, size_t *out_length, void *arg)
{
    (void)length;
    (void)exists;
    (void)arg;
    char *text = NULL;
    size_t size = 0;
    FILE *f = open_memstream(&text, &size);
    if (!f) return -1;
    for (size_t k = 0; k < sizeof setting_keys / sizeof *setting_keys; k++) {
        const struct setting_key *s = &setting_keys[k];
        if (s->kind == SET_RGB) fprintf(f, "%s%s=%06x", k ? " " : "", s->name, *(const uint32_t *)s->at);
        else fprintf(f, "%s%s=%d", k ? " " : "", s->name, *(const int *)s->at);
    }
    fputs("\t\n", f);
    int lines = 1;
    for (int k = 0; k < recent.n; k++, lines++) fprintf(f, "recent\t%s\n", recent.path[k]);
    if (doc.open && !strchr(doc.path, '\n')) {
        struct pos p = pos_now();
        fprintf(f, "page=%d y=%.5f mode=%d zoom=%.4f rotate=%d facing=%d em=%.1f\t%s\n", p.page, p.ny, v.mode,
                v.zoom, v.rotate, v.facing, doc.em, doc.path);
        lines++;
        for (int i = 0; i < doc.pages + doc.nbpend; i++) {
            const char *title = i < doc.pages ? doc.bookmark[i] : doc.bpend[i - doc.pages].title;
            const char *mark = i < doc.pages ? doc.bmark[i] : doc.bpend[i - doc.pages].mark;
            if (!title) continue;
            fprintf(f, "bookmark=%d title=", i < doc.pages ? i : doc.bpend[i - doc.pages].page);
            for (const unsigned char *c = (const unsigned char *)title; *c; c++) fprintf(f, "%02x", *c);
            if (mark) fprintf(f, " mark=%s", mark);
            fprintf(f, "\t%s\n", doc.path);
        }
    }
    struct state_record r;
    int type;
    while (lines < STATE_LINES && (type = state_record_next(&old, &r, doc.open ? doc.path : NULL))) {
        if (type != STATE_PLACE && type != STATE_BOOKMARK) continue;
        if (r.matches) continue;
        fprintf(f, "%.*s\n", (int)(r.end - r.line), r.line);
        lines++;
    }
    int bad = ferror(f);
    if (fclose(f) != 0 || bad) {
        free(text);
        return -1;
    }
    *out = text;
    *out_length = size;
    return 0;
}

/* Write the settings and this document's place in front of the others: as the
 * user, under the state file's lock and published atomically (conf_transaction,
 * as every shared file). */
static void state_save(void)
{
    char path[PATH_MAX], dir[PATH_MAX];
    struct base_user user;
    ui.changed = 0;
    if (base_user(VIEW_USER, &user) < 0 || base_path_join(path, sizeof path, user.home, STATE_FILE) < 0) return;
    int switched = base_as_user(1) == 0;
    int failed = !switched || base_path_parent(path, dir, sizeof dir) < 0 || base_mkdir_p(dir, 0700) < 0 ||
                 conf_transaction_mode(path, 0600, state_transform, NULL) < 0;
    if (switched) restore_fs_ids();
    if (failed) say("view: cannot write %s: %s", path, strerror(errno));
}

/* The recent documents (Shell's m_recent): added when one opens, taken off
 * when it cannot be opened, kept as "recent" lines of the state file. */

/* Bookmark records share the atomic state file but are not document-view
 * records. Titles are hex UTF-8 so tabs/newlines in titles cannot alter it. */




/* The bookmarks waiting to be placed: a reflowed document's where their
 * MuPDF bookmark is in this layout (asked for), the others on their page. */
static void bookmarks_place(void)
{
    int reflowed = (doc.flags & VIEW_REFLOWABLE) != 0;
    for (int k = 0; k < doc.nbpend; k++) {
        struct bpend *b = &doc.bpend[k];
        if (!b->title) continue;
        if (reflowed && b->mark) {
            struct job j = job_at(J_FIND_MARK, VIEW_FIND_MARK, -1);
            snprintf(j.req.text, sizeof j.req.text, "%s", b->mark);
            j.tx = k;
            push_job(&j, 0);
        } else if (b->page >= 0 && b->page < doc.pages && !doc.bookmark[b->page]) {
            doc.bookmark[b->page] = b->title; doc.bmark[b->page] = b->mark;
            b->title = b->mark = NULL;
        }
    }
}

/* Bookmark records share the atomic state file but are not document-view
 * records. Titles are hex UTF-8 so tabs/newlines in titles cannot alter it;
 * a reflowed document's carry their MuPDF bookmark (mark=). */
static void bookmarks_load(void)
{
    char *data = state_read();
    for (int k = 0; k < doc.nbpend; k++) { free(doc.bpend[k].title); free(doc.bpend[k].mark); } free(doc.bpend); doc.bpend = NULL; doc.nbpend = 0;
    struct state_record r;
    const char *at = data;
    int type;
    while ((type = state_record_next(&at, &r, doc.path))) {
        if (type != STATE_BOOKMARK || !r.matches) continue;
        int p = atoi(r.line + 9);
        const char *tab = r.path - 1;
        size_t payload = (size_t)(tab - r.line);
        const char *hex = memmem(r.line, payload, " title=", 7);
        if (!hex) continue;
        hex += 7;
        const char *mark = memmem(r.line, payload, " mark=", 6);
        size_t len = (size_t)((mark && mark > hex ? mark : tab) - hex) / 2;
        char *title = calloc(len + 1, 1);
        if (!title) continue;
        char *m = mark ? strndup(mark + 6, (size_t)(tab - mark - 6)) : NULL;
        size_t k = 0;
        for (; k < len; k++) { unsigned c; if (sscanf(hex + 2 * k, "%2x", &c) != 1 || !c) break; title[k] = (char)c; }
        title[k] = 0;
        if (p >= 0 && p < doc.pages && doc.bookmark[p]) { free(doc.bookmark[p]); free(doc.bmark[p]); doc.bookmark[p] = doc.bmark[p] = NULL; }
        struct bpend *b = realloc(doc.bpend, sizeof *b * (size_t)(doc.nbpend + 1));
        if (b) { doc.bpend = b; doc.bpend[doc.nbpend++] = (struct bpend){ title, m, p }; }
        else { free(title); free(m); }
    }
    free(data);
    bookmarks_place();
}

/* Release the previous page generation before opening or reflowing. */
static int reset_pages(int pages)
{
    for (int i = 0; doc.bookmark && i < doc.pages; i++) { free(doc.bookmark[i]); free(doc.bmark[i]); }
    free(doc.bookmark); free(doc.bmark);
    doc.bookmark = doc.bmark = NULL;
    for (int i = 0; doc.page && i < doc.pages; i++) {
        struct page *pg = &doc.page[i];
        free(pg->link); free(pg->hit); free(pg->annot); free(pg->field); free(pg->option);
    }
    free(doc.page); free(doc.pw); free(doc.ph); free(doc.item); free(doc.crop);
    doc.crop = NULL; doc.page = NULL; doc.pw = doc.ph = NULL; doc.item = NULL; doc.pages = 0;
    thumb_y_valid = 0;
    if (pages <= 0) return 0;
    doc.page = calloc((size_t)pages, sizeof *doc.page);
    doc.pw = calloc((size_t)pages, sizeof *doc.pw);
    doc.ph = calloc((size_t)pages, sizeof *doc.ph);
    doc.item = calloc((size_t)pages, sizeof *doc.item);
    doc.crop = calloc((size_t)pages, sizeof *doc.crop);
    doc.bookmark = calloc((size_t)pages, sizeof *doc.bookmark);
    doc.bmark = calloc((size_t)pages, sizeof *doc.bmark);
    if (!doc.page || !doc.pw || !doc.ph || !doc.item || !doc.crop || !doc.bookmark || !doc.bmark) { reset_pages(0); return -1; }
    doc.pages = pages; doc.size_next = 0;
    int reflowed = doc.flags & VIEW_REFLOWABLE;
    for (int i = 0; i < pages; i++) {
        doc.pw[i] = reflowed ? doc.lw : 612; /* US Letter until the first page's size comes */
        doc.ph[i] = reflowed ? doc.lh : 792;
    }
    return 0;
}

static void sel_free(struct sel_part *p, int n)
{
    for (int k = 0; k < n; k++) { free(p[k].rect); free(p[k].text); }
    free(p);
}

static void sel_clear(void)
{
    sel_free(sel.part, sel.npart); sel_free(sel.staged, sel.nstaged);
    int waiting = sel.waiting;
    if (ptr.drag == D_TEXT) drag_set(D_NONE, 0);
    memset(&sel, 0, sizeof sel);
    sel.waiting = waiting; /* its answer is still to come */
    ui.dirty = 1;
}

static void find_reset(void)
{
    find.gen++; find.active[0] = '\0'; find.cur_page = find.cur_hit = -1; find.dir = find.failed = 0;
    for (int i = 0; i < doc.pages; i++) {
        free(doc.page[i].hit); doc.page[i].hit = NULL; doc.page[i].nhit = 0; doc.page[i].hits = 0;
    }
    check_stale();
    ui.dirty = 1;
}

static void list_close(void)
{
    for (int i = 0; i < list.rows.count; i++) free(list.row[i].label);
    free(list.row);
    memset(&list, 0, sizeof list);
    if (ui.focus == FOCUS_LIST) ui.focus = FOCUS_DOC;
    ui.dirty = 1;
}

static void close_document(void)
{
    free(pdf.sig);
    pdf.sig = NULL;
    pdf.nsig = pdf.sigs = pdf.nsig_fields = pdf.attached = 0;
    pdf.flags = 0; pdf.revision = 0;
    drag_set(D_NONE, 0);
    pdf.moved = pdf.npts = pdf.sobject = pdf.pending = pdf.fobject = 0;
    pdf.forms = pdf.closed_bars = pdf.discard = 0;
    pdf.asel = pdf.atop = pdf.ssel = pdf.stop = 0;
    ui.bm_page = ui.bm_top = 0;
    /* The toolbar and its tool stay, as Okular's, for the next document. */
    save.kind = consent_job.kind = pdf_writes = 0;
    for (int i = 0; i < gal.nname; i++) free(gal.name[i]);
    free(gal.name); gal.name = NULL; gal.nname = 0;
    for (int i = 0; i < gal.nitem; i++) free(gal.item[i].name);
    free(gal.item);
    gal.item = NULL;
    gal.nitem = 0;
    free(gal.info); gal.info = NULL;
    gal.info_page = -1; gal.info_asked = gal.info_more = gal.on = gal.folder = 0;
    reset_pages(0);
    for (int k = 0; k < doc.nbpend; k++) { free(doc.bpend[k].title); free(doc.bpend[k].mark); } free(doc.bpend); doc.bpend = NULL; doc.nbpend = 0;
    free(doc.outline); doc.outline = NULL; doc.noutline = 0;
    doc.open = doc.opening = 0; doc.gen++;
    sel_clear(); sel.waiting = 0; font.busy = 0;
    find_reset(); list_close(); pix_flush();
    hist.n = hist.i = 0; v.sx = v.sy = v.current = 0;
    tools_reset();
    sb.hover = 0;
    ui.toc_sel = ui.toc_top = ui.thumb_sel = ui.thumb_top = 0;
    if (ui.focus != FOCUS_FIND) ui.focus = FOCUS_DOC;
}


static int gal_keep_browse;     /* the next document opens in Browse mode too (a new order) */
static void gal_list(const char *dir);

static void open_document(const char *path)
{
    char real[PATH_MAX];
    if (doc.open) state_save();
    close_document();
    nqueue = 0;
    if (!tabs.n) { tabs.path[0] = strdup(path); tabs.n = tabs.path[0] ? 1 : 0; tabs.current = 0; }
    memset(&trim, 0, sizeof trim);
    struct stat st;
    if (base_as_user(1) < 0) { toast(1, _("Could not open %.200s. Reason: %.200s"), basename(path), strerror(errno)); return; }
    int ok = realpath(path, real) != NULL;
    int folder = ok && stat(real, &st) == 0 && S_ISDIR(st.st_mode);
    restore_fs_ids();
    gal.folder = folder;
    gal.on = gal_keep_browse < 0 ? 0 : folder || gal_keep_browse;
    gal_keep_browse = 0;
    gal.want[0] = '\0';
    gal.sel = gal.top = 0;
    geometry();
    if (!ok) {
        if (path[0] == '/') {
            snprintf(real, sizeof real, "%s", path);
        } else {
            char cwd[PATH_MAX];
            if (!getcwd(cwd, sizeof cwd) || base_path_join(real, sizeof real, cwd, path) < 0) {
                toast(1, _("Could not open %.200s. Reason: %.200s"), basename(path), strerror(errno));
                return;
            }
        }
    }
    snprintf(doc.path, sizeof doc.path, "%s", real);
    if (folder) gal_list(real);
    doc.format[0] = doc.title[0] = '\0';
    doc.with_password = 0;
    memset(doc.password, 0, sizeof doc.password);
    state_load(doc.path, &saved, 0);
    doc.em = saved.found && saved.em >= EM_MIN && saved.em <= EM_MAX ? (float)saved.em : EM_DEFAULT;
    int open_sb_w = (int)lround(12 * scale);
    if (open_sb_w < 8) open_sb_w = 8;
    int open_aw = W - ax - (scroll_w ? scroll_w : open_sb_w);
    if (open_aw < 1) open_aw = 1;
    doc.lw = (float)((open_aw - col_margin) / z100);
    doc.lh = (float)((ah - row_margin) / z100);
    struct job j = job_at(J_OPEN, VIEW_OPEN, -1);
    if (sock < 0) start_renderer();
    if (sock >= 0) {
        doc.opening = 1;
        push_job(&j, 1);
    }
    ui.dirty = 1;
}

static void prompt_open(int kind, const char *question, const char *initial, const struct ui_edit_spec *spec);
/* Each tab's own find bar, history and text selection (each Okular tab is
 * a part of its own): kept while another tab is shown. */
struct tab_keep {
    struct line find_in;
    char find_active[256];
    int find_bar, cur_page, cur_hit;
    struct pos at[HISTORY];
    int hist_n, hist_i;
    struct sel_part *part;
    int npart;
};


/* Text after a reply's count rects. */
static const char *reply_text(const struct view_reply *rep, const void *data, size_t size, size_t *len)
{
    size_t rects = (size_t)rep->count * sizeof(struct view_rect);
    *len = 0;
    if (!data || rep->count < 0 || rep->w < 0 || rects > size || (size_t)rep->w > size - rects) return NULL;
    *len = (size_t)rep->w;
    return (const char *)data + rects;
}

static int reply_count(const struct view_reply *rep, size_t item, size_t size, const void *data)
{
    if (rep->count <= 0 || !data) return 0;
    size_t n = size / item;
    return (size_t)rep->count < n ? rep->count : (int)n;
}

/* A reply's records of item bytes, copied for keeping: *n of them (NULL and
 * 0 for none, an error, or no memory). */
enum wire_record { WIRE_RAW, WIRE_LINK, WIRE_OUTLINE, WIRE_ANNOT, WIRE_FIELD, WIRE_OPTION, WIRE_SIGNATURE };

static void *reply_copy(const struct view_reply *rep, const void *data, size_t size, size_t item, int *n, enum wire_record record)
{
    /* Offsets are one-based for NULs (zero terminates the list). Rectangle
     * offsets are -1 if the record does not have coordinates to sanitize. */
    static const struct { int rect; size_t ends[6]; } wire[] = {
        [WIRE_LINK] = { -1, { offsetof(struct view_link, uri) + sizeof ((struct view_link *)0)->uri } },
        [WIRE_OUTLINE] = { -1, { offsetof(struct view_outline, title) + sizeof ((struct view_outline *)0)->title } },
        [WIRE_ANNOT] = { offsetof(struct view_annot, x0), { offsetof(struct view_annot, subtype) + sizeof ((struct view_annot *)0)->subtype,
             offsetof(struct view_annot, icon) + sizeof ((struct view_annot *)0)->icon,
             offsetof(struct view_annot, author) + sizeof ((struct view_annot *)0)->author,
             offsetof(struct view_annot, contents) + sizeof ((struct view_annot *)0)->contents } },
        [WIRE_FIELD] = { offsetof(struct view_field, x0), { offsetof(struct view_field, name) + sizeof ((struct view_field *)0)->name,
             offsetof(struct view_field, on_value) + sizeof ((struct view_field *)0)->on_value,
             offsetof(struct view_field, value) + sizeof ((struct view_field *)0)->value } },
        [WIRE_OPTION] = { -1, { offsetof(struct view_option, label) + sizeof ((struct view_option *)0)->label,
             offsetof(struct view_option, value) + sizeof ((struct view_option *)0)->value } },
        [WIRE_SIGNATURE] = { -1, { offsetof(struct view_signature, field) + sizeof ((struct view_signature *)0)->field,
             offsetof(struct view_signature, name) + sizeof ((struct view_signature *)0)->name,
             offsetof(struct view_signature, reason) + sizeof ((struct view_signature *)0)->reason,
             offsetof(struct view_signature, location) + sizeof ((struct view_signature *)0)->location,
             offsetof(struct view_signature, date) + sizeof ((struct view_signature *)0)->date,
             offsetof(struct view_signature, error) + sizeof ((struct view_signature *)0)->error } },
    };
    *n = rep->status == 0 ? reply_count(rep, item, size, data) : 0;
    unsigned char *p = *n ? malloc(item * (size_t)*n) : NULL;
    if (!p) { *n = 0; return NULL; }
    memcpy(p, data, item * (size_t)*n);
    for (int k = 0; record != WIRE_RAW && k < *n; k++) {
        unsigned char *row = p + (size_t)k * item;
        for (size_t i = 0; i < sizeof wire[record].ends / sizeof wire[record].ends[0]; i++) {
            size_t end = wire[record].ends[i];
            if (end && end <= item) row[end - 1] = '\0';
        }
        if (wire[record].rect >= 0 && item >= (size_t)wire[record].rect + 4 * sizeof(float)) {
            float xy[4];
            memcpy(xy, row + wire[record].rect, sizeof xy);
            if (!isfinite(xy[0]) || !isfinite(xy[1]) || !isfinite(xy[2]) || !isfinite(xy[3]))
                memcpy(row + wire[record].rect, (float[4]){0}, sizeof xy);
        }
    }
    return p;
}

/* The selection's text: its pages', one line apart. */
static char *sel_text(size_t *len)
{
    size_t total = 1;
    for (int k = 0; k < sel.npart; k++) total += sel.part[k].len + 1;
    char *t = malloc(total);
    *len = 0;
    if (!t) return NULL;
    for (int k = 0; k < sel.npart; k++) {
        if (*len > 0 && t[*len - 1] != '\n' && sel.part[k].len) t[(*len)++] = '\n';
        memcpy(t + *len, sel.part[k].text ? sel.part[k].text : "", sel.part[k].len);
        *len += sel.part[k].len;
    }
    t[*len] = '\0';
    return t;
}



static void find_continue(void)
{
    while (find.dir && doc.open) {
        struct page *pg = &doc.page[find.step_page];
        if (pg->hits != 2) return; /* asked for: on its answer, again */
        int n = 0;
        for (int i = 0; i < pg->nhit; i++) if (pg->hit[i].hit + 1 > n) n = pg->hit[i].hit + 1;
        int k = find.dir > 0 ? find.after + 1 : find.after < 0 ? n - 1 : find.after - 1;
        if (k >= 0 && k < n) {
            find.cur_page = find.step_page; find.cur_hit = k; find.dir = 0;
            int h = 0;
            while (h < pg->nhit && pg->hit[h].hit != find.cur_hit) h++;
            if (h < pg->nhit) {
                const struct view_rect *r = &pg->hit[h];
                const struct vl_item *it = &doc.item[find.cur_page];
                double x0, y0, x1, y1, mx = 0.05 * it->w, my = 0.05 * it->h;
                vl_point_to_item(v.rotate, doc.pw[find.cur_page], doc.ph[find.cur_page], it->zoom, r->x0, r->y0, &x0, &y0);
                vl_point_to_item(v.rotate, doc.pw[find.cur_page], doc.ph[find.cur_page], it->zoom, r->x1, r->y1, &x1, &y1);
                double lx = fmin(x0, x1), rx = fmax(x0, x1), ty = fmin(y0, y1), by = fmax(y0, y1);
                if (!(it->x + lx - mx >= v.sx && it->x + rx + mx <= v.sx + aw && it->y + ty - my >= v.sy && it->y + by + my <= v.sy + ah))
                    go((struct pos){ find.cur_page, ((lx + rx) / 2 - aw / 2.0) / it->w, ((ty + by) / 2 - ah / 2.0) / it->h });
            }
            ui.dirty = 1; return;
        }
        if (++find.done > doc.pages) { find.dir = 0; find.failed = ui.dirty = 1; return; }
        find.step_page += find.dir; find.after = -1;
        if (find.step_page >= doc.pages) { find.step_page = 0; toast(0, "%s", _("Continuing search from beginning")); }
        else if (find.step_page < 0) { find.step_page = doc.pages - 1; toast(0, "%s", _("Continuing search from bottom")); }
    }
}

/* F3, Shift+F3, Enter in the find bar: next match from current, or from current page. */
static void find_go(int dir)
{
    if (!doc.open || !find.in.text[0]) return;
    find.typed = 0;
    if (strcmp(find.active, find.in.text) != 0) { find_reset(); snprintf(find.active, sizeof find.active, "%.255s", find.in.text); }
    find.step_page = find.cur_page >= 0 ? find.cur_page : current_page();
    find.after = find.cur_page >= 0 ? find.cur_hit : -1;
    find.dir = dir; find.done = find.failed = 0;
    find_continue();
}

/* A reflowed document's text size: its text at the top before (J_TOPTEXT),
 * laid out again (J_LAYOUT), and that text found again (J_REFIND). */
static void reflow(int delta)
{
    if (!doc.open || !(doc.flags & VIEW_REFLOWABLE)) {
        if (delta) toast(0, "%s", _("Only a reflowed document's text size can change."));
        return;
    }
    double em = fmin(EM_MAX, fmax(EM_MIN, doc.em + delta));
    float w = (float)fmax(1, (aw / vl_grid(params(), doc.pages).cols - col_margin) / z100);
    float h = (float)fmax(1, (ah - row_margin) / z100);
    if (font.busy || (em == doc.em && fabs(w - doc.lw) < .5 && fabs(h - doc.lh) < .5)) return;
    font.busy = 1; font.lw = w; font.lh = h; font.em = em; font.needle[0] = '\0';
    double px, py;
    int page = page_point(ax, ay, 1, &px, &py);
    font.page = page < 0 ? 0 : page;
    struct job j = job_at(J_TOPTEXT, VIEW_SELECT, font.page);
    j.req.mode = VIEW_SELECT_CHARS; j.req.ay = (float)py; j.req.bx = doc.pw[font.page]; j.req.by = doc.ph[font.page];
    if (push_job(&j, 0) < 0) font.busy = 0;
}

static const struct base_label info_labels[] = {
    { "Format", N_("Format") }, { "Title", N_("Title") }, { "Author", N_("Author") },
    { "Subject", N_("Subject") }, { "Keywords", N_("Keywords") }, { "Creator", N_("Creator") },
    { "Producer", N_("Producer") }, { "Created", N_("Created") }, { "Modified", N_("Modified") },
    { "Encryption", N_("Encryption") }, { "Version", N_("Version") }, { "Pages", N_("Pages") },
    { "Page size", N_("Page size") }, { "Resolution", N_("Resolution") },
    { "Document type", N_("Document type") }, { "Language level", N_("Language level") },
    { "Name", N_("Name") }, { "File Size", N_("File Size") }, { "Date Modified", N_("Date Modified") },
    { "Image Size", N_("Image Size") }, { "Exif.Photo.DateTimeOriginal", N_("Date and Time (original)") },
    { "Exif.Image.DateTime", N_("Date and Time") }, { "Exif.Image.Make", N_("Manufacturer") },
    { "Exif.Image.Model", N_("Model") }, { "Exif.Photo.ExposureTime", N_("Exposure Time") },
    { "Exif.Photo.FNumber", N_("FNumber") }, { "Exif.Photo.ISOSpeedRatings", N_("ISO Speed Ratings") },
    { "Exif.Photo.FocalLength", N_("Focal Length") }, { "Exif.Photo.Flash", N_("Flash") },
};



static void pdf_state(const struct view_reply *rep);
static const struct view_annot *selected(void);
static void select_annot(int page, const struct view_annot *a);

/* An answer: 1 if it keeps the mapping (a picture). */
static void pdf_opened(int again);
static int reply(const struct job *j, const struct view_reply *rep, void *data, size_t size)
{
    int mine = j->gen == doc.gen && j->page >= 0 && j->page < doc.pages;
    if (j->kind == J_OPEN || j->kind == J_AUTH) {
        doc.opening = 0;
        if (rep->status == EACCES && (rep->flags & VIEW_NEEDS_PASSWORD)) {
            if (j->kind == J_OPEN && doc.with_password) {
                struct job a = job_at(J_AUTH, VIEW_AUTH, -1);
                a.tx = j->tx;
                snprintf(a.req.text, sizeof a.req.text, "%s", doc.password);
                doc.opening = 1;
                push_job(&a, 1);
                return 0;
            }
            char q[600];
            /* TRANSLATORS: %.300s is the file name of the document. */
            snprintf(q, sizeof q, j->kind == J_AUTH ? _("Incorrect password. Try again: %.300s") :
                     _("Please enter the password to read the document: %.300s"), basename(doc.path));
            doc.with_password = doc.open = 0;
            prompt_open(P_PASSWORD, q, "", &(struct ui_edit_spec){ .flags = UI_EDIT_PASSWORD });
            return 0;
        }
        const int failed = rep->status != 0 || rep->pages < 1;
        if (failed) {
            doc.open = 0;
            if (gal.folder) {
                gal.on = 1; gal.sel = 0;
                for (int k = 0; gal.want[0] && k < gal.nitem; k++) if (!strcmp(gal.item[k].name, gal.want)) gal.sel = k;
                gal.want[0] = '\0';
                geometry(); gal_place(1);
                /* TRANSLATORS: the first %.200s is the file name; the second is the reason from the renderer. */
                if (!(rep->flags & VIEW_EMPTY_GALLERY)) toast(1, _("Could not open %.200s. Reason: %.200s"), basename(doc.path), rep->text);
                ui.dirty = 1;
                return 0;
            }
            /* TRANSLATORS: the first %.200s is the file name; the second is the reason from the renderer. */
            toast(1, _("Could not open %.200s. Reason: %.200s"), basename(doc.path),
                  rep->status ? rep->text : _("it has no pages"));
            goto recent_update;
        }
        if (j->tx && doc.page && rep->pages == doc.pages) {
            /* Started again: what was asked and not answered is asked again. */
            for (int i = 0; i < doc.pages; i++) {
                struct page *pg = &doc.page[i];
                if (!pg->known) pg->asked = 0;
                if (pg->links == 1) pg->links = 0;
                if (pg->hits == 1) pg->hits = 0;
                if (pg->bounds == 1) pg->bounds = 0;
            }
            doc.size_next = 0; doc.open = ui.dirty = 1;
            pdf_opened(1);
            return 0;
        }
        struct pos keep = pos_now();
        int again = j->tx && doc.open;
        const char *tab = strchr(rep->text, '\t');
        snprintf(doc.format, sizeof doc.format, "%.*s", tab ? (int)(tab - rep->text) : (int)strlen(rep->text), rep->text);
        snprintf(doc.title, sizeof doc.title, "%s", tab ? tab + 1 : "");
        doc.flags = rep->flags;
        if (reset_pages(rep->pages) < 0) {
            /* TRANSLATORS: %.200s is the file name; %d is the page count. */
            toast(1, P_("Could not open %.200s. Reason: no memory for %d page",
                        "Could not open %.200s. Reason: no memory for %d pages", (unsigned long)rep->pages),
                  basename(doc.path), rep->pages);
            doc.open = 0;
            return 0;
        }
        doc.gen++; doc.open = 1;
        bookmarks_load();
        say("view: opened %s: %s, %d pages", doc.path, doc.format, rep->pages);
        if (!again) {
            v.mode = saved.found ? saved.mode : VL_FIT_WIDTH;
            v.zoom = saved.found ? saved.zoom : 1;
            v.rotate = saved.found ? saved.rotate : 0;
            v.facing = saved.found ? saved.facing : settings.facing;
            ui.tab = doc.flags & VIEW_HAS_OUTLINE ? TAB_CONTENTS : TAB_THUMBNAILS;
        }
        if (doc.flags & VIEW_HAS_OUTLINE) { struct job o = job_at(J_OUTLINE, VIEW_OUTLINE, -1); push_job(&o, 0); }
        geometry(); layout();
        if (again) pos_go(keep);
        else if (saved.found) { struct pos p = pos_point(saved.page, 0, -1); p.ny = saved.ny; pos_go(p); }
        else v.sx = v.sy = 0;
        hist.n = 1; hist.i = 0; hist.at[0] = pos_now();
        struct tab_keep *k = !again && tabs.n ? tabs.keep[tabs.current] : NULL;
        if (k) {
            snprintf(find.active, sizeof find.active, "%s", k->find_active);
            find.cur_page = k->find_active[0] && k->cur_page < doc.pages ? k->cur_page : -1;
            find.cur_hit = find.cur_page >= 0 ? k->cur_hit : -1;
            if (k->hist_n > 0) { memcpy(hist.at, k->at, sizeof hist.at); hist.n = k->hist_n; hist.i = k->hist_i; }
            int ok = 1;
            for (int i = 0; i < k->npart; i++) ok &= k->part[i].page < doc.pages;
            if (ok && k->npart) { sel.part = k->part; sel.npart = k->npart; sel.active = 1; k->part = NULL; k->npart = 0; }
            keep_free(k); tabs.keep[tabs.current] = NULL;
        }
        ui.follow_thumbs = ui.dirty = 1; ui.changed = 0;
        if (!again && (doc.flags & VIEW_HAS_NAMES)) {
            for (int i = 0; i < gal.nname; i++) free(gal.name[i]);
            free(gal.name);
            gal.name = calloc((size_t)doc.pages, sizeof *gal.name);
            gal.nname = gal.name ? doc.pages : 0;
            const char *s = data;
            for (size_t at = 0, i = 0; gal.name && s && i < (size_t)doc.pages && at < size; i++) {
                size_t len = strnlen(s + at, size - at);
                gal.name[i] = strndup(s + at, len);
                at += len + 1;
            }
            if (gal.folder && !saved.found) { v.mode = VL_FIT_PAGE; layout(); v.sx = v.sy = 0; }
            gal.sel = doc.pages ? gal.nitem : 0;
            for (int g = 0; gal.want[0] && g < (gal.nitem + (doc.open && gal.name ? (doc.pages < gal.nname ? doc.pages : gal.nname) : 0)); g++) {
                const char *name = g < gal.nitem ? gal.item[g].name : gal.name ? gal.name[g - gal.nitem] : NULL;
                if (name && !strcmp(name, gal.want)) {
                    gal.sel = g;
                    if (g >= gal.nitem) go(pos_point(g - gal.nitem, 0, -1));
                    break;
                }
            }
            gal.want[0] = '\0';
            geometry(); layout(); gal_place(1); ui.dirty = 1;
        }
        pdf_opened(again);
        if (again || strchr(doc.path, '\n')) return 0;
recent_update:
        for (int r = 0; r < recent.n; r++) if (!strcmp(recent.path[r], doc.path)) {
            free(recent.path[r]);
            memmove(recent.path + r, recent.path + r + 1, sizeof recent.path[0] * (size_t)(--recent.n - r));
            break;
        }
        if (!failed) {
            char *p = strdup(doc.path);
            if (p) {
                if (recent.n == RECENT_MAX) free(recent.path[--recent.n]);
                memmove(recent.path + 1, recent.path, sizeof recent.path[0] * (size_t)recent.n);
                recent.path[0] = p; recent.n++;
            }
        }
        return 0;
    }
    if (j->kind == J_SELECT) sel.waiting = 0;
    else if (j->kind == J_MAGNIFY) mag.asked = 0;
    if (j->gen != doc.gen) return 0;
    switch (j->kind) {
    case J_PAGE: {
        if (!mine) break;
        struct page *pg = &doc.page[j->page];
        struct anchor a = anchor_at(ax, ay);
        int first = 1;
        for (int i = 0; i < doc.pages && first; i++) first = !doc.page[i].known;
        pg->known = 1;
        if (rep->status != 0 || !(rep->pw > 0) || !(rep->ph > 0) || !isfinite(rep->pw) || !isfinite(rep->ph)) {
            /* TRANSLATORS: %d is the page number; %.200s is the reason from the renderer. */
            if (!pg->failed) toast(1, _("Page %d cannot be shown: %.200s"), j->page + 1,
                                   rep->status && rep->text[0] ? rep->text : _("invalid page size"));
            pg->failed = ui.dirty = 1;
            break;
        }
        pg->text = (rep->flags & VIEW_HAS_TEXT) != 0;
        for (int i = first ? 0 : j->page; i < (first ? doc.pages : j->page + 1); i++)
            if (i == j->page || !doc.page[i].known) { doc.pw[i] = rep->pw; doc.ph[i] = rep->ph; }
        thumb_y_valid = 0; relayout_keep(&a, 0); compute_prio();
        for (int k = 0; k < nprio; k++) if (prio[k] == j->page) ui.dirty = 1;
        if (first || (side_cols > 0 && doc.open && ui.tab == TAB_THUMBNAILS) || gal.on) ui.dirty = 1;
        break;
    }
    case J_RENDER: case J_THUMB: case J_SLIDE: case J_GRID: {
        if (!mine || rep->status == ECANCELED) break;
        if (rep->status != 0 || !data || rep->w < 1 || rep->h < 1 || (uint64_t)rep->w * (uint64_t)rep->h * sizeof(uint32_t) > size) {
            /* TRANSLATORS: %d is the page number; %.200s is the reason from the renderer. */
            if (!doc.page[j->page].failed) toast(1, _("Page %d cannot be shown: %.200s"), j->page + 1, rep->text);
            doc.page[j->page].failed = ui.dirty = 1;
            break;
        }
        if (j->rotate != v.rotate || ((j->kind == J_RENDER || j->kind == J_SLIDE) && !still_wanted(j))) break;
        ui.dirty = 1;
        const int kind = j->kind == J_THUMB || j->kind == J_GRID ? 1 : j->kind == J_SLIDE ? 2 : 0;
        const int urgent = (j->kind == J_RENDER && still_wanted(j)) || (j->kind == J_SLIDE && j->page == pres.page);
        uint32_t *px = data;
        if (pix_room(size, frame_start, 1) < 0) {
            if (!urgent) { munmap(px, size); return 1; }
            for (int i = 0; i < ncache; i++) if (cache[i].used && cache[i].used < frame_start) pix_drop(i, 0);
        }
        int slot = -1;
        for (int i = 0; i < ncache && slot < 0; i++) if (!cache[i].used) slot = i;
        if (slot < 0) {
            struct pix *c = realloc(cache, sizeof *c * (size_t)(ncache + 16));
            if (!c) { munmap(px, size); return 1; }
            cache = c; memset(cache + ncache, 0, sizeof *c * 16);
            slot = ncache; ncache += 16;
        }
        cache[slot] = (struct pix){ .used = ++ticks, .kind = kind, .page = j->page, .rotate = j->rotate,
            .tx = j->tx, .ty = j->ty, .zoom = j->zoom, .w = rep->w, .h = rep->h, .px = px, .size = size };
        cache_used_bytes += size;
        return 1;
    }
    case J_BBOX: {
        if (!mine) break;
        struct anchor a = anchor_at(ax, ay);
        struct page *pg = &doc.page[j->page];
        if (rep->status == ECANCELED) { pg->bounds = 0; break; }
        if (rep->status) {
            pg->bounds = 0; pg->bbox_failed = j->req.zoom;
            /* TRANSLATORS: %d is the page number; %.200s is the reason from the renderer. */
            toast(1, _("Cannot find the margins of page %d: %.200s"), j->page + 1, rep->text);
            break;
        }
        pg->bounds = 2; pg->bbox = (struct vl_crop){ 0, 0, 1, 1 };
        if (reply_count(rep, sizeof(struct view_rect), size, data) == 1) {
            const struct view_rect *b = data;
            pg->bbox = (struct vl_crop){ b->x0, b->y0, b->x1, b->y1 };
        }
        pix_flush(); relayout_keep(&a, 0); changed();
        break;
    }
    case J_LINKS:
        if (!mine) break;
        free(doc.page[j->page].link);
        doc.page[j->page].link = reply_copy(rep, data, size, sizeof *doc.page[j->page].link, &doc.page[j->page].nlink, WIRE_LINK);
        doc.page[j->page].links = 2;
        break;
    case J_HITS:
        if (!mine || j->tx != find.gen) break;
        if (rep->status == ECANCELED) { doc.page[j->page].hits = 0; break; }
        free(doc.page[j->page].hit);
        doc.page[j->page].hit = reply_copy(rep, data, size, sizeof *doc.page[j->page].hit, &doc.page[j->page].nhit, WIRE_RAW);
        doc.page[j->page].hits = 2; ui.dirty = 1;
        if (find.dir && j->page == find.step_page) find_continue();
        break;
    case J_SELECT: {
        if (!sel.round) break;
        size_t len;
        const char *text = rep->status == 0 ? reply_text(rep, data, size, &len) : NULL;
        struct sel_part *p = realloc(sel.staged, sizeof *p * (size_t)(sel.nstaged + 1));
        if (p) {
            sel.staged = p;
            struct sel_part *part = &p[sel.nstaged++];
            memset(part, 0, sizeof *part);
            part->page = j->page;
            if (text) {
                part->rect = malloc(sizeof *part->rect * (size_t)(rep->count ? rep->count : 1));
                part->text = malloc(len + 1);
                if (part->rect && part->text) {
                    memcpy(part->rect, data, sizeof *part->rect * (size_t)rep->count);
                    memcpy(part->text, text, len);
                    part->text[len] = '\0'; part->len = len; part->nrect = rep->count;
                }
            }
        }
        if (++sel.next <= sel.to) break;
        sel_free(sel.part, sel.npart);
        sel.part = sel.staged; sel.npart = sel.nstaged; sel.staged = NULL; sel.nstaged = sel.round = 0;
        sel.active = ui.dirty = 1;
        if (!sel.pending && sel.final) { sel.final = 0; copy_clip(1, NULL); }
        break;
    }
    case J_OUTLINE:
        free(doc.outline);
        doc.outline = reply_copy(rep, data, size, sizeof *doc.outline, &doc.noutline, WIRE_OUTLINE);
        if (!doc.noutline && ui.tab == TAB_CONTENTS) ui.tab = TAB_THUMBNAILS;
        ui.dirty = 1;
        break;
    case J_META:
        if (!mine) break;
        gal.info_asked = 0; gal.info_page = j->page;
        free(gal.info); gal.info = rep->status == 0 && data && size ? strndup(data, size) : NULL;
        ui.dirty = 1;
        break;
    /* Properties list fonts last; embedded-file rows retain names and indices. */
    case J_INFO:
    case J_EMBEDDED: {
        int kind = j->kind == J_INFO ? L_INFO : L_EMBEDDED;
        if (rep->status) { toast(1, kind == L_INFO ? _("No properties: %.200s") : _("No embedded files: %.200s"), rep->text); break; }
        if (kind == L_EMBEDDED && (!data || !size)) { toast(0, "%s", _("This document has no embedded files.")); break; }
        if (size > (size_t)LIST_ROWS_MAX * VIEW_TEXT) { toast(1, "%s", _("The document list is too large.")); break; }
        list_close();
        /* The mapped renderer reply is sealed; only mutate this bounded copy. */
        char *text = data && size ? strndup(data, size) : NULL;
        if (data && size && !text) { toast(1, "%s", _("Out of memory.")); break; }
        int capacity = 0, fonts = 0, nf;
        char *cursor = text, *fields[3];
        while ((nf = base_tsv_next(&cursor, fields, 3)) > 0 && list.rows.count < LIST_ROWS_MAX) {
            if (nf < 2) continue;
            char shown[1200];
            const char *name = NULL, *labels[] = { shown, NULL, NULL };
            int index = -1;
            if (kind == L_EMBEDDED) {
                /* TRANSLATORS: the first %s is the embedded file's name; the second is its size in bytes. */
                snprintf(shown, sizeof shown, _("%s   (%s bytes)"), fields[1], nf > 2 ? fields[2] : "?");
                char *end;
                long parsed = strtol(fields[0], &end, 10);
                if (end == fields[0] || *end || parsed < 0 || parsed > INT_MAX) continue;
                index = (int)parsed; name = fields[1];
            } else if (!strcmp(fields[0], "Font")) {
                if (!fonts++) { labels[0] = ""; labels[1] = _("Fonts"); labels[2] = shown; }
                snprintf(shown, sizeof shown, "  %s", fields[1]);
            } else {
                const char *l = base_label_lookup(info_labels, sizeof info_labels / sizeof *info_labels, fields[0], NULL);
                snprintf(shown, sizeof shown, "%s: %s", l ? _(l) : fields[0], fields[1]);
            }
            for (int k = 0; k < 3 && labels[k] && list.rows.count < LIST_ROWS_MAX; k++) {
                if (list.rows.count == capacity) {
                    int cap = capacity ? capacity * 2 : 32;
                    struct document_row *rows = realloc(list.row, (size_t)cap * sizeof *rows);
                    if (!rows) { toast(1, "%s", _("Out of memory.")); goto list_ready; }
                    list.row = rows; capacity = cap;
                }
                size_t n = strlen(labels[k]) + 1, extra = name ? strlen(name) + 1 : 0;
                char *label = malloc(n + extra);
                if (!label) { toast(1, "%s", _("Out of memory.")); goto list_ready; }
                memcpy(label, labels[k], n);
                if (extra) memcpy(label + n, name, extra);
                list.row[list.rows.count++] = (struct document_row){ label, extra ? label + n : NULL, index };
            }
        }
    list_ready:
        free(text);
        list.kind = kind; list.rows.hit_base = HIT_LINE;
        if (ptr.drag == D_SCROLL) drag_set(ptr.saved_drag, 0);
        find.in.edit.dragging = prompt.in.edit.dragging = 0;
        cursor_shape(CURSOR_ARROW);
        ui.focus = FOCUS_LIST; ui.dirty = 1;
        break;
    }
    case J_EXPORT:
        if (rep->status != 0) toast(1, _("Cannot export: %.200s"), rep->text);
        else {
            const char *target = j->req.text, *src = data ? data : "";
            size_t len = data ? size : 0, n = 0;
            int switched = base_as_user(1) == 0;
            int fd = switched ? open(target, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644) : -1, ok = fd >= 0;
            char buf[65536];
            for (size_t i = 0; ok && i < len; i++) {
                if (src[i] == '\f' && (i == 0 || src[i - 1] == '\n')) continue;
                buf[n++] = src[i] == '\f' ? '\n' : src[i];
                if (n == sizeof buf) { ok = base_write_all(fd, buf, n, 0) == 0; n = 0; }
            }
            if (ok && n) ok = base_write_all(fd, buf, n, 0) == 0;
            int error = errno;
            if (fd >= 0 && close(fd) < 0 && ok) { ok = 0; error = errno; }
            if (switched) restore_fs_ids();
            /* TRANSLATORS: %.200s is the file name. */
            if (ok) toast(0, _("Exported to %.200s."), basename(target));
            /* TRANSLATORS: %.200s is the file path; %s is the system error message. */
            else toast(1, _("Cannot write %.200s: %s."), target, strerror(error));
        }
        break;
    case J_SAVE:
        /* TRANSLATORS: the first %.200s is the file name; the second is the reason from the renderer. */
        if (rep->status != 0) toast(1, _("Cannot save %.200s: %.200s"), basename(j->req.text), rep->text);
        /* TRANSLATORS: %.200s is the file name. */
        else toast(0, _("Saved %.200s."), basename(j->req.text));
        break;
    case J_LAYOUT:
        font.busy = 0;
        if (rep->status != 0 || rep->pages < 1) {
            /* TRANSLATORS: %.200s is the reason from the renderer. */
            toast(1, _("Cannot lay the document out again: %.200s"), rep->text);
            break;
        }
        doc.em = (float)font.em; doc.lw = font.lw; doc.lh = font.lh;
        free(doc.outline); doc.outline = NULL; doc.noutline = 0;
        sel_clear();
        {
            int resume_find = find.bar && find.in.text[0] && (find.active[0] || find.typed);
            char text[sizeof find.in.text];
            snprintf(text, sizeof text, "%s", find.in.text);
            find_reset();
            snprintf(find.in.text, sizeof find.in.text, "%s", text);
            if (resume_find) find.typed = base_monotonic();
        }
        pix_flush();
        for (int i = 0; doc.bookmark && i < doc.pages; i++) {
            if (doc.bookmark[i]) {
                struct bpend *b = realloc(doc.bpend, sizeof *b * (size_t)(doc.nbpend + 1));
                if (b) { doc.bpend = b; doc.bpend[doc.nbpend++] = (struct bpend){ doc.bookmark[i], doc.bmark[i], i }; }
                else { free(doc.bookmark[i]); free(doc.bmark[i]); }
            }
            doc.bookmark[i] = doc.bmark[i] = NULL;
        }
        if (reset_pages(rep->pages) < 0) {
            toast(1, P_("No memory for %d page.", "No memory for %d pages.", (unsigned long)rep->pages), rep->pages);
            close_document();
            break;
        }
        doc.gen++;
        if (doc.flags & VIEW_HAS_OUTLINE) { struct job o = job_at(J_OUTLINE, VIEW_OUTLINE, -1); push_job(&o, 0); }
        bookmarks_place(); layout();
        font.page = base_clamp(rep->page, 0, doc.pages - 1); font.tries = 0;
        pos_go(pos_point(font.page, 0, -1));
        hist.n = 1; hist.i = 0; hist.at[0] = pos_now();
        if (font.needle[0]) { struct job next = job_at(J_REFIND, VIEW_SEARCH, font.page); push_job(&next, 0); }
        reflow(0); changed();
        break;
    case J_RESOLVE:
        if (rep->status == 0 && rep->page >= 0 && rep->page < doc.pages) go(pos_point(rep->page, rep->x, rep->y));
        /* TRANSLATORS: %.200s is the link URI. */
        else toast(1, _("Cannot follow the link %.200s."), j->req.text);
        break;
    case J_TOPTEXT: {
        size_t len, n = 0;
        const char *t = rep->status == 0 ? reply_text(rep, data, size, &len) : NULL;
        for (size_t i = 0, wcount = 0, space = 1; t && i < len && n + 1 < sizeof font.needle && wcount < 6; i++) {
            unsigned char c = (unsigned char)t[i];
            if (c <= ' ') { if (!space && n && ++wcount < 6) font.needle[n++] = ' '; space = 1; }
            else { font.needle[n++] = (char)c; space = 0; }
        }
        while (n > 0 && font.needle[n - 1] == ' ') n--;
        /* Not cut in the middle of a UTF-8 character. */
        while (n > 0 && ((unsigned char)font.needle[n - 1] & 0xC0) == 0x80) n--;
        if (n > 0 && (unsigned char)font.needle[n - 1] >= 0xC0) n--;
        font.needle[n] = '\0';
        struct job lj = job_at(J_LAYOUT, VIEW_LAYOUT, font.page);
        lj.req.ax = font.lw; lj.req.ay = font.lh; lj.req.bx = (float)font.em;
        if (push_job(&lj, 0) < 0) font.busy = 0;
        break;
    }
    case J_REFIND:
        if (rep->status == 0 && reply_count(rep, sizeof(struct view_rect), size, data) > 0) {
            const struct view_rect *r = data;
            struct pos p = pos_point(j->page, 0, fmin(r->y0, r->y1));
            p.nx = pos_now().nx;
            pos_go(p); hist.at[hist.i] = pos_now(); changed();
        } else if (++font.tries < 3 && j->page + 1 < doc.pages) {
            struct job next = job_at(J_REFIND, VIEW_SEARCH, j->page + 1); push_job(&next, 0);
        }
        break;
    case J_WORDS: {
        if (!words.pending) break;
        size_t len = 0;
        const char *t = rep->status == 0 ? reply_text(rep, data, size, &len) : NULL;
        const struct view_rect *r = data;
        for (int k = 0; t && k < rep->count; k++) {
            size_t n = strnlen(t, len);
            if (n == len) break;
            if (words.n == words.size) {
                struct word *w = realloc(words.w, sizeof *w * (size_t)(words.size + 64));
                if (!w) break;
                words.w = w; words.size += 64;
            }
            words.w[words.n++] = (struct word){ j->page, r[k].hit, r[k].x0, r[k].y0, r[k].x1, r[k].y1, strndup(t, n) };
            t += n + 1; len -= n + 1;
        }
        if (!--words.pending) { if (words.purpose == 1) area_menu(); else table_ready(); }
        break;
    }
    case J_MARK:
        if (mine && rep->status == 0 && doc.bookmark[j->page] && !doc.bmark[j->page]) {
            doc.bmark[j->page] = strdup(rep->text); changed();
        }
        break;
    case J_FIND_MARK:
        if (j->tx >= 0 && j->tx < doc.nbpend) {
            struct bpend *b = &doc.bpend[j->tx];
            int p = rep->status == 0 ? rep->page : b->page;
            if (b->title && p >= 0 && p < doc.pages && !doc.bookmark[p]) {
                doc.bookmark[p] = b->title; doc.bmark[p] = b->mark;
                b->title = b->mark = NULL; ui.dirty = 1;
            }
        }
        break;
    case J_MAGNIFY:
        if (ptr.drag != D_MAG) break;
        if (rep->status == 0 && data && (uint64_t)rep->w * (uint64_t)rep->h * sizeof(uint32_t) <= size) {
            /* Okular's PagePainter fills the rest with the paper (white). */
            for (size_t k = 0; k < (size_t)mag.w * (size_t)mag.h; k++) mag.px_buf[k] = paper_rgb();
            const uint32_t *px = data;
            for (int y = 0; y < rep->h && j->ty + y < mag.h; y++)
                for (int x = 0; x < rep->w && j->tx + x < mag.w; x++)
                    mag.px_buf[(size_t)(j->ty + y) * (size_t)mag.w + (size_t)(j->tx + x)] = px[(size_t)y * (size_t)rep->w + (size_t)x] & 0xFFFFFF;
            mag.done_seq = j->rotate; ui.dirty = 1;
        }
        if (j->rotate != mag.seq) mag_ask();
        break;
    case J_PDF_STATUS:
        if (!doc.open) break;
        if (rep->status) { pdf.attached = 0; break; } /* not a PDF view-render edits */
        pdf.nsig_fields = rep->count > 0 ? rep->count : 0;
        pdf_state(rep);
        break;
    case J_PDF_ANNOTS:
        if (!mine || !doc.open) break;
        if (!rep->status) pdf_state(rep);
        free(doc.page[j->page].annot);
        doc.page[j->page].annot = reply_copy(rep, data, size, sizeof *doc.page[j->page].annot, &doc.page[j->page].nannot, WIRE_ANNOT);
        doc.page[j->page].annots = 2;
        if (pdf.sobject && pdf.spage == j->page && !selected()) select_annot(0, NULL);
        ui.dirty = 1;
        break;
    case J_PDF_FIELDS: {
        if (!mine || !doc.open) break;
        struct page *pg = &doc.page[j->page];
        if (!rep->status) pdf_state(rep);
        free(pg->field); free(pg->option);
        pg->field = NULL; pg->option = NULL; pg->nfield = pg->noption = 0;
        size_t fields = (size_t)reply_count(rep, sizeof *pg->field, size, data) * sizeof *pg->field;
        if (!rep->status && fields && fields / sizeof *pg->field == (size_t)rep->count && rep->w >= 0 &&
            (size_t)rep->w <= (size - fields) / sizeof *pg->option) {
            pg->field = reply_copy(rep, data, size, sizeof *pg->field, &pg->nfield, WIRE_FIELD);
            struct view_reply opt = { .count = rep->w };
            pg->option = rep->w ? reply_copy(&opt, (const char *)data + fields, size - fields, sizeof *pg->option, &pg->noption, WIRE_OPTION) : NULL;
        }
        for (int k = 0; k < pg->nfield; k++) {
            struct view_field *f = &pg->field[k];
            if (f->first_option < 0 || f->options < 0 || f->first_option > pg->noption || f->options > pg->noption - f->first_option)
                f->first_option = f->options = 0;
        }
        pg->fields = 2; ui.dirty = 1;
        break;
    }
    case J_PDF_SIGS:
        if (!doc.open) break;
        free(pdf.sig);
        pdf.sig = reply_copy(rep, data, size, sizeof *pdf.sig, &pdf.nsig, WIRE_SIGNATURE);
        pdf.sigs = 2; ui.dirty = 1;
        break;
    case J_PDF_EDIT: {
        if (!doc.open) break;
        int op = (int)j->req.op;
        if (op == VIEW_PDF_MOVE) pdf.pending = 0;
        if (rep->status) {
            if (op == VIEW_PDF_SET)
                /* TRANSLATORS: %.80s is the rejected value; %.200s is the reason from the renderer. */
                toast(1, _("\"%.80s\" was not accepted, the field keeps its value: %.200s"), j->req.text, rep->text);
            else if (op == VIEW_PDF_CREATE) toast(1, _("Cannot add the annotation: %.200s"), rep->text);
            else if (op == VIEW_PDF_UNDO || op == VIEW_PDF_REDO) toast(0, "%.200s.", rep->text);
            else toast(1, _("Cannot change the annotation: %.200s"), rep->text);
            ui.dirty = 1;
            break;
        }
        pdf_state(rep);
        if (op == VIEW_PDF_DELETE && j->req.object == pdf.sobject && j->req.generation == pdf.sgen) select_annot(0, NULL);
        if (op == VIEW_PDF_CREATE && !pdf.keep) {
            if ((ptr.drag == D_SCROLL ? ptr.saved_drag : ptr.drag) >= D_DRAW) pdf_cancel_drag();
            pdf.tool = T_NONE;
        }
        break;
    }
    case J_PDF_WRITE:
        if (doc.open) { struct view_save result = { .job = *j }; save_step(&result, SAVE_REPLY, rep); }
        break;
    }
    return 0;
}


/* Drawing. Highlights over a page: the search's (the current match more
 * strongly, in Okular's find colour) and the selection. */
struct overlay {
    int x0, y0, x1, y1, alpha;
    uint32_t rgb;
};
static struct overlay *ovl;
static int novl, ovl_size;

/* Thickness is outside the box when positive, inside it when negative. */
static void paint_box(struct pixel_rect r, int thickness, uint32_t rgb, int alpha)
{
    int t = abs(thickness), x0 = r.x0, y0 = r.y0, x1 = r.x1, y1 = r.y1;
    if (thickness < 0) { x0 += t; y0 += t; x1 -= t; y1 -= t; }
    const struct pixel_rect edge[] = {
        { x0 - t, y0 - t, x1 + t, y0 }, { x0 - t, y1, x1 + t, y1 + t },
        { x0 - t, y0, x0, y1 }, { x1, y0, x1 + t, y1 },
    };
    for (int k = 0; k < (t ? 4 : 1); k++) {
        struct pixel_rect b = t ? edge[k] : r;
        if (b.x1 <= b.x0 || b.y1 <= b.y0) continue;
        if (!alpha) screen_fill_px(b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0, rgb);
        else {
            if (novl == ovl_size) {
                struct overlay *o = realloc(ovl, sizeof *o * (size_t)(ovl_size + 64));
                if (!o) return;
                ovl = o;
                ovl_size += 64;
            }
            ovl[novl++] = (struct overlay){ b.x0, b.y0, b.x1, b.y1, alpha, rgb };
        }
    }
}

/* Okular's Change Colors (gui/pagepainter.cpp: recolor, blackWhite,
 * invertLightness, invertLuma, invertLumaPixel, hueShiftPositive and
 * Negative), applied to the drawn page before its highlights. */
static uint32_t recolor(uint32_t p)
{
    int r = p >> 16 & 0xFF, g = p >> 8 & 0xFF, b = p & 0xFF;
    switch (settings.render_mode) {
    case CM_INVERTED: return ~p & 0xFFFFFF;
    case CM_RECOLOR: {
        uint32_t fg = settings.recolor_fg, bg = settings.recolor_bg;
        int l = (r * 11 + g * 16 + b * 5) / 32, out = 0; /* Qt's qGray */
        for (int sh = 16; sh >= 0; sh -= 8) {
            float slope = (float)((bg >> sh & 0xFF) - (fg >> sh & 0xFF)) / 255;
            int value = (int)(slope * l + (float)(fg >> sh & 0xFF));
            out |= base_clamp(value, 0, 255) << sh;
        }
        return (uint32_t)out;
    }
    case CM_BLACK_WHITE: {
        int val = (r * 11 + g * 16 + b * 5) / 32, con = settings.bw_contrast, thr = 255 - settings.bw_threshold;
        if (val > thr) val = 128 + (127 * (val - thr)) / (255 - thr);
        else if (val < thr) val = (128 * val) / thr;
        if (con > 2) val = base_clamp(thr + (val - thr) * con / 2, 0, 255);
        return (uint32_t)val * 0x010101;
    }
    case CM_INVERT_LIGHTNESS: {
        int m = r < g ? (r < b ? r : b) : (g < b ? g : b);
        r -= m;
        g -= m;
        b -= m;
        int c = r > g ? (r > b ? r : b) : (g > b ? g : b), m_ = 255 - c - m;
        return (uint32_t)(r + m_) << 16 | (uint32_t)(g + m_) << 8 | (uint32_t)(b + m_);
    }
    case CM_INVERT_LUMA:
    case CM_INVERT_LUMA_SYMMETRIC: {
        int sym = settings.render_mode == CM_INVERT_LUMA_SYMMETRIC, R = r, G = g, B = b;
        float Y_R = sym ? 0.3333f : 0.2126f, Y_G = sym ? 0.3334f : 0.7152f, Y_B = sym ? 0.3333f : 0.0722f;
        if (R == G && G == B) return (uint32_t)(255 - R) << 16 | (uint32_t)(255 - G) << 8 | (uint32_t)(255 - B);
        float Y = R * Y_R + G * Y_G + B * Y_B, Y_inv = 255 - Y;
        int m = R < G ? (R < B ? R : B) : (G < B ? G : B);
        R -= m;
        G -= m;
        B -= m;
        float Y_full_C;
        if (R >= B && B >= G) Y_full_C = 255 * Y_R + 255 * Y_B * B / R;
        else if (R >= G && G >= B) Y_full_C = 255 * Y_R + 255 * Y_G * G / R;
        else if (G >= R && R >= B) Y_full_C = 255 * Y_G + 255 * Y_R * R / G;
        else if (G >= B && B >= R) Y_full_C = 255 * Y_G + 255 * Y_B * B / G;
        else if (B >= G && G >= R) Y_full_C = 255 * Y_B + 255 * Y_G * G / B;
        else Y_full_C = 255 * Y_B + 255 * Y_R * R / B;
        float C_max = Y >= Y_full_C ? Y_inv / (255 - Y_full_C) : Y / Y_full_C;
        float C_inv_max = Y_inv >= Y_full_C ? Y / (255 - Y_full_C) : Y_inv / Y_full_C;
        float C_scale = C_inv_max / C_max, R_ = R * C_scale, G_ = G * C_scale, B_ = B * C_scale;
        float m_inv = Y_inv - (Y_R * R_ + Y_G * G_ + Y_B * B_);
        r = base_clamp((int)(R_ + m_inv + 0.5f), 0, 255);
        g = base_clamp((int)(G_ + m_inv + 0.5f), 0, 255);
        b = base_clamp((int)(B_ + m_inv + 0.5f), 0, 255);
        return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
    }
    case CM_HUE_POSITIVE: return (uint32_t)b << 16 | (uint32_t)r << 8 | (uint32_t)g;
    case CM_HUE_NEGATIVE: return (uint32_t)g << 16 | (uint32_t)b << 8 | (uint32_t)r;
    }
    return p; /* CM_PAPER: drawn on the paper by view-render */
}

/* The colours are changed (but the magnifier's, PagePainter flags 0). */
static int finish_plain;


/* Return a cached recolored buffer for slot c under the current color_gen,
 * computing it once per (slot, color_gen). Drawing never evicts: the copy is
 * counted in cache_used_bytes and the next pix_room() drops copies that are
 * no longer shown. Falls back to NULL on OOM. */
/* The paper a page is drawn on: Change Paper Color's, else white. */
static uint32_t paper_rgb(void)
{
    return settings.invert && settings.render_mode == CM_PAPER ? settings.paper : PAPER;
}

/* The pictures being kept of what is drawn (Area Selection's image). */
static struct {
    int on, x0, y0, w, h;
    uint32_t *px;
} capture;

/* The scratch picture (w by h, for screen pixel x0, y0): colours changed
 * when asked, the highlights over it, onto the screen. */
static void finish(int x0, int y0, int w, int h)
{
    size_t n = (size_t)w * (size_t)h;
    if ((settings.invert && settings.render_mode != CM_PAPER) && !finish_plain) {
        for (size_t k = 0; k < n; k++) scratch[k] = recolor(scratch[k] & 0xFFFFFF);
    }
    for (int k = 0; k < novl; k++) {
        const struct overlay *o = &ovl[k];
        int ox0 = o->x0 > x0 ? o->x0 : x0, oy0 = o->y0 > y0 ? o->y0 : y0;
        int ox1 = o->x1 < x0 + w ? o->x1 : x0 + w, oy1 = o->y1 < y0 + h ? o->y1 : y0 + h;
        for (int y = oy0; y < oy1; y++) {
            uint32_t *row = scratch + (size_t)(y - y0) * (size_t)w;
            for (int x = ox0; x < ox1; x++) {
                uint32_t p = row[x - x0], out = 0;
                for (int s = 0; s < 24; s += 8)
                    out |= (((p >> s & 0xFF) * (uint32_t)(256 - o->alpha) + (o->rgb >> s & 0xFF) * (uint32_t)o->alpha) >> 8) << s;
                row[x - x0] = out;
            }
        }
    }
    if (capture.on) {
        for (int y = y0 > capture.y0 ? y0 : capture.y0; y < y0 + h && y < capture.y0 + capture.h; y++)
            for (int x = x0 > capture.x0 ? x0 : capture.x0; x < x0 + w && x < capture.x0 + capture.w; x++)
                capture.px[(size_t)(y - capture.y0) * (size_t)capture.w + (size_t)(x - capture.x0)] =
                    scratch[(size_t)(y - y0) * (size_t)w + (size_t)(x - x0)];
    }
    screen_blit(x0, y0, w, h, scratch, w);
}

/* Clip (cx0, cy0)-(cx1, cy1) to the document area: 0 if nothing is left. */
static int clip_area(int *cx0, int *cy0, int *cx1, int *cy1)
{
    if (*cx0 < ax) *cx0 = ax;
    if (*cy0 < ay) *cy0 = ay;
    if (*cx1 > ax + aw) *cx1 = ax + aw;
    if (*cy1 > ay + ah) *cy1 = ay + ah;
    return *cx0 < *cx1 && *cy0 < *cy1 && scratch;
}

static void put_paper(int cx0, int cy0, int cx1, int cy1)
{
    int w = cx1 - cx0, h = cy1 - cy0;
    if (w <= 0 || h <= 0) return;
    uint32_t paper = paper_rgb();
    if (novl == 0 && !capture.on) {
        uint32_t fill = ((settings.invert && settings.render_mode != CM_PAPER) && !finish_plain) ? recolor(paper & 0xFFFFFF) : paper;
        screen_fill_px(cx0, cy0, w, h, fill);
        return;
    }
    for (size_t k = 0; k < (size_t)w * (size_t)h; k++) scratch[k] = paper;
    finish(cx0, cy0, w, h);
}

/* One raster path: exact pixels when available, otherwise a scaled preview. */
static int put_raster(int slot, int i, int X, int Y, int iw, int ih, struct pixel_rect clip)
{
    struct vl_crop crop = { 0, 0, 1, 1 };
    int x0 = clip.x0, y0 = clip.y0, x1 = clip.x1, y1 = clip.y1;
    int exact = slot >= 0;
    if (exact) {
        cache[slot].used = ++ticks;
        x0 = x0 > X ? x0 : X; y0 = y0 > Y ? y0 : Y;
        if (X + cache[slot].w < x1) x1 = X + cache[slot].w;
        if (Y + cache[slot].h < y1) y1 = Y + cache[slot].h;
        if (x0 >= x1 || y0 >= y1) return 1;
    } else {
        for (int k = 0; k < ncache; k++) {
            const struct pix *c = &cache[k];
            if (!c->used || c->page != i || c->rotate != v.rotate || c->tx >= 0) continue;
            if (slot < 0 || c->kind < cache[slot].kind || (c->kind == cache[slot].kind && c->w > cache[slot].w)) slot = k;
        }
        if (slot < 0 || x0 >= x1 || y0 >= y1) return 0;
        /* Don't stretch a cropped cache entry into the uncropped sidebar. */
        if (X < ax && cache[slot].kind == 0 && (doc.crop[i].x0 != 0 || doc.crop[i].y0 != 0 ||
            doc.crop[i].x1 != 1 || doc.crop[i].y1 != 1)) return 0;
        if (X >= ax && cache[slot].kind == 1) crop = doc.crop[i];
    }
    const struct pix *c = &cache[slot];
    const uint32_t *src = c->px;
    int plain = finish_plain, w = x1 - x0, h = y1 - y0;
    if (!plain && (settings.invert && settings.render_mode != CM_PAPER)) {
        struct pix *p = &cache[slot];
        struct color_sig now = { 1, settings.invert, settings.render_mode, settings.bw_threshold, settings.bw_contrast,
                                 settings.recolor_fg, settings.recolor_bg };
        if (memcmp(&now, &color_sig, sizeof now)) { color_gen++; color_sig = now; }
        size_t n = (size_t)p->w * (size_t)p->h;
        if (!p->recol_px && (p->recol_px = malloc(n * sizeof *p->recol_px))) {
            p->recol_size = n * sizeof *p->recol_px;
            cache_used_bytes += p->recol_size;
        }
        if (p->recol_px) {
            if (p->recol_gen != color_gen) {
                for (size_t k = 0; k < n; k++) p->recol_px[k] = recolor(src[k] & 0xFFFFFF);
                p->recol_gen = color_gen;
            }
            src = p->recol_px;
            finish_plain = 1;
        }
    }
    if (exact && (!(settings.invert && settings.render_mode != CM_PAPER) || finish_plain) && !novl && !capture.on) {
        screen_blit(x0, y0, w, h, src + (size_t)(y0 - Y) * (size_t)c->w + (size_t)(x0 - X), c->w);
    } else {
        int lut = !exact && w <= scaled_sx_cap;
        if (!exact && !lut) {
            int *p = realloc(scaled_sx_lut, sizeof *p * (size_t)w);
            if (p) { scaled_sx_lut = p; scaled_sx_cap = w; lut = 1; }
        }
        double w_scale = iw > 0 ? iw : 1, h_scale = ih > 0 ? ih : 1;
        if (lut) {
            for (int x = 0; x < w; x++)
                scaled_sx_lut[x] = base_clamp((int)((crop.x0 + (x0 + x - X) / w_scale * (crop.x1 - crop.x0)) * c->w), 0, c->w - 1);
        }
        for (int r = 0; r < h; r++) {
            int sy = exact ? y0 - Y + r : base_clamp((int)((crop.y0 + (y0 + r - Y) / h_scale * (crop.y1 - crop.y0)) * c->h), 0, c->h - 1);
            const uint32_t *row = src + (size_t)sy * (size_t)c->w;
            uint32_t *dst = scratch + (size_t)r * (size_t)w;
            if (exact) memcpy(dst, row + (x0 - X), sizeof *dst * (size_t)w);
            else for (int x = 0; x < w; x++) {
                int sx = lut ? scaled_sx_lut[x] : base_clamp((int)((crop.x0 + (x0 + x - X) / w_scale * (crop.x1 - crop.x0)) * c->w), 0, c->w - 1);
                dst[x] = row[sx];
            }
        }
        finish(x0, y0, w, h);
    }
    finish_plain = plain;
    return 1;
}

static void preview_draw(const struct preview *p, struct vl_item it, int page, struct pixel_rect clip)
{
    int x0 = it.x > clip.x0 ? it.x : clip.x0, y0 = it.y > clip.y0 ? it.y : clip.y0;
    int x1 = it.x + it.w < clip.x1 ? it.x + it.w : clip.x1;
    int y1 = it.y + it.h < clip.y1 ? it.y + it.h : clip.y1;
    if (x1 <= x0 || y1 <= y0) return;
    if (doc.page[page].failed) {
        if (p->error_fill) screen_fill_px(x0, y0, x1 - x0, y1 - y0, ERROR);
        else put_paper(x0, y0, x1, y1);
        return;
    }
    int c = pix_find(p->cache, page, v.rotate, (float)it.zoom, -1, -1);
    struct pixel_rect bounds = c >= 0 && p->kind == J_SLIDE ? clip : (struct pixel_rect){ x0, y0, x1, y1 };
    if (!put_raster(c, page, it.x, it.y, it.w, it.h, bounds)) put_paper(x0, y0, x1, y1);
}

static void pdf_overlays(int page);

/* s cut to cells (base's ui_fit: wide characters two, an ellipsis where it
 * is cut), control characters made spaces. */
static void fit(char *out, size_t size, const char *s, int cells)
{
    ui_fit(out, size, s, cells, 0); /* base's: whole characters, an ellipsis where it is cut */
    for (char *c = out; *c; c++) {
        if ((unsigned char)*c < ' ') *c = ' '; /* titles and names from documents */
    }
}


/* The first row shown of a sidebar list of n rows for selected row sel in sight, from first. */
/* A tab's label at (col, row), on the accent when on, clickable as hit. */
static int tab_label(int col, int row, const char *text, int on, int hit)
{
    int w = ui_cells(text);
    screen_text(col, row, text, on ? ON_ACCENT : FG, on ? ACCENT : BG);
    ui_hit(col, row, w, 1, hit);
    return col + w + 1;
}

static void bookmark_remove(int page)
{
    if (page < 0 || page >= doc.pages || !doc.bookmark || !doc.bookmark[page]) return;
    free(doc.bookmark[page]);
    free(doc.bmark[page]);
    doc.bookmark[page] = doc.bmark[page] = NULL;
    changed();
}

/* Sidebar input and painting share the same selection, viewport and hit table. */
enum side_event { SIDE_DRAW, SIDE_KEY, SIDE_WHEEL, SIDE_CLICK };
static void sidebar_event(enum side_event event, int a, int mods);


#define HIT_PROMPT_INPUT 1351

enum input_owner { INPUT_DOC, INPUT_PRESENTATION, INPUT_CONFIRM, INPUT_PROMPT, INPUT_FIND, INPUT_LIST, INPUT_SIDEBAR };

static enum input_owner input_owner(void)
{
    switch (prompt.kind) {
    case P_OVERWRITE: case P_PDF_UNSAVED: case P_PDF_CONSENT: return INPUT_CONFIRM;
    case P_NONE: break;
    default: return INPUT_PROMPT;
    }
    if (pres.on && doc.open) return INPUT_PRESENTATION;
    if (list.kind) return INPUT_LIST;
    if (find.bar && ui.focus == FOCUS_FIND) return INPUT_FIND;
    return ui.focus == FOCUS_SIDEBAR ? INPUT_SIDEBAR : INPUT_DOC;
}

static void draw_bottom(void)
{
    int row = nrows - 1;
    screen_fill_px(0, top + row * ch, W, H - (top + row * ch), BG);
    screen_fill(0, row, ncols, 1, BG);
    char counter[32] = "";
    struct ui_edit *edit;
    int col, width, focused;
    uint32_t fg = FG, bg = FIELD;
    if (prompt.kind) {
        char question[700];
        int pdf_text = prompt.kind == P_PDF_TEXT;
        int typed = input_owner() == INPUT_PROMPT;
        int room = pdf_text ? ncols / 3 : ncols * 2 / 3;
        fit(question, pdf_text ? 200 : sizeof question, prompt.question, typed ? (room > 8 ? room : 8) : ncols - 2);
        screen_text(1, row, question, LINK, BG);
        if (!typed) return;
        if (pdf_text && prompt_edit.max_chars)
            snprintf(counter, sizeof counter, "%d/%d", utf8_count(prompt.in.text), (int)prompt_edit.max_chars);
        col = 2 + ui_cells(question);
        width = ncols - col - (pdf_text ? (int)strlen(counter) + 2 : 1);
        if (width < 4) width = 4;
        edit = &prompt.in.edit;
        focused = ui.focus == FOCUS_PROMPT;
    } else {
        col = ui_button(1, row, "x", HIT_FIND + 2);
        const char *label = _("Find:");
        screen_text(col, row, label, FG, BG);
        col += ui_cells(label) + 1;
        width = base_clamp(ncols / 3, 1, ncols - col - 1 > 0 ? ncols - col - 1 : 1);
        edit = &find.in.edit;
        focused = ui.focus == FOCUS_FIND;
        if (find.failed) { fg = ERROR; bg = theme_rgb(THEME_SURFACE, 0x402020); }
    }
    ui_edit_draw(edit, (struct ui_rect){ col, row, width, 1 }, fg, bg, focused ? ON_ACCENT : fg, focused ? ACCENT : bg);
    ui_hit(col, row, width, 1, prompt.kind ? HIT_PROMPT_INPUT : HIT_FIND_INPUT);
    col += width + 1;
    if (prompt.kind) {
        if (counter[0]) screen_text(col, row, counter, DIM, BG);
        return;
    }
    col = ui_button(col, row, _("Next"), HIT_FIND + 0);
    col = ui_button(col, row, _("Previous"), HIT_FIND + 1);
    if (find.dir) screen_text(col + 1, row, _("Searching..."), DIM, BG);
    else if (find.failed) screen_text(col + 1, row, _("No matches found"), ERROR, BG);
}

static void draw_list_row(int i, struct ui_rect r, int selected, void *arg)
{
    (void)arg;
    char text[1200];
    fit(text, sizeof text, list.row[i].label, r.cols - 1);
    uint32_t bg = selected ? ACCENT : BG;
    screen_fill(r.col, r.row, r.cols, r.rows, bg);
    screen_text(r.col + 1, r.row, text, selected ? ON_ACCENT : FG, bg);
}

static int bottom_edit(enum input_owner owner, const struct ui_input *in, const char *commit)
{
    struct line *l = owner == INPUT_FIND ? &find.in : &prompt.in;
    char before[sizeof find.active];
    if (owner == INPUT_FIND) base_copy_z(before, sizeof before, l->text);
    if (commit) ui_edit_replace(&l->edit, commit); /* committed IME text uses the same limits */
    int used = in && ui_edit_step(&l->edit, in);
    if (owner == INPUT_FIND && strcmp(before, l->text)) {
        find.failed = 0;
        find.typed = base_monotonic();
    }
    if (used || commit) ui.dirty = 1;
    return used;
}


struct scroll_model {
    int pos, max, cell, slot, row;
    struct vl_grid grid;
};

static struct scroll_model scroll_model(void)
{
    struct scroll_model m = {0};
    if (pres.on || scroll_w <= 0 || ah <= 0) return m;
    if (gal.on) {
        if (!doc.open && !gal.folder) return m;
        struct gallery_layout g = gallery_layout();
        m.cell = g.h;
        m.max = g.max;
        m.pos = base_clamp(gal.top, 0, m.max);
    } else if (doc.open) {
        m.slot = doc.full_h > ah ? doc.full_h : ah;
        m.pos = base_clamp(v.sy, 0, m.slot - ah);
        m.max = m.slot - ah;
        if (settings.paged) {
            m.grid = vl_grid(params(), doc.pages);
            m.row = vl_page_row(m.grid, base_clamp(v.current, 0, doc.pages - 1));
            int64_t total = (int64_t)m.grid.rows * m.slot, pos = (int64_t)m.row * m.slot + m.pos;
            m.max = (total > INT_MAX ? INT_MAX : (int)total) - ah;
            m.pos = pos > m.max ? m.max : (int)pos;
        }
    }
    return m;
}

static struct ui_scrollbar_geom sb_geom(struct scroll_model m)
{
    if (pres.on || scroll_w <= 0 || ah <= 0 || (!doc.open && !(gal.on && gal.folder)))
        return (struct ui_scrollbar_geom){0};
    int min_t = (int)lround(28 * scale);
    return ui_scrollbar_layout(ay, ah, ah, ah + m.max, m.pos, min_t < 16 ? 16 : min_t);
}

static void sb_apply(struct scroll_model m, int pos)
{
    pos = base_clamp(pos, 0, m.max);
    if (m.cell) {
        int snapped = (pos + m.cell / 2) / m.cell * m.cell;
        if (gal.top == snapped) return;
        gal.top = snapped;
        gal_place(0);
        check_stale();
        ui.dirty = 1;
    } else if (doc.open) {
        int relayout = 0;
        if (m.grid.rows) {
            int row = m.slot > ah ? base_clamp(pos / m.slot, 0, m.grid.rows - 1) :
                m.max ? (int)(((int64_t)pos * (m.grid.rows - 1) + m.max / 2) / m.max) : 0;
            int page = vl_row_page(m.grid, row, doc.pages);
            pos = m.slot == ah ? 0 : pos - row * m.slot;
            if ((relayout = row != m.row || doc.item[page].hidden)) {
                v.current = page;
                layout();
            }
        }
        int sy = base_clamp(pos, 0, doc.full_h > ah ? doc.full_h - ah : 0);
        if (relayout || v.sy != sy) {
            v.sy = sy;
            clamp_scroll();
            ui.follow_thumbs = 1;
            changed();
        }
    }
}

enum { MENUS = 6 };
static const char *menu_labels[MENUS];
static int zoom_percent(void)
{
    return doc.open ? (int)lround(doc.item[current_page()].zoom / z100 * 100) : (int)lround(v.zoom * 100);
}

#define HIT_PRES 1500         /* + 0 previous, 1 the page, 2 next, 3 play, 4 exit */
static void mag_place(int *x, int *y);
static void pdf_draw(void);
static void draw(void)
{
    ui.dirty = 0; frame_start = ++ticks; ui_hits_clear();
    if (pres.on && doc.open) {
        screen_fill_px(0, 0, W, H, 0); /* SlidesBackgroundColor: black */
        if (!pres.black) {
            struct preview p = preview_spec(J_SLIDE, 1);
            novl = 0;
            preview_draw(&p, preview_size(&p, pres.page), pres.page, (struct pixel_rect){ 0, 0, W, H });
            /* generateOverlay: a ring of the pages, those up to this one lit, and its number. */
            int side = W / 16, x0 = W - side - 4, y0 = screen_window_top() + 4;
            if (base_monotonic() < pres.overlay_until && side >= 8) {
                double r = side / 2.0, inner = r / 2;
                for (int y = 0; y < side; y++)
                    for (int x = 0; x < side; x++) {
                        double dx = x + .5 - r, dy = y + .5 - r, d = sqrt(dx * dx + dy * dy);
                        uint32_t c = 0;
                        if (d <= r - 1 && d > inner) {
                            double a = atan2(dx, -dy) / (2 * M_PI); /* clockwise from the top */
                            if (a < 0) a += 1;
                            c = a < (pres.page + 1) / (double)doc.pages ? SELECTED : theme_rgb(THEME_INACTIVE, 0x404850);
                        }
                        scratch[(size_t)y * (size_t)side + (size_t)x] = c;
                    }
                screen_blit(x0, y0, side, side, scratch, side);
                char num[16];
                snprintf(num, sizeof num, "%d", pres.page + 1);
                int row = (y0 + side / 2 - top) / ch;
                if (row >= 0 && row < nrows) screen_text((x0 + side / 2) / cw - (int)strlen(num) / 2, row, num, FG, 0);
            }
            if (pres.bar) {
                char page[32], total[48];
                int y_top = screen_window_top(), row = y_top ? 1 : 0;
                screen_fill_px(0, y_top, W, y_top ? ch : top + ch, BG);
                int col = ui_button(0, row, _("Previous Page"), HIT_PRES + 0);
                snprintf(page, sizeof page, " %d ", pres.page + 1);
                col = tab_label(col, row, page, 1, HIT_PRES + 1) - 1;
                /* TRANSLATORS: follows the current page number in the presentation bar; %d is the total page count. */
                total[0] = ' '; snprintf(total + 1, sizeof total - 1, _("of %d"), doc.pages);
                screen_text(col, row, total, FG, BG);
                col = ui_button(col + ui_cells(total) + 1, row, _("Next Page"), HIT_PRES + 2);
                ui_button(col + 1, row, pres.playing ? _("Pause") : _("Play"), HIT_PRES + 3);
                const char *exit_ = _("Exit Presentation Mode");
                ui_button(ncols - ui_cells(exit_) - 3, row, exit_, HIT_PRES + 4);
            }
        }
        if (prompt.kind) draw_bottom();
        if (ui.toast[0] && base_monotonic() < ui.toast_until) screen_text(1, nrows - 2, ui.toast, FG, TOAST);
        screen_flush();
        return;
    }
    if (gal.on && (doc.open || gal.folder)) {
        screen_fill_px(ax, ay, aw, ah, DESK);
        struct gallery_layout g = gal_place(0);
        int cell_w = g.w, cell_h = g.h, bw = g.box_w, bh = g.box_h;
        novl = 0;
        int row0 = (ay - top) / ch, row1 = (ay + ah - top) / ch;
        struct preview p = preview_spec(J_GRID, 0);
        for (int k = g.first; k < g.last; k++) {
            int X = ax + k % g.cols * cell_w, Y = ay + k / g.cols * cell_h - gal.top;
            int on = k == gal.sel, cy0 = Y > ay ? Y : ay, cy1 = Y + cell_h < ay + ah ? Y + cell_h : ay + ah;
            if (on && cy1 > cy0) screen_fill_px(X, cy0, cell_w, cy1 - cy0, SELECTED); /* Breeze's selection */
            int bx = X + (cell_w - bw) / 2, by = Y + col_margin;
            const char *name = NULL;
            if (k < gal.nitem) {
                int archive = gal.item[k].archive, s = (bw < bh ? bw : bh) * 3 / 4;
                int ix = bx + (bw - s) / 2, iy = by + (bh - s) / 2, icx0 = ix, icy0 = iy, icx1 = ix + s, icy1 = iy + s;
                if (clip_area(&icx0, &icy0, &icx1, &icy1)) {
                    uint32_t rgb = archive ? theme_rgb(THEME_WARNING, 0xC8A050) : theme_rgb(THEME_ACCENT, 0x3DAEE9);
                    for (int r = icy0; r < icy1; r++) {
                        int yy = r - iy, tab = !archive && yy < s / 6;
                        int x0 = tab && ix > icx0 ? ix : icx0, x1 = tab && ix + s * 2 / 5 < icx1 ? ix + s * 2 / 5 : icx1;
                        if (x1 > x0) screen_fill_px(x0, r, x1 - x0, 1, rgb);
                        if (archive && ix + s / 2 - 1 >= icx0 && ix + s / 2 + 1 <= icx1 && (yy / 3) % 2)
                            screen_fill_px(ix + s / 2 - 1, r, 3, 1, DESK); /* its zip */
                    }
                }
                name = gal.item[k].name;
            } else {
                int i = k - gal.nitem;
                name = gal.name ? gal.name[i] : NULL;
                if (doc.page[i].known && scratch) {
                    struct vl_item it = preview_size(&p, i);
                    it.x = bx + (bw - it.w) / 2; it.y = by + bh - it.h; /* on the box's bottom, as Gwenview's */
                    preview_draw(&p, it, i, (struct pixel_rect){ ax, ay, ax + aw, ay + ah });
                }
            }
            int row = (Y + cell_h - ch - top) / ch;
            if (name && row >= row0 && row < row1) {
                char text[PATH_MAX];
                fit(text, sizeof text, name, cell_w / cw - 1 > 1 ? cell_w / cw - 1 : 1);
                screen_text(X / cw + (cell_w / cw - ui_cells(text)) / 2, row, text, on ? ON_ACCENT : FG, on ? SELECTED : DESK);
            }
        }
        if (!find.bar && !prompt.kind) {
            int row = nrows - 1, images = doc.open && gal.name ? doc.pages : 0;
            char text[128];
            screen_fill_px(0, top + row * ch, W, H - (top + row * ch), BG);
            screen_fill(0, row, ncols, 1, BG);
            /* TRANSLATORS: Gwenview's status bar; %d is the number of images. */
            snprintf(text, sizeof text, P_("%d image", "%d images", (unsigned long)images), images);
            screen_text(1, row, text, FG, BG);
            snprintf(text, sizeof text, "%d x %d", settings.thumbnail_size, settings.thumbnail_size);
            int col = ui_button(ncols - 1 - (3 + 1 + (int)strlen(text) + 1 + 3), row, "-", HIT_GAL_SMALLER);
            screen_text(col, row, text, FG, BG);
            ui_button(col + (int)strlen(text) + 1, row, "+", HIT_GAL_LARGER);
        }
    } else if (doc.open) {
        compute_prio();
        struct pixel_rect cov[64];
        int n = 0;
        if (nvis > 64 || !scratch) goto wipe;
        for (int k = 0; k < nvis; k++) {
            const struct vl_item *it = &doc.item[prio[k]];
            struct pixel_rect r = { ax - v.sx + it->x, ay - v.sy + it->y, ax - v.sx + it->x + it->w, ay - v.sy + it->y + it->h };
            if (!clip_area(&r.x0, &r.y0, &r.x1, &r.y1)) continue;
            if (!whole(prio[k])) goto wipe;
            for (int i = 0; i < n; i++)
                if (r.x0 <= cov[i].x1 && cov[i].x0 <= r.x1 && r.y0 <= cov[i].y1 && cov[i].y0 <= r.y1) goto wipe;
            int i = n++;
            for (; i > 0 && cov[i - 1].x0 > r.x0; i--) cov[i] = cov[i - 1];
            cov[i] = r;
        }
        if (!n) goto wipe;
        for (int y = ay, next; y < ay + ah; y = next) {
            next = ay + ah;
            for (int i = 0; i < n; i++) {
                if (cov[i].y0 > y && cov[i].y0 < next) next = cov[i].y0;
                if (cov[i].y1 > y && cov[i].y1 < next) next = cov[i].y1;
            }
            int y0 = base_clamp(y >= top ? top + (y - top) / ch * ch : y, ay, ay + ah);
            int y1 = base_clamp(next >= top ? top + (next - top + ch - 1) / ch * ch : next, ay, ay + ah);
            for (int i = 0, x = ax; i <= n; i++) {
                if (i < n && (cov[i].y0 > y || cov[i].y1 < next)) continue;
                int edge = i < n ? cov[i].x0 : ax + aw;
                if (edge > x) {
                    int x0 = base_clamp(x / cw * cw, ax, ax + aw), x1 = base_clamp((edge + cw - 1) / cw * cw, ax, ax + aw);
                    if (x0 < x1 && y0 < y1) screen_fill_px(x0, y0, x1 - x0, y1 - y0, DESK);
                }
                if (i < n && cov[i].x1 > x) x = cov[i].x1;
            }
        }
        goto pages;
    wipe:
        screen_fill_px(ax, ay, aw, ah, DESK);
    pages:
        for (int k = 0; k < nvis; k++) {
            int i = prio[k];
            const struct vl_item *it = &doc.item[i];
            const struct page *pg = &doc.page[i];
            int X = ax - v.sx + it->x, Y = ay - v.sy + it->y, cx0 = X, cy0 = Y, cx1 = X + it->w, cy1 = Y + it->h;
            if (!clip_area(&cx0, &cy0, &cx1, &cy1)) continue;
            novl = 0;
            for (int h = 0; find.active[0] && pg->hits == 2 && h < pg->nhit; h++)
                paint_box(screen_box(i, pg->hit[h].x0, pg->hit[h].y0, pg->hit[h].x1, pg->hit[h].y1), 0, FIND_HIT,
                          i == find.cur_page && pg->hit[h].hit == find.cur_hit ? 170 : 90);
            if (ptr.drag == D_TRIM && i == trim.page)
                paint_box(screen_box(i, (float)trim.xa, (float)trim.ya, (float)trim.xb, (float)trim.yb), 0, SELECTED, 90);
            for (int sp = 0; sel.active && sp < sel.npart; sp++)
                for (int r = 0; sel.part[sp].page == i && r < sel.part[sp].nrect; r++)
                    paint_box(screen_box(i, sel.part[sp].rect[r].x0, sel.part[sp].rect[r].y0, sel.part[sp].rect[r].x1, sel.part[sp].rect[r].y1), 0, SELECTED, 110);
            pdf_overlays(i);
            if (pg->failed) {
                novl = 0; put_paper(cx0, cy0, cx1, cy1);
                int col = (cx0 + cw - 1) / cw, row = (cy0 - top + ch - 1) / ch;
                if (row >= 2 && row < nrows && col < ncols) screen_text(col, row, _("This page cannot be shown."), ERROR, PAPER);
                continue;
            }
            float z = (float)it->zoom;
            int tiled = !whole(i);
            int tx0 = tiled ? (cx0 - X) / TILE : -1, ty0 = tiled ? (cy0 - Y) / TILE : -1;
            int tx1 = tiled ? (cx1 - 1 - X) / TILE : -1, ty1 = tiled ? (cy1 - 1 - Y) / TILE : -1;
            for (int ty = ty0; ty <= ty1; ty++) for (int tx = tx0; tx <= tx1; tx++) {
                int x = X + (tiled ? tx * TILE : 0), y = Y + (tiled ? ty * TILE : 0);
                struct pixel_rect clip = { x > cx0 ? x : cx0, y > cy0 ? y : cy0,
                    tiled && x + TILE < cx1 ? x + TILE : cx1, tiled && y + TILE < cy1 ? y + TILE : cy1 };
                int c = pix_find(0, i, v.rotate, z, tx, ty);
                if (c < 0) { if (!put_raster(c, i, X, Y, it->w, it->h, clip)) put_paper(clip.x0, clip.y0, clip.x1, clip.y1); continue; }
                put_raster(c, i, x, y, 0, 0, clip);
                /* Clear rounding slivers outside the raster but inside the laid-out page. */
                int rx = x + cache[c].w, by = y + cache[c].h;
                if (rx < clip.x1) { int from = rx > clip.x0 ? rx : clip.x0; screen_fill_px(from, clip.y0, clip.x1 - from, clip.y1 - clip.y0, DESK); }
                if (by < clip.y1 && rx > clip.x0) {
                    int from = by > clip.y0 ? by : clip.y0, to = rx < clip.x1 ? rx : clip.x1;
                    screen_fill_px(clip.x0, from, to - clip.x0, clip.y1 - from, DESK);
                }
            }
        }
    } else {
        screen_fill_px(ax, ay, aw, ah, DESK);
        char text[400];
        /* TRANSLATORS: %.300s is the file name. */
        if (doc.opening) snprintf(text, sizeof text, _("Opening %.300s ..."), basename(doc.path));
        /* TRANSLATORS: Ctrl+O and Ctrl+Q are key shortcuts; keep them. */
        else snprintf(text, sizeof text, "%s", _("No document.   Ctrl+O: open a file   Ctrl+Q: quit"));
        screen_text(side_cols + 2, 3, text, FG, DESK);
    }
    if (doc.open && !gal.on) {
        if (ptr.drag == D_RECT) {
            int x0 = ax - v.sx + (rsel.x0 < rsel.x1 ? rsel.x0 : rsel.x1), x1 = ax - v.sx + (rsel.x0 < rsel.x1 ? rsel.x1 : rsel.x0);
            int y0 = ay - v.sy + (rsel.y0 < rsel.y1 ? rsel.y0 : rsel.y1), y1 = ay - v.sy + (rsel.y0 < rsel.y1 ? rsel.y1 : rsel.y0);
            if (clip_area(&x0, &y0, &x1, &y1)) paint_box((struct pixel_rect){ x0, y0, x1, y1 }, -1, SELECTED, 0);
        }
        for (int k = 0; table.on && k < table.nparts; k++) {
            const struct vl_item *was = &table.item[k], *now_ = &doc.item[table.part_page[k]];
            if (was->x != now_->x || was->y != now_->y || was->w != now_->w || was->h != now_->h) { table_clear(); break; }
        }
        for (int k = 0; table.on && k < table.nparts; k++) {
            const int *p = table.part[k];
            int x0 = ax - v.sx + p[0], y0 = ay - v.sy + p[1], x1 = ax - v.sx + p[2], y1 = ay - v.sy + p[3];
            if (!clip_area(&x0, &y0, &x1, &y1)) continue;
            paint_box((struct pixel_rect){ x0, y0, x1, y1 }, -1, SELECTED, 0);
            for (int c = 0; c < table.ncols; c++) {
                int X = ax - v.sx + table.x0 + (int)(table.cols[c] * (table.x1 - table.x0) + .5);
                if (X >= x0 && X < x1) screen_fill_px(X, y0, 1, y1 - y0, SELECTED);
            }
            for (int r = 0; r < table.nrows; r++) {
                int Y = ay - v.sy + table.y0 + (int)(table.rows[r] * (table.y1 - table.y0) + .5);
                if (Y >= y0 && Y < y1) screen_fill_px(x0, Y, x1 - x0, 1, SELECTED);
            }
        }
        if (ptr.drag == D_MAG && mag.done_seq >= 0) {
            /* drawTicks: the cross, the border and a tick every 5 page pixels. */
            int x, y, t = (int)lround(10 * scale), ps = MAG_SCALE * 5;
            mag_place(&x, &y);
            screen_blit(x, y, mag.w, mag.h, mag.px_buf, mag.w);
            screen_fill_px(x + mag.w / 2, y, 1, mag.h, 0);
            screen_fill_px(x, y + mag.h / 2, mag.w, 1, 0);
            paint_box((struct pixel_rect){ x, y, x + mag.w, y + mag.h }, -1, 0, 0);
            for (int k = 0; k < mag.w; k += ps) {
                screen_fill_px(x + k, y + 1, 1, t, 0);
                screen_fill_px(x + k, y + mag.h - 1 - t, 1, t, 0);
                if (k < mag.h) { screen_fill_px(x + 1, y + k, t, 1, 0); screen_fill_px(x + mag.w - 1 - t, y + k, t, 1, 0); }
            }
        }
    }
    if (!pres.on && scroll_w > 0) {
        struct ui_scrollbar_geom g = sb_geom(scroll_model());
        int sx = ax + aw;
        if (g.max <= 0) screen_fill_px(sx, ay, scroll_w, ah, DESK);
        else {
            screen_fill_px(sx, ay, scroll_w, ah, BG);
            screen_fill_px(sx, ay, 1, ah, BORDER);
            int pad = (int)lround(2 * scale);
            if (pad < 1) pad = 1;
            int thumb_w = scroll_w - 2 * pad;
            if (thumb_w < 4) { thumb_w = scroll_w - 2 > 1 ? scroll_w - 2 : 1; pad = (scroll_w - thumb_w) / 2; }
            screen_fill_px(sx + pad, g.thumb_start, thumb_w, g.thumb_len, ptr.drag == D_SCROLL ? ACCENT : sb.hover ? FG : DIM);
        }
    }
    if (side_cols) sidebar_event(SIDE_DRAW, 0, 0);
    if (side_px) screen_fill_px(side_px, ay, splitter_px, ah, ptr.drag == D_SPLIT ? ACCENT : DIM);
    {
        char page[64], zoom[16], text[300];
        const char *const labels[MENUS] = { _("File"), _("Edit"), C_("menu", "View"), C_("menu", "Go"), _("Tools"), _("Settings") };
        memcpy(menu_labels, labels, sizeof menu_labels);
        screen_fill(0, 1, ncols, 1, BG);
        int col = gal.on ? 1 : ui_button(0, 1, settings.sidebar ? _("Hide Sidebar") : _("Show Sidebar"), HIT_SIDEBAR);
        for (int m = 0; m < MENUS; m++) {
            int len = ui_cells(menu_labels[m]);
            screen_text(col, 1, menu_labels[m], FG, BG);
            ui_hit(col - 1, 1, len + 2, 1, HIT_MENU + m);
            col += len + 2;
        }
        if (gal_able(0)) {
            for (int k = 0; k < 2; k++) {
                char label[64];
                snprintf(label, sizeof label, " %s ", k ? C_("mode", "View") : _("Browse"));
                col = tab_label(col, 1, label, k ? !gal.on : gal.on, HIT_MODE + k);
            }
        }
        if (gal.on) {
            if (ncols - col - 2 > 4) { fit(text, sizeof text, gal.dir, ncols - col - 2); screen_text(col + 1, 1, text, DIM, BG); }
        } else if (doc.open) {
            char title[300];
            /* TRANSLATORS: %.255s is the document title or file name. */
            snprintf(title, sizeof title, pdf_modified() ? _("%.255s [modified]") : "%.255s", doc.title[0] ? doc.title : basename(doc.path));
            /* TRANSLATORS: the first %d is the current page number; the second is the total page count. */
            snprintf(page, sizeof page, _("Page %d of %d"), current_page() + 1, doc.pages);
            snprintf(zoom, sizeof zoom, "%d%%", zoom_percent());
            int right = ncols - 1 - ui_cells(doc.format);
            screen_text(right, 1, doc.format, DIM, BG);
            right -= 3 + (int)strlen(zoom);
            screen_text(right, 1, zoom, FG, BG); ui_hit(right, 1, (int)strlen(zoom), 1, HIT_ZOOM);
            int page_w = ui_cells(page);
            right -= 3 + page_w;
            screen_text(right, 1, page, FG, BG); ui_hit(right, 1, page_w, 1, HIT_GOTO);
            if (right - col - 3 > 4) { fit(text, sizeof text, title, right - col - 3); screen_text(col + 1, 1, text, DIM, BG); }
        }
    }
    if (!gal.on && tabs.n > 1) {
        int start = (ax + cw - 1) / cw, width = (ncols - start) / tabs.n;
        if (width < 4) width = 4;
        screen_fill(start, 2, ncols - start, 1, BG);
        for (int i = 0; i < tabs.n && start + i * width < ncols; i++) {
            int col = start + i * width, room = width < ncols - col ? width : ncols - col;
            char label[PATH_MAX];
            fit(label, sizeof label, basename(tabs.path[i]), room > 3 ? room - 3 : 1);
            uint32_t bg = i == tabs.current ? ACCENT : BG, fg = i == tabs.current ? ON_ACCENT : FG;
            screen_fill(col, 2, room, 1, bg); screen_text(col, 2, label, fg, bg);
            ui_hit(col, 2, room, 1, HIT_DOCUMENT_TAB + i);
            if (room >= 3) { screen_text(col + room - 2, 2, "x", fg, bg); ui_hit(col + room - 2, 2, 2, 1, HIT_CLOSE_TAB + i); }
        }
    }
    if (!gal.on) pdf_draw();
    if (find.bar || prompt.kind) draw_bottom();
    if (list.kind && !prompt.kind) {
        ui_hits_clear();
        int c0 = side_cols + 2, c1 = ncols - 2, r0 = 3, r1 = nrows - 2 - !!find.bar;
        if (c1 - c0 >= 10 && r1 - r0 >= 4) {
            screen_fill(c0, r0, c1 - c0, r1 - r0 + 1, BG);
            screen_text(c0 + 1, r0, list.kind == L_INFO ? _("Properties") : _("Embedded Files"), LINK, BG);
            list.rows.area = (struct ui_rect){ c0 + 1, r0 + 2, c1 - c0 - 2, r1 - r0 - 3 };
            list.rows.draw = draw_list_row;
            ui_list_draw(&list.rows);
            int col = c0 + 1;
            if (list.kind == L_EMBEDDED) col = ui_button(col, r1, _("Save..."), HIT_LIST + 0);
            ui_button(col, r1, _("Close"), HIT_LIST + 1);
        }
    }
    if (ui.toast[0] && base_monotonic() < ui.toast_until) {
        char text[300];
        snprintf(text, sizeof text, " %s ", ui.toast);
        screen_text(side_cols + 1, 2, text, ui.toast_error ? theme_rgb(THEME_ERROR, 0xFFFFFF) : FG,
                    ui.toast_error ? theme_rgb(THEME_PANEL, 0x702828) : TOAST);
    } else ui.toast[0] = '\0';
    char preedit[512], candidates[512];
    enum input_owner owner = input_owner();
    int typing = owner == INPUT_FIND || (owner == INPUT_PROMPT && !(prompt_edit.flags & UI_EDIT_PASSWORD));
    if (typing && ime_get_overlay(preedit, candidates, sizeof preedit)) {
        screen_text(0, nrows - 3, preedit, FG, BG);
        screen_text(0, nrows - 2, candidates, FG, BG);
    }
    screen_bar("view", typing ? ime_mode_label() : NULL);
    screen_flush();
}

/* After a menu or the file chooser, which took the keys: the screen may
 * have been given back meanwhile (K_SHOWN went to them), with a new scale. */
static void refresh(void)
{
    struct anchor a = anchor_at(ax, ay);
    relayout_keep(&a, 1);
    ui.cursor = -1;
    reflow(0);
    ui.dirty = 1;
}

/* Zooming: Okular's factor of the current page, the fit factors, and a new
 * zoom keeping what is at screen point (X, Y) there. */
static double zoom_now(void) { return doc.open ? doc.item[current_page()].zoom / z100 : v.zoom; }

static void zoom_to(int mode, double factor, int X, int Y)
{
    if (!doc.open) return;
    struct anchor a = anchor_at(X, Y);
    v.mode = mode;
    if (mode == VL_FIXED) v.zoom = factor < VL_ZOOM_MIN ? VL_ZOOM_MIN : factor > VL_ZOOM_MAX ? VL_ZOOM_MAX : factor;
    relayout_keep(&a, 0);
    changed();
}

static void zoom_step(int in)
{
    if (!doc.open) return;
    int i = current_page(), mode;
    struct vl_params p = params();
    float w, h;
    vl_rotated(v.rotate, doc.pw[i] > 0 ? doc.pw[i] : 1, doc.ph[i] > 0 ? doc.ph[i] : 1, &w, &h);
    w *= doc.crop[i].x1 - doc.crop[i].x0;
    h *= doc.crop[i].y1 - doc.crop[i].y0;
    struct vl_fit fit = vl_fit(&p, vl_grid(p, doc.pages).cols, w, h);
    double f = vl_zoom_step(zoom_now(), fit.width / z100, fit.page / z100, in, &mode);
    if (mode >= 0) zoom_to(mode, f, ax + aw / 2, ay + ah / 2);
}

/* The rotation or the view mode, keeping the middle of the screen. */
static void relayout_middle(void)
{
    struct anchor a = anchor_at(ax + aw / 2, ay + ah / 2);
    relayout_keep(&a, 0);
    ui.follow_thumbs = 1;
    changed();
}

static void scroll_by(int dx, int dy)
{
    if (!doc.open) return;
    v.sx += dx; v.sy += dy;
    clamp_scroll();
    ui.follow_thumbs = 1;
    changed();
}

/* A screen less Okular's ScrollOverlap (10%). */
static void screen_step(int dir)
{
    int limit = doc.full_h - ah > 0 ? doc.full_h - ah : 0;
    /* No pages to step through before a document is open. */
    if (settings.paged && doc.open && doc.pages > 0 && (dir > 0 ? v.sy >= limit : v.sy <= 0)) {
        struct vl_grid g = vl_grid(params(), doc.pages);
        go(pos_point(vl_row_page(g, vl_page_row(g, current_page()) + dir, doc.pages), 0, -1));
    } else scroll_by(0, dir * (int)(ah * 0.9));
}

static void find_bar(int on)
{
    struct anchor a = anchor_at(ax, ay);
    find.bar = on;
    find.in.edit.dragging = prompt.in.edit.dragging = 0;
    if (on) {
        ui_edit_init(&find.in.edit, &find_edit, find.in.text, sizeof find.in.text, NULL);
        find.in.edit.anchor = 0;
        ui.focus = FOCUS_FIND;
    } else {
        find.typed = 0;
        find_reset();
        if (ui.focus == FOCUS_FIND) ui.focus = FOCUS_DOC;
    }
    relayout_keep(&a, 1); reflow(0); changed();
}

static void sidebar(int on)
{
    struct anchor a = anchor_at(ax + aw / 2, ay + ah / 2);
    settings.sidebar = on;
    if (!on && ui.focus == FOCUS_SIDEBAR) ui.focus = FOCUS_DOC;
    relayout_keep(&a, 1); ui.follow_thumbs = 1; reflow(0); changed();
}

static void prompt_open(int kind, const char *question, const char *initial, const struct ui_edit_spec *spec)
{
    struct anchor a = anchor_at(ax, ay);
    if (prompt_edit.flags & UI_EDIT_PASSWORD) ui_edit_wipe(&prompt.in.edit);
    if (ptr.drag == D_SCROLL) drag_set(ptr.saved_drag, 0);
    find.in.edit.dragging = 0;
    prompt.kind = kind;
    cursor_shape(CURSOR_ARROW);
    snprintf(prompt.question, sizeof prompt.question, "%s", question);
    prompt_edit = spec ? *spec : (struct ui_edit_spec){0};
    prompt_edit.flags |= UI_EDIT_RANGE | UI_EDIT_PASTE | (prompt_edit.flags & UI_EDIT_PASSWORD ? 0 : UI_EDIT_PRIMARY_PASTE);
    prompt_edit.notice = line_notice;
    ui_edit_init(&prompt.in.edit, &prompt_edit, prompt.in.text, sizeof prompt.in.text, NULL);
    unsigned flags = prompt_edit.flags;
    size_t max_chars = prompt_edit.max_chars;
    if (kind == P_PDF_TEXT) {
        /* Existing widget text can contain newlines or exceed its edit-time limit. */
        prompt_edit.flags |= UI_EDIT_SHIFT_ENTER;
        prompt_edit.max_chars = 0;
    }
    ui_edit_reset(&prompt.in.edit, initial);
    prompt_edit.flags = flags;
    prompt_edit.max_chars = max_chars;
    prompt.in.edit.anchor = kind == P_PDF_TEXT ? prompt.in.edit.caret : 0;
    ui.focus = FOCUS_PROMPT;
    relayout_keep(&a, 1); ui.dirty = 1;
}

static void prompt_close(void)
{
    struct anchor a = anchor_at(ax, ay);
    prompt.kind = P_NONE;
    prompt.in.edit.dragging = 0;
    if (prompt_edit.flags & UI_EDIT_PASSWORD) ui_edit_wipe(&prompt.in.edit);
    ui.focus = list.kind ? FOCUS_LIST : find.bar ? FOCUS_FIND : FOCUS_DOC;
    relayout_keep(&a, 1); ui.dirty = 1;
}

static void gal_activate(int k);
static void gal_go(const char *path, const char *want, int browse);
static void gal_browse(void);
static void do_action(int a);



/* Choose a folder as in home's file manager: the document's own selected in its parent. */
static int save_named(int kind, const char *what, const char *question, const char *initial)
{
    int index = 0;
    if (kind == P_SAVE) {
        int sel = list.rows.selected;
        if (list.kind != L_EMBEDDED || sel < 0 || sel >= list.rows.count || list.row[sel].index < 0) return 0;
        index = list.row[sel].index;
        initial = basename(list.row[sel].name);
        /* TRANSLATORS: o is the key in the file manager; keep it. */
        what = _("Choose the folder to save the file into (o on it).");
        question = _("Save the embedded file as:");
    }
    char folder[PATH_MAX] = "/", parent[PATH_MAX] = "/", keep[NAME_MAX + 1] = "", dir[PATH_MAX];
    char initial_name[NAME_MAX + 1];
    base_copy_z(initial_name, sizeof initial_name, initial);
    base_path_parent(doc.path, folder, sizeof folder);
    base_copy_z(keep, sizeof keep, basename(strcmp(folder, "/") ? folder : doc.path));
    if (strcmp(folder, "/")) base_path_parent(folder, parent, sizeof parent);
    int picked = files_pick(parent, keep, "inode/directory", what, dir, sizeof dir);
    refresh();
    if (!picked) {
        if (files_close_asked()) { do_action(A_QUIT); if (!ui.quit) key_close_kept(); }
        return 0;
    }
    save.kind = kind;
    save.job = kind == P_EXPORT ? job_at(J_EXPORT, VIEW_EXPORT, -1) : kind == P_SAVE ? job_at(J_SAVE, VIEW_SAVE, -1) :
               kind == P_IMAGE ? job_at(J_NONE, 0, -1) : job_at(J_PDF_WRITE, VIEW_PDF_WRITE, -1);
    save.job.req.page = index;
    save.job.tx = kind == P_PDF_SAVE_AS;
    snprintf(save.dir, sizeof save.dir, "%s", dir);
    prompt_open(kind, question, initial_name, NULL);
    return 1;
}

/* These choices are stored in their native types; only Paper changes the raster. */
static const struct color_setting {
    const char *label, *question;
    uint32_t *rgb;
    int *number, min, max;
} color_settings[] = {
    { N_("Paper Color: #%06X"), N_("Paper color (#RRGGBB):"), &settings.paper, NULL, COLOR_MIN, COLOR_MAX },
    { N_("Dark Color: #%06X"), N_("Dark color (#RRGGBB):"), &settings.recolor_fg, NULL, COLOR_MIN, COLOR_MAX },
    { N_("Light Color: #%06X"), N_("Light color (#RRGGBB):"), &settings.recolor_bg, NULL, COLOR_MIN, COLOR_MAX },
    { N_("Threshold: %d"), N_("Threshold (2 to 253):"), NULL, &settings.bw_threshold, BW_MIN, BW_THRESHOLD_MAX },
    { N_("Contrast: %d"), N_("Contrast (2 to 6):"), NULL, &settings.bw_contrast, BW_MIN, BW_CONTRAST_MAX },
};
static struct job pdf_edit(int op, int page, int object, int gen, int tool,
                           const struct view_rect *box, unsigned mask, uint32_t rgb,
                           float opacity, float width, const char *icon);

static void prompt_done(int ok)
{
    int kind = prompt.kind;
    if (kind == P_PDF_TEXT) {
        char text[VIEW_TEXT];
        int what = pdf.ed.what;
        pdf.ed.what = E_NONE;
        if (ok) base_copy_z(text, sizeof text, prompt.in.text);
        prompt_close();
        if (!ok || what == E_NONE) return;
        struct job j = what == E_NEW ? pdf.ed.create :
            pdf_edit(what == E_FIELD ? VIEW_PDF_SET : VIEW_PDF_UPDATE,
                     pdf.ed.page, pdf.ed.object, pdf.ed.gen, 0, NULL, 0, 0, 0, 0, NULL);
        if (what == E_AUTHOR) {
            size_t n = strlen(text), k = n < sizeof j.req.author - 1 ? n : sizeof j.req.author - 1;
            if (k < n) while (k > 0 && ((unsigned char)text[k] & 0xC0) == 0x80) k--;
            memcpy(j.req.author, text, k); j.req.author[k] = '\0';
            j.req.mask = VIEW_SET_AUTHOR;
        } else {
            base_copy_z(j.req.text, sizeof j.req.text, text);
            if (what == E_CONTENTS) j.req.mask = VIEW_SET_CONTENTS;
            else if (what == E_FIELD) j.req.count = 1;
        }
        push_job(&j, 0);
        return;
    }
    if (!ok) {
        prompt_close();
        /* TRANSLATORS: %.200s is the file name. */
        if (kind == P_PASSWORD) toast(0, _("%.200s was not opened."), basename(doc.path));
        return;
    }
    if (kind == P_BOOKMARK) {
        int p = base_clamp(prompt.then, 0, doc.pages - 1);
        char *name = strdup(prompt.in.text);
        if (name) { free(doc.bookmark[p]); doc.bookmark[p] = name; }
        prompt_close(); changed();
    } else if (kind == P_GOTO) {
        int n = atoi(prompt.in.text);
        prompt_close();
        if (n >= 1 && n <= doc.pages && pres.on) pres_go(n - 1);
        else if (n >= 1 && n <= doc.pages) go(pos_point(n - 1, 0, -1));
        /* TRANSLATORS: %.20s is the page number typed; %d is the total page count. */
        else if (prompt.in.text[0]) toast(1, _("There is no page %.20s (1 to %d)."), prompt.in.text, doc.pages);
    } else if (kind == P_PASSWORD) {
        snprintf(doc.password, sizeof doc.password, "%s", prompt.in.text);
        doc.with_password = 1;
        prompt_close();
        struct job j = job_at(J_AUTH, VIEW_AUTH, -1);
        snprintf(j.req.text, sizeof j.req.text, "%s", doc.password);
        doc.opening = 1;
        push_job(&j, 1);
    } else if (kind == P_COLOR) {
        char text[64], *end;
        snprintf(text, sizeof text, "%.63s", prompt.in.text);
        const struct color_setting *c = &color_settings[prompt.then];
        prompt_close();
        const char *t = text[0] == '#' ? text + 1 : text;
        long x = strtol(t, &end, c->rgb ? 16 : 10);
        if (end == t || *end || x < c->min || x > c->max || (c->rgb && strlen(t) != 6)) {
            /* TRANSLATORS: %.100s is the invalid value typed by the user. */
            toast(1, c->rgb ? _("%.100s is not a colour (#RRGGBB).") : _("%.100s is not a value in the range."), text);
            return;
        }
        if (c->rgb) *c->rgb = (uint32_t)x;
        else *c->number = (int)x;
        if (c->rgb == &settings.paper && settings.invert && settings.render_mode == CM_PAPER) pix_flush();
        changed();
    }
}


static struct { int page, link; } ctx = { -1, -1 };

/* The link under screen (X, Y) (in presentation mode when page is NULL): its index, or -1. */
static int link_at(int X, int Y, int *page)
{
    double px = 0, py = 0;
    int i;
    if (page) i = *page = page_point(X, Y, 0, &px, &py);
    else {
        i = pres.page;
        struct preview p = preview_spec(J_SLIDE, 1);
        struct vl_item it = preview_size(&p, i);
        if (X < it.x || Y < it.y || X >= it.x + it.w || Y >= it.y + it.h) return -1;
        vl_item_to_point(v.rotate, doc.pw[i], doc.ph[i], it.zoom, X - it.x, Y - it.y, &px, &py);
    }
    for (int k = 0; i >= 0 && doc.page[i].links == 2 && k < doc.page[i].nlink; k++) {
        const struct view_link *l = &doc.page[i].link[k];
        if (px >= fmin(l->x0, l->x1) && px <= fmax(l->x0, l->x1) && py >= fmin(l->y0, l->y1) && py <= fmax(l->y0, l->y1)) return k;
    }
    return -1;
}

static void follow_link(int page, int k)
{
    if (page < 0 || page >= doc.pages || k < 0 || k >= doc.page[page].nlink) return;
    const struct view_link *l = &doc.page[page].link[k];
    if (l->page >= 0) {
        go(pos_point(l->page, l->x, l->y));
    } else if (url_has_scheme(l->uri) && strchr(l->uri, ':') - l->uri > 1) {
        /* TRANSLATORS: %.200s is the external URL or target. */
        if (open_in_home(NULL, l->uri) < 0) toast(1, _("Cannot open %.200s."), l->uri);
    } else if (l->uri[0]) {
        struct job j = job_at(J_RESOLVE, VIEW_RESOLVE, -1);
        snprintf(j.req.text, sizeof j.req.text, "%s", l->uri);
        push_job(&j, 0);
    }
}

/* The menus: Okular's, with what view has of them. */
#define MENU_ITEMS 40

static char menu_projection, key_projection; /* command-set context tokens */

static unsigned view_command_state(int id, void *arg)
{
    static const struct { int id; const int *var; int eq; } checks[] = {
        { A_FIT_WIDTH, &v.mode, VL_FIT_WIDTH }, { A_FIT_PAGE, &v.mode, VL_FIT_PAGE }, { A_FIT_AUTO, &v.mode, VL_FIT_AUTO },
        { A_SINGLE, &v.facing, VL_SINGLE }, { A_FACING, &v.facing, VL_FACING },
        { A_FIRST_CENTERED, &v.facing, VL_FIRST_CENTERED }, { A_OVERVIEW, &v.facing, VL_OVERVIEW },
        { A_ROTATE_NONE, &v.rotate, 0 }, { A_INVERT, &settings.invert, -1 }, { A_COLOR_MENU, &settings.invert, -1 },
        { A_CHANGE_COLORS, &settings.invert, -1 }, { A_TRIM_MARGINS, &settings.trim_margins, -1 },
        { A_TRIM_SELECTION, &trim.selection, -1 }, { A_CONTINUOUS, &settings.paged, 0 },
        { A_BROWSE, &settings.tool, TOOL_BROWSE }, { A_ZOOM_TOOL, &settings.tool, TOOL_ZOOM },
        { A_AREA_TOOL, &settings.tool, TOOL_AREA }, { A_TEXT_SELECT, &settings.tool, TOOL_TEXT },
        { A_TABLE_TOOL, &settings.tool, TOOL_TABLE }, { A_MAGNIFIER, &settings.tool, TOOL_MAGNIFIER },
        { A_SIDEBAR, &settings.sidebar, -1 }, { A_RTL, &settings.rtl, -1 },
    };
    int keys = arg == &key_projection, menu = arg == &menu_projection, checked = 0;
    for (size_t i = 0; i < sizeof checks / sizeof *checks; i++)
        if (checks[i].id == id) return (checks[i].eq < 0 ? *checks[i].var != 0 : *checks[i].var == checks[i].eq) ? UI_CMD_CHECKED : 0;
    switch (id) {
    case A_UNDO: case A_REDO:
        if (keys && ui.focus == FOCUS_FIND) return UI_CMD_DISABLED;
        /* fall through */
    case A_SAVE: case A_SAVE_AS: if (!pdf_on()) return keys ? UI_CMD_DISABLED : menu ? UI_CMD_HIDDEN : 0; break;
    case A_ANNOTATE:
        if (keys && !doc.open) return UI_CMD_DISABLED;
        if (menu && !pdf_on()) return UI_CMD_HIDDEN;
        checked = pdf.toolbar; break;
    case A_INFO_PANEL:
        if (!gal_able(1)) return keys ? UI_CMD_DISABLED : menu ? UI_CMD_HIDDEN : 0;
        checked = settings.sidebar && ui.tab == TAB_INFO; break;
    case A_ROTATE_RIGHT: case A_ROTATE_LEFT: if (keys && !gal_able(1)) return UI_CMD_DISABLED; break;
    case A_FONT_UP: case A_FONT_DOWN: if (menu && !(doc.open && (doc.flags & VIEW_REFLOWABLE))) return UI_CMD_HIDDEN; break;
    case A_SHOW_FORMS:
        if (menu && !(pdf_on() && (pdf.flags & VIEW_PDF_HAS_FORMS))) return UI_CMD_HIDDEN;
        checked = pdf.forms; break;
    case A_GAL_BROWSE: case A_GAL_VIEW: case A_SORT_MENU:
        if (menu && !gal_able(0)) return UI_CMD_HIDDEN;
        checked = id != A_SORT_MENU && (gal.on != (id == A_GAL_VIEW)); break;
    case A_BOOKMARK: checked = doc.open && doc.bookmark && doc.bookmark[current_page()]; break;
    }
    return checked ? UI_CMD_CHECKED : 0;
}

static const char *view_mode_label(int id, void *arg)
{
    (void)id; (void)arg;
    return C_("mode", "View");
}

static int invoke_view_command(int id, void *arg)
{
    if (!arg) return id; /* a contextual menu returns its choice to the caller */
    if (arg == &menu_projection) refresh();
    do_action(id);
    return 1;
}

/* IDs are indices; each top-level menu is a contiguous slice. */
static const struct ui_command view_command_rows[] = {
    [A_OPEN] = { .id = A_OPEN, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Open..."), .shortcut = "Ctrl+O", .action = ACT_OPEN },
    [A_RECENT] = { .id = A_RECENT, .projections = UI_CMD_MENU, .name = N_("Open Recent...") },
    [A_PROPERTIES] = { .id = A_PROPERTIES, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Properties"), .shortcut = "Alt+Return", .action = ACT_PROPERTIES },
    [A_EMBEDDED] = { .id = A_EMBEDDED, .projections = UI_CMD_MENU, .name = N_("Embedded Files...") },
    [A_EXPORT] = { .id = A_EXPORT, .projections = UI_CMD_MENU, .name = N_("Export As Plain Text...") },
    [A_QUIT] = { .id = A_QUIT, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Quit"), .shortcut = "Ctrl+Q", .action = ACT_QUIT },
    [A_RELOAD] = { .id = A_RELOAD, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Reload"), .shortcut = "F5", .action = ACT_RELOAD },
    [A_CONTAINING] = { .id = A_CONTAINING, .projections = UI_CMD_MENU, .name = N_("Open Containing Folder") },
    [A_CLOSE_TAB] = { .id = A_CLOSE_TAB, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Close Tab"), .shortcut = "Ctrl+W", .action = ACT_CLOSE_TAB },
    [A_REOPEN_TAB] = { .id = A_REOPEN_TAB, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Undo Close Tab"), .shortcut = "Ctrl+Shift+T", .action = ACT_REOPEN_TAB },
    [A_SAVE] = { .id = A_SAVE, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Save"), .shortcut = "Ctrl+S", .action = ACT_SAVE, .state = view_command_state },
    [A_SAVE_AS] = { .id = A_SAVE_AS, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Save As..."), .shortcut = "Ctrl+Shift+S", .action = ACT_SAVE_AS, .state = view_command_state },
    [A_UNDO] = { .id = A_UNDO, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Undo"), .shortcut = "Ctrl+Z", .action = ACT_UNDO, .state = view_command_state },
    [A_REDO] = { .id = A_REDO, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Redo"), .shortcut = "Ctrl+Shift+Z", .action = ACT_REDO, .state = view_command_state },
    [A_COPY] = { .id = A_COPY, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Copy"), .shortcut = "Ctrl+C", .action = ACT_COPY },
    [A_FIND] = { .id = A_FIND, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Find..."), .shortcut = "Ctrl+F", .action = ACT_FIND },
    [A_FIND_NEXT] = { .id = A_FIND_NEXT, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Find Next"), .shortcut = "F3", .action = ACT_FIND_NEXT },
    [A_FIND_PREV] = { .id = A_FIND_PREV, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Find Previous"), .shortcut = "Shift+F3", .action = ACT_FIND_PREV },
    [A_ZOOM_IN] = { .id = A_ZOOM_IN, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Zoom In"), .shortcut = "Ctrl++", .action = ACT_ZOOM_IN },
    [A_ZOOM_OUT] = { .id = A_ZOOM_OUT, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Zoom Out"), .shortcut = "Ctrl+-", .action = ACT_ZOOM_OUT },
    [A_ZOOM_100] = { .id = A_ZOOM_100, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Zoom to 100%"), .shortcut = "Ctrl+0", .action = ACT_ZOOM_RESET },
    [A_FIT_WIDTH] = { .id = A_FIT_WIDTH, .projections = UI_CMD_MENU, .name = N_("Fit Width"), .state = view_command_state },
    [A_FIT_PAGE] = { .id = A_FIT_PAGE, .projections = UI_CMD_MENU, .name = N_("Fit Page"), .state = view_command_state },
    [A_SINGLE] = { .id = A_SINGLE, .projections = UI_CMD_MENU, .name = N_("Single Page"), .state = view_command_state },
    [A_FACING] = { .id = A_FACING, .projections = UI_CMD_MENU, .name = N_("Facing Pages"), .state = view_command_state },
    [A_ROTATE_RIGHT] = { .id = A_ROTATE_RIGHT, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Rotate Right"), .shortcut = "Ctrl+R", .chords = (const struct ui_chord[]){ { 18, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_ROTATE_LEFT] = { .id = A_ROTATE_LEFT, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Rotate Left"), .shortcut = "Ctrl+Shift+R", .chords = (const struct ui_chord[]){ { 18, KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1, .state = view_command_state },
    [A_ROTATE_NONE] = { .id = A_ROTATE_NONE, .projections = UI_CMD_MENU, .name = N_("Original Orientation"), .state = view_command_state },
    [A_INVERT] = { .id = A_INVERT, .projections = UI_CMD_MENU, .name = N_("Invert Colors"), .state = view_command_state },
    [A_FONT_UP] = { .id = A_FONT_UP, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Larger Text"), .shortcut = ">", .state = view_command_state },
    [A_FONT_DOWN] = { .id = A_FONT_DOWN, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Smaller Text"), .shortcut = "<", .state = view_command_state },
    [A_TRIM_MARGINS] = { .id = A_TRIM_MARGINS, .projections = UI_CMD_MENU, .name = N_("Trim Margins"), .state = view_command_state },
    [A_TRIM_SELECTION] = { .id = A_TRIM_SELECTION, .projections = UI_CMD_MENU, .name = N_("Trim To Selection"), .state = view_command_state },
    [A_FIT_AUTO] = { .id = A_FIT_AUTO, .projections = UI_CMD_MENU, .name = N_("Auto Fit"), .state = view_command_state },
    [A_FIRST_CENTERED] = { .id = A_FIRST_CENTERED, .projections = UI_CMD_MENU, .name = N_("Facing Pages (Center First Page)"), .state = view_command_state },
    [A_OVERVIEW] = { .id = A_OVERVIEW, .projections = UI_CMD_MENU, .name = N_("Overview"), .state = view_command_state },
    [A_CONTINUOUS] = { .id = A_CONTINUOUS, .projections = UI_CMD_MENU, .name = N_("Continuous"), .state = view_command_state },
    [A_SHOW_FORMS] = { .id = A_SHOW_FORMS, .projections = UI_CMD_MENU, .name = N_("Show Forms"), .state = view_command_state },
    [A_GAL_BROWSE] = { .id = A_GAL_BROWSE, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Browse"), .shortcut = "Esc", .state = view_command_state },
    [A_GAL_VIEW] = { .id = A_GAL_VIEW, .projections = UI_CMD_MENU, .label = view_mode_label, .state = view_command_state },
    [A_SORT_MENU] = { .id = A_SORT_MENU, .projections = UI_CMD_MENU, .name = N_("Sort By..."), .state = view_command_state },
    [A_PRESENTATION] = { .id = A_PRESENTATION, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Presentation"), .shortcut = "Ctrl+Shift+P", .chords = (const struct ui_chord[]){ { 16, KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    [A_COLOR_MENU] = { .id = A_COLOR_MENU, .projections = UI_CMD_MENU, .name = N_("Color Mode..."), .state = view_command_state },
    [A_CHANGE_COLORS] = { .id = A_CHANGE_COLORS, .projections = UI_CMD_MENU, .name = N_("Change Colors"), .state = view_command_state },
    [A_COLUMNS_MENU] = { .id = A_COLUMNS_MENU, .projections = UI_CMD_MENU, .name = N_("Overview Columns...") },
    [A_RTL] = { .id = A_RTL, .projections = UI_CMD_MENU, .name = N_("Use Right to Left Reading Direction"), .state = view_command_state },
    [A_PREV_PAGE] = { .id = A_PREV_PAGE, .projections = UI_CMD_MENU, .name = N_("Previous Page") },
    [A_NEXT_PAGE] = { .id = A_NEXT_PAGE, .projections = UI_CMD_MENU, .name = N_("Next Page") },
    [A_FIRST] = { .id = A_FIRST, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Beginning of the document"), .shortcut = "Ctrl+Home", .chords = (const struct ui_chord[]){ { K_BOL, KEYS_CTRL } }, .nchords = 1 },
    [A_LAST] = { .id = A_LAST, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("End of the document"), .shortcut = "Ctrl+End", .chords = (const struct ui_chord[]){ { K_EOL, KEYS_CTRL } }, .nchords = 1 },
    [A_BACK] = { .id = A_BACK, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Back"), .shortcut = "Alt+Left", .action = ACT_BACK },
    [A_FORWARD] = { .id = A_FORWARD, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Forward"), .shortcut = "Alt+Right", .action = ACT_FORWARD },
    [A_GOTO] = { .id = A_GOTO, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Go to Page..."), .shortcut = "Ctrl+G", .chords = (const struct ui_chord[]){ { 7, KEYS_CTRL } }, .nchords = 1 },
    [A_BOOKMARK] = { .id = A_BOOKMARK, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Add/Remove Bookmark"), .shortcut = "Ctrl+B", .chords = (const struct ui_chord[]){ { 2, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_BOOKMARK_PREV] = { .id = A_BOOKMARK_PREV, .projections = UI_CMD_MENU, .name = N_("Previous Bookmark") },
    [A_BOOKMARK_NEXT] = { .id = A_BOOKMARK_NEXT, .projections = UI_CMD_MENU, .name = N_("Next Bookmark") },
    [A_BOOKMARK_RENAME] = { .id = A_BOOKMARK_RENAME, .projections = UI_CMD_MENU, .name = N_("Rename Bookmark...") },
    [A_BROWSE] = { .id = A_BROWSE, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Browse"), .shortcut = "Ctrl+1", .chords = (const struct ui_chord[]){ { K_CTRL_0 + 1, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_ZOOM_TOOL] = { .id = A_ZOOM_TOOL, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Zoom"), .shortcut = "Ctrl+2", .chords = (const struct ui_chord[]){ { K_CTRL_0 + 2, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_AREA_TOOL] = { .id = A_AREA_TOOL, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Area Selection"), .shortcut = "Ctrl+3", .chords = (const struct ui_chord[]){ { K_CTRL_0 + 3, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_TEXT_SELECT] = { .id = A_TEXT_SELECT, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Text Selection"), .shortcut = "Ctrl+4", .chords = (const struct ui_chord[]){ { K_CTRL_0 + 4, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_TABLE_TOOL] = { .id = A_TABLE_TOOL, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Table Selection"), .shortcut = "Ctrl+5", .chords = (const struct ui_chord[]){ { K_CTRL_0 + 5, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_MAGNIFIER] = { .id = A_MAGNIFIER, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Magnifier"), .shortcut = "Ctrl+6", .chords = (const struct ui_chord[]){ { K_CTRL_0 + 6, KEYS_CTRL } }, .nchords = 1, .state = view_command_state },
    [A_ANNOTATE] = { .id = A_ANNOTATE, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Annotations"), .shortcut = "F6", .chords = (const struct ui_chord[]){ { K_F1 + 5, 0 } }, .nchords = 1, .state = view_command_state },
    [A_SIDEBAR] = { .id = A_SIDEBAR, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Show Sidebar"), .shortcut = "F7", .chords = (const struct ui_chord[]){ { K_F1 + 6, 0 } }, .nchords = 1, .state = view_command_state },
    [A_INFO_PANEL] = { .id = A_INFO_PANEL, .projections = UI_CMD_MENU | UI_CMD_HELP, .name = N_("Information Panel"), .shortcut = "F4", .chords = (const struct ui_chord[]){ { K_F1 + 3, 0 } }, .nchords = 1, .state = view_command_state },
    [A_NEXT_TAB] = { .id = A_NEXT_TAB, .action = ACT_NEXT_TAB, .projections = UI_CMD_HELP, .name = N_("Next tab"), .shortcut = "Ctrl+PgDn" },
    [A_PREV_TAB] = { .id = A_PREV_TAB, .action = ACT_PREV_TAB, .projections = UI_CMD_HELP, .name = N_("Previous tab"), .shortcut = "Ctrl+PgUp" },
    [A_COUNT] = { .projections = UI_CMD_HELP, .name = N_("A screen down / up"), .shortcut = "Space, PgDn / Shift+Space, PgUp, Backspace" },
    { .projections = UI_CMD_HELP, .name = N_("Scroll or turn pages"), .shortcut = "Up, Down, Left, Right, H, J, K, L" },
    { .projections = UI_CMD_HELP, .name = N_("File, Edit, View, Go, Tools, Settings menus"), .shortcut = "Alt+F, E, V, G, T, S" },
    { .projections = UI_CMD_HELP, .name = N_("Find..."), .shortcut = "/" },
    { .projections = UI_CMD_HELP, .name = N_("Zoom in, out, 100%, fit image, reflow text size"), .shortcut = "f" },
};

static const struct ui_command_set view_commands = {
    view_command_rows, sizeof view_command_rows / sizeof view_command_rows[0], invoke_view_command, &key_projection,
};

static unsigned command_checked(int id, void *arg)
{
    (void)id; (void)arg;
    return UI_CMD_CHECKED;
}

static int menu_col(int m)
{
    int col = gal.on ? 1 : ui_cells(settings.sidebar ? _("Hide Sidebar") : _("Show Sidebar")) + 3;
    if (!menu_labels[0]) draw();
    for (int k = 0; k < m; k++) col += ui_cells(menu_labels[k]) + 2;
    return col;
}

/* Run a popup menu (items != NULL) or top-level menu index n (items == NULL). */
static int run_menu(int col, int row, struct ui_command *items, int n)
{
    static const int start[] = { A_OPEN, A_UNDO, A_ZOOM_IN, A_PREV_PAGE, A_BROWSE, A_SIDEBAR, A_FOLLOW_LINK };
    struct ui_command_set set;
    if (items) {
        for (int k = 0; k < n; k++) items[k].projections = UI_CMD_MENU;
        set = (struct ui_command_set){ items, (size_t)n, invoke_view_command, NULL };
    } else {
        if (n < 0 || n >= MENUS) return A_NONE;
        col = menu_col(n); row = 2;
        set = (struct ui_command_set){ view_command_rows + start[n], (size_t)(start[n + 1] - start[n]),
                                       invoke_view_command, &menu_projection };
    }
    if (ui.dirty) draw();
    cursor_shape(CURSOR_ARROW);
    int result = ui_command_menu(&set, col, row);
    if (set.arg != &menu_projection || result <= 0) refresh();
    if (result == UI_FORM_QUIT) ui_command_invoke(&view_commands, A_QUIT);
    return result > 0 ? result : A_NONE;
}

/* Item k is checked when bit k of checked is set. */
static int menu_pick(int col, int row, const char *const *labels, int n, unsigned checked)
{
    struct ui_command items[MENU_ITEMS];
    if (n > MENU_ITEMS) n = MENU_ITEMS;
    for (int k = 0; k < n; k++) items[k] = (struct ui_command){ .name = labels[k], .id = k + 1, .state =
        k < 32 && (checked >> k & 1) ? command_checked : NULL };
    return run_menu(col, row, items, n) - 1;
}

static void keep_free(struct tab_keep *k) { if (k) { sel_free(k->part, k->npart); free(k); } }

static int pdf_guard(int action, int arg);

static void tab_switch(int index)
{
    if (index < 0 || index >= tabs.n || index == tabs.current || pdf_guard(A_TAB_SWITCH, index)) return;
    if (tabs.n && doc.open) {
        struct tab_keep *k = calloc(1, sizeof *k);
        if (k) {
            k->find_in = find.in; k->find_in.edit.dragging = 0;
            snprintf(k->find_active, sizeof k->find_active, "%s", find.active);
            k->find_bar = find.bar; k->cur_page = find.cur_page; k->cur_hit = find.cur_hit;
            if (hist.n == 0) hist.n = 1;
            hist.at[hist.i] = pos_now();
            memcpy(k->at, hist.at, sizeof k->at);
            k->hist_n = hist.n; k->hist_i = hist.i;
            if (sel.active && !sel.round) { k->part = sel.part; k->npart = sel.npart; sel.part = NULL; sel.npart = 0; }
            keep_free(tabs.keep[tabs.current]);
            tabs.keep[tabs.current] = k;
        }
    }
    tabs.current = index;
    struct tab_keep *k = tabs.n ? tabs.keep[tabs.current] : NULL;
    find_reset(); find.typed = 0;
    if (k) { find.in = k->find_in; find.in.edit.text = find.in.text; find.bar = k->find_bar; }
    else { memset(&find.in, 0, sizeof find.in); find.bar = 0; }
    if (ui.focus == FOCUS_FIND && !find.bar) ui.focus = FOCUS_DOC;
    stop_renderer(); open_document(tabs.path[index]);
}

/* A document opened from the file chooser or Open Recent: its tab if it has
 * one (Okular's SwitchToTabIfOpen), else a new tab. */
static void open_in_tab(const char *path)
{
    for (int i = 0; i < tabs.n; i++) if (!strcmp(tabs.path[i], path)) {
        if (i == tabs.current) {
            find_reset(); find.typed = 0; memset(&find.in, 0, sizeof find.in); find.bar = 0;
            if (ui.focus == FOCUS_FIND) ui.focus = FOCUS_DOC;
            stop_renderer(); open_document(path);
        } else { int d = pdf.discard; pdf.discard = 1; tab_switch(i); pdf.discard = d; }
        return;
    }
    if (tabs.n == TABS_MAX) { toast(1, "%s", _("Close a document tab before opening another.")); return; }
    char *name = strdup(path);
    if (!name) return;
    tabs.keep[tabs.n] = NULL; tabs.path[tabs.n++] = name;
    if (tabs.n == 1) { tabs.current = 0; stop_renderer(); open_document(path); }
    else { int d = pdf.discard; pdf.discard = 1; tab_switch(tabs.n - 1); pdf.discard = d; }
}



static void tab_close(void)
{
    if (!tabs.n) return;
    int index = tabs.current;
    if (doc.open) state_save();
    if (tabs.nclosed == TABS_MAX) {
        free(tabs.closed[0]);
        memmove(tabs.closed, tabs.closed + 1, sizeof tabs.closed[0] * (TABS_MAX - 1));
        tabs.nclosed--;
    }
    tabs.closed[tabs.nclosed++] = tabs.path[index];
    keep_free(tabs.keep[index]);
    memmove(tabs.path + index, tabs.path + index + 1, sizeof tabs.path[0] * (size_t)(tabs.n - index - 1));
    memmove(tabs.keep + index, tabs.keep + index + 1, sizeof tabs.keep[0] * (size_t)(tabs.n - index - 1));
    tabs.keep[--tabs.n] = NULL;
    stop_renderer(); close_document();
    if (!tabs.n) { doc.path[0] = 0; geometry(); ui.dirty = 1; return; }
    tabs.current = index < tabs.n ? index : tabs.n - 1;
    open_document(tabs.path[tabs.current]);
}

/* Presentation (Okular's View > Presentation, Ctrl+Shift+P; part/presentationwidget.cpp). */
#define PRES_ADVANCE 5        /* okular_core.kcfg SlidesAdvanceTime */


static void pres_go(int page)
{
    page = base_clamp(page, 0, doc.pages - 1);
    if (page != pres.page) {
        pres.page = page;
        if (pres.playing) pres.next_at = base_monotonic() + PRES_ADVANCE;
        check_stale();
    }
    pres.overlay_until = base_monotonic() + 2.5; /* the overlay again, also at either end */
    ui.dirty = 1;
}

/* Leaving: the document where the presentation was (its page). */
static void pres_exit(void)
{
    pres.on = 0;
    if (prompt.kind) prompt_close();
    screen_fill_px(0, 0, W, H, BG);
    screen_fill(0, 0, ncols, nrows, BG); /* its top bar's row too */
    if (doc.open) go(pos_point(pres.page, 0, -1));
    refresh();
}



static int pres_in_overlay(int X, int Y)
{
    int side = (W / 16), y0 = screen_window_top() + 4;
    return side >= 8 && base_monotonic() < pres.overlay_until && X >= W - side - 4 && X < W - 4 && Y >= y0 && Y < y0 + side;
}

/* overlayClick: the page at the angle of the click round the circle. */
static void pres_pointer(const struct pointer_event *e)
{
    int y_top = screen_window_top();
    if (e->wheel) {
        for (int k = 0, n = base_clamp(abs(e->wheel), 0, 3); k < n; k++) pres_go(pres.page + (e->wheel > 0 ? -1 : 1));
        return;
    }
    if (e->hwheel) return;
    if (!e->button) {
        if (pres.bar && e->y > y_top + ch + 1) { pres.bar = 0; ui.dirty = 1; }
        else if (!pres.bar && e->y >= y_top && e->y <= y_top + 1) { pres.bar = 1; ui.dirty = 1; }
        else if ((e->buttons & 1) && pres_in_overlay(e->x, e->y)) goto ring;
        return;
    }
    if (e->pressed) {
        int id = pres.bar ? ui_hit_at(e->col, e->row) : -1;
        pres.press = 0; pres.press_link = -1;
        if (id >= HIT_PRES && id <= HIT_PRES + 4 && e->button == BTN_LEFT) {
            if (id == HIT_PRES + 0 || id == HIT_PRES + 2) pres_go(pres.page + (id == HIT_PRES ? -1 : 1));
            else if (id == HIT_PRES + 1) do_action(A_GOTO);
            else if (id == HIT_PRES + 3) { pres.playing = !pres.playing; pres.next_at = pres.playing ? base_monotonic() + PRES_ADVANCE : 0; ui.dirty = 1; }
            else pres_exit();
            return;
        }
        if (e->button == BTN_LEFT) {
            if ((pres.press_link = link_at(e->x, e->y, NULL)) >= 0) return;
            if (pres_in_overlay(e->x, e->y)) goto ring;
            pres.press = 1;
        } else if (e->button == BTN_RIGHT) pres.press = -1;
        return;
    }
    if (pres.press_link >= 0 && e->button == BTN_LEFT) {
        int k = pres.press_link, page = pres.page;
        pres.press_link = -1;
        if (link_at(e->x, e->y, NULL) == k) {
            int to = doc.page[page].link[k].page;
            follow_link(page, k);
            if (to >= 0) pres_go(to);
        }
    }
    if (pres.press) { pres_go(pres.page + pres.press); pres.press = 0; }
    return;
ring: {
        int side = W / 16, y0 = y_top + 4, x = e->x - (W - side - 4) - side / 2, y = side / 2 - (e->y - y0);
        if (x || y) pres_go((int)((0.5 + 0.5 * atan2(-x, -y) / M_PI) * (doc.pages - 1) + 0.5));
    }
}

/* Okular's ColorModeMenu::slotColorModeActionTriggered: Normal Colors turns
 * Change Colors off; the checked mode again toggles it; another mode is
 * chosen and turns it on. A new paper colour draws the pages again. */
static void color_mode(int mode)
{
    uint32_t paper = settings.invert && settings.render_mode == CM_PAPER ? settings.paper | VIEW_PAPER : 0;
    if (mode < 0) settings.invert = 0;
    else if (settings.render_mode == mode) settings.invert = !settings.invert;
    else {
        settings.render_mode = mode;
        settings.invert = 1;
    }
    if (paper != (settings.invert && settings.render_mode == CM_PAPER ? settings.paper | VIEW_PAPER : 0)) pix_flush();
    if (!(settings.invert && settings.render_mode != CM_PAPER)) for (int i = 0; i < ncache; i++) if (cache[i].used && cache[i].recol_px) pix_drop(i, 1);
    changed();
}

static const char *const color_modes[CM_COUNT] = {
    N_("Invert Colors"), N_("Change Paper Color"), N_("Change Dark & Light Colors"),
    N_("Convert to Black & White"), N_("Invert Lightness"), N_("Invert Luma (sRGB Linear)"),
    N_("Invert Luma (Symmetric)"), N_("Shift Hue Positive"), N_("Shift Hue Negative"),
};

static char *table_text(void);

static void edit_selected(int what);
static int annot_can(const struct view_annot *a, int resize);
static void pdf_style_menu(int col, int row, int slot);

static void do_action(int a)
{
    if ((a == A_SAVE || a == A_SAVE_AS) && !pdf_on()) { toast(0, "%s", _("Only a PDF's changes can be saved.")); return; }
    enum { WITHOUT_DOC = 1, IN_BROWSE = 2 };
    enum { BOTH = WITHOUT_DOC | IN_BROWSE };
    static const unsigned char action_flags[A_COUNT] = {
        [A_OPEN] = BOTH, [A_QUIT] = BOTH, [A_INVERT] = BOTH, [A_SIDEBAR] = BOTH, [A_COLOR_MENU] = BOTH,
        [A_CHANGE_COLORS] = BOTH, [A_RECENT] = BOTH, [A_REOPEN_TAB] = BOTH, [A_CLOSE_TAB] = BOTH,
        [A_NEXT_TAB] = BOTH, [A_PREV_TAB] = BOTH, [A_GAL_BROWSE] = BOTH, [A_GAL_VIEW] = BOTH,
        [A_SORT_MENU] = BOTH, [A_RELOAD] = BOTH, [A_RTL] = WITHOUT_DOC, [A_COLUMNS_MENU] = WITHOUT_DOC,
        [A_ZOOM_TOOL] = WITHOUT_DOC, [A_AREA_TOOL] = WITHOUT_DOC, [A_TABLE_TOOL] = WITHOUT_DOC,
        [A_MAGNIFIER] = WITHOUT_DOC, [A_BROWSE] = WITHOUT_DOC, [A_TEXT_SELECT] = WITHOUT_DOC,
        [A_FIND] = WITHOUT_DOC, [A_CONTAINING] = IN_BROWSE, [A_PROPERTIES] = IN_BROWSE,
    };
    if (a <= A_NONE || a >= A_COUNT || (!doc.open && !(action_flags[a] & WITHOUT_DOC)) ||
        (gal.on && !(action_flags[a] & IN_BROWSE))) return;
    /* What closes the document asks first about its unsaved changes (Okular's queryClose). */
    if ((a == A_QUIT || a == A_RELOAD || a == A_OPEN || a == A_CLOSE_TAB || a == A_REOPEN_TAB) && pdf_guard(a, -1)) return;
    switch (a) {
    case A_OPEN: {
        char dir[PATH_MAX], keep[NAME_MAX + 1] = "", path[PATH_MAX];
        if (doc.path[0]) {
            if (base_path_parent(doc.path, dir, sizeof dir) < 0) base_copy_z(dir, sizeof dir, "/");
            base_copy_z(keep, sizeof keep, basename(doc.path));
        } else {
            struct base_user user;
            base_copy_z(dir, sizeof dir, base_user(VIEW_USER, &user) == 0 && user.home[0] ? user.home : "/");
        }
        int picked = files_pick(dir, keep, "", _("Choose a document to open."), path, sizeof path);
        refresh();
        if (picked) open_in_tab(path);
        else if (files_close_asked()) { do_action(A_QUIT); if (!ui.quit) key_close_kept(); }
        break;
    }
    case A_RECENT: {
        char label[RECENT_MAX][200];
        const char *labels[RECENT_MAX + 1];
        for (int k = 0; k < recent.n; k++) {
            char dir[PATH_MAX] = "/", name[80];
            base_path_parent(recent.path[k], dir, sizeof dir);
            fit(name, sizeof name, basename(recent.path[k]), 40);
            snprintf(label[k], sizeof label[k], "%s  [%.60s]", name, dir);
            labels[k] = label[k];
        }
        labels[recent.n] = _("Clear List");
        int k = menu_pick(menu_col(0) + 4, 3, labels, recent.n + 1, 0);
        if (k == recent.n) {
            while (recent.n) free(recent.path[--recent.n]);
            changed();
        }
        else if (k >= 0) { char path[PATH_MAX]; snprintf(path, sizeof path, "%s", recent.path[k]); open_in_tab(path); }
        break;
    }
    case A_CONTAINING: {
        char dir[PATH_MAX] = "/";
        base_path_parent(doc.path, dir, sizeof dir);
        /* TRANSLATORS: %.200s is the folder path. */
        if (open_in_home(NULL, dir) < 0) toast(1, _("Cannot open %.200s."), dir);
        /* TRANSLATORS: %.200s is the folder path. */
        else toast(0, _("Opening %.200s in the file manager."), dir);
        break;
    }
    case A_CLOSE_TAB: tab_close(); break;
    case A_NEXT_TAB: if (tabs.n) tab_switch((tabs.current + 1) % tabs.n); break;
    case A_PREV_TAB: if (tabs.n) tab_switch((tabs.current + tabs.n - 1) % tabs.n); break;
    case A_REOPEN_TAB:
        if (tabs.nclosed && tabs.n < TABS_MAX) {
            tabs.keep[tabs.n] = NULL;
            tabs.path[tabs.n++] = tabs.closed[--tabs.nclosed];
            int next = tabs.n - 1;
            if (tabs.n == 1) { tabs.current = next; stop_renderer(); open_document(tabs.path[next]); }
            else tab_switch(next);
        }
        break;
    case A_RELOAD: {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s", doc.path);
        stop_renderer();
        open_document(path);
        break;
    }
    case A_BOOKMARK: {
        int p = current_page();
        if (doc.bookmark[p]) bookmark_remove(p);
        else {
            char title[64];
            /* TRANSLATORS: %d is the page number (default bookmark title). */
            snprintf(title, sizeof title, _("Page %d"), p + 1);
            doc.bookmark[p] = strdup(title);
            if (doc.flags & VIEW_REFLOWABLE) { struct job j = job_at(J_MARK, VIEW_MARK, p); push_job(&j, 0); }
            changed();
        }
        break;
    }
    case A_BOOKMARK_RENAME:
        if (doc.bookmark[current_page()]) { prompt_open(P_BOOKMARK, _("Bookmark name:"), doc.bookmark[current_page()], NULL); prompt.then = current_page(); }
        break;
    case A_BOOKMARK_PREV: case A_BOOKMARK_NEXT:
        for (int dir = a == A_BOOKMARK_PREV ? -1 : 1, p = current_page() + dir; p >= 0 && p < doc.pages; p += dir)
            if (doc.bookmark[p]) { go(pos_point(p, 0, -1)); break; }
        break;
    case A_PROPERTIES: case A_EMBEDDED:
        if (a == A_EMBEDDED && !(doc.flags & VIEW_HAS_EMBEDDED)) toast(0, "%s", _("This document has no embedded files."));
        else { struct job j = job_at(a == A_PROPERTIES ? J_INFO : J_EMBEDDED, a == A_PROPERTIES ? VIEW_INFO : VIEW_EMBEDDED, -1); push_job(&j, 0); }
        break;
    case A_EXPORT: {
        char name[NAME_MAX + 1];
        snprintf(name, sizeof name, "%.200s", basename(doc.path));
        char *dot = strrchr(name, '.');
        if (dot && dot != name) *dot = '\0';
        if (strlen(name) + 4 < sizeof name) strcat(name, ".txt");
        /* TRANSLATORS: o is the key in the file manager; keep it. */
        save_named(P_EXPORT, _("Choose the folder to export the text into (o on it)."),
                   _("Export as plain text, the file's name:"), name);
        break;
    }
    case A_QUIT: ui.quit = 1; break;
    case A_COPY:
    case A_COPY_TEXT: copy_clip(0, NULL); break;
    case A_FIND: find_bar(1); break;
    case A_FIND_NEXT:
    case A_FIND_PREV:
        if (!find.bar || !find.in.text[0]) find_bar(1); /* Okular: the find bar, if it is not shown */
        else find_go(a == A_FIND_NEXT ? 1 : -1);
        break;
    case A_ZOOM_IN: case A_ZOOM_OUT: zoom_step(a == A_ZOOM_IN); break;
    case A_ZOOM_100: case A_FIT_WIDTH: case A_FIT_PAGE: case A_FIT_AUTO:
        zoom_to(a == A_FIT_WIDTH ? VL_FIT_WIDTH : a == A_FIT_PAGE ? VL_FIT_PAGE : a == A_FIT_AUTO ? VL_FIT_AUTO : VL_FIXED, 1, ax + aw / 2, ay + ah / 2); break;
    case A_CONTINUOUS: v.current = current_page(); settings.paged = !settings.paged; relayout_middle(); break;
    case A_SINGLE: case A_FACING: case A_FIRST_CENTERED: case A_OVERVIEW:
        v.current = current_page();
        v.facing = settings.facing = a == A_FACING ? VL_FACING : a == A_FIRST_CENTERED ? VL_FIRST_CENTERED : a == A_OVERVIEW ? VL_OVERVIEW : VL_SINGLE;
        relayout_middle(); reflow(0); break;
    case A_ROTATE_RIGHT: case A_ROTATE_LEFT: case A_ROTATE_NONE:
        v.rotate = a == A_ROTATE_NONE ? 0 : (v.rotate + (a == A_ROTATE_RIGHT ? 90 : 270)) % 360; relayout_middle(); break;
    case A_PRESENTATION:
        memset(&pres, 0, sizeof pres);
        if (ptr.drag == D_SCROLL) drag_set(ptr.saved_drag, 0);
        sb.hover = 0;
        pres.on = 1; pres.page = current_page(); pres.overlay_until = base_monotonic() + 2.5; pres.press_link = -1;
        geometry();
        cursor_shape(CURSOR_ARROW);
        ui.dirty = 1; check_stale();
        break;
    case A_INVERT: color_mode(CM_INVERTED); break; /* Okular's color_mode_inverted */
    case A_COLOR_MENU: {
        const char *labels[CM_COUNT + 2] = { _("Normal Colors") };
        for (int k = 0; k < CM_COUNT; k++) labels[k + 1] = _(color_modes[k]);
        labels[CM_COUNT + 1] = _("Configure Color Modes...");
        int k = menu_pick(menu_col(2) + 4, 3, labels, CM_COUNT + 2, settings.invert ? 2u << settings.render_mode : 1u);
        if (k == 0) color_mode(-1);
        else if (k > 0 && k <= CM_COUNT) color_mode(k - 1);
        else if (k == CM_COUNT + 1) {
            enum { N = sizeof color_settings / sizeof color_settings[0] };
            char label[N][64], value[16];
            const char *labels[N];
            for (int c = 0; c < N; c++) {
                const struct color_setting *cfg = &color_settings[c];
                if (cfg->rgb) snprintf(label[c], sizeof label[c], _(cfg->label), *cfg->rgb);
                else snprintf(label[c], sizeof label[c], _(cfg->label), *cfg->number);
                labels[c] = label[c];
            }
            int c = menu_pick(menu_col(2) + 4, 3, labels, N, 0);
            if (c >= 0) {
                const struct color_setting *cfg = &color_settings[c];
                if (cfg->rgb) snprintf(value, sizeof value, "#%06X", *cfg->rgb);
                else snprintf(value, sizeof value, "%d", *cfg->number);
                prompt_open(P_COLOR, _(cfg->question), value, NULL);
                prompt.then = c;
            }
        }
        break;
    }
    case A_CHANGE_COLORS: color_mode(settings.render_mode); break;
    case A_COLUMNS_MENU: {
        static const char *const names[8] = { "1", "2", "3", "4", "5", "6", "7", "8" };
        int k = menu_pick(menu_col(2) + 4, 3, names, 8, 1u << (settings.columns - 1));
        if (k >= 0) {
            settings.columns = k + 1;
            v.current = current_page();
            relayout_middle();
            reflow(0);
        }
        break;
    }
    case A_RTL:
        settings.rtl = !settings.rtl;
        relayout_middle();
        break;
    case A_FONT_UP: case A_FONT_DOWN: reflow(a == A_FONT_UP ? 1 : -1); break;
    case A_PREV_PAGE: case A_NEXT_PAGE: {
        int to = current_page() + (a == A_NEXT_PAGE ? 1 : -1);
        if (to >= 0 && to < doc.pages) go(pos_point(to, 0, -1));
        break;
    }
    case A_FIRST: case A_LAST: {
        struct pos p = pos_point(a == A_FIRST ? 0 : doc.pages - 1, 0, -1);
        if (a == A_LAST) p.ny = 1; /* Okular: the last page's bottom at the top, as far as it goes */
        go(p); break;
    }
    case A_BACK: case A_FORWARD: hist_move(a == A_BACK ? -1 : 1); break;
    case A_GOTO: {
        char q[64];
        /* TRANSLATORS: %d is the total page count. */
        snprintf(q, sizeof q, _("Go to page (1 to %d):"), doc.pages);
        prompt_open(P_GOTO, q, "", NULL);
        break;
    }
    case A_BROWSE: case A_ZOOM_TOOL: case A_AREA_TOOL: case A_TEXT_SELECT: case A_TABLE_TOOL: case A_MAGNIFIER: {
        static const int map[] = { TOOL_BROWSE, TOOL_ZOOM, TOOL_AREA, TOOL_TEXT, TOOL_TABLE, TOOL_MAGNIFIER };
        static const char *const tool_messages[] = {
            [TOOL_TEXT] = N_("Select text"),
            [TOOL_ZOOM] = N_("Select zooming area. Right-click to zoom out."),
            [TOOL_AREA] = N_("Draw a rectangle around the text/graphics to copy."),
            /* TRANSLATORS: Esc is the Escape key; keep it. */
            [TOOL_TABLE] = N_("Draw a rectangle around the table, then click near edges to divide up; press Esc to clear."),
            [TOOL_MAGNIFIER] = N_("Click to see the magnified view."),
        };
        int tool = map[a - A_BROWSE];
        tools_reset(); settings.tool = tool; cursor_shape(CURSOR_ARROW); sel_clear();
        if (tool_messages[tool]) toast(0, "%s", _(tool_messages[tool]));
        changed(); break;
    }
    case A_AREA_COPY:
    case A_AREA_COPY_FLAT:
    case A_AREA_SEARCH:
    case A_AREA_IMAGE_COPY:
    case A_AREA_IMAGE_SAVE: {
        if (a == A_AREA_COPY || a == A_AREA_COPY_FLAT) {
            if (!words.text) return;
            if (a == A_AREA_COPY_FLAT) {
                /* Okular::removeLineBreaks: hyphen joins word, single line break -> space. */
                char *s = words.text;
                size_t n = 0;
                for (size_t i = 0; s[i];) {
                    if (s[i] == '-' && s[i + 1] == '\n') { i += 2; while (s[i] == ' ' || s[i] == '\t') i++; continue; }
                    if (s[i] == '\n' && (i == 0 || s[i - 1] != '\n') && s[i + 1] != '\n') {
                        s[n++] = ' '; i++; while (s[i] == ' ' || s[i] == '\t') i++; continue;
                    }
                    if ((s[i] == ' ' || s[i] == '\t') && n && s[n - 1] == ' ') { i++; continue; }
                    s[n++] = s[i++];
                }
                while (n && (s[n - 1] == ' ' || s[n - 1] == '\n')) n--;
                s[n] = '\0';
                size_t lead = strspn(s, " \n");
                memmove(s, s + lead, n - lead + 1);
            }
            copy_clip(2, words.text);
        } else if (a == A_AREA_SEARCH) {
            if (!words.text) return;
            for (char *c = words.text; *c; c++) if (*c == '\n') *c = ' ';
            find_bar(1);
            ui_edit_reset(&find.in.edit, words.text);
            find_go(1);
        } else if (a == A_AREA_IMAGE_COPY) {
            /* LOCachy's clipboard (base/clipboard.c) carries text only. */
            /* TRANSLATORS: the two %d values are the image width and height in pixels. */
            toast(1, _("The clipboard takes text only: the image [%d x %d] was not copied."), words.x1 - words.x0, words.y1 - words.y0);
        } else if (a == A_AREA_IMAGE_SAVE) {
            int X0 = ax - v.sx + words.x0, Y0 = ay - v.sy + words.y0, X1 = ax - v.sx + words.x1, Y1 = ay - v.sy + words.y1;
            if (!clip_area(&X0, &Y0, &X1, &Y1)) return;
            free(capture.px);
            capture.px = malloc(sizeof *capture.px * (size_t)(X1 - X0) * (size_t)(Y1 - Y0));
            if (!capture.px) return;
            capture.x0 = X0; capture.y0 = Y0; capture.w = X1 - X0; capture.h = Y1 - Y0;
            /* Export padding outside pages is independent of the desktop color. */
            for (size_t k = 0; k < (size_t)capture.w * (size_t)capture.h; k++) capture.px[k] = 0x2E3238;
            capture.on = 1; draw(); capture.on = 0;
            /* TRANSLATORS: o is the key in the file manager; keep it. */
            if (!save_named(P_IMAGE, _("Choose the folder to save the image into (o on it)."),
                            _("Save the image as:"), "selection.png")) toast(1, "%s", _("File not saved."));
        }
        break;
    }
    case A_TABLE_COPY: { char *t = table_text(); if (t) copy_clip(0, t); free(t); break; }
    case A_TRIM_MARGINS: case A_TRIM_SELECTION: {
        struct anchor at = anchor_at(ax + aw / 2, ay + ah / 2);
        if (ptr.drag == D_TRIM) drag_set(D_NONE, 0);
        int sel_on = a == A_TRIM_SELECTION && !trim.selection;
        memset(&trim, 0, sizeof trim);
        if (a == A_TRIM_MARGINS) settings.trim_margins = !settings.trim_margins;
        else { trim.selection = trim.picking = sel_on; settings.trim_margins = 0; if (sel_on) toast(0, "%s", _("Draw a rectangle on the page to trim to selection. Escape cancels.")); }
        sel_clear(); pix_flush(); relayout_keep(&at, 0); changed();
        break;
    }
    case A_SIDEBAR: sidebar(!settings.sidebar); break;
    case A_GAL_BROWSE: gal_browse(); break;
    case A_GAL_VIEW: if (gal.on && gal.sel >= gal.nitem) gal_activate(gal.sel); break;
    case A_SORT_MENU: {
        /* In VIEW_SORT_NAME, _DATE, _SIZE's order, then Descending. */
        const char *const labels[4] = { _("Name"), _("Date"), _("Size"), _("Descending") };
        int pick = menu_pick(menu_col(2) + 4, 3, labels, 4, 1u << settings.sort | (settings.sort_desc ? 8u : 0));
        if (pick < 0) return;
        if (pick <= 2) settings.sort = pick;
        else settings.sort_desc = !settings.sort_desc;
        changed();
        char want[NAME_MAX + 1] = "";
        int k = gal.on ? gal.sel : gal.nitem + current_page();
        if (k < gal.nitem && k < (gal.nitem + (doc.open && gal.name ? (doc.pages < gal.nname ? doc.pages : gal.nname) : 0))) snprintf(want, sizeof want, "%s", gal.item[k].name);
        else if (gal.name && k - gal.nitem < gal.nname && gal.name[k - gal.nitem]) snprintf(want, sizeof want, "%s", gal.name[k - gal.nitem]);
        if (gal.folder && !doc.open) {
            gal_list(gal.dir);
            for (int i = 0; i < gal.nitem; i++) if (!strcmp(gal.item[i].name, want)) gal.sel = i;
            ui.dirty = 1;
        } else if (doc.open && (gal.folder || gal.name)) {
            char path[PATH_MAX];
            snprintf(path, sizeof path, "%s", doc.path);
            gal_go(path, want, gal.on ? 1 : -1);
        }
        break;
    }
    case A_INFO_PANEL:
        if (settings.sidebar && ui.tab == TAB_INFO) sidebar(0);
        else { ui.tab = TAB_INFO; if (!settings.sidebar) sidebar(1); ui.dirty = 1; }
        break;
    case A_FOLLOW_LINK: follow_link(ctx.page, ctx.link); break;
    case A_COPY_LINK:
        if (ctx.page >= 0 && ctx.link >= 0 && ctx.link < doc.page[ctx.page].nlink) copy_clip(2, doc.page[ctx.page].link[ctx.link].uri);
        break;
    case A_SAVE:
        if (pdf_modified() && !pdf_writes) {
            struct view_save direct = { .job = job_at(J_PDF_WRITE, VIEW_PDF_WRITE, -1) };
            save_step(&direct, SAVE_WRITE, NULL);
        }
        break;
    case A_SAVE_AS:
        /* TRANSLATORS: o is the key in the file manager; keep it. */
        save_named(P_PDF_SAVE_AS, _("Choose the folder to save the document into (o on it)."),
                   _("Save As, the file's name:"), basename(doc.path));
        break;
    case A_UNDO:
    case A_REDO:
        if (!pdf_on()) break;
        if (!(pdf.flags & (a == A_UNDO ? VIEW_PDF_CAN_UNDO : VIEW_PDF_CAN_REDO)))
            toast(0, "%s", a == A_UNDO ? _("There is nothing to undo.") : _("There is nothing to redo."));
        else { struct job j = job_at(J_PDF_EDIT, a == A_UNDO ? VIEW_PDF_UNDO : VIEW_PDF_REDO, -1); push_job(&j, 0); }
        break;
    case A_ANNOTATE:
        if (!pdf_on()) { toast(0, "%s", _("Annotations can be added to PDF documents.")); break; }
        pdf.toolbar = !pdf.toolbar;
        pdf_cancel_drag();
        if (!pdf.toolbar) pdf.tool = T_NONE;
        else if (settings.tool != TOOL_BROWSE) do_action(A_BROWSE); /* Okular: annotating is in Browse */
        refresh();
        break;
    case A_SHOW_FORMS:
        if (!(pdf.flags & VIEW_PDF_HAS_FORMS)) { toast(0, "%s", _("This document has no forms.")); break; }
        pdf.forms = !pdf.forms;
        if (!pdf.forms) pdf.fobject = 0;
        if (pdf.closed_bars & PDF_BAR_FORMS) { pdf.closed_bars &= ~PDF_BAR_FORMS; refresh(); }
        ui.dirty = 1;
        break;
    case A_ANNOT_OPEN: edit_selected(E_CONTENTS); break;
    case A_ANNOT_COPY: { const struct view_annot *s = selected(); if (s && s->contents[0]) copy_clip(0, s->contents); break; }
    case A_ANNOT_DELETE: {
        const struct view_annot *a = selected();
        if (!a) break;
        if (!annot_can(a, 0)) { toast(1, "%s", _("This annotation cannot be deleted.")); break; }
        struct job j = pdf_edit(VIEW_PDF_DELETE, pdf.spage, a->object, a->generation, 0, NULL, 0, 0, 0, 0, NULL);
        push_job(&j, 0);
        break;
    }
    case A_ANNOT_PROPERTIES: pdf_style_menu(ptr.x / cw, (ptr.y - top) / ch, -1); break;
    default: break;
    }
}

static void choose_tool(int t);
static int field_key(int key, int mods);
static const struct view_field *focused_field(int *page, int *index);
static void focus_field(int page, const struct view_field *f);

static void key_doc(int key, int mods)
{
    int shift = mods & KEYS_SHIFT, act = key_action(key, mods);
    if (pdf_on()) {
        if (act == ACT_CANCEL && !mods) {
            if ((ptr.drag == D_SCROLL ? ptr.saved_drag : ptr.drag) >= D_DRAW) pdf_cancel_drag();
            else if (pdf.tool) pdf.tool = T_NONE; /* Okular: Esc stops annotating */
            else if (pdf.sobject) select_annot(0, NULL);
            else if (pdf.fobject) pdf.fobject = 0;
            else goto document_keys;
            ui.dirty = 1; return;
        }
        if (act == ACT_DELETE && pdf.sobject) { do_action(A_ANNOT_DELETE); return; }
        if (pdf.toolbar && !mods && key >= '1' && key <= '9') { choose_tool(key - '0'); return; }
        if (pdf.forms && (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD)) {
            int dir = act == ACT_PREV_FIELD ? -1 : 1, count = 0, at = -1, fpage = -1, findex = -1;
            focused_field(&fpage, &findex);
            for (int i = 0; i < doc.pages; i++)
                for (int k = 0; k < doc.page[i].nfield; k++) {
                    const struct view_field *f = &doc.page[i].field[k];
                    if (f->readonly || f->type == VIEW_FIELD_OTHER) continue;
                    if (i == fpage && k == findex) at = count;
                    count++;
                }
            if (!count) { toast(0, "%s", _("No fields to fill in yet.")); return; }
            int want = at < 0 ? (dir > 0 ? 0 : count - 1) : ((at + dir) % count + count) % count;
            for (int i = 0, n = 0; i < doc.pages; i++)
                for (int k = 0; k < doc.page[i].nfield; k++) {
                    const struct view_field *f = &doc.page[i].field[k];
                    if (f->readonly || f->type == VIEW_FIELD_OTHER) continue;
                    if (n++ == want) { focus_field(i, f); return; }
                }
            return;
        }
        if (pdf.forms && pdf.fobject && field_key(key, mods)) return;
    }
document_keys:;
    if (act == ACT_UP && gal_able(0)) { /* Gwenview's Up in View mode: Browse */
        gal_browse();
        return;
    }
    if (mods & (KEYS_CTRL | KEYS_ALT)) return;
    if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) {
        if (side_cols && doc.open) {
            ui.focus = FOCUS_SIDEBAR;
            ui.dirty = 1;
        }
        return;
    }
    if (act == ACT_CANCEL) {
        if (trim.picking) do_action(A_TRIM_SELECTION);
        else if (find.bar) find_bar(0);
        else if (table.on && table.guessed) { /* Okular: the guessed dividers first, then the table */
            table.ncols = table.nrows = table.guessed = 0;
            ui.dirty = 1;
        } else if (table.on) table_clear();
        else if (sel.active || ptr.drag == D_TEXT) sel_clear();
        else if (gal_able(0)) gal_browse(); /* Gwenview's Browse, Esc */
        return;
    }
    if (gal_able(1)) {
        /* Gwenview's View mode: F toggles Zoom to Fit (else 100%), Home and End
         * the first and the last image. */
        if (key == 'f') {
            zoom_to(v.mode == VL_FIT_PAGE ? VL_FIXED : VL_FIT_PAGE, 1, ax + aw / 2, ay + ah / 2);
            return;
        }
        if (key == K_BOL || key == K_EOL) {
            do_action(key == K_BOL ? A_FIRST : A_LAST);
            return;
        }
    }
    switch (key) {
    case ' ': screen_step(shift ? -1 : 1); break;
    case K_PGDN: screen_step(1); break;
    case K_PGUP:
    case '\b': screen_step(-1); break;
    case K_DOWN: case K_UP: case 'j': case 'J': case 'k': case 'K': {
        if ((key == K_DOWN || key == K_UP) && shift) break; /* Shift+Down is Okular's auto scroll. */
        int steps = key == 'J' ? 10 : key == 'K' ? -10 : key == K_UP || key == 'k' ? -1 : 1;
        scroll_by(0, (int)lround(100 * scale * steps));
        break;
    }
    case K_LEFT: case 'h': case 'H':
    case K_RIGHT: case 'l': case 'L':
        if (doc.open) {
            int dir = (key == K_LEFT || key == 'h' || key == 'H') ? -1 : 1;
            int steps = (key == 'H' || key == 'L') ? 10 : 1;
            if (doc.full_w > aw) scroll_by((int)lround(20 * scale * steps) * dir, 0);
            else go(pos_point(current_page() + dir * vl_grid(params(), doc.pages).cols, 0, -1));
        }
        break;
    case '<': do_action(A_FONT_DOWN); break;
    case '>': do_action(A_FONT_UP); break;
    case '/': do_action(A_FIND); break;
    }
}



static void cursor_shape(int shape)
{
    if (shape != ui.cursor) {
        ui.cursor = shape;
        screen_cursor(shape);
    }
}



static void table_clear(void)
{
    if (table.on) ui.dirty = 1;
    memset(&table, 0, sizeof table);
}



/* The text of the words in a rectangle (content pixels): central, Okular's
 * CentralPixelTextAreaInclusionBehaviour (Table), else any of their pixels. */
static char *words_text(int x0, int y0, int x1, int y1, int central, int lines)
{
    size_t total = 1;
    for (int k = 0; k < words.n; k++) total += strlen(words.w[k].text ? words.w[k].text : "") + 1;
    char *out = malloc(total);
    if (!out) return NULL;
    size_t n = 0;
    const struct word *last = NULL;
    for (int k = 0; k < words.n; k++) {
        const struct word *w = &words.w[k];
        struct pixel_rect b = screen_box(w->page, w->x0, w->y0, w->x1, w->y1);
        int bx0 = b.x0 - ax + v.sx, bx1 = b.x1 - ax + v.sx;
        int by0 = b.y0 - ay + v.sy, by1 = b.y1 - ay + v.sy;
        int in = central ? (bx0 + bx1) / 2 >= x0 && (bx0 + bx1) / 2 < x1 && (by0 + by1) / 2 >= y0 && (by0 + by1) / 2 < y1
                         : bx0 < x1 && bx1 > x0 && by0 < y1 && by1 > y0;
        if (!in || !w->text) continue;
        if (last) out[n++] = lines && (last->page != w->page || last->line != w->line) ? '\n' : ' ';
        memcpy(out + n, w->text, strlen(w->text));
        n += strlen(w->text);
        last = w;
    }
    out[n] = '\0';
    return out;
}

/* Copy text (NULL: current selection) to clipboard (0), primary (1), or both (2). */
static void copy_clip(int mode, const char *text)
{
    char *owned = NULL;
    size_t len = text ? strlen(text) : 0;
    if (!text) text = owned = sel_text(&len);
    if (text && len) {
        int status = clipboard_set(mode == 1, text, len);
        if (mode == 2 && (status == CLIPBOARD_OK || status == CLIPBOARD_TRUNCATED || status == CLIPBOARD_TERMINAL_ONLY)) {
            int primary = clipboard_set(1, text, len);
            if (primary != CLIPBOARD_OK) status = primary;
        }
        line_notice(status, NULL, NULL);
    }
    free(owned);
}

/* Okular's popup after an Area Selection: the text (if the document has
 * some) to the clipboard, with or without line breaks, or searched for; the
 * picture to the clipboard or a file. */
static void area_menu(void)
{
    char title_text[64], title_image[64], search[160];
    struct ui_command it[8];
    int n = 0, w = words.x1 - words.x0, h = words.y1 - words.y0;
    free(words.text);
    words.text = words_text(words.x0, words.y0, words.x1, words.y1, 0, 1);
    int chars = words.text ? utf8_count(words.text) : 0;
    if (chars) {
        snprintf(title_text, sizeof title_text, P_("Text (1 character)", "Text (%d characters)", (unsigned long)chars), chars);
        it[n++] = (struct ui_command){ .name = title_text, .id = A_NONE };
        it[n++] = (struct ui_command){ .name = _("Copy to Clipboard"), .id = A_AREA_COPY };
        it[n++] = (struct ui_command){ .name = _("Copy Text (Without line breaks)"), .id = A_AREA_COPY_FLAT };
        char shown[96];
        fit(shown, sizeof shown, words.text, 21); /* searchTextPreviewLength */
        /* TRANSLATORS: %s is the selected text preview. */
        snprintf(search, sizeof search, chars > 21 ? _("Search for '%s...' in this document") :
                 _("Search for '%s' in this document"), shown);
        it[n++] = (struct ui_command){ .name = search, .id = A_AREA_SEARCH };
    }
    /* TRANSLATORS: the two %d values are the image width and height in pixels. */
    snprintf(title_image, sizeof title_image, _("Image (%d x %d pixels)"), w, h);
    it[n++] = (struct ui_command){ .name = title_image, .id = A_NONE };
    it[n++] = (struct ui_command){ .name = _("Copy to Clipboard"), .id = A_AREA_IMAGE_COPY };
    it[n++] = (struct ui_command){ .name = _("Save to File..."), .id = A_AREA_IMAGE_SAVE };
    int a = run_menu((ptr.x + cw - 1) / cw, (ptr.y - top) / ch + 1, it, n);
    if (rsel.prev_tool >= 0) { /* came from Browse's right button: back to it */
        settings.tool = rsel.prev_tool;
        rsel.prev_tool = -1;
    }
    do_action(a);
    ui.dirty = 1;
}

/* Okular's guessTableDividers: a divider in each gap between the words
 * (and between the rectangle's parts), across and down. */
struct tick { double at; int d; };

static int by_tick(const void *a, const void *b)
{
    const struct tick *x = a, *y = b;
    return x->at < y->at ? -1 : x->at > y->at ? 1 : x->d - y->d;
}

/* Okular's getTableContents (its text): cells a tab apart, rows a line. */
static char *table_text(void)
{
    double xs[TABLE_LINES + 2], ys[TABLE_LINES + 2];
    int nx = 0, ny = 0;
    xs[nx++] = 0;
    for (int k = 0; k < table.ncols; k++) xs[nx++] = table.cols[k];
    xs[nx++] = 1;
    ys[ny++] = 0;
    for (int k = 0; k < table.nrows; k++) ys[ny++] = table.rows[k];
    ys[ny++] = 1;
    char *out = NULL;
    size_t size = 0;
    FILE *m = open_memstream(&out, &size);
    if (!m) return NULL;
    double W_ = table.x1 - table.x0, H_ = table.y1 - table.y0;
    for (int r = 0; r + 1 < ny; r++) {
        for (int c = 0; c + 1 < nx; c++) {
            if (c) fputc('\t', m);
            int x0 = table.x0 + (int)lround(xs[c] * W_), x1 = table.x0 + (int)lround(xs[c + 1] * W_);
            int y0 = table.y0 + (int)lround(ys[r] * H_), y1 = table.y0 + (int)lround(ys[r + 1] * H_);
            char *t = words_text(x0, y0, x1, y1, 1, 0);
            if (t) fputs(t, m);
            free(t);
        }
        fputc('\n', m);
    }
    fclose(m);
    return out;
}

static void table_ready(void)
{
    int n = 2 * words.n + 4 * table.nparts + 4;
    struct tick *c = calloc((size_t)n, sizeof *c), *r = calloc((size_t)n, sizeof *r);
    struct tick *cs = calloc((size_t)n, sizeof *cs), *rs = calloc((size_t)n, sizeof *rs);
    double W_ = table.x1 - table.x0, H_ = table.y1 - table.y0;
    int nc = 0, nr = 0, ncs = 0, nrs = 0;
    table.ncols = table.nrows = 0;
    if (c && r && cs && rs) {
        for (int k = 0; k < table.nparts; k++) {
            cs[ncs++] = (struct tick){ (table.part[k][0] - table.x0) / W_, +1 };
            cs[ncs++] = (struct tick){ (table.part[k][2] - table.x0) / W_, -1 };
            rs[nrs++] = (struct tick){ (table.part[k][1] - table.y0) / H_, +1 };
            rs[nrs++] = (struct tick){ (table.part[k][3] - table.y0) / H_, -1 };
        }
        for (int k = 0; k < words.n; k++) {
            const struct word *w = &words.w[k];
            struct pixel_rect b = screen_box(w->page, w->x0, w->y0, w->x1, w->y1);
            int x0 = b.x0 - ax + v.sx, x1 = b.x1 - ax + v.sx;
            int y0 = b.y0 - ay + v.sy, y1 = b.y1 - ay + v.sy;
            int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
            if (cx < table.x0 || cx >= table.x1 || cy < table.y0 || cy >= table.y1 || !words.w[k].text || !words.w[k].text[0]) continue;
            c[nc++] = (struct tick){ (x0 - table.x0) / W_, +1 };
            c[nc++] = (struct tick){ (x1 - table.x0) / W_, -1 };
            r[nr++] = (struct tick){ (y0 - table.y0) / H_, +1 };
            r[nr++] = (struct tick){ (y1 - table.y0) / H_, -1 };
        }
        for (int axis = 0; axis < 2; axis++) {
            struct tick *s = axis ? rs : cs, *t = axis ? r : c;
            int ns = axis ? nrs : ncs, nt = axis ? nr : nc;
            int *count = axis ? &table.nrows : &table.ncols;
            double *lines = axis ? table.rows : table.cols;
            qsort(s, (size_t)ns, sizeof *s, by_tick);
            for (int i = 0, tally = 0; i + 1 < ns; i++) {
                tally += s[i].d;
                if (!tally && s[i + 1].at != s[i].at) {
                    t[nt++] = (struct tick){ s[i].at, +1 };
                    t[nt++] = (struct tick){ s[i + 1].at, -1 };
                }
            }
            qsort(t, (size_t)nt, sizeof *t, by_tick);
            for (int i = 0, tally = 0; i < nt; i++) {
                tally += t[i].d;
                if (tally == 0 && i + 1 < nt && t[i + 1].at != t[i].at && *count < TABLE_LINES) {
                    lines[(*count)++] = (t[i].at + t[i + 1].at) / 2;
                    table.guessed = 1;
                }
            }
        }
    }
    free(c); free(r); free(cs); free(rs);
    ui.dirty = 1;
    /* To the primary selection on release (Okular's QClipboard::Selection). */
    char *t = table_text();
    if (t) copy_clip(1, t);
    free(t);
}

/* The magnifier: around the pointer, the page under it at ten times. */
static void mag_ask(void)
{
    if (ptr.drag != D_MAG || mag.asked || mag.page < 0) return;
    double z = MAG_SCALE * z100, ix, iy;
    vl_point_to_item(v.rotate, doc.pw[mag.page], doc.ph[mag.page], z, mag.px, mag.py, &ix, &iy);
    float rw, rh;
    vl_rotated(v.rotate, doc.pw[mag.page], doc.ph[mag.page], &rw, &rh);
    int W_ = (int)(rw * z + .5), H_ = (int)(rh * z + .5);
    int x0 = (int)lround(ix) - mag.w / 2, y0 = (int)lround(iy) - mag.h / 2;
    int cx0 = base_clamp(x0, 0, W_ - 1), cy0 = base_clamp(y0, 0, H_ - 1);
    int cx1 = base_clamp(x0 + mag.w, 1, W_), cy1 = base_clamp(y0 + mag.h, 1, H_);
    if (cx1 <= cx0 || cy1 <= cy0) return;
    struct job j = job_at(J_MAGNIFY, VIEW_RENDER, mag.page);
    j.req.zoom = (float)z; j.req.rotate = v.rotate;
    j.req.x = cx0; j.req.y = cy0; j.req.w = cx1 - cx0; j.req.h = cy1 - cy0;
    if (settings.invert && settings.render_mode == CM_PAPER) j.req.paper = VIEW_PAPER | settings.paper;
    j.tx = cx0 - x0; j.ty = cy0 - y0; j.rotate = mag.seq;
    push_job(&j, 1); mag.asked = 1;
}

static void mag_move(int X, int Y)
{
    double px, py;
    int page = page_point(X, Y, 0, &px, &py), sx = 0, sy = 0, w = mag.w / 2, h = mag.h / 2;
    if (X - w < ax && v.sx > 0) sx = X - w - ax - w;
    if (Y - h < ay && v.sy > 0) sy = Y - h - ay - h;
    if (X + w > ax + aw && v.sx < doc.full_w - aw) sx = X + 2 * w - (ax + aw);
    if (Y + h > ay + ah && v.sy < doc.full_h - ah) sy = Y + 2 * h - (ay + ah);
    if (sx || sy) {
        int cx = X + sx - ax + v.sx, cy = Y + sy - ay + v.sy;
        if (cx < v.sx) v.sx = cx; else if (cx >= v.sx + aw) v.sx = cx - aw + 1;
        if (cy < v.sy) v.sy = cy; else if (cy >= v.sy + ah) v.sy = cy - ah + 1;
        clamp_scroll(); changed();
    }
    mag.X = X; mag.Y = Y;
    if (page >= 0) { mag.page = page; mag.px = px; mag.py = py; mag.seq++; mag_ask(); }
    ui.dirty = 1;
}

/* Where the magnifier is drawn: its top left, within the area. */
static void mag_place(int *x, int *y)
{
    *x = base_clamp(mag.X - mag.w / 2, ax, ax + aw - mag.w - 1 > ax ? ax + aw - mag.w - 1 : ax);
    *y = base_clamp(mag.Y - mag.h / 2, ay, ay + ah - mag.h - 1 > ay ? ay + ah - mag.h - 1 : ay);
}

/* A tool chosen: what the others were doing ends (pageview.cpp slotSetMouse...). */
static void tools_reset(void)
{
    if (ptr.drag == D_RECT || ptr.drag == D_MAG) drag_set(D_NONE, 0);
    rsel.prev_tool = -1;
    for (int k = 0; k < words.n; k++) free(words.w[k].text);
    free(words.w); free(words.text); memset(&words, 0, sizeof words);
    table_clear();
}



/* A click on what was drawn to be clicked. */
static void gal_size(int size) { settings.thumbnail_size = base_clamp(size, GAL_SIZE_MIN, GAL_SIZE_MAX); gal_place(1); changed(); }


static void click(int id, const struct pointer_event *e)
{
    if (id == HIT_GAL_SMALLER || id == HIT_GAL_LARGER) gal_size(settings.thumbnail_size + (id == HIT_GAL_LARGER ? GAL_STEP : -GAL_STEP));
    else if (id == HIT_MODE) gal_browse();
    else if (id == HIT_MODE + 1) { if (gal.on && gal.sel >= gal.nitem) gal_activate(gal.sel); }
    else if (id == HIT_INFO_MORE) gal.info_more = !gal.info_more;
    else if (id >= HIT_PDF_TOOL && id < HIT_PDF_TOOL + T_COUNT) choose_tool(id - HIT_PDF_TOOL);
    else if (id >= HIT_PDF_SET && id < HIT_PDF_SET + 6) pdf_style_menu(e->col, e->row + 1, id - HIT_PDF_SET);
    else if (id >= HIT_PDF_BAR && id < HIT_PDF_BAR + 4) {
        if (id == HIT_PDF_BAR + 0) do_action(A_SHOW_FORMS);
        else if (id == HIT_PDF_BAR + 2) { if (!settings.sidebar) sidebar(1); ui.tab = TAB_SIGNATURES; ui.focus = FOCUS_SIDEBAR; }
        else { pdf.closed_bars |= id == HIT_PDF_BAR + 1 ? PDF_BAR_FORMS : PDF_BAR_SIG; refresh(); }
    } else if (id >= HIT_TOC && id < HIT_PDF_SIG + 500000) sidebar_event(SIDE_CLICK, id, 0);
    else if (id >= HIT_CLOSE_TAB && id < HIT_CLOSE_TAB + TABS_MAX) {
        int index = id - HIT_CLOSE_TAB;
        if (pdf_guard(A_CLOSE_TAB, index)) return;
        if (index != tabs.current) tab_switch(index);
        tab_close();
    } else if (id >= HIT_DOCUMENT_TAB && id < HIT_DOCUMENT_TAB + TABS_MAX) tab_switch(id - HIT_DOCUMENT_TAB);
    else if (id >= HIT_LIST) { if (id == HIT_LIST + 0) save_named(P_SAVE, NULL, NULL, NULL); else list_close(); }
    else if (id == HIT_FIND_INPUT || id == HIT_PROMPT_INPUT) {
        struct line *l = id == HIT_FIND_INPUT ? &find.in : &prompt.in;
        ui.focus = id == HIT_FIND_INPUT ? FOCUS_FIND : FOCUS_PROMPT;
        struct ui_input in = { .key = K_POINTER, .mods = keys_modifiers(), .pointer_kind = UI_POINTER_PRESS, .pointer.event = e };
        if (e->button == BTN_LEFT && e->clicks >= 2) { l->edit.anchor = 0; l->edit.caret = strlen(l->text); }
        else bottom_edit(id == HIT_FIND_INPUT ? INPUT_FIND : INPUT_PROMPT, &in, NULL);
    } else if (id >= HIT_FIND) { if (id == HIT_FIND + 2) find_bar(0); else find_go(id == HIT_FIND + 0 ? 1 : -1); }
    else if (id >= HIT_TAB) { ui.focus = FOCUS_SIDEBAR; ui.tab = id - HIT_TAB; }
    else if (id == HIT_SIDEBAR || id == HIT_GOTO) do_action(id == HIT_SIDEBAR ? A_SIDEBAR : A_GOTO);
    else if (id == HIT_ZOOM) {
        char lines[18][32];
        const char *ptrs[18];
        snprintf(lines[0], sizeof lines[0], "%s", _("Fit Width"));
        snprintf(lines[1], sizeof lines[1], "%s", _("Fit Page"));
        for (int k = 0; k < 16; k++) snprintf(lines[k + 2], sizeof lines[k + 2], "%g%%", vl_zoom_values[k] * 100);
        for (int k = 0; k < 18; k++) ptrs[k] = lines[k];
        int k = menu_pick(e->col, 2, ptrs, 18, 0);
        if (k >= 0) zoom_to(k == 0 ? VL_FIT_WIDTH : k == 1 ? VL_FIT_PAGE : VL_FIXED, k >= 2 ? vl_zoom_values[k - 2] : 1, ax + aw / 2, ay + ah / 2);
    } else if (id >= HIT_MENU) run_menu(0, 0, NULL, id - HIT_MENU);
    ui.dirty = 1;
}

static void add_point(double x, double y);
static void constrained(double *bx, double *by);
static struct view_rect drag_rect(void);
static void field_activate(int page, int index);
static int pdf_allow(int fill);
static int annot_at(int page, double px, double py);
static struct view_rect annot_rect(const struct view_annot *a);
static void pointer(const struct pointer_event *e)
{
    int release = e->button && !e->pressed && e->button == ptr.button;
    if (e->cancelled) {
        /* Cancelling a grab is not a successful click. Pending vertices
         * are not owned by a held button and retain their preview. */
        if (e->button == BTN_LEFT) {
            find.in.edit.dragging = prompt.in.edit.dragging = 0;
            ptr.press_page = ptr.press_link = pres.press_link = -1;
            if (pres.press > 0) pres.press = 0;
        } else if (e->button == BTN_RIGHT && pres.press < 0) pres.press = 0;
        if (!ptr.button || e->button != ptr.button || ptr.drag >= D_LINE) return;
        if (ptr.drag == D_TEXT) sel.started = sel.final = 0;
        else if (ptr.drag == D_SELECT) { pdf.bx = pdf.ax; pdf.by = pdf.ay; }
        else if (ptr.drag == D_RECT) { if (rsel.prev_tool >= 0) settings.tool = rsel.prev_tool; rsel.prev_tool = -1; }
        if (ptr.drag >= D_SELECT) pdf_cancel_drag();
        else drag_set(ptr.drag == D_SCROLL ? ptr.saved_drag : D_NONE, 0);
        ui.dirty = 1;
        return;
    }
    enum input_owner owner = input_owner();
    if (owner == INPUT_PRESENTATION) { pres_pointer(e); return; }
    int mods = keys_modifiers(), page, id = ui_hit_at(e->col, e->row);
    int in_area = e->x >= ax && e->x < ax + aw && e->y >= ay && e->y < ay + ah;
    int motion = !e->button && !e->wheel && !e->hwheel && !e->gesture;
    double px, py;
    ptr.x = e->x; ptr.y = e->y;
    if (!in_area || prompt.kind || list.kind || gal.on) cursor_shape(CURSOR_ARROW);
    /* The focused line editor owns its own standard UI drag. */
    if (prompt.in.edit.dragging || find.in.edit.dragging) {
        if (motion || (e->button == BTN_LEFT && !e->pressed)) {
            struct ui_input in = { .key = K_POINTER, .mods = mods, .pointer.event = e,
                .pointer_kind = motion ? UI_POINTER_MOTION : UI_POINTER_RELEASE };
            bottom_edit(prompt.in.edit.dragging ? INPUT_PROMPT : INPUT_FIND, &in, NULL);
            ui.dirty = 1;
        }
        return;
    }
    if (owner == INPUT_CONFIRM || owner == INPUT_PROMPT) {
        if (owner == INPUT_PROMPT && id == HIT_PROMPT_INPUT && e->row == nrows - 1 && e->pressed &&
            (e->button == BTN_LEFT || e->button == BTN_MIDDLE)) click(id, e);
        return;
    }
    if (find.bar && id == HIT_FIND_INPUT && e->pressed && (e->button == BTN_LEFT || e->button == BTN_MIDDLE) &&
        (ptr.drag == D_NONE || ptr.drag >= D_LINE) && owner != INPUT_LIST) { click(id, e); return; }
    if (owner == INPUT_LIST) {
        if (e->pressed && e->button == BTN_LEFT && id >= HIT_LIST && id < HIT_LIST + 2) click(id, e);
        else if (e->wheel || id >= HIT_LINE) {
            enum ui_pointer_kind kind = e->wheel ? UI_POINTER_SCROLL : !e->pressed || e->button != BTN_LEFT ? UI_POINTER_NONE :
                                        e->clicks == 2 ? UI_POINTER_DOUBLE : UI_POINTER_CLICK;
            if (ui_list_step(&list.rows, &(struct ui_input){ .pointer_kind = kind, .pointer = { .event = e, .hit = id } })) {
                if (kind == UI_POINTER_DOUBLE && list.kind == L_EMBEDDED) save_named(P_SAVE, NULL, NULL, NULL);
                ui.dirty = 1;
            }
        }
        return;
    }
    struct scroll_model model = scroll_model();
    struct ui_scrollbar_geom g = sb_geom(model);
    int in_sb = scroll_w > 0 && e->x >= ax + aw && e->x < ax + aw + scroll_w && e->y >= ay && e->y < ay + ah;
    if ((in_sb && g.max > 0) != sb.hover) { sb.hover = in_sb && g.max > 0; ui.dirty = 1; }
    if (ptr.drag == D_SCROLL) {
        cursor_shape(CURSOR_ARROW);
        if (motion || release) sb_apply(model, ui_scrollbar_drag_move(&sb.drag, &g, e->y));
        if (release) { drag_set(ptr.saved_drag, 0); ui.dirty = 1; state_save(); }
        return;
    }
    if (in_sb) {
        cursor_shape(CURSOR_ARROW);
        if (e->wheel && g.max > 0) {
            if (!gal.on) goto document_wheel;
            gal.top -= model.cell * e->wheel; gal_place(0); check_stale(); ui.dirty = 1;
            return;
        }
        if (ptr.drag == D_RIGHT && e->button == BTN_RIGHT && !e->pressed) { drag_set(D_NONE, 0); return; }
        if (ptr.drag == D_NONE || ptr.drag == D_RIGHT || ptr.drag >= D_LINE) {
            if (e->button == BTN_LEFT && e->pressed && g.max > 0) {
                enum drag_mode resume = ptr.drag >= D_LINE ? ptr.drag : D_NONE;
                int np = ui_scrollbar_drag_begin(&sb.drag, &g, e->y, model.pos);
                drag_set(D_SCROLL, BTN_LEFT); ptr.saved_drag = resume; sb_apply(model, np); ui.dirty = 1;
            }
            return;
        }
    }
    if (gal.on) {
        struct gallery_layout gl = gallery_layout();
        if (e->gesture == GESTURE_PINCH) { if (e->scale > 0) gal_size((int)lround(settings.thumbnail_size * e->scale)); return; }
        if (e->wheel) {
            /* Ctrl: the thumbnails' size, 4 pixels a step (thumbnailview.cpp). */
            if (mods & KEYS_CTRL) gal_size(settings.thumbnail_size + GAL_WHEEL * e->wheel);
            else { gal.top -= gl.h * e->wheel; gal_place(0); check_stale(); }
            ui.dirty = 1; return;
        }
        if (e->pressed && e->button == BTN_LEFT) {
            if (in_area && e->x - ax < gl.cols * gl.w) {
                int k = (e->y - ay + gal.top) / gl.h * gl.cols + (e->x - ax) / gl.w;
                if (k < gl.count) { gal.sel = k; ui.focus = FOCUS_DOC; if (e->clicks == 2) gal_activate(k); ui.dirty = 1; }
            } else if ((id >= HIT_GAL_SMALLER && id <= HIT_MODE + 1) || (id >= HIT_MENU && id < HIT_MENU + MENUS)) click(id, e);
        }
        return;
    }
    switch (ptr.drag) {
    case D_SPLIT:
        if (motion || release) {
            struct anchor a = anchor_at(ax + aw / 2, ay + ah / 2);
            settings.side_width = base_clamp((int)lround((e->x - ptr.split_offset) / scale), 90, 600);
            relayout_keep(&a, 1); reflow(0); changed();
        }
        if (release) { drag_set(D_NONE, 0); state_save(); }
        return;
    case D_TRIM:
        if (motion || release) { point_clamped(trim.page, e->x, e->y, &trim.xb, &trim.yb); ui.dirty = 1; }
        if (release) {
            drag_set(D_NONE, 0);
            if (page_point(e->x, e->y, 0, &px, &py) != trim.page || fabs(trim.xa - trim.xb) < 1 || fabs(trim.ya - trim.yb) < 1) return;
            trim.box = (struct vl_crop){ fmin(trim.xa, trim.xb) / doc.pw[trim.page], fmin(trim.ya, trim.yb) / doc.ph[trim.page],
                                         fmax(trim.xa, trim.xb) / doc.pw[trim.page], fmax(trim.ya, trim.yb) / doc.ph[trim.page] };
            struct anchor a = anchor_at(ax + aw / 2, ay + ah / 2);
            trim.picking = 0; pix_flush(); relayout_keep(&a, 0); changed(); ui.toast[0] = 0;
        }
        return;
    case D_MIDDLE:
        if (release) drag_set(D_NONE, 0);
        else if (motion && e->y != ptr.last_y) {
            /* Okular's continuous zoom: up zooms in. */
            zoom_to(VL_FIXED, zoom_now() * (1 + (ptr.last_y - e->y) / (500.0 * scale)), ax + aw / 2, ay + ah / 2);
            ptr.last_y = e->y;
        }
        return;
    case D_PAN: case D_TEXT:
        if (release) {
            if (ptr.drag == D_TEXT && sel.started) {
                drag_set(D_NONE, 0); sel.final = 1;
                if (!sel.pending && !sel.round && !sel.waiting) { sel.final = 0; copy_clip(1, NULL); }
            } else {
                int k = link_at(e->x, e->y, &page);
                int follow = ptr.moved < 10 * scale && k >= 0 && k == ptr.press_link && page == ptr.press_page;
                drag_set(D_NONE, 0);
                if (follow) follow_link(page, k);
            }
        } else if (motion && ptr.drag == D_PAN) {
            int dx = e->x - ptr.last_x, dy = e->y - ptr.last_y;
            ptr.moved += abs(dx) + abs(dy); ptr.last_x = e->x; ptr.last_y = e->y;
            scroll_by(-dx, -dy);
        } else if (motion) {
            if (!sel.started && abs(e->x - ptr.press_x) + abs(e->y - ptr.press_y) > 5 * scale) sel.started = 1;
            int i = sel.started ? page_point(e->x, e->y, 1, &px, &py) : -1;
            if (i >= 0) { sel.pb = i; sel.xb = px; sel.yb = py; sel.mode = VIEW_SELECT_CHARS; sel.pending = 1; }
        }
        return;
    case D_MAG:
        if (motion) mag_move(e->x, e->y);
        else if (release) { drag_set(D_NONE, 0); ui.dirty = 1; }
        return;
    case D_RECT:
        if (e->wheel || e->hwheel || e->gesture || (e->button && e->button != ptr.button)) return;
rectangle_motion:
        rsel.x1 = base_clamp(e->x, ax, ax + aw) - ax + v.sx;
        rsel.y1 = base_clamp(e->y, ay, ay + ah) - ay + v.sy;
        ui.dirty = 1;
        if (release) {
            /* The rectangle let go (pageview.cpp mouseReleaseEvent): <= 8x8 is nothing. */
            drag_set(D_NONE, 0);
            int x0 = rsel.x0 < rsel.x1 ? rsel.x0 : rsel.x1, x1 = rsel.x0 < rsel.x1 ? rsel.x1 : rsel.x0;
            int y0 = rsel.y0 < rsel.y1 ? rsel.y0 : rsel.y1, y1 = rsel.y0 < rsel.y1 ? rsel.y1 : rsel.y0;
            int tool = settings.tool;
            if (x1 - x0 <= 8 && y1 - y0 <= 8) {
                if (rsel.prev_tool >= 0) settings.tool = rsel.prev_tool;
                rsel.prev_tool = -1;
            } else if (tool == TOOL_ZOOM) {
                double zoom = fmin(aw / (double)(x1 - x0 > 0 ? x1 - x0 : 1), ah / (double)(y1 - y0 > 0 ? y1 - y0 : 1));
                double nx = (x0 + x1) / (2.0 * (doc.full_w > 0 ? doc.full_w : 1)), ny = (y0 + y1) / (2.0 * (doc.full_h > 0 ? doc.full_h : 1));
                double f = zoom_now();
                if (f <= VL_ZOOM_MAX || zoom <= 1) f *= zoom;
                v.mode = VL_FIXED; v.zoom = fmin(fmax(f, VL_ZOOM_MIN), VL_ZOOM_MAX);
                layout();
                v.sx = (int)(nx * doc.full_w) - aw / 2; v.sy = (int)(ny * doc.full_h) - ah / 2;
                clamp_scroll(); ui.follow_thumbs = 1; changed();
            } else if (tool == TOOL_TABLE || tool == TOOL_AREA) {
                for (int k = 0; k < words.n; k++) free(words.w[k].text);
                free(words.w); free(words.text); memset(&words, 0, sizeof words);
                words.purpose = tool == TOOL_TABLE ? 2 : 1;
                words.x0 = x0; words.y0 = y0; words.x1 = x1; words.y1 = y1;
                if (tool == TOOL_TABLE) { table_clear(); table.on = 1; table.x0 = x0; table.y0 = y0; table.x1 = x1; table.y1 = y1; }
                for (int i = 0; i < doc.pages; i++) {
                    const struct vl_item *it = &doc.item[i];
                    if (it->hidden || it->x >= x1 || it->x + it->w <= x0 || it->y >= y1 || it->y + it->h <= y0) continue;
                    int ix0 = x0 > it->x ? x0 : it->x, iy0 = y0 > it->y ? y0 : it->y;
                    int ix1 = x1 < it->x + it->w ? x1 : it->x + it->w, iy1 = y1 < it->y + it->h ? y1 : it->y + it->h;
                    if (tool == TOOL_TABLE && table.nparts < 16) {
                        int *tp = table.part[table.nparts];
                        table.item[table.nparts] = *it; table.part_page[table.nparts++] = i;
                        tp[0] = ix0; tp[1] = iy0; tp[2] = ix1; tp[3] = iy1;
                    }
                    if (!doc.page[i].text) continue;
                    double ax_, ay_, bx_, by_;
                    vl_item_to_point(v.rotate, doc.pw[i], doc.ph[i], it->zoom, ix0 - it->x + it->ox, iy0 - it->y + it->oy, &ax_, &ay_);
                    vl_item_to_point(v.rotate, doc.pw[i], doc.ph[i], it->zoom, ix1 - it->x + it->ox, iy1 - it->y + it->oy, &bx_, &by_);
                    struct job j = job_at(J_WORDS, VIEW_WORDS, i);
                    j.req.ax = (float)fmin(ax_, bx_); j.req.ay = (float)fmin(ay_, by_);
                    j.req.bx = (float)fmax(ax_, bx_); j.req.by = (float)fmax(ay_, by_);
                    if (push_job(&j, 0) == 0) words.pending++;
                }
                if (!words.pending) { if (tool == TOOL_TABLE) table_ready(); else area_menu(); }
            }
        }
        return;
    default: break;
    }
    /* PDF page interactions take priority over document gestures. */
    if (ptr.drag >= D_SELECT) {
        if (ptr.drag >= D_LINE) {
            /* A pending vertex must not swallow the controls above the page. */
            if (e->button && e->pressed && id >= 0) goto document_pointer;
            if ((e->button && !in_area) || (!e->button && e->x == -1 && e->y == -1)) { ui.dirty = 1; return; }
        }
        if (e->wheel || e->hwheel || e->gesture) goto document_pointer;
        point_clamped(pdf.dpage, e->x, e->y, &pdf.bx, &pdf.by);
        int m = abs(e->x - pdf.press_x) > abs(e->y - pdf.press_y) ? abs(e->x - pdf.press_x) : abs(e->y - pdf.press_y);
        if (m > pdf.moved) pdf.moved = m;
        if (!e->button) {
            if (ptr.drag == D_DRAW && pdf.tool == T_INK && pdf.npts) {
                double lx, ly, X, Y;
                to_screen(pdf.dpage, pdf.pts[2 * pdf.npts - 2], pdf.pts[2 * pdf.npts - 1], &lx, &ly);
                to_screen(pdf.dpage, pdf.bx, pdf.by, &X, &Y);
                if (fabs(X - lx) + fabs(Y - ly) >= 2) add_point(pdf.bx, pdf.by);
            }
            ui.dirty = 1; return;
        }
        if (e->button != BTN_LEFT) { ui.dirty = 1; return; }
        if (e->pressed) {
            if (ptr.drag >= D_LINE) {
                double bx = pdf.bx, by = pdf.by, fx, fy;
                constrained(&bx, &by);
                int line = ptr.drag == D_LINE;
                /* Okular's polygon closes by a click on its first corner. */
                to_screen(pdf.dpage, pdf.pts[0], pdf.pts[1], &fx, &fy);
                if (line || (pdf.npts >= 3 && fabs(e->x - fx) <= 8 * scale && fabs(e->y - fy) <= 8 * scale)) {
                    drag_set(D_NONE, 0);
                    if (line) { pdf.npts = 0; add_point(pdf.ax, pdf.ay); add_point(bx, by); }
                    struct job j = pdf_edit(VIEW_PDF_CREATE, pdf.dpage, 0, 0, line ? T_LINE : T_POLYGON, NULL, 0, 0, 0, 0, NULL);
                    push_job(&j, 0); pdf.npts = 0; ui.dirty = 1; return;
                }
                if (pdf.npts < VIEW_PDF_POINTS) add_point(bx, by);
                pdf.ax = bx; pdf.ay = by;
            }
            ui.dirty = 1; return;
        }
        if (ptr.drag == D_SELECT) {
            drag_set(D_NONE, 0);
            const struct view_annot *a = selected();
            if (!a || pdf.moved < 3 * scale) { ui.dirty = 1; return; }
            struct view_rect r = drag_rect();
            struct job j = pdf_edit(VIEW_PDF_MOVE, pdf.dpage, a->object, a->generation, 0, &r, 0, 0, 0, 0, NULL);
            push_job(&j, 0); pdf.pending = 1; pdf.pending_rect = r;
        } else if (ptr.drag == D_DRAW) {
            drag_set(D_NONE, 0);
            if (pdf.tool) {
                int tool = pdf.tool, moved = pdf.moved >= 3 * scale;
                double bx = pdf.bx, by = pdf.by;
                constrained(&bx, &by);
                int centered = tool == T_POPUP ? 10 : tool == T_STAMP && !moved ? 32 : 0;
                struct view_rect box = { (float)(pdf.ax - centered), (float)(pdf.ay - centered),
                    (float)(centered ? pdf.ax + centered : bx), (float)(centered ? pdf.ay + centered : by), 0 };
                int markup = tools[tool].type >= VIEW_ANNOT_HIGHLIGHT && tools[tool].type <= VIEW_ANNOT_STRIKE_OUT;
                if (tool == T_LINE) {
                    if (!moved) { drag_set(D_LINE, 0); ui.dirty = 1; return; }
                    pdf.npts = 0; add_point(pdf.ax, pdf.ay); add_point(bx, by);
                }
                if (tool == T_POPUP || (tool == T_INK ? pdf.npts >= 2 : moved || centered)) {
                    int points = tool == T_INK || tool == T_LINE;
                    struct job j = pdf_edit(VIEW_PDF_CREATE, pdf.dpage, 0, 0, tool, points || markup ? NULL : &box, 0, 0, 0, 0, NULL);
                    if (markup) { j.req.ax = box.x0; j.req.ay = box.y0; j.req.bx = box.x1; j.req.by = box.y1; }
                    if (tool == T_POPUP || tool == T_TYPEWRITER || tool == T_INLINE) {
                        pdf.ed.create = j; pdf.ed.what = E_NEW;
                        prompt_open(P_PDF_TEXT, tool == T_POPUP ? _("Pop-up Note text:") : tool == T_TYPEWRITER ? _("Typewriter text:") : _("Inline Note text:"),
                                    "", &(struct ui_edit_spec){ .flags = UI_EDIT_SHIFT_ENTER, .max_bytes = VIEW_TEXT - 1 });
                    } else push_job(&j, 0);
                } else if (tool == T_TYPEWRITER || tool == T_INLINE) toast(0, "%s", _("Drag to place the text's corners."));
                pdf.npts = 0;
            }
        }
        ui.dirty = 1; return;
    }
    if (pdf_on() && in_area && e->pressed && e->button == BTN_LEFT && id < 0) {
        int i = page_point(e->x, e->y, 0, &px, &py);
        /* The fields first: Okular's widgets are over the page. */
        if (pdf.forms && i >= 0) {
            const struct page *pg = &doc.page[i];
            for (int f = pg->nfield - 1; f >= 0; f--)
                if (px >= pg->field[f].x0 && px <= pg->field[f].x1 && py >= pg->field[f].y0 && py <= pg->field[f].y1) {
                    ui.focus = FOCUS_DOC; field_activate(i, f); ui.dirty = 1; return;
                }
        }
        if (pdf.tool) {
            ui.focus = FOCUS_DOC; select_annot(0, NULL);
            if (pdf_allow(0) && i >= 0) {
                pdf.dpage = i; pdf.ax = pdf.bx = px; pdf.ay = pdf.by = py;
                pdf.press_x = e->x; pdf.press_y = e->y; pdf.moved = pdf.npts = 0;
                drag_set(pdf.tool == T_POLYGON ? D_POLYGON : D_DRAW, BTN_LEFT);
                if (pdf.tool == T_POLYGON || pdf.tool == T_INK) add_point(px, py);
            }
            ui.dirty = 1; return;
        }
        if (settings.tool == TOOL_BROWSE) {
            int h = 0, annot_page = i, k = -1;
            const struct view_annot *sel_a = pdf.sobject ? selected() : NULL;
            if (sel_a && annot_can(sel_a, 1)) {
                struct view_rect r = annot_rect(sel_a);
                for (int j = 0; j < 8; j++) {
                    int fl = handles[j];
                    double sx, sy;
                    to_screen(pdf.spage, fl & H_L ? r.x0 : fl & H_R ? r.x1 : (r.x0 + r.x1) / 2.0,
                              fl & H_T ? r.y0 : fl & H_B ? r.y1 : (r.y0 + r.y1) / 2.0, &sx, &sy);
                    if (fabs(e->x - sx) <= 5 * scale + 1 && fabs(e->y - sy) <= 5 * scale + 1) { h = fl; break; }
                }
            }
            if (h) { annot_page = pdf.spage; k = (int)(sel_a - doc.page[pdf.spage].annot); }
            else if (i >= 0) k = annot_at(i, px, py);
            if (k >= 0) {
                const struct view_annot *a = &doc.page[annot_page].annot[k];
                ui.focus = FOCUS_DOC; select_annot(annot_page, a);
                if (e->clicks >= 2) { edit_selected(E_CONTENTS); ui.dirty = 1; return; }
                if (h ? annot_can(a, 1) : (annot_can(a, 0) && !(a->type >= VIEW_ANNOT_HIGHLIGHT && a->type <= VIEW_ANNOT_STRIKE_OUT))) {
                    drag_set(D_SELECT, BTN_LEFT); pdf.dpage = annot_page; pdf.handle = h; pdf.orig = annot_rect(a);
                    point_clamped(annot_page, e->x, e->y, &pdf.ax, &pdf.ay);
                    pdf.bx = pdf.ax; pdf.by = pdf.ay; pdf.press_x = e->x; pdf.press_y = e->y; pdf.moved = 0;
                }
                ui.dirty = 1; return;
            }
            if (pdf.sobject) select_annot(0, NULL); /* Okular: outside click unselects */
        }
    }
document_pointer:;
    if (e->gesture == GESTURE_PINCH) {
        if (in_area && e->scale > 0) zoom_to(VL_FIXED, zoom_now() * e->scale, e->x, e->y);
        return;
    }
    if (e->wheel || e->hwheel) {
        if (doc.open && side_cols && e->x >= 0 && e->x < side_px && e->row >= 3 && e->row <= (nrows - 1 - !!(find.bar || prompt.kind))) {
            if (e->wheel) sidebar_event(SIDE_WHEEL, e->wheel, 0);
        } else if (in_area && (mods & KEYS_CTRL) && e->wheel) {
            /* Okular: a step (120) times 1 + 120 / 500, at the pointer. */
            double f = zoom_now();
            for (int k = 0; k < abs(e->wheel); k++) f *= e->wheel > 0 ? 1 + 120 / 500.0 : 1 - 120 / 500.0;
            zoom_to(VL_FIXED, f, e->x, e->y);
        } else if (in_area) {
document_wheel:;
            int times = mods & KEYS_SHIFT ? 10 : 1, limit = doc.full_h > ah ? doc.full_h - ah : 0;
            if (doc.open && settings.paged && ((e->wheel > 0 && v.sy <= 0) || (e->wheel < 0 && v.sy >= limit))) {
                struct vl_grid g = vl_grid(params(), doc.pages);
                int pg = vl_row_page(g, vl_page_row(g, current_page()) + (e->wheel > 0 ? -1 : 1), doc.pages);
                if (doc.item[pg].hidden) {
                    struct pos to = pos_point(pg, 0, -1);
                    const struct vl_item *it = &doc.item[pg];
                    to.ny = ((e->wheel > 0 && doc.full_h > ah ? doc.full_h - ah : 0) - it->y) / (double)it->h;
                    go(to);
                }
                if (e->hwheel) scroll_by(3 * ch * e->hwheel * times, 0);
            } else scroll_by(3 * ch * e->hwheel * times, -3 * ch * e->wheel * times);
        }
        return;
    }
    if (!e->button) {
        /* Browse: the right button moved 5 pixels from its press is Area
         * Selection until let go (pageview.cpp mouseMoveEvent). */
        if (ptr.drag == D_RIGHT && settings.tool == TOOL_BROWSE && doc.open && (e->buttons & 2) &&
            (abs(e->x - ptr.press_x) > 5 * scale || abs(e->y - ptr.press_y) > 5 * scale)) {
            rsel.prev_tool = TOOL_BROWSE; settings.tool = TOOL_AREA; drag_set(D_RECT, BTN_RIGHT);
            rsel.x0 = ptr.press_x - ax + v.sx; rsel.y0 = ptr.press_y - ay + v.sy;
            goto rectangle_motion;
        }
        cursor_shape(settings.tool == TOOL_TEXT && in_area && !list.kind && !prompt.kind &&
                     page_point(e->x, e->y, 0, &px, &py) >= 0 ? CURSOR_TEXT : CURSOR_ARROW);
        return;
    }
    if (ptr.drag == D_RIGHT && release) {
        drag_set(D_NONE, 0);
        if (!in_area || !doc.open || abs(e->x - ptr.press_x) + abs(e->y - ptr.press_y) >= 10 * scale) return;
        int ak = -1, ap = -1;
        if (pdf_on() && settings.tool == TOOL_BROWSE && !pdf.tool && (ap = page_point(e->x, e->y, 0, &px, &py)) >= 0)
            ak = annot_at(ap, px, py);
        if (ak >= 0) {
            const struct view_annot *a = &doc.page[ap].annot[ak];
            select_annot(ap, a);
            struct ui_command it[4];
            int n = 0;
            it[n++] = (struct ui_command){ .name = _("Open Pop-up Note"), .id = A_ANNOT_OPEN };
            if (a->contents[0]) it[n++] = (struct ui_command){ .name = _("Copy Text to Clipboard"), .id = A_ANNOT_COPY };
            it[n++] = (struct ui_command){ .name = _("Delete"), .id = A_ANNOT_DELETE, .shortcut = "Del" };
            it[n++] = (struct ui_command){ .name = _("Properties"), .id = A_ANNOT_PROPERTIES };
            do_action(run_menu(e->col, e->row, it, n));
        } else if ((ctx.link = link_at(e->x, e->y, &ctx.page)), ctx.page >= 0) {
            struct ui_command it[4];
            int n = 0;
            if (ctx.link >= 0) {
                it[n++] = (struct ui_command){ .name = _("Follow This Link"), .id = A_FOLLOW_LINK };
                if (doc.page[ctx.page].link[ctx.link].page < 0)
                    it[n++] = (struct ui_command){ .name = _("Copy Link Address"), .id = A_COPY_LINK };
            }
            if (settings.tool == TOOL_TEXT) {
                for (int k = 0; k < sel.npart; k++)
                    if (sel.active && sel.part[k].page == ctx.page && sel.part[k].len) {
                        it[n++] = (struct ui_command){ .name = _("Copy Text"), .id = A_COPY_TEXT };
                        break;
                    }
            } else if (ctx.link < 0) it[n++] = (struct ui_command){ .name = _("Fit Width"), .id = A_FIT_WIDTH };
            if (n) do_action(run_menu(e->col, e->row, it, n));
        }
        return;
    }
    if (!e->pressed) return;
    if (e->button == BTN_LEFT && side_px && e->x >= side_px && e->x < ax && e->y >= ay && e->y < ay + ah) {
        drag_set(D_SPLIT, BTN_LEFT); ptr.split_offset = e->x - side_px; ui.focus = FOCUS_SIDEBAR; return;
    }
    if (e->y >= ay) {
        if (in_area) ui.focus = FOCUS_DOC;
        else if (side_px && e->x < side_px && (!find.bar || e->row < nrows - 1)) ui.focus = FOCUS_SIDEBAR;
        ui.dirty = 1;
    }
    if (e->button == BTN_RIGHT && id >= HIT_BOOKMARK && id < HIT_BOOKMARK + 1000000) {
        int bpage = id - HIT_BOOKMARK;
        const char *const labels[2] = { _("Rename Bookmark"), _("Remove Bookmark") };
        ui.focus = FOCUS_SIDEBAR;
        int k = menu_pick(e->col, e->row + 1, labels, 2, 0);
        if (k == 0 && bpage >= 0 && bpage < doc.pages && doc.bookmark[bpage]) {
            prompt_open(P_BOOKMARK, _("Bookmark name:"), doc.bookmark[bpage], NULL); prompt.then = bpage;
        } else if (k == 1) bookmark_remove(bpage);
        ui.dirty = 1; return;
    }
    if (e->button == BTN_LEFT && id >= 0) { click(id, e); return; }
    if (!in_area || !doc.open) return;
    if (trim.picking && e->button == BTN_LEFT) {
        int i = page_point(e->x, e->y, 0, &px, &py);
        if (i >= 0) { drag_set(D_TRIM, BTN_LEFT); trim.page = i; trim.xa = trim.xb = px; trim.ya = trim.yb = py; }
        return;
    }
    int t = settings.tool;
    if (t == TOOL_ZOOM && e->button == BTN_RIGHT) { zoom_step(0); return; }
    if (e->button == BTN_LEFT && (t == TOOL_ZOOM || t == TOOL_AREA || (t == TOOL_TABLE && !table.on))) {
        drag_set(D_RECT, BTN_LEFT); rsel.x0 = e->x - ax + v.sx; rsel.y0 = e->y - ay + v.sy; goto rectangle_motion;
    }
    if (t == TOOL_TABLE && e->button == BTN_LEFT) {
        int cx = e->x - ax + v.sx, cy = e->y - ay + v.sy;
        for (int k = 0; k < table.nparts; k++) {
            const int *p = table.part[k];
            if (cx < p[0] || cx >= p[2] || cy < p[1] || cy >= p[3]) continue;
            table.guessed = 0;
            int fl = abs(p[0] - cx), fr = abs(p[2] - cx), ft = abs(p[1] - cy), fb = abs(p[3] - cy);
            int col = (ft < fb ? ft : fb) < (fl < fr ? fl : fr);
            double size = col ? table.x1 - table.x0 : table.y1 - table.y0, *lines = col ? table.cols : table.rows;
            int *n = col ? &table.ncols : &table.nrows, origin = col ? table.x0 : table.y0, at = col ? cx : cy, del = 0;
            for (int i = 0; i < *n; i++) {
                if (abs(origin + (int)(lines[i] * size + .5) - at) <= 3) {
                    memmove(lines + i, lines + i + 1, sizeof *lines * (size_t)(--(*n) - i)); del = 1; break;
                }
            }
            if (!del && *n < TABLE_LINES) {
                double x = (at - origin) / size;
                int i = *n;
                while (i > 0 && lines[i - 1] > x) { lines[i] = lines[i - 1]; i--; }
                lines[i] = x; (*n)++;
            }
        }
        ui.dirty = 1; return;
    }
    if (t == TOOL_TABLE && e->button == BTN_RIGHT && table.on) {
        struct ui_command it[1] = { { .name = _("Copy Table Contents to Clipboard"), .id = A_TABLE_COPY } };
        do_action(run_menu(e->col, e->row + 1, it, 1)); return;
    }
    if (t == TOOL_MAGNIFIER && e->button != BTN_MIDDLE) {
        drag_set(D_MAG, e->button);
        mag.w = (int)lround(MAG_W * scale); mag.h = (int)lround(MAG_H * scale);
        free(mag.px_buf); mag.px_buf = malloc(sizeof *mag.px_buf * (size_t)mag.w * (size_t)mag.h);
        mag.done_seq = -1; mag.page = -1;
        if (!mag.px_buf) drag_set(D_NONE, 0); else mag_move(e->x, e->y);
        return;
    }
    if (e->button == BTN_MIDDLE) { drag_set(D_MIDDLE, BTN_MIDDLE); ptr.last_y = e->y; return; }
    if (e->button == BTN_RIGHT) { ptr.press_x = e->x; ptr.press_y = e->y; drag_set(D_RIGHT, BTN_RIGHT); return; }
    if (e->button == BTN_LEFT) {
        ptr.press_link = link_at(e->x, e->y, &ptr.press_page);
        ptr.press_x = ptr.last_x = e->x; ptr.press_y = ptr.last_y = e->y; ptr.moved = 0;
        if (t == TOOL_BROWSE) { drag_set(D_PAN, BTN_LEFT); return; }
        int i = page_point(e->x, e->y, 0, &px, &py);
        if (e->clicks >= 2 && i >= 0) {
            /* A double click selects a word, a triple one a line (Okular's Text Selection). */
            sel.pa = sel.pb = i; sel.xa = sel.xb = px; sel.ya = sel.yb = py;
            sel.mode = e->clicks == 2 ? VIEW_SELECT_WORDS : VIEW_SELECT_LINES;
            sel.pending = sel.final = 1; return;
        }
        sel_clear();
        if (i >= 0) { drag_set(D_TEXT, BTN_LEFT); sel.started = 0; sel.pa = sel.pb = i; sel.xa = sel.xb = px; sel.ya = sel.yb = py; }
    }
}
static void handle(int key)
{
    if (key == K_REPAINT) { ui.dirty = 1; return; }
    if (key == K_SHOWN) { refresh(); return; }
    if (key == K_POINTER) { pointer(pointer_last()); return; }
    int mods = keys_modifiers(), act = key_action(key, mods);
    if (act == ACT_QUIT) {
        ui_command_invoke(&view_commands, A_QUIT);
        if (key == K_CLOSE && !ui.quit) key_close_kept();
        return;
    }
    enum input_owner owner = input_owner();
    if (owner == INPUT_PRESENTATION) {
        if (act == ACT_CANCEL) { if (pres.bar) { pres.bar = 0; ui.dirty = 1; } else pres_exit(); return; }
        if (act == ACT_BACK || act == ACT_FORWARD) { hist_move(act == ACT_BACK ? -1 : 1); pres_go(current_page()); return; }
        if ((mods & (KEYS_CTRL | KEYS_ALT)) && !(mods == KEYS_CTRL && (key == K_BOL || key == K_EOL))) return;
        switch (key) {
        case K_LEFT: case '\b': case K_PGUP: case K_UP: pres_go(pres.page - 1); break;
        case K_RIGHT: case ' ': case K_PGDN: case K_DOWN: pres_go(pres.page + 1); break;
        case K_BOL: pres_go(0); break;
        case K_EOL: pres_go(doc.pages - 1); break;
        case 'b': case 'B': pres.black = !pres.black; ui.dirty = 1; break;
        }
        return;
    }
    int typing = owner == INPUT_FIND || (owner == INPUT_PROMPT && !(prompt_edit.flags & UI_EDIT_PASSWORD));
    ime_set_focus(typing);
    if (owner == INPUT_FIND || owner == INPUT_PROMPT) {
        const char *notice = NULL;
        if (key == K_CTRL_SPACE || key == K_ACT_IME_CN || key == K_ACT_IME_RAW || key == K_ACT_IME_WIDTH) {
            if (typing && ime_action(key, &notice) && key == K_ACT_IME_WIDTH && notice) toast(0, "%s", notice);
            ui.dirty = 1; return;
        }
        if (typing && ime_mode() == IME_MODE_CN && ime_width_key(key, mods)) {
            if ((notice = ime_toggle_width())) toast(0, "%s", notice);
            ui.dirty = 1; return;
        }
        if (typing) {
            int taken = ime_process_key(key);
            const char *commit = ime_get_commit();
            if (commit && *commit) bottom_edit(owner, NULL, commit);
            if (taken) { ui.dirty = 1; return; }
        }
    }
    if (trim.picking && act == ACT_CANCEL && owner != INPUT_CONFIRM) { do_action(A_TRIM_SELECTION); return; }
    if (act == ACT_HELP) {
        cursor_shape(CURSOR_ARROW);
        struct ui_command_set help = view_commands; help.arg = NULL;
        if (ui_command_help(&help, _("View keys")) == ACT_QUIT) ui_command_invoke(&view_commands, A_QUIT);
        ui.dirty = 1; return;
    }
    if (owner == INPUT_CONFIRM || owner == INPUT_PROMPT ||
        (owner == INPUT_FIND && (act == ACT_COPY || act == ACT_CUT || act == ACT_PASTE || act == ACT_SELECT_ALL)))
        goto handle_bottom;
    if (owner == INPUT_LIST) {
        if (!ui_list_step(&list.rows, &(struct ui_input){ .key = key })) {
            if (key == '\n' && list.kind == L_EMBEDDED) save_named(P_SAVE, NULL, NULL, NULL);
            else if (key == '\n' || key_list_action(key, mods) == ACT_CANCEL) list_close();
        }
        ui.dirty = 1; return;
    }
    if (gal.on && owner != INPUT_FIND) {
        struct gallery_layout g = gallery_layout();
        int n = g.count, cols = g.cols, rows = ah / g.h > 0 ? ah / g.h : 1, to = gal.sel, list_act = key_list_action(key, mods);
        if (list_act == ACT_UP) {
            char dir[PATH_MAX];
            const char *path = gal.folder ? gal.dir : doc.path, *want = basename(path);
            if (*want && base_path_parent(path, dir, sizeof dir) == 0) gal_go(dir, want, 1);
            return;
        }
        if (mods & (KEYS_CTRL | KEYS_ALT)) goto global_keys;
        if (list_act == ACT_CANCEL) return;
        switch (key) {
        case K_LEFT: to--; break; case K_RIGHT: to++; break;
        case K_UP: to -= cols; break; case K_DOWN: to += cols; break;
        case K_PGUP: to -= rows * cols; break; case K_PGDN: to += rows * cols; break;
        case K_BOL: to = 0; break; case K_EOL: to = n - 1; break;
        case '\n': gal_activate(gal.sel); return;
        default: goto global_keys;
        }
        if (n) { gal.sel = base_clamp(to, 0, n - 1); gal_place(1); check_stale(); }
        ui.dirty = 1; return;
    }
global_keys:;
    if (doc.open && mods == KEYS_ALT && key >= '0' && key <= '9') {
        for (int t = 1; t < T_COUNT; t++) if (tools[t].alt == key) { choose_tool(t); return; }
        if (key == '9') { toast(0, "%s", _("The Arrow tool needs line endings, which cannot be set yet.")); return; }
    }
    /* The terminal already encodes Ctrl+digit as a distinct key. F4/F7
     * have always accepted modifiers, as have the Ctrl+B/G control codes. */
    int chord_mods = (key == K_F1 + 3 || key == K_F1 + 6) ? 0 :
                     ((key == 2 || key == 7) && (mods & KEYS_CTRL)) || (key > K_CTRL_0 && key <= K_CTRL_0 + 6) ? KEYS_CTRL : mods;
    const struct ui_command *command = ui_command_match(&view_commands, key, mods, 0);
    if (!command && chord_mods != mods) command = ui_command_match(&view_commands, key, chord_mods, 0);
    if (command && ui_command_invoke(&view_commands, command->id)) return;
    if (mods == KEYS_ALT && key > 0 && key < 0x80) {
        const char *keys = "fevgts", *at = strchr(keys, key);
        if (at && *at) { run_menu(0, 0, NULL, (int)(at - keys)); return; }
    }
    if (owner == INPUT_SIDEBAR) { sidebar_event(SIDE_KEY, key, mods); return; }
    if (owner != INPUT_FIND) { key_doc(key, mods); return; }
handle_bottom:
    if (key == K_ACT_HOME) return; /* process 1: keep the question in place */
    if (owner == INPUT_CONFIRM) {
        if (prompt.kind == P_PDF_UNSAVED) {
            if (key == 's' || key == 'S') save_step(&save, SAVE_YES, NULL);
            else if (key == 'd' || key == 'D') save_step(&save, SAVE_DISCARD, NULL);
            else if (act == ACT_CANCEL || key == 'c' || key == 'C') save_step(&save, SAVE_NO, NULL);
        } else save_step(&save, key != 'y' && key != 'Y' ? SAVE_NO :
                         prompt.kind == P_PDF_CONSENT ? SAVE_CONSENT : SAVE_YES, NULL);
    } else {
        struct ui_input in = ui_input_decode(key, mods, 0);
        if (bottom_edit(owner, &in, NULL)) return;
        if (owner == INPUT_FIND) {
            if (key == '\n') { find.in.edit.anchor = find.in.edit.caret; find_go(mods & KEYS_SHIFT ? -1 : 1); }
            else if (act == ACT_CANCEL) find_bar(0);
            else if (key == K_PGUP || key == K_PGDN) screen_step(key == K_PGDN ? 1 : -1);
            else if (key == '\t') ui.focus = FOCUS_DOC;
        } else if (key == '\n' || act == ACT_CANCEL) {
            if (key == '\n' && (mods & KEYS_SHIFT) && (prompt_edit.flags & UI_EDIT_SHIFT_ENTER)) { ui.dirty = 1; return; }
            if (save.kind && prompt.kind == save.kind) save_step(&save, key == '\n' ? SAVE_NAME : SAVE_NO, NULL);
            else prompt_done(key == '\n');
        }
    }
    ui.dirty = 1;
}

/* Gwenview's Browse mode (see gal): the grid, its keys and pointer, the
 * folder's items, and the switches between the modes. */

/* Folders and archives first, in the order chosen (Gwenview's
 * SortedDirModel): a folder's size is its number of items. */
static int gal_item_order(const void *pa, const void *pb)
{
    const struct gal_item *a = pa, *b = pb;
    int r = settings.sort == VIEW_SORT_DATE ? (a->mtime > b->mtime) - (a->mtime < b->mtime) :
            settings.sort == VIEW_SORT_SIZE ? (a->size > b->size) - (a->size < b->size) : 0;
    if (!r) r = natural_cmp(a->name, b->name, 0);
    if (!r) r = strcmp(a->name, b->name);
    return settings.sort_desc ? -r : r;
}

/* A folder's folders and the archives view opens, not the hidden ones
 * (Gwenview's ShowHiddenFiles is off), read as the user. */
static void gal_list(const char *dir)
{
    for (int i = 0; i < gal.nitem; i++) free(gal.item[i].name);
    free(gal.item);
    gal.item = NULL;
    gal.nitem = 0;
    if (dir != gal.dir) snprintf(gal.dir, sizeof gal.dir, "%s", dir);
    int cap = 0;
    if (base_as_user(1) < 0) { toast(1, _("Could not open %.200s. Reason: %.200s"), basename(dir), strerror(errno)); return; }
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        char path[PATH_MAX];
        struct stat st;
        if (e->d_name[0] == '.' || base_path_join(path, sizeof path, dir, e->d_name) < 0 ||
            stat(path, &st) < 0) continue;
        int archive = 0;
        if (S_ISREG(st.st_mode)) {
            const char *dot = strrchr(e->d_name, '.');
            size_t n = dot ? strlen(dot + 1) : 0;
            for (const char *s = VIEW_ARCHIVE_EXTS; n && *s && !archive;) {
                size_t k = strcspn(s, " ");
                if (k == n && !strncasecmp(s, dot + 1, n)) archive = 1;
                s += k + (s[k] == ' ');
            }
        }
        if (!S_ISDIR(st.st_mode) && !archive) continue;
        if (gal.nitem == cap) {
            struct gal_item *more = realloc(gal.item, sizeof *more * (size_t)(cap ? cap * 2 : 16));
            if (!more) break;
            gal.item = more;
            cap = cap ? cap * 2 : 16;
        }
        struct gal_item *it = &gal.item[gal.nitem];
        it->name = strdup(e->d_name);
        if (!it->name) break;
        it->archive = archive;
        it->mtime = st.st_mtime;
        it->size = archive ? (long long)st.st_size : 0;
        DIR *sub = archive ? NULL : opendir(path);
        struct dirent *f;
        while (sub && (f = readdir(sub)) != NULL) it->size += f->d_name[0] != '.';
        if (sub) closedir(sub);
        gal.nitem++;
    }
    if (d) closedir(d);
    restore_fs_ids();
    if (gal.nitem) qsort(gal.item, (size_t)gal.nitem, sizeof *gal.item, gal_item_order);
}

/* There is a Browse mode: a folder, a comic book, an image (its folder's). */
/* The Information panel: a picture's (a comic book's page, an image). */

/* A cell of the grid: the thumbnail's box (ThumbnailSize wide, 3:2), name under it, whole text cells. */
/* Item k's top left on the screen. */
/* The grid scrolled by whole rows of cells, the selection on an item. */
/* The items of the rows in sight, and of the row after them. */
/* Browse's work: the sizes of the pages in sight, then their thumbnails. */
/* OPEN's answer: a comic book's (a folder's) names, and what to select. */
/* Open path in this tab (browse: in Browse mode; -1: in View mode), want selected once listed. */
static void gal_go(const char *path, const char *want, int browse)
{
    char copy[PATH_MAX], keep[NAME_MAX + 1];
    snprintf(copy, sizeof copy, "%s", path);
    snprintf(keep, sizeof keep, "%s", want ? want : "");
    if (tabs.n) {
        char *name = strdup(copy);
        if (name) { free(tabs.path[tabs.current]); tabs.path[tabs.current] = name; }
    }
    gal_keep_browse = browse;
    stop_renderer(); open_document(copy);
    snprintf(gal.want, sizeof gal.want, "%s", keep);
}

/* An item activated (Return, a double click): a folder or an archive opened and browsed, an image viewed. */
static void gal_activate(int k)
{
    if (k < 0 || k >= (gal.nitem + (doc.open && gal.name ? (doc.pages < gal.nname ? doc.pages : gal.nname) : 0))) return;
    if (k < gal.nitem) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof path, "%s%s%s", gal.dir, strcmp(gal.dir, "/") ? "/" : "", gal.item[k].name) < (int)sizeof path)
            gal_go(path, NULL, 1);
        return;
    }
    int i = k - gal.nitem;
    if (!doc.open || i < 0 || i >= doc.pages) return;
    if (ptr.drag == D_SCROLL) drag_set(ptr.saved_drag, 0);
    sb.hover = 0;
    gal.on = 0; geometry(); layout(); go(pos_point(i, 0, -1));
    ui.focus = FOCUS_DOC; ui.follow_thumbs = 1; changed();
}

/* Esc, Alt+Up or the Browse button in View mode: the grid, the page
 * selected; an image by itself, its folder's grid, it selected. */
static void gal_browse(void)
{
    if (gal.on) return;
    if (doc.open && gal.name) {
        if (ptr.drag == D_SCROLL) drag_set(ptr.saved_drag, 0);
        sb.hover = 0;
        gal.on = 1; gal.sel = gal.nitem + current_page();
        geometry(); gal_place(1); ui.focus = FOCUS_DOC; check_stale(); ui.dirty = 1;
    } else if (doc.open && (doc.flags & VIEW_IS_IMAGE)) {
        char dir[PATH_MAX];
        if (base_path_parent(doc.path, dir, sizeof dir) == 0) gal_go(dir, basename(doc.path), 1);
    }
}


#include "view-pdf-ui.inc"

/* A signature heading or an indented detail. */
__attribute__((format(printf, 3, 4)))
static void sig_line(int sig, int detail, const char *fmt, ...)
{
    if (nslines == SIG_LINES) return;
    if (!slines && !(slines = malloc(sizeof *slines * SIG_LINES))) return;
    char *text = slines[nslines].text;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text + 2 * detail, sizeof slines[nslines].text - 2 * detail, fmt, ap);
    va_end(ap);
    if (detail) memcpy(text, "  ", 2);
    slines[nslines++].sig = sig;
}

static const char *const info_preferred[] = { "Name", "Image Size", "Exif.Photo.ExposureTime", "Exif.Photo.Flash" };

static const struct side_list { int hit, *sel, *first; } side_lists[] = {
    [TAB_CONTENTS] = { HIT_TOC, &ui.toc_sel, &ui.toc_top },
    [TAB_THUMBNAILS] = { HIT_THUMB, &ui.thumb_sel, &ui.thumb_top },
    [TAB_BOOKMARKS] = { HIT_BOOKMARK, NULL, &ui.bm_top },
    [TAB_ANNOTATIONS] = { HIT_PDF_ANNOT, &pdf.asel, &pdf.atop },
    [TAB_SIGNATURES] = { HIT_PDF_SIG, &pdf.ssel, &pdf.stop },
};

static int bookmark_page_at(int row)
{
    for (int p = 0; doc.bookmark && p < doc.pages; p++) if (doc.bookmark[p] && row-- == 0) return p;
    return -1;
}

static void sidebar_event(enum side_event event, int a, int mods)
{
    int tab = ui.tab, last = nrows - 1 - !!(find.bar || prompt.kind), rows = last > 2 ? last - 2 : 1;
    int focus = ui.focus == FOCUS_SIDEBAR, loading = 0, n = 0;
    if (event == SIDE_DRAW) {
        if (gal.on) return;
        screen_fill_px(0, top + 2 * ch, side_px, H - (top + 2 * ch), BG);
        if (tabs.n > 1) screen_fill_px(side_px, top + 2 * ch, splitter_px, ch, DIM);
        screen_fill(0, 2, side_cols, nrows - 2, BG);
        if (!doc.open) return;
        static const struct { const char *full, *med, *brief; } tnames[] = {
            [TAB_CONTENTS] = { N_("Contents"), N_("Contents"), "C" }, [TAB_THUMBNAILS] = { N_("Thumbnails"), N_("Thumbs"), "T" },
            [TAB_BOOKMARKS] = { N_("Bookmarks"), NULL, "B" }, [TAB_ANNOTATIONS] = { N_("Annotations"), NULL, "A" },
            [TAB_SIGNATURES] = { N_("Signatures"), NULL, "S" }, [TAB_INFO] = { N_("Information"), NULL, "I" },
        };
        static const int order[] = { TAB_CONTENTS, TAB_THUMBNAILS, TAB_BOOKMARKS, TAB_INFO, TAB_ANNOTATIONS, TAB_SIGNATURES };
        char label[64];
        int col = 1;
        for (size_t i = 0; i < sizeof order / sizeof *order; i++) {
            int t = order[i];
            if ((t == TAB_CONTENTS && !doc.noutline) || (t == TAB_INFO && !gal_able(1)) ||
                (t == TAB_ANNOTATIONS && !pdf_on()) || (t == TAB_SIGNATURES && (!pdf_on() || !pdf.nsig_fields))) continue;
            const char *name;
            if (t <= TAB_BOOKMARKS) name = side_cols >= 38 ? _(tnames[t].full) : side_cols >= 20 && tnames[t].med ? _(tnames[t].med) : tnames[t].brief;
            else if (t == TAB_INFO) name = side_cols >= 50 ? _(tnames[t].full) : tnames[t].brief;
            else {
                const char *f = _(tnames[t].full);
                name = col + ui_cells(f) + 2 <= side_cols ? f : col + ui_cells(tnames[t].brief) + 2 <= side_cols ? tnames[t].brief : NULL;
            }
            if (!name) continue;
            snprintf(label, sizeof label, " %s ", name);
            col = tab_label(col, 2, label, tab == t, HIT_TAB + t);
        }
    } else if (event == SIDE_CLICK) {
        for (tab = TAB_SIGNATURES; tab > TAB_CONTENTS && a < side_lists[tab].hit; tab--) {}
        a -= side_lists[tab].hit; ui.focus = FOCUS_SIDEBAR;
    } else if (event == SIDE_KEY && (mods & (KEYS_CTRL | KEYS_ALT))) return;

    int act = event == SIDE_KEY ? key_list_action(a, mods) : 0;
    int leave = act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD || act == ACT_CANCEL;
    if (tab == TAB_INFO) {
        if (event == SIDE_DRAW) {
            if (!gal_able(1) || !gal.info || gal.info_page != current_page()) return;
            int row = 3;
            char line[600], text[600], value[300];
            for (int pass = 0; pass < 2 && row <= last; pass++) {
                if (pass && !gal.info_more) break;
                for (const char *s = gal.info; *s && row <= last;) {
                    const char *end = strchr(s, '\n'), *sep = strchr(s, '\t');
                    size_t len = end ? (size_t)(end - s) : strlen(s);
                    if (sep && sep < s + len) {
                        char key[64], raw[256];
                        snprintf(key, sizeof key, "%.*s", (int)(sep - s), s);
                        snprintf(raw, sizeof raw, "%.*s", (int)(s + len - sep - 1), sep + 1);
                        int preferred = 0, w, h;
                        for (size_t k = 0; k < sizeof info_preferred / sizeof *info_preferred; k++) preferred |= !strcmp(key, info_preferred[k]);
                        if (preferred == !pass) {
                            if (!strcmp(key, "File Size")) text_human_size(atoll(raw), value, sizeof value);
                            else if (!strcmp(key, "Image Size") && sscanf(raw, "%dx%d", &w, &h) == 2) {
                                double mp = w * (double)h / 1e6;
                                /* TRANSLATORS: an image's size in pixels and its megapixels. */
                                if (mp > 0.1) snprintf(value, sizeof value, _("%dx%d (%.1fMP)"), w, h, mp);
                                else snprintf(value, sizeof value, "%dx%d", w, h);
                            } else if (!strcmp(key, "Exif.Photo.Flash")) {
                                int f = atoi(raw);
                                if (f & 0x20) snprintf(value, sizeof value, "%s", _("No flash function"));
                                else {
                                    snprintf(value, sizeof value, "%s", f & 1 ? _("Fired") : _("No flash"));
                                    const char *parts[3] = { (f & 0x18) == 0x18 ? _("auto") : (f & 0x18) == 0x08 ? _("compulsory") : NULL,
                                                             f & 0x40 ? _("red-eye reduction") : NULL,
                                                             (f & 6) == 6 ? _("return light detected") : (f & 6) == 4 ? _("return light not detected") : NULL };
                                    for (int k = 0; k < 3; k++) {
                                        size_t used = strlen(value);
                                        if (parts[k] && used < sizeof value) snprintf(value + used, sizeof value - used, ", %s", parts[k]);
                                    }
                                }
                            } else snprintf(value, sizeof value, "%s", raw);
                            const char *l = base_label_lookup(info_labels, sizeof info_labels / sizeof *info_labels, key, NULL);
                            snprintf(line, sizeof line, "%s: %s", l ? _(l) : key, value);
                            fit(text, sizeof text, line, side_cols - 1);
                            screen_text(0, row++, text, FG, BG);
                        }
                    }
                    s += len + (end != NULL);
                }
            }
            if (row <= last) {
                fit(text, sizeof text, gal.info_more ? _("Show fewer details") : _("Show more details..."), side_cols - 1);
                screen_text(0, row, text, LINK, BG); ui_hit(0, row, ui_cells(text), 1, HIT_INFO_MORE);
            }
        } else if (event == SIDE_KEY) {
            if (a == '\n') gal.info_more = !gal.info_more;
            else if (a == K_LEFT) ui.tab = TAB_BOOKMARKS;
            else if (leave) ui.focus = FOCUS_DOC;
        }
        if (event != SIDE_DRAW) ui.dirty = 1;
        return;
    }
    if (tab < TAB_CONTENTS || tab > TAB_SIGNATURES) return;
    if (event == SIDE_DRAW && tab >= TAB_ANNOTATIONS && !pdf_on()) { screen_text(0, 3, _("Not a PDF"), DIM, BG); return; }
    const struct side_list *list_desc = &side_lists[tab];
    int bookmark_row = 0, *selection = list_desc->sel ? list_desc->sel : &bookmark_row, *first = list_desc->first;
    if (tab == TAB_CONTENTS) n = doc.noutline;
    else if (tab == TAB_THUMBNAILS) n = doc.pages;
    else if (tab == TAB_BOOKMARKS) {
        for (int p = 0; doc.bookmark && p < doc.pages; p++)
            if (doc.bookmark[p]) { if (p < (event == SIDE_CLICK ? a : ui.bm_page)) bookmark_row++; n++; }
    } else if (tab == TAB_ANNOTATIONS) n = annot_rows(&loading);
    else {
        nslines = 0;
        for (int k = 0, rev = 0, placeholder = 0; k < pdf.nsig; k++) {
            const struct view_signature *s = &pdf.sig[k];
            char page[64];
            /* TRANSLATORS: %d is the page number where the signature field is located. */
            if (s->page >= 0) snprintf(page, sizeof page, _("on page %d"), s->page + 1);
            else snprintf(page, sizeof page, "%s", _("not on a page"));
            if (!s->is_signed) {
                /* TRANSLATORS: %d is the signature placeholder number (1, 2, ...). */
                sig_line(k, 0, _("Signature placeholder %d"), ++placeholder);
                /* TRANSLATORS: %.200s is the signature field name; %s is "on page N" or "not on a page". */
                sig_line(k, 1, _("Field: %.200s %s"), s->field, page);
                continue;
            }
            /* TRANSLATORS: %d is the signature revision number; %.200s is the signer's name. */
            sig_line(k, 0, _("Rev. %d: Signed By %.200s"), ++rev, s->name[0] ? s->name : _("Unknown"));
            sig_line(k, 1, "%s", _("(the name the document gives, not verified)"));
            sig_line(k, 1, "%s", s->digest == VIEW_SIG_UNAVAILABLE ?
                     _("Validity: unavailable (no signature verifier here: not checked)") : _("The signature could not be verified."));
            sig_line(k, 1, "%s", s->certificate == VIEW_SIG_UNAVAILABLE ?
                     _("Certificate has not yet been verified.") : _("Unknown issue with Certificate or corrupted data."));
            if (s->changes == 0) sig_line(k, 1, "%s", _("Changes: none since signing"));
            /* TRANSLATORS: %d is the number of saved revisions after the signature. */
            else if (s->changes > 0) sig_line(k, 1, _("Changes: changed (by the revision saved %d later)"), s->changes);
            else sig_line(k, 1, "%s", s->changes == -1 ? _("Changes: changed (by the unsaved changes)") : _("Changes: unavailable"));
            if (s->modified) sig_line(k, 1, "%s", _("The document has unsaved changes."));
            if (s->date[0]) sig_line(k, 1, _("Signing Time: %.60s"), s->date);
            if (s->reason[0]) sig_line(k, 1, _("Reason: %.200s"), s->reason);
            if (s->location[0]) sig_line(k, 1, _("Location: %.200s"), s->location);
            sig_line(k, 1, _("Field: %.200s %s"), s->field, page);
            if (s->error[0]) sig_line(k, 1, _("Error: %.200s"), s->error);
        }
        n = nslines;
    }
    int y0 = top + 3 * ch, y1 = top + (last + 1) * ch;
    long long max_thumb = tab == TAB_THUMBNAILS ? thumb_off(doc.pages) - (y1 - y0) : 0;
    int max_top = max_thumb < 0 ? 0 : max_thumb > INT_MAX ? INT_MAX : (int)max_thumb;
    int activate = event == SIDE_CLICK || (event == SIDE_KEY && a == '\n');
    struct ui_list panel = { .area.rows = tab == TAB_THUMBNAILS ? 0 : rows,
        .count = n, .selected = base_clamp(*selection, 0, n > 0 ? n - 1 : 0),
        .top = tab == TAB_THUMBNAILS ? 0 : *first, .page_rows = tab == TAB_THUMBNAILS ? 3 : last - 3,
        .flags = UI_LIST_WHEEL_SCROLL };
    if (event == SIDE_KEY) {
        if (!ui_list_step(&panel, &(struct ui_input){ .key = a }) && !activate) {
            if ((tab == TAB_CONTENTS || tab == TAB_THUMBNAILS) && doc.noutline && (a == K_LEFT || a == K_RIGHT))
                ui.tab = a == K_LEFT ? TAB_CONTENTS : TAB_THUMBNAILS;
            else if (leave) ui.focus = FOCUS_DOC;
        }
        if (tab == TAB_BOOKMARKS && act == ACT_DELETE && n) { bookmark_remove(bookmark_page_at(panel.selected)); panel.count = --n; }
    } else if (event == SIDE_WHEEL && tab == TAB_THUMBNAILS) {
        long long next = (long long)*first - 3LL * ch * a;
        *first = next < 0 ? 0 : next > max_top ? max_top : (int)next;
        ui.follow_thumbs = 0;
    } else if (event == SIDE_WHEEL || event == SIDE_CLICK) {
        int hit = tab == TAB_BOOKMARKS ? bookmark_row : a;
        if (!ui_list_step(&panel, &(struct ui_input){ .pointer_kind = event == SIDE_WHEEL ? UI_POINTER_SCROLL : UI_POINTER_CLICK,
                .pointer = { .hit = hit, .event = &(struct pointer_event){ .wheel = event == SIDE_WHEEL ? a : 0 } } })) activate = 0;
        if (event == SIDE_WHEEL && n) panel.selected = base_clamp(panel.selected, panel.top, base_clamp(panel.top + rows - 1, 0, n - 1));
    }
    int visible_first = 0, visible_last = 0;
    if (tab != TAB_THUMBNAILS) { ui_list_visible(&panel, &visible_first, &visible_last); *first = panel.top; }
    *selection = panel.selected < 0 ? 0 : panel.selected;
    if (tab == TAB_BOOKMARKS) ui.bm_page = n ? bookmark_page_at(panel.selected) : -1;

    if (activate && *selection >= 0 && *selection < n) {
        int k = *selection;
        if (tab == TAB_CONTENTS) { if (doc.outline[k].page >= 0 && doc.outline[k].page < doc.pages) go(pos_point(doc.outline[k].page, 0, doc.outline[k].y)); }
        else if (tab == TAB_THUMBNAILS || tab == TAB_BOOKMARKS) go(pos_point(tab == TAB_THUMBNAILS ? k : ui.bm_page, 0, -1));
        else if (tab == TAB_ANNOTATIONS) {
            const struct arow *r = &arows[k];
            if (r->index < 0) go(pos_point(r->page, 0, -1));
            else {
                const struct view_annot *an = &doc.page[r->page].annot[r->index];
                go(pos_point(r->page, 0, fmax(0, fmin(an->y0, an->y1) - 24))); select_annot(r->page, an);
            }
        } else if (pdf.sig[slines[k].sig].page >= 0 && pdf.sig[slines[k].sig].page < doc.pages)
            go(pos_point(pdf.sig[slines[k].sig].page, 0, -1));
    }
    if (event != SIDE_DRAW) {
        if (event == SIDE_KEY && ui.tab == TAB_THUMBNAILS && doc.pages) {
            long long at = thumb_off(ui.thumb_sel);
            if (at < ui.thumb_top) ui.thumb_top = (int)at;
            else if (at + thumb_entry(ui.thumb_sel) > ui.thumb_top + (y1 - y0))
                ui.thumb_top = (int)fmin(max_top, at + thumb_entry(ui.thumb_sel) - (y1 - y0));
        }
        ui.dirty = 1; return;
    }
    if (tab == TAB_THUMBNAILS) {
        int cur = current_page();
        if (ui.follow_thumbs) {
            long long at = thumb_off(cur);
            if (at < ui.thumb_top || at + thumb_entry(cur) > (long long)ui.thumb_top + (y1 - y0))
                ui.thumb_top = (int)fmin(max_top, fmax(0, at - (y1 - y0) / 3));
            ui.follow_thumbs = 0; ui.thumb_sel = cur;
        }
        if (ui.thumb_top > max_top) ui.thumb_top = max_top;
        novl = 0;
        struct thumb_range r = thumb_range(0);
        long long y_off = r.y;
        struct preview p = preview_spec(J_THUMB, 0);
        for (int i = r.first; i < r.last; i++) {
            struct vl_item it = preview_size(&p, i);
            int y = (int)(y0 + y_off - ui.thumb_top), e = it.h + ch + ch / 2, X = (side_px - it.w) / 2;
            it.x = X; it.y = y;
            if (i == cur || (focus && i == ui.thumb_sel)) {
                int fy0 = y - 2 > y0 ? y - 2 : y0, fy1 = y + it.h + 2 < y1 ? y + it.h + 2 : y1;
                if (fy1 > fy0) screen_fill_px(X - 2, fy0, it.w + 4, fy1 - fy0, focus && i == ui.thumb_sel ? FG : ACCENT);
            }
            preview_draw(&p, it, i, (struct pixel_rect){ X, y0, X + it.w, y + it.h < y1 ? y + it.h : y1 });
            int row = (y + it.h - top + ch - 1) / ch;
            char line[16];
            snprintf(line, sizeof line, "%d", i + 1);
            if (row >= 3 && row <= last) screen_text((side_cols - (int)strlen(line)) / 2, row, line, i == cur ? LINK : FG, BG);
            int r0 = base_clamp((y - top) / ch, 3, last), r1 = base_clamp((y + e - 1 - top) / ch, 3, last);
            if (y + e > y0) ui_hit(0, r0, side_cols, r1 - r0 + 1, HIT_THUMB + i);
            y_off += e;
        }
        return;
    }
    if (!n) {
        const char *empty = tab == TAB_BOOKMARKS ? _("No bookmarks") : tab == TAB_SIGNATURES ?
            (pdf.sigs == 2 ? _("No signatures") : _("Reading the signatures...")) : tab == TAB_ANNOTATIONS ?
            (loading ? _("Looking for annotations...") : _("No annotations")) : NULL;
        if (empty) screen_text(0, 3, empty, DIM, BG);
        return;
    }
    char line[700];
    int current = current_page(), cur = -1, bookmark_page = tab == TAB_BOOKMARKS ? bookmark_page_at(visible_first) - 1 : -1;
    if (tab == TAB_CONTENTS) for (int k = 0; k < n; k++) if (doc.outline[k].page >= 0 && doc.outline[k].page <= current) cur = k;
    for (int row = 3, k = visible_first; k < visible_last; row++, k++) {
        char text[600], num[16] = "";
        int indent = 0, mark = 0, hit = list_desc->hit + k;
        if (tab == TAB_CONTENTS) {
            const struct view_outline *o = &doc.outline[k];
            if (o->page >= 0) snprintf(num, sizeof num, "%d", o->page + 1);
            indent = 1 + 2 * base_clamp(o->level, 0, 6); base_copy_z(line, sizeof line, o->title); mark = k == cur;
        } else if (tab == TAB_BOOKMARKS) {
            while (++bookmark_page < doc.pages && !doc.bookmark[bookmark_page]) {}
            if (bookmark_page >= doc.pages) break;
            snprintf(line, sizeof line, "%d %s", bookmark_page + 1, doc.bookmark[bookmark_page]);
            mark = bookmark_page == current; hit = HIT_BOOKMARK + bookmark_page;
        } else if (tab == TAB_ANNOTATIONS) {
            const struct arow *ar = &arows[k];
            if (ar->index < 0) snprintf(line, sizeof line, _("Page %d"), ar->page + 1);
            else {
                const struct view_annot *an = &doc.page[ar->page].annot[ar->index];
                size_t len = 0; int space = 0;
                for (const char *c = an->contents; *c && len + 2 < sizeof text; c++) {
                    if ((unsigned char)*c <= ' ') space = len > 0;
                    else { if (space) text[len++] = ' '; text[len++] = *c; space = 0; }
                }
                text[len] = '\0';
                snprintf(line, sizeof line, "  %s", len ? text : annot_caption(an));
                mark = pdf.sobject == an->object && pdf.sgen == an->generation && pdf.spage == ar->page;
            }
        } else base_copy_z(line, sizeof line, slines[k].text);
        int on = focus && k == *selection, width = side_cols - 1;
        int room = width - indent - (tab == TAB_CONTENTS ? (int)strlen(num) + 1 : 0);
        uint32_t bg = on ? ACCENT : BG;
        fit(text, sizeof text, line, tab == TAB_CONTENTS && room < 1 ? 1 : room);
        screen_fill(0, row, width, 1, bg); screen_text(indent, row, text, on ? ON_ACCENT : mark ? LINK : FG, bg);
        if (num[0]) screen_text(width - (int)strlen(num), row, num, on ? ON_ACCENT : DIM, bg);
        ui_hit(0, row, width + (tab == TAB_BOOKMARKS), 1, hit);
    }
}

/* Everything back to how it starts (for the tests, which run it again). */
static void forget(void)
{
    stop_renderer(); close_document();
    free(cache); free(scratch); free(ovl); free(thumb_y); free(scaled_sx_lut); free(queue);
    queue = NULL; cache = NULL; scratch = NULL; ovl = NULL; thumb_y = NULL; scaled_sx_lut = NULL;
    qcap = nqueue = ncache = novl = ovl_size = thumb_y_cap = thumb_y_valid = scaled_sx_cap = 0;
    cache_used_bytes = 0; scratch_size = 0; color_gen = 1;
    memset(&color_sig, 0, sizeof color_sig); memset(&fly, 0, sizeof fly); memset(&doc, 0, sizeof doc);
    memset(&find, 0, sizeof find); find.cur_page = find.cur_hit = -1;
    memset(&prompt, 0, sizeof prompt); memset(&ui, 0, sizeof ui); ui.cursor = -1;
    memset(&ptr, 0, sizeof ptr); ptr.press_page = ptr.press_link = -1;
    memset(&hist, 0, sizeof hist);
    v = (typeof(v)){ VL_FIT_WIDTH, 1, 0, 0, 0, 0, 0 };
    settings = (typeof(settings)){ .sidebar = 1, .tool = TOOL_BROWSE, .render_mode = CM_INVERTED, .bw_threshold = 127,
        .bw_contrast = 2, .paper = 0xFFFFFF, .recolor_fg = 0x600000, .recolor_bg = 0xF0F0F0, .columns = 3,
        .thumbnail_size = GAL_SIZE, .sort = VIEW_SORT_NAME };
    memset(&trim, 0, sizeof trim); memset(&font, 0, sizeof font); tools_reset(); memset(&pres, 0, sizeof pres);
    free(mag.px_buf); free(capture.px);
    memset(&mag, 0, sizeof mag); memset(&capture, 0, sizeof capture);
    for (int i = 0; i < tabs.n; i++) { free(tabs.path[i]); keep_free(tabs.keep[i]); }
    for (int i = 0; i < tabs.nclosed; i++) free(tabs.closed[i]);
    for (int k = 0; k < recent.n; k++) free(recent.path[k]);
    recent.n = 0; memset(&tabs, 0, sizeof tabs);
    restarts = gal_keep_browse = 0; last_death = 0;
    free(arows); free(slines);
    arows = NULL; slines = NULL;
    narows = arows_size = nslines = 0;
    memset(&pdf, 0, sizeof pdf);
    for (int t = 1; t < T_COUNT; t++) pdf.set[t] = (typeof(pdf.set[0])){ tools[t].rgb, tools[t].width, 1 };
    pdf.keep = 1; /* Okular's AnnotationContinuousMode */
    snprintf(pdf.stamp, sizeof pdf.stamp, "Draft");
}

int main(int argc, char **argv)
{
    forget();
    screen_open(BASE_FONT);
    keys_open();
    ime_init(NULL, NULL);
    state_load(NULL, &saved, 1);
    geometry();
    start_renderer();
    if (argc > 1) open_document(argv[1]);
    else {
        do_action(A_OPEN);
        if (!doc.path[0]) { ime_done(); forget(); return 0; } /* nothing chosen: back */
    }
    while (!ui.quit) {
        schedule();
        if (ui.dirty) draw();
        struct pollfd p = { sock, POLLIN, 0 };
        double t = 0, at = base_monotonic();
        double deadlines[] = { ui.toast[0] ? ui.toast_until : 0, find.typed ? find.typed + 0.7 : 0,
            ui.changed ? ui.changed + 1 : 0, pres.on && pres.overlay_until > at ? pres.overlay_until : 0,
            pres.on && pres.playing ? pres.next_at : 0 };
        for (size_t i = 0; i < sizeof deadlines / sizeof *deadlines; i++)
            if (deadlines[i] && (!t || deadlines[i] < t)) t = deadlines[i];
        int key = key_poll_many(&p, sock >= 0, !t ? -1 : t <= at ? 0 : (int)((t - at) * 1000) + 1);
        if (sock >= 0 && (p.revents & (POLLIN | POLLHUP | POLLERR))) {
            struct view_reply rep;
            int fd = -1;
            if (view_recv(sock, &rep, &fd) < 0) renderer_gone();
            else if (!fly.busy || rep.serial != fly.job.req.serial || rep.op != fly.job.req.op) { if (fd >= 0) close(fd); }
            else {
                struct job j = fly.job;
                fly.busy = 0;
                void *data = fd >= 0 ? view_map(fd, rep.size) : NULL;
                size_t size = data ? (size_t)rep.size : 0;
                if (fd >= 0) close(fd);
                if (fd >= 0 && !data) renderer_gone(); /* a memfd it could still change */
                else if (!reply(&j, &rep, data, size) && data) munmap(data, size);
            }
        }
        if (key) handle(key);
        at = base_monotonic();
        if (ui.toast[0] && at >= ui.toast_until) ui.dirty = 1;
        if (find.typed && at >= find.typed + 0.7) { find.typed = 0; if (find.in.text[0]) find_go(1); else find_reset(); }
        if (ui.changed && at >= ui.changed + 1) state_save();
        if (pres.on && pres.overlay_until && at >= pres.overlay_until) { pres.overlay_until = 0; ui.dirty = 1; }
        if (pres.on && pres.playing && at >= pres.next_at) {
            if (pres.page + 1 < doc.pages) pres_go(pres.page + 1); else pres.playing = 0;
            pres.next_at = at + PRES_ADVANCE;
        }
    }
    state_save(); ime_done(); forget();
    return 0;
}
